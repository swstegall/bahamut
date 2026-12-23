#include "map_runtime.h"

#include "actor/system_actor_spawn.h"
#include "battle/battle_command_state_machine.h"
#include "battle/battle_entity.h"
#include "battle/combat_status.h"
#include "data/enums/status_effect.h"
#include "db/database.h"
#include "inventory/item_package.h"
#include "map_runtime_internal.h"
#include "map_runtime_inventory.h"
#include "map_runtime_movement.h"
#include "map_runtime_social.h"
#include "map_settings.h"
#include "navigation/navmesh_loader.h"
#include "protocol/game/c2s/0x0003_chat.h"
#include "protocol/game/c2s/0x00cd_set_target.h"
#include "protocol/game/s2c/0x0005_set_map.h"
#include "protocol/game/s2c/0x000c_set_music.h"
#include "protocol/game/s2c/0x000d_set_weather.h"
#include "protocol/game/s2c/0x0010_set_dalamud.h"
#include "protocol/game/s2c/0x00cf_move_actor_to_position.h"
#include "protocol/game/s2c/0x0131_end_event.h"
#include "protocol/game/s2c/0x0134_set_actor_state.h"
#include "protocol/game/s2c/0x0146_inventory_set_begin.h"
#include "protocol/game/s2c/0x0147_inventory_set_end.h"
#include "protocol/game/s2c/0x016d_inventory_begin_change.h"
#include "protocol/game/s2c/0x016e_inventory_end_change.h"
#include "protocol/game/s2c/0x017b_change_shadow_actor_flag.h"
#include "protocol/game/s2c/0x0193_set_control_state.h"
#include "protocol/game/s2c/game_message_variants.h"
#include "protocol/sub_packet.h"
#include "utils/charutils.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace bahamut::map
{

using runtime_detail::AppendKeepListMassDelete;
using runtime_detail::AppendLuaSameZoneMoveActionResult;
using runtime_detail::CleanupFinishedContentAreaExit;
using runtime_detail::ForgetSummonedRetainer;
using runtime_detail::MakeZoneTransferDestination;
using runtime_detail::ReleaseRunningContentAreaExit;
using runtime_detail::ResetSessionPresentation;

namespace
{

// Only the ride into a zone that forbids riding ends it. A lender mounts inside one.
[[nodiscard]] bool RidesIntoNoRideZone(const ZoneRegistry& zones, const std::uint32_t sourceZoneId, const std::uint32_t destinationZoneId)
{
    const ZoneDefinition* source      = zones.GetZone(sourceZoneId);
    const ZoneDefinition* destination = zones.GetZone(destinationZoneId);
    return source != nullptr && destination != nullptr && source->canRideChocobo && !destination->canRideChocobo;
}

} // namespace

namespace runtime_detail
{

[[nodiscard]] bahamut::ipc::ZoneTransferDestination MakeZoneTransferDestination(
    const MapLuaRuntimeAction& action)
{
    return bahamut::ipc::ZoneTransferDestination{
        action.destinationZoneId,
        action.spawnType,
        static_cast<float>(action.destinationPosition.x),
        static_cast<float>(action.destinationPosition.y),
        static_cast<float>(action.destinationPosition.z),
        static_cast<float>(action.destinationPosition.rotation)
    };
}

} // namespace runtime_detail

[[nodiscard]] bool IsCharacterInContentArea(
    const MapSession&          session,
    const MapContentAreaState& contentArea)
{
    if (contentArea.inPlace)
    {
        return contentArea.ownerSessionId == session.sessionId && CharacterInContentScope(session, contentArea);
    }
    if (!session.character.has_value() || !session.character->currentPrivateArea.has_value())
    {
        return false;
    }

    const CharacterCore& character = *session.character;
    return contentArea.ownerSessionId == session.sessionId && contentArea.parentZoneId == character.currentZoneId && contentArea.areaName == *character.currentPrivateArea && contentArea.privateAreaType == character.currentPrivateAreaType;
}

namespace runtime_detail
{

[[nodiscard]] MapContentAreaState* FindCurrentFinishedContentArea(MapSession& session)
{
    const auto found = std::find_if(
        session.contentAreas.begin(),
        session.contentAreas.end(),
        [&session](const MapContentAreaState& contentArea)
        {
            return contentArea.isFinished && IsCharacterInContentArea(session, contentArea);
        });
    if (found == session.contentAreas.end())
    {
        return nullptr;
    }

    return &*found;
}

void CleanupFinishedContentAreaExit(MapSession& session)
{
    MapContentAreaState* contentArea = FindCurrentFinishedContentArea(session);
    if (contentArea == nullptr)
    {
        return;
    }

    const std::uint32_t contentAreaId         = contentArea->contentAreaId;
    const std::uint32_t directorActorId       = contentArea->directorActorId;
    const std::uint64_t currentContentGroupId = session.currentContentGroupId;
    if (currentContentGroupId != 0)
    {
        const auto group = std::find_if(
            session.contentGroups.begin(),
            session.contentGroups.end(),
            [currentContentGroupId, directorActorId](const MapContentGroupState& state)
            {
                return state.groupId == currentContentGroupId && state.directorActorId == directorActorId;
            });
        if (group != session.contentGroups.end())
        {
            session.contentGroups.erase(group);
        }

        for (MapDirectorState& director : session.directors)
        {
            if (director.contentGroupId == currentContentGroupId)
            {
                director.contentGroupId = 0;
            }
        }

        session.activeBattleCommand.ClearPendingPlayerCommand();
        session.currentContentGroupId = 0;
    }

    session.contentAreas.erase(
        std::remove_if(
            session.contentAreas.begin(),
            session.contentAreas.end(),
            [contentAreaId](const MapContentAreaState& state)
            {
                return state.contentAreaId == contentAreaId;
            }),
        session.contentAreas.end());
}

// A teleport or a Return out of a running area calls no hook, and an area script may finish a run
// its owner left late or never. So the leave releases the group at once, since a group left
// behind gates every later zone-in re-establish. The area keeps ticking until its own
// contentFinished erases it. Aetheryte warps finish a Guildleve area first through
// FinishGuildleveAreaBeforeExit.
void ReleaseRunningContentAreaExit(MapSession& session)
{
    for (MapContentAreaState& contentArea : session.contentAreas)
    {
        if (contentArea.isFinished || !IsCharacterInContentArea(session, contentArea))
        {
            continue;
        }

        contentArea.ownerLeft = true;

        const MapContentGroupState* group =
            contentArea.directorActorId != 0
                ? FindContentGroupByDirector(session, contentArea.directorActorId)
                : nullptr;
        if (group == nullptr)
        {
            continue;
        }

        const std::uint64_t groupId = group->groupId;
        std::erase_if(
            session.contentGroups,
            [groupId](const MapContentGroupState& state)
            {
                return state.groupId == groupId;
            });
        for (MapDirectorState& director : session.directors)
        {
            if (director.contentGroupId == groupId)
            {
                director.contentGroupId = 0;
            }
        }
        if (session.currentContentGroupId == groupId)
        {
            session.currentContentGroupId = 0;
        }
    }
}

} // namespace runtime_detail

namespace runtime_detail
{

[[nodiscard]] bool AppendLuaSameZoneMoveActionResult(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    SameZoneMoveRuntimeResult  actionResult,
    std::string_view           actionName)
{
    if (!actionResult.Succeeded())
    {
        return FailLuaAction(result, status, actionName);
    }

    result.clientSends.insert(
        result.clientSends.end(),
        std::make_move_iterator(actionResult.clientSends.begin()),
        std::make_move_iterator(actionResult.clientSends.end()));
    return true;
}

} // namespace runtime_detail

const NavmeshProviderLookup& MapRuntimeMovement::Navmeshes() const
{
    return zoneRuntimeStates_;
}

std::optional<CharacterPosition> MapRuntimeMovement::SnapToGround(
    const std::uint32_t      zoneId,
    const CharacterPosition& position) const
{
    return zoneRuntimeStates_.ProviderForZone(zoneId).SnapToGround(position);
}

void MapRuntimeMovement::ComposeZoneNavmeshes()
{
    for (const ZoneDefinition& zone : runtime_.zoneRegistry_.Zones())
    {
        ZoneRuntimeState& state = zoneRuntimeStates_.GetOrCreate(zone.id);
        state.navmesh           = LoadZoneNavmesh(zone, *runtime_.navmeshLoader_);
        state.navmeshProvider   = ZoneNavmeshProvider(state.navmesh, *runtime_.navmeshLoader_);
    }
}

void MapRuntimeMovement::SetSeamlessBoundaryRegistry(
    const SeamlessBoundaryRegistry& seamlessBoundaryRegistry)
{
    seamlessBoundaryRegistry_ = &seamlessBoundaryRegistry;
}

void MapRuntimeMovement::SetZoneLineRegistry(const ZoneLineRegistry& zoneLineRegistry)
{
    zoneLineRegistry_ = &zoneLineRegistry;
}

SameZoneMoveRuntimeResult MapRuntimeMovement::MovePlayerWithinZone(
    std::uint32_t     sessionId,
    CharacterPosition position,
    std::uint16_t     spawnType)
{
    SameZoneMoveRuntimeResult result;
    MapSession*               session = runtime_.sessions_.GetSession(sessionId);
    if (session == nullptr)
    {
        result.error = SameZoneMoveRuntimeError::MissingSession;
        return result;
    }

    SameZoneMovePlan plan = PlanSameZoneMove(*session, position, spawnType);
    if (!plan.Succeeded())
    {
        result.sameZoneMoveError = plan.error;
        result.plan              = std::move(plan);
        result.error             = SameZoneMoveRuntimeError::PlanFailed;
        return result;
    }

    std::vector<protocol::SubPacket> clientSends;
    for (const SameZoneMoveEntry& entry : plan.entries)
    {
        if (entry.HasPacket())
        {
            clientSends.push_back(*entry.packet);
        }
    }

    // A move to where the character already stands, such as a rollback, is not a warp.
    const bool moved = !session->character || session->character->position.x != position.x ||
                       session->character->position.y != position.y || session->character->position.z != position.z;

    SameZoneMoveApplyResult applyResult = ApplySameZoneMovePlan(*session, runtime_.players_, plan);
    if (!applyResult.Succeeded())
    {
        if (applyResult.error == SameZoneMoveApplyError::PlayerRegistryFailed)
        {
            // ApplySameZoneMovePlan mutates the session before refreshing the
            // live-player index. Keep that position saved even when the
            // index update rejects the move.
            static_cast<void>(StagePositionPersistence(*session));
        }
        result.sameZoneMoveApplyError = applyResult.error;
        result.playerRegistryError    = applyResult.playerRegistryError;
        result.plan                   = std::move(plan);
        result.error                  = SameZoneMoveRuntimeError::ApplyFailed;
        return result;
    }

    static_cast<void>(StagePositionPersistence(*session));
    if (moved)
    {
        ++session->sameZoneMoveCount;
    }

    // A teleport moves the player without a position update, so peers must
    // learn the new spot and visibility must re-diff for the destination.
    BroadcastPlayerMove(*session);
    static_cast<void>(runtime_.SyncPlayerVisibility(*session));

    result.plan = std::move(plan);
    MapRuntime::StampClientPacketTargets(clientSends, sessionId);
    result.clientSends = std::move(clientSends);
    return result;
}

EventRuntimeResult MapRuntimeMovement::SetActorSpeed(
    std::uint32_t sessionId,
    std::uint32_t actorId,
    float         stopSpeed,
    float         walkSpeed,
    float         runSpeed,
    float         activeSpeed)
{
    EventRuntimeResult result;
    MapSession*        session = MapRuntime::ResolveEventTargetSession(runtime_.sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    const bool isSessionPlayer =
        session->character.has_value() && actorId == session->character->id;
    const PlayerSpeedProfile           profile{ stopSpeed, walkSpeed, runSpeed, activeSpeed, isSessionPlayer ? session->speedProfile.absoluteSpeed : std::nullopt };
    const PlayerSpeedProfile           speed  = isSessionPlayer
                                                    ? ProjectPlayerSpeedProfile(profile, StatusPlayerSpeedMultiplier(*session->character, session->speedMultiplier))
                                                    : profile;
    std::optional<protocol::SubPacket> packet = protocol::map::BuildSetActorSpeedPacket(
        actorId,
        speed.stop,
        speed.walk,
        speed.run,
        speed.active);
    if (!packet.has_value())
    {
        result.error = EventRuntimeError::PacketBuildFailed;
        return result;
    }

    if (isSessionPlayer)
    {
        session->speedProfile = profile;
    }
    result.clientSends.push_back(std::move(*packet));
    return result;
}

EventRuntimeResult MapRuntimeMovement::SetPlayerMovementSpeed(
    std::uint32_t        sessionId,
    std::uint32_t        actorId,
    std::optional<float> absoluteSpeed)
{
    EventRuntimeResult result;
    MapSession*        session = MapRuntime::ResolveEventTargetSession(runtime_.sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }
    if (!session->character.has_value() || actorId != session->character->id ||
        (absoluteSpeed.has_value() &&
         (!std::isfinite(*absoluteSpeed) || *absoluteSpeed < 0.0F || *absoluteSpeed > 255.0F)))
    {
        result.error = EventRuntimeError::InvalidArgument;
        return result;
    }
    const bool mounted    = session->character->chocobo.mountState != kCharacterMountStateNone ||
                            session->character->actorState == protocol::map::kSetActorStateMounted;
    auto       profile    = absoluteSpeed.has_value()
                                ? session->speedProfile
                                : ConfiguredPlayerSpeedProfile(mounted ? ActiveMapSettings().mountSpeed : ActiveMapSettings().baseSpeed);
    profile.absoluteSpeed = absoluteSpeed.has_value()
                                ? std::optional<float>{ *absoluteSpeed / 10.0F }
                                : std::nullopt;
    const auto speed      = ProjectPlayerSpeedProfile(profile, StatusPlayerSpeedMultiplier(*session->character, 1.0F));
    auto       packet     = protocol::map::BuildSetActorSpeedPacket(actorId, speed.stop, speed.walk, speed.run, speed.active);
    if (!packet.has_value())
    {
        result.error = EventRuntimeError::PacketBuildFailed;
        return result;
    }
    session->speedProfile    = profile;
    session->speedMultiplier = 1.0F;
    result.clientSends.push_back(std::move(*packet));
    return result;
}

EventRuntimeResult MapRuntimeMovement::SetPlayerSpeedMultiplier(
    std::uint32_t sessionId,
    std::uint32_t actorId,
    float         multiplier)
{
    EventRuntimeResult result;
    MapSession*        session = MapRuntime::ResolveEventTargetSession(runtime_.sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    if (!std::isfinite(multiplier) || multiplier <= 0.0F)
    {
        result.error = EventRuntimeError::InvalidArgument;
        return result;
    }
    if (!session->character.has_value() || actorId != session->character->id)
    {
        result.error = EventRuntimeError::MissingEventTarget;
        return result;
    }

    const PlayerSpeedProfile speed =
        ProjectPlayerSpeedProfile(session->speedProfile, StatusPlayerSpeedMultiplier(*session->character, multiplier));
    std::optional<protocol::SubPacket> packet = protocol::map::BuildSetActorSpeedPacket(
        actorId,
        speed.stop,
        speed.walk,
        speed.run,
        speed.active);
    if (!packet.has_value())
    {
        result.error = EventRuntimeError::PacketBuildFailed;
        return result;
    }

    session->speedMultiplier = multiplier;
    result.clientSends.push_back(std::move(*packet));
    return result;
}

bool MapRuntimeMovement::ApplyLuaPlayerPosition(
    MapRuntimeResult&          result,
    MapSession&                session,
    const MapLuaRuntimeStatus& status)
{
    if (!status.playerPosition.has_value())
    {
        return true;
    }

    if (!session.character.has_value())
    {
        result.error = MapRuntimeError::MissingCharacter;
        return false;
    }

    session.character->position = *status.playerPosition;
    static_cast<void>(StagePositionPersistence(session));
    session.seamlessHasLastSample = false;
    if (!runtime_.players_.Contains(session.sessionId))
    {
        runtime_.Inventory().CancelSeparatedTrade(result, session);
        return true;
    }

    PlayerRegistryResult playerResult = runtime_.players_.UpdatePlayerPosition(session);
    if (!playerResult.Succeeded())
    {
        result.playerRegistryError = playerResult.error;
        result.error               = MapRuntimeError::PlayerRegistryFailed;
        return false;
    }

    runtime_.Inventory().CancelSeparatedTrade(result, session);
    return true;
}

bool MapRuntimeMovement::StagePositionPersistence(const MapSession& session)
{
    return StagePositionPersistence(
        session.character->id,
        session.registrationGeneration,
        *session.character);
}

bool MapRuntimeMovement::StagePositionPersistence(
    const std::uint32_t  characterId,
    const std::uint64_t  registrationGeneration,
    const CharacterCore& character,
    const std::uint64_t  worldRegistrationGeneration)
{
    // A trust's position lives in memory only.
    if (const MapSession* live = runtime_.sessions_.GetSession(characterId); live != nullptr && live->isClientless)
    {
        return false;
    }
    if (runtime_.admissionBarrierEnabled_)
    {
        const auto sessionEnd = runtime_.characterEnds_.find(characterId);
        if (sessionEnd != runtime_.characterEnds_.end() && sessionEnd->second.accepted && !sessionEnd->second.draining)
        {
            const auto* current  = runtime_.sessions_.FindSessionByCharacterId(characterId);
            const bool  ownsLive = sessionEnd->second.ready && current && current->registrationGeneration == registrationGeneration &&
                                   runtime_.AuthorizeAdmissionTraffic(current->sessionId, current->admissionStatus);
            const auto* retained = runtime_.RetainedSessionEnd(characterId);
            const bool  ownsEnd  = sessionEnd->second.ready && retained != nullptr &&
                                   retained->registrationGeneration == registrationGeneration && retained->saving &&
                                   runtime_.AuthorizeAdmissionTraffic(retained->message.sessionId, retained->message.admissionStatus);
            if (!ownsLive && !ownsEnd)
            {
                return false;
            }
        }
    }
    // The pending transfer owns fenced placement, including its persistence generation.
    if (AirshipPositionFenced(characterId))
    {
        return false;
    }
    const auto registrationFound =
        positionPersistenceRegistrationGenerations_.find(characterId);
    if (registrationFound != positionPersistenceRegistrationGenerations_.end() &&
        registrationFound->second > registrationGeneration)
    {
        return false;
    }
    if (registrationFound == positionPersistenceRegistrationGenerations_.end() ||
        registrationFound->second < registrationGeneration)
    {
        positionPersistenceRegistrationGenerations_[characterId] =
            registrationGeneration;
    }
    PendingPositionPersistence pending;
    pending.registrationGeneration      = registrationGeneration;
    pending.position                    = character.position;
    pending.destinationZoneId           = character.destinationZoneId;
    pending.destinationSpawnType        = character.destinationSpawnType;
    pending.currentZoneId               = character.currentZoneId;
    pending.currentPrivateArea          = character.currentPrivateArea;
    pending.currentPrivateAreaType      = character.currentPrivateAreaType;
    pending.contentReturn               = character.contentReturn;
    pending.worldRegistrationGeneration = worldRegistrationGeneration;
    dirtyPositionSlots_[characterId]    = std::move(pending);
    return true;
}

void MapRuntimeMovement::ClearPositionPersistence(
    const std::uint32_t characterId,
    const std::uint64_t registrationGeneration)
{
    auto found = dirtyPositionSlots_.find(characterId);
    if (found != dirtyPositionSlots_.end() &&
        found->second.registrationGeneration == registrationGeneration)
    {
        dirtyPositionSlots_.erase(found);
    }
}

void MapRuntimeMovement::ApplyPositionPersistence(MapSession& session)
{
    CharacterCore&      character   = *session.character;
    const std::uint32_t characterId = character.id;
    // Fresh transfer placement must not inherit a closed session's snapshot.
    if (AirshipPositionFenced(characterId))
    {
        dirtyPositionSlots_.erase(characterId);
        return;
    }
    auto found = dirtyPositionSlots_.find(characterId);
    if (found != dirtyPositionSlots_.end() &&
        found->second.registrationGeneration < session.registrationGeneration)
    {
        if (runtime_.HasGuildleveReservation(session, CurrentMillisecondsUtc()))
        {
            dirtyPositionSlots_.erase(found);
            return;
        }
        const PendingPositionPersistence pending = found->second;
        // A jailed session is authoritative for the jail destination loaded
        // from the repository. Never let a closed public-session snapshot
        // move it out of jail during reconnect.
        if (character.jailOrigin.has_value())
        {
            dirtyPositionSlots_.erase(found);
            session.zoneId = character.EffectiveZoneId();
            return;
        }

        character.position             = pending.position;
        character.destinationZoneId    = pending.destinationZoneId;
        character.destinationSpawnType = pending.destinationSpawnType;
        // A reconnect loads its destination fresh, so the ended session's
        // previous zone is not applied with the rest of the snapshot.
        character.currentZoneId          = pending.currentZoneId;
        character.currentPrivateArea     = pending.currentPrivateArea;
        character.currentPrivateAreaType = pending.currentPrivateAreaType;
        character.contentReturn          = pending.contentReturn;

        // Content instances are session-owned and cannot be recreated by a
        // reconnect. Go back to the recorded return point when this map hosts
        // its zone. Otherwise keep the parent-zone position and the point, whose
        // saved destination routes the next login to the return zone's map.
        const bool returnHosted =
            character.contentReturn.has_value() && runtime_.zoneRegistry_.GetZone(character.contentReturn->zoneId) != nullptr;
        const bool restored = returnHosted && RestoreContentReturnPoint(character);
        if (restored)
        {
            ShowInfoFmt(
                "session reconnect: restored content return point sessionId={} fromZoneId={} toZoneId={} x={} y={} z={}",
                session.sessionId,
                character.currentZoneId,
                character.destinationZoneId,
                character.position.x,
                character.position.y,
                character.position.z);
        }
        else if (character.currentPrivateArea.has_value() &&
                 IsContentPrivateAreaName(*character.currentPrivateArea))
        {
            ShowInfoFmt(
                "session reconnect: dropping content private area, position kept sessionId={} privateArea=\"{}\" zoneId={}",
                session.sessionId,
                *character.currentPrivateArea,
                character.EffectiveZoneId());
            character.currentPrivateArea.reset();
            character.currentPrivateAreaType = 0;
        }

        session.zoneId                       = character.EffectiveZoneId();
        found->second.registrationGeneration = session.registrationGeneration;
        if (restored)
        {
            // Replace the ended snapshot so a flush cannot write the instance position back.
            static_cast<void>(StagePositionPersistence(session));
        }
    }
}

std::optional<MapRuntimeMovement::PendingPositionPersistence>
MapRuntimeMovement::SnapshotPositionPersistence(const std::uint32_t characterId) const
{
    const auto found = dirtyPositionSlots_.find(characterId);
    if (found == dirtyPositionSlots_.end())
    {
        return std::nullopt;
    }
    return found->second;
}

void MapRuntimeMovement::RestorePositionPersistence(
    const std::uint32_t                              characterId,
    const std::optional<PendingPositionPersistence>& snapshot)
{
    if (runtime_.admissionBarrierEnabled_ && runtime_.characterEnds_.contains(characterId) && runtime_.characterEnds_.at(characterId).accepted)
    {
        const auto* current = runtime_.sessions_.FindSessionByCharacterId(characterId);
        if (!current || !snapshot || current->registrationGeneration != snapshot->registrationGeneration ||
            !runtime_.AuthorizeAdmissionTraffic(current->sessionId, current->admissionStatus))
        {
            return;
        }
    }
    if (snapshot.has_value())
    {
        dirtyPositionSlots_[characterId] = *snapshot;
    }
    else
    {
        dirtyPositionSlots_.erase(characterId);
    }
}

CharacterSaveResult MapRuntimeMovement::SavePendingPosition(
    const std::uint32_t               characterId,
    const PendingPositionPersistence& pending,
    const PositionSaveRouting         routing)
{
    CharacterCore snapshot;
    snapshot.id                     = characterId;
    snapshot.position               = pending.position;
    snapshot.destinationZoneId      = pending.destinationZoneId;
    snapshot.destinationSpawnType   = pending.destinationSpawnType;
    snapshot.currentZoneId          = pending.currentZoneId;
    snapshot.currentPrivateArea     = pending.currentPrivateArea;
    snapshot.currentPrivateAreaType = pending.currentPrivateAreaType;
    snapshot.contentReturn          = pending.contentReturn;
    return RunOwnedCharacterSave(characterId, [&]
                                 {
                                     return SavePlayerPosition(snapshot, routing);
                                 });
}

MapPositionFlushResult MapRuntimeMovement::FlushDirtyPositions()
{
    const MapRuntime::OperationScope operation(runtime_);
    MapPositionFlushResult           result;
    for (auto found = dirtyPositionSlots_.begin(); found != dirtyPositionSlots_.end();)
    {
        const std::uint32_t characterId = found->first;
        // Fenced placement belongs to the pending transfer; discard, never persist.
        if (AirshipPositionFenced(characterId))
        {
            ShowWarningFmt("airship position fence: discarded dirty position characterId={}", characterId);
            found = dirtyPositionSlots_.erase(found);
            continue;
        }
        const PendingPositionPersistence pending = found->second;
        // A slot with no live session is the retry of a failed session-end
        // save, so it keeps that save's login routing.
        const PositionSaveRouting routing =
            runtime_.sessions_.FindSessionByCharacterId(characterId) == nullptr
                ? PositionSaveRouting::SessionEnd
                : PositionSaveRouting::Live;
        CharacterSaveResult saveResult = SavePendingPosition(characterId, pending, routing);
        if (!saveResult.Succeeded() && routing == PositionSaveRouting::SessionEnd &&
            ReadCharacterSessionOwnership(characterId) == CharacterSessionOwnership::Superseded)
        {
            ShowWarningFmt("character session: discarded superseded dirty position characterId={}", characterId);
            found = dirtyPositionSlots_.erase(found);
            continue;
        }
        if (!saveResult.Succeeded())
        {
            if (result.Succeeded())
            {
                result.error    = saveResult.error;
                result.dbStatus = saveResult.dbStatus;
            }
            ++found;
            continue;
        }

        found = dirtyPositionSlots_.erase(found);
    }

    return result;
}

bool MapRuntimeMovement::ApplyPositionUpdate(
    MapRuntimeResult&              result,
    const MapPacketProcessorEvent& event)
{
    if (event.action == MapSessionAction::PositionRejected)
    {
        DebugEventsFmt(
            "trace-events action=POSITION_DROPPED reason=stale-reposition zoneId={} sessionId={}",
            event.zoneId,
            event.sessionId);
        return true;
    }

    if (event.action != MapSessionAction::PositionUpdated)
    {
        return true;
    }

    MapSession* session = runtime_.sessions_.GetSession(event.sessionId);
    if (session == nullptr)
    {
        result.error = MapRuntimeError::MissingSession;
        return false;
    }

    if (session->updatesLocked ||
        session->statusEffects.HasActiveStatus(static_cast<std::uint32_t>(bahamut::StatusEffect::Stun), CurrentMillisecondsUtc()))
    {
        return true;
    }

    // The session registry already dropped this pre-ack sample; this branch only traces it.
    if (session->pendingZoneIn.has_value() && session->zoneInArrivalCount > 1)
    {
        DebugEventsFmt(
            "trace-events action=POSITION_DROPPED reason=pending-zone-in zoneId={} sessionId={}",
            session->pendingZoneIn->zoneId,
            event.sessionId);
        return true;
    }

    InterruptPlayerCastOnMovement(*session, result.clientSends, CurrentMillisecondsUtc());
    static_cast<void>(StagePositionPersistence(*session));
    PlayerRegistryResult playerResult = runtime_.players_.UpdatePlayerPosition(*session);
    if (!playerResult.Succeeded())
    {
        result.playerRegistryError = playerResult.error;
        result.error               = MapRuntimeError::PlayerRegistryFailed;
        return false;
    }

    runtime_.Inventory().CancelSeparatedTrade(result, *session);

    BroadcastPlayerMove(*session);

    bool zoneLineFired = false;
    if (!ApplyZoneLineCheck(result, *session, zoneLineFired))
    {
        return false;
    }

    // A fired line already cleared the client's actor table, so the streaming
    // and visibility passes below would push actors into a loading screen.
    if (zoneLineFired)
    {
        return true;
    }

    const std::size_t crossingSendBaseOffset = result.clientSends.size();
    const std::size_t seamlessChangesBefore  = session->seamlessZoneChangeCount;
    if (!ApplySeamlessBoundaryCheck(result, *session))
    {
        return false;
    }

    if (!runtime_.StreamNearbyZoneActors(result, *session))
    {
        return false;
    }

    if (!runtime_.SyncPlayerVisibility(*session))
    {
        result.error = MapRuntimeError::PacketBuildFailed;
        return false;
    }

    // The keep-list mass delete trails the crossing's population, as in retail.
    if (session->seamlessZoneChangeCount != seamlessChangesBefore &&
        !runtime_.AppendSeamlessKeepListMassDelete(result, *session, crossingSendBaseOffset))
    {
        return false;
    }

    runtime_.Inventory().RefreshGatheringTrackingSpeed(*session, result.clientSends);
    return true;
}

void MapRuntimeMovement::BroadcastPlayerMove(const MapSession& session)
{
    if (!runtime_.IsReadyPlayerVisibilitySession(session))
    {
        return;
    }

    const MapPlayer* player = runtime_.players_.GetPlayer(session.sessionId);
    if (player == nullptr)
    {
        return;
    }

    const CharacterPosition&           pos = session.character->position;
    std::optional<protocol::SubPacket> move =
        protocol::map::BuildMoveActorToPositionPacket(
            player->actorId,
            static_cast<float>(pos.x),
            static_cast<float>(pos.y),
            static_cast<float>(pos.z),
            static_cast<float>(pos.rotation),
            session.moveState);
    if (!move.has_value())
    {
        return;
    }

    // See docs/server/player-visibility.md for movement ordering.
    for (const std::uint32_t peerSessionId : runtime_.sessions_.SessionIds())
    {
        if (peerSessionId == session.sessionId)
        {
            continue;
        }

        const MapSession* peerSession = runtime_.sessions_.GetSession(peerSessionId);
        if (peerSession == nullptr || !runtime_.IsReadyPlayerVisibilitySession(*peerSession) ||
            (peerSession->zoneId != session.zoneId && !runtime_.HasRetainedSeamlessPeer(session, *peerSession)) ||
            std::find(
                peerSession->knownPlayerActorIds.begin(),
                peerSession->knownPlayerActorIds.end(),
                player->actorId) == peerSession->knownPlayerActorIds.end())
        {
            continue;
        }

        runtime_.AppendPendingSessionSends(peerSessionId, { *move });
    }
}

bool MapRuntimeMovement::ApplyZoneLineCheck(
    MapRuntimeResult& result,
    MapSession&       session,
    bool&             fired)
{
    fired = false;

    if (zoneLineRegistry_ == nullptr || !session.character.has_value())
    {
        return true;
    }

    // The position handler's own drop guard only covers arrivals after the
    // first, so a pending zone-in is rejected here unconditionally.
    if (session.pendingZoneIn.has_value())
    {
        return true;
    }

    // A content area is a private area named SimpleContent*, so this one test
    // excludes both private areas and content instances.
    if (session.character->currentPrivateArea.has_value())
    {
        return true;
    }

    const ZoneDefinition* currentZone = runtime_.zoneRegistry_.GetZone(session.zoneId);
    if (currentZone == nullptr)
    {
        return true;
    }

    const CharacterPosition& position = session.character->position;

    // The previous sample is owned by ApplySeamlessBoundaryCheck, which writes
    // it on every pass; this check only reads it.
    const ZoneLineAction action = zoneLineRegistry_->Evaluate(
        session.zoneId,
        position.x,
        position.z,
        position.y,
        session.seamlessHasLastSample,
        session.seamlessLastSampleX,
        session.seamlessLastSampleZ);

    if (action.kind == ZoneLineActionKind::None)
    {
        return true;
    }

    if (runtime_.zoneRegistry_.GetZone(action.destinationZoneId) == nullptr)
    {
        return true;
    }

    ZoneLine landingRow;
    landingRow.id                  = action.lineId;
    landingRow.sourceZoneId        = session.zoneId;
    landingRow.destinationZoneId   = action.destinationZoneId;
    landingRow.spawnType           = action.spawnType;
    landingRow.destinationX        = action.destinationX;
    landingRow.destinationY        = action.destinationY;
    landingRow.destinationZ        = action.destinationZ;
    landingRow.destinationRotation = action.destinationRotation;
    landingRow.lateralSpread       = action.lateralSpread;

    std::uniform_real_distribution<double> lateralSample(-1.0, 1.0);
    const CharacterPosition                landing =
        ZoneLineLanding(landingRow, lateralSample(zoneLineSpreadEngine_));

    session.lastZoneLineId = action.lineId;
    ++session.zoneLineCrossCount;
    session.nextZoneChangeState = kOverlandZoneLineChangeState;

    if (!ChangePlayerZone(
            result,
            session.sessionId,
            action.destinationZoneId,
            landing,
            action.spawnType,
            /*privateArea=*/std::nullopt,
            /*paLevel=*/0))
    {
        return false;
    }

    fired = true;
    return true;
}

void MapRuntimeMovement::NormalizeLoginSeamZone(MapSession& session)
{
    if (seamlessBoundaryRegistry_ == nullptr || !session.character.has_value() || session.character->currentPrivateArea.has_value() ||
        session.character->destinationZoneId != 0)
    {
        return;
    }

    const ZoneDefinition* currentZone = runtime_.zoneRegistry_.GetZone(session.zoneId);
    if (currentZone == nullptr)
    {
        return;
    }

    const CharacterPosition& position = session.character->position;
    const auto               owner    = seamlessBoundaryRegistry_->ResolveOwningZone(currentZone->regionId, session.zoneId, position.x, position.z, position.y);
    if (!owner.has_value() || runtime_.zoneRegistry_.GetZone(*owner) == nullptr)
    {
        return;
    }

    ShowInfoFmt("login placement: seam position moved to owning zone sessionId={} fromZoneId={} toZoneId={}", session.sessionId, session.zoneId, *owner);
    session.zoneId = *owner;
    MoveCharacterToZone(session, *owner);
    session.seamlessHasLastSample = false;
    static_cast<void>(StagePositionPersistence(session));
}

bool MapRuntimeMovement::ApplySeamlessBoundaryCheck(
    MapRuntimeResult& result,
    MapSession&       session)
{
    if (seamlessBoundaryRegistry_ == nullptr || !session.character.has_value())
    {
        return true;
    }

    if (session.character->currentPrivateArea.has_value())
    {
        return true;
    }

    const ZoneDefinition* currentZone = runtime_.zoneRegistry_.GetZone(session.zoneId);
    if (currentZone == nullptr)
    {
        return true;
    }

    const CharacterPosition& position = session.character->position;

    const bool   hadPreviousSample = session.seamlessHasLastSample;
    const double previousX         = session.seamlessLastSampleX;
    const double previousZ         = session.seamlessLastSampleZ;
    session.seamlessLastSampleX    = static_cast<float>(position.x);
    session.seamlessLastSampleZ    = static_cast<float>(position.z);
    session.seamlessHasLastSample  = true;

    SeamlessBoundaryAction action =
        seamlessBoundaryRegistry_->Evaluate(
            currentZone->regionId,
            session.zoneId,
            position.x,
            position.z,
            position.y,
            hadPreviousSample,
            previousX,
            previousZ);

    if (action.kind == SeamlessBoundaryActionKind::None)
    {
        return true;
    }

    const ZoneDefinition* targetZone = runtime_.zoneRegistry_.GetZone(action.zoneId);
    if (targetZone == nullptr)
    {
        return true;
    }

    if (action.kind == SeamlessBoundaryActionKind::ZoneChange)
    {
        const auto boundary = std::find_if(seamlessBoundaryRegistry_->Boundaries().begin(),
                                           seamlessBoundaryRegistry_->Boundaries().end(),
                                           [&](const SeamlessBoundary& candidate)
                                           {
                                               return candidate.id == action.boundaryId && candidate.regionId == currentZone->regionId &&
                                                      ((candidate.zoneId1 == session.zoneId && candidate.zoneId2 == targetZone->id) ||
                                                       (candidate.zoneId2 == session.zoneId && candidate.zoneId1 == targetZone->id));
                                           });
        if (currentZone->regionId == targetZone->regionId && boundary != seamlessBoundaryRegistry_->Boundaries().end())
        {
            // A swept segment can trigger zoning without landing inside the destination box.
            const auto& destinationBox = targetZone->id == boundary->zoneId1 ? boundary->zone1Box : boundary->zone2Box;
            if (IsPointInSeamlessBounds(position.x, position.z, destinationBox) && IsHeightInSeamlessBand(position.y, destinationBox))
            {
                runtime_.CaptureSeamlessPeerRetention(session, targetZone->id);
            }
        }
        return ApplySeamlessZoneChange(result, session, *targetZone, action.boundaryId);
    }

    return true;
}

bool MapRuntimeMovement::ApplySeamlessZoneChange(
    MapRuntimeResult&     result,
    MapSession&           session,
    const ZoneDefinition& destinationZone,
    std::uint32_t         boundaryId)
{
    runtime_.ReconcileAllSaintsWake();
    if (!session.character.has_value())
    {
        result.error = MapRuntimeError::MissingCharacter;
        return false;
    }

    session.activeBattleCommand.ClearPendingPlayerCommand();
    if (session.currentSpawnedRetainer.has_value())
    {
        // A seamless crossing keeps the client's actors, so the retainer leaves
        // explicitly and nothing may keep it streamed in afterwards.
        EventRuntimeResult despawned = runtime_.DespawnSummonedRetainer(session, true);
        for (protocol::SubPacket& packet : despawned.clientSends)
        {
            result.clientSends.push_back(std::move(packet));
        }
    }
    ForgetSummonedRetainer(session);
    if (RidesIntoNoRideZone(runtime_.zoneRegistry_, session.zoneId, destinationZone.id))
    {
        EventRuntimeResult dismounted = runtime_detail::DismountPlayer(runtime_, session, true, false);
        if (!dismounted.Succeeded())
        {
            result.error = MapRuntimeError::PacketBuildFailed;
            return false;
        }
        result.clientSends.insert(result.clientSends.end(), std::make_move_iterator(dismounted.clientSends.begin()), std::make_move_iterator(dismounted.clientSends.end()));
    }
    session.zoneId = destinationZone.id;
    MoveCharacterToZone(session, destinationZone.id);
    session.character->contentReturn.reset();
    session.character->destinationZoneId    = 0;
    session.character->destinationSpawnType = 0;
    session.character->currentPrivateArea.reset();
    session.character->currentPrivateAreaType   = 0;
    session.character->currentContentInstanceId = 0;
    session.lastSeamlessBoundaryId              = boundaryId;
    ++session.seamlessZoneChangeCount;
    runtime_.Inventory().CancelSeparatedTrade(result, session);
    static_cast<void>(StagePositionPersistence(session));

    ZoneInPlan plan;
    plan.kind          = ZoneInKind::Transfer;
    plan.areaKind      = ZoneAreaKind::PublicZone;
    plan.sessionId     = session.sessionId;
    plan.characterId   = session.character->id;
    plan.zoneId        = destinationZone.id;
    plan.zoneName      = destinationZone.zoneName;
    plan.zoneClassPath = destinationZone.classPath;

    PlayerRegistryResult playerResult = runtime_.players_.AddOrMovePlayer(session, plan);
    if (!playerResult.Succeeded())
    {
        result.playerRegistryError = playerResult.error;
        result.error               = MapRuntimeError::PlayerRegistryFailed;
        return false;
    }

    ResetSessionPresentation(session, destinationZone.id);
    std::optional<protocol::SubPacket> dalamud =
        protocol::map::BuildSetDalamudPacket(session.sessionId, ArrivalDalamudLevel());
    std::optional<protocol::SubPacket> music =
        protocol::map::BuildSetMusicPacket(
            session.sessionId,
            runtime_.CurrentContextMusic(session, destinationZone.id),
            protocol::map::kSetMusicEffectFadeIn);
    std::optional<protocol::SubPacket> weather =
        protocol::map::BuildSetWeatherPacket(
            session.sessionId,
            runtime_.PublicZoneWeather(destinationZone.id, runtime_.IsNormalWeatherZone(destinationZone.id) ? std::optional(runtime_.AllSaintsWakeNow().unixMillis) : std::nullopt),
            runtime_.IsNormalWeatherZone(destinationZone.id) ? kPublicWeatherTransitionSeconds : ArrivalWeatherTransition());
    std::optional<protocol::SubPacket> setMap =
        protocol::map::BuildSetMapPacket(
            session.sessionId,
            destinationZone.regionId,
            destinationZone.id);
    std::optional<protocol::SubPacket> shadowFlag =
        protocol::map::BuildChangeShadowActorFlagPacket(session.character->id, false);
    if (!dalamud.has_value() || !music.has_value() || !weather.has_value() ||
        !shadowFlag.has_value() || !setMap.has_value())
    {
        result.error = MapRuntimeError::PacketBuildFailed;
        return false;
    }

    // Preserve the documented order: shadow flag, Dalamud, music, weather, then map.
    // Music is always sent. See docs/server/seamless-streaming.md#crossing-bundle.
    result.clientSends.push_back(std::move(*shadowFlag));
    result.clientSends.push_back(std::move(*dalamud));
    result.clientSends.push_back(std::move(*music));
    result.clientSends.push_back(std::move(*weather));
    result.clientSends.push_back(std::move(*setMap));

    SystemActorSpawnPlan areaMasterPlan = BuildAreaMasterSpawnPlan(destinationZone);
    if (!areaMasterPlan.Succeeded())
    {
        result.error = MapRuntimeError::PacketBuildFailed;
        return false;
    }
    for (const SystemActorSpawnEntry& areaMasterEntry : areaMasterPlan.entries)
    {
        if (!areaMasterEntry.packet.has_value())
        {
            result.error = MapRuntimeError::PacketBuildFailed;
            return false;
        }

        result.clientSends.push_back(*areaMasterEntry.packet);
    }

    if (!AppendSeamlessResyncBundle(result, session))
    {
        return false;
    }

    // Peers still visible in the new zone are named in the crossing's keep-list mass delete.
    if (!runtime_.SyncPlayerVisibility(session))
    {
        result.error = MapRuntimeError::PacketBuildFailed;
        return false;
    }

    if (!runtime_.ApplyLuaHook(
            result,
            MapLuaHookKind::OnZoneIn,
            session.sessionId,
            destinationZone.id))
    {
        return false;
    }

    if (runtime_.luaRuntime_ != nullptr)
    {
        static_cast<void>(runtime_.luaRuntime_->RefreshQuestEnpcs(session));
        MergePendingClientSends(result, session);
        if (!runtime_.DispatchActorSpawnHooks(result, session, session.streamedActorIds))
        {
            return false;
        }
    }
    return true;
}

// Keep the documented resync chain; 0x0137 and 0x0197 remain omitted, and
// streamed claimed mobs get their claim pair again.
bool MapRuntimeMovement::AppendSeamlessResyncBundle(
    MapRuntimeResult& result,
    MapSession&       session)
{
    const CharacterCore& character = *session.character;

    PlayerSpawnContext context;
    context.isFirstSelfSpawn = false;
    context.speedProfile     = session.speedProfile;
    context.speedMultiplier  = session.speedMultiplier;
    context.netStatus        = PlayerNetStatus(session);

    context.omitsRentalMountPacket = true;

    PlayerSpawnPlan plan = BuildInitialSelfPlayerSpawnPlan(character, context);
    if (!plan.Succeeded())
    {
        result.error = MapRuntimeError::PacketBuildFailed;
        return false;
    }

    static constexpr std::array<PlayerSpawnEntryKind, 6> kResyncKindsBeforeGroup = {
        PlayerSpawnEntryKind::AddActorPacket,
        PlayerSpawnEntryKind::CommandPalettePackets,
        PlayerSpawnEntryKind::SetActorSpeedPacket,
        PlayerSpawnEntryKind::AppearancePacket,
        PlayerSpawnEntryKind::SetDisplayNamePacket,
        PlayerSpawnEntryKind::Unknown0xFPacket
    };
    static constexpr std::array<PlayerSpawnEntryKind, 5> kResyncKindsAfterGroup = {
        PlayerSpawnEntryKind::SetActorStatePacket,
        PlayerSpawnEntryKind::SubStatPacket,
        PlayerSpawnEntryKind::InitStatusPacket,
        PlayerSpawnEntryKind::ChangeActorExtraStatPacket,
        PlayerSpawnEntryKind::SetActorIsZoningPacket
    };
    const auto appendPlanKinds = [&result, &plan](const auto& kinds)
    {
        for (const PlayerSpawnEntry& entry : plan.entries)
        {
            const bool wanted =
                std::find(kinds.begin(), kinds.end(), entry.kind) != kinds.end();
            if (wanted && entry.HasPacket())
            {
                result.clientSends.push_back(*entry.packet);
            }
        }
    };

    appendPlanKinds(kResyncKindsBeforeGroup);

    if (!AppendSeamlessResyncGroupBlock(result, session))
    {
        return false;
    }

    appendPlanKinds(kResyncKindsAfterGroup);

    std::optional<protocol::SubPacket> inventoryBeginChange =
        protocol::map::BuildInventoryBeginChangePacket(character.id, false);
    std::optional<protocol::SubPacket> inventorySetBegin =
        protocol::map::BuildInventorySetBeginPacket(
            character.id,
            GetCharacterItemPackageCapacity(kCharacterItemPackageNormal).value_or(0),
            kCharacterItemPackageNormal);
    std::optional<protocol::SubPacket> inventorySetEnd =
        protocol::map::BuildInventorySetEndPacket(character.id);
    std::optional<protocol::SubPacket> inventoryEndChange =
        protocol::map::BuildInventoryEndChangePacket(character.id);
    if (!inventorySetBegin.has_value() || !inventoryBeginChange.has_value() || !inventorySetEnd.has_value() || !inventoryEndChange.has_value())
    {
        result.error = MapRuntimeError::PacketBuildFailed;
        return false;
    }

    result.clientSends.push_back(std::move(*inventoryBeginChange));
    result.clientSends.push_back(std::move(*inventorySetBegin));
    // An unclosed change merges with the client's next item transaction.
    // xivl-decomp:docs/net/item-transaction-failure-and-ordering.md#missing-frame-messages
    result.clientSends.push_back(std::move(*inventorySetEnd));
    result.clientSends.push_back(std::move(*inventoryEndChange));

    for (const PlayerSpawnEntry& entry : plan.entries)
    {
        if (entry.kind == PlayerSpawnEntryKind::ActorInstantiatePacket && entry.HasPacket())
        {
            result.clientSends.push_back(*entry.packet);
        }
    }

    const std::array<std::uint32_t, 1> viewer{ session.sessionId };
    // A resync must resend the claim even to a viewer that already received it.
    for (auto& [groupId, group] : runtime_.monsterGroups_)
    {
        static_cast<void>(groupId);
        std::erase_if(
            group.viewers,
            [&session](const MonsterGroupViewer& prior)
            {
                return prior.sessionId == session.sessionId;
            });
    }
    for (const std::uint32_t actorId : session.streamedActorIds)
    {
        const MobState* existing = runtime_.mobs_.Get(actorId);
        if (existing == nullptr || !existing->claim.has_value())
        {
            continue;
        }

        MobState& mob = runtime_.mobs_.GetOrCreate(actorId);
        std::erase_if(
            mob.claim->viewers,
            [&session](const MobClaimViewer& prior)
            {
                return prior.sessionId == session.sessionId &&
                       prior.registrationGeneration == session.registrationGeneration;
            });
        const std::vector<std::uint32_t> reached =
            runtime_.AppendMobClaimOccupancy(mob, viewer, result.clientSends);
        runtime_.AppendMobClaimHateType(mob, reached, 3U, result.clientSends);
    }
    return true;
}

bool MapRuntimeMovement::AppendSeamlessResyncGroupBlock(
    MapRuntimeResult& result,
    MapSession&       session)
{
    protocol::map::GroupHeader              group;
    std::vector<protocol::map::GroupMember> members;
    if (!runtime_.Social().BuildCurrentPartyCache(session, session.sessionId, group, members))
    {
        return true;
    }

    EventRuntimeResult roster = runtime_.Social().SendGroupRoster(
        session.sessionId,
        session.sessionId,
        session.zoneId,
        CurrentMillisecondsUtc(),
        group,
        members);
    if (!roster.Succeeded())
    {
        result.error = MapRuntimeError::PacketBuildFailed;
        return false;
    }

    result.clientSends.insert(
        result.clientSends.end(),
        std::make_move_iterator(roster.clientSends.begin()),
        std::make_move_iterator(roster.clientSends.end()));
    for (const protocol::map::GroupMember& member : members)
    {
        if (runtime_.mobs_.Get(member.actorId) != nullptr &&
            !runtime_.AppendActorStateAtQuicklyForAll(result.clientSends, member.actorId))
        {
            result.error = MapRuntimeError::PacketBuildFailed;
            return false;
        }
    }

    session.currentParty->hasBeenProjected = true;
    return true;
}

bool MapRuntimeMovement::ApplyLuaWorldManagerMoveInZone(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    const MapSession* routedTarget =
        runtime_.sessions_.FindSessionByCharacterId(action.actorId);
    if (action.actorId != 0U && routedTarget == nullptr)
    {
        SetLuaActionFailure(
            result,
            status,
            "failed to apply Lua runtime action WorldManagerDoPlayerMoveInZone");
        return false;
    }
    const std::uint32_t targetSessionId =
        routedTarget != nullptr ? routedTarget->sessionId : status.sessionId;

    if (!action.zoneEntranceId.has_value())
    {
        const std::size_t clientSendStart = result.clientSends.size();
        const bool        applied         = AppendLuaSameZoneMoveActionResult(
            result,
            status,
            MovePlayerWithinZone(
                targetSessionId,
                action.destinationPosition,
                action.spawnType),
            "WorldManagerDoPlayerMoveInZone");
        if (applied)
        {
            runtime_.Inventory().CancelSeparatedTrade(result, *runtime_.sessions_.GetSession(targetSessionId));
        }
        if (applied && targetSessionId != status.sessionId)
        {
            std::vector<protocol::SubPacket> routed;
            routed.reserve(result.clientSends.size() - clientSendStart);
            for (std::size_t index = clientSendStart; index < result.clientSends.size(); ++index)
            {
                result.clientSends[index].header.targetId = targetSessionId;
                routed.push_back(std::move(result.clientSends[index]));
            }
            result.clientSends.erase(
                result.clientSends.begin() + static_cast<std::ptrdiff_t>(clientSendStart),
                result.clientSends.end());
            runtime_.AppendPendingSessionSends(targetSessionId, std::move(routed));
        }
        return applied;
    }

    if (runtime_.zoneEntranceRegistry_ == nullptr)
    {
        SetLuaActionFailure(
            result,
            status,
            "failed to apply Lua runtime action WorldManagerDoZoneChange");
        return false;
    }

    const ZoneEntrance* entrance =
        runtime_.zoneEntranceRegistry_->GetEntrance(*action.zoneEntranceId);
    if (entrance == nullptr)
    {
        SetLuaActionFailure(
            result,
            status,
            "failed to apply Lua runtime action WorldManagerDoZoneChange");
        return false;
    }

    MapSession* session = runtime_.sessions_.GetSession(targetSessionId);
    if (session == nullptr || !session->character.has_value())
    {
        SetLuaActionFailure(
            result,
            status,
            "failed to apply Lua runtime action WorldManagerDoPlayerMoveInZone");
        return false;
    }

    if (entrance->zoneId != ActiveCharacterZoneId(*session))
    {
        return true;
    }

    const std::size_t clientSendStart = result.clientSends.size();
    const bool        applied         = AppendLuaSameZoneMoveActionResult(
        result,
        status,
        MovePlayerWithinZone(
            targetSessionId,
            entrance->position,
            entrance->spawnType),
        "WorldManagerDoPlayerMoveInZone");
    if (applied)
    {
        runtime_.Inventory().CancelSeparatedTrade(result, *session);
        if (targetSessionId != status.sessionId)
        {
            runtime_.RouteResultTailToSession(result, clientSendStart, result.zoneInClientSends.size(), targetSessionId);
        }
    }
    return applied;
}

bool MapRuntimeMovement::ChangePlayerZone(
    MapRuntimeResult&                 result,
    std::uint32_t                     sessionId,
    std::uint32_t                     zoneId,
    CharacterPosition                 position,
    std::uint16_t                     spawnType,
    const std::optional<std::string>& privateArea,
    std::uint32_t                     paLevel)
{
    MapSession* session = runtime_.sessions_.GetSession(sessionId);
    if (session)
    {
        result.recipientScopes.try_emplace(sessionId, session->ipcScope);
    }
    if (session == nullptr || !session->character.has_value())
    {
        result.error = MapRuntimeError::MissingSession;
        return false;
    }

    if (session->tonicMedicineRaisePending || session->cleanseMedicinePending || (session->tonicMedicineSaving || session->friendlyProtectMedicineSaving || session->cleanseMedicineSaving))
    {
        result.error                    = MapRuntimeError::CharacterSaveFailed;
        result.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return false;
    }
    if (!runtime_.Inventory().CloseLocalGuildleveSynthesisForTransfer(*session, "local-synthesis-zone-change"))
    {
        result.error                    = MapRuntimeError::CharacterSaveFailed;
        result.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return false;
    }
    runtime_.ClearConfirmationOffer(*session, false);
    runtime_.ClearConfirmationOffer(*session, true);
    session->activeBattleCommand.ClearPendingPlayerCommand();
    // Any zone change past the refusal supersedes a pending participant return.
    runtime_.pendingParticipantReturns_.erase(sessionId);
    if (session->character && session->character->currentContentInstanceId != 0U)
    {
        runtime_.lootListObtainPending_.insert(session->ActorId());
    }
    // A participant's leave drops it from the owner's run. An owner leaving a
    // running area sends its participants back before the leave releases the group.
    if (session->contentParticipation.has_value())
    {
        if (!runtime_.RemoveGuildleveParticipant(*session))
        {
            result.error = MapRuntimeError::CharacterSaveFailed;
            return false;
        }
        runtime_.DetachContentParticipation(*session, "zone-change");
    }
    std::vector<std::pair<std::uint32_t, std::vector<MapContentParticipant>>> leftAreas;
    for (const MapContentAreaState& contentArea : session->contentAreas)
    {
        if (!contentArea.isFinished && !contentArea.participants.empty() &&
            IsCharacterInContentArea(*session, contentArea))
        {
            leftAreas.emplace_back(contentArea.contentAreaId, contentArea.participants);
        }
    }
    for (auto& [contentAreaId, participants] : leftAreas)
    {
        runtime_.ReturnContentParticipants(
            session->sessionId,
            session->registrationGeneration,
            contentAreaId,
            std::move(participants),
            "owner-left");
    }
    ReleaseRunningContentAreaExit(*session);
    runtime_.FinishAbandonedRaids(result, *session);
    CleanupFinishedContentAreaExit(*session);

    CharacterCore& character       = *session->character;
    character.destinationZoneId    = zoneId;
    character.destinationSpawnType = static_cast<std::uint8_t>(spawnType);
    character.position             = position;
    if (privateArea.has_value() && !privateArea->empty())
    {
        character.currentPrivateArea       = privateArea;
        character.currentPrivateAreaType   = paLevel;
        character.currentContentInstanceId = 0;
        ShowInfoFmt(
            "zone change: enter private area sessionId={} zoneId={} privateArea=\"{}\" privateAreaType={}",
            sessionId,
            zoneId,
            *privateArea,
            paLevel);
    }
    else
    {
        if (character.currentPrivateArea.has_value())
        {
            ShowInfoFmt(
                "zone change: leave private area sessionId={} zoneId={} privateArea=\"{}\"",
                sessionId,
                zoneId,
                *character.currentPrivateArea);
        }
        character.currentPrivateArea       = std::nullopt;
        character.currentPrivateAreaType   = 0;
        character.currentContentInstanceId = 0;
    }
    // Every return from content lands here: the finish, a participant return and its retry.
    if (!character.currentPrivateArea.has_value() || !IsContentPrivateAreaName(*character.currentPrivateArea))
    {
        character.contentReturn.reset();
    }

    if (RidesIntoNoRideZone(runtime_.zoneRegistry_, session->zoneId, zoneId))
    {
        EventRuntimeResult dismounted = runtime_detail::DismountPlayer(runtime_, *session, true, false);
        if (!dismounted.Succeeded())
        {
            result.error = MapRuntimeError::PacketBuildFailed;
            return false;
        }
        result.clientSends.insert(result.clientSends.end(), std::make_move_iterator(dismounted.clientSends.begin()), std::make_move_iterator(dismounted.clientSends.end()));
    }

    static_cast<void>(StagePositionPersistence(*session));
    return runtime_.ApplyZoneInIntent(result, sessionId, MapRuntimeIntent::DoTransferZoneIn);
}

bool MapRuntimeMovement::ApplyLuaWorldManagerZoneChange(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    if (action.zoneEntranceId.has_value())
    {
        if (runtime_.zoneEntranceRegistry_ == nullptr)
        {
            return true;
        }

        const ZoneEntrance* entrance =
            runtime_.zoneEntranceRegistry_->GetEntrance(*action.zoneEntranceId);
        if (entrance == nullptr)
        {
            return true;
        }

        MapLuaRuntimeAction entranceAction    = action;
        entranceAction.zoneEntranceId         = std::nullopt;
        entranceAction.destinationZoneId      = entrance->zoneId;
        entranceAction.destinationPrivateArea = entrance->privateAreaName;
        entranceAction.destinationPrivateAreaType =
            static_cast<std::int32_t>(entrance->privateAreaType);
        entranceAction.spawnType           = entrance->spawnType;
        entranceAction.destinationPosition = entrance->position;
        return ApplyLuaWorldManagerZoneChange(result, status, entranceAction);
    }

    const MapSession* routedTarget =
        runtime_.sessions_.FindSessionByCharacterId(action.actorId);
    if (action.actorId != 0U && routedTarget == nullptr)
    {
        SetLuaActionFailure(result, status, "WorldManagerDoZoneChange");
        return false;
    }
    const std::uint32_t targetSessionId =
        routedTarget != nullptr ? routedTarget->sessionId : status.sessionId;
    const auto* tonicTarget = runtime_.sessions_.GetSession(targetSessionId);
    if (tonicTarget && (tonicTarget->tonicMedicineRaisePending || tonicTarget->cleanseMedicinePending || (tonicTarget->tonicMedicineSaving || tonicTarget->friendlyProtectMedicineSaving || tonicTarget->cleanseMedicineSaving)))
    {
        SetLuaActionFailure(result, status, "WorldManagerDoZoneChange");
        return false;
    }
    const bool        routeToOtherSession = targetSessionId != status.sessionId;
    const std::size_t clientSendStart     = result.clientSends.size();
    const std::size_t zoneSendStart       = result.zoneInClientSends.size();

    if (routeToOtherSession && routedTarget != nullptr && routedTarget->character.has_value() &&
        (routedTarget->currentContentGroupId != 0U ||
         routedTarget->character->currentPrivateArea.has_value()))
    {
        SetLuaActionFailure(result, status, "WorldManagerDoZoneChange");
        return false;
    }

    if (runtime_.zoneRegistry_.GetZone(action.destinationZoneId) == nullptr)
    {
        // The world transfers the targeted session, so the request, the
        // origin and the generation all belong to that session.
        if (MapSession* transferring = runtime_.sessions_.GetSession(targetSessionId); transferring != nullptr)
        {
            runtime_.ClearConfirmationOffer(*transferring, false);
            runtime_.ClearConfirmationOffer(*transferring, true);
        }
        const auto request = CreateZoneChangeRequest(targetSessionId, MakeZoneTransferDestination(action));
        if (!request.requestId.Valid())
        {
            SetLuaActionFailure(result, status, "WorldManagerDoZoneChange");
            return false;
        }
        AppendMapBackendSend(result, CaptureMapSessionScope(runtime_.sessions_, targetSessionId), request);
        return true;
    }

    if (action.spawnType > static_cast<std::uint16_t>(
                               std::numeric_limits<std::uint8_t>::max()) ||
        action.destinationPrivateAreaType < 0)
    {
        SetLuaActionFailure(
            result,
            status,
            "failed to apply Lua runtime action WorldManagerDoZoneChange");
        return false;
    }

    if (!ChangePlayerZone(
            result,
            targetSessionId,
            action.destinationZoneId,
            action.destinationPosition,
            action.spawnType,
            action.destinationPrivateArea,
            static_cast<std::uint32_t>(action.destinationPrivateAreaType)))
    {
        SetLuaActionFailure(
            result,
            status,
            "failed to apply Lua runtime action WorldManagerDoZoneChange");
        return false;
    }

    if (routeToOtherSession)
    {
        runtime_.RouteResultTailToSession(result, clientSendStart, zoneSendStart, targetSessionId);
    }

    return true;
}

bool MapRuntimeMovement::ApplyLuaWorldManagerJailPlayer(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    MapSession* target = runtime_.sessions_.FindSessionByCharacterId(action.actorId);
    if (target == nullptr || !target->character.has_value())
    {
        SetLuaActionFailure(result, status, "WorldManagerJailPlayer");
        return false;
    }

    if (AirshipPositionFenced(target->character->id))
    {
        SetLuaActionFailure(result, status, "WorldManagerJailPlayer");
        return false;
    }
    if (target->tonicMedicineRaisePending || target->cleanseMedicinePending || (target->tonicMedicineSaving || target->friendlyProtectMedicineSaving || target->cleanseMedicineSaving))
    {
        SetLuaActionFailure(result, status, "WorldManagerJailPlayer");
        return false;
    }
    CharacterCore& character = *target->character;
    if (runtime_.zoneRegistry_.GetZone(177) == nullptr ||
        character.jailOrigin.has_value() || character.destinationZoneId != 0 ||
        character.currentPrivateArea.has_value() || target->currentContentGroupId != 0)
    {
        SetLuaActionFailure(result, status, "WorldManagerJailPlayer");
        return false;
    }
    const MapSession                                before      = *target;
    const std::uint32_t                             characterId = character.id;
    const std::optional<PendingPositionPersistence> pendingBefore =
        SnapshotPositionPersistence(characterId);
    CharacterJailOrigin origin;
    origin.zoneId            = character.EffectiveZoneId();
    origin.position          = character.position;
    origin.spawnType         = character.destinationSpawnType != 0 ? character.destinationSpawnType : 2;
    origin.privateArea       = character.currentPrivateArea;
    origin.privateAreaType   = character.currentPrivateAreaType;
    CharacterSaveResult save = SaveCharacterJail(character.id, origin);
    if (!save.Succeeded())
    {
        result.characterRepositoryError = save.error;
        SetLuaActionFailure(result, status, "WorldManagerJailPlayer");
        return false;
    }
    character.jailOrigin = origin;

    MapLuaRuntimeAction transfer;
    transfer.kind                = MapLuaRuntimeActionKind::WorldManagerDoZoneChange;
    transfer.actorId             = character.id;
    transfer.destinationZoneId   = 177;
    transfer.destinationPosition = {};
    transfer.spawnType           = 2;
    if (ApplyLuaWorldManagerZoneChange(result, status, transfer))
    {
        return true;
    }

    const std::uint32_t targetSessionId = target->sessionId;
    *target                             = before;
    RestorePositionPersistence(characterId, pendingBefore);
    runtime_.players_.RemovePlayer(targetSessionId);
    ZoneInPlan restorePlan = PlanZoneIn(
        *target, runtime_.zoneRegistry_, ZoneInKind::Transfer, target->character->destinationSpawnType);
    if (restorePlan.Succeeded())
    {
        static_cast<void>(runtime_.players_.AddOrMovePlayer(*target, restorePlan));
    }
    CharacterSaveResult deleted = DeleteCharacterJail(characterId);
    if (!deleted.Succeeded())
    {
        target->character->jailOrigin   = origin;
        result.characterRepositoryError = deleted.error;
    }
    return false;
}

bool MapRuntimeMovement::ApplyLuaWorldManagerPardonPlayer(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    MapSession* target = runtime_.sessions_.FindSessionByCharacterId(action.actorId);
    if (target == nullptr || !target->character.has_value())
    {
        SetLuaActionFailure(result, status, "WorldManagerPardonPlayer");
        return false;
    }
    if (AirshipPositionFenced(target->character->id))
    {
        SetLuaActionFailure(result, status, "WorldManagerPardonPlayer");
        return false;
    }
    if (target->tonicMedicineRaisePending || target->cleanseMedicinePending || (target->tonicMedicineSaving || target->friendlyProtectMedicineSaving || target->cleanseMedicineSaving))
    {
        SetLuaActionFailure(result, status, "WorldManagerPardonPlayer");
        return false;
    }
    CharacterCore& character = *target->character;
    if (character.EffectiveZoneId() != 177 || character.destinationZoneId != 0)
    {
        SetLuaActionFailure(result, status, "WorldManagerPardonPlayer");
        return false;
    }

    std::optional<CharacterJailOrigin> origin = character.jailOrigin;
    if (!origin.has_value())
    {
        CharacterJailLoadResult loaded = LoadCharacterJail(character.id);
        if (!loaded.Succeeded())
        {
            result.characterRepositoryError = loaded.error;
            SetLuaActionFailure(result, status, "WorldManagerPardonPlayer");
            return false;
        }
        origin = loaded.origin;
    }
    if (!origin.has_value() || origin->zoneId == 0)
    {
        SetLuaActionFailure(result, status, "WorldManagerPardonPlayer");
        return false;
    }

    if (runtime_.zoneRegistry_.GetZone(origin->zoneId) == nullptr)
    {
        SetLuaActionFailure(result, status, "WorldManagerPardonPlayer");
        return false;
    }

    MapLuaRuntimeAction transfer;
    transfer.kind                       = MapLuaRuntimeActionKind::WorldManagerDoZoneChange;
    transfer.actorId                    = character.id;
    transfer.destinationZoneId          = origin->zoneId;
    transfer.destinationPrivateArea     = origin->privateArea;
    transfer.destinationPrivateAreaType = static_cast<std::int32_t>(origin->privateAreaType);
    transfer.destinationPosition        = origin->position;
    transfer.spawnType                  = origin->spawnType;

    const MapSession                                targetBeforeTransfer = *target;
    MapRuntimeResult                                resultBeforeTransfer = result;
    const std::uint32_t                             targetSessionId      = target->sessionId;
    const std::uint32_t                             characterId          = character.id;
    const std::optional<PendingPositionPersistence> pendingBefore =
        SnapshotPositionPersistence(characterId);
    const auto                                      pendingSendBeforeIt = runtime_.pendingSessionSends_.find(targetSessionId);
    std::optional<std::vector<protocol::SubPacket>> pendingBeforeTransfer;
    if (pendingSendBeforeIt != runtime_.pendingSessionSends_.end())
    {
        pendingBeforeTransfer = pendingSendBeforeIt->second;
    }
    const auto restoreTransferState = [&]()
    {
        result  = resultBeforeTransfer;
        *target = targetBeforeTransfer;
        runtime_.players_.RemovePlayer(targetSessionId);
        ZoneInPlan restorePlan = PlanZoneIn(
            *target, runtime_.zoneRegistry_, ZoneInKind::Transfer, target->character->destinationSpawnType);
        if (restorePlan.Succeeded())
        {
            static_cast<void>(runtime_.players_.AddOrMovePlayer(*target, restorePlan));
        }
        if (pendingBeforeTransfer.has_value())
        {
            runtime_.pendingSessionSends_[targetSessionId]      = *pendingBeforeTransfer;
            runtime_.pendingSessionSendScopes_[targetSessionId] = targetBeforeTransfer.ipcScope;
        }
        else
        {
            runtime_.pendingSessionSends_.erase(targetSessionId);
        }
        RestorePositionPersistence(characterId, pendingBefore);
    };
    if (!ApplyLuaWorldManagerZoneChange(result, status, transfer))
    {
        const CharacterRepositoryError repositoryError = result.characterRepositoryError;
        restoreTransferState();
        result.characterRepositoryError = repositoryError;
        SetLuaActionFailure(result, status, "WorldManagerPardonPlayer");
        return false;
    }

    CharacterSaveResult deleted = DeleteCharacterJail(character.id);
    if (!deleted.Succeeded())
    {
        restoreTransferState();
        const bool           positionStaged    = StagePositionPersistence(*target);
        const CharacterCore& restoredCharacter = *target->character;
        CharacterSaveResult  restoredPosition  = RunOwnedCharacterSave(
            restoredCharacter.id,
            [&restoredCharacter]
            {
                return SavePlayerPosition(restoredCharacter);
            });
        if (restoredPosition.Succeeded())
        {
            if (positionStaged)
            {
                ClearPositionPersistence(
                    target->character->id,
                    target->registrationGeneration);
            }
        }
        else if (pendingBefore.has_value())
        {
            // The direct rollback save did not acknowledge the restored
            // state. Preserve the exact pre-transfer snapshot for retry;
            // staging the jailed in-memory state above must not overwrite it.
            RestorePositionPersistence(characterId, pendingBefore);
        }
        result.characterRepositoryError = deleted.error;
        SetLuaActionFailure(result, status, "WorldManagerPardonPlayer");
        return false;
    }
    character.jailOrigin.reset();
    return true;
}

bool MapRuntimeMovement::ApplyLuaWorldManagerWarpToPrivateArea(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    MapSession* session = runtime_.sessions_.GetSession(status.sessionId);
    if (session == nullptr || !session->character.has_value())
    {
        SetLuaActionFailure(
            result,
            status,
            "failed to apply Lua runtime action WorldManagerWarpToPrivateArea");
        return false;
    }

    MapLuaRuntimeAction zoneChangeAction = action;
    zoneChangeAction.kind                = MapLuaRuntimeActionKind::WorldManagerDoZoneChange;
    zoneChangeAction.destinationZoneId   = session->character->currentZoneId;
    zoneChangeAction.zoneEntranceId      = std::nullopt;
    if (!zoneChangeAction.hasDestinationPosition)
    {
        zoneChangeAction.destinationPosition = session->character->position;
    }

    return ApplyLuaWorldManagerZoneChange(result, status, zoneChangeAction);
}

bool MapRuntimeMovement::ApplyLuaWorldManagerWarpToAetheryte(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    MapSession* target = runtime_.sessions_.FindSessionByCharacterId(action.actorId);
    if (target == nullptr || !target->character.has_value())
    {
        SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
        return false;
    }

    if (target->tonicMedicineRaisePending || target->cleanseMedicinePending || (target->tonicMedicineSaving || target->friendlyProtectMedicineSaving || target->cleanseMedicineSaving))
    {
        SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
        return false;
    }
    CharacterCore&        character   = *target->character;
    const bool            isInnReturn = action.returnRequest && action.innReturn;
    const bool            isKo        = character.parameters.hp == 0U || target->playerState == PlayerLifeState::KO;
    const std::uint32_t   nowSeconds  = CurrentSecondsUtc();
    const AetheryteSpawn* spawn       = nullptr;

    if (action.returnRequest)
    {
        if (!isKo && character.timers.GetValue(CharacterTimerSlot::ReturnTimer) > nowSeconds)
        {
            SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
            return false;
        }
        if (isInnReturn)
        {
            if (character.homepointInn == 0U || character.homepointInn > 3U ||
                runtime_.zoneRegistry_.GetZone(244U) == nullptr)
            {
                SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
                return false;
            }
        }
        else
        {
            if (action.aetheryteId == 0U || action.aetheryteId != character.homepoint)
            {
                SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
                return false;
            }
            spawn = runtime_.aetheryteSpawns_.Lookup(action.aetheryteId);
            if (spawn == nullptr ||
                std::find(
                    character.unlockedAetherytes.begin(),
                    character.unlockedAetherytes.end(),
                    action.aetheryteId) == character.unlockedAetherytes.end())
            {
                SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
                return false;
            }
        }
    }
    else
    {
        if (action.aetheryteId == 0U || action.sourceAetheryteId == action.aetheryteId)
        {
            SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
            return false;
        }
        spawn = runtime_.aetheryteSpawns_.Lookup(action.aetheryteId);
        if (spawn == nullptr ||
            std::find(
                character.unlockedAetherytes.begin(),
                character.unlockedAetherytes.end(),
                action.aetheryteId) == character.unlockedAetherytes.end() ||
            (action.sourceAetheryteId != 0U &&
             std::find(
                 character.unlockedAetherytes.begin(),
                 character.unlockedAetherytes.end(),
                 action.sourceAetheryteId) == character.unlockedAetherytes.end()))
        {
            SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
            return false;
        }
    }

    // A long-lived session earns anima while connected, so credit completed
    // intervals before the balance is compared or debited. The recovery stays
    // memory-only until a save succeeds, so every failure puts these values back
    // and the next attempt credits the same intervals again.
    const std::uint8_t  animaBeforeRecovery     = character.anima;
    const std::uint32_t animaRecoveryTimeBefore = character.animaRecoveryTime;
    bool                animaRecovered          = false;
    if (!action.returnRequest)
    {
        const CharacterAnimaRecovery recovery = RecoverCharacterAnima(
            character.anima,
            character.animaRecoveryTime,
            nowSeconds);
        animaRecovered              = recovery.anima != character.anima ||
                                      recovery.recoveryTime != character.animaRecoveryTime;
        character.anima             = recovery.anima;
        character.animaRecoveryTime = recovery.recoveryTime;
    }
    const auto revertAnimaRecovery = [&](CharacterCore& liveCharacter)
    {
        liveCharacter.anima             = animaBeforeRecovery;
        liveCharacter.animaRecoveryTime = animaRecoveryTimeBefore;
    };

    const std::uint16_t cost = action.returnRequest
                                   ? 0U
                                   : GetAetheryteTravelCost(
                                         character,
                                         action.aetheryteId,
                                         action.sourceAetheryteId);
    if (!action.returnRequest && ActiveMapSettings().teleportAnimaRequired &&
        character.anima < cost)
    {
        if (animaRecovered)
        {
            // The refusal keeps the credit only if it is persisted, so a reload agrees.
            const CharacterSaveResult creditSave = SaveCharacterAnima(
                character.id,
                character.anima,
                character.animaRecoveryTime);
            if (!creditSave.Succeeded())
            {
                revertAnimaRecovery(character);
            }
        }
        SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
        return false;
    }

    MapLuaRuntimeAction zoneChangeAction = action;
    zoneChangeAction.kind                = MapLuaRuntimeActionKind::WorldManagerDoZoneChange;
    zoneChangeAction.destinationPrivateArea.reset();
    zoneChangeAction.destinationPrivateAreaType = 0;
    zoneChangeAction.zoneEntranceId             = std::nullopt;
    zoneChangeAction.hasDestinationPosition     = true;
    // Return to the inn arrives as a teleport does.
    // xivl-decomp:docs/actor/zone-arrival-and-loading-release.md, Retail sequences
    zoneChangeAction.spawnType = 2U;
    if (action.returnRequest && isInnReturn)
    {
        zoneChangeAction.destinationZoneId = 244U;
        switch (character.homepointInn)
        {
            case 1:
                zoneChangeAction.destinationPosition = { -160.048, 0.000, -165.737, 0.000 };
                break;
            case 2:
                zoneChangeAction.destinationPosition = { 160.048, 0.000, 154.263, 0.000 };
                break;
            case 3:
                zoneChangeAction.destinationPosition = { 0.048, 0.000, -5.737, 0.000 };
                break;
            default:
                break;
        }
    }
    else
    {
        zoneChangeAction.destinationZoneId   = spawn->zoneId;
        zoneChangeAction.destinationPosition = spawn->position;
    }

    // The terminal saves own their transactions, so they finish before the transfer snapshot.
    if (!runtime_.FinishGuildleveAreaBeforeExit(result, status, *target))
    {
        revertAnimaRecovery(character);
        SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
        return false;
    }

    const MapSession                                beforeTransfer = *target;
    const MapRuntimeResult                          resultBefore   = result;
    const std::uint32_t                             characterId    = character.id;
    const std::optional<PendingPositionPersistence> pendingPositionBefore =
        SnapshotPositionPersistence(characterId);
    const auto                                      pendingSendBeforeIt = runtime_.pendingSessionSends_.find(target->sessionId);
    std::optional<std::vector<protocol::SubPacket>> pendingSendsBefore;
    if (pendingSendBeforeIt != runtime_.pendingSessionSends_.end())
    {
        pendingSendsBefore = pendingSendBeforeIt->second;
    }
    const auto restoreTransfer = [&]()
    {
        target = runtime_.sessions_.GetSession(beforeTransfer.sessionId);
        if (!target || target->registrationGeneration != beforeTransfer.registrationGeneration ||
            target->worldRegistrationGeneration != beforeTransfer.worldRegistrationGeneration)
        {
            return;
        }
        result  = resultBefore;
        *target = beforeTransfer;
        // The snapshot holds the recovered balance, but the rolled-back database
        // does not, so memory returns to the stored values.
        revertAnimaRecovery(*target->character);
        runtime_.players_.RemovePlayer(target->sessionId);
        ZoneInPlan restorePlan = PlanZoneIn(
            *target,
            runtime_.zoneRegistry_,
            ZoneInKind::Transfer,
            target->character->destinationSpawnType);
        if (restorePlan.Succeeded())
        {
            static_cast<void>(runtime_.players_.AddOrMovePlayer(*target, restorePlan));
        }
        if (pendingSendsBefore.has_value())
        {
            runtime_.pendingSessionSends_[target->sessionId]      = *pendingSendsBefore;
            runtime_.pendingSessionSendScopes_[target->sessionId] = beforeTransfer.ipcScope;
        }
        else
        {
            runtime_.pendingSessionSends_.erase(target->sessionId);
        }
        RestorePositionPersistence(characterId, pendingPositionBefore);
    };

    if (runtime_.outerGenericVars_ || !db::TransactionStart())
    {
        revertAnimaRecovery(character);
        SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
        return false;
    }
    runtime_.outerGenericVars_.emplace();
    bool                outerCommitted = false;
    bool                outerUnknown   = false;
    GenericVarScopeExit outerScope{ [this, &outerCommitted, &outerUnknown]
                                    {
                                        runtime_.FinishOuterGenericVars(outerCommitted, outerUnknown);
                                    } };
    const auto rollbackOuter = [&]
    {
        const auto error = db::LastErrorNumber();
        if (!db::TransactionRollback() || error == db::kServerGoneErrorNumber || error == db::kServerLostErrorNumber)
        {
            outerUnknown = true;
        }
    };
    const auto ownerLock = LockGenericCharacterVarOwner(characterId, runtime_.outerGenericVars_->transaction);
    if (!ownerLock.Pending())
    {
        rollbackOuter();
        revertAnimaRecovery(character);
        result.characterRepositoryError = ownerLock.error;
        SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
        return false;
    }

    if (action.returnRequest)
    {
        if (isKo)
        {
            // The player arrives dead and gets up at the home point. Revived before
            // the zone change, the client plays the get-up at the KO spot or not at all.
            target->returnRevivePending = true;
            target->returnReviveAtMs    = 0U;
        }
        if (!isKo)
        {
            constexpr std::uint32_t kReturnRecastSeconds = 900U;
            character.timers.values[static_cast<std::size_t>(CharacterTimerSlot::ReturnTimer)] =
                nowSeconds + kReturnRecastSeconds;
            CharacterSaveResult timerSave = SaveCharacterReturnTimer(
                character.id,
                character.timers.GetValue(CharacterTimerSlot::ReturnTimer));
            if (!timerSave.Succeeded())
            {
                rollbackOuter();
                restoreTransfer();
                result.characterRepositoryError = timerSave.error;
                SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
                return false;
            }
            // Appended ahead of the zone change so it precedes the zone-in bundle.
            auto recast = protocol::map::BuildSetControlStatePacket(
                target->ActorId(), protocol::map::kSetControlStateSubOpReturnRecast, kReturnRecastSeconds, nowSeconds);
            if (!recast)
            {
                rollbackOuter();
                restoreTransfer();
                SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
                return false;
            }
            recast->header.targetId = target->sessionId;
            result.clientSends.push_back(std::move(*recast));
        }
    }
    else if ((ActiveMapSettings().teleportAnimaRequired && cost != 0U) || animaRecovered)
    {
        if (ActiveMapSettings().teleportAnimaRequired && cost != 0U)
        {
            character.anima = static_cast<std::uint8_t>(character.anima - cost);
            if (character.animaRecoveryTime == 0U)
            {
                character.animaRecoveryTime = nowSeconds;
            }
        }
        CharacterSaveResult animaSave = SaveCharacterAnima(
            character.id,
            character.anima,
            character.animaRecoveryTime);
        if (!animaSave.Succeeded())
        {
            rollbackOuter();
            restoreTransfer();
            result.characterRepositoryError = animaSave.error;
            SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
            return false;
        }
    }

    // The client's Teleport and Return warning (worldMaster 26010 and 26024,
    // data/game_messages.yaml). Ending a rental with it is CALIBRATION.
    if (action.sourceAetheryteId == 0U)
    {
        EventRuntimeResult dismounted = runtime_detail::DismountPlayer(runtime_, *target, false, true);
        if (!dismounted.Succeeded())
        {
            rollbackOuter();
            restoreTransfer();
            SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
            return false;
        }
        result.clientSends.insert(result.clientSends.end(), std::make_move_iterator(dismounted.clientSends.begin()), std::make_move_iterator(dismounted.clientSends.end()));
    }

    if (!ApplyLuaWorldManagerZoneChange(result, status, zoneChangeAction))
    {
        const MapRuntimeError          runtimeError    = result.error;
        const CharacterRepositoryError repositoryError = result.characterRepositoryError;
        rollbackOuter();
        restoreTransfer();
        result.error                    = runtimeError;
        result.characterRepositoryError = repositoryError;
        SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
        return false;
    }

    if (runtime_.outerGenericVars_->transaction.failed)
    {
        rollbackOuter();
        restoreTransfer();
        SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
        return false;
    }
    bool outerCommitAcknowledged = false;
    try
    {
        outerCommitAcknowledged = db::TransactionCommit();
    }
    catch (...)
    {
        outerCommitAcknowledged = false;
    }
    if (!outerCommitAcknowledged)
    {
        outerUnknown = true;
        rollbackOuter();
        restoreTransfer();
        SetLuaActionFailure(result, status, "WorldManagerWarpToAetheryte");
        return false;
    }

    outerCommitted = true;
    if (!action.returnRequest && action.sourceAetheryteId == 0U)
    {
        static_cast<void>(runtime_.PublishPartyTeleportOffers(beforeTransfer, action.aetheryteId));
    }
    return true;
}

bool MapRuntimeMovement::ApplyLuaWorldManagerReleasePlayer(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    MapSession* target = runtime_.sessions_.FindSessionByCharacterId(action.actorId);
    if (target == nullptr)
    {
        DebugEventsFmt(
            "trace-events action=RELEASE_PLAYER result=miss reason=missing-target actor={} sessionId={}",
            action.actorId,
            status.sessionId);

        MapSession* caller = runtime_.sessions_.GetSession(status.sessionId);
        if (caller != nullptr && caller->character.has_value())
        {
            if (!AppendCommandEcho(
                    caller->character->id,
                    protocol::map::kMessageTypeSystemError,
                    "",
                    "unable to find player",
                    result.clientSends))
            {
                result.error = MapRuntimeError::PacketBuildFailed;
                return false;
            }
        }
        return true;
    }

    // Selector 5 is the client's forced-release path for a stuck event slot.
    constexpr std::uint8_t kReleaseTeardownSelector = 5;

    EventRuntimeResult releaseResult = runtime_.EndCurrentEvent(target->sessionId, kReleaseTeardownSelector);
    if (!releaseResult.Succeeded() &&
        releaseResult.error != EventRuntimeError::MissingCurrentEvent)
    {
        DebugEventsFmt(
            "trace-events action=RELEASE_PLAYER result=failed target={} sessionId={}",
            target->sessionId,
            status.sessionId);

        result.characterRepositoryError = releaseResult.characterRepositoryError;
        result.playerRegistryError      = releaseResult.playerRegistryError;
        return FailLuaAction(result, status, "WorldManagerReleasePlayer");
    }

    std::vector<protocol::SubPacket> releaseSends = std::move(releaseResult.clientSends);
    if (releaseResult.error == EventRuntimeError::MissingCurrentEvent)
    {
        // A failed hook can leave the client locked without server event state.
        DebugEventsFmt(
            "trace-events action=RELEASE_PLAYER result=no-event-unlock target={} sessionId={}",
            target->sessionId,
            status.sessionId);

        std::optional<protocol::SubPacket> unlockPacket =
            protocol::map::BuildEndEventPacket(
                target->sessionId, 0, "", 0, 0, kReleaseTeardownSelector);
        if (!unlockPacket.has_value())
        {
            result.error = MapRuntimeError::PacketBuildFailed;
            return false;
        }
        unlockPacket->header.targetId = target->sessionId;
        releaseSends.push_back(std::move(*unlockPacket));
    }
    else
    {
        DebugEventsFmt(
            "trace-events action=RELEASE_PLAYER result=event-ended target={} sessionId={}",
            target->sessionId,
            status.sessionId);
    }

    // Administrative release also clears any parked event coroutine.
    runtime_.ClearLuaEventCoroutineWaits(*target, "release-player");

    const bool routedSelf = target->sessionId == status.sessionId;
    DebugEventsFmt(
        "trace-events action=RELEASE_PLAYER route={} target={} sessionId={} sends={}",
        routedSelf ? "self" : "pending",
        target->sessionId,
        status.sessionId,
        releaseSends.size());

    if (routedSelf)
    {
        result.clientSends.insert(
            result.clientSends.end(),
            std::make_move_iterator(releaseSends.begin()),
            std::make_move_iterator(releaseSends.end()));
    }
    else
    {
        runtime_.AppendPendingSessionSends(target->sessionId, std::move(releaseSends));
    }
    return true;
}

bool MapRuntimeMovement::ApplyLuaWorldManagerWarpToActor(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    MapSession* caller = runtime_.sessions_.GetSession(status.sessionId);
    if (caller == nullptr || !caller->character.has_value())
    {
        return FailLuaAction(result, status, "WorldManagerWarpToActor");
    }

    if (caller->currentContentGroupId != 0)
    {
        if (!AppendCommandEcho(
                caller->character->id,
                protocol::map::kMessageTypeSystemError,
                "",
                "leave the duty first",
                result.clientSends))
        {
            result.error = MapRuntimeError::PacketBuildFailed;
            return false;
        }
        return true;
    }

    std::uint32_t              targetZoneId = 0;
    CharacterPosition          targetPosition;
    std::optional<std::string> targetPrivateArea;
    std::uint32_t              targetPrivateAreaType = 0;

    if (const MapSession* targetSession =
            runtime_.sessions_.FindSessionByCharacterId(action.actorId);
        targetSession != nullptr && targetSession->character.has_value())
    {
        // A content instance belongs to its owner session. Warping in by
        // private-area name would land outside the owner's roster and stream.
        if (targetSession->character->currentContentInstanceId != 0)
        {
            if (!AppendCommandEcho(
                    caller->character->id,
                    protocol::map::kMessageTypeSystemError,
                    "",
                    "target is inside instanced content",
                    result.clientSends))
            {
                result.error = MapRuntimeError::PacketBuildFailed;
                return false;
            }
            return true;
        }
        targetZoneId          = targetSession->character->currentZoneId;
        targetPosition        = targetSession->character->position;
        targetPrivateArea     = targetSession->character->currentPrivateArea;
        targetPrivateAreaType = targetSession->character->currentPrivateAreaType;
    }
    else if (const MobState* mob = runtime_.mobs_.Get(action.actorId);
             mob != nullptr)
    {
        targetZoneId   = mob->zoneId;
        targetPosition = mob->position;
    }
    else if (runtime_.scriptActorLookup_ != nullptr)
    {
        const ScriptActorLookupEntry* npc =
            runtime_.scriptActorLookup_->FindByActorId(action.actorId);
        if (npc == nullptr)
        {
            // Accept script actor class ids and prefer a spawn in the caller's zone.
            const std::uint32_t           callerZoneId = ActiveCharacterZoneId(*caller);
            const ScriptActorLookupEntry* bestInZone   = nullptr;
            const ScriptActorLookupEntry* bestOverall  = nullptr;
            for (const ScriptActorLookupEntry& entry : runtime_.scriptActorLookup_->Entries())
            {
                if (entry.spawn.actorClassId != action.actorId)
                {
                    continue;
                }

                if (bestOverall == nullptr || entry.spawn.spawnId < bestOverall->spawn.spawnId)
                {
                    bestOverall = &entry;
                }

                if (entry.spawn.zoneId == callerZoneId &&
                    (bestInZone == nullptr || entry.spawn.spawnId < bestInZone->spawn.spawnId))
                {
                    bestInZone = &entry;
                }
            }

            npc = bestInZone != nullptr ? bestInZone : bestOverall;
        }

        if (npc != nullptr)
        {
            targetZoneId   = npc->spawn.zoneId;
            targetPosition = npc->spawn.position;
            if (!npc->spawn.privateAreaName.empty())
            {
                targetPrivateArea     = npc->spawn.privateAreaName;
                targetPrivateAreaType = npc->spawn.privateAreaLevel;
            }
        }
    }

    if (targetZoneId == 0)
    {
        if (!AppendCommandEcho(
                caller->character->id,
                protocol::map::kMessageTypeSystemError,
                "",
                "unable to find actor " + std::to_string(action.actorId),
                result.clientSends))
        {
            result.error = MapRuntimeError::PacketBuildFailed;
            return false;
        }
        return true;
    }

    const bool samePrivateArea =
        caller->character->currentPrivateArea == targetPrivateArea &&
        (!targetPrivateArea.has_value() ||
         caller->character->currentPrivateAreaType == targetPrivateAreaType);

    if (targetZoneId == ActiveCharacterZoneId(*caller) && samePrivateArea)
    {
        const bool applied = AppendLuaSameZoneMoveActionResult(
            result,
            status,
            MovePlayerWithinZone(status.sessionId, targetPosition, 0x00),
            "WorldManagerWarpToActor");
        if (applied)
        {
            runtime_.Inventory().CancelSeparatedTrade(result, *caller);
        }
        return applied;
    }

    MapLuaRuntimeAction zoneChangeAction    = action;
    zoneChangeAction.kind                   = MapLuaRuntimeActionKind::WorldManagerDoZoneChange;
    zoneChangeAction.actorId                = 0;
    zoneChangeAction.destinationZoneId      = targetZoneId;
    zoneChangeAction.destinationPosition    = targetPosition;
    zoneChangeAction.hasDestinationPosition = true;
    zoneChangeAction.zoneEntranceId         = std::nullopt;
    zoneChangeAction.spawnType              = 0x02;
    zoneChangeAction.destinationPrivateArea = targetPrivateArea;
    zoneChangeAction.destinationPrivateAreaType =
        static_cast<std::int32_t>(targetPrivateAreaType);

    return ApplyLuaWorldManagerZoneChange(result, status, zoneChangeAction);
}

bool MapRuntimeMovement::ApplyLuaWorldManagerMovePlayerToActor(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    MapSession* target      = runtime_.sessions_.FindSessionByCharacterId(action.actorId);
    MapSession* destination = runtime_.sessions_.FindSessionByCharacterId(action.targetActorId);
    MapSession* caller      = runtime_.sessions_.GetSession(status.sessionId);
    if (caller == nullptr || !caller->character.has_value() ||
        caller->currentContentGroupId != 0U ||
        caller->character->currentPrivateArea.has_value() ||
        target == nullptr || destination == nullptr ||
        !target->character.has_value() || !destination->character.has_value() ||
        target->currentContentGroupId != 0U ||
        destination->currentContentGroupId != 0U ||
        target->character->currentPrivateArea.has_value() ||
        destination->character->currentPrivateArea.has_value())
    {
        SetLuaActionFailure(result, status, "WorldManagerMovePlayerToActor");
        return false;
    }

    const CharacterCore& destinationCharacter = *destination->character;
    if (target->character->currentZoneId == destinationCharacter.currentZoneId)
    {
        const std::size_t clientSendStart = result.clientSends.size();
        const bool        applied         = AppendLuaSameZoneMoveActionResult(
            result,
            status,
            MovePlayerWithinZone(target->sessionId, destinationCharacter.position, 0x00),
            "WorldManagerMovePlayerToActor");
        if (!applied)
        {
            return false;
        }
        runtime_.Inventory().CancelSeparatedTrade(result, *target);
        if (target->sessionId != status.sessionId)
        {
            std::vector<protocol::SubPacket> routed;
            routed.reserve(result.clientSends.size() - clientSendStart);
            for (std::size_t index = clientSendStart; index < result.clientSends.size(); ++index)
            {
                result.clientSends[index].header.targetId = target->sessionId;
                routed.push_back(std::move(result.clientSends[index]));
            }
            result.clientSends.erase(
                result.clientSends.begin() + static_cast<std::ptrdiff_t>(clientSendStart),
                result.clientSends.end());
            runtime_.AppendPendingSessionSends(target->sessionId, std::move(routed));
        }
        return true;
    }

    MapLuaRuntimeAction zoneChange;
    zoneChange.kind                       = MapLuaRuntimeActionKind::WorldManagerDoZoneChange;
    zoneChange.actorId                    = action.actorId;
    zoneChange.destinationZoneId          = destinationCharacter.currentZoneId;
    zoneChange.destinationPosition        = destinationCharacter.position;
    zoneChange.destinationPrivateArea     = std::nullopt;
    zoneChange.destinationPrivateAreaType = 0;
    zoneChange.spawnType                  = 0x02;
    zoneChange.zoneEntranceId             = std::nullopt;
    return ApplyLuaWorldManagerZoneChange(result, status, zoneChange);
}

bool MapRuntimeMovement::ApplyLuaWorldManagerWarpToPublicArea(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    MapSession* session = runtime_.sessions_.GetSession(status.sessionId);
    if (session == nullptr || !session->character.has_value())
    {
        SetLuaActionFailure(
            result,
            status,
            "failed to apply Lua runtime action WorldManagerWarpToPublicArea");
        return false;
    }

    MapLuaRuntimeAction zoneChangeAction        = action;
    zoneChangeAction.kind                       = MapLuaRuntimeActionKind::WorldManagerDoZoneChange;
    zoneChangeAction.destinationZoneId          = session->character->currentZoneId;
    zoneChangeAction.destinationPrivateArea     = std::nullopt;
    zoneChangeAction.destinationPrivateAreaType = 0;
    zoneChangeAction.zoneEntranceId             = std::nullopt;
    if (!zoneChangeAction.hasDestinationPosition)
    {
        zoneChangeAction.destinationPosition = session->character->position;
    }

    return ApplyLuaWorldManagerZoneChange(result, status, zoneChangeAction);
}

bool MapRuntimeMovement::ApplyLuaWorldManagerContentZoneChange(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    if (action.actorId == 0 || !action.hasContentAreaId || action.spawnType > static_cast<std::uint16_t>(std::numeric_limits<std::uint8_t>::max()))
    {
        SetLuaActionFailure(
            result,
            status,
            "failed to apply Lua runtime action WorldManagerDoZoneChangeContent");
        return false;
    }

    MapSession* session = runtime_.sessions_.GetSession(status.sessionId);
    if (session == nullptr || !session->character.has_value())
    {
        SetLuaActionFailure(
            result,
            status,
            "failed to apply Lua runtime action WorldManagerDoZoneChangeContent");
        return false;
    }

    MapContentAreaState* contentArea = FindContentArea(*session, action.contentAreaId);
    if (contentArea == nullptr || contentArea->isFinished)
    {
        SetLuaActionFailure(
            result,
            status,
            "failed to apply Lua runtime action WorldManagerDoZoneChangeContent");
        return false;
    }

    if (!runtime_.Inventory().CloseLocalGuildleveSynthesisForTransfer(*session, "local-synthesis-content-zone-change"))
    {
        result.error                    = MapRuntimeError::CharacterSaveFailed;
        result.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return false;
    }

    // The zone-in intent below can run Lua that grows or shrinks
    // session->contentAreas, so read everything the completion log needs now.
    const std::uint32_t warpContentAreaId     = contentArea->contentAreaId;
    const std::string   warpAreaName          = contentArea->areaName;
    const std::uint32_t warpPrivateAreaType   = contentArea->privateAreaType;
    const std::uint32_t warpParentZoneId      = contentArea->parentZoneId;
    const std::uint64_t warpContentInstanceId = ContentInstanceIdOf(*contentArea);

    session->activeBattleCommand.ClearPendingPlayerCommand();
    // The owner returns to the public position it holds right before the transfer.
    RecordContentReturnPoint(*session->character, session->character->currentZoneId, session->character->position);
    MoveCharacterToZone(*session, warpParentZoneId);
    CharacterCore& character           = *session->character;
    character.destinationZoneId        = 0;
    character.destinationSpawnType     = static_cast<std::uint8_t>(action.spawnType);
    character.currentPrivateArea       = warpAreaName;
    character.currentPrivateAreaType   = warpPrivateAreaType;
    character.currentContentInstanceId = warpContentInstanceId;
    character.position                 = action.destinationPosition;
    session->currentTarget             = kInvalidActorId;
    session->attackTarget              = protocol::map::kSetTargetNoAttackTarget;
    session->isAutoAttackEnabled       = false;
    static_cast<void>(StagePositionPersistence(*session));

    bool appendedPreWarpKick = false;
    if (!runtime_.Social().AppendPreWarpContentGroupKickEvent(
            result,
            *session,
            *contentArea,
            appendedPreWarpKick))
    {
        SetLuaActionFailure(
            result,
            status,
            "failed to apply Lua runtime action WorldManagerDoZoneChangeContent");
        return false;
    }

    if (!appendedPreWarpKick)
    {
        std::vector<protocol::SubPacket> announce;
        if (!runtime_.Social().AppendPreWarpPartyAnnounce(announce, *session, contentArea->parentZoneId))
        {
            SetLuaActionFailure(
                result,
                status,
                "failed to apply Lua runtime action WorldManagerDoZoneChangeContent");
            return false;
        }
        MapRuntime::StampClientPacketTargets(announce, session->sessionId);
        result.clientSends.insert(
            result.clientSends.end(),
            std::make_move_iterator(announce.begin()),
            std::make_move_iterator(announce.end()));
    }

    if (!runtime_.ApplyZoneInIntent(
            result,
            status.sessionId,
            MapRuntimeIntent::DoContentTransferZoneIn,
            appendedPreWarpKick))
    {
        SetLuaActionFailure(
            result,
            status,
            "failed to apply Lua runtime action WorldManagerDoZoneChangeContent");
        return false;
    }

    ShowInfoFmt(
        "content area: warp sessionId={} contentAreaId={} instanceId={:#x} privateArea=\"{}\" privateAreaType={} parentZoneId={} preWarpKick={}",
        status.sessionId,
        warpContentAreaId,
        warpContentInstanceId,
        warpAreaName,
        warpPrivateAreaType,
        warpParentZoneId,
        appendedPreWarpKick);

    std::optional<protocol::SubPacket> ownerKick;
    if (appendedPreWarpKick)
    {
        for (std::size_t index = result.zoneInClientSends.size(); index-- > 0;)
        {
            if (runtime_detail::HasMapServerOpcode(result.zoneInClientSends[index], protocol::MapServerOpcode::KickEvent))
            {
                ownerKick = result.zoneInClientSends[index];
                break;
            }
        }
    }
    runtime_.WarpContentParticipants(status.sessionId, warpContentAreaId, action, ownerKick ? &*ownerKick : nullptr);
    return true;
}

bool MapRuntimeMovement::AppendTransferKeepListMassDelete(
    MapRuntimeResult&                  result,
    const ZoneInDispatchRuntimeAction& action,
    std::size_t                        zoneInClientSendBaseOffset)
{
    std::vector<std::uint32_t> keepIds = {
        action.actorId,
        MakeAreaMasterActorId(action.zoneId),
        kDebugActorId,
        kWorldMasterActorId
    };

    const std::size_t sendCount = result.zoneInClientSends.size();
    for (std::size_t index = zoneInClientSendBaseOffset; index < sendCount; ++index)
    {
        const protocol::SubPacket&   packet = result.zoneInClientSends[index];
        std::optional<std::uint16_t> opcode = packet.GameOpcode();
        if (opcode.has_value() &&
            *opcode == static_cast<std::uint16_t>(protocol::MapServerOpcode::AddActor))
        {
            keepIds.push_back(packet.header.sourceId);
        }
    }

    if (!AppendKeepListMassDelete(result.zoneInClientSends, action.actorId, std::move(keepIds)))
    {
        result.error = MapRuntimeError::PacketBuildFailed;
        return false;
    }

    std::vector<protocol::SubPacket> statusReEnables;
    for (std::size_t index = zoneInClientSendBaseOffset; index < sendCount; ++index)
    {
        const protocol::SubPacket&   packet = result.zoneInClientSends[index];
        std::optional<std::uint16_t> opcode = packet.GameOpcode();
        if (opcode.has_value() &&
            (*opcode == static_cast<std::uint16_t>(protocol::MapServerOpcode::SetEventStatus) ||
             *opcode == static_cast<std::uint16_t>(protocol::MapServerOpcode::SetActorQuestGraphic)))
        {
            statusReEnables.push_back(packet);
        }
    }
    for (protocol::SubPacket& packet : statusReEnables)
    {
        result.zoneInClientSends.push_back(std::move(packet));
    }

    if (action.argument != 0)
    {
        constexpr std::uint16_t            kInstanceEntryTextId = 34108;
        std::optional<protocol::SubPacket> instanceText =
            protocol::map::BuildGameMessageWithoutActorPacket(
                kWorldMasterActorId,
                kWorldMasterActorId,
                kInstanceEntryTextId,
                protocol::map::kMessageTypeSystem);
        if (!instanceText.has_value())
        {
            result.error = MapRuntimeError::PacketBuildFailed;
            return false;
        }
        result.zoneInClientSends.push_back(std::move(*instanceText));
    }

    return true;
}

bool MapRuntime::ApplyLuaPlayerChangeSpeed(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    return AppendLuaActionResult(
        result,
        status,
        Movement().SetActorSpeed(
            status.sessionId,
            status.characterId,
            action.stopSpeed,
            action.walkSpeed,
            action.runSpeed,
            action.activeSpeed),
        "ChangeSpeed");
}

} // namespace bahamut::map
