#include "session_lifecycle.h"
#include "actor/attribute_medicine.h"
#include "data/enums/modifier.h"
#include "data/enums/status_effect.h"
#include "map_runtime_internal.h"
#include "map_session_container.h"
#include "map_settings.h"

#include "protocol/game/s2c/0x0134_set_actor_state.h"

#include "actor/character_persistence.h"
#include "actor/character_session_owner.h"
#include "actor/static_actors.h"
#include "guildleve_journal.h"
#include "inventory/guildleve_items.h"
#include "log/log.h"
#include "parameter_data.h"
#include "player_title_selection.h"
#include "protocol/game/c2s/0x01d0_faq_list_request.h"
#include "protocol/game/c2s/0x01d1_faq_body_request.h"
#include "protocol/game/c2s/0x01d2_gm_ticket_issues_request.h"
#include "protocol/game/c2s/0x01d3_start_gm_ticket_request.h"
#include "protocol/game/c2s/0x01d4_gm_ticket_request.h"
#include "protocol/game/c2s/0x01d5_gm_support_ticket.h"
#include "protocol/game/c2s/0x01d6_end_gm_ticket_request.h"
#include "protocol/game/s2c/0x0003_send_message.h"
#include "protocol/game/s2c/0x01d0_faq_list_response.h"
#include "protocol/game/s2c/0x01d1_faq_body_response.h"
#include "protocol/game/s2c/0x01d2_issue_list_response.h"
#include "protocol/game/s2c/0x01d3_start_gm_ticket.h"
#include "protocol/game/s2c/0x01d4_gm_ticket.h"
#include "protocol/game/s2c/0x01d5_gm_ticket_sent_response.h"
#include "protocol/game/s2c/0x01d6_end_gm_ticket.h"
#include "protocol/game/support/wire_util.h"
#include "session/session_handler_common.h"
#include "transports/airship_persistence.h"
#include "utils/charutils.h"

