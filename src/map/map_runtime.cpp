#include "map_runtime.h"
#include "battle/combo_presentation.h"
#include "crafting/crafting_facility.h"
#include "map_runtime_facades.h"
#include "map_runtime_internal.h"
#include "map_runtime_inventory.h"
#include "map_runtime_movement.h"
#include "map_runtime_social.h"
#include "mob/mob_parts.h"
#include "navigation/navmesh_loader.h"
#include "zone/aetheryte_spawn.h"

#include "ai/helpers/target_find.h"

#include <unordered_map>

#include "actor/script/script_actor_lookup.h"
#include "actor/script/script_actor_spawn.h"
#include "actor/static_actors.h"
#include "actor/system_actor_spawn.h"
#include "battle/battle_command_state_machine.h"
#include "battle/spell_interruption.h"
#include "data/enums/action.h"
#include "data/enums/command.h"
#include "data/enums/status_effect.h"
#include "db/database.h"
#include "director/mob_spawn_points.h"
#include "gathering/gathering_point.h"
#include "gm_command_parser.h"
#include "grand_company.h"
#include "guildleve_journal.h"
#include "hash/murmur2.h"
#include "inventory/item_persistence.h"
#include "log/log.h"
#include "map_settings.h"
#include "parameter_data.h"
#include "protocol/game/c2s/0x0003_chat.h"
#include "protocol/game/c2s/0x012d_event_start.h"
#include "protocol/game/s2c/0x0003_send_message.h"
#include "protocol/game/s2c/0x00cf_move_actor_to_position.h"
#include "protocol/game/s2c/0x00da_unknown_0xda.h"
#include "protocol/game/s2c/0x012f_kick_event.h"
#include "protocol/game/s2c/0x0130_run_event_function.h"
#include "protocol/game/s2c/0x0131_end_event.h"
#include "protocol/game/s2c/0x0134_set_actor_state.h"
#include "protocol/game/s2c/0x0137_set_actor_property.h"
#include "protocol/game/s2c/0x0179_set_actor_status_all.h"
#include "protocol/game/s2c/0x0194_set_grand_company.h"
#include "protocol/game/s2c/command_results.h"
#include "protocol/game/s2c/game_message_variants.h"
#include "protocol/game/support/lua_params.h"
#include "protocol/opcodes.h"
#include "protocol/sub_packet.h"
#include "utils/mobutils.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iterator>
#include <limits>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace bahamut::map
{

using namespace runtime_detail;

namespace runtime_detail
{

using protocol::game::support::AppendLuaActor;
using protocol::game::support::AppendLuaBoolean;
using protocol::game::support::AppendLuaEnd;
using protocol::game::support::AppendLuaInt32;
using protocol::game::support::AppendLuaItemRef;
using protocol::game::support::AppendLuaNil;
using protocol::game::support::AppendLuaString;

[[nodiscard]] std::uint32_t AmbientMobLifecycleKey(
    const AmbientMobSpawn& definition) noexcept
{
    return definition.contentInstanceId != 0 ? definition.spawn.actorId : definition.bnpcId;
}

// A client that never acknowledges a zone-in leaves the session stuck on the
// loading screen; warn once at this age so the hang leaves evidence.
inline constexpr std::uint64_t kZoneInStallWarningMillis = 30000;

} // namespace runtime_detail

// A command static actor's event id band. Its parks and its endEvent are
// exempt from the ownership rules that govern normal events.
[[nodiscard]] bool IsCommandStaticActorOwner(std::uint32_t eventOwner)
{
    return (eventOwner & 0xFFF00000U) == 0xA0F00000U;
}

namespace runtime_detail
{

[[nodiscard]] std::uint16_t RollSourceMobLevel(
    std::uint16_t minimum,
    std::uint16_t maximum)
{
    if (maximum <= minimum)
    {
        return minimum;
    }
    static thread_local std::mt19937 generator(std::random_device{}());
    return std::uniform_int_distribution<std::uint16_t>(minimum, maximum)(generator);
}

// Guildleve and public-event areas keep the normal mob profile.
[[nodiscard]] bool IsHardPrivateContent(const MapContentAreaState& area)
{
    return area.guildleveId == 0 && !area.publicEvent;
}

[[nodiscard]] std::optional<MobParameters> ResolveContentBattleParameters(
    const MapContentBattleSpawnPoint& spawnPoint,
    std::uint16_t                     level,
    bool                              hardContentProfile,
    bool                              notorious)
{
    const bool poolNotorious = notorious || spawnPoint.poolIsNotorious;
    return ResolveMobSpawnParameters(
        level,
        spawnPoint.poolOverrides,
        spawnPoint.placementHpOverride,
        spawnPoint.placementMpOverride,
        spawnPoint.hp,
        spawnPoint.mp,
        hardContentProfile || notorious || spawnPoint.poolIsNotorious,
        poolNotorious,
        spawnPoint.currentJob,
        spawnPoint.mobRaceId,
        spawnPoint.spellListId);
}

void ScaleGuildlevePartyStats(MobParameters& parameters, const std::uint32_t hpMpPercent, const std::uint32_t attackPercent)
{
    for (const auto& [field, percent] : { std::pair{ &MobParameters::hpMax, hpMpPercent }, std::pair{ &MobParameters::mpMax, hpMpPercent }, std::pair{ &MobParameters::attack, attackPercent } })
    {
        auto& stat = parameters.*field;
        stat       = static_cast<std::uint16_t>(std::min<std::uint64_t>(
            static_cast<std::uint64_t>(stat) * percent / 100U, std::numeric_limits<std::uint16_t>::max()));
    }
}

[[nodiscard]] constexpr bool IsPartyBonusStatus(const std::uint32_t statusId)
{
    return statusId == static_cast<std::uint32_t>(bahamut::StatusEffect::Comradery) ||
           statusId == static_cast<std::uint32_t>(bahamut::StatusEffect::StrengthInNumbers);
}

[[nodiscard]] bool HasStarterArcherArrowsMarker(const CharacterCore& character)
{
    return std::any_of(character.vars.begin(), character.vars.end(), [](const CharacterVar& var)
                       {
                           return var.name == kStarterArcherArrowsVar && var.value != 0;
                       });
}

} // namespace runtime_detail

[[nodiscard]] std::uint64_t CurrentMillisecondsUtc()
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

[[nodiscard]] std::uint32_t CurrentSecondsUtc()
{
    return static_cast<std::uint32_t>(CurrentMillisecondsUtc() / 1000);
}

namespace runtime_detail
{

[[nodiscard]] std::uint64_t LuaSourceIdentity(
    std::uint64_t actorId,
    std::uint64_t sourceA,
    std::uint64_t sourceB)
{
    constexpr std::uint64_t kOffset = 1469598103934665603ULL;
    constexpr std::uint64_t kPrime  = 1099511628211ULL;
    std::uint64_t           value   = kOffset;
    for (const std::uint64_t part : { actorId, sourceA, sourceB })
    {
        value ^= part;
        value *= kPrime;
    }
    return value == 0 ? 1 : value;
}

[[nodiscard]] std::uint32_t AddElapsedPlayTime(
    std::uint32_t playTime,
    std::uint32_t lastUpdateSeconds,
    std::uint32_t nowSeconds)
{
    if (nowSeconds <= lastUpdateSeconds)
    {
        return playTime;
    }

    const std::uint32_t elapsed = nowSeconds - lastUpdateSeconds;
    if (playTime > std::numeric_limits<std::uint32_t>::max() - elapsed)
    {
        return std::numeric_limits<std::uint32_t>::max();
    }

    return playTime + elapsed;
}

[[nodiscard]] bool AppendLuaNumberParam(
    std::vector<std::uint8_t>& bytes,
    double                     value)
{
    if (value < static_cast<double>(std::numeric_limits<std::int32_t>::min()) || value > static_cast<double>(std::numeric_limits<std::int32_t>::max()))
    {
        return false;
    }

    const std::int32_t intValue = static_cast<std::int32_t>(value);
    if (static_cast<double>(intValue) != value)
    {
        return false;
    }

    AppendLuaInt32(bytes, intValue);
    return true;
}

[[nodiscard]] std::optional<std::vector<std::uint8_t>> EncodeLuaRuntimeActionParams(
    std::span<const MapLuaRuntimeActionArgument> arguments)
{
    std::vector<std::uint8_t> bytes;
    if (arguments.empty())
    {
        return bytes;
    }

    for (const MapLuaRuntimeActionArgument& argument : arguments)
    {
        switch (argument.type)
        {
            case MapLuaRuntimeActionArgumentType::Nil:
                AppendLuaNil(bytes);
                break;
            case MapLuaRuntimeActionArgumentType::Boolean:
                AppendLuaBoolean(bytes, argument.boolValue);
                break;
            case MapLuaRuntimeActionArgumentType::Number:
                if (!AppendLuaNumberParam(bytes, argument.numberValue))
                {
                    return std::nullopt;
                }
                break;
            case MapLuaRuntimeActionArgumentType::String:
                AppendLuaString(bytes, argument.stringValue);
                break;
            case MapLuaRuntimeActionArgumentType::ActorId:
                AppendLuaActor(bytes, argument.actorId);
                break;
            case MapLuaRuntimeActionArgumentType::ItemRef:
                AppendLuaItemRef(bytes, argument.actorId, argument.itemRefUnknown, argument.itemRefSlot, argument.itemRefPackageId);
                break;
        }
    }

    AppendLuaEnd(bytes);
    return bytes;
}

} // namespace runtime_detail

void SetLuaActionFailure(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    std::string                message)
{
    result.luaRuntimeStatus         = status;
    result.luaRuntimeStatus.error   = MapLuaRuntimeError::ActionFailed;
    result.luaRuntimeStatus.message = std::move(message);
    result.error                    = MapRuntimeError::LuaRuntimeFailed;
}

[[nodiscard]] bool FailLuaAction(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    std::string_view           actionName)
{
    std::string message = "failed to apply Lua runtime action ";
    message += actionName;
    SetLuaActionFailure(result, status, std::move(message));
    return false;
}

[[nodiscard]] bool AppendLuaActionResult(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    EventRuntimeResult         actionResult,
    std::string_view           actionName)
{
    if (!actionResult.Succeeded())
    {
        result.clientSends.insert(
            result.clientSends.end(),
            std::make_move_iterator(actionResult.clientSends.begin()),
            std::make_move_iterator(actionResult.clientSends.end()));
        result.characterRepositoryError  = actionResult.characterRepositoryError;
        result.retainerRepositoryError   = actionResult.retainerRepositoryError;
        result.retainerPlacementError    = actionResult.retainerPlacementError;
        result.retainerPresentationError = actionResult.retainerPresentationError;
        result.playerRegistryError       = actionResult.playerRegistryError;
        std::string message              = "failed to apply Lua runtime action ";
        message += actionName;
        message += " error=";
        message += std::to_string(static_cast<int>(actionResult.error));
        SetLuaActionFailure(result, status, std::move(message));
        return false;
    }

    result.clientSends.insert(
        result.clientSends.end(),
        std::make_move_iterator(actionResult.clientSends.begin()),
        std::make_move_iterator(actionResult.clientSends.end()));
    return true;
}

namespace runtime_detail
{

[[nodiscard]] bool IsGameCommandOwner(const std::uint32_t ownerActorId)
{
    if (!IsStaticActorId(ownerActorId))
    {
        return false;
    }

    const std::uint16_t commandId = MaskBattleCommandId(ownerActorId);
    return commandId >= static_cast<std::uint32_t>(bahamut::Command::Craft22001) && commandId <= 22016U;
}

} // namespace runtime_detail

MapSession* MapRuntime::ResolveSessionCharacter(
    MapSessionContainer& sessions,
    std::uint32_t        sessionId,
    EventRuntimeResult&  result)
{
    MapSession* session = sessions.GetSession(sessionId);
    if (session == nullptr)
    {
        result.error = EventRuntimeError::MissingSession;
        return nullptr;
    }
    if (!session->character.has_value())
    {
        result.error = EventRuntimeError::MissingCharacter;
        return nullptr;
    }
    return session;
}

MapSession* MapRuntime::ResolveEventTargetSession(
    MapSessionContainer& sessions,
    std::uint32_t        sessionId,
    std::uint32_t        actorId,
    EventRuntimeResult&  result)
{
    MapSession* session = ResolveSessionCharacter(sessions, sessionId, result);
    if (session == nullptr)
    {
        return nullptr;
    }
    if (actorId == 0)
    {
        result.error = EventRuntimeError::MissingEventTarget;
        return nullptr;
    }
    return session;
}

MapRuntime::MapRuntime(const ZoneRegistry& zoneRegistry)
: navmeshLoader_(std::make_unique<FileNavmeshLoader>())
, zoneRegistry_(zoneRegistry)
, facades_(std::make_unique<MapRuntimeFacades>(*this))
{
    Movement().ComposeZoneNavmeshes();
}

MapRuntime::~MapRuntime()
{
    StopAllSaintsWake();
    if (luaRuntime_ != nullptr)
    {
        luaRuntime_->SetAllSaintsWakeHandler({}, {});
        luaRuntime_->ReleasePlayerReadinessSources(&sessions_, &players_);
        luaRuntime_->SetBehestHandler({});
    }
}

MapRuntime::MapRuntime(
    const ZoneRegistry& zoneRegistry,
    IMapLuaRuntime&     luaRuntime)
: MapRuntime(zoneRegistry, luaRuntime, AllSaintsWakeClock{})
{
}

MapRuntime::MapRuntime(
    const ZoneRegistry& zoneRegistry,
    IMapLuaRuntime&     luaRuntime,
    AllSaintsWakeClock  clock)
: navmeshLoader_(std::make_unique<FileNavmeshLoader>())
, luaRuntime_(&luaRuntime)
, zoneRegistry_(zoneRegistry)
, facades_(std::make_unique<MapRuntimeFacades>(*this))
{
    allSaintsWakeClock_ = std::move(clock);
    mobBehaviors_       = luaRuntime.GetMobBehaviorCatalog();
    Movement().ComposeZoneNavmeshes();
    StartAllSaintsWake();
    luaRuntime_->SetPlayerReadinessSources(&sessions_, &players_);
    luaRuntime_->SetStatusEffectCatalogSource(&statusEffectCatalog_);
    InstallBehestLuaHandler();
}

MapRuntime::MapRuntime(
    const ZoneRegistry&         zoneRegistry,
    const ZoneEntranceRegistry& zoneEntranceRegistry)
: navmeshLoader_(std::make_unique<FileNavmeshLoader>())
, zoneRegistry_(zoneRegistry)
, zoneEntranceRegistry_(&zoneEntranceRegistry)
, facades_(std::make_unique<MapRuntimeFacades>(*this))
{
    Movement().ComposeZoneNavmeshes();
}

MapRuntime::MapRuntime(
    const ZoneRegistry&         zoneRegistry,
    IMapLuaRuntime&             luaRuntime,
    const ZoneEntranceRegistry& zoneEntranceRegistry)
: navmeshLoader_(std::make_unique<FileNavmeshLoader>())
, luaRuntime_(&luaRuntime)
, zoneRegistry_(zoneRegistry)
, zoneEntranceRegistry_(&zoneEntranceRegistry)
, facades_(std::make_unique<MapRuntimeFacades>(*this))
{
    mobBehaviors_ = luaRuntime.GetMobBehaviorCatalog();
    Movement().ComposeZoneNavmeshes();
    StartAllSaintsWake();
    luaRuntime_->SetPlayerReadinessSources(&sessions_, &players_);
    luaRuntime_->SetStatusEffectCatalogSource(&statusEffectCatalog_);
    InstallBehestLuaHandler();
}

MapRuntime::MapRuntime(
    const ZoneRegistry&            zoneRegistry,
    std::unique_ptr<NavmeshLoader> navmeshLoader)
: navmeshLoader_(navmeshLoader != nullptr
                     ? std::move(navmeshLoader)
                     : std::make_unique<FileNavmeshLoader>())
, zoneRegistry_(zoneRegistry)
, facades_(std::make_unique<MapRuntimeFacades>(*this))
{
    Movement().ComposeZoneNavmeshes();
}

const ZoneRegistry& MapRuntime::Zones() const noexcept
{
    return zoneRegistry_;
}

GmCommandRegistryLoadResult MapRuntime::LoadGmCommands(bahamut::lua::LuaHost& host)
{
    return gmCommands_.LoadFromScriptsRoot(host);
}

void MapRuntime::EnableSupportTicketPersistence()
{
    supportTicketPersistenceEnabled_ = true;
}

void MapRuntime::EnableAchievementLookup()
{
    achievementLookupEnabled_ = true;
}

MapRuntimeResult MapRuntime::ProcessClientPacketStream(std::span<const std::uint8_t> bytes)
{
    protocol::SubPacketStreamParseResult parsed = protocol::ParseSubPacketStream(bytes);
    if (!parsed.Succeeded())
    {
        MapRuntimeResult result;
        result.error       = MapRuntimeError::PacketProcessorFailed;
        result.packetError = MapPacketProcessorError::InvalidStream;
        result.parseError  = parsed.error;
        result.bytesRead   = parsed.bytesRead;
        return result;
    }

    MapRuntimeResult result;
    result.scope     = parsed.packets.empty() ? bahamut::ipc::IpcScope{} : CaptureMapSessionScope(sessions_, parsed.packets.front().header.sourceId);
    result.bytesRead = parsed.bytesRead;
    const QueuedZoneRequestScope queuedRequests(*this, result);

    for (const protocol::SubPacket& subPacket : parsed.packets)
    {
        DebugEventsFmt(
            "trace-events action=PACKET_IN opcode=0x{:x} size={} sessionId={}",
            subPacket.GameOpcode().value_or(subPacket.header.type),
            subPacket.payload.size(),
            subPacket.header.sourceId);

        MapRuntimeResult packetResult = ProcessClientSubPacket(subPacket);
        packetResult.bytesRead        = parsed.bytesRead;

        result.events.insert(
            result.events.end(),
            std::make_move_iterator(packetResult.events.begin()),
            std::make_move_iterator(packetResult.events.end()));
        AppendMapScopedBackendSends(result, packetResult);
        result.backendSends.insert(
            result.backendSends.end(),
            std::make_move_iterator(packetResult.backendSends.begin()),
            std::make_move_iterator(packetResult.backendSends.end()));
        result.scopedTerminalTradeCancels.insert(result.scopedTerminalTradeCancels.end(), packetResult.scopedTerminalTradeCancels.begin(), packetResult.scopedTerminalTradeCancels.end());
        result.terminalTradeCancels.insert(result.terminalTradeCancels.end(),
                                           packetResult.terminalTradeCancels.begin(),
                                           packetResult.terminalTradeCancels.end());
        const std::size_t clientSendOffset       = result.clientSends.size();
        const std::size_t zoneInClientSendOffset = result.zoneInClientSends.size();

        result.clientSends.insert(
            result.clientSends.end(),
            std::make_move_iterator(packetResult.clientSends.begin()),
            std::make_move_iterator(packetResult.clientSends.end()));
        result.eventStates.insert(
            result.eventStates.end(),
            std::make_move_iterator(packetResult.eventStates.begin()),
            std::make_move_iterator(packetResult.eventStates.end()));
        for (ZoneInClientSendSegment segment : packetResult.zoneInClientSendSegments)
        {
            segment.clientSendInsertIndex += clientSendOffset;
            segment.zoneInClientSendOffset += zoneInClientSendOffset;
            result.zoneInClientSendSegments.push_back(segment);
        }

        result.zoneInClientSends.insert(
            result.zoneInClientSends.end(),
            std::make_move_iterator(packetResult.zoneInClientSends.begin()),
            std::make_move_iterator(packetResult.zoneInClientSends.end()));
        result.zoneInPlans.insert(
            result.zoneInPlans.end(),
            std::make_move_iterator(packetResult.zoneInPlans.begin()),
            std::make_move_iterator(packetResult.zoneInPlans.end()));
        result.zoneInDispatchIntents.insert(
            result.zoneInDispatchIntents.end(),
            std::make_move_iterator(packetResult.zoneInDispatchIntents.begin()),
            std::make_move_iterator(packetResult.zoneInDispatchIntents.end()));
        result.zoneInRuntimeActions.insert(
            result.zoneInRuntimeActions.end(),
            std::make_move_iterator(packetResult.zoneInRuntimeActions.begin()),
            std::make_move_iterator(packetResult.zoneInRuntimeActions.end()));
        result.deferredZoneInDispatchIntents.insert(
            result.deferredZoneInDispatchIntents.end(),
            std::make_move_iterator(packetResult.deferredZoneInDispatchIntents.begin()),
            std::make_move_iterator(packetResult.deferredZoneInDispatchIntents.end()));

        const MapLuaRuntimeStatus& packetLuaStatus = packetResult.luaRuntimeStatus;
        if (!packetLuaStatus.executed ||
            packetLuaStatus.error != MapLuaRuntimeError::None ||
            !packetLuaStatus.scriptPath.empty() ||
            !packetLuaStatus.functionName.empty() ||
            !packetLuaStatus.message.empty() ||
            packetLuaStatus.eventCoroutineId != 0 ||
            packetLuaStatus.dispatchProvenance != MapLuaDispatchProvenance::None ||
            !packetLuaStatus.runtimeActions.empty())
        {
            result.luaRuntimeStatus = packetLuaStatus;
        }

        if (packetResult.error != MapRuntimeError::None)
        {
            result.error                      = packetResult.error;
            result.packetError                = packetResult.packetError;
            result.parseError                 = packetResult.parseError;
            result.zoneInError                = packetResult.zoneInError;
            result.playerRegistryError        = packetResult.playerRegistryError;
            result.zoneInDispatchError        = packetResult.zoneInDispatchError;
            result.zoneInApplyError           = packetResult.zoneInApplyError;
            result.characterRepositoryError   = packetResult.characterRepositoryError;
            result.achievementRepositoryError = packetResult.achievementRepositoryError;
            result.luaRuntimeStatus           = std::move(packetResult.luaRuntimeStatus);
            ReconcilePartyLootViews();
            return result;
        }
    }

    // A listed-item change moves held offers; the replacement queues behind this packet's own sends.
    ReconcilePartyLootViews();
    return result;
}

MapRuntimeResult MapRuntime::RunPacketResult(
    MapPacketProcessorResult packetResult,
    std::uint32_t            sourceSessionId)
{
    MapRuntimeResult result;
    result.scope = packetResult.scope;
    const QueuedZoneRequestScope queuedRequests(*this, result);
    result.bytesRead = packetResult.bytesRead;
    if (!AppendPacketResult(result, std::move(packetResult)))
    {
        return result;
    }

    const std::size_t eventCount = result.events.size();
    for (std::size_t index = 0; index < eventCount; ++index)
    {
        if (!ApplySessionStarted(result, result.events[index]))
        {
            return result;
        }

        if (!ApplySessionEnd(result, result.events[index]))
        {
            return result;
        }

        if (!Movement().ApplyPositionUpdate(result, result.events[index]))
        {
            return result;
        }

        if (!ApplyPlayerTitlePublication(result, result.events[index]))
        {
            return result;
        }

        if (!ApplyTargetState(result, result.events[index]))
        {
            return result;
        }

        if (!ApplyPlayerAwayStatus(result, result.events[index]))
        {
            return result;
        }

        if (!ApplyCountdown(result, result.events[index]))
        {
            return result;
        }

        if (!ApplyEventState(result, result.events[index]))
        {
            return result;
        }

        if (!ApplyZoneInCompleteReestablish(result, result.events[index]))
        {
            return result;
        }

        if (!ApplyGmCommandDispatch(result, result.events[index]))
        {
            return result;
        }

        if (!ApplyPlayerChatDispatch(result, result.events[index]))
        {
            return result;
        }

        if (!ApplyRuntimeIntents(result, result.events[index]))
        {
            return result;
        }
    }

    // Runs after every action drain has settled, so the re-derived offer markers
    // trail the completion clears the drain already appended.
    ConsumePendingActorSpawnHookRefresh(result, sourceSessionId);

    StampClientPacketTargets(result.clientSends, sourceSessionId);
    StampClientPacketTargets(result.zoneInClientSends, sourceSessionId);
    return result;
}

namespace runtime_detail
{

// An ending owner's admitted participants, recorded before the session is erased.
struct EndingOwnerParticipants
{
    std::uint32_t                      ownerSessionId              = 0;
    std::uint64_t                      ownerRegistrationGeneration = 0;
    std::uint32_t                      contentAreaId               = 0;
    std::vector<MapContentParticipant> participants;
};

void CollectEndingOwnerParticipants(
    const MapSession&                     session,
    std::vector<EndingOwnerParticipants>& out)
{
    for (const MapContentAreaState& area : session.contentAreas)
    {
        if (!area.isFinished && !area.participants.empty())
        {
            out.push_back({ session.sessionId, session.registrationGeneration, area.contentAreaId, area.participants });
        }
    }
}

void LogSessionEndLiveContentAreas(const MapSession& session)
{
    std::size_t liveCount = 0;
    std::string liveNames;
    for (const MapContentAreaState& area : session.contentAreas)
    {
        if (area.isFinished)
        {
            continue;
        }
        ++liveCount;
        if (!liveNames.empty())
        {
            liveNames += ',';
        }
        liveNames += area.areaName;
    }
    if (liveCount != 0)
    {
        ShowInfoFmt(
            "session end: live content areas sessionId={} count={} names={}",
            session.sessionId,
            liveCount,
            liveNames);
    }
}

} // namespace runtime_detail

MapRuntimeResult MapRuntime::ProcessClientSubPacket(const protocol::SubPacket& subPacket)
{
    if (const auto* session = sessions_.GetSession(subPacket.header.sourceId);
        session && session->freshAirshipReloadStatus && session->airshipPendingHeld)
    {
        MapRuntimeResult held;
        held.error = MapRuntimeError::CharacterSaveFailed;
        return held;
    }
    if (const auto* session = sessions_.GetSession(subPacket.header.sourceId); session && session->guildleveSessionSuspended)
    {
        MapRuntimeResult result;
        result.error = MapRuntimeError::MissingSession;
        return result;
    }
    if (subPacket.GameOpcode() == static_cast<std::uint16_t>(protocol::MapClientOpcode::EventStart))
    {
        const auto* session = sessions_.GetSession(subPacket.header.sourceId);
        if (session && session->eventCoroutineWait && session->eventCoroutineWait->eventName == "commandJudgeMode" &&
            session->currentEventOwner == session->eventCoroutineWait->eventOwner &&
            session->currentEventName == "commandJudgeMode" && session->currentEventType == 0 &&
            session->eventCoroutineWait->eventType == session->currentEventType)
        {
            const auto owner        = session->eventCoroutineWait->eventOwner;
            const auto command      = static_cast<std::uint16_t>(owner);
            const bool landMinigame = IsDolReadyOwner(owner, command) &&
                                      (command == gathering::kCommandMine || command == gathering::kCommandLog ||
                                       command == gathering::kCommandQuarry || command == gathering::kCommandHarvest);
            const auto start        = protocol::map::ParseEventStartPacket(subPacket);
            // One open gathering minigame owns the client event channel. Refuse before any state changes so
            // the minigame keeps its wait and session; the refused event never becomes current.
            const auto refuseWhileParked = [&](std::string_view reason, bool announce)
            {
                MapSessionPlan plan;
                plan.action = MapSessionAction::EventStartIgnored;
                plan.zoneId = session->zoneId;
                if (announce)
                {
                    if (auto refusal = protocol::map::BuildSendMessagePacket(
                            session->ActorId(), protocol::map::kMessageTypeSystemError, "", "You are already gathering."))
                    {
                        plan.clientSends.push_back(std::move(*refusal));
                    }
                }
                if (auto end = protocol::map::BuildEndEventPacket(
                        session->ActorId(), start.packet->ownerActorId, start.packet->eventName, start.packet->eventType))
                {
                    plan.clientSends.push_back(std::move(*end));
                }
                ShowInfoFmt("gathering request closed player={} owner={} reason={}", session->ActorId(), owner, reason);
                return RunPacketResult(WrapSessionPlan(session->sessionId, std::move(plan)), session->sessionId);
            };
            // Synthesis also parks a commandJudgeMode; only a gathering minigame refuses a second one.
            if (!IsCraftCommandOwner(static_cast<std::uint32_t>(owner)) && start.Succeeded() &&
                start.packet->eventName == "commandJudgeMode" &&
                IsCommandStaticActorOwner(start.packet->ownerActorId) &&
                !session->eventCoroutineWait->expectedEventStart.has_value())
            {
                return refuseWhileParked("minigameOpen", true);
            }
            if (landMinigame && start.Succeeded() && IsPlaceDrivenOwner(start.packet->ownerActorId) &&
                start.packet->eventName == "commandRequest" && start.packet->triggerActorId == session->ActorId())
            {
                const auto request      = DecodeLuaParams(start.packet->encodedLuaParams);
                const auto minigame     = DecodeLuaParams(session->currentEventLuaParams);
                const auto matchesActor = [](const MapLuaRuntimeActionArgument& argument, std::uint32_t actorId)
                {
                    return (argument.type == MapLuaRuntimeActionArgumentType::ActorId && argument.actorId == actorId) ||
                           (argument.type == MapLuaRuntimeActionArgumentType::Number && argument.numberValue == actorId);
                };
                // A terminal session still binds the minigame until its closing widget reply arrives.
                const auto source    = session->activeLandGatheringSession
                                           ? MapSession::PendingGatheringSource{
                                                 session->activeLandGatheringSession->SourceActorId(),
                                                 static_cast<std::uint16_t>(session->activeLandGatheringSession->Point().commandId)
                                             }
                                           : session->pendingLandGatheringSource.value_or(MapSession::PendingGatheringSource{});
                const auto variation = gathering::PlaceDrivenVariation(command);
                const bool duplicate = source.actorId != 0 && source.commandId == command &&
                                       request.Succeeded() && request.arguments.size() > 4 &&
                                       request.arguments[0].type == MapLuaRuntimeActionArgumentType::Number &&
                                       request.arguments[0].numberValue == variation &&
                                       matchesActor(request.arguments[4], source.actorId) &&
                                       minigame.Succeeded() && minigame.arguments.size() > 8 &&
                                       matchesActor(minigame.arguments[8], source.actorId);
                if (duplicate)
                {
                    // Close only the duplicate place event; the minigame still owns its pending EventUpdate.
                    return refuseWhileParked("minigameDuplicate", false);
                }
                // The same gathering command aimed at another node would replace the open minigame's source.
                if (source.actorId != 0 && source.commandId == command && request.Succeeded() &&
                    request.arguments.size() > 4 && request.arguments[0].type == MapLuaRuntimeActionArgumentType::Number &&
                    request.arguments[0].numberValue == variation && minigame.Succeeded() && minigame.arguments.size() > 8 &&
                    matchesActor(minigame.arguments[8], source.actorId))
                {
                    return refuseWhileParked("minigameOpen", true);
                }
            }
        }
    }
    if (auto loot = ProcessPartyLootPackageRequest(subPacket))
    {
        return std::move(*loot);
    }
    // Reserved backend opcodes must never enter the client dispatch path.
    if (std::optional<std::uint16_t> gameOpcode = subPacket.GameOpcode();
        gameOpcode.has_value() && *gameOpcode >= protocol::kReservedBackendOpcodeFloor)
    {
        MapPacketProcessorResult packetResult;
        packetResult.error = MapPacketProcessorError::UnsupportedPacket;
        return RunPacketResult(std::move(packetResult), subPacket.header.sourceId);
    }

    MapPacketProcessorResult packetResult =
        ProcessMapBackendSubPacket(
            subPacket,
            sessions_,
            supportTicketPersistenceEnabled_);

    if (std::optional<std::uint16_t> gameOpcode = subPacket.GameOpcode();
        gameOpcode.has_value() && *gameOpcode == static_cast<std::uint16_t>(protocol::MapClientOpcode::ActorWorkUpdate))
    {
        const MapSession* session  = sessions_.GetSession(subPacket.header.sourceId);
        bool              answered = !packetResult.clientSends.empty();
        // The battleParameter work-sync is answered with the stat block: the
        // actor state packet plus generalParameter[3..14] and
        // playerWork.isRemainBonusPoint.
        if (!answered && session != nullptr && session->character.has_value() &&
            session->lastActorWorkUpdateName == protocol::map::kCharaBattleParameterName)
        {
            answered = AppendPlayerStatProperties(
                packetResult.clientSends, session->character->id);
        }

        // The empty-page symptoms (journal, map menu) are silent on the wire,
        // so the trace pairs the decoded request with whether it was answered.
        DebugEventsFmt(
            "trace-events action=WORK_SYNC path={} bitfield={} from={} to={} answered={} sessionId={}",
            session != nullptr ? session->lastActorWorkUpdateName : std::string(),
            session != nullptr && session->lastActorWorkUpdateIsBitfield,
            session != nullptr ? session->lastActorWorkUpdateBitFrom : 0,
            session != nullptr ? session->lastActorWorkUpdateBitTo : 0,
            answered,
            subPacket.header.sourceId);
    }

    return RunPacketResult(std::move(packetResult), subPacket.header.sourceId);
}

namespace
{

// Session admission loads every saved hotbar recast into the cooldown map.
// Items keep their own reset, and commands outside the battle registry have no
// native cooldown, so only registered battle commands stay armed.
void keepSavedBattleRecastsOnly(MapSession& session, const BattleCommandRegistry& registry)
{
    for (auto it = session.battleCommandReadyAt.begin(); it != session.battleCommandReadyAt.end();)
    {
        const auto spec = registry.Lookup(it->first);
        if (!spec.has_value() || spec->commandType == BattleCommandType::Item)
        {
            it = session.battleCommandReadyAt.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

} // namespace

MapRuntimeResult MapRuntime::ProcessSessionBegin(const bahamut::ipc::SessionBegin& message, bahamut::ipc::IpcScope scope)
{
    const OperationScope operation(*this);
    if (admissionBarrierEnabled_ && !message.admissionStatus.Valid())
    {
        // A barrier that still holds the character, or a session that holds its
        // grant, admits only through that grant. A delayed normal Begin cannot
        // recreate a writer a Map already closed. Normal admission resumes
        // when World releases the barrier, a different World is heard, or the
        // granted session ends.
        const auto  endEntry = characterEnds_.find(message.sessionId);
        const auto* granted  = sessions_.GetSession(message.sessionId);
        if ((endEntry != characterEnds_.end() && BarrierHoldsCharacter(endEntry->second)) ||
            (granted && granted->admissionStatus.Valid()))
        {
            MapRuntimeResult refused;
            refused.scope       = scope;
            refused.error       = MapRuntimeError::PacketProcessorFailed;
            refused.packetError = MapPacketProcessorError::InvalidPacket;
            return refused;
        }
        characterEnds_.erase(message.sessionId);
    }
    else if (admissionBarrierEnabled_)
    {
        if (!AuthorizeAdmissionTraffic(message.sessionId, message.admissionStatus) ||
            message.admissionStatus.worldRegistrationGeneration != message.worldRegistrationGeneration || !AdmissionWriterOwned())
        {
            MapRuntimeResult refused;
            refused.scope       = scope;
            refused.error       = MapRuntimeError::PacketProcessorFailed;
            refused.packetError = MapPacketProcessorError::InvalidPacket;
            return refused;
        }
        auto& sessionEnd = characterEnds_.at(message.sessionId);
        if (sessionEnd.worldRegistrationGeneration && sessionEnd.worldRegistrationGeneration != message.worldRegistrationGeneration)
        {
            MapRuntimeResult refused;
            refused.scope       = scope;
            refused.error       = MapRuntimeError::PacketProcessorFailed;
            refused.packetError = MapPacketProcessorError::InvalidPacket;
            return refused;
        }
        sessionEnd.worldRegistrationGeneration = message.worldRegistrationGeneration;
        if (!message.requestId.Valid())
        {
            if (sessionEnd.loginConsumed && !sessionEnd.loginEnded && message.isLogin && sessionEnd.initialLogin &&
                sessionEnd.initialLogin->airshipTransfer == message.airshipTransfer && sessionEnd.initialLogin->activeLinkshellCrest == message.activeLinkshellCrest &&
                sessionEnd.initialLogin->sourceAdmissionStatus == message.sourceAdmissionStatus)
            {
                const auto* current = sessions_.GetSession(message.sessionId);
                if (current && current->admissionStatus.incarnation == message.admissionStatus.incarnation && current->admissionStatus.grant == message.admissionStatus.grant &&
                    current->admissionStatus.worldRegistrationGeneration == message.admissionStatus.worldRegistrationGeneration && !current->incomingZoneRequestId.Valid() &&
                    current->incomingZoneAdmissionSucceeded && !current->airshipPendingHeld)
                {
                    MapRuntimeResult duplicate;
                    duplicate.scope = scope;
                    AppendMapBackendSend(duplicate, CaptureMapSessionScope(sessions_, message.sessionId), bahamut::ipc::SessionBeginConfirm{ message.sessionId, 0, message.airshipTransfer, message.requestId, current->admissionStatus, message.sourceAdmissionStatus });
                    return duplicate;
                }
            }
            auto exactLogin                                      = message;
            exactLogin.admissionStatus.mapRegistrationGeneration = 0;
            if (!message.isLogin || sessionEnd.loginEnded ||
                (sessionEnd.initialLogin && bahamut::ipc::ToBytes(*sessionEnd.initialLogin) != bahamut::ipc::ToBytes(exactLogin)))
            {
                MapRuntimeResult refused;
                refused.scope       = scope;
                refused.error       = MapRuntimeError::PacketProcessorFailed;
                refused.packetError = MapPacketProcessorError::InvalidPacket;
                return refused;
            }
            sessionEnd.initialLogin  = exactLogin;
            sessionEnd.loginConsumed = true;
        }
        // The grant now backs a session, so a release no longer revokes it.
        sessionEnd.grantUsed = true;
    }
    if (!Movement().inFlightSessionBegins_.insert(message.sessionId).second)
    {
        MapRuntimeResult held;
        held.scope                    = scope;
        held.error                    = MapRuntimeError::CharacterSaveFailed;
        held.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return held;
    }

    struct AdmissionScope
    {
        std::unordered_set<std::uint32_t>& owners;
        std::uint32_t                      id;

        ~AdmissionScope()
        {
            owners.erase(id);
        }
    } admissionScope{ Movement().inFlightSessionBegins_, message.sessionId };

    if (!message.requestId.Valid())
    {
        if (auto* current = sessions_.GetSession(message.sessionId);
            current && current->freshAirshipReloadStatus &&
            current->admissionStatus.incarnation == message.admissionStatus.incarnation &&
            current->admissionStatus.grant == message.admissionStatus.grant &&
            current->worldRegistrationGeneration == message.worldRegistrationGeneration &&
            (current->airshipPendingHeld || current->incomingZoneAdmissionReloadPending))
        {
            return Movement().RecoverFreshAirshipLogin(message.sessionId);
        }
    }

    if (message.requestId.Valid())
    {
        const auto dropped = Movement().droppedIncomingZoneRequests_.find(message.sessionId);
        if ((dropped != Movement().droppedIncomingZoneRequests_.end() &&
             std::find(dropped->second.begin(), dropped->second.end(), message.requestId) != dropped->second.end()))
        {
            MapRuntimeResult refused;
            refused.scope       = scope;
            refused.error       = MapRuntimeError::PacketProcessorFailed;
            refused.packetError = MapPacketProcessorError::InvalidPacket;
            return refused;
        }
    }
    if (message.requestId.Valid())
    {
        if (auto* current = sessions_.GetSession(message.sessionId);
            current && current->incomingZoneRequestId == message.requestId)
        {
            if (current->incomingZoneAdmissionReloadPending && !current->airshipPendingHeld &&
                current->worldRegistrationGeneration == message.worldRegistrationGeneration &&
                current->incomingZoneRequestContext == message.airshipTransfer && current->airshipBooking &&
                current->airshipBooking->state == AirshipFinancialState::Arrived)
            {
                const auto     generation = current->registrationGeneration;
                MapSessionPlan retry;
                retry.scope  = scope;
                retry.zoneId = current->zoneId;
                if (current->isLogin)
                {
                    retry.action = MapSessionAction::SessionStarted;
                }
                else
                {
                    retry.runtimeIntents.push_back(MapRuntimeIntent::DoTransferZoneIn);
                }
                auto resumed = RunPacketResult(WrapSessionPlan(message.sessionId, std::move(retry)), message.sessionId);
                current      = sessions_.GetSession(message.sessionId);
                if (resumed.error == MapRuntimeError::None && current && current->registrationGeneration == generation &&
                    current->incomingZoneRequestId == message.requestId && !current->airshipPendingHeld)
                {
                    current->incomingZoneAdmissionSucceeded     = true;
                    current->incomingZoneAdmissionReloadPending = false;
                    PrependMapBackendSend(resumed, scope, bahamut::ipc::SessionBeginConfirm{ message.sessionId, 0, message.airshipTransfer, message.requestId, current->admissionStatus, message.sourceAdmissionStatus });
                }
                return resumed;
            }
            MapRuntimeResult duplicate;
            duplicate.scope = scope;
            if (current->worldRegistrationGeneration == message.worldRegistrationGeneration &&
                current->incomingZoneRequestContext == message.airshipTransfer && current->incomingZoneAdmissionSucceeded && !current->airshipPendingHeld)
            {
                AppendMapBackendSend(duplicate, CaptureMapSessionScope(sessions_, message.sessionId), bahamut::ipc::SessionBeginConfirm{ message.sessionId, 0, message.airshipTransfer, message.requestId, current->admissionStatus, message.sourceAdmissionStatus });
            }
            else
            {
                duplicate.error       = MapRuntimeError::PacketProcessorFailed;
                duplicate.packetError = MapPacketProcessorError::InvalidPacket;
            }
            return duplicate;
        }
    }
    // An older login World has superseded leaves no unsaved state to apply; an
    // unreadable owner holds the Begin rather than risk applying it.
    const bool liveOlderSession = sessions_.GetSession(message.sessionId) != nullptr;
    const auto olderOwnership   = liveOlderSession || RetainedSessionEnd(message.sessionId) != nullptr || Movement().dirtyPositionSlots_.contains(message.sessionId)
                                      ? ReadCharacterSessionOwnership(message.sessionId)
                                      : CharacterSessionOwnership::Owned;
    if (olderOwnership == CharacterSessionOwnership::Unavailable)
    {
        MapRuntimeResult held;
        held.scope                    = scope;
        held.error                    = MapRuntimeError::CharacterSaveFailed;
        held.characterRepositoryError = CharacterRepositoryError::QueryFailed;
        return held;
    }
    const bool supersededLiveLogin = liveOlderSession && olderOwnership == CharacterSessionOwnership::Superseded;
    if (!liveOlderSession)
    {
        static_cast<void>(DiscardSupersededCharacterWriters(message.sessionId, olderOwnership));
    }
    if (RetainedSessionEnd(message.sessionId) != nullptr)
    {
        MapRuntimeResult held;
        held.scope                    = scope;
        held.error                    = MapRuntimeError::CharacterSaveFailed;
        held.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return held;
    }
    // Replacement must retain the session that owns an unknown transfer transaction.
    if (const auto* current = sessions_.GetSession(message.sessionId);
        current && current->airshipTravel && current->airshipTravel->transaction)
    {
        MapRuntimeResult held;
        held.scope                    = scope;
        held.error                    = MapRuntimeError::CharacterSaveFailed;
        held.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return held;
    }
    bool retainGuildleve = false;
    if (auto* reservation = sessions_.GetSession(message.sessionId))
    {
        reservation->guildleveAdmissionReserved = HasGuildleveReservation(*reservation, CurrentMillisecondsUtc());
        reservation->guildleveAdmissionOwnsRun  = std::any_of(reservation->contentAreas.begin(), reservation->contentAreas.end(), [](const auto& area)
                                                              {
                                                                 return area.guildleveId != 0 && !area.isFinished && area.guildleveOwnerRemoved && !area.participants.empty();
                                                              });
        retainGuildleve                         = reservation->guildleveAdmissionReserved || reservation->guildleveAdmissionOwnsRun;
    }
    // The replacement settles what an older login left here before it loads.
    std::optional<SuspendCharacterSessionOwnership> replacementSettle;
    replacementSettle.emplace();
    const auto* current = sessions_.GetSession(message.sessionId);
    if (outerGenericVars_ || (current && (current->bazaarPurchaseSaving || current->foodUseSaving || current->craftingFacilitySaving || current->resourceMedicineSaving || (current->tonicMedicineSaving || current->friendlyProtectMedicineSaving || current->cleanseMedicineSaving) || current->materiaConversionSaving || current->guildleveTerminalSaving || current->guildleveInteractionSaving || current->localGuildleveSaving || current->guildleveGatherSaving || current->questOutcomeSaving)) ||
        !Inventory().SettleResourceMedicineForAdmission(current ? current->ActorId() : message.sessionId) || !Inventory().RecoverSynthesis(message.sessionId) || !SettleNormalLootForAdmission(message.sessionId) ||
        !Inventory().SettleMateriaConversionForAdmission(message.sessionId))
    {
        MapRuntimeResult held;
        held.scope                    = scope;
        held.error                    = MapRuntimeError::CharacterSaveFailed;
        held.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return held;
    }
    MapRuntimeResult foodReload;
    foodReload.scope = scope;
    if (!Inventory().ReloadFoodUse(foodReload, message.sessionId))
    {
        foodReload.error                    = MapRuntimeError::CharacterSaveFailed;
        foodReload.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return foodReload;
    }
    const auto localDefinitions = luaRuntime_ ? luaRuntime_->LocalGuildleveDefinitions() : std::vector<MapLuaLocalGuildleveEntry>{};
    if (!localDefinitions.empty() && !CloseLocalGuildleveCraftsForAdmission(message.sessionId))
    {
        MapRuntimeResult held;
        held.scope                    = scope;
        held.error                    = MapRuntimeError::CharacterSaveFailed;
        held.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return held;
    }
    MapRuntimeResult tradeTeardown;
    tradeTeardown.scope = scope;
    std::vector<bahamut::ipc::TradeCancel> terminalTradeCancels;
    std::vector<protocol::SubPacket>       tradeSends;
    std::vector<EndingOwnerParticipants>   endingOwners;
    // The replacement loads its timers before the replaced session's teardown saves any.
    std::vector<std::pair<std::uint8_t, std::uint32_t>> replacedLockouts;
    const MapSessionEndCallback                         beforeSessionReplace =
        [this, supersededLiveLogin, &tradeTeardown, &tradeSends, &terminalTradeCancels, &endingOwners, &replacedLockouts](MapSession& session)
    {
        const auto teardownScope = session.ipcScope;
        RemoveBehestParticipant(session);
        LogSessionEndLiveContentAreas(session);
        if (session.guildleveAdmissionReserved || session.guildleveAdmissionOwnsRun)
        {
            ClearLuaEventCoroutineWaitsForSuspension(session, "session-replaced");
            DespawnInPlaceContentActors(session);
        }
        else
        {
            ClearLuaEventCoroutineWaits(session, "session-replaced");
            if (session.contentParticipation.has_value())
            {
                DetachContentParticipation(session, "session-replaced");
            }
            CollectEndingOwnerParticipants(session, endingOwners);
            // A participant detached in place keeps no actor of the ending owner's live areas.
            for (const MapContentAreaState& area : session.contentAreas)
            {
                if (!area.isFinished)
                {
                    RemoveContentAreaActorsFromOtherStreams(area, session.sessionId);
                }
            }
            replacedLockouts = CloseNormalSessionContent(session);
        }
        if (session.activeTradeTransaction.has_value())
        {
            const MapTradeTransactionState original = *session.activeTradeTransaction;
            EventRuntimeResult             canceled = Inventory().CancelTradeTransaction(session.sessionId);
            tradeTeardown.scopedClientSends.push_back({ teardownScope, canceled.clientSends });
            tradeSends.insert(tradeSends.end(), std::make_move_iterator(canceled.clientSends.begin()), std::make_move_iterator(canceled.clientSends.end()));
            MapSession* peer = sessions_.GetSession(original.otherTraderActorId);
            if (peer != nullptr && peer->activeTradeTransaction.has_value() &&
                peer->activeTradeTransaction->relationGroupId == original.relationGroupId &&
                peer->activeTradeTransaction->otherTraderActorId == session.ActorId())
            {
                EventRuntimeResult peerCanceled = Inventory().CancelTradeTransaction(peer->sessionId);
                AppendPendingSessionSends(peer->sessionId, std::move(peerCanceled.clientSends));
            }
            if (original.relationGroupId != 0 && !session.activeTradeTransaction.has_value())
            {
                const bahamut::ipc::TradeCancel cancel{ session.sessionId, original.relationGroupId };
                AppendMapBackendSend(tradeTeardown, teardownScope, cancel);
                tradeTeardown.scopedTerminalTradeCancels.push_back({ teardownScope, cancel });
                terminalTradeCancels.push_back(cancel);
            }
        }
        ReconcilePartyBonus(session, true, session.sessionId);
        RemovePlayerFromAllKnowers(session.ActorId());
        // Its unsaved placement is lost, never applied; airship-held placement keeps its travel owner.
        if (supersededLiveLogin && !Movement().AirshipPositionFenced(session.character->id))
        {
            Movement().dirtyPositionSlots_.erase(session.character->id);
        }
        Movement().ReleaseAirshipPositionFence(session.character->id, session.registrationGeneration);
        Movement().DropQueuedZoneRequests(session.sessionId, session.registrationGeneration);
    };
    // The older expectation stays until the replacement's own load applies.
    replacementSettle.reset();
    MapSessionPlan plan = sessions_.ApplySessionBegin(
        message, zoneRegistry_, beforeSessionReplace, scope);
    const auto* admission          = sessions_.GetSession(message.sessionId);
    const auto  admittedGeneration = plan.Succeeded() && admission ? admission->registrationGeneration : 0;
    if (plan.Succeeded() && admission != nullptr)
    {
        // Before the fresh-airship and landing returns below, so every admitted session is filtered.
        keepSavedBattleRecastsOnly(*sessions_.GetSession(message.sessionId), battleCommandRegistry_);
        for (const auto& [slot, endpoint] : replacedLockouts)
        {
            auto* replacement = sessions_.GetSession(message.sessionId);
            if (replacement->character)
            {
                std::uint32_t& value = replacement->character->timers.values[slot];
                value                = std::max(value, endpoint);
            }
        }
    }
    if (plan.Succeeded())
    {
        const auto* admitted = sessions_.GetSession(message.sessionId);
        // Check pending placement before runtime application or zone-in can persist it.
        if (admitted && admitted->airshipPendingHeld)
        {
            Movement().InstallAirshipPositionFence(
                admitted->character->id,
                admitted->registrationGeneration,
                admitted->airshipTravel ? admitted->airshipTravel->context : bahamut::ipc::AirshipTransferContext{});
        }
    }
    if (plan.Succeeded() && admissionBarrierEnabled_ && message.isLogin && !message.requestId.Valid() &&
        !bahamut::ipc::HasAirshipTransferContext(message.airshipTransfer))
    {
        auto* pending = sessions_.GetSession(message.sessionId);
        if (pending && pending->airshipPendingHeld)
        {
            pending->freshAirshipReloadStatus           = pending->admissionStatus;
            pending->incomingZoneAdmissionReloadPending = true;
            return Movement().RecoverFreshAirshipLogin(message.sessionId);
        }
    }
    if (plan.Succeeded() && message.isLogin && message.requestId.Valid() &&
        bahamut::ipc::HasAirshipTransferContext(message.airshipTransfer))
    {
        auto* landing = sessions_.GetSession(message.sessionId);
        if (landing && landing->airshipPendingHeld &&
            Movement().AcceptAirshipLanding(message.sessionId, landing->zoneId) != MapRuntimeMovement::AirshipLandingResult::Accepted)
        {
            // A replanned arrival is saved and applied. The reload retry plans
            // the zone-in again from that placement.
            landing = sessions_.GetSession(message.sessionId);
            if (landing && landing->registrationGeneration == admittedGeneration)
            {
                landing->incomingZoneAdmissionReloadPending = true;
            }
            MapRuntimeResult held;
            held.scope                    = scope;
            held.error                    = MapRuntimeError::CharacterSaveFailed;
            held.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
            return held;
        }
    }
    for (EndingOwnerParticipants& ending : endingOwners)
    {
        ReturnContentParticipants(
            ending.ownerSessionId,
            ending.ownerRegistrationGeneration,
            ending.contentAreaId,
            std::move(ending.participants),
            "owner-session-replaced");
    }
    if (MapSession* session = sessions_.GetSession(message.sessionId); session != nullptr)
    {
        if (plan.Succeeded() && retainGuildleve)
        {
            RebindGuildleveReservation(*session);
        }
        RefreshBonusPointPolicy(*session);
    }
    AppendMapScopedBackendSends(plan, tradeTeardown);
    plan.backendSends.insert(plan.backendSends.end(), std::make_move_iterator(tradeTeardown.backendSends.begin()), std::make_move_iterator(tradeTeardown.backendSends.end()));
    if (scope.kind != bahamut::ipc::MessageScope::Session)
    {
        plan.clientSends.insert(plan.clientSends.end(), std::make_move_iterator(tradeSends.begin()), std::make_move_iterator(tradeSends.end()));
    }
    RefreshLuaPlayersInWorld();
    auto result                       = RunPacketResult(WrapSessionPlan(message.sessionId, std::move(plan)), message.sessionId);
    result.scopedClientSends          = std::move(tradeTeardown.scopedClientSends);
    result.scopedTerminalTradeCancels = std::move(tradeTeardown.scopedTerminalTradeCancels);
    result.terminalTradeCancels.insert(result.terminalTradeCancels.end(), terminalTradeCancels.begin(), terminalTradeCancels.end());
    auto* admitted = sessions_.GetSession(message.sessionId);
    if (admitted && admitted->registrationGeneration == admittedGeneration && message.requestId.Valid() &&
        admitted->incomingZoneRequestId == message.requestId && result.error != MapRuntimeError::None &&
        admitted->airshipTravel && admitted->airshipTravel->phase == MapAirshipTravelPhase::Landing &&
        admitted->airshipTravel->transaction && admitted->airshipTravel->context == message.airshipTransfer)
    {
        admitted->incomingZoneAdmissionReloadPending = true;
    }
    if (result.error == MapRuntimeError::None && admittedGeneration != 0 && admitted &&
        admitted->registrationGeneration == admittedGeneration && admitted->incomingZoneRequestId == message.requestId &&
        !admitted->airshipPendingHeld)
    {
        admitted->incomingZoneAdmissionSucceeded = true;
        PrependMapBackendSend(result, scope, bahamut::ipc::SessionBeginConfirm{ message.sessionId, 0, message.airshipTransfer, message.requestId, admitted->admissionStatus, message.sourceAdmissionStatus });
    }
    return result;
}

MapRuntimeResult MapRuntime::ProcessSessionEnd(const bahamut::ipc::SessionEnd& message, bahamut::ipc::IpcScope scope)
{
    const OperationScope operation(*this);
    const MapSession*    live = sessions_.GetSession(message.sessionId);
    // A newer login rejects every retained save, so this End confirms that no writer remains.
    if (live == nullptr)
    {
        static_cast<void>(DiscardSupersededCharacterWriters(message.sessionId));
    }
    else if (characterSessionOwnershipEnabled_ && message.worldRegistrationGeneration < live->worldRegistrationGeneration &&
             RetainedSessionEnd(message.sessionId) == nullptr && ReadCharacterSessionOwnership(message.sessionId) == CharacterSessionOwnership::Owned)
    {
        // The live session loaded the current key, so the older registration has no writer here.
        MapSessionPlan plan;
        plan.scope                       = scope;
        plan.action                      = MapSessionAction::SendSessionEndConfirm;
        plan.send                        = bahamut::ipc::SessionEndConfirm{ message.sessionId, 0, message.destination.destinationZoneId, message.worldRegistrationGeneration, message.airshipTransfer, message.requestId, message.admissionStatus, message.destinationAdmissionStatus };
        MapPacketProcessorResult wrapped = WrapSessionPlan(message.sessionId, std::move(plan));
        MapRuntimeResult         absent;
        absent.scope              = scope;
        absent.scope              = scope;
        absent.scopedBackendSends = std::move(wrapped.scopedBackendSends);
        absent.events             = std::move(wrapped.events);
        absent.backendSends       = std::move(wrapped.backendSends);
        return absent;
    }
    MapRuntimeResult result = ProcessSessionEndOnce(message, scope);
    if (result.error != MapRuntimeError::CharacterSaveFailed || sessions_.GetSession(message.sessionId) != nullptr ||
        !DiscardSupersededCharacterWriters(message.sessionId))
    {
        return result;
    }
    // The failed pass already tore the session down; keep what its failure would have sent.
    MapRuntimeResult confirmed = ProcessSessionEndOnce(message, scope);
    confirmed.clientSends.insert(confirmed.clientSends.begin(), std::make_move_iterator(result.clientSends.begin()), std::make_move_iterator(result.clientSends.end()));
    confirmed.scopedTerminalTradeCancels.insert(confirmed.scopedTerminalTradeCancels.begin(), result.scopedTerminalTradeCancels.begin(), result.scopedTerminalTradeCancels.end());
    confirmed.terminalTradeCancels.insert(confirmed.terminalTradeCancels.begin(), result.terminalTradeCancels.begin(), result.terminalTradeCancels.end());
    return confirmed;
}

bool MapRuntime::DiscardSupersededCharacterWriters(std::uint32_t characterId)
{
    return DiscardSupersededCharacterWriters(characterId, std::nullopt);
}

bool MapRuntime::DiscardSupersededCharacterWriters(std::uint32_t characterId, std::optional<CharacterSessionOwnership> known)
{
    // An airship-held End stays with its travel owner; its saves still check session ownership.
    const auto* retained       = RetainedSessionEnd(characterId);
    const bool  discardEnd     = retained != nullptr && !retained->saving && !retained->requiresFence;
    const bool  discardPending = Movement().dirtyPositionSlots_.contains(characterId) && !Movement().AirshipPositionFenced(characterId);
    if ((!discardEnd && !discardPending) || (known ? *known : ReadCharacterSessionOwnership(characterId)) != CharacterSessionOwnership::Superseded)
    {
        return false;
    }
    ShowWarningFmt(
        "character session: discarded superseded writers characterId={} retainedEnd={} pendingPosition={}",
        characterId,
        discardEnd,
        discardPending);
    if (discardEnd)
    {
        ReleaseRetainedSessionEnd(characterId);
    }
    if (discardPending)
    {
        Movement().dirtyPositionSlots_.erase(characterId);
    }
    return true;
}

MapRuntimeResult MapRuntime::ProcessSessionEndOnce(const bahamut::ipc::SessionEnd& message, bahamut::ipc::IpcScope scope)
{
    const OperationScope operation(*this);
    const auto           endEntry     = characterEnds_.find(message.sessionId);
    const bool           barrierDrain = admissionBarrierEnabled_ && endEntry != characterEnds_.end() && endEntry->second.draining;
    const auto*          granted      = sessions_.GetSession(message.sessionId);
    // Only a drain or a session admitted through the barrier follows the barrier's End rules.
    const bool barrierBound = barrierDrain || (admissionBarrierEnabled_ && granted && granted->admissionStatus.Valid());
    if (admissionBarrierEnabled_ && !barrierDrain &&
        (!AuthorizeAdmissionTraffic(message.sessionId, message.admissionStatus) ||
         (message.admissionStatus.Valid() && message.admissionStatus.worldRegistrationGeneration != message.worldRegistrationGeneration)))
    {
        MapRuntimeResult refused;
        refused.scope       = scope;
        refused.error       = MapRuntimeError::PacketProcessorFailed;
        refused.packetError = MapPacketProcessorError::InvalidPacket;
        return refused;
    }
    // Admission callbacks can reenter End before the outer Begin installs its writer.
    if (Movement().inFlightSessionBegins_.contains(message.sessionId))
    {
        MapRuntimeResult held;
        held.scope                    = scope;
        held.error                    = MapRuntimeError::CharacterSaveFailed;
        held.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return held;
    }
    const auto* incoming            = sessions_.GetSession(message.sessionId);
    const bool  unconfirmedIncoming = incoming && message.admissionStatus.mapRegistrationGeneration == 0 &&
                                      incoming->admissionStatus.incarnation == message.admissionStatus.incarnation && incoming->admissionStatus.grant == message.admissionStatus.grant &&
                                      incoming->admissionStatus.worldRegistrationGeneration == message.admissionStatus.worldRegistrationGeneration &&
                                      incoming->incomingZoneRequestId == message.requestId && incoming->incomingZoneRequestContext == message.airshipTransfer;
    if (admissionBarrierEnabled_ && incoming && incoming->admissionStatus != message.admissionStatus && !unconfirmedIncoming)
    {
        MapRuntimeResult refused;
        refused.scope       = scope;
        refused.error       = MapRuntimeError::PacketProcessorFailed;
        refused.packetError = MapPacketProcessorError::InvalidPacket;
        return refused;
    }
    if (incoming && incoming->worldRegistrationGeneration == message.worldRegistrationGeneration &&
        !IsAirshipSessionEndAuthorized(*incoming, message))
    {
        MapRuntimeResult refused;
        refused.scope       = scope;
        refused.error       = MapRuntimeError::PacketProcessorFailed;
        refused.packetError = MapPacketProcessorError::InvalidPacket;
        return refused;
    }
    // An End for the granted login ends its initial Begin even when the
    // session never loaded, so a delayed exact Begin cannot recreate the writer.
    if (admissionBarrierEnabled_ && endEntry != characterEnds_.end() && (incoming || message.admissionStatus.Valid()))
    {
        endEntry->second.loginEnded = true;
    }
    if (barrierBound && incoming &&
        (incoming->allSaintsWakeInventorySaving || incoming->allSaintsWakeInventoryUnknown || incoming->guildleveRewardSaving ||
         incoming->questOutcomeReload || incoming->pendingRetainerTransfer))
    {
        MapRuntimeResult held;
        held.scope                    = scope;
        held.error                    = MapRuntimeError::CharacterSaveFailed;
        held.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return held;
    }
    if (barrierBound && std::any_of(allSaintsWakeClaims_.begin(), allSaintsWakeClaims_.end(), [&](const auto& entry)
                                    {
                                        const auto& claim = entry.second;
                                        return claim.request.characterId == message.sessionId && (claim.before || claim.after || claim.resultCode == InventorySaveResult::Unknown);
                                    }))
    {
        MapRuntimeResult held;
        held.scope                    = scope;
        held.error                    = MapRuntimeError::CharacterSaveFailed;
        held.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return held;
    }
    // A held outgoing End may be dropped before its exact source writer is erased.
    if (incoming && message.requestId.Valid())
    {
        const auto dropped = Movement().droppedIncomingZoneRequests_.find(message.sessionId);
        if (dropped != Movement().droppedIncomingZoneRequests_.end() &&
            std::find(dropped->second.begin(), dropped->second.end(), message.requestId) != dropped->second.end() &&
            incoming->incomingZoneRequestId != message.requestId &&
            std::none_of(Movement().zoneRequestOwners_.begin(), Movement().zoneRequestOwners_.end(), [&](const auto& owner)
                         {
                             return owner.sent && owner.request.sessionId == message.sessionId && owner.request.requestId == message.requestId &&
                                    owner.request.sessionGeneration == incoming->registrationGeneration &&
                                    owner.request.worldRegistrationGeneration == incoming->worldRegistrationGeneration &&
                                    owner.request.worldRegistrationGeneration == message.worldRegistrationGeneration &&
                                    owner.request.airshipTransfer == message.airshipTransfer &&
                                    bahamut::ipc::ToBytes(owner.request.destination) == bahamut::ipc::ToBytes(message.destination);
                         }))
        {
            MapRuntimeResult refused;
            refused.scope       = scope;
            refused.error       = MapRuntimeError::PacketProcessorFailed;
            refused.packetError = MapPacketProcessorError::InvalidPacket;
            return refused;
        }
    }
    if ((!incoming || incoming->worldRegistrationGeneration == message.worldRegistrationGeneration))
    {
        auto&      dropped     = Movement().droppedIncomingZoneRequests_[message.sessionId];
        const auto dropRequest = [&](const bahamut::ipc::ZoneRequestId& id)
        {
            if (id.Valid() && std::find(dropped.begin(), dropped.end(), id) == dropped.end())
            {
                dropped.push_back(id);
            }
        };
        dropRequest(message.requestId);
        if (incoming)
        {
            dropRequest(incoming->incomingZoneRequestId);
        }
    }
    if (auto* retained = RetainedSessionEnd(message.sessionId))
    {
        const auto& owner = retained->message;
        if (bahamut::ipc::ToBytesWithHeader(owner) != bahamut::ipc::ToBytesWithHeader(message) ||
            (scope.kind == bahamut::ipc::MessageScope::Session && retained->scope != scope))
        {
            MapRuntimeResult refused;
            refused.scope       = scope;
            refused.error       = MapRuntimeError::PacketProcessorFailed;
            refused.packetError = MapPacketProcessorError::InvalidPacket;
            return refused;
        }
        if (retained->saving || !retained->plan || outerGenericVars_)
        {
            MapRuntimeResult held;
            held.scope                    = scope;
            held.error                    = MapRuntimeError::CharacterSaveFailed;
            held.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
            return held;
        }
        retained->saving = true;
        auto result      = RunPacketResult(WrapSessionPlan(message.sessionId, *retained->plan), message.sessionId);
        if (result.error == MapRuntimeError::None)
        {
            ReleaseRetainedSessionEnd(message.sessionId);
        }
        else
        {
            RetainedSessionEnd(message.sessionId)->saving = false;
        }
        return result;
    }
    const MapSession* current = sessions_.GetSession(message.sessionId);
    if (current != nullptr && current->isClientless)
    {
        // A trust has no character row; it never takes the persisting session-end path.
        RemoveTrustSession(message.sessionId);
        MapRuntimeResult removed;
        removed.scope = scope;
        return removed;
    }
    if (current == nullptr)
    {
        const bool  airshipEnd   = bahamut::ipc::HasAirshipTransferContext(message.airshipTransfer);
        const auto  matchingSent = std::find_if(Movement().zoneRequestOwners_.begin(), Movement().zoneRequestOwners_.end(), [&](const auto& owner)
                                                {
                                                   return owner.sent && owner.request.sessionId == message.sessionId && owner.request.requestId == message.requestId &&
                                                          owner.request.worldRegistrationGeneration == message.worldRegistrationGeneration &&
                                                          owner.request.airshipTransfer == message.airshipTransfer &&
                                                          bahamut::ipc::ToBytes(owner.request.destination) == bahamut::ipc::ToBytes(message.destination);
                                                });
        const auto* ignoredSent  = matchingSent == Movement().zoneRequestOwners_.end() ? nullptr : &matchingSent->request;
        if (sessions_.FindSessionByCharacterId(message.sessionId) != nullptr || outerGenericVars_ ||
            (airshipEnd && (Movement().AirshipPositionFenced(message.sessionId) || Movement().dirtyPositionSlots_.contains(message.sessionId) ||
                            Movement().HasQueuedZoneRequest(message.sessionId, 0, {}, ignoredSent))) ||
            !Inventory().SettleResourceMedicineForAdmission(message.sessionId))
        {
            MapRuntimeResult held;
            held.scope                    = scope;
            held.error                    = MapRuntimeError::CharacterSaveFailed;
            held.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
            return held;
        }
        if (!airshipEnd)
        {
            // A slot here is a failed session-end save, which must reach the
            // database before this End confirms. Only a slot recorded under a
            // newer World registration is left alone; unknown (0) persists.
            if (const auto slot = Movement().dirtyPositionSlots_.find(message.sessionId); slot != Movement().dirtyPositionSlots_.end() &&
                                                                                          (slot->second.worldRegistrationGeneration == 0 ||
                                                                                           slot->second.worldRegistrationGeneration <= message.worldRegistrationGeneration))
            {
                const CharacterSaveResult saved = Movement().SavePendingPosition(message.sessionId, slot->second, PositionSaveRouting::SessionEnd);
                if (!saved.Succeeded())
                {
                    MapRuntimeResult held;
                    held.scope                    = scope;
                    held.error                    = MapRuntimeError::CharacterSaveFailed;
                    held.characterRepositoryError = saved.error;
                    return held;
                }
                Movement().dirtyPositionSlots_.erase(slot);
            }
            players_.RemovePlayer(message.sessionId);
            RemovePlayerFromAllKnowers(message.sessionId);
            pendingSessionSendScopes_.erase(message.sessionId);
            pendingSessionSends_.erase(message.sessionId);
            pendingSessionBackendScopes_.erase(message.sessionId);
            pendingSessionScopedBackendSends_.erase(message.sessionId);

            std::erase_if(Movement().zoneRequestOwners_, [&](const auto& owner)
                          {
                              return !owner.sent && owner.request.sessionId == message.sessionId;
                          });
            zoneInCompleteReestablishedArrivalCount_.erase(message.sessionId);
        }
        MapPacketProcessorResult notHeld = WrapSessionPlan(message.sessionId, sessions_.ApplySessionEnd(message, {}, scope));
        MapRuntimeResult         released;
        released.scope              = scope;
        released.scope              = notHeld.scope;
        released.scopedBackendSends = std::move(notHeld.scopedBackendSends);
        released.events             = std::move(notHeld.events);
        released.backendSends       = std::move(notHeld.backendSends);
        return released;
    }
    // Authorize before any settlement can change the retained owner.
    if (current->worldRegistrationGeneration == message.worldRegistrationGeneration &&
        !IsAirshipSessionEndAuthorized(*current, message))
    {
        MapRuntimeResult refused;
        refused.scope       = scope;
        refused.error       = MapRuntimeError::PacketProcessorFailed;
        refused.packetError = MapPacketProcessorError::InvalidPacket;
        return refused;
    }
    if (current->worldRegistrationGeneration == message.worldRegistrationGeneration &&
        current->airshipTravel && current->airshipTravel->transaction)
    {
        MapRuntimeResult held;
        held.scope                    = scope;
        held.error                    = MapRuntimeError::CharacterSaveFailed;
        held.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return held;
    }
    if (current && current->worldRegistrationGeneration == message.worldRegistrationGeneration &&
        !Inventory().SettleResourceMedicineForAdmission(current ? current->ActorId() : message.sessionId))
    {
        MapRuntimeResult held;
        held.scope                    = scope;
        held.error                    = MapRuntimeError::CharacterSaveFailed;
        held.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return held;
    }
    if ((outerGenericVars_ || (current && (current->bazaarPurchaseSaving || current->foodUseSaving || current->craftingFacilitySaving || current->resourceMedicineSaving || (current->tonicMedicineSaving || current->friendlyProtectMedicineSaving || current->cleanseMedicineSaving) || current->materiaConversionSaving || current->guildleveTerminalSaving || current->guildleveInteractionSaving || current->localGuildleveSaving || current->guildleveGatherSaving || current->questOutcomeSaving))) && current != nullptr &&
        current->worldRegistrationGeneration == message.worldRegistrationGeneration)
    {
        MapRuntimeResult held;
        held.scope                    = scope;
        held.error                    = MapRuntimeError::CharacterSaveFailed;
        held.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return held;
    }
    MapRuntimeResult tradeTeardown;
    tradeTeardown.scope = scope;
    std::vector<bahamut::ipc::TradeCancel> terminalTradeCancels;
    std::vector<protocol::SubPacket>       tradeSends;
    std::vector<EndingOwnerParticipants>   endingOwners;
    const MapSessionEndCallback            beforeSessionErase =
        [this, &message, &tradeTeardown, &tradeSends, &terminalTradeCancels, &endingOwners](MapSession& session)
    {
        const auto teardownScope = session.ipcScope;
        ClearNativeCombo(*this, session, tradeSends);
        RemoveBehestParticipant(session);
        LogSessionEndLiveContentAreas(session);
        const bool ownsRun = std::any_of(session.contentAreas.begin(), session.contentAreas.end(), [](const auto& area)
                                         {
                                             return area.guildleveId != 0 && !area.isFinished && area.guildleveOwnerRemoved && !area.participants.empty();
                                         });
        if (message.destination.destinationZoneId == 0 && (ownsRun || HasGuildleveReservation(session, CurrentMillisecondsUtc())))
        {
            ClearLuaEventCoroutineWaitsForSuspension(session, "session-end");
            DespawnInPlaceContentActors(session);
            session.guildleveSessionSuspended = true;
            session.isLinkDead                = true;
            session.loginReady                = false;
            session.zoneInComplete            = false;
        }
        else
        {
            ClearLuaEventCoroutineWaits(session, "session-end");
            session.guildleveSessionSuspended = false;
            if (session.contentParticipation.has_value())
            {
                DetachContentParticipation(session, "session-end");
            }
            CollectEndingOwnerParticipants(session, endingOwners);
            // A participant detached in place keeps no actor of the ending owner's live areas.
            for (const MapContentAreaState& area : session.contentAreas)
            {
                if (!area.isFinished)
                {
                    RemoveContentAreaActorsFromOtherStreams(area, session.sessionId);
                }
            }
            CloseNormalSessionContent(session);
        }
        if (session.activeTradeTransaction.has_value())
        {
            const MapTradeTransactionState original = *session.activeTradeTransaction;
            EventRuntimeResult             canceled = Inventory().CancelTradeTransaction(session.sessionId);
            tradeSends.insert(tradeSends.end(), std::make_move_iterator(canceled.clientSends.begin()), std::make_move_iterator(canceled.clientSends.end()));
            MapSession* peer = sessions_.GetSession(original.otherTraderActorId);
            if (peer != nullptr && peer->activeTradeTransaction.has_value() &&
                peer->activeTradeTransaction->relationGroupId == original.relationGroupId &&
                peer->activeTradeTransaction->otherTraderActorId == session.ActorId())
            {
                EventRuntimeResult peerCanceled = Inventory().CancelTradeTransaction(peer->sessionId);
                AppendPendingSessionSends(peer->sessionId, std::move(peerCanceled.clientSends));
            }
            if (original.relationGroupId != 0 && !session.activeTradeTransaction.has_value())
            {
                const bahamut::ipc::TradeCancel cancel{ session.sessionId, original.relationGroupId };
                AppendMapBackendSend(tradeTeardown, teardownScope, cancel);
                tradeTeardown.scopedTerminalTradeCancels.push_back({ teardownScope, cancel });
                terminalTradeCancels.push_back(cancel);
            }
        }
        // The remaining local members stop counting the departing session.
        ReconcilePartyBonus(session, true, session.sessionId);
        Movement().DropQueuedZoneRequests(session.sessionId, session.registrationGeneration);
    };

    std::optional<TonicStatusValidationSnapshot> tonicValidationSnapshot;
    current = sessions_.GetSession(message.sessionId);
    if (current && current->worldRegistrationGeneration == message.worldRegistrationGeneration &&
        !Inventory().PrepareTonicStatusValidationSnapshot(message.sessionId, tonicValidationSnapshot))
    {
        MapRuntimeResult held;
        held.scope                    = scope;
        held.error                    = MapRuntimeError::CharacterSaveFailed;
        held.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return held;
    }
    current                     = sessions_.GetSession(message.sessionId);
    const bool retainAirshipEnd = current && current->character &&
                                  current->worldRegistrationGeneration == message.worldRegistrationGeneration &&
                                  Movement().AirshipPositionFenced(current->character->id);
    if (retainAirshipEnd)
    {
        const auto& fence              = Movement().airshipPositionFences_.at(current->character->id);
        const bool  initialReloadClose = current->freshAirshipReloadStatus && current->airshipTravel &&
                                         !current->airshipTravel->transaction && fence.owner == current->airshipTravel->context &&
                                         message.destination.destinationZoneId == 0 && !message.requestId.Valid() &&
                                         !bahamut::ipc::HasAirshipTransferContext(message.airshipTransfer);
        if (fence.registrationGeneration != current->registrationGeneration || (fence.owner != message.airshipTransfer && !initialReloadClose) ||
            (current->airshipTravel && current->airshipTravel->transaction))
        {
            MapRuntimeResult held;
            held.scope                    = scope;
            held.error                    = MapRuntimeError::CharacterSaveFailed;
            held.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
            return held;
        }
        RetainedAirshipSessionEnd retained{ message, current->registrationGeneration, fence.owner };
        retained.scope = scope.kind == bahamut::ipc::MessageScope::Session ? scope : current->ipcScope;
        owedSessionEnds_[message.sessionId].retained.emplace(std::move(retained));
    }
    const bool retainGenericEnd = barrierBound && current &&
                                  current->worldRegistrationGeneration == message.worldRegistrationGeneration;
    if (retainGenericEnd && !retainAirshipEnd)
    {
        RetainedAirshipSessionEnd retained{ message, current->registrationGeneration };
        retained.scope         = scope.kind == bahamut::ipc::MessageScope::Session ? scope : current->ipcScope;
        retained.requiresFence = false;
        auto& owedRetained     = owedSessionEnds_[message.sessionId].retained;
        if (!owedRetained)
        {
            owedRetained.emplace(std::move(retained));
        }
    }
    MapSessionPlan plan = sessions_.ApplySessionEnd(message, beforeSessionErase, scope);
    if (plan.Succeeded() && plan.action == MapSessionAction::SendSessionEndConfirm)
    {
        // The removals precede the confirm in the same publication, while World still
        // holds the leader's party.
        // Removals queued earlier for this leader come first, then those of the trusts torn
        // down now. The leader session is gone once the plan runs, so the publication
        // accepts a TrustRemove for an absent leader (see IpcClient::SendProcessedResult).
        std::vector<bahamut::ipc::TrustRemove> removals;
        if (const auto queued = pendingSessionScopedBackendSends_.find(message.sessionId); queued != pendingSessionScopedBackendSends_.end())
        {
            std::erase_if(queued->second, [&](const bahamut::ipc::IpcEnvelope& envelope)
                          {
                              const auto* queuedRemoval = std::get_if<bahamut::ipc::TrustRemove>(&envelope.message);
                              if (queuedRemoval == nullptr || queuedRemoval->leaderSessionId != message.sessionId)
                              {
                                  return false;
                              }
                              if (envelope.scope == plan.scope)
                              {
                                  removals.push_back(*queuedRemoval);
                              }
                              return true;
                          });
        }
        for (const bahamut::ipc::TrustRemove& removal : DespawnTrustsOfEndingLeader(message.sessionId))
        {
            removals.push_back(removal);
        }
        std::vector<std::uint32_t> removedTrusts;
        for (const bahamut::ipc::TrustRemove& removal : removals)
        {
            if (std::find(removedTrusts.begin(), removedTrusts.end(), removal.trustActorId) == removedTrusts.end())
            {
                removedTrusts.push_back(removal.trustActorId);
                AppendMapBackendSend(plan, plan.scope, removal);
            }
        }
    }
    if (retainAirshipEnd || retainGenericEnd)
    {
        auto& retained = *RetainedSessionEnd(message.sessionId);
        if (plan.Succeeded() && plan.action == MapSessionAction::SendSessionEndConfirm)
        {
            plan.tonicStatusValidationSnapshot = tonicValidationSnapshot;
            retained.plan                      = plan;
            if (plan.persistenceCharacter && plan.playTimeLastUpdateSeconds)
            {
                retained.playTime = AddElapsedPlayTime(plan.persistenceCharacter->playTime,
                                                       *plan.playTimeLastUpdateSeconds,
                                                       CurrentSecondsUtc());
            }
        }
        else
        {
            // Without a plan there is nothing to retry; a planless record would hold Begin and every later End.
            ReleaseRetainedSessionEnd(message.sessionId);
        }
    }
    if (auto* held = sessions_.GetSession(message.sessionId); held && held->guildleveSessionSuspended)
    {
        if (const auto* shared = ResolveParticipantArea(*held, false))
        {
            if (auto* owner = sessions_.GetSession(shared->ownerSessionId))
            {
                if (auto* area = FindContentArea(*owner, shared->contentAreaId))
                {
                    TickGuildleveParticipants(*owner, *area, CurrentMillisecondsUtc());
                }
            }
        }
        for (auto& area : held->contentAreas)
        {
            if (!area.isFinished && area.guildleveId != 0)
            {
                TickGuildleveParticipants(*held, area, CurrentMillisecondsUtc());
            }
        }
    }
    for (EndingOwnerParticipants& ending : endingOwners)
    {
        ReturnContentParticipants(
            ending.ownerSessionId,
            ending.ownerRegistrationGeneration,
            ending.contentAreaId,
            std::move(ending.participants),
            "owner-session-end");
    }
    if (plan.Succeeded() && plan.action == MapSessionAction::SendSessionEndConfirm)
    {
        plan.tonicStatusValidationSnapshot = std::move(tonicValidationSnapshot);
    }
    AppendMapScopedBackendSends(plan, tradeTeardown);
    plan.backendSends.insert(plan.backendSends.end(), std::make_move_iterator(tradeTeardown.backendSends.begin()), std::make_move_iterator(tradeTeardown.backendSends.end()));
    plan.clientSends.insert(plan.clientSends.end(), std::make_move_iterator(tradeSends.begin()), std::make_move_iterator(tradeSends.end()));
    RefreshLuaPlayersInWorld();
    auto result = RunPacketResult(WrapSessionPlan(message.sessionId, std::move(plan)), message.sessionId);
    if (auto* retained = (retainAirshipEnd || retainGenericEnd) ? RetainedSessionEnd(message.sessionId) : nullptr)
    {
        if (result.error == MapRuntimeError::None)
        {
            ReleaseRetainedSessionEnd(message.sessionId);
        }
        else
        {
            retained->saving = false;
        }
    }
    result.scopedTerminalTradeCancels = std::move(tradeTeardown.scopedTerminalTradeCancels);
    result.terminalTradeCancels.insert(result.terminalTradeCancels.end(), terminalTradeCancels.begin(), terminalTradeCancels.end());
    return result;
}

void MapRuntime::RefreshLuaPlayersInWorld()
{
    if (outerGenericVars_)
    {
        luaPlayersInWorldStale_ = true;
        return;
    }
    if (luaRuntime_ == nullptr)
    {
        return;
    }

    std::vector<MapLuaPlayerInWorldEntry> players;
    for (std::uint32_t sessionId : sessions_.SessionIds())
    {
        const MapSession* session = sessions_.GetSession(sessionId);
        if (session == nullptr || !session->character.has_value())
        {
            continue;
        }

        MapLuaPlayerInWorldEntry entry;
        entry.name           = session->character->name;
        entry.actorId        = session->ActorId();
        entry.actorClassId   = ClassIdValue(session->character->parameters.mainSkill);
        entry.zoneId         = session->character->EffectiveZoneId();
        entry.sourceIdentity = LuaSourceIdentity(
            entry.actorId,
            session->registrationGeneration != 0 ? session->registrationGeneration
                                                 : session->sessionId,
            std::max<std::uint64_t>(session->zoneInArrivalCount, 1));
        entry.position          = session->character->position;
        entry.privateAreaName   = session->character->currentPrivateArea;
        entry.privateAreaType   = session->character->currentPrivateAreaType;
        entry.hp                = session->character->parameters.hp;
        entry.hpMax             = session->character->parameters.hpMax;
        entry.mp                = session->character->parameters.mp;
        entry.mpMax             = session->character->parameters.mpMax;
        entry.tp                = session->character->parameters.tp;
        entry.isAlive           = session->playerState != PlayerLifeState::KO;
        const std::uint32_t now = CurrentSecondsUtc();
        entry.characterVars.reserve(session->character->vars.size());
        for (const CharacterVar& var : session->character->vars)
        {
            if (!IsNativeInventoryReceiptName(var.name) && (var.expiry == 0U || var.expiry > now))
            {
                entry.characterVars.emplace_back(var.name, static_cast<double>(var.value));
            }
        }
        entry.localVars.reserve(session->localVars.size());
        for (const auto& [name, value] : session->localVars)
        {
            entry.localVars.emplace_back(name, static_cast<double>(value));
        }
        players.push_back(std::move(entry));
    }

    std::string names;
    for (const MapLuaPlayerInWorldEntry& player : players)
    {
        names += names.empty() ? "\"" : ", \"";
        names += player.name;
        names += "\"";
    }
    ShowInfoFmt("lua players in world: {} entries [{}]", players.size(), names);

    luaRuntime_->SetPlayersInWorld(std::move(players));
}

MapRuntimeResult MapRuntime::ProcessSessionLinkDead(const bahamut::ipc::SessionLinkDead& message)
{
    const OperationScope operation(*this);
    MapRuntimeResult     result;

    MapSession* session = sessions_.GetSession(message.sessionId);
    if (session == nullptr)
    {
        return result;
    }
    if (!message.linkDead && session->isLinkDead &&
        ((session->contentParticipation && session->contentParticipation->guildleveId != 0) ||
         std::any_of(session->contentAreas.begin(), session->contentAreas.end(), [](const auto& area)
                     {
                         return !area.isFinished && area.guildleveId != 0;
                     })))
    {
        // Link loss releases shared reservations, so the old command cannot resume.
        session->pendingLandGatheringSource.reset();
        session->pendingFishingSource.reset();
        session->activeLandGatheringSession.reset();
        session->activeLandGatheringStartPosition.reset();
        session->activeFishingSession.reset();
        session->activeFishingPoolId  = 0;
        session->activeFishingPointId = 0;
        session->activeFishingAreaId  = 0;
        session->activeFishingZoneId  = 0;
        session->activeFishingMode    = fishing::FishingMode::Rod;
        session->activeFishingDepth   = 5;
        session->activeFishingBait.reset();
    }
    if (!message.linkDead && session->isLinkDead && !HasGuildleveReservation(*session, CurrentMillisecondsUtc()))
    {
        if (session->contentParticipation && session->contentParticipation->guildleveId != 0)
        {
            static_cast<void>(RemoveGuildleveParticipant(*session));
        }
    }
    session->isLinkDead = message.linkDead || session->guildleveSessionSuspended;
    if (message.linkDead || !session->guildleveSessionSuspended)
    {
        if (const auto* shared = ResolveParticipantArea(*session, false); shared && shared->guildleveId != 0)
        {
            auto* owner = sessions_.GetSession(shared->ownerSessionId);
            auto* area  = owner ? FindContentArea(*owner, shared->contentAreaId) : nullptr;
            if (area)
            {
                for (auto& participant : area->participants)
                {
                    if (participant.sessionId == session->sessionId)
                    {
                        participant.guildleveCacheDirty = true;
                    }
                }
                TickGuildleveParticipants(*owner, *area, CurrentMillisecondsUtc());
            }
        }
        for (auto& area : session->contentAreas)
        {
            if (!area.isFinished && area.guildleveId != 0)
            {
                TickGuildleveParticipants(*session, area, CurrentMillisecondsUtc());
            }
        }
    }
    if (!BroadcastPlayerNetStatus(*session))
    {
        result.error = MapRuntimeError::PacketBuildFailed;
    }

    return result;
}

MapRuntime::RetainedAirshipSessionEnd* MapRuntime::RetainedSessionEnd(std::uint32_t sessionId)
{
    const auto found = owedSessionEnds_.find(sessionId);
    return found != owedSessionEnds_.end() && found->second.retained ? &*found->second.retained : nullptr;
}

const MapRuntime::RetainedAirshipSessionEnd* MapRuntime::RetainedSessionEnd(std::uint32_t sessionId) const
{
    const auto found = owedSessionEnds_.find(sessionId);
    return found != owedSessionEnds_.end() && found->second.retained ? &*found->second.retained : nullptr;
}

void MapRuntime::ReleaseRetainedSessionEnd(std::uint32_t sessionId)
{
    const auto found = owedSessionEnds_.find(sessionId);
    if (found == owedSessionEnds_.end())
    {
        return;
    }
    found->second.retained.reset();
    if (!found->second.peerLoss)
    {
        owedSessionEnds_.erase(found);
    }
}

void MapRuntime::EndAllSessionsForPeerLoss()
{
    const OperationScope operation(*this);
    // Losing World is not the player leaving, so no run torn down here locks out.
    for (const std::uint32_t sessionId : sessions_.SessionIds())
    {
        if (MapSession* session = sessions_.GetSession(sessionId))
        {
            for (MapContentAreaState& area : session->contentAreas)
            {
                area.abandonLockout.reset();
            }
        }
    }
    // Capture every owner before teardown callbacks can change registrations.
    for (auto& [sessionId, owed] : owedSessionEnds_)
    {
        if (owed.retained && !owed.peerLoss)
        {
            owed.peerLoss.emplace(PeerLossSessionEnd{ owed.retained->message, owed.retained->registrationGeneration, true, 0, owed.retained->scope });
        }
    }
    // Trusts go through their own teardown first: they hold no World session, own no
    // character row, and must never reach the persisting session-end path.
    for (const std::uint32_t sessionId : sessions_.SessionIds())
    {
        const MapSession* session = sessions_.GetSession(sessionId);
        if (session != nullptr && session->isClientless)
        {
            RemoveTrustSession(sessionId);
        }
    }
    for (std::uint32_t sessionId : sessions_.SessionIds())
    {
        const MapSession* session = sessions_.GetSession(sessionId);
        if (session == nullptr || session->isClientless)
        {
            continue;
        }
        auto& owed = owedSessionEnds_[sessionId];
        if (owed.peerLoss)
        {
            continue;
        }
        bahamut::ipc::SessionEnd message;
        message.sessionId                   = sessionId;
        message.worldRegistrationGeneration = session->worldRegistrationGeneration;
        message.admissionStatus             = session->admissionStatus;
        if (session->airshipTravel)
        {
            message.airshipTransfer = session->airshipTravel->context;
        }
        const bool retryAirship = session->airshipTravel.has_value() ||
                                  (session->character && Movement().AirshipPositionFenced(session->character->id));
        owed.peerLoss.emplace(PeerLossSessionEnd{ message, session->registrationGeneration, retryAirship, 0, session->ipcScope });
    }
    RetryOwedSessionEnds();
}

void MapRuntime::ContinuePeerLossAfterAirshipResolution(const MapSession& session, const bahamut::ipc::AirshipTransferContext& context)
{
    const auto owed = owedSessionEnds_.find(session.sessionId);
    if (owed != owedSessionEnds_.end() && owed->second.peerLoss && !owed->second.retained &&
        owed->second.peerLoss->registrationGeneration == session.registrationGeneration &&
        owed->second.peerLoss->message.worldRegistrationGeneration == session.worldRegistrationGeneration &&
        owed->second.peerLoss->message.airshipTransfer == context)
    {
        // The resolved travel no longer authorizes an End; the same registration still owes logout.
        owed->second.peerLoss->message.airshipTransfer = {};
    }
}

bool MapRuntime::HasOwedSessionEnds() const
{
    return !owedSessionEnds_.empty();
}

void MapRuntime::RetryOwedSessionEnds()
{
    const OperationScope operation(*this);

    // An airship End is never abandoned, so a long outage is reported instead of ended.
    constexpr std::uint32_t kProlongedRetryPasses = 30U;

    // Only a snapshot is walked; an entry leaves it on success or an owner change.
    std::vector<std::pair<std::uint32_t, PeerLossSessionEnd>> pending;
    for (const auto& [sessionId, owed] : owedSessionEnds_)
    {
        if (owed.peerLoss)
        {
            pending.emplace_back(sessionId, *owed.peerLoss);
        }
    }
    const auto dropPeerLoss = [this](std::uint32_t sessionId)
    {
        const auto found = owedSessionEnds_.find(sessionId);
        if (found == owedSessionEnds_.end())
        {
            return;
        }
        found->second.peerLoss.reset();
        if (!found->second.retained)
        {
            owedSessionEnds_.erase(found);
        }
    };
    for (const auto& [sessionId, ending] : pending)
    {
        const auto* current           = sessions_.GetSession(sessionId);
        const auto* retained          = RetainedSessionEnd(sessionId);
        const bool  sameLiveOwner     = current &&
                                        (ending.scope.kind != bahamut::ipc::MessageScope::Session || current->ipcScope == ending.scope) &&
                                        current->registrationGeneration == ending.registrationGeneration &&
                                        current->worldRegistrationGeneration == ending.message.worldRegistrationGeneration &&
                                        IsAirshipSessionEndAuthorized(*current, ending.message);
        const bool  sameRetainedOwner = retained != nullptr &&
                                        (ending.scope.kind != bahamut::ipc::MessageScope::Session || retained->scope == ending.scope) &&
                                        retained->registrationGeneration == ending.registrationGeneration &&
                                        bahamut::ipc::ToBytesWithHeader(retained->message) == bahamut::ipc::ToBytesWithHeader(ending.message);
        if ((current && !sameLiveOwner) || (!current && !sameRetainedOwner))
        {
            dropPeerLoss(sessionId);
            continue;
        }
        const bool guildleveHeld = ending.retryAirship && current && current->guildleveSessionSuspended && !sameRetainedOwner &&
                                   (current->contentParticipation || HasGuildleveReservation(*current, CurrentMillisecondsUtc()) ||
                                    std::any_of(current->contentAreas.begin(), current->contentAreas.end(), [](const auto& area)
                                                {
                                                    return !area.isFinished || !area.participants.empty();
                                                }));
        if (!guildleveHeld)
        {
            // Peer loss is not a World request and must not publish its confirmations.
            const auto  result    = ProcessSessionEnd(ending.message, ending.scope);
            const auto* remaining = sessions_.GetSession(sessionId);
            // A failed End stays owed; an airship End also needs its registration ended.
            if (result.Succeeded() &&
                (!ending.retryAirship || !remaining || remaining->registrationGeneration != ending.registrationGeneration))
            {
                dropPeerLoss(sessionId);
                continue;
            }
        }
        // ProcessSessionEnd can already have released the record.
        const auto owed = owedSessionEnds_.find(sessionId);
        if (owed != owedSessionEnds_.end() && owed->second.peerLoss &&
            ++owed->second.peerLoss->retryPasses == kProlongedRetryPasses)
        {
            ShowWarningFmt("session {} still owes a peer-loss End after {} retry passes; retrying until it resolves",
                           sessionId,
                           kProlongedRetryPasses);
        }
    }
}

namespace runtime_detail
{

// xivl-client-scripts:docs/chocobo-mount-script-contracts.md, Ride command and judge.
// Use the retail restriction errors as generic server refusals.
constexpr std::uint16_t kChocoboMountRefusal = 26002;
constexpr std::uint16_t kGoobbueMountRefusal = 26020;
// scripts/commands/client/ChocoboRideCommand.lua uses DISMOUNT for rentals.
constexpr std::uint16_t kRentalDismountTextId = 26004;

} // namespace runtime_detail

MapSessionContainer& MapRuntime::Sessions()
{
    return sessions_;
}

PlayerRegistry& MapRuntime::Players()
{
    return players_;
}

const PlayerRegistry& MapRuntime::Players() const
{
    return players_;
}

const MapSessionContainer& MapRuntime::Sessions() const
{
    return sessions_;
}

void MapRuntime::TickWorld(const std::uint64_t nowMillis)
{
    weatherUnixMillis_ = nowMillis;
    for (const std::uint32_t sessionId : sessions_.SessionIds())
    {
        MapSession* session = sessions_.GetSession(sessionId);
        if (session != nullptr && session->character.has_value())
        {
            EventRuntimeResult expired = ExpirePlayerRental(*this, *session, zoneRegistry_, nowMillis / 1000U);
            AppendPendingSessionSends(sessionId, std::move(expired.clientSends));
        }
    }
    ReconcileAllSaintsWake();
    ReconcileOpenWorldCoffers(nowMillis);
    seamlessPeerRetentionTickMillis_              = nowMillis;
    const auto                 retentionNowMillis = SeamlessPeerRetentionNowMillis();
    std::vector<std::uint32_t> expiredPeerSessions;
    std::erase_if(seamlessPeerRetentions_, [&expiredPeerSessions, retentionNowMillis](const auto& retention)
                  {
                      if (retentionNowMillis < retention.expiresAtMillis)
                      {
                          return false;
                      }
                      expiredPeerSessions.push_back(retention.first.sessionId);
                      expiredPeerSessions.push_back(retention.second.sessionId);
                      return true;
                  });
    std::sort(expiredPeerSessions.begin(), expiredPeerSessions.end());
    expiredPeerSessions.erase(std::unique(expiredPeerSessions.begin(), expiredPeerSessions.end()), expiredPeerSessions.end());
    for (const auto id : expiredPeerSessions)
    {
        if (auto* session = sessions_.GetSession(id))
        {
            static_cast<void>(SyncPlayerVisibility(*session));
        }
    }

    auto weatherZones = players_.ActiveZoneIds();
    for (const auto& zone : zoneRegistry_.Zones())
    {
        if (IsNormalWeatherZone(zone.id) && std::find(weatherZones.begin(), weatherZones.end(), zone.id) == weatherZones.end())
        {
            weatherZones.push_back(zone.id);
        }
    }
    for (std::uint32_t zoneId : weatherZones)
    {
        MapZoneTickResult tickResult = TickZoneAt(zoneId, nowMillis);
        // Zone tick output belongs to the public zone, never to an instance.
        BroadcastToZone(
            zoneId,
            std::move(tickResult.clientSends),
            0,
            std::nullopt,
            PublicBroadcastScope());
    }
}

MapZoneTickResult MapRuntime::TickZoneAt(
    const std::uint32_t zoneId,
    const std::uint64_t nowMillis)
{
    MapZoneTickResult tickResult;
    if (zoneRegistry_.GetZone(zoneId) == nullptr)
    {
        tickResult.error = MapZoneTickError::MissingZone;
        return tickResult;
    }
    ReconcileZoneWeather(zoneId, nowMillis);

    return tickResult;
}

void MapRuntime::TickCombat(const std::uint64_t nowMillis)
{
    TickTrustBrains(nowMillis);
    TickBattleCommands(nowMillis);
    TickMobs(nowMillis, MobTickPhase::Combat);
    TickBattleMusic(nowMillis);
}

MobRegistry& MapRuntime::Mobs()
{
    return mobs_;
}

const MobRegistry& MapRuntime::Mobs() const
{
    return mobs_;
}

UpdatableRegistry& MapRuntime::Updatables()
{
    return updatables_;
}

const UpdatableRegistry& MapRuntime::Updatables() const
{
    return updatables_;
}

void MapRuntime::SetZonePrivateAreaRegistry(const ZonePrivateAreaRegistry& zonePrivateAreaRegistry)
{
    zonePrivateAreaRegistry_ = &zonePrivateAreaRegistry;
}

void MapRuntime::SetAetheryteSpawns(AetheryteSpawnRegistry spawns)
{
    aetheryteSpawns_ = std::move(spawns);
}

const AetheryteSpawnRegistry& MapRuntime::AetheryteSpawns() const
{
    return aetheryteSpawns_;
}

bool MapRuntime::AppendPacketResult(
    MapRuntimeResult&        result,
    MapPacketProcessorResult packetResult)
{
    result.scope = packetResult.scope;
    if (!packetResult.Succeeded())
    {
        result.error       = MapRuntimeError::PacketProcessorFailed;
        result.packetError = packetResult.error;
        result.parseError  = packetResult.parseError;
        result.clientSends.insert(
            result.clientSends.end(),
            std::make_move_iterator(packetResult.clientSends.begin()),
            std::make_move_iterator(packetResult.clientSends.end()));
        return false;
    }

    result.events.insert(
        result.events.end(),
        std::make_move_iterator(packetResult.events.begin()),
        std::make_move_iterator(packetResult.events.end()));
    AppendMapScopedBackendSends(result, packetResult);
    result.backendSends.insert(
        result.backendSends.end(),
        std::make_move_iterator(packetResult.backendSends.begin()),
        std::make_move_iterator(packetResult.backendSends.end()));
    result.clientSends.insert(
        result.clientSends.end(),
        std::make_move_iterator(packetResult.clientSends.begin()),
        std::make_move_iterator(packetResult.clientSends.end()));

    return true;
}

bool MapRuntime::ApplyRuntimeIntents(
    MapRuntimeResult&              result,
    const MapPacketProcessorEvent& event)
{
    for (MapRuntimeIntent intent : event.runtimeIntents)
    {
        if (intent == MapRuntimeIntent::SendGroupInit)
        {
            if (!Social().ApplyGroupInitIntent(result, event.sessionId))
            {
                return false;
            }

            continue;
        }

        if (!ApplyLuaIntent(result, event, intent))
        {
            return false;
        }

        if (!ApplyZoneInIntent(result, event.sessionId, intent))
        {
            return false;
        }
    }

    return true;
}

bool MapRuntime::ApplySessionStarted(
    MapRuntimeResult&              result,
    const MapPacketProcessorEvent& event)
{
    if (event.action != MapSessionAction::SessionStarted)
    {
        return true;
    }

    MapSession* session = sessions_.GetSession(event.sessionId);
    if (session == nullptr)
    {
        result.error = MapRuntimeError::MissingSession;
        return false;
    }
    if (session->freshAirshipReloadStatus && session->airshipPendingHeld)
    {
        result.error = MapRuntimeError::CharacterSaveFailed;
        return false;
    }

    if (session->character && Inventory().HasUnsettledTonicParticipant(session->ActorId()))
    {
        result.error                    = MapRuntimeError::CharacterSaveFailed;
        result.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return false;
    }
    pendingSessionSends_.erase(event.sessionId);
    zoneInCompleteReestablishedArrivalCount_.erase(event.sessionId);
    if (session->character.has_value())
    {
        const std::uint32_t nowSeconds     = CurrentSecondsUtc();
        session->playTimeLastUpdateSeconds = nowSeconds;
        session->character->restBonus      = std::min<std::uint32_t>(
            session->character->restBonus,
            kRestedExperienceCap);
        AccrueRestedExperience(
            *session,
            static_cast<std::uint64_t>(nowSeconds) * 1000,
            false);
        RefreshRestedExperienceRate(*session->character);

        for (CharacterHotbarEntry& entry : session->character->hotbar.entries)
        {
            const std::optional<CommandRecast> spec = commandAcquisition_.Lookup(entry.commandId);
            entry.maxRecastSeconds =
                spec.has_value() && spec->recastSeconds != 0U
                    ? static_cast<std::uint16_t>(spec->recastSeconds)
                    : kUnknownCommandMaxRecastSeconds;
        }

        InventorySaveResult loadoutResultCode = InventorySaveResult::NotSaved;
        EventRuntimeResult  loadoutReload =
            ApplyStarterLoadoutReload(
                *session->character,
                session->sessionId,
                luaRuntime_,
                AirshipInventoryReady(*session),
                loadoutResultCode);
        if (!loadoutReload.Succeeded())
        {
            if (loadoutResultCode == InventorySaveResult::Unknown)
            {
                // A lost save reply may have granted the loadout; TickInventoryReload
                // applies the saved rows before any inventory change proceeds.
                session->airshipInventoryStatus = AirshipInventoryStatus::CacheResyncRequired;
            }
            result.characterRepositoryError = loadoutReload.characterRepositoryError;
            result.error                    = MapRuntimeError::CharacterSaveFailed;
            return false;
        }

        RefreshEquipmentItemReferences(*session->character);
        if (luaRuntime_ != nullptr)
        {
            CharacterCore& character = *session->character;
            // A stored two-handed main hand with a shield predates the rule.
            // Drop the shield before the appearance and stats are projected,
            // and keep the live set unchanged until the removal is saved.
            CharacterEquipment                           reconciled    = character.activeEquipment;
            const std::optional<CharacterEquipmentEntry> clearedShield = RemoveShieldBlockedByMainHand(reconciled, *luaRuntime_);
            std::optional<CharacterAppearance>           projected     = BuildEquipmentAppearance(
                character.appearance,
                character.parameters.mainSkill,
                reconciled,
                *luaRuntime_);
            if (clearedShield.has_value())
            {
                // Gear without catalog data still keeps the reconciled set.
                if (!projected.has_value())
                {
                    projected = BuildEquipmentAppearance(
                        character.appearance,
                        character.parameters.mainSkill,
                        reconciled,
                        *luaRuntime_,
                        false);
                }
                CharacterEquipmentChange clear;
                clear.characterId                      = character.id;
                clear.classId                          = ClassIdForEquipmentSlot(character, clearedShield->equipSlot);
                clear.equipSlot                        = clearedShield->equipSlot;
                clear.appearance                       = std::move(projected.value());
                const CharacterTransactionResult saved = RunCharacterTransaction(
                    character.id,
                    [&]()
                    {
                        return SaveEquipmentChangeInCurrentTransaction(clear);
                    });
                if (saved.outcome != InventorySaveResult::Saved)
                {
                    if (saved.outcome == InventorySaveResult::Unknown)
                    {
                        // A lost save reply may have dropped the shield; reload applies the rows.
                        RequireInventoryReload(*session, character);
                    }
                    result.characterRepositoryError = saved.save.error == CharacterRepositoryError::None
                                                          ? CharacterRepositoryError::TransactionFailed
                                                          : saved.save.error;
                    result.error                    = MapRuntimeError::CharacterSaveFailed;
                    return false;
                }
                character.activeEquipment = std::move(reconciled);
                character.appearance      = std::move(clear.appearance);
            }
            else if (projected.has_value())
            {
                if (!PersistedEquipmentAppearanceMatches(character.appearance, *projected))
                {
                    CharacterSaveResult saved =
                        SaveCharacterEquipmentAppearance(character.id, *projected);
                    if (!saved.Succeeded())
                    {
                        result.characterRepositoryError = saved.error;
                        result.error                    = MapRuntimeError::CharacterSaveFailed;
                        return false;
                    }
                }
                character.appearance = std::move(*projected);
            }
            else
            {
                character.appearance = BuildEquipmentAppearance(
                                           character.appearance,
                                           character.parameters.mainSkill,
                                           character.activeEquipment,
                                           *luaRuntime_,
                                           false)
                                           .value();
            }
        }

        // A stored party bonus is stale until the roster is known. A fresh login also drops
        // LOSE_ON_LOGOUT statuses; a transfer admission (not isLogin) keeps them.
        const std::uint64_t admittedAt = CurrentMillisecondsUtc();
        std::erase_if(session->character->statusEffects, [&](const CharacterStatusEffect& row)
                      {
                          return IsPartyBonusStatus(row.statusId) ||
                                 (HasWallClockExpiry(row.statusId) && row.extra != 0U && row.extra <= admittedAt) ||
                                 (session->isLogin && (statusEffectCatalog_.FindFlags(row.statusId) & catalog_flag::kLoseOnLogout) != 0U);
                      });
        session->statusEffects.LoadFromPersistence(
            session->character->statusEffects,
            CurrentMillisecondsUtc());
        // The session starts with no modifiers, so each restored modifier-only
        // status adds its contribution once; refresh and expiry then pair with it.
        const std::vector<StatusEffect> restored(session->statusEffects.Effects().begin(), session->statusEffects.Effects().end());
        // The zone-in stream already carries the sheet values and the client has no actor yet,
        // so sends queued by these modifier hooks are dropped.
        const std::size_t hookSendStart = result.clientSends.size();
        for (const StatusEffect& effect : restored)
        {
            FireStatusModifierHook(*session, effect, "onGain", result.clientSends);
        }
        result.clientSends.erase(
            result.clientSends.begin() + static_cast<std::ptrdiff_t>(hookSendStart), result.clientSends.end());

        Movement().ApplyPositionPersistence(*session);
        Movement().positionPersistenceRegistrationGenerations_[session->character->id] =
            session->registrationGeneration;

        if (!RecalculatePlayerStats(*session))
        {
            result.error = MapRuntimeError::LuaRuntimeFailed;
            return false;
        }
        // A persisted party status is corrected once the client is unlocked.
        ReconcilePartyBonus(*session);
    }

    return true;
}

bool MapRuntime::OwnsAirshipSessionEnd(const MapPacketProcessorEvent& event) const
{
    const auto* found = RetainedSessionEnd(event.sessionId);
    if (found == nullptr)
    {
        return true;
    }
    const auto& retained = *found;
    if (!event.persistenceCharacter || !retained.plan ||
        retained.registrationGeneration != event.positionPersistenceRegistrationGeneration ||
        retained.message.worldRegistrationGeneration != event.persistenceWorldRegistrationGeneration)
    {
        return false;
    }
    const auto characterId = event.persistenceCharacter->id;
    const auto fence       = Movement().airshipPositionFences_.find(characterId);
    if (retained.requiresFence && (fence == Movement().airshipPositionFences_.end() ||
                                   fence->second.registrationGeneration != retained.registrationGeneration ||
                                   fence->second.owner != retained.fenceOwner))
    {
        return false;
    }
    const auto* current = sessions_.FindSessionByCharacterId(characterId);
    if (current && (current->sessionId != event.sessionId ||
                    current->registrationGeneration != retained.registrationGeneration ||
                    current->worldRegistrationGeneration != retained.message.worldRegistrationGeneration ||
                    !IsAirshipSessionEndAuthorized(*current, retained.message)))
    {
        return false;
    }
    const auto generation = Movement().positionPersistenceRegistrationGenerations_.find(characterId);
    return (generation == Movement().positionPersistenceRegistrationGenerations_.end() ||
            generation->second <= retained.registrationGeneration) &&
           Inventory().ValidateTonicStatusValidationSnapshot(event);
}

bool MapRuntime::ApplySessionEnd(
    MapRuntimeResult&              result,
    const MapPacketProcessorEvent& event)
{
    if (event.action != MapSessionAction::SendSessionEndConfirm)
    {
        return true;
    }

    const auto stillOwns = [&]
    {
        if (OwnsAirshipSessionEnd(event))
        {
            return true;
        }
        result.error                    = MapRuntimeError::CharacterSaveFailed;
        result.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return false;
    };
    if (!Inventory().ValidateTonicStatusValidationSnapshot(event) || !stillOwns())
    {
        result.error                    = MapRuntimeError::CharacterSaveFailed;
        result.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return false;
    }
    players_.RemovePlayer(event.sessionId);
    pendingSessionSends_.erase(event.sessionId);
    zoneInCompleteReestablishedArrivalCount_.erase(event.sessionId);

    if (event.persistenceCharacter.has_value())
    {
        RemovePlayerFromAllKnowers(event.persistenceCharacter->id);
    }

    if (event.persistenceCharacter.has_value())
    {
        CharacterCore persistenceCharacter = *event.persistenceCharacter;
        bool          positionStaged       = false;
        const bool    positionFenced       = Movement().AirshipPositionFenced(persistenceCharacter.id);
        if (positionFenced)
        {
            Movement().ClearPositionPersistence(persistenceCharacter.id, event.positionPersistenceRegistrationGeneration);
            Movement().DropQueuedZoneRequests(event.sessionId, event.positionPersistenceRegistrationGeneration);
        }
        // The content area dies with the session. Persisting its name would
        // strand the next login in an instance nothing can recreate. The
        // parent zone is a real public zone, so the position stays as-is.
        if (persistenceCharacter.currentPrivateArea.has_value() &&
            IsContentPrivateAreaName(*persistenceCharacter.currentPrivateArea))
        {
            ShowInfoFmt(
                "session end: clearing content private area sessionId={} privateArea=\"{}\" zoneId={}",
                event.sessionId,
                *persistenceCharacter.currentPrivateArea,
                persistenceCharacter.EffectiveZoneId());
            persistenceCharacter.currentPrivateArea.reset();
            persistenceCharacter.currentPrivateAreaType = 0;
        }

        auto* progress = RetainedSessionEnd(event.sessionId);
        if (!positionFenced && (!progress || !progress->positionSaved))
        {
            positionStaged = Movement().StagePositionPersistence(
                persistenceCharacter.id,
                event.positionPersistenceRegistrationGeneration,
                persistenceCharacter,
                event.persistenceWorldRegistrationGeneration);
        }
        if (event.playTimeLastUpdateSeconds.has_value() && (!progress || !progress->playTimeSaved))
        {
            const auto* retained          = RetainedSessionEnd(event.sessionId);
            persistenceCharacter.playTime = retained != nullptr && retained->playTime
                                                ? *retained->playTime
                                                : AddElapsedPlayTime(
                                                      persistenceCharacter.playTime,
                                                      *event.playTimeLastUpdateSeconds,
                                                      CurrentSecondsUtc());

            CharacterSaveResult playTimeSaveResult = RunOwnedCharacterSave(persistenceCharacter.id, [&]
                                                                           {
                                                                               return SavePlayerPlayTime(persistenceCharacter.id, persistenceCharacter.playTime);
                                                                           });
            if (!playTimeSaveResult.Succeeded())
            {
                result.characterRepositoryError = playTimeSaveResult.error;
                result.error                    = MapRuntimeError::CharacterSaveFailed;
                return false;
            }
            if (progress)
            {
                progress->playTimeSaved = true;
            }
            if (!stillOwns())
            {
                return false;
            }
        }

        // A newer registration owns this character's slot. Do not let a
        // delayed ended-session boundary overwrite that newer snapshot.
        if (positionStaged)
        {
            CharacterSaveResult saveResult = RunOwnedCharacterSave(persistenceCharacter.id, [&]
                                                                   {
                                                                       return SavePlayerPosition(persistenceCharacter, PositionSaveRouting::SessionEnd);
                                                                   });
            if (!saveResult.Succeeded())
            {
                result.characterRepositoryError = saveResult.error;
                result.error                    = MapRuntimeError::CharacterSaveFailed;
                return false;
            }
            Movement().ClearPositionPersistence(
                persistenceCharacter.id,
                event.positionPersistenceRegistrationGeneration);
            if (progress)
            {
                progress->positionSaved = true;
            }
            if (!stillOwns())
            {
                return false;
            }
        }

        if (!progress || !progress->restSaved)
        {
            CharacterSaveResult restSaveResult = RunOwnedCharacterSave(persistenceCharacter.id, [&]
                                                                       {
                                                                           return SaveRestedExperience(persistenceCharacter.id, persistenceCharacter.restBonus, persistenceCharacter.restBonusCheckpoint);
                                                                       });
            if (!restSaveResult.Succeeded())
            {
                result.characterRepositoryError = restSaveResult.error;
                result.error                    = MapRuntimeError::CharacterSaveFailed;
                return false;
            }
            if (!stillOwns())
            {
                return false;
            }

            if (progress)
            {
                progress->restSaved = true;
            }
        }
        // Idempotent absolute values, so a retried End rewrites them rather than tracking progress.
        CharacterSaveResult poolSaveResult = RunOwnedCharacterSave(persistenceCharacter.id, [&]
                                                                   {
                                                                       return SavePlayerPools(
                                                                           persistenceCharacter.id,
                                                                           persistenceCharacter.parameters.hp,
                                                                           persistenceCharacter.parameters.mp,
                                                                           persistenceCharacter.actorState == kReturnRevivePendingActorState);
                                                                   });
        if (!poolSaveResult.Succeeded())
        {
            result.characterRepositoryError = poolSaveResult.error;
            result.error                    = MapRuntimeError::CharacterSaveFailed;
            return false;
        }
        if (!stillOwns())
        {
            return false;
        }
        if (!progress || !progress->statusSaved)
        {
            // Party bonuses and combos follow live session state, so they never reach storage.
            std::vector<CharacterStatusEffect> persistedStatusEffects;
            for (const CharacterStatusEffect& row : persistenceCharacter.statusEffects)
            {
                if (!IsPartyBonusStatus(row.statusId) && row.statusId != static_cast<std::uint32_t>(bahamut::StatusEffect::Combo))
                {
                    persistedStatusEffects.push_back(row);
                }
            }
            CharacterSaveResult statusEffectSaveResult =
                SavePlayerStatusEffects(
                    persistenceCharacter.id,
                    persistedStatusEffects,
                    event.preserveCraftingFacilitySupport,
                    event.preserveWellFed);
            if (!statusEffectSaveResult.Succeeded())
            {
                result.characterRepositoryError = statusEffectSaveResult.error;
                result.error                    = MapRuntimeError::CharacterSaveFailed;
                return false;
            }
            if (!stillOwns())
            {
                return false;
            }
            if (progress)
            {
                progress->statusSaved = true;
            }
        }
        if (positionFenced)
        {
            Movement().ClearPositionPersistence(persistenceCharacter.id, event.positionPersistenceRegistrationGeneration);
        }
        // A suspended Guildleve logout keeps the registration, so the fence must outlive it.
        const MapSession* retained = sessions_.GetSession(event.sessionId);
        if (retained == nullptr || retained->registrationGeneration != event.positionPersistenceRegistrationGeneration)
        {
            Movement().ReleaseAirshipPositionFence(
                persistenceCharacter.id,
                event.positionPersistenceRegistrationGeneration);
        }
    }

    return true;
}

namespace runtime_detail
{

// Keep truncated GM audit text valid UTF-8.
void TruncateUtf8Safe(std::string& value, std::size_t maxBytes)
{
    if (value.size() <= maxBytes)
    {
        return;
    }

    std::size_t cut = maxBytes;
    while (cut > 0U && (static_cast<unsigned char>(value[cut]) & 0xC0U) == 0x80U)
    {
        --cut;
    }
    value.resize(cut);
}

} // namespace runtime_detail

std::optional<MapLuaCurrentTargetEntry> MapRuntime::ResolveLuaCurrentTarget(
    const MapSession& session) const
{
    const std::uint32_t actorId = session.currentTarget;
    if (actorId == 0U || actorId == kInvalidActorId)
    {
        return std::nullopt;
    }

    if (const MapSession* targetSession = sessions_.FindSessionByCharacterId(actorId);
        targetSession != nullptr && targetSession->character.has_value())
    {
        const CharacterCore&                        target = *targetSession->character;
        std::vector<std::pair<std::string, double>> characterVars;
        characterVars.reserve(target.vars.size());
        const std::uint32_t now = CurrentSecondsUtc();
        for (const CharacterVar& var : target.vars)
        {
            if (!IsNativeInventoryReceiptName(var.name) && (var.expiry == 0U || var.expiry > now))
            {
                characterVars.emplace_back(var.name, static_cast<double>(var.value));
            }
        }
        std::vector<std::pair<std::string, double>> localVars;
        localVars.reserve(targetSession->localVars.size());
        for (const auto& [name, value] : targetSession->localVars)
        {
            localVars.emplace_back(name, static_cast<double>(value));
        }
        MapLuaCurrentTargetEntry entry{
            target.id,
            ClassIdValue(target.parameters.mainSkill),
            target.EffectiveZoneId(),
            target.name,
            "Player",
            target.position,
            target.parameters.hp,
            target.parameters.hpMax,
            target.parameters.mp,
            target.parameters.mpMax,
            target.parameters.tp,
            targetSession->playerState != PlayerLifeState::KO,
            std::move(characterVars),
            std::move(localVars)
        };
        entry.sourceIdentity = LuaSourceIdentity(
            target.id,
            targetSession->registrationGeneration != 0
                ? targetSession->registrationGeneration
                : targetSession->sessionId,
            std::max<std::uint64_t>(targetSession->zoneInArrivalCount, 1));
        return entry;
    }

    for (const MapContentAreaState& contentArea : session.contentAreas)
    {
        const auto found = std::find_if(
            contentArea.spawnedActors.begin(),
            contentArea.spawnedActors.end(),
            [actorId](const MapContentActorState& actor)
            {
                return actor.actorId == actorId;
            });
        if (found != contentArea.spawnedActors.end())
        {
            MapLuaCurrentTargetEntry entry{
                found->actorId,
                found->actorClassId,
                contentArea.parentZoneId,
                found->uniqueId,
                found->isBattleNpc ? "Monster" : found->uniqueId,
                found->position
            };
            entry.hp    = found->hp;
            entry.hpMax = found->hpMax;
            entry.mp    = found->mp;
            entry.mpMax = found->mpMax;
            // A content mob's live statuses sit in the mob container.
            if (const MobState* contentMob = mobs_.Get(found->actorId); contentMob != nullptr)
            {
                const std::span<const StatusEffect> effects = contentMob->statusEffects.Effects();
                entry.statusEffects.assign(effects.begin(), effects.end());
            }
            entry.sourceIdentity = found->registrationGeneration == 0
                                       ? LuaSourceIdentity(
                                             found->actorId,
                                             found->actorClassId,
                                             contentArea.contentAreaId)
                                       : LuaSourceIdentity(
                                             found->actorId,
                                             LuaSourceIdentity(
                                                 session.registrationGeneration != 0
                                                     ? session.registrationGeneration
                                                     : session.sessionId,
                                                 found->registrationGeneration,
                                                 0x434f4e54454e5441ULL),
                                             contentArea.contentAreaId);
            return entry;
        }
    }

    const auto seasonalActor = allSaintsWakeActors_.find(actorId);
    if (seasonalActor != allSaintsWakeActors_.end())
    {
        const auto& definition = seasonalActor->second.definition;
        if (definition.zoneId != session.zoneId || !HasPublicPresentation(session))
        {
            return std::nullopt;
        }
        MapLuaCurrentTargetEntry entry{
            actorId, definition.actorClassId, definition.zoneId, definition.uniqueId, definition.className, definition.position
        };
        entry.sourceIdentity = LuaSourceIdentity(actorId,
                                                 LuaSourceIdentity(session.registrationGeneration != 0 ? session.registrationGeneration : session.sessionId,
                                                                   definition.registrationGeneration,
                                                                   0x4153575245504c59ULL),
                                                 definition.zoneId);
        const auto position  = gmActorPositionOverrides_.find(actorId);
        if (position != gmActorPositionOverrides_.end())
        {
            entry.position = position->second;
        }
        return entry;
    }

    const auto gmActor = std::find_if(
        gmActorSpawn_.begin(),
        gmActorSpawn_.end(),
        [actorId](const ScriptActorSpawnDefinition& actor)
        {
            return actor.actorId == actorId;
        });
    if (gmActor != gmActorSpawn_.end())
    {
        MapLuaCurrentTargetEntry entry{
            gmActor->actorId,
            gmActor->actorClassId,
            gmActor->zoneId,
            gmActor->uniqueId,
            gmActor->className,
            gmActor->position
        };
        entry.sourceIdentity = gmActor->registrationGeneration == 0
                                   ? LuaSourceIdentity(
                                         gmActor->actorId,
                                         gmActor->actorClassId,
                                         gmActor->zoneId)
                                   : LuaSourceIdentity(
                                         gmActor->actorId,
                                         LuaSourceIdentity(
                                             session.registrationGeneration != 0
                                                 ? session.registrationGeneration
                                                 : session.sessionId,
                                             gmActor->registrationGeneration,
                                             0x474d5245504c4159ULL),
                                         gmActor->zoneId);
        return entry;
    }

    const MobState* mob = mobs_.Get(actorId);
    if (mob != nullptr)
    {
        std::string actorName = std::to_string(actorId);
        std::string className = "Monster";
        if (scriptActorLookup_ != nullptr)
        {
            const ScriptActorLookupEntry* actor =
                scriptActorLookup_->FindByActorId(actorId);
            if (actor != nullptr)
            {
                actorName = actor->spawn.uniqueId;
                className = actor->spawn.className;
            }
        }
        MapLuaCurrentTargetEntry entry{
            mob->actorId,
            mob->classId,
            mob->zoneId,
            std::move(actorName),
            std::move(className),
            mob->position
        };
        entry.hp                                    = mob->hp;
        entry.hpMax                                 = mob->hpMax;
        entry.mp                                    = mob->mp;
        entry.mpMax                                 = mob->mpMax;
        entry.tp                                    = mob->tp;
        const std::span<const StatusEffect> effects = mob->statusEffects.Effects();
        entry.statusEffects.assign(effects.begin(), effects.end());
        entry.sourceIdentity = mob->registrationGeneration == 0
                                   ? LuaSourceIdentity(
                                         mob->actorId, mob->classId, mob->zoneId)
                                   : LuaSourceIdentity(
                                         mob->actorId,
                                         LuaSourceIdentity(
                                             session.registrationGeneration != 0
                                                 ? session.registrationGeneration
                                                 : session.sessionId,
                                             mob->registrationGeneration,
                                             0x4d4f4e5354455252ULL),
                                         mob->zoneId);
        return entry;
    }

    if (scriptActorLookup_ != nullptr)
    {
        const ScriptActorLookupEntry* actor =
            scriptActorLookup_->FindByActorId(actorId);
        if (actor != nullptr)
        {
            CharacterPosition position = actor->spawn.position;
            const auto        override = gmActorPositionOverrides_.find(actorId);
            if (override != gmActorPositionOverrides_.end())
            {
                position = override->second;
            }
            MapLuaCurrentTargetEntry entry{
                actor->actorId,
                actor->spawn.actorClassId,
                actor->spawn.zoneId,
                actor->spawn.uniqueId,
                actor->spawn.className,
                position
            };
            entry.sourceIdentity = LuaSourceIdentity(
                actor->actorId,
                LuaSourceIdentity(
                    session.registrationGeneration != 0 ? session.registrationGeneration
                                                        : session.sessionId,
                    actor->spawn.actorClassId,
                    actor->spawn.zoneId),
                0x5354415449434143ULL);
            return entry;
        }
    }

    return std::nullopt;
}

bool MapRuntime::ApplyGmCommandDispatch(
    MapRuntimeResult&              result,
    const MapPacketProcessorEvent& event)
{
    if (event.action != MapSessionAction::ChatReceived)
    {
        return true;
    }

    MapSession* session = sessions_.GetSession(event.sessionId);
    if (session == nullptr || !session->character.has_value())
    {
        return true;
    }

    CharacterCore&      character = *session->character;
    const std::uint32_t actorId   = character.id;

    const auto echo = [&](std::uint32_t messageType, std::string_view text) -> bool
    {
        if (!AppendCommandEcho(actorId, messageType, "", text, result.clientSends))
        {
            result.error = MapRuntimeError::PacketBuildFailed;
            return false;
        }
        return true;
    };

    // Same "[command] sentence" shape as the scripts' gmCommands.error. The
    // name is cut so the bracket and a terminator fit the sender field.
    const auto refuse = [&](std::string name, std::string_view text) -> bool
    {
        TruncateUtf8Safe(name, protocol::map::kSendMessageSenderSize - 4U);
        if (!AppendCommandEcho(actorId, protocol::map::kMessageTypeSystemError, "[" + name + "] ", text, result.clientSends))
        {
            result.error = MapRuntimeError::PacketBuildFailed;
            return false;
        }
        return true;
    };

    // A command may invalidate the current private-area view before logging.
    const std::string privateAreaName =
        character.currentPrivateArea.has_value() ? *character.currentPrivateArea : std::string();

    const auto applyOne = [&](const std::string& rawMessage) -> bool
    {
        std::optional<GmCommandLine> line = SplitGmCommandLine(rawMessage);
        if (!line.has_value())
        {
            return true;
        }

        const std::size_t sendsBefore = result.clientSends.size();
        const auto        logDispatch = [&](std::string_view outcome)
        {
            ShowInfoFmt(
                "gm command: dispatch name={} sessionId={} gmLevel={} privateArea=\"{}\" "
                "privateAreaType={} args=\"{}\" argBytes={} clientSends={} outcome={}",
                line->name,
                event.sessionId,
                character.gmLevel,
                privateAreaName,
                character.currentPrivateAreaType,
                EscapeGmControlBytes(line->argumentText),
                line->argumentText.size(),
                result.clientSends.size() - sendsBefore,
                outcome);
        };

        if (EqualsIgnoreCaseAscii(line->name, "help"))
        {
            const std::vector<const GmCommandEntry*> entries =
                gmCommands_.EntriesAtOrBelow(character.gmLevel);
            if (entries.empty())
            {
                const bool sent = echo(protocol::map::kMessageTypeSystem, "no gm commands available");
                logDispatch("help-empty");
                return sent;
            }

            for (const GmCommandEntry* entry : entries)
            {
                std::string line2 = "!" + entry->name;
                if (!entry->parameters.empty())
                {
                    line2 += " ";
                    line2 += entry->parameters;
                }
                if (!echo(protocol::map::kMessageTypeSystem, line2))
                {
                    logDispatch("help-echo-failed");
                    return false;
                }
            }
            logDispatch("help");
            return true;
        }

        const GmCommandEntry* entry = gmCommands_.Find(line->name);
        if (entry == nullptr)
        {
            const bool sent = refuse(line->name, "Unknown command.");
            logDispatch("unknown");
            return sent;
        }

        if (character.gmLevel < entry->permission)
        {
            const bool sent = refuse(entry->name, "You do not have permission to use this command.");
            logDispatch("denied");
            return sent;
        }

        const MapSettings& settings = ActiveMapSettings();
        if (settings.auditGmCmd != 0U && entry->permission >= settings.auditGmCmd)
        {
            static constexpr std::string_view kInsertAuditGmSql =
                "INSERT INTO audit_gm (date_time, gm_name, command, full_string) "
                "VALUES (NOW(3), ?, ?, ?) "
                "ON DUPLICATE KEY UPDATE command = VALUES(command), full_string = VALUES(full_string)";

            std::string commandTruncated = entry->name;
            TruncateUtf8Safe(commandTruncated, 40U);
            std::string rawTruncated = EscapeGmControlBytes(line->rawLine);
            TruncateUtf8Safe(rawTruncated, 200U);

            std::unique_ptr<db::ResultSet> auditResult = db::PreparedStmt(
                std::string(kInsertAuditGmSql),
                character.name,
                commandTruncated,
                rawTruncated);
            if (auditResult == nullptr)
            {
                ShowWarningFmt(
                    "gm command: audit_gm insert failed: command={} character={}",
                    entry->name,
                    character.name);
            }
        }

        if (luaRuntime_ != nullptr)
        {
            const std::vector<GmCommandArg> args = ParseGmCommandArgs(*line, entry->parameters);
            if (const std::optional<std::string> refusal = GmControlRefusal(entry->parameters, args))
            {
                const bool sent = refuse(entry->name, *refusal);
                logDispatch("control-refused");
                return sent;
            }

            // Position-bearing player lookups are refreshed at dispatch time.
            RefreshLuaPlayersInWorld();

            std::string_view      zoneName;
            const ZoneDefinition* zone = zoneRegistry_.GetZone(character.EffectiveZoneId());
            if (zone != nullptr)
            {
                zoneName = zone->zoneName;
            }

            // Scopes the invoker's batch. A GM command that zones another
            // player nests that player's OnZoneIn on its own session's depth,
            // so its derive settles there and never against the invoker.
            LuaEnpcBatchScope batchScope(luaRuntime_, *session);

            // The ferry GM command reaches the transport handler. The flag keeps a retained
            // handler from outliving this dispatch.
            const auto transportActive = std::make_shared<bool>(true);
            luaRuntime_->SetAirshipHandler([transportActive, handler = Movement().MakeAirshipHandlerForSession(result, *session, session->currentEventOwner)](const MapLuaAirshipRequest& request)
                                           {
                                               return *transportActive ? handler(request) : MapLuaAirshipResult{};
                                           });
            MapLuaRuntimeStatus status = luaRuntime_->CallGmCommand(
                *session,
                character.EffectiveZoneId(),
                zoneName,
                entry->scriptPath,
                args,
                ResolveLuaCurrentTarget(*session));
            *transportActive = false;
            luaRuntime_->SetAirshipHandler({});
            if (!status.Succeeded())
            {
                if (!refuse(entry->name, "Command failed: " + status.message))
                {
                    logDispatch("lua-error-echo-failed");
                    return false;
                }
                logDispatch("lua-error");
                return true;
            }

            const bool gmActionsApplied = ApplyLuaRuntimeActions(result, status);
            // A rejected batch still runs its earlier actions, so the snapshot
            // is rebuilt on the flag alone rather than on a successful drain.
            if (luaPlayersInWorldStale_)
            {
                luaPlayersInWorldStale_ = false;
                RefreshLuaPlayersInWorld();
            }
            batchScope.Settle(gmActionsApplied);
            if (!gmActionsApplied)
            {
                if (status.eventCoroutineId != 0)
                {
                    luaRuntime_->ReleaseCoroutine(status.eventCoroutineId);
                }
                logDispatch("actions-failed");
                return false;
            }
            if (status.eventCoroutineId != 0)
            {
                StoreLuaEventCoroutineWait(*session, status);
            }
        }

        logDispatch("ok");
        return true;
    };

    std::vector<std::string> pending = std::move(session->pendingGmCommands);
    session->pendingGmCommands.clear();
    for (const std::string& rawMessage : pending)
    {
        if (!applyOne(rawMessage))
        {
            return false;
        }
    }

    return true;
}

bool MapRuntime::ApplyLuaIntent(
    MapRuntimeResult&              result,
    const MapPacketProcessorEvent& event,
    MapRuntimeIntent               intent)
{
    if (intent == MapRuntimeIntent::OnBeginLogin)
    {
        return ApplyLuaHook(
            result,
            MapLuaHookKind::OnBeginLogin,
            event.sessionId,
            event.zoneId);
    }

    if (intent == MapRuntimeIntent::OnLogin)
    {
        return ApplyLuaHook(
            result,
            MapLuaHookKind::OnLogin,
            event.sessionId,
            event.zoneId);
    }

    if (intent == MapRuntimeIntent::OnEventStarted)
    {
        MapSession* session = sessions_.GetSession(event.sessionId);
        if (session != nullptr && session->currentEventOwner == 0 && session->currentEventName.empty())
        {
            return true;
        }
        if (session != nullptr &&
            session->currentEventOwner == (kStaticActorIdBase | static_cast<std::uint32_t>(bahamut::Command::CommandCancel21006)))
        {
            // Operand 1 is charaWork.commandCategory, not a spell id.
            // xivl-client-scripts:docs/equipment-cancel-command-contracts.md#first-operand-provenance
            const auto input = DecodeLuaParams(session->currentEventLuaParams);
            auto&      cast  = session->activeBattleCommand;
            // Normal battle actions use the category published by player_init.
            if (input.Succeeded() && !input.arguments.empty() &&
                input.arguments[0].type == MapLuaRuntimeActionArgumentType::Number &&
                input.arguments[0].numberValue == kCharacterHotbarCommandCategory &&
                session->character.has_value() && cast.CurrentState() == BattleCommandState::Casting)
            {
                AppendPlayerCastClear(result.clientSends, session->character->id);
                AppendInterruptText(
                    result.clientSends, session->character->id, cast.CurrentRequest().commandId, kInterruptAnimationId, kSpellInterruptedTextId);
                cast.Interrupt(CurrentMillisecondsUtc());
            }
            const auto ended = EndCurrentEvent(event.sessionId);
            result.clientSends.insert(result.clientSends.end(), ended.clientSends.begin(), ended.clientSends.end());
            return ended.Succeeded();
        }
        if (session != nullptr && !IsGameCommandOwner(session->currentEventOwner) && IsBattleCommandOwner(session->currentEventOwner))
        {
            const auto owner = FindActionOwner(MaskBattleCommandId(session->currentEventOwner));
            if (owner == ActionOwner::GatheringAction)
            {
                return Inventory().ApplyGatheringAction(result, event.sessionId);
            }
            if (IsBattleActionOwner(owner) && battleCommandRegistry_.IsRegistered(MaskBattleCommandId(session->currentEventOwner)))
            {
                return ApplyCommandRequest(result, event.sessionId);
            }
            if (owner == ActionOwner::SynthesisAction || owner == ActionOwner::MobTransition)
            {
                // Synthesis effects belong to the active CraftCommand session.
                result.luaRuntimeStatus.executed = false;
                const auto ended                 = EndCurrentEvent(event.sessionId);
                result.clientSends.insert(result.clientSends.end(), ended.clientSends.begin(), ended.clientSends.end());
                return ended.Succeeded();
            }
        }
        return ApplyLuaEventStarted(result, event.sessionId, event.zoneId);
    }

    if (intent == MapRuntimeIntent::OnEventUpdate)
    {
        return ApplyLuaEventUpdate(result, event.sessionId, event.zoneId);
    }

    if (intent == MapRuntimeIntent::OnKickRefused)
    {
        return ApplyKickRefusal(result, event.sessionId);
    }

    if (intent == MapRuntimeIntent::OnPushAdmission)
    {
        return ApplyPushAdmission(result, event.sessionId);
    }

    return true;
}

bool MapRuntime::ApplyLuaHook(
    MapRuntimeResult& result,
    MapLuaHookKind    hook,
    std::uint32_t     sessionId,
    std::uint32_t     zoneId)
{
    MapSession* session = sessions_.GetSession(sessionId);
    if (session == nullptr)
    {
        result.error = MapRuntimeError::MissingSession;
        return false;
    }
    if (luaRuntime_ == nullptr)
    {
        if (hook == MapLuaHookKind::OnBeginLogin && !InitializeLoginResources(*session))
        {
            result.error = MapRuntimeError::LuaRuntimeFailed;
            return false;
        }
        return true;
    }

    std::string_view      zoneName;
    const ZoneDefinition* zone = zoneRegistry_.GetZone(zoneId);
    if (zone != nullptr)
    {
        zoneName = zone->zoneName;
    }

    if (hook == MapLuaHookKind::OnBeginLogin)
    {
        HydrateActiveQuestsFromCharacter(*session);
    }

    // Scopes the whole hook so an early return below discards the deferred
    // derive instead of leaking it onto this session's next batch.
    LuaEnpcBatchScope batchScope(luaRuntime_, *session);

    MapLuaRuntimeStatus status = [&]()
    {
        GenericVarScopeExit overlay{ OverlayGenericVarsForHook(sessionId) };
        return luaRuntime_->CallPlayerHook(hook, *session, zoneId, zoneName);
    }();

    DebugLuaFmt(
        "lua: hook={} session={} zone={} zone_name=\"{}\" succeeded={} executed={} actions={} msg=\"{}\"",
        static_cast<int>(hook),
        sessionId,
        zoneId,
        zoneName,
        status.Succeeded() ? 1 : 0,
        status.executed ? 1 : 0,
        status.runtimeActions.size(),
        status.message);

    if (!status.Succeeded())
    {
        result.luaRuntimeStatus = std::move(status);
        result.error            = MapRuntimeError::LuaRuntimeFailed;
        return false;
    }

    if (status.eventCoroutineId != 0)
    {
        luaRuntime_->ReleaseCoroutine(status.eventCoroutineId);
        status.eventCoroutineId       = 0;
        status.eventCoroutineActorId  = 0;
        status.eventCoroutineWaitKind = std::nullopt;
        status.eventCoroutineSignalName.clear();
        status.eventCoroutineAlternateSignalName.clear();
        status.eventCoroutineWaitSeconds = 0.0;
    }

    if (!status.executed)
    {
        if (hook == MapLuaHookKind::OnBeginLogin && !InitializeLoginResources(*session))
        {
            SetLuaActionFailure(result, status, "OnBeginLogin equipment parameters");
            return false;
        }
        return true;
    }

    if (!Movement().ApplyLuaPlayerPosition(result, *session, status))
    {
        return false;
    }

    const bool hookActionsApplied = ApplyLuaRuntimeActions(result, status);
    // A rejected batch still runs its earlier actions, so the snapshot is
    // rebuilt on the flag alone rather than on a successful drain.
    if (luaPlayersInWorldStale_)
    {
        luaPlayersInWorldStale_ = false;
        RefreshLuaPlayersInWorld();
    }
    // Settles before the pending sends merge below so the ENpc broadcasts the
    // re-derivation queues reach this dispatch's result.
    batchScope.Settle(hookActionsApplied);
    if (!hookActionsApplied)
    {
        return false;
    }

    if (!session->pendingClientSends.empty())
    {
        result.clientSends.insert(
            result.clientSends.end(),
            std::make_move_iterator(session->pendingClientSends.begin()),
            std::make_move_iterator(session->pendingClientSends.end()));
        session->pendingClientSends.clear();
    }

    switch (hook)
    {
        case MapLuaHookKind::OnBeginLogin:
            if (!InitializeLoginResources(*session))
            {
                result.error = MapRuntimeError::LuaRuntimeFailed;
                return false;
            }
            ++session->beginLoginLuaCallCount;
            session->lastBeginLoginLuaZoneId = zoneId;
            break;
        case MapLuaHookKind::OnLogin:
            ++session->loginLuaCallCount;
            session->lastLoginLuaZoneId = zoneId;
            break;
        case MapLuaHookKind::OnZoneIn:
            ++session->zoneInLuaCallCount;
            session->lastZoneInLuaZoneId = zoneId;
            break;
        case MapLuaHookKind::OnZoneInComplete:
            break;
        case MapLuaHookKind::OnClassLevelChanged:
            break;
        case MapLuaHookKind::Quest:
            break;
        case MapLuaHookKind::Actor:
            break;
        case MapLuaHookKind::Director:
            break;
        case MapLuaHookKind::Content:
            break;
        case MapLuaHookKind::Event:
            break;
    }

    return true;
}

void MergePendingClientSends(MapRuntimeResult& result, MapSession& session)
{
    if (session.pendingClientSends.empty())
    {
        return;
    }
    result.clientSends.insert(
        result.clientSends.end(),
        std::make_move_iterator(session.pendingClientSends.begin()),
        std::make_move_iterator(session.pendingClientSends.end()));
    session.pendingClientSends.clear();
}

void AppendCraftFailureCleanup(
    MapRuntime&       runtime,
    MapRuntimeResult& result,
    MapSession&       session)
{
    if (!HasCurrentEvent(session) ||
        !IsCraftCommandOwner(session.currentEventOwner))
    {
        return;
    }

    EventRuntimeResult endResult = runtime.EndCurrentEvent(session.sessionId);
    if (!endResult.Succeeded())
    {
        result.luaRuntimeStatus.message +=
            "; CraftCommand cleanup failed: " +
            std::string(ToString(endResult.error));
        return;
    }
    result.clientSends.insert(
        result.clientSends.end(),
        std::make_move_iterator(endResult.clientSends.begin()),
        std::make_move_iterator(endResult.clientSends.end()));
}

void MapRuntime::CheckZoneInStall(MapSession& session, const std::uint64_t nowMillis)
{
    if (!session.pendingZoneIn.has_value())
    {
        return;
    }

    MapZoneInPendingState& pending = *session.pendingZoneIn;
    if (!pending.hasDispatchMillis)
    {
        // The runtime reads wall time only from the tick, so the wait starts at
        // the first tick after the dispatch.
        pending.dispatchedAtMillis = nowMillis;
        pending.hasDispatchMillis  = true;
        return;
    }

    if (pending.stallWarned || nowMillis <= pending.dispatchedAtMillis ||
        nowMillis - pending.dispatchedAtMillis < kZoneInStallWarningMillis)
    {
        return;
    }

    pending.stallWarned = true;
    ShowWarningFmt(
        "zone-in never acknowledged: sessionId={} zoneId={} privateArea=\"{}\" privateAreaType={} spawnType={:#x} pendingMillis={}",
        session.sessionId,
        pending.zoneId,
        pending.privateArea.has_value() ? *pending.privateArea : std::string(),
        pending.privateAreaType,
        pending.spawnType,
        nowMillis - pending.dispatchedAtMillis);
}

void MapRuntime::TickOnUpdate(const std::uint64_t nowMillis)
{
    if (luaRuntime_ == nullptr)
    {
        return;
    }

    for (const std::uint32_t actorId : updatables_.UpdatableIds())
    {
        UpdatableEntity* entity = updatables_.Get(actorId);
        if (entity == nullptr)
        {
            continue;
        }

        const std::uint64_t previousTickMillis = entity->lastTickMillis;
        entity->lastTickMillis                 = nowMillis;
        if (previousTickMillis == 0U || nowMillis <= previousTickMillis)
        {
            continue;
        }
        const double elapsedSeconds =
            static_cast<double>(nowMillis - previousTickMillis) / 1000.0;

        MapLuaRuntimeStatus status = luaRuntime_->FireUpdate(
            entity->actorId,
            entity->classId,
            entity->zoneId,
            entity->zoneName,
            entity->scriptPath,
            entity->position,
            elapsedSeconds);
        if (!status.Succeeded() || !status.executed)
        {
            if (status.eventCoroutineId != 0)
            {
                luaRuntime_->ReleaseCoroutine(status.eventCoroutineId);
            }
            continue;
        }

        if (status.eventCoroutineId != 0)
        {
            luaRuntime_->ReleaseCoroutine(status.eventCoroutineId);
        }

        if (status.playerPosition.has_value())
        {
            entity->position = *status.playerPosition;

            std::optional<protocol::SubPacket> move =
                protocol::map::BuildMoveActorToPositionPacket(
                    entity->actorId,
                    static_cast<float>(entity->position.x),
                    static_cast<float>(entity->position.y),
                    static_cast<float>(entity->position.z),
                    static_cast<float>(entity->position.rotation),
                    kMoveActorStateRunning);
            if (move.has_value())
            {
                std::vector<protocol::SubPacket> sends;
                sends.push_back(std::move(*move));
                // An ally owned by a content instance steers only for that
                // instance. An unowned updatable is public zone furniture.
                // FireUpdate's runtime actions are dropped above, so this hook
                // cannot warp a receiver out of the scope mid-beat.
                BroadcastToZone(
                    entity->zoneId,
                    std::move(sends),
                    0,
                    entity->position,
                    ActorBroadcastScope(entity->actorId));
            }
        }
    }
}

bool MapRuntime::PreflightLuaRuntimeActions(
    MapRuntimeResult& result, const MapLuaRuntimeStatus& status, const bool normalSpell)
{
    const auto foodCount = std::count_if(status.runtimeActions.begin(), status.runtimeActions.end(), [](const auto& action)
                                         {
                                             return action.kind == MapLuaRuntimeActionKind::PlayerUseFood;
                                         });
    if (foodCount > 1 || (foodCount == 1 && !Inventory().ReloadFoodUse(result, status.sessionId)))
    {
        SetLuaActionFailure(result, status, "food inventory/status outcome unknown");
        return false;
    }
    if (status.hook == MapLuaHookKind::BattleCommand && status.battleCommandEnmityCutMax != 0U)
    {
        const auto cutCount = std::count_if(status.runtimeActions.begin(), status.runtimeActions.end(), [](const auto& action)
                                            {
                                                return action.kind == MapLuaRuntimeActionKind::ContentActorEnmityCut;
                                            });
        if (cutCount != 1)
        {
            SetLuaActionFailure(result, status, "command requires one selected signed enmity cut");
            return false;
        }
    }
    // Refuse the entire recorded batch before its first native effect.
    for (const auto& action : status.runtimeActions)
    {
        bool writesInventory = false;
        switch (action.kind)
        {
            case MapLuaRuntimeActionKind::ItemPackageAddItem:
            case MapLuaRuntimeActionKind::ItemPackageAddItems:
            case MapLuaRuntimeActionKind::ItemPackageRemoveItem:
            case MapLuaRuntimeActionKind::ItemPackageRemoveItemAtSlot:
            case MapLuaRuntimeActionKind::ItemPackageRepairItem:
            case MapLuaRuntimeActionKind::ItemPackageRepairItemNpc:
            case MapLuaRuntimeActionKind::PlayerOpenWorldCoffer:
            case MapLuaRuntimeActionKind::ItemPackagePurchaseItem:
            case MapLuaRuntimeActionKind::EquipmentSet:
            case MapLuaRuntimeActionKind::PlayerChangeEquipment:
            case MapLuaRuntimeActionKind::CraftingFacilityPurchase:
            case MapLuaRuntimeActionKind::PlayerUseFood:
                writesInventory = true;
                break;
            default:
                break;
        }
        if (!writesInventory)
        {
            continue;
        }
        if (action.kind == MapLuaRuntimeActionKind::CraftingFacilityPurchase)
        {
            const auto* purchaser = sessions_.GetSession(status.sessionId);
            if (purchaser && (purchaser->cleanseMedicineSaving || purchaser->cleanseMedicinePending))
            {
                SetLuaActionFailure(result, status, "crafting facility selected status outcome unknown");
                return false;
            }
        }
        const auto actorId = action.kind == MapLuaRuntimeActionKind::PlayerOpenWorldCoffer || action.actorId == 0 ? status.characterId : action.actorId;
        auto*      owner   = sessions_.FindSessionByCharacterId(actorId);
        // The acting session's unknown quest settlement is read back before the
        // batch; it may have written these packages. The read is a transaction,
        // so the session is looked up again afterwards.
        if (owner && owner->questOutcomeReload && owner->sessionId == status.sessionId)
        {
            const std::uint32_t ownerId         = owner->sessionId;
            const std::uint64_t ownerGeneration = owner->registrationGeneration;
            const bool          resolved        = ResolveQuestOutcomeReload(result, status, *owner);
            owner                               = sessions_.GetSession(ownerId);
            if (!resolved || owner == nullptr || owner->registrationGeneration != ownerGeneration)
            {
                SetLuaActionFailure(result, status, "questOutcomeReloadRequired");
                return false;
            }
        }
        if (owner && !AirshipInventoryReady(*owner))
        {
            SetLuaActionFailure(result, status, "airship inventory outcome unknown");
            return false;
        }
    }
    std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> plannedPlayerStatuses;
    for (const MapLuaRuntimeAction& action : status.runtimeActions)
    {
        if (normalSpell)
        {
            const std::uint32_t actorId = action.kind == MapLuaRuntimeActionKind::PushActionResult
                                              ? action.targetActorId
                                          : action.actorId == 0U ? status.characterId
                                                                 : action.actorId;
            const MapSession*   player  = sessions_.FindSessionByCharacterId(actorId);
            const MobState*     mob     = mobs_.Get(actorId);
            if (!EncodeLuaRuntimeActionParams(action.luaParams).has_value() ||
                (player == nullptr && mob == nullptr) ||
                (player != nullptr && !player->character.has_value()))
            {
                SetLuaActionFailure(result, status, "failed to preflight normal spell action target");
                return false;
            }
            switch (action.kind)
            {
                case MapLuaRuntimeActionKind::PushActionResult:
                case MapLuaRuntimeActionKind::PlayerSetMp:
                case MapLuaRuntimeActionKind::PlayerSetTp:
                case MapLuaRuntimeActionKind::PlayerOfferRaise:
                case MapLuaRuntimeActionKind::StatusEffectAdd:
                case MapLuaRuntimeActionKind::StatusEffectRemove:
                    break;
                case MapLuaRuntimeActionKind::BattleCommandSetRecast:
                {
                    const MapSession* source = sessions_.GetSession(status.sessionId);
                    if (status.hook != MapLuaHookKind::BattleCommand || source == nullptr ||
                        source->ActorId() != status.characterId || action.actionCommandId == 0U ||
                        action.actionCommandId != status.sourceBattleCommandId)
                    {
                        SetLuaActionFailure(result, status, "invalid battle command recast override");
                        return false;
                    }
                    break;
                }
                case MapLuaRuntimeActionKind::ContentActorEnmityCut:
                    if (status.hook != MapLuaHookKind::BattleCommand ||
                        action.actionEnmityDelta >= 0 ||
                        action.actionEnmityDelta < -static_cast<std::int32_t>(status.battleCommandEnmityCutMax) ||
                        action.targetActorId != status.characterId || mob == nullptr ||
                        !TargetFind(sessions_, mobs_, status.characterId).FindSingleTarget(action.actorId, { TargetRelation::Hostile, TargetLife::Alive }).has_value())
                    {
                        SetLuaActionFailure(result, status, "failed to preflight enmity cut");
                        return false;
                    }
                    break;
                case MapLuaRuntimeActionKind::ContentActorAddBaseEnmity:
                    if (action.actorId == 0U || action.targetActorId == 0U ||
                        !TargetFind(sessions_, mobs_, status.characterId).FindSingleTarget(action.targetActorId, { TargetRelation::Any, TargetLife::Alive }).has_value())
                    {
                        SetLuaActionFailure(result, status, "failed to preflight normal spell enmity");
                        return false;
                    }
                    break;
                case MapLuaRuntimeActionKind::StatusEffectReplace:
                {
                    CharacterStatusEffect replacement;
                    replacement.statusId = action.replacementStatusEffectId;
                    if (player == nullptr || !replacement.ClientStatusId().has_value())
                    {
                        SetLuaActionFailure(result, status, "failed to preflight normal spell status replacement");
                        return false;
                    }
                    break;
                }
                case MapLuaRuntimeActionKind::StatusEffectUpdate:
                    if (player == nullptr ||
                        (!action.statusUpdateHasIdentity &&
                         player->statusEffects.Get(ToEffectId(
                             action.statusEffectId >= kCharacterStatusEffectIdBase
                                 ? action.statusEffectId - kCharacterStatusEffectIdBase
                                 : action.statusEffectId)) == nullptr))
                    {
                        SetLuaActionFailure(result, status, "failed to preflight normal spell status update");
                        return false;
                    }
                    break;
                default:
                    SetLuaActionFailure(result, status, "unsupported normal spell runtime action");
                    return false;
            }
        }
        if (action.kind == MapLuaRuntimeActionKind::StatusEffectRemove)
        {
            // A removal frees its slot for a later add in the same batch.
            const std::uint32_t removedActorId =
                action.actorId == 0 ? status.characterId : action.actorId;
            const MapSession* removedFrom = sessions_.FindSessionByCharacterId(removedActorId);
            if (removedFrom != nullptr && removedFrom->character.has_value())
            {
                // A held removal would fail mid-batch, after earlier actions and fan-outs ran.
                if (MedicineStatusChangeHeld(*removedFrom, action.statusEffectId))
                {
                    SetLuaActionFailure(
                        result, status, "failed to apply Lua runtime action StatusEffectRemove (pair preflight)");
                    return false;
                }
                const std::uint32_t removedId =
                    action.statusEffectId < kCharacterStatusEffectIdBase
                        ? action.statusEffectId + kCharacterStatusEffectIdBase
                        : action.statusEffectId;
                // Execution drops a removal whose identity no longer matches, so it frees nothing.
                const std::uint64_t liveSessionGeneration = removedFrom->registrationGeneration != 0
                                                                ? removedFrom->registrationGeneration
                                                                : removedFrom->sessionId;
                const StatusEffect* liveRemoved           = removedFrom->statusEffects.Get(ToEffectId(removedId - kCharacterStatusEffectIdBase));
                const bool          identityHolds =
                    (action.statusExpectedSessionGeneration == 0 || liveSessionGeneration == action.statusExpectedSessionGeneration) &&
                    (action.statusExpectedInstanceGeneration == 0 ||
                     (liveRemoved != nullptr && liveRemoved->instanceGeneration == action.statusExpectedInstanceGeneration));
                if (identityHolds)
                {
                    auto [removedPlan, removedInserted] = plannedPlayerStatuses.try_emplace(removedActorId);
                    if (removedInserted)
                    {
                        for (const CharacterStatusEffect& existing : removedFrom->character->statusEffects)
                        {
                            removedPlan->second.push_back(existing.statusId);
                        }
                    }
                    std::erase(removedPlan->second, removedId);
                }
            }
            continue;
        }
        if (action.kind != MapLuaRuntimeActionKind::StatusEffectAdd)
        {
            continue;
        }

        const std::uint32_t actorId =
            action.actorId == 0 ? status.characterId : action.actorId;
        if (MapSession* target = sessions_.FindSessionByCharacterId(actorId);
            target != nullptr)
        {
            if (!target->character.has_value())
            {
                SetLuaActionFailure(
                    result, status, "failed to apply Lua runtime action StatusEffectAdd (pair preflight)");
                return false;
            }

            CharacterStatusEffect candidate;
            candidate.statusId = action.statusEffectId;
            if (!candidate.ClientStatusId().has_value())
            {
                SetLuaActionFailure(
                    result, status, "failed to apply Lua runtime action StatusEffectAdd (pair preflight)");
                return false;
            }

            // A held add would fail mid-batch, after earlier actions and fan-outs ran.
            if (MedicineStatusChangeHeld(*target, action.statusEffectId))
            {
                SetLuaActionFailure(
                    result, status, "failed to apply Lua runtime action StatusEffectAdd (pair preflight)");
                return false;
            }

            auto [planned, inserted] = plannedPlayerStatuses.try_emplace(actorId);
            if (inserted)
            {
                planned->second.reserve(target->character->statusEffects.size() + 2U);
                for (const CharacterStatusEffect& existing : target->character->statusEffects)
                {
                    planned->second.push_back(existing.statusId);
                }
            }
            if (std::find(planned->second.begin(), planned->second.end(), action.statusEffectId) ==
                planned->second.end())
            {
                if (planned->second.size() >= protocol::map::kSetActorStatusAllCount)
                {
                    SetLuaActionFailure(
                        result, status, "failed to apply Lua runtime action StatusEffectAdd (pair preflight)");
                    return false;
                }
                planned->second.push_back(action.statusEffectId);
            }
            continue;
        }

        if (mobs_.Get(actorId) == nullptr)
        {
            SetLuaActionFailure(
                result, status, "failed to apply Lua runtime action StatusEffectAdd (pair preflight)");
            return false;
        }
        const std::uint32_t normalizedStatusId =
            action.statusEffectId >= kCharacterStatusEffectIdBase
                ? action.statusEffectId - kCharacterStatusEffectIdBase
                : action.statusEffectId;
        if (ToEffectId(normalizedStatusId) == EffectId::None)
        {
            SetLuaActionFailure(
                result, status, "failed to apply Lua runtime action StatusEffectAdd (pair preflight)");
            return false;
        }
    }

    return true;
}

namespace
{

// A variable or quest write the script aimed at another player.
[[nodiscard]] bool isLuaTargetedWrite(const MapLuaRuntimeAction& action) noexcept
{
    if (action.targetCharacterId == 0)
    {
        return false;
    }
    switch (action.kind)
    {
        case MapLuaRuntimeActionKind::PlayerSetVar:
        case MapLuaRuntimeActionKind::PlayerSetLocalVar:
        case MapLuaRuntimeActionKind::QuestSetFlag:
        case MapLuaRuntimeActionKind::QuestSetCounter:
            return true;
        default:
            return false;
    }
}

// The kinds that aim at a player by actor id and act on that player's session or database
// rows: the whole WorldManager family, plus the grand company writes, the only other kinds
// that persist for a session resolved from the action rather than the dispatching one. A
// trust has no client and no rows, so each of them is refused for a trust target.
[[nodiscard]] bool isLuaPlayerTargetingKind(const MapLuaRuntimeActionKind kind) noexcept
{
    switch (kind)
    {
        case MapLuaRuntimeActionKind::WorldManagerDoZoneChange:
        case MapLuaRuntimeActionKind::WorldManagerDoZoneChangeContent:
        case MapLuaRuntimeActionKind::WorldManagerJailPlayer:
        case MapLuaRuntimeActionKind::WorldManagerPardonPlayer:
        case MapLuaRuntimeActionKind::WorldManagerSetPlayerLevel:
        case MapLuaRuntimeActionKind::WorldManagerToggleImmortal:
        case MapLuaRuntimeActionKind::WorldManagerToggleGmBadge:
        case MapLuaRuntimeActionKind::WorldManagerGmBehest:
        case MapLuaRuntimeActionKind::WorldManagerGmAcceptGuildleve:
        case MapLuaRuntimeActionKind::WorldManagerGmRestoreGuildleveAllowance:
        case MapLuaRuntimeActionKind::WorldManagerWarpToPublicArea:
        case MapLuaRuntimeActionKind::WorldManagerWarpToPrivateArea:
        case MapLuaRuntimeActionKind::WorldManagerWarpToAetheryte:
        case MapLuaRuntimeActionKind::WorldManagerReleasePlayer:
        case MapLuaRuntimeActionKind::WorldManagerWarpToActor:
        case MapLuaRuntimeActionKind::WorldManagerMovePlayerToActor:
        case MapLuaRuntimeActionKind::WorldManagerSpawnActor:
        case MapLuaRuntimeActionKind::WorldManagerDespawnActor:
        case MapLuaRuntimeActionKind::WorldManagerSetActorState:
        case MapLuaRuntimeActionKind::WorldManagerSpawnAmbientMob:
        case MapLuaRuntimeActionKind::WorldManagerDespawnAmbientMob:
        case MapLuaRuntimeActionKind::WorldManagerDoPlayerMoveInZone:
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellCreate:
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellModify:
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellDisband:
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellChangeActive:
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellInviteMember:
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellCancelInvite:
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellLeave:
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellKick:
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellRankChange:
        case MapLuaRuntimeActionKind::WorldManagerRequestPartyChange:
        case MapLuaRuntimeActionKind::WorldManagerRequestGroupInviteResult:
        case MapLuaRuntimeActionKind::WorldManagerRequestTradeOffer:
        case MapLuaRuntimeActionKind::WorldManagerRequestTradeCancel:
        case MapLuaRuntimeActionKind::WorldManagerRequestTradeAccept:
        case MapLuaRuntimeActionKind::PlayerSetGrandCompany:
        case MapLuaRuntimeActionKind::PlayerInductGrandCompanyRecruit:
            return true;
        default:
            return false;
    }
}

// The status the apply functions read for a write aimed at another player:
// that player's session, character and zone, with the originating hook.
[[nodiscard]] MapLuaRuntimeStatus makeTargetLuaStatus(const MapLuaRuntimeStatus& status, const MapSession& target)
{
    MapLuaRuntimeStatus targetStatus;
    targetStatus.hook              = status.hook;
    targetStatus.scriptPath        = status.scriptPath;
    targetStatus.functionName      = status.functionName;
    targetStatus.sessionId         = target.sessionId;
    targetStatus.sessionGeneration = target.registrationGeneration;
    targetStatus.characterId       = target.ActorId();
    targetStatus.zoneId            = target.zoneId;
    return targetStatus;
}

} // namespace

bool MapRuntime::ApplyLuaRuntimeActions(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    NpcRepairEventContext*     npcRepair)
{
    // Validate the ride command before its music, message, pose or speed effects.
    if (status.scriptPath == "commands/client/ChocoboRideCommand")
    {
        MapSession* session = sessions_.GetSession(status.sessionId);
        if (session != nullptr && session->character.has_value())
        {
            const bool         wasMounted     = session->character->chocobo.mountState != kCharacterMountStateNone ||
                                                session->character->actorState == protocol::map::kSetActorStateMounted;
            const bool         wasRentalMount = session->character->chocobo.mountState == kCharacterMountStateChocobo;
            const auto         nowSeconds     = CurrentSecondsUtc();
            const bool         expired        = session->character->chocobo.rentalExpireTime != 0U &&
                                                nowSeconds >= session->character->chocobo.rentalExpireTime;
            EventRuntimeResult expiry         = ExpirePlayerRental(*this, *session, zoneRegistry_, nowSeconds);
            if (!AppendLuaActionResult(result, status, std::move(expiry), "expire rental"))
            {
                return false;
            }
            if (expired && wasRentalMount)
            {
                if (!AppendLuaActionResult(result, status, SendGameMessageWithActor(status.sessionId, kWorldMasterActorId, session->character->id, kWorldMasterActorId, kRentalDismountTextId, protocol::map::kMessageTypeSystem), "rental dismount"))
                {
                    return false;
                }
                return AppendLuaActionResult(result, status, EndCurrentEvent(status.sessionId), "EndEvent");
            }
            // The client owns distinct mount (12014) and dismount (12015) commands that
            // share one script; a request that matches the current state is a no-op
            // rather than the opposite action. Other owners keep toggle behavior.
            const bool mountIntent    = session->currentEventOwner == (kStaticActorIdBase | 12014U);
            const bool dismountIntent = session->currentEventOwner == (kStaticActorIdBase | 12015U);
            if ((mountIntent && wasMounted) || (dismountIntent && !wasMounted))
            {
                return AppendLuaActionResult(result, status, EndCurrentEvent(status.sessionId), "EndEvent");
            }
            if (!wasMounted)
            {
                const bool goobbue    = !session->currentEventLuaParams.empty() &&
                                        session->currentEventLuaParams.front() == protocol::game::support::LUA_PARAM_TRUE;
                const auto mountState = goobbue ? kCharacterMountStateGoobbue : kCharacterMountStateChocobo;
                if (!CanPlayerMount(*session, zoneRegistry_, mobs_, mountState, nowSeconds))
                {
                    if (!AppendLuaActionResult(result, status, SendGameMessage(status.sessionId, session->character->id, kWorldMasterActorId, goobbue ? kGoobbueMountRefusal : kChocoboMountRefusal, protocol::map::kMessageTypeSystem), "mount refusal"))
                    {
                        return false;
                    }
                    return AppendLuaActionResult(result, status, EndCurrentEvent(status.sessionId), "EndEvent");
                }
            }
        }
    }
    const bool refreshTruthVisibility = !refreshingTruthGatheringActors_ &&
                                        status.characterId != 0 &&
                                        std::any_of(
                                            status.runtimeActions.begin(), status.runtimeActions.end(), [&status](const MapLuaRuntimeAction& action)
                                            {
                                                const std::uint32_t target =
                                                    action.actorId == 0 ? status.characterId : action.actorId;
                                                if (target != status.characterId)
                                                {
                                                    return false;
                                                }
                                                const bool truthId = action.statusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::GatheringTruth) ||
                                                                     (action.statusEffectId >= kCharacterStatusEffectIdBase &&
                                                                      action.statusEffectId - kCharacterStatusEffectIdBase ==
                                                                          static_cast<std::uint32_t>(bahamut::StatusEffect::GatheringTruth)) ||
                                                                     action.replacementStatusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::GatheringTruth) ||
                                                                     (action.replacementStatusEffectId >= kCharacterStatusEffectIdBase &&
                                                                      action.replacementStatusEffectId - kCharacterStatusEffectIdBase ==
                                                                          static_cast<std::uint32_t>(bahamut::StatusEffect::GatheringTruth));
                                                return truthId &&
                                                       (action.kind == MapLuaRuntimeActionKind::StatusEffectAdd ||
                                                        action.kind == MapLuaRuntimeActionKind::StatusEffectRemove ||
                                                        action.kind == MapLuaRuntimeActionKind::StatusEffectUpdate ||
                                                        action.kind == MapLuaRuntimeActionKind::StatusEffectReplace);
                                            });
    if (!PreflightLuaRuntimeActions(result, status))
    {
        return false;
    }
    // A Truth callback prepares complete native actor output before Lua records its hint.
    if (auto* session = sessions_.GetSession(status.sessionId); session && session->pendingTruthRevealOutput)
    {
        MergePendingClientSends(result, *session);
        session->pendingTruthRevealOutput = false;
    }

    // These native sinks own START/COMMIT. The known synchronous Warp
    // frame must remain the sole owner of generic-variable completion.
    const auto ownsNativeTransaction = [](const MapLuaRuntimeAction& candidate)
    {
        switch (candidate.kind)
        {
            case MapLuaRuntimeActionKind::ItemPackageAddItem:
            case MapLuaRuntimeActionKind::ItemPackageAddItems:
            case MapLuaRuntimeActionKind::ItemPackageRemoveItem:
            case MapLuaRuntimeActionKind::ItemPackageRemoveItemAtSlot:
            case MapLuaRuntimeActionKind::ItemPackageRepairItem:
            case MapLuaRuntimeActionKind::ItemPackageRepairItemNpc:
            case MapLuaRuntimeActionKind::PlayerOpenWorldCoffer:
            case MapLuaRuntimeActionKind::ItemPackagePurchaseItem:
            case MapLuaRuntimeActionKind::EquipmentSet:
            case MapLuaRuntimeActionKind::PlayerSetClassJob:
            case MapLuaRuntimeActionKind::PlayerChangeJob:
            case MapLuaRuntimeActionKind::PlayerChangeEquipment:
            case MapLuaRuntimeActionKind::PlayerEquipAbility:
            case MapLuaRuntimeActionKind::PlayerAddExp:
            case MapLuaRuntimeActionKind::PlayerClaimCaravanReward:
            case MapLuaRuntimeActionKind::PlayerReleaseCofferLoot:
            case MapLuaRuntimeActionKind::WorldManagerSetPlayerLevel:
            case MapLuaRuntimeActionKind::PlayerSimulateBattleNpcKill:
            case MapLuaRuntimeActionKind::ContentActorSetHp:
            case MapLuaRuntimeActionKind::QuestTransition:
            case MapLuaRuntimeActionKind::QuestOutcome:
            case MapLuaRuntimeActionKind::PlayerCompleteQuest:
            case MapLuaRuntimeActionKind::DirectorUpdateGuildleveAim:
            case MapLuaRuntimeActionKind::DirectorStartGuildleve:
            case MapLuaRuntimeActionKind::DirectorEndGuildleve:
            case MapLuaRuntimeActionKind::DirectorAbandonGuildleve:
            case MapLuaRuntimeActionKind::DirectorEnd:
            case MapLuaRuntimeActionKind::TradeCloseTransaction:
            case MapLuaRuntimeActionKind::CraftingFacilityPurchase:
            case MapLuaRuntimeActionKind::PlayerUseFood:
                return true;
            case MapLuaRuntimeActionKind::PlayerAddQuest:
                return candidate.questRecruitCompany != 0;
            default:
                return false;
        }
    };
    // An unknown quest settlement may already own these rows.
    const auto conflictsWithQuestOutcome = [](const MapLuaRuntimeAction& candidate)
    {
        if (IsLuaInventoryOperationAction(candidate))
        {
            return true;
        }
        switch (candidate.kind)
        {
            case MapLuaRuntimeActionKind::PlayerOpenWorldCoffer:
            case MapLuaRuntimeActionKind::ItemPackagePurchaseItem:
            case MapLuaRuntimeActionKind::PlayerAddExp:
            case MapLuaRuntimeActionKind::PlayerClaimCaravanReward:
            case MapLuaRuntimeActionKind::PlayerReleaseCofferLoot:
            case MapLuaRuntimeActionKind::WorldManagerSetPlayerLevel:
            case MapLuaRuntimeActionKind::QuestTransition:
            case MapLuaRuntimeActionKind::QuestOutcome:
            case MapLuaRuntimeActionKind::QuestNextPhase:
            case MapLuaRuntimeActionKind::QuestSetFlag:
            case MapLuaRuntimeActionKind::QuestIncCounter:
            case MapLuaRuntimeActionKind::QuestSetCounter:
            case MapLuaRuntimeActionKind::QuestClearData:
            case MapLuaRuntimeActionKind::QuestClearFlags:
            case MapLuaRuntimeActionKind::PlayerAddQuest:
            case MapLuaRuntimeActionKind::PlayerCompleteQuest:
            case MapLuaRuntimeActionKind::PlayerAbandonQuest:
            case MapLuaRuntimeActionKind::PlayerRemoveCompletedQuest:
                return true;
            default:
                return false;
        }
    };

    std::size_t index = 0;
    while (index < status.runtimeActions.size())
    {
        const MapLuaRuntimeAction& action = status.runtimeActions[index];
        if (outerGenericVars_ && ownsNativeTransaction(action))
        {
            SetLuaActionFailure(result, status, "native transaction refused inside owning Warp");
            return false;
        }
        // A write aimed at another player is judged against that player's session.
        const bool  targeted         = isLuaTargetedWrite(action);
        MapSession* held             = targeted ? sessions_.FindSessionByCharacterId(action.targetCharacterId)
                                                : sessions_.GetSession(status.sessionId);
        const bool  endingEnlistment = held && held->questOutcomeReload && action.kind == MapLuaRuntimeActionKind::EndEvent &&
                                       (held->questOutcomeReload->questId == GrandCompanyEnlistmentQuest(1U) ||
                                        held->questOutcomeReload->questId == GrandCompanyEnlistmentQuest(2U) ||
                                        held->questOutcomeReload->questId == GrandCompanyEnlistmentQuest(3U));
        if (held != nullptr && held->questOutcomeReload &&
            (conflictsWithQuestOutcome(action) || WritesHeldQuestVar(*held, action) || endingEnlistment))
        {
            // Reload packets for another player go to that player, not the caller.
            const std::size_t reloadStart = result.clientSends.size();
            if (targeted)
            {
                result.recipientScopes.try_emplace(held->sessionId, held->ipcScope);
            }
            const std::uint32_t heldSessionId = held->sessionId;
            if (!ResolveQuestOutcomeReload(result, targeted ? makeTargetLuaStatus(status, *held) : status, *held))
            {
                SetLuaActionFailure(result, status, "questOutcomeReloadRequired");
                return false;
            }
            if (targeted)
            {
                runtime_detail::AddressUntargetedSends(result.clientSends, reloadStart, heldSessionId);
            }
        }
        const auto isStarterAction = [](const MapLuaRuntimeAction& candidate)
        {
            return candidate.kind == MapLuaRuntimeActionKind::ItemPackageAddItem ||
                   candidate.kind == MapLuaRuntimeActionKind::ItemPackageAddItems ||
                   candidate.kind == MapLuaRuntimeActionKind::EquipmentSet ||
                   (candidate.kind == MapLuaRuntimeActionKind::PlayerSetVar &&
                    candidate.varName == kStarterArcherArrowsVar && candidate.varValue == 1 &&
                    candidate.varExpiry == 0);
        };
        const MapSession* starterSession = sessions_.GetSession(status.sessionId);
        if (status.hook == MapLuaHookKind::OnBeginLogin && starterSession != nullptr &&
            starterSession->character.has_value() && starterSession->character->playTime == 0 &&
            isStarterAction(action))
        {
            const std::size_t start = index;
            while (index < status.runtimeActions.size() && isStarterAction(status.runtimeActions[index]))
            {
                ++index;
            }
            if (!Inventory().ApplyLuaStarterLoadoutActions(result, status, std::span<const MapLuaRuntimeAction>(status.runtimeActions.data() + start, index - start)))
            {
                return false;
            }
            continue;
        }
        // PushActionResult is collected by the battle resolver after all
        // prerequisite state/resource actions succeed; it is not itself a
        // native operation.
        if (action.kind == MapLuaRuntimeActionKind::PushActionResult)
        {
            ++index;
            continue;
        }
        if (!IsLuaInventoryOperationAction(action))
        {
            if (!ApplyLuaRuntimeAction(result, status, action, npcRepair))
            {
                if (action.kind == MapLuaRuntimeActionKind::DirectorEndGuildleve ||
                    action.kind == MapLuaRuntimeActionKind::DirectorAbandonGuildleve)
                {
                    MapSession* session  = sessions_.GetSession(status.sessionId);
                    auto*       director = session != nullptr ? FindGuildleveDirector(*session, action.actorId) : nullptr;
                    if (director != nullptr && director->guildleve->pendingTerminalJournal && index + 1 < status.runtimeActions.size())
                    {
                        const auto& next = status.runtimeActions[index + 1];
                        if (next.kind == MapLuaRuntimeActionKind::DirectorEnd && next.actorId == action.actorId)
                        {
                            director->guildleve->endRequested = true;
                        }
                    }
                }
                if (action.kind == MapLuaRuntimeActionKind::TradeCloseTransaction ||
                    action.kind == MapLuaRuntimeActionKind::PlayerEquipAbility ||
                    action.kind == MapLuaRuntimeActionKind::WorldManagerWarpToAetheryte)
                {
                    ++index;
                    while (index < status.runtimeActions.size())
                    {
                        const MapLuaRuntimeAction& cleanupAction = status.runtimeActions[index];
                        if (cleanupAction.kind == MapLuaRuntimeActionKind::EndEvent)
                        {
                            static_cast<void>(ApplyLuaRuntimeAction(result, status, cleanupAction));
                        }
                        ++index;
                    }
                }
                return false;
            }

            ++index;
            continue;
        }

        const std::size_t start = index;
        while (index < status.runtimeActions.size() && IsLuaInventoryOperationAction(status.runtimeActions[index]))
        {
            ++index;
        }

        if (!Inventory().ApplyLuaInventoryOperationActions(
                result,
                status,
                std::span<const MapLuaRuntimeAction>(
                    status.runtimeActions.data() + start,
                    index - start)))
        {
            return false;
        }
    }

    const MapSession* starterSession = sessions_.GetSession(status.sessionId);
    if (status.hook == MapLuaHookKind::OnBeginLogin && starterSession != nullptr &&
        starterSession->character.has_value() && starterSession->character->playTime == 0 &&
        starterSession->character->parameters.mainSkill == ClassId::Arc &&
        !HasStarterArcherArrowsMarker(*starterSession->character))
    {
        SetLuaActionFailure(result, status, "starter arrow grant incomplete");
        return false;
    }

    if (refreshTruthVisibility)
    {
        MapSession* session = sessions_.GetSession(status.sessionId);
        if (session != nullptr && session->character.has_value())
        {
            refreshingTruthGatheringActors_ = true;
            const bool refreshed            = StreamNearbyZoneActors(result, *session);
            refreshingTruthGatheringActors_ = false;
            if (!refreshed)
            {
                return false;
            }
        }
    }
    return true;
}

bool MapRuntime::ApplyLuaRuntimeAction(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action,
    NpcRepairEventContext*     npcRepair)
{
    const auto actionScope = CaptureMapActionScope(sessions_, status.sessionId, status.sessionGeneration);
    if (const auto* recipient = sessions_.FindSessionByCharacterId(action.actorId))
    {
        // A trust has no client and no database rows, so nothing aimed at it may apply.
        if (recipient->isClientless && isLuaPlayerTargetingKind(action.kind))
        {
            ShowWarningFmt("lua: action kind={} refused, target {} is a trust", static_cast<int>(action.kind), action.actorId);
            SetLuaActionFailure(result, status, "Lua runtime action target is a trust");
            return false;
        }
        result.recipientScopes.try_emplace(recipient->sessionId, recipient->ipcScope);
    }
    if (isLuaTargetedWrite(action))
    {
        // The write lands on the target's session, which the apply functions
        // find from the target's status; the caller's variables stay untouched.
        MapSession* target = sessions_.FindSessionByCharacterId(action.targetCharacterId);
        if (target == nullptr || !target->character.has_value())
        {
            SetLuaActionFailure(result, status, "Lua runtime action target is not on this map process");
            return false;
        }
        if (target->isClientless)
        {
            ShowWarningFmt("lua: action kind={} refused, target {} is a trust", static_cast<int>(action.kind), action.targetCharacterId);
            SetLuaActionFailure(result, status, "Lua runtime action target is a trust");
            return false;
        }
        result.recipientScopes.try_emplace(target->sessionId, target->ipcScope);
        const MapLuaRuntimeStatus targetStatus  = makeTargetLuaStatus(status, *target);
        const std::uint32_t       targetSession = target->sessionId;
        const std::size_t         sendsStart    = result.clientSends.size();
        bool                      applied       = false;
        switch (action.kind)
        {
            case MapLuaRuntimeActionKind::PlayerSetVar:
                applied = ApplyLuaPlayerSetVar(result, targetStatus, action);
                break;
            case MapLuaRuntimeActionKind::PlayerSetLocalVar:
                applied = ApplyLuaPlayerSetLocalVar(result, targetStatus, action);
                break;
            case MapLuaRuntimeActionKind::QuestSetFlag:
                applied = ApplyLuaQuestSetFlag(result, targetStatus, action);
                break;
            default:
                applied = ApplyLuaQuestSetCounter(result, targetStatus, action);
                break;
        }
        // Completion and reload packets carry no target id; address them to
        // the target so they do not fall to the caller.
        runtime_detail::AddressUntargetedSends(result.clientSends, sendsStart, targetSession);
        return applied;
    }
    if (result.scope.kind == bahamut::ipc::MessageScope::Session &&
        result.scope.sessionId == status.sessionId && CaptureMapSessionScope(sessions_, status.sessionId) != result.scope)
    {
        SetLuaActionFailure(result, status, "session scope changed");
        return false;
    }
    std::optional<std::vector<std::uint8_t>> encodedLuaParams =
        EncodeLuaRuntimeActionParams(action.luaParams);
    if (!encodedLuaParams.has_value())
    {
        SetLuaActionFailure(result, status, "failed to encode Lua runtime action params");
        return false;
    }

    switch (action.kind)
    {
        case MapLuaRuntimeActionKind::PlayerOpenWorldCoffer:
            return AppendLuaActionResult(result, status, OpenWorldCoffer(status.sessionId, action.actorId), "OpenWorldCoffer");
        case MapLuaRuntimeActionKind::PlayerUseFood:
            return Inventory().ApplyLuaPlayerUseFood(result, status, action);
        case MapLuaRuntimeActionKind::SendGameMessage:
            return ApplyLuaSendGameMessage(result, status, action, *encodedLuaParams);
        case MapLuaRuntimeActionKind::SendGameMessageCustomSender:
            return ApplyLuaSendGameMessageCustomSender(result, status, action, *encodedLuaParams);
        case MapLuaRuntimeActionKind::SendGameMessageDisplayIdSender:
            return ApplyLuaSendGameMessageDisplayIdSender(result, status, action, *encodedLuaParams);
        case MapLuaRuntimeActionKind::SendMessage:
            return ApplyLuaSendMessage(result, status, action);
        case MapLuaRuntimeActionKind::ItemPackageRemoveItemAtSlot:
            return ApplyLuaItemPackageRemoveItemAtSlot(result, status, action);
        case MapLuaRuntimeActionKind::ItemPackageRepairItem:
            return ApplyLuaItemPackageRepairItem(result, status, action);
        case MapLuaRuntimeActionKind::ItemPackageRepairItemNpc:
            return ApplyLuaItemPackageRepairItemNpc(result, status, action, npcRepair);
        case MapLuaRuntimeActionKind::ItemPackagePurchaseItem:
            return ApplyLuaItemPackagePurchaseItem(result, status, action);
        case MapLuaRuntimeActionKind::ItemPackageRemoveItem:
            return ApplyLuaItemPackageRemoveItem(result, status, action);
        case MapLuaRuntimeActionKind::ItemPackageAddItem:
            return ApplyLuaItemPackageAddItem(result, status, action);
        case MapLuaRuntimeActionKind::EquipmentSet:
            return ApplyLuaEquipmentSet(result, status, action);
        case MapLuaRuntimeActionKind::StatusEffectAdd:
            return ApplyLuaStatusEffectAdd(result, status, action);
        case MapLuaRuntimeActionKind::StatusEffectRemove:
            return ApplyLuaStatusEffectRemove(result, status, action);
        case MapLuaRuntimeActionKind::StatusEffectReplace:
            return ApplyLuaStatusEffectReplace(result, status, action);
        case MapLuaRuntimeActionKind::StatusEffectUpdate:
            return ApplyLuaStatusEffectUpdate(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSetHp:
            return ApplyLuaPlayerSetHp(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSetMaxHp:
            return ApplyLuaPlayerSetMaxHp(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSetMp:
            return ApplyLuaPlayerSetMp(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSetMaxMp:
            return ApplyLuaPlayerSetMaxMp(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSetTp:
            return ApplyLuaPlayerSetTp(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSetClassJob:
            return ApplyLuaPlayerSetClassJobEffects(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSetGrandCompany:
        case MapLuaRuntimeActionKind::PlayerInductGrandCompanyRecruit:
            return ApplyLuaPlayerGrandCompany(result, status, action);
        case MapLuaRuntimeActionKind::PlayerChangeEquipment:
            return Inventory().ApplyLuaPlayerChangeEquipment(result, status, action);
        case MapLuaRuntimeActionKind::PlayerExamine:
            return Inventory().ApplyLuaPlayerExamine(result, status, action);
        case MapLuaRuntimeActionKind::PlayerChangeJob:
            return ApplyLuaPlayerChangeJob(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSetBonusPointAllocation:
            return ApplyLuaPlayerSetBonusPointAllocation(result, status, action);
        case MapLuaRuntimeActionKind::PlayerRaise:
            return ApplyLuaPlayerRaise(result, status, action);
        case MapLuaRuntimeActionKind::PlayerOfferRaise:
            // Recorded only; the battle tick publishes it after the cast resolves.
            return true;
        case MapLuaRuntimeActionKind::PlayerResetRecasts:
            return ApplyLuaPlayerResetRecasts(result, status, action);
        case MapLuaRuntimeActionKind::PlayerResolveRaiseOffer:
        case MapLuaRuntimeActionKind::PlayerResolvePartyTeleportOffer:
        {
            ApplyConfirmationAnswer(result, status.sessionId, action.kind == MapLuaRuntimeActionKind::PlayerResolvePartyTeleportOffer, action.confirmationVariation, action.confirmationAnswer);
            return result.Succeeded();
        }
        case MapLuaRuntimeActionKind::PlayerReturnHome:
            return ApplyLuaPlayerReturnHome(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerDoPlayerMoveInZone:
            return Movement().ApplyLuaWorldManagerMoveInZone(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerDoZoneChange:
            return Movement().ApplyLuaWorldManagerZoneChange(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerJailPlayer:
            return Movement().ApplyLuaWorldManagerJailPlayer(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerPardonPlayer:
            return Movement().ApplyLuaWorldManagerPardonPlayer(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerSetPlayerLevel:
            return ApplyLuaWorldManagerSetPlayerLevel(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerToggleImmortal:
            return ApplyLuaWorldManagerToggleImmortal(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerToggleGmBadge:
            return ApplyLuaWorldManagerToggleGmBadge(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerGmBehest:
            return ApplyLuaWorldManagerGmBehest(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerGmAcceptGuildleve:
            return ApplyLuaWorldManagerGmAcceptGuildleve(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerGmRestoreGuildleveAllowance:
            return ApplyLuaWorldManagerGmRestoreGuildleveAllowance(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerWarpToPublicArea:
            return Movement().ApplyLuaWorldManagerWarpToPublicArea(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerWarpToPrivateArea:
            return Movement().ApplyLuaWorldManagerWarpToPrivateArea(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerWarpToAetheryte:
            return Movement().ApplyLuaWorldManagerWarpToAetheryte(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerReleasePlayer:
            return Movement().ApplyLuaWorldManagerReleasePlayer(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerWarpToActor:
            return Movement().ApplyLuaWorldManagerWarpToActor(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerMovePlayerToActor:
            return Movement().ApplyLuaWorldManagerMovePlayerToActor(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerSpawnActor:
            return ApplyLuaWorldManagerSpawnActor(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerDespawnActor:
            return ApplyLuaWorldManagerDespawnActor(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerSetActorState:
            return ApplyLuaWorldManagerSetActorState(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerSpawnAmbientMob:
            return ApplyLuaWorldManagerSpawnAmbientMob(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerDespawnAmbientMob:
            return ApplyLuaWorldManagerDespawnAmbientMob(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerDoZoneChangeContent:
            return Movement().ApplyLuaWorldManagerContentZoneChange(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSetNpcLinkshellState:
            return ApplyLuaPlayerSetNpcLinkshellState(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSimulateBattleNpcKill:
            return ApplyLuaPlayerSimulateBattleNpcKill(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellCreate:
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellModify:
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellDisband:
            return ApplyLuaWorldManagerRequestLinkshellOperation(result, status, action, actionScope);
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellChangeActive:
            AppendMapBackendSend(result, actionScope, bahamut::ipc::LinkshellChange{ status.sessionId, action.linkshellName });
            return true;
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellInviteMember:
            AppendMapBackendSend(result, actionScope, bahamut::ipc::LinkshellInvite{ status.sessionId, action.memberActorId, action.linkshellName, action.linkshellMemberName });
            return true;
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellCancelInvite:
            AppendMapBackendSend(result, actionScope, bahamut::ipc::LinkshellInviteCancel{ status.sessionId });
            return true;
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellLeave:
            AppendMapBackendSend(result, actionScope, bahamut::ipc::LinkshellLeave{ status.sessionId, false, action.linkshellName, "" });
            return true;
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellKick:
            AppendMapBackendSend(result, actionScope, bahamut::ipc::LinkshellLeave{ status.sessionId, true, action.linkshellName, action.linkshellMemberName });
            return true;
        case MapLuaRuntimeActionKind::WorldManagerRequestLinkshellRankChange:
            AppendMapBackendSend(result, actionScope, bahamut::ipc::LinkshellRankChange{ status.sessionId, action.linkshellMemberName, action.linkshellName, action.linkshellRank });
            return true;
        case MapLuaRuntimeActionKind::WorldManagerRequestPartyChange:
            return Social().ApplyLuaWorldManagerPartyChange(result, status, action);
        case MapLuaRuntimeActionKind::WorldManagerRequestGroupInviteResult:
            AppendMapBackendSend(result, actionScope, bahamut::ipc::GroupInviteResult{ status.sessionId, action.groupType, action.groupInviteResult });
            return true;
        case MapLuaRuntimeActionKind::WorldManagerRequestTradeOffer:
            return ApplyLuaWorldManagerRequestTradeOffer(result, status, action, actionScope);
        case MapLuaRuntimeActionKind::WorldManagerRequestTradeCancel:
            if (const MapSession* session = sessions_.GetSession(status.sessionId);
                session != nullptr && session->activeTradeTransaction.has_value())
            {
                AppendMapBackendSend(result, actionScope, bahamut::ipc::TradeCancel{ status.sessionId, session->activeTradeTransaction->relationGroupId });
            }
            return true;
        case MapLuaRuntimeActionKind::WorldManagerRequestTradeAccept:
            return ApplyLuaWorldManagerRequestTradeAccept(result, status, action, actionScope);
        case MapLuaRuntimeActionKind::PlayerSetPartySign:
            return ApplyLuaPlayerSetPartySign(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSetAway:
            return ApplyLuaPlayerSetAway(result, status, action);
        case MapLuaRuntimeActionKind::SetActorQuestGraphic:
            return AppendLuaActionResult(
                result,
                status,
                SetActorQuestGraphic(
                    status.sessionId,
                    action.actorId,
                    action.questGraphic),
                "SetActorQuestGraphic");
        case MapLuaRuntimeActionKind::ActorPlayBgAnimation:
            return AppendLuaActionResult(
                result,
                status,
                PlayBGAnimation(status.sessionId, action.actorId, action.message, action.bgAnimationOffsetSeconds, action.bgAnimationPlainFirst),
                "PlayBGAnimation");
        case MapLuaRuntimeActionKind::SetEventStatus:
            return ApplyLuaSetEventStatus(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSpawnTrust:
            return ApplyLuaPlayerSpawnTrust(result, status, action);
        case MapLuaRuntimeActionKind::PlayerDespawnTrust:
            return ApplyLuaPlayerDespawnTrust(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSetTrustLoadout:
            return ApplyLuaPlayerSetTrustLoadout(result, status, action);
        case MapLuaRuntimeActionKind::PlayerOrderTrust:
            return ApplyLuaPlayerOrderTrust(result, status, action);
        case MapLuaRuntimeActionKind::SpawnRetainer:
            return ApplyLuaSpawnRetainer(result, status, action);
        case MapLuaRuntimeActionKind::RefreshRetainerRoster:
            AppendMapBackendSend(result, actionScope, bahamut::ipc::RetainerRosterChanged{ status.sessionId });
            return true;
        case MapLuaRuntimeActionKind::DespawnRetainer:
            return AppendLuaActionResult(
                result,
                status,
                DespawnRetainer(status.sessionId),
                "DespawnRetainer");
        case MapLuaRuntimeActionKind::SendUserData:
            return AppendLuaActionResult(
                result,
                status,
                SendUserData(
                    status.sessionId,
                    *encodedLuaParams),
                "SendUserData");
        case MapLuaRuntimeActionKind::RunEventFunction:
            return ApplyLuaRunEventFunction(result, status, action, *encodedLuaParams);
        case MapLuaRuntimeActionKind::KickEvent:
            return ApplyLuaKickEvent(result, status, action, *encodedLuaParams);
        case MapLuaRuntimeActionKind::KickCommandEvent:
            return ApplyLuaKickCommandEvent(result, status, action, *encodedLuaParams);
        case MapLuaRuntimeActionKind::TradeAccept:
            return AppendLuaActionResult(
                result,
                status,
                Inventory().AcceptTrade(status.sessionId, action.tradeAccepted),
                "TradeAccept");
        case MapLuaRuntimeActionKind::TradeAddItem:
            return ApplyLuaTradeAddItem(result, status, action);
        case MapLuaRuntimeActionKind::TradeRemoveItem:
            return AppendLuaActionResult(
                result,
                status,
                Inventory().RemoveTradeItem(status.sessionId, action.tradeSlot),
                "TradeRemoveItem");
        case MapLuaRuntimeActionKind::TradeClearItems:
            return AppendLuaActionResult(
                result,
                status,
                Inventory().ClearTradeItems(status.sessionId),
                "TradeClearItems");
        case MapLuaRuntimeActionKind::TradeCloseTransaction:
            return ApplyLuaTradeCloseTransaction(result, status, actionScope);
        case MapLuaRuntimeActionKind::EndEvent:
            return ApplyLuaEndEvent(result, status);
        case MapLuaRuntimeActionKind::PlayerDisengage:
            return AppendLuaActionResult(
                result,
                status,
                DisengagePlayer(status.sessionId),
                "Disengage");
        case MapLuaRuntimeActionKind::PlayerChangeState:
            return AppendLuaActionResult(
                result,
                status,
                ChangePlayerState(status.sessionId, action.actorState),
                "ChangeState");
        case MapLuaRuntimeActionKind::PlayerSetBattleMode:
            return AppendLuaActionResult(
                result,
                status,
                SetPlayerBattleMode(status.sessionId, action.modeCommandId),
                "SetBattleMode");
        case MapLuaRuntimeActionKind::PlayerDoEmote:
            return ApplyLuaPlayerDoEmote(result, status, action);
        case MapLuaRuntimeActionKind::PlayerChangeMusic:
            return ApplyLuaPlayerChangeMusic(result, status, action);
        case MapLuaRuntimeActionKind::PlayerBlockInformationRequests:
            return AppendLuaActionResult(
                result,
                status,
                BlockInformationRequests(
                    status.sessionId,
                    status.characterId,
                    action.informationBlockSeconds),
                "BlockInformationRequests");
        case MapLuaRuntimeActionKind::PlayerPlayAnimation:
            return AppendLuaActionResult(
                result,
                status,
                PlayAnimationOnActor(
                    status.sessionId,
                    status.characterId,
                    action.animationId),
                "PlayAnimation");
        case MapLuaRuntimeActionKind::CraftingStepResult:
            return ApplyLuaCraftingStepResult(result, status, action);
        case MapLuaRuntimeActionKind::CraftingCompletion:
            return ApplyLuaCraftingCompletion(result, status, action);
        case MapLuaRuntimeActionKind::CraftingOrb:
            return AppendLuaActionResult(
                result, status, Inventory().SetCraftingOrb(status.sessionId, static_cast<std::uint8_t>(action.itemId & 0xffU)), "CraftingOrb");
        case MapLuaRuntimeActionKind::ReloadScriptFile:
        {
            if (luaRuntime_ == nullptr)
            {
                result.error = MapRuntimeError::LuaRuntimeFailed;
                return false;
            }
            // reloadGlobal sends no reply and fails the action. reloadScript
            // names its command in the message and replies in that name.
            const std::string& command = action.message;
            const auto         echo    = [&](std::uint32_t messageType, std::string_view text) -> bool
            {
                if (!AppendCommandEcho(status.characterId, messageType, "[" + command + "] ", text, result.clientSends))
                {
                    result.error = MapRuntimeError::PacketBuildFailed;
                    return false;
                }
                return true;
            };

            // reloadGlobal keeps its reach: only a file directly under globals/.
            if (command.empty() && action.reloadScriptPath.rfind("globals/", 0) != 0)
            {
                result.error = MapRuntimeError::LuaRuntimeFailed;
                return false;
            }

            if (!command.empty())
            {
                // A reload cancels every parked script on this process, so a run
                // of any content blocks it, not only a run of the reloaded file.
                for (const std::uint32_t sessionId : sessions_.SessionIds())
                {
                    for (const MapContentAreaState& area : sessions_.GetSession(sessionId)->contentAreas)
                    {
                        if (!area.isFinished)
                        {
                            return echo(
                                protocol::map::kMessageTypeSystemError,
                                "Refused: a run of " + area.areaName +
                                    " is active on this map process, and a reload would cancel its parked scripts.");
                        }
                    }
                }
            }

            MapLuaRuntimeStatus reload = luaRuntime_->ReloadScriptFile(action.reloadScriptPath);
            damageTakenFailures_.clear();
            mobModifierFailures_.clear();
            if (command.empty())
            {
                if (!reload.Succeeded())
                {
                    result.error = MapRuntimeError::LuaRuntimeFailed;
                    return false;
                }
                return true;
            }

            if (!reload.Succeeded())
            {
                std::string text = action.reloadScriptPath + " did not reload on this map process: " + reload.message;
                if (action.reloadScriptPath.rfind("quests/", 0) == 0)
                {
                    text += " A quest whose file failed to load stays unregistered until a good reload.";
                }
                return echo(protocol::map::kMessageTypeSystemError, text);
            }
            return echo(
                protocol::map::kMessageTypeSystem,
                "Reloaded " + action.reloadScriptPath +
                    " on this map process only. Parked event scripts here were cancelled.");
        }
        case MapLuaRuntimeActionKind::PlayerLogout:
            return AppendLuaActionResult(
                result,
                status,
                Logout(status.sessionId, status.characterId),
                "Logout");
        case MapLuaRuntimeActionKind::PlayerQuitGame:
            return AppendLuaActionResult(
                result,
                status,
                Quit(status.sessionId, status.characterId),
                "QuitGame");
        case MapLuaRuntimeActionKind::PlayerSetMountState:
            return AppendLuaActionResult(
                result,
                status,
                SetPlayerMountState(status.sessionId, action.mountState),
                "SetMountState");
        case MapLuaRuntimeActionKind::PlayerChangeSpeed:
            return ApplyLuaPlayerChangeSpeed(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSetMovementSpeed:
            return AppendLuaActionResult(result, status, Movement().SetPlayerMovementSpeed(status.sessionId, status.characterId, action.movementSpeed), "SetMovementSpeed");
        case MapLuaRuntimeActionKind::PlayerStartChocoboRental:
            return AppendLuaActionResult(
                result,
                status,
                StartChocoboRental(
                    status.sessionId,
                    status.characterId,
                    action.rentalMinutes),
                "startChocoboRental");
        case MapLuaRuntimeActionKind::PlayerSetChocoboAppearance:
            return AppendLuaActionResult(
                result,
                status,
                SetChocoboAppearance(
                    status.sessionId,
                    status.characterId,
                    action.chocoboAppearance),
                "ChangeChocoboAppearance");
        case MapLuaRuntimeActionKind::PlayerSetSNpc:
            return AppendLuaActionResult(
                result,
                status,
                SetCompanion(
                    status.sessionId,
                    status.characterId,
                    action.companionActorClassId),
                "SetSNpc");
        case MapLuaRuntimeActionKind::PlayerSetSNpcNickname:
            return AppendLuaActionResult(
                result,
                status,
                SetCompanionNickname(
                    status.sessionId,
                    status.characterId,
                    action.companionNickname),
                "SetSNpcNickname");
        case MapLuaRuntimeActionKind::PlayerLearnCommand:
            return AppendLuaActionResult(
                result,
                status,
                LearnCommand(
                    status.sessionId,
                    status.characterId,
                    action.learnedCommandId),
                "LearnCommand");
        case MapLuaRuntimeActionKind::ZoneChangeWeather:
            return ApplyLuaZoneChangeWeather(result, status, action);
        case MapLuaRuntimeActionKind::ZoneSetDalamud:
            return AppendLuaActionResult(
                result,
                status,
                SetDalamud(
                    status.sessionId,
                    status.characterId,
                    action.dalamudLevel),
                "SetDalamud");
        case MapLuaRuntimeActionKind::ZoneCreateDirector:
            return ApplyLuaDirectorCreate(
                result,
                status,
                action,
                *encodedLuaParams);
        case MapLuaRuntimeActionKind::ZoneCreateContentArea:
            return ApplyLuaContentAreaCreate(
                result,
                status,
                action,
                *encodedLuaParams);
        case MapLuaRuntimeActionKind::DirectorUpdateCaravan:
        case MapLuaRuntimeActionKind::DirectorCompleteCaravan:
        case MapLuaRuntimeActionKind::PlayerClaimCaravanReward:
            return ApplyLuaCaravan(result, status, action);
        case MapLuaRuntimeActionKind::PlayerReleaseCofferLoot:
            return ApplyLuaReleaseCofferLoot(result, status, action);
        case MapLuaRuntimeActionKind::ContentAreaSpawnActor:
            return ApplyLuaContentAreaSpawnActor(result, status, action);
        case MapLuaRuntimeActionKind::ContentAreaSpawnBattleNpc:
            return ApplyLuaContentAreaSpawnBattleNpc(result, status, action);
        case MapLuaRuntimeActionKind::ContentAreaEngageBattleNpc:
            return ApplyLuaContentAreaEngageBattleNpc(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorSetHp:
            return ApplyLuaContentActorSetHp(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorMoveTo:
            return ApplyLuaContentActorMoveTo(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorAddBaseEnmity:
            return ApplyLuaContentActorAddBaseEnmity(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorEnmityCut:
            return ApplyLuaContentActorEnmityCut(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorSetMobMod:
            return ApplyLuaContentActorSetMobMod(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorSetMod:
            return ApplyLuaContentActorSetMod(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorUseSkillAt:
            return ApplyLuaContentActorUseSkillAt(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorEngage:
            return ApplyLuaContentActorEngage(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorClearEnmity:
            return ApplyLuaContentActorClearEnmity(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorSetAttackable:
            return ApplyLuaContentActorSetAttackable(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorSetSubStatMode:
            return ApplyLuaContentActorSetSubStatMode(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorSetSubStatGuard:
            return ApplyLuaContentActorSetSubStatGuard(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorSetChant:
            return ApplyLuaContentActorSetChant(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorAddAutoAttack:
            return ApplyLuaContentActorAddAutoAttack(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorClearAutoAttacks:
            return ApplyLuaContentActorClearAutoAttacks(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorSetTargetable:
            return ApplyLuaContentActorSetTargetable(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorRefreshMapMarker:
            return ApplyLuaContentActorRefreshMapMarker(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorPlayAnimation:
            return ApplyLuaContentActorPlayAnimation(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorRemoveEnmity:
            return ApplyLuaContentActorRemoveEnmity(result, status, action);
        case MapLuaRuntimeActionKind::ContentAreaBattleBoundary:
            return ApplyLuaContentAreaBattleBoundary(result, status, action);
        case MapLuaRuntimeActionKind::ContentAreaTrustHint:
            return ApplyLuaContentAreaTrustHint(result, status, action);
        case MapLuaRuntimeActionKind::ContentActorPlayAction:
            return ApplyLuaContentActorPlayAction(result, status, action);
        case MapLuaRuntimeActionKind::ContentAreaContentFinished:
            return ApplyLuaContentAreaContentFinished(result, status, action);
        case MapLuaRuntimeActionKind::ContentAreaContentFailed:
            return ApplyLuaContentAreaContentFailed(result, status, action);
        case MapLuaRuntimeActionKind::ActorChangeState:
            return ApplyLuaActorChangeState(result, status, action);
        case MapLuaRuntimeActionKind::CurrentPartyAddMember:
            return Social().ApplyLuaCurrentPartyAddMember(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSetMod:
            return ApplyLuaPlayerSetMod(result, status, action);
        case MapLuaRuntimeActionKind::BattleCommandSetRecast:
            return ApplyLuaBattleCommandSetRecast(result, status, action);
        case MapLuaRuntimeActionKind::QuestNextPhase:
            return ApplyLuaQuestNextPhase(result, status, action);
        case MapLuaRuntimeActionKind::QuestTransition:
            return ApplyLuaQuestTransition(result, status, action);
        case MapLuaRuntimeActionKind::QuestOutcome:
            return ApplyLuaQuestOutcome(result, status, action);
        case MapLuaRuntimeActionKind::SendSignal:
            return ApplyLuaSendSignal(result, status, action);
        case MapLuaRuntimeActionKind::QuestSetFlag:
            return ApplyLuaQuestSetFlag(result, status, action);
        case MapLuaRuntimeActionKind::QuestIncCounter:
            return ApplyLuaQuestIncCounter(result, status, action);
        case MapLuaRuntimeActionKind::QuestSetCounter:
            return ApplyLuaQuestSetCounter(result, status, action);
        case MapLuaRuntimeActionKind::QuestClearData:
            return ApplyLuaQuestClearData(result, status, action);
        case MapLuaRuntimeActionKind::QuestClearFlags:
            return ApplyLuaQuestClearFlags(result, status, action);
        case MapLuaRuntimeActionKind::QuestNewNpcLsMsg:
            return ApplyLuaQuestNewNpcLsMsg(result, status, action);
        case MapLuaRuntimeActionKind::QuestReadNpcLsMsg:
            return ApplyLuaQuestReadNpcLsMsg(result, status, action);
        case MapLuaRuntimeActionKind::QuestEndNpcLsMsgs:
            return ApplyLuaQuestEndNpcLsMsgs(result, status, action);
        case MapLuaRuntimeActionKind::SavedLocalGuildlevePresentation:
            return ApplyLuaSavedLocalGuildlevePresentation(result, status, action);
        case MapLuaRuntimeActionKind::SavedGuildlevePresentation:
            return ApplyLuaSavedGuildlevePresentation(result, status, action);
        case MapLuaRuntimeActionKind::ClearedGuildlevePresentation:
            return ApplyLuaClearedGuildlevePresentation(result, status, action);
        case MapLuaRuntimeActionKind::PlayerAddQuest:
            return ApplyLuaPlayerAddQuest(result, status, action);
        case MapLuaRuntimeActionKind::PlayerCompleteQuest:
            return ApplyLuaPlayerCompleteQuest(result, status, action);
        case MapLuaRuntimeActionKind::PlayerAbandonQuest:
            return ApplyLuaPlayerAbandonQuest(result, status, action);
        case MapLuaRuntimeActionKind::PlayerRemoveCompletedQuest:
            return ApplyLuaPlayerRemoveCompletedQuest(result, status, action);
        case MapLuaRuntimeActionKind::CraftingFacilityPurchase:
            return ApplyLuaCraftingFacilityPurchase(result, status, action);
        case MapLuaRuntimeActionKind::SynthesisExperiencePresentation:
            return ApplyLuaSynthesisExperiencePresentation(result, status, action);
        case MapLuaRuntimeActionKind::PlayerAddExp:
            return ApplyLuaPlayerAddExp(result, status, action);
        case MapLuaRuntimeActionKind::PlayerEquipAbility:
            return ApplyLuaPlayerEquipAbility(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSetVar:
            return ApplyLuaPlayerSetVar(result, status, action);
        case MapLuaRuntimeActionKind::PlayerIncrementVar:
            return ApplyLuaPlayerIncrementVar(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSetVarExpiration:
            return ApplyLuaPlayerSetVarExpiration(result, status, action);
        case MapLuaRuntimeActionKind::PlayerClearVarsWithPrefix:
            return ApplyLuaPlayerClearVarsWithPrefix(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSetLocalVar:
            return ApplyLuaPlayerSetLocalVar(result, status, action);
        case MapLuaRuntimeActionKind::PlayerGraphicChange:
            return ApplyLuaPlayerGraphicChange(result, status, action);
        case MapLuaRuntimeActionKind::PlayerSendAppearance:
            return ApplyLuaPlayerSendAppearance(result, status, action);
        case MapLuaRuntimeActionKind::AddDirector:
            return ApplyLuaDirectorAdd(result, status, action);
        case MapLuaRuntimeActionKind::SetLoginDirector:
            return ApplyLuaDirectorSetLogin(result, status, action);
        case MapLuaRuntimeActionKind::DirectorStartDirector:
            return ApplyLuaDirectorStart(
                result,
                status,
                action,
                *encodedLuaParams);
        case MapLuaRuntimeActionKind::DirectorAddMember:
            return ApplyLuaDirectorAddMember(result, status, action);
        case MapLuaRuntimeActionKind::DirectorStartContentGroup:
            return ApplyLuaDirectorStartContentGroup(result, status, action);
        case MapLuaRuntimeActionKind::ZoneCreateGuildleveContentArea:
            return ApplyLuaGuildleveContentAreaCreate(result, status, action);
        case MapLuaRuntimeActionKind::ZoneCreateGuildleveDirector:
            return ApplyLuaGuildleveDirectorCreate(result, status, action);
        case MapLuaRuntimeActionKind::DirectorStartGuildleve:
            return ApplyLuaGuildleveStart(result, status, action);
        case MapLuaRuntimeActionKind::DirectorSyncGuildleve:
            return ApplyLuaGuildleveSync(result, status, action);
        case MapLuaRuntimeActionKind::DirectorUpdateGuildleveAim:
            return ApplyLuaGuildleveUpdateAim(result, status, action);
        case MapLuaRuntimeActionKind::DirectorUpdateGuildleveMarkers:
            return ApplyLuaGuildleveUpdateMarkers(result, status, action);
        case MapLuaRuntimeActionKind::DirectorUpdateGuildleveWork:
            return ApplyLuaGuildleveUpdateWork(result, status, action);
        case MapLuaRuntimeActionKind::DirectorEndGuildleve:
            return ApplyLuaGuildleveEnd(result, status, action);
        case MapLuaRuntimeActionKind::DirectorAbandonGuildleve:
            return ApplyLuaGuildleveAbandon(result, status, action);
        case MapLuaRuntimeActionKind::DirectorLowerGuildleveDifficulty:
            return ApplyLuaGuildleveLowerDifficulty(result, status, action);
        case MapLuaRuntimeActionKind::DirectorEnd:
            return ApplyLuaDirectorEnd(result, status, action);
        case MapLuaRuntimeActionKind::InvalidGuildleveCall:
            return FailLuaAction(result, status, "InvalidGuildleveCall");
    }

    SetLuaActionFailure(result, status, "unknown Lua runtime action");
    return false;
}

void MapRuntime::RouteResultTailToSession(
    MapRuntimeResult&   result,
    const std::size_t   clientSendStart,
    const std::size_t   zoneSendStart,
    const std::uint32_t targetSessionId)
{
    const auto                       captured = result.recipientScopes.find(targetSessionId);
    const auto                       scope    = captured != result.recipientScopes.end() ? captured->second : result.scope;
    std::vector<protocol::SubPacket> routed;
    routed.reserve((result.clientSends.size() - clientSendStart) +
                   (result.zoneInClientSends.size() - zoneSendStart));
    for (std::size_t index = clientSendStart; index < result.clientSends.size(); ++index)
    {
        result.clientSends[index].header.targetId = targetSessionId;
        routed.push_back(std::move(result.clientSends[index]));
    }
    result.clientSends.erase(
        result.clientSends.begin() + static_cast<std::ptrdiff_t>(clientSendStart),
        result.clientSends.end());
    for (std::size_t index = zoneSendStart; index < result.zoneInClientSends.size(); ++index)
    {
        result.zoneInClientSends[index].header.targetId = targetSessionId;
        routed.push_back(std::move(result.zoneInClientSends[index]));
    }
    result.zoneInClientSends.erase(
        result.zoneInClientSends.begin() + static_cast<std::ptrdiff_t>(zoneSendStart),
        result.zoneInClientSends.end());
    result.zoneInClientSendSegments.erase(
        std::remove_if(
            result.zoneInClientSendSegments.begin(),
            result.zoneInClientSendSegments.end(),
            [zoneSendStart](const ZoneInClientSendSegment& segment)
            {
                return segment.zoneInClientSendOffset >= zoneSendStart;
            }),
        result.zoneInClientSendSegments.end());
    if (scope.kind == bahamut::ipc::MessageScope::Session)
    {
        AppendPendingSessionSends(targetSessionId, std::move(routed), scope);
    }
    else
    {
        AppendPendingSessionSends(targetSessionId, std::move(routed));
    }
}

} // namespace bahamut::map
