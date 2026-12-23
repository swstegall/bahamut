#include "map_runtime.h"

#include "actor/attribute_medicine.h"
#include "battle/battle_entity.h"
#include "battle/combat_status.h"
#include "battle/combo_presentation.h"
#include "battle/retaliation.h"
#include "data/enums/modifier.h"
#include "data/enums/status_effect.h"
#include "inventory/item_persistence.h"
#include "lua/lua_command.h"
#include "lua/lua_status_effect.h"
#include "map_runtime_internal.h"
#include "map_runtime_inventory.h"
#include "map_runtime_movement.h"
#include "mob/mob_behavior.h"
#include "protocol/game/s2c/0x00d0_set_actor_speed.h"
#include "protocol/game/s2c/0x0179_set_actor_status_all.h"
#include "protocol/game/s2c/command_results.h"
#include "protocol/sub_packet.h"
#include "spell.h"
#include "utils/charutils.h"
#include "utils/mobutils.h"
#include "utils/party_bonus.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace bahamut::map
{

using runtime_detail::AppendEventPacket;
using runtime_detail::AppendNpcChantClear;
using runtime_detail::GetRawActorModifier;
using runtime_detail::kStatusLossAnimationId;
using runtime_detail::LuaEnpcBatchScope;

[[nodiscard]] std::optional<std::size_t> FindCharacterStatusEffectIndex(
    const CharacterCore& character,
    std::uint32_t        statusEffectId)
{
    const auto found = std::find_if(
        character.statusEffects.begin(),
        character.statusEffects.end(),
        [statusEffectId](const CharacterStatusEffect& statusEffect)
        {
            return statusEffect.statusId == statusEffectId;
        });
    if (found == character.statusEffects.end())
    {
        return std::nullopt;
    }

    return static_cast<std::size_t>(
        std::distance(character.statusEffects.begin(), found));
}

[[nodiscard]] std::size_t CountPresentedStatusEffects(
    std::span<const CharacterStatusEffect> effects,
    std::size_t                            end)
{
    return static_cast<std::size_t>(std::count_if(
        effects.begin(), effects.begin() + std::min(end, effects.size()), [](const CharacterStatusEffect& effect)
        {
            return effect.PresentedStatusId().has_value();
        }));
}

namespace runtime_detail
{

[[nodiscard]] std::int32_t GetRawActorModifier(
    const MapSession& session,
    std::uint32_t     actorId,
    std::uint32_t     modifierId)
{
    std::int32_t raw = 0;
    for (const MapActorModifierState& modifier : session.actorModifiers)
    {
        if (modifier.actorId == actorId && modifier.modifierId == modifierId)
        {
            raw = modifier.value;
            break;
        }
    }
    return raw;
}

} // namespace runtime_detail

void SetActorModifier(
    MapSession&   session,
    std::uint32_t actorId,
    std::uint32_t modifierId,
    std::int32_t  value)
{
    auto found = std::find_if(
        session.actorModifiers.begin(),
        session.actorModifiers.end(),
        [actorId, modifierId](const MapActorModifierState& modifier)
        {
            return modifier.actorId == actorId && modifier.modifierId == modifierId;
        });

    if (value == 0)
    {
        if (found != session.actorModifiers.end())
        {
            session.actorModifiers.erase(found);
        }

        return;
    }

    if (found != session.actorModifiers.end())
    {
        found->value = value;
        return;
    }

    MapActorModifierState modifier;
    modifier.actorId    = actorId;
    modifier.modifierId = modifierId;
    modifier.value      = value;
    session.actorModifiers.push_back(modifier);
}

namespace
{

bool statusChangesPlayerStats(const std::uint32_t id)
{
    return id == static_cast<std::uint32_t>(bahamut::StatusEffect::FistsOfFire) ||
           id == static_cast<std::uint32_t>(bahamut::StatusEffect::FistsOfEarth) ||
           id == static_cast<std::uint32_t>(bahamut::StatusEffect::Weakness) ||
           id == static_cast<std::uint32_t>(bahamut::StatusEffect::BrinkOfDeath) ||
           id == static_cast<std::uint32_t>(bahamut::StatusEffect::HpBoost) ||
           id == static_cast<std::uint32_t>(bahamut::StatusEffect::Comradery) ||
           id == static_cast<std::uint32_t>(bahamut::StatusEffect::StrengthInNumbers);
}

bool isFistsStance(const std::uint32_t id)
{
    return id == static_cast<std::uint32_t>(bahamut::StatusEffect::FistsOfFire) ||
           id == static_cast<std::uint32_t>(bahamut::StatusEffect::FistsOfEarth) ||
           id == static_cast<std::uint32_t>(bahamut::StatusEffect::FistsOfWind);
}

// worldMaster 30330 is the target-only "effect applied" line; the row shape
// matches AppendStatusWearOffRow.
constexpr std::uint32_t kStatusGainTextId      = 30330U;
constexpr std::uint32_t kStatusGainAnimationId = 0x7C000062U;

// worldMaster 33011 is the "recovers MP" line; 0x30000300 is the MP recovery effect.
constexpr std::uint32_t kMpRecoveryTextId   = 33011U;
constexpr std::uint32_t kMpRecoveryEffectId = 0x30000300U;

bool appendStatusPlayerSpeed(std::vector<protocol::SubPacket>& sends, const MapSession& session)
{
    if (!session.character)
    {
        return false;
    }
    const auto speed = ProjectPlayerSpeedProfile(
        session.speedProfile, StatusPlayerSpeedMultiplier(*session.character, session.speedMultiplier));
    auto packet = protocol::map::BuildSetActorSpeedPacket(
        session.ActorId(), speed.stop, speed.walk, speed.run, speed.active);
    if (!packet)
    {
        return false;
    }
    sends.push_back(std::move(*packet));
    return true;
}

inline constexpr std::uint64_t kDotPulseIntervalMillis = 3000U;

} // namespace

namespace
{

[[nodiscard]] std::vector<MapActorModifierState> ModifierDeltas(
    const std::vector<MapActorModifierState>& before,
    const std::vector<MapActorModifierState>& after)
{
    const auto find = [](const std::vector<MapActorModifierState>& rows, const MapActorModifierState& key)
    {
        return std::find_if(rows.begin(), rows.end(), [&key](const MapActorModifierState& row)
                            {
                                return row.actorId == key.actorId && row.modifierId == key.modifierId;
                            });
    };
    std::vector<MapActorModifierState> deltas;
    for (const MapActorModifierState& row : after)
    {
        const auto         old   = find(before, row);
        const std::int32_t delta = row.value - (old == before.end() ? 0 : old->value);
        if (delta != 0)
        {
            deltas.push_back({ row.actorId, row.modifierId, delta });
        }
    }
    for (const MapActorModifierState& row : before)
    {
        if (find(after, row) == after.end() && row.value != 0)
        {
            deltas.push_back({ row.actorId, row.modifierId, -row.value });
        }
    }
    return deltas;
}

void RevertModifierDeltas(MapSession& session, const std::vector<MapActorModifierState>& deltas)
{
    for (const MapActorModifierState& delta : deltas)
    {
        SetActorModifier(
            session,
            delta.actorId,
            delta.modifierId,
            GetRawActorModifier(session, delta.actorId, delta.modifierId) - delta.value);
    }
}

} // namespace

void MapRuntime::FireStatusModifierHook(
    MapSession&                       session,
    const StatusEffect&               effect,
    const std::string_view            hookName,
    std::vector<protocol::SubPacket>& sends)
{
    if (luaRuntime_ == nullptr || !session.character.has_value() || !RunsModifierHooks(effect.id))
    {
        return;
    }
    const std::uint32_t rawId = ToRawEffectId(effect.id);
    const bool          gain  = hookName == "onGain";
    const auto          held  = session.statusModifierRecords.find(rawId);
    if (!gain && held != session.statusModifierRecords.end() && held->second.gainFailed)
    {
        // The gain applied nothing, so there is nothing to reverse.
        session.statusModifierRecords.erase(held);
        return;
    }
    std::string_view zoneName;
    if (const ZoneDefinition* zone = zoneRegistry_.GetZone(session.zoneId); zone != nullptr)
    {
        zoneName = zone->zoneName;
    }
    const std::vector<MapActorModifierState> before = session.actorModifiers;
    MapLuaRuntimeStatus                      status =
        luaRuntime_->FireEffectHook(session, session.zoneId, zoneName, effect, hookName);
    bool applied = false;
    if (status.executed)
    {
        MapRuntimeResult hookResult;
        applied = ApplyLuaRuntimeStatus(hookResult, session, status);
        sends.insert(sends.end(),
                     std::make_move_iterator(hookResult.clientSends.begin()),
                     std::make_move_iterator(hookResult.clientSends.end()));
    }
    // A missing leaf or hook is not a failure; an error or a refused write is.
    const bool                               failed = status.error != MapLuaRuntimeError::None || (status.executed && !applied);
    const std::vector<MapActorModifierState> deltas = ModifierDeltas(before, session.actorModifiers);
    if (failed)
    {
        ShowErrorFmt("status effect hook failed: hook={} statusId={} actorId={} message={}", hookName, rawId, session.ActorId(), status.message);
        RevertModifierDeltas(session, deltas);
    }
    if (gain)
    {
        if (failed)
        {
            session.statusModifierRecords[rawId] = MapStatusModifierRecord{ true, {} };
        }
        else if (status.executed)
        {
            session.statusModifierRecords[rawId] = MapStatusModifierRecord{ false, deltas };
        }
        else
        {
            // No hook ran, so a later onLose must not subtract what was never added.
            session.statusModifierRecords[rawId] = MapStatusModifierRecord{ true, {} };
        }
        return;
    }
    const auto recorded = session.statusModifierRecords.find(rawId);
    if (recorded == session.statusModifierRecords.end())
    {
        return;
    }
    if (failed || !status.executed)
    {
        RevertModifierDeltas(session, recorded->second.deltas);
    }
    session.statusModifierRecords.erase(recorded);
}

namespace
{

// Adds delta to a mob modifier and erases the entry at zero. False, with the
// map untouched, when the sum leaves 32 bits.
bool AddMobModifier(
    std::unordered_map<std::uint32_t, std::int32_t>& modifiers,
    const std::uint32_t                              modifierId,
    const std::int64_t                               delta)
{
    const auto         found   = modifiers.find(modifierId);
    const std::int64_t updated = static_cast<std::int64_t>(found == modifiers.end() ? 0 : found->second) + delta;
    if (updated < std::numeric_limits<std::int32_t>::min() || updated > std::numeric_limits<std::int32_t>::max())
    {
        return false;
    }
    if (updated == 0)
    {
        if (found != modifiers.end())
        {
            modifiers.erase(found);
        }
    }
    else
    {
        modifiers[modifierId] = static_cast<std::int32_t>(updated);
    }
    return true;
}

// Performs the recorded requests as one unit: none when a modifier sum leaves
// 32 bits. record receives what was applied.
bool ApplyMobModifierRequests(
    MobState&                              mob,
    const std::vector<MobModifierRequest>& requests,
    MobStatusModifierRecord&               record)
{
    std::unordered_map<std::uint32_t, std::int32_t> staged = mob.mobModifiers;
    MobStatusModifierRecord                         applied;
    for (const MobModifierRequest& request : requests)
    {
        if (request.op == MobModifierOp::AddModifier)
        {
            if (!AddMobModifier(staged, request.id, request.delta))
            {
                return false;
            }
            applied.deltas.emplace_back(request.id, request.delta);
        }
        else if (request.op == MobModifierOp::AssignModifier)
        {
            if (request.delta == 0)
            {
                staged.erase(request.id);
            }
            else
            {
                staged[request.id] = request.delta;
            }
            applied.assigned.push_back(request.id);
        }
    }
    mob.mobModifiers = std::move(staged);
    for (const MobModifierRequest& request : requests)
    {
        switch (request.op)
        {
            case MobModifierOp::AddModifier:
            case MobModifierOp::AssignModifier:
                break;
            case MobModifierOp::LockEnmity:
                mob.enmity.LockEnmity(request.id);
                applied.enmityLocked = true;
                break;
            case MobModifierOp::ClearEnmityLock:
                mob.enmity.ClearEnmityLock();
                applied.enmityLocked = false;
                break;
        }
    }
    record = std::move(applied);
    return true;
}

// Brings a mob to the outcome its gain record promises for a loss: each delta
// modifier at its value in before minus the recorded delta, each assigned
// modifier erased, a taken enmity lock cleared. True when that changed anything.
bool EnforceRecordedMobLoss(
    MobState&                                              mob,
    const MobStatusModifierRecord&                         record,
    const std::unordered_map<std::uint32_t, std::int32_t>& before)
{
    bool                                            corrected = false;
    std::unordered_map<std::uint32_t, std::int64_t> deltaSums;
    for (const auto& change : record.deltas)
    {
        deltaSums[change.first] += change.second;
    }
    for (const std::uint32_t id : record.assigned)
    {
        deltaSums.erase(id);
    }
    for (const auto& [id, sum] : deltaSums)
    {
        const auto         was  = before.find(id);
        const std::int64_t want = static_cast<std::int64_t>(was == before.end() ? 0 : was->second) - sum;
        if (want < std::numeric_limits<std::int32_t>::min() || want > std::numeric_limits<std::int32_t>::max())
        {
            continue;
        }
        const auto         now  = mob.mobModifiers.find(id);
        const std::int64_t have = now == mob.mobModifiers.end() ? 0 : now->second;
        if (have == want)
        {
            continue;
        }
        corrected = true;
        if (want == 0)
        {
            mob.mobModifiers.erase(id);
        }
        else
        {
            mob.mobModifiers[id] = static_cast<std::int32_t>(want);
        }
    }
    for (const std::uint32_t id : record.assigned)
    {
        if (mob.mobModifiers.erase(id) != 0U)
        {
            corrected = true;
        }
    }
    if (record.enmityLocked && mob.enmity.EnmityLockTarget().has_value())
    {
        corrected = true;
        mob.enmity.ClearEnmityLock();
    }
    return corrected;
}

} // namespace

void MapRuntime::FireMobStatusModifierHook(
    MobState&           mob,
    const StatusEffect& effect,
    const std::uint32_t fullStatusId,
    const int           sign)
{
    if (luaRuntime_ == nullptr || sign == 0 || !RunsMobModifierHooks(fullStatusId))
    {
        return;
    }
    const bool             gain     = sign > 0;
    const std::string_view hookName = gain ? "onGain" : "onLose";
    if (!gain)
    {
        const auto held = mob.statusModifierRecords.find(fullStatusId);
        if (held != mob.statusModifierRecords.end() && held->second.gainFailed)
        {
            // The gain gave nothing, so there is nothing to take back.
            mob.statusModifierRecords.erase(held);
            return;
        }
    }
    // The loss is judged against the modifiers as they stood before its hook.
    std::unordered_map<std::uint32_t, std::int32_t> before;
    if (!gain && mob.statusModifierRecords.contains(fullStatusId))
    {
        before = mob.mobModifiers;
    }
    const MobModifierOutcome outcome = luaRuntime_->RunMobModifierHook(fullStatusId, mob, effect, gain);
    MobStatusModifierRecord  applied;
    bool                     ran = false;
    if (outcome.status == MobModifierStatus::Failed)
    {
        NoteMobModifierFailure(fullStatusId, mob.actorId, hookName, outcome.scriptGeneration, outcome.message);
    }
    else if (outcome.status == MobModifierStatus::Ran)
    {
        ran = ApplyMobModifierRequests(mob, outcome.requests, applied);
        if (!ran)
        {
            NoteMobModifierFailure(fullStatusId, mob.actorId, hookName, outcome.scriptGeneration, "modifier out of range");
        }
        else if (gain)
        {
            mobModifierFailures_.erase(fullStatusId);
        }
    }
    if (gain)
    {
        if (ran)
        {
            mob.statusModifierRecords[fullStatusId] = std::move(applied);
        }
        else
        {
            // A failed or absent gain gave nothing, so its loss must not run.
            MobStatusModifierRecord marker;
            marker.gainFailed                       = true;
            mob.statusModifierRecords[fullStatusId] = std::move(marker);
        }
        return;
    }
    const auto recorded = mob.statusModifierRecords.find(fullStatusId);
    if (recorded == mob.statusModifierRecords.end())
    {
        return;
    }
    const bool corrected = EnforceRecordedMobLoss(mob, recorded->second, before);
    if (ran)
    {
        if (corrected)
        {
            NoteMobModifierFailure(
                fullStatusId, mob.actorId, hookName, outcome.scriptGeneration, "loss did not match the recorded gain");
        }
        else
        {
            mobModifierFailures_.erase(fullStatusId);
        }
    }
    mob.statusModifierRecords.erase(recorded);
}

void MapRuntime::FinalizeMobStatusRecord(MobState& mob, const std::uint32_t fullStatusId)
{
    const auto recorded = mob.statusModifierRecords.find(fullStatusId);
    if (recorded == mob.statusModifierRecords.end())
    {
        return;
    }
    if (!recorded->second.gainFailed)
    {
        const std::unordered_map<std::uint32_t, std::int32_t> before = mob.mobModifiers;
        static_cast<void>(EnforceRecordedMobLoss(mob, recorded->second, before));
    }
    mob.statusModifierRecords.erase(recorded);
}

void MapRuntime::NoteMobModifierFailure(
    const std::uint32_t    statusId,
    const std::uint32_t    actorId,
    const std::string_view hookName,
    const std::uint64_t    scriptGeneration,
    const std::string&     message)
{
    const auto logged = mobModifierFailures_.find(statusId);
    if (logged == mobModifierFailures_.end() || logged->second != scriptGeneration)
    {
        mobModifierFailures_[statusId] = scriptGeneration;
        ShowErrorFmt("mob status modifier hook failed: hook={} statusId={} actorId={} message={}", hookName, statusId, actorId, message);
    }
}

void MapRuntime::AppendPlayerDotPulse(
    MapSession&                       session,
    const std::uint64_t               nowMillis,
    std::vector<protocol::SubPacket>& sends)
{
    if (!session.character.has_value() || session.IsKO() || session.Hp() == 0U)
    {
        return;
    }
    if (session.lastDotPulseMillis.has_value() && nowMillis >= *session.lastDotPulseMillis &&
        nowMillis - *session.lastDotPulseMillis < kDotPulseIntervalMillis)
    {
        return;
    }
    session.lastDotPulseMillis  = nowMillis;
    const std::uint32_t actorId = session.ActorId();
    const auto          dot     = static_cast<std::uint32_t>(std::clamp<std::int32_t>(
        GetActorModifier(session, actorId, kRegenDownModifierId), 0, UINT16_MAX));

    // Refresh and Regain ride the DoT clock; one state publish covers both.
    bool       poolsChanged = false;
    const auto refresh      = GetActorModifier(session, actorId, kRefreshModifierId);
    if (refresh > 0)
    {
        const std::uint16_t before = session.character->parameters.mp;
        static_cast<void>(AddMP(session.sessionId, refresh));
        poolsChanged = session.character->parameters.mp != before;
    }
    const auto regain = GetActorModifier(session, actorId, kRegainModifierId);
    if (regain != 0)
    {
        const std::uint16_t before = session.character->parameters.tp;
        MapRuntimeResult    tp     = AddTP(session.sessionId, regain);
        sends.insert(sends.end(),
                     std::make_move_iterator(tp.clientSends.begin()),
                     std::make_move_iterator(tp.clientSends.end()));
        poolsChanged = poolsChanged || session.character->parameters.tp != before;
    }
    const auto publishPools = [&]
    {
        if (poolsChanged)
        {
            static_cast<void>(AppendActorStateAtQuicklyForAll(sends, actorId));
        }
    };
    if (dot == 0U)
    {
        publishPools();
        return;
    }
    // The row is built before the damage call so a build failure writes no HP;
    // its amount is the post-reaction damage below.
    protocol::map::CommandResult row;
    row.targetId          = actorId;
    row.worldMasterTextId = 10105U;
    row.effectId          = 0x30000022U;
    auto visual           = protocol::map::BuildCommandResultX01Packet(actorId, 0x7C000062U, 0U, row);
    if (!visual.has_value())
    {
        publishPools();
        return;
    }
    MapPlayerDamageResult damage = DamagePlayer(
        session.sessionId, 0U, dot, nowMillis, DamageActionType::PoisonPulse, false, 1U, false, false, false, false);
    sends.insert(sends.end(),
                 std::make_move_iterator(damage.clientSends.begin()),
                 std::make_move_iterator(damage.clientSends.end()));
    if (!damage.Succeeded())
    {
        publishPools();
        return;
    }
    row.amount = static_cast<std::uint16_t>(std::min<std::uint32_t>(damage.postReactionDamage, kMaxBattleAmount));
    visual     = protocol::map::BuildCommandResultX01Packet(actorId, 0x7C000062U, 0U, row);
    if (!visual.has_value())
    {
        publishPools();
        return;
    }
    sends.push_back(std::move(*visual));
    static_cast<void>(AppendActorStateAtQuicklyForAll(sends, actorId));
}

EventRuntimeResult MapRuntime::AddActorStatusEffect(
    std::uint32_t sessionId,
    std::uint32_t actorId,
    std::uint32_t statusEffectId,
    std::uint8_t  tier,
    std::uint64_t magnitude,
    std::uint32_t duration,
    std::uint32_t tick,
    std::uint32_t sourceActorId,
    bool          diminishControlGroup,
    std::uint32_t fanSkipSessionId)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveEventTargetSession(sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }
    if ((statusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::WellFed) &&
         (session->foodReloadPending || session->foodUseSaving)) ||
        MedicineStatusChangeHeld(*session, statusEffectId))
    {
        result.error                    = EventRuntimeError::CharacterRepositoryFailed;
        result.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return result;
    }

    if (isFistsStance(statusEffectId))
    {
        // Character rows store tick periods in seconds; the seed uses milliseconds.
        tick = 3U;
    }
    CharacterStatusEffect statusEffect;
    statusEffect.statusId  = statusEffectId;
    statusEffect.duration  = duration;
    statusEffect.magnitude = magnitude;
    statusEffect.tick      = tick;
    statusEffect.tier      = tier;
    if (HasWallClockExpiry(statusEffectId) && duration != 0U)
    {
        statusEffect.extra = CurrentMillisecondsUtc() + std::uint64_t{ duration } * 1000U;
    }

    std::optional<std::uint16_t> clientStatusId = statusEffect.ClientStatusId();
    if (!clientStatusId.has_value())
    {
        result.error = EventRuntimeError::PacketBuildFailed;
        return result;
    }

    CharacterCore&             character          = *session->character;
    const auto                 previousParameters = character.parameters;
    std::optional<std::size_t> existingIndex =
        FindCharacterStatusEffectIndex(character, statusEffectId);
    const std::size_t statusIndex =
        existingIndex.value_or(character.statusEffects.size());
    if (statusIndex >= protocol::map::kSetActorStatusAllCount)
    {
        result.actorStatusUpdateError = ActorStatusUpdateError::InvalidStatusSlot;
        result.error                  = EventRuntimeError::PacketBuildFailed;
        return result;
    }

    // Only the Lua StatusEffectAdd action sets diminishControlGroup; direct callers
    // keep the requested duration. The overwrite rule reads the diminished duration,
    // and the resistance step is spent only once the status is applied.
    const std::uint32_t requestedDuration = duration;
    if (diminishControlGroup)
    {
        duration = session->statusEffects.PreviewControlDuration(statusEffectId, duration, CurrentMillisecondsUtc());
        if (duration == 0U && requestedDuration != 0U)
        {
            return result; // The control group is immune; nothing changes.
        }
        statusEffect.duration = duration;
    }

    const AddPolicy overwritePolicy = statusEffectCatalog_.FindAddPolicy(statusEffectId);
    if (existingIndex.has_value())
    {
        // The live instance carries the current magnitude, which a running
        // effect may have lowered below its stored row.
        const StatusEffect* liveExisting = session->statusEffects.Get(ToEffectId(
            statusEffectId >= kCharacterStatusEffectIdBase ? statusEffectId - kCharacterStatusEffectIdBase : statusEffectId));
        const std::uint64_t existingMagnitude =
            liveExisting != nullptr ? liveExisting->magnitude : character.statusEffects[*existingIndex].magnitude;
        const std::uint32_t existingDuration =
            liveExisting != nullptr ? liveExisting->ToCharacterRow().duration : character.statusEffects[*existingIndex].duration;
        if (!ReplacementAllowed(overwritePolicy, existingMagnitude, existingDuration, magnitude, duration))
        {
            return result; // The existing instance stands; nothing changes.
        }
    }

    if (session->tonicMedicineRaisePending)
    {
        auto proposed = character.statusEffects;
        if (existingIndex)
        {
            proposed[*existingIndex] = statusEffect;
        }
        else
        {
            proposed.push_back(statusEffect);
        }
        if (!TonicStatusCapacityAllows(*session, proposed))
        {
            result.error = EventRuntimeError::PacketBuildFailed;
            return result;
        }
    }
    if (session->tonicMedicineRaisePending &&
        statusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::WellFed) &&
        (statusEffect.extra != 0U || TonicMedicineWellFedExpiryHeld(*session)))
    {
        CharacterCore projected = character;
        if (existingIndex)
        {
            projected.statusEffects[*existingIndex] = statusEffect;
        }
        else
        {
            projected.statusEffects.push_back(statusEffect);
        }
        if (!RecalculateCharacterStats(projected))
        {
            result.error = EventRuntimeError::PacketBuildFailed;
            return result;
        }
        if (TonicRecipientProjectionHeld(*session, projected.parameters))
        {
            result.error                    = EventRuntimeError::CharacterRepositoryFailed;
            result.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
            return result;
        }
    }
    const std::uint64_t appliedAt = CurrentMillisecondsUtc();
    EventRuntimeResult  packetResult;
    if (const auto presentedId = statusEffect.PresentedStatusId(); presentedId.has_value())
    {
        const std::size_t presentedSlot =
            CountPresentedStatusEffects(character.statusEffects, statusIndex);
        packetResult = SetActorStatus(
            sessionId,
            actorId,
            static_cast<std::uint16_t>(presentedSlot),
            *presentedId,
            StatusShownTime(StatusEffect::FromCharacterRow(statusEffect, appliedAt)));
    }
    if (!packetResult.Succeeded())
    {
        return packetResult;
    }
    if (diminishControlGroup)
    {
        session->statusEffects.RecordControlStep(statusEffectId, requestedDuration, CurrentMillisecondsUtc());
    }

    if (existingIndex.has_value())
    {
        if (const StatusEffect* oldEffect = session->statusEffects.Get(ToEffectId(
                statusEffectId >= kCharacterStatusEffectIdBase ? statusEffectId - kCharacterStatusEffectIdBase : statusEffectId));
            oldEffect != nullptr)
        {
            const StatusEffect replaced = *oldEffect;
            FireStatusModifierHook(*session, replaced, "onLose", packetResult.clientSends);
        }
        character.statusEffects[*existingIndex] = statusEffect;
    }
    else
    {
        character.statusEffects.push_back(statusEffect);
    }

    StatusEffect liveEffect  = StatusEffect::FromCharacterRow(statusEffect, appliedAt);
    liveEffect.sourceActorId = sourceActorId;
    if (const MapSession* source = sessions_.FindSessionByCharacterId(sourceActorId); source != nullptr)
    {
        liveEffect.sourceGeneration = source->registrationGeneration;
    }
    // The overwrite rule already accepted this instance with its diminished duration.
    session->statusEffects.Add(liveEffect, AddPolicy::Replace);
    FireStatusModifierHook(*session, liveEffect, "onGain", packetResult.clientSends);

    std::size_t sheetStart = 0U;
    std::size_t sheetEnd   = 0U;
    if (statusChangesPlayerStats(statusEffectId))
    {
        if (!RecalculatePlayerStats(*session))
        {
            packetResult.error = EventRuntimeError::PacketBuildFailed;
            return packetResult;
        }
        auto&      parameters = character.parameters;
        const auto gainedHp   = statusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::HpBoost) &&
                                        !existingIndex && previousParameters.hp > 0U && !session->IsKO() &&
                                        parameters.hpMax > previousParameters.hpMax
                                    ? parameters.hpMax - previousParameters.hpMax
                                    : 0;
        parameters.hp         = static_cast<std::uint16_t>(std::min<unsigned>(previousParameters.hp + gainedHp, parameters.hpMax));
        parameters.mp         = std::min(previousParameters.mp, parameters.mpMax);
        sheetStart            = packetResult.clientSends.size();
        if (!AppendPlayerStatProperties(packetResult.clientSends, *session))
        {
            packetResult.error = EventRuntimeError::PacketBuildFailed;
            return packetResult;
        }
        sheetEnd = packetResult.clientSends.size();
    }

    if (statusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::Stun))
    {
        session->activeBattleCommand.ClearPendingPlayerCommand();
        if (session->activeBattleCommand.CurrentRequest().commandType != BattleCommandType::Item)
        {
            CancelPlayerBattleCommand(*session, packetResult.clientSends, CurrentMillisecondsUtc());
        }
    }
    if (ChangesPlayerSpeed(statusEffectId) &&
        !appendStatusPlayerSpeed(packetResult.clientSends, *session))
    {
        packetResult.error = EventRuntimeError::PacketBuildFailed;
        return packetResult;
    }
    FanStatusToParty(actorId, packetResult.clientSends, fanSkipSessionId);
    // The holder's sheet is addressed after the fan, so the party copies stay unstamped.
    for (std::size_t index = sheetStart + 1U; index < sheetEnd; ++index) // The first packet is the public HP/MP state.
    {
        packetResult.clientSends[index].header.targetId = session->sessionId;
    }
    if (statusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::Combo))
    {
        // Native resolution records the command before adding Combo, so its registry row owns the links.
        const auto spec = battleCommandRegistry_.Lookup(static_cast<std::uint16_t>(session->lastBattleCommandId));
        if (spec)
        {
            AppendComboProperties(actorId, spec->comboId1, spec->comboId2, packetResult.clientSends, ComboCostBonusRate(battleCommandRegistry_, spec->comboId1, spec->comboId2));
        }
    }
    return packetResult;
}