#include "db/database.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <ctime>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace bahamut::map
{

using session_detail::ensureSocialLoaded;
using session_detail::equalsIgnoreAsciiCase;
using session_detail::makeInvalidPacketPlan;

bool TonicMedicineWellFedExpiryHeld(const MapSession& session)
{
    if (!session.tonicMedicineRaisePending || !session.character)
    {
        return false;
    }
    if (!session.character->foodBonuses.empty())
    {
        return true;
    }
    constexpr auto wellFedId = static_cast<std::uint32_t>(bahamut::StatusEffect::WellFed);
    for (const auto& row : session.character->statusEffects)
    {
        if (row.statusId == wellFedId && row.extra != 0U)
        {
            return true;
        }
    }
    const auto* live = session.statusEffects.Get(ToEffectId(wellFedId - kCharacterStatusEffectIdBase));
    return live && live->extra != 0U;
}

namespace
{

[[nodiscard]] std::array<std::string_view, 2> defaultFaqListTitles()
{
    return { "Testing FAQ1", "Coded style!" };
}

[[nodiscard]] std::string_view defaultFaqBodyText()
{
    return "HERE IS A GIANT BODY. Nothing else to say!";
}

[[nodiscard]] std::array<std::string_view, 5> defaultIssueListStrings()
{
    return { "Test1", "Test2", "Test3", "Test4", "Test5" };
}

[[nodiscard]] constexpr std::size_t timerIndex(CharacterTimerSlot slot)
{
    return static_cast<std::size_t>(slot);
}

constexpr std::uint32_t kInnRoomZoneId = 244U;

// The three inn rooms share zone 244 and sit 160 units apart. Retail login
// puts the player beside the room's bed, facing it, whatever spot the logout
// saved (xivl-captures login.pcapng: the player stands 1.58 east and 0.09
// south of objBed, rotation -1.53).
struct InnBed
{
    double x;
    double z;
};

constexpr std::array<InnBed, 3> kInnBeds = { {
    { -164.000, -154.210 },
    { 155.970, 165.140 },
    { -4.160, 4.140 },
} };

constexpr double kInnBedSideX      = 1.580;
constexpr double kInnBedSideZ      = -0.090;
constexpr double kInnBedSideFacing = -1.530;

void placeLoginBesideInnBed(CharacterCore& character)
{
    const InnBed* nearest      = &kInnBeds.front();
    double        nearestRange = std::numeric_limits<double>::max();
    for (const InnBed& bed : kInnBeds)
    {
        const double dx    = character.position.x - bed.x;
        const double dz    = character.position.z - bed.z;
        const double range = dx * dx + dz * dz;
        if (range < nearestRange)
        {
            nearest      = &bed;
            nearestRange = range;
        }
    }
    character.position = { nearest->x + kInnBedSideX, 0.0, nearest->z + kInnBedSideZ, kInnBedSideFacing };
}

} // namespace

namespace session_detail
{

[[nodiscard]] bool ensureSocialLoaded(MapSession& session, bool friends)
{
    bool& loaded = friends ? session.friendlistLoaded : session.blacklistLoaded;
    if (loaded)
    {
        return true;
    }
    if (!session.character.has_value())
    {
        return false;
    }
    social::LoadResult rows = social::Load(session.character->id, friends);
    if (!rows.succeeded)
    {
        return false;
    }
    if (friends)
    {
        session.friendlistEntries.clear();
        for (const social::Entry& row : rows.entries)
        {
            session.friendlistEntries.push_back({ row.id, row.name, row.slot, row.targetCharacterId });
        }
    }
    else
    {
        session.blacklistEntries = std::move(rows.entries);
        session.blacklistNames.clear();
        for (const social::Entry& row : session.blacklistEntries)
        {
            session.blacklistNames.push_back(row.name);
        }
    }
    loaded = true;
    return true;
}

} // namespace session_detail

bool IsPlayerSearchBlockedBy(MapSession& owner, std::uint32_t targetId, std::string_view targetName)
{
    if (!ensureSocialLoaded(owner, false))
    {
        return true;
    }
    return std::any_of(owner.blacklistEntries.begin(), owner.blacklistEntries.end(), [&](const social::Entry& entry)
                       {
                           return entry.targetCharacterId ? *entry.targetCharacterId == targetId : equalsIgnoreAsciiCase(entry.name, targetName);
                       });
}

std::vector<std::string_view> SplitCommandTokens(std::string_view text)
{
    std::vector<std::string_view> tokens;
    std::size_t                   index = 0;
    while (index < text.size())
    {
        while (index < text.size() && (text[index] == ' ' || text[index] == '\t' || text[index] == ','))
        {
            ++index;
        }
        const std::size_t start = index;
        while (index < text.size() && text[index] != ' ' && text[index] != '\t' && text[index] != ',')
        {
            ++index;
        }
        if (index > start)
        {
            tokens.push_back(text.substr(start, index - start));
        }
    }
    return tokens;
}

bool EqualsIgnoreCaseAscii(std::string_view lhs, std::string_view rhs)
{
    if (lhs.size() != rhs.size())
    {
        return false;
    }
    for (std::size_t index = 0; index < lhs.size(); ++index)
    {
        if (std::tolower(static_cast<unsigned char>(lhs[index])) != std::tolower(static_cast<unsigned char>(rhs[index])))
        {
            return false;
        }
    }
    return true;
}

bool AppendCommandEcho(
    std::uint32_t                     actorId,
    std::uint32_t                     messageType,
    std::string_view                  sender,
    std::string_view                  text,
    std::vector<protocol::SubPacket>& out)
{
    std::optional<protocol::SubPacket> echo = protocol::map::BuildSendMessagePacket(
        actorId,
        messageType,
        sender,
        text);
    if (!echo.has_value())
    {
        return false;
    }
    out.push_back(std::move(*echo));
    return true;
}

bool MapSessionPlan::Succeeded() const
{
    return error == MapSessionError::None;
}

bool MapSessionContainer::Contains(std::uint32_t sessionId) const
{
    return sessions_.contains(sessionId);
}

std::size_t MapSessionContainer::Count() const
{
    return sessions_.size();
}

MapSession* MapSessionContainer::GetSession(std::uint32_t sessionId)
{
    auto found = sessions_.find(sessionId);
    if (found == sessions_.end())
    {
        return nullptr;
    }

    return &found->second;
}

const MapSession* MapSessionContainer::GetSession(std::uint32_t sessionId) const
{
    auto found = sessions_.find(sessionId);
    if (found == sessions_.end())
    {
        return nullptr;
    }

    return &found->second;
}

MapSession* MapSessionContainer::FindSessionByCharacterId(std::uint32_t actorId)
{
    if (actorId == 0)
    {
        return nullptr;
    }

    for (auto& [sessionId, session] : sessions_)
    {
        if (session.character.has_value() && session.character->id == actorId)
        {
            return &session;
        }
    }
    return nullptr;
}

const MapSession* MapSessionContainer::FindSessionByCharacterId(std::uint32_t actorId) const
{
    if (actorId == 0)
    {
        return nullptr;
    }

    for (const auto& [sessionId, session] : sessions_)
    {
        if (session.character.has_value() && session.character->id == actorId)
        {
            return &session;
        }
    }
    return nullptr;
}

namespace
{

// A fresh session starts with an empty native cooldown map, so a saved recast
// must be re-armed before the first command. Every class's rows count, because
// a class switch loads that hotbar without touching the cooldown map. The
// caller drops entries that are not battle commands.
constexpr std::string_view kGetUnexpiredHotbarRecastsSql =
    "SELECT command_id, recast_time FROM chara_hotbar WHERE character_id = ? AND recast_time > ?";

struct SavedRecastLoadResult
{
    CharacterRepositoryError                         error = CharacterRepositoryError::None;
    db::DbStatus                                     dbStatus;
    std::unordered_map<std::uint16_t, std::uint64_t> readyAtMillis;

    [[nodiscard]] bool Succeeded() const
    {
        return error == CharacterRepositoryError::None && dbStatus.Succeeded();
    }
};

[[nodiscard]] SavedRecastLoadResult loadSavedHotbarRecasts(std::uint32_t characterId)
{
    SavedRecastLoadResult          loaded;
    std::unique_ptr<db::ResultSet> rset = db::PreparedStmt(
        std::string(kGetUnexpiredHotbarRecastsSql),
        characterId,
        static_cast<std::uint32_t>(std::time(nullptr)));
    if (rset == nullptr)
    {
        loaded.error    = CharacterRepositoryError::QueryFailed;
        loaded.dbStatus = { db::DbError::QueryFailed, "character hotbar recast query failed" };
        return loaded;
    }
    while (rset->Next())
    {
        const auto commandId = static_cast<std::uint16_t>(rset->Get<std::uint32_t>("command_id") & 0xFFFFU);
        auto&      readyAt   = loaded.readyAtMillis[commandId];
        readyAt              = std::max(readyAt, static_cast<std::uint64_t>(rset->Get<std::uint32_t>("recast_time")) * 1000U);
    }
    return loaded;
}

} // namespace

MapSessionPlan MapSessionContainer::ApplySessionBegin(
    const bahamut::ipc::SessionBegin& message,
    const ZoneRegistry&               zoneRegistry,
    const MapSessionEndCallback&      beforeReplace,
    bahamut::ipc::IpcScope            scope)
{
    if (bahamut::ipc::HasAirshipTransferContext(message.airshipTransfer) &&
        !bahamut::ipc::ValidAirshipTransferContext(message.airshipTransfer, message.sessionId))
    {
        MapSessionPlan plan;
        plan.scope = scope;
        plan.error = MapSessionError::InvalidAirshipContext;
        return plan;
    }
    std::uint32_t              sessionId     = message.sessionId;
    AirshipAdmissionLoadResult admissionLoad = LoadCharacterForAirshipAdmissionFenced(sessionId);
    CharacterLoadResult        characterLoad = std::move(admissionLoad.characterLoad);
    if (!characterLoad.Succeeded() || !characterLoad.character.has_value())
    {
        MapSessionPlan plan;
        plan.scope          = scope;
        plan.error          = MapSessionError::CharacterLoadFailed;
        plan.characterError = characterLoad.error;
        plan.dbStatus       = characterLoad.dbStatus;
        return plan;
    }

    std::optional<AirshipPlacement> airshipLanding;
    if (bahamut::ipc::HasAirshipTransferContext(message.airshipTransfer))
    {
        if (admissionLoad.booking)
        {
            airshipLanding = PendingAirshipLanding(*admissionLoad.booking, message.airshipTransfer);
        }
        if (!airshipLanding)
        {
            MapSessionPlan plan;
            plan.scope = scope;
            plan.error = MapSessionError::InvalidAirshipContext;
            return plan;
        }
    }

    CharacterJailLoadResult jailLoad = LoadCharacterJail(sessionId);
    if (!jailLoad.Succeeded())
    {
        MapSessionPlan plan;
        plan.scope          = scope;
        plan.error          = MapSessionError::CharacterLoadFailed;
        plan.characterError = jailLoad.error;
        plan.dbStatus       = jailLoad.dbStatus;
        return plan;
    }

    SavedRecastLoadResult recastLoad = loadSavedHotbarRecasts(sessionId);
    if (!recastLoad.Succeeded())
    {
        MapSessionPlan plan;
        plan.scope          = scope;
        plan.error          = MapSessionError::CharacterLoadFailed;
        plan.characterError = recastLoad.error;
        plan.dbStatus       = recastLoad.dbStatus;
        return plan;
    }

    const auto* reservation     = GetSession(sessionId);
    const bool  resumeGuildleve = reservation && reservation->guildleveAdmissionReserved;
    const bool  retainGuildleve = resumeGuildleve || (reservation && reservation->guildleveAdmissionOwnsRun);
    const bool  mandatoryReturn = message.isLogin && !resumeGuildleve && characterLoad.character->contentReturn.has_value();
    // Mandatory placements need an owned abort before airship projection can replace them.
    // Refuse before title normalization and Guildleve writes change the character.
    const bool pendingAirship = admissionLoad.booking && admissionLoad.booking->state == AirshipFinancialState::TransferPending;
    if ((airshipLanding || pendingAirship) && (jailLoad.origin || mandatoryReturn || retainGuildleve))
    {
        MapSessionPlan plan;
        plan.scope = scope;
        plan.error = MapSessionError::InvalidAirshipContext;
        return plan;
    }
    if (airshipLanding && zoneRegistry.GetZone(airshipLanding->zoneId) == nullptr)
    {
        MapSessionPlan plan;
        plan.scope  = scope;
        plan.error  = MapSessionError::MissingZone;
        plan.zoneId = airshipLanding->zoneId;
        return plan;
    }

    // The incoming login's own load-time writes check its key, not the older one.
    std::optional<AdmissionCharacterSessionKey> admissionWrites;
    admissionWrites.emplace(sessionId, admissionLoad.sessionKey);
    if (characterLoad.character->currentTitle != 0)
    {
        const auto titleSave = NormalizeLoadedPlayerTitle(*characterLoad.character);
        if (!titleSave.Succeeded())
        {
            MapSessionPlan plan;
            plan.scope          = scope;
            plan.error          = MapSessionError::CharacterLoadFailed;
            plan.characterError = titleSave.error;
            plan.dbStatus       = titleSave.dbStatus;
            return plan;
        }
    }

    const auto admissionGuildleves = characterLoad.character->regionalGuildleves;
    for (auto guildleve : admissionGuildleves)
    {
        if (guildleve.state == CharacterRegionalGuildleve::AttemptState::Active)
        {
            // An admitted map-local reservation preserves its matching active journal.
            if (retainGuildleve && reservation->character && std::any_of(reservation->character->regionalGuildleves.begin(), reservation->character->regionalGuildleves.end(), [&guildleve](const auto& held)
                                                                         {
                                                                             return held.guildleveId == guildleve.guildleveId && held.attemptCount == guildleve.attemptCount &&
                                                                                    held.state == CharacterRegionalGuildleve::AttemptState::Active;
                                                                         }))
            {
                continue;
            }
            guildleve.SetAttemptState(CharacterRegionalGuildleve::AttemptState::Failed);
            guildleve.startTime      = 0;
            guildleve.completionTime = std::max<std::uint32_t>(static_cast<std::uint32_t>(std::time(nullptr)), 1);
            const auto saved         = SaveRegionalGuildleve(sessionId, guildleve);
            if (!saved.Succeeded())
            {
                MapSessionPlan plan;
                plan.scope          = scope;
                plan.error          = MapSessionError::CharacterLoadFailed;
                plan.characterError = saved.error;
                plan.dbStatus       = saved.dbStatus;
                return plan;
            }
        }
        if (guildleve.state != CharacterRegionalGuildleve::AttemptState::Failed)
        {
            continue;
        }
        const auto cleanup = CleanupGuildleveAttemptItems(sessionId, guildleve.guildleveId, guildleve.attemptCount);
        if (!cleanup.Succeeded())
        {
            MapSessionPlan plan;
            plan.scope          = scope;
            plan.error          = MapSessionError::CharacterLoadFailed;
            plan.characterError = cleanup.error;
            return plan;
        }
        characterLoad.character = cleanup.character;
    }
    // A login arrives on foot and spends any rental, with no refund.
    if (message.isLogin)
    {
        CharacterCore& loaded = *characterLoad.character;
        if (loaded.chocobo.rentalExpireTime != 0U)
        {
            const auto saved = SaveChocoboRental(sessionId, 0U);
            if (!saved.Succeeded())
            {
                MapSessionPlan plan;
                plan.scope          = scope;
                plan.error          = MapSessionError::CharacterLoadFailed;
                plan.characterError = saved.error;
                plan.dbStatus       = saved.dbStatus;
                return plan;
            }
        }
        loaded.chocobo.mountState       = kCharacterMountStateNone;
        loaded.chocobo.rentalExpireTime = 0;
        loaded.chocobo.rentalMinLeft    = 0;
        if (loaded.actorState == protocol::map::kSetActorStateMounted)
        {
            loaded.actorState = protocol::map::kSetActorStatePassive;
        }
    }
    admissionWrites.reset();

    // Without a live reservation, restore the hosted return point or keep the saved parent-zone position.
    if (message.isLogin && !resumeGuildleve)
    {
        CharacterCore& loaded = *characterLoad.character;
        if (loaded.contentReturn.has_value() && zoneRegistry.GetZone(loaded.contentReturn->zoneId) == nullptr)
        {
            ShowWarningFmt(
                "session begin: content return zone is not hosted here, return point kept sessionId={} returnZoneId={} zoneId={}",
                sessionId,
                loaded.contentReturn->zoneId,
                loaded.EffectiveZoneId());
        }
        else if (RestoreContentReturnPoint(loaded))
        {
            ShowInfoFmt(
                "session begin: restored content return point sessionId={} fromZoneId={} toZoneId={} x={} y={} z={}",
                sessionId,
                loaded.currentZoneId,
                loaded.destinationZoneId,
                loaded.position.x,
                loaded.position.y,
                loaded.position.z);
        }
        if (loaded.EffectiveZoneId() == kInnRoomZoneId && !loaded.currentPrivateArea.has_value() && !loaded.contentReturn.has_value())
        {
            placeLoginBesideInnBed(loaded);
        }
        if (loaded.currentPrivateArea.has_value() && IsContentPrivateAreaName(*loaded.currentPrivateArea))
        {
            ShowInfoFmt(
                "session begin: dropping stale content private area, position kept sessionId={} privateArea=\"{}\" zoneId={}",
                sessionId,
                *loaded.currentPrivateArea,
                loaded.EffectiveZoneId());
            loaded.currentPrivateArea.reset();
            loaded.currentPrivateAreaType = 0;
        }
    }

    if (jailLoad.origin.has_value())
    {
        characterLoad.character->jailOrigin           = jailLoad.origin;
        characterLoad.character->destinationZoneId    = 177;
        characterLoad.character->destinationSpawnType = 2;
        characterLoad.character->currentPrivateArea.reset();
        characterLoad.character->currentPrivateAreaType = 0;
        characterLoad.character->position               = {};
    }

    const std::uint32_t zoneId = airshipLanding ? airshipLanding->zoneId : characterLoad.character->EffectiveZoneId();
    if (zoneRegistry.GetZone(zoneId) == nullptr)
    {
        MapSessionPlan plan;
        plan.scope  = scope;
        plan.error  = MapSessionError::MissingZone;
        plan.zoneId = zoneId;
        return plan;
    }

    if (airshipLanding)
    {
        auto& character = *characterLoad.character;
        // Retain currentZoneId for the transfer recipe until the landing save accepts travel.
        character.destinationZoneId      = airshipLanding->zoneId;
        character.destinationSpawnType   = airshipLanding->spawnType;
        character.position               = airshipLanding->position;
        character.currentPrivateArea     = airshipLanding->privateArea;
        character.currentPrivateAreaType = airshipLanding->privateAreaType;
        character.contentReturn          = airshipLanding->contentReturn;
    }

    MapSession session;
    session.ipcScope             = scope;
    session.sessionId            = sessionId;
    session.isLogin              = message.isLogin;
    session.needsZoneIn          = !message.isLogin;
    session.zoneId               = zoneId;
    session.character            = std::move(characterLoad.character);
    session.battleCommandReadyAt = std::move(recastLoad.readyAtMillis);
    if (retainGuildleve)
    {
        session.directors                    = reservation->directors;
        session.directorActorIdAliases       = reservation->directorActorIdAliases;
        session.contentAreas                 = reservation->contentAreas;
        session.contentGroups                = reservation->contentGroups;
        session.contentParticipation         = reservation->contentParticipation;
        session.guildleveGatherSources       = reservation->guildleveGatherSources;
        session.pendingGuildleveGatherAction = reservation->pendingGuildleveGatherAction;
        session.pendingGuildleveHelperGather = reservation->pendingGuildleveHelperGather;
        session.nextDolSessionSequence       = reservation->nextDolSessionSequence;
        session.guildleveItemReloadPending   = reservation->guildleveItemReloadPending;
        session.backgroundCoroutineWait      = reservation->backgroundCoroutineWait;
        // A command's timer cannot outlive its client event; the teardown callback releases it on the
        // old session, so the replacement carries only the duty's own waiter.
        if (session.backgroundCoroutineWait && session.backgroundCoroutineWait->waitKind == MapCoroutineWaitKind::Time &&
            (session.backgroundCoroutineWait->eventOwner & 0xFFF00000U) == (kStaticActorIdBase & 0xFFF00000U))
        {
            session.backgroundCoroutineWait.reset();
        }
        // The duty waiter now belongs to the replacement's own scope; signal resume rejects a stale one.
        if (session.backgroundCoroutineWait)
        {
            session.backgroundCoroutineScope = scope;
        }
        session.pendingLuaSignals                      = reservation->pendingLuaSignals;
        const bool retainedContinuation                = session.backgroundCoroutineWait &&
                                                         reservation->guildleveContinuationCoroutineId == session.backgroundCoroutineWait->coroutineId;
        session.guildleveContinuationCoroutineId       = session.backgroundCoroutineWait ? session.backgroundCoroutineWait->coroutineId : 0;
        session.guildleveContinuationGeneration        = retainedContinuation
                                                             ? reservation->guildleveContinuationGeneration
                                                             : reservation->registrationGeneration;
        session.guildleveContinuationArrivalCount      = retainedContinuation
                                                             ? reservation->guildleveContinuationArrivalCount
                                                             : reservation->zoneInArrivalCount;
        session.nextDirectorId                         = reservation->nextDirectorId;
        session.nextContentGroupId                     = reservation->nextContentGroupId;
        session.nextContentAreaId                      = reservation->nextContentAreaId;
        session.nextContentActorRegistrationGeneration = reservation->nextContentActorRegistrationGeneration;
        session.nextContentAreaRegistrationGeneration  = reservation->nextContentAreaRegistrationGeneration;
        session.nextDirectorRegistrationGeneration     = reservation->nextDirectorRegistrationGeneration;
        session.currentContentGroupId                  = reservation->currentContentGroupId;
        session.loginDirectorActorId                   = reservation->loginDirectorActorId;
        session.currentParty                           = reservation->currentParty;
        if (resumeGuildleve)
        {
            session.character->currentPrivateArea       = reservation->character->currentPrivateArea;
            session.character->currentPrivateAreaType   = reservation->character->currentPrivateAreaType;
            session.character->currentContentInstanceId = reservation->character->currentContentInstanceId;
            session.character->contentReturn            = reservation->character->contentReturn;
            session.character->position                 = reservation->character->position;
        }
    }
    session.airshipBooking = std::move(admissionLoad.booking);
    // Pending admission stays held until booking and placement settle together.
    session.airshipPendingHeld = session.airshipBooking &&
                                 session.airshipBooking->state == AirshipFinancialState::TransferPending;
    if (airshipLanding)
    {
        session.airshipTravel.emplace();
        session.airshipTravel->context = message.airshipTransfer;
        session.airshipTravel->phase   = MapAirshipTravelPhase::Landing;
        session.airshipTravel->landing = *airshipLanding;
    }
    session.character->activeLinkshellCrest = message.activeLinkshellCrest;
    // End stores the dead actor state with zero HP; both together admit the KO.
    // The revival-pending state marks a Return whose revival runs after zone-in.
    // The elapsed offline time spent the death timer.
    const bool revivalMarked = session.character->actorState == kReturnRevivePendingActorState;
    if (session.character->parameters.hp == 0U &&
        (revivalMarked ||
         session.character->actorState == protocol::map::kSetActorStateDead ||
         session.character->actorState == protocol::map::kSetActorStateDead2))
    {
        session.returnRevivePending   = revivalMarked;
        session.playerState           = PlayerLifeState::KO;
        session.character->actorState = protocol::map::kSetActorStateDead;
    }
    CopyPlayerParametersToBattleEntity(session.character->parameters, session);
    session.registrationGeneration        = nextRegistrationGeneration_++;
    session.worldRegistrationGeneration   = message.worldRegistrationGeneration;
    session.incomingSourceAdmissionStatus = message.sourceAdmissionStatus;
    session.admissionStatus               = message.admissionStatus;
    if (session.admissionStatus.Valid())
    {
        session.admissionStatus.mapRegistrationGeneration = session.registrationGeneration;
    }
    session.incomingZoneRequestId      = message.requestId;
    session.incomingZoneRequestContext = message.airshipTransfer;
    session.incomingZoneRequestUnknown = message.requestId.Valid();
    // A zone that forbids riding puts a restored rider down. The rental keeps running.
    const ZoneDefinition* arrivalZone = zoneRegistry.GetZone(zoneId);
    if (session.character->chocobo.mountState == kCharacterMountStateChocobo && arrivalZone != nullptr && !arrivalZone->canRideChocobo)
    {
        session.character->chocobo.mountState = kCharacterMountStateNone;
        session.character->actorState         = protocol::map::kSetActorStatePassive;
    }
    const bool mounted   = session.character->actorState == protocol::map::kSetActorStateMounted ||
                           session.character->chocobo.mountState != kCharacterMountStateNone;
    session.speedProfile = ConfiguredPlayerSpeedProfile(
        mounted ? ActiveMapSettings().mountSpeed : ActiveMapSettings().baseSpeed);

    if (beforeReplace)
    {
        const auto existing = sessions_.find(session.sessionId);
        if (existing != sessions_.end())
        {
            beforeReplace(existing->second);
        }
    }
    sessions_.insert_or_assign(session.sessionId, session);
    ApplyCharacterSessionKey(session.sessionId, admissionLoad.sessionKey);

    MapSessionPlan plan;
    plan.scope  = scope;
    plan.action = MapSessionAction::SessionStarted;
    plan.zoneId = zoneId;
    if (!message.isLogin)
    {
        plan.runtimeIntents.push_back(MapRuntimeIntent::DoTransferZoneIn);
    }

    if (message.isLogin && session.character->chocobo.rentalExpiredOnLoad)
    {
        // A failed cleanup leaves only an expired timestamp, which cannot grant a rental.
        const auto cleared = db::PreparedStmt(
            "UPDATE chara_chocobo SET rental_expire_time = 0 "
            "WHERE character_id = ? AND rental_expire_time > 0 AND rental_expire_time <= ?",
            sessionId,
            static_cast<std::uint32_t>(std::time(nullptr)));
        if (cleared == nullptr)
        {
            ShowWarningFmt("session begin: clear expired chocobo rental failed sessionId={}", sessionId);
        }
    }

    return plan;
}

MapSessionPlan MapSessionContainer::ApplyFaqListRequest(const protocol::SubPacket& subPacket)
{
    protocol::map::FaqListRequestPacketParseResult parsed =
        protocol::map::ParseFaqListRequestPacket(subPacket);

    if (!parsed.Succeeded())
    {
        return makeInvalidPacketPlan();
    }

    std::uint32_t sessionId = subPacket.header.sourceId;
    auto          found     = sessions_.find(sessionId);
    if (found == sessions_.end())
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::MissingSession;
        return plan;
    }

    const std::array<std::string_view, 2> faqTitles = defaultFaqListTitles();
    std::optional<protocol::SubPacket>    response =
        protocol::map::BuildFaqListResponsePacket(sessionId, faqTitles);
    if (!response.has_value())
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::PacketBuildFailed;
        return plan;
    }

    found->second.lastFaqListLanguageCode  = parsed.packet->languageCode;
    found->second.lastFaqListUnknown       = parsed.packet->unknown;
    found->second.lastFaqListResponseCount = faqTitles.size();

    MapSessionPlan plan;
    plan.action = MapSessionAction::FaqListRequested;
    plan.zoneId = found->second.zoneId;
    plan.clientSends.push_back(std::move(*response));
    return plan;
}

