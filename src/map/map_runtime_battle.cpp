#include "map_runtime.h"

#include "ability.h"
#include "actor/system_actor_spawn.h"
#include "ai/helpers/target_find.h"
#include "battle/battle_command_state_machine.h"
#include "battle/battle_command_target_policy.h"
#include "battle/battle_entity.h"
#include "battle/body_radius.h"
#include "battle/combat_status.h"
#include "battle/combo_presentation.h"
#include "battle/spell_interruption.h"
#include "battle/tp_gain.h"
#include "command/action_owner.h"
#include "data/combat_parameters.h"
#include "data/datasets/guildleves/dataset.h"
#include "data/enums/action.h"
#include "data/enums/class_name.h"
#include "data/enums/command.h"
#include "data/enums/modifier.h"
#include "data/enums/status_effect.h"
#include "data/loader.h"
#include "gathering/gathering_point.h"
#include "hash/murmur2.h"
#include "inventory/item_persistence.h"
#include "lua/lua_command.h"
#include "map_runtime_internal.h"
#include "map_runtime_inventory.h"
#include "map_runtime_movement.h"
#include "map_settings.h"
#include "parameter_data.h"
#include "protocol/game/c2s/0x0003_chat.h"
#include "protocol/game/c2s/0x00cd_set_target.h"
#include "protocol/game/s2c/0x00cf_move_actor_to_position.h"
#include "protocol/game/s2c/0x00d3_set_actor_target_animated.h"
#include "protocol/game/s2c/0x00de_reset_head.h"
#include "protocol/game/s2c/0x0134_set_actor_state.h"
#include "protocol/game/s2c/0x0137_set_actor_property.h"
#include "protocol/game/s2c/0x013c_command_result_x00.h"
#include "protocol/game/s2c/0x0144_set_actor_sub_stat.h"
#include "protocol/game/s2c/0x0195_set_enmity_indicator.h"
#include "protocol/game/s2c/command_results.h"
#include "protocol/sub_packet.h"
#include "spell.h"
#include "utils/charutils.h"
#include "utils/mobutils.h"
#include "weapon_skill.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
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
using runtime_detail::AppendWeaponStateFlushCompanions;
using runtime_detail::CastChantId;
using runtime_detail::GetCombatModifier;
using runtime_detail::kWeaponStateFlushAnimX01;
using runtime_detail::SpellCastChantId;

namespace
{

[[nodiscard]] std::optional<std::uint16_t> resolveCommandRefusalTextId(
    MapCastBattleCommandError error) noexcept;

inline constexpr std::uint16_t kWeaponSkillTpCostStub      = 1000U;
inline constexpr std::uint32_t kWeaponSkillAnimationIdStub = 0x10000000U;
inline constexpr std::uint32_t kAbilityAnimationIdStub     = 0x30000000U;
inline constexpr std::uint16_t kNotActiveTextId            = 32503U;
inline constexpr std::uint16_t kMissingTargetTextId        = 32511U;
inline constexpr std::uint16_t kCommandSlotBusyTextId      = 32535U;
inline constexpr std::uint16_t kRecastNotReadyTextId       = 32544U;
inline constexpr std::uint16_t kTargetTooCloseTextId       = 32538U;
inline constexpr std::uint16_t kTargetTooFarTextId         = 32539U;
inline constexpr std::uint16_t kTargetTooHighTextId        = 32540U;
inline constexpr std::uint16_t kTargetTooLowTextId         = 32541U;
// The client's null actor handle (xivl-decomp:docs/actor/status-wire-translation.md, Zero id).
inline constexpr std::uint32_t kNullActorHandle = 0xE0000000U;
// "The target is out of range." Retail sends it for a target in reach but behind [RCAP].
inline constexpr std::uint16_t kTargetNotInFrontTextId = 32537U;
inline constexpr std::uint16_t kInsufficientMpTextId   = 32545U;
inline constexpr std::uint16_t kInsufficientTpTextId   = 32546U;
// Refusal text for starting a cast while moving.
inline constexpr std::uint16_t kCasterMovingTextId = 30211U;
// "Unable to execute X. Conditions for use are not met."
inline constexpr std::uint16_t kTimingConditionNotMetTextId = 32556U;
// Retail clears a timing flag about 5 s after its trigger, yet a Phalanx landed
// 5.33 s after its block [RCAP]; the window is the next whole second [DESIGN].
// Using the command does not clear it.
inline constexpr std::uint64_t kTimingCommandWindowMs  = 6000U;
inline constexpr std::size_t   kTimingCommandFlagCount = 4U;

[[nodiscard]] std::optional<protocol::SubPacket> buildTimingCommandFlagPacket(
    const std::uint32_t actorId,
    const std::uint8_t  index,
    const bool          value)
{
    const std::string name =
        "charaWork.battleTemp.timingCommandFlag[" + std::to_string(index) + "]";
    const std::vector<protocol::map::SetActorPropertyValue> values = {
        protocol::map::MakeSetActorPropertyByte(hash::MurmurHash2(name), value ? 1U : 0U)
    };
    return protocol::map::BuildSetActorPropertyValuesPacket(
        actorId, "charaWork/timingCommand", values);
}

// A killing blow carries a "defeats" row on the dead target after its damage rows [RCAP].
inline constexpr std::uint16_t kDefeatTextId = 30116U;

// A part break rides the breaking weaponskill's own result: its damage row carries 30303
// instead of 30301/30302 and a 30112 "incapacitated" row follows, both with the part-name
// row as text parameter (party_battle_leve f2217/f2406, war_quest_update2 f362/f546).
inline constexpr std::uint16_t kPartBreakDamageTextId = 30303U;
inline constexpr std::uint16_t kPartBreakTextId       = 30112U;

struct PartBreakRow
{
    std::size_t   rowIndex      = 0U;
    std::uint32_t targetActorId = 0U;
    std::uint8_t  nameRow       = 0U;
};

// Retail's monster KO is 0x0134 main state Dead with sub state 3 [RCAP].
inline constexpr std::uint32_t kMobDeathSubState = 3U;

// The client applies a queued death at the next result's hit, so the 0x0134 goes ahead
// of the killing blow. The mob's own X00/X01 companions would play the death at once and
// lose the blow's animation, so they are dropped. A retail KO's burst moves as built.
[[nodiscard]] std::vector<protocol::SubPacket> takeMobDeathState(MapMobDamageResult& damage, std::uint32_t mobActorId)
{
    std::vector<protocol::SubPacket> taken;
    if (!damage.deathStateIndex.has_value())
    {
        return taken;
    }
    constexpr std::size_t kTrioSize = 3U;
    const std::size_t     index     = *damage.deathStateIndex;
    const std::size_t     count     = damage.retailKo ? damage.deathStateCount : kTrioSize;
    damage.deathStateIndex.reset();
    if (index + count > damage.clientSends.size())
    {
        return taken;
    }
    const auto first = damage.clientSends.begin() + static_cast<std::ptrdiff_t>(index);
    const auto last  = first + static_cast<std::ptrdiff_t>(count);
    if (damage.retailKo)
    {
        taken.assign(std::make_move_iterator(first), std::make_move_iterator(last));
        damage.clientSends.erase(first, last);
        return taken;
    }
    damage.clientSends.erase(first, last);
    if (std::optional<protocol::SubPacket> state =
            protocol::map::BuildSetActorStatePacket(mobActorId, protocol::map::kSetActorStateDead, kMobDeathSubState))
    {
        taken.push_back(std::move(*state));
    }
    return taken;
}

[[nodiscard]] protocol::map::CommandResult defeatRow(std::uint32_t targetActorId)
{
    protocol::map::CommandResult row;
    row.targetId          = targetActorId;
    row.worldMasterTextId = kDefeatTextId;
    row.hitNum            = 1;
    return row;
}

inline constexpr std::uint64_t kFallbackPlayerAutoAttackDelayMs = 3000U;

// A hit beyond the weapon's base frequency, such as Spinning Heel's
// kick, earns half the swing TP.
inline constexpr double kExtraHitTpScale = 0.5;

// Cure enmity is 0.6 per HP restored and is split evenly across the mobs in
// the fight; overcure adds nothing. Antagonize scales it through enmityScale.
// xivl-captures:studies/bluegartr-stat-tests/derived/enmity.csv:26
// xivl-captures:studies/bluegartr-stat-tests/derived/enmity.csv:12
inline constexpr double kHealEnmityPerHp = 0.6;

// Elusive Jump is only described as an enmity-down back-jump, with no measured
// distance, so the distance is a [DESIGN] estimate.
// xivl-captures:studies/elemen-battle-actions/derived/battle-actions.csv:100
inline constexpr std::uint32_t kElusiveJumpCommandId = 27267U;
inline constexpr double        kElusiveJumpDistance  = 10.0;

std::vector<std::uint32_t> engagedMobs(
    const MobRegistry& mobs, const std::uint32_t healerActorId, const std::uint32_t recipientActorId, const CharacterPosition* center = nullptr)
{
    std::vector<std::uint32_t> engaged;
    for (const std::uint32_t mobId : mobs.MobIds())
    {
        const MobState* mob = mobs.Get(mobId);
        if (mob != nullptr && mob->hp > 0U && !mob->IsKO() &&
            (mob->enmity.EnmityForEntity(healerActorId).has_value() ||
             mob->enmity.EnmityForEntity(recipientActorId).has_value()) &&
            (center == nullptr || std::hypot(mob->position.x - center->x,
                                             mob->position.y - center->y,
                                             mob->position.z - center->z) <= 50.0))
        {
            engaged.push_back(mobId);
        }
    }
    return engaged;
}

void addHealEnmity(
    MobRegistry&        mobs,
    const std::uint32_t healerActorId,
    const std::uint32_t recipientActorId,
    const std::uint32_t healedHp,
    const double        enmityScale)
{
    if (healedHp == 0U)
    {
        return;
    }
    // A mob is in the fight when its enmity list holds the healer or the
    // recipient.
    const auto engaged = engagedMobs(mobs, healerActorId, recipientActorId);
    if (engaged.empty())
    {
        return;
    }
    const double share = kHealEnmityPerHp * enmityScale * static_cast<double>(healedHp) /
                         static_cast<double>(engaged.size());
    for (const std::uint32_t mobId : engaged)
    {
        mobs.GetOrCreate(mobId).enmity.AddEnmity(healerActorId, share);
    }
}

// Lowers the player's enmity on every living mob in their scope that tracks them.
void reducePlayerEnmityOnTrackingMobs(
    MobRegistry& mobs, const MapSessionContainer& sessions, const MapSession& player, const std::uint32_t amount)
{
    if (!player.character)
    {
        return;
    }
    const std::uint32_t playerId = player.character->id;
    for (const std::uint32_t mobId : mobs.MobIds())
    {
        const MobState* mob = mobs.Get(mobId);
        if (mob->hp > 0U && !mob->IsKO() && mob->enmity.EnmityForEntity(playerId).has_value() &&
            PlayerSharesMobScope(player, *mob, sessions))
        {
            mobs.GetOrCreate(mobId).enmity.ReduceEnmity(playerId, amount);
        }
    }
}

// A bow auto-attack beyond melee reach plays Light Shot's shot motion
// (actions 27259). No retail capture shows a bow auto [DESIGN].
inline constexpr std::uint32_t kBowShotAutoAttackAnimationId = 0x11001000U;
inline constexpr std::uint32_t kBowItemIdBand                = 407U;

struct PlayerAutoAttackWeaponData
{
    std::uint64_t delayMs     = kFallbackPlayerAutoAttackDelayMs;
    std::uint16_t damagePower = 0U;
    // Bow ammunition damage; only a player weaponskill adds it.
    std::uint16_t ammoDamagePower = 0U;
    double        baseRange       = battle::kAutoAttackDefaultReach;
    bool          isRanged        = false;
    bool          isBow           = false;
    std::uint16_t frequency       = 1U;
};

template <typename ItemLookup>
[[nodiscard]] PlayerAutoAttackWeaponData lookupPlayerAutoAttackWeapon(
    const MapSession& session,
    const ItemLookup& findItem)
{
    if (!session.character.has_value())
    {
        return {};
    }

    const CharacterEquipmentEntry* mainHand = nullptr;
    for (const CharacterEquipmentEntry& entry : session.character->activeEquipment.entries)
    {
        if (entry.equipSlot == 0U)
        {
            mainHand = &entry;
            break;
        }
    }
    if (mainHand == nullptr || mainHand->serverItemId == 0U)
    {
        return {};
    }

    const CharacterInventoryItem* ownedItem = nullptr;
    for (const CharacterItemPackage& itemPackage : session.character->itemPackages)
    {
        if (itemPackage.packageId != kCharacterItemPackageNormal)
        {
            continue;
        }

        const auto found = std::find_if(
            itemPackage.items.begin(),
            itemPackage.items.end(),
            [mainHand](const CharacterInventoryItem& item)
            {
                return item.serverItemId == mainHand->serverItemId;
            });
        if (found != itemPackage.items.end())
        {
            ownedItem = &*found;
        }
        break;
    }
    if (ownedItem == nullptr)
    {
        return {};
    }

    const std::optional<MapLuaItemEntry> item = findItem(ownedItem->itemId);
    if (!item.has_value())
    {
        return {};
    }

    PlayerAutoAttackWeaponData result;
    result.delayMs         = item->damageIntervalMs == 0U ? kFallbackPlayerAutoAttackDelayMs
                                                          : item->damageIntervalMs;
    result.damagePower     = item->weaponDamagePower;
    result.ammoDamagePower = item->ammoVirtualDamagePower;
    result.frequency       = std::max<std::uint16_t>(1U, item->weaponFrequency);
    result.isBow           = item->itemId / 10000U == kBowItemIdBand;
    for (const battle::AutoAttackReachCategory& category : battle::kAutoAttackReachCategories)
    {
        if (item->itemId >= category.rangeStart &&
            item->itemId - category.rangeStart < category.rangeWidth)
        {
            result.baseRange = category.reach;
            result.isRanged  = category.ranged;
            break;
        }
    }
    if (result.isRanged &&
        FindDefenderStatus(session.statusEffects, static_cast<std::uint32_t>(bahamut::StatusEffect::Farshot)) != nullptr)
    {
        result.baseRange = battle::kAutoAttackFarshotReach;
    }
    return result;
}

[[nodiscard]] PlayerAutoAttackWeaponData playerAutoAttackWeapon(
    const MapSession& session, const IMapLuaRuntime* luaRuntime)
{
    if (luaRuntime == nullptr)
    {
        return {};
    }
    return lookupPlayerAutoAttackWeapon(session, [luaRuntime](const std::uint32_t itemId)
                                        {
                                            return luaRuntime->FindItemData(itemId);
                                        });
}

[[nodiscard]] std::optional<ManualShotEquipment> prepareManualShotEquipment(
    const CharacterCore& character, const IMapLuaRuntime* luaRuntime)
{
    if (luaRuntime == nullptr || character.parameters.mainSkill != ClassId::Arc)
    {
        return std::nullopt;
    }
    const CharacterItemPackage* normal = nullptr;
    for (const CharacterItemPackage& package : character.itemPackages)
    {
        if (package.packageId == kCharacterItemPackageNormal)
        {
            normal = &package;
            break;
        }
    }
    if (normal == nullptr)
    {
        return std::nullopt;
    }
    ManualShotEquipment pending;
    for (const std::uint16_t slot : { std::uint16_t{ 0 }, std::uint16_t{ 5 } })
    {
        const auto link = std::find_if(character.activeEquipment.entries.begin(),
                                       character.activeEquipment.entries.end(),
                                       [slot](const CharacterEquipmentEntry& entry)
                                       {
                                           return entry.equipSlot == slot;
                                       });
        if (link == character.activeEquipment.entries.end() || link->serverItemId == 0)
        {
            return std::nullopt;
        }
        const auto item = std::find_if(normal->items.begin(), normal->items.end(), [&link](const CharacterInventoryItem& owned)
                                       {
                                           return owned.serverItemId == link->serverItemId;
                                       });
        if (item == normal->items.end() || item->itemId != link->itemId ||
            item->quantity == 0 || item->quality == 0)
        {
            return std::nullopt;
        }
        const auto data = luaRuntime->FindItemData(item->itemId);
        if (!data.has_value() || data->mainSkill != static_cast<std::uint8_t>(ClassId::Arc) ||
            !IsItemCompatibleWithEquipmentSlot(slot, *data) ||
            !IsItemCompatibleWithClassJob(character, character.parameters.mainSkill, character.currentJob, *data))
        {
            return std::nullopt;
        }
        if (slot == 0)
        {
            pending.bowInstanceId = item->serverItemId;
        }
        else
        {
            pending.arrowInstanceId = item->serverItemId;
            pending.arrowItemId     = item->itemId;
            pending.arrowQuality    = item->quality;
        }
    }
    return pending;
}

} // namespace

void MapRuntime::SetTimingCommandFlag(
    MapSession&             session,
    const TimingCommandFlag flag,
    const std::uint64_t     nowMillis)
{
    const auto index = static_cast<std::uint8_t>(flag);
    if (!session.character.has_value() || index >= kTimingCommandFlagCount)
    {
        return;
    }
    std::uint64_t& expiresAt = session.timingCommandExpiresAtMs[index];
    const bool     wasSet    = expiresAt != 0U;
    // A repeat trigger restarts the window.
    expiresAt = nowMillis + kTimingCommandWindowMs;
    if (wasSet)
    {
        return;
    }
    if (std::optional<protocol::SubPacket> packet =
            buildTimingCommandFlagPacket(session.character->id, index, true);
        packet.has_value())
    {
        std::vector<protocol::SubPacket> sends;
        sends.push_back(std::move(*packet));
        AppendPendingSessionSends(session.sessionId, std::move(sends));
    }
}

void MapRuntime::ExpireTimingCommandFlags(MapSession& session, const std::uint64_t nowMillis)
{
    if (!session.character.has_value())
    {
        return;
    }
    std::vector<protocol::SubPacket> sends;
    for (std::uint8_t index = 0U; index < kTimingCommandFlagCount; ++index)
    {
        std::uint64_t& expiresAt = session.timingCommandExpiresAtMs[index];
        if (expiresAt == 0U || nowMillis < expiresAt)
        {
            continue;
        }
        expiresAt = 0U;
        if (std::optional<protocol::SubPacket> packet =
                buildTimingCommandFlagPacket(session.character->id, index, false);
            packet.has_value())
        {
            sends.push_back(std::move(*packet));
        }
    }
    AppendPendingSessionSends(session.sessionId, std::move(sends));
}

std::uint64_t PlayerWeaponAttackDelay(const MapSession& session, const IMapLuaRuntime* luaRuntime)
{
    return playerAutoAttackWeapon(session, luaRuntime).delayMs;
}

std::uint64_t PlayerWeaponAttackDelay(const MapSession& session, std::span<const MapLuaItemEntry> items)
{
    return lookupPlayerAutoAttackWeapon(session, [items](const std::uint32_t itemId) -> std::optional<MapLuaItemEntry>
                                        {
                                            const auto item = std::find_if(items.begin(), items.end(), [itemId](const MapLuaItemEntry& entry)
                                                                           {
                                                                               return entry.itemId == itemId;
                                                                           });
                                            return item == items.end() ? std::nullopt : std::optional<MapLuaItemEntry>(*item);
                                        })
        .delayMs;
}

namespace
{

// A packet addressed to another session leaves `sends` and goes to that
// session's queue through `append`. Untargeted and self-addressed packets stay.
template <typename Append>
void RouteAddressedSends(std::vector<protocol::SubPacket>& sends, const std::uint32_t sessionId, Append&& append)
{
    for (auto packet = sends.begin(); packet != sends.end();)
    {
        const std::uint32_t recipient = packet->header.targetId;
        if (recipient == 0U || recipient == sessionId)
        {
            ++packet;
            continue;
        }
        std::vector<protocol::SubPacket> addressed;
        addressed.push_back(std::move(*packet));
        append(recipient, std::move(addressed));
        packet = sends.erase(packet);
    }
}

} // namespace

void MapRuntime::TickBattleCommands(const std::uint64_t nowMillis)
{
    for (std::uint32_t sessionId : sessions_.SessionIds())
    {
        if (MapSession* session = sessions_.GetSession(sessionId); session != nullptr)
        {
            ExpireTimingCommandFlags(*session, nowMillis);
        }
        MapBattleCommandTickResult tick = TickBattleCommandsAt(sessionId, nowMillis);
        RouteAddressedSends(tick.clientSends, sessionId, [this](std::uint32_t recipient, std::vector<protocol::SubPacket>&& sends)
                            {
                                AppendPendingSessionSends(recipient, std::move(sends));
                            });
        if (!tick.clientSends.empty())
        {
            MirrorPeerVisibleSends(sessionId, tick.clientSends);
            AppendPendingSessionSends(sessionId, std::move(tick.clientSends));
        }
        for (auto& targeted : tick.crossSessionSends)
        {
            if (!targeted.second.empty())
            {
                AppendPendingSessionSends(targeted.first, std::move(targeted.second));
            }
        }
    }
}

namespace
{

// main_target 31 marks self buffs. Enemy commands use 768.
inline constexpr std::uint16_t kSelfBuffMainTarget = 31U;
// A combo follow-up must land within 12 s of the step before it.
inline constexpr std::uint64_t kComboWindowMs = 12000U;

[[nodiscard]] bool isSelfBuffCommand(const BattleCommandSpec& spec) noexcept
{
    return spec.statusId != 0U && spec.mainTarget == kSelfBuffMainTarget;
}

// Only weaponskills, ranged skills and spells open, continue or break a combo.
// Abilities and items leave the chain alone.
[[nodiscard]] bool updatesComboChain(const BattleCommandType type) noexcept
{
    return type == BattleCommandType::WeaponSkill || type == BattleCommandType::Range ||
           type == BattleCommandType::Magic;
}

// A command continues the chain while the Combo status is held, the last
// weaponskill, ranged skill or spell names it as a follow-up and it resolves
// within the combo window.
[[nodiscard]] bool isComboFollowUp(
    const BattleCommandRegistry& registry,
    const MapSession&            session,
    const std::uint32_t          commandId,
    const std::uint64_t          nowMs)
{
    const StatusEffect* chain =
        FindDefenderStatus(session.statusEffects, static_cast<std::uint32_t>(bahamut::StatusEffect::Combo));
    if (session.lastBattleCommandId == 0U || chain == nullptr || chain->IsExpired(nowMs))
    {
        return false;
    }
    const std::optional<BattleCommandSpec> lastSpec =
        registry.Lookup(static_cast<std::uint16_t>(session.lastBattleCommandId));
    return lastSpec.has_value() && lastSpec->comboStep > 0 &&
           nowMs >= session.lastBattleCommandAtMs &&
           nowMs - session.lastBattleCommandAtMs <= kComboWindowMs &&
           (lastSpec->comboId1 == commandId || lastSpec->comboId2 == commandId);
}

[[nodiscard]] bool holdsPresenceOfMind(const StatusEffectContainer& effects, const std::uint64_t nowMs)
{
    const StatusEffect* effect =
        FindDefenderStatus(effects, static_cast<std::uint32_t>(bahamut::StatusEffect::PresenceOfMind2));
    return effect != nullptr && !effect->IsExpired(nowMs);
}

[[nodiscard]] bool holdsSacredPrism(const StatusEffectContainer& effects, const std::uint64_t nowMs)
{
    const StatusEffect* effect =
        FindDefenderStatus(effects, static_cast<std::uint32_t>(bahamut::StatusEffect::SacredPrism));
    return effect != nullptr && !effect->IsExpired(nowMs);
}

constexpr double kResonanceRangeScale = 1.25;

// Resonance stretches the range and range height of the holder's next spell.
[[nodiscard]] double resonanceRangeFactor(
    const StatusEffectContainer& effects, const BattleCommandType type, const std::uint64_t nowMs)
{
    const StatusEffect* effect =
        FindDefenderStatus(effects, static_cast<std::uint32_t>(bahamut::StatusEffect::Resonance2));
    return type == BattleCommandType::Magic && effect != nullptr && !effect->IsExpired(nowMs)
               ? kResonanceRangeScale
               : 1.0;
}

// Sacred Prism turns the spells that declare area conversion into an area around their target.
[[nodiscard]] bool sacredPrismApplies(const MapSession& caster, const BattleCommandSpec& spec, const std::uint64_t nowMs)
{
    return spec.areaConversion && holdsSacredPrism(caster.statusEffects, nowMs);
}

constexpr std::uint32_t kSacredPrismRadius = 15U;

constexpr std::uint16_t kCureCommandId = 27346U;
constexpr std::uint16_t kCuraCommandId = 27347U;

constexpr double        kDivineVeilRadius          = 8.0;
constexpr std::uint64_t kDivineRegenMagnitude      = 85U;
constexpr std::uint64_t kDivineRegenMagnitudeTier2 = 113U;
constexpr std::uint32_t kDivineRegenSeconds        = 30U;
constexpr std::uint32_t kDivineRegenTickSeconds    = 3U;

constexpr std::uint8_t kHealActionType        = 3U;
constexpr std::uint8_t kAttackSpellActionType = 2U;

// The held status in kMpRules cuts an attack spell's MP and returns a share of its damage.
struct LiveMpRule
{
    const StatusEffect*          effect = nullptr;
    const bahamut::StatusMpRule* rule   = nullptr;
};

[[nodiscard]] LiveMpRule findLiveMpRule(const StatusEffectContainer& effects, const std::uint64_t nowMs)
{
    for (const bahamut::StatusMpRule& rule : bahamut::kMpRules)
    {
        const StatusEffect* effect = FindDefenderStatus(effects, rule.id);
        if (effect != nullptr && !effect->IsExpired(nowMs))
        {
            return { effect, &rule };
        }
    }
    return {};
}

// A combo follow-up costs no TP; an ineligible skill pays in full.
[[nodiscard]] std::uint32_t weaponSkillTpCost(const BattleCommandSpec& spec, const bool comboFollowUp) noexcept
{
    if (comboFollowUp)
    {
        return 0U;
    }
    return spec.tpCost != 0U ? spec.tpCost : kWeaponSkillTpCostStub;
}

// The primary target occupies one of the eight area slots.
std::vector<std::uint32_t> collectAoeTargets(
    const MapSessionContainer&  sessions,
    const MobRegistry&          mobs,
    std::uint32_t               casterActorId,
    std::uint32_t               primaryTargetId,
    const BattleCommandSpec&    spec,
    bool                        friendly,
    const BattleCommandRequest* request   = nullptr,
    const MapPartyState*        partyOnly = nullptr)
{
    constexpr std::size_t      kMaxAoeTargets = 8;
    std::vector<std::uint32_t> ids;
    ids.push_back(primaryTargetId);
    if (spec.aoeType == 0U || spec.aoeRange == 0U)
    {
        return ids;
    }
    const TargetFilter filter{
        friendly ? TargetRelation::Friendly : TargetRelation::Hostile,
        TargetLife::Alive,
    };
    const TargetFind         find(sessions, mobs, casterActorId);
    std::vector<ActorHandle> found;
    // Prefer the queue-time telegraph snapshot: the locked target may have
    // moved while the command cast. Fall back to live positions when the
    // request carries no snapshot (tests, mob skills).
    const bool        hasSnapshot = request != nullptr && request->hasAoeOrigin;
    CharacterPosition snapshot{};
    if (hasSnapshot)
    {
        snapshot.x        = request->aoeOriginX;
        snapshot.y        = request->aoeOriginY;
        snapshot.z        = request->aoeOriginZ;
        snapshot.rotation = request->aoeOriginFacing;
    }
    else
    {
        const std::uint32_t centerId = spec.aoeTarget == 1U ? casterActorId : primaryTargetId;
        if (const auto* mob = mobs.Get(centerId))
        {
            snapshot = mob->position;
        }
        else if (const auto* player = sessions.FindSessionByCharacterId(centerId); player && player->character)
        {
            snapshot = player->character->position;
        }
    }
    if (spec.aoeType == 2U && spec.aoeConeAngle > 0.0F)
    {
        const double angle  = static_cast<double>(spec.aoeConeAngle) * kPi;
        const double height = battle::HeightBand(spec.rangeHeight);
        if (hasSnapshot)
        {
            found = find.FindWithinConeAtPosition(
                snapshot, request->aoeOriginFacing, TargetContext::Zone, static_cast<double>(spec.aoeRange), angle, height, filter);
        }
        else
        {
            found = find.FindWithinCone(
                primaryTargetId, TargetContext::Zone, static_cast<double>(spec.aoeRange), angle, height, filter);
        }
    }
    else if (spec.aoeType == 3U)
    {
        snapshot.rotation += spec.aoeRotateAngle * kPi;
        found = find.FindWithinBoxAtPosition(snapshot, TargetContext::Zone, spec.aoeMinRange, spec.aoeRange, spec.rangeWidth, spec.rangeHeight, filter);
    }
    else
    {
        if (hasSnapshot)
        {
            found = find.FindWithinAreaAtPosition(
                snapshot, TargetContext::Zone, static_cast<double>(spec.aoeRange), filter, battle::HeightBand(spec.rangeHeight));
        }
        else
        {
            const TargetOrigin origin =
                spec.aoeTarget == 1U ? TargetOrigin::Caster : TargetOrigin::Target;
            found = find.FindWithinArea(
                primaryTargetId, TargetContext::Zone, origin, static_cast<double>(spec.aoeRange), filter, battle::HeightBand(spec.rangeHeight));
        }
    }
    std::erase_if(found, [primaryTargetId](const ActorHandle& target)
                  {
                      return target.actorId == primaryTargetId;
                  });
    if (partyOnly != nullptr)
    {
        // Filter before the slot cap so bystanders and allied battle NPCs
        // listed in the party cannot crowd out player members.
        std::erase_if(found, [partyOnly](const ActorHandle& target)
                      {
                          return target.kind != TargetKind::Player ||
                                 std::find(partyOnly->memberActorIds.begin(), partyOnly->memberActorIds.end(), target.actorId) ==
                                     partyOnly->memberActorIds.end();
                      });
    }
    find.LimitAreaTargets(found, snapshot, primaryTargetId);
    // A self-centred hostile area retargets to the caster, which is only the
    // area origin and never one of the enemies it hits.
    if (!friendly && primaryTargetId == casterActorId)
    {
        ids.clear();
    }
    for (const ActorHandle& handle : found)
    {
        if (ids.size() >= kMaxAoeTargets)
        {
            break;
        }
        if (std::find(ids.begin(), ids.end(), handle.actorId) == ids.end())
        {
            ids.push_back(handle.actorId);
        }
    }
    return ids;
}

struct EffectiveAoe
{
    BattleCommandSpec    spec;
    bool                 friendly;
    const MapPartyState* partyOnly;
    // False when resolution reads live positions: a caster-centered instant
    // area follows the caster rather than a queue-time origin.
    bool snapshotAtQueue = true;
};

// Conditional geometry is decoded with the action row before target enumeration.
[[nodiscard]] EffectiveAoe resolveEffectiveAoe(
    const BattleCommandSpec&  spec,
    const bool                friendlyAoE,
    const MapSession&         caster,
    const bool                isCombo,
    const std::uint64_t       nowMs,
    const CommandAcquisition& acquisition)
{
    EffectiveAoe aoe{ spec, friendlyAoE, nullptr };
    const auto   hasTrait = [&caster, &acquisition](const std::uint32_t traitId)
    {
        return caster.character.has_value() && HasPlayerTrait(*caster.character, acquisition, traitId);
    };
    if (sacredPrismApplies(caster, spec, nowMs))
    {
        aoe.spec.aoeType   = 1U;
        aoe.spec.aoeTarget = 0U;
        aoe.spec.aoeRange  = kSacredPrismRadius;
        aoe.friendly       = true;
    }
    else if (spec.aoeOverride)
    {
        const auto& rule = *spec.aoeOverride;
        if ((rule.requiredTrait == 0U || hasTrait(rule.requiredTrait)) && (!rule.onCombo || isCombo))
        {
            aoe.spec.aoeType    = rule.shape;
            aoe.spec.aoeTarget  = rule.origin;
            aoe.snapshotAtQueue = rule.snapshotAtQueue;
            if (rule.audience == BattleAoeTargetContext::Party)
            {
                aoe.friendly = true;
                if (caster.currentParty.has_value())
                {
                    aoe.partyOnly = &*caster.currentParty;
                }
                else
                {
                    aoe.spec.aoeType = 0U;
                }
            }
        }
    }
    // Party-only friendly areas (songs, Curaga) skip players outside the party.
    if (aoe.friendly && aoe.partyOnly == nullptr && aoe.spec.aoeType != 0U &&
        (spec.validTarget & kValidTargetPartyOnly) != 0U)
    {
        if (caster.currentParty.has_value())
        {
            aoe.partyOnly = &*caster.currentParty;
        }
        else
        {
            aoe.spec.aoeType = 0U;
        }
    }
    return aoe;
}

} // namespace

