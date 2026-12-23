#include <catch2/catch_test_macros.hpp>

#include "map_runtime_tests_common.h"
#include "spell.h"

#include <algorithm>
#include <array>
#include <chrono>

TEST_CASE("Normal spell MP band boundaries retain catalog input", "[battle][map][spell-cost]")
{
    const auto spells = bahamut::map::LoadSpellList();
    const auto cure   = std::find_if(spells.begin(), spells.end(), [](const auto& spell)
                                     {
                                       return spell.id == 27346U;
                                     });
    const auto cura   = std::find_if(spells.begin(), spells.end(), [](const auto& spell)
                                     {
                                       return spell.id == 27347U;
                                     });
    REQUIRE(cure != spells.end());
    REQUIRE(cura != spells.end());
    REQUIRE(cure->battle.mpCost == 40U);
    REQUIRE(cura->battle.mpCost == 100U);
    constexpr std::array<std::uint16_t, 10> levels = { 1U, 10U, 11U, 20U, 21U, 30U, 31U, 40U, 41U, 50U };
    constexpr std::array<std::uint32_t, 10> costs  = { 5U, 8U, 9U, 16U, 18U, 32U, 35U, 60U, 66U, 112U };
    for (std::size_t index = 0U; index < levels.size(); ++index)
    {
        CHECK(bahamut::map::CalculateSpellCost(levels[index], cure->battle.mpCost) == costs[index]);
        CHECK(bahamut::map::CalculateSpellCost(levels[index], 0U) == 0U);
    }
    CHECK(bahamut::map::CalculateSpellCost(17U, 75U) == 26U);
    CHECK(bahamut::map::CalculateSpellCost(6U, cure->battle.mpCost) == 7U);
    CHECK(bahamut::map::CalculateSpellCost(17U, cura->battle.mpCost) == 34U);
}

TEST_CASE("A spell combo follow-up quotes the full normal class cost", "[map][battle][combo][spell-cost]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<FakeMapLuaRuntime> primed(MakeCharacter());
    bahamut::map::MapRuntime&           runtime = primed.runtime;
    auto*                               caster  = runtime.Sessions().GetSession(0x100U);
    REQUIRE(caster != nullptr);
    caster->character->actorState                = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.mainSkill      = bahamut::ClassId::Cnj;
    caster->character->parameters.mainSkillLevel = 17U;
    caster->character->classLevels.cnj           = 17U;
    caster->character->currentJob                = bahamut::kNoClassId;
    caster->character->parameters.hp = caster->character->parameters.hpMax = 100U;
    caster->character->parameters.mp                                       = 0U;
    BattleCommandSpec spell;
    spell.commandType = BattleCommandType::Magic;
    spell.mainTarget  = 31U;
    spell.mpCost      = 40U;
    REQUIRE(runtime.BattleCommands().Register(27346U, spell));
    CHECK(CalculateSpellCost(17U, 40U) == 14U);
    CHECK(runtime.CastBattleCommand(0x100U, 27346U, caster->ActorId(), 1000U).error == MapCastBattleCommandError::InsufficientMp);
    BattleCommandSpec predecessor;
    predecessor.commandType = BattleCommandType::Magic;
    predecessor.comboStep   = 1U;
    predecessor.comboId1    = 27346U;
    REQUIRE(runtime.BattleCommands().Register(27313U, predecessor));
    const auto now                = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                   std::chrono::system_clock::now().time_since_epoch())
                                                                   .count());
    caster->lastBattleCommandId   = 27313U;
    caster->lastBattleCommandAtMs = now;
    StatusEffect combo;
    combo.id         = ToEffectId(223205U);
    combo.appliedAt  = now;
    combo.durationMs = 12000U;
    caster->statusEffects.Add(combo);
    caster->character->parameters.mp = 14U;
    REQUIRE(runtime.CastBattleCommand(0x100U, 27346U, caster->ActorId(), 1000U).Succeeded());
    CHECK(caster->activeBattleCommand.CurrentRequest().isCombo);
    CHECK(caster->activeBattleCommand.CurrentRequest().effectiveMpQuote == 14U);
}