void MapRuntime::RemoveClassChangeStatuses(MapSession& session, std::vector<protocol::SubPacket>& sends)
{
    if (!session.character.has_value())
    {
        return;
    }

    const std::uint32_t        actorId = session.ActorId();
    std::vector<std::uint32_t> lostOnClassChange;
    for (const CharacterStatusEffect& row : session.character->statusEffects)
    {
        if ((statusEffectCatalog_.FindFlags(row.statusId) & catalog_flag::kLoseOnClassChange) != 0U)
        {
            lostOnClassChange.push_back(row.statusId);
        }
    }
    for (const std::uint32_t id : lostOnClassChange)
    {
        EventRuntimeResult removed = RemoveActorStatusEffect(session.sessionId, actorId, id);
        if (removed.Succeeded())
        {
            std::move(removed.clientSends.begin(), removed.clientSends.end(), std::back_inserter(sends));
        }
    }
    Inventory().RefreshGatheringTrackingSpeed(session, sends);
}

void MapRuntime::RemoveAggroStatuses(const MobState& mob, const std::uint32_t holderActorId)
{
    MapSession* session = sessions_.FindSessionByCharacterId(holderActorId);
    if (session == nullptr || !session->character.has_value() || session->zoneId != mob.zoneId)
    {
        return;
    }
    std::vector<std::uint32_t> lostOnAggro;
    for (const CharacterStatusEffect& row : session->character->statusEffects)
    {
        if ((statusEffectCatalog_.FindFlags(row.statusId) & catalog_flag::kLoseOnAggro) != 0U)
        {
            lostOnAggro.push_back(row.statusId);
        }
    }
    if (lostOnAggro.empty())
    {
        return;
    }
    std::vector<protocol::SubPacket> sends;
    for (const std::uint32_t id : lostOnAggro)
    {
        EventRuntimeResult removed = RemoveActorStatusEffect(session->sessionId, session->ActorId(), id);
        if (removed.Succeeded())
        {
            std::move(removed.clientSends.begin(), removed.clientSends.end(), std::back_inserter(sends));
        }
    }
    Inventory().RefreshGatheringTrackingSpeed(*session, sends);
    // The holder may stand beyond the mob's broadcast radius: it gets its own
    // copy, and peers get the rest around the holder.
    std::vector<protocol::SubPacket> own;
    std::vector<protocol::SubPacket> peers;
    for (protocol::SubPacket& packet : sends)
    {
        if (packet.header.targetId == 0U)
        {
            peers.push_back(packet);
            packet.header.targetId = session->sessionId;
        }
        if (packet.header.targetId == session->sessionId)
        {
            own.push_back(std::move(packet));
        }
        else
        {
            AppendPendingSessionSends(packet.header.targetId, { std::move(packet) });
        }
    }
    AppendPendingSessionSends(session->sessionId, std::move(own));
    BroadcastToZone(session->character->EffectiveZoneId(), std::move(peers), session->sessionId, session->character->position, SessionBroadcastScope(*session));
}