// Job magic/healing output scaling (Battle System Adjustment knobs).
// WHM/BLM damage mults key off the worn soul (currentJob); other jobs read
// 1.0. Heals scale only for WHM. Negative or NaN reads as 1.0.
[[nodiscard]] std::uint16_t ScaleMagicRowAmount(
    std::uint16_t amount, bool isHeal, ClassId job) noexcept
{
    const MapSettings& settings = ActiveMapSettings();
    double             mult     = 1.0;
    if (isHeal)
    {
        if (job == ClassId::Whm)
        {
            mult = settings.whmHealingMult;
        }
    }
    else if (job == ClassId::Whm)
    {
        mult = settings.whmMagicDamageMult;
    }
    else if (job == ClassId::Blm)
    {
        mult = settings.blmMagicDamageMult;
    }
    if (!(mult >= 0.0))
    {
        mult = 1.0;
    }
    return static_cast<std::uint16_t>(
        std::min<double>(static_cast<double>(amount) * mult, static_cast<double>(kMaxBattleAmount)));
}

namespace
{

bool isOwnClassAbilityAvailable(const CharacterCore& character, const CommandAcquisition& acquisition, const std::uint32_t commandId)
{
    const Ability* ability = FindAbility(commandId);
    return ability != nullptr && character.parameters.mainSkill == ClassIdFromValue(ability->classId) &&
           character.parameters.mainSkillLevel >= ability->level && character.parameters.mainSkillLevel <= 50U &&
           character.classLevels.GetLevelForClassId(ClassIdFromValue(ability->classId)).value_or(0) >= ability->level &&
           IsActionAcquired(character, acquisition, commandId);
}

// Spells run sheathed, and so do abilities aimed at the caster or a friend;
// hostile abilities, weaponskills and ranged shots need the weapon drawn.
bool runsInPassiveMode(const BattleCommandSpec& spec)
{
    return spec.commandType == BattleCommandType::Magic ||
           (spec.commandType == BattleCommandType::Ability &&
            ResolveBattleCommandTargetPolicy(spec) != BattleCommandTargetPolicy::HostileAlive);
}

} // namespace

double MapRuntime::ActorBodyRadius(const std::uint32_t actorId) const
{
    if (const MobState* mob = mobs_.Get(actorId); mob != nullptr)
    {
        return battle::BodyRadius(*mob);
    }
    if (const MapSession* session = sessions_.FindSessionByCharacterId(actorId);
        session != nullptr)
    {
        return battle::BodyRadius(*session);
    }
    return battle::kDefaultBodyRadius;
}

double MapRuntime::BattleCommandRangeGap(
    const std::uint32_t      sourceActorId,
    const CharacterPosition& sourcePosition,
    const std::uint32_t      targetActorId,
    const CharacterPosition& targetPosition) const
{
    // A self-targeted command measures from the caster's own centre.
    if (sourceActorId == targetActorId)
    {
        return 0.0;
    }
    return battle::SurfaceGap(
        sourcePosition, ActorBodyRadius(sourceActorId), targetPosition, ActorBodyRadius(targetActorId));
}

bool MapRuntime::ItemUseTargetInRange(const MapSession& source, const MapSession& target) const
{
    // xivl-client-data:derived/command_battle_params.csv row 21007 (Use Item): range 15, no height value.
    return BattleCommandRangeGap(
               source.ActorId(), source.character->position, target.ActorId(), target.character->position) <= 15.0;
}

bool MapRuntime::FinalizeInRange(
    const BattleCommandRequest& request, const BattleCommandSpec& spec, const CharacterCore& caster) const
{
    if (spec.range == 0U || request.targetActorId == request.sourceActorId)
    {
        return true;
    }
    const CharacterPosition* target = nullptr;
    if (const MobState* mob = mobs_.Get(request.targetActorId); mob != nullptr)
    {
        target = &mob->position;
    }
    else if (const MapSession* session = sessions_.FindSessionByCharacterId(request.targetActorId);
             session != nullptr && session->character.has_value())
    {
        target = &session->character->position;
    }
    if (target == nullptr)
    {
        return false;
    }
    double factor = 1.0;
    if (const MapSession* holder = sessions_.FindSessionByCharacterId(request.sourceActorId); holder != nullptr)
    {
        factor = resonanceRangeFactor(holder->statusEffects, request.commandType, CurrentMillisecondsUtc());
    }
    const double gap =
        BattleCommandRangeGap(request.sourceActorId, caster.position, request.targetActorId, *target);
    return gap <= static_cast<double>(spec.range) * factor &&
           (spec.minRange == 0U || gap >= static_cast<double>(spec.minRange)) &&
           std::abs(target->y - caster.position.y) <= static_cast<double>(spec.rangeHeight) * factor / 2.0;
}

bool MapRuntime::CanFinalizeBattleCommand(
    const std::uint32_t sessionId, const BattleCommandRequest& request) const
{
    const MapSession* session = sessions_.GetSession(sessionId);
    if (session == nullptr || !session->character.has_value() ||
        session->playerState != PlayerLifeState::Normal ||
        (!request.effectiveMpQuote.has_value() && !request.nominalTpQuote.has_value() && !request.manualShotEquipment.has_value() && !request.additionalAction) ||
        !request.validCasterHandle.has_value() ||
        !request.validTargetHandle.has_value())
    {
        return false;
    }
    if (request.manualShotEquipment && !AirshipInventoryReady(*session))
    {
        return false;
    }
    const CharacterCore& caster = *session->character;
    // Presence keeps a selected own-class command bound even after its class or level changes.
    if (request.commandType == BattleCommandType::Ability && request.effectiveMpQuote.has_value())
    {
        const auto ownClassSpec = battleCommandRegistry_.Lookup(static_cast<std::uint16_t>(request.commandId));
        if (ownClassSpec.has_value() && ownClassSpec->ownClassScaledMp &&
            !isOwnClassAbilityAvailable(caster, commandAcquisition_, request.commandId))
        {
            return false;
        }
    }
    if (request.additionalAction &&
        (request.commandType == BattleCommandType::WeaponSkill || request.commandType == BattleCommandType::Range))
    {
        const auto spec = battleCommandRegistry_.Lookup(static_cast<std::uint16_t>(request.commandId));
        if (!spec.has_value() || caster.parameters.tp < weaponSkillTpCost(*spec, request.isCombo))
        {
            return false;
        }
    }
    if (request.manualShotEquipment.has_value())
    {
        if (prepareManualShotEquipment(caster, luaRuntime_) != request.manualShotEquipment)
        {
            return false;
        }
        const auto spec = battleCommandRegistry_.Lookup(static_cast<std::uint16_t>(request.commandId));
        if (!spec.has_value() || (request.commandType == BattleCommandType::WeaponSkill &&
                                  caster.parameters.tp < weaponSkillTpCost(*spec, request.isCombo)))
        {
            return false;
        }
        if (mobs_.Get(request.targetActorId) == nullptr || !FinalizeInRange(request, *spec, caster))
        {
            return false;
        }
    }
    // A spell is measured again when its cast completes: the target may have
    // left range while it charged.
    else if (request.commandType == BattleCommandType::Magic)
    {
        const auto spec = battleCommandRegistry_.Lookup(static_cast<std::uint16_t>(request.commandId));
        if (!spec.has_value() || !FinalizeInRange(request, *spec, caster))
        {
            return false;
        }
    }
    const TargetFind find(sessions_, mobs_, request.sourceActorId);
    const auto       commandSpec = battleCommandRegistry_.Lookup(static_cast<std::uint16_t>(request.commandId));
    return CanUseAdditionalAction(caster, commandAcquisition_, request.commandId) &&
           (caster.actorState == protocol::map::kSetActorStateActive ||
            (commandSpec.has_value() && caster.actorState == protocol::map::kSetActorStatePassive &&
             runsInPassiveMode(*commandSpec))) &&
           caster.parameters.mainSkill == ClassIdFromValue(request.validClass) &&
           caster.parameters.mainSkillLevel == request.validLevel &&
           caster.currentJob == ClassIdFromValue(request.validJob) && session->zoneId == request.validZone &&
           session->currentContentGroupId == request.validContentGroup &&
           caster.currentContentInstanceId == request.validContentInstance &&
           caster.currentPrivateArea == request.validPrivateArea &&
           caster.currentPrivateAreaType == request.validPrivateAreaType &&
           caster.parameters.mp >= request.effectiveMpQuote.value_or(0) &&
           caster.parameters.tp >= request.nominalTpQuote.value_or(0) &&
           find.IsValidTarget(*request.validCasterHandle, { TargetRelation::Self, TargetLife::Alive }) &&
           find.IsValidTarget(*request.validTargetHandle, request.validTargetFilter);
}

namespace
{

// A supported callback that failed, or still holds a coroutine, never
// completed. Release a retained ID once through the runtime that issued it.
[[nodiscard]] bool rejectIncompleteBattleCallback(IMapLuaRuntime& runtime, const MapLuaRuntimeStatus& status)
{
    if (status.Succeeded() && status.eventCoroutineId == 0U)
    {
        return false;
    }
    if (status.eventCoroutineId != 0U)
    {
        runtime.ReleaseCoroutine(status.eventCoroutineId);
    }
    return true;
}

} // namespace

[[nodiscard]] bool IsNonCombatCommandId(std::uint32_t commandId)
{
    return !IsPlayerBattleAction(commandId);
}

bool MapRuntime::ApplyLuaPlayerResetRecasts(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    const auto echo = [&](const std::uint32_t messageType, const std::string& text)
    {
        if (!AppendCommandEcho(status.characterId, messageType, "[resetrecast] ", text, result.clientSends))
        {
            result.error = MapRuntimeError::PacketBuildFailed;
            return false;
        }
        return true;
    };

    MapSession* target = sessions_.FindSessionByCharacterId(action.actorId);
    if (target == nullptr || target->isClientless)
    {
        return echo(protocol::map::kMessageTypeSystemError, "That player is not on this map process.");
    }

    CharacterCore& character = *target->character;
    // Save first: a failed save leaves memory and the client untouched.
    if (!ClearCharacterHotbarRecasts(character.id).Succeeded())
    {
        return echo(
            protocol::map::kMessageTypeSystemError,
            character.name + "'s recasts could not be saved; nothing changed.");
    }

    target->battleCommandReadyAt.clear();
    std::vector<protocol::SubPacket> targetSends;
    for (CharacterHotbarEntry& entry : character.hotbar.entries)
    {
        if (entry.recastTime == 0U)
        {
            continue;
        }
        entry.recastTime = 0U;
        if (!AppendCommandDetailForSelf(targetSends, character.id, entry.hotbarSlot, entry.maxRecastSeconds, 0U))
        {
            result.error = MapRuntimeError::PacketBuildFailed;
            return false;
        }
    }
    if (target->sessionId == status.sessionId)
    {
        result.clientSends.insert(
            result.clientSends.end(),
            std::make_move_iterator(targetSends.begin()),
            std::make_move_iterator(targetSends.end()));
    }
    else
    {
        for (protocol::SubPacket& packet : targetSends)
        {
            packet.header.targetId = target->sessionId;
        }
        AppendPendingSessionSends(target->sessionId, std::move(targetSends));
    }

    // Only the recast phase ends. A cast in progress re-arms its own recast when it
    // resolves, and Cancel would drop it. Cancel also drops a buffered press, so
    // hand that back to the tick.
    BattleCommandStateMachine& machine = target->activeBattleCommand;
    if (machine.CurrentState() == BattleCommandState::Recasting)
    {
        std::optional<PendingPlayerBattleCommand> pending = machine.TakePendingPlayerCommand();
        machine.Cancel(CurrentMillisecondsUtc());
        if (pending.has_value())
        {
            static_cast<void>(machine.ReplacePendingPlayerCommand(std::move(*pending)));
        }
    }

    return echo(protocol::map::kMessageTypeSystem, "Cleared recasts for " + character.name + ".");
}