MapSessionPlan MapSessionContainer::ApplyFaqBodyRequest(const protocol::SubPacket& subPacket)
{
    protocol::map::FaqBodyRequestPacketParseResult parsed =
        protocol::map::ParseFaqBodyRequestPacket(subPacket);

    if (!parsed.Succeeded())
    {
        return makeInvalidPacketPlan();
    }

    std::uint32_t sessionId = subPacket.header.sourceId;
    auto          found     = sessions_.find(sessionId);
    if (found == sessions_.end())
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::MissingSession;
        return plan;
    }

    std::string_view                   bodyText = defaultFaqBodyText();
    std::optional<protocol::SubPacket> response =
        protocol::map::BuildFaqBodyResponsePacket(sessionId, bodyText);
    if (!response.has_value())
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::PacketBuildFailed;
        return plan;
    }

    found->second.lastFaqBodyIndex          = parsed.packet->faqIndex;
    found->second.lastFaqBodyLanguageCode   = parsed.packet->languageCode;
    found->second.lastFaqBodyResponseLength = bodyText.size();

    MapSessionPlan plan;
    plan.action = MapSessionAction::FaqBodyRequested;
    plan.zoneId = found->second.zoneId;
    plan.clientSends.push_back(std::move(*response));
    return plan;
}

MapSessionPlan MapSessionContainer::ApplyGMTicketIssuesRequest(const protocol::SubPacket& subPacket)
{
    protocol::map::GMTicketIssuesRequestPacketParseResult parsed =
        protocol::map::ParseGMTicketIssuesRequestPacket(subPacket);

    if (!parsed.Succeeded())
    {
        return makeInvalidPacketPlan();
    }

    std::uint32_t sessionId = subPacket.header.sourceId;
    auto          found     = sessions_.find(sessionId);
    if (found == sessions_.end())
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::MissingSession;
        return plan;
    }

    const std::array<std::string_view, 5> issueStrings = defaultIssueListStrings();
    std::optional<protocol::SubPacket>    response =
        protocol::map::BuildIssueListResponsePacket(sessionId, issueStrings);
    if (!response.has_value())
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::PacketBuildFailed;
        return plan;
    }

    found->second.lastGmTicketIssuesLanguageCode = parsed.packet->languageCode;
    found->second.lastIssueListResponseCount     = issueStrings.size();

    MapSessionPlan plan;
    plan.action = MapSessionAction::GMTicketIssuesRequested;
    plan.zoneId = found->second.zoneId;
    plan.clientSends.push_back(std::move(*response));
    return plan;
}