void MapRuntime::ReconcilePartyBonus(MapSession& session, const bool wholeParty, const std::uint32_t excludedSessionId)
{
    // Local sessions of the roster World last confirmed for this session. A
    // local content roster does not replace it, and a reset session is solo.
    const auto localRoster = [this, excludedSessionId](const MapSession& owner)
    {
        std::vector<MapSession*> members;
        const auto               snapshot = worldPartySnapshots_.find(owner.sessionId);
        const bool               confirmed =
            snapshot != worldPartySnapshots_.end() && snapshot->second.mapGeneration == owner.registrationGeneration &&
            snapshot->second.worldGeneration == owner.worldRegistrationGeneration && owner.currentParty.has_value() &&
            (owner.currentParty->isLocalContentBoundary || owner.currentParty->groupId == snapshot->second.party.groupId);
        for (const std::uint32_t id : sessions_.SessionIds())
        {
            MapSession* member = sessions_.GetSession(id);
            if (member == nullptr || !member->character.has_value() || member->sessionId == excludedSessionId)
            {
                continue;
            }
            if (member->sessionId != owner.sessionId)
            {
                if (!confirmed)
                {
                    continue;
                }
                const auto& roster = snapshot->second.party.memberActorIds;
                if (std::find(roster.begin(), roster.end(), member->sessionId) == roster.end() &&
                    std::find(roster.begin(), roster.end(), member->ActorId()) == roster.end())
                {
                    continue;
                }
            }
            members.push_back(member);
        }
        return members;
    };

    if (wholeParty)
    {
        for (MapSession* member : localRoster(session))
        {
            ReconcilePartyBonus(*member, false, excludedSessionId);
        }
        return;
    }
    // A zoning or locked client is reconciled when it finishes zoning in.
    if (session.sessionId == excludedSessionId || !session.character.has_value() || session.isClientless ||
        session.updatesLocked || !session.zoneInComplete)
    {
        return;
    }

    std::vector<std::uint16_t> levels;
    for (const MapSession* member : localRoster(session))
    {
        levels.push_back(member->character->parameters.mainSkillLevel);
    }
    constexpr auto comradery = static_cast<std::uint32_t>(bahamut::StatusEffect::Comradery);
    constexpr auto numbers   = static_cast<std::uint32_t>(bahamut::StatusEffect::StrengthInNumbers);
    std::uint32_t  wanted    = 0U;
    switch (WantedPartyBonus(session.character->parameters.mainSkillLevel, levels))
    {
        case PartyBonus::Comradery:
            wanted = comradery;
            break;
        case PartyBonus::StrengthInNumbers:
            wanted = numbers;
            break;
        case PartyBonus::None:
            break;
    }

    const std::uint32_t              actorId = session.ActorId();
    std::vector<protocol::SubPacket> sends;
    partyBonusRetry_.erase(session.sessionId);
    for (const std::uint32_t id : { comradery, numbers })
    {
        if (id == wanted || !FindCharacterStatusEffectIndex(*session.character, id).has_value())
        {
            continue;
        }
        EventRuntimeResult removed = RemoveActorStatusEffect(session.sessionId, actorId, id);
        if (removed.Succeeded())
        {
            std::move(removed.clientSends.begin(), removed.clientSends.end(), std::back_inserter(sends));
        }
    }
    if (wanted != 0U && !FindCharacterStatusEffectIndex(*session.character, wanted).has_value())
    {
        EventRuntimeResult added = AddActorStatusEffect(session.sessionId, actorId, wanted, 1U, 0U, UINT32_MAX, 0U);
        if (added.Succeeded())
        {
            std::move(added.clientSends.begin(), added.clientSends.end(), std::back_inserter(sends));
            AppendStatusGainRow(sends, actorId, wanted);
        }
        else
        {
            // A full or reserved status slot retries on the status tick.
            partyBonusRetry_.insert(session.sessionId);
        }
    }
    for (protocol::SubPacket& send : sends)
    {
        send.header.targetId = session.sessionId;
    }
    AppendPendingSessionSends(session.sessionId, std::move(sends));
}

EventRuntimeResult MapRuntime::EraseStatusEffectAndResyncTail(
    std::uint32_t  sessionId,
    std::uint32_t  actorId,
    CharacterCore& character,
    std::size_t    packedIndex)
{
    EventRuntimeResult result;
    const bool         removedPresented =
        character.statusEffects[packedIndex].PresentedStatusId().has_value();
    const std::size_t vacatedSlot =
        CountPresentedStatusEffects(character.statusEffects, character.statusEffects.size()) -
        (removedPresented ? 1U : 0U);
    std::size_t presentedSlot =
        CountPresentedStatusEffects(character.statusEffects, packedIndex);
    const bool removedFood        = character.statusEffects[packedIndex].statusId ==
                                    static_cast<std::uint32_t>(bahamut::StatusEffect::WellFed);
    const bool removedSpeed       = ChangesPlayerSpeed(character.statusEffects[packedIndex].statusId);
    const bool removedStat        = statusChangesPlayerStats(character.statusEffects[packedIndex].statusId);
    const auto previousParameters = character.parameters;
    if (const auto* owner = sessions_.FindSessionByCharacterId(actorId);
        removedFood && owner && TonicMedicineWellFedExpiryHeld(*owner))
    {
        CharacterCore projected = character;
        projected.statusEffects.erase(projected.statusEffects.begin() + packedIndex);
        if (!RecalculateCharacterStats(projected))
        {
            result.error = EventRuntimeError::PacketBuildFailed;
            return result;
        }
        if (TonicRecipientProjectionHeld(*owner, projected.parameters))
        {
            result.error                    = EventRuntimeError::CharacterRepositoryFailed;
            result.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
            return result;
        }
    }
    character.statusEffects.erase(character.statusEffects.begin() + packedIndex);
    if (removedSpeed)
    {
        const MapSession* owner = sessions_.GetSession(sessionId);
        if (owner == nullptr)
        {
            owner = sessions_.FindSessionByCharacterId(actorId);
        }
        if (owner == nullptr || !appendStatusPlayerSpeed(result.clientSends, *owner))
        {
            result.error = EventRuntimeError::PacketBuildFailed;
            return result;
        }
    }

    if (removedFood || removedStat)
    {
        auto* owner = sessions_.FindSessionByCharacterId(actorId);
        if (!owner || !RecalculatePlayerStats(*owner))
        {
            result.error = EventRuntimeError::PacketBuildFailed;
            return result;
        }
        if (removedStat)
        {
            character.parameters.hp = std::min(previousParameters.hp, character.parameters.hpMax);
            character.parameters.mp = std::min(previousParameters.mp, character.parameters.mpMax);
        }
        if (!AppendPlayerStatProperties(result.clientSends, *owner))
        {
            result.error = EventRuntimeError::PacketBuildFailed;
            return result;
        }
    }

    if (!removedPresented)
    {
        return result;
    }

    // The rows belong to the sessionId session; actorId only addresses the packets.
    const MapSession* holder = sessions_.GetSession(sessionId);
    if (holder == nullptr)
    {
        holder = sessions_.FindSessionByCharacterId(actorId);
    }
    const StatusEffectContainer* held = holder != nullptr ? &holder->statusEffects : nullptr;
    const std::uint64_t          now  = CurrentMillisecondsUtc();
    for (std::size_t index = packedIndex; index < character.statusEffects.size(); ++index)
    {
        const CharacterStatusEffect&       shifted         = character.statusEffects[index];
        const std::optional<std::uint16_t> shiftedClientId = shifted.PresentedStatusId();
        if (!shiftedClientId.has_value())
        {
            continue;
        }

        EventRuntimeResult shiftResult = SetActorStatus(
            sessionId,
            actorId,
            static_cast<std::uint16_t>(presentedSlot++),
            *shiftedClientId,
            StatusShownTime(held, shifted, now));
        if (!shiftResult.Succeeded())
        {
            return shiftResult;
        }

        result.clientSends.insert(
            result.clientSends.end(),
            std::make_move_iterator(shiftResult.clientSends.begin()),
            std::make_move_iterator(shiftResult.clientSends.end()));
    }

    EventRuntimeResult clearResult = ClearActorStatus(
        sessionId,
        actorId,
        static_cast<std::uint16_t>(vacatedSlot));
    if (!clearResult.Succeeded())
    {
        return clearResult;
    }

    result.clientSends.insert(
        result.clientSends.end(),
        std::make_move_iterator(clearResult.clientSends.begin()),
        std::make_move_iterator(clearResult.clientSends.end()));

    return result;
}

EventRuntimeResult MapRuntime::RemoveActorStatusEffect(
    std::uint32_t sessionId,
    std::uint32_t actorId,
    std::uint32_t statusEffectId,
    std::uint64_t expectedInstanceGeneration,
    bool          dropIfStale,
    std::uint64_t expectedSessionGeneration,
    std::uint32_t fanSkipSessionId)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveEventTargetSession(sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }
    // Lua status handles carry runtime ids; character rows carry storage ids.
    if (statusEffectId < kCharacterStatusEffectIdBase)
    {
        statusEffectId += kCharacterStatusEffectIdBase;
    }
    if ((statusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::WellFed) &&
         (session->foodReloadPending || session->foodUseSaving)) ||
        MedicineStatusChangeHeld(*session, statusEffectId))
    {
        result.error                    = EventRuntimeError::CharacterRepositoryFailed;
        result.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return result;
    }

    CharacterCore&             character = *session->character;
    std::optional<std::size_t> existingIndex =
        FindCharacterStatusEffectIndex(character, statusEffectId);
    if (!existingIndex.has_value())
    {
        return result;
    }
    const std::uint64_t liveSessionGeneration = session->registrationGeneration != 0
                                                    ? session->registrationGeneration
                                                    : session->sessionId;
    if (expectedSessionGeneration != 0 &&
        liveSessionGeneration != expectedSessionGeneration)
    {
        if (dropIfStale)
        {
            return result;
        }
        result.error = EventRuntimeError::InvalidArgument;
        return result;
    }
    if (expectedInstanceGeneration != 0)
    {
        const std::uint32_t characterStatusEffectId =
            statusEffectId >= kCharacterStatusEffectIdBase
                ? statusEffectId
                : kCharacterStatusEffectIdBase + statusEffectId;
        const std::uint32_t rawEffectId =
            characterStatusEffectId - kCharacterStatusEffectIdBase;
        const StatusEffect* liveEffect = session->statusEffects.Get(ToEffectId(rawEffectId));
        if (liveEffect == nullptr ||
            liveEffect->instanceGeneration != expectedInstanceGeneration)
        {
            if (dropIfStale)
            {
                return result;
            }
            result.error = EventRuntimeError::InvalidArgument;
            return result;
        }
    }

    if (const StatusEffect* liveEffect = session->statusEffects.Get(ToEffectId(
            statusEffectId >= kCharacterStatusEffectIdBase ? statusEffectId - kCharacterStatusEffectIdBase : statusEffectId));
        liveEffect != nullptr)
    {
        const StatusEffect removed = *liveEffect;
        FireStatusModifierHook(*session, removed, "onLose", result.clientSends);
    }
    const CharacterStatusEffect oldRow = character.statusEffects[*existingIndex];
    EventRuntimeResult          resyncResult =
        EraseStatusEffectAndResyncTail(sessionId, actorId, character, *existingIndex);
    if (!resyncResult.Succeeded())
    {
        return resyncResult;
    }
    AppendStatusWearOffRow(result.clientSends, statusEffectCatalog_, actorId, oldRow.statusId);
    result.clientSends.insert(result.clientSends.end(),
                              std::make_move_iterator(resyncResult.clientSends.begin()),
                              std::make_move_iterator(resyncResult.clientSends.end()));

    if (statusEffectId >= kCharacterStatusEffectIdBase)
    {
        session->statusEffects.Remove(
            ToEffectId(statusEffectId - kCharacterStatusEffectIdBase));
    }

    FanStatusToParty(actorId, result.clientSends, fanSkipSessionId);
    if (statusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::Combo))
    {
        AppendComboProperties(actorId, 0U, 0U, result.clientSends);
    }
    // Berserk stacks leave with the status, so the sheet drops them.
    if (statusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::Berserk2) && oldRow.extra != 0U)
    {
        const std::size_t sheetStart = result.clientSends.size();
        static_cast<void>(AppendPlayerStatProperties(result.clientSends, *session));
        for (std::size_t index = sheetStart + 1U; index < result.clientSends.size(); ++index) // The first packet is the public HP/MP state.
        {
            result.clientSends[index].header.targetId = session->sessionId;
        }
    }
    return result;
}