MapBattleCommandTickResult MapRuntime::ResolveWeaponSkillOrAbility(
    const std::uint32_t         sessionId,
    const BattleCommandRequest& prevRequest)
{
    MapBattleCommandTickResult tickResult;

    if (prevRequest.commandType == BattleCommandType::Magic)
    {
        AppendPlayerCastClear(tickResult.clientSends, prevRequest.sourceActorId);
    }

    if (IsNonCombatCommandId(prevRequest.commandId))
    {
        return tickResult;
    }

    if (auto* session = sessions_.GetSession(sessionId);
        session != nullptr && ControlPreventsCommand(session->statusEffects, prevRequest.commandType, CurrentMillisecondsUtc()))
    {
        CancelPlayerBattleCommand(*session, tickResult.clientSends, CurrentMillisecondsUtc());
        return tickResult;
    }

    std::string_view                       signalName;
    std::uint32_t                          feedbackAnimationId = 0U;
    std::uint32_t                          recastSeconds       = 0U;
    bool                                   presenceOfMindSpell = false;
    bool                                   sacredPrismSpell    = false;
    bool                                   resonanceSpell      = false;
    const std::optional<BattleCommandSpec> spec =
        battleCommandRegistry_.Lookup(static_cast<std::uint16_t>(prevRequest.commandId));
    // A command that targets the fallen keeps its own filter at result time and
    // never takes the generic damage row.
    const bool targetsKo = spec.has_value() &&
                           ResolveBattleCommandTargetPolicy(*spec) == BattleCommandTargetPolicy::FriendlyKO;

    if (prevRequest.commandType == BattleCommandType::WeaponSkill ||
        prevRequest.commandType == BattleCommandType::Range)
    {
        signalName          = "weaponskillUsed";
        feedbackAnimationId = spec.has_value() && spec->animationId != 0U ? spec->animationId : kWeaponSkillAnimationIdStub;
        recastSeconds       = spec.has_value() ? spec->recastSeconds : 0U;
    }
    else if (prevRequest.commandType == BattleCommandType::Ability ||
             prevRequest.commandType == BattleCommandType::Item)
    {
        signalName          = "abilityUsed";
        feedbackAnimationId = spec.has_value() && spec->animationId != 0U ? spec->animationId : kAbilityAnimationIdStub;
        recastSeconds       = spec.has_value() ? spec->recastSeconds : 0U;
    }
    else if (prevRequest.commandType == BattleCommandType::Magic)
    {
        signalName          = "spellUsed";
        feedbackAnimationId = spec.has_value() && spec->animationId != 0U ? spec->animationId : kMagicAnimationIdStub;
        recastSeconds       = spec.has_value() ? spec->recastSeconds : 0U;
        // Presence of Mind casts the next spell with no recast and is
        // consumed once that spell finalizes.
        if (const MapSession* holder = sessions_.GetSession(sessionId);
            holder != nullptr && holdsPresenceOfMind(holder->statusEffects, CurrentMillisecondsUtc()))
        {
            recastSeconds       = 0U;
            presenceOfMindSpell = true;
        }
        if (const MapSession* holder = sessions_.GetSession(sessionId);
            holder != nullptr && spec.has_value() && sacredPrismApplies(*holder, *spec, CurrentMillisecondsUtc()))
        {
            sacredPrismSpell = true;
        }
        if (const MapSession* holder = sessions_.GetSession(sessionId);
            holder != nullptr && resonanceRangeFactor(holder->statusEffects, prevRequest.commandType, CurrentMillisecondsUtc()) > 1.0)
        {
            resonanceSpell = true;
        }
    }
    else
    {
        return tickResult;
    }

    const bool guardedMagic   = prevRequest.effectiveMpQuote.has_value() || prevRequest.nominalTpQuote.has_value();
    const bool guardedCommand = guardedMagic || prevRequest.manualShotEquipment.has_value() || prevRequest.additionalAction;
    const bool healingAction  = spec.has_value() && spec->actionType == kHealActionType;
    if (guardedCommand && !CanFinalizeBattleCommand(sessionId, prevRequest))
    {
        if (MapSession* session = sessions_.GetSession(sessionId); session != nullptr)
        {
            session->activeBattleCommand.Cancel(CurrentMillisecondsUtc());
        }
        return tickResult;
    }
    std::optional<std::uint32_t> scriptRecastMs;
    const auto                   readScriptRecast = [&](const MapLuaRuntimeStatus& status)
    {
        for (const auto& action : status.runtimeActions)
        {
            if (action.kind == MapLuaRuntimeActionKind::BattleCommandSetRecast &&
                action.actionCommandId == prevRequest.commandId)
            {
                scriptRecastMs = action.battleCommandRecastMs;
            }
        }
    };
    // A back-jump that no safe ground, boundary or object allows is skipped
    // without failing the command, like a draw-in with no usable endpoint.
    const auto jumpBackward = [&](MapSession& player, const double distance, std::vector<protocol::SubPacket>& sends)
    {
        const CharacterPosition start = player.character->position;
        const CharacterPosition requested{ start.x - std::sin(start.rotation) * distance,
                                           start.y,
                                           start.z - std::cos(start.rotation) * distance,
                                           start.rotation };
        BattleMovementBoundary  boundary;
        std::string             privateArea;
        std::uint32_t           privateType = 0;
        if (player.character->currentPrivateArea)
        {
            privateArea    = *player.character->currentPrivateArea;
            privateType    = player.character->currentPrivateAreaType;
            const auto own = std::find_if(player.contentAreas.begin(), player.contentAreas.end(), [&](const MapContentAreaState& value)
                                          {
                                              return !value.isFinished && value.areaName == privateArea && value.privateAreaType == privateType;
                                          });
            // A party participant stands in the owner's area, not one of its own.
            const MapContentAreaState* area = own != player.contentAreas.end() ? &*own : ResolveParticipantArea(player);
            if (area == nullptr)
            {
                return false;
            }
            boundary = area->battleMovementBoundary;
        }
        std::vector<BattleObjectCollision> collisions;
        for (const BattleObjectCollision& collision : battleObjectCollisions_)
        {
            if (collision.zoneId == player.zoneId && collision.privateAreaName == privateArea && collision.privateAreaLevel == privateType)
            {
                collisions.push_back(collision);
            }
        }
        const auto destination = ResolveBattleDrawInEndpoint(start, requested, boundary, Movement().Navmeshes().ProviderForZone(player.zoneId), collisions);
        if (!destination || std::hypot(destination->x - start.x, destination->y - start.y, destination->z - start.z) < 0.05)
        {
            return false;
        }
        const auto packet = protocol::map::BuildMoveActorToPositionPacket(player.character->id,
                                                                          static_cast<float>(destination->x),
                                                                          static_cast<float>(destination->y),
                                                                          static_cast<float>(destination->z),
                                                                          static_cast<float>(destination->rotation),
                                                                          runtime_detail::kMoveActorStateArrived);
        if (!packet)
        {
            return false;
        }
        player.character->position = *destination;
        if (!players_.UpdatePlayerPosition(player).Succeeded())
        {
            player.character->position = start;
            return false;
        }
        player.seamlessHasLastSample = false;
        player.moveState             = runtime_detail::kMoveActorStateArrived;
        static_cast<void>(Movement().StagePositionPersistence(player));
        MapRuntimeResult tradeCleanup;
        Inventory().CancelSeparatedTrade(tradeCleanup, player);
        sends.insert(sends.end(),
                     std::make_move_iterator(tradeCleanup.clientSends.begin()),
                     std::make_move_iterator(tradeCleanup.clientSends.end()));
        QueuePendingBackendSends(player.sessionId, tradeCleanup);
        protocol::SubPacket own = *packet;
        own.header.targetId     = player.sessionId;
        sends.push_back(std::move(own));
        Movement().BroadcastPlayerMove(player);
        static_cast<void>(SyncPlayerVisibility(player));
        return true;
    };
    const auto publishRecast = [&]()
    {
        // A weapon-timed command follows the equipped weapon's delay, including fractional seconds.
        const MapSession*   recastCaster    = sessions_.GetSession(sessionId);
        const std::uint64_t defaultRecastMs = spec.has_value() && spec->recastFollowsWeaponDelay && recastCaster != nullptr
                                                  ? PlayerWeaponAttackDelay(*recastCaster, luaRuntime_)
                                                  : static_cast<std::uint64_t>(recastSeconds) * 1000U;
        const std::uint64_t recastMs        = presenceOfMindSpell ? 0U : scriptRecastMs.has_value() ? *scriptRecastMs
                                                                                                    : defaultRecastMs;
        // The wire and persisted hotbar use seconds; native admission keeps milliseconds.
        recastSeconds = static_cast<std::uint32_t>((recastMs + 999U) / 1000U);
        if (MapSession* recastSession = sessions_.GetSession(sessionId);
            recastSession != nullptr)
        {
            recastSession->battleCommandReadyAt[static_cast<std::uint16_t>(prevRequest.commandId)] =
                CurrentMillisecondsUtc() + recastMs;

            if (recastSession->character.has_value())
            {
                CharacterCore&      character       = *recastSession->character;
                const std::uint16_t maskedCommandId = static_cast<std::uint16_t>(prevRequest.commandId & 0xFFFFU);
                // First matching slot wins because EventStart omits the slot id.
                const auto hotbarEntry = std::find_if(
                    character.hotbar.entries.begin(),
                    character.hotbar.entries.end(),
                    [maskedCommandId](const CharacterHotbarEntry& entry)
                    {
                        return static_cast<std::uint16_t>(entry.commandId & 0xFFFFU) == maskedCommandId;
                    });
                if (hotbarEntry != character.hotbar.entries.end())
                {
                    const std::uint32_t nowSecondsUtc = CurrentSecondsUtc();
                    const std::uint32_t recastEndUnix = nowSecondsUtc + recastSeconds;
                    hotbarEntry->recastTime           = recastEndUnix;

                    // A trust has no hotbar rows; its recast stays in memory.
                    if (!recastSession->isClientless)
                    {
                        static_cast<void>(EquipCommand(
                            character.id,
                            character.parameters.mainSkill,
                            hotbarEntry->hotbarSlot,
                            hotbarEntry->commandId,
                            recastEndUnix));
                    }

                    static_cast<void>(AppendCommandDetailForSelf(
                        tickResult.clientSends,
                        prevRequest.sourceActorId,
                        hotbarEntry->hotbarSlot,
                        recastSeconds,
                        recastEndUnix));
                }
            }
        }
    };
    MapSession*         casterSession = sessions_.GetSession(sessionId);
    const std::uint16_t casterLevel =
        casterSession != nullptr && casterSession->character.has_value()
            ? casterSession->character->parameters.mainSkillLevel
            : 0U;
    const std::uint16_t potencyFallback = static_cast<std::uint16_t>(
        std::min<std::uint32_t>(15U + 5U * std::max<std::uint32_t>(casterLevel, 1U), kMaxBattleAmount));
    const bool comboNow = prevRequest.isCombo;

    const auto payTp = [&]()
    {
        // Quelling Strike: the next weaponskill adds its magnitude to the same
        // TP payment, hit or miss, and ends the status.
        std::int32_t quellingTp = 0;
        if (prevRequest.commandType == BattleCommandType::WeaponSkill)
        {
            const MapSession*   holder = sessions_.GetSession(sessionId);
            const StatusEffect* quelling =
                holder != nullptr
                    ? FindDefenderStatus(holder->statusEffects, static_cast<std::uint32_t>(bahamut::StatusEffect::QuellingStrike))
                    : nullptr;
            if (quelling != nullptr && !quelling->IsExpired(CurrentMillisecondsUtc()))
            {
                quellingTp                  = static_cast<std::int32_t>(quelling->magnitude);
                EventRuntimeResult consumed = RemoveActorStatusEffect(
                    sessionId,
                    prevRequest.sourceActorId,
                    static_cast<std::uint32_t>(bahamut::StatusEffect::QuellingStrike),
                    0U,
                    false,
                    0U);
                tickResult.clientSends.insert(tickResult.clientSends.end(),
                                              std::make_move_iterator(consumed.clientSends.begin()),
                                              std::make_move_iterator(consumed.clientSends.end()));
            }
        }
        std::uint16_t tpCost = static_cast<std::uint16_t>(
            spec.has_value() ? weaponSkillTpCost(*spec, comboNow) : kWeaponSkillTpCostStub);
        if (tpCost == 0U && quellingTp == 0)
        {
            // Skip zero: AddTP(0) can raise a pool below MINIMUM_TP_LOCK.
            return true;
        }
        // Modifier 139 (SAVE_TP): minimum TP retained after paying the cost.
        if (MapSession* payer = sessions_.GetSession(sessionId);
            tpCost != 0U && payer != nullptr && payer->character.has_value())
        {
            const std::uint32_t currentTp = payer->character->parameters.tp;
            const std::uint32_t saveTp    = static_cast<std::uint32_t>(std::max<std::int32_t>(
                GetActorModifier(*payer, payer->character->id, kSaveTpModifierId), 0));
            if (currentTp <= saveTp)
            {
                tpCost = 0U;
            }
            else
            {
                tpCost = static_cast<std::uint16_t>(
                    std::min<std::uint32_t>(tpCost, currentTp - saveTp));
            }
        }
        MapRuntimeResult tpResult = AddTP(sessionId, quellingTp - static_cast<std::int32_t>(tpCost));
        for (protocol::SubPacket& packet : tpResult.clientSends)
        {
            tickResult.clientSends.push_back(std::move(packet));
        }
        return tpResult.error == MapRuntimeError::None;
    };

    // Freeze the holder before Lua runs; a replacement registration or effect
    // must never receive this hit's heal or consumption. Bloodbath 23081 reacts
    // to weaponskills and abilities, Necrogenesis 23232 to spells.
    const bool                           necrogenesisHit     = prevRequest.commandType == BattleCommandType::Magic;
    const std::uint32_t                  hitRecoveryStatusId = necrogenesisHit ? static_cast<std::uint32_t>(bahamut::StatusEffect::Necrogenesis) : static_cast<std::uint32_t>(bahamut::StatusEffect::Bloodbath);
    const std::uint32_t                  hitRecoveryEffectId = hitRecoveryStatusId - kCharacterStatusEffectIdBase;
    std::optional<StatusEffect>          hitRecoveryEffect;
    std::optional<CharacterStatusEffect> hitRecoveryPhysical;
    std::optional<ActorHandle>           hitRecoverySourceHandle;
    std::uint64_t                        hitRecoveryMapGeneration   = 0U;
    std::uint64_t                        hitRecoveryWorldGeneration = 0U;
    std::uint32_t                        hitRecoveryZone            = 0U;
    std::uint64_t                        hitRecoveryInstance        = 0U;
    std::optional<std::string>           hitRecoveryPrivateArea;
    std::uint32_t                        hitRecoveryPrivateAreaType = 0U;
    ClassId                              hitRecoveryClass           = kNoClassId;
    std::uint32_t                        hitRecoveryLevel           = 0U;
    ClassId                              hitRecoveryJob             = kNoClassId;
    if ((prevRequest.commandType == BattleCommandType::WeaponSkill ||
         prevRequest.commandType == BattleCommandType::Ability || necrogenesisHit) &&
        casterSession != nullptr && casterSession->character.has_value())
    {
        const StatusEffect* effect   = casterSession->statusEffects.Get(ToEffectId(hitRecoveryEffectId));
        const auto          physical = FindCharacterStatusEffectIndex(*casterSession->character, hitRecoveryStatusId);
        hitRecoverySourceHandle      = TargetFind(sessions_, mobs_, prevRequest.sourceActorId)
                                           .FindSingleTarget(prevRequest.sourceActorId, { TargetRelation::Self, TargetLife::Alive });
        if (effect != nullptr && effect->instanceGeneration != 0U &&
            !effect->IsExpired(CurrentMillisecondsUtc()) && physical.has_value() && hitRecoverySourceHandle.has_value())
        {
            hitRecoveryEffect          = *effect;
            hitRecoveryPhysical        = casterSession->character->statusEffects[*physical];
            hitRecoveryMapGeneration   = casterSession->registrationGeneration;
            hitRecoveryWorldGeneration = casterSession->worldRegistrationGeneration;
            hitRecoveryZone            = casterSession->zoneId;
            hitRecoveryInstance        = casterSession->character->currentContentInstanceId;
            hitRecoveryPrivateArea     = casterSession->character->currentPrivateArea;
            hitRecoveryPrivateAreaType = casterSession->character->currentPrivateAreaType;
            hitRecoveryClass           = casterSession->character->parameters.mainSkill;
            hitRecoveryLevel           = casterSession->character->parameters.mainSkillLevel;
            hitRecoveryJob             = casterSession->character->currentJob;
        }
    }
    const auto hitRecoverySource = [&]() -> MapSession*
    {
        if (!hitRecoveryEffect.has_value() || !hitRecoveryPhysical.has_value() || !hitRecoverySourceHandle.has_value())
        {
            return nullptr;
        }
        MapSession* live = sessions_.GetSession(sessionId);
        if (live == nullptr || !live->character.has_value() || live->ActorId() != prevRequest.sourceActorId ||
            live->registrationGeneration != hitRecoveryMapGeneration ||
            live->worldRegistrationGeneration != hitRecoveryWorldGeneration || live->zoneId != hitRecoveryZone ||
            live->playerState != PlayerLifeState::Normal || live->tonicMedicineRaisePending ||
            MedicineStatusChangeHeld(*live, hitRecoveryStatusId) ||
            live->character->currentContentInstanceId != hitRecoveryInstance ||
            live->character->currentPrivateArea != hitRecoveryPrivateArea ||
            live->character->currentPrivateAreaType != hitRecoveryPrivateAreaType ||
            live->character->parameters.mainSkill != hitRecoveryClass ||
            live->character->parameters.mainSkillLevel != hitRecoveryLevel || live->character->currentJob != hitRecoveryJob ||
            !TargetFind(sessions_, mobs_, prevRequest.sourceActorId)
                 .IsValidTarget(*hitRecoverySourceHandle, { TargetRelation::Self, TargetLife::Alive }))
        {
            return nullptr;
        }
        const StatusEffect* effect   = live->statusEffects.Get(ToEffectId(hitRecoveryEffectId));
        const auto          physical = FindCharacterStatusEffectIndex(*live->character, hitRecoveryStatusId);
        if (effect == nullptr || !physical.has_value() || effect->IsExpired(CurrentMillisecondsUtc()) ||
            effect->instanceGeneration != hitRecoveryEffect->instanceGeneration ||
            effect->appliedAt != hitRecoveryEffect->appliedAt || effect->magnitude != hitRecoveryEffect->magnitude ||
            effect->durationMs != hitRecoveryEffect->durationMs || effect->tickIntervalMs != hitRecoveryEffect->tickIntervalMs ||
            effect->tier != hitRecoveryEffect->tier || effect->extra != hitRecoveryEffect->extra ||
            effect->sourceActorId != hitRecoveryEffect->sourceActorId || effect->flags != hitRecoveryEffect->flags)
        {
            return nullptr;
        }
        const auto& row = live->character->statusEffects[*physical];
        const auto& old = *hitRecoveryPhysical;
        return row.statusId == old.statusId && row.duration == old.duration && row.magnitude == old.magnitude &&
                       row.tick == old.tick && row.tier == old.tier && row.extra == old.extra
                   ? live
                   : nullptr;
    };
    std::vector<std::pair<std::size_t, ActorHandle>> hitRecoveryRows;
    std::vector<protocol::map::CommandResult>        hitRecoveryFeedback;
    bool                                             hitRecoveryConsumed = false;

    bool                      luaOwnsResolution = false;
    std::vector<ActionResult> luaRows;
    const auto                hitDirectionOn = [&](std::uint32_t targetActorId) -> std::uint8_t
    {
        if (casterSession == nullptr || !casterSession->character.has_value())
        {
            return kHitDirectionFront;
        }
        if (const MobState* mobTarget = mobs_.Get(targetActorId); mobTarget != nullptr)
        {
            return ComputeHitDirection(casterSession->character->position, mobTarget->position);
        }
        if (const MapSession* targetSession = sessions_.FindSessionByCharacterId(targetActorId);
            targetSession != nullptr && targetSession->character.has_value())
        {
            return ComputeHitDirection(casterSession->character->position, targetSession->character->position);
        }
        return kHitDirectionFront;
    };
    // A script that zeroed Berserk stacks leaves the holder at 0; its own hits add none.
    bool berserkReset = false;

    // A weaponskill's flat enmity follows the landed hit that spends Collusion;
    // whatever no landed hit claims returns to the holder when this command ends.
    struct CollusionEnmityHold
    {
        MapRuntime&   runtime;
        std::uint64_t outerHoldId;
        std::uint64_t holdId;

        ~CollusionEnmityHold()
        {
            if (holdId != 0U)
            {
                runtime.FlushHeldCollusionEnmity(holdId);
            }
            runtime.activeCollusionHoldId_ = outerHoldId;
        }
    };

    const CollusionEnmityHold collusionEnmityHold{
        *this,
        activeCollusionHoldId_,
        prevRequest.commandType == BattleCommandType::WeaponSkill ? nextCollusionHoldId_++ : 0U
    };
    activeCollusionHoldId_ = collusionEnmityHold.holdId;
    // Offers a script recorded; they publish once the cast has fully resolved.
    std::vector<MapLuaRuntimeAction> recordedRaiseOffers;
    MapLuaRuntimeStatus              pendingStatus;
    pendingStatus.hook                      = MapLuaHookKind::BattleCommand;
    pendingStatus.sessionId                 = sessionId;
    pendingStatus.characterId               = prevRequest.sourceActorId;
    pendingStatus.sourceBattleCommandId     = prevRequest.commandId;
    pendingStatus.battleCommandEnmityCutMax = prevRequest.enmityCutMax;
    pendingStatus.battleCommandPartyEnmity  = prevRequest.partyEnmity;
    std::vector<ActorHandle> pendingTargets;
    if (guardedCommand && (!spec.has_value() ||
                           (!spec->scriptName.empty() && luaRuntime_ == nullptr)))
    {
        casterSession->activeBattleCommand.Cancel(CurrentMillisecondsUtc());
        return tickResult;
    }
    if (luaRuntime_ != nullptr && spec.has_value() && !spec->scriptName.empty() &&
        casterSession != nullptr)
    {
        // Supported mappings own resolution. Success+executed flushes rows;
        // legitimate zero-effect (Succeeded but !executed, e.g. Esuna
        // with nothing to cleanse) and hard failures ( !Succeeded) both
        // resolve visually animation-only with no generic fallback damage.
        luaOwnsResolution          = false;
        const std::uint32_t zoneId = casterSession->zoneId;
        std::string_view    zoneName;
        if (const ZoneDefinition* zone = zoneRegistry_.GetZone(zoneId); zone != nullptr)
        {
            zoneName = zone->zoneName;
        }

        // AoE fan-out: enumerate targets once, then dispatch Lua per target
        // so each victim gets its own hit/resist/crit rolls. Primary first.
        const bool                       friendlyAoE = IsFriendlyAoe(*spec);
        const EffectiveAoe               aoe         = resolveEffectiveAoe(*spec, friendlyAoE, *casterSession, prevRequest.isCombo, CurrentMillisecondsUtc(), commandAcquisition_);
        const std::vector<std::uint32_t> aoeTargets  = collectAoeTargets(
            sessions_, mobs_, prevRequest.sourceActorId, prevRequest.targetActorId, aoe.spec, aoe.friendly, &prevRequest, aoe.partyOnly);
        const std::uint16_t dispatchSourceLevel =
            static_cast<std::uint16_t>(std::max<std::uint32_t>(casterLevel, 1U));
        const auto          casterWeapon        = playerAutoAttackWeapon(*casterSession, luaRuntime_);
        const std::uint32_t casterWeaponDelayMs = static_cast<std::uint32_t>(casterWeapon.delayMs);
        // One HP snapshot for the whole cast, taken before any target is
        // healed, so a pooled heal sees the same pre-cast HP on every dispatch.
        std::vector<std::uint32_t> aoeTargetHp;
        std::vector<std::uint32_t> aoeTargetMaxHp;
        aoeTargetHp.reserve(aoeTargets.size());
        aoeTargetMaxHp.reserve(aoeTargets.size());
        for (const std::uint32_t snapshotActorId : aoeTargets)
        {
            if (const MobState* mob = mobs_.Get(snapshotActorId); mob != nullptr)
            {
                aoeTargetHp.push_back(mob->hp);
                aoeTargetMaxHp.push_back(mob->HpMax());
            }
            else if (const MapSession* member = sessions_.FindSessionByCharacterId(snapshotActorId);
                     member != nullptr && member->character.has_value())
            {
                aoeTargetHp.push_back(member->character->parameters.hp);
                aoeTargetMaxHp.push_back(member->character->parameters.hpMax);
            }
            else
            {
                aoeTargetHp.push_back(0U);
                aoeTargetMaxHp.push_back(0U);
            }
        }
        // Any weaponskill spends Blindside; only the first victim can take its
        // forced critical, and only from the rear.
        std::optional<std::uint32_t> blindsideStatusId;
        if (prevRequest.commandType == BattleCommandType::WeaponSkill)
        {
            for (const auto status : { bahamut::StatusEffect::Blindside, bahamut::StatusEffect::Blindside2 })
            {
                const auto          id     = static_cast<std::uint32_t>(status);
                const StatusEffect* effect = casterSession->statusEffects.Get(ToEffectId(id - kCharacterStatusEffectIdBase));
                if (!blindsideStatusId && effect != nullptr && !effect->IsExpired(CurrentMillisecondsUtc()))
                {
                    blindsideStatusId = id;
                }
            }
        }
        bool blindsideOffered = false;
        // Every callback is validated before any native effect replays, so a
        // late failure cannot leave earlier targets half applied.
        std::vector<MapLuaRuntimeStatus> stagedStatuses;
        stagedStatuses.reserve(aoeTargets.size());
        for (std::uint32_t targetActorId : aoeTargets)
        {
            if (guardedCommand)
            {
                const auto target = TargetFind(sessions_, mobs_, prevRequest.sourceActorId).FindSingleTarget(targetActorId, targetsKo ? prevRequest.validTargetFilter : TargetFilter{ TargetRelation::Any, TargetLife::Alive });
                if (!target.has_value())
                {
                    casterSession->activeBattleCommand.Cancel(CurrentMillisecondsUtc());
                    return tickResult;
                }
                pendingTargets.push_back(*target);
            }
            BattleCommandDispatchStats dispatchStats;
            if (casterSession->character.has_value())
            {
                dispatchStats.sourceTraitIds       = ActivePlayerTraitIds(*casterSession->character, commandAcquisition_);
                dispatchStats.sourceAccuracy       = casterSession->accuracy;
                dispatchStats.sourceElementalSkill = static_cast<std::uint16_t>(std::max<std::int32_t>(
                    GetActorModifier(
                        *casterSession, casterSession->character->id, kElementalMagicSkillModifierId),
                    0));
            }
            if (const MobState* target = mobs_.Get(targetActorId);
                target != nullptr)
            {
                dispatchStats.targetEvasion  = target->evasion;
                dispatchStats.targetDefense  = target->defense;
                dispatchStats.targetVitality = target->vitality;
                dispatchStats.targetMp       = target->mp;
                dispatchStats.targetMpMax    = target->mpMax;
                dispatchStats.targetTp       = target->tp;
                dispatchStats.targetStatusEffects.assign(
                    target->statusEffects.Effects().begin(), target->statusEffects.Effects().end());
                dispatchStats.targetElementalAffinity = data::FindMobRaceAffinity(target->mobRaceId).multipliers;
                for (std::size_t index = 0; index < dispatchStats.targetAilmentResistance.size(); ++index)
                {
                    dispatchStats.targetAilmentResistance[index] = GetMobModifier(
                        *target, 73U + static_cast<std::uint32_t>(index));
                }
                dispatchStats.targetMagicResistance = static_cast<std::uint16_t>(
                    std::max<std::int32_t>(GetMobModifier(*target, kMagicResistanceModifierId), 0));
                FillCritDispatchStats(
                    dispatchStats, *casterSession, *target, dispatchSourceLevel, target->level);
                FillMagicDispatchStats(dispatchStats, *casterSession, *target);
                if (casterSession->character.has_value())
                {
                    dispatchStats.hitDirection = ComputeHitDirection(
                        casterSession->character->position, target->position);
                }
            }
            else if (
                const MapSession* targetSession =
                    sessions_.FindSessionByCharacterId(targetActorId);
                targetSession != nullptr)
            {
                if (targetSession->character.has_value())
                {
                    dispatchStats.targetEvasion         = targetSession->evasion;
                    dispatchStats.targetDefense         = targetSession->defense;
                    dispatchStats.targetVitality        = targetSession->vitality;
                    dispatchStats.targetMp              = targetSession->character->parameters.mp;
                    dispatchStats.targetMpMax           = targetSession->character->parameters.mpMax;
                    dispatchStats.targetTp              = targetSession->character->parameters.tp;
                    dispatchStats.targetMagicResistance = static_cast<std::uint16_t>(
                        std::max<std::int32_t>(
                            GetActorModifier(
                                *targetSession, targetSession->character->id, kMagicResistanceModifierId),
                            0));
                    // Flagged-status queries (Esuna) read this snapshot.
                    dispatchStats.targetStatusEffects.assign(
                        targetSession->statusEffects.Effects().begin(), targetSession->statusEffects.Effects().end());
                }
                FillMagicDispatchStats(dispatchStats, *casterSession, *targetSession);
                FillCritDispatchStats(
                    dispatchStats, *casterSession, *targetSession, dispatchSourceLevel, targetSession->character.has_value() ? targetSession->character->parameters.mainSkillLevel : dispatchSourceLevel);
                if (casterSession->character.has_value() && targetSession->character.has_value())
                {
                    dispatchStats.hitDirection = ComputeHitDirection(
                        casterSession->character->position, targetSession->character->position);
                }
            }
            FillSkillDispatchStats(dispatchStats, *spec);
            FillPhysicalDispatchStats(dispatchStats, *casterSession, casterWeaponDelayMs);
            dispatchStats.sourceWeaponDamagePower     = casterWeapon.damagePower;
            dispatchStats.sourceWeaponAmmoDamagePower = casterWeapon.ammoDamagePower;
            dispatchStats.targetCount                 = static_cast<std::uint16_t>(
                std::min<std::size_t>(aoeTargets.size(), std::numeric_limits<std::uint16_t>::max()));
            dispatchStats.aoeTargetHp    = aoeTargetHp;
            dispatchStats.aoeTargetMaxHp = aoeTargetMaxHp;
            dispatchStats.aoeTargetIndex = static_cast<std::uint16_t>(
                std::find(aoeTargets.begin(), aoeTargets.end(), targetActorId) - aoeTargets.begin() + 1);
            dispatchStats.isCombo = comboNow;
            if (blindsideStatusId && !blindsideOffered)
            {
                dispatchStats.sourceForcedCritical = dispatchStats.hitDirection == kHitDirectionRear;
                blindsideOffered                   = true;
            }
            BattleCommandRequest targetRequest = prevRequest;
            targetRequest.targetActorId        = targetActorId;
            ApplyCombatStatModifiers(
                dispatchStats, sessions_, mobs_, prevRequest.sourceActorId, targetActorId, prevRequest.commandType);
            dispatchStats.sourceAttackMagicPotency  = static_cast<std::uint16_t>(std::clamp<std::int64_t>(
                static_cast<std::int64_t>(dispatchStats.sourceAttackMagicPotency) +
                    GetActorModifier(*casterSession, prevRequest.sourceActorId, 23U),
                0,
                UINT16_MAX));
            dispatchStats.sourceHealingMagicPotency = static_cast<std::uint16_t>(std::clamp<std::int64_t>(
                static_cast<std::int64_t>(dispatchStats.sourceHealingMagicPotency) +
                    GetActorModifier(*casterSession, prevRequest.sourceActorId, 24U),
                0,
                UINT16_MAX));
            DolMethodScope dolMethodScope(
                luaRuntime_, MakeDolMethodHandler(luaRuntime_, *casterSession, 0, {}, [this, casterSession]
                                                  {
                                                      Inventory().RequireInventoryReloadForLiveEvent(*casterSession);
                                                  },
                                                  [this]
                                                  {
                                                      return outerGenericVars_.has_value();
                                                  },
                                                  {},
                                                  [this, casterSession, guardedCommand](std::string_view searchType, int maxGrade, bool exactGrade)
                                                  {
                                                      return !guardedCommand && Inventory().RevealTruthGatheringPoint(*casterSession, searchType, maxGrade, exactGrade);
                                                  }));
            MapLuaRuntimeStatus callbackStatus = luaRuntime_->FireBattleCommand(
                *casterSession, zoneId, zoneName, targetRequest, dispatchStats);
            if (rejectIncompleteBattleCallback(*luaRuntime_, callbackStatus))
            {
                casterSession->activeBattleCommand.Cancel(CurrentMillisecondsUtc());
                return tickResult;
            }
            // A removal from another player sends that status's own wear-off line, so the generic row repeats it.
            std::erase_if(callbackStatus.runtimeActions, [this](const MapLuaRuntimeAction& action)
                          {
                              return action.actionRemovalRow && sessions_.FindSessionByCharacterId(action.targetActorId) != nullptr;
                          });
            stagedStatuses.push_back(std::move(callbackStatus));
        }
        for (const MapLuaRuntimeStatus& luaStatus : stagedStatuses)
        {
            if (luaStatus.Succeeded() && luaStatus.executed)
            {
                luaOwnsResolution = true;
                berserkReset      = berserkReset || std::any_of(luaStatus.runtimeActions.begin(), luaStatus.runtimeActions.end(), [](const MapLuaRuntimeAction& action)
                                                                {
                                                               return action.kind == MapLuaRuntimeActionKind::StatusEffectUpdate &&
                                                                      action.statusEffectId == static_cast<std::uint32_t>(bahamut::StatusEffect::Berserk2) &&
                                                                      action.statusUpdateField == MapLuaStatusUpdateField::Extra && action.statusUpdateValue == 0U;
                                                                });
                std::copy_if(luaStatus.runtimeActions.begin(), luaStatus.runtimeActions.end(), std::back_inserter(recordedRaiseOffers), [](const MapLuaRuntimeAction& action)
                             {
                                 return action.kind == MapLuaRuntimeActionKind::PlayerOfferRaise;
                             });
                // Capture the landed damage rows before applying command actions.
                std::vector<std::pair<std::uint32_t, std::uint32_t>> hitRecoveryHits;
                if (hitRecoverySource() != nullptr)
                {
                    for (const auto& action : luaStatus.runtimeActions)
                    {
                        if (action.kind != MapLuaRuntimeActionKind::PushActionResult || action.actionAmount == 0U ||
                            mobs_.Get(action.targetActorId) == nullptr)
                        {
                            continue;
                        }
                        const auto target = TargetFind(sessions_, mobs_, prevRequest.sourceActorId)
                                                .FindSingleTarget(action.targetActorId, { TargetRelation::Hostile, TargetLife::Alive });
                        if (target.has_value() &&
                            hitRecoverySource() != nullptr && TargetFind(sessions_, mobs_, prevRequest.sourceActorId).IsValidTarget(*target, { TargetRelation::Hostile, TargetLife::Alive }))
                        {
                            hitRecoveryHits.emplace_back(action.targetActorId, action.actionAmount);
                        }
                    }
                }
                MapRuntimeResult luaResult;
                if (guardedCommand)
                {
                    pendingStatus.runtimeActions.insert(pendingStatus.runtimeActions.end(),
                                                        luaStatus.runtimeActions.begin(),
                                                        luaStatus.runtimeActions.end());
                }
                const bool actionsApplied = guardedCommand || ApplyLuaRuntimeActions(luaResult, luaStatus);
                for (protocol::SubPacket& packet : luaResult.clientSends)
                {
                    tickResult.clientSends.push_back(std::move(packet));
                }
                if (!actionsApplied)
                {
                    casterSession->activeBattleCommand.Cancel(CurrentMillisecondsUtc());
                    return tickResult;
                }
                if (!guardedCommand)
                {
                    readScriptRecast(luaStatus);
                }
                if (spec.has_value() && spec->activationEnmity != 0U && casterSession->character)
                {
                    const auto& caster  = *casterSession->character;
                    auto        engaged = engagedMobs(mobs_, caster.id, caster.id, &caster.position);
                    std::erase_if(engaged, [&](const std::uint32_t id)
                                  {
                                      const auto* mob = mobs_.Get(id);
                                      return !PlayerSharesMobScope(*casterSession, *mob, sessions_);
                                  });
                    if (!engaged.empty())
                    {
                        const auto amount      = static_cast<std::uint32_t>(spec->activationEnmity);
                        const auto share       = amount / engaged.size();
                        const auto enmityScale = EnmityMedicineEnmityScale(casterSession->statusEffects, CurrentMillisecondsUtc());
                        for (const auto id : engaged)
                        {
                            mobs_.GetOrCreate(id).enmity.AddEnmity(caster.id, static_cast<double>(share) * enmityScale);
                        }
                    }
                }
                if (casterSession->character && spec.has_value() && spec->selfEnmityCut != 0U)
                {
                    const bool jump = prevRequest.commandId == kElusiveJumpCommandId;
                    if (jump)
                    {
                        static_cast<void>(jumpBackward(*casterSession, kElusiveJumpDistance, tickResult.clientSends));
                    }
                    reducePlayerEnmityOnTrackingMobs(
                        mobs_, sessions_, *casterSession, spec->selfEnmityCut);
                }
                for (const MapLuaRuntimeAction& runtimeAction : luaStatus.runtimeActions)
                {
                    if (runtimeAction.kind != MapLuaRuntimeActionKind::PushActionResult)
                    {
                        continue;
                    }
                    ActionResult luaRow;
                    luaRow.targetActorId = runtimeAction.targetActorId;
                    luaRow.amount        = runtimeAction.actionAmount;
                    // Quotes use the Lua amount; job magic scaling must not hide them.
                    const std::uint32_t quotedAmount = runtimeAction.actionAmount;
                    luaRow.hitNum                    = 1U;
                    luaRow.hpAbsorb                  = runtimeAction.actionHpAbsorb;
                    luaRow.enmityModifier            = runtimeAction.actionEnmityModifier;
                    // Mitigation can zero the row later, but the hit still landed.
                    luaRow.landed = runtimeAction.actionAmount > 0U || (runtimeAction.actionHasResultFields && runtimeAction.actionLanded);
                    // A missed weaponskill opens the attacker's timing command window.
                    if (!luaRow.landed && casterSession != nullptr &&
                        prevRequest.commandType == BattleCommandType::WeaponSkill &&
                        luaRow.targetActorId == prevRequest.targetActorId)
                    {
                        SetTimingCommandFlag(*casterSession, TimingCommandFlag::Miss, CurrentMillisecondsUtc());
                    }
                    if (runtimeAction.actionWasCrit && runtimeAction.actionAmount > 0U)
                    {
                        luaRow.resolution = ActionResolution::Critical;
                    }
                    if (prevRequest.commandType == BattleCommandType::Magic &&
                        casterSession->character.has_value())
                    {
                        const bool isHeal =
                            healingAction || sessions_.FindSessionByCharacterId(luaRow.targetActorId) != nullptr;
                        luaRow.amount = ScaleMagicRowAmount(
                            luaRow.amount, isHeal, casterSession->character->currentJob);
                    }
                    if (runtimeAction.actionHasResultFields)
                    {
                        // A script-built row, such as a landed status, keeps its own text and effect.
                        luaRow.hasResultFields   = true;
                        luaRow.worldMasterTextId = runtimeAction.actionTextId;
                        luaRow.effectId          = runtimeAction.actionEffectId;
                        luaRow.param             = runtimeAction.actionParam;
                        luaRow.noDamage          = runtimeAction.actionNoDamage;
                    }
                    else if (healingAction)
                    {
                        PopulateHealFields(luaRow, luaRow.targetActorId == prevRequest.sourceActorId);
                    }
                    else
                    {
                        if (prevRequest.commandType != BattleCommandType::Magic)
                        {
                            luaRow.hitDirection = hitDirectionOn(luaRow.targetActorId);
                        }
                        PopulateHitFields(
                            luaRow, ResolveDefenderMaxHp(mobs_, sessions_, luaRow.targetActorId));
                    }
                    if (std::find(hitRecoveryHits.begin(), hitRecoveryHits.end(), std::pair<std::uint32_t, std::uint32_t>{ luaRow.targetActorId, quotedAmount }) != hitRecoveryHits.end())
                    {
                        const auto target = TargetFind(sessions_, mobs_, prevRequest.sourceActorId)
                                                .FindSingleTarget(luaRow.targetActorId, { TargetRelation::Hostile, TargetLife::Alive });
                        if (target.has_value() && hitRecoverySource() != nullptr)
                        {
                            hitRecoveryRows.emplace_back(luaRows.size(), *target);
                        }
                    }
                    luaRows.push_back(luaRow);
                }
            }
            if (!guardedCommand && luaRows.size() >= 18U)
            {
                break;
            }
        }
        if (blindsideStatusId && blindsideOffered)
        {
            EventRuntimeResult spent = RemoveActorStatusEffect(sessionId, prevRequest.sourceActorId, *blindsideStatusId);
            for (protocol::SubPacket& packet : spent.clientSends)
            {
                tickResult.clientSends.push_back(std::move(packet));
            }
        }
    }

    if (guardedCommand)
    {
        MapRuntimeResult pendingResult;
        const TargetFind find(sessions_, mobs_, prevRequest.sourceActorId);
        if (!CanFinalizeBattleCommand(sessionId, prevRequest) ||
            !std::all_of(pendingTargets.begin(), pendingTargets.end(), [&find, &prevRequest, targetsKo](ActorHandle target)
                         {
                             return find.IsValidTarget(target, targetsKo ? prevRequest.validTargetFilter : TargetFilter{ TargetRelation::Any, TargetLife::Alive });
                         }) ||
            !PreflightLuaRuntimeActions(pendingResult, pendingStatus, true))
        {
            casterSession->activeBattleCommand.Cancel(CurrentMillisecondsUtc());
            return tickResult;
        }
        // A trust's arrows are not consumed: it has no inventory rows to remove them from.
        if (prevRequest.manualShotEquipment.has_value() && !casterSession->isClientless)
        {
            if (!AirshipInventoryReady(*casterSession))
            {
                casterSession->activeBattleCommand.Cancel(CurrentMillisecondsUtc());
                return tickResult;
            }
            CharacterCore&     character = *casterSession->character;
            const auto&        normal    = *FindCharacterItemPackage(character, kCharacterItemPackageNormal);
            const auto         arrow     = std::find_if(normal.items.begin(), normal.items.end(), [&prevRequest](const CharacterInventoryItem& item)
                                                        {
                                                return item.serverItemId == prevRequest.manualShotEquipment->arrowInstanceId;
                                                        });
            InventoryOperation removal;
            removal.kind         = InventoryOperationKind::RemoveItemAtSlot;
            removal.packageId    = kCharacterItemPackageNormal;
            removal.slot         = static_cast<std::uint16_t>(arrow - normal.items.begin());
            removal.serverItemId = arrow->serverItemId;
            removal.itemId       = arrow->itemId;
            removal.quality      = arrow->quality;
            removal.quantity     = 1;
            const NormalInventoryOwner owner(*casterSession);
            const EventRuntimeResult   removed = ApplyInventoryOperationsWithPersistence(
                sessions_, *casterSession, character.id, std::span<const InventoryOperation>(&removal, 1));
            casterSession = owner.Find(sessions_);
            if (casterSession == nullptr)
            {
                tickResult.error = MapBattleCommandTickError::MissingSession;
                tickResult.clientSends.clear();
                tickResult.crossSessionSends.clear();
                return tickResult;
            }
            if (!removed.Succeeded())
            {
                casterSession->activeBattleCommand.Cancel(CurrentMillisecondsUtc());
                return tickResult;
            }
            tickResult.clientSends.insert(tickResult.clientSends.end(), removed.clientSends.begin(), removed.clientSends.end());
        }
        const std::uint32_t mpCost      = prevRequest.effectiveMpQuote.value_or(0);
        const std::uint32_t magicTpCost = prevRequest.nominalTpQuote.value_or(0);
        const bool          spendsTp    = prevRequest.commandType == BattleCommandType::WeaponSkill ||
                                          prevRequest.commandType == BattleCommandType::Range;
        if (!ApplyLuaRuntimeActions(pendingResult, pendingStatus))
        {
            return tickResult;
        }
        readScriptRecast(pendingStatus);
        tickResult.clientSends.insert(tickResult.clientSends.end(),
                                      std::make_move_iterator(pendingResult.clientSends.begin()),
                                      std::make_move_iterator(pendingResult.clientSends.end()));
        // Apply pending pool changes before the one command debit, matching
        // normal resolution and preventing a recorded grant from undoing it.
        if (mpCost != 0U)
        {
            static_cast<void>(AddMP(sessionId, -static_cast<std::int32_t>(mpCost)));
        }
        // Skip zero: AddTP(0) can raise a pool below MINIMUM_TP_LOCK.
        if (magicTpCost != 0U)
        {
            MapRuntimeResult tpResult = AddTP(sessionId, -static_cast<std::int32_t>(magicTpCost));
            for (protocol::SubPacket& packet : tpResult.clientSends)
            {
                tickResult.clientSends.push_back(std::move(packet));
            }
        }
        if (spendsTp)
        {
            static_cast<void>(payTp());
        }
        if (mpCost != 0U || magicTpCost != 0U || spendsTp)
        {
            static_cast<void>(AppendActorStateAtQuicklyForAll(tickResult.clientSends, prevRequest.sourceActorId));
        }
        tickResult.finalized = true;
        if (presenceOfMindSpell)
        {
            EventRuntimeResult consumed = RemoveActorStatusEffect(
                sessionId,
                prevRequest.sourceActorId,
                static_cast<std::uint32_t>(bahamut::StatusEffect::PresenceOfMind2),
                0U,
                false,
                0U);
            tickResult.clientSends.insert(tickResult.clientSends.end(),
                                          std::make_move_iterator(consumed.clientSends.begin()),
                                          std::make_move_iterator(consumed.clientSends.end()));
        }
        if (sacredPrismSpell)
        {
            EventRuntimeResult consumed = RemoveActorStatusEffect(
                sessionId,
                prevRequest.sourceActorId,
                static_cast<std::uint32_t>(bahamut::StatusEffect::SacredPrism),
                0U,
                false,
                0U);
            tickResult.clientSends.insert(tickResult.clientSends.end(),
                                          std::make_move_iterator(consumed.clientSends.begin()),
                                          std::make_move_iterator(consumed.clientSends.end()));
        }
        if (resonanceSpell)
        {
            EventRuntimeResult consumed = RemoveActorStatusEffect(
                sessionId,
                prevRequest.sourceActorId,
                static_cast<std::uint32_t>(bahamut::StatusEffect::Resonance2),
                0U,
                false,
                0U);
            tickResult.clientSends.insert(tickResult.clientSends.end(),
                                          std::make_move_iterator(consumed.clientSends.begin()),
                                          std::make_move_iterator(consumed.clientSends.end()));
        }
    }

    publishRecast();

    // A supported mapping owns the command outcome: pushed rows ship as feedback
    // and generic damage/status are suppressed even when the handler runs
    // zero-effect (legitimate miss/resist) or fails to execute. Raw client
    // magnitude stays metadata; only unsupported commands use the generic
    // potency fallback. A Lua implementation failure never silently becomes
    // generic damage.
    const bool luaSupported = spec.has_value() && !spec->scriptName.empty();
    const bool selfBuff     = spec.has_value() && isSelfBuffCommand(*spec);
    // Command type selects the retaliation action tag for both scripted and
    // generic rows (Magic -> Spell, everything else physical -> Skill).
    const DamageActionType luaDamageType =
        prevRequest.commandType == BattleCommandType::Magic ? DamageActionType::Spell
                                                            : DamageActionType::Skill;
    const bool isRangedAction =
        prevRequest.commandType == BattleCommandType::Range ||
        (spec.has_value() && spec->isRanged);
    const bool suppressDamageRow =
        luaOwnsResolution || luaSupported || selfBuff || targetsKo;

    std::vector<ActionResult> genericRows;
    if (!suppressDamageRow)
    {
        const bool                       friendlyGeneric = spec.has_value() && IsFriendlyAoe(*spec);
        const std::vector<std::uint32_t> genericTargets  = spec.has_value()
                                                               ? collectAoeTargets(
                                                                     sessions_, mobs_, prevRequest.sourceActorId, prevRequest.targetActorId, *spec, friendlyGeneric, &prevRequest)
                                                               : std::vector<std::uint32_t>{ prevRequest.targetActorId };
        for (std::uint32_t targetActorId : genericTargets)
        {
            ActionResult grow;
            grow.targetActorId = targetActorId;
            grow.amount        = spec.has_value() && spec->basePotency > 0U
                                     ? spec->basePotency
                                     : potencyFallback;
            if (prevRequest.commandType == BattleCommandType::Magic &&
                casterSession->character.has_value())
            {
                const bool isHeal =
                    healingAction || sessions_.FindSessionByCharacterId(targetActorId) != nullptr;
                grow.amount = ScaleMagicRowAmount(
                    grow.amount, isHeal, casterSession->character->currentJob);
            }
            grow.hitNum = 1U;
            grow.landed = grow.amount > 0U;
            if (healingAction)
            {
                PopulateHealFields(grow, targetActorId == prevRequest.sourceActorId);
            }
            else
            {
                if (prevRequest.commandType != BattleCommandType::Magic)
                {
                    grow.hitDirection = hitDirectionOn(targetActorId);
                }
                PopulateHitFields(grow, ResolveDefenderMaxHp(mobs_, sessions_, targetActorId));
            }
            genericRows.push_back(grow);
            if (genericRows.size() >= 18U)
            {
                break;
            }
        }
    }
    const std::size_t                feedbackPosition = tickResult.clientSends.size();
    std::vector<protocol::SubPacket> killDeathSends;
    std::vector<std::uint32_t>       killedTargets;

    if (!suppressDamageRow)
    {
        for (ActionResult& grow : genericRows)
        {
            if (grow.amount == 0U)
            {
                continue;
            }
            if (mobs_.Get(grow.targetActorId) != nullptr)
            {
                if (healingAction)
                {
                    MobState& target = mobs_.GetOrCreate(grow.targetActorId);
                    if (!target.IsKO())
                    {
                        const std::uint32_t hpBefore = target.Hp();
                        target.SetHp(std::min<std::uint32_t>(target.HpMax(), target.Hp() + grow.amount));
                        addHealEnmity(
                            mobs_,
                            prevRequest.sourceActorId,
                            grow.targetActorId,
                            target.Hp() > hpBefore ? target.Hp() - hpBefore : 0U,
                            StatusEnmityScale(casterSession->statusEffects, CurrentMillisecondsUtc()) *
                                EnmityMedicineEnmityScale(casterSession->statusEffects, CurrentMillisecondsUtc()));
                        static_cast<void>(AppendActorStateAtQuicklyForAll(tickResult.clientSends, grow.targetActorId));
                    }
                    continue;
                }
                const NormalInventoryOwner casterOwner(*casterSession);
                MapMobDamageResult         damageResult = DamageMob(
                    grow.targetActorId, prevRequest.sourceActorId, grow.amount, luaDamageType, isRangedAction, 1U, true, false);
                casterSession = casterOwner.Find(sessions_);
                if (damageResult.error == MapMobDamageError::OwnerLost || casterSession == nullptr)
                {
                    tickResult.error = MapBattleCommandTickError::MissingSession;
                    tickResult.clientSends.clear();
                    tickResult.crossSessionSends.clear();
                    return tickResult;
                }
                if (std::vector<protocol::SubPacket> death = takeMobDeathState(damageResult, grow.targetActorId); !death.empty())
                {
                    killDeathSends.insert(killDeathSends.end(), std::make_move_iterator(death.begin()), std::make_move_iterator(death.end()));
                    killedTargets.push_back(grow.targetActorId);
                }
                grow.amount = static_cast<std::uint16_t>(std::min<std::uint32_t>(damageResult.postReactionDamage, 0xFFFFU));
                for (protocol::SubPacket& packet : damageResult.clientSends)
                {
                    tickResult.clientSends.push_back(std::move(packet));
                }
                static_cast<void>(AppendActorStateAtQuicklyForAll(tickResult.clientSends, grow.targetActorId));
                continue;
            }
            if (MapSession* healSession = sessions_.FindSessionByCharacterId(grow.targetActorId);
                healSession != nullptr && healSession->character.has_value() &&
                healSession->playerState == PlayerLifeState::Normal)
            {
                const std::uint32_t healedHp = std::min<std::uint32_t>(
                    healSession->character->parameters.hpMax,
                    healSession->character->parameters.hp + grow.amount);
                EventRuntimeResult healResult = SetActorHp(healSession->sessionId, healedHp);
                if (healResult.Succeeded())
                {
                    for (protocol::SubPacket& packet : healResult.clientSends)
                    {
                        tickResult.clientSends.push_back(std::move(packet));
                    }
                }
            }
        }
    }

    // Healing actions restore either actor kind. Other mob rows deal damage
    // through DamageMob, and enmity, defender TP and death flow with it. Player
    // rows restore HP because no PvP commands exist. Miss rows ship with no HP
    // change.
    // Damage crit flags from the bridge select Critical wire effects and feed the
    // interrupt bonus (damage tag declared above for generic rows too).
    std::uint32_t lastAppliedDamage      = 0U;
    bool          battleCompleteDeferred = false;
    // Breaks from this action: the 0x0144 updates precede the result packet and the
    // rows are amended or appended once the wire rows exist.
    std::vector<PartBreakRow>        partBreaks;
    std::vector<protocol::SubPacket> partBreakSends;
    // Parsimony pays on the Lua amounts, before any damage reaction rewrites them.
    std::uint64_t parsimonyDamage = 0U;
    if (prevRequest.parsimonyGeneration != 0U)
    {
        for (const ActionResult& luaRow : luaRows)
        {
            if (mobs_.Get(luaRow.targetActorId) != nullptr)
            {
                parsimonyDamage += luaRow.amount;
            }
        }
    }
    for (std::size_t luaRowIndex = 0U; luaRowIndex < luaRows.size(); ++luaRowIndex)
    {
        ActionResult& luaRow = luaRows[luaRowIndex];
        if (luaRow.amount == 0U)
        {
            continue;
        }
        const bool         luaWasCrit = luaRow.resolution == ActionResolution::Critical;
        const std::uint8_t luaHitDir  = hitDirectionOn(luaRow.targetActorId);
        if (mobs_.Get(luaRow.targetActorId) != nullptr)
        {
            if (healingAction)
            {
                MobState& target = mobs_.GetOrCreate(luaRow.targetActorId);
                if (!target.IsKO())
                {
                    const std::uint32_t hpBefore = target.Hp();
                    target.SetHp(std::min<std::uint32_t>(target.HpMax(), target.Hp() + luaRow.amount));
                    if (!luaRow.hpAbsorb)
                    {
                        addHealEnmity(
                            mobs_,
                            prevRequest.sourceActorId,
                            luaRow.targetActorId,
                            target.Hp() > hpBefore ? target.Hp() - hpBefore : 0U,
                            StatusEnmityScale(casterSession->statusEffects, CurrentMillisecondsUtc()) *
                                EnmityMedicineEnmityScale(casterSession->statusEffects, CurrentMillisecondsUtc()));
                    }
                    static_cast<void>(AppendActorStateAtQuicklyForAll(tickResult.clientSends, luaRow.targetActorId));
                }
                continue;
            }
            const auto pendingHitRecovery  = std::find_if(hitRecoveryRows.begin(), hitRecoveryRows.end(), [luaRowIndex](const auto& row)
                                                          {
                                                             return row.first == luaRowIndex;
                                                          });
            const bool hitRecoveryEligible = !hitRecoveryConsumed && pendingHitRecovery != hitRecoveryRows.end() &&
                                             hitRecoverySource() != nullptr && TargetFind(sessions_, mobs_, prevRequest.sourceActorId).IsValidTarget(pendingHitRecovery->second, { TargetRelation::Hostile, TargetLife::Alive });
            // A landed part-targeting weaponskill wears its part down against the live
            // target, so a killing blow still counts toward the broken-once mask the
            // loot capture reads. The computed row amount counts, overkill included, and
            // damage during incapacitation is ignored.
            bool         partBroke    = false;
            std::uint8_t partNameRow  = 0U;
            std::uint8_t partBreakBit = 0U;
            if (const std::optional<MobPart> part = PartForWeaponSkill(prevRequest.commandId); part.has_value())
            {
                MobState&      partMob  = mobs_.GetOrCreate(luaRow.targetActorId);
                const EffectId statusId = ToEffectId(PartIncapacitationStatusId(*part) - kCharacterStatusEffectIdBase);
                if (!partMob.IsKO() && partMob.hp > 0U && MaskHasPart(PartsForRace(partMob.mobRaceId), *part) &&
                    !partMob.statusEffects.Has(statusId) &&
                    AccumulatePartDamage(partMob.parts, *part, luaRow.amount, partMob.hpMax))
                {
                    StatusEffect incapacitation;
                    incapacitation.id            = statusId;
                    incapacitation.magnitude     = static_cast<std::uint64_t>(*part);
                    incapacitation.durationMs    = PartIncapacitationDurationMs();
                    incapacitation.tier          = 1U;
                    incapacitation.flags         = statusEffectCatalog_.FindFlags(ToRawEffectId(statusId));
                    incapacitation.appliedAt     = CurrentMillisecondsUtc();
                    incapacitation.lastTickAt    = incapacitation.appliedAt;
                    incapacitation.sourceActorId = prevRequest.sourceActorId;
                    partBroke                    = partMob.statusEffects.Add(incapacitation, AddPolicy::Replace) == AddResult::Applied;
                    partNameRow                  = PartNameRow(partMob.mobRaceId, *part);
                    partBreakBit                 = PartBreakageBit(*part);
                }
            }
            const NormalInventoryOwner casterOwner(*casterSession);
            MapMobDamageResult         luaDamageResult = DamageMob(
                luaRow.targetActorId, prevRequest.sourceActorId, luaRow.amount, luaDamageType, isRangedAction, luaHitDir, true, luaWasCrit, (guardedMagic && tickResult.finalized) || hitRecoveryEligible ? sessionId : 0U, false, false, luaRow.enmityModifier);
            casterSession = casterOwner.Find(sessions_);
            if (luaDamageResult.error == MapMobDamageError::OwnerLost || casterSession == nullptr)
            {
                tickResult.error = MapBattleCommandTickError::MissingSession;
                tickResult.clientSends.clear();
                tickResult.crossSessionSends.clear();
                return tickResult;
            }
            lastAppliedDamage = luaDamageResult.actualDamageTaken;
            if (const auto heal = ApplyPlayerHitStances(*casterSession, luaRow, prevRequest.commandType, luaDamageResult.postReactionDamage, !berserkReset, tickResult.clientSends); heal.has_value())
            {
                hitRecoveryFeedback.push_back(*heal);
            }
            if (std::vector<protocol::SubPacket> death = takeMobDeathState(luaDamageResult, luaRow.targetActorId); !death.empty())
            {
                killDeathSends.insert(killDeathSends.end(), std::make_move_iterator(death.begin()), std::make_move_iterator(death.end()));
                killedTargets.push_back(luaRow.targetActorId);
            }
            if (hitRecoveryEligible && lastAppliedDamage != 0U)
            {
                MapSession*      source = hitRecoverySource();
                const TargetFind find(sessions_, mobs_, prevRequest.sourceActorId);
                const bool       sameTarget = find.IsValidTarget(pendingHitRecovery->second, { TargetRelation::Hostile, TargetLife::Alive }) ||
                                              find.IsValidTarget(pendingHitRecovery->second, { TargetRelation::Hostile, TargetLife::Dead });
                if (source != nullptr && sameTarget)
                {
                    const auto    physical    = FindCharacterStatusEffectIndex(*source->character, hitRecoveryStatusId);
                    CharacterCore projected   = *source->character;
                    const auto    plannedLoss = EraseStatusEffectAndResyncTail(sessionId, source->ActorId(), projected, *physical);
                    if (plannedLoss.Succeeded())
                    {
                        // Necrogenesis returns ceil(0.75 * applied damage); Bloodbath all of it.
                        const std::uint32_t hpToReturn       = necrogenesisHit
                                                                   ? static_cast<std::uint32_t>((static_cast<std::uint64_t>(lastAppliedDamage) * 3U + 3U) / 4U)
                                                                   : lastAppliedDamage;
                        const std::uint32_t recovered        = std::min<std::uint32_t>(hpToReturn,
                                                                                       source->character->parameters.hpMax - std::min(source->character->parameters.hp, source->character->parameters.hpMax));
                        const std::uint32_t healedHp         = source->character->parameters.hp + recovered;
                        const std::uint32_t consumedStatusId = source->character->statusEffects[*physical].statusId;
                        auto                removed          = RemoveActorStatusEffect(sessionId, source->ActorId(), hitRecoveryStatusId, hitRecoveryEffect->instanceGeneration, false, hitRecoveryMapGeneration != 0U ? hitRecoveryMapGeneration : sessionId);
                        if (removed.Succeeded())
                        {
                            // On a breaking hit the wear-off text joins the weaponskill's own result,
                            // between the absorb row and the 30112 row, instead of a packet of its own.
                            std::optional<protocol::map::CommandResult> wearOff;
                            if (partBroke)
                            {
                                std::vector<protocol::SubPacket> expected;
                                AppendStatusWearOffRow(expected, statusEffectCatalog_, source->ActorId(), consumedStatusId);
                                const auto loss = statusEffectCatalog_.FindLossText(consumedStatusId);
                                const auto sent = expected.empty() ? removed.clientSends.end()
                                                                   : std::find_if(removed.clientSends.begin(), removed.clientSends.end(), [&expected](const protocol::SubPacket& packet)
                                                                                  {
                                                                                      return packet.payload == expected.front().payload;
                                                                                  });
                                if (loss.has_value() && sent != removed.clientSends.end())
                                {
                                    removed.clientSends.erase(sent);
                                    protocol::map::CommandResult row;
                                    row.targetId          = source->ActorId();
                                    row.worldMasterTextId = loss->lossTextId;
                                    row.effectId          = runtime_detail::StatusRowEffectId(runtime_detail::kStatusLossRowEffectType, consumedStatusId);
                                    row.hitNum            = 1;
                                    wearOff               = row;
                                }
                            }
                            tickResult.clientSends.insert(tickResult.clientSends.end(), removed.clientSends.begin(), removed.clientSends.end());
                            if (recovered != 0U)
                            {
                                const auto healed = SetActorHp(sessionId, healedHp);
                                tickResult.clientSends.insert(tickResult.clientSends.end(), healed.clientSends.begin(), healed.clientSends.end());
                            }
                            protocol::map::CommandResult absorbed;
                            absorbed.targetId          = luaRow.targetActorId;
                            absorbed.amount            = static_cast<std::uint16_t>(hpToReturn);
                            absorbed.worldMasterTextId = necrogenesisHit ? 33012U : 30332U;
                            hitRecoveryFeedback.push_back(absorbed);
                            if (wearOff.has_value())
                            {
                                hitRecoveryFeedback.push_back(*wearOff);
                            }
                            hitRecoveryConsumed = true;
                        }
                    }
                }
            }
            battleCompleteDeferred = battleCompleteDeferred || luaDamageResult.battleCompleteDeferred;
            luaRow.amount          = static_cast<std::uint16_t>(std::min<std::uint32_t>(luaDamageResult.postReactionDamage, 0xFFFFU));
            for (protocol::SubPacket& packet : luaDamageResult.clientSends)
            {
                tickResult.clientSends.push_back(std::move(packet));
            }
            if (partBroke)
            {
                partBreaks.push_back({ luaRowIndex, luaRow.targetActorId, partNameRow });
                // Built after the damage, so a chant the hit interrupted is already clear.
                const MobState& brokenMob = mobs_.GetOrCreate(luaRow.targetActorId);
                if (!brokenMob.IsKO())
                {
                    AppendMobBreakageUpdate(partBreakSends, brokenMob, battleCommandRegistry_);
                }
                else
                {
                    // Retail sends the bit ahead of a kill shot's result too; death clears the effects.
                    protocol::map::ActorSubStat killed;
                    killed.breakage = static_cast<std::uint8_t>(BreakageByte(brokenMob.statusEffects) | partBreakBit);
                    killed.mode     = brokenMob.subStatMode;
                    killed.guard    = brokenMob.subStatGuard;
                    if (std::optional<protocol::SubPacket> packet = protocol::map::BuildSetActorSubStatPacket(brokenMob.actorId, killed);
                        packet.has_value())
                    {
                        partBreakSends.push_back(std::move(*packet));
                    }
                }
            }
            static_cast<void>(AppendActorStateAtQuicklyForAll(
                tickResult.clientSends, luaRow.targetActorId));
            continue;
        }
        if (MapSession* healSession = sessions_.FindSessionByCharacterId(luaRow.targetActorId);
            healSession != nullptr && healSession->character.has_value() &&
            healSession->playerState == PlayerLifeState::Normal)
        {
            const std::uint32_t missingHp =
                healSession->character->parameters.hpMax -
                std::min(
                    healSession->character->parameters.hp,
                    healSession->character->parameters.hpMax);
            // A healing command's absorb row carries its own recovery amount;
            // only damage-linked absorbs are bounded by the damage just dealt.
            const std::uint32_t healAmount = luaRow.hpAbsorb && !healingAction
                                                 ? std::min(lastAppliedDamage, missingHp)
                                                 : luaRow.amount;
            if (healAmount == 0U)
            {
                continue;
            }
            const std::uint32_t hpBefore = healSession->character->parameters.hp;
            const std::uint32_t healedHp = std::min<std::uint32_t>(
                healSession->character->parameters.hpMax,
                healSession->character->parameters.hp + healAmount);
            EventRuntimeResult healResult = SetActorHp(healSession->sessionId, healedHp);
            if (healResult.Succeeded())
            {
                for (protocol::SubPacket& packet : healResult.clientSends)
                {
                    tickResult.clientSends.push_back(std::move(packet));
                }
                if (!luaRow.hpAbsorb)
                {
                    addHealEnmity(
                        mobs_,
                        prevRequest.sourceActorId,
                        luaRow.targetActorId,
                        healSession->character->parameters.hp > hpBefore ? healSession->character->parameters.hp - hpBefore : 0U,
                        StatusEnmityScale(casterSession->statusEffects, CurrentMillisecondsUtc()) *
                            EnmityMedicineEnmityScale(casterSession->statusEffects, CurrentMillisecondsUtc()));
                }
                // Divine Veil answers another player's Cure or Cura with a party regen.
                const StatusEffect* veil =
                    (static_cast<std::uint16_t>(prevRequest.commandId) == kCureCommandId ||
                     static_cast<std::uint16_t>(prevRequest.commandId) == kCuraCommandId) &&
                            luaRow.targetActorId != prevRequest.sourceActorId && !luaRow.hpAbsorb &&
                            healSession->character->parameters.hp > hpBefore
                        ? FindDefenderStatus(healSession->statusEffects, static_cast<std::uint32_t>(bahamut::StatusEffect::DivineVeil))
                        : nullptr;
                if (veil != nullptr && !veil->IsExpired(CurrentMillisecondsUtc()))
                {
                    const std::uint64_t regenMagnitude = veil->tier == 2U ? kDivineRegenMagnitudeTier2 : kDivineRegenMagnitude;
                    const std::uint8_t  veilTier       = veil->tier;
                    const TargetFind    veilFind(sessions_, mobs_, luaRow.targetActorId);
                    for (const ActorHandle& member : veilFind.FindWithinArea(
                             luaRow.targetActorId, TargetContext::Party, TargetOrigin::Target, kDivineVeilRadius, { TargetRelation::Friendly, TargetLife::Alive }))
                    {
                        const MapSession* memberSession = sessions_.FindSessionByCharacterId(member.actorId);
                        if (member.kind != TargetKind::Player || memberSession == nullptr)
                        {
                            continue;
                        }
                        EventRuntimeResult regen = AddActorStatusEffect(
                            memberSession->sessionId,
                            member.actorId,
                            static_cast<std::uint32_t>(bahamut::StatusEffect::DivineRegen),
                            veilTier,
                            regenMagnitude,
                            kDivineRegenSeconds,
                            kDivineRegenTickSeconds,
                            luaRow.targetActorId);
                        if (memberSession->sessionId == sessionId)
                        {
                            for (protocol::SubPacket& packet : regen.clientSends)
                            {
                                tickResult.clientSends.push_back(std::move(packet));
                            }
                        }
                        else
                        {
                            // The regen holder's own client shows its icon and timer.
                            for (protocol::SubPacket& packet : regen.clientSends)
                            {
                                packet.header.targetId = memberSession->sessionId;
                            }
                            tickResult.crossSessionSends.emplace_back(memberSession->sessionId, std::move(regen.clientSends));
                        }
                    }
                }
            }
        }
    }

    if (spec.has_value())
    {
        MarkNativeComboHit(battleCommandRegistry_, *casterSession, *spec, comboNow, !luaRows.empty() ? std::span<ActionResult>{ luaRows } : std::span<ActionResult>{ genericRows });
    }

    // Self buffs use the catalog status unless a Lua handler owns the effect.
    std::vector<protocol::map::CommandResult> genericWireRows;
    genericWireRows.reserve(genericRows.size());
    for (const ActionResult& grow : genericRows)
    {
        genericWireRows.push_back(ToWireCommandResult(grow));
    }
    std::vector<protocol::map::CommandResult> luaWireRows;
    luaWireRows.reserve(luaRows.size());
    for (const ActionResult& luaRow : luaRows)
    {
        luaWireRows.push_back(ToWireCommandResult(luaRow));
    }

    // The granted Parsimony instance pays once and is spent even when nothing
    // hit; a replaced or expired instance pays nothing.
    if (tickResult.finalized && prevRequest.parsimonyGeneration != 0U)
    {
        const MapSession*   holder    = sessions_.GetSession(sessionId);
        const LiveMpRule    live      = holder != nullptr
                                            ? findLiveMpRule(holder->statusEffects, CurrentMillisecondsUtc())
                                            : LiveMpRule{};
        const StatusEffect* parsimony = live.effect;
        if (parsimony != nullptr && parsimony->instanceGeneration == prevRequest.parsimonyGeneration)
        {
            // Exact integer ceil; a double product would round some exact multiples up.
            const std::uint64_t numerator =
                parsimony->tier == 2U ? live.rule->returnNumeratorTier2 : live.rule->returnNumeratorTier1;
            const std::uint32_t mp = static_cast<std::uint32_t>(std::min<std::uint64_t>(
                (parsimonyDamage * numerator + (bahamut::kMpRuleReturnDenominator - 1U)) / bahamut::kMpRuleReturnDenominator,
                0xFFFFFFFFU));
            if (mp != 0U)
            {
                static_cast<void>(AddMP(sessionId, static_cast<std::int32_t>(mp)));
                static_cast<void>(AppendActorStateAtQuicklyForAll(tickResult.clientSends, prevRequest.sourceActorId));
                protocol::map::CommandResult returned;
                returned.targetId          = prevRequest.sourceActorId;
                returned.amount            = static_cast<std::uint16_t>(std::min<std::uint32_t>(mp, 0xFFFFU));
                returned.worldMasterTextId = 33007U;
                hitRecoveryFeedback.push_back(returned);
            }
            EventRuntimeResult spent = RemoveActorStatusEffect(
                sessionId,
                prevRequest.sourceActorId,
                live.rule->id,
                parsimony->instanceGeneration,
                false,
                0U);
            tickResult.clientSends.insert(tickResult.clientSends.end(),
                                          std::make_move_iterator(spent.clientSends.begin()),
                                          std::make_move_iterator(spent.clientSends.end()));
        }
    }

    luaWireRows.insert(luaWireRows.end(), hitRecoveryFeedback.begin(), hitRecoveryFeedback.end());
    for (const PartBreakRow& broke : partBreaks)
    {
        luaWireRows[broke.rowIndex].worldMasterTextId = kPartBreakDamageTextId;
        luaWireRows[broke.rowIndex].param             = broke.nameRow;
    }
    for (const PartBreakRow& broke : partBreaks)
    {
        protocol::map::CommandResult incapacitated;
        incapacitated.targetId          = broke.targetActorId;
        incapacitated.worldMasterTextId = kPartBreakTextId;
        incapacitated.param             = broke.nameRow;
        incapacitated.hitNum            = 1;
        luaWireRows.push_back(incapacitated);
    }
    for (const std::uint32_t killedTarget : killedTargets)
    {
        (luaWireRows.empty() ? genericWireRows : luaWireRows).push_back(defeatRow(killedTarget));
    }

    EventRuntimeResult feedbackResult = SendBattleActionResult(
        sessionId,
        prevRequest.sourceActorId,
        static_cast<std::uint16_t>(prevRequest.commandId),
        feedbackAnimationId,
        !luaWireRows.empty() ? std::span<const protocol::map::CommandResult>{ luaWireRows }
        : suppressDamageRow  ? std::span<const protocol::map::CommandResult>{}
                             : std::span<const protocol::map::CommandResult>{ genericWireRows });
    if (feedbackResult.Succeeded())
    {
        tickResult.resultSent = true;
        tickResult.clientSends.insert(tickResult.clientSends.begin() + feedbackPosition,
                                      std::make_move_iterator(feedbackResult.clientSends.begin()),
                                      std::make_move_iterator(feedbackResult.clientSends.end()));
    }
    tickResult.clientSends.insert(tickResult.clientSends.begin() + feedbackPosition,
                                  std::make_move_iterator(partBreakSends.begin()),
                                  std::make_move_iterator(partBreakSends.end()));
    tickResult.clientSends.insert(tickResult.clientSends.begin() + feedbackPosition,
                                  std::make_move_iterator(killDeathSends.begin()),
                                  std::make_move_iterator(killDeathSends.end()));

    if (selfBuff && !luaSupported)
    {
        EventRuntimeResult statusResult = AddActorStatusEffect(
            sessionId,
            prevRequest.sourceActorId,
            spec->statusId,
            1U,
            0U,
            spec->statusDuration,
            0U);
        for (protocol::SubPacket& packet : statusResult.clientSends)
        {
            tickResult.clientSends.push_back(std::move(packet));
        }
    }

    if ((prevRequest.commandType == BattleCommandType::WeaponSkill ||
         prevRequest.commandType == BattleCommandType::Range) &&
        !guardedCommand)
    {
        static_cast<void>(payTp());
    }
    else if (prevRequest.commandType == BattleCommandType::Magic && !guardedMagic)
    {
        const std::uint16_t mpCost = spec.has_value() ? spec->mpCost : 0U;
        if (mpCost != 0U)
        {
            MapRuntimeResult mpResult = AddMP(sessionId, -static_cast<std::int32_t>(mpCost));
            for (protocol::SubPacket& packet : mpResult.clientSends)
            {
                tickResult.clientSends.push_back(std::move(packet));
            }
        }
    }

    if (!guardedCommand)
    {
        static_cast<void>(AppendActorStateAtQuicklyForAll(tickResult.clientSends, prevRequest.sourceActorId));
    }

    MapRuntimeResult signalResult = ResumeLuaSignal(sessionId, signalName);
    for (protocol::SubPacket& packet : signalResult.clientSends)
    {
        tickResult.clientSends.push_back(std::move(packet));
    }

    if (battleCompleteDeferred)
    {
        MapRuntimeResult completed = ResumeLuaSignal(sessionId, "battleComplete");
        for (protocol::SubPacket& packet : completed.clientSends)
        {
            tickResult.clientSends.push_back(std::move(packet));
        }
    }

    if (MapSession* comboSession = sessions_.GetSession(sessionId);
        comboSession != nullptr)
    {
        comboSession->naturalRecoveryInterrupted = true;
        if (updatesComboChain(prevRequest.commandType))
        {
            comboSession->lastBattleCommandId   = prevRequest.commandId;
            comboSession->lastBattleCommandAtMs = CurrentMillisecondsUtc();
            // A step opens the chain only when it landed, from step 1 or from a
            // valid follow-up, and names a follow-up. Any other weaponskill,
            // ranged skill or spell ends it with loss text 30331.
            const bool landed =
                std::any_of(luaRows.begin(), luaRows.end(), [](const ActionResult& row)
                            {
                                return row.landed;
                            }) ||
                std::any_of(genericRows.begin(), genericRows.end(), [](const ActionResult& row)
                            {
                                return row.landed;
                            });
            const bool opensCombo =
                landed && comboSession->Hp() > 0U && spec.has_value() && spec->comboStep > 0 && (spec->comboId1 != 0U || spec->comboId2 != 0U) &&
                (spec->comboStep == 1 || comboNow);

            const auto         comboStatusId = static_cast<std::uint32_t>(bahamut::StatusEffect::Combo);
            EventRuntimeResult comboResult =
                opensCombo ? AddActorStatusEffect(sessionId, prevRequest.sourceActorId, comboStatusId, 1U, 0U, static_cast<std::uint32_t>(kComboWindowMs / 1000U), 0U)
                           : RemoveActorStatusEffect(sessionId, prevRequest.sourceActorId, comboStatusId, 0U, false, 0U);
            tickResult.clientSends.insert(tickResult.clientSends.end(),
                                          std::make_move_iterator(comboResult.clientSends.begin()),
                                          std::make_move_iterator(comboResult.clientSends.end()));
        }
    }

    for (const MapLuaRuntimeAction& offer : recordedRaiseOffers)
    {
        MapSession*       offered = sessions_.FindSessionByCharacterId(offer.actorId);
        const MapSession* caster  = sessions_.FindSessionByCharacterId(prevRequest.sourceActorId);
        if (tickResult.finalized && prevRequest.commandType == BattleCommandType::Magic && prevRequest.validTargetHandle.has_value() &&
            offer.actorId == prevRequest.targetActorId && offered != nullptr && caster != nullptr && caster->character.has_value() &&
            TargetFind(sessions_, mobs_, prevRequest.sourceActorId).IsValidTarget(*prevRequest.validTargetHandle, { TargetRelation::Friendly, TargetLife::Dead }))
        {
            static_cast<void>(OfferRaise(offered->sessionId, prevRequest.sourceActorId, offer.suppressRaisePenalty));
        }
    }
    return tickResult;
}