namespace
{

struct OpenSupportTicketResult
{
    db::DbStatus                     dbStatus;
    std::optional<SupportDeskTicket> ticket;
};

[[nodiscard]] OpenSupportTicketResult loadOpenSupportTicket(const std::string& playerName)
{
    // Display the newest open ticket when an owner has several.
    std::unique_ptr<db::ResultSet> result = db::PreparedStmt(
        "SELECT title, body FROM supportdesk_tickets WHERE name = ? AND is_open = 1 ORDER BY id DESC LIMIT 1",
        playerName);
    if (result == nullptr)
    {
        return { { db::DbError::QueryFailed, "load support ticket failed" }, std::nullopt };
    }
    if (!result->Next())
    {
        return {};
    }

    SupportDeskTicket ticket;
    ticket.playerName = playerName;
    ticket.title      = result->Get<std::string>("title");
    ticket.body       = result->Get<std::string>("body");
    return { {}, std::move(ticket) };
}

void addFailureSend(MapSessionPlan& plan, std::optional<protocol::SubPacket> packet)
{
    if (packet.has_value())
    {
        plan.failureSends.push_back(std::move(*packet));
    }
}

} // namespace

MapSessionPlan MapSessionContainer::ApplyStartGMTicketRequest(const protocol::SubPacket& subPacket)
{
    protocol::map::StartGMTicketRequestPacketParseResult parsed =
        protocol::map::ParseStartGMTicketRequestPacket(subPacket);

    if (!parsed.Succeeded())
    {
        return makeInvalidPacketPlan();
    }

    std::uint32_t sessionId = subPacket.header.sourceId;
    auto          found     = sessions_.find(sessionId);
    if (found == sessions_.end())
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::MissingSession;
        return plan;
    }

    if (!found->second.character.has_value())
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::MissingCharacter;
        return plan;
    }

    OpenSupportTicketResult loaded = loadOpenSupportTicket(found->second.character->name);
    if (!loaded.dbStatus.Succeeded())
    {
        MapSessionPlan plan;
        plan.error    = MapSessionError::SupportDeskSaveFailed;
        plan.dbStatus = loaded.dbStatus;
        return plan;
    }

    const bool                         hasOpenTicket = loaded.ticket.has_value();
    std::optional<protocol::SubPacket> response =
        protocol::map::BuildStartGMTicketPacket(sessionId, hasOpenTicket);
    if (!response.has_value())
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::PacketBuildFailed;
        return plan;
    }

    found->second.lastStartGmTicketFlag = hasOpenTicket;
    ++found->second.startGmTicketRequestCount;

    MapSessionPlan plan;
    plan.action = MapSessionAction::StartGMTicketRequested;
    plan.zoneId = found->second.zoneId;
    plan.clientSends.push_back(std::move(*response));
    return plan;
}