bool MapRuntime::ClearsOnDeath(const std::uint32_t statusId) const
{
    return (statusEffectCatalog_.FindFlags(statusId) & status_effect_flag::kLostOnDeath) != 0U;
}

// A Raise or Return must not outrun a KO sweep that a hold refused: once the
// player is alive the KO tick no longer retries, so the revive waits for the hold.
// Well Fed and Medicated never block a revive: one held by a pending save
// outlasts that KO instead.
bool MapRuntime::HasHeldDeathLostStatusEffect(const MapSession& session) const
{
    return std::any_of(session.character->statusEffects.begin(),
                       session.character->statusEffects.end(),
                       [&](const CharacterStatusEffect& row)
                       {
                           return row.statusId != static_cast<std::uint32_t>(bahamut::StatusEffect::WellFed) &&
                                  row.statusId != static_cast<std::uint32_t>(bahamut::StatusEffect::Medicated) &&
                                  ClearsOnDeath(row.statusId) && MedicineStatusChangeHeld(session, row.statusId);
                       });
}

// The catalog flags use the script-side bit layout, whose death bit is bit 0
// like the native kLostOnDeath. Hidden rows such as Gathering Search clear like
// presented ones. A status held by a pending transaction refuses removal here,
// so the KO tick retries once the hold is released.
void MapRuntime::ClearDeathLostStatusEffects(MapSession& session, std::vector<protocol::SubPacket>& sends)
{
    if (!session.character.has_value())
    {
        return;
    }
    const std::uint32_t        sessionId = session.sessionId;
    const std::uint32_t        actorId   = session.character->id;
    std::vector<std::uint32_t> lostOnDeath;
    for (const CharacterStatusEffect& row : session.character->statusEffects)
    {
        if (!ClearsOnDeath(row.statusId))
        {
            continue;
        }
        lostOnDeath.push_back(row.statusId);
    }
    for (const std::uint32_t statusId : lostOnDeath)
    {
        EventRuntimeResult removed = RemoveActorStatusEffect(sessionId, actorId, statusId);
        if (!removed.Succeeded())
        {
            continue;
        }
        sends.insert(sends.end(),
                     std::make_move_iterator(removed.clientSends.begin()),
                     std::make_move_iterator(removed.clientSends.end()));
    }
}

EventRuntimeResult MapRuntime::ReplaceActorStatusEffect(
    std::uint32_t sessionId,
    std::uint32_t actorId,
    std::uint32_t statusEffectId,
    std::uint32_t replacementStatusEffectId,
    std::uint8_t  tier,
    std::uint64_t magnitude,
    std::uint32_t duration,
    std::uint64_t expectedInstanceGeneration,
    bool          dropIfStale,
    std::uint64_t expectedSessionGeneration)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveEventTargetSession(sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }
    if (((statusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::WellFed) || replacementStatusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::WellFed)) &&
         (session->foodReloadPending || session->foodUseSaving)) ||
        MedicineStatusChangeHeld(*session, statusEffectId) ||
        MedicineStatusChangeHeld(*session, replacementStatusEffectId))
    {
        result.error                    = EventRuntimeError::CharacterRepositoryFailed;
        result.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return result;
    }

    CharacterCore&             character = *session->character;
    std::optional<std::size_t> existingIndex =
        FindCharacterStatusEffectIndex(character, statusEffectId);
    if (!existingIndex.has_value())
    {
        if (dropIfStale)
        {
            return result;
        }
        return result;
    }
    const std::uint64_t liveSessionGeneration = session->registrationGeneration != 0
                                                    ? session->registrationGeneration
                                                    : session->sessionId;
    if (expectedSessionGeneration != 0 &&
        liveSessionGeneration != expectedSessionGeneration)
    {
        if (dropIfStale)
        {
            return result;
        }
        result.error = EventRuntimeError::InvalidArgument;
        return result;
    }
    if (expectedInstanceGeneration != 0)
    {
        const std::uint32_t characterStatusEffectId =
            statusEffectId >= kCharacterStatusEffectIdBase
                ? statusEffectId
                : kCharacterStatusEffectIdBase + statusEffectId;
        const StatusEffect* liveEffect = session->statusEffects.Get(ToEffectId(
            characterStatusEffectId - kCharacterStatusEffectIdBase));
        if (liveEffect == nullptr || liveEffect->instanceGeneration != expectedInstanceGeneration)
        {
            if (dropIfStale)
            {
                return result;
            }
            result.error = EventRuntimeError::InvalidArgument;
            return result;
        }
    }

    CharacterStatusEffect statusEffect;
    statusEffect.statusId  = replacementStatusEffectId;
    statusEffect.duration  = duration;
    statusEffect.magnitude = magnitude;
    statusEffect.tier      = tier;

    std::optional<std::uint16_t> clientStatusId = statusEffect.ClientStatusId();
    if (!clientStatusId.has_value())
    {
        result.error = EventRuntimeError::PacketBuildFailed;
        return result;
    }

    if (session->tonicMedicineRaisePending)
    {
        auto proposed            = character.statusEffects;
        proposed[*existingIndex] = statusEffect;
        if (!TonicStatusCapacityAllows(*session, proposed))
        {
            result.error = EventRuntimeError::PacketBuildFailed;
            return result;
        }
    }
    if (session->tonicMedicineRaisePending &&
        (statusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::WellFed) ||
         replacementStatusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::WellFed)) &&
        (statusEffect.extra != 0U || TonicMedicineWellFedExpiryHeld(*session)))
    {
        CharacterCore projected                 = character;
        projected.statusEffects[*existingIndex] = statusEffect;
        if (!RecalculateCharacterStats(projected))
        {
            result.error = EventRuntimeError::PacketBuildFailed;
            return result;
        }
        if (TonicRecipientProjectionHeld(*session, projected.parameters))
        {
            result.error                    = EventRuntimeError::CharacterRepositoryFailed;
            result.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
            return result;
        }
    }
    const CharacterStatusEffect oldRow         = character.statusEffects[*existingIndex];
    const bool                  oldPresented   = oldRow.PresentedStatusId().has_value();
    const auto                  newPresentedId = statusEffect.PresentedStatusId();
    const std::size_t           presentedSlot =
        CountPresentedStatusEffects(character.statusEffects, *existingIndex);
    const std::uint64_t appliedAt = CurrentMillisecondsUtc();
    const std::uint32_t newShown  = StatusShownTime(StatusEffect::FromCharacterRow(statusEffect, appliedAt));
    EventRuntimeResult  packetResult;
    if (oldPresented && newPresentedId.has_value())
    {
        packetResult = ReplaceActorStatus(
            sessionId,
            actorId,
            static_cast<std::uint16_t>(presentedSlot),
            *newPresentedId,
            newShown);
    }
    else if (oldPresented != newPresentedId.has_value())
    {
        std::vector<CharacterStatusEffect> projected = character.statusEffects;
        projected[*existingIndex]                    = statusEffect;
        std::size_t slot                             = presentedSlot;
        for (std::size_t index = *existingIndex; index < projected.size(); ++index)
        {
            const CharacterStatusEffect& row = projected[index];
            if (const auto presentedId = row.PresentedStatusId(); presentedId.has_value())
            {
                const std::uint32_t shown =
                    index == *existingIndex ? newShown : StatusShownTime(&session->statusEffects, row, appliedAt);
                EventRuntimeResult shiftResult = SetActorStatus(
                    sessionId, actorId, static_cast<std::uint16_t>(slot++), *presentedId, shown);
                if (!shiftResult.Succeeded())
                {
                    return shiftResult;
                }
                packetResult.clientSends.insert(packetResult.clientSends.end(),
                                                std::make_move_iterator(shiftResult.clientSends.begin()),
                                                std::make_move_iterator(shiftResult.clientSends.end()));
            }
        }
        if (oldPresented)
        {
            EventRuntimeResult clearResult = ClearActorStatus(
                sessionId, actorId, static_cast<std::uint16_t>(slot));
            if (!clearResult.Succeeded())
            {
                return clearResult;
            }
            packetResult.clientSends.insert(packetResult.clientSends.end(),
                                            std::make_move_iterator(clearResult.clientSends.begin()),
                                            std::make_move_iterator(clearResult.clientSends.end()));
        }
    }
    if (!packetResult.Succeeded())
    {
        return packetResult;
    }

    character.statusEffects[*existingIndex] = statusEffect;

    if (const StatusEffect* oldEffect = session->statusEffects.Get(ToEffectId(
            statusEffectId >= kCharacterStatusEffectIdBase ? statusEffectId - kCharacterStatusEffectIdBase : statusEffectId));
        oldEffect != nullptr && RunsReplaceHooks(oldEffect->id))
    {
        // Only statuses whose modifiers were always applied on this path take the hook.
        const StatusEffect replaced = *oldEffect;
        FireStatusModifierHook(*session, replaced, "onLose", packetResult.clientSends);
    }
    if (statusEffectId >= kCharacterStatusEffectIdBase)
    {
        session->statusEffects.Remove(
            ToEffectId(statusEffectId - kCharacterStatusEffectIdBase));
    }
    const StatusEffect liveEffect = StatusEffect::FromCharacterRow(statusEffect, appliedAt);
    if (const StatusEffect* heldReplacement = session->statusEffects.Get(liveEffect.id);
        heldReplacement != nullptr && RunsReplaceHooks(heldReplacement->id))
    {
        // The new status overwrites an instance already held; its modifiers end first.
        const StatusEffect overwritten = *heldReplacement;
        FireStatusModifierHook(*session, overwritten, "onLose", packetResult.clientSends);
    }
    session->statusEffects.Add(liveEffect);
    if (RunsReplaceHooks(liveEffect.id))
    {
        FireStatusModifierHook(*session, liveEffect, "onGain", packetResult.clientSends);
    }

    if ((ChangesPlayerSpeed(statusEffectId) || ChangesPlayerSpeed(replacementStatusEffectId)) &&
        !appendStatusPlayerSpeed(packetResult.clientSends, *session))
    {
        packetResult.error = EventRuntimeError::PacketBuildFailed;
        return packetResult;
    }
    FanStatusToParty(actorId, packetResult.clientSends);
    return packetResult;
}

EventRuntimeResult MapRuntime::UpdateActorStatusEffect(
    std::uint32_t           sessionId,
    std::uint32_t           actorId,
    std::uint32_t           statusEffectId,
    MapLuaStatusUpdateField field,
    std::uint64_t           value,
    std::uint64_t           expectedInstanceGeneration,
    bool                    dropIfStale,
    std::uint64_t           expectedSessionGeneration)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveEventTargetSession(sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }
    if ((statusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::WellFed) &&
         (session->foodReloadPending || session->foodUseSaving)) ||
        MedicineStatusChangeHeld(*session, statusEffectId))
    {
        result.error                    = EventRuntimeError::CharacterRepositoryFailed;
        result.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return result;
    }

    const std::uint32_t characterStatusEffectId =
        statusEffectId >= kCharacterStatusEffectIdBase
            ? statusEffectId
            : kCharacterStatusEffectIdBase + statusEffectId;
    const std::uint32_t rawEffectId =
        characterStatusEffectId - kCharacterStatusEffectIdBase;
    const std::uint64_t liveSessionGeneration = session->registrationGeneration != 0
                                                    ? session->registrationGeneration
                                                    : session->sessionId;
    if (expectedSessionGeneration != 0 &&
        liveSessionGeneration != expectedSessionGeneration)
    {
        if (dropIfStale)
        {
            return result;
        }
        result.error = EventRuntimeError::InvalidArgument;
        return result;
    }
    const StatusEffect* liveEffect = session->statusEffects.Get(ToEffectId(rawEffectId));
    if (liveEffect == nullptr)
    {
        if (dropIfStale)
        {
            return result;
        }
        result.error = EventRuntimeError::InvalidArgument;
        return result;
    }
    if (expectedInstanceGeneration != 0 &&
        liveEffect->instanceGeneration != expectedInstanceGeneration)
    {
        if (dropIfStale)
        {
            return result;
        }
        result.error = EventRuntimeError::InvalidArgument;
        return result;
    }
    CharacterCore&                   character = *session->character;
    const std::optional<std::size_t> existingIndex =
        FindCharacterStatusEffectIndex(character, characterStatusEffectId);
    if (!existingIndex.has_value())
    {
        if (dropIfStale)
        {
            return result;
        }
        result.error = EventRuntimeError::InvalidArgument;
        return result;
    }

    CharacterStatusEffect updatedRow = character.statusEffects[*existingIndex];
    StatusEffect          updated    = *liveEffect;
    switch (field)
    {
        case MapLuaStatusUpdateField::Duration:
            if (value > std::numeric_limits<std::uint32_t>::max() / 1000U)
            {
                return result;
            }
            updatedRow.duration = static_cast<std::uint32_t>(value);
            updated.durationMs  = static_cast<std::uint32_t>(value) * 1000U;
            break;
        case MapLuaStatusUpdateField::Magnitude:
            updatedRow.magnitude = value;
            updated.magnitude    = value;
            break;
        case MapLuaStatusUpdateField::Tier:
            if (value > std::numeric_limits<std::uint8_t>::max())
            {
                return result;
            }
            updatedRow.tier = static_cast<std::uint8_t>(value);
            updated.tier    = static_cast<std::uint8_t>(value);
            break;
        case MapLuaStatusUpdateField::Extra:
            updatedRow.extra = value;
            updated.extra    = value;
            break;
        case MapLuaStatusUpdateField::RefreshTime:
            updated.appliedAt = CurrentMillisecondsUtc();
            break;
    }

    if (session->tonicMedicineRaisePending &&
        characterStatusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::WellFed) &&
        (updatedRow.extra != 0U || TonicMedicineWellFedExpiryHeld(*session)))
    {
        CharacterCore projected                 = character;
        projected.statusEffects[*existingIndex] = updatedRow;
        if (!RecalculateCharacterStats(projected))
        {
            result.error = EventRuntimeError::PacketBuildFailed;
            return result;
        }
        if (TonicRecipientProjectionHeld(*session, projected.parameters))
        {
            result.error                    = EventRuntimeError::CharacterRepositoryFailed;
            result.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
            return result;
        }
    }
    const std::optional<std::uint16_t> clientStatusId = updatedRow.ClientStatusId();
    if (!clientStatusId.has_value())
    {
        result.error = EventRuntimeError::PacketBuildFailed;
        return result;
    }
    EventRuntimeResult packetResult;
    if (const auto presentedId = updatedRow.PresentedStatusId(); presentedId.has_value())
    {
        const std::size_t presentedSlot =
            CountPresentedStatusEffects(character.statusEffects, *existingIndex);
        packetResult = SetActorStatus(
            sessionId,
            actorId,
            static_cast<std::uint16_t>(presentedSlot),
            *presentedId,
            StatusShownTime(updated));
    }
    if (!packetResult.Succeeded())
    {
        return packetResult;
    }

    character.statusEffects[*existingIndex] = updatedRow;
    if (field == MapLuaStatusUpdateField::RefreshTime)
    {
        session->statusEffects.RefreshTime(updated.id, updated.appliedAt);
    }
    else
    {
        session->statusEffects.UpdateFields(updated);
    }
    // The sheet derives Berserk attack and defense from the stack count.
    if (field == MapLuaStatusUpdateField::Extra && characterStatusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::Berserk2))
    {
        // Addressed to the holder, who may not be the acting session.
        const std::size_t sheetStart = packetResult.clientSends.size();
        static_cast<void>(AppendPlayerStatProperties(packetResult.clientSends, *session));
        for (std::size_t index = sheetStart + 1U; index < packetResult.clientSends.size(); ++index) // The first packet is the public HP/MP state.
        {
            packetResult.clientSends[index].header.targetId = session->sessionId;
        }
    }
    return packetResult;
}