MapBattleCommandTickResult MapRuntime::ResolvePlayerBattleCommand(
    const std::uint32_t sessionId, const BattleCommandRequest& request, const std::uint64_t executionEpoch, const std::uint64_t nowMillis)
{
    MapSession* session = sessions_.GetSession(sessionId);
    if (session == nullptr || !session->activeBattleCommand.BeginResolution(executionEpoch))
    {
        return {};
    }
    if (ControlPreventsCommand(session->statusEffects, request.commandType, nowMillis) ||
        (request.commandType != BattleCommandType::Item && nowMillis < session->raiseCommandLockUntilMs) ||
        (request.commandType != BattleCommandType::Item &&
         ParalysisInterruptionChance(session->statusEffects) > 0.0 &&
         DolRandom01() < ParalysisInterruptionChance(session->statusEffects)))
    {
        MapBattleCommandTickResult interrupted;
        CancelPlayerBattleCommand(*session, interrupted.clientSends, CurrentMillisecondsUtc());
        session->activeBattleCommand.EndResolution(executionEpoch);
        return interrupted;
    }
    const auto* targetMob    = mobs_.Get(request.targetActorId);
    const auto* targetPlayer = sessions_.FindSessionByCharacterId(request.targetActorId);
    // Transfixion hides its bearer from others, never from itself.
    if (request.targetActorId != request.sourceActorId &&
        ((targetMob != nullptr && ControlPrevents(targetMob->statusEffects, ControlPrevent::Target, nowMillis)) ||
         (targetPlayer != nullptr && ControlPrevents(targetPlayer->statusEffects, ControlPrevent::Target, nowMillis))))
    {
        MapBattleCommandTickResult interrupted;
        CancelPlayerBattleCommand(*session, interrupted.clientSends, nowMillis);
        session->activeBattleCommand.EndResolution(executionEpoch);
        return interrupted;
    }
    const auto                 registration      = session->registrationGeneration;
    const auto                 worldRegistration = session->worldRegistrationGeneration;
    MapBattleCommandTickResult result            = ResolveWeaponSkillOrAbility(sessionId, request);
    session                                      = sessions_.GetSession(sessionId);
    if (session != nullptr && session->registrationGeneration == registration &&
        session->worldRegistrationGeneration == worldRegistration)
    {
        // Only a produced result holds the floor; a resolution that cancels
        // or refuses before sending one leaves the next press unthrottled.
        if ((request.commandType == BattleCommandType::Ability ||
             request.commandType == BattleCommandType::Magic ||
             request.commandType == BattleCommandType::WeaponSkill) &&
            (result.resultSent || result.finalized))
        {
            session->activeBattleCommand.HoldResultFloor(nowMillis + kPlayerCommandResultFloorMs);
            // A swing landing while the command result still plays overrides its animation.
            const std::optional<BattleCommandSpec> spec =
                battleCommandRegistry_.Lookup(static_cast<std::uint16_t>(request.commandId));
            const std::uint64_t holdMs =
                spec.has_value() && spec->animationDurationMs != 0U
                    ? spec->animationDurationMs
                    : kPlayerCommandResultFloorMs;
            session->activeBattleCommand.HoldAutoAttack(nowMillis + holdMs);
        }
        session->activeBattleCommand.EndResolution(executionEpoch);
    }
    return result;
}