MapSessionPlan MapSessionContainer::ApplyGMTicketRequest(const protocol::SubPacket& subPacket)
{
    protocol::map::GMTicketRequestPacketParseResult parsed =
        protocol::map::ParseGMTicketRequestPacket(subPacket);

    if (!parsed.Succeeded())
    {
        return makeInvalidPacketPlan();
    }

    std::uint32_t sessionId = subPacket.header.sourceId;
    auto          found     = sessions_.find(sessionId);
    if (found == sessions_.end())
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::MissingSession;
        return plan;
    }

    if (!found->second.character.has_value())
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::MissingCharacter;
        return plan;
    }

    OpenSupportTicketResult loaded = loadOpenSupportTicket(found->second.character->name);
    if (!loaded.dbStatus.Succeeded())
    {
        MapSessionPlan plan;
        plan.error    = MapSessionError::SupportDeskSaveFailed;
        plan.dbStatus = loaded.dbStatus;
        return plan;
    }

    // An owner without an open ticket receives empty text.
    const std::string_view             title = loaded.ticket ? loaded.ticket->title : std::string_view{};
    const std::string_view             body  = loaded.ticket ? loaded.ticket->body : std::string_view{};
    std::optional<protocol::SubPacket> response =
        protocol::map::BuildGMTicketPacket(sessionId, title, body);
    if (!response.has_value())
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::PacketBuildFailed;
        return plan;
    }

    ++found->second.gmTicketRequestCount;
    found->second.lastGmTicketTitleLength = title.size();
    found->second.lastGmTicketBodyLength  = body.size();

    MapSessionPlan plan;
    plan.action = MapSessionAction::GMTicketRequested;
    plan.zoneId = found->second.zoneId;
    plan.clientSends.push_back(std::move(*response));
    return plan;
}

bool SupportDeskTicketSaveResult::Succeeded() const
{
    return error == SupportDeskRepositoryError::None && dbStatus.Succeeded();
}

SupportDeskTicketSaveResult SaveSupportTicket(const SupportDeskTicket& ticket)
{
    std::unique_ptr<db::ResultSet> result = db::PreparedStmt(
        std::string(kSaveSupportDeskTicketSql),
        ticket.playerName,
        ticket.title,
        ticket.body,
        ticket.languageCode);
    if (result == nullptr)
    {
        return { SupportDeskRepositoryError::QueryFailed, { db::DbError::QueryFailed, "save support ticket failed" } };
    }

    return {};
}

MapSessionPlan MapSessionContainer::ApplyGMSupportTicket(
    const protocol::SubPacket& subPacket,
    bool                       persistTicket)
{
    protocol::map::GMSupportTicketPacketParseResult parsed =
        protocol::map::ParseGMSupportTicketPacket(subPacket);

    if (!parsed.Succeeded())
    {
        return makeInvalidPacketPlan();
    }

    std::uint32_t sessionId = subPacket.header.sourceId;
    auto          found     = sessions_.find(sessionId);
    if (found == sessions_.end())
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::MissingSession;
        return plan;
    }

    std::optional<protocol::SubPacket> response =
        protocol::map::BuildGMTicketSentResponsePacket(sessionId, true);
    if (!response.has_value())
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::PacketBuildFailed;
        return plan;
    }

    // The client's own validator passes byte sequences utf8mb4 refuses.
    const std::string title = protocol::game::support::SanitizeUtf8(parsed.packet->ticketTitle);
    const std::string body  = protocol::game::support::SanitizeUtf8(parsed.packet->ticketBody);

    if (persistTicket)
    {
        if (!found->second.character.has_value())
        {
            MapSessionPlan plan;
            plan.error = MapSessionError::MissingCharacter;
            addFailureSend(plan, protocol::map::BuildGMTicketSentResponsePacket(sessionId, false));
            return plan;
        }

        SupportDeskTicket ticket;
        ticket.playerName   = found->second.character->name;
        ticket.title        = title;
        ticket.body         = body;
        ticket.languageCode = parsed.packet->languageCode;

        SupportDeskTicketSaveResult saveResult = SaveSupportTicket(ticket);
        if (!saveResult.Succeeded())
        {
            MapSessionPlan plan;
            plan.error    = MapSessionError::SupportDeskSaveFailed;
            plan.dbStatus = saveResult.dbStatus;
            addFailureSend(plan, protocol::map::BuildGMTicketSentResponsePacket(sessionId, false));
            return plan;
        }
    }

    found->second.lastGmSupportTicketLanguageCode = parsed.packet->languageCode;
    found->second.lastGmSupportTicketIssueIndex   = parsed.packet->ticketIssueIndex;
    found->second.lastGmSupportTicketTitle        = title;
    found->second.lastGmSupportTicketBody         = body;
    found->second.lastGmTicketSentResponseFlag    = true;
    ++found->second.gmSupportTicketCount;

    MapSessionPlan plan;
    plan.action = MapSessionAction::GMSupportTicketReceived;
    plan.zoneId = found->second.zoneId;
    plan.clientSends.push_back(std::move(*response));
    return plan;
}