void MapRuntime::TickStatusEffects(const std::uint64_t nowMillis)
{
    // A party bonus that found every status slot taken is retried once one frees.
    for (const std::uint32_t pendingId : std::vector<std::uint32_t>(partyBonusRetry_.begin(), partyBonusRetry_.end()))
    {
        MapSession* pending = sessions_.GetSession(pendingId);
        if (pending == nullptr || !pending->character.has_value())
        {
            partyBonusRetry_.erase(pendingId);
        }
        else
        {
            ReconcilePartyBonus(*pending);
        }
    }
    for (std::uint32_t sessionId : sessions_.SessionIds())
    {
        MapStatusTickResult tick = TickStatusEffectsAt(sessionId, nowMillis);
        if (!tick.clientSends.empty())
        {
            AppendPendingSessionSends(sessionId, std::move(tick.clientSends));
        }
    }
}

bool MapRuntime::RefreshAttributeMedicineProjection(
    MapSession& session, const std::uint64_t nowMillis, std::vector<protocol::SubPacket>& sends)
{
    if (!session.character)
    {
        return false;
    }
    const auto& character        = *session.character;
    const bool  elapsedInstalled = std::any_of(character.attributeMedicineBonuses.begin(),
                                               character.attributeMedicineBonuses.end(),
                                               [&](const auto& bonus)
                                               {
                                                  if (bonus.statusId == 0U)
                                                  {
                                                      return false;
                                                  }
                                                  const auto row = std::find_if(character.statusEffects.begin(), character.statusEffects.end(), [&](const auto& value)
                                                                                {
                                                                                    return value.statusId == bonus.statusId;
                                                                                });
                                                  return row == character.statusEffects.end() || !AttributeMedicineRowIsActive(*row, nowMillis);
                                               });
    if (!elapsedInstalled)
    {
        return true;
    }
    MapSession copy = session;
    if (!RecalculateCharacterStats(*copy.character, nowMillis))
    {
        return false;
    }
    if (copy.character->parameters == character.parameters &&
        copy.character->attributeMedicineBonuses == character.attributeMedicineBonuses)
    {
        return true;
    }
    if (TonicRecipientProjectionHeld(session, copy.character->parameters))
    {
        return true;
    }
    CopyPlayerParametersToBattleEntity(copy.character->parameters, copy);
    std::vector<protocol::SubPacket> pending;
    if (!AppendPlayerStatProperties(pending, copy))
    {
        return false;
    }
    session.character->parameters               = copy.character->parameters;
    session.character->battleTemp               = copy.character->battleTemp;
    session.character->foodBonuses              = std::move(copy.character->foodBonuses);
    session.character->attributeMedicineBonuses = copy.character->attributeMedicineBonuses;
    CopyPlayerParametersToBattleEntity(session.character->parameters, session);
    sends.insert(sends.end(), std::make_move_iterator(pending.begin()), std::make_move_iterator(pending.end()));
    return true;
}

void MapRuntime::CleanupAttributeMedicineExpiry(MapSession& source, const std::uint64_t nowMillis)
{
    if (!source.character || source.resourceMedicineSaving || source.resourceMedicineInventoryUnknown || (source.tonicMedicineSaving || source.friendlyProtectMedicineSaving || source.cleanseMedicineSaving) || outerGenericVars_)
    {
        return;
    }
    const auto characterId = source.ActorId();
    auto       found       = attributeMedicineExpiries_.find(characterId);
    if (found == attributeMedicineExpiries_.end())
    {
        const auto row = std::find_if(source.character->statusEffects.begin(), source.character->statusEffects.end(), [&](const auto& value)
                                      {
                                          return DecodeAttributeMedicineRow(value).has_value() && nowMillis >= value.extra;
                                      });
        if (row == source.character->statusEffects.end())
        {
            return;
        }
        AttributeMedicineExpiryRecord record;
        record.sessionId               = source.sessionId;
        record.generation              = source.registrationGeneration;
        record.worldGeneration         = source.worldRegistrationGeneration;
        record.transaction.characterId = characterId;
        record.transaction.before      = *row;
        const auto* live               = source.statusEffects.Get(ToEffectId(row->statusId - kCharacterStatusEffectIdBase));
        record.effectGeneration        = live ? live->instanceGeneration : 0U;
        found                          = attributeMedicineExpiries_.emplace(characterId, std::move(record)).first;
    }
    auto& record = found->second;
    if (record.transaction.state == AttributeMedicineExpiryState::Saving)
    {
        return;
    }
    const auto sameRow = [&](const CharacterStatusEffect& row)
    {
        const auto& expected = record.transaction.before;
        return row.statusId == expected.statusId && row.duration == expected.duration &&
               row.magnitude == expected.magnitude && row.tick == expected.tick &&
               row.tier == expected.tier && row.extra == expected.extra;
    };
    const auto matchesLive = [&](const MapSession& current)
    {
        if (!current.character || current.ActorId() != characterId || current.sessionId != record.sessionId ||
            current.registrationGeneration != record.generation || current.worldRegistrationGeneration != record.worldGeneration)
        {
            return false;
        }
        const auto  row  = std::find_if(current.character->statusEffects.begin(), current.character->statusEffects.end(), sameRow);
        const auto* live = current.statusEffects.Get(ToEffectId(record.transaction.before.statusId - kCharacterStatusEffectIdBase));
        return row != current.character->statusEffects.end() &&
               (live ? live->instanceGeneration : 0U) == record.effectGeneration;
    };
    if (record.transaction.state == AttributeMedicineExpiryState::Unknown)
    {
        static_cast<void>(ReadAttributeMedicineExpiryOutcome(record.transaction));
    }
    else if (record.transaction.state == AttributeMedicineExpiryState::Pending)
    {
        if (!matchesLive(source))
        {
            attributeMedicineExpiries_.erase(found);
            return;
        }
        static_cast<void>(SaveAttributeMedicineExpiry(record.transaction, nowMillis));
    }
    auto* current = sessions_.GetSession(record.sessionId);
    if (record.transaction.state == AttributeMedicineExpiryState::Removed)
    {
        if (current && matchesLive(*current))
        {
            std::erase_if(current->character->statusEffects, sameRow);
            static_cast<void>(current->statusEffects.Remove(ToEffectId(record.transaction.before.statusId - kCharacterStatusEffectIdBase)));
        }
        attributeMedicineExpiries_.erase(found);
    }
    else if (record.transaction.state == AttributeMedicineExpiryState::Conflict && (!current || !matchesLive(*current)))
    {
        attributeMedicineExpiries_.erase(found);
    }
}

MapStatusTickResult MapRuntime::TickStatusEffectsAt(
    const std::uint32_t sessionId,
    const std::uint64_t nowMillis)
{
    MapStatusTickResult tickResult;
    MapSession*         session = sessions_.GetSession(sessionId);
    if (session == nullptr)
    {
        tickResult.error = MapStatusTickError::MissingSession;
        return tickResult;
    }

    if (!session->character.has_value())
    {
        tickResult.error = MapStatusTickError::MissingCharacter;
        return tickResult;
    }

    const std::uint32_t   zoneId = session->zoneId;
    std::string_view      zoneName;
    const ZoneDefinition* zone = zoneRegistry_.GetZone(zoneId);
    if (zone != nullptr)
    {
        zoneName = zone->zoneName;
    }

    MapRuntimeResult    actionResult;
    const std::uint32_t actorId  = session->character->id;
    const bool          hadTruth = HasDolStatus(*session, static_cast<std::uint32_t>(bahamut::StatusEffect::GatheringTruth));

    const auto fireTick = [&](const StatusEffect& effect)
    {
        if (session->IsKO() || luaRuntime_ == nullptr)
        {
            return;
        }
        MapLuaRuntimeStatus status =
            luaRuntime_->FireEffectTick(*session, zoneId, zoneName, effect);
        static_cast<void>(ApplyLuaRuntimeStatus(actionResult, *session, status));
    };

    const auto fireExpired = [&](const StatusEffect& effect)
    {
        CharacterCore&      character = *session->character;
        const std::uint32_t storageId =
            ToRawEffectId(effect.id) + kCharacterStatusEffectIdBase;
        if (storageId == static_cast<std::uint32_t>(bahamut::StatusEffect::Combo))
        {
            AppendComboProperties(actorId, 0U, 0U, tickResult.clientSends);
        }
        std::optional<std::size_t> existingIndex =
            FindCharacterStatusEffectIndex(character, storageId);
        if (existingIndex.has_value())
        {
            FireStatusModifierHook(*session, effect, "onLose", tickResult.clientSends);
            const CharacterStatusEffect expiredStatus =
                character.statusEffects[*existingIndex];
            EventRuntimeResult resyncResult = EraseStatusEffectAndResyncTail(
                sessionId,
                actorId,
                character,
                *existingIndex);
            if (resyncResult.Succeeded())
            {
                AppendStatusWearOffRow(
                    tickResult.clientSends, statusEffectCatalog_, actorId, expiredStatus.statusId);
                for (protocol::SubPacket& packet : resyncResult.clientSends)
                {
                    tickResult.clientSends.push_back(std::move(packet));
                }
            }
        }

        if (luaRuntime_ != nullptr)
        {
            MapLuaRuntimeStatus status =
                luaRuntime_->FireEffectLose(*session, zoneId, zoneName, effect);
            static_cast<void>(ApplyLuaRuntimeStatus(actionResult, *session, status));
        }
    };

    if (!RefreshAttributeMedicineProjection(*session, nowMillis, tickResult.clientSends))
    {
        tickResult.error = MapStatusTickError::ProjectionFailed;
        return tickResult;
    }
    CleanupAttributeMedicineExpiry(*session, nowMillis);
    session = sessions_.GetSession(sessionId);
    if (!session || !session->character)
    {
        tickResult.error = MapStatusTickError::MissingSession;
        return tickResult;
    }
    if (session->IsKO())
    {
        ClearDeathLostStatusEffects(*session, tickResult.clientSends);
        session = sessions_.GetSession(sessionId);
        if (!session || !session->character)
        {
            tickResult.error = MapStatusTickError::MissingSession;
            return tickResult;
        }
    }
    // The closed actor clock emits one DOT pulse before effect ticks and expiry.
    AppendPlayerDotPulse(*session, nowMillis, tickResult.clientSends);
    session = sessions_.GetSession(sessionId);
    if (!session || !session->character)
    {
        tickResult.error = MapStatusTickError::MissingSession;
        return tickResult;
    }
    for (auto& row : session->character->statusEffects)
    {
        if (isFistsStance(row.statusId))
        {
            row.tick = 3U;
            if (const auto* effect = session->statusEffects.Get(ToEffectId(row.statusId - kCharacterStatusEffectIdBase));
                effect != nullptr && effect->tickIntervalMs != 3000U)
            {
                auto scheduled           = *effect;
                scheduled.tickIntervalMs = 3000U;
                static_cast<void>(session->statusEffects.UpdateFields(scheduled));
            }
        }
    }
    // A tick may remove its own stance, so dispatch outside the container iteration.
    std::vector<StatusEffect> dueEffects;
    session->statusEffects.TickEffects(nowMillis, [&](const StatusEffect& effect)
                                       {
                                           dueEffects.push_back(effect);
                                       });
    for (const auto& effect : dueEffects)
    {
        if (const auto* live = session->statusEffects.Get(effect.id);
            live != nullptr && live->instanceGeneration == effect.instanceGeneration)
        {
            fireTick(effect);
        }
    }
    session->statusEffects.CheckExpiry(nowMillis, fireExpired, session->foodReloadPending || session->foodUseSaving || TonicMedicineWellFedExpiryHeld(*session), (session->resourceMedicineSaving || session->resourceMedicineInventoryUnknown) && !session->resourceMedicineShellInventoryPending && !session->resourceMedicineCleanseInventoryPending, session->tonicMedicineRaisePending, session->friendlyProtectMedicinePending, session->friendlyProtectMedicineStatusId, session->cleanseMedicinePending ? std::span<const std::uint32_t>(session->cleanseMedicineStatusIds) : std::span<const std::uint32_t>{});

    const auto& reveal = session->truthGatheringNodes.Reveal();
    if (hadTruth != HasDolStatus(*session, static_cast<std::uint32_t>(bahamut::StatusEffect::GatheringTruth)) ||
        (reveal && !session->truthGatheringNodes.IsRevealed(actorId, session->zoneId, reveal->pointId)))
    {
        MapRuntimeResult visibilityResult;
        if (StreamNearbyZoneActors(visibilityResult, *session))
        {
            tickResult.clientSends.insert(
                tickResult.clientSends.end(),
                std::make_move_iterator(visibilityResult.clientSends.begin()),
                std::make_move_iterator(visibilityResult.clientSends.end()));
        }
    }

    for (protocol::SubPacket& packet : actionResult.clientSends)
    {
        tickResult.clientSends.push_back(std::move(packet));
    }

    return tickResult;
}

