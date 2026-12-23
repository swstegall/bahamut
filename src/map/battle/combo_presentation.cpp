#include "battle/combo_presentation.h"

#include "battle/battle_command_registry.h"
#include "battle/battle_command_request.h"
#include "data/enums/status_effect.h"
#include "hash/murmur2.h"
#include "map_runtime.h"
#include "protocol/game/s2c/0x0137_set_actor_property.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <utility>

namespace bahamut::map
{

void AppendComboProperties(
    const std::uint32_t actorId, const std::uint32_t first, const std::uint32_t second, std::vector<protocol::SubPacket>& sends, const float costBonusRate)
{
    const std::array values{
        protocol::map::MakeSetActorPropertyFloat32(hash::MurmurHash2("playerWork.comboCostBonusRate"), costBonusRate),
        protocol::map::MakeSetActorPropertyUInt32(hash::MurmurHash2("playerWork.comboNextCommandId[0]"), first),
        protocol::map::MakeSetActorPropertyUInt32(hash::MurmurHash2("playerWork.comboNextCommandId[1]"), second)
    };
    if (auto packet = protocol::map::BuildSetActorPropertyValuesPacket(actorId, "playerWork/combo", values, false, false))
    {
        sends.push_back(std::move(*packet));
    }
}

float ComboCostBonusRate(const BattleCommandRegistry& registry, const std::uint32_t first, const std::uint32_t second)
{
    for (const std::uint32_t commandId : { first, second })
    {
        const auto spec = commandId != 0U ? registry.Lookup(static_cast<std::uint16_t>(commandId)) : std::nullopt;
        if (spec && (spec->commandType == BattleCommandType::WeaponSkill || spec->commandType == BattleCommandType::Range))
        {
            return 1.0F;
        }
    }
    return 0.0F;
}

void ClearNativeCombo(MapRuntime& runtime, MapSession& session, std::vector<protocol::SubPacket>& sends)
{
    // A chain leaves either the status or the preceding command; bulk removal may already have taken the status.
    const bool held = session.lastBattleCommandId != 0U ||
                      session.statusEffects.Has(ToEffectId(
                          static_cast<std::uint32_t>(bahamut::StatusEffect::Combo) - kCharacterStatusEffectIdBase));
    if (!held)
    {
        return;
    }
    auto removed = runtime.RemoveActorStatusEffect(
        session.sessionId, session.ActorId(), static_cast<std::uint32_t>(bahamut::StatusEffect::Combo));
    if (removed.clientSends.empty())
    {
        AppendComboProperties(session.ActorId(), 0U, 0U, sends);
    }
    sends.insert(sends.end(), std::make_move_iterator(removed.clientSends.begin()), std::make_move_iterator(removed.clientSends.end()));
    session.lastBattleCommandId   = 0U;
    session.lastBattleCommandAtMs = 0U;
}

void MarkNativeComboHit(
    const BattleCommandRegistry& registry, const MapSession& session, const BattleCommandSpec& spec, const bool isCombo, const std::span<ActionResult> rows)
{
    if (!isCombo)
    {
        return;
    }
    std::uint32_t step = spec.comboStep;
    if (step == 0U)
    {
        // Zero-step finishers use the preceding step's successor, capped at the third visual.
        const auto previous = registry.Lookup(static_cast<std::uint16_t>(session.lastBattleCommandId));
        step                = previous ? std::min<std::uint32_t>(previous->comboStep + 1U, 3U) : 2U;
    }
    for (ActionResult& row : rows)
    {
        if (row.landed)
        {
            row.effectId |= step << 15U;
            return;
        }
    }
}

} // namespace bahamut::map