MapSessionPlan MapSessionContainer::ApplyEndGMTicketRequest(const protocol::SubPacket& subPacket)
{
    protocol::map::EndGMTicketRequestPacketParseResult parsed =
        protocol::map::ParseEndGMTicketRequestPacket(subPacket);

    if (!parsed.Succeeded())
    {
        return makeInvalidPacketPlan();
    }

    std::uint32_t sessionId = subPacket.header.sourceId;
    auto          found     = sessions_.find(sessionId);
    if (found == sessions_.end())
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::MissingSession;
        return plan;
    }

    if (!found->second.character.has_value())
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::MissingCharacter;
        addFailureSend(plan, protocol::map::BuildEndGMTicketPacket(sessionId, false));
        return plan;
    }

    std::optional<protocol::SubPacket> response =
        protocol::map::BuildEndGMTicketPacket(sessionId, true);
    if (!response.has_value())
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::PacketBuildFailed;
        return plan;
    }

    // The ID-less close request closes all open tickets for its owner.
    std::unique_ptr<db::ResultSet> result = db::PreparedStmt(
        "UPDATE supportdesk_tickets SET is_open = 0 WHERE name = ? AND is_open = 1",
        found->second.character->name);
    if (result == nullptr)
    {
        MapSessionPlan plan;
        plan.error    = MapSessionError::SupportDeskSaveFailed;
        plan.dbStatus = { db::DbError::QueryFailed, "close support tickets failed" };
        addFailureSend(plan, protocol::map::BuildEndGMTicketPacket(sessionId, false));
        return plan;
    }

    found->second.lastEndGmTicketFlag = true;
    ++found->second.endGmTicketRequestCount;

    MapSessionPlan plan;
    plan.action = MapSessionAction::EndGMTicketRequested;
    plan.zoneId = found->second.zoneId;
    plan.clientSends.push_back(std::move(*response));
    return plan;
}

bool IsAirshipSessionEndAuthorized(const MapSession& session, const bahamut::ipc::SessionEnd& message)
{
    const auto& requested = message.airshipTransfer;
    if (session.freshAirshipReloadStatus && session.airshipTravel && !session.airshipTravel->transaction &&
        message.destination.destinationZoneId == 0 && !message.requestId.Valid() && !session.incomingZoneRequestId.Valid() &&
        !bahamut::ipc::HasAirshipTransferContext(requested) && !bahamut::ipc::HasAirshipTransferContext(session.incomingZoneRequestContext))
    {
        // World may disconnect the original initial route before observing its onward request.
        return true;
    }
    if (!bahamut::ipc::HasAirshipTransferContext(requested) &&
        (!session.airshipTravel || !bahamut::ipc::HasAirshipTransferContext(session.airshipTravel->context)))
    {
        return true;
    }
    if (message.requestId.Valid() && message.requestId == session.incomingZoneRequestId &&
        requested == session.incomingZoneRequestContext && bahamut::ipc::ValidAirshipTransferContext(requested, message.sessionId) &&
        !session.airshipTravel && !session.airshipPendingHeld && session.airshipBooking &&
        session.airshipBooking->state == AirshipFinancialState::Arrived &&
        session.airshipBooking->lastOperationKind == AirshipOperationKind::MarkArrived &&
        session.airshipBooking->bookingId.words[0] == requested.bookingIdWord0 &&
        session.airshipBooking->bookingId.words[1] == requested.bookingIdWord1 &&
        session.airshipBooking->version != 0 && session.airshipBooking->version - 1 == requested.pendingVersion)
    {
        return true;
    }
    return bahamut::ipc::ValidAirshipTransferContext(requested, message.sessionId) &&
           session.airshipTravel && session.airshipTravel->context == requested;
}