// Defender-side damage-taken reactions. The effect leaves declared in
// kDamageTakenHooks record requests that this function validates and performs
// in order: the `before` phase may change the amount, then the generic
// damage-taken percentages apply, then the `after` phase reads the final
// amount, and a requested counter goes last. Returns the adjusted damage.
// The hit direction does not gate any reaction.
std::uint32_t MapRuntime::ApplyPlayerDamageTakenReactions(
    MapSession&                       defender,
    const std::uint32_t               attackerActorId,
    const DamageActionType            actionType,
    const bool                        isRanged,
    const std::uint8_t                hitDirection,
    std::uint32_t                     amount,
    const std::uint64_t               nowMillis,
    std::vector<protocol::SubPacket>& sends,
    const bool                        allowRetaliation,
    std::uint32_t*                    vengeanceCounterOut)
{
    if (amount == 0U || !defender.character.has_value())
    {
        return amount;
    }
    static_cast<void>(isRanged);
    static_cast<void>(hitDirection);
    static_cast<void>(nowMillis);
    const std::uint32_t defenderId = defender.character->id;
    const bool          pulse      = actionType == DamageActionType::PoisonPulse;

    DamageTakenHit hit;
    hit.physical   = actionType != DamageActionType::Spell && !pulse;
    hit.retaliates = allowRetaliation && mobs_.Get(attackerActorId) != nullptr;
    // The counter hurts the attacker without generating enmity or TP.
    std::uint32_t counterAmount = 0U;

    const auto performRequests = [&](const std::uint32_t statusId, const std::vector<DamageTakenRequest>& requests)
    {
        for (const DamageTakenRequest& request : requests)
        {
            switch (request.kind)
            {
                case DamageTakenRequestKind::SetAmount:
                    amount = request.value;
                    break;
                case DamageTakenRequestKind::RemoveHolder:
                {
                    EventRuntimeResult removed = RemoveActorStatusEffect(
                        defender.sessionId, defenderId, statusId, 0, true, 0);
                    for (protocol::SubPacket& packet : removed.clientSends)
                    {
                        sends.push_back(std::move(packet));
                    }
                    break;
                }
                case DamageTakenRequestKind::HealHp:
                {
                    // Summed in 64 bits so a large request cannot wrap below hp.
                    const auto         healedHp   = static_cast<std::uint32_t>(std::min<std::uint64_t>(
                        defender.character->parameters.hpMax,
                        static_cast<std::uint64_t>(defender.character->parameters.hp) + request.value));
                    EventRuntimeResult healResult = SetActorHp(defender.sessionId, healedHp);
                    if (healResult.Succeeded())
                    {
                        for (protocol::SubPacket& packet : healResult.clientSends)
                        {
                            sends.push_back(std::move(packet));
                        }
                    }
                    break;
                }
                case DamageTakenRequestKind::RestoreMp:
                {
                    // Both paths cap at mpMax, so the gain is bounded by the room
                    // left before it reaches a signed or unsigned sum.
                    const std::uint32_t before = defender.character->parameters.mp;
                    const std::uint32_t mpMax  = defender.character->parameters.mpMax;
                    const std::uint32_t room   = mpMax > before ? mpMax - before : 0U;
                    const std::uint32_t gain   = std::min<std::uint32_t>(request.value, room);
                    if (!request.showRecovery)
                    {
                        MapRuntimeResult mpResult = AddMP(defender.sessionId, static_cast<std::int32_t>(gain));
                        for (protocol::SubPacket& packet : mpResult.clientSends)
                        {
                            sends.push_back(std::move(packet));
                        }
                        break;
                    }
                    // The MP is published with the recovery line, as Featherfoot's is.
                    EventRuntimeResult mpResult = SetActorMp(defender.sessionId, before + gain);
                    for (protocol::SubPacket& packet : mpResult.clientSends)
                    {
                        sends.push_back(std::move(packet));
                    }
                    const std::uint32_t after    = defender.character->parameters.mp;
                    const std::uint32_t restored = after > before ? after - before : 0U;
                    if (mpResult.Succeeded() && restored > 0U)
                    {
                        protocol::map::CommandResult recovered;
                        recovered.targetId          = defenderId;
                        recovered.amount            = static_cast<std::uint16_t>(restored);
                        recovered.worldMasterTextId = kMpRecoveryTextId;
                        recovered.effectId          = kMpRecoveryEffectId;
                        recovered.hitNum            = 1U;
                        if (auto packet = protocol::map::BuildCommandResultX01Packet(defenderId, kStatusGainAnimationId, 0U, recovered);
                            packet.has_value())
                        {
                            sends.push_back(std::move(*packet));
                        }
                    }
                    break;
                }
                case DamageTakenRequestKind::SetShieldPool:
                {
                    SetActorModifier(defender, defenderId, kStoneskinModifierId, static_cast<std::int32_t>(request.value));
                    if (const auto index = FindCharacterStatusEffectIndex(*defender.character, statusId);
                        index.has_value())
                    {
                        defender.character->statusEffects[index.value()].magnitude = request.value;
                    }
                    defender.statusEffects.UpdateMagnitude(ToEffectId(statusId - kCharacterStatusEffectIdBase), request.value);
                    defender.statusEffects.UpdateMagnitude(ToEffectId(statusId), request.value);
                    break;
                }
                case DamageTakenRequestKind::RequestCounter:
                    counterAmount = request.value;
                    break;
            }
        }
    };

    // Held statuses run in declared order; one exclusive name runs once.
    std::vector<std::string_view> exclusiveRan;
    const auto                    runPhase = [&](const bahamut::StatusDamagePhase phase)
    {
        for (const bahamut::StatusDamageTakenHook& declared : bahamut::kDamageTakenHooks)
        {
            if (declared.phase != phase || !declared.players || (pulse && !declared.pulses))
            {
                continue;
            }
            const StatusEffect* held = FindDefenderStatus(defender.statusEffects, declared.id);
            if (held == nullptr)
            {
                continue;
            }
            if (!declared.exclusive.empty())
            {
                if (std::find(exclusiveRan.begin(), exclusiveRan.end(), declared.exclusive) != exclusiveRan.end())
                {
                    continue;
                }
                exclusiveRan.push_back(declared.exclusive);
            }
            hit.amount                 = amount;
            hit.shieldPool             = GetActorModifier(defender, defenderId, kStoneskinModifierId);
            const StatusEffect holder  = *held;
            DamageTakenOutcome outcome = luaRuntime_ != nullptr ? luaRuntime_->RunDamageTakenHook(declared.id, holder, hit) : DamageTakenOutcome{};
            if (outcome.status == DamageTakenStatus::Failed)
            {
                NoteDamageTakenFailure(declared.id, defenderId, outcome.scriptGeneration, outcome.message);
                continue;
            }
            damageTakenFailures_.erase(declared.id);
            performRequests(declared.id, outcome.requests);
        }
    };

    runPhase(bahamut::StatusDamagePhase::Before);

    // A damage-over-time pulse runs only the hooks that declare pulses.
    if (pulse)
    {
        return std::min<std::uint32_t>(amount, kMaxBattleAmount);
    }

    if (amount > 0U)
    {
        std::int32_t totalDown =
            GetActorModifier(defender, defenderId, kDamageTakenDownModifierId);
        totalDown += GetActorModifier(
            defender, defenderId, hit.physical ? kPhysicalDamageTakenDownModifierId : kMagicDamageTakenDownModifierId);
        totalDown = std::clamp<std::int32_t>(totalDown, 0, 100);
        amount    = static_cast<std::uint32_t>(
            (static_cast<std::uint64_t>(amount) * static_cast<std::uint64_t>(100 - totalDown)) / 100U);
        const auto totalUp = static_cast<std::uint64_t>(std::max(0, GetActorModifier(defender, defenderId, kDamageTakenUpModifierId)));
        amount             = static_cast<std::uint32_t>(std::min<std::uint64_t>(
            (static_cast<std::uint64_t>(amount) * (100U + totalUp)) / 100U,
            std::numeric_limits<std::uint32_t>::max()));
    }

    if (amount > 0U)
    {
        runPhase(bahamut::StatusDamagePhase::After);
    }

    if (counterAmount > 0U)
    {
        MapMobDamageResult reflectResult = DamageMob(
            attackerActorId, defenderId, counterAmount, DamageActionType::AutoAttack, false, 1U, false, false, 0U, true, true);
        for (protocol::SubPacket& packet : reflectResult.clientSends)
        {
            sends.push_back(std::move(packet));
        }
        if (vengeanceCounterOut != nullptr)
        {
            *vengeanceCounterOut = counterAmount;
        }
        else
        {
            AppendRetaliationHit(sends, defenderId, attackerActorId, counterAmount);
        }
        static_cast<void>(AppendActorStateAtQuicklyForAll(sends, attackerActorId));
    }
    return amount;
}

std::uint32_t MapRuntime::ApplyMobDamageTakenReactions(
    MobState&                         defender,
    const std::uint32_t               attackerActorId,
    const DamageActionType            actionType,
    const bool                        isRanged,
    const std::uint8_t                hitDirection,
    std::uint32_t                     amount,
    const std::uint64_t               nowMillis,
    std::vector<protocol::SubPacket>& sends,
    const bool                        allowRetaliation)
{
    if (amount == 0U || actionType == DamageActionType::ScriptKill)
    {
        return amount;
    }
    static_cast<void>(isRanged);
    static_cast<void>(hitDirection);
    const bool pulse = actionType == DamageActionType::PoisonPulse;

    DamageTakenHit hit;
    hit.physical = actionType != DamageActionType::Spell && !pulse;
    // A mob holder is retaliated against for a player or a mob attacker.
    hit.retaliates              = allowRetaliation && !pulse &&
                                  (sessions_.FindSessionByCharacterId(attackerActorId) != nullptr || mobs_.Get(attackerActorId) != nullptr);
    std::uint32_t counterAmount = 0U;

    // A mob stores its shield pool and statuses itself, so each request is
    // performed here the mob way. Healing and MP have no meaning for a mob.
    const auto performRequests = [&](const std::uint32_t statusId, const std::vector<DamageTakenRequest>& requests)
    {
        for (const DamageTakenRequest& request : requests)
        {
            switch (request.kind)
            {
                case DamageTakenRequestKind::SetAmount:
                    amount = request.value;
                    break;
                case DamageTakenRequestKind::RemoveHolder:
                    defender.statusEffects.Remove(ToEffectId(statusId));
                    defender.statusEffects.Remove(ToEffectId(statusId - kCharacterStatusEffectIdBase));
                    FinalizeMobStatusRecord(defender, statusId);
                    AppendMobStatusSnapshot(sends, defender.actorId);
                    break;
                case DamageTakenRequestKind::SetShieldPool:
                    if (request.value == 0U)
                    {
                        defender.mobModifiers.erase(kStoneskinModifierId);
                    }
                    else
                    {
                        defender.mobModifiers[kStoneskinModifierId] = static_cast<std::int32_t>(request.value);
                    }
                    defender.statusEffects.UpdateMagnitude(ToEffectId(statusId), request.value);
                    defender.statusEffects.UpdateMagnitude(ToEffectId(statusId - kCharacterStatusEffectIdBase), request.value);
                    defender.statusEffects.UpdateMagnitude(ToEffectId(statusId), request.value);
                    break;
                case DamageTakenRequestKind::RequestCounter:
                    counterAmount = request.value;
                    break;
                case DamageTakenRequestKind::HealHp:
                case DamageTakenRequestKind::RestoreMp:
                    break;
            }
        }
    };
    const auto performable = [](const std::vector<DamageTakenRequest>& requests)
    {
        return std::none_of(requests.begin(), requests.end(), [](const DamageTakenRequest& request)
                            {
                                return request.kind == DamageTakenRequestKind::HealHp ||
                                       request.kind == DamageTakenRequestKind::RestoreMp;
                            });
    };

    // Held statuses run in declared order; one exclusive name runs once.
    std::vector<std::string_view> exclusiveRan;
    const auto                    runPhase = [&](const bahamut::StatusDamagePhase phase)
    {
        for (const bahamut::StatusDamageTakenHook& declared : bahamut::kDamageTakenHooks)
        {
            if (declared.phase != phase || !declared.mobs || (pulse && !declared.pulses))
            {
                continue;
            }
            const StatusEffect* held = FindDefenderStatus(defender.statusEffects, declared.id);
            if (held == nullptr)
            {
                continue;
            }
            if (!declared.exclusive.empty())
            {
                if (std::find(exclusiveRan.begin(), exclusiveRan.end(), declared.exclusive) != exclusiveRan.end())
                {
                    continue;
                }
                exclusiveRan.push_back(declared.exclusive);
            }
            hit.amount                 = amount;
            hit.shieldPool             = GetMobModifier(defender, kStoneskinModifierId);
            const StatusEffect holder  = *held;
            DamageTakenOutcome outcome = luaRuntime_ != nullptr ? luaRuntime_->RunDamageTakenHook(declared.id, holder, hit) : DamageTakenOutcome{};
            if (outcome.status == DamageTakenStatus::Failed)
            {
                NoteDamageTakenFailure(declared.id, defender.actorId, outcome.scriptGeneration, outcome.message);
                continue;
            }
            if (!performable(outcome.requests))
            {
                NoteDamageTakenFailure(declared.id, defender.actorId, outcome.scriptGeneration, "request has no meaning for a mob holder");
                continue;
            }
            damageTakenFailures_.erase(declared.id);
            performRequests(declared.id, outcome.requests);
        }
    };

    runPhase(bahamut::StatusDamagePhase::Before);

    // A damage-over-time pulse runs only the hooks that declare pulses.
    if (pulse)
    {
        return std::min<std::uint32_t>(amount, kMaxBattleAmount);
    }

    amount = ScaleMobDamageTaken(defender, amount, hit.physical);

    if (amount > 0U)
    {
        for (const std::uint32_t pendingId : bahamut::kDamageClearsPending)
        {
            Inventory().ClearPendingHarmfulStatus(defender.actorId, pendingId);
        }
        runPhase(bahamut::StatusDamagePhase::After);
    }

    if (counterAmount > 0U)
    {
        if (MapSession* atkSession = sessions_.FindSessionByCharacterId(attackerActorId); atkSession != nullptr)
        {
            const std::uint8_t    reflectSide   = atkSession->character.has_value()
                                                      ? ComputeHitDirection(defender.position, atkSession->character->position)
                                                      : std::uint8_t{ 1U };
            MapPlayerDamageResult reflectResult = DamagePlayer(
                atkSession->sessionId, defender.actorId, counterAmount, nowMillis, DamageActionType::AutoAttack, false, reflectSide, false, false, false, false, true);
            for (protocol::SubPacket& packet : reflectResult.clientSends)
            {
                sends.push_back(std::move(packet));
            }
        }
        else if (mobs_.Get(attackerActorId) != nullptr)
        {
            // The counter hurts the attacker without generating enmity or TP.
            MapMobDamageResult reflectResult = DamageMob(
                attackerActorId, defender.actorId, counterAmount, DamageActionType::AutoAttack, false, 1U, false, false, 0U, true, true);
            for (protocol::SubPacket& packet : reflectResult.clientSends)
            {
                sends.push_back(std::move(packet));
            }
        }
        AppendRetaliationHit(sends, defender.actorId, attackerActorId, counterAmount);
    }
    return amount;
}

void MapRuntime::NoteDamageTakenFailure(
    const std::uint32_t statusId,
    const std::uint32_t actorId,
    const std::uint64_t scriptGeneration,
    const std::string&  message)
{
    const auto logged = damageTakenFailures_.find(statusId);
    if (logged == damageTakenFailures_.end() || logged->second != scriptGeneration)
    {
        damageTakenFailures_[statusId] = scriptGeneration;
        ShowErrorFmt("damage-taken hook failed: statusId={} actorId={} message={}", statusId, actorId, message);
    }
}