TEST_CASE("Parsimony halves only an attack spell MP quote", "[map][battle][parsimony][spell-cost]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<FakeMapLuaRuntime> primed(MakeCharacter());
    bahamut::map::MapRuntime&           runtime = primed.runtime;
    auto*                               caster  = runtime.Sessions().GetSession(0x100U);
    REQUIRE(caster != nullptr);
    caster->character->actorState                = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.mainSkill      = bahamut::ClassId::Cnj;
    caster->character->parameters.mainSkillLevel = 17U;
    caster->character->classLevels.cnj           = 17U;
    caster->character->currentJob                = bahamut::kNoClassId;
    caster->character->parameters.hp = caster->character->parameters.hpMax = 100U;
    caster->character->parameters.mp = caster->character->parameters.mpMax = 200U;

    constexpr std::uint16_t kFire = 27310U, kCure = 27346U, kSleep = 27306U, kPredecessor = 27313U;
    const auto              registerSpell = [&](const std::uint16_t id, const std::uint8_t actionType)
    {
        BattleCommandSpec spell;
        spell.commandType = BattleCommandType::Magic;
        spell.actionType  = actionType;
        spell.mainTarget  = 31U;
        spell.mpCost      = 41U;
        REQUIRE(runtime.BattleCommands().Register(id, spell));
    };
    registerSpell(kFire, 2U);
    registerSpell(kCure, 3U);
    registerSpell(kSleep, 4U);

    const auto   now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                      std::chrono::system_clock::now().time_since_epoch())
                                                      .count());
    StatusEffect parsimony;
    parsimony.id         = ToEffectId(223233U);
    parsimony.appliedAt  = now;
    parsimony.durationMs = 30000U;
    REQUIRE(caster->statusEffects.Add(parsimony) == AddResult::Applied);
    const std::uint64_t generation = caster->statusEffects.Get(ToEffectId(223233U))->instanceGeneration;

    const auto quote = [&](const std::uint16_t id)
    {
        REQUIRE(runtime.CastBattleCommand(0x100U, id, caster->ActorId(), 1000U).Succeeded());
        const BattleCommandRequest request = caster->activeBattleCommand.CurrentRequest();
        caster->activeBattleCommand.Cancel(now);
        return request;
    };

    const BattleCommandRequest fire = quote(kFire);
    CHECK(fire.effectiveMpQuote == 7U);
    CHECK(fire.parsimonyGeneration == generation);
    const BattleCommandRequest cure = quote(kCure);
    CHECK(cure.effectiveMpQuote == CalculateSpellCost(17U, 41U));
    CHECK(cure.parsimonyGeneration == 0U);
    const BattleCommandRequest sleep = quote(kSleep);
    CHECK(sleep.effectiveMpQuote == 14U);
    CHECK(sleep.parsimonyGeneration == 0U);

    BattleCommandSpec predecessor;
    predecessor.commandType = BattleCommandType::Magic;
    predecessor.comboStep   = 1U;
    predecessor.comboId1    = kFire;
    REQUIRE(runtime.BattleCommands().Register(kPredecessor, predecessor));
    caster->lastBattleCommandId   = kPredecessor;
    caster->lastBattleCommandAtMs = now;
    StatusEffect combo;
    combo.id         = ToEffectId(223205U);
    combo.appliedAt  = now;
    combo.durationMs = 12000U;
    caster->statusEffects.Add(combo);
    const BattleCommandRequest followUp = quote(kFire);
    CHECK(followUp.isCombo);
    CHECK(followUp.effectiveMpQuote == 7U);
    CHECK(followUp.parsimonyGeneration == generation);

    REQUIRE(caster->statusEffects.Remove(ToEffectId(223233U)));
    caster->lastBattleCommandId      = 0U;
    const BattleCommandRequest plain = quote(kFire);
    CHECK(plain.effectiveMpQuote == 14U);
    CHECK(plain.parsimonyGeneration == 0U);
}

TEST_CASE("A job spell quotes the level-scaled MP cost", "[map][battle][spell-cost]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<FakeMapLuaRuntime> primed(MakeCharacter());
    bahamut::map::MapRuntime&           runtime = primed.runtime;
    auto*                               caster  = runtime.Sessions().GetSession(0x100U);
    REQUIRE(caster != nullptr);
    caster->character->actorState                = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.mainSkill      = bahamut::ClassId::Thm;
    caster->character->parameters.mainSkillLevel = 50U;
    caster->character->classLevels.thm           = 50U;
    caster->character->currentJob                = bahamut::ClassId::Blm;
    caster->character->parameters.hp = caster->character->parameters.hpMax = 100U;
    caster->character->parameters.mpMax                                    = 1000U;

    constexpr std::uint16_t kFlare = 27318U;
    BattleCommandSpec       spell;
    spell.commandType = BattleCommandType::Magic;
    spell.mainTarget  = 31U;
    spell.mpCost      = 200U;
    REQUIRE(runtime.BattleCommands().Register(kFlare, spell));
    // Flare is a job action, so it has to be acquired to reach the MP gate.
    caster->character->acquiredCommands = { kFlare };
    caster->character->parameters.mp    = 559U;
    CHECK(runtime.CastBattleCommand(0x100U, kFlare, caster->ActorId(), 1000U).error == MapCastBattleCommandError::InsufficientMp);
    caster->character->parameters.mp = 560U;
    REQUIRE(runtime.CastBattleCommand(0x100U, kFlare, caster->ActorId(), 1000U).Succeeded());
    CHECK(caster->activeBattleCommand.CurrentRequest().effectiveMpQuote == 560U);
}