void MapRuntime::AppendBattleCommandRefusal(
    std::vector<protocol::SubPacket>& sends, const std::uint32_t sessionId, const std::uint16_t commandId, const std::uint32_t targetActorId, const MapCastBattleCommandError error)
{
    EventRuntimeResult refusalResult;
    if (error == MapCastBattleCommandError::NotActive)
    {
        refusalResult = SendGameMessage(sessionId, kWorldMasterActorId, kWorldMasterActorId, kNotActiveTextId, protocol::map::kMessageTypeSystem);
    }
    else if (const auto textId = resolveCommandRefusalTextId(error); textId.has_value())
    {
        MapSession*                  session = sessions_.GetSession(sessionId);
        protocol::map::CommandResult refusal;
        // The client drops a line whose target resolves to no actor (xivl-decomp:docs/resource/battle-log-line-path.md
        // BL-01). Sending its null handle instead is client safety; the retail value is unknown.
        const bool targetLive                                  = session != nullptr && session->character &&
                                                                 (targetActorId == session->character->id || mobs_.Get(targetActorId) != nullptr ||
                                                                  sessions_.FindSessionByCharacterId(targetActorId) != nullptr ||
                                                                  FindContentActor(*session, targetActorId) != nullptr ||
                                                                  std::ranges::find(session->streamedActorIds, targetActorId) != session->streamedActorIds.end());
        refusal.targetId                                       = targetLive ? targetActorId : kNullActorHandle;
        refusal.worldMasterTextId                              = *textId;
        const std::array<protocol::map::CommandResult, 1> rows = { refusal };
        refusalResult                                          = SendBattleActionResult(
            sessionId, session != nullptr && session->character ? session->character->id : sessionId, commandId, 0U, std::span<const protocol::map::CommandResult>{ rows });
    }
    if (refusalResult.Succeeded())
    {
        sends.insert(sends.end(), std::make_move_iterator(refusalResult.clientSends.begin()), std::make_move_iterator(refusalResult.clientSends.end()));
    }
}

MapBattleCommandTickResult MapRuntime::DrainPendingPlayerBattleCommand(
    const std::uint32_t sessionId, const std::uint64_t nowMillis)
{
    MapBattleCommandTickResult result;
    MapSession*                session = sessions_.GetSession(sessionId);
    if (session == nullptr || !session->character || !session->zoneInComplete ||
        session->updatesLocked || session->activeBattleCommand.InResultFloor(nowMillis))
    {
        return result;
    }
    if (session->castWaitingForStopSince && session->activeBattleCommand.HasPendingPlayerCommand() &&
        session->moveState != 0U &&
        nowMillis < *session->castWaitingForStopSince + kCastMovementGraceMs)
    {
        return result;
    }
    session->castWaitingForStopSince.reset();
    if (!session->activeBattleCommand.BeginPendingDrain())
    {
        return result;
    }
    const auto registration      = session->registrationGeneration;
    const auto worldRegistration = session->worldRegistrationGeneration;
    // Take before admission; a refused input is not retained for another tick.
    const auto input = session->activeBattleCommand.TakePendingPlayerCommand();
    if (input && input->registrationGeneration == registration &&
        input->worldRegistrationGeneration == worldRegistration &&
        input->caster.actorId == session->character->id &&
        input->classId == session->character->parameters.mainSkill &&
        input->level == session->character->parameters.mainSkillLevel &&
        input->job == session->character->currentJob && input->zone == session->zoneId &&
        input->contentGroup == session->currentContentGroupId &&
        input->contentInstance == session->character->currentContentInstanceId &&
        input->privateArea == session->character->currentPrivateArea &&
        input->privateAreaType == session->character->currentPrivateAreaType)
    {
        const auto                 spec = battleCommandRegistry_.Lookup(input->commandId);
        const TargetFind           find(sessions_, mobs_, input->caster.actorId);
        MapCastBattleCommandResult admission;
        admission.commandId     = input->commandId;
        admission.targetActorId = input->target.actorId;
        if (!spec || spec->commandType != input->commandType || spec->scriptName != input->scriptName)
        {
            admission.error = MapCastBattleCommandError::CommandNotAvailable;
        }
        else if (!find.IsValidTarget(input->caster, { TargetRelation::Self, TargetLife::Alive }) ||
                 !find.IsValidTarget(input->target, input->targetFilter))
        {
            admission.error = MapCastBattleCommandError::MissingTarget;
        }
        else
        {
            admission = ProcessPlayerCommandRequest(sessionId, input->commandId, input->target.actorId, nowMillis, false);
        }
        result.clientSends = std::move(admission.clientSends);
        session            = sessions_.GetSession(sessionId);
        if (session != nullptr && session->registrationGeneration == registration &&
            session->worldRegistrationGeneration == worldRegistration)
        {
            if (!admission.Succeeded())
            {
                AppendBattleCommandRefusal(result.clientSends, sessionId, input->commandId, input->target.actorId, admission.error);
            }
            else if (admission.admission == MapBattleCommandAdmission::Started)
            {
                const auto request = session->activeBattleCommand.CurrentRequest();
                const auto epoch   = session->activeBattleCommand.ExecutionEpoch();
                if (session->activeBattleCommand.ResolveAnimatingImmediately(nowMillis))
                {
                    auto resolved = ResolvePlayerBattleCommand(sessionId, request, epoch, nowMillis);
                    if (resolved.error != MapBattleCommandTickError::None)
                    {
                        return resolved;
                    }
                    result.finalized = resolved.finalized;
                    result.clientSends.insert(result.clientSends.end(),
                                              std::make_move_iterator(resolved.clientSends.begin()),
                                              std::make_move_iterator(resolved.clientSends.end()));
                    result.crossSessionSends = std::move(resolved.crossSessionSends);
                }
            }
        }
    }
    session = sessions_.GetSession(sessionId);
    if (session != nullptr && session->registrationGeneration == registration &&
        session->worldRegistrationGeneration == worldRegistration)
    {
        session->activeBattleCommand.EndPendingDrain();
    }
    return result;
}

MapBattleCommandTickResult MapRuntime::TickBattleCommandsAt(
    const std::uint32_t sessionId,
    const std::uint64_t nowMillis)
{
    MapBattleCommandTickResult tickResult;
    MapSession*                session = sessions_.GetSession(sessionId);
    if (session == nullptr)
    {
        tickResult.error = MapBattleCommandTickError::MissingSession;
        return tickResult;
    }

    if (!session->character.has_value())
    {
        tickResult.error = MapBattleCommandTickError::MissingCharacter;
        return tickResult;
    }

    ReconcileConfirmationOffers(*session, nowMillis);

    if (session->playerState != PlayerLifeState::Normal)
    {
        session->activeBattleCommand.ClearPendingPlayerCommand();
        return tickResult;
    }

    if (ControlPreventsCommand(session->statusEffects, session->activeBattleCommand.CurrentRequest().commandType, nowMillis) ||
        (session->activeBattleCommand.CurrentRequest().commandType != BattleCommandType::Item && nowMillis < session->raiseCommandLockUntilMs))
    {
        CancelPlayerBattleCommand(*session, tickResult.clientSends, nowMillis);
        return tickResult;
    }

    const auto                     registration      = session->registrationGeneration;
    const auto                     worldRegistration = session->worldRegistrationGeneration;
    const auto                     executionEpoch    = session->activeBattleCommand.ExecutionEpoch();
    BattleCommandStateMachine&     stateMachine      = session->activeBattleCommand;
    const BattleCommandRequest     prevRequest       = stateMachine.CurrentRequest();
    const BattleCommandTransitions transitions       = stateMachine.UpdateWithTransitions(nowMillis);
    // An instant spell (Presence of Mind) skips Casting, so its resolution
    // rides the animation transition instead of castCompleted.
    const bool instantMagicDue = transitions.actionDue && !transitions.castCompleted &&
                                 prevRequest.commandType == BattleCommandType::Magic &&
                                 stateMachine.CastDurationMs() == 0U;
    if (transitions.castCompleted || instantMagicDue)
    {
        if (prevRequest.commandType == BattleCommandType::Magic)
        {
            MapBattleCommandTickResult resolved =
                ResolvePlayerBattleCommand(sessionId, prevRequest, executionEpoch, nowMillis);
            if (resolved.error != MapBattleCommandTickError::None)
            {
                return resolved;
            }
            for (protocol::SubPacket& packet : resolved.clientSends)
            {
                tickResult.clientSends.push_back(std::move(packet));
            }
            tickResult.finalized = resolved.finalized;
            tickResult.crossSessionSends.insert(tickResult.crossSessionSends.end(),
                                                std::make_move_iterator(resolved.crossSessionSends.begin()),
                                                std::make_move_iterator(resolved.crossSessionSends.end()));
        }
    }

    // Resolve from the transition event so a large tick crossing
    // Animating->Recasting->Idle still resolves exactly once.
    if (transitions.actionDue && prevRequest.commandType != BattleCommandType::Magic)
    {
        MapBattleCommandTickResult resolved =
            ResolvePlayerBattleCommand(sessionId, prevRequest, executionEpoch, nowMillis);
        if (resolved.error != MapBattleCommandTickError::None)
        {
            return resolved;
        }
        for (protocol::SubPacket& packet : resolved.clientSends)
        {
            tickResult.clientSends.push_back(std::move(packet));
        }
        tickResult.finalized = resolved.finalized;
        tickResult.crossSessionSends.insert(tickResult.crossSessionSends.end(),
                                            std::make_move_iterator(resolved.crossSessionSends.begin()),
                                            std::make_move_iterator(resolved.crossSessionSends.end()));
    }

    session = sessions_.GetSession(sessionId);
    if (session == nullptr || !session->character ||
        session->registrationGeneration != registration ||
        session->worldRegistrationGeneration != worldRegistration)
    {
        return tickResult;
    }
    auto pending = DrainPendingPlayerBattleCommand(sessionId, nowMillis);
    if (pending.error != MapBattleCommandTickError::None)
    {
        tickResult.error = pending.error;
        tickResult.clientSends.clear();
        tickResult.crossSessionSends.clear();
        return tickResult;
    }
    tickResult.finalized = tickResult.finalized || pending.finalized;
    tickResult.clientSends.insert(tickResult.clientSends.end(),
                                  std::make_move_iterator(pending.clientSends.begin()),
                                  std::make_move_iterator(pending.clientSends.end()));
    tickResult.crossSessionSends.insert(tickResult.crossSessionSends.end(),
                                        std::make_move_iterator(pending.crossSessionSends.begin()),
                                        std::make_move_iterator(pending.crossSessionSends.end()));
    session = sessions_.GetSession(sessionId);
    if (session == nullptr || !session->character ||
        session->registrationGeneration != registration ||
        session->worldRegistrationGeneration != worldRegistration)
    {
        return tickResult;
    }

    if (ControlPreventsCommand(session->statusEffects, BattleCommandType::AutoAttack, nowMillis) ||
        nowMillis < session->raiseCommandLockUntilMs)
    {
        return tickResult;
    }

    if (session->castWaitingForStopSince && session->activeBattleCommand.HasPendingPlayerCommand())
    {
        return tickResult;
    }

    const bool engaged =
        session->isAutoAttackEnabled && session->attackTarget != protocol::map::kSetTargetNoAttackTarget &&
        session->character->actorState == protocol::map::kSetActorStateActive;
    if (!engaged)
    {
        return tickResult;
    }

    if (IsFriendlyAttackTarget(*session, session->attackTarget) ||
        IsUnattackableTarget(session->attackTarget))
    {
        EventRuntimeResult disengage = DisengagePlayer(sessionId);
        if (disengage.Succeeded())
        {
            for (protocol::SubPacket& packet : disengage.clientSends)
            {
                tickResult.clientSends.push_back(std::move(packet));
            }
        }
        session->attackTarget        = protocol::map::kSetTargetNoAttackTarget;
        session->isAutoAttackEnabled = false;
        return tickResult;
    }

    if (const auto* target = mobs_.Get(session->attackTarget);
        target != nullptr && ControlPrevents(target->statusEffects, ControlPrevent::Target, nowMillis))
    {
        return tickResult;
    }
    if (const auto* target = sessions_.FindSessionByCharacterId(session->attackTarget);
        target != nullptr && ControlPrevents(target->statusEffects, ControlPrevent::Target, nowMillis))
    {
        return tickResult;
    }

    // A target that resolves to neither a live mob nor a player has
    // despawned (content teardown, corpse removal). Disengage instead of
    // swinging at nothing forever. Non-mob attackables (spawnActor
    // props, GM spawns) sheathe here too.
    if (mobs_.Get(session->attackTarget) == nullptr &&
        sessions_.FindSessionByCharacterId(session->attackTarget) == nullptr)
    {
        EventRuntimeResult disengage = DisengagePlayer(sessionId);
        if (disengage.Succeeded())
        {
            for (protocol::SubPacket& packet : disengage.clientSends)
            {
                tickResult.clientSends.push_back(std::move(packet));
            }
        }
        session->currentTarget       = kInvalidActorId;
        session->attackTarget        = protocol::map::kSetTargetNoAttackTarget;
        session->isAutoAttackEnabled = false;
        return tickResult;
    }

    // A queued command goes ahead of the next swing, and a corpse takes no swings.
    const MobState* swingMob = mobs_.Get(session->attackTarget);
    if (session->activeBattleCommand.IsExecuting() ||
        session->activeBattleCommand.HasPendingPlayerCommand() ||
        session->activeBattleCommand.AutoAttackHeld(nowMillis) ||
        (swingMob != nullptr && swingMob->currentAIState == MobAIState::Dead))
    {
        return tickResult;
    }

    const std::uint64_t              lastAttackAt  = session->activeBattleCommand.LastAttackAt();
    const PlayerAutoAttackWeaponData weapon        = playerAutoAttackWeapon(*session, luaRuntime_);
    const std::uint64_t              attackDelayMs = StatusAdjustedAttackDelay(
        weapon.delayMs, session->statusEffects, GetActorModifier(*session, session->character->id, 59U));
    if (nowMillis < lastAttackAt || nowMillis - lastAttackAt < attackDelayMs)
    {
        return tickResult;
    }

    const std::uint32_t              sourceActorId = session->character->id;
    const TargetFind                 targetFind(sessions_, mobs_, sourceActorId);
    const std::optional<ActorHandle> targetHandle = targetFind.FindSingleTarget(
        session->attackTarget,
        { TargetRelation::Hostile, TargetLife::Alive });
    if (!targetHandle.has_value())
    {
        // Retail leaves the player drawn when the target dies and sends
        // nothing; the next target needs a new attack selection.
        session->attackTarget        = protocol::map::kSetTargetNoAttackTarget;
        session->isAutoAttackEnabled = false;
        return tickResult;
    }

    const MobState*          rangeTargetMob     = targetHandle->kind == TargetKind::Mob
                                                      ? mobs_.Get(targetHandle->actorId)
                                                      : nullptr;
    const MapSession*        rangeTargetSession = rangeTargetMob == nullptr
                                                      ? sessions_.FindSessionByCharacterId(targetHandle->actorId)
                                                      : nullptr;
    const CharacterPosition& targetPosition =
        rangeTargetMob != nullptr ? rangeTargetMob->position : rangeTargetSession->character->position;

    const CharacterPosition&   sourcePosition = session->character->position;
    const battle::CombatHitbox sourceHitbox{ battle::BodyRadius(*session), 0.0 };
    const battle::CombatHitbox targetHitbox{
        rangeTargetMob != nullptr ? battle::BodyRadius(*rangeTargetMob) : battle::BodyRadius(*rangeTargetSession), 0.0
    };
    const double effectiveRange = battle::GetAttackRange(
        sourcePosition,
        targetPosition,
        weapon.baseRange,
        sourceHitbox,
        targetHitbox);
    const double horizontalDistance =
        battle::HorizontalDistance(sourcePosition, targetPosition);
    if (!std::isfinite(horizontalDistance) || !std::isfinite(effectiveRange) ||
        horizontalDistance > effectiveRange ||
        !battle::WithinAutoAttackHeight(sourcePosition, targetPosition))
    {
        return tickResult;
    }
    const bool bowShot =
        weapon.isBow &&
        horizontalDistance > battle::GetAttackRange(sourcePosition, targetPosition, battle::kMeleeReach, sourceHitbox, targetHitbox);
    const std::uint32_t swingAnimationId =
        bowShot ? kBowShotAutoAttackAnimationId : kPlayerAutoAttackAnimationId;

    // A due swing with the target behind is skipped; retail says 32537 once and keeps
    // the swing ready for when the player turns back [RCAP].
    if (!battle::IsFacingTarget(sourcePosition, targetPosition))
    {
        if (!session->autoAttackFacingRefused)
        {
            session->autoAttackFacingRefused = true;
            EventRuntimeResult refusal       = SendGameMessageWithActor(
                sessionId, sourceActorId, sourceActorId, kWorldMasterActorId, kTargetNotInFrontTextId, static_cast<std::uint8_t>(protocol::map::kMessageTypeSystem));
            for (protocol::SubPacket& packet : refusal.clientSends)
            {
                tickResult.clientSends.push_back(std::move(packet));
            }
        }
        return tickResult;
    }
    session->autoAttackFacingRefused = false;

    BattleCommandRequest autoAttackRequest;
    autoAttackRequest.sourceActorId = sourceActorId;
    autoAttackRequest.targetActorId = session->attackTarget;
    autoAttackRequest.commandType   = BattleCommandType::AutoAttack;
    autoAttackRequest.commandId     = static_cast<std::uint32_t>(bahamut::Command::AutoAttack);
    autoAttackRequest.queuedAt      = nowMillis;

    std::vector<ActionResult> rows;
    if (luaRuntime_ != nullptr)
    {
        const std::uint32_t   zoneId = session->zoneId;
        std::string_view      zoneName;
        const ZoneDefinition* zone = zoneRegistry_.GetZone(zoneId);
        if (zone != nullptr)
        {
            zoneName = zone->zoneName;
        }

        BattleCommandDispatchStats dispatchStats;
        if (session->character.has_value())
        {
            dispatchStats.sourceTraitIds = ActivePlayerTraitIds(*session->character, commandAcquisition_);
        }
        dispatchStats.sourceAccuracy          = session->accuracy;
        dispatchStats.sourceWeaponDamagePower = weapon.damagePower;
        dispatchStats.sourceWeaponFrequency   = weapon.frequency;
        FillPhysicalDispatchStats(
            dispatchStats, *session, static_cast<std::uint32_t>(weapon.delayMs));
        const std::uint16_t swingSourceLevel =
            session->character.has_value()
                ? std::max<std::uint16_t>(
                      session->character->parameters.mainSkillLevel, 1U)
                : 1U;
        if (const MobState* targetMob = mobs_.Get(session->attackTarget);
            targetMob != nullptr)
        {
            dispatchStats.targetEvasion  = targetMob->evasion;
            dispatchStats.targetDefense  = targetMob->defense;
            dispatchStats.targetVitality = targetMob->vitality;
            FillCritDispatchStats(
                dispatchStats,
                *session,
                *targetMob,
                swingSourceLevel,
                std::max<std::uint16_t>(targetMob->level, 1U));
        }
        else if (const MapSession* targetSession =
                     sessions_.FindSessionByCharacterId(session->attackTarget);
                 targetSession != nullptr)
        {
            dispatchStats.targetEvasion  = targetSession->evasion;
            dispatchStats.targetDefense  = targetSession->defense;
            dispatchStats.targetVitality = targetSession->vitality;
            const std::uint16_t swingTargetLevel =
                targetSession->character.has_value()
                    ? std::max<std::uint16_t>(
                          targetSession->character->parameters.mainSkillLevel, 1U)
                    : 1U;
            FillCritDispatchStats(
                dispatchStats, *session, *targetSession, swingSourceLevel, swingTargetLevel);
        }

        ApplyCombatStatModifiers(
            dispatchStats, sessions_, mobs_, sourceActorId, session->attackTarget);
        MapLuaRuntimeStatus luaStatus = luaRuntime_->FireBattleCommand(
            *session, zoneId, zoneName, autoAttackRequest, dispatchStats);
        if (rejectIncompleteBattleCallback(*luaRuntime_, luaStatus))
        {
            // The attempted swing still spends its cadence; it produces no rows, TP or result.
            session->activeBattleCommand.MarkAutoAttacked(nowMillis, attackDelayMs);
            return tickResult;
        }
        if (luaStatus.Succeeded() && luaStatus.executed)
        {
            for (const MapLuaRuntimeAction& runtimeAction : luaStatus.runtimeActions)
            {
                if (runtimeAction.kind == MapLuaRuntimeActionKind::PushActionResult)
                {
                    ActionResult row;
                    row.targetActorId  = runtimeAction.targetActorId;
                    row.amount         = runtimeAction.actionAmount;
                    row.hitNum         = static_cast<std::uint8_t>(rows.size() + 1U);
                    row.enmityModifier = runtimeAction.actionEnmityModifier;
                    row.hitDirection   = ComputeHitDirection(sourcePosition, targetPosition);
                    if (runtimeAction.actionWasCrit && runtimeAction.actionAmount > 0U)
                    {
                        row.resolution = ActionResolution::Critical;
                    }
                    rows.push_back(row);
                }
            }
            // Status changes the swing queued, such as a Raging Strike reset on
            // a miss, reach native state before the next swing reads it.
            MapLuaRuntimeStatus statusChanges = luaStatus;
            std::erase_if(
                statusChanges.runtimeActions,
                [](const MapLuaRuntimeAction& action)
                {
                    return action.kind != MapLuaRuntimeActionKind::StatusEffectUpdate;
                });
            if (!statusChanges.runtimeActions.empty())
            {
                MapRuntimeResult changeResult;
                static_cast<void>(ApplyLuaRuntimeActions(changeResult, statusChanges));
                tickResult.clientSends.insert(
                    tickResult.clientSends.end(),
                    std::make_move_iterator(changeResult.clientSends.begin()),
                    std::make_move_iterator(changeResult.clientSends.end()));
            }
        }
        // A missed swing opens the attacker's timing command window.
        if (std::any_of(rows.begin(), rows.end(), [&](const ActionResult& row)
                        {
                            return row.targetActorId == session->attackTarget && row.amount == 0U;
                        }))
        {
            SetTimingCommandFlag(*session, TimingCommandFlag::Miss, nowMillis);
        }
    }

    // The swing goes out before DamageMob applies the target's damage-taken
    // modifiers, so the shown amounts take them here.
    std::vector<ActionResult> shownRows = rows;
    for (ActionResult& row : shownRows)
    {
        if (const MobState* mob = mobs_.Get(row.targetActorId); mob != nullptr && row.amount != 0U)
        {
            row.amount = static_cast<std::uint16_t>(std::min<std::uint32_t>(ScaleMobDamageTaken(*mob, row.amount, true), 0xFFFFU));
        }
    }
    std::vector<protocol::map::CommandResult> wireRows =
        BuildHitFieldWireRows(shownRows, mobs_, sessions_);

    EventRuntimeResult battleResult = SendBattleActionResult(
        sessionId,
        sourceActorId,
        static_cast<std::uint32_t>(bahamut::Command::AutoAttack),
        swingAnimationId,
        std::span<const protocol::map::CommandResult>{ wireRows });

    const std::size_t swingResultPosition = tickResult.clientSends.size();
    std::size_t       swingResultCount    = 0U;
    if (battleResult.Succeeded())
    {
        swingResultCount = battleResult.clientSends.size();
        for (protocol::SubPacket& packet : battleResult.clientSends)
        {
            tickResult.clientSends.push_back(std::move(packet));
        }
    }
    session->activeBattleCommand.MarkAutoAttacked(nowMillis, attackDelayMs);
    if ((ParalysisInterruptionChance(session->statusEffects) > 0.0 &&
         DolRandom01() < ParalysisInterruptionChance(session->statusEffects)))
    {
        return tickResult;
    }

    const std::uint32_t swingTargetActorId = session->attackTarget;
    std::uint32_t       damageSum          = 0U;
    for (const ActionResult& row : rows)
    {
        if (row.targetActorId == swingTargetActorId)
        {
            damageSum += row.amount;
        }
    }
    // Base-hit integer shares sum to one swing; kicks earn half.
    // TP yield uses the base delay. Delay changes alter cadence only.
    const std::int32_t  storeTp   = session->character->parameters.storeTp + GetActorModifier(*session, sourceActorId, kStoreTpModifierId);
    const std::uint16_t swingGain = CalculateSwingTpGain(weapon.delayMs, storeTp);
    const std::uint16_t kickGain  = static_cast<std::uint16_t>(
        std::lround(static_cast<double>(swingGain) * kExtraHitTpScale));
    std::uint32_t       attackerTpGain = 0U;
    const std::uint32_t baseHits       = weapon.frequency;
    const auto          countHit       = [&](const ActionResult& row)
    {
        const std::uint32_t hit  = std::max<std::uint32_t>(1U, row.hitNum);
        const auto          gain = hit <= baseHits
                                       ? static_cast<std::uint16_t>(swingGain * hit / baseHits - swingGain * (hit - 1U) / baseHits)
                                       : kickGain;
        attackerTpGain += ScaleTpGain(gain, ActiveMapSettings().playerTpGainMult);
    };
    std::uint32_t appliedDamage = 0U;
    const bool    mobTarget     = mobs_.Get(swingTargetActorId) != nullptr;
    if (damageSum > 0U && mobTarget)
    {
        // Every landed row is its own hit, so defender TP, retaliation and
        // interrupts follow per row. Rows after the kill never land.
        bool                             damageApplied = false;
        std::vector<protocol::SubPacket> swingDeathState;
        for (const ActionResult& row : rows)
        {
            if (row.targetActorId != swingTargetActorId || row.amount == 0U)
            {
                continue;
            }
            const MobState* swingTarget = mobs_.Get(swingTargetActorId);
            if (swingTarget == nullptr || swingTarget->currentAIState == MobAIState::Dead)
            {
                break;
            }
            appliedDamage += row.amount;
            countHit(row);
            const NormalInventoryOwner attackerOwner(*session);
            MapMobDamageResult         damageResult = DamageMob(
                swingTargetActorId, sourceActorId, row.amount, DamageActionType::AutoAttack, false, 1U, true, false, 0U, false, false, row.enmityModifier);
            session = attackerOwner.Find(sessions_);
            if (damageResult.error == MapMobDamageError::OwnerLost || session == nullptr)
            {
                tickResult.error = MapBattleCommandTickError::MissingSession;
                tickResult.clientSends.clear();
                tickResult.crossSessionSends.clear();
                return tickResult;
            }
            damageApplied = damageApplied || damageResult.Succeeded();
            if (const auto heal = ApplyPlayerHitStances(*session, row, BattleCommandType::AutoAttack, damageResult.postReactionDamage, true, tickResult.clientSends); heal.has_value())
            {
                if (auto packet = protocol::map::BuildCommandResultX01Packet(sourceActorId, 0x7C000062U, 0U, *heal))
                {
                    tickResult.clientSends.push_back(std::move(*packet));
                }
            }
            if (std::vector<protocol::SubPacket> death = takeMobDeathState(damageResult, swingTargetActorId); !death.empty())
            {
                swingDeathState = std::move(death);
            }
            for (protocol::SubPacket& packet : damageResult.clientSends)
            {
                tickResult.clientSends.push_back(std::move(packet));
            }
        }
        // The swing result already went out; rebuild it with the defeat row and put the
        // death ahead of it.
        if (!swingDeathState.empty() && swingResultCount != 0U)
        {
            wireRows.push_back(defeatRow(swingTargetActorId));
            EventRuntimeResult killingSwing = SendBattleActionResult(
                sessionId,
                sourceActorId,
                static_cast<std::uint32_t>(bahamut::Command::AutoAttack),
                swingAnimationId,
                std::span<const protocol::map::CommandResult>{ wireRows });
            if (killingSwing.Succeeded())
            {
                const auto first = tickResult.clientSends.begin() + static_cast<std::ptrdiff_t>(swingResultPosition);
                tickResult.clientSends.erase(first, first + static_cast<std::ptrdiff_t>(swingResultCount));
                killingSwing.clientSends.insert(killingSwing.clientSends.begin(),
                                                std::make_move_iterator(swingDeathState.begin()),
                                                std::make_move_iterator(swingDeathState.end()));
                tickResult.clientSends.insert(tickResult.clientSends.begin() + static_cast<std::ptrdiff_t>(swingResultPosition),
                                              std::make_move_iterator(killingSwing.clientSends.begin()),
                                              std::make_move_iterator(killingSwing.clientSends.end()));
                swingDeathState.clear();
            }
        }
        if (!swingDeathState.empty())
        {
            tickResult.clientSends.insert(tickResult.clientSends.begin() + static_cast<std::ptrdiff_t>(swingResultPosition),
                                          std::make_move_iterator(swingDeathState.begin()),
                                          std::make_move_iterator(swingDeathState.end()));
        }
        static_cast<void>(AppendActorStateAtQuicklyForAll(
            tickResult.clientSends, swingTargetActorId));

        if (damageApplied && session->character.has_value())
        {
            const StatusEffect* surge =
                FindDefenderStatus(session->statusEffects, static_cast<std::uint32_t>(bahamut::StatusEffect::LifeSurgeIii));
            std::uint32_t healPercent = 30U;
            if (surge == nullptr)
            {
                surge       = FindDefenderStatus(session->statusEffects, static_cast<std::uint32_t>(bahamut::StatusEffect::LifeSurgeIi));
                healPercent = 20U;
            }
            if (surge == nullptr)
            {
                surge       = FindDefenderStatus(session->statusEffects, static_cast<std::uint32_t>(bahamut::StatusEffect::LifeSurgeI));
                healPercent = 10U;
            }
            if (surge != nullptr)
            {
                if (surge->tier == 2U)
                {
                    healPercent += 20U;
                }
                const std::uint32_t heal = static_cast<std::uint32_t>(
                    (static_cast<std::uint64_t>(appliedDamage) * healPercent) / 100U + 1U);
                const std::uint32_t healedHp = static_cast<std::uint32_t>(
                    std::min<std::uint64_t>(
                        session->character->parameters.hpMax,
                        static_cast<std::uint64_t>(session->character->parameters.hp) + heal));
                EventRuntimeResult healResult = SetActorHp(sessionId, healedHp);
                for (protocol::SubPacket& packet : healResult.clientSends)
                {
                    tickResult.clientSends.push_back(std::move(packet));
                }
            }
        }
    }

    // Quelling Strike: a swing that happened ends the status after its rows
    // carried the enmity scale; a landed one adds the magnitude to its TP.
    std::int32_t quellingTp = 0;
    if (const StatusEffect* quelling = FindDefenderStatus(
            session->statusEffects, static_cast<std::uint32_t>(bahamut::StatusEffect::QuellingStrike));
        quelling != nullptr && !quelling->IsExpired(nowMillis) && !rows.empty())
    {
        quellingTp                  = static_cast<std::int32_t>(quelling->magnitude);
        EventRuntimeResult consumed = RemoveActorStatusEffect(
            sessionId,
            sourceActorId,
            static_cast<std::uint32_t>(bahamut::StatusEffect::QuellingStrike),
            0U,
            false,
            0U);
        tickResult.clientSends.insert(tickResult.clientSends.end(),
                                      std::make_move_iterator(consumed.clientSends.begin()),
                                      std::make_move_iterator(consumed.clientSends.end()));
    }

    MapRuntimeResult attackSignalResult =
        ResumeLuaSignal(sessionId, "playerAttack");
    for (protocol::SubPacket& packet : attackSignalResult.clientSends)
    {
        tickResult.clientSends.push_back(std::move(packet));
    }

    if (damageSum > 0U)
    {
        // A target that is not a mob has no kill to cut the rows short.
        if (!mobTarget)
        {
            for (const ActionResult& row : rows)
            {
                if (row.targetActorId == swingTargetActorId && row.amount > 0U)
                {
                    countHit(row);
                }
            }
        }
        MapRuntimeResult tpResult = AddTP(sessionId, static_cast<std::int32_t>(attackerTpGain) + quellingTp);
        for (protocol::SubPacket& packet : tpResult.clientSends)
        {
            tickResult.clientSends.push_back(std::move(packet));
        }
    }
    static_cast<void>(AppendActorStateAtQuicklyForAll(
        tickResult.clientSends, sourceActorId));

    return tickResult;
}