EventRuntimeResult MapRuntime::SetActorStatus(
    std::uint32_t sessionId,
    std::uint32_t actorId,
    std::uint16_t statusSlot,
    std::uint16_t clientStatusId,
    std::uint32_t shownTime)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveEventTargetSession(sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    ActorStatusUpdatePlan plan =
        BuildActorStatusUpdatePlan(actorId, statusSlot, clientStatusId, shownTime);
    if (!plan.Succeeded())
    {
        result.actorStatusUpdateError = plan.error;
        result.error                  = EventRuntimeError::PacketBuildFailed;
        return result;
    }

    for (ActorStatusUpdateEntry& entry : plan.entries)
    {
        if (!entry.HasPacket())
        {
            result.error = EventRuntimeError::PacketBuildFailed;
            return result;
        }

        result.clientSends.push_back(std::move(*entry.packet));
    }

    return result;
}

EventRuntimeResult MapRuntime::ClearActorStatus(
    std::uint32_t sessionId,
    std::uint32_t actorId,
    std::uint16_t statusSlot)
{
    return SetActorStatus(sessionId, actorId, statusSlot, 0, 0);
}

EventRuntimeResult MapRuntime::ReplaceActorStatus(
    std::uint32_t sessionId,
    std::uint32_t actorId,
    std::uint16_t statusSlot,
    std::uint16_t clientStatusId,
    std::uint32_t shownTime)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveEventTargetSession(sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    ActorStatusUpdatePlan plan =
        BuildActorStatusReplacementPlan(actorId, statusSlot, clientStatusId, shownTime);
    if (!plan.Succeeded())
    {
        result.actorStatusUpdateError = plan.error;
        result.error                  = EventRuntimeError::PacketBuildFailed;
        return result;
    }

    for (ActorStatusUpdateEntry& entry : plan.entries)
    {
        if (!entry.HasPacket())
        {
            result.error = EventRuntimeError::PacketBuildFailed;
            return result;
        }

        result.clientSends.push_back(std::move(*entry.packet));
    }

    return result;
}

EventRuntimeResult MapRuntime::SetActorStatusAll(
    std::uint32_t                          sessionId,
    std::uint32_t                          actorId,
    std::span<const CharacterStatusEffect> statusEffects)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveEventTargetSession(sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        BuildActorStatusSnapshotPacket(actorId, statusEffects);
    AppendEventPacket(result, std::move(packet));
    return result;
}

bool MapRuntime::ApplyLuaRuntimeStatus(
    MapRuntimeResult&    result,
    MapSession&          session,
    MapLuaRuntimeStatus& status)
{
    // Scopes the whole apply so any early return discards the deferred derive
    // this dispatch's hook already queued.
    LuaEnpcBatchScope batchScope(luaRuntime_, session);

    if (!status.Succeeded())
    {
        result.luaRuntimeStatus = status;
        result.error            = MapRuntimeError::LuaRuntimeFailed;
        return false;
    }

    // Event and GM command hooks are the only dispatches whose yielded
    // coroutine is handed to StoreLuaEventCoroutineWait. Other hook callers
    // run once. Release their coroutine before applying the recorded
    // actions so a successful status cannot leave an unowned Lua thread.
    if (status.eventCoroutineId != 0 && status.hook != MapLuaHookKind::Event &&
        status.hook != MapLuaHookKind::GmCommand)
    {
        if (luaRuntime_ != nullptr)
        {
            luaRuntime_->ReleaseCoroutine(status.eventCoroutineId);
        }
        status.eventCoroutineId       = 0;
        status.eventCoroutineActorId  = 0;
        status.eventCoroutineWaitKind = std::nullopt;
        status.eventCoroutineSignalName.clear();
        status.eventCoroutineAlternateSignalName.clear();
        status.eventCoroutineWaitSeconds = 0.0;
    }

    if (!status.executed)
    {
        return true;
    }

    if (!Movement().ApplyLuaPlayerPosition(result, session, status))
    {
        return false;
    }

    std::optional<NpcRepairEventContext> npcRepair;
    if (std::any_of(status.runtimeActions.begin(), status.runtimeActions.end(), [](const auto& action)
                    {
                        return action.kind == MapLuaRuntimeActionKind::ItemPackageRepairItemNpc;
                    }))
    {
        NpcRepairEventContext context;
        context.generation = status.sessionGeneration;
        context.owner      = session.currentEventOwner;
        context.type       = session.currentEventType;
        context.name       = session.currentEventName;
        if (session.eventCoroutineWait && session.eventCoroutineWait->coroutineId == status.eventCoroutineId &&
            session.eventCoroutineWait->eventOwner == context.owner && session.eventCoroutineWait->eventType == context.type &&
            session.eventCoroutineWait->eventName == context.name)
        {
            context.coroutineId = session.eventCoroutineWait->coroutineId;
        }
        npcRepair = std::move(context);
    }

    // The resumed coroutine owns whichever slot parked it.
    if (status.eventCoroutineId != 0)
    {
        if (session.eventCoroutineWait.has_value() &&
            session.eventCoroutineWait->coroutineId == status.eventCoroutineId)
        {
            ClearLuaEventCoroutineWait(
                session,
                MapCoroutineWaitSlot::Foreground,
                "resume-complete",
                false);
        }
        else if (session.backgroundCoroutineWait.has_value() &&
                 session.backgroundCoroutineWait->coroutineId == status.eventCoroutineId &&
                 status.dispatchProvenance != MapLuaDispatchProvenance::CoroutineParked)
        {
            ClearLuaEventCoroutineWait(
                session,
                MapCoroutineWaitSlot::Background,
                "resume-complete",
                false);
        }
        else if (session.timedCoroutineWait.has_value() &&
                 session.timedCoroutineWait->coroutineId == status.eventCoroutineId &&
                 status.dispatchProvenance != MapLuaDispatchProvenance::CoroutineParked)
        {
            ClearLuaEventCoroutineWait(
                session,
                MapCoroutineWaitSlot::Timed,
                "resume-complete",
                false);
        }
    }

    const bool actionsApplied = ApplyLuaRuntimeActions(result, status, npcRepair ? &*npcRepair : nullptr);
    if (!actionsApplied && status.dispatchProvenance == MapLuaDispatchProvenance::CoroutineParked &&
        status.eventCoroutineId != 0 && (!npcRepair || Inventory().MatchesNpcRepairEvent(status.sessionId, *npcRepair)))
    {
        // Keep a re-yielded event coroutine parked when a recorded action is
        // rejected. The event section remains retryable on its next update.
        StoreLuaEventCoroutineWait(session, status);
    }

    if (!actionsApplied && npcRepair)
    {
        // Run after generic rearming, then discard only this terminal quote.
        if (Inventory().MatchesNpcRepairEvent(status.sessionId, *npcRepair))
        {
            const bool releasesReturned = session.eventCoroutineWait &&
                                          session.eventCoroutineWait->coroutineId == status.eventCoroutineId;
            auto       closed           = EndCurrentEvent(status.sessionId);
            if (closed.Succeeded() && releasesReturned)
            {
                status.eventCoroutineId = 0;
            }
            result.clientSends.insert(result.clientSends.end(), closed.clientSends.begin(), closed.clientSends.end());
            auto* current = sessions_.GetSession(status.sessionId);
            if (npcRepair->unknown && closed.Succeeded() && current && current->character &&
                current->registrationGeneration == npcRepair->generation && current->currentEventOwner == 0)
            {
                auto recovered = Movement().EnsureAirshipRecovered(status.sessionId);
                result.clientSends.insert(result.clientSends.end(), recovered.clientSends.begin(), recovered.clientSends.end());
            }
        }
        if (luaRuntime_ && status.eventCoroutineId != 0)
        {
            luaRuntime_->ReleaseCoroutine(status.eventCoroutineId);
        }
        status.eventCoroutineId = 0;
    }

    // A rejected batch still runs its earlier actions, so the snapshot is
    // rebuilt on the flag alone rather than on a successful drain.
    if (luaPlayersInWorldStale_)
    {
        luaPlayersInWorldStale_ = false;
        RefreshLuaPlayersInWorld();
    }
    // Deferred commands run Lua that reads the world snapshot, so they settle
    // after the refresh above.
    batchScope.Settle(actionsApplied);
    return actionsApplied;
}

bool MapRuntime::ApplyLuaPlayerSetMod(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    MapSession* session = sessions_.FindSessionByCharacterId(action.actorId);
    const bool  modifierAllowed =
        action.modifierId != kMovementSpeedModifierId &&
        (status.hook == MapLuaHookKind::GmCommand ||
         // Modifier-only status leaves add and subtract holder modifiers.
         (status.hook == MapLuaHookKind::Effect &&
          (status.functionName == "onGain" || status.functionName == "onLose")) ||
         action.modifierId == kMinimumHpLockModifierId ||
         action.modifierId == kMinimumTpLockModifierId);
    if (session == nullptr || !session->character.has_value() ||
        action.actorId == 0 || action.actorId != session->character->id ||
        !modifierAllowed)
    {
        SetLuaActionFailure(
            result,
            status,
            "failed to apply Lua runtime action PlayerSetMod");
        return false;
    }

    if (session->tonicMedicineRaisePending &&
        action.modifierId == kLevel10HalvesWeaknessDurationModifierId)
    {
        SetLuaActionFailure(result, status, "failed to apply Lua runtime action PlayerSetMod");
        return false;
    }
    const std::int32_t previousValue = GetRawActorModifier(*session, action.actorId, action.modifierId);
    SetActorModifier(*session, action.actorId, action.modifierId, action.modifierValue);
    // The sheet shows Attack and Defense with their modifiers, so a change resends it.
    if ((action.modifierId == kAttackModifierId || action.modifierId == kDefenseModifierId) &&
        action.modifierValue != previousValue)
    {
        const std::size_t sheetStart = result.clientSends.size();
        if (!AppendPlayerStatProperties(result.clientSends, *session))
        {
            SetLuaActionFailure(result, status, "failed to apply Lua runtime action PlayerSetMod");
            return false;
        }
        // The modified player may not be the acting session.
        for (std::size_t index = sheetStart + 1U; index < result.clientSends.size(); ++index) // The first packet is the public HP/MP state.
        {
            result.clientSends[index].header.targetId = session->sessionId;
        }
    }
    return true;
}

// EffectId keying differs by container: player rows store full ids while
// StatusEffect ids are base-relative (kCharacterStatusEffectIdBase), and
// mob rows store full ids. Try both forms.
[[nodiscard]] const StatusEffect* FindDefenderStatus(
    const StatusEffectContainer& container, std::uint32_t fullStatusId) noexcept
{
    if (const StatusEffect* direct = container.Get(ToEffectId(fullStatusId));
        direct != nullptr)
    {
        return direct;
    }
    if (fullStatusId >= kCharacterStatusEffectIdBase)
    {
        return container.Get(ToEffectId(fullStatusId - kCharacterStatusEffectIdBase));
    }
    return nullptr;
}

bool TonicRecipientProjectionHeld(const MapSession& session, const CharacterParameters& next)
{
    if (!session.tonicMedicineRaisePending || !session.character)
    {
        return false;
    }
    const auto& current = session.character->parameters;
    return next.hp != current.hp || next.mp != current.mp || next.tp != current.tp ||
           next.hpMax != current.hpMax || next.mpMax != current.mpMax ||
           next.mainSkill != current.mainSkill || next.mainSkillLevel != current.mainSkillLevel;
}

bool MedicineStatusChangeHeld(const MapSession& session, std::uint32_t statusId)
{
    const auto fullId = statusId >= kCharacterStatusEffectIdBase ? statusId : statusId + kCharacterStatusEffectIdBase;
    // Protect II is the same family; a pending Protect medicine replaces it when it publishes.
    constexpr std::uint32_t kProtect2StatusId = 223239U;
    return (session.tonicMedicineRaisePending &&
            (fullId == static_cast<std::uint32_t>(bahamut::StatusEffect::Weakness) ||
             fullId == static_cast<std::uint32_t>(bahamut::StatusEffect::BrinkOfDeath))) ||
           (session.friendlyProtectMedicinePending &&
            (fullId == session.friendlyProtectMedicineStatusId ||
             (session.friendlyProtectMedicineStatusId == static_cast<std::uint32_t>(bahamut::StatusEffect::Protect) && fullId == kProtect2StatusId))) ||
           (session.cleanseMedicinePending && std::find(session.cleanseMedicineStatusIds.begin(),
                                                        session.cleanseMedicineStatusIds.end(),
                                                        fullId) != session.cleanseMedicineStatusIds.end()) ||
           FindAttributeMedicineFamily(fullId) != nullptr ||
           ((session.resourceMedicineSaving || session.resourceMedicineInventoryUnknown) &&
            !session.resourceMedicineShellInventoryPending && !session.resourceMedicineCleanseInventoryPending &&
            (fullId == static_cast<std::uint32_t>(bahamut::StatusEffect::Medicated) || fullId == static_cast<std::uint32_t>(bahamut::StatusEffect::Protect) || fullId == kProtect2StatusId || fullId == static_cast<std::uint32_t>(bahamut::StatusEffect::Warmonger) || fullId == static_cast<std::uint32_t>(bahamut::StatusEffect::SonorousBlast)));
}

// A status that ends on its own sends one self row with its loss text
// before the 0x0177 resync. Silent rows and statuses absent from the
// status_effects table send nothing.

void AppendStatusGainRow(std::vector<protocol::SubPacket>& sends, const std::uint32_t actorId, const std::uint32_t statusId)
{
    if (IsWithheldClientStatusId(statusId))
    {
        return;
    }
    protocol::map::CommandResult row;
    row.targetId          = actorId;
    row.worldMasterTextId = kStatusGainTextId;
    row.effectId          = runtime_detail::StatusRowEffectId(runtime_detail::kStatusGainEffectType, statusId);
    row.hitNum            = 1;
    if (std::optional<protocol::SubPacket> packet =
            protocol::map::BuildCommandResultX01Packet(actorId, kStatusGainAnimationId, 0U, row);
        packet.has_value())
    {
        sends.push_back(std::move(*packet));
    }
}

void AppendStatusWearOffRow(
    std::vector<protocol::SubPacket>& sends,
    const StatusEffectCatalog&        catalog,
    std::uint32_t                     actorId,
    std::uint32_t                     statusId)
{
    const std::optional<StatusEffectLossText> loss = catalog.FindLossText(statusId);
    if (IsWithheldClientStatusId(statusId) || !loss.has_value() || loss->silentOnLoss || loss->lossTextId == 0U)
    {
        return;
    }
    protocol::map::CommandResult row;
    row.targetId          = actorId;
    row.worldMasterTextId = loss->lossTextId;
    row.effectId          = runtime_detail::StatusRowEffectId(runtime_detail::kStatusLossRowEffectType, statusId);
    row.hitNum            = 1;
    if (std::optional<protocol::SubPacket> packet =
            protocol::map::BuildCommandResultX01Packet(actorId, kStatusLossAnimationId, 0U, row);
        packet.has_value())
    {
        sends.push_back(std::move(*packet));
    }
}