MapSessionPlan MapSessionContainer::ApplySessionEnd(
    const bahamut::ipc::SessionEnd& message,
    const MapSessionEndCallback&    beforeErase,
    bahamut::ipc::IpcScope          scope)
{
    std::uint32_t sessionId = message.sessionId;
    auto          found     = sessions_.find(sessionId);
    if (found == sessions_.end())
    {
        MapSessionPlan plan;
        // Zero also confirms that this map holds no writer for the character.
        plan.scope  = scope;
        plan.action = MapSessionAction::SendSessionEndConfirm;
        plan.send   = bahamut::ipc::SessionEndConfirm{ sessionId, 0, message.destination.destinationZoneId, message.worldRegistrationGeneration, message.airshipTransfer, message.requestId, message.admissionStatus, message.destinationAdmissionStatus };
        return plan;
    }
    if (message.worldRegistrationGeneration != found->second.worldRegistrationGeneration ||
        (scope.kind == bahamut::ipc::MessageScope::Session && scope != found->second.ipcScope))
    {
        return {};
    }
    if (!IsAirshipSessionEndAuthorized(found->second, message))
    {
        MapSessionPlan plan;
        plan.error = MapSessionError::InvalidAirshipContext;
        return plan;
    }
    const auto& current = found->second;
    if (current.resourceMedicineSaving || current.resourceMedicineInventoryUnknown ||
        current.tonicMedicineSaving || current.tonicMedicineRaisePending ||
        current.friendlyProtectMedicineSaving || current.friendlyProtectMedicinePending ||
        current.cleanseMedicineSaving || current.cleanseMedicinePending)
    {
        MapSessionPlan plan;
        plan.error          = MapSessionError::CharacterLoadFailed;
        plan.characterError = CharacterRepositoryError::TransactionFailed;
        plan.dbStatus       = { db::DbError::TransactionFailed,
                                "Tonic participant persistence pending" };
        return plan;
    }
    const std::uint64_t worldRegistrationGeneration = found->second.worldRegistrationGeneration;
    const auto          responseScope               = scope.kind == bahamut::ipc::MessageScope::Session ? scope : found->second.ipcScope;

    std::uint32_t          destinationZoneId = message.destination.destinationZoneId;
    MapPersistenceBoundary boundary          = destinationZoneId == 0
                                                   ? MapPersistenceBoundary::Logout
                                                   : MapPersistenceBoundary::ZoneTransfer;

    std::optional<CharacterCore> persistenceCharacter;
    std::optional<std::uint32_t> playTimeLastUpdateSeconds;
    std::uint64_t                positionPersistenceRegistrationGeneration = 0;
    bool                         preserveWellFed                           = false;
    bool                         preserveCraftingFacilitySupport           = false;
    if (found != sessions_.end() && found->second.character.has_value())
    {
        persistenceCharacter                      = *found->second.character;
        playTimeLastUpdateSeconds                 = found->second.playTimeLastUpdateSeconds;
        positionPersistenceRegistrationGeneration = found->second.registrationGeneration;
        preserveWellFed                           = found->second.foodReloadPending;
        // Only a KO Return in progress stores the revival-pending state. A scripted actor
        // state never reaches storage as that marker, whatever value it carries.
        if (persistenceCharacter->actorState == kReturnRevivePendingActorState)
        {
            persistenceCharacter->actorState = protocol::map::kSetActorStatePassive;
        }
        if (found->second.returnRevivePending && persistenceCharacter->parameters.hp == 0U)
        {
            persistenceCharacter->actorState = kReturnRevivePendingActorState;
        }
        preserveCraftingFacilitySupport = found->second.craftingFacilityReloadPending;
        // Time does not run while logged out, so a timed row stores what is left. An
        // elapsed one keeps a second so its loss runs after the load.
        const std::uint64_t nowMillis = CurrentMillisecondsUtc();
        for (CharacterStatusEffect& row : persistenceCharacter->statusEffects)
        {
            const StatusEffect* live = row.statusId < kCharacterStatusEffectIdBase
                                           ? nullptr
                                           : found->second.statusEffects.Get(ToEffectId(row.statusId - kCharacterStatusEffectIdBase));
            if (live != nullptr && !live->IsPermanent())
            {
                row.duration = live->IsExpired(nowMillis)
                                   ? 1U
                                   : static_cast<std::uint32_t>((live->ExpiresAt() - nowMillis + 999U) / 1000U);
            }
        }
        if (destinationZoneId == 0)
        {
            persistenceCharacter->destinationZoneId    = 0;
            persistenceCharacter->destinationSpawnType = 0;
        }
        else
        {
            persistenceCharacter->destinationZoneId = destinationZoneId;
            persistenceCharacter->destinationSpawnType =
                static_cast<std::uint8_t>(message.destination.destinationSpawnType);
            persistenceCharacter->position.x        = message.destination.destinationX;
            persistenceCharacter->position.y        = message.destination.destinationY;
            persistenceCharacter->position.z        = message.destination.destinationZ;
            persistenceCharacter->position.rotation = message.destination.destinationRot;
            // A zone transfer leaves any content area for the named destination.
            persistenceCharacter->contentReturn.reset();
        }
    }

    if (found != sessions_.end() && found->second.activeTradeTransaction.has_value())
    {
        const std::uint32_t otherTraderId =
            found->second.activeTradeTransaction->otherTraderActorId;
        auto otherFound = sessions_.find(otherTraderId);
        if (otherFound != sessions_.end() && otherFound->first != sessionId && otherFound->second.activeTradeTransaction.has_value() &&
            otherFound->second.activeTradeTransaction->relationGroupId == found->second.activeTradeTransaction->relationGroupId &&
            otherFound->second.activeTradeTransaction->otherTraderActorId == found->second.ActorId())
        {
            otherFound->second.activeTradeTransaction->otherTraderIsTrading = false;
            otherFound->second.activeTradeTransaction->otherTraderAccepted  = false;
        }
    }

    if (found != sessions_.end())
    {
        const auto traceSurvivingPark =
            [&](std::string_view slotName, const std::optional<MapEventCoroutineWait>& park)
        {
            if (!park.has_value())
            {
                return;
            }
            DebugEventsFmt(
                "trace-events action=SESSION_END_PARK boundary={} kind={} slot={} coroutineId={} actor={} owner={} sessionId={}",
                boundary == MapPersistenceBoundary::Logout ? "logout" : "zone-transfer",
                CoroutineWaitKindName(park->waitKind),
                slotName,
                park->coroutineId,
                park->actorId,
                park->eventOwner,
                sessionId);
        };
        traceSurvivingPark("foreground", found->second.eventCoroutineWait);
        traceSurvivingPark("background", found->second.backgroundCoroutineWait);
    }

    if (found != sessions_.end() && beforeErase)
    {
        beforeErase(found->second);
    }

    if (!found->second.guildleveSessionSuspended)
    {
        sessions_.erase(sessionId);
    }

    MapSessionPlan plan;
    plan.action                    = MapSessionAction::SendSessionEndConfirm;
    plan.scope                     = responseScope;
    plan.persistenceBoundary       = boundary;
    plan.persistenceCharacter      = std::move(persistenceCharacter);
    plan.playTimeLastUpdateSeconds = playTimeLastUpdateSeconds;
    plan.positionPersistenceRegistrationGeneration =
        positionPersistenceRegistrationGeneration;
    plan.persistenceWorldRegistrationGeneration = worldRegistrationGeneration;
    plan.preserveWellFed                        = preserveWellFed;
    plan.preserveCraftingFacilitySupport        = preserveCraftingFacilitySupport;
    plan.send                                   = bahamut::ipc::SessionEndConfirm{ sessionId, 0, destinationZoneId, worldRegistrationGeneration, message.airshipTransfer, message.requestId, message.admissionStatus, message.destinationAdmissionStatus };
    return plan;
}

std::optional<std::uint32_t> MapSessionContainer::AllocateClientlessSessionId(
    const std::uint32_t                  leaderSessionId,
    const std::span<const std::uint32_t> excludedIds) const
{
    if (leaderSessionId > kTrustLeaderSessionIdMax)
    {
        return std::nullopt;
    }
    const std::uint32_t blockStart = kTrustActorIdFirst + leaderSessionId * kTrustSlotsPerLeader;
    for (std::uint32_t slot = 0; slot < kTrustSlotsPerLeader; ++slot)
    {
        if (!sessions_.contains(blockStart + slot) &&
            std::find(excludedIds.begin(), excludedIds.end(), blockStart + slot) == excludedIds.end())
        {
            return blockStart + slot;
        }
    }
    return std::nullopt;
}

MapSession* MapSessionContainer::AddClientlessSession(
    const std::uint32_t sessionId,
    CharacterCore       character,
    const std::uint32_t leaderSessionId)
{
    if (sessionId < kTrustActorIdFirst || sessionId > kTrustActorIdLast || sessions_.contains(sessionId))
    {
        return nullptr;
    }

    // A trust starts without the template's saved statuses and content or jail return state.
    character.id = sessionId;
    character.statusEffects.clear();
    character.contentReturn.reset();
    character.jailOrigin.reset();

    MapSession session;
    session.sessionId                 = sessionId;
    session.isClientless              = true;
    session.clientlessLeaderSessionId = leaderSessionId;
    session.isLogin                   = false;
    session.needsZoneIn               = false;
    session.updatesLocked             = false;
    session.zoneInComplete            = true;
    session.loginReady                = true;
    session.zoneId                    = character.EffectiveZoneId();
    session.character                 = std::move(character);
    CopyPlayerParametersToBattleEntity(session.character->parameters, session);
    session.registrationGeneration = nextRegistrationGeneration_++;
    session.speedProfile           = ConfiguredPlayerSpeedProfile(ActiveMapSettings().baseSpeed);

    return &sessions_.insert_or_assign(sessionId, std::move(session)).first->second;
}

bool MapSessionContainer::RemoveClientlessSession(const std::uint32_t sessionId)
{
    const auto found = sessions_.find(sessionId);
    if (found == sessions_.end() || !found->second.isClientless)
    {
        return false;
    }
    sessions_.erase(found);
    return true;
}

bool MapSessionContainer::RemoveExact(std::uint32_t sessionId, std::uint64_t generation, const bahamut::ipc::AdmissionStatus& admissionStatus)
{
    const auto found = sessions_.find(sessionId);
    if (found == sessions_.end())
    {
        return true;
    }
    if (found->second.registrationGeneration != generation || found->second.admissionStatus != admissionStatus)
    {
        return false;
    }
    sessions_.erase(found);
    return true;
}

void MapSessionContainer::TickStatusEffects(const std::uint64_t nowMillis)
{
    for (auto& entry : sessions_)
    {
        MapSession& session = entry.second;
        session.statusEffects.TickEffects(nowMillis);
        session.statusEffects.CheckExpiry(nowMillis, {}, session.foodReloadPending || session.foodUseSaving || TonicMedicineWellFedExpiryHeld(session), (session.resourceMedicineSaving || session.resourceMedicineInventoryUnknown) && !session.resourceMedicineShellInventoryPending && !session.resourceMedicineCleanseInventoryPending, session.tonicMedicineRaisePending, session.friendlyProtectMedicinePending, session.friendlyProtectMedicineStatusId, session.cleanseMedicinePending ? std::span<const std::uint32_t>(session.cleanseMedicineStatusIds) : std::span<const std::uint32_t>{});
    }
}

std::vector<std::uint32_t> MapSessionContainer::SessionIds() const
{
    std::vector<std::uint32_t> ids;
    ids.reserve(sessions_.size());
    for (const auto& entry : sessions_)
    {
        ids.push_back(entry.first);
    }
    return ids;
}