namespace
{

[[nodiscard]] std::optional<std::uint16_t> resolveCommandRefusalTextId(
    MapCastBattleCommandError error) noexcept
{
    switch (error)
    {
        case MapCastBattleCommandError::InsufficientTp:
            return kInsufficientTpTextId;
        case MapCastBattleCommandError::InsufficientMp:
            return kInsufficientMpTextId;
        case MapCastBattleCommandError::MissingTarget:
            return kMissingTargetTextId;
        case MapCastBattleCommandError::CommandSlotBusy:
            return kCommandSlotBusyTextId;
        case MapCastBattleCommandError::RecastNotReady:
            return kRecastNotReadyTextId;
        case MapCastBattleCommandError::TargetTooClose:
            return kTargetTooCloseTextId;
        case MapCastBattleCommandError::TargetTooFar:
            return kTargetTooFarTextId;
        case MapCastBattleCommandError::TargetTooHigh:
            return kTargetTooHighTextId;
        case MapCastBattleCommandError::TargetTooLow:
            return kTargetTooLowTextId;
        case MapCastBattleCommandError::TargetNotInFront:
            return kTargetNotInFrontTextId;
        case MapCastBattleCommandError::CasterMoving:
            return kCasterMovingTextId;
        case MapCastBattleCommandError::TimingConditionNotMet:
            return kTimingConditionNotMetTextId;
        case MapCastBattleCommandError::RaiseCommandLocked:
            return 32708U;
        case MapCastBattleCommandError::ControlStatusPrevented:
            return 32553U;
        // Hotbars may hold unavailable commands. Text 32535 reports the refusal.
        case MapCastBattleCommandError::CommandNotAvailable:
        case MapCastBattleCommandError::InvalidCommandId:
        case MapCastBattleCommandError::UnsupportedCommandType:
            return kCommandSlotBusyTextId;
        default:
            return std::nullopt;
    }
}

} // namespace

MapCastBattleCommandResult MapRuntime::CastBattleCommand(
    const std::uint32_t sessionId,
    const std::uint16_t commandId,
    const std::uint32_t targetActorId,
    const std::uint64_t nowMillis)
{
    return AdmitBattleCommand(sessionId, commandId, targetActorId, nowMillis, false, false);
}

MapCastBattleCommandResult MapRuntime::AdmitBattleCommand(
    const std::uint32_t sessionId,
    const std::uint16_t commandId,
    const std::uint32_t targetActorId,
    const std::uint64_t nowMillis,
    const bool          playerInput,
    const bool          allowBuffer,
    const bool          probe)
{
    MapCastBattleCommandResult result;
    result.commandId     = commandId;
    result.targetActorId = targetActorId;

    MapSession* session = sessions_.GetSession(sessionId);
    if (session == nullptr)
    {
        result.error = MapCastBattleCommandError::MissingSession;
        return result;
    }

    if (!session->character.has_value())
    {
        result.error = MapCastBattleCommandError::MissingCharacter;
        return result;
    }

    if (!CanUseAdditionalAction(*session->character, commandAcquisition_, commandId))
    {
        result.error = MapCastBattleCommandError::CommandNotAvailable;
        return result;
    }

    if (IsNonCombatCommandId(commandId))
    {
        result.error = MapCastBattleCommandError::CommandNotAvailable;
        return result;
    }

    if (session->playerState != PlayerLifeState::Normal)
    {
        result.error = MapCastBattleCommandError::CasterIsKO;
        return result;
    }

    std::optional<BattleCommandSpec> spec = battleCommandRegistry_.Lookup(commandId);
    if (!spec.has_value())
    {
        result.error = MapCastBattleCommandError::InvalidCommandId;
        return result;
    }

    if (spec->commandType != BattleCommandType::Item && nowMillis < session->raiseCommandLockUntilMs)
    {
        result.error = MapCastBattleCommandError::RaiseCommandLocked;
        return result;
    }
    if (ControlPreventsCommand(session->statusEffects, spec->commandType, nowMillis))
    {
        const bool existingRefusal = HarmfulMedicinePreventsCommand(session->statusEffects, spec->commandType, nowMillis) ||
                                     session->statusEffects.HasActiveStatus(static_cast<std::uint32_t>(bahamut::StatusEffect::Stun), nowMillis) ||
                                     (spec->commandType == BattleCommandType::WeaponSkill && IsPacified(session->statusEffects));
        result.error               = existingRefusal ? MapCastBattleCommandError::CommandNotAvailable : MapCastBattleCommandError::ControlStatusPrevented;
        return result;
    }

    if (spec->manualShot && !AirshipInventoryReady(*session))
    {
        result.error = MapCastBattleCommandError::CommandNotAvailable;
        return result;
    }
    const auto manualShotEquipment = spec->manualShot
                                         ? prepareManualShotEquipment(*session->character, luaRuntime_)
                                         : std::nullopt;
    if (spec->manualShot && !manualShotEquipment.has_value())
    {
        result.error = MapCastBattleCommandError::CommandNotAvailable;
        return result;
    }

    // Weaponskills requested from passive stance auto-draw first and let the
    // client finish the draw: otherwise the result lands while the 0x7C draw
    // animation owns the model and the client silently drops the weaponskill
    // animation. Spells and friendly abilities stay sheathed. The draw waits until
    // the command is admitted, so a refused weaponskill leaves the weapon
    // sheathed.
    const bool passiveSheathed = session->character->actorState == protocol::map::kSetActorStatePassive &&
                                 runsInPassiveMode(*spec);
    const bool drawsWeapon     = session->character->actorState != protocol::map::kSetActorStateActive && !passiveSheathed;
    if (drawsWeapon && spec->commandType != BattleCommandType::WeaponSkill &&
        spec->commandType != BattleCommandType::Range)
    {
        result.error = MapCastBattleCommandError::NotActive;
        return result;
    }
    const auto drawWeapon = [&]()
    {
        if (!drawsWeapon)
        {
            return;
        }
        session->character->actorState = protocol::map::kSetActorStateActive;
        session->activeBattleCommand.SetWeaponDrawReadyAt(
            nowMillis + kWeaponDrawPresentationMs);
        static_cast<void>(AppendPlayerModeChange(
            result.clientSends, session->character->id, protocol::map::kSetActorStateActive));
    };

    // Target policy is independent of effect type and resolves mainTarget,
    // valid_target bits, and explicit command overrides.
    std::uint32_t                   effectiveTargetActorId = targetActorId;
    const BattleCommandTargetPolicy targetPolicy =
        ResolveBattleCommandTargetPolicy(*spec);
    TargetFind targetFind(sessions_, mobs_, session->character->id);
    switch (targetPolicy)
    {
        case BattleCommandTargetPolicy::Self:
            effectiveTargetActorId = session->character->id;
            result.targetActorId   = effectiveTargetActorId;
            if (!targetFind.FindSingleTarget(effectiveTargetActorId, { TargetRelation::Self, TargetLife::Alive }))
            {
                result.error = MapCastBattleCommandError::MissingTarget;
                return result;
            }
            break;
        case BattleCommandTargetPolicy::FriendlyAlive:
        {
            if (targetActorId != 0 &&
                targetFind.FindSingleTarget(
                    targetActorId, { TargetRelation::Friendly, TargetLife::Alive }))
            {
                break;
            }
            // The client's sub-target cursor opens on the caster when the
            // locked-on target cannot take the command. With the cursor off
            // the client sends that target as is, so a command the caster may
            // take lands on the caster the same way.
            if (!AcceptsSelfAsSubTarget(*spec) ||
                !targetFind.FindSingleTarget(session->character->id, { TargetRelation::Self, TargetLife::Alive }))
            {
                result.error = MapCastBattleCommandError::MissingTarget;
                return result;
            }
            effectiveTargetActorId = session->character->id;
            result.targetActorId   = effectiveTargetActorId;
            break;
        }
        case BattleCommandTargetPolicy::FriendlyKO:
        {
            if (targetActorId == 0 ||
                !targetFind.FindSingleTarget(
                    targetActorId, { TargetRelation::Friendly, TargetLife::Dead }))
            {
                result.error = MapCastBattleCommandError::MissingTarget;
                return result;
            }
            // Corpses are player-only; mob KO rows are already removed.
            if (mobs_.Get(targetActorId) != nullptr)
            {
                result.error = MapCastBattleCommandError::MissingTarget;
                return result;
            }
            break;
        }
        case BattleCommandTargetPolicy::HostileAlive:
        default:
        {
            if (targetActorId == 0 ||
                !targetFind.FindSingleTarget(
                    targetActorId, { TargetRelation::Hostile, TargetLife::Alive }))
            {
                result.error = MapCastBattleCommandError::MissingTarget;
                return result;
            }
            break;
        }
    }

    const bool pendingType = spec->commandType == BattleCommandType::Ability ||
                             spec->commandType == BattleCommandType::Magic ||
                             spec->commandType == BattleCommandType::WeaponSkill;
    // Within the result floor a player press waits in the pending slot like
    // one pressed during execution.
    const bool inResultFloor =
        playerInput && pendingType && session->activeBattleCommand.InResultFloor(nowMillis);
    const bool waitingForStop = playerInput && spec->commandType == BattleCommandType::Magic &&
                                spec->castTimeMs != 0U && session->moveState != 0U &&
                                !holdsPresenceOfMind(session->statusEffects, nowMillis) &&
                                !session->activeBattleCommand.IsExecuting() && !inResultFloor;
    if (session->activeBattleCommand.IsExecuting() || inResultFloor || (waitingForStop && allowBuffer))
    {
        if (!playerInput || !allowBuffer || !pendingType)
        {
            result.error = MapCastBattleCommandError::CommandSlotBusy;
            return result;
        }
        TargetFilter filter;
        switch (targetPolicy)
        {
            case BattleCommandTargetPolicy::Self:
                filter = { TargetRelation::Self, TargetLife::Alive };
                break;
            case BattleCommandTargetPolicy::FriendlyAlive:
                filter = { TargetRelation::Friendly, TargetLife::Alive };
                break;
            case BattleCommandTargetPolicy::FriendlyKO:
                filter = { TargetRelation::Friendly, TargetLife::Dead };
                break;
            default:
                filter = { TargetRelation::Hostile, TargetLife::Alive };
                break;
        }
        const auto caster = targetFind.FindSingleTarget(
            session->character->id, { TargetRelation::Self, TargetLife::Alive });
        const auto target = targetFind.FindSingleTarget(effectiveTargetActorId, filter);
        if (!caster || !target)
        {
            result.error = MapCastBattleCommandError::MissingTarget;
            return result;
        }
        PendingPlayerBattleCommand input;
        input.commandId                   = commandId;
        input.commandType                 = spec->commandType;
        input.scriptName                  = spec->scriptName;
        input.caster                      = *caster;
        input.target                      = *target;
        input.targetFilter                = filter;
        input.registrationGeneration      = session->registrationGeneration;
        input.worldRegistrationGeneration = session->worldRegistrationGeneration;
        input.classId                     = session->character->parameters.mainSkill;
        input.level                       = session->character->parameters.mainSkillLevel;
        input.job                         = session->character->currentJob;
        input.zone                        = session->zoneId;
        input.contentGroup                = session->currentContentGroupId;
        input.contentInstance             = session->character->currentContentInstanceId;
        input.privateArea                 = session->character->currentPrivateArea;
        input.privateAreaType             = session->character->currentPrivateAreaType;
        if (!session->activeBattleCommand.ReplacePendingPlayerCommand(std::move(input)))
        {
            result.error = MapCastBattleCommandError::CommandSlotBusy;
            return result;
        }
        session->castWaitingForStopSince = waitingForStop ? std::optional(nowMillis) : std::nullopt;
        result.admission                 = MapBattleCommandAdmission::Buffered;
        return result;
    }
    if ((!playerInput || !pendingType) &&
        session->activeBattleCommand.CurrentState() != BattleCommandState::Idle)
    {
        result.error = MapCastBattleCommandError::CommandSlotBusy;
        return result;
    }
    if (playerInput && pendingType && !probe)
    {
        session->activeBattleCommand.ClearPendingPlayerCommand();
    }

    // Per-command recasts do not block other commands.
    const auto readyAt = session->battleCommandReadyAt.find(commandId);
    if (readyAt != session->battleCommandReadyAt.end() && nowMillis < readyAt->second)
    {
        result.error = MapCastBattleCommandError::RecastNotReady;
        return result;
    }

    if (spec->range > 0U)
    {
        // Player and mob targets use the same range and height validation.
        std::optional<CharacterPosition> targetPosition;
        if (const MobState* targetMob = mobs_.Get(effectiveTargetActorId);
            targetMob != nullptr)
        {
            targetPosition = targetMob->position;
        }
        else if (
            const MapSession* targetSession =
                sessions_.FindSessionByCharacterId(effectiveTargetActorId);
            targetSession != nullptr && targetSession->character.has_value())
        {
            targetPosition = targetSession->character->position;
        }
        if (targetPosition.has_value())
        {
            const CharacterPosition& casterPosition = session->character->position;
            const double             gap            = BattleCommandRangeGap(
                session->character->id, casterPosition, effectiveTargetActorId, *targetPosition);
            const double factor     = resonanceRangeFactor(session->statusEffects, spec->commandType, nowMillis);
            const double halfHeight = static_cast<double>(spec->rangeHeight) * factor / 2.0;

            if (gap > static_cast<double>(spec->range) * factor)
            {
                result.error = MapCastBattleCommandError::TargetTooFar;
                return result;
            }
            if (spec->minRange > 0U && gap < static_cast<double>(spec->minRange))
            {
                result.error = MapCastBattleCommandError::TargetTooClose;
                return result;
            }
            if (targetPosition->y - casterPosition.y > halfHeight)
            {
                result.error = MapCastBattleCommandError::TargetTooHigh;
                return result;
            }
            if (casterPosition.y - targetPosition->y > halfHeight)
            {
                result.error = MapCastBattleCommandError::TargetTooLow;
                return result;
            }
            // Weaponskills and abilities on an enemy need it in front, like a swing.
            // Spells do not [DESIGN].
            if (targetPolicy == BattleCommandTargetPolicy::HostileAlive &&
                spec->commandType != BattleCommandType::Magic &&
                effectiveTargetActorId != session->character->id &&
                !battle::IsFacingTarget(casterPosition, *targetPosition))
            {
                result.error = MapCastBattleCommandError::TargetNotInFront;
                return result;
            }
        }
    }

    std::optional<std::uint32_t> effectiveMpQuote;
    std::optional<std::uint32_t> nominalTpQuote;
    std::uint64_t                parsimonyGeneration = 0U;
    const bool                   comboFollowUp =
        updatesComboChain(spec->commandType) &&
        isComboFollowUp(battleCommandRegistry_, *session, commandId, CurrentMillisecondsUtc());
    if (spec->commandType == BattleCommandType::Magic)
    {
        nominalTpQuote              = spec->tpCost;
        const Spell*         spell  = FindSpell(commandId);
        const CharacterCore& caster = *session->character;
        if (spell != nullptr && caster.parameters.mainSkillLevel >= 1U && caster.parameters.mainSkillLevel <= 50U)
        {
            effectiveMpQuote = CalculateSpellCost(caster.parameters.mainSkillLevel, spec->mpCost);
        }
        else
        {
            effectiveMpQuote = spec->mpCost;
        }
        if (spec->actionType == kAttackSpellActionType)
        {
            if (const LiveMpRule live = findLiveMpRule(session->statusEffects, CurrentMillisecondsUtc());
                live.effect != nullptr)
            {
                effectiveMpQuote    = *effectiveMpQuote / live.rule->costDivisor;
                parsimonyGeneration = live.effect->instanceGeneration;
            }
        }
    }

    else if (spec->commandType == BattleCommandType::Ability && spec->ownClassScaledMp)
    {
        const Ability*       ability = FindAbility(commandId);
        const CharacterCore& caster  = *session->character;
        if (ability != nullptr && caster.parameters.mainSkill == ClassIdFromValue(ability->classId) &&
            caster.parameters.mainSkillLevel <= 50U)
        {
            if (!isOwnClassAbilityAvailable(caster, commandAcquisition_, commandId))
            {
                result.error = MapCastBattleCommandError::CommandNotAvailable;
                return result;
            }
            effectiveMpQuote = CalculateSpellCost(caster.parameters.mainSkillLevel, spec->mpCost);
        }
    }
    // An ability's catalog TP is a raw cost, like a song's: no level scaling.
    if (spec->commandType == BattleCommandType::Ability && spec->tpCost != 0U)
    {
        nominalTpQuote = spec->tpCost;
    }

    switch (spec->commandType)
    {
        case BattleCommandType::Magic:
            // Movement only breaks a spell with a cast time; Presence of Mind
            // makes the next spell instant.
            if (spec->castTimeMs != 0U && session->moveState != 0U &&
                !holdsPresenceOfMind(session->statusEffects, CurrentMillisecondsUtc()))
            {
                result.error = MapCastBattleCommandError::CasterMoving;
                return result;
            }
            if (session->character->parameters.mp < effectiveMpQuote.value_or(spec->mpCost))
            {
                result.error = MapCastBattleCommandError::InsufficientMp;
                return result;
            }
            if (session->character->parameters.tp < nominalTpQuote.value())
            {
                result.error = MapCastBattleCommandError::InsufficientTp;
                return result;
            }
            break;
        case BattleCommandType::WeaponSkill:
        case BattleCommandType::Range:
        {
            const std::uint32_t tpCost = weaponSkillTpCost(*spec, comboFollowUp);
            if (session->character->parameters.tp < tpCost)
            {
                result.error = MapCastBattleCommandError::InsufficientTp;
                return result;
            }
            break;
        }
        case BattleCommandType::Ability:
            if (effectiveMpQuote.has_value() && session->character->parameters.mp < effectiveMpQuote.value())
            {
                result.error = MapCastBattleCommandError::InsufficientMp;
                return result;
            }
            if (nominalTpQuote.has_value() && session->character->parameters.tp < nominalTpQuote.value())
            {
                result.error = MapCastBattleCommandError::InsufficientTp;
                return result;
            }
            break;
        case BattleCommandType::Item:
            // Routed items queue without package/slot/IsUsable or onUseItemState validation.
            break;
        default:
            result.error = MapCastBattleCommandError::UnsupportedCommandType;
            return result;
    }

    if (spec->commandType == BattleCommandType::WeaponSkill && IsPacified(session->statusEffects))
    {
        result.error = MapCastBattleCommandError::CommandNotAvailable;
        return result;
    }

    // The client only highlights a met timing condition; the server refuses
    // the command outside its window.
    if (spec->procRequirement != 0U &&
        (spec->procRequirement > kTimingCommandFlagCount ||
         session->timingCommandExpiresAtMs[spec->procRequirement - 1U] <= nowMillis))
    {
        result.error = MapCastBattleCommandError::TimingConditionNotMet;
        return result;
    }

    if (probe)
    {
        return result;
    }

    drawWeapon();

    BattleCommandRequest request;
    request.sourceActorId       = session->character->id;
    request.targetActorId       = effectiveTargetActorId;
    request.commandType         = spec->commandType;
    request.commandId           = commandId;
    request.queuedAt            = nowMillis;
    request.scriptName          = spec->scriptName;
    request.enmityCutMax        = spec->enmityCutMax;
    request.partyEnmity         = spec->partyEnmity;
    request.effectiveMpQuote    = effectiveMpQuote;
    request.parsimonyGeneration = parsimonyGeneration;
    request.nominalTpQuote      = nominalTpQuote;
    request.manualShotEquipment = manualShotEquipment;
    request.additionalAction    = IsAdditionalAction(*session->character, commandAcquisition_, commandId);
    if (effectiveMpQuote.has_value() || nominalTpQuote.has_value() || manualShotEquipment.has_value() || request.additionalAction)
    {
        switch (targetPolicy)
        {
            case BattleCommandTargetPolicy::Self:
                request.validTargetFilter = { TargetRelation::Self, TargetLife::Alive };
                break;
            case BattleCommandTargetPolicy::FriendlyAlive:
                request.validTargetFilter = { TargetRelation::Friendly, TargetLife::Alive };
                break;
            case BattleCommandTargetPolicy::FriendlyKO:
                request.validTargetFilter = { TargetRelation::Friendly, TargetLife::Dead };
                break;
            default:
                request.validTargetFilter = { TargetRelation::Hostile, TargetLife::Alive };
                break;
        }
        request.validCasterHandle = targetFind.FindSingleTarget(
            request.sourceActorId, { TargetRelation::Self, TargetLife::Alive });
        request.validTargetHandle = targetFind.FindSingleTarget(
            effectiveTargetActorId, request.validTargetFilter);
        request.validClass           = ClassIdValue<std::uint16_t>(session->character->parameters.mainSkill);
        request.validLevel           = session->character->parameters.mainSkillLevel;
        request.validJob             = ClassIdValue(session->character->currentJob);
        request.validZone            = session->zoneId;
        request.validContentGroup    = session->currentContentGroupId;
        request.validContentInstance = session->character->currentContentInstanceId;
        request.validPrivateArea     = session->character->currentPrivateArea;
        request.validPrivateAreaType = session->character->currentPrivateAreaType;
    }

    // Ground-telegraph snapshot: AoE origin (position + facing) captured at
    // queue time so the locked target may move during the cast. Self-origin
    // shapes snapshot the caster; target-origin shapes snapshot the target.
    // The snapshot takes the shape resolution will fan out, so a combo that
    // narrows the area queues no telegraph and a trait circle queues its own.
    request.isCombo = comboFollowUp;
    const EffectiveAoe aoe =
        resolveEffectiveAoe(*spec, IsFriendlyAoe(*spec), *session, request.isCombo, CurrentMillisecondsUtc(), commandAcquisition_);
    const BattleCommandSpec& aoeSpec = aoe.spec;
    if (aoe.snapshotAtQueue && aoeSpec.aoeType != 0U && aoeSpec.aoeRange > 0U)
    {
        const CharacterPosition* originPos = &session->character->position;
        if (aoeSpec.aoeTarget != 1U)
        {
            if (const MobState* targetMob = mobs_.Get(effectiveTargetActorId);
                targetMob != nullptr)
            {
                originPos = &targetMob->position;
            }
            else if (
                const MapSession* targetSession =
                    sessions_.FindSessionByCharacterId(effectiveTargetActorId);
                targetSession != nullptr && targetSession->character.has_value())
            {
                originPos = &targetSession->character->position;
            }
        }
        request.hasAoeOrigin    = true;
        request.aoeOriginX      = originPos->x;
        request.aoeOriginY      = originPos->y;
        request.aoeOriginZ      = originPos->z;
        request.aoeOriginFacing = aoeSpec.aoeType == 3U ? originPos->rotation : session->character->position.rotation;
    }

    // Magic uses the catalog castTimeMs, or 2500 ms when the row carries none.
    // Instant commands queue with zero: instant casts skip Casting, hence cannot
    // be interrupted.
    // Force-cast override boundary (direct-override-then-multiplier,
    // no additive stage) stays unknown: no provider is consulted here.
    // Animate is the type default. Hotbar and buffered input resolve without
    // waiting for it, so the result floor between Ability, Magic and
    // Weaponskill is a separate gate on the state machine. Per-command recasts
    // stay in the session ledger.
    std::uint64_t effectiveCastMs = 0U;
    if (request.commandType == BattleCommandType::Magic)
    {
        std::uint64_t catalogMs = spec->castTimeMs != 0U ? spec->castTimeMs : 2500U;
        // A spell that declares comboHalvesCast halves its cast when chained.
        if (comboFollowUp && spec->comboHalvesCast)
        {
            catalogMs /= 2U;
        }
        // Force-cast from server settings: override wins,
        // else multiplier, no additive stage.
        effectiveCastMs = ApplyForceCast(
            catalogMs, ActiveMapSettings().forceCastOverrideMs, ActiveMapSettings().forceCastMult);
        if (sacredPrismApplies(*session, *spec, CurrentMillisecondsUtc()))
        {
            effectiveCastMs = effectiveCastMs * 3U / 2U;
        }
        // Presence of Mind makes the next spell instant.
        if (holdsPresenceOfMind(session->statusEffects, CurrentMillisecondsUtc()))
        {
            effectiveCastMs = 0U;
        }
    }
    else if (request.commandType == BattleCommandType::Range)
    {
        effectiveCastMs = spec->castTimeMs;
    }
    std::uint64_t effectiveAnimateMs = 0U;
    switch (request.commandType)
    {
        case BattleCommandType::Ability:
            effectiveAnimateMs = 2000U;
            break;
        case BattleCommandType::Magic:
            effectiveAnimateMs = 1000U;
            break;
        case BattleCommandType::WeaponSkill:
            effectiveAnimateMs = 1500U;
            break;
        case BattleCommandType::Range:
            effectiveAnimateMs = 500U;
            break;
        case BattleCommandType::Item:
            effectiveAnimateMs = 1000U;
            break;
        default:
            effectiveAnimateMs = 1000U;
            break;
    }
    BattleCommandQueueResult queued = playerInput && pendingType
                                          ? session->activeBattleCommand.QueuePlayerCommandWithTimings(
                                                request, request.queuedAt, effectiveCastMs, effectiveAnimateMs, 1250U)
                                          : session->activeBattleCommand.QueueWithTimings(
                                                request, request.queuedAt, effectiveCastMs, effectiveAnimateMs, 1250U);
    if (queued != BattleCommandQueueResult::Accepted)
    {
        result.error = MapCastBattleCommandError::CommandSlotBusy;
        return result;
    }

    if (request.commandType == BattleCommandType::Magic &&
        session->activeBattleCommand.CastDurationMs() > 0U)
    {
        session->castAnchorStartedAt = session->activeBattleCommand.CastStartedAt();
        session->castAnchorX         = session->character->position.x;
        session->castAnchorY         = session->character->position.y;
        session->castAnchorZ         = session->character->position.z;
        // Authoritative scheduling lives in the
        // state machine (castStartedAt + CastDurationMs), local metadata is
        // spec.castTimeMs, the client deadline below is an absolute
        // whole-second playerWork.castEndClient on the _getServerTime clock,
        // and chant/SubStat remain visual-only.
        // Absolute whole-second deadline for the client gauge. The gauge
        // subtracts the server-time clock, so ceil to the next whole second.
        const std::uint64_t castEndMs =
            request.queuedAt + session->activeBattleCommand.CastDurationMs();
        const std::uint32_t castEndUnixSeconds =
            static_cast<std::uint32_t>(castEndMs / 1000ULL) +
            ((castEndMs % 1000ULL) != 0ULL ? 1U : 0U);
        const std::vector<protocol::map::SetActorPropertyValue> castValues = {
            protocol::map::MakeSetActorPropertyUInt32(
                hash::MurmurHash2("playerWork.castCommandClient"), commandId),
            protocol::map::MakeSetActorPropertyUInt32(
                hash::MurmurHash2("playerWork.castEndClient"), castEndUnixSeconds),
        };
        if (std::optional<protocol::SubPacket> castPacket =
                protocol::map::BuildSetActorPropertyValuesPacket(
                    request.sourceActorId, "playerWork/castState", castValues);
            castPacket.has_value())
        {
            result.clientSends.push_back(std::move(*castPacket));
        }
        // Combine the catalog cast type with the begin-casting animation base.
        AppendNpcCastStart(
            result.clientSends,
            request.sourceActorId,
            effectiveTargetActorId,
            commandId,
            spec->castType,
            0U);
    }

    return result;
}