void AppendRetaliationHit(
    std::vector<protocol::SubPacket>& sends,
    const std::uint32_t               holderActorId,
    const std::uint32_t               attackerActorId,
    const std::uint32_t               retaliationDamage)
{
    // Spikes, counter and Vengeance share the Vengeance counter row: the
    // attacker's result carries it, targeting the holder. No command or
    // animation triggers it.
    protocol::map::CommandResult row;
    row.targetId = holderActorId;
    row.amount   = static_cast<std::uint16_t>(
        std::min<std::uint32_t>(retaliationDamage, kRetaliationDamageCap));
    row.worldMasterTextId = kVengeanceCounterTextId;
    row.effectId          = kVengeanceCounterEffectId;
    row.param             = 1U;
    row.hitNum            = 1U;
    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildCommandResultX01Packet(attackerActorId, 0U, 0U, row);
    if (packet.has_value())
    {
        sends.push_back(std::move(*packet));
    }
}

[[nodiscard]] std::uint32_t ScaleMobDamageTaken(
    const MobState& mob, std::uint32_t amount, bool physical) noexcept
{
    if (amount == 0U)
    {
        return 0U;
    }
    std::int32_t totalDown = GetMobModifier(mob, kDamageTakenDownModifierId);
    totalDown += GetMobModifier(mob, physical ? kPhysicalDamageTakenDownModifierId : kMagicDamageTakenDownModifierId);
    totalDown = std::clamp<std::int32_t>(totalDown, 0, 100);
    amount    = static_cast<std::uint32_t>(
        (static_cast<std::uint64_t>(amount) * static_cast<std::uint64_t>(100 - totalDown)) / 100U);
    const auto totalUp = static_cast<std::uint64_t>(std::max(0, GetMobModifier(mob, kDamageTakenUpModifierId)));
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(
        (static_cast<std::uint64_t>(amount) * (100U + totalUp)) / 100U,
        std::numeric_limits<std::uint32_t>::max()));
}

void MapRuntime::RouteStatusToHolder(
    const std::uint32_t holderSessionId,
    const std::uint32_t actingSessionId,
    EventRuntimeResult& statusResult)
{
    // Another session's action reaches the holder's client only through its queue.
    // Packets stamped for the holder move; the rest stay for the actor too.
    if (actingSessionId == 0U || actingSessionId == holderSessionId)
    {
        return;
    }
    std::vector<protocol::SubPacket> toHolder;
    std::vector<protocol::SubPacket> kept;
    for (protocol::SubPacket& packet : statusResult.clientSends)
    {
        toHolder.push_back(packet);
        if (packet.header.targetId != holderSessionId)
        {
            kept.push_back(std::move(packet));
        }
    }
    statusResult.clientSends = std::move(kept);
    AppendPendingSessionSends(holderSessionId, std::move(toHolder));
}

bool MapRuntime::ApplyLuaStatusEffectAdd(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    const std::uint32_t actorId =
        action.actorId == 0 ? status.characterId : action.actorId;
    MapSession*     target          = sessions_.FindSessionByCharacterId(actorId);
    std::uint32_t   duration        = action.statusDuration;
    const AddPolicy overwritePolicy = statusEffectCatalog_.FindAddPolicy(action.statusEffectId);
    // Whether the overwrite policy would reject this status, at its
    // diminished duration, against the mob's current instance. A player
    // target decides in AddActorStatusEffect.
    const auto rejectedByOverwrite = [&](const std::uint32_t incomingDuration)
    {
        const MobState*     mob  = mobs_.Get(actorId);
        const StatusEffect* live = mob != nullptr
                                       ? mob->statusEffects.Get(ToEffectId(
                                             action.statusEffectId >= kCharacterStatusEffectIdBase
                                                 ? action.statusEffectId - kCharacterStatusEffectIdBase
                                                 : action.statusEffectId))
                                       : nullptr;
        return live != nullptr &&
               !ReplacementAllowed(overwritePolicy, live->magnitude, live->ToCharacterRow().duration, action.statusMagnitude, incomingDuration);
    };
    if (target == nullptr)
    {
        // Applied mob statuses send a snapshot to the acting session;
        // successful handling keeps later actions in the dispatch alive.
        if (mobs_.Get(actorId) != nullptr)
        {
            MobState&           mob = mobs_.GetOrCreate(actorId);
            const std::uint32_t normalizedStatusId =
                action.statusEffectId >= kCharacterStatusEffectIdBase
                    ? action.statusEffectId - kCharacterStatusEffectIdBase
                    : action.statusEffectId;
            const EffectId effectId = ToEffectId(normalizedStatusId);
            if (normalizedStatusId == static_cast<std::uint32_t>(bahamut::StatusEffect::Taunted) - kCharacterStatusEffectIdBase &&
                (mob.IsKO() || mob.Hp() == 0U || !MobTaunterIsAlive(mob, status.characterId, sessions_, mobs_)))
            {
                return true;
            }
            duration = mob.statusEffects.PreviewControlDuration(
                action.statusEffectId, duration, CurrentMillisecondsUtc());
            if (duration == 0U && action.statusDuration != 0U)
            {
                return true; // A resisted status never discards the damage result.
            }
            if (rejectedByOverwrite(duration))
            {
                return true; // The existing instance stands; nothing changes.
            }
            // Only an applied status spends a resistance step.
            mob.statusEffects.RecordControlStep(
                action.statusEffectId, action.statusDuration, CurrentMillisecondsUtc());
            if (const StatusEffect* previous = mob.statusEffects.Get(effectId);
                previous != nullptr)
            {
                FireMobStatusModifierHook(mob, *previous, action.statusEffectId, -1);
            }
            StatusEffect mobEffect;
            mobEffect.id         = effectId;
            mobEffect.magnitude  = action.statusMagnitude;
            mobEffect.durationMs = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(
                    static_cast<std::uint64_t>(duration) * 1000U,
                    std::numeric_limits<std::uint32_t>::max()));
            const MobBehavior* const tierBehavior = MobBehaviors().BehaviorFor(mob);
            if (tierBehavior != nullptr && tierBehavior->tierStatus.has_value() &&
                action.statusEffectId == tierBehavior->tierStatus->statusId &&
                action.statusDuration == std::numeric_limits<std::uint32_t>::max())
            {
                mobEffect.durationMs = 0U; // The catalog sentinel is an indefinite toggle.
            }
            mobEffect.tickIntervalMs = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(
                    static_cast<std::uint64_t>(action.statusTick) * 1000U,
                    std::numeric_limits<std::uint32_t>::max()));
            if (normalizedStatusId == static_cast<std::uint32_t>(bahamut::StatusEffect::Taunted) - kCharacterStatusEffectIdBase)
            {
                // Lua's status tick argument is whole seconds; Taunted uses a half-second clock.
                mobEffect.tickIntervalMs = 500U;
            }
            mobEffect.tier          = action.statusTier;
            mobEffect.flags         = statusEffectCatalog_.FindFlags(action.statusEffectId);
            mobEffect.appliedAt     = CurrentMillisecondsUtc();
            mobEffect.lastTickAt    = mobEffect.appliedAt;
            mobEffect.sourceActorId = status.characterId;
            // The overwrite rule above already accepted this instance.
            const AddResult added = mob.statusEffects.Add(
                mobEffect, AddPolicy::Replace);
            if (added == AddResult::Applied)
            {
                Inventory().ClearPendingHarmfulStatus(actorId, action.statusEffectId);
                FireMobStatusModifierHook(mob, mobEffect, action.statusEffectId, +1);
            }
            if (added == AddResult::Applied && action.statusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::Stun))
            {
                if (mob.readyingSkill)
                {
                    AppendNpcChantClear(result.clientSends, actorId, mob.subStatMode, mob.subStatGuard, BreakageByte(mob.statusEffects));
                    runtime_detail::AppendQueuedStateCommit(result.clientSends, actorId);
                    mob.readyingSkill = false;
                }
                mob.activeSkillRequest.reset();
                mob.skillResolveMillis = 0U;
                mob.activeBattleCommand.Cancel(CurrentMillisecondsUtc());
                runtime_detail::AbandonCasterCast(mob, result.clientSends);
            }
            // Mob status-visual sync: ship the 0x0179 snapshot on
            // the command channel so the client renders the effect.
            // The acting session receives the status snapshot.
            EventRuntimeResult syncResult;
            {
                const std::vector<CharacterStatusEffect> rows = ClientStatusRows(mob.statusEffects);
                if (std::optional<protocol::SubPacket> snapshot =
                        BuildActorStatusSnapshotPacket(actorId, rows);
                    snapshot.has_value())
                {
                    syncResult.clientSends.push_back(std::move(*snapshot));
                }
            }
            return AppendLuaActionResult(
                result, status, std::move(syncResult), "StatusEffectAdd");
        }
        SetLuaActionFailure(result, status, "failed to apply Lua runtime action StatusEffectAdd");
        return false;
    }
    EventRuntimeResult added = AddActorStatusEffect(
        target->sessionId,
        actorId,
        action.statusEffectId,
        action.statusTier,
        action.statusMagnitude,
        duration,
        action.statusTick,
        status.characterId,
        true,
        status.sessionId); // The caster's reply carries the packets; the fan-out skips it.
    RouteStatusToHolder(target->sessionId, status.sessionId, added);
    return AppendLuaActionResult(result, status, std::move(added), "StatusEffectAdd");
}

bool MapRuntime::ApplyLuaStatusEffectRemove(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    const std::uint32_t actorId =
        action.actorId == 0 ? status.characterId : action.actorId;
    MapSession* target = sessions_.FindSessionByCharacterId(actorId);
    if (target == nullptr)
    {
        if (mobs_.Get(actorId) != nullptr)
        {
            MobState&           mob      = mobs_.GetOrCreate(actorId);
            EffectId            effectId = ToEffectId(action.statusEffectId);
            const StatusEffect* existing = mob.statusEffects.Get(effectId);
            if (existing == nullptr &&
                action.statusEffectId >= kCharacterStatusEffectIdBase)
            {
                effectId = ToEffectId(
                    action.statusEffectId - kCharacterStatusEffectIdBase);
                existing = mob.statusEffects.Get(effectId);
            }
            if (existing != nullptr)
            {
                const std::uint32_t fullStatusId =
                    action.statusEffectId >= kCharacterStatusEffectIdBase
                        ? action.statusEffectId
                        : kCharacterStatusEffectIdBase + action.statusEffectId;
                FireMobStatusModifierHook(mob, *existing, fullStatusId, -1);
                Inventory().ClearPendingHarmfulStatus(actorId, fullStatusId);
                mob.statusEffects.Remove(effectId);
            }
            EventRuntimeResult syncResult;
            {
                const std::vector<CharacterStatusEffect> rows = ClientStatusRows(mob.statusEffects);
                if (std::optional<protocol::SubPacket> snapshot =
                        BuildActorStatusSnapshotPacket(actorId, rows);
                    snapshot.has_value())
                {
                    syncResult.clientSends.push_back(std::move(*snapshot));
                }
            }
            return AppendLuaActionResult(
                result, status, std::move(syncResult), "StatusEffectRemove");
        }
        SetLuaActionFailure(result, status, "failed to apply Lua runtime action StatusEffectRemove");
        return false;
    }
    EventRuntimeResult removed = RemoveActorStatusEffect(
        target->sessionId,
        actorId,
        action.statusEffectId,
        action.statusExpectedInstanceGeneration,
        action.statusUpdateHasIdentity,
        action.statusExpectedSessionGeneration,
        status.sessionId); // The caster's reply carries the packets; the fan-out skips it.
    RouteStatusToHolder(target->sessionId, status.sessionId, removed);
    return AppendLuaActionResult(result, status, std::move(removed), "StatusEffectRemove");
}

bool MapRuntime::ApplyLuaStatusEffectReplace(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    return AppendLuaActionResult(
        result,
        status,
        ReplaceActorStatusEffect(
            status.sessionId,
            status.characterId,
            action.statusEffectId,
            action.replacementStatusEffectId,
            action.statusTier,
            action.statusMagnitude,
            action.statusDuration,
            action.statusExpectedInstanceGeneration,
            action.statusUpdateHasIdentity,
            action.statusExpectedSessionGeneration),
        "StatusEffectReplace");
}

bool MapRuntime::ApplyLuaStatusEffectUpdate(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    const std::uint32_t actorId =
        action.actorId == 0 ? status.characterId : action.actorId;
    MapSession* target = sessions_.FindSessionByCharacterId(actorId);
    if (target == nullptr)
    {
        const auto*                  mob          = mobs_.Get(actorId);
        const MobBehavior* const     tierBehavior = mob != nullptr ? MobBehaviors().BehaviorFor(*mob) : nullptr;
        const MobBehaviorTierStatus* tierStatus   = tierBehavior != nullptr && tierBehavior->tierStatus.has_value() ? &*tierBehavior->tierStatus : nullptr;
        if (tierStatus != nullptr && actorId == status.characterId &&
            status.scriptPath == tierStatus->script &&
            action.statusUpdateHasIdentity && action.statusExpectedSessionGeneration == 0U &&
            action.statusEffectId == tierStatus->statusId && action.statusUpdateField == MapLuaStatusUpdateField::Tier &&
            action.statusUpdateValue >= 0.0 && action.statusUpdateValue <= static_cast<double>(tierStatus->maxTier) &&
            action.statusUpdateValue == std::trunc(action.statusUpdateValue))
        {
            const auto  tierEffectId = ToEffectId(tierStatus->statusId - kCharacterStatusEffectIdBase);
            const auto* effect       = mob->statusEffects.Get(tierEffectId);
            if (effect == nullptr || effect->tier >= tierStatus->maxTier ||
                action.statusUpdateValue != effect->tier + 1U ||
                !mobs_.GetOrCreate(actorId).statusEffects.UpdateTier(tierEffectId,
                                                                     static_cast<std::uint8_t>(action.statusUpdateValue),
                                                                     action.statusExpectedInstanceGeneration))
            {
                return true;
            }
            const std::vector<CharacterStatusEffect> rows = ClientStatusRows(mob->statusEffects);
            if (auto snapshot = BuildActorStatusSnapshotPacket(actorId, rows))
            {
                result.clientSends.push_back(std::move(*snapshot));
            }
            return true;
        }
        if (action.statusUpdateHasIdentity)
        {
            return true;
        }
        SetLuaActionFailure(result, status, "failed to apply Lua runtime action StatusEffectUpdate");
        return false;
    }
    return AppendLuaActionResult(
        result,
        status,
        UpdateActorStatusEffect(
            target->sessionId,
            actorId,
            action.statusEffectId,
            action.statusUpdateField,
            action.statusUpdateValue,
            action.statusExpectedInstanceGeneration,
            action.statusUpdateHasIdentity,
            action.statusExpectedSessionGeneration),
        "StatusEffectUpdate");
}

} // namespace bahamut::map
