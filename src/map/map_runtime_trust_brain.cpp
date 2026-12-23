#include "map_runtime.h"

#include "actor/character_state.h"
#include "ai/helpers/target_find.h"
#include "ai/trust/trust_brain.h"
#include "battle/battle_command_state_machine.h"
#include "battle/battle_command_target_policy.h"
#include "battle/battle_entity.h"
#include "battle/body_radius.h"
#include "command/command_acquisition.h"
#include "data/enums/command.h"
#include "data/enums/status_effect.h"
#include "map_runtime_internal.h"
#include "mob/mob_command_position.h"
#include "protocol/game/c2s/0x00cd_set_target.h"
#include "protocol/game/s2c/0x0134_set_actor_state.h"
#include "protocol/sub_packet.h"
#include "spell.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <unordered_set>
#include <utility>
#include <vector>

namespace bahamut::map
{
namespace
{

// A think clock further than this ahead of the tick clock means the clock moved backwards.
inline constexpr std::uint64_t kThinkClockSkewMillis = 5000U;
// A cast with no catalog time takes this long (admission uses the same default).
inline constexpr std::uint32_t kDefaultCastMillis = 2500U;
// Admission skips the range check for a command with no catalog range.
inline constexpr float kUnlimitedRange = 1000.0F;
// An auto-raised trust stands up with this share of its HP.
inline constexpr std::uint16_t kAutoRaiseHpDivisor = 4U;

[[nodiscard]] bool SameArea(const CharacterCore& first, const CharacterCore& second)
{
    return first.currentZoneId == second.currentZoneId &&
           first.currentPrivateArea == second.currentPrivateArea &&
           first.currentPrivateAreaType == second.currentPrivateAreaType &&
           first.currentContentInstanceId == second.currentContentInstanceId;
}

[[nodiscard]] trust::Vec3 ToVec3(const CharacterPosition& position) noexcept
{
    return { position.x, position.y, position.z };
}

[[nodiscard]] std::vector<std::uint32_t> ActiveStatusIds(const StatusEffectContainer& effects, const std::uint64_t nowMillis)
{
    std::vector<std::uint32_t> ids;
    for (const StatusEffect& effect : effects.Effects())
    {
        if (!effect.IsExpired(nowMillis))
        {
            ids.push_back(ToRawEffectId(effect.id) + kCharacterStatusEffectIdBase);
        }
    }
    return ids;
}

[[nodiscard]] trust::ActionTarget ToActionTarget(const BattleCommandTargetPolicy policy) noexcept
{
    switch (policy)
    {
        case BattleCommandTargetPolicy::Self:
            return trust::ActionTarget::Self;
        case BattleCommandTargetPolicy::FriendlyAlive:
        case BattleCommandTargetPolicy::FriendlyKO:
            return trust::ActionTarget::Friendly;
        case BattleCommandTargetPolicy::HostileAlive:
        default:
            return trust::ActionTarget::Hostile;
    }
}

} // namespace

void MapRuntime::TickTrustBrains(const std::uint64_t nowMillis)
{
    TickTrustFormations(nowMillis);
    // A copy: applying an intent can remove a trust.
    for (const std::uint32_t trustId : sessions_.SessionIds())
    {
        MapSession* trust = sessions_.GetSession(trustId);
        if (trust == nullptr || !trust->isClientless || trust->clientlessLeaderSessionId == 0U || !trust->character.has_value() ||
            !trust->zoneInComplete || !players_.Contains(trustId))
        {
            continue;
        }
        // A trust of a leader that is loading, link-dead, aboard an airship or elsewhere stands
        // still; TickTrusts carries it to the leader's area.
        const MapSession* leader = sessions_.GetSession(trust->clientlessLeaderSessionId);
        if (leader == nullptr || leader->isClientless || !leader->character.has_value() || leader->isLinkDead ||
            leader->airshipTravel.has_value() || !IsReadyPlayerVisibilitySession(*leader) ||
            !SameArea(*trust->character, *leader->character))
        {
            // Auto-attack and casts run on the battle tick without the brain, so stop them here.
            if (trust->isAutoAttackEnabled || trust->character->actorState == protocol::map::kSetActorStateActive)
            {
                EventRuntimeResult sheathed = DisengagePlayer(trustId);
                if (sheathed.Succeeded() && !sheathed.clientSends.empty())
                {
                    MirrorPeerVisibleSends(trustId, sheathed.clientSends);
                }
            }
            if (const auto brain = trustBrains_.find(trustId); brain != trustBrains_.end())
            {
                brain->second.engagedTargetId = 0U;
                brain->second.goal.reset();
            }
            continue;
        }

        trust::Memory& memory = trustBrains_[trustId];
        if (memory.nextThinkMillis > nowMillis + kThinkClockSkewMillis)
        {
            memory.nextThinkMillis = 0U;
        }
        if (nowMillis >= memory.nextThinkMillis)
        {
            const trust::View   view   = BuildTrustView(*trust, nowMillis);
            const trust::CanUse canUse = [this, trustId, nowMillis](const std::uint32_t actionId, const std::uint32_t targetActorId)
            {
                return ProbeTrustAction(trustId, actionId, targetActorId, nowMillis);
            };
            const trust::Intent intent = trust::Think(view, memory, canUse, TrustTerrain(*trust));
            ApplyTrustIntent(*trust, intent, nowMillis);
        }

        // An intent may have removed or replaced the session.
        trust = sessions_.GetSession(trustId);
        if (trust == nullptr || !trust->isClientless)
        {
            continue;
        }
        if (const auto brain = trustBrains_.find(trustId); brain != trustBrains_.end())
        {
            StepTrust(*trust, brain->second, nowMillis);
        }
    }
}

trust::View MapRuntime::BuildTrustView(const MapSession& trust, const std::uint64_t nowMillis) const
{
    trust::View view;
    view.nowMillis = nowMillis;

    const MapSession* leaderSession = sessions_.GetSession(trust.clientlessLeaderSessionId);

    const auto makeMember = [&](const MapSession& member)
    {
        trust::MemberView          out;
        const CharacterCore&       character  = *member.character;
        const CharacterParameters& parameters = character.parameters;
        out.actorId                           = character.id;
        out.isTrust                           = member.isClientless;
        out.role                              = trust::RoleOfClass(static_cast<std::uint8_t>(parameters.mainSkill));
        out.ko                                = member.IsKO();
        out.available                         = SameArea(*trust.character, character) && !member.isLinkDead &&
                                                (member.isClientless || IsReadyPlayerVisibilitySession(member));
        out.hp                                = parameters.hp;
        out.hpMax                             = parameters.hpMax;
        out.mp                                = parameters.mp;
        out.mpMax                             = parameters.mpMax;
        out.tp                                = parameters.tp;
        out.position                          = ToVec3(character.position);
        out.rotation                          = character.position.rotation;
        out.moveState                         = static_cast<std::uint8_t>(std::min<std::uint16_t>(member.moveState, 255U));
        out.engaged                           = character.actorState == protocol::map::kSetActorStateActive && member.isAutoAttackEnabled &&
                                                member.attackTarget != protocol::map::kSetTargetNoAttackTarget;
        if (out.engaged)
        {
            out.targetActorId = member.attackTarget;
        }
        else if (member.currentTarget != kInvalidActorId && mobs_.Get(member.currentTarget) != nullptr)
        {
            out.targetActorId = member.currentTarget;
        }
        out.statuses = ActiveStatusIds(member.statusEffects, nowMillis);
        return out;
    };

    // The caller has checked the leader session and its character.
    view.self   = makeMember(trust);
    view.leader = makeMember(*leaderSession);

    std::unordered_set<std::uint32_t> seen;
    const auto                        addMember = [&](const MapSession* member)
    {
        if (member != nullptr && member->character.has_value() && seen.insert(member->character->id).second)
        {
            view.party.push_back(makeMember(*member));
        }
    };
    if (trust.currentParty.has_value())
    {
        for (const std::uint32_t memberId : trust.currentParty->memberActorIds)
        {
            addMember(sessions_.FindSessionByCharacterId(memberId));
        }
    }
    addMember(&trust);
    addMember(leaderSession);

    // Mobs within the assist range of the leader or of the trust, with enmity and target info.
    {
        const TargetFind         find(sessions_, mobs_, trust.character->id, nowMillis);
        constexpr TargetFilter   hostileAlive{ TargetRelation::Hostile, TargetLife::Alive };
        std::vector<ActorHandle> handles = find.FindWithinAreaAtPosition(
            leaderSession->character->position, TargetContext::Mobs, trust::kAssistRange, hostileAlive);
        const std::vector<ActorHandle> nearTrust = find.FindWithinAreaAtPosition(
            trust.character->position, TargetContext::Mobs, trust::kAssistRange, hostileAlive);
        handles.insert(handles.end(), nearTrust.begin(), nearTrust.end());

        std::unordered_set<std::uint32_t> seenMobs;
        for (const ActorHandle& handle : handles)
        {
            if (handle.kind != TargetKind::Mob || !seenMobs.insert(handle.actorId).second)
            {
                continue;
            }
            const MobState* mob = mobs_.Get(handle.actorId);
            if (mob == nullptr || mob->hpMax == 0U)
            {
                continue;
            }
            trust::MobView out;
            out.actorId    = handle.actorId;
            out.position   = ToVec3(mob->position);
            out.rotation   = mob->position.rotation;
            out.bodyRadius = static_cast<float>(battle::BodyRadius(*mob));
            out.hpPercent  = 100.0 * static_cast<double>(mob->hp) / static_cast<double>(mob->hpMax);
            out.statuses   = ActiveStatusIds(mob->statusEffects, nowMillis);

            const auto enmityOf = [mob](const std::uint32_t actorId)
            {
                return static_cast<std::uint32_t>(std::max(0.0, mob->enmity.EnmityForEntity(actorId).value_or(0.0)));
            };
            out.trustEnmity = enmityOf(trust.character->id);
            if (mob->currentAIState == MobAIState::Aggro || mob->currentAIState == MobAIState::Engaged)
            {
                if (const auto top = mob->enmity.TopTarget(); top.has_value())
                {
                    out.targetActorId = *top;
                    out.topEnmity     = enmityOf(*top);
                }
            }
            out.hatesParty = std::any_of(view.party.begin(), view.party.end(), [&](const trust::MemberView& member)
                                         {
                                             return member.actorId == out.targetActorId || enmityOf(member.actorId) > 0U;
                                         });
            view.mobs.push_back(std::move(out));
        }
    }

    // The kit: acquired commands the trust's class or job may use, from the registry rows.
    const CharacterCore& character = *trust.character;
    const ClassId        mainClass = character.parameters.mainSkill;
    const std::uint16_t  level     = std::max<std::uint16_t>(character.classLevels.GetLevelForClassId(mainClass).value_or(1), 1);
    const ClassId        job       = character.currentJob;
    for (const std::uint32_t commandId : character.acquiredCommands)
    {
        if (commandId > 0xFFFFU || IsNonCombatCommandId(commandId))
        {
            continue;
        }
        const std::optional<BattleCommandSpec> spec = battleCommandRegistry_.Lookup(static_cast<std::uint16_t>(commandId));
        if (!spec.has_value())
        {
            continue;
        }
        trust::ActionKind kind = trust::ActionKind::Other;
        switch (spec->commandType)
        {
            case BattleCommandType::WeaponSkill:
            case BattleCommandType::Range:
                kind = trust::ActionKind::WeaponSkill;
                break;
            case BattleCommandType::Ability:
                kind = trust::ActionKind::Ability;
                break;
            case BattleCommandType::Magic:
                kind = trust::ActionKind::Spell;
                break;
            default:
                continue;
        }
        const bool classAvailable = commandAcquisition_.availabilityIndex.IsAvailable(mainClass, level, commandId);
        const bool jobAvailable   = job != kNoClassId && commandAcquisition_.availabilityIndex.IsAvailable(job, level, commandId);
        if (!classAvailable && !jobAvailable && !CanUseAdditionalAction(character, commandAcquisition_, commandId))
        {
            continue;
        }

        trust::ActionInfo info;
        info.id     = commandId;
        info.kind   = kind;
        info.target = ToActionTarget(ResolveBattleCommandTargetPolicy(*spec));
        if (const auto requirement = commandAcquisition_.availabilityIndex.RequirementFor(commandId); requirement.has_value())
        {
            info.level = static_cast<std::uint8_t>(std::min<std::uint16_t>(requirement->level, 255U));
        }
        info.range = spec->range == 0U ? kUnlimitedRange : static_cast<float>(spec->range);
        // A trait can turn the action into an area (Enhanced Flash II), as admission decodes it.
        std::uint8_t aoeType   = spec->aoeType;
        std::uint8_t aoeOrigin = spec->aoeTarget;
        if (spec->aoeOverride.has_value() && !spec->aoeOverride->onCombo &&
            (spec->aoeOverride->requiredTrait == 0U ||
             HasPlayerTrait(character, commandAcquisition_, spec->aoeOverride->requiredTrait)))
        {
            aoeType   = spec->aoeOverride->shape;
            aoeOrigin = spec->aoeOverride->origin;
        }
        info.aoeRadius   = aoeType != 0U ? static_cast<float>(spec->aoeRange) : 0.0F;
        info.aoeOnCaster = aoeOrigin == 1U;
        info.aoeFriendly = IsFriendlyAoe(*spec);
        info.statusId    = spec->statusId;
        info.comboStep   = spec->comboStep;
        info.comboNext1  = spec->comboId1;
        info.comboNext2  = spec->comboId2;
        info.sideMask    = NormalMobPositionMask(spec->positionBonus);
        info.procOnly    = spec->procRequirement != 0U;

        std::uint32_t mpCost = spec->mpCost;
        if (kind == trust::ActionKind::Spell)
        {
            info.castMillis = spec->castTimeMs != 0U ? spec->castTimeMs : kDefaultCastMillis;
            if (FindSpell(commandId) != nullptr && character.parameters.mainSkillLevel >= 1U && character.parameters.mainSkillLevel <= 50U)
            {
                mpCost = CalculateSpellCost(character.parameters.mainSkillLevel, spec->mpCost);
            }
        }
        else if (kind == trust::ActionKind::Ability)
        {
            if (spec->ownClassScaledMp && character.parameters.mainSkillLevel <= 50U)
            {
                mpCost = CalculateSpellCost(character.parameters.mainSkillLevel, spec->mpCost);
            }
        }
        else
        {
            if (spec->commandType == BattleCommandType::Range)
            {
                info.castMillis = spec->castTimeMs;
            }
            // The cost the registry omits is a full gauge; a combo follow-up costs nothing and is
            // handled by the brain through the combo fields.
            info.tpCost = static_cast<std::uint16_t>(std::min<std::uint32_t>(spec->tpCost != 0U ? spec->tpCost : 1000U, 0xFFFFU));
        }
        info.mpCost = static_cast<std::uint16_t>(std::min<std::uint32_t>(mpCost, 0xFFFFU));
        view.actions.push_back(info);
    }

    // The combo chain: the last combo action while its status and window hold. Admission checks
    // the same conditions against the wall clock.
    if (trust.lastBattleCommandId != 0U && nowMillis >= trust.lastBattleCommandAtMs &&
        nowMillis - trust.lastBattleCommandAtMs <= 12000U &&
        trust.statusEffects.HasActiveStatus(static_cast<std::uint32_t>(bahamut::StatusEffect::Combo), nowMillis))
    {
        const std::optional<BattleCommandSpec> last =
            battleCommandRegistry_.Lookup(static_cast<std::uint16_t>(trust.lastBattleCommandId));
        if (last.has_value() && last->comboStep > 0U)
        {
            view.comboFromActionId = trust.lastBattleCommandId;
        }
    }

    const BattleCommandStateMachine& machine = trust.activeBattleCommand;
    view.casting                             = machine.CurrentState() == BattleCommandState::Casting;
    view.busy                                = machine.IsExecuting() || machine.InResultFloor(nowMillis);
    view.moving                              = trust.moveState != 0U;
    view.raiseOffered                        = trust.pendingRaiseOffer.has_value();
    FillTrustFormation(trust, view, nowMillis);
    FillTrustEncounter(trust, view, nowMillis);
    if (const auto trusts = trustsByLeader_.find(trust.clientlessLeaderSessionId); trusts != trustsByLeader_.end())
    {
        const auto position = std::find(trusts->second.begin(), trusts->second.end(), trust.sessionId);
        view.summonRank     = static_cast<std::uint32_t>(std::distance(trusts->second.begin(), position));
    }
    return view;
}

void MapRuntime::ApplyTrustIntent(
    MapSession&          trust,
    const trust::Intent& intent,
    const std::uint64_t  nowMillis)
{
    const std::uint32_t trustId = trust.sessionId;
    switch (intent.kind)
    {
        case trust::IntentKind::None:
            return;
        case trust::IntentKind::UseAction:
            // A refusal costs nothing: the next think chooses again from fresh state.
            static_cast<void>(UseTrustAction(trustId, intent.actionId, intent.targetActorId, nowMillis));
            return;
        case trust::IntentKind::Engage:
        {
            // The draw engages the selected target. Both calls stamp the wall clock for the
            // first-swing delay.
            trust.currentTarget = intent.targetActorId;
            static_cast<void>(players_.UpdatePlayerTargetState(trust));
            EventRuntimeResult drawn = SetPlayerBattleMode(trustId, static_cast<std::uint16_t>(bahamut::Command::ActiveMode));
            if (drawn.Succeeded() && !drawn.clientSends.empty())
            {
                MirrorPeerVisibleSends(trustId, drawn.clientSends);
            }
            return;
        }
        case trust::IntentKind::Disengage:
        {
            EventRuntimeResult sheathed = DisengagePlayer(trustId);
            if (sheathed.Succeeded() && !sheathed.clientSends.empty())
            {
                MirrorPeerVisibleSends(trustId, sheathed.clientSends);
            }
            return;
        }
        case trust::IntentKind::AcceptRaise:
        {
            MapRuntimeResult accepted = ResolveConfirmationOffer(trustId, false, trust.pendingRaiseOffer->variation, 1U);
            if (!accepted.clientSends.empty())
            {
                MirrorPeerVisibleSends(trustId, accepted.clientSends);
            }
            return;
        }
        case trust::IntentKind::AutoRaise:
        {
            // In place, without the raise penalty, and no warp or database write. The revive
            // refills HP, so the 25% share is applied afterwards.
            MapPlayerReviveResult revived = ReviveSession(trust, true, false);
            if (!revived.Succeeded() || !trust.character.has_value())
            {
                return;
            }
            CharacterParameters& parameters = trust.character->parameters;
            parameters.hp                   = std::max<std::uint16_t>(1U, static_cast<std::uint16_t>(parameters.hpMax / kAutoRaiseHpDivisor));
            static_cast<void>(AppendActorStateAtQuicklyForAll(revived.clientSends, trust.character->id));
            if (!revived.clientSends.empty())
            {
                MirrorPeerVisibleSends(trustId, revived.clientSends);
            }
            return;
        }
        case trust::IntentKind::Warp:
            static_cast<void>(WarpTrustToLeader(trust, nowMillis));
            return;
    }
}

} // namespace bahamut::map