std::optional<protocol::map::CommandResult> MapRuntime::ApplyPlayerHitStances(
    MapSession& session, const ActionResult& row, const BattleCommandType type, const std::uint32_t hitAmount, const bool addBerserkStack, std::vector<protocol::SubPacket>& sends)
{
    if (type != BattleCommandType::AutoAttack && type != BattleCommandType::WeaponSkill && type != BattleCommandType::Range)
    {
        return std::nullopt;
    }
    const std::uint32_t sessionId = session.sessionId;
    const std::uint32_t actorId   = session.ActorId();
    if (const StatusEffect* berserk = FindCombatStatus(session.statusEffects, static_cast<std::uint32_t>(bahamut::StatusEffect::Berserk2));
        addBerserkStack && berserk != nullptr && berserk->extra < kStanceStackCap)
    {
        EventRuntimeResult updated = UpdateActorStatusEffect(
            sessionId, actorId, static_cast<std::uint32_t>(bahamut::StatusEffect::Berserk2), MapLuaStatusUpdateField::Extra, berserk->extra + 1U, berserk->instanceGeneration, true);
        if (updated.Succeeded())
        {
            sends.insert(sends.end(), std::make_move_iterator(updated.clientSends.begin()), std::make_move_iterator(updated.clientSends.end()));
        }
    }
    const StatusEffect* rampage = FindCombatStatus(session.statusEffects, static_cast<std::uint32_t>(bahamut::StatusEffect::Rampage2));
    if (rampage == nullptr || row.resolution != ActionResolution::Critical || session.playerState != PlayerLifeState::Normal)
    {
        return std::nullopt;
    }
    const std::uint32_t hp      = session.Hp();
    const std::uint32_t hpMax   = session.HpMax();
    std::uint32_t       healing = std::min<std::uint32_t>(hitAmount / 2U, hpMax / 5U);
    if (rampage->tier >= 2U)
    {
        healing *= 2U;
    }
    healing = std::min(healing, hpMax - std::min(hp, hpMax));
    if (healing == 0U)
    {
        return std::nullopt;
    }
    EventRuntimeResult healed = SetActorHp(sessionId, hp + healing);
    if (!healed.Succeeded())
    {
        return std::nullopt;
    }
    sends.insert(sends.end(), std::make_move_iterator(healed.clientSends.begin()), std::make_move_iterator(healed.clientSends.end()));
    protocol::map::CommandResult shown;
    shown.targetId          = actorId;
    shown.amount            = static_cast<std::uint16_t>(std::min<std::uint32_t>(healing, 0xFFFFU));
    shown.worldMasterTextId = 33008U;
    shown.effectId          = 0x30000100U;
    shown.hitNum            = 1U;
    return shown;
}

EventRuntimeResult MapRuntime::SendBattleActionResult(
    std::uint32_t                                 sessionId,
    std::uint32_t                                 sourceActorId,
    std::uint16_t                                 commandId,
    std::uint32_t                                 animationId,
    std::span<const protocol::map::CommandResult> actions)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveSessionCharacter(sessions_, sessionId, result);
    if (session == nullptr)
    {
        return result;
    }

    if (sourceActorId == 0)
    {
        result.error = EventRuntimeError::MissingEventTarget;
        return result;
    }

    if (actions.empty())
    {
        std::optional<protocol::SubPacket> packet =
            protocol::map::BuildCommandResultX00Packet(
                sourceActorId,
                animationId,
                commandId);
        AppendEventPacket(result, std::move(packet));
        return result;
    }

    std::size_t offset = 0;
    while (offset < actions.size())
    {
        const std::size_t                  remaining = actions.size() - offset;
        std::optional<protocol::SubPacket> packet;
        std::size_t                        consumed = 0;

        if (remaining >= protocol::map::kCommandResultX10Capacity)
        {
            packet = protocol::map::BuildCommandResultX18Packet(
                sourceActorId,
                animationId,
                commandId,
                actions,
                offset);
            consumed = std::min(remaining, protocol::map::kCommandResultX18Capacity);
        }
        else if (remaining > 1)
        {
            packet = protocol::map::BuildCommandResultX10Packet(
                sourceActorId,
                animationId,
                commandId,
                actions,
                offset);
            consumed = remaining;
        }
        else
        {
            packet = protocol::map::BuildCommandResultX01Packet(
                sourceActorId,
                animationId,
                commandId,
                actions[offset]);
            consumed = 1;
        }

        if (!AppendEventPacket(result, std::move(packet)))
        {
            return result;
        }
        offset += consumed;
    }

    return result;
}

EventRuntimeResult MapRuntime::ChangePlayerState(
    std::uint32_t sessionId,
    std::uint32_t mainState)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveSessionCharacter(sessions_, sessionId, result);
    if (session == nullptr)
    {
        return result;
    }
    if (session->tonicMedicineRaisePending)
    {
        result.error                    = EventRuntimeError::CharacterRepositoryFailed;
        result.characterRepositoryError = CharacterRepositoryError::TransactionFailed;
        return result;
    }

    if (mainState > std::numeric_limits<std::uint16_t>::max())
    {
        result.error = EventRuntimeError::PacketBuildFailed;
        return result;
    }

    if (session->playerState == PlayerLifeState::KO && mainState != protocol::map::kSetActorStateDead && mainState != protocol::map::kSetActorStateDead2)
    {
        return result;
    }

    if ((mainState == protocol::map::kSetActorStateDead || mainState == protocol::map::kSetActorStateDead2) &&
        session->statusEffects.Has(ToEffectId(static_cast<std::uint32_t>(bahamut::StatusEffect::Combo) - kCharacterStatusEffectIdBase)))
    {
        ClearNativeCombo(*this, *session, result.clientSends);
    }

    if ((mainState == protocol::map::kSetActorStateDead ||
         mainState == protocol::map::kSetActorStateDead2) &&
        (session->activeBattleCommand.IsBusy() || session->activeBattleCommand.IsExecuting() ||
         session->activeBattleCommand.HasPendingPlayerCommand()))
    {
        // The KO results that follow apply the cast clear.
        runtime_detail::ClearPlayerCastIfCasting(*session, result.clientSends);
        session->activeBattleCommand.Cancel(CurrentMillisecondsUtc());
    }

    if (session->character->actorState == static_cast<std::uint16_t>(mainState))
    {
        return result;
    }

    CharacterCore&      character  = *session->character;
    const std::uint16_t priorState = character.actorState;
    const bool          sitTransition =
        (priorState == protocol::map::kSetActorStatePassive &&
         (mainState == protocol::map::kSetActorStateSittingObject ||
          mainState == protocol::map::kSetActorStateSittingFloor)) ||
        ((priorState == protocol::map::kSetActorStateSittingObject ||
          priorState == protocol::map::kSetActorStateSittingFloor) &&
         mainState == protocol::map::kSetActorStatePassive);
    const auto isToolState = [](std::uint32_t state)
    {
        return (state >= 30U && state <= 32U) || state == 50U;
    };
    // Fishing keeps its own draw path; an existing tool state still needs its exit publication after a class change.
    const bool toolTransition = (isToolState(mainState) &&
                                 (mainState != 50U || character.parameters.mainSkill != ClassId::Fsh)) ||
                                (isToolState(priorState) && mainState == protocol::map::kSetActorStatePassive);
    if (sitTransition || toolTransition)
    {
        std::optional<protocol::SubPacket> statePacket =
            protocol::map::BuildSetActorStatePacket(
                character.id, mainState, protocol::map::kSetActorSubStateNone);
        std::optional<protocol::SubPacket> commandBegin =
            protocol::map::BuildCommandResultX00Packet(character.id, 0x72000062U, 0U);
        protocol::map::CommandResult selfHit;
        selfHit.targetId = character.id;
        selfHit.effectId = 1U;
        selfHit.hitNum   = 1U;
        // Non-combat postures apply through Disengage, including putting tools away.
        std::optional<protocol::SubPacket> modeChange =
            protocol::map::BuildCommandResultX01Packet(character.id, 0x7C000062U, static_cast<std::uint16_t>(static_cast<std::uint32_t>(bahamut::Command::ResetOccupied)), selfHit);
        std::optional<protocol::SubPacket> positionPacket;
        if (toolTransition)
        {
            positionPacket = protocol::map::BuildMoveActorToPositionPacket(
                character.id,
                static_cast<float>(character.position.x),
                static_cast<float>(character.position.y),
                static_cast<float>(character.position.z),
                static_cast<float>(character.position.rotation),
                session->moveState);
        }
        if (!statePacket.has_value() || !commandBegin.has_value() || !modeChange.has_value() ||
            (toolTransition && !positionPacket.has_value()))
        {
            result.error = EventRuntimeError::PacketBuildFailed;
            return result;
        }

        character.actorState = static_cast<std::uint16_t>(mainState);
        result.clientSends.push_back(std::move(*statePacket));
        result.clientSends.push_back(std::move(*commandBegin));
        result.clientSends.push_back(std::move(*modeChange));
        if (positionPacket)
        {
            result.clientSends.push_back(std::move(*positionPacket));
        }
        for (const std::uint32_t peerSessionId : CollectPlayerVisibilityPeers(*session))
        {
            const MapSession* peer = sessions_.GetSession(peerSessionId);
            if (peer == nullptr || !peer->zoneInComplete || peer->updatesLocked ||
                std::find(peer->knownPlayerActorIds.begin(), peer->knownPlayerActorIds.end(), character.id) ==
                    peer->knownPlayerActorIds.end())
            {
                continue;
            }
            AppendPendingSessionSends(peerSessionId, { result.clientSends.begin(), result.clientSends.end() });
        }
        return result;
    }

    const bool mountTransition =
        priorState == protocol::map::kSetActorStateMounted ||
        mainState == protocol::map::kSetActorStateMounted;
    const bool priorStateIsWeaponFamily =
        priorState == protocol::map::kSetActorStatePassive ||
        priorState == protocol::map::kSetActorStateActive ||
        priorState == protocol::map::kSetActorStateDead ||
        priorState == protocol::map::kSetActorStateDead2;
    const bool weaponModeTransition =
        !mountTransition && priorStateIsWeaponFamily &&
        (mainState == protocol::map::kSetActorStateActive ||
         mainState == protocol::map::kSetActorStatePassive);

    // The Active/Passive pair (0x0134 + X01) covers its own 0x0134; the
    // mount and bare-state arms below send their own.
    if (weaponModeTransition)
    {
        if (!AppendPlayerModeChange(result.clientSends, character.id, mainState))
        {
            result.error = EventRuntimeError::PacketBuildFailed;
            return result;
        }
        character.actorState = static_cast<std::uint16_t>(mainState);
        if (mainState == protocol::map::kSetActorStateActive)
        {
            session->activeBattleCommand.SetWeaponDrawReadyAt(
                CurrentMillisecondsUtc() + kWeaponDrawPresentationMs);
        }
        return result;
    }

    std::optional<protocol::SubPacket> statePacket =
        protocol::map::BuildSetActorStatePacket(
            character.id,
            mainState,
            protocol::map::kSetActorSubStateNone);
    if (!statePacket.has_value())
    {
        result.error = EventRuntimeError::PacketBuildFailed;
        return result;
    }

    character.actorState = static_cast<std::uint16_t>(mainState);
    result.clientSends.push_back(std::move(*statePacket));

    if (mainState == protocol::map::kSetActorStateDead ||
        mainState == protocol::map::kSetActorStateDead2)
    {
        MapRuntimeResult tradeCleanup;
        Inventory().CancelSeparatedTrade(tradeCleanup, *session);
        result.clientSends.insert(result.clientSends.end(),
                                  std::make_move_iterator(tradeCleanup.clientSends.begin()),
                                  std::make_move_iterator(tradeCleanup.clientSends.end()));
        QueuePendingBackendSends(sessionId, tradeCleanup);

        ClearDeathLostStatusEffects(*session, result.clientSends);
    }

    if (mountTransition && !AppendWeaponStateFlushCompanions(result.clientSends, character.id))
    {
        result.error = EventRuntimeError::PacketBuildFailed;
        return result;
    }

    return result;
}

bool MapRuntime::IsFriendlyAttackTarget(
    MapSession&         session,
    const std::uint32_t targetActorId)
{
    if (const MapSession* other = sessions_.FindSessionByCharacterId(targetActorId);
        other != nullptr && other != &session)
    {
        return true;
    }

    if (const MobState* mob = mobs_.Get(targetActorId); mob != nullptr && mob->allegiance.has_value())
    {
        return !IsMobEnemyToPlayer(*mob);
    }
    const MapContentActorState* contentActor = FindContentActor(session, targetActorId);
    return contentActor != nullptr && contentActor->isBattleNpc && !contentActor->isHostile;
}

bool MapRuntime::IsUnattackableTarget(const std::uint32_t targetActorId) const
{
    const MobState* monster = mobs_.Get(targetActorId);
    return monster != nullptr && !monster->isAttackable;
}

EventRuntimeResult MapRuntime::EngagePlayer(
    const std::uint32_t sessionId,
    const std::uint32_t targetActorId)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveSessionCharacter(sessions_, sessionId, result);
    if (session == nullptr)
    {
        return result;
    }

    if (targetActorId == protocol::map::kSetTargetNoAttackTarget)
    {
        result.error = EventRuntimeError::InvalidArgument;
        return result;
    }

    if (targetActorId == session->character->id)
    {
        result.error = EventRuntimeError::InvalidArgument;
        return result;
    }

    if (IsFriendlyAttackTarget(*session, targetActorId) || IsUnattackableTarget(targetActorId))
    {
        result.error = EventRuntimeError::InvalidArgument;
        return result;
    }

    if (session->playerState == PlayerLifeState::KO)
    {
        return result;
    }

    const bool wasActive =
        session->character->actorState == protocol::map::kSetActorStateActive;
    const bool          wasEngaged = session->isAutoAttackEnabled &&
                                     session->attackTarget != protocol::map::kSetTargetNoAttackTarget;
    const std::uint64_t engagedAt  = CurrentMillisecondsUtc();
    session->character->actorState = protocol::map::kSetActorStateActive;
    if (!wasActive)
    {
        session->activeBattleCommand.SetWeaponDrawReadyAt(
            engagedAt + kWeaponDrawPresentationMs);
    }
    if (!wasEngaged)
    {
        const std::uint64_t delayMs = StatusAdjustedAttackDelay(
            PlayerWeaponAttackDelay(*session, luaRuntime_), session->statusEffects, GetActorModifier(*session, session->character->id, 59U));
        // The first swing is due at 75% of the weapon delay after engagement.
        session->activeBattleCommand.MarkAttacked(engagedAt - delayMs / 4U);
    }
    session->currentTarget       = targetActorId;
    session->attackTarget        = targetActorId;
    session->isAutoAttackEnabled = true;

    if (players_.Contains(sessionId))
    {
        PlayerRegistryResult playerResult = players_.UpdatePlayerTargetState(*session);
        if (!playerResult.Succeeded())
        {
            result.playerRegistryError = playerResult.error;
            result.error               = EventRuntimeError::PlayerRegistryFailed;
            return result;
        }
    }

    return result;
}

EventRuntimeResult MapRuntime::DisengagePlayer(std::uint32_t sessionId)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveSessionCharacter(sessions_, sessionId, result);
    if (session == nullptr)
    {
        return result;
    }

    CharacterCore& character = *session->character;

    // A disengage always disarms auto-attack, even when the server already
    // believes Passive: a client/server actorState desync must not leave
    // the player still swinging.
    session->attackTarget        = protocol::map::kSetTargetNoAttackTarget;
    session->isAutoAttackEnabled = false;
    CancelPlayerBattleCommand(
        *session,
        result.clientSends,
        CurrentMillisecondsUtc());

    if (character.actorState != protocol::map::kSetActorStateActive)
    {
        if (players_.Contains(sessionId))
        {
            PlayerRegistryResult playerResult = players_.UpdatePlayerTargetState(*session);
            if (!playerResult.Succeeded())
            {
                result.playerRegistryError = playerResult.error;
                result.error               = EventRuntimeError::PlayerRegistryFailed;
                return result;
            }
        }
        return result;
    }

    const std::uint32_t priorTarget = session->currentTarget;
    character.actorState            = protocol::map::kSetActorStatePassive;
    session->currentTarget          = kInvalidActorId;

    if (players_.Contains(sessionId))
    {
        PlayerRegistryResult playerResult = players_.UpdatePlayerTargetState(*session);
        if (!playerResult.Succeeded())
        {
            result.playerRegistryError = playerResult.error;
            result.error               = EventRuntimeError::PlayerRegistryFailed;
            return result;
        }
    }

    if (!AppendPlayerModeChange(result.clientSends, character.id, protocol::map::kSetActorStatePassive))
    {
        result.error = EventRuntimeError::PacketBuildFailed;
        return result;
    }

    // EnmityStatusReceiver crashes unless the enmity-clear source is a battle NPC.
    if (priorTarget != kInvalidActorId &&
        ZoneIdFromNpcActorId(priorTarget).has_value())
    {
        std::optional<protocol::SubPacket> enmityClear =
            protocol::map::BuildSetEnmityIndicatorPacket(
                priorTarget,
                protocol::map::kSetEnmityIndicatorNoTarget,
                0);
        std::optional<protocol::SubPacket> resetHead =
            protocol::map::BuildResetHeadPacket(priorTarget);
        if (!enmityClear.has_value() || !resetHead.has_value())
        {
            result.error = EventRuntimeError::PacketBuildFailed;
            return result;
        }

        result.clientSends.push_back(std::move(*enmityClear));
        result.clientSends.push_back(std::move(*resetHead));
    }

    return result;
}

bool MapRuntime::EngageSelectedTarget(MapSession& session, const std::uint32_t targetActorId)
{
    if (!session.character.has_value() || session.playerState != PlayerLifeState::Normal ||
        targetActorId == kInvalidActorId || targetActorId == session.character->id ||
        mobs_.Get(targetActorId) == nullptr)
    {
        return false;
    }
    const TargetFind find(sessions_, mobs_, session.character->id);
    if (!find.FindSingleTarget(targetActorId, { TargetRelation::Hostile, TargetLife::Alive }).has_value())
    {
        return false;
    }
    session.attackTarget        = targetActorId;
    session.isAutoAttackEnabled = true;
    return true;
}

EventRuntimeResult MapRuntime::SetPlayerBattleMode(
    std::uint32_t sessionId,
    std::uint16_t commandId)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveSessionCharacter(sessions_, sessionId, result);
    if (session == nullptr)
    {
        return result;
    }

    // The client only sends the id its own main state allows; a KO player
    // has no weapon-state UI to press it from.
    if (session->playerState == PlayerLifeState::KO)
    {
        return result;
    }

    CharacterCore& character = *session->character;

    if (commandId == static_cast<std::uint32_t>(bahamut::Command::PassiveMode))
    {
        const std::uint32_t priorTarget = session->currentTarget;
        character.actorState            = protocol::map::kSetActorStatePassive;
        session->currentTarget          = kInvalidActorId;
        session->attackTarget           = protocol::map::kSetTargetNoAttackTarget;
        session->isAutoAttackEnabled    = false;
        CancelPlayerBattleCommand(
            *session,
            result.clientSends,
            CurrentMillisecondsUtc());

        if (players_.Contains(sessionId))
        {
            PlayerRegistryResult playerResult = players_.UpdatePlayerTargetState(*session);
            if (!playerResult.Succeeded())
            {
                result.playerRegistryError = playerResult.error;
                result.error               = EventRuntimeError::PlayerRegistryFailed;
                return result;
            }
        }

        // The reply is unconditional: the client only sends a request its
        // own state allows, so its request is authoritative even when the
        // server already believed Passive.
        if (!AppendPlayerModeChange(result.clientSends, character.id, protocol::map::kSetActorStatePassive))
        {
            result.error = EventRuntimeError::PacketBuildFailed;
            return result;
        }

        // EnmityStatusReceiver crashes unless the enmity-clear source is a battle NPC.
        if (priorTarget != kInvalidActorId &&
            ZoneIdFromNpcActorId(priorTarget).has_value())
        {
            std::optional<protocol::SubPacket> enmityClear =
                protocol::map::BuildSetEnmityIndicatorPacket(
                    priorTarget,
                    protocol::map::kSetEnmityIndicatorNoTarget,
                    0);
            std::optional<protocol::SubPacket> resetHead =
                protocol::map::BuildResetHeadPacket(priorTarget);
            if (!enmityClear.has_value() || !resetHead.has_value())
            {
                result.error = EventRuntimeError::PacketBuildFailed;
                return result;
            }

            result.clientSends.push_back(std::move(*enmityClear));
            result.clientSends.push_back(std::move(*resetHead));
        }

        return result;
    }

    if (commandId == static_cast<std::uint32_t>(bahamut::Command::ActiveMode))
    {
        // A zero-target draw does not arm auto-attack: targets are untouched.
        if (character.actorState != protocol::map::kSetActorStateActive)
        {
            // Retail's first swing comes one weapon delay after the draw.
            const std::uint64_t drawnAt = CurrentMillisecondsUtc();
            session->activeBattleCommand.MarkAttacked(drawnAt);
            session->activeBattleCommand.SetWeaponDrawReadyAt(drawnAt + kWeaponDrawPresentationMs);
        }
        character.actorState = protocol::map::kSetActorStateActive;
        // The draw engages the selected target, else the locked one; a draw
        // with no live enemy selected only changes stance.
        if (!EngageSelectedTarget(*session, session->currentTarget))
        {
            static_cast<void>(EngageSelectedTarget(*session, session->currentLockedTarget));
        }

        if (players_.Contains(sessionId))
        {
            PlayerRegistryResult playerResult = players_.UpdatePlayerTargetState(*session);
            if (!playerResult.Succeeded())
            {
                result.playerRegistryError = playerResult.error;
                result.error               = EventRuntimeError::PlayerRegistryFailed;
                return result;
            }
        }

        if (!AppendPlayerModeChange(result.clientSends, character.id, protocol::map::kSetActorStateActive))
        {
            result.error = EventRuntimeError::PacketBuildFailed;
            return result;
        }

        return result;
    }

    result.error = EventRuntimeError::InvalidArgument;
    return result;
}

