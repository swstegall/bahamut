#pragma once

#include "actor/achievement_data.h"
#include "actor/actor_status_update.h"
#include "actor/character_persistence.h"
#include "actor/player_registry.h"
#include "db/database.h"
#include "ipc.h"
#include "ipc/ipc_envelope.h"
#include "lua/lua_runtime.h"
#include "map_packet_processor.h"
#include "protocol/sub_packet.h"
#include "retainer_meeting.h"
#include "zone/same_zone_move.h"
#include "zone/zone_in.h"
#include "zone/zone_in_dispatch.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bahamut::map
{

enum class MapRuntimeError
{
    None,
    PacketProcessorFailed,
    MissingSession,
    MissingCharacter,
    ZoneInFailed,
    PlayerRegistryFailed,
    ZoneInDispatchFailed,
    ZoneInApplyFailed,
    AchievementSummaryLoadFailed,
    CharacterSaveFailed,
    LuaRuntimeFailed,
    PacketBuildFailed,
    EventOwnerResolveFailed
};

[[nodiscard]] inline constexpr std::string_view ToString(MapRuntimeError error) noexcept
{
    switch (error)
    {
        case MapRuntimeError::None:
            return "None";
        case MapRuntimeError::PacketProcessorFailed:
            return "PacketProcessorFailed";
        case MapRuntimeError::MissingSession:
            return "MissingSession";
        case MapRuntimeError::MissingCharacter:
            return "MissingCharacter";
        case MapRuntimeError::ZoneInFailed:
            return "ZoneInFailed";
        case MapRuntimeError::PlayerRegistryFailed:
            return "PlayerRegistryFailed";
        case MapRuntimeError::ZoneInDispatchFailed:
            return "ZoneInDispatchFailed";
        case MapRuntimeError::ZoneInApplyFailed:
            return "ZoneInApplyFailed";
        case MapRuntimeError::AchievementSummaryLoadFailed:
            return "AchievementSummaryLoadFailed";
        case MapRuntimeError::CharacterSaveFailed:
            return "CharacterSaveFailed";
        case MapRuntimeError::LuaRuntimeFailed:
            return "LuaRuntimeFailed";
        case MapRuntimeError::PacketBuildFailed:
            return "PacketBuildFailed";
        case MapRuntimeError::EventOwnerResolveFailed:
            return "EventOwnerResolveFailed";
    }
    return "Unknown";
}

enum class MapRuntimeEventStateKind
{
    Started,
    Updated
};

struct MapRuntimeEventState
{
    MapRuntimeEventStateKind  kind           = MapRuntimeEventStateKind::Started;
    std::uint32_t             sessionId      = 0;
    std::uint32_t             triggerActorId = 0;
    std::uint32_t             ownerActorId   = 0;
    std::uint32_t             serverCodes    = 0;
    std::uint32_t             unknown1       = 0;
    std::uint32_t             unknown2       = 0;
    std::uint8_t              eventType      = 0;
    std::string               eventName;
    std::vector<std::uint8_t> encodedLuaParams;
};

struct ZoneInClientSendSegment
{
    std::size_t clientSendInsertIndex  = 0;
    std::size_t zoneInClientSendOffset = 0;
    std::size_t zoneInClientSendCount  = 0;
};

struct MapRuntimeResult
{
    bahamut::ipc::IpcScope                                                           scope;
    std::unordered_map<std::uint32_t, bahamut::ipc::IpcScope>                        recipientScopes;
    std::vector<bahamut::ipc::IpcEnvelope>                                           scopedBackendSends;
    std::vector<bahamut::ipc::IpcEnvelope>                                           scopedTerminalTradeCancels;
    std::vector<std::pair<bahamut::ipc::IpcScope, std::vector<protocol::SubPacket>>> scopedClientSends;
    MapRuntimeError                                                                  error                      = MapRuntimeError::None;
    MapPacketProcessorError                                                          packetError                = MapPacketProcessorError::None;
    protocol::PacketParseError                                                       parseError                 = protocol::PacketParseError::None;
    ZoneInError                                                                      zoneInError                = ZoneInError::None;
    PlayerRegistryError                                                              playerRegistryError        = PlayerRegistryError::None;
    ZoneInDispatchError                                                              zoneInDispatchError        = ZoneInDispatchError::None;
    ZoneInApplyError                                                                 zoneInApplyError           = ZoneInApplyError::None;
    CharacterRepositoryError                                                         characterRepositoryError   = CharacterRepositoryError::None;
    AchievementRepositoryError                                                       achievementRepositoryError = AchievementRepositoryError::None;
    RetainerRepositoryError                                                          retainerRepositoryError    = RetainerRepositoryError::None;
    RetainerMeetingPlacementError                                                    retainerPlacementError     = RetainerMeetingPlacementError::None;
    RetainerActorSpawnError                                                          retainerPresentationError =
        RetainerActorSpawnError::None;
    MapLuaRuntimeStatus                      luaRuntimeStatus;
    std::size_t                              bytesRead = 0;
    std::vector<MapPacketProcessorEvent>     events;
    std::vector<bahamut::ipc::AnyMessage>    backendSends;
    std::vector<protocol::SubPacket>         clientSends;
    std::vector<MapRuntimeEventState>        eventStates;
    std::vector<protocol::SubPacket>         zoneInClientSends;
    std::vector<ZoneInClientSendSegment>     zoneInClientSendSegments;
    std::vector<ZoneInPlan>                  zoneInPlans;
    std::vector<ZoneInDispatchIntent>        zoneInDispatchIntents;
    std::vector<ZoneInDispatchRuntimeAction> zoneInRuntimeActions;
    std::vector<ZoneInDispatchIntent>        deferredZoneInDispatchIntents;
    // Only native terminal cleanup can publish a cancellation after a rejected Lua batch.
    std::vector<bahamut::ipc::TradeCancel> terminalTradeCancels;

    [[nodiscard]] bool Succeeded() const;
};

struct MapPositionFlushResult
{
    CharacterRepositoryError error = CharacterRepositoryError::None;
    db::DbStatus             dbStatus;

    [[nodiscard]] bool Succeeded() const
    {
        return error == CharacterRepositoryError::None && dbStatus.Succeeded();
    }
};

enum class SameZoneMoveRuntimeError
{
    None,
    MissingSession,
    PlanFailed,
    ApplyFailed
};

struct SameZoneMoveRuntimeResult
{
    SameZoneMoveRuntimeError         error                  = SameZoneMoveRuntimeError::None;
    SameZoneMoveError                sameZoneMoveError      = SameZoneMoveError::None;
    SameZoneMoveApplyError           sameZoneMoveApplyError = SameZoneMoveApplyError::None;
    PlayerRegistryError              playerRegistryError    = PlayerRegistryError::None;
    SameZoneMovePlan                 plan;
    std::vector<protocol::SubPacket> clientSends;

    [[nodiscard]] bool Succeeded() const;
};

enum class EventRuntimeError
{
    None,
    MissingSession,
    MissingCharacter,
    MissingCurrentEvent,
    MissingEventTarget,
    MissingItemPackage,
    MissingTradeItem,
    MissingTradeTransaction,
    InvalidTradeSlot,
    MissingTradePartner,
    SelfTrade,
    StaleTradeRelation,
    DuplicateTradeTransaction,
    InventoryFull,
    AlreadyHasUnique,
    PacketBuildFailed,
    CharacterRepositoryFailed,
    PlayerRegistryFailed,
    RetainerRepositoryFailed,
    RetainerPlacementFailed,
    RetainerPresentationFailed,
    InvalidArgument,
    InvalidNpcLinkshellId,
    InvalidNpcLinkshellState
};

[[nodiscard]] inline constexpr std::string_view ToString(EventRuntimeError error) noexcept
{
    switch (error)
    {
        case EventRuntimeError::None:
            return "None";
        case EventRuntimeError::MissingSession:
            return "MissingSession";
        case EventRuntimeError::MissingCharacter:
            return "MissingCharacter";
        case EventRuntimeError::MissingCurrentEvent:
            return "MissingCurrentEvent";
        case EventRuntimeError::MissingEventTarget:
            return "MissingEventTarget";
        case EventRuntimeError::MissingItemPackage:
            return "MissingItemPackage";
        case EventRuntimeError::MissingTradeItem:
            return "MissingTradeItem";
        case EventRuntimeError::MissingTradeTransaction:
            return "MissingTradeTransaction";
        case EventRuntimeError::InvalidTradeSlot:
            return "InvalidTradeSlot";
        case EventRuntimeError::MissingTradePartner:
            return "MissingTradePartner";
        case EventRuntimeError::SelfTrade:
            return "SelfTrade";
        case EventRuntimeError::StaleTradeRelation:
            return "StaleTradeRelation";
        case EventRuntimeError::DuplicateTradeTransaction:
            return "DuplicateTradeTransaction";
        case EventRuntimeError::InventoryFull:
            return "InventoryFull";
        case EventRuntimeError::AlreadyHasUnique:
            return "AlreadyHasUnique";
        case EventRuntimeError::PacketBuildFailed:
            return "PacketBuildFailed";
        case EventRuntimeError::CharacterRepositoryFailed:
            return "CharacterRepositoryFailed";
        case EventRuntimeError::PlayerRegistryFailed:
            return "PlayerRegistryFailed";
        case EventRuntimeError::RetainerRepositoryFailed:
            return "RetainerRepositoryFailed";
        case EventRuntimeError::RetainerPlacementFailed:
            return "RetainerPlacementFailed";
        case EventRuntimeError::RetainerPresentationFailed:
            return "RetainerPresentationFailed";
        case EventRuntimeError::InvalidArgument:
            return "InvalidArgument";
        case EventRuntimeError::InvalidNpcLinkshellId:
            return "InvalidNpcLinkshellId";
        case EventRuntimeError::InvalidNpcLinkshellState:
            return "InvalidNpcLinkshellState";
    }
    return "Unknown";
}

struct EventRuntimeResult
{
    EventRuntimeError             error                    = EventRuntimeError::None;
    CharacterRepositoryError      characterRepositoryError = CharacterRepositoryError::None;
    RetainerRepositoryError       retainerRepositoryError  = RetainerRepositoryError::None;
    RetainerMeetingPlacementError retainerPlacementError   = RetainerMeetingPlacementError::None;
    RetainerActorSpawnError       retainerPresentationError =
        RetainerActorSpawnError::None;
    PlayerRegistryError              playerRegistryError    = PlayerRegistryError::None;
    ActorStatusUpdateError           actorStatusUpdateError = ActorStatusUpdateError::None;
    std::vector<protocol::SubPacket> clientSends;

    [[nodiscard]] bool Succeeded() const;
};

enum class ChocoboIssuanceError
{
    None,
    Unavailable,
    InvalidIssuance,
    WrongLender,
    InvalidName,
    MissingIssuance,
    AlreadyOwned,
    InventoryFull,
    PersistenceFailed,
    Unknown
};

[[nodiscard]] inline constexpr std::string_view ToString(ChocoboIssuanceError error) noexcept
{
    switch (error)
    {
        case ChocoboIssuanceError::None:
            return "";
        case ChocoboIssuanceError::Unavailable:
            return "unavailable";
        case ChocoboIssuanceError::InvalidIssuance:
            return "invalid_issuance";
        case ChocoboIssuanceError::WrongLender:
            return "wrong_lender";
        case ChocoboIssuanceError::InvalidName:
            return "invalid_name";
        case ChocoboIssuanceError::MissingIssuance:
            return "missing_issuance";
        case ChocoboIssuanceError::AlreadyOwned:
            return "already_owned";
        case ChocoboIssuanceError::InventoryFull:
            return "inventory_full";
        case ChocoboIssuanceError::PersistenceFailed:
            return "persistence_failed";
        case ChocoboIssuanceError::Unknown:
            return "unknown";
    }
    return "unavailable";
}

struct ChocoboIssuanceResult
{
    ChocoboIssuanceError             error = ChocoboIssuanceError::None;
    std::vector<protocol::SubPacket> clientSends;

    [[nodiscard]] bool Succeeded() const
    {
        return error == ChocoboIssuanceError::None;
    }
};

enum class MapStatusTickError
{
    None,
    MissingSession,
    MissingCharacter,
    ProjectionFailed
};

[[nodiscard]] inline constexpr std::string_view ToString(MapStatusTickError error) noexcept
{
    switch (error)
    {
        case MapStatusTickError::None:
            return "None";
        case MapStatusTickError::MissingSession:
            return "MissingSession";
        case MapStatusTickError::MissingCharacter:
            return "MissingCharacter";
        case MapStatusTickError::ProjectionFailed:
            return "ProjectionFailed";
    }
    return "Unknown";
}

struct MapStatusTickResult
{
    MapStatusTickError               error = MapStatusTickError::None;
    std::vector<protocol::SubPacket> clientSends;

    [[nodiscard]] bool Succeeded() const
    {
        return error == MapStatusTickError::None;
    }
};

enum class MapBattleCommandTickError
{
    None,
    MissingSession,
    MissingCharacter
};

enum class MapCastBattleCommandError
{
    None,
    MissingSession,
    MissingCharacter,
    CasterIsKO,
    NotActive,
    MissingTarget,
    CommandSlotBusy,
    RecastNotReady,
    InvalidCommandId,
    UnsupportedCommandType,
    TargetTooFar,
    TargetTooClose,
    TargetTooHigh,
    TargetTooLow,
    TargetNotInFront,
    InsufficientTp,
    InsufficientMp,
    CommandNotAvailable,
    CasterMoving,
    TimingConditionNotMet,
    RaiseCommandLocked,
    ControlStatusPrevented
};

[[nodiscard]] inline constexpr std::string_view ToString(MapCastBattleCommandError error) noexcept
{
    switch (error)
    {
        case MapCastBattleCommandError::None:
            return "None";
        case MapCastBattleCommandError::MissingSession:
            return "MissingSession";
        case MapCastBattleCommandError::MissingCharacter:
            return "MissingCharacter";
        case MapCastBattleCommandError::CasterIsKO:
            return "CasterIsKO";
        case MapCastBattleCommandError::NotActive:
            return "NotActive";
        case MapCastBattleCommandError::MissingTarget:
            return "MissingTarget";
        case MapCastBattleCommandError::CommandSlotBusy:
            return "CommandSlotBusy";
        case MapCastBattleCommandError::RecastNotReady:
            return "RecastNotReady";
        case MapCastBattleCommandError::InvalidCommandId:
            return "InvalidCommandId";
        case MapCastBattleCommandError::UnsupportedCommandType:
            return "UnsupportedCommandType";
        case MapCastBattleCommandError::TargetTooFar:
            return "TargetTooFar";
        case MapCastBattleCommandError::TargetTooClose:
            return "TargetTooClose";
        case MapCastBattleCommandError::TargetTooHigh:
            return "TargetTooHigh";
        case MapCastBattleCommandError::TargetTooLow:
            return "TargetTooLow";
        case MapCastBattleCommandError::TargetNotInFront:
            return "TargetNotInFront";
        case MapCastBattleCommandError::InsufficientTp:
            return "InsufficientTp";
        case MapCastBattleCommandError::InsufficientMp:
            return "InsufficientMp";
        case MapCastBattleCommandError::CommandNotAvailable:
            return "CommandNotAvailable";
        case MapCastBattleCommandError::RaiseCommandLocked:
            return "RaiseCommandLocked";
        case MapCastBattleCommandError::ControlStatusPrevented:
            return "ControlStatusPrevented";
        case MapCastBattleCommandError::CasterMoving:
            return "CasterMoving";
        case MapCastBattleCommandError::TimingConditionNotMet:
            return "TimingConditionNotMet";
    }
    return "Unknown";
}

// charaWork.battleTemp.timingCommandFlag indices; an action's
// proc_requirement is the index + 1.
enum class TimingCommandFlag : std::uint8_t
{
    Miss  = 0,
    Evade = 1,
    Parry = 2,
    Block = 3,
};

enum class MapBattleCommandAdmission : std::uint8_t
{
    Started,
    Buffered,
};

struct MapCastBattleCommandResult
{
    MapCastBattleCommandError        error         = MapCastBattleCommandError::None;
    std::uint16_t                    commandId     = 0;
    std::uint32_t                    targetActorId = 0;
    std::vector<protocol::SubPacket> clientSends;
    MapBattleCommandAdmission        admission = MapBattleCommandAdmission::Started;

    [[nodiscard]] bool Succeeded() const
    {
        return error == MapCastBattleCommandError::None;
    }
};

[[nodiscard]] inline constexpr std::string_view ToString(MapBattleCommandTickError error) noexcept
{
    switch (error)
    {
        case MapBattleCommandTickError::None:
            return "None";
        case MapBattleCommandTickError::MissingSession:
            return "MissingSession";
        case MapBattleCommandTickError::MissingCharacter:
            return "MissingCharacter";
    }
    return "Unknown";
}

struct MapBattleCommandTickResult
{
    // True after a guarded pending command finalizes and applies its effects.
    bool finalized = false;
    // Set by ResolveWeaponSkillOrAbility when it sends the caster a command
    // result; ResolvePlayerBattleCommand reads it (with finalized) to start the
    // result floor. Tick results do not aggregate it.
    bool                             resultSent = false;
    MapBattleCommandTickError        error      = MapBattleCommandTickError::None;
    std::vector<protocol::SubPacket> clientSends;
    std::vector<std::pair<std::uint32_t, std::vector<protocol::SubPacket>>>
        crossSessionSends;

    [[nodiscard]] bool Succeeded() const
    {
        return error == MapBattleCommandTickError::None;
    }
};

enum class MapZoneTickError
{
    None,
    MissingZone
};

[[nodiscard]] inline constexpr std::string_view ToString(MapZoneTickError error) noexcept
{
    switch (error)
    {
        case MapZoneTickError::None:
            return "None";
        case MapZoneTickError::MissingZone:
            return "MissingZone";
    }
    return "Unknown";
}

struct MapZoneTickResult
{
    MapZoneTickError                 error = MapZoneTickError::None;
    std::vector<protocol::SubPacket> clientSends;

    [[nodiscard]] bool Succeeded() const
    {
        return error == MapZoneTickError::None;
    }
};

enum class MapMobTickError
{
    None,
    MissingMob,
    CharacterSaveFailed,
    PacketBuildFailed
};

struct MapMobTickResult
{
    MapMobTickError                  error = MapMobTickError::None;
    std::vector<protocol::SubPacket> clientSends;

    [[nodiscard]] bool Succeeded() const
    {
        return error == MapMobTickError::None;
    }
};

enum class MapMobDamageError
{
    None,
    MissingMob,
    CharacterSaveFailed,
    OwnerLost
};

struct MapMobDamageResult
{
    MapMobDamageError                error = MapMobDamageError::None;
    std::vector<protocol::SubPacket> clientSends;
    std::uint32_t                    actualDamageTaken      = 0U;
    std::uint32_t                    postReactionDamage     = 0U;
    bool                             battleCompleteDeferred = false;
    // Index in clientSends of the killed mob's 0x0134 death state; the X00/X01
    // companions follow it. A caller that sends the killing blow takes it with
    // TakeMobDeathState so the death lands ahead of the blow.
    std::optional<std::size_t> deathStateIndex;
    // A retail KO (MobState::retailKo) puts its whole pre-blow burst there
    // instead, deathStateCount packets long, to go out unchanged.
    bool        retailKo        = false;
    std::size_t deathStateCount = 0U;

    [[nodiscard]] bool Succeeded() const
    {
        return error == MapMobDamageError::None;
    }
};

enum class MapPlayerDamageError
{
    None,
    MissingSession,
    MissingCharacter,
    PendingMedicine
};

struct MapPlayerDamageResult
{
    MapPlayerDamageError             error = MapPlayerDamageError::None;
    std::vector<protocol::SubPacket> clientSends;
    std::uint32_t                    actualDamageTaken  = 0U;
    std::uint32_t                    postReactionDamage = 0U;
    // Vengeance counter held for the attacker's own result when the caller
    // asked to merge it; zero when none fired or it shipped separately.
    std::uint32_t vengeanceCounter = 0U;

    [[nodiscard]] bool Succeeded() const
    {
        return error == MapPlayerDamageError::None;
    }
};

enum class MapPlayerKOTickError
{
    None,
    MissingSession
};

[[nodiscard]] inline constexpr std::string_view ToString(MapPlayerKOTickError error) noexcept
{
    switch (error)
    {
        case MapPlayerKOTickError::None:
            return "None";
        case MapPlayerKOTickError::MissingSession:
            return "MissingSession";
    }
    return "Unknown";
}

struct MapPlayerKOTickResult
{
    MapPlayerKOTickError error = MapPlayerKOTickError::None;

    [[nodiscard]] bool Succeeded() const
    {
        return error == MapPlayerKOTickError::None;
    }
};

enum class MapPlayerReviveError
{
    None,
    MissingSession,
    MissingCharacter,
    PendingMedicine,
    PendingZoneChange
};

[[nodiscard]] inline constexpr std::string_view ToString(MapPlayerReviveError error) noexcept
{
    switch (error)
    {
        case MapPlayerReviveError::None:
            return "None";
        case MapPlayerReviveError::MissingSession:
            return "MissingSession";
        case MapPlayerReviveError::MissingCharacter:
            return "MissingCharacter";
        case MapPlayerReviveError::PendingMedicine:
            return "PendingMedicine";
        case MapPlayerReviveError::PendingZoneChange:
            return "PendingZoneChange";
    }
    return "Unknown";
}

enum class MapPlayerReviveWarpKind
{
    None,
    InPlace,
    SameZone,
    CrossZone
};

struct MapPlayerReviveResult
{
    bahamut::ipc::IpcScope                 scope;
    std::vector<bahamut::ipc::IpcEnvelope> scopedBackendSends;
    MapPlayerReviveError                   error           = MapPlayerReviveError::None;
    MapPlayerReviveWarpKind                warpKind        = MapPlayerReviveWarpKind::None;
    std::uint32_t                          warpAetheryteId = 0;
    std::uint32_t                          warpZoneId      = 0;
    std::vector<protocol::SubPacket>       clientSends;
    std::vector<bahamut::ipc::AnyMessage>  backendSends;

    [[nodiscard]] bool Succeeded() const
    {
        return error == MapPlayerReviveError::None;
    }
};

} // namespace bahamut::map