bool IsCombatDisciplineClass(const ClassId classId) noexcept
{
    switch (classId)
    {
        case ClassId::Pug:
        case ClassId::Gla:
        case ClassId::Mrd:
        case ClassId::Arc:
        case ClassId::Lnc:
        case ClassId::Thm:
        case ClassId::Cnj:
            return true;
        default:
            return false;
    }
}

std::string_view ToString(const ContentEntrantCheck check) noexcept
{
    switch (check)
    {
        case ContentEntrantCheck::Ready:
            return "ready";
        case ContentEntrantCheck::MissingCharacter:
            return "missingCharacter";
        case ContentEntrantCheck::NotInParty:
            return "notInParty";
        case ContentEntrantCheck::LinkDead:
            return "linkDead";
        case ContentEntrantCheck::OtherZone:
            return "otherZone";
        case ContentEntrantCheck::OutOfRange:
            return "outOfRange";
        case ContentEntrantCheck::InPrivateArea:
            return "inPrivateArea";
        case ContentEntrantCheck::InContent:
            return "inContent";
        case ContentEntrantCheck::Zoning:
            return "zoning";
        case ContentEntrantCheck::InEvent:
            return "inEvent";
        case ContentEntrantCheck::NotAlive:
            return "notAlive";
        case ContentEntrantCheck::WrongClass:
            return "wrongClass";
        case ContentEntrantCheck::Mounted:
            return "mounted";
        case ContentEntrantCheck::Busy:
            return "busy";
    }
    return "unknown";
}

ContentEntrantCheck EvaluateContentEntrant(
    const MapSession&                       member,
    const std::uint64_t                     partyGroupId,
    const std::uint32_t                     parentZoneId,
    const std::optional<CharacterPosition>& center,
    const double                            radiusYalms,
    const bool                              admitted,
    const bool                              allowGathering)
{
    if (!member.character.has_value())
    {
        return ContentEntrantCheck::MissingCharacter;
    }
    const CharacterCore& character = *member.character;
    if (!member.currentParty.has_value() || member.currentParty->isLocalContentBoundary ||
        member.currentParty->groupId != partyGroupId)
    {
        return ContentEntrantCheck::NotInParty;
    }
    if (member.isLinkDead)
    {
        return ContentEntrantCheck::LinkDead;
    }
    if (member.zoneId != parentZoneId || character.currentZoneId != parentZoneId)
    {
        return ContentEntrantCheck::OtherZone;
    }
    if (character.currentPrivateArea.has_value() || character.currentPrivateAreaType != 0)
    {
        return ContentEntrantCheck::InPrivateArea;
    }
    if (character.currentContentInstanceId != 0 || member.currentContentGroupId != 0 ||
        (member.contentParticipation.has_value() && !admitted) ||
        std::any_of(
            member.contentAreas.begin(),
            member.contentAreas.end(),
            [](const MapContentAreaState& area)
            {
                return !area.isFinished;
            }))
    {
        return ContentEntrantCheck::InContent;
    }
    if (!member.zoneInComplete || member.updatesLocked || character.destinationZoneId != 0 ||
        member.pendingZoneIn.has_value())
    {
        return ContentEntrantCheck::Zoning;
    }
    if ((member.currentEventOwner != 0 && !member.currentEventName.empty()) ||
        member.eventCoroutineWait.has_value() || member.backgroundCoroutineWait.has_value())
    {
        return ContentEntrantCheck::InEvent;
    }
    if (member.playerState != PlayerLifeState::Normal || member.Hp() == 0U)
    {
        return ContentEntrantCheck::NotAlive;
    }
    if (!IsCombatDisciplineClass(character.parameters.mainSkill) &&
        !(allowGathering && (character.parameters.mainSkill == ClassId::Min || character.parameters.mainSkill == ClassId::Btn || character.parameters.mainSkill == ClassId::Fsh)))
    {
        return ContentEntrantCheck::WrongClass;
    }
    if (character.chocobo.mountState != kCharacterMountStateNone)
    {
        return ContentEntrantCheck::Mounted;
    }
    if (member.activeTradeTransaction.has_value() || member.tonicMedicineRaisePending ||
        member.cleanseMedicinePending || member.tonicMedicineSaving ||
        member.friendlyProtectMedicineSaving || member.cleanseMedicineSaving)
    {
        return ContentEntrantCheck::Busy;
    }
    if (center.has_value())
    {
        const double deltaX = character.position.x - center->x;
        const double deltaZ = character.position.z - center->z;
        if (deltaX * deltaX + deltaZ * deltaZ > radiusYalms * radiusYalms)
        {
            return ContentEntrantCheck::OutOfRange;
        }
    }
    return ContentEntrantCheck::Ready;
}

void HydrateActiveQuestsFromCharacter(MapSession& session)
{
    session.activeQuests.clear();
    if (!session.character.has_value())
    {
        return;
    }
    for (const CharacterScenarioQuest& row : session.character->scenarioQuests)
    {
        if (row.questId == 0)
        {
            continue;
        }
        Quest quest;
        quest.questId  = row.questId;
        quest.actorId  = QuestActorIdFromId(row.questId);
        quest.sequence = row.currentPhase;
        session.activeQuests.emplace(row.questId, std::move(quest));
    }
}

Quest* FindQuestById(MapSession& session, std::uint32_t questId)
{
    auto it = session.activeQuests.find(questId);
    return it == session.activeQuests.end() ? nullptr : &it->second;
}

const Quest* FindQuestById(const MapSession& session, std::uint32_t questId)
{
    auto it = session.activeQuests.find(questId);
    return it == session.activeQuests.end() ? nullptr : &it->second;
}

bool SessionHoldsScenarioQuest(const MapSession& session, std::uint32_t questId)
{
    if (questId == 0 || !session.character.has_value())
    {
        return false;
    }
    return std::any_of(
        session.character->scenarioQuests.begin(),
        session.character->scenarioQuests.end(),
        [questId](const CharacterScenarioQuest& row)
        {
            return row.questId == questId;
        });
}

bool SessionInNoTrustContent(const MapSession& session)
{
    return std::any_of(
        session.contentAreas.begin(),
        session.contentAreas.end(),
        [](const MapContentAreaState& area)
        {
            return area.noTrusts && !area.isFinished;
        });
}

const MapContentActorState* FindContentActorByUniqueId(
    const MapSession& session,
    std::string_view  uniqueId)
{
    if (uniqueId.empty())
    {
        return nullptr;
    }
    for (const MapContentAreaState& contentArea : session.contentAreas)
    {
        for (const MapContentActorState& actor : contentArea.spawnedActors)
        {
            if (actor.uniqueId == uniqueId)
            {
                return &actor;
            }
        }
    }
    return nullptr;
}

bool IsContentPrivateAreaName(std::string_view areaName)
{
    // createContentArea names every content instance "SimpleContent<script>".
    return areaName.starts_with("SimpleContent");
}

void RecordContentReturnPoint(
    CharacterCore&           character,
    const std::uint32_t      zoneId,
    const CharacterPosition& position)
{
    const bool insideContent =
        character.currentContentInstanceId != 0 ||
        (character.currentPrivateArea.has_value() && IsContentPrivateAreaName(*character.currentPrivateArea));
    if (insideContent || zoneId == 0)
    {
        return;
    }
    character.contentReturn = CharacterContentReturn{ zoneId, position };
}

bool RestoreContentReturnPoint(CharacterCore& character)
{
    if (!character.contentReturn.has_value())
    {
        return false;
    }

    const CharacterContentReturn point = *character.contentReturn;
    character.contentReturn.reset();
    character.currentPrivateArea.reset();
    character.currentPrivateAreaType   = 0;
    character.currentContentInstanceId = 0;
    character.position                 = point.position;
    character.destinationZoneId        = point.zoneId;
    character.destinationSpawnType     = kContentReturnSpawnType;
    return true;
}

} // namespace bahamut::map
