#include "spell.h"
#include "battle/battle_action_reader.h"
#include "command/action_owner.h"
#include "data/combat_parameters.h"

#include <algorithm>
#include <array>
#include <stdexcept>

namespace bahamut::map
{
namespace
{

constexpr std::uint32_t kRawSpellMpScale         = 1000U;
constexpr std::uint32_t kRawSpellMpCeilingOffset = kRawSpellMpScale - 1U;

struct HostileMobSpellRoute
{
    std::uint32_t    id = 0;
    std::string_view scriptName;
};

#include "spell.generated.inc"

} // namespace

// Spells use raw catalog thousandths of the active level pool.
std::uint32_t CalculateSpellCost(
    std::uint16_t level, std::uint16_t rawCost) noexcept
{
    for (const SpellMpBand& band : kSpellMpBands)
    {
        if (level <= band.maxLevel)
        {
            const std::uint32_t pool =
                band.basePool +
                band.levelSlope * (static_cast<std::uint32_t>(level) - band.levelOffset);
            return (pool * rawCost + kRawSpellMpCeilingOffset) / kRawSpellMpScale;
        }
    }
    return 0U;
}

std::span<const Spell> GetSpells()
{
    return kDefinitions;
}

const Spell* FindSpell(std::uint32_t id)
{
    const auto found = std::lower_bound(kDefinitions.begin(), kDefinitions.end(), id, [](const Spell& entry, std::uint32_t value)
                                        {
                                            return entry.id < value;
                                        });
    return found != kDefinitions.end() && found->id == id ? &*found : nullptr;
}

std::vector<Spell> LoadSpellList()
{
    std::vector<Spell> definitions;
    for (auto& row : ReadBattleActionRows("spell", ActionOwner::Spell, BattleCommandType::Magic))
    {
        const auto* source = FindSpell(row.id);
        ApplyGeneratedSpec(row.battle, source->battle);
        definitions.push_back(Spell{ row.id, row.classId, row.level, std::move(row.battle), source->mobUsable, source->alliedMobUsable });
    }
    return definitions;
}

std::string_view FindHostileMobSpellScript(std::uint32_t id)
{
    for (const HostileMobSpellRoute& route : kHostileMobRoutes)
    {
        if (route.id == id)
        {
            return route.scriptName;
        }
    }
    return {};
}

} // namespace bahamut::map