MapCastBattleCommandResult MapRuntime::ProcessCommandRequest(
    const std::uint32_t sessionId,
    const std::uint16_t commandId,
    const std::uint32_t targetActorId,
    const std::uint64_t nowMillis)
{
    return ProcessPlayerCommandRequest(sessionId, commandId, targetActorId, nowMillis, true);
}

MapCastBattleCommandResult MapRuntime::ProcessPlayerCommandRequest(
    const std::uint32_t sessionId,
    const std::uint16_t commandId,
    const std::uint32_t targetActorId,
    const std::uint64_t nowMillis,
    const bool          allowBuffer,
    const bool          probe)
{
    MapCastBattleCommandResult result;
    result.commandId     = commandId;
    result.targetActorId = targetActorId;

    if (IsNonCombatCommandId(commandId))
    {
        result.error = MapCastBattleCommandError::CommandNotAvailable;
        return result;
    }

    if (!battleCommandRegistry_.IsRegistered(commandId))
    {
        result.error = MapCastBattleCommandError::InvalidCommandId;
        return result;
    }

    MapSession* session = sessions_.GetSession(sessionId);
    if (session != nullptr && session->character.has_value())
    {
        const ClassId       classId = session->character->parameters.mainSkill;
        const std::uint16_t level   = std::max<std::uint16_t>(
            session->character->classLevels.GetLevelForClassId(classId).value_or(1), 1);
        const ClassId currentJob     = session->character->currentJob;
        const bool    classAvailable = commandAcquisition_.availabilityIndex.IsAvailable(classId, level, commandId);
        const bool    jobAvailable   = currentJob != kNoClassId &&
                                       commandAcquisition_.availabilityIndex.IsAvailable(currentJob, level, commandId);
        if (!classAvailable && !jobAvailable)
        {
            const std::vector<std::uint32_t> learned  = LearnedCommandIds(*session->character);
            const bool                       acquired = std::find(learned.begin(), learned.end(), commandId) != learned.end();
            if (!acquired || !CanUseAdditionalAction(*session->character, commandAcquisition_, commandId))
            {
                result.error = MapCastBattleCommandError::CommandNotAvailable;
                return result;
            }
        }
    }

    return AdmitBattleCommand(sessionId, commandId, targetActorId, nowMillis, true, allowBuffer, probe);
}

bool MapRuntime::ApplyCommandRequest(
    MapRuntimeResult&   result,
    const std::uint32_t sessionId)
{
    MapSession* session = sessions_.GetSession(sessionId);
    if (session == nullptr)
    {
        result.error = MapRuntimeError::MissingSession;
        return false;
    }

    const auto          registration      = session->registrationGeneration;
    const auto          worldRegistration = session->worldRegistrationGeneration;
    const std::uint16_t commandId         = MaskBattleCommandId(session->currentEventOwner);
    const std::uint32_t targetActorId     = session->currentTarget;
    const std::uint64_t nowMillis         = CurrentMillisecondsUtc();

    MapCastBattleCommandResult castResult =
        ProcessCommandRequest(sessionId, commandId, targetActorId, nowMillis);

    BattleCommandRequest resolvedRequest;
    bool                 resolvedNow    = false;
    std::uint64_t        executionEpoch = 0U;
    if (castResult.Succeeded())
    {
        if (castResult.admission == MapBattleCommandAdmission::Started)
        {
            resolvedRequest = session->activeBattleCommand.CurrentRequest();
            executionEpoch  = session->activeBattleCommand.ExecutionEpoch();
            resolvedNow     = session->activeBattleCommand.ResolveAnimatingImmediately(nowMillis);
        }
        for (protocol::SubPacket& packet : castResult.clientSends)
        {
            result.clientSends.push_back(std::move(packet));
        }
    }

    if (HasCurrentEvent(*session))
    {
        EventRuntimeResult endResult = EndCurrentEvent(sessionId);
        if (endResult.Succeeded())
        {
            for (protocol::SubPacket& packet : endResult.clientSends)
            {
                result.clientSends.push_back(std::move(packet));
            }
        }
    }

    if (!castResult.Succeeded())
    {
        AppendBattleCommandRefusal(result.clientSends, sessionId, commandId, targetActorId, castResult.error);
        return true;
    }

    if (resolvedNow)
    {
        MapBattleCommandTickResult resolved =
            ResolvePlayerBattleCommand(sessionId, resolvedRequest, executionEpoch, nowMillis);
        if (resolved.error != MapBattleCommandTickError::None)
        {
            result.clientSends.clear();
            result.error = MapRuntimeError::MissingSession;
            return false;
        }
        RouteAddressedSends(resolved.clientSends, sessionId, [this](std::uint32_t recipient, std::vector<protocol::SubPacket>&& sends)
                            {
                                AppendPendingSessionSends(recipient, std::move(sends));
                            });
        for (protocol::SubPacket& packet : resolved.clientSends)
        {
            result.clientSends.push_back(std::move(packet));
        }
        for (auto& [targetSessionId, sends] : resolved.crossSessionSends)
        {
            AppendPendingSessionSends(targetSessionId, std::move(sends));
        }
    }

    if (resolvedNow)
    {
        session = sessions_.GetSession(sessionId);
        if (session == nullptr || !session->character ||
            session->registrationGeneration != registration ||
            session->worldRegistrationGeneration != worldRegistration)
        {
            return true;
        }
        auto pending = DrainPendingPlayerBattleCommand(sessionId, nowMillis);
        if (pending.error != MapBattleCommandTickError::None)
        {
            result.clientSends.clear();
            result.error = MapRuntimeError::MissingSession;
            return false;
        }
        RouteAddressedSends(pending.clientSends, sessionId, [this](std::uint32_t recipient, std::vector<protocol::SubPacket>&& sends)
                            {
                                AppendPendingSessionSends(recipient, std::move(sends));
                            });
        result.clientSends.insert(result.clientSends.end(),
                                  std::make_move_iterator(pending.clientSends.begin()),
                                  std::make_move_iterator(pending.clientSends.end()));
        for (auto& [targetSessionId, sends] : pending.crossSessionSends)
        {
            AppendPendingSessionSends(targetSessionId, std::move(sends));
        }
    }
    return true;
}

bool MapRuntime::ApplyTargetState(
    MapRuntimeResult&              result,
    const MapPacketProcessorEvent& event)
{
    if (event.action != MapSessionAction::TargetSet && event.action != MapSessionAction::TargetLocked)
    {
        return true;
    }

    MapSession* session = sessions_.GetSession(event.sessionId);
    if (session == nullptr)
    {
        result.error = MapRuntimeError::MissingSession;
        return false;
    }

    if (!players_.Contains(event.sessionId))
    {
        return true;
    }

    PlayerRegistryResult playerResult = event.action == MapSessionAction::TargetSet
                                            ? players_.UpdatePlayerTargetState(*session)
                                            : players_.UpdatePlayerLockedTarget(*session);
    if (!playerResult.Succeeded())
    {
        result.playerRegistryError = playerResult.error;
        result.error               = MapRuntimeError::PlayerRegistryFailed;
        return false;
    }

    if (event.action == MapSessionAction::TargetSet && session->character.has_value())
    {
        // A drawn player who selects another live enemy attacks it.
        if (session->character->actorState == protocol::map::kSetActorStateActive)
        {
            static_cast<void>(EngageSelectedTarget(*session, session->currentTarget));
        }
        std::optional<protocol::SubPacket> targetConfirm =
            protocol::map::BuildSetActorTargetAnimatedPacket(
                session->character->id,
                session->currentTarget);
        if (targetConfirm.has_value())
        {
            BroadcastToZone(
                session->zoneId,
                { std::move(*targetConfirm) },
                session->sessionId,
                session->character->position,
                SessionBroadcastScope(*session));
        }
    }

    return true;
}

bool HarmfulMedicinePreventsCommand(const StatusEffectContainer& effects,
                                    const BattleCommandType      type,
                                    const std::uint64_t          nowMillis)
{
    const bool asleep        = effects.HasActiveStatus(static_cast<std::uint32_t>(bahamut::StatusEffect::Sleep), nowMillis);
    const bool sleepPrevents = type == BattleCommandType::Magic || type == BattleCommandType::WeaponSkill ||
                               type == BattleCommandType::Ability || type == BattleCommandType::AutoAttack || type == BattleCommandType::Range;
    return (asleep && sleepPrevents) ||
           (type == BattleCommandType::Magic && effects.HasActiveStatus(static_cast<std::uint32_t>(bahamut::StatusEffect::Silence), nowMillis));
}

namespace runtime_detail
{

inline constexpr std::uint8_t kCastChantId = 0xF0U;

} // namespace runtime_detail

[[nodiscard]] double StatusEnmityScale(
    const StatusEffectContainer& container, const std::uint64_t nowMillis) noexcept
{
    double scale = 1.0;
    for (const bahamut::StatusEnmityRule& rule : bahamut::kEnmityRules)
    {
        if (rule.magnitudeSign != 0 || rule.damageOnly)
        {
            continue;
        }
        const StatusEffect* effect = FindDefenderStatus(container, rule.id);
        if (effect != nullptr && !effect->IsExpired(nowMillis))
        {
            scale *= effect->tier == 2U ? rule.tier2Scale : rule.scale;
        }
    }
    return scale;
}

[[nodiscard]] double DamageEnmityScale(
    const StatusEffectContainer& container, const std::uint64_t nowMillis) noexcept
{
    double scale = 1.0;
    for (const bahamut::StatusEnmityRule& rule : bahamut::kEnmityRules)
    {
        if (!rule.damageOnly)
        {
            continue;
        }
        const StatusEffect* effect = FindDefenderStatus(container, rule.id);
        if (effect != nullptr && !effect->IsExpired(nowMillis))
        {
            scale *= effect->tier == 2U ? rule.tier2Scale : rule.scale;
        }
    }
    return scale;
}

[[nodiscard]] double EnmityMedicineEnmityScale(
    const StatusEffectContainer& container, const std::uint64_t nowMillis) noexcept
{
    // Mapping the guide's Enmity value to generated enmity is UNESTABLISHED.
    // Use 1 + signed magnitude / 100 while each status is live.
    double scale = 1.0;
    for (const bahamut::StatusEnmityRule& rule : bahamut::kEnmityRules)
    {
        if (rule.magnitudeSign == 0)
        {
            continue;
        }
        const StatusEffect* effect = FindDefenderStatus(container, rule.id);
        if (effect != nullptr && !effect->IsExpired(nowMillis))
        {
            const double magnitude = static_cast<double>(effect->magnitude) / 100.0;
            scale *= rule.magnitudeSign > 0 ? 1.0 + magnitude : std::max(0.0, 1.0 - magnitude);
        }
    }
    return scale;
}

bool PlayerSharesMobScope(
    const MapSession& player, const MobState& mob, const MapSessionContainer& sessions)
{
    if (!player.character || player.zoneId != mob.zoneId)
    {
        return false;
    }
    const auto& character = *player.character;
    if (mob.owningSessionId == 0U)
    {
        return character.currentContentInstanceId == 0U && !character.currentPrivateArea.has_value();
    }
    const auto* owner = sessions.GetSession(mob.owningSessionId);
    if (owner == nullptr)
    {
        return false;
    }
    return std::any_of(owner->contentAreas.begin(), owner->contentAreas.end(), [&](const MapContentAreaState& area)
                       {
                           return !area.isFinished && area.contentAreaId == mob.owningContentAreaId &&
                                  CharacterInContentScope(player, area);
                       });
}

// Retail's reply to a commandForced ActivateCommand press: 0x0134 then
// 0x0139 echoing the pressed command id (21001 Active / 21002 Passive) on
// one self-hit row. No 0x013C precedes it, unlike AppendWeaponStateFlushCompanions.
[[nodiscard]] bool AppendPlayerModeChange(
    std::vector<protocol::SubPacket>& sends,
    std::uint32_t                     actorId,
    std::uint32_t                     mainState)
{
    std::optional<protocol::SubPacket> statePacket =
        protocol::map::BuildSetActorStatePacket(
            actorId,
            mainState,
            protocol::map::kSetActorSubStateNone);

    protocol::map::CommandResult selfHit;
    selfHit.targetId = actorId;
    selfHit.hitNum   = 1;
    selfHit.effectId = 1;
    std::optional<protocol::SubPacket> modeChange =
        protocol::map::BuildCommandResultX01Packet(
            actorId,
            kWeaponStateFlushAnimX01,
            mainState == protocol::map::kSetActorStatePassive ? static_cast<std::uint32_t>(bahamut::Command::PassiveMode) : static_cast<std::uint32_t>(bahamut::Command::ActiveMode),
            selfHit);

    if (!statePacket.has_value() || !modeChange.has_value())
    {
        return false;
    }

    sends.push_back(std::move(*statePacket));
    sends.push_back(std::move(*modeChange));
    return true;
}

[[nodiscard]] bool AppendCommandDetailForSelf(
    std::vector<protocol::SubPacket>& sends,
    std::uint32_t                     actorId,
    std::uint16_t                     hotbarSlot,
    std::uint32_t                     recastSeconds,
    std::uint32_t                     recastEndUnix)
{
    // The spinner is per hotbar slot. The caller resolves which one was pressed.
    const std::array<protocol::map::SetActorPropertyValue, 2> values = {
        protocol::map::MakeSetActorPropertyUInt16(
            hash::MurmurHash2(
                "charaWork.parameterTemp.maxCommandRecastTime[" + std::to_string(hotbarSlot) + "]"),
            static_cast<std::uint16_t>(recastSeconds)),
        protocol::map::MakeSetActorPropertyUInt32(
            hash::MurmurHash2(
                "charaWork.parameterSave.commandSlot_recastTime[" + std::to_string(hotbarSlot) + "]"),
            recastEndUnix),
    };
    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildSetActorPropertyValuesPacket(
            actorId, "charaWork/commandDetailForSelf", values);
    if (!packet.has_value())
    {
        return false;
    }

    sends.push_back(std::move(*packet));
    return true;
}

namespace runtime_detail
{

// Retail picks the chant row from the begin-cast motion (cast_type), for players
// and monsters alike. Every begin-cast and readies in the retail captures agrees:
// motion 2 (THM/BLM spells, and a monster spell) with 0x50, motion 3 (CNJ/WHM
// spells) with 0x60, and readies motions 11 to 16 with 0xF0 down to 0xA0
// (1.23b ifrit_fight.xiv and party captures, 1.2x 7u and open beta captures).
// Other motions never appear in a capture and return 0.
[[nodiscard]] std::uint8_t CastChantId(std::uint8_t castType)
{
    constexpr std::uint8_t kThaumaturgyMotion  = 2U;
    constexpr std::uint8_t kConjuryMotion      = 3U;
    constexpr std::uint8_t kFirstReadiesMotion = 11U;
    constexpr std::uint8_t kLastReadiesMotion  = 16U;
    if (castType == kThaumaturgyMotion)
    {
        return 0x50U;
    }
    if (castType == kConjuryMotion)
    {
        return 0x60U;
    }
    if (castType >= kFirstReadiesMotion && castType <= kLastReadiesMotion)
    {
        return static_cast<std::uint8_t>((26U - castType) << 4U);
    }
    return 0U;
}

// A spell's chant: the retail row for its motion, else the generic cast chant.
[[nodiscard]] std::uint8_t SpellCastChantId(std::uint8_t castType)
{
    const std::uint8_t chantId = CastChantId(castType);
    return chantId != 0U ? chantId : kCastChantId;
}

} // namespace runtime_detail

// The held chant stays up: a part breaking or recovering must not drop it.
void AppendMobBreakageUpdate(
    std::vector<protocol::SubPacket>& sends,
    const MobState&                   mob,
    const BattleCommandRegistry&      registry)
{
    protocol::map::ActorSubStat subStat;
    subStat.breakage = BreakageByte(mob.statusEffects);
    subStat.mode     = mob.subStatMode;
    subStat.guard    = mob.subStatGuard;
    subStat.chantId  = mob.scriptChant;
    if (mob.casting)
    {
        subStat.chantId = SpellCastChantId(mob.castType);
    }
    else if (mob.readyingSkill && mob.activeSkillRequest.has_value())
    {
        const std::optional<BattleCommandSpec> spec =
            registry.Lookup(mob.activeSkillRequest->commandId);
        subStat.chantId = spec.has_value() ? CastChantId(spec->castType) : 0U;
    }
    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildSetActorSubStatPacket(mob.actorId, subStat);
    if (packet.has_value())
    {
        sends.push_back(std::move(*packet));
    }
}

void AppendPlayerCastClear(
    std::vector<protocol::SubPacket>& sends,
    std::uint32_t                     casterActorId)
{
    const std::array<protocol::map::SetActorPropertyValue, 2> values = {
        protocol::map::MakeSetActorPropertyUInt32(
            hash::MurmurHash2("playerWork.castCommandClient"), 0U),
        protocol::map::MakeSetActorPropertyUInt32(
            hash::MurmurHash2("playerWork.castEndClient"), 0U)
    };
    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildSetActorPropertyValuesPacket(
            casterActorId, "playerWork/castState", values);
    if (!packet.has_value())
    {
        return;
    }

    sends.push_back(std::move(*packet));
    // The gauge properties and chant animation are separate client state.
    AppendNpcChantClear(sends, casterActorId, 0U);
}

namespace runtime_detail
{

void ClearPlayerCastIfCasting(
    MapSession&                       session,
    std::vector<protocol::SubPacket>& sends)
{
    if (!session.character.has_value() ||
        session.activeBattleCommand.CurrentState() != BattleCommandState::Casting ||
        session.activeBattleCommand.CurrentRequest().commandType != BattleCommandType::Magic)
    {
        return;
    }

    AppendPlayerCastClear(sends, session.character->id);
}

} // namespace runtime_detail

using runtime_detail::ClearPlayerCastIfCasting;

void CancelPlayerBattleCommand(
    MapSession&                       session,
    std::vector<protocol::SubPacket>& sends,
    std::uint64_t                     nowMillis)
{
    const std::size_t before = sends.size();
    ClearPlayerCastIfCasting(session, sends);
    if (sends.size() != before)
    {
        runtime_detail::AppendQueuedStateCommit(sends, session.character->id);
    }
    session.activeBattleCommand.Cancel(nowMillis);
}

namespace runtime_detail
{

[[nodiscard]] std::uint16_t AddCombatModifier(
    const std::uint16_t base,
    const std::int32_t  modifier) noexcept
{
    return static_cast<std::uint16_t>(std::clamp<std::int32_t>(
        static_cast<std::int32_t>(base) + modifier,
        0,
        std::numeric_limits<std::uint16_t>::max()));
}

[[nodiscard]] std::int32_t GetCombatModifier(
    const MapSessionContainer& sessions,
    const MobRegistry&         mobs,
    const std::uint32_t        actorId,
    const std::uint32_t        modifierId) noexcept
{
    if (const MapSession* session = sessions.FindSessionByCharacterId(actorId);
        session != nullptr && session->character.has_value())
    {
        return GetActorModifier(*session, actorId, modifierId);
    }
    if (const MobState* mob = mobs.Get(actorId); mob != nullptr)
    {
        return GetMobModifier(*mob, modifierId);
    }
    return 0;
}

} // namespace runtime_detail

using runtime_detail::AddCombatModifier;

void ApplyCombatStatModifiers(
    BattleCommandDispatchStats& stats,
    const MapSessionContainer&  sessions,
    const MobRegistry&          mobs,
    const std::uint32_t         sourceActorId,
    const std::uint32_t         targetActorId,
    const BattleCommandType     commandType) noexcept
{
    if (commandType == BattleCommandType::Magic)
    {
        stats.sourceCritPower = AddCombatModifier(
            0U, GetCombatModifier(sessions, mobs, sourceActorId, kMagicCriticalHitPotencyModifierId));
        if (const auto* source = sessions.FindSessionByCharacterId(sourceActorId); source && source->character)
        {
            stats.sourceCritPower = AddCombatModifier(stats.sourceCritPower, source->character->parameters.magicCritPotency);
        }
        stats.targetCritResilience = AddCombatModifier(
            0U, GetCombatModifier(sessions, mobs, targetActorId, kMagicCriticalHitResilienceModifierId));
        // Player casts add status AMP at their own dispatch.
        if (const MobState* sourceMob = mobs.Get(sourceActorId); sourceMob != nullptr)
        {
            stats.sourceAttackMagicPotency = AddCombatModifier(
                stats.sourceAttackMagicPotency, GetMobModifier(*sourceMob, kAttackMagicPotencyModifierId));
        }
    }
    else
    {
        // The crit accuracy and crit evasion traits cover physical attacks only.
        if (const auto* source = sessions.FindSessionByCharacterId(sourceActorId); source && source->character)
        {
            stats.sourceCritRating = AddCombatModifier(stats.sourceCritRating, source->character->parameters.physicalCritRatingBonus);
        }
        if (const auto* target = sessions.FindSessionByCharacterId(targetActorId); target && target->character)
        {
            stats.targetCritEvasion = AddCombatModifier(stats.targetCritEvasion, target->character->parameters.criticalHitEvasion);
        }
    }
    stats.sourceAttackModifier =
        GetCombatModifier(sessions, mobs, sourceActorId, kAttackModifierId);
    if (const auto* source = sessions.FindSessionByCharacterId(sourceActorId); source && source->character)
    {
        stats.sourceAttackModifier = static_cast<std::int32_t>(std::clamp<std::int64_t>(
            static_cast<std::int64_t>(stats.sourceAttackModifier) +
                PlayerAttributeMedicineModifier(*source->character, kAttackModifierId, CurrentMillisecondsUtc()) +
                BerserkAttackModifier(source->statusEffects),
            INT32_MIN,
            INT32_MAX));
    }
    // The physical stat ratio and the player-defender cut read these for
    // players only; a mob keeps the zero class and attributes.
    if (const auto* source = sessions.FindSessionByCharacterId(sourceActorId); source && source->character)
    {
        stats.sourceClassId      = ClassIdValue<std::uint16_t>(source->character->parameters.mainSkill);
        stats.sourceVitality     = source->vitality;
        stats.sourceIntelligence = source->intelligence;
        stats.sourceMind         = source->mind;
        stats.sourcePiety        = source->piety;
    }
    if (const auto* target = sessions.FindSessionByCharacterId(targetActorId); target && target->character)
    {
        stats.targetClassId   = ClassIdValue<std::uint16_t>(target->character->parameters.mainSkill);
        stats.targetDexterity = target->dexterity;
    }
    stats.sourceAccuracy = AddCombatModifier(
        stats.sourceAccuracy,
        GetCombatModifier(sessions, mobs, sourceActorId, kAccuracyModifierId));
    stats.targetEvasion = AddCombatModifier(
        stats.targetEvasion,
        GetCombatModifier(sessions, mobs, targetActorId, kEvasionModifierId));
    stats.targetDefense = AddCombatModifier(
        stats.targetDefense,
        GetCombatModifier(sessions, mobs, targetActorId, kDefenseModifierId));
    if (const auto* target = sessions.FindSessionByCharacterId(targetActorId); target && target->character)
    {
        stats.targetDefense = AddCombatModifier(stats.targetDefense, BerserkDefenseModifier(target->statusEffects));
    }
    stats.targetMagicResistance = static_cast<std::uint16_t>(std::clamp<std::int32_t>(
        GetCombatModifier(sessions, mobs, targetActorId, kMagicResistanceModifierId), 0, UINT16_MAX));
}

// Quantize attacker position around the target for position bonus checks.
[[nodiscard]] std::uint8_t ComputeHitDirection(
    const CharacterPosition& attacker,
    const CharacterPosition& target) noexcept
{
    const double dx = attacker.x - target.x;
    const double dz = attacker.z - target.z;
    if (dx == 0.0 && dz == 0.0)
    {
        return kHitDirectionFront;
    }
    constexpr double kHitDirTwoPi     = kPi * 2.0;
    constexpr double kHitDirQuarterPi = kPi / 4.0;
    constexpr double kHitDirHalfPi    = kPi / 2.0;
    double           angle            = std::atan2(dx, dz) - target.rotation + kHitDirQuarterPi;
    while (angle < 0.0)
    {
        angle += kHitDirTwoPi;
    }
    while (angle >= kHitDirTwoPi)
    {
        angle -= kHitDirTwoPi;
    }
    const int                             side      = static_cast<int>(angle / kHitDirHalfPi) % 4;
    constexpr std::array<std::uint8_t, 4> kSideBits = {
        kHitDirectionFront, kHitDirectionRight, kHitDirectionRear, kHitDirectionLeft
    };
    return kSideBits[static_cast<std::size_t>(side)];
}

// Magic commands replace the physical potency pair in ApplyCombatStatModifiers.
void FillCritDispatchStats(
    BattleCommandDispatchStats& stats,
    const BattleEntity&         source,
    const BattleEntity&         target,
    const std::uint16_t         sourceLevel,
    const std::uint16_t         targetLevel) noexcept
{
    stats.sourceCritRating     = source.criticalHitRating;
    stats.targetCritEvasion    = target.criticalHitEvasion;
    stats.sourceCritPower      = source.criticalHitAttackPower;
    stats.targetCritResilience = target.criticalHitResilience;
    stats.sourceLevel          = sourceLevel;
    stats.targetLevel          = targetLevel;
}

// Physical attacker inputs for Lua damage and TP. Attack is the
// equipment projection; Lua adds the STR-derived term itself.
void FillPhysicalDispatchStats(
    BattleCommandDispatchStats& stats,
    const BattleEntity&         source,
    const std::uint32_t         weaponDelayMs) noexcept
{
    stats.sourceStrength      = source.strength;
    stats.sourceAttack        = source.attack;
    stats.sourceDexterity     = source.dexterity;
    stats.sourceWeaponDelayMs = weaponDelayMs;
}

bool MapRuntime::ApplyLuaBattleCommandSetRecast(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    MapSession* source = sessions_.GetSession(status.sessionId);
    if (status.hook != MapLuaHookKind::BattleCommand || source == nullptr ||
        source->ActorId() != status.characterId || action.actionCommandId == 0U ||
        action.actionCommandId != status.sourceBattleCommandId)
    {
        SetLuaActionFailure(result, status, "invalid battle command recast override");
        return false;
    }
    source->battleCommandReadyAt[action.actionCommandId] =
        CurrentMillisecondsUtc() + action.battleCommandRecastMs;
    return true;
}

bool MapRuntime::UseTrustAction(
    const std::uint32_t trustSessionId,
    const std::uint32_t commandId,
    const std::uint32_t targetActorId,
    const std::uint64_t nowMillis)
{
    MapSession* trust = sessions_.GetSession(trustSessionId);
    if (trust == nullptr || !trust->isClientless || !trust->character.has_value())
    {
        return false;
    }
    if (commandId > std::numeric_limits<std::uint16_t>::max())
    {
        return false;
    }

    // allowBuffer is false: a trust never queues a press behind a running command.
    MapCastBattleCommandResult cast =
        ProcessPlayerCommandRequest(trustSessionId, static_cast<std::uint16_t>(commandId), targetActorId, nowMillis, false);
    if (!cast.Succeeded())
    {
        return false;
    }
    // The trust has no client, so only viewers receive the admission packets.
    if (!cast.clientSends.empty())
    {
        MirrorPeerVisibleSends(trustSessionId, cast.clientSends);
    }

    // An instant action resolves now, as for a pressed hotbar slot; a cast resolves on the tick.
    const BattleCommandRequest request = trust->activeBattleCommand.CurrentRequest();
    const std::uint64_t        epoch   = trust->activeBattleCommand.ExecutionEpoch();
    if (!trust->activeBattleCommand.ResolveAnimatingImmediately(nowMillis))
    {
        return true;
    }
    MapBattleCommandTickResult resolved = ResolvePlayerBattleCommand(trustSessionId, request, epoch, nowMillis);
    if (resolved.error != MapBattleCommandTickError::None)
    {
        return false;
    }
    RouteAddressedSends(resolved.clientSends, trustSessionId, [this](std::uint32_t recipient, std::vector<protocol::SubPacket>&& sends)
                        {
                            AppendPendingSessionSends(recipient, std::move(sends));
                        });
    if (!resolved.clientSends.empty())
    {
        MirrorPeerVisibleSends(trustSessionId, resolved.clientSends);
    }
    for (auto& [targetSessionId, sends] : resolved.crossSessionSends)
    {
        if (!sends.empty())
        {
            AppendPendingSessionSends(targetSessionId, std::move(sends));
        }
    }
    return true;
}

bool MapRuntime::ProbeTrustAction(
    const std::uint32_t trustSessionId,
    const std::uint32_t commandId,
    const std::uint32_t targetActorId,
    const std::uint64_t nowMillis)
{
    const MapSession* trust = sessions_.GetSession(trustSessionId);
    if (trust == nullptr || !trust->isClientless || !trust->character.has_value() ||
        commandId > std::numeric_limits<std::uint16_t>::max())
    {
        return false;
    }
    return ProcessPlayerCommandRequest(trustSessionId, static_cast<std::uint16_t>(commandId), targetActorId, nowMillis, false, true)
        .Succeeded();
}

} // namespace bahamut::map
