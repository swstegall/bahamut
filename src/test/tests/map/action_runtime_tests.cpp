#include "ability.h"
#include "ai/helpers/target_find.h"
#include "battle/battle_command_target_policy.h"
#include "battle/body_radius.h"
#include "battle/combat_status.h"
#include "common/db/fake_database.h"
#include "crafting/crafting_facility.h"
#include "data/enums/action.h"
#include "data/enums/item.h"
#include "data/enums/status_effect.h"
#include "data/loader.h"
#include "director/mob_spawn_points.h"
#include "fixtures/log_capture.h"
#include "fixtures/mob_part_rules.h"
#include "harness/starter_actions.h"
#include "log/log.h"
#include "log/logging_settings.h"
#include "lua/activity_catalog.h"
#include "lua/gathering_catalog.h"
#include "lua/items.h"
#include "lua/lua_battle_command.h"
#include "lua/lua_status_effect.h"
#include "lua/map_lua_item_data.h"
#include "map/map_runtime_inventory.h"
#include "map/map_runtime_movement.h"
#include "map_lua_runtime_tests_common.h"
#include "map_runtime_tests_common.h"
#include "map_settings.h"
#include "map_static_data.h"
#include "mob/ambient_mobs.h"
#include "mob/mob_skill_list.h"
#include "mob/mob_spell_list.h"
#include "mobskill.h"
#include "protocol/game/s2c/0x00cb_remove_actor.h"
#include "protocol/game/s2c/0x0134_set_actor_state.h"
#include "protocol/game/s2c/command_results.h"
#include "protocol/game/support/lua_params.h"
#include "spell.h"
#include "utils/charutils.h"
#include "weapon_skill.h"
#include "yaml_parser.h"
#include "zone/zone_in.h"

#include <array>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <numbers>
#include <optional>
#include <span>
#include <thread>
#include <unordered_map>
#include <utility>

namespace luaFixtures = bahamut::test::map_lua_runtime;

namespace
{

constexpr std::uint32_t kStatusLossRowType = 0x28000000U;

bahamut::map::MapSession SeedWithoutStatus()
{
    bahamut::map::MapSession seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    return seed;
}

struct RealLuaActionRuntime
{
    // Member order preserves teardown dependencies.
    bahamut::map::MapSession                                  seed = SeedWithoutStatus();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface{ *seed.character };
    bahamut::map::ZoneRegistry                                zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host{ luaFixtures::ProjectScriptsRoot() };
    bahamut::map::LuaHostMapRuntime                           lua{ host };
    bahamut::map::SeededMapRuntime                            runtime{ zones, lua };
};

bahamut::map::data::mobs::Records ProductionMobPlacements(const std::uint32_t zoneId)
{
    const auto& zones = bahamut::test::ProductionMapStaticData()->population.zones;
    const auto  found = std::find_if(zones.begin(), zones.end(), [zoneId](const auto& zone)
                                     {
                                        return zone.zoneId == zoneId;
                                     });
    REQUIRE(found != zones.end());
    return *found;
}

void RegisterFixtureMobSkillList(
    bahamut::tests::harness::CharacterInterfaceDatabase& database,
    const std::uint32_t                                  skillListId,
    const std::span<const std::uint32_t>                 skills)
{
    std::vector<bahamut::db::testing::Row> rows;
    for (const auto skill : skills)
    {
        rows.push_back({ static_cast<std::int64_t>(skillListId), static_cast<std::int64_t>(skill) });
    }
    database.onSelect(std::string(bahamut::map::kGetMobSkillListsSql),
                      { "skill_list_id", "skill_id" },
                      std::move(rows));
}

// Own only these copied population inputs; never recursively remove a shared root.
class LootPopulationFiles
{
public:
    LootPopulationFiles()
    {
        static std::uint64_t sequence{};
        const auto           stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        for (unsigned attempt = 0; attempt < 64; ++attempt)
        {
            root = std::filesystem::temp_directory_path() /
                   ("bahamut-loot-population-" + std::to_string(stamp) + '-' + std::to_string(sequence++));
            if (std::filesystem::create_directory(root))
            {
                directories.push_back(root);
                return;
            }
        }
        throw std::runtime_error("cannot allocate isolated loot population fixture");
    }

    ~LootPopulationFiles()
    {
        std::error_code error;
        for (auto path = files.rbegin(); path != files.rend(); ++path)
        {
            std::filesystem::remove(*path, error);
        }
        for (auto path = directories.rbegin(); path != directories.rend(); ++path)
        {
            std::filesystem::remove(*path, error);
        }
    }

    LootPopulationFiles(const LootPopulationFiles&)            = delete;
    LootPopulationFiles& operator=(const LootPopulationFiles&) = delete;

    void Write(const std::filesystem::path& relative, std::string_view contents)
    {
        auto parent = root;
        for (const auto& part : relative.parent_path())
        {
            parent /= part;
            if (std::filesystem::create_directory(parent))
            {
                directories.push_back(parent);
            }
        }
        const auto path = root / relative;
        if (std::find(files.begin(), files.end(), path) == files.end())
        {
            files.push_back(path);
        }
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        if (!output)
        {
            throw std::runtime_error("cannot write loot population fixture " + path.generic_string());
        }
    }

    std::filesystem::path root;

private:
    std::vector<std::filesystem::path> files;
    std::vector<std::filesystem::path> directories;
};

} // namespace

TEST_CASE("native leaves preserve TP grants and HP sacrifices", "[map][lua][class-actions][action-runtime]")
{
    using namespace bahamut::map;
    for (const std::uint16_t commandId : { std::uint16_t{ 27279 }, std::uint16_t{ 27343 } })
    {
        RealLuaActionRuntime application;
        auto& [seed, dbInterface, zones, host, lua, runtime] = application;
        REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
        auto* session                  = runtime.Sessions().GetSession(seed.sessionId);
        auto& character                = *session->character;
        character.parameters.mainSkill = commandId == 27279 ? bahamut::ClassId::Lnc : bahamut::ClassId::Cnj;
        // Blissful Mind stays one level below Enhanced Blissful Mind (Conjurer 32), which a level 50 Conjurer holds.
        const std::uint16_t level           = commandId == 27279 ? 50U : 31U;
        character.parameters.mainSkillLevel = level;
        character.classLevels.gla           = 50;
        character.classLevels.lnc = character.classLevels.cnj = level;
        character.currentJob                                  = bahamut::kNoClassId;
        character.parameters.hp = character.parameters.hpMax = 1000;
        character.parameters.tp                              = 1000;
        character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
        character.hotbar.classId                             = character.parameters.mainSkill;
        character.hotbar.entries                             = { { 0, commandId, 0 } };
        runtime.Commands()                                   = LoadCommandAcquisition();
        for (const auto& row : LoadWeaponSkillsList())
        {
            REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
        }
        for (const auto& row : LoadAbilitiesList())
        {
            REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
        }
        auto& mob  = runtime.Mobs().GetOrCreate(0x40001001);
        mob.zoneId = session->zoneId;
        mob.hp = mob.hpMax = 1000;
        mob.isHostile      = true;
        mob.position       = character.position;
        sol::state_view state(host.RawState());
        state.script("math.random = function() return 0.5 end");
        const auto target = commandId == 27279 ? mob.ActorId() : character.id;
        // Full Thrust needs an open miss timing window.
        session->timingCommandExpiresAtMs[static_cast<std::size_t>(bahamut::map::TimingCommandFlag::Miss)] = 2000;
        REQUIRE(runtime.ProcessCommandRequest(session->sessionId, commandId, target, 1000).Succeeded());
        const auto result = runtime.TickBattleCommandsAt(session->sessionId, 10000);
        REQUIRE(result.Succeeded());
        CHECK(session->battleCommandReadyAt.contains(commandId));
        if (commandId == 27279)
        {
            CHECK(character.parameters.tp == 1750);
            CHECK(mob.hp < 1000);
        }
        else
        {
            CHECK(character.parameters.hp == 750);
            REQUIRE(session->statusEffects.Get(ToEffectId(23228)) != nullptr);
            CHECK(session->statusEffects.Get(ToEffectId(23228))->magnitude == 250);
        }
    }
}

TEST_CASE("guarded additional commands refuse missing real Lua handlers", "[map][lua][class-actions][action-runtime]")
{
    using namespace bahamut::map;
    for (const std::string_view script : { "actions/weaponskills/missing_supported_leaf", "effects/regen" })
    {
        RealLuaActionRuntime application;
        auto& [seed, dbInterface, zones, host, lua, runtime] = application;
        REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
        auto* session                       = runtime.Sessions().GetSession(seed.sessionId);
        auto& character                     = *session->character;
        character.parameters.mainSkill      = bahamut::ClassId::Gla;
        character.parameters.mainSkillLevel = 50;
        character.classLevels.gla = character.classLevels.pug = 50;
        character.currentJob                                  = bahamut::kNoClassId;
        character.parameters.hp = character.parameters.hpMax = 1000;
        character.parameters.tp                              = 1000;
        character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
        character.hotbar.classId                             = bahamut::ClassId::Gla;
        character.hotbar.entries                             = { { 0, 27100, 0 } };
        runtime.Commands()                                   = LoadCommandAcquisition();
        BattleCommandSpec spec;
        spec.commandType = BattleCommandType::Ability;
        spec.scriptName  = script;
        spec.mainTarget  = 31;
        runtime.BattleCommands().Register(27100, spec);
        auto& mob  = runtime.Mobs().GetOrCreate(0x40001001);
        mob.zoneId = session->zoneId;
        mob.hp = mob.hpMax = 1000;
        mob.isHostile      = true;
        REQUIRE(runtime.ProcessCommandRequest(session->sessionId, 27100, character.id, 1000).Succeeded());
        const auto result = runtime.TickBattleCommandsAt(session->sessionId, 10000);
        CHECK_FALSE(result.finalized);
        CHECK(result.clientSends.empty());
        CHECK(character.parameters.tp == 1000);
        CHECK(mob.hp == 1000);
        CHECK(session->battleCommandReadyAt.empty());
        CHECK(session->lastBattleCommandId == 0U);
    }
}

TEST_CASE("gathering definitions execute through EventStart", "[map][lua][commands][action-runtime]")
{
    using namespace bahamut::map;
    auto                                                      fixture = luaFixtures::MakeSession();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*fixture.character);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime                                         lua(host, std::vector<MapLuaStaticActorEntry>{}, std::vector<MapLuaStaticActorEntry>{});
    SeededMapRuntime                                          runtime(zones, lua);
    REQUIRE(runtime.ProcessSessionBegin({ fixture.sessionId, true }).Succeeded());
    auto* session = runtime.Sessions().GetSession(fixture.sessionId);
    REQUIRE(session != nullptr);
    REQUIRE(session->character.has_value());
    auto& character         = *session->character;
    character.parameters.tp = 2500;
    character.parameters.mp = 500;
    session->currentTarget  = 0x40001001U;
    auto& target            = runtime.Mobs().GetOrCreate(session->currentTarget);
    target.hp = target.hpMax = 123;
    target.zoneId            = session->zoneId;
    const auto definitions   = LoadGatheringActionsList();
    REQUIRE(definitions.size() == 107);
    runtime.Inventory().SetGatheringActions(definitions);
    const auto start = [&](std::uint32_t id)
    {
        const auto packet = BuildEventStartPacket(fixture.sessionId, fixture.sessionId, kStaticActorIdBase | id, 0x410, 0x510, 0, "commandContent", { 0x0F });
        REQUIRE(packet.has_value());
        return luaFixtures::ProcessClientSubPacket(runtime, *packet);
    };
    const auto unchangedBattle = [&]()
    {
        CHECK(character.parameters.tp == 2500);
        CHECK(character.parameters.mp == 500);
        CHECK(target.hp == 123);
        CHECK(session->activeBattleCommand.CurrentRequest().commandId == 0);
    };
    const auto clearStatuses = [&]()
    {
        while (!character.statusEffects.empty())
        {
            REQUIRE(runtime.RemoveActorStatusEffect(fixture.sessionId, session->ActorId(), character.statusEffects.front().statusId).Succeeded());
        }
        REQUIRE(session->statusEffects.Empty());
    };
    for (const auto& action : definitions)
    {
        CAPTURE(action.id);
        clearStatuses();
        // Stealth's shared class 200 does not create a new unlock mapping.
        // This fixture explicitly supplies an acquired, equipped action.
        const auto classId                  = action.classId == 200 ? 39 : action.classId;
        character.parameters.mainSkill      = bahamut::ClassIdFromValue(static_cast<std::uint8_t>(classId));
        character.parameters.mainSkillLevel = 50;
        REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassIdFromValue(static_cast<std::uint8_t>(classId)), 50));
        character.acquiredCommands = { action.id };
        character.hotbar.classId   = bahamut::ClassIdFromValue(static_cast<std::uint8_t>(classId));
        character.hotbar.entries   = { { 0, action.id, 0, 0 } };
        CHECK(runtime.ProcessCommandRequest(fixture.sessionId, static_cast<std::uint16_t>(action.id), target.actorId, 1000).error == MapCastBattleCommandError::CommandNotAvailable);
        CHECK(runtime.CastBattleCommand(fixture.sessionId, static_cast<std::uint16_t>(action.id), target.actorId, 1000).error == MapCastBattleCommandError::CommandNotAvailable);
        REQUIRE(session->statusEffects.Empty());
        const auto result = start(action.id);
        INFO(ToString(result.error));
        INFO(static_cast<int>(result.packetError));
        INFO(static_cast<int>(result.parseError));
        INFO(result.luaRuntimeStatus.message);
        REQUIRE(result.Succeeded());
        CHECK(result.luaRuntimeStatus.executed);
        CHECK(session->battleCommandReadyAt.contains(static_cast<std::uint16_t>(action.id)) == (action.recastSeconds != 0U));
        REQUIRE(session->statusEffects.Has(ToEffectId(action.statusId - kCharacterStatusEffectIdBase)));
        CHECK(session->currentEventOwner == 0);
        unchangedBattle();
    }
    const auto& action = definitions.front();
    for (int rejected = 0; rejected < 4; ++rejected)
    {
        clearStatuses();
        character.parameters.mainSkill = rejected == 0 ? bahamut::ClassId::Gla : bahamut::ClassId::Min;
        character.hotbar.classId       = character.parameters.mainSkill;
        character.acquiredCommands     = rejected == 3 ? std::vector<std::uint32_t>{} : std::vector<std::uint32_t>{ action.id };
        character.hotbar.entries       = rejected == 1 ? std::vector<CharacterHotbarEntry>{} : std::vector<CharacterHotbarEntry>{ { 0, action.id, 0, 0 } };
        session->playerState           = rejected == 2 ? PlayerLifeState::KO : PlayerLifeState::Normal;
        REQUIRE(start(action.id).Succeeded());
        CHECK(session->statusEffects.Empty());
        unchangedBattle();
    }
    session->playerState = PlayerLifeState::Normal;
    for (const auto& synthesis : LoadSynthesisActionsList())
    {
        CAPTURE(synthesis.id);
        character.parameters.mainSkill = bahamut::ClassIdFromValue(synthesis.classId == 200 ? 29 : synthesis.classId);
        character.hotbar.classId       = character.parameters.mainSkill;
        character.acquiredCommands     = { synthesis.id };
        character.hotbar.entries       = { { 0, synthesis.id, 0, 0 } };
        CHECK(runtime.ProcessCommandRequest(fixture.sessionId, static_cast<std::uint16_t>(synthesis.id), target.actorId, 1000).error == MapCastBattleCommandError::CommandNotAvailable);
        CHECK(runtime.CastBattleCommand(fixture.sessionId, static_cast<std::uint16_t>(synthesis.id), target.actorId, 1000).error == MapCastBattleCommandError::CommandNotAvailable);
        const auto result = start(synthesis.id);
        REQUIRE(result.Succeeded());
        CHECK_FALSE(result.luaRuntimeStatus.executed);
        CHECK(session->currentEventOwner == 0);
        CHECK(session->statusEffects.Empty());
        unchangedBattle();
    }
}

TEST_CASE("synthesis definitions reach the actual Lua selection consumer", "[map][lua][commands][action-runtime]")
{
    using namespace bahamut::map;
    auto       session     = luaFixtures::MakeSession();
    const auto definitions = LoadSynthesisActionsList();
    REQUIRE(definitions.size() == 52);
    bahamut::lua::LuaHost host(std::filesystem::current_path() / "src/test/tests/fixtures/lua/typed_actions");
    REQUIRE(host.LoadScriptCached("synthesis").Succeeded());
    const auto function = host.ResolveFunctionFromScriptCache("synthesis", "selected");
    REQUIRE(function.valid());
    const std::array<bahamut::lua::LuaCallbackArgument, 1> arguments{
        bahamut::lua::LuaCallbackArgument::Handle(bahamut::lua::LuaHandleKey::Entity({ session.ActorId() }))
    };
    for (const auto& action : definitions)
    {
        CAPTURE(action.id);
        session.character->parameters.mainSkill = bahamut::ClassIdFromValue(action.classId == 200 ? 29 : action.classId);
        session.character->hotbar.classId       = session.character->parameters.mainSkill;
        session.character->hotbar.entries       = { { 0, action.id, 0, 0 } };
        MapLuaDispatchContext context{ session, session.zoneId, 1 };
        context.synthesisActions = definitions;
        host.SetHandleResolver(std::make_shared<MapLuaHandleResolver>(context));
        const auto selected = host.CallFunctionWithResult(function, arguments);
        INFO(selected.message);
        REQUIRE(selected.Succeeded());
        REQUIRE(selected.returnValues.size() == 2);
        CHECK(selected.returnValues[0].numberValue == action.id);
        CHECK(selected.returnValues[1].numberValue == 1);
    }
    session.character->parameters.mainSkill = bahamut::ClassId::Min;
    MapLuaDispatchContext context{ session, session.zoneId, 1 };
    context.synthesisActions = definitions;
    host.SetHandleResolver(std::make_shared<MapLuaHandleResolver>(context));
    const auto rejected = host.CallFunctionWithResult(function, arguments);
    REQUIRE(rejected.Succeeded());
    CHECK(rejected.returnValues[0].numberValue == 0);
    CHECK(rejected.returnValues[1].numberValue == 0);
}

TEST_CASE("crafting quality attributes reach the Lua synthesis quality gain", "[map][lua][crafting][action-runtime]")
{
    using namespace bahamut::map;

    struct Expected
    {
        std::uint8_t classId;
        int          mainAttribute;
        int          mainGain;
        int          offAttribute;
        int          offGain;
    };

    // Distinct stats: STR 100, VIT 200, DEX 300, INT 400, MND 500, PIE 600.
    // A Standard success at control 6000 gains floor(108 * (1 + attribute / 1000)).
    // Weaver (34) uses DEX/MND; the other seven rows are unchanged controls.
    constexpr std::array<Expected, 8> kExpected = { { { 29, 200, 129, 300, 140 },
                                                      { 30, 100, 118, 500, 162 },
                                                      { 31, 200, 129, 100, 118 },
                                                      { 32, 300, 140, 400, 151 },
                                                      { 33, 200, 129, 400, 151 },
                                                      { 34, 300, 140, 500, 162 },
                                                      { 35, 400, 151, 600, 172 },
                                                      { 36, 500, 162, 600, 172 } } };

    auto session                               = luaFixtures::MakeSession();
    session.character->parameters.strength     = 100;
    session.character->parameters.vitality     = 200;
    session.character->parameters.dexterity    = 300;
    session.character->parameters.intelligence = 400;
    session.character->parameters.mind         = 500;
    session.character->parameters.piety        = 600;
    session.character->parameters.control      = 6000;
    bahamut::lua::LuaHost host(std::filesystem::current_path() / "src/test/tests/fixtures/lua/typed_actions");
    REQUIRE(host.LoadScriptCached("synthesis").Succeeded());
    const auto function = host.ResolveFunctionFromScriptCache("synthesis", "quality");
    REQUIRE(function.valid());
    const std::string synthesisPath = (luaFixtures::ProjectScriptsRoot() / "globals/crafting/synthesis.lua").generic_string();
    for (const Expected& row : kExpected)
    {
        session.character->parameters.mainSkill = bahamut::ClassIdFromValue(row.classId);
        MapLuaDispatchContext context{ session, session.zoneId, 1 };
        host.SetHandleResolver(std::make_shared<MapLuaHandleResolver>(context));
        for (const int hand : { 1, 2 })
        {
            const int                                              expectedAttribute = hand == 1 ? row.mainAttribute : row.offAttribute;
            const int                                              expectedGain      = hand == 1 ? row.mainGain : row.offGain;
            const std::array<bahamut::lua::LuaCallbackArgument, 3> arguments{
                bahamut::lua::LuaCallbackArgument::Handle(bahamut::lua::LuaHandleKey::Entity({ session.ActorId() })),
                bahamut::lua::LuaCallbackArgument::Number(hand),
                bahamut::lua::LuaCallbackArgument::String(synthesisPath)
            };
            const auto result = host.CallFunctionWithResult(function, arguments);
            INFO("class " << static_cast<int>(row.classId) << " hand " << hand << ": " << result.message);
            REQUIRE(result.Succeeded());
            REQUIRE(result.returnValues.size() == 2);
            REQUIRE(result.returnValues[0].numberValue == expectedAttribute);
            REQUIRE(result.returnValues[1].numberValue == expectedGain);
        }
    }
}

TEST_CASE("shared spell callbacks require a supported actor context", "[map][lua][commands][action-runtime]")
{
    using namespace bahamut::map;
    bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime     lua(host, std::vector<MapLuaStaticActorEntry>{}, std::vector<MapLuaStaticActorEntry>{});
    MobState              caster;
    caster.actorId = 0x40001001U;
    caster.hp = caster.hpMax = 100;
    caster.isHostile         = false;
    BattleCommandRequest request;
    request.sourceActorId = caster.actorId;
    request.targetActorId = 0x40001002U;
    request.commandType   = BattleCommandType::Magic;
    request.commandId     = 27313;
    request.scriptName    = FindSpell(request.commandId)->battle.scriptName;
    BattleCommandDispatchStats stats;
    stats.sourceMagicAccuracy      = 1000;
    stats.sourceAttackMagicPotency = 100;
    stats.sourceLevel = stats.targetLevel = 20;
    stats.skillBasePotency                = 100;
    const auto allied                     = lua.FireMobBattleCommand(caster, 23001, "sea0Field01", request, stats);
    INFO(allied.message);
    REQUIRE(allied.Succeeded());
    CHECK(allied.executed);
    CHECK(allied.functionName == "onBattleCommand");
    CHECK_FALSE(allied.runtimeActions.empty());
    caster.isHostile   = true;
    const auto hostile = lua.FireMobBattleCommand(caster, 23001, "sea0Field01", request, stats);
    CHECK(hostile.executed);
    CHECK_FALSE(hostile.runtimeActions.empty());
    caster.isHostile        = false;
    caster.allegiance       = kEnemyTargetingAllegiance;
    const auto passiveEnemy = lua.FireMobBattleCommand(caster, 23001, "sea0Field01", request, stats);
    CHECK(passiveEnemy.executed);
    CHECK_FALSE(passiveEnemy.runtimeActions.empty());
    caster.allegiance       = kPlayerTargetingAllegiance;
    const auto explicitAlly = lua.FireMobBattleCommand(caster, 23001, "sea0Field01", request, stats);
    CHECK(explicitAlly.executed);
    request.commandId     = 27150;
    request.commandType   = BattleCommandType::WeaponSkill;
    request.scriptName    = FindWeaponSkill(request.commandId)->battle.scriptName;
    const auto playerOnly = lua.FireMobBattleCommand(caster, 23001, "sea0Field01", request, stats);
    CHECK_FALSE(playerOnly.executed);
    CHECK(playerOnly.runtimeActions.empty());
}

TEST_CASE("mob spell lists preserve command identity and reject invalid keys", "[map][spells][action-runtime]")
{
    using namespace bahamut::map;
    using bahamut::db::testing::Row;
    SECTION("typed production query deduplicates membership without changing command family")
    {
        bahamut::db::testing::ScopedFakeDatabase fake;
        fake.db.enqueueSelect({ "spell_list_id", "spell_id" }, { Row{ std::int64_t{ 3 }, std::int64_t{ 27355 } }, Row{ std::int64_t{ 3 }, std::int64_t{ 27356 } }, Row{ std::int64_t{ 3 }, std::int64_t{ 27356 } }, Row{ std::int64_t{ 6001 }, std::int64_t{ 23511 } } });
        const auto result = QueryMobSpellLists{}.GetMobSpellLists();
        REQUIRE(result.Succeeded());
        REQUIRE(result.catalog.Find(3) != nullptr);
        CHECK(*result.catalog.Find(3) == std::vector<std::uint32_t>{ 27355, 27356 });
        CHECK(result.catalog.Find(9999) == nullptr);
        REQUIRE(result.catalog.Find(6001) != nullptr);
        CHECK(result.catalog.Find(6001)->front() == 23511U);
        CHECK(FindActionOwner(23511U) == ActionOwner::MobSkill);
    }
    for (const std::int64_t invalid : { 0LL, -1LL, 4294967296LL })
    {
        bahamut::db::testing::ScopedFakeDatabase fake;
        fake.db.enqueueSelect({ "spell_list_id", "spell_id" }, { Row{ invalid, std::int64_t{ 27355 } } });
        CHECK(QueryMobSpellLists{}.GetMobSpellLists().error == MobSpellListsError::InvalidRow);
    }
}

namespace
{

void PrepareSpellCaster(bahamut::map::MapRuntime& runtime, bahamut::map::MapSession& session)
{
    using namespace bahamut::map;
    auto& character         = *session.character;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.parameters.mp = character.parameters.mpMax = 1000U;
    character.parameters.mainSkill                       = bahamut::ClassId::Cnj;
    character.parameters.mainSkillLevel                  = 50U;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Cnj, 50U));
    character.currentJob       = bahamut::ClassId::Whm;
    character.actorState       = bahamut::protocol::map::kSetActorStateActive;
    character.position         = {};
    character.acquiredCommands = { 27350U, 27355U, 27358U };
    character.hotbar.classId   = bahamut::ClassId::Cnj;
    character.hotbar.entries   = { { 0U, 27350U, 0U }, { 1U, 27355U, 0U }, { 2U, 27358U, 0U } };
    for (const auto& spell : LoadSpellList())
    {
        REQUIRE(runtime.BattleCommands().Register(spell.id, spell.battle));
    }
}

bahamut::map::MapBattleCommandTickResult CompletePlayerSpell(
    bahamut::map::MapRuntime& runtime, bahamut::map::MapSession& session, std::uint16_t commandId, std::uint32_t targetId, std::uint64_t now)
{
    session.activeBattleCommand.Cancel(now);
    session.battleCommandReadyAt.erase(commandId);
    const auto started = runtime.ProcessCommandRequest(session.sessionId, commandId, targetId, now);
    INFO(bahamut::map::ToString(started.error));
    REQUIRE(started.Succeeded());
    const auto spec = runtime.BattleCommands().Lookup(commandId);
    REQUIRE(spec.has_value());
    return runtime.TickBattleCommandsAt(session.sessionId, now + spec->castTimeMs + 1000U);
}

struct ObservedCommandRow
{
    std::uint32_t sourceActorId;
    std::uint16_t commandId;
    std::uint32_t targetActorId;
    std::uint16_t amount;
    std::uint16_t textId;
    std::uint32_t effectId;
    std::uint8_t  param  = 0;
    std::uint8_t  hitNum = 0;
};

std::vector<ObservedCommandRow> ReadCommandResultRows(const std::vector<bahamut::protocol::SubPacket>& packets)
{
    using namespace bahamut::protocol::map;
    std::vector<ObservedCommandRow> rows;
    for (const auto& packet : packets)
    {
        const bool x01 = HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01);
        const bool x10 = HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX10);
        const bool x18 = HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX18);
        if (!x01 && !x10 && !x18)
        {
            continue;
        }
        REQUIRE(packet.payload.size() >= (x01 ? kCommandResultX01PayloadSize : x10 ? kCommandResultX10PayloadSize
                                                                                   : kCommandResultX18PayloadSize));
        const auto count = ReadUInt32At(packet.payload, kCommandResultCountOffset);
        REQUIRE(count <= (x01 ? 1U : x10 ? kCommandResultX10Capacity
                                         : kCommandResultX18Capacity));
        for (std::uint32_t i = 0U; i < count; ++i)
        {
            const auto targetOffset = x01 ? kCommandResultX01TargetIdOffset : (x10 ? kCommandResultX10TargetIdsOffset : kCommandResultX18TargetIdsOffset) + i * 4U;
            const auto amountOffset = x01 ? kCommandResultX01AmountOffset : (x10 ? kCommandResultX10AmountsOffset : kCommandResultX18AmountsOffset) + i * 2U;
            const auto textOffset   = x01 ? kCommandResultX01TextIdOffset : (x10 ? kCommandResultX10TextIdsOffset : kCommandResultX18TextIdsOffset) + i * 2U;
            const auto paramOffset  = x01 ? kCommandResultX01ParamOffset : (x10 ? kCommandResultX10ParamsOffset : kCommandResultX18ParamsOffset) + i;
            const auto hitNumOffset = x01 ? kCommandResultX01HitNumOffset : (x10 ? kCommandResultX10HitNumsOffset : kCommandResultX18HitNumsOffset) + i;
            const auto effectOffset = x01 ? kCommandResultX01EffectIdOffset : (x10 ? kCommandResultX10EffectIdsOffset : kCommandResultX18EffectIdsOffset) + i * 4U;
            rows.push_back({ ReadUInt32At(packet.payload, kCommandResultSourceActorOffset),
                             ReadUInt16At(packet.payload, kCommandResultCommandIdOffset),
                             ReadUInt32At(packet.payload, targetOffset),
                             ReadUInt16At(packet.payload, amountOffset),
                             ReadUInt16At(packet.payload, textOffset),
                             ReadUInt32At(packet.payload, effectOffset),
                             packet.payload[paramOffset],
                             packet.payload[hitNumOffset] });
        }
    }
    return rows;
}

} // namespace

TEST_CASE("real Cure restores HP and sends recovery rows", "[map][lua][spells][heal][action-runtime]")
{
    using namespace bahamut::map;
    enum class Recipient
    {
        Self,
        Player,
        Mob,
    };
    const auto recipient = GENERATE(Recipient::Self, Recipient::Player, Recipient::Mob);
    CAPTURE(static_cast<int>(recipient));
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    auto peerCharacter = *seed.character;
    peerCharacter.id   = 0x200U;
    peerCharacter.name = "Cure Peer";
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    dbInterface.db.AddCharacter(peerCharacter);
    auto                  zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime     lua(host);
    SeededMapRuntime      runtime(zones, lua);
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    REQUIRE(runtime.ProcessSessionBegin({ peerCharacter.id, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    auto* peer   = runtime.Sessions().GetSession(peerCharacter.id);
    REQUIRE(player != nullptr);
    REQUIRE(peer != nullptr);
    PrepareSpellCaster(runtime, *player);
    auto& character                          = *player->character;
    character.currentJob                     = bahamut::kNoClassId;
    character.parameters.healingMagicPotency = 484U;
    character.parameters.mind                = 303U;
    character.parameters.vitality            = 20U;
    character.acquiredCommands               = { 27346U };
    character.hotbar.entries                 = { { 0U, 27346U, 0U } };
    peer->character->position                = character.position;
    peer->character->actorState              = bahamut::protocol::map::kSetActorStateActive;
    for (auto* session : { player, peer })
    {
        const auto plan = PlanLoginZoneIn(*session, zones);
        REQUIRE(plan.Succeeded());
        REQUIRE(runtime.Players().AddOrMovePlayer(*session, plan).Succeeded());
    }
    constexpr std::uint32_t kMobId   = 0x40001001U;
    auto&                   mob      = runtime.Mobs().GetOrCreate(kMobId);
    mob.zoneId                       = player->zoneId;
    mob.position                     = character.position;
    mob.homePosition                 = mob.position;
    mob.isHostile                    = false;
    mob.allegiance                   = kPlayerTargetingAllegiance;
    mob.level                        = 50U;
    const auto              targetId = recipient == Recipient::Self     ? player->ActorId()
                                       : recipient == Recipient::Player ? peer->ActorId()
                                                                        : kMobId;
    constexpr std::uint32_t kEnemyId = 0x40001002U;
    auto&                   enemy    = runtime.Mobs().GetOrCreate(kEnemyId);
    enemy.zoneId                     = player->zoneId;
    enemy.position                   = character.position;
    enemy.isHostile                  = true;
    enemy.hp = enemy.hpMax = 2000U;
    enemy.enmity.AddEnmity(targetId, 1.0);
    sol::state_view state(host.RawState());
    state.script("math.random = function() return 0.5 end");
    // Normal, overheal and critical casts retain literal HP and wire expectations.
    constexpr std::array<std::uint16_t, 3> initialHp{ 100U, 1900U, 100U };
    constexpr std::array<std::uint32_t, 3> expectedHp{ 734U, 2000U, 867U };
    constexpr std::array<std::uint16_t, 3> expectedAmount{ 634U, 634U, 767U };
    constexpr std::array<double, 3>        expectedHealEnmity{ 380.4, 60.0, 460.2 };
    for (std::size_t index = 0U; index < initialHp.size(); ++index)
    {
        CAPTURE(index);
        character.parameters.hp    = 100U;
        character.parameters.hpMax = 2000U;
        character.parameters.mp = character.parameters.mpMax = 1000U;
        peer->character->parameters.hpMax                    = 2000U;
        mob.hpMax                                            = 2000U;
        if (recipient == Recipient::Self)
        {
            character.parameters.hp = initialHp[index];
        }
        else if (recipient == Recipient::Player)
        {
            peer->character->parameters.hp = initialHp[index];
        }
        else
        {
            mob.hp = initialHp[index];
        }
        if (index == 2U)
        {
            // Other-target variance is neutral. The following draw forces the critical.
            state.script(recipient == Recipient::Self
                             ? "math.random = function() return 0 end"
                             : "local n = 0; math.random = function() n = n + 1; return n == 1 and 0.5 or 0 end");
        }
        const double enmityBefore = enemy.enmity.EnmityForEntity(player->ActorId()).value_or(0.0);
        const auto   done         = CompletePlayerSpell(runtime, *player, 27346U, targetId, 1000U + index * 20000U);
        INFO(ToString(done.error));
        REQUIRE(done.Succeeded());
        REQUIRE(done.finalized);
        const auto rows = ReadCommandResultRows(done.clientSends);
        const auto row  = std::find_if(rows.begin(), rows.end(), [&](const auto& value)
                                       {
                                          return value.commandId == 27346U && value.targetActorId == targetId;
                                       });
        REQUIRE(row != rows.end());
        CHECK(row->sourceActorId == player->ActorId());
        CHECK(row->amount == expectedAmount[index]);
        CHECK(row->textId == 30320U);
        CHECK(row->effectId == (recipient == Recipient::Self ? 0x30000102U : 0x30000103U));
        CHECK(row->hitNum == 1U);
        CHECK(row->param == 0U);
        CHECK((recipient == Recipient::Self     ? player->Hp()
               : recipient == Recipient::Player ? peer->Hp()
                                                : mob.Hp()) == expectedHp[index]);
        if (recipient != Recipient::Self)
        {
            CHECK(player->Hp() == 100U);
        }
        CHECK(mob.enmity.Size() == 0U);
        REQUIRE(enemy.enmity.EnmityForEntity(player->ActorId()).has_value());
        CHECK(std::abs(enemy.enmity.EnmityForEntity(player->ActorId()).value() - enmityBefore - expectedHealEnmity[index]) < 0.000001);
        const auto repeat = runtime.TickBattleCommandsAt(player->sessionId, 5000U + index * 20000U);
        CHECK_FALSE(repeat.finalized);
    }
}

TEST_CASE("real Holy Succor recovers both the recipient and the injured caster", "[map][lua][spells][heal][action-runtime]")
{
    using namespace bahamut::map;
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    auto peerCharacter = *seed.character;
    peerCharacter.id   = 0x200U;
    peerCharacter.name = "Succor Peer";
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    dbInterface.db.AddCharacter(peerCharacter);
    auto                  zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime     lua(host);
    SeededMapRuntime      runtime(zones, lua);
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    REQUIRE(runtime.ProcessSessionBegin({ peerCharacter.id, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    auto* peer   = runtime.Sessions().GetSession(peerCharacter.id);
    REQUIRE(player != nullptr);
    REQUIRE(peer != nullptr);
    PrepareSpellCaster(runtime, *player);
    runtime.Commands()                  = LoadCommandAcquisition();
    constexpr std::uint16_t kHolySuccor = 27149U;
    auto&                   character   = *player->character;
    character.parameters.mainSkill      = bahamut::ClassId::Gla;
    character.parameters.mainSkillLevel = 50U;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Gla, 50U));
    character.currentJob                     = bahamut::ClassId::Pld;
    character.parameters.healingMagicPotency = 484U;
    character.parameters.mind                = 303U;
    character.parameters.vitality            = 20U;
    character.acquiredCommands               = { kHolySuccor };
    character.hotbar.classId                 = bahamut::ClassId::Gla;
    character.hotbar.entries                 = { { 0U, kHolySuccor, 0U } };
    peer->character->position                = character.position;
    peer->character->actorState              = bahamut::protocol::map::kSetActorStateActive;
    for (auto* session : { player, peer })
    {
        const auto plan = PlanLoginZoneIn(*session, zones);
        REQUIRE(plan.Succeeded());
        REQUIRE(runtime.Players().AddOrMovePlayer(*session, plan).Succeeded());
    }
    sol::state_view state(host.RawState());
    state.script("math.random = function() return 0.5 end");
    character.parameters.hp    = 100U;
    character.parameters.hpMax = 2000U;
    character.parameters.mp = character.parameters.mpMax = 1000U;
    peer->character->parameters.hp                       = 100U;
    peer->character->parameters.hpMax                    = 2000U;

    const auto done = CompletePlayerSpell(runtime, *player, kHolySuccor, peer->ActorId(), 1000U);
    INFO(ToString(done.error));
    REQUIRE(done.Succeeded());
    REQUIRE(done.finalized);
    const auto rows = ReadCommandResultRows(done.clientSends);
    const auto find = [&](std::uint32_t actorId)
    {
        return std::find_if(rows.begin(), rows.end(), [&](const auto& value)
                            {
                                return value.commandId == kHolySuccor && value.targetActorId == actorId;
                            });
    };
    const auto recipientRow = find(peer->ActorId());
    const auto casterRow    = find(player->ActorId());
    REQUIRE(recipientRow != rows.end());
    REQUIRE(casterRow != rows.end());
    CHECK(recipientRow->amount > 0U);
    CHECK(peer->Hp() == 100U + recipientRow->amount);
    // The caster recovers half the recipient heal, published and applied alike.
    CHECK(casterRow->amount > 0U);
    CHECK(casterRow->amount * 2U >= recipientRow->amount);
    CHECK(casterRow->amount * 2U <= recipientRow->amount + 1U);
    CHECK(player->Hp() == 100U + casterRow->amount);
}

TEST_CASE("enmity medicine scales real Cure enmity", "[map][lua][medicine][enmity][action-runtime]")
{
    using namespace bahamut::map;
    const auto statusId = GENERATE(0U, 223087U, 223192U);
    CAPTURE(statusId);
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    PrepareSpellCaster(runtime, *player);
    auto& character                          = *player->character;
    character.currentJob                     = bahamut::kNoClassId;
    constexpr std::uint32_t commandId        = 27346U;
    character.acquiredCommands               = { commandId };
    character.hotbar.entries                 = { { 0U, commandId, 0U } };
    character.parameters.healingMagicPotency = 484U;
    character.parameters.mind                = 303U;
    character.parameters.vitality            = 20U;
    const auto login                         = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
    const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                    std::chrono::system_clock::now().time_since_epoch())
                                                    .count());
    if (statusId != 0U)
    {
        player->statusEffects.Add(StatusEffect::FromCharacterRow(
            { statusId, 60U, statusId == 223087U ? 100U : 80U, 0U, 1U, 0U }, now));
    }
    constexpr std::uint32_t allyId = 0x40001001U;
    auto&                   ally   = runtime.Mobs().GetOrCreate(allyId);
    ally.zoneId                    = player->zoneId;
    ally.position = ally.homePosition = character.position;
    ally.allegiance                   = kPlayerTargetingAllegiance;
    ally.hp                           = 100U;
    ally.hpMax                        = 2000U;
    ally.level                        = 50U;
    // A recipient's medicine must not scale the caster's generated enmity.
    ally.statusEffects.Add(StatusEffect::FromCharacterRow({ 223087U, 60U, 100U, 0U, 1U, 0U }, now));
    constexpr std::uint32_t enemyId = 0x40001002U;
    auto&                   enemy   = runtime.Mobs().GetOrCreate(enemyId);
    enemy.zoneId                    = player->zoneId;
    enemy.position = enemy.homePosition = character.position;
    enemy.isHostile                     = true;
    enemy.hp = enemy.hpMax = 2000U;
    enemy.currentAIState   = MobAIState::Engaged;
    enemy.enmity.AddEnmity(player->ActorId(), 1.0);
    enemy.statusEffects.Add(StatusEffect::FromCharacterRow({ 223087U, 60U, 100U, 0U, 1U, 0U }, now));
    sol::state_view state(host.RawState());
    state.script("math.random = function() return 0.5 end");
    const auto completed = CompletePlayerSpell(runtime, *player, static_cast<std::uint16_t>(commandId), allyId, 20000U);
    INFO(ToString(completed.error));
    REQUIRE(completed.Succeeded());
    REQUIRE(completed.finalized);
    const double     scale    = statusId == 223087U ? 2.0 : statusId == 223192U ? 0.2
                                                                                : 1.0;
    constexpr double expected = 380.4;
    REQUIRE(enemy.enmity.EnmityForEntity(player->ActorId()).has_value());
    CHECK(std::abs(*enemy.enmity.EnmityForEntity(player->ActorId()) - 1.0 - expected * scale) < 0.000001);
    CHECK(ally.Hp() == 734U);
}

TEST_CASE("self-centred hostile areas Blizzara, Holy and Flare hit enemies around the caster and never the caster", "[map][lua][spells][aoe][action-runtime]")
{
    using namespace bahamut::map;

    struct AreaCase
    {
        std::uint16_t commandId;
        std::uint8_t  classId;
        std::uint8_t  job;
        std::uint32_t effectId;
    };

    for (const AreaCase& area : { AreaCase{ 27309U, std::uint8_t{ 22U }, std::uint8_t{ 26U }, 28011U }, AreaCase{ 27359U, std::uint8_t{ 23U }, std::uint8_t{ 27U }, 28011U }, AreaCase{ 27318U, std::uint8_t{ 22U }, std::uint8_t{ 26U }, 23262U } })
    {
        CAPTURE(area.commandId);
        RealLuaActionRuntime application;
        auto& [seed, dbInterface, zones, host, lua, runtime] = application;
        REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
        auto* player = runtime.Sessions().GetSession(seed.sessionId);
        REQUIRE(player != nullptr);
        PrepareSpellCaster(runtime, *player);
        auto& character                     = *player->character;
        character.parameters.mainSkill      = bahamut::ClassIdFromValue(area.classId);
        character.parameters.mainSkillLevel = 50U;
        REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassIdFromValue(area.classId), 50U));
        character.currentJob            = bahamut::ClassIdFromValue(area.job);
        character.acquiredCommands      = { area.commandId };
        character.hotbar.classId        = bahamut::ClassIdFromValue(area.classId);
        character.hotbar.entries        = { { 0U, area.commandId, 0U } };
        player->attackMagicPotencyBonus = 0U;
        player->magicAccuracy           = 1000U;
        player->magicEvasion            = 0U;
        player->actorModifiers.clear();
        const auto plan = PlanLoginZoneIn(*player, zones);
        REQUIRE(plan.Succeeded());
        REQUIRE(runtime.Players().AddOrMovePlayer(*player, plan).Succeeded());

        constexpr std::uint32_t mobId = 0x40001001U;
        auto&                   mob   = runtime.Mobs().GetOrCreate(mobId);
        mob.zoneId                    = player->zoneId;
        mob.hp = mob.hpMax = 50000U;
        mob.level          = 50U;
        mob.magicEvasion   = 0U;
        mob.position       = { 4.0, 0.0, 0.0, 0.0 };
        mob.homePosition   = mob.position;
        mob.isHostile      = true;
        mob.currentAIState = MobAIState::Engaged;
        sol::state_view state(host.RawState());
        state.script("math.random = function() return 0.5 end");

        const auto casterHp = character.parameters.hp;
        const auto mobHp    = mob.hp;
        // Holy is instant and resolves on the request; Flare completes on the tick.
        const auto started = runtime.ProcessCommandRequest(player->sessionId, area.commandId, mobId, 1000U);
        INFO(ToString(started.error));
        REQUIRE(started.Succeeded());
        const auto done = runtime.TickBattleCommandsAt(player->sessionId, 20000U);
        REQUIRE(done.Succeeded());
        std::vector<bahamut::protocol::SubPacket> sends = started.clientSends;
        sends.insert(sends.end(), done.clientSends.begin(), done.clientSends.end());
        CHECK(mob.hp < mobHp);
        CHECK(mob.statusEffects.Get(ToEffectId(area.effectId)) != nullptr);
        CHECK(character.parameters.hp == casterHp);
        CHECK(player->statusEffects.Get(ToEffectId(area.effectId)) == nullptr);
        const auto rows = ReadCommandResultRows(sends);
        // The cast-begin row (text 30128) names the caster; no damage row may.
        constexpr std::uint16_t kDamageTextId = 30301U;
        CHECK(std::count_if(rows.begin(), rows.end(), [&](const ObservedCommandRow& row)
                            {
                                return row.commandId == area.commandId && row.textId == kDamageTextId && row.targetActorId == mobId && row.amount > 0U;
                            }) == 1);
        CHECK(std::none_of(rows.begin(), rows.end(), [&](const ObservedCommandRow& row)
                           {
                               return row.commandId == area.commandId && row.textId == kDamageTextId && row.targetActorId == player->ActorId();
                           }));
    }
}

TEST_CASE("real Aerora and Stonera hit a circle around the target and only the target on a combo", "[map][lua][spells][aoe][action-runtime]")
{
    using namespace bahamut::map;

    struct AreaCase
    {
        std::uint16_t commandId;
        std::uint16_t openerId;
    };

    const AreaCase area  = GENERATE(AreaCase{ 27354U, 27353U }, AreaCase{ 27356U, 27355U });
    const bool     combo = GENERATE(false, true);
    CAPTURE(area.commandId, combo);
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    PrepareSpellCaster(runtime, *player);
    for (const auto& spell : LoadSpellList())
    {
        auto spec = spell.battle;
        LoadBattleCommandAoeOverride(host, spec);
        REQUIRE(runtime.BattleCommands().Register(spell.id, std::move(spec)));
    }
    runtime.Commands()              = LoadCommandAcquisition();
    auto& character                 = *player->character;
    character.currentJob            = bahamut::kNoClassId;
    character.acquiredCommands      = { area.openerId, area.commandId };
    character.hotbar.entries        = { { 0U, area.openerId, 0U }, { 1U, area.commandId, 0U } };
    player->attackMagicPotencyBonus = 0U;
    player->magicAccuracy           = 1000U;
    player->magicEvasion            = 0U;
    player->actorModifiers.clear();
    const auto plan = PlanLoginZoneIn(*player, zones);
    REQUIRE(plan.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, plan).Succeeded());

    constexpr std::uint32_t primaryId = 0x40001001U;
    constexpr std::uint32_t nearId    = 0x40001002U;
    constexpr std::uint32_t farId     = 0x40001003U;
    // Radius 8 around the primary: the near mob is inside, the far mob outside.
    const std::array placements{ std::pair{ primaryId, CharacterPosition{ 4.0, 0.0, 0.0, 0.0 } },
                                 std::pair{ nearId, CharacterPosition{ 4.0, 0.0, 6.0, 0.0 } },
                                 std::pair{ farId, CharacterPosition{ 4.0, 0.0, 20.0, 0.0 } } };
    for (const auto& [mobId, position] : placements)
    {
        auto& mob  = runtime.Mobs().GetOrCreate(mobId);
        mob.zoneId = player->zoneId;
        mob.hp = mob.hpMax = 50000U;
        mob.level          = 50U;
        mob.magicEvasion   = 0U;
        mob.position       = position;
        mob.homePosition   = position;
        mob.isHostile      = true;
        mob.currentAIState = MobAIState::Engaged;
    }
    sol::state_view state(host.RawState());
    state.script("math.random = function() return 0.5 end");
    if (combo)
    {
        constexpr auto kCombo = static_cast<std::uint32_t>(bahamut::StatusEffect::Combo);
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kCombo, 1U, 0U, 12U, 0U).Succeeded());
        player->lastBattleCommandId   = area.openerId;
        player->lastBattleCommandAtMs = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    }
    const auto hpBefore = std::array{ runtime.Mobs().Get(primaryId)->hp, runtime.Mobs().Get(nearId)->hp, runtime.Mobs().Get(farId)->hp };
    const auto started  = runtime.ProcessCommandRequest(player->sessionId, area.commandId, primaryId, 1000U);
    INFO(ToString(started.error));
    REQUIRE(started.Succeeded());
    CHECK(player->activeBattleCommand.CurrentRequest().isCombo == combo);
    const auto done = runtime.TickBattleCommandsAt(player->sessionId, 20000U);
    REQUIRE(done.Succeeded());
    CHECK(runtime.Mobs().Get(primaryId)->hp < hpBefore[0]);
    CHECK((runtime.Mobs().Get(nearId)->hp < hpBefore[1]) == !combo);
    CHECK(runtime.Mobs().Get(farId)->hp == hpBefore[2]);
}

TEST_CASE("real player Freeze cuts signed enmity without adding damage enmity", "[map][lua][spells][enmity][action-runtime]")
{
    using namespace bahamut::map;
    using namespace bahamut::protocol::map;
    const std::uint32_t initialEnmity = GENERATE(900U, 100U, 0U);
    CAPTURE(initialEnmity);
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    PrepareSpellCaster(runtime, *player);
    auto& character                     = *player->character;
    character.parameters.mainSkill      = bahamut::ClassId::Thm;
    character.parameters.mainSkillLevel = 50U;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Thm, 50U));
    character.currentJob              = bahamut::ClassId::Blm;
    character.acquiredCommands        = { 27319U };
    character.hotbar.classId          = bahamut::ClassId::Thm;
    character.hotbar.entries          = { { 0U, 27319U, 0U } };
    character.parameters.intelligence = 0U;
    player->intelligence              = 0U;
    player->attackMagicPotencyBonus   = 0U;
    player->magicAccuracy             = 1000U;
    player->magicEvasion              = 0U;
    player->actorModifiers.clear();
    const auto login = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());

    constexpr std::uint32_t mobId        = 0x40001001U;
    constexpr std::uint32_t otherActorId = 0x40001002U;
    auto&                   mob          = runtime.Mobs().GetOrCreate(mobId);
    mob.zoneId                           = player->zoneId;
    mob.hp = mob.hpMax = 50000U;
    mob.level          = 50U;
    mob.magicEvasion   = 0U;
    mob.position       = { 15.0, 0.0, 0.0, 0.0 };
    mob.homePosition   = mob.position;
    mob.isHostile      = true;
    mob.currentAIState = MobAIState::Engaged;
    if (initialEnmity != 0U)
    {
        mob.enmity.AddEnmity(player->ActorId(), static_cast<double>(initialEnmity));
    }
    mob.enmity.AddEnmity(otherActorId, 300.0);
    const auto initialSize         = mob.enmity.Size();
    const auto initialCasterEnmity = mob.enmity.EnmityForEntity(player->ActorId());
    const auto initialHp           = mob.hp;
    const auto initialMp           = character.parameters.mp;
    const auto freeze              = runtime.BattleCommands().Lookup(27319U);
    REQUIRE(freeze.has_value());
    REQUIRE(freeze->scriptName == "actions/spells/freeze");
    REQUIRE(freeze->commandType == BattleCommandType::Magic);
    CHECK(freeze->castTimeMs == 5000U);
    CHECK(freeze->recastSeconds == 120U);
    CHECK(freeze->mpCost == 120U);
    CHECK(freeze->aoeType == 0U);
    REQUIRE(freeze->basePotency > 0U);
    const auto* frozenDefinition = FindSpell(27319U);
    REQUIRE(frozenDefinition != nullptr);
    CHECK(frozenDefinition->classId == 26U);
    CHECK(frozenDefinition->level == 35U);
    sol::state_view state(host.RawState());
    state.script("math.random = function() return 0.5 end");
    const auto isCommand = [](const auto& packet, const std::uint16_t commandId)
    {
        return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
               ReadUInt16At(packet.payload, kCommandResultCommandIdOffset) == commandId;
    };
    constexpr std::uint64_t startAt = 1000U;
    const auto              started = runtime.ProcessCommandRequest(player->sessionId, 27319U, mobId, startAt);
    INFO(ToString(started.error));
    REQUIRE(started.Succeeded());
    CHECK(character.parameters.mp == initialMp);
    CHECK(mob.hp == initialHp);
    CHECK(mob.enmity.EnmityForEntity(player->ActorId()) == initialCasterEnmity);
    CHECK_FALSE(player->battleCommandReadyAt.contains(27319U));
    const auto casting = runtime.TickBattleCommandsAt(player->sessionId, startAt + freeze->castTimeMs - 1U);
    REQUIRE(casting.Succeeded());
    CHECK_FALSE(casting.finalized);
    CHECK(character.parameters.mp == initialMp);
    CHECK(mob.hp == initialHp);
    CHECK(mob.enmity.EnmityForEntity(player->ActorId()) == initialCasterEnmity);
    const auto utcMillis = []()
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::system_clock::now().time_since_epoch())
                                              .count());
    };
    const auto beforeCompletion = utcMillis();
    const auto completed        = runtime.TickBattleCommandsAt(player->sessionId, startAt + freeze->castTimeMs + 1000U);
    const auto afterCompletion  = utcMillis();
    REQUIRE(completed.Succeeded());
    REQUIRE(completed.finalized);
    REQUIRE(std::count_if(completed.clientSends.begin(), completed.clientSends.end(), [&](const auto& packet)
                          {
                              return isCommand(packet, 27319U);
                          }) == 1);
    const auto result = std::find_if(completed.clientSends.begin(), completed.clientSends.end(), [&](const auto& packet)
                                     {
                                         return isCommand(packet, 27319U);
                                     });
    REQUIRE(result != completed.clientSends.end());
    const auto amount = ReadUInt16At(result->payload, kCommandResultX01AmountOffset);
    REQUIRE(amount > 0U);
    CHECK(ReadUInt32At(result->payload, kCommandResultSourceActorOffset) == player->ActorId());
    CHECK(ReadUInt32At(result->payload, kCommandResultX01TargetIdOffset) == mobId);
    CHECK(ReadUInt16At(result->payload, kCommandResultX01TextIdOffset) == 30301U);
    CHECK(mob.hp == initialHp - amount);
    CHECK(character.parameters.mp == initialMp - CalculateSpellCost(50U, 120U));
    REQUIRE(player->battleCommandReadyAt.contains(27319U));
    const auto readyAt = player->battleCommandReadyAt.at(27319U);
    CHECK(readyAt >= beforeCompletion + 120000U);
    CHECK(readyAt <= afterCompletion + 120000U);
    CHECK(mob.enmity.Size() == initialSize);
    CHECK(mob.enmity.EnmityForEntity(otherActorId).value() == 300.0);
    CHECK(mob.enmity.TopTarget().value() == otherActorId);
    if (initialEnmity == 0U)
    {
        CHECK_FALSE(mob.enmity.EnmityForEntity(player->ActorId()).has_value());
    }
    else
    {
        REQUIRE(mob.enmity.EnmityForEntity(player->ActorId()).has_value());
        CHECK(mob.enmity.EnmityForEntity(player->ActorId()).value() ==
              static_cast<double>(initialEnmity > 720U ? initialEnmity - 720U : 0U));
    }
    const auto finalizedHp     = mob.hp;
    const auto finalizedMp     = character.parameters.mp;
    const auto finalizedEnmity = mob.enmity.EnmityForEntity(player->ActorId());
    const auto repeat          = runtime.TickBattleCommandsAt(player->sessionId, startAt + freeze->castTimeMs + 2000U);
    CHECK_FALSE(repeat.finalized);
    CHECK(std::none_of(repeat.clientSends.begin(), repeat.clientSends.end(), [&](const auto& packet)
                       {
                           return isCommand(packet, 27319U);
                       }));
    CHECK(mob.hp == finalizedHp);
    CHECK(character.parameters.mp == finalizedMp);
    CHECK(mob.enmity.EnmityForEntity(player->ActorId()) == finalizedEnmity);
    CHECK(player->battleCommandReadyAt.at(27319U) == readyAt);

    // Own-class Stone keeps its existing generated damage enmity and cost codec.
    character.parameters.mainSkill = bahamut::ClassId::Cnj;
    character.currentJob           = bahamut::ClassId::Whm;
    character.acquiredCommands     = { 27355U };
    character.hotbar.classId       = bahamut::ClassId::Cnj;
    character.hotbar.entries       = { { 0U, 27355U, 0U } };
    const auto stone               = runtime.BattleCommands().Lookup(27355U);
    REQUIRE(stone.has_value());
    REQUIRE(stone->scriptName == "actions/spells/stone");
    CHECK(stone->mpCost == 75U);
    const auto stoneHp      = mob.hp;
    const auto stoneMp      = character.parameters.mp;
    const auto stoneEnmity  = mob.enmity.EnmityForEntity(player->ActorId()).value_or(0.0);
    const auto stoneStarted = runtime.ProcessCommandRequest(player->sessionId, 27355U, mobId, 10000U);
    INFO(ToString(stoneStarted.error));
    REQUIRE(stoneStarted.Succeeded());
    const auto stoneCompleted = runtime.TickBattleCommandsAt(player->sessionId, 10000U + stone->castTimeMs + 1000U);
    REQUIRE(stoneCompleted.Succeeded());
    REQUIRE(stoneCompleted.finalized);
    REQUIRE(std::count_if(stoneCompleted.clientSends.begin(), stoneCompleted.clientSends.end(), [&](const auto& packet)
                          {
                              return isCommand(packet, 27355U);
                          }) == 1);
    const auto stoneResult = std::find_if(stoneCompleted.clientSends.begin(), stoneCompleted.clientSends.end(), [&](const auto& packet)
                                          {
                                              return isCommand(packet, 27355U);
                                          });
    REQUIRE(stoneResult != stoneCompleted.clientSends.end());
    const auto stoneAmount = ReadUInt16At(stoneResult->payload, kCommandResultX01AmountOffset);
    REQUIRE(stoneAmount > 0U);
    CHECK(mob.hp == stoneHp - stoneAmount);
    CHECK(character.parameters.mp == stoneMp - CalculateSpellCost(50U, stone->mpCost));
    REQUIRE(mob.enmity.EnmityForEntity(player->ActorId()).has_value());
    CHECK(mob.enmity.EnmityForEntity(player->ActorId()).value() == stoneEnmity + static_cast<double>(stoneAmount));
    CHECK(mob.enmity.EnmityForEntity(otherActorId).value() == 300.0);
    CHECK(player->battleCommandReadyAt.at(27319U) == readyAt);
}

TEST_CASE("real Bloodbath preserves duration and held Swift recast", "[map][lua][abilities][effects][action-runtime]")
{
    using namespace bahamut::map;
    // Swift Bloodbath 27202 is a Marauder level 16 catalog trait.
    enum class Swift
    {
        BelowThreshold,
        AtThreshold,
        LearnedBelowThreshold,
        // A Gladiator holding Marauder level 50 borrows Bloodbath without the Marauder trait.
        OtherActiveClass,
    };
    const Swift            swiftMode   = GENERATE(Swift::BelowThreshold, Swift::AtThreshold, Swift::LearnedBelowThreshold, Swift::OtherActiveClass);
    const bool             swift       = swiftMode == Swift::AtThreshold || swiftMode == Swift::LearnedBelowThreshold;
    const bool             borrowed    = swiftMode == Swift::OtherActiveClass;
    const auto             level       = static_cast<std::uint16_t>(swiftMode == Swift::AtThreshold ? 16U : borrowed ? 50U
                                                                                                                     : 15U);
    const bahamut::ClassId activeClass = borrowed ? bahamut::ClassId::Gla : bahamut::ClassId::Mrd;
    CAPTURE(static_cast<int>(swiftMode), level);
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    auto& character                     = *player->character;
    character.parameters.mainSkill      = activeClass;
    character.parameters.mainSkillLevel = level;
    REQUIRE(character.classLevels.SetLevelForClassId(activeClass, level));
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Mrd, level));
    character.currentJob    = bahamut::kNoClassId;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.parameters.mp = character.parameters.mpMax = 1000U;
    character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
    character.acquiredCommands                           = { 27182U };
    if (swiftMode == Swift::LearnedBelowThreshold)
    {
        character.acquiredCommands.push_back(27202U);
    }
    character.hotbar.classId = activeClass;
    character.hotbar.entries = { { 0U, 27182U, 0U } };
    player->statusEffects.RemoveAll();
    character.statusEffects.clear();
    runtime.Commands() = LoadCommandAcquisition();
    for (const auto& ability : LoadAbilitiesList())
    {
        REQUIRE(runtime.BattleCommands().Register(ability.id, ability.battle));
    }
    const auto spec = runtime.BattleCommands().Lookup(27182U);
    REQUIRE(spec.has_value());
    REQUIRE(spec->scriptName == "actions/abilities/bloodbath");
    CHECK(spec->commandType == BattleCommandType::Ability);
    CHECK(spec->statusId == 223081U);
    CHECK(spec->statusDuration == 30U);
    CHECK(spec->recastSeconds == 60U);
    CHECK(spec->mpCost == 0U);
    CHECK(spec->tpCost == 0U);
    const auto login = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
    sol::state_view state(host.RawState());
    state.script("math.random = function() return 0.5 end");
    const auto utcMillis = []()
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::system_clock::now().time_since_epoch())
                                              .count());
    };
    const auto before  = utcMillis();
    const auto started = runtime.ProcessCommandRequest(player->sessionId, 27182U, player->ActorId(), 1000U);
    INFO(ToString(started.error));
    REQUIRE(started.Succeeded());
    const auto completed = runtime.TickBattleCommandsAt(player->sessionId, 10000U);
    REQUIRE(completed.Succeeded());
    const auto  after  = utcMillis();
    const auto* effect = player->statusEffects.Get(ToEffectId(23081U));
    REQUIRE(effect != nullptr);
    CHECK(effect->durationMs == 30000U);
    CHECK(effect->instanceGeneration != 0U);
    const auto generation = effect->instanceGeneration;
    REQUIRE(std::count_if(character.statusEffects.begin(), character.statusEffects.end(), [](const auto& row)
                          {
                              return row.statusId == 223081U;
                          }) == 1);
    const auto physical = std::find_if(character.statusEffects.begin(), character.statusEffects.end(), [](const auto& row)
                                       {
                                           return row.statusId == 223081U;
                                       });
    REQUIRE(physical != character.statusEffects.end());
    CHECK(physical->duration == 30U);
    const auto expectedMs = swift ? 45000U : 60000U;
    REQUIRE(player->battleCommandReadyAt.contains(27182U));
    const auto readyAt = player->battleCommandReadyAt.at(27182U);
    CHECK(readyAt >= before + expectedMs);
    CHECK(readyAt <= after + expectedMs);
    CHECK(character.parameters.hp == 1000U);
    CHECK(character.parameters.mp == 1000U);
    const auto repeated = runtime.TickBattleCommandsAt(player->sessionId, 11000U);
    CHECK_FALSE(repeated.finalized);
    REQUIRE(player->statusEffects.Get(ToEffectId(23081U)) != nullptr);
    CHECK(player->statusEffects.Get(ToEffectId(23081U))->instanceGeneration == generation);
    CHECK(player->battleCommandReadyAt.at(27182U) == readyAt);
    CHECK(std::count_if(character.statusEffects.begin(), character.statusEffects.end(), [](const auto& row)
                        {
                            return row.statusId == 223081U;
                        }) == 1);
}

TEST_CASE("Enhanced Raise follows natural login and level gain and class change", "[map][raise][traits][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kEnhancedRaise = 27363U;

    // Enhanced Raise is a Conjurer level 48 catalog trait. Each control stops one level short.
    struct Row
    {
        const char*   name;
        std::uint8_t  startClass;
        std::uint16_t startLevel;
        std::uint16_t conjurerLevel;
        std::uint32_t conjurerExp;
        std::uint32_t award;
        bool          changeToConjurer;
        std::uint16_t finalLevel;
    };

    const std::array<Row, 6> rows = { {
        { "login below threshold", static_cast<std::uint8_t>(bahamut::ClassId::Cnj), 47U, 47U, 0U, 0U, false, 47U },
        { "login at threshold", static_cast<std::uint8_t>(bahamut::ClassId::Cnj), 48U, 48U, 0U, 0U, false, 48U },
        { "level gain reaches threshold", static_cast<std::uint8_t>(bahamut::ClassId::Cnj), 47U, 47U, 95900U, 200U, false, 48U },
        { "level gain stays below threshold", static_cast<std::uint8_t>(bahamut::ClassId::Cnj), 47U, 47U, 0U, 100U, false, 47U },
        { "class change to threshold", static_cast<std::uint8_t>(bahamut::ClassId::Gla), 50U, 48U, 0U, 0U, true, 48U },
        { "class change below threshold", static_cast<std::uint8_t>(bahamut::ClassId::Gla), 50U, 47U, 0U, 0U, true, 47U },
    } };
    for (const Row& row : rows)
    {
        CAPTURE(row.name);
        auto character                      = MakeCharacter();
        character.parameters.mainSkill      = bahamut::ClassIdFromValue(row.startClass);
        character.parameters.mainSkillLevel = row.startLevel;
        character.hotbar.classId            = bahamut::ClassIdFromValue(row.startClass);
        REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassIdFromValue(row.startClass), row.startLevel));
        REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Cnj, row.conjurerLevel));
        character.classExperience.cnj = row.conjurerExp;
        bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
        auto                                                      zones = MakeZoneRegistry();
        FakeMapLuaRuntime                                         lua;
        lua.runtimeActionHook = MapLuaHookKind::OnLogin;
        // The Raise leaf passes the dispatched Enhanced Raise trait to the offer.
        lua.raiseOfferSuppressesPenalty = [](const BattleCommandDispatchStats& stats)
        {
            return std::ranges::find(stats.sourceTraitIds, static_cast<std::int32_t>(kEnhancedRaise)) != stats.sourceTraitIds.end();
        };
        if (row.award != 0U)
        {
            MapLuaRuntimeAction experience;
            experience.kind      = MapLuaRuntimeActionKind::PlayerAddExp;
            experience.expAmount = row.award;
            lua.runtimeActions   = { experience };
        }
        if (row.changeToConjurer)
        {
            MapLuaRuntimeAction change;
            change.kind          = MapLuaRuntimeActionKind::PlayerSetClassJob;
            change.playerClassId = static_cast<std::uint8_t>(bahamut::ClassId::Cnj);
            lua.runtimeActions   = { change };
        }
        SeededMapRuntime runtime(zones, lua);
        runtime.SetLevelGrowth(MakeTestLevelGrowth());
        runtime.Commands().traitLevelIndex = LoadCommandAcquisition().traitLevelIndex;
        PrimeLoggedInRuntime(runtime);
        lua.runtimeActions.clear();
        PrimeSecondSession(dbInterface.db, runtime, 0x200);

        auto* caster = runtime.Sessions().GetSession(0x100);
        auto* target = runtime.Sessions().GetSession(0x200);
        REQUIRE(caster != nullptr);
        REQUIRE(target != nullptr);
        REQUIRE(caster->character.has_value());
        REQUIRE(caster->character->parameters.mainSkill == bahamut::ClassId::Cnj);
        REQUIRE(caster->character->parameters.mainSkillLevel == row.finalLevel);
        // The trait must come from class and level, never from a stored grant.
        REQUIRE(std::ranges::find(caster->character->acquiredCommands, kEnhancedRaise) == caster->character->acquiredCommands.end());
        caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
        caster->character->parameters.hp    = 100U;
        caster->character->parameters.hpMax = 100U;
        target->character->parameters.hp    = 5U;
        target->character->parameters.hpMax = 100U;
        target->character->actorState       = bahamut::protocol::map::kSetActorStatePassive;
        static_cast<void>(runtime.DamagePlayer(0x200, 0x300, 999, 1000));
        REQUIRE(target->playerState == PlayerLifeState::KO);

        constexpr std::uint16_t kRaiseCommandId = 27349U;
        BattleCommandSpec       raise;
        raise.commandType  = BattleCommandType::Magic;
        raise.scriptName   = "actions/spells/raise";
        raise.targetPolicy = BattleCommandTargetPolicy::FriendlyKO;
        runtime.BattleCommands().Register(kRaiseCommandId, raise);
        REQUIRE(runtime.CastBattleCommand(0x100, kRaiseCommandId, 0x200, 0U).Succeeded());
        REQUIRE(runtime.TickBattleCommandsAt(0x100, 2600U).Succeeded());
        REQUIRE(target->pendingRaiseOffer.has_value());
        const auto accepted = runtime.ResolveConfirmationOffer(0x200U, false, target->pendingRaiseOffer->variation, 1U);
        REQUIRE(accepted.error == MapRuntimeError::None);
        REQUIRE(target->playerState == PlayerLifeState::Normal);
        const bool weakened = target->statusEffects.Has(ToEffectId(223165U - kCharacterStatusEffectIdBase));
        const bool enhanced = row.finalLevel >= 48U;
        CHECK(weakened == !enhanced);
    }
}

TEST_CASE("Swift Bloodbath follows natural login and level gain and class change", "[map][traits][recast][action-runtime]")
{
    using namespace bahamut::map;

    // Swift Bloodbath is a Marauder level 16 catalog trait. Each control stops one level short.
    struct Row
    {
        const char*   name;
        std::uint8_t  startClass;
        std::uint16_t startLevel;
        std::uint16_t marauderLevel;
        std::uint32_t marauderExp;
        std::uint32_t award;
        bool          changeToMarauder;
        std::uint16_t finalLevel;
    };

    const std::array<Row, 6> rows = { {
        { "login below threshold", static_cast<std::uint8_t>(bahamut::ClassId::Mrd), 15U, 15U, 0U, 0U, false, 15U },
        { "login at threshold", static_cast<std::uint8_t>(bahamut::ClassId::Mrd), 16U, 16U, 0U, 0U, false, 16U },
        { "level gain reaches threshold", static_cast<std::uint8_t>(bahamut::ClassId::Mrd), 15U, 15U, 9600U, 200U, false, 16U },
        { "level gain stays below threshold", static_cast<std::uint8_t>(bahamut::ClassId::Mrd), 15U, 15U, 0U, 100U, false, 15U },
        { "class change to threshold", static_cast<std::uint8_t>(bahamut::ClassId::Gla), 50U, 16U, 0U, 0U, true, 16U },
        { "class change below threshold", static_cast<std::uint8_t>(bahamut::ClassId::Gla), 50U, 15U, 0U, 0U, true, 15U },
    } };
    for (const Row& row : rows)
    {
        CAPTURE(row.name);
        auto character                      = MakeCharacter();
        character.parameters.mainSkill      = bahamut::ClassIdFromValue(row.startClass);
        character.parameters.mainSkillLevel = row.startLevel;
        character.hotbar.classId            = bahamut::ClassIdFromValue(row.startClass);
        REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassIdFromValue(row.startClass), row.startLevel));
        REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Mrd, row.marauderLevel));
        REQUIRE(character.classExperience.SetExperienceForClassId(bahamut::ClassId::Mrd, row.marauderExp));
        bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
        auto                                                      zones = MakeZoneRegistry();
        FakeMapLuaRuntime                                         lua;
        lua.runtimeActionHook = MapLuaHookKind::OnLogin;
        if (row.award != 0U)
        {
            MapLuaRuntimeAction experience;
            experience.kind      = MapLuaRuntimeActionKind::PlayerAddExp;
            experience.expAmount = row.award;
            lua.runtimeActions   = { experience };
        }
        if (row.changeToMarauder)
        {
            MapLuaRuntimeAction change;
            change.kind          = MapLuaRuntimeActionKind::PlayerSetClassJob;
            change.playerClassId = static_cast<std::uint8_t>(bahamut::ClassId::Mrd);
            lua.runtimeActions   = { change };
        }
        SeededMapRuntime runtime(zones, lua);
        runtime.SetLevelGrowth(MakeTestLevelGrowth());
        runtime.Commands().traitLevelIndex = LoadCommandAcquisition().traitLevelIndex;
        PrimeLoggedInRuntime(runtime);
        lua.runtimeActions.clear();

        auto* caster = runtime.Sessions().GetSession(0x100);
        REQUIRE(caster != nullptr);
        REQUIRE(caster->character.has_value());
        REQUIRE(caster->character->parameters.mainSkill == bahamut::ClassId::Mrd);
        REQUIRE(caster->character->parameters.mainSkillLevel == row.finalLevel);
        // The trait must come from class and level, never from a stored grant.
        REQUIRE(std::ranges::find(caster->character->acquiredCommands, std::uint32_t{ 27202U }) == caster->character->acquiredCommands.end());
        // The Bloodbath script asks this same check for its recast.
        CHECK(HasPlayerTrait(*caster->character, runtime.Commands(), 27202U) == (row.finalLevel >= 16U));
    }
}

TEST_CASE("saved battle recast still refuses the command after relog", "[map][lua][abilities][recast][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    runtime.Commands()                                   = LoadCommandAcquisition();
    for (const auto& ability : LoadAbilitiesList())
    {
        REQUIRE(runtime.BattleCommands().Register(ability.id, ability.battle));
    }
    const auto prepare = [&](MapSession& player)
    {
        auto& character                     = *player.character;
        character.parameters.mainSkill      = bahamut::ClassId::Mrd;
        character.parameters.mainSkillLevel = 50U;
        REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Mrd, 50U));
        character.currentJob    = bahamut::kNoClassId;
        character.parameters.hp = character.parameters.hpMax = 1000U;
        character.parameters.mp = character.parameters.mpMax = 1000U;
        character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
        character.acquiredCommands                           = { 27182U };
        player.statusEffects.RemoveAll();
        character.statusEffects.clear();
    };
    const auto enter = [&](MapSession& player)
    {
        const auto login = PlanLoginZoneIn(player, zones);
        REQUIRE(login.Succeeded());
        REQUIRE(runtime.Players().AddOrMovePlayer(player, login).Succeeded());
    };
    const auto utcMillis = []()
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::system_clock::now().time_since_epoch())
                                              .count());
    };
    sol::state_view state(host.RawState());
    state.script("math.random = function() return 0.5 end");

    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    prepare(*player);
    player->character->hotbar.classId = bahamut::ClassId::Mrd;
    player->character->hotbar.entries = { { 0U, 27182U, 0U } };
    enter(*player);
    REQUIRE(runtime.ProcessCommandRequest(player->sessionId, 27182U, player->ActorId(), 1000U).Succeeded());
    REQUIRE(runtime.TickBattleCommandsAt(player->sessionId, 10000U).Succeeded());
    const auto deadlineSeconds = player->character->hotbar.entries[0].recastTime;
    REQUIRE(deadlineSeconds != 0U);

    REQUIRE(runtime.ProcessSessionEnd({ seed.sessionId }).Succeeded());
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, false }).Succeeded());
    player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    // The relog may load another class's hotbar; the restore reads every class's saved rows.
    prepare(*player);
    enter(*player);

    const auto refused = runtime.ProcessCommandRequest(player->sessionId, 27182U, player->ActorId(), utcMillis());
    CHECK(refused.error == MapCastBattleCommandError::RecastNotReady);
    CHECK(refused.clientSends.empty());
    CHECK(player->statusEffects.Get(ToEffectId(23081U)) == nullptr);
    CHECK(player->character->parameters.hp == 1000U);
    CHECK(player->character->parameters.mp == 1000U);

    // Past the saved deadline the same real request is admitted again.
    const auto afterExpiry =
        runtime.ProcessCommandRequest(player->sessionId, 27182U, player->ActorId(), static_cast<std::uint64_t>(deadlineSeconds) * 1000U + 1000U);
    INFO(ToString(afterExpiry.error));
    CHECK(afterExpiry.Succeeded());
}

TEST_CASE("Protect adds floor(magnitude / 4.5) Defense and reverses it on removal", "[map][status][Protect][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    auto catalog                                         = LoadStatusEffectCatalog();
    REQUIRE(catalog.Succeeded());
    REQUIRE(catalog.catalog.FindAddPolicy(223129U) == AddPolicy::ReplaceIfNotWeaker);
    runtime.SetStatusEffectCatalog(std::move(catalog.catalog));
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    const auto defense = [&]
    {
        std::int32_t value = 0;
        for (const auto& modifier : player->actorModifiers)
        {
            if (modifier.actorId == player->ActorId() && modifier.modifierId == 18U)
            {
                value += modifier.value;
            }
        }
        return value;
    };
    const std::int32_t base     = defense();
    constexpr auto     kProtect = 223129U;

    // Protect seeds overwrite 2: a reapplication replaces when its duration or its
    // magnitude is at least the held one, so ascending magnitudes replace.
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kProtect, 1U, 44U, 300U, 0U).Succeeded());
    CHECK(RecordedStatusModifierTotal(*player, 23129U) == 9);
    CHECK(defense() == base + 9);

    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kProtect, 1U, 90U, 300U, 0U).Succeeded());
    CHECK(RecordedStatusModifierTotal(*player, 23129U) == 20);
    CHECK(defense() == base + 20);

    // A weaker and shorter reapplication is rejected and leaves the contribution alone.
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kProtect, 1U, 44U, 200U, 0U).Succeeded());
    const auto* held = player->statusEffects.Get(ToEffectId(23129U));
    REQUIRE(held != nullptr);
    CHECK(held->magnitude == 90U);
    CHECK(RecordedStatusModifierTotal(*player, 23129U) == 20);
    CHECK(defense() == base + 20);

    REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, player->ActorId(), kProtect).Succeeded());
    CHECK(RecordedStatusModifierTotal(*player, 23129U) == 0);
    CHECK(defense() == base);
}

TEST_CASE("Hawk's Eye adds a share of the holder's accuracy and expiry removes it", "[map][lua][abilities][status][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kHawksEye = 27220U;
    RealLuaActionRuntime    application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    auto& character                = *player->character;
    character.parameters.mainSkill = bahamut::ClassId::Arc;
    // Enhanced Hawk's Eye arrives at level 28; below it the status stays tier 1.
    character.parameters.mainSkillLevel = 20U;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Arc, 20U));
    character.currentJob    = bahamut::kNoClassId;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.parameters.mp = character.parameters.mpMax = 1000U;
    character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
    character.acquiredCommands                           = { kHawksEye };
    character.hotbar.classId                             = bahamut::ClassId::Arc;
    character.hotbar.entries                             = { { 0U, kHawksEye, 0U } };
    player->statusEffects.RemoveAll();
    character.statusEffects.clear();
    runtime.Commands() = LoadCommandAcquisition();
    for (const auto& ability : LoadAbilitiesList())
    {
        REQUIRE(runtime.BattleCommands().Register(ability.id, ability.battle));
    }
    const auto login = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
    character.parameters.accuracy = 101U;
    const auto accuracyModifier   = [&]
    {
        std::int32_t value = 0;
        for (const auto& modifier : player->actorModifiers)
        {
            if (modifier.actorId == player->ActorId() && modifier.modifierId == 15U)
            {
                value += modifier.value;
            }
        }
        return value;
    };
    const std::int32_t base = accuracyModifier();

    const auto started = runtime.ProcessCommandRequest(player->sessionId, kHawksEye, player->ActorId(), 1000U);
    INFO(ToString(started.error));
    REQUIRE(started.Succeeded());
    REQUIRE(runtime.TickBattleCommandsAt(player->sessionId, 10000U).Succeeded());
    const auto* held = player->statusEffects.Get(ToEffectId(23106U));
    REQUIRE(held != nullptr);
    // floor(0.1875 * 101) = 18.
    CHECK(held->magnitude == 18U);
    CHECK(accuracyModifier() == base + 18);

    const auto expiresAt = held->ExpiresAt();
    static_cast<void>(runtime.TickStatusEffectsAt(player->sessionId, expiresAt));
    CHECK_FALSE(player->statusEffects.Has(ToEffectId(23106U)));
    CHECK(accuracyModifier() == base);
}

TEST_CASE("replacing a status with one already held ends the held instance's modifier first", "[map][status][Shell][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    const auto resistance = [&]
    {
        std::int32_t value = 0;
        for (const auto& modifier : player->actorModifiers)
        {
            if (modifier.actorId == player->ActorId() && modifier.modifierId == 72U)
            {
                value += modifier.value;
            }
        }
        return value;
    };
    const std::int32_t base       = resistance();
    constexpr auto     kShell     = 223130U;
    constexpr auto     kParalysis = 223005U;
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kShell, 1U, 20U, 300U, 0U).Succeeded());
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kParalysis, 1U, 1U, 300U, 0U).Succeeded());
    CHECK(resistance() == base + 20);

    REQUIRE(runtime.ReplaceActorStatusEffect(player->sessionId, player->ActorId(), kParalysis, kShell, 1U, 30U, 300U).Succeeded());
    CHECK(RecordedStatusModifierTotal(*player, 23130U) == 30);
    CHECK(resistance() == base + 30);

    REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, player->ActorId(), kShell).Succeeded());
    CHECK(resistance() == base);
}

TEST_CASE("status overwrite column decides a same-status reapplication", "[map][status][overwrite][action-runtime]")
{
    using namespace bahamut::map;
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    SeededMapRuntime                                          runtime(zones);
    auto                                                      catalog = LoadStatusEffectCatalog();
    REQUIRE(catalog.Succeeded());
    // Quick (223001) seeds overwrite 2 and Slowcast (223009) seeds overwrite 1.
    REQUIRE(catalog.catalog.FindAddPolicy(223001U) == AddPolicy::ReplaceIfNotWeaker);
    REQUIRE(catalog.catalog.FindAddPolicy(223009U) == AddPolicy::Replace);
    runtime.SetStatusEffectCatalog(std::move(catalog.catalog));
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    const auto apply = [&](const std::uint32_t statusId, const std::uint64_t magnitude, const std::uint32_t seconds = 300U)
    {
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), statusId, 1U, magnitude, seconds, 0U).Succeeded());
    };
    const auto rowMagnitude = [&](const std::uint32_t statusId)
    {
        for (const auto& row : player->character->statusEffects)
        {
            if (row.statusId == statusId)
            {
                return row.magnitude;
            }
        }
        return std::uint64_t{ 0 };
    };

    apply(223001U, 10U);
    const auto generation = player->statusEffects.Get(ToEffectId(23001U))->instanceGeneration;
    apply(223001U, 5U, 200U);
    CHECK(rowMagnitude(223001U) == 10U);
    CHECK(player->statusEffects.Get(ToEffectId(23001U))->magnitude == 10U);
    CHECK(player->statusEffects.Get(ToEffectId(23001U))->instanceGeneration == generation);
    apply(223001U, 12U);
    CHECK(rowMagnitude(223001U) == 12U);
    CHECK(player->statusEffects.Get(ToEffectId(23001U))->magnitude == 12U);

    apply(223009U, 10U);
    apply(223009U, 5U);
    CHECK(rowMagnitude(223009U) == 5U);
    CHECK(player->statusEffects.Get(ToEffectId(23009U))->magnitude == 5U);
}

TEST_CASE("real Bloodbath heals applied damage and consumes only the attacker", "[map][lua][weaponskills][effects][action-runtime]")
{
    bahamut::test::LoadShippedMobPartRules();
    using namespace bahamut::map;
    using namespace bahamut::protocol::map;
    const std::uint32_t initialSourceHp = GENERATE(100U, 995U, 1000U);
    CAPTURE(initialSourceHp);
    const bool breaks = GENERATE(false, true);
    CAPTURE(breaks);

    struct RaceTableReset
    {
        ~RaceTableReset()
        {
            bahamut::map::SetRacePartMasks({});
        }
    } raceTableReset;

    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime                                         lua(host);
    SeededMapRuntime                                          runtime(zones, lua);
    auto                                                      losses = LoadStatusEffectCatalog();
    REQUIRE(losses.Succeeded());
    runtime.SetStatusEffectCatalog(std::move(losses.catalog));
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    auto& character                     = *player->character;
    character.parameters.mainSkill      = bahamut::ClassId::Mrd;
    character.parameters.mainSkillLevel = 50U;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Mrd, 50U));
    character.currentJob    = bahamut::kNoClassId;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.parameters.mp = character.parameters.mpMax = 1000U;
    character.parameters.tp                              = 3000U;
    character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
    character.position                                   = {};
    character.acquiredCommands                           = { 27182U, 27190U, 27191U };
    character.hotbar.classId                             = bahamut::ClassId::Mrd;
    character.hotbar.entries                             = { { 0U, 27182U, 0U }, { 1U, 27190U, 0U }, { 2U, 27191U, 0U } };
    player->statusEffects.RemoveAll();
    character.statusEffects.clear();
    runtime.Commands() = LoadCommandAcquisition();
    for (const auto& ability : LoadAbilitiesList())
    {
        REQUIRE(runtime.BattleCommands().Register(ability.id, ability.battle));
    }
    for (const auto& skill : LoadWeaponSkillsList())
    {
        REQUIRE(runtime.BattleCommands().Register(skill.id, skill.battle));
    }
    const auto login = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
    player->accuracy          = 1000U;
    player->criticalHitRating = 0U;
    player->actorModifiers.clear();
    player->actorModifiers.push_back({ player->ActorId(), 17U, 1000 });
    sol::state_view state(host.RawState());
    state.script("math.random = function() return 0.5 end");
    const auto bloodbath = runtime.BattleCommands().Lookup(27182U);
    REQUIRE(bloodbath.has_value());
    REQUIRE(bloodbath->scriptName == "actions/abilities/bloodbath");
    CHECK(bloodbath->statusId == 223081U);
    CHECK(bloodbath->statusDuration == 30U);
    const auto buffStarted = runtime.ProcessCommandRequest(player->sessionId, 27182U, player->ActorId(), 1000U);
    INFO(ToString(buffStarted.error));
    REQUIRE(buffStarted.Succeeded());
    REQUIRE(runtime.TickBattleCommandsAt(player->sessionId, 10000U).Succeeded());
    const auto* liveBloodbath = player->statusEffects.Get(ToEffectId(23081U));
    REQUIRE(liveBloodbath != nullptr);
    CHECK(liveBloodbath->durationMs == 30000U);
    REQUIRE(liveBloodbath->instanceGeneration != 0U);
    const auto frozenBloodbath        = *liveBloodbath;
    const auto countPhysicalBloodbath = [&]()
    {
        return std::count_if(character.statusEffects.begin(), character.statusEffects.end(), [](const auto& row)
                             {
                                 return row.statusId == 223081U;
                             });
    };
    REQUIRE(countPhysicalBloodbath() == 1);
    REQUIRE(runtime.SetActorHp(player->sessionId, initialSourceHp).Succeeded());
    constexpr std::uint32_t mobId        = 0x40001001U;
    constexpr std::uint32_t actualDamage = 17U;
    auto&                   mob          = runtime.Mobs().GetOrCreate(mobId);
    mob.zoneId                           = player->zoneId;
    mob.hp                               = actualDamage;
    mob.hpMax                            = 1000U;
    mob.level                            = 50U;
    mob.defense                          = 0U;
    mob.vitality                         = 0U;
    mob.evasion                          = 0U;
    mob.criticalHitEvasion               = 0U;
    mob.position                         = { 2.0, 0.0, 0.0, 0.0 };
    mob.homePosition                     = mob.position;
    mob.isHostile                        = true;
    mob.noExperience                     = true;
    mob.currentAIState                   = MobAIState::Engaged;
    if (breaks)
    {
        // Flytrap head: the next landed Skull Sunder crosses the break threshold and kills.
        bahamut::map::SetRacePartMasks(bahamut::map::DecodeRacePartMasks(bahamut::map::data::ReadFile("data/mob_race_parts.yaml")));
        mob.mobRaceId                                                  = 1027U;
        mob.parts.damage[static_cast<std::size_t>(MobPart::Head) - 1U] = 249U;
    }
    StatusEffect defenderBloodbath;
    defenderBloodbath.id         = ToEffectId(23081U);
    defenderBloodbath.durationMs = 30000U;
    defenderBloodbath.appliedAt  = frozenBloodbath.appliedAt;
    defenderBloodbath.tier       = 1U;
    REQUIRE(mob.statusEffects.Add(defenderBloodbath) == AddResult::Applied);
    REQUIRE(mob.statusEffects.Get(ToEffectId(23081U)) != nullptr);
    const auto defenderGeneration = mob.statusEffects.Get(ToEffectId(23081U))->instanceGeneration;

    CHECK(character.parameters.hp == initialSourceHp);
    CHECK(mob.hp == actualDamage);
    REQUIRE(player->statusEffects.Get(ToEffectId(23081U)) != nullptr);
    CHECK(player->statusEffects.Get(ToEffectId(23081U))->instanceGeneration == frozenBloodbath.instanceGeneration);
    CHECK(countPhysicalBloodbath() == 1);
    REQUIRE(mob.statusEffects.Get(ToEffectId(23081U)) != nullptr);
    CHECK(mob.statusEffects.Get(ToEffectId(23081U))->instanceGeneration == defenderGeneration);

    const auto heavySwing = runtime.BattleCommands().Lookup(27190U);
    REQUIRE(heavySwing.has_value());
    REQUIRE(heavySwing->scriptName == "actions/weaponskills/heavy_swing");
    CHECK(heavySwing->commandType == BattleCommandType::WeaponSkill);
    CHECK(heavySwing->tpCost == 1000U);
    const std::uint16_t hitCommandId = breaks ? 27191U : 27190U;
    const auto          hitSpec      = runtime.BattleCommands().Lookup(hitCommandId);
    REQUIRE(hitSpec.has_value());
    const auto initialMp  = character.parameters.mp;
    const auto initialTp  = character.parameters.tp;
    const auto hitStarted = runtime.ProcessCommandRequest(player->sessionId, hitCommandId, mobId, 20000U);
    INFO(ToString(hitStarted.error));
    REQUIRE(hitStarted.Succeeded());
    // A Weaponskill result lands after its 1500 ms animate default.
    const auto hitCompleted = runtime.TickBattleCommandsAt(player->sessionId, 20000U + hitSpec->castTimeMs + 1500U);
    REQUIRE(hitCompleted.Succeeded());
    auto packets = hitStarted.clientSends;
    packets.insert(packets.end(), hitCompleted.clientSends.begin(), hitCompleted.clientSends.end());
    const auto actions = ReadCommandResultRows(packets);
    if (breaks)
    {
        // One result: damage, absorb, Bloodbath wear-off, incapacitated, defeat.
        std::vector<std::uint16_t> texts;
        for (const auto& row : actions)
        {
            if (row.sourceActorId == player->ActorId() && row.commandId == hitCommandId)
            {
                texts.push_back(row.textId);
            }
        }
        CHECK(texts == std::vector<std::uint16_t>{ 30303U, 30332U, 30331U, 30112U, 30116U });
        CHECK(std::count_if(actions.begin(), actions.end(), [&](const auto& row)
                            {
                                return row.textId == 30331U;
                            }) == 1);
        const auto wearOff = std::find_if(actions.begin(), actions.end(), [](const auto& row)
                                          {
                                              return row.textId == 30331U;
                                          });
        REQUIRE(wearOff != actions.end());
        CHECK(wearOff->commandId == hitCommandId);
        CHECK(wearOff->targetActorId == player->ActorId());
        CHECK(wearOff->effectId == (kStatusLossRowType | 223081U));
        CHECK_FALSE(player->statusEffects.Has(ToEffectId(23081U)));
        return;
    }
    const auto normalHit = [&](const auto& row)
    {
        return row.sourceActorId == player->ActorId() && row.commandId == 27190U &&
               row.targetActorId == mobId && row.textId == 30301U;
    };
    REQUIRE(std::count_if(actions.begin(), actions.end(), normalHit) == 1);
    const auto hit = std::find_if(actions.begin(), actions.end(), normalHit);
    REQUIRE(hit != actions.end());
    CHECK(hit->amount > actualDamage);
    const auto absorb = [&](const auto& row)
    {
        return row.sourceActorId == player->ActorId() && row.commandId == 27190U &&
               row.targetActorId == mobId && row.textId == 30332U;
    };
    REQUIRE(std::count_if(actions.begin(), actions.end(), absorb) == 1);
    const auto absorbed = std::find_if(actions.begin(), actions.end(), absorb);
    REQUIRE(absorbed != actions.end());
    CHECK(absorbed->amount == actualDamage);
    const auto loss = [&](const auto& row)
    {
        return row.sourceActorId == player->ActorId() && row.commandId == 0U &&
               row.targetActorId == player->ActorId() && row.textId == 30331U && row.effectId == (kStatusLossRowType | 223081U);
    };
    CHECK(std::count_if(actions.begin(), actions.end(), loss) == 1);
    CHECK(mob.hp == 0U);
    CHECK(character.parameters.hp == std::min<std::uint32_t>(1000U, initialSourceHp + actualDamage));
    CHECK(character.parameters.mp == initialMp);
    CHECK(character.parameters.tp == initialTp - heavySwing->tpCost);
    CHECK_FALSE(player->statusEffects.Has(ToEffectId(23081U)));
    CHECK(countPhysicalBloodbath() == 0);
    REQUIRE(mob.statusEffects.Get(ToEffectId(23081U)) != nullptr);
    CHECK(mob.statusEffects.Get(ToEffectId(23081U))->instanceGeneration == defenderGeneration);
    REQUIRE(player->battleCommandReadyAt.contains(27190U));
    const auto readyAt  = player->battleCommandReadyAt.at(27190U);
    const auto finalHp  = character.parameters.hp;
    const auto finalTp  = character.parameters.tp;
    const auto repeated = runtime.TickBattleCommandsAt(player->sessionId, 20000U + heavySwing->castTimeMs + 3000U);
    CHECK_FALSE(repeated.finalized);
    const auto repeatedActions = ReadCommandResultRows(repeated.clientSends);
    CHECK(std::none_of(repeatedActions.begin(), repeatedActions.end(), absorb));
    CHECK(std::none_of(repeatedActions.begin(), repeatedActions.end(), loss));
    CHECK(std::none_of(repeatedActions.begin(), repeatedActions.end(), normalHit));
    CHECK(character.parameters.hp == finalHp);
    CHECK(character.parameters.tp == finalTp);
    CHECK(character.parameters.mp == initialMp);
    CHECK(mob.hp == 0U);
    CHECK(player->battleCommandReadyAt.at(27190U) == readyAt);
    CHECK_FALSE(player->statusEffects.Has(ToEffectId(23081U)));
    CHECK(countPhysicalBloodbath() == 0);
    REQUIRE(mob.statusEffects.Get(ToEffectId(23081U)) != nullptr);
    CHECK(mob.statusEffects.Get(ToEffectId(23081U))->instanceGeneration == defenderGeneration);
}

TEST_CASE("real Blindside forces a rear weaponskill critical and is spent by any weaponskill", "[map][lua][weaponskills][effects][action-runtime]")
{
    using namespace bahamut::map;
    const bool rear = GENERATE(true, false);
    CAPTURE(rear);
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime                                         lua(host);
    SeededMapRuntime                                          runtime(zones, lua);
    auto                                                      losses = LoadStatusEffectCatalog();
    REQUIRE(losses.Succeeded());
    runtime.SetStatusEffectCatalog(std::move(losses.catalog));
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    auto& character                     = *player->character;
    character.parameters.mainSkill      = bahamut::ClassId::Mrd;
    character.parameters.mainSkillLevel = 50U;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Mrd, 50U));
    character.currentJob    = bahamut::kNoClassId;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.parameters.tp                              = 3000U;
    character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
    // Facing +x toward the mob.
    character.position         = { 0.0, 0.0, 0.0, std::numbers::pi / 2.0 };
    character.acquiredCommands = { 27190U };
    character.hotbar.classId   = bahamut::ClassId::Mrd;
    character.hotbar.entries   = { { 0U, 27190U, 0U } };
    player->statusEffects.RemoveAll();
    character.statusEffects.clear();
    runtime.Commands() = LoadCommandAcquisition();
    for (const auto& skill : LoadWeaponSkillsList())
    {
        REQUIRE(runtime.BattleCommands().Register(skill.id, skill.battle));
    }
    const auto login = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
    player->accuracy          = 1000U;
    player->criticalHitRating = 0U;
    player->actorModifiers.clear();
    sol::state_view state(host.RawState());
    state.script("math.random = function() return 0.5 end");
    constexpr auto kBlindside = static_cast<std::uint32_t>(bahamut::StatusEffect::Blindside);
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kBlindside, 1U, 0U, 30U, 0U).Succeeded());
    REQUIRE(player->statusEffects.Has(ToEffectId(kBlindside - kCharacterStatusEffectIdBase)));
    constexpr std::uint32_t mobId = 0x40001001U;
    auto&                   mob   = runtime.Mobs().GetOrCreate(mobId);
    mob.zoneId                    = player->zoneId;
    mob.hp = mob.hpMax     = 100000U;
    mob.level              = 50U;
    mob.evasion            = 0U;
    mob.criticalHitEvasion = 0U;
    // Facing away from the player puts the swing at the mob's rear.
    mob.position       = { 2.0, 0.0, 0.0, rear ? std::numbers::pi / 2.0 : -std::numbers::pi / 2.0 };
    mob.homePosition   = mob.position;
    mob.isHostile      = true;
    mob.noExperience   = true;
    mob.currentAIState = MobAIState::Engaged;

    const auto heavySwing = runtime.BattleCommands().Lookup(27190U);
    REQUIRE(heavySwing.has_value());
    const auto started = runtime.ProcessCommandRequest(player->sessionId, 27190U, mobId, 20000U);
    INFO(ToString(started.error));
    REQUIRE(started.Succeeded());
    const auto completed = runtime.TickBattleCommandsAt(player->sessionId, 20000U + heavySwing->castTimeMs + 1500U);
    REQUIRE(completed.Succeeded());
    const auto rows    = ReadCommandResultRows(completed.clientSends);
    const auto hitText = [&](std::uint16_t textId)
    {
        return std::count_if(rows.begin(), rows.end(), [&](const auto& row)
                             {
                                 return row.commandId == 27190U && row.targetActorId == mobId && row.textId == textId;
                             });
    };
    CHECK(hitText(30302U) == (rear ? 1 : 0));
    CHECK(hitText(30301U) == (rear ? 0 : 1));
    // Physical hit rows carry the hit direction bit (Rear 4, Front 1).
    const auto directional = std::find_if(rows.begin(), rows.end(), [&](const auto& row)
                                          {
                                              return row.commandId == 27190U && row.targetActorId == mobId &&
                                                     (row.textId == 30301U || row.textId == 30302U);
                                          });
    REQUIRE(directional != rows.end());
    CHECK(directional->param == (rear ? 4U : 1U));
    CHECK_FALSE(player->statusEffects.Has(ToEffectId(kBlindside - kCharacterStatusEffectIdBase)));
    CHECK(std::none_of(character.statusEffects.begin(), character.statusEffects.end(), [](const auto& row)
                       {
                           return row.statusId == kBlindside;
                       }));
}

TEST_CASE("real Skull Sunder scales damage enmity only in a combo", "[map][lua][weaponskills][enmity][action-runtime]")
{
    using namespace bahamut::map;
    constexpr auto heavySwing  = static_cast<std::uint32_t>(bahamut::Action::HeavySwing);
    constexpr auto skullSunder = static_cast<std::uint32_t>(bahamut::Action::SkullSunder);
    const bool     combo       = GENERATE(false, true);
    CAPTURE(combo);
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    auto& character                     = *player->character;
    character.parameters.mainSkill      = bahamut::ClassId::Mrd;
    character.parameters.mainSkillLevel = 50U;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Mrd, 50U));
    character.currentJob    = bahamut::kNoClassId;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.parameters.tp                              = 3000U;
    character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
    character.position                                   = { 0.0, 0.0, 0.0, std::numbers::pi / 2.0 };
    character.acquiredCommands                           = { heavySwing, skullSunder };
    character.hotbar.classId                             = bahamut::ClassId::Mrd;
    character.hotbar.entries                             = { { 0U, heavySwing, 0U }, { 1U, skullSunder, 0U } };
    player->statusEffects.RemoveAll();
    runtime.Commands() = LoadCommandAcquisition();
    for (const auto& skill : LoadWeaponSkillsList())
    {
        REQUIRE(runtime.BattleCommands().Register(skill.id, skill.battle));
    }
    const auto login = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
    player->accuracy          = 1000U;
    player->criticalHitRating = 0U;
    player->actorModifiers.clear();
    sol::state_view state(host.RawState());
    state.script("math.random = function() return 0.5 end");
    constexpr std::uint32_t mobId = 0x40001001U;
    auto&                   mob   = runtime.Mobs().GetOrCreate(mobId);
    mob.zoneId                    = player->zoneId;
    mob.hp = mob.hpMax     = 100000U;
    mob.level              = 50U;
    mob.evasion            = 0U;
    mob.criticalHitEvasion = 0U;
    mob.position           = { 2.0, 0.0, 0.0, std::numbers::pi / 2.0 };
    mob.homePosition       = mob.position;
    mob.isHostile          = true;
    mob.noExperience       = true;
    mob.currentAIState     = MobAIState::Engaged;
    if (combo)
    {
        REQUIRE(runtime.ProcessCommandRequest(player->sessionId, heavySwing, mobId, 20000U).Succeeded());
        const auto completed = runtime.TickBattleCommandsAt(player->sessionId, 22000U);
        REQUIRE(completed.Succeeded());
        REQUIRE(mob.hp < mob.hpMax);
        CHECK(mob.enmity.EnmityForEntity(player->ActorId()).value() == static_cast<double>(mob.hpMax - mob.hp));
    }
    const auto initialHp     = mob.hp;
    const auto initialEnmity = mob.enmity.EnmityForEntity(player->ActorId()).value_or(0.0);
    REQUIRE(runtime.ProcessCommandRequest(player->sessionId, skullSunder, mobId, 24000U).Succeeded());
    const auto completed = runtime.TickBattleCommandsAt(player->sessionId, 26000U);
    REQUIRE(completed.Succeeded());
    REQUIRE(mob.hp < initialHp);
    CHECK(mob.enmity.EnmityForEntity(player->ActorId()).value() - initialEnmity ==
          static_cast<double>(initialHp - mob.hp) * (combo ? 2.75 : 1.0));
}

TEST_CASE("real Rampart adds flat enmity per affected listed member", "[map][lua][abilities][enmity][action-runtime]")
{
    using namespace bahamut::map;
    constexpr auto rampart   = static_cast<std::uint32_t>(bahamut::Action::Rampart);
    const auto     heldLevel = GENERATE(std::uint16_t{ 12U }, std::uint16_t{ 50U });
    // Plain Rampart is self-only; the override forces a circle by hand; the
    // trait runs the real Enhanced Rampart path with no spec override.
    enum class Mode
    {
        NoTrait,
        HandOverride,
        Trait,
    };
    const Mode mode = GENERATE(Mode::NoTrait, Mode::HandOverride, Mode::Trait);
    // Enhanced Rampart is Gladiator level 12, held by class and level: the
    // other modes stay one level short, and one level row covers them.
    const std::uint16_t level  = mode == Mode::Trait ? heldLevel : std::uint16_t{ 11U };
    const bool          circle = mode != Mode::NoTrait;
    // Maddening Potion's status doubles the caster's generated enmity.
    const bool medicated = GENERATE(false, true);
    // A main class other than Gladiator makes Rampart an additional action, which stages its result.
    const bool crossClass = GENERATE(false, true);
    CAPTURE(level, static_cast<int>(mode), medicated, crossClass);
    if ((mode != Mode::Trait && heldLevel != 12U) || (crossClass && mode != Mode::NoTrait))
    {
        SUCCEED("the non-trait modes run once, below the trait level; the cross-class run is plain");
        return;
    }
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    auto peerCharacter          = *seed.character;
    peerCharacter.id            = 0x200U;
    peerCharacter.name          = "Rampart Peer";
    peerCharacter.parameters.hp = peerCharacter.parameters.hpMax = 1000U;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    auto                                                      farCharacter = peerCharacter;
    farCharacter.id                                                        = 0x201U;
    farCharacter.name                                                      = "Rampart Far";
    auto outsiderCharacter                                                 = peerCharacter;
    outsiderCharacter.id                                                   = 0x202U;
    outsiderCharacter.name                                                 = "Rampart Outsider";
    dbInterface.db.AddCharacter(peerCharacter);
    dbInterface.db.AddCharacter(farCharacter);
    dbInterface.db.AddCharacter(outsiderCharacter);
    auto edgeInCharacter  = peerCharacter;
    edgeInCharacter.id    = 0x203U;
    edgeInCharacter.name  = "Rampart Edge In";
    auto edgeOutCharacter = peerCharacter;
    edgeOutCharacter.id   = 0x204U;
    edgeOutCharacter.name = "Rampart Edge Out";
    auto downedCharacter  = peerCharacter;
    downedCharacter.id    = 0x205U;
    downedCharacter.name  = "Rampart Downed";
    dbInterface.db.AddCharacter(edgeInCharacter);
    dbInterface.db.AddCharacter(edgeOutCharacter);
    dbInterface.db.AddCharacter(downedCharacter);
    auto                  zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime     lua(host);
    SeededMapRuntime      runtime(zones, lua);
    auto                  losses = LoadStatusEffectCatalog();
    REQUIRE(losses.Succeeded());
    runtime.SetStatusEffectCatalog(std::move(losses.catalog));
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    REQUIRE(runtime.ProcessSessionBegin({ peerCharacter.id, true }).Succeeded());
    REQUIRE(runtime.ProcessSessionBegin({ farCharacter.id, true }).Succeeded());
    REQUIRE(runtime.ProcessSessionBegin({ outsiderCharacter.id, true }).Succeeded());
    REQUIRE(runtime.ProcessSessionBegin({ edgeInCharacter.id, true }).Succeeded());
    REQUIRE(runtime.ProcessSessionBegin({ edgeOutCharacter.id, true }).Succeeded());
    REQUIRE(runtime.ProcessSessionBegin({ downedCharacter.id, true }).Succeeded());
    auto* player   = runtime.Sessions().GetSession(seed.sessionId);
    auto* peer     = runtime.Sessions().GetSession(peerCharacter.id);
    auto* distant  = runtime.Sessions().GetSession(farCharacter.id);
    auto* outsider = runtime.Sessions().GetSession(outsiderCharacter.id);
    auto* edgeIn   = runtime.Sessions().GetSession(edgeInCharacter.id);
    auto* edgeOut  = runtime.Sessions().GetSession(edgeOutCharacter.id);
    auto* downed   = runtime.Sessions().GetSession(downedCharacter.id);
    REQUIRE(edgeIn != nullptr);
    REQUIRE(edgeOut != nullptr);
    REQUIRE(downed != nullptr);
    REQUIRE(edgeIn->character.has_value());
    REQUIRE(edgeOut->character.has_value());
    REQUIRE(downed->character.has_value());
    REQUIRE(distant != nullptr);
    REQUIRE(outsider != nullptr);
    REQUIRE(distant->character.has_value());
    REQUIRE(outsider->character.has_value());
    REQUIRE(player != nullptr);
    REQUIRE(peer != nullptr);
    REQUIRE(player->character.has_value());
    REQUIRE(peer->character.has_value());
    auto&      character                = *player->character;
    const auto mainClass                = crossClass ? bahamut::ClassId::Thm : bahamut::ClassId::Gla;
    character.parameters.mainSkill      = mainClass;
    character.parameters.mainSkillLevel = level;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Gla, level));
    REQUIRE(character.classLevels.SetLevelForClassId(mainClass, level));
    character.currentJob    = bahamut::kNoClassId;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
    character.position                                   = {};
    character.acquiredCommands                           = { rampart };
    character.hotbar.classId                             = mainClass;
    character.hotbar.entries                             = { { 0U, rampart, 0U } };
    player->statusEffects.RemoveAll();
    peer->statusEffects.RemoveAll();
    peer->character->statusEffects.clear();
    for (auto* other : { distant, outsider, edgeIn, edgeOut, downed })
    {
        other->statusEffects.RemoveAll();
        other->character->statusEffects.clear();
        other->zoneId                              = player->zoneId;
        other->character->currentContentInstanceId = character.currentContentInstanceId;
    }
    distant->character->position              = { 20.0, 0.0, 0.0, 0.0 };
    outsider->character->position             = { 2.0, 0.0, 0.0, 0.0 };
    peer->zoneId                              = player->zoneId;
    peer->character->currentContentInstanceId = character.currentContentInstanceId;
    peer->character->position                 = { 1.0, 0.0, 0.0, 0.0 };
    // An allied battle NPC listed in the party is not a player member.
    constexpr std::uint32_t alliedNpcId = 0x40001010U;
    {
        auto& ally  = runtime.Mobs().GetOrCreate(alliedNpcId);
        ally.zoneId = player->zoneId;
        ally.hp = ally.hpMax = 1000U;
        ally.allegiance      = kPlayerTargetingAllegiance;
        ally.position        = { 0.5, 0.0, 0.0, 0.0 };
    }
    player->currentParty = MapPartyState{ 1U,
                                          player->ActorId(),
                                          { player->ActorId(),
                                            alliedNpcId,
                                            peer->ActorId(),
                                            distant->ActorId(),
                                            edgeIn->ActorId(),
                                            edgeOut->ActorId(),
                                            downed->ActorId() } };
    for (auto* member : { peer, distant, edgeIn, edgeOut, downed })
    {
        member->currentParty = player->currentParty;
    }
    runtime.Commands() = LoadCommandAcquisition();
    CHECK(IsAdditionalAction(character, runtime.Commands(), rampart) == crossClass);
    double rampartRange = 0.0;
    for (const auto& ability : LoadAbilitiesList())
    {
        auto spec = ability.battle;
        LoadBattleCommandAoeOverride(host, spec);
        if (ability.id == rampart)
        {
            rampartRange = static_cast<double>(spec.aoeRange);
        }
        if (ability.id == rampart && mode == Mode::HandOverride)
        {
            // Exercise each affected holder independently of trait-based area selection.
            spec.aoeType     = 1U;
            spec.mainTarget  = 0U;
            spec.validTarget = kValidTargetSelf | kValidTargetParty;
        }
        REQUIRE(runtime.BattleCommands().Register(ability.id, spec));
    }
    for (auto* member : { player, peer, distant, outsider, edgeIn, edgeOut, downed })
    {
        const auto login = PlanLoginZoneIn(*member, zones);
        REQUIRE(login.Succeeded());
        REQUIRE(runtime.Players().AddOrMovePlayer(*member, login).Succeeded());
    }
    // The area reaches a body whose surface is inside the row's range.
    REQUIRE(rampartRange > 0.0);
    const double edgeRadius             = bahamut::map::battle::BodyRadius(*edgeIn);
    edgeIn->character->position         = { rampartRange + edgeRadius - 0.05, 0.0, 0.0, 0.0 };
    edgeOut->character->position        = { rampartRange + bahamut::map::battle::BodyRadius(*edgeOut) + 0.05, 0.0, 0.0, 0.0 };
    downed->character->position         = { 1.5, 0.0, 0.0, 0.0 };
    downed->character->parameters.hp    = 0U;
    constexpr std::uint32_t firstId     = 0x40001001U;
    constexpr std::uint32_t secondId    = 0x40001002U;
    constexpr std::uint32_t untouchedId = 0x40001003U;
    for (const auto mobId : { firstId, secondId, untouchedId })
    {
        auto& mob  = runtime.Mobs().GetOrCreate(mobId);
        mob.zoneId = player->zoneId;
        mob.hp = mob.hpMax = 100000U;
        mob.isHostile      = true;
        mob.currentAIState = MobAIState::Engaged;
    }
    auto& first  = runtime.Mobs().GetOrCreate(firstId);
    auto& second = runtime.Mobs().GetOrCreate(secondId);
    first.enmity.AddEnmity(player->ActorId(), 100.0);
    first.enmity.AddEnmity(peer->ActorId(), 100.0);
    second.enmity.AddEnmity(peer->ActorId(), 100.0);
    if (medicated)
    {
        const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                        std::chrono::system_clock::now().time_since_epoch())
                                                        .count());
        player->statusEffects.Add(StatusEffect::FromCharacterRow({ 223087U, 60U, 100U, 0U, 1U, 0U }, now));
    }
    REQUIRE(runtime.ProcessCommandRequest(player->sessionId, rampart, player->ActorId(), 20000U).Succeeded());
    const auto completed = runtime.TickBattleCommandsAt(player->sessionId, 22000U);
    REQUIRE(completed.Succeeded());
    const double enmity = 190.0 * (medicated ? 2.0 : 1.0);
    CHECK(first.enmity.EnmityForEntity(player->ActorId()).value() == 100.0 + (circle ? 2.0 : 1.0) * enmity);
    CHECK(first.enmity.EnmityForEntity(peer->ActorId()).value() == 100.0);
    CHECK(second.enmity.EnmityForEntity(player->ActorId()).value_or(0.0) == (circle ? enmity : 0.0));
    CHECK(second.enmity.EnmityForEntity(peer->ActorId()).value() == 100.0);
    CHECK(runtime.Mobs().Get(untouchedId)->enmity.Size() == 0U);
    const auto holdsRampart = [](const MapSession* member)
    {
        return member->statusEffects.Has(
            ToEffectId(static_cast<std::uint32_t>(bahamut::StatusEffect::Rampart) - kCharacterStatusEffectIdBase));
    };
    CHECK(holdsRampart(player));
    CHECK(holdsRampart(peer) == circle);
    CHECK_FALSE(holdsRampart(distant));
    CHECK(holdsRampart(edgeIn) == circle);
    CHECK_FALSE(holdsRampart(edgeOut));
    CHECK_FALSE(holdsRampart(downed));
    // The hand override is a bare circle with no party filter.
    CHECK(holdsRampart(outsider) == (mode == Mode::HandOverride));
    if (mode != Mode::HandOverride)
    {
        CHECK_FALSE(runtime.Mobs().Get(alliedNpcId)->statusEffects.Has(ToEffectId(static_cast<std::uint32_t>(bahamut::StatusEffect::Rampart) - kCharacterStatusEffectIdBase)));
    }
}

namespace
{

// Production login, catalog and Lua registration for a lone player who owns one
// enmity-cut ability. The caller supplies the class, job and ability id.
bahamut::map::MapSession* PrepareEnmityCutCaster(
    RealLuaActionRuntime& application, const std::uint8_t classId, const std::uint8_t jobId, const std::uint32_t commandId)
{
    using namespace bahamut::map;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    auto& character                     = *player->character;
    character.parameters.mainSkill      = bahamut::ClassIdFromValue(classId);
    character.parameters.mainSkillLevel = 50U;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassIdFromValue(classId), 50U));
    character.currentJob    = bahamut::ClassIdFromValue(jobId);
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
    character.acquiredCommands                           = { commandId };
    character.hotbar.classId                             = bahamut::ClassIdFromValue(classId);
    character.hotbar.entries                             = { { 0U, commandId, 0U } };
    player->statusEffects.RemoveAll();
    runtime.Commands() = LoadCommandAcquisition();
    for (const auto& ability : LoadAbilitiesList())
    {
        auto spec = ability.battle;
        LoadBattleCommandAoeOverride(host, spec);
        REQUIRE(runtime.BattleCommands().Register(ability.id, spec));
    }
    const auto login = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
    return player;
}

// A hostile mob in the caster's scope. A zero enmity leaves the list without the caster.
bahamut::map::MobState& AddEnmityCutMob(
    bahamut::map::MapRuntime& runtime, const bahamut::map::MapSession& player, const std::uint32_t mobId, const double casterEnmity)
{
    auto& mob  = runtime.Mobs().GetOrCreate(mobId);
    mob.zoneId = player.zoneId;
    mob.hp = mob.hpMax = 100000U;
    mob.isHostile      = true;
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    if (casterEnmity > 0.0)
    {
        mob.enmity.AddEnmity(player.ActorId(), casterEnmity);
    }
    return mob;
}

} // namespace

TEST_CASE("real Chameleon cuts the caster enmity on every tracking mob without moving", "[map][lua][abilities][enmity][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t chameleon = 27223U;
    RealLuaActionRuntime    application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    auto*                   player                       = PrepareEnmityCutCaster(application, static_cast<std::uint8_t>(bahamut::ClassId::Arc), 0U, chameleon);
    const CharacterPosition start{ 12.0, 0.0, 7.0, 1.0 };
    player->character->position = start;

    constexpr std::uint32_t otherActorId = 0x40001F00U;
    // The cut is a flat 840 per mob, so a large list drops by the same amount as a small one.
    auto& large = AddEnmityCutMob(runtime, *player, 0x40001001U, 5000.0);
    large.enmity.AddEnmity(otherActorId, 300.0);
    auto& small = AddEnmityCutMob(runtime, *player, 0x40001002U, 500.0);
    auto& exact = AddEnmityCutMob(runtime, *player, 0x40001003U, 840.0);
    // Controls: no list entry, a dead mob and a mob in another zone keep their lists.
    auto& untracking = AddEnmityCutMob(runtime, *player, 0x40001004U, 0.0);
    auto& dead       = AddEnmityCutMob(runtime, *player, 0x40001005U, 2000.0);
    dead.hp          = 0U;
    auto& elsewhere  = AddEnmityCutMob(runtime, *player, 0x40001006U, 2000.0);
    elsewhere.zoneId += 1U;

    REQUIRE(runtime.ProcessCommandRequest(player->sessionId, chameleon, player->ActorId(), 1000U).Succeeded());
    const auto completed = runtime.TickBattleCommandsAt(player->sessionId, 10000U);
    REQUIRE(completed.Succeeded());
    REQUIRE(player->battleCommandReadyAt.contains(chameleon));

    CHECK(large.enmity.EnmityForEntity(player->ActorId()) == 4160.0);
    CHECK(large.enmity.EnmityForEntity(otherActorId) == 300.0);
    CHECK(small.enmity.EnmityForEntity(player->ActorId()) == 0.0);
    CHECK(exact.enmity.EnmityForEntity(player->ActorId()) == 0.0);
    CHECK_FALSE(untracking.enmity.EnmityForEntity(player->ActorId()).has_value());
    CHECK(dead.enmity.EnmityForEntity(player->ActorId()) == 2000.0);
    CHECK(elsewhere.enmity.EnmityForEntity(player->ActorId()) == 2000.0);
    CHECK(player->character->position.x == start.x);
    CHECK(player->character->position.z == start.z);
    for (const auto& packet : completed.clientSends)
    {
        CHECK_FALSE(HasOpcode(packet, bahamut::protocol::MapServerOpcode::MoveActorToPosition));
    }
}

TEST_CASE("real Elusive Jump cuts enmity and jumps straight back on supported ground", "[map][lua][abilities][enmity][movement][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t elusiveJump = 27267U;
    RealLuaActionRuntime    application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    auto* player                                         = PrepareEnmityCutCaster(application, static_cast<std::uint8_t>(bahamut::ClassId::Lnc), static_cast<std::uint8_t>(bahamut::ClassId::Drg), elusiveJump);
    // Rotation pi/2 faces +x, so the jump lands on -x at the same z and height.
    const CharacterPosition start{ 20.0, 0.0, 5.0, std::numbers::pi * 0.5 };
    player->character->position = start;

    auto& tracking   = AddEnmityCutMob(runtime, *player, 0x40001001U, 2000.0);
    auto& untracking = AddEnmityCutMob(runtime, *player, 0x40001002U, 0.0);

    REQUIRE(runtime.ProcessCommandRequest(player->sessionId, elusiveJump, player->ActorId(), 1000U).Succeeded());
    const auto completed = runtime.TickBattleCommandsAt(player->sessionId, 10000U);
    REQUIRE(completed.Succeeded());
    REQUIRE(player->battleCommandReadyAt.contains(elusiveJump));

    CHECK(tracking.enmity.EnmityForEntity(player->ActorId()) == 1160.0);
    CHECK_FALSE(untracking.enmity.EnmityForEntity(player->ActorId()).has_value());
    // No measured distance exists, so 10 yalms is the chosen estimate.
    CHECK(player->character->position.x == Catch::Approx(10.0));
    CHECK(player->character->position.y == Catch::Approx(0.0));
    CHECK(player->character->position.z == Catch::Approx(5.0));
    CHECK(player->character->position.rotation == Catch::Approx(start.rotation));
    const auto moved = std::find_if(completed.clientSends.begin(), completed.clientSends.end(), [](const auto& packet)
                                    {
                                        return HasOpcode(packet, bahamut::protocol::MapServerOpcode::MoveActorToPosition);
                                    });
    REQUIRE(moved != completed.clientSends.end());
    CHECK(moved->header.targetId == player->sessionId);
}

TEST_CASE("real Elusive Jump stops short of an object behind the caster and still cuts enmity", "[map][lua][abilities][enmity][movement][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t elusiveJump = 27267U;
    RealLuaActionRuntime    application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    auto* player                                         = PrepareEnmityCutCaster(application, static_cast<std::uint8_t>(bahamut::ClassId::Lnc), static_cast<std::uint8_t>(bahamut::ClassId::Drg), elusiveJump);
    player->character->position                          = { 20.0, 0.0, 5.0, std::numbers::pi * 0.5 };
    BattleObjectCollision pillar;
    pillar.id       = 1U;
    pillar.uniqueId = "pillar";
    pillar.zoneId   = player->zoneId;
    pillar.position = { 14.0, 0.0, 5.0, 0.0 };
    pillar.radius   = 1.0;
    pillar.height   = 4.0;
    pillar.enabled  = true;
    runtime.SetBattleObjectCollisions({ pillar });
    auto& tracking = AddEnmityCutMob(runtime, *player, 0x40001001U, 2000.0);

    REQUIRE(runtime.ProcessCommandRequest(player->sessionId, elusiveJump, player->ActorId(), 1000U).Succeeded());
    REQUIRE(runtime.TickBattleCommandsAt(player->sessionId, 10000U).Succeeded());

    CHECK(tracking.enmity.EnmityForEntity(player->ActorId()) == 1160.0);
    // The pillar's near edge is x = 15; the shared endpoint rule keeps a small inset.
    CHECK(player->character->position.x > 15.0);
    CHECK(player->character->position.x < 20.0);
    CHECK(player->character->position.z == Catch::Approx(5.0));
}

TEST_CASE("real Elusive Jump resolves a party participant's area through its owner", "[map][lua][abilities][enmity][movement][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t elusiveJump = 27267U;
    // A finished owner area is no longer the participant's ground, so the jump is skipped.
    const bool finished = GENERATE(false, true);
    CAPTURE(finished);
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    PrepareEnmityCutCaster(application, static_cast<std::uint8_t>(bahamut::ClassId::Lnc), static_cast<std::uint8_t>(bahamut::ClassId::Drg), elusiveJump);

    auto ownerCharacter = *seed.character;
    ownerCharacter.id   = 0x200U;
    ownerCharacter.name = "Elusive Jump Owner";
    dbInterface.db.AddCharacter(ownerCharacter);
    REQUIRE(runtime.ProcessSessionBegin({ ownerCharacter.id, true }).Succeeded());
    auto* owner  = runtime.Sessions().GetSession(ownerCharacter.id);
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(owner != nullptr);
    REQUIRE(player != nullptr);

    // The owner holds the area; the participant has no contentAreas of its own.
    MapContentAreaState area;
    area.contentAreaId               = 9U;
    area.ownerSessionId              = owner->sessionId;
    area.areaName                    = "PrivateAreaMasterTest";
    area.privateAreaType             = 1U;
    area.directorActorId             = 0x123U;
    area.isFinished                  = finished;
    area.battleMovementBoundary.kind = BattleBoundaryKind::Circle;
    area.battleMovementBoundary.x    = 20.0;
    area.battleMovementBoundary.z    = 5.0;
    area.battleMovementBoundary.a    = 6.0;
    area.participants.push_back({ player->sessionId, player->registrationGeneration });
    owner->RegisterContentArea(area);
    owner->contentAreas.push_back(area);
    player->contentParticipation = MapContentParticipation{
        owner->sessionId, owner->registrationGeneration, area.contentAreaId, area.registrationGeneration, area.directorActorId
    };
    REQUIRE(player->contentAreas.empty());
    auto& character                    = *player->character;
    character.currentPrivateArea       = area.areaName;
    character.currentPrivateAreaType   = area.privateAreaType;
    character.currentContentInstanceId = ContentInstanceIdOf(area);
    const CharacterPosition start{ 20.0, 0.0, 5.0, std::numbers::pi * 0.5 };
    character.position = start;

    auto& tracking               = AddEnmityCutMob(runtime, *player, 0x40001001U, 2000.0);
    tracking.owningSessionId     = owner->sessionId;
    tracking.owningContentAreaId = area.contentAreaId;

    REQUIRE(runtime.ProcessCommandRequest(player->sessionId, elusiveJump, player->ActorId(), 1000U).Succeeded());
    const auto completed = runtime.TickBattleCommandsAt(player->sessionId, 10000U);
    REQUIRE(completed.Succeeded());
    REQUIRE(player->battleCommandReadyAt.contains(elusiveJump));

    const auto moved = std::find_if(completed.clientSends.begin(), completed.clientSends.end(), [](const auto& packet)
                                    {
                                        return HasOpcode(packet, bahamut::protocol::MapServerOpcode::MoveActorToPosition);
                                    });
    if (finished)
    {
        CHECK(moved == completed.clientSends.end());
        CHECK(character.position.x == start.x);
        return;
    }
    REQUIRE(moved != completed.clientSends.end());
    CHECK(moved->header.targetId == player->sessionId);
    CHECK(tracking.enmity.EnmityForEntity(player->ActorId()) == 1160.0);
    // The 10 yalm jump is clipped to the owner area's circle (radius 6, 0.1 inset).
    CHECK(character.position.x > 14.0);
    CHECK(character.position.x < 14.2);
    CHECK(character.position.z == Catch::Approx(5.0));
}

TEST_CASE("real Flash circles the target with Enhanced Flash II and blinds with Enhanced Flash", "[map][lua][abilities][enmity][action-runtime]")
{
    using namespace bahamut::map;
    constexpr auto flash = static_cast<std::uint32_t>(bahamut::Action::Flash);
    enum class Blind
    {
        NoTrait,
        Lands,
        Resisted,
        Missed,
    };
    const bool  circle = GENERATE(false, true);
    const Blind blind  = GENERATE(Blind::NoTrait, Blind::Lands, Blind::Resisted, Blind::Missed);
    // Enhanced Flash is Gladiator level 28 and Enhanced Flash II level 48, both held by class
    // and level. Each row sits on the threshold it exercises; a circle always carries the Blind.
    const bool plainRow = blind != Blind::NoTrait || !circle;
    if (!plainRow)
    {
        SUCCEED("a Gladiator holding Enhanced Flash II also holds Enhanced Flash");
        return;
    }
    const std::uint16_t level = circle ? 48U : blind == Blind::NoTrait ? 27U
                                                                       : 47U;
    CAPTURE(circle, static_cast<int>(blind), level);
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    auto& character                     = *player->character;
    character.parameters.mainSkill      = bahamut::ClassId::Gla;
    character.parameters.mainSkillLevel = level;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Gla, level));
    character.currentJob    = bahamut::kNoClassId;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
    character.position                                   = {};
    character.acquiredCommands                           = { flash };
    character.hotbar.classId                             = bahamut::ClassId::Gla;
    character.hotbar.entries                             = { { 0U, flash, 0U } };
    player->statusEffects.RemoveAll();
    runtime.Commands() = LoadCommandAcquisition();
    double flashRange  = 0.0;
    for (const auto& ability : LoadAbilitiesList())
    {
        if (ability.id == flash)
        {
            flashRange = static_cast<double>(ability.battle.aoeRange);
        }
        auto spec = ability.battle;
        LoadBattleCommandAoeOverride(host, spec);
        REQUIRE(runtime.BattleCommands().Register(ability.id, std::move(spec)));
    }
    const auto login = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
    // The circle is centered on the target: the near mob is 5 from the target
    // and the far mob 12, against the row's 8.
    REQUIRE(flashRange == 8.0);
    constexpr std::uint32_t primaryId = 0x40001001U;
    constexpr std::uint32_t nearId    = 0x40001002U;
    constexpr std::uint32_t farId     = 0x40001003U;
    const std::array        placements{ std::pair{ primaryId, CharacterPosition{ 3.0, 0.0, 0.0, 0.0 } },
                                        std::pair{ nearId, CharacterPosition{ 3.0, 0.0, 5.0, 0.0 } },
                                        std::pair{ farId, CharacterPosition{ 3.0, 0.0, 12.0, 0.0 } } };
    for (const auto& [mobId, position] : placements)
    {
        auto& mob  = runtime.Mobs().GetOrCreate(mobId);
        mob.zoneId = player->zoneId;
        mob.hp = mob.hpMax = 100000U;
        // One level above the caster leaves the Blind chance below 1.
        mob.level          = level + 1U;
        mob.evasion        = 0U;
        mob.position       = position;
        mob.homePosition   = position;
        mob.isHostile      = true;
        mob.noExperience   = true;
        mob.currentAIState = MobAIState::Engaged;
    }
    // Each dispatch draws the hit roll, then the Blind chance: the hit always
    // lands and the chance draw either lands or resists.
    player->accuracy = 1000U;
    sol::state_view state(host.RawState());
    // flashDraws counts every draw: one hit roll per mob, plus one Blind chance
    // draw per mob that was hit.
    state.script(blind == Blind::Resisted
                     ? "flashDraws = 0; math.random = function() flashDraws = flashDraws + 1; return flashDraws % 2 == 1 and 0.0 or 0.999 end"
                     : (blind == Blind::Missed ? "flashDraws = 0; math.random = function() flashDraws = flashDraws + 1; return 0.9999 end"
                                               : "flashDraws = 0; math.random = function() flashDraws = flashDraws + 1; return 0.0 end"));
    REQUIRE(runtime.ProcessCommandRequest(player->sessionId, flash, primaryId, 20000U).Succeeded());
    // The queue-time origin snapshot follows the effective circle on the target.
    const auto& queued = player->activeBattleCommand.CurrentRequest();
    CHECK(queued.hasAoeOrigin == circle);
    if (circle)
    {
        CHECK(queued.aoeOriginX == 3.0);
        CHECK(queued.aoeOriginZ == 0.0);
    }
    const auto completed = runtime.TickBattleCommandsAt(player->sessionId, 22000U);
    REQUIRE(completed.Succeeded());
    const double enmity    = 380.0;
    const auto   enmityFor = [&](std::uint32_t mobId)
    {
        return runtime.Mobs().Get(mobId)->enmity.EnmityForEntity(player->ActorId()).value_or(0.0);
    };
    CHECK(enmityFor(primaryId) == enmity);
    CHECK(enmityFor(nearId) == (circle ? enmity : 0.0));
    CHECK(enmityFor(farId) == 0.0);
    const auto blinded = [&](std::uint32_t mobId) -> const StatusEffect*
    {
        return runtime.Mobs().Get(mobId)->statusEffects.Get(ToEffectId(static_cast<std::uint32_t>(bahamut::StatusEffect::Blind) - kCharacterStatusEffectIdBase));
    };
    const bool lands = blind == Blind::Lands;
    // A landed Blind shows the status row; a miss or resist shows the miss text.
    const auto rows = ReadCommandResultRows(completed.clientSends);
    for (const std::uint32_t mobId : { primaryId, nearId })
    {
        if (blind == Blind::NoTrait)
        {
            CHECK(std::none_of(rows.begin(), rows.end(), [&](const auto& r)
                               {
                                   return r.commandId == flash && r.targetActorId == mobId;
                               }));
            continue;
        }
        const auto row = std::find_if(rows.begin(), rows.end(), [&](const auto& r)
                                      {
                                          return r.commandId == flash && r.targetActorId == mobId;
                                      });
        if (mobId == nearId && !circle)
        {
            CHECK(row == rows.end());
            continue;
        }
        REQUIRE(row != rows.end());
        CHECK(std::count_if(rows.begin(), rows.end(), [&](const auto& r)
                            {
                                return r.commandId == flash && r.targetActorId == mobId;
                            }) == 1);
        CHECK(row->amount == 0U);
        CHECK(row->hitNum == 1U);
        // The landed row carries the hit direction (Left 8 for the primary, Rear 4 for the near mob).
        CHECK(row->param == (mobId == primaryId ? 8U : 4U));
        CHECK(row->textId == (lands ? 30101U : 30311U));
        CHECK(row->effectId == (lands ? 536870912U + static_cast<std::uint32_t>(bahamut::StatusEffect::Blind) : 0x08000000U));
    }
    if (blind != Blind::NoTrait)
    {
        const int dispatched = circle ? 2 : 1;
        // A missed hit roll never reaches the Blind chance.
        CHECK(state["flashDraws"].get<int>() == (blind == Blind::Missed ? dispatched : 2 * dispatched));
    }
    CHECK((blinded(primaryId) != nullptr) == lands);
    CHECK((blinded(nearId) != nullptr) == (lands && circle));
    CHECK(blinded(farId) == nullptr);
    if (lands)
    {
        // Catalog row 27145 carries a 10 s Blind.
        CHECK(blinded(primaryId)->durationMs == 10000U);
    }
}

TEST_CASE("real Quick Nock converts its cone to the primary target on a combo", "[map][lua][weaponskills][action-runtime]")
{
    using namespace bahamut::map;
    constexpr auto heavyShot = static_cast<std::uint32_t>(bahamut::Action::HeavyShot);
    constexpr auto quickNock = static_cast<std::uint32_t>(bahamut::Action::QuickNock);
    const bool     combo     = GENERATE(false, true);
    // What changes between queueing and resolving: nothing, the combo window
    // lapsing, or the caster turning away and stepping back.
    enum class Between
    {
        Nothing,
        ComboExpires,
        CasterTurns,
    };
    const Between between = GENERATE(Between::Nothing, Between::ComboExpires, Between::CasterTurns);
    CAPTURE(combo, static_cast<int>(between));
    if (between == Between::ComboExpires && !combo)
    {
        SUCCEED("no combo to expire");
        return;
    }
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime                                         lua(host);
    SeededMapRuntime                                          runtime(zones, lua);
    auto                                                      losses = LoadStatusEffectCatalog();
    REQUIRE(losses.Succeeded());
    runtime.SetStatusEffectCatalog(std::move(losses.catalog));
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    auto& character                     = *player->character;
    character.parameters.mainSkill      = bahamut::ClassId::Arc;
    character.parameters.mainSkillLevel = 50U;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Arc, 50U));
    character.currentJob    = bahamut::kNoClassId;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.parameters.tp                              = 3000U;
    character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
    // Facing +x, as the other weaponskill cases do.
    character.position         = { 0.0, 0.0, 0.0, std::numbers::pi / 2.0 };
    character.acquiredCommands = { heavyShot, quickNock };
    character.hotbar.classId   = bahamut::ClassId::Arc;
    character.hotbar.entries   = { { 0U, heavyShot, 0U }, { 1U, quickNock, 0U } };
    player->statusEffects.RemoveAll();
    runtime.Commands() = LoadCommandAcquisition();
    for (const auto& skill : LoadWeaponSkillsList())
    {
        auto spec = skill.battle;
        LoadBattleCommandAoeOverride(host, spec);
        REQUIRE(runtime.BattleCommands().Register(skill.id, std::move(spec)));
    }
    const auto login = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
    player->accuracy          = 1000U;
    player->criticalHitRating = 0U;
    player->actorModifiers.clear();
    sol::state_view state(host.RawState());
    state.script("math.random = function() return 0.5 end");
    constexpr std::uint32_t primaryId = 0x40001001U;
    constexpr std::uint32_t coneId    = 0x40001002U;
    constexpr std::uint32_t behindId  = 0x40001003U;
    const std::array        placements{ std::pair{ primaryId, CharacterPosition{ 4.0, 0.0, 0.0, 0.0 } },
                                        std::pair{ coneId, CharacterPosition{ 5.0, 0.0, 1.0, 0.0 } },
                                        std::pair{ behindId, CharacterPosition{ -4.0, 0.0, 0.0, 0.0 } } };
    for (const auto& [mobId, position] : placements)
    {
        auto& mob  = runtime.Mobs().GetOrCreate(mobId);
        mob.zoneId = player->zoneId;
        mob.hp = mob.hpMax     = 100000U;
        mob.level              = 50U;
        mob.evasion            = 0U;
        mob.criticalHitEvasion = 0U;
        mob.position           = position;
        mob.homePosition       = position;
        mob.isHostile          = true;
        mob.noExperience       = true;
        mob.currentAIState     = MobAIState::Engaged;
    }
    if (combo)
    {
        // Heavy Shot needs a drawn bow and ammunition; seed the chain it would leave.
        constexpr auto kCombo = static_cast<std::uint32_t>(bahamut::StatusEffect::Combo);
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kCombo, 1U, 0U, 12U, 0U).Succeeded());
        player->lastBattleCommandId   = heavyShot;
        player->lastBattleCommandAtMs = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    }
    const auto before = std::array{ runtime.Mobs().Get(primaryId)->hp, runtime.Mobs().Get(coneId)->hp, runtime.Mobs().Get(behindId)->hp };
    // Hold resolution across combo expiry through the weapon-draw gate.
    if (between == Between::ComboExpires)
    {
        player->activeBattleCommand.SetWeaponDrawReadyAt(31000U);
    }
    REQUIRE(runtime.ProcessCommandRequest(player->sessionId, quickNock, primaryId, 30000U).Succeeded());
    CHECK(player->activeBattleCommand.CurrentRequest().isCombo == combo);
    // The combo fans out to one target, so it queues no cone origin.
    CHECK(player->activeBattleCommand.CurrentRequest().hasAoeOrigin == !combo);
    // The shape is fixed at queue time: neither a lapsed combo nor a moved
    // caster changes which targets the queued command fans out to.
    if (between == Between::ComboExpires)
    {
        player->lastBattleCommandAtMs = 0U;
        const auto waiting            = runtime.TickBattleCommandsAt(player->sessionId, 30500U);
        REQUIRE(waiting.Succeeded());
        CHECK(runtime.Mobs().Get(primaryId)->hp == before[0]);
    }
    else if (between == Between::CasterTurns)
    {
        character.position = { -1.0, 0.0, 0.0, -std::numbers::pi / 2.0 };
    }
    const auto completed = runtime.TickBattleCommandsAt(player->sessionId, 32000U);
    REQUIRE(completed.Succeeded());
    const auto rows = ReadCommandResultRows(completed.clientSends);
    const auto hits = [&](std::uint32_t mobId)
    {
        return std::count_if(rows.begin(), rows.end(), [&](const auto& row)
                             {
                                 return row.commandId == quickNock && row.targetActorId == mobId && row.amount > 0U;
                             });
    };
    CHECK(runtime.Mobs().Get(primaryId)->hp < before[0]);
    CHECK((runtime.Mobs().Get(coneId)->hp < before[1]) == !combo);
    CHECK(runtime.Mobs().Get(behindId)->hp == before[2]);
    CHECK(hits(primaryId) == (combo ? 5 : 1));
    CHECK(hits(coneId) == (combo ? 0 : 1));
    CHECK(hits(behindId) == 0);
}

TEST_CASE("real Bloodletter leaves its combo bleed only at the end of the Archer chain", "[map][lua][weaponskills][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kPiercingArrow = 27233U;
    constexpr std::uint32_t kGloomArrow    = 27234U;
    constexpr std::uint32_t kBloodletter   = 27235U;
    constexpr std::uint32_t kPlainBleed    = 223241U;
    constexpr std::uint32_t kComboBleed    = 223127U;
    // Piercing Arrow opens the chain, Gloom Arrow continues it and Bloodletter ends it.
    const bool combo = GENERATE(false, true);
    CAPTURE(combo);
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime                                         lua(host);
    SeededMapRuntime                                          runtime(zones, lua);
    auto                                                      losses = LoadStatusEffectCatalog();
    REQUIRE(losses.Succeeded());
    runtime.SetStatusEffectCatalog(std::move(losses.catalog));
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    auto& character                     = *player->character;
    character.parameters.mainSkill      = bahamut::ClassId::Arc;
    character.parameters.mainSkillLevel = 50U;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Arc, 50U));
    character.currentJob    = bahamut::kNoClassId;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
    // Facing +x, as the other weaponskill cases do.
    character.position         = { 0.0, 0.0, 0.0, std::numbers::pi / 2.0 };
    character.acquiredCommands = { kPiercingArrow, kGloomArrow, kBloodletter };
    character.hotbar.classId   = bahamut::ClassId::Arc;
    character.hotbar.entries   = { { 0U, kPiercingArrow, 0U }, { 1U, kGloomArrow, 0U }, { 2U, kBloodletter, 0U } };
    player->statusEffects.RemoveAll();
    runtime.Commands() = LoadCommandAcquisition();
    for (const auto& skill : LoadWeaponSkillsList())
    {
        auto spec = skill.battle;
        LoadBattleCommandAoeOverride(host, spec);
        REQUIRE(runtime.BattleCommands().Register(skill.id, std::move(spec)));
    }
    const auto login = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
    player->accuracy          = 1000U;
    player->criticalHitRating = 0U;
    player->actorModifiers.clear();
    sol::state_view state(host.RawState());
    state.script("math.random = function() return 0.5 end");
    constexpr std::uint32_t targetId = 0x40001001U;
    {
        auto& mob  = runtime.Mobs().GetOrCreate(targetId);
        mob.zoneId = player->zoneId;
        mob.hp = mob.hpMax     = 100000U;
        mob.level              = 50U;
        mob.evasion            = 0U;
        mob.criticalHitEvasion = 0U;
        mob.position           = { 4.0, 0.0, 0.0, 0.0 };
        mob.homePosition       = mob.position;
        mob.isHostile          = true;
        mob.noExperience       = true;
        mob.currentAIState     = MobAIState::Engaged;
    }
    const auto held = [&](std::uint32_t statusId)
    {
        return runtime.Mobs().Get(targetId)->statusEffects.Get(ToEffectId(statusId - kCharacterStatusEffectIdBase)) != nullptr;
    };
    std::uint64_t clockMs = 30000U;
    const auto    use     = [&](std::uint32_t commandId, bool expectCombo)
    {
        CAPTURE(commandId);
        character.parameters.tp = 3000U;
        const auto hpBefore     = runtime.Mobs().Get(targetId)->hp;
        REQUIRE(runtime.ProcessCommandRequest(player->sessionId, static_cast<std::uint16_t>(commandId), targetId, clockMs).Succeeded());
        CHECK(player->activeBattleCommand.CurrentRequest().isCombo == expectCombo);
        const auto completed = runtime.TickBattleCommandsAt(player->sessionId, clockMs + 2000U);
        REQUIRE(completed.Succeeded());
        CHECK(runtime.Mobs().Get(targetId)->hp < hpBefore);
        CHECK(player->lastBattleCommandId == commandId);
        clockMs += 30000U;
    };
    if (combo)
    {
        use(kPiercingArrow, false);
        use(kGloomArrow, true);
        CHECK_FALSE(held(kPlainBleed));
        CHECK_FALSE(held(kComboBleed));
    }
    use(kBloodletter, combo);
    CHECK(held(kComboBleed) == combo);
    CHECK(held(kPlainBleed) == !combo);
}

TEST_CASE("real Enhanced Rampart reaches members around the caster's live position", "[map][lua][abilities][action-runtime]")
{
    using namespace bahamut::map;
    constexpr auto          rampart          = static_cast<std::uint32_t>(bahamut::Action::Rampart);
    constexpr std::uint32_t kEnhancedRampart = 27163U;
    auto                    seed             = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    auto farCharacter = *seed.character;
    farCharacter.id   = 0x201U;
    farCharacter.name = "Rampart Far";
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    dbInterface.db.AddCharacter(farCharacter);
    auto                  zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime     lua(host);
    SeededMapRuntime      runtime(zones, lua);
    auto                  losses = LoadStatusEffectCatalog();
    REQUIRE(losses.Succeeded());
    runtime.SetStatusEffectCatalog(std::move(losses.catalog));
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    REQUIRE(runtime.ProcessSessionBegin({ farCharacter.id, true }).Succeeded());
    auto* player  = runtime.Sessions().GetSession(seed.sessionId);
    auto* distant = runtime.Sessions().GetSession(farCharacter.id);
    REQUIRE(player != nullptr);
    REQUIRE(distant != nullptr);
    auto& character                     = *player->character;
    character.parameters.mainSkill      = bahamut::ClassId::Gla;
    character.parameters.mainSkillLevel = 50U;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Gla, 50U));
    character.currentJob    = bahamut::kNoClassId;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
    character.position                                   = {};
    character.acquiredCommands                           = { rampart, kEnhancedRampart };
    character.hotbar.classId                             = bahamut::ClassId::Gla;
    character.hotbar.entries                             = { { 0U, rampart, 0U } };
    player->statusEffects.RemoveAll();
    distant->statusEffects.RemoveAll();
    distant->character->statusEffects.clear();
    distant->character->parameters.hp = distant->character->parameters.hpMax = 1000U;
    distant->zoneId                                                          = player->zoneId;
    distant->character->currentContentInstanceId                             = character.currentContentInstanceId;
    distant->character->position                                             = { 20.0, 0.0, 0.0, 0.0 };
    player->currentParty                                                     = MapPartyState{ 1U, player->ActorId(), { player->ActorId(), distant->ActorId() } };
    distant->currentParty                                                    = player->currentParty;
    runtime.Commands()                                                       = LoadCommandAcquisition();
    double range                                                             = 0.0;
    for (const auto& ability : LoadAbilitiesList())
    {
        if (ability.id == rampart)
        {
            range = static_cast<double>(ability.battle.aoeRange);
        }
        auto spec = ability.battle;
        LoadBattleCommandAoeOverride(host, spec);
        REQUIRE(runtime.BattleCommands().Register(ability.id, std::move(spec)));
    }
    for (auto* member : { player, distant })
    {
        const auto login = PlanLoginZoneIn(*member, zones);
        REQUIRE(login.Succeeded());
        REQUIRE(runtime.Players().AddOrMovePlayer(*member, login).Succeeded());
    }
    REQUIRE(range > 0.0);
    REQUIRE(range < 20.0);
    REQUIRE(runtime.ProcessCommandRequest(player->sessionId, rampart, player->ActorId(), 20000U).Succeeded());
    // Rampart is caster-centered and instant: it reads no queue-time origin.
    CHECK_FALSE(player->activeBattleCommand.CurrentRequest().hasAoeOrigin);
    // Stepping next to the member brings it into the area.
    character.position = { 20.0 - range / 2.0, 0.0, 0.0, 0.0 };
    REQUIRE(runtime.TickBattleCommandsAt(player->sessionId, 22000U).Succeeded());
    CHECK(distant->statusEffects.Has(
        ToEffectId(static_cast<std::uint32_t>(bahamut::StatusEffect::Rampart) - kCharacterStatusEffectIdBase)));
}

namespace
{

// A caster and other players logged in beside it, with the real ability and
// spell catalogs, status catalog and Lua. Each case sets class, party and places.
struct PartyActionFixture
{
    explicit PartyActionFixture(const std::size_t otherCount)
    {
        using namespace bahamut::map;
        std::vector<std::uint32_t> otherIds;
        for (std::size_t index = 0U; index < otherCount; ++index)
        {
            auto other = *seed.character;
            other.id   = 0x201U + static_cast<std::uint32_t>(index);
            other.name = "Party Action " + std::to_string(index);
            dbInterface.db.AddCharacter(other);
            otherIds.push_back(other.id);
        }
        auto losses = LoadStatusEffectCatalog();
        REQUIRE(losses.Succeeded());
        runtime.SetStatusEffectCatalog(std::move(losses.catalog));
        REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
        for (const auto id : otherIds)
        {
            REQUIRE(runtime.ProcessSessionBegin({ id, true }).Succeeded());
        }
        caster = runtime.Sessions().GetSession(seed.sessionId);
        REQUIRE(caster != nullptr);
        for (const auto id : otherIds)
        {
            auto* other = runtime.Sessions().GetSession(id);
            REQUIRE(other != nullptr);
            others.push_back(other);
        }
        runtime.Commands() = LoadCommandAcquisition();
        for (const auto& ability : LoadAbilitiesList())
        {
            auto spec = ability.battle;
            LoadBattleCommandAoeOverride(host, spec);
            REQUIRE(runtime.BattleCommands().Register(ability.id, std::move(spec)));
        }
        for (const auto& spell : LoadSpellList())
        {
            auto spec = spell.battle;
            LoadBattleCommandAoeOverride(host, spec);
            REQUIRE(runtime.BattleCommands().Register(spell.id, std::move(spec)));
        }
        std::vector<MapSession*> everyone{ caster };
        everyone.insert(everyone.end(), others.begin(), others.end());
        for (auto* member : everyone)
        {
            auto& character = *member->character;
            member->statusEffects.RemoveAll();
            character.statusEffects.clear();
            character.parameters.hpMax         = 2000U;
            character.parameters.hp            = 100U;
            character.actorState               = bahamut::protocol::map::kSetActorStateActive;
            character.position                 = {};
            member->zoneId                     = caster->zoneId;
            character.currentContentInstanceId = caster->character->currentContentInstanceId;
            const auto login                   = PlanLoginZoneIn(*member, zones);
            REQUIRE(login.Succeeded());
            REQUIRE(runtime.Players().AddOrMovePlayer(*member, login).Succeeded());
        }
        sol::state_view state(host.RawState());
        state.script("math.random = function() return 0.5 end");
    }

    void Caster(const std::uint8_t classId, const std::uint8_t jobId, std::vector<std::uint32_t> commands)
    {
        auto& character                     = *caster->character;
        character.parameters.mainSkill      = bahamut::ClassIdFromValue(classId);
        character.parameters.mainSkillLevel = 50U;
        REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassIdFromValue(classId), 50U));
        character.currentJob    = bahamut::ClassIdFromValue(jobId);
        character.parameters.mp = character.parameters.mpMax = 1000U;
        character.parameters.tp                              = 3000U;
        character.hotbar.classId                             = bahamut::ClassIdFromValue(classId);
        character.hotbar.entries.clear();
        for (std::size_t slot = 0U; slot < commands.size(); ++slot)
        {
            character.hotbar.entries.push_back({ static_cast<std::uint16_t>(slot), commands[slot], 0U });
        }
        character.acquiredCommands = std::move(commands);
    }

    void Party(const std::initializer_list<bahamut::map::MapSession*> members)
    {
        bahamut::map::MapPartyState party{ 1U, caster->ActorId(), {} };
        for (auto* member : members)
        {
            party.memberActorIds.push_back(member->ActorId());
        }
        for (auto* member : members)
        {
            member->currentParty = party;
        }
    }

    void Place(bahamut::map::MapSession& member, const double x)
    {
        member.character->position = { x, 0.0, 0.0, 0.0 };
    }

    bahamut::map::MobState& AddMob(const std::uint32_t mobId, const double x, const bool hostile)
    {
        auto& mob        = runtime.Mobs().GetOrCreate(mobId);
        mob.zoneId       = caster->zoneId;
        mob.hp           = 1000U;
        mob.hpMax        = 2000U;
        mob.level        = 50U;
        mob.position     = { x, 0.0, 0.0, 0.0 };
        mob.homePosition = mob.position;
        mob.isHostile    = hostile;
        mob.noExperience = true;
        if (!hostile)
        {
            mob.allegiance = bahamut::map::kPlayerTargetingAllegiance;
        }
        return mob;
    }

    [[nodiscard]] static bool Holds(const bahamut::map::MapSession& member, const std::uint32_t statusId)
    {
        return member.statusEffects.Has(bahamut::map::ToEffectId(statusId - bahamut::map::kCharacterStatusEffectIdBase));
    }

    // Starts the command and resolves it once its cast and animation have run;
    // an ability animates for 2 s before it acts.
    bahamut::map::MapBattleCommandTickResult Use(const std::uint16_t commandId, const std::uint32_t targetId, const std::uint64_t now)
    {
        const auto started = runtime.ProcessCommandRequest(caster->sessionId, commandId, targetId, now);
        INFO(bahamut::map::ToString(started.error));
        REQUIRE(started.Succeeded());
        const auto spec = runtime.BattleCommands().Lookup(commandId);
        REQUIRE(spec.has_value());
        auto done = runtime.TickBattleCommandsAt(caster->sessionId, now + spec->castTimeMs * 2U + 3000U);
        INFO(bahamut::map::ToString(done.error));
        REQUIRE(done.Succeeded());
        // Only a command with a cost is guarded and finalizes; Battle Voice costs nothing.
        if (spec->mpCost != 0U || spec->tpCost != 0U)
        {
            REQUIRE(done.finalized);
        }
        return done;
    }

    // Member order preserves teardown dependencies.
    bahamut::map::MapSession                                  seed = SeedWithoutStatus();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface{ *seed.character };
    bahamut::map::ZoneRegistry                                zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host{ luaFixtures::ProjectScriptsRoot() };
    bahamut::map::LuaHostMapRuntime                           lua{ host };
    bahamut::map::SeededMapRuntime                            runtime{ zones, lua };
    bahamut::map::MapSession*                                 caster = nullptr;
    std::vector<bahamut::map::MapSession*>                    others;
};

constexpr std::uint32_t kStatusOnlyEffectBase = 0x20000000U;
constexpr std::uint16_t kStatusGainedText     = 30328U;

} // namespace

// Protect reaches the party only: one status row per member.
TEST_CASE("real Protect gives every member its status and one row each", "[map][lua][spells][party-actions][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kProtect       = 27351U;
    constexpr std::uint32_t kProtectStatus = 223239U; // Enhanced Protect at level 50 applies Protect II
    PartyActionFixture      f(3U);
    auto&                   member   = *f.others[0];
    auto&                   distant  = *f.others[1];
    auto&                   outsider = *f.others[2];
    f.Caster(static_cast<std::uint8_t>(bahamut::ClassId::Cnj), 0U, { kProtect });
    f.Party({ f.caster, &member, &distant });
    f.Place(member, 5.0);
    f.Place(distant, 25.0);
    f.Place(outsider, 5.0);
    const auto done = f.Use(kProtect, f.caster->ActorId(), 1000U);
    CHECK_FALSE(PartyActionFixture::Holds(outsider, kProtectStatus));
    CHECK(PartyActionFixture::Holds(*f.caster, kProtectStatus));
    CHECK(PartyActionFixture::Holds(member, kProtectStatus));
    CHECK_FALSE(PartyActionFixture::Holds(distant, kProtectStatus));
    const auto rows   = ReadCommandResultRows(done.clientSends);
    const auto status = [&](const std::uint32_t targetId)
    {
        return std::count_if(rows.begin(), rows.end(), [&](const auto& row)
                             {
                                 return row.commandId == kProtect && row.targetActorId == targetId &&
                                        row.effectId == (kStatusOnlyEffectBase | kProtectStatus) && row.textId == kStatusGainedText;
                             });
    };
    CHECK(status(f.caster->ActorId()) == 1);
    CHECK(status(member.ActorId()) == 1);
    CHECK(std::count_if(rows.begin(), rows.end(), [&](const auto& row)
                        {
                            return row.commandId == kProtect;
                        }) == 2);
}

// The status add preflight counts a same-batch removal as a freed slot.
TEST_CASE("Protect swaps with Protect II for a player at the status cap", "[map][lua][spells][party-actions][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kProtect     = 27351U;
    constexpr std::uint32_t kOldStatus   = 223129U;
    constexpr std::uint32_t kReplacement = 223239U; // Enhanced Protect at level 50 applies Protect II
    PartyActionFixture      f(0U);
    f.Caster(static_cast<std::uint8_t>(bahamut::ClassId::Cnj), 0U, { kProtect });
    const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                    std::chrono::system_clock::now().time_since_epoch())
                                                    .count());
    // Protect plus 19 plain buffs (no prevent flags, no scripts) fill the 20 status slots.
    const std::array<std::uint32_t, 19> fillers{ 223002U, 223175U, 223176U, 223177U, 223178U, 223179U, 223199U, 223253U, 230100U, 230101U, 230102U, 230103U, 230104U, 230107U, 230108U, 230109U, 230110U, 230111U, 230112U };
    std::vector<std::uint32_t>          held{ kOldStatus };
    held.insert(held.end(), fillers.begin(), fillers.end());
    for (const std::uint32_t statusId : held)
    {
        const CharacterStatusEffect row{ statusId, 600U, 10U, 0U, 1U, 0U };
        REQUIRE(f.caster->statusEffects.Add(StatusEffect::FromCharacterRow(row, now)) == AddResult::Applied);
        f.caster->character->statusEffects.push_back(row);
    }
    REQUIRE(f.caster->character->statusEffects.size() == 20U);
    f.Use(kProtect, f.caster->ActorId(), 1000U);
    CHECK(PartyActionFixture::Holds(*f.caster, kReplacement));
    CHECK_FALSE(PartyActionFixture::Holds(*f.caster, kOldStatus));
}

// A pending Protect medicine holds Protect II too, so the cast is refused before it removes the Protect.
TEST_CASE("Protect keeps the held Protect while its medicine is pending and Protect II is held", "[map][lua][spells][party-actions][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kProtect     = 27351U;
    constexpr std::uint32_t kOldStatus   = 223129U;
    constexpr std::uint32_t kReplacement = 223239U;
    PartyActionFixture      f(0U);
    f.Caster(static_cast<std::uint8_t>(bahamut::ClassId::Cnj), 0U, { kProtect });
    const auto                  now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                     std::chrono::system_clock::now().time_since_epoch())
                                                                     .count());
    const CharacterStatusEffect row{ kOldStatus, 600U, 10U, 0U, 1U, 0U };
    REQUIRE(f.caster->statusEffects.Add(StatusEffect::FromCharacterRow(row, now)) == AddResult::Applied);
    f.caster->character->statusEffects.push_back(row);
    f.caster->friendlyProtectMedicinePending  = true;
    f.caster->friendlyProtectMedicineStatusId = kOldStatus;
    REQUIRE(f.runtime.ProcessCommandRequest(f.caster->sessionId, kProtect, f.caster->ActorId(), 1000U).Succeeded());
    const auto spec = f.runtime.BattleCommands().Lookup(kProtect);
    REQUIRE(spec.has_value());
    static_cast<void>(f.runtime.TickBattleCommandsAt(f.caster->sessionId, 1000U + spec->castTimeMs * 2U + 3000U));
    CHECK(PartyActionFixture::Holds(*f.caster, kOldStatus));
    CHECK_FALSE(PartyActionFixture::Holds(*f.caster, kReplacement));
}

// A later member's Ironhide hold refuses the whole area cast, so no member and no caster packet changes.
TEST_CASE("Area Protect is refused whole when a later member's Protect is held by a medicine", "[map][lua][spells][party-actions][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kProtect     = 27351U;
    constexpr std::uint32_t kHeld        = 223129U; // the Ironhide Unguent's Protect, the family member Enhanced Protect removes
    constexpr std::uint32_t kReplacement = 223239U; // Enhanced Protect at level 50 applies Protect II
    PartyActionFixture      f(2U);
    auto&                   first  = *f.others[0];
    auto&                   second = *f.others[1];
    f.Caster(static_cast<std::uint8_t>(bahamut::ClassId::Cnj), 0U, { kProtect });
    f.Party({ f.caster, &first, &second });
    f.Place(first, 5.0);
    f.Place(second, 6.0);
    const auto                  now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                     std::chrono::system_clock::now().time_since_epoch())
                                                                     .count());
    const CharacterStatusEffect row{ kHeld, 600U, 10U, 0U, 1U, 0U };
    REQUIRE(second.statusEffects.Add(StatusEffect::FromCharacterRow(row, now)) == AddResult::Applied);
    second.character->statusEffects.push_back(row);
    second.friendlyProtectMedicinePending  = true;
    second.friendlyProtectMedicineStatusId = kHeld;
    static_cast<void>(f.runtime.DrainPendingSessionSends(f.caster->sessionId));
    static_cast<void>(f.runtime.DrainPendingSessionSends(first.sessionId));
    REQUIRE(f.runtime.ProcessCommandRequest(f.caster->sessionId, kProtect, f.caster->ActorId(), 1000U).Succeeded());
    const auto spec = f.runtime.BattleCommands().Lookup(kProtect);
    REQUIRE(spec.has_value());
    const auto done               = f.runtime.TickBattleCommandsAt(f.caster->sessionId, 1000U + spec->castTimeMs * 2U + 3000U);
    const auto countStatusPackets = [](const std::vector<bahamut::protocol::SubPacket>& packets)
    {
        return std::count_if(packets.begin(), packets.end(), [](const bahamut::protocol::SubPacket& packet)
                             {
                                 return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorStatus) ||
                                        HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorStatusAll);
                             });
    };
    CHECK_FALSE(PartyActionFixture::Holds(*f.caster, kReplacement));
    CHECK_FALSE(PartyActionFixture::Holds(first, kReplacement));
    CHECK_FALSE(PartyActionFixture::Holds(second, kReplacement));
    CHECK(PartyActionFixture::Holds(second, kHeld));
    CHECK(countStatusPackets(done.clientSends) == 0);
    CHECK(countStatusPackets(f.runtime.DrainPendingSessionSends(f.caster->sessionId)) == 0);
    CHECK(countStatusPackets(f.runtime.DrainPendingSessionSends(first.sessionId)) == 0);
}

// Esuna reads the target's catalog flags: a player's own flag word is empty.
TEST_CASE("Esuna removes a cleansable status from a party member and keeps a buff", "[map][lua][spells][esuna][party-actions][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kEsuna         = 27357U;
    constexpr std::uint32_t kPoisonStatus  = 223011U;
    constexpr std::uint32_t kProtectStatus = 223129U;
    PartyActionFixture      f(1U);
    auto&                   member = *f.others[0];
    f.Caster(static_cast<std::uint8_t>(bahamut::ClassId::Cnj), static_cast<std::uint8_t>(bahamut::ClassId::Whm), { kEsuna });
    f.Party({ f.caster, &member });
    f.Place(member, 5.0);
    const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                    std::chrono::system_clock::now().time_since_epoch())
                                                    .count());
    for (const std::uint32_t statusId : { kPoisonStatus, kProtectStatus })
    {
        const CharacterStatusEffect row{ statusId, 600U, 10U, 0U, 1U, 0U };
        REQUIRE(member.statusEffects.Add(StatusEffect::FromCharacterRow(row, now)) == AddResult::Applied);
        // Removal erases the persisted row first, so the row must exist too.
        member.character->statusEffects.push_back(row);
    }
    f.Use(kEsuna, member.ActorId(), 1000U);
    CHECK_FALSE(PartyActionFixture::Holds(member, kPoisonStatus));
    CHECK(PartyActionFixture::Holds(member, kProtectStatus));
}

// A status another player's spell adds or removes reaches the holder's own client; a self-cast stays on the caster's reply.
TEST_CASE("Stoneskin and Esuna on another player queue the status packets for that player", "[map][lua][spells][esuna][party-actions][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kStoneskin       = 27350U;
    constexpr std::uint16_t kEsuna           = 27357U;
    constexpr std::uint32_t kStoneskinStatus = 223133U;
    constexpr std::uint32_t kPoisonStatus    = 223011U;
    PartyActionFixture      f(1U);
    auto&                   member = *f.others[0];
    f.Caster(static_cast<std::uint8_t>(bahamut::ClassId::Cnj), static_cast<std::uint8_t>(bahamut::ClassId::Whm), { kStoneskin, kEsuna });
    f.Party({ f.caster, &member });
    f.Place(member, 5.0);
    const auto countStatusPackets = [](const std::vector<bahamut::protocol::SubPacket>& packets)
    {
        return std::count_if(packets.begin(), packets.end(), [](const bahamut::protocol::SubPacket& packet)
                             {
                                 return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorStatus);
                             });
    };

    static_cast<void>(f.runtime.DrainPendingSessionSends(member.sessionId));
    const auto added = f.Use(kStoneskin, member.ActorId(), 1000U);
    CHECK(PartyActionFixture::Holds(member, kStoneskinStatus));
    CHECK(countStatusPackets(added.clientSends) >= 1);
    CHECK(countStatusPackets(f.runtime.DrainPendingSessionSends(member.sessionId)) >= 1);

    const auto                  now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                     std::chrono::system_clock::now().time_since_epoch())
                                                                     .count());
    const CharacterStatusEffect poison{ kPoisonStatus, 600U, 10U, 0U, 1U, 0U };
    REQUIRE(member.statusEffects.Add(StatusEffect::FromCharacterRow(poison, now)) == AddResult::Applied);
    member.character->statusEffects.push_back(poison);
    static_cast<void>(f.runtime.DrainPendingSessionSends(member.sessionId));
    const auto removed = f.Use(kEsuna, member.ActorId(), 100000U);
    CHECK_FALSE(PartyActionFixture::Holds(member, kPoisonStatus));
    CHECK(countStatusPackets(removed.clientSends) >= 1);
    CHECK(countStatusPackets(f.runtime.DrainPendingSessionSends(member.sessionId)) >= 1);

    f.caster->battleCommandReadyAt.erase(kStoneskin); // The first cast set a UTC-clock recast.
    static_cast<void>(f.runtime.DrainPendingSessionSends(f.caster->sessionId));
    const auto selfCast = f.Use(kStoneskin, f.caster->ActorId(), 200000U);
    CHECK(PartyActionFixture::Holds(*f.caster, kStoneskinStatus));
    CHECK(countStatusPackets(selfCast.clientSends) >= 1);
    CHECK(countStatusPackets(f.runtime.DrainPendingSessionSends(f.caster->sessionId)) == 0);
}

// A caster in the holder's party gets the holder's status packets once, not again through the party fan-out.
TEST_CASE("A caster in the holder's party receives the status packets once", "[map][lua][spells][esuna][party-actions][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kStoneskin    = 27350U;
    constexpr std::uint16_t kEsuna        = 27357U;
    constexpr std::uint32_t kPoisonStatus = 223011U;
    PartyActionFixture      f(2U);
    auto&                   member = *f.others[0];
    auto&                   third  = *f.others[1];
    f.Caster(static_cast<std::uint8_t>(bahamut::ClassId::Cnj), static_cast<std::uint8_t>(bahamut::ClassId::Whm), { kStoneskin, kEsuna });
    f.Place(member, 5.0);
    f.Place(third, 6.0);
    const auto countStatusPackets = [](const std::vector<bahamut::protocol::SubPacket>& packets)
    {
        return std::count_if(packets.begin(), packets.end(), [](const bahamut::protocol::SubPacket& packet)
                             {
                                 return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorStatus) ||
                                        HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorStatusAll);
                             });
    };
    const auto drainAll = [&]
    {
        static_cast<void>(f.runtime.DrainPendingSessionSends(f.caster->sessionId));
        static_cast<void>(f.runtime.DrainPendingSessionSends(member.sessionId));
        static_cast<void>(f.runtime.DrainPendingSessionSends(third.sessionId));
    };

    SECTION("a caster outside the party keeps its copies")
    {
        f.Party({ &member, &third });
        drainAll();
        const auto added  = f.Use(kStoneskin, member.ActorId(), 1000U);
        const auto holder = countStatusPackets(f.runtime.DrainPendingSessionSends(member.sessionId));
        REQUIRE(holder >= 1);
        CHECK(countStatusPackets(added.clientSends) == holder);
        CHECK(countStatusPackets(f.runtime.DrainPendingSessionSends(f.caster->sessionId)) == 0);
        CHECK(countStatusPackets(f.runtime.DrainPendingSessionSends(third.sessionId)) == holder);
    }

    SECTION("a caster in the party gets each packet once")
    {
        f.Party({ f.caster, &member, &third });
        drainAll();
        const auto added  = f.Use(kStoneskin, member.ActorId(), 1000U);
        const auto holder = countStatusPackets(f.runtime.DrainPendingSessionSends(member.sessionId));
        REQUIRE(holder >= 1);
        CHECK(countStatusPackets(added.clientSends) + countStatusPackets(f.runtime.DrainPendingSessionSends(f.caster->sessionId)) == holder);
        CHECK(countStatusPackets(f.runtime.DrainPendingSessionSends(third.sessionId)) == holder);

        const auto                  now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                         std::chrono::system_clock::now().time_since_epoch())
                                                                         .count());
        const CharacterStatusEffect poison{ kPoisonStatus, 600U, 10U, 0U, 1U, 0U };
        REQUIRE(member.statusEffects.Add(StatusEffect::FromCharacterRow(poison, now)) == AddResult::Applied);
        member.character->statusEffects.push_back(poison);
        drainAll();
        const auto removed       = f.Use(kEsuna, member.ActorId(), 100000U);
        const auto removedHolder = countStatusPackets(f.runtime.DrainPendingSessionSends(member.sessionId));
        REQUIRE(removedHolder >= 1);
        CHECK(countStatusPackets(removed.clientSends) + countStatusPackets(f.runtime.DrainPendingSessionSends(f.caster->sessionId)) == removedHolder);
        CHECK(countStatusPackets(f.runtime.DrainPendingSessionSends(third.sessionId)) == removedHolder);
    }
}

// The holder's stat sheet stays with the holder; a party member gets the public pools and status rows.
TEST_CASE("Party status fan-out leaves the holder's stat sheet out", "[map][status][stats][party-actions][action-runtime]")
{
    using namespace bahamut::map;
    const std::uint32_t statusId = GENERATE(static_cast<std::uint32_t>(bahamut::StatusEffect::WellFed),
                                            static_cast<std::uint32_t>(bahamut::StatusEffect::HpBoost));
    PartyActionFixture  f(1U);
    auto&               member = *f.others[0];
    f.Party({ f.caster, &member });
    const auto count = [](const std::vector<bahamut::protocol::SubPacket>& packets, const std::string_view target)
    {
        return std::count_if(packets.begin(), packets.end(), [target](const bahamut::protocol::SubPacket& packet)
                             {
                                 return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty) &&
                                        std::search(packet.payload.begin(), packet.payload.end(), target.begin(), target.end()) != packet.payload.end();
                             });
    };
    const auto check = [&](const EventRuntimeResult& change)
    {
        REQUIRE(change.Succeeded());
        CHECK(count(change.clientSends, bahamut::protocol::map::kCharaBattleParameterName) == 3);
        const auto fanned = f.runtime.DrainPendingSessionSends(member.sessionId);
        CHECK(count(fanned, bahamut::protocol::map::kCharaBattleParameterName) == 0);
        CHECK(count(fanned, "charaWork/stateAtQuicklyForAll") == 1);
        CHECK(std::any_of(fanned.begin(), fanned.end(), [](const bahamut::protocol::SubPacket& packet)
                          {
                              return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorStatus);
                          }));
    };

    static_cast<void>(f.runtime.DrainPendingSessionSends(member.sessionId));
    const auto added = f.runtime.AddActorStatusEffect(f.caster->sessionId, f.caster->ActorId(), statusId, 1U, 0U, 600U, 0U);
    // Gaining Well Fed here leaves the stats alone, so only its removal resends the sheet.
    if (statusId == static_cast<std::uint32_t>(bahamut::StatusEffect::HpBoost))
    {
        check(added);
    }
    REQUIRE(added.Succeeded());
    static_cast<void>(f.runtime.DrainPendingSessionSends(member.sessionId));
    check(f.runtime.RemoveActorStatusEffect(f.caster->sessionId, f.caster->ActorId(), statusId));
}

// Another player's wear-off line is the status's own text; the generic row the spell adds for a mob is dropped.
TEST_CASE("Esuna on another player sends one loss line with the status's own text to each client", "[map][lua][spells][esuna][party-actions][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kEsuna      = 27357U;
    constexpr std::uint32_t kAeroStatus = 223235U; // Its loss text 30338 differs from the generic 30331.
    const bool              partied     = GENERATE(false, true);
    CAPTURE(partied);
    PartyActionFixture f(2U);
    auto&              member = *f.others[0];
    auto&              third  = *f.others[1];
    f.Caster(static_cast<std::uint8_t>(bahamut::ClassId::Cnj), static_cast<std::uint8_t>(bahamut::ClassId::Whm), { kEsuna });
    f.Place(member, 5.0);
    f.Place(third, 6.0);
    if (partied)
    {
        f.Party({ f.caster, &member, &third });
    }
    const auto                  now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                     std::chrono::system_clock::now().time_since_epoch())
                                                                     .count());
    const CharacterStatusEffect aero{ kAeroStatus, 600U, 10U, 0U, 1U, 0U };
    REQUIRE(member.statusEffects.Add(StatusEffect::FromCharacterRow(aero, now)) == AddResult::Applied);
    member.character->statusEffects.push_back(aero);
    for (auto* session : { f.caster, &member, &third })
    {
        static_cast<void>(f.runtime.DrainPendingSessionSends(session->sessionId));
    }

    const auto done = f.Use(kEsuna, member.ActorId(), 100000U);
    CHECK_FALSE(PartyActionFixture::Holds(member, kAeroStatus));

    const auto lossTexts = [&](const std::vector<bahamut::protocol::SubPacket>& packets)
    {
        std::vector<std::uint16_t> texts;
        for (const auto& row : ReadCommandResultRows(packets))
        {
            if (row.effectId == (kStatusLossRowType | kAeroStatus) && row.targetActorId == member.ActorId() && (row.textId == 30331U || row.textId == 30338U))
            {
                texts.push_back(row.textId);
            }
        }
        return texts;
    };
    auto casterPackets = done.clientSends;
    for (auto& packet : f.runtime.DrainPendingSessionSends(f.caster->sessionId))
    {
        casterPackets.push_back(std::move(packet));
    }
    CHECK(lossTexts(casterPackets) == std::vector<std::uint16_t>{ 30338U });
    CHECK(lossTexts(f.runtime.DrainPendingSessionSends(member.sessionId)) == std::vector<std::uint16_t>{ 30338U });
    const auto thirdTexts = lossTexts(f.runtime.DrainPendingSessionSends(third.sessionId));
    CHECK(thirdTexts == (partied ? std::vector<std::uint16_t>{ 30338U } : std::vector<std::uint16_t>{}));
    // The dropped row was the cast's only one, so the caster still gets the row-less result.
    CHECK(std::count_if(done.clientSends.begin(), done.clientSends.end(), [](const auto& packet)
                        {
                            return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX00) &&
                                   ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultCommandIdOffset) == 27357U;
                        }) == 1);
}

// An expired status still listed on the caster is not cleansable; Esuna takes the live one.
TEST_CASE("Self Esuna skips an expired status and removes the live one", "[map][lua][spells][esuna][party-actions][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kEsuna        = 27357U;
    constexpr std::uint32_t kPoisonStatus = 223011U;
    constexpr std::uint32_t kSlowStatus   = 223003U;
    PartyActionFixture      f(0U);
    auto&                   member = *f.caster;
    f.Caster(static_cast<std::uint8_t>(bahamut::ClassId::Cnj), static_cast<std::uint8_t>(bahamut::ClassId::Whm), { kEsuna });
    const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                    std::chrono::system_clock::now().time_since_epoch())
                                                    .count());
    // Poison is listed first and ended a minute ago; Slow is live.
    const CharacterStatusEffect expiredPoison{ kPoisonStatus, 60U, 10U, 0U, 1U, 0U };
    const CharacterStatusEffect liveSlow{ kSlowStatus, 600U, 10U, 0U, 1U, 0U };
    REQUIRE(member.statusEffects.Add(StatusEffect::FromCharacterRow(expiredPoison, now - 120000U)) == AddResult::Applied);
    REQUIRE(member.statusEffects.Add(StatusEffect::FromCharacterRow(liveSlow, now)) == AddResult::Applied);
    member.character->statusEffects.push_back(expiredPoison);
    member.character->statusEffects.push_back(liveSlow);
    f.Use(kEsuna, member.ActorId(), 1000U);
    CHECK_FALSE(PartyActionFixture::Holds(member, kSlowStatus));
}

// Songs are self-cast circles with friendly party-only bits: they reach party
// members in range, never outsiders or mobs, and only the singer when solo.
TEST_CASE("real Ballad of Magi reaches the party around the singer", "[map][lua][spells][party-actions][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kBallad       = 27237U;
    constexpr std::uint32_t kBalladStatus = 223254U;
    const bool              solo          = GENERATE(false, true);
    CAPTURE(solo);
    PartyActionFixture f(3U);
    auto&              member   = *f.others[0];
    auto&              outsider = *f.others[1];
    auto&              distant  = *f.others[2];
    f.Caster(static_cast<std::uint8_t>(bahamut::ClassId::Arc), static_cast<std::uint8_t>(bahamut::ClassId::Brd), { kBallad });
    if (!solo)
    {
        f.Party({ f.caster, &member, &distant });
    }
    f.Place(member, 6.0);
    f.Place(outsider, 5.0);
    f.Place(distant, 10.0);
    f.AddMob(0x40001001U, 3.0, true);
    f.AddMob(0x40001002U, 4.0, false);
    REQUIRE(f.runtime.BattleCommands().Lookup(kBallad)->aoeRange == 8U);
    f.Use(kBallad, f.caster->ActorId(), 1000U);
    CHECK(PartyActionFixture::Holds(*f.caster, kBalladStatus));
    CHECK(PartyActionFixture::Holds(member, kBalladStatus) == !solo);
    CHECK_FALSE(PartyActionFixture::Holds(outsider, kBalladStatus));
    CHECK_FALSE(PartyActionFixture::Holds(distant, kBalladStatus));
    for (const std::uint32_t mobId : { 0x40001001U, 0x40001002U })
    {
        CAPTURE(mobId);
        CHECK_FALSE(f.runtime.Mobs().Get(mobId)->statusEffects.Has(ToEffectId(kBalladStatus - kCharacterStatusEffectIdBase)));
    }
}

TEST_CASE("real Battle Voice boosts the party's HP", "[map][lua][abilities][party-actions][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kBattleVoice       = 27227U;
    constexpr std::uint32_t kHpBoostStatus     = 223029U;
    constexpr std::uint32_t kBattleVoiceStatus = 223253U;
    PartyActionFixture      f(3U);
    auto&                   member   = *f.others[0];
    auto&                   outsider = *f.others[1];
    auto&                   distant  = *f.others[2];
    f.Caster(static_cast<std::uint8_t>(bahamut::ClassId::Arc), static_cast<std::uint8_t>(bahamut::ClassId::Brd), { kBattleVoice });
    f.Party({ f.caster, &member, &distant });
    f.Place(member, 6.0);
    f.Place(outsider, 5.0);
    f.Place(distant, 10.0);
    f.Use(kBattleVoice, f.caster->ActorId(), 1000U);
    CHECK(PartyActionFixture::Holds(*f.caster, kHpBoostStatus));
    CHECK(PartyActionFixture::Holds(*f.caster, kBattleVoiceStatus));
    CHECK(PartyActionFixture::Holds(member, kHpBoostStatus));
    CHECK_FALSE(PartyActionFixture::Holds(member, kBattleVoiceStatus));
    CHECK_FALSE(PartyActionFixture::Holds(outsider, kHpBoostStatus));
    CHECK_FALSE(PartyActionFixture::Holds(distant, kHpBoostStatus));
}

// Sacred Prism turns the next Cure into a 15-yalm party circle at the target,
// lengthens its cast by half and is spent when the spell lands.
TEST_CASE("real Cure under Sacred Prism heals the party around its target", "[map][lua][spells][party-actions][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kCure        = 27346U;
    constexpr std::uint32_t kSacredPrism = 223225U;
    constexpr std::uint64_t kStart       = 1000U;
    PartyActionFixture      f(2U);
    auto&                   member   = *f.others[0];
    auto&                   outsider = *f.others[1];
    f.Caster(static_cast<std::uint8_t>(bahamut::ClassId::Cnj), 0U, { kCure });
    f.Party({ f.caster, &member });
    f.Place(member, 10.0);
    f.Place(outsider, 5.0);
    REQUIRE(f.runtime.AddActorStatusEffect(f.caster->sessionId, f.caster->ActorId(), kSacredPrism, 1U, 0U, 60U, 0U).Succeeded());
    const auto castMs = f.runtime.BattleCommands().Lookup(kCure)->castTimeMs;
    REQUIRE(castMs == 2000U);
    REQUIRE(f.runtime.ProcessCommandRequest(f.caster->sessionId, kCure, f.caster->ActorId(), kStart).Succeeded());
    const auto casting = f.runtime.TickBattleCommandsAt(f.caster->sessionId, kStart + castMs + 500U);
    REQUIRE(casting.Succeeded());
    CHECK_FALSE(casting.finalized);
    CHECK(f.caster->Hp() == 100U);
    const auto done = f.runtime.TickBattleCommandsAt(f.caster->sessionId, kStart + castMs * 3U / 2U + 1000U);
    REQUIRE(done.Succeeded());
    REQUIRE(done.finalized);
    CHECK(f.caster->Hp() > 100U);
    CHECK(member.Hp() > 100U);
    CHECK(outsider.Hp() == 100U);
    CHECK_FALSE(PartyActionFixture::Holds(*f.caster, kSacredPrism));
}

// Resonance stretches the next spell's range by a quarter and is spent when it lands.
TEST_CASE("Resonance admits a spell beyond its range and is spent by the cast", "[map][lua][spells][party-actions][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kCure      = 27346U;
    constexpr std::uint32_t kResonance = 223230U;
    PartyActionFixture      f(1U);
    auto&                   member = *f.others[0];
    f.Caster(static_cast<std::uint8_t>(bahamut::ClassId::Cnj), 0U, { kCure });
    f.Party({ f.caster, &member });
    // Cure reaches 20 yalms; 23.5 yalms of centre distance is past that and inside 25.
    f.Place(member, 23.5);
    const auto refused = f.runtime.ProcessCommandRequest(f.caster->sessionId, kCure, member.ActorId(), 1000U);
    CHECK(refused.error == MapCastBattleCommandError::TargetTooFar);
    REQUIRE(f.runtime.AddActorStatusEffect(f.caster->sessionId, f.caster->ActorId(), kResonance, 1U, 0U, 60U, 0U).Succeeded());
    f.Use(kCure, member.ActorId(), 1000U);
    CHECK(member.Hp() > 100U);
    CHECK_FALSE(PartyActionFixture::Holds(*f.caster, kResonance));
}

// Divine Veil answers another player's Cure on its holder with a party regen
// within 8 yalms of the holder. Tier 2 raises the magnitude.
TEST_CASE("Divine Veil turns another player's Cure into a nearby party regen", "[map][lua][spells][party-actions][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kCure        = 27346U;
    constexpr std::uint32_t kDivineVeil  = 223248U;
    constexpr std::uint32_t kDivineRegen = 223264U;
    const std::uint8_t      tier         = GENERATE(static_cast<std::uint8_t>(1U), static_cast<std::uint8_t>(2U));
    const bool              selfCast     = GENERATE(false, true);
    CAPTURE(tier, selfCast);
    PartyActionFixture f(3U);
    auto&              holder     = selfCast ? *f.caster : *f.others[0];
    auto&              nearMember = *f.others[1];
    auto&              farMember  = *f.others[2];
    f.Caster(static_cast<std::uint8_t>(bahamut::ClassId::Cnj), 0U, { kCure });
    f.Party({ f.caster, f.others[0], &nearMember, &farMember });
    f.Place(*f.others[0], 10.0);
    f.Place(nearMember, selfCast ? 5.0 : 15.0);
    f.Place(farMember, 30.0);
    REQUIRE(f.runtime.AddActorStatusEffect(holder.sessionId, holder.ActorId(), kDivineVeil, tier, 0U, 60U, 0U).Succeeded());
    f.Use(kCure, holder.ActorId(), 1000U);
    CHECK(holder.Hp() > 100U);
    if (selfCast)
    {
        CHECK_FALSE(PartyActionFixture::Holds(holder, kDivineRegen));
        CHECK_FALSE(PartyActionFixture::Holds(nearMember, kDivineRegen));
        return;
    }
    CHECK(PartyActionFixture::Holds(*f.others[0], kDivineVeil));
    for (const MapSession* member : { f.others[0], &nearMember })
    {
        const auto* regen = member->statusEffects.Get(ToEffectId(kDivineRegen - kCharacterStatusEffectIdBase));
        REQUIRE(regen != nullptr);
        CHECK(regen->magnitude == (tier == 2U ? 113U : 85U));
        CHECK(regen->tickIntervalMs == 3000U);
        CHECK(regen->durationMs == 30000U);
    }
    CHECK_FALSE(PartyActionFixture::Holds(farMember, kDivineRegen));
    CHECK_FALSE(PartyActionFixture::Holds(*f.caster, kDivineRegen));
}

TEST_CASE("Shell loads the client area radius", "[map][spells][action-runtime]")
{
    using namespace bahamut::map;
    PartyActionFixture f(1U);
    for (const std::uint32_t id : { 29019U, 29020U, 29021U })
    {
        CAPTURE(id);
        const auto command = f.runtime.BattleCommands().Lookup(id);
        REQUIRE(command.has_value());
        CHECK(command->aoeRange == 5U);
    }
}

TEST_CASE("real Curaga heals party members and skips other players", "[map][lua][spells][party-actions][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kCuraga = 27348U;
    PartyActionFixture      f(3U);
    auto&                   member   = *f.others[0];
    auto&                   outsider = *f.others[1];
    auto&                   distant  = *f.others[2];
    f.Caster(static_cast<std::uint8_t>(bahamut::ClassId::Cnj), 0U, { kCuraga });
    f.Party({ f.caster, &member, &distant });
    f.Place(member, 6.0);
    f.Place(outsider, 5.0);
    f.Place(distant, 25.0);
    f.Use(kCuraga, f.caster->ActorId(), 1000U);
    CHECK(f.caster->Hp() > 100U);
    CHECK(member.Hp() > 100U);
    CHECK(outsider.Hp() == 100U);
    CHECK(distant.Hp() == 100U);
}

TEST_CASE("real Necrogenesis returns applied spell damage once to the attacker", "[map][lua][spells][abilities][effects][action-runtime]")
{
    using namespace bahamut::map;
    using namespace bahamut::protocol::map;
    enum class Hit
    {
        Overkill,
        PartialShield,
        FullShield,
        Expired,
        Friendly,
    };

    struct Variant
    {
        Hit           hit;
        bool          swift;
        std::uint32_t sourceHp;
    };

    const Variant variant = GENERATE(
        Variant{ Hit::Overkill, false, 100U }, Variant{ Hit::Overkill, false, 995U }, Variant{ Hit::Overkill, false, 1000U }, Variant{ Hit::Overkill, true, 100U }, Variant{ Hit::PartialShield, false, 100U }, Variant{ Hit::FullShield, false, 100U }, Variant{ Hit::Expired, false, 100U }, Variant{ Hit::Friendly, false, 100U });
    CAPTURE(static_cast<int>(variant.hit), variant.swift, variant.sourceHp);
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime                                         lua(host);
    SeededMapRuntime                                          runtime(zones, lua);
    auto                                                      losses = LoadStatusEffectCatalog();
    REQUIRE(losses.Succeeded());
    runtime.SetStatusEffectCatalog(std::move(losses.catalog));
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    // A Thaumaturge holds Necrogenesis and casts Conjurer Stone and Cure as additional actions.
    auto& character                     = *player->character;
    character.parameters.mainSkill      = bahamut::ClassId::Thm;
    character.parameters.mainSkillLevel = 50U;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Thm, 50U));
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Cnj, 50U));
    character.currentJob    = bahamut::kNoClassId;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.parameters.mp = character.parameters.mpMax = 1000U;
    character.parameters.tp                              = 3000U;
    character.actorState                                 = kSetActorStateActive;
    character.position                                   = {};
    character.acquiredCommands                           = { 27303U, 27346U, 27355U };
    if (variant.swift)
    {
        character.acquiredCommands.push_back(27322U);
    }
    character.hotbar.classId = bahamut::ClassId::Thm;
    character.hotbar.entries = { { 0U, 27303U, 0U }, { 1U, 27346U, 0U }, { 2U, 27355U, 0U } };
    player->statusEffects.RemoveAll();
    character.statusEffects.clear();
    runtime.Commands() = LoadCommandAcquisition();
    for (const auto& ability : LoadAbilitiesList())
    {
        REQUIRE(runtime.BattleCommands().Register(ability.id, ability.battle));
    }
    for (const auto& spell : LoadSpellList())
    {
        REQUIRE(runtime.BattleCommands().Register(spell.id, spell.battle));
    }
    const auto login = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
    sol::state_view state(host.RawState());
    state.script("math.random = function() return 0.5 end");
    const auto utcMillis = []()
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::system_clock::now().time_since_epoch())
                                              .count());
    };

    const auto necrogenesis = runtime.BattleCommands().Lookup(27303U);
    REQUIRE(necrogenesis.has_value());
    REQUIRE(necrogenesis->scriptName == "actions/abilities/necrogenesis");
    CHECK(necrogenesis->commandType == BattleCommandType::Ability);
    CHECK(necrogenesis->statusId == 223232U);
    CHECK(necrogenesis->statusDuration == 30U);
    CHECK(necrogenesis->recastSeconds == 90U);
    CHECK(necrogenesis->mpCost == 0U);
    CHECK(necrogenesis->tpCost == 0U);
    const auto before      = utcMillis();
    const auto buffStarted = runtime.ProcessCommandRequest(player->sessionId, 27303U, player->ActorId(), 1000U);
    INFO(ToString(buffStarted.error));
    REQUIRE(buffStarted.Succeeded());
    REQUIRE(runtime.TickBattleCommandsAt(player->sessionId, 10000U).Succeeded());
    const auto  after = utcMillis();
    const auto* live  = player->statusEffects.Get(ToEffectId(23232U));
    REQUIRE(live != nullptr);
    CHECK(live->durationMs == 30000U);
    REQUIRE(live->instanceGeneration != 0U);
    const auto frozen        = *live;
    const auto countPhysical = [&]()
    {
        return std::count_if(character.statusEffects.begin(), character.statusEffects.end(), [](const auto& row)
                             {
                                 return row.statusId == 223232U;
                             });
    };
    REQUIRE(countPhysical() == 1);
    const auto physical = std::find_if(character.statusEffects.begin(), character.statusEffects.end(), [](const auto& row)
                                       {
                                           return row.statusId == 223232U;
                                       });
    REQUIRE(physical != character.statusEffects.end());
    CHECK(physical->duration == 30U);
    // A level 50 Thaumaturge holds Swift Necrogenesis (level 24) whether or not the id was also stored.
    const auto expectedMs = 60000U;
    REQUIRE(player->battleCommandReadyAt.contains(27303U));
    const auto abilityReadyAt = player->battleCommandReadyAt.at(27303U);
    CHECK(abilityReadyAt >= before + expectedMs);
    CHECK(abilityReadyAt <= after + expectedMs);
    CHECK(character.parameters.hp == 1000U);
    CHECK(character.parameters.mp == 1000U);
    CHECK(character.parameters.tp == 3000U);
    const auto buffRepeat = runtime.TickBattleCommandsAt(player->sessionId, 11000U);
    CHECK_FALSE(buffRepeat.finalized);
    REQUIRE(player->statusEffects.Get(ToEffectId(23232U)) != nullptr);
    CHECK(player->statusEffects.Get(ToEffectId(23232U))->instanceGeneration == frozen.instanceGeneration);
    CHECK(countPhysical() == 1);
    CHECK(player->battleCommandReadyAt.at(27303U) == abilityReadyAt);

    // Zero INT and MND pin Stone at 99 damage on the Thaumaturge line.
    character.parameters.intelligence = 0U;
    player->intelligence              = 0U;
    character.parameters.mind         = 0U;
    player->mind                      = 0U;
    player->attackMagicPotencyBonus   = 0U;
    player->magicAccuracy             = 1000U;
    player->magicEvasion              = 0U;
    // Cure scales only with healing potency for a non-Conjurer caster.
    player->actorModifiers.push_back({ player->ActorId(), 24U, 100 });
    REQUIRE(runtime.SetActorHp(player->sessionId, variant.sourceHp).Succeeded());
    constexpr std::uint32_t mobId = 0x40001001U;
    auto&                   mob   = runtime.Mobs().GetOrCreate(mobId);
    mob.zoneId                    = player->zoneId;
    mob.hp                        = variant.hit == Hit::Overkill ? 17U : 1000U;
    mob.hpMax                     = 1000U;
    mob.level                     = 50U;
    mob.position                  = { 15.0, 0.0, 0.0, 0.0 };
    mob.homePosition              = mob.position;
    mob.isHostile                 = true;
    mob.noExperience              = true;
    mob.currentAIState            = MobAIState::Engaged;
    // A defender-side holder must survive the attacker's consumption.
    StatusEffect defender;
    defender.id         = ToEffectId(23232U);
    defender.durationMs = 30000U;
    defender.appliedAt  = frozen.appliedAt;
    defender.tier       = 1U;
    REQUIRE(mob.statusEffects.Add(defender) == AddResult::Applied);
    REQUIRE(mob.statusEffects.Get(ToEffectId(23232U)) != nullptr);
    const auto defenderGeneration = mob.statusEffects.Get(ToEffectId(23232U))->instanceGeneration;
    if (variant.hit == Hit::PartialShield || variant.hit == Hit::FullShield)
    {
        const std::uint32_t shield = variant.hit == Hit::PartialShield ? 20U : 1000U;
        REQUIRE(mob.statusEffects.Add(StatusEffect::FromCharacterRow(
                    { static_cast<std::uint32_t>(bahamut::StatusEffect::Stoneskin), 300U, shield, 0U, 1U, 0U }, utcMillis())) == AddResult::Applied);
        mob.mobModifiers[129U] = static_cast<std::int32_t>(shield); // Match the native Stoneskin gain projection.
    }

    CHECK(character.parameters.hp == variant.sourceHp);
    REQUIRE(player->statusEffects.Get(ToEffectId(23232U)) != nullptr);
    CHECK(player->statusEffects.Get(ToEffectId(23232U))->instanceGeneration == frozen.instanceGeneration);
    CHECK(countPhysical() == 1);

    if (variant.hit == Hit::Expired)
    {
        StatusEffect stale = frozen;
        stale.appliedAt    = utcMillis() - 31000U;
        REQUIRE(player->statusEffects.Remove(ToEffectId(23232U)));
        REQUIRE(player->statusEffects.Add(stale) == AddResult::Applied);
        REQUIRE(player->statusEffects.Get(ToEffectId(23232U)) != nullptr);
        REQUIRE(player->statusEffects.Get(ToEffectId(23232U))->IsExpired(utcMillis()));
    }

    const bool          friendly = variant.hit == Hit::Friendly;
    const std::uint16_t spellId  = friendly ? 27346U : 27355U;
    const std::uint32_t targetId = friendly ? player->ActorId() : mobId;
    const auto          spell    = runtime.BattleCommands().Lookup(spellId);
    REQUIRE(spell.has_value());
    CHECK(spell->commandType == BattleCommandType::Magic);
    const auto initialMp  = character.parameters.mp;
    const auto initialTp  = character.parameters.tp;
    const auto initialMob = mob.hp;
    const auto started    = runtime.ProcessCommandRequest(player->sessionId, spellId, targetId, 20000U);
    INFO(ToString(started.error));
    REQUIRE(started.Succeeded());
    const auto validMp = player->activeBattleCommand.CurrentRequest().effectiveMpQuote;
    REQUIRE(validMp.has_value());
    const auto completed = runtime.TickBattleCommandsAt(player->sessionId, 20000U + spell->castTimeMs + 1000U);
    REQUIRE(completed.Succeeded());
    REQUIRE(completed.finalized);
    auto packets = started.clientSends;
    packets.insert(packets.end(), completed.clientSends.begin(), completed.clientSends.end());
    const auto rows  = ReadCommandResultRows(packets);
    const auto stone = [&](const auto& row)
    {
        return row.sourceActorId == player->ActorId() && row.commandId == 27355U &&
               row.targetActorId == mobId && row.textId == 30301U;
    };
    const auto absorb = [&](const auto& row)
    {
        return row.sourceActorId == player->ActorId() && row.textId == 33012U;
    };
    const auto loss = [&](const auto& row)
    {
        return row.sourceActorId == player->ActorId() && row.commandId == 0U &&
               row.targetActorId == player->ActorId() && row.textId == 30331U && row.effectId == (kStatusLossRowType | 223232U);
    };
    // Necrogenesis leaves the valid spell debit unchanged.
    CHECK(character.parameters.mp == initialMp - *validMp);
    CHECK(character.parameters.tp == initialTp);
    REQUIRE(player->battleCommandReadyAt.contains(spellId));
    CHECK(player->battleCommandReadyAt.at(27303U) == abilityReadyAt);
    REQUIRE(mob.statusEffects.Get(ToEffectId(23232U)) != nullptr);
    CHECK(mob.statusEffects.Get(ToEffectId(23232U))->instanceGeneration == defenderGeneration);

    // Stone rounds 0.95 * 1.1 * 237.47 * (0.5 * 240 / 302.25) to 99 at zero resistance.
    // Overkill returns ceil(0.75 * 17) = 13; a 20-point shield leaves 79 for ceil(0.75 * 79) = 60.
    const bool          consumed = variant.hit == Hit::Overkill || variant.hit == Hit::PartialShield;
    const std::uint32_t applied  = variant.hit == Hit::Overkill ? 17U : variant.hit == Hit::PartialShield ? 79U
                                                                    : variant.hit == Hit::FullShield      ? 0U
                                                                    : friendly                            ? 0U
                                                                                                          : 99U;
    const std::uint32_t recovery = variant.hit == Hit::Overkill ? 13U : variant.hit == Hit::PartialShield ? 60U
                                                                                                          : 0U;
    if (friendly)
    {
        CHECK(std::none_of(rows.begin(), rows.end(), stone));
        CHECK(character.parameters.hp > variant.sourceHp);
    }
    else
    {
        REQUIRE(std::count_if(rows.begin(), rows.end(), stone) == 1);
        const auto hit = std::find_if(rows.begin(), rows.end(), stone);
        REQUIRE(hit != rows.end());
        CHECK(hit->amount == (variant.hit == Hit::Overkill ? 99U : applied));
        CHECK(mob.hp == initialMob - applied);
        CHECK(character.parameters.hp == std::min<std::uint32_t>(1000U, variant.sourceHp + recovery));
    }
    if (consumed)
    {
        REQUIRE(std::count_if(rows.begin(), rows.end(), absorb) == 1);
        const auto absorbed = std::find_if(rows.begin(), rows.end(), absorb);
        REQUIRE(absorbed != rows.end());
        CHECK(absorbed->commandId == 27355U);
        CHECK(absorbed->targetActorId == mobId);
        CHECK(absorbed->amount == recovery);
        CHECK(std::count_if(rows.begin(), rows.end(), loss) == 1);
        CHECK_FALSE(player->statusEffects.Has(ToEffectId(23232U)));
        CHECK(countPhysical() == 0);
    }
    else
    {
        CHECK(std::none_of(rows.begin(), rows.end(), absorb));
        if (variant.hit != Hit::Expired)
        {
            CHECK(std::none_of(rows.begin(), rows.end(), loss));
            REQUIRE(player->statusEffects.Get(ToEffectId(23232U)) != nullptr);
            CHECK(player->statusEffects.Get(ToEffectId(23232U))->instanceGeneration == frozen.instanceGeneration);
            CHECK(countPhysical() == 1);
        }
    }

    const auto readyAt  = player->battleCommandReadyAt.at(spellId);
    const auto finalHp  = character.parameters.hp;
    const auto finalMp  = character.parameters.mp;
    const auto finalMob = mob.hp;
    const auto held     = player->statusEffects.Has(ToEffectId(23232U));
    const auto heldRows = countPhysical();
    const auto repeat   = runtime.TickBattleCommandsAt(player->sessionId, 20000U + spell->castTimeMs + 2000U);
    CHECK_FALSE(repeat.finalized);
    const auto repeatRows = ReadCommandResultRows(repeat.clientSends);
    CHECK(std::none_of(repeatRows.begin(), repeatRows.end(), stone));
    CHECK(std::none_of(repeatRows.begin(), repeatRows.end(), absorb));
    CHECK(std::none_of(repeatRows.begin(), repeatRows.end(), loss));
    CHECK(character.parameters.hp == finalHp);
    CHECK(character.parameters.mp == finalMp);
    CHECK(character.parameters.tp == initialTp);
    CHECK(mob.hp == finalMob);
    CHECK(player->battleCommandReadyAt.at(spellId) == readyAt);
    CHECK(player->battleCommandReadyAt.at(27303U) == abilityReadyAt);
    CHECK(player->statusEffects.Has(ToEffectId(23232U)) == held);
    CHECK(countPhysical() == heldRows);
    REQUIRE(mob.statusEffects.Get(ToEffectId(23232U)) != nullptr);
    CHECK(mob.statusEffects.Get(ToEffectId(23232U))->instanceGeneration == defenderGeneration);
}

TEST_CASE("real Necrogenesis recast follows the Thaumaturge level 24 trait without a stored id", "[map][lua][abilities][traits][action-runtime]")
{
    using namespace bahamut::map;
    // Swift Necrogenesis is a Thaumaturge level 24 catalog trait; the control stops one level short.
    const std::uint16_t level = GENERATE(std::uint16_t{ 23U }, std::uint16_t{ 24U });
    CAPTURE(level);
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    auto& character                     = *player->character;
    character.parameters.mainSkill      = bahamut::ClassId::Thm;
    character.parameters.mainSkillLevel = level;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Thm, level));
    character.currentJob    = bahamut::kNoClassId;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.parameters.mp = character.parameters.mpMax = 1000U;
    character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
    character.acquiredCommands                           = { 27303U };
    character.hotbar.classId                             = bahamut::ClassId::Thm;
    character.hotbar.entries                             = { { 0U, 27303U, 0U } };
    player->statusEffects.RemoveAll();
    character.statusEffects.clear();
    runtime.Commands() = LoadCommandAcquisition();
    for (const auto& ability : LoadAbilitiesList())
    {
        REQUIRE(runtime.BattleCommands().Register(ability.id, ability.battle));
    }
    const auto login = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
    sol::state_view(host.RawState()).script("math.random = function() return 0.5 end");
    const auto utcMillis = []()
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::system_clock::now().time_since_epoch())
                                              .count());
    };
    const auto before  = utcMillis();
    const auto started = runtime.ProcessCommandRequest(player->sessionId, 27303U, player->ActorId(), 1000U);
    INFO(ToString(started.error));
    REQUIRE(started.Succeeded());
    REQUIRE(runtime.TickBattleCommandsAt(player->sessionId, 10000U).Succeeded());
    const auto after = utcMillis();
    REQUIRE(player->battleCommandReadyAt.contains(27303U));
    const auto readyAt    = player->battleCommandReadyAt.at(27303U);
    const auto expectedMs = level >= 24U ? 60000U : 90000U;
    CHECK(readyAt >= before + expectedMs);
    CHECK(readyAt <= after + expectedMs);
}

namespace
{

constexpr std::uint16_t kParsimonyAbilityId = 27304U;
constexpr std::uint16_t kParsimonyFireId    = 27310U;
constexpr std::uint32_t kParsimonyStatusId  = 223233U;
constexpr std::uint32_t kParsimonyMobA      = 0x40001001U;
constexpr std::uint32_t kParsimonyMobB      = 0x40001002U;

// A level 50 Thaumaturge with real Lua, Parsimony and Fire, and two mobs inside one Fire circle.
struct ParsimonyRig
{
    decltype(luaFixtures::MakeSession())                      seed = luaFixtures::MakeSession();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface;
    bahamut::map::ZoneRegistry                                zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host{ luaFixtures::ProjectScriptsRoot() };
    bahamut::map::LuaHostMapRuntime                           lua{ host };
    bahamut::map::SeededMapRuntime                            runtime{ zones, lua };
    bahamut::map::MapSession*                                 player = nullptr;

    // Enhanced Parsimony is a Thaumaturge level 16 catalog trait held by class and level.
    std::uint16_t level = 50U;

    explicit ParsimonyRig(const std::uint16_t casterLevel = 50U)
    : dbInterface((seed.character->statusEffects.clear(), *seed.character))
    , level(casterLevel)
    {
        using namespace bahamut::map;
        auto losses = LoadStatusEffectCatalog();
        REQUIRE(losses.Succeeded());
        runtime.SetStatusEffectCatalog(std::move(losses.catalog));
        REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
        player = runtime.Sessions().GetSession(seed.sessionId);
        REQUIRE(player != nullptr);
        REQUIRE(player->character.has_value());
        auto& character                     = *player->character;
        character.parameters.mainSkill      = bahamut::ClassId::Thm;
        character.parameters.mainSkillLevel = level;
        REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Thm, level));
        character.currentJob    = bahamut::kNoClassId;
        character.parameters.hp = character.parameters.hpMax = 1000U;
        character.parameters.mp = character.parameters.mpMax = 1000U;
        character.parameters.tp                              = 3000U;
        character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
        character.position                                   = {};
        character.acquiredCommands                           = { kParsimonyAbilityId, kParsimonyFireId };
        character.hotbar.classId                             = bahamut::ClassId::Thm;
        character.hotbar.entries                             = { { 0U, kParsimonyAbilityId, 0U }, { 1U, kParsimonyFireId, 0U } };
        player->statusEffects.RemoveAll();
        character.statusEffects.clear();
        runtime.Commands() = LoadCommandAcquisition();
        for (const auto& ability : LoadAbilitiesList())
        {
            REQUIRE(runtime.BattleCommands().Register(ability.id, ability.battle));
        }
        for (const auto& spell : LoadSpellList())
        {
            REQUIRE(runtime.BattleCommands().Register(spell.id, spell.battle));
        }
        const auto login = PlanLoginZoneIn(*player, zones);
        REQUIRE(login.Succeeded());
        REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
        sol::state_view(host.RawState()).script("math.random = function() return 0.5 end");
        player->magicAccuracy = 1000U;
        player->magicEvasion  = 0U;
        PlaceMob(kParsimonyMobA, 15.0);
        PlaceMob(kParsimonyMobB, 16.0);
    }

    void PlaceMob(const std::uint32_t mobId, const double x)
    {
        using namespace bahamut::map;
        auto& mob          = runtime.Mobs().GetOrCreate(mobId);
        mob.zoneId         = player->zoneId;
        mob.hp             = 5000U;
        mob.hpMax          = 5000U;
        mob.level          = 50U;
        mob.position       = { x, 0.0, 0.0, 0.0 };
        mob.homePosition   = mob.position;
        mob.isHostile      = true;
        mob.noExperience   = true;
        mob.currentAIState = MobAIState::Engaged;
    }

    // Casts the real Parsimony ability and returns its live status.
    const bahamut::map::StatusEffect& GrantParsimony(const std::uint64_t now)
    {
        using namespace bahamut::map;
        player->battleCommandReadyAt.erase(kParsimonyAbilityId);
        const auto started = runtime.ProcessCommandRequest(player->sessionId, kParsimonyAbilityId, player->ActorId(), now);
        INFO(ToString(started.error));
        REQUIRE(started.Succeeded());
        const auto done = runtime.TickBattleCommandsAt(player->sessionId, now + 9000U);
        REQUIRE(done.Succeeded());
        INFO("finalized " << done.finalized << " rows " << player->character->statusEffects.size());
        const auto* live = player->statusEffects.Get(ToEffectId(kParsimonyStatusId - 200000U));
        REQUIRE(live != nullptr);
        return *live;
    }

    [[nodiscard]] std::uint32_t Mp() const
    {
        return player->character->parameters.mp;
    }
};

} // namespace

TEST_CASE("real Parsimony halves Fire MP and returns its summed damage once", "[map][lua][spells][parsimony][action-runtime]")
{
    using namespace bahamut::map;
    const bool enhanced = GENERATE(false, true);
    CAPTURE(enhanced);
    // The trait comes from level 16, never a stored id: the plain control stays at 15.
    ParsimonyRig rig(enhanced ? 50U : 15U);
    const auto&  granted = rig.GrantParsimony(1000U);
    CHECK(granted.tier == (enhanced ? 2U : 0U));
    const std::uint64_t generation = granted.instanceGeneration;
    REQUIRE(generation != 0U);
    rig.player->battleCommandReadyAt.clear();

    const auto fire = rig.runtime.BattleCommands().Lookup(kParsimonyFireId);
    REQUIRE(fire.has_value());
    const std::uint32_t fullCost = CalculateSpellCost(rig.level, fire->mpCost);
    const std::uint32_t halfCost = fullCost / 2U;
    REQUIRE(halfCost != 0U);
    const std::uint32_t before  = rig.Mp();
    const auto          started = rig.runtime.ProcessCommandRequest(rig.player->sessionId, kParsimonyFireId, kParsimonyMobA, 20000U);
    INFO(ToString(started.error));
    REQUIRE(started.Succeeded());
    CHECK(rig.player->activeBattleCommand.CurrentRequest().effectiveMpQuote == halfCost);
    CHECK(rig.player->activeBattleCommand.CurrentRequest().parsimonyGeneration == generation);
    const auto completed = rig.runtime.TickBattleCommandsAt(rig.player->sessionId, 20000U + fire->castTimeMs + 1000U);
    REQUIRE(completed.finalized);
    auto packets = started.clientSends;
    packets.insert(packets.end(), completed.clientSends.begin(), completed.clientSends.end());
    const auto rows = ReadCommandResultRows(packets);

    std::uint32_t damage = 0U;
    std::uint32_t hits   = 0U;
    for (const auto& row : rows)
    {
        if (row.sourceActorId == rig.player->ActorId() && row.commandId == kParsimonyFireId && row.textId == 30301U &&
            (row.targetActorId == kParsimonyMobA || row.targetActorId == kParsimonyMobB))
        {
            damage += row.amount;
            ++hits;
        }
    }
    REQUIRE(hits == 2U);
    REQUIRE(damage != 0U);
    // ceil(damage * 0.215) and ceil(damage * 0.215 * 1.25) in exact arithmetic.
    const std::uint32_t expected = enhanced ? (damage * 1075U + 3999U) / 4000U : (damage * 215U + 999U) / 1000U;
    CAPTURE(damage, expected);
    REQUIRE(expected != 0U);
    CHECK(rig.Mp() == before - halfCost + expected);

    const auto isReturn = [&](const ObservedCommandRow& row)
    {
        return row.sourceActorId == rig.player->ActorId() && row.textId == 33007U;
    };
    REQUIRE(std::count_if(rows.begin(), rows.end(), isReturn) == 1);
    const auto returned = std::find_if(rows.begin(), rows.end(), isReturn);
    CHECK(returned->commandId == kParsimonyFireId);
    CHECK(returned->targetActorId == rig.player->ActorId());
    CHECK(returned->amount == expected);
    const auto isLoss = [&](const ObservedCommandRow& row)
    {
        return row.sourceActorId == rig.player->ActorId() && row.commandId == 0U &&
               row.targetActorId == rig.player->ActorId() && row.textId == 30331U && row.effectId == (kStatusLossRowType | kParsimonyStatusId);
    };
    CHECK(std::count_if(rows.begin(), rows.end(), isLoss) == 1);
    CHECK_FALSE(rig.player->statusEffects.Has(ToEffectId(kParsimonyStatusId - 200000U)));
    CHECK(std::none_of(rig.player->character->statusEffects.begin(), rig.player->character->statusEffects.end(), [](const auto& row)
                       {
                           return row.statusId == kParsimonyStatusId;
                       }));

    // The next Fire pays the full cost and returns nothing.
    const std::uint32_t second = rig.Mp();
    const auto          again  = CompletePlayerSpell(rig.runtime, *rig.player, kParsimonyFireId, kParsimonyMobA, 40000U);
    REQUIRE(again.finalized);
    CHECK(rig.Mp() == second - fullCost);
    const auto againRows = ReadCommandResultRows(again.clientSends);
    CHECK(std::none_of(againRows.begin(), againRows.end(), isReturn));
}

TEST_CASE("real Parsimony is spent by a Fire that hits nothing", "[map][lua][spells][parsimony][action-runtime]")
{
    using namespace bahamut::map;
    ParsimonyRig rig;
    rig.GrantParsimony(1000U);
    rig.player->battleCommandReadyAt.clear();
    // Every target fully resists.
    sol::state_view(rig.host.RawState()).script("bahamut.combat.magicHitRate.rollResist = function() return 4, 0 end");

    const auto fire = rig.runtime.BattleCommands().Lookup(kParsimonyFireId);
    REQUIRE(fire.has_value());
    const std::uint32_t before = rig.Mp();
    const auto          done   = CompletePlayerSpell(rig.runtime, *rig.player, kParsimonyFireId, kParsimonyMobA, 20000U);
    REQUIRE(done.finalized);
    CHECK(rig.Mp() == before - CalculateSpellCost(50U, fire->mpCost) / 2U);
    const auto rows = ReadCommandResultRows(done.clientSends);
    CHECK(std::none_of(rows.begin(), rows.end(), [&](const ObservedCommandRow& row)
                       {
                           return row.textId == 33007U;
                       }));
    CHECK(std::count_if(rows.begin(), rows.end(), [&](const ObservedCommandRow& row)
                        {
                            return row.textId == 30331U && row.effectId == (kStatusLossRowType | kParsimonyStatusId);
                        }) == 1);
    CHECK_FALSE(rig.player->statusEffects.Has(ToEffectId(kParsimonyStatusId - 200000U)));
    CHECK(rig.runtime.Mobs().GetOrCreate(kParsimonyMobA).hp == 5000U);
}

TEST_CASE("real Parsimony pays nothing when its instance expired or was replaced before completion", "[map][lua][spells][parsimony][action-runtime]")
{
    using namespace bahamut::map;
    const bool replaced = GENERATE(false, true);
    CAPTURE(replaced);
    ParsimonyRig        rig;
    const std::uint64_t generation = rig.GrantParsimony(1000U).instanceGeneration;
    rig.player->battleCommandReadyAt.clear();

    const auto fire = rig.runtime.BattleCommands().Lookup(kParsimonyFireId);
    REQUIRE(fire.has_value());
    const std::uint32_t halfCost = CalculateSpellCost(50U, fire->mpCost) / 2U;
    const std::uint32_t before   = rig.Mp();
    const auto          started  = rig.runtime.ProcessCommandRequest(rig.player->sessionId, kParsimonyFireId, kParsimonyMobA, 20000U);
    REQUIRE(started.Succeeded());
    CHECK(rig.player->activeBattleCommand.CurrentRequest().parsimonyGeneration == generation);

    const EffectId id       = ToEffectId(kParsimonyStatusId - 200000U);
    std::uint64_t  survivor = generation;
    if (replaced)
    {
        StatusEffect fresh = *rig.player->statusEffects.Get(id);
        REQUIRE(rig.player->statusEffects.Remove(id));
        REQUIRE(rig.player->statusEffects.Add(fresh) == AddResult::Applied);
        survivor = rig.player->statusEffects.Get(id)->instanceGeneration;
        REQUIRE(survivor != generation);
    }
    else
    {
        // Expired but not yet ticked away.
        const_cast<StatusEffect*>(rig.player->statusEffects.Get(id))->appliedAt = 1U;
        REQUIRE(rig.player->statusEffects.Get(id)->IsExpired(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count())));
    }

    const auto completed = rig.runtime.TickBattleCommandsAt(rig.player->sessionId, 20000U + fire->castTimeMs + 1000U);
    REQUIRE(completed.finalized);
    const auto rows = ReadCommandResultRows(completed.clientSends);
    CHECK(rig.Mp() == before - halfCost);
    CHECK(std::none_of(rows.begin(), rows.end(), [&](const ObservedCommandRow& row)
                       {
                           return row.textId == 33007U || (row.textId == 30331U && row.effectId == (kStatusLossRowType | kParsimonyStatusId));
                       }));
    const auto* left = rig.player->statusEffects.Get(id);
    REQUIRE(left != nullptr);
    CHECK(left->instanceGeneration == survivor);
}

TEST_CASE("an interrupted Fire keeps Parsimony and the next completed Fire spends it", "[map][lua][spells][parsimony][action-runtime]")
{
    using namespace bahamut::map;
    ParsimonyRig        rig;
    const std::uint64_t generation = rig.GrantParsimony(1000U).instanceGeneration;
    rig.player->battleCommandReadyAt.clear();

    const auto fire = rig.runtime.BattleCommands().Lookup(kParsimonyFireId);
    REQUIRE(fire.has_value());
    const std::uint32_t before  = rig.Mp();
    const auto          started = rig.runtime.ProcessCommandRequest(rig.player->sessionId, kParsimonyFireId, kParsimonyMobA, 20000U);
    REQUIRE(started.Succeeded());
    REQUIRE(rig.player->activeBattleCommand.CurrentState() == BattleCommandState::Casting);
    // Hits at fixed ticks until the deterministic interrupt roll lands.
    for (std::uint64_t at = 20001U; at < 20041U && rig.player->activeBattleCommand.CurrentState() == BattleCommandState::Casting; ++at)
    {
        REQUIRE(rig.runtime.SetActorHp(rig.player->sessionId, 1000U).Succeeded());
        REQUIRE(rig.runtime.DamagePlayer(rig.seed.sessionId, kParsimonyMobA, 200U, at).Succeeded());
    }
    CHECK(rig.player->activeBattleCommand.CurrentState() == BattleCommandState::Idle);
    const auto aborted = rig.runtime.TickBattleCommandsAt(rig.player->sessionId, 20000U + fire->castTimeMs + 1000U);
    CHECK_FALSE(aborted.finalized);
    CHECK(rig.Mp() == before);
    const auto* kept = rig.player->statusEffects.Get(ToEffectId(kParsimonyStatusId - 200000U));
    REQUIRE(kept != nullptr);
    CHECK(kept->instanceGeneration == generation);

    const auto done = CompletePlayerSpell(rig.runtime, *rig.player, kParsimonyFireId, kParsimonyMobA, 40000U);
    REQUIRE(done.finalized);
    const auto rows = ReadCommandResultRows(done.clientSends);
    CHECK(std::count_if(rows.begin(), rows.end(), [&](const ObservedCommandRow& row)
                        {
                            return row.textId == 33007U;
                        }) == 1);
    CHECK_FALSE(rig.player->statusEffects.Has(ToEffectId(kParsimonyStatusId - 200000U)));
}

TEST_CASE("loaded Kobold Acolyte spell list selects and completes shared leaves", "[map][lua][spells][action-runtime]")
{
    using namespace bahamut::map;
    const std::string_view shellPhase   = GENERATE("none", "active", "removed");
    const bool             shellProfile = shellPhase != "none";
    const bool             shellActive  = shellPhase == "active";
    auto                   seed         = luaFixtures::MakeSession();
    seed.character->currentZoneId       = 128U;
    seed.character->statusEffects.clear();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    ZoneRegistry                                              zones;
    ZoneDefinition                                            zone;
    zone.id        = 128U;
    zone.zoneName  = "sea0Field01";
    zone.classPath = "/Area/Zone/ZoneMasterSeaS0";
    REQUIRE(zones.AddZone(std::move(zone)) == ZoneRegistryError::None);
    bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime     lua(host);
    SeededMapRuntime      runtime(zones, lua);
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    PrepareSpellCaster(runtime, *player);
    const auto plan = PlanLoginZoneIn(*player, zones);
    REQUIRE(plan.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, plan).Succeeded());
    if (shellProfile)
    {
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223130U, 1U, 45U, 300U, 0U).Succeeded());
        CHECK(RecordedStatusModifierTotal(*player, 23130U) == 45);
        if (!shellActive)
        {
            REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, player->ActorId(), 223130U).Succeeded());
            CHECK_FALSE(player->statusEffects.Has(ToEffectId(23130U)));
            CHECK(RecordedStatusModifierTotal(*player, 23130U) == 0);
        }
    }

    data::Population population;
    population.pools = data::pools::Dataset::Decode(data::ReadFile("data/mob_pools.yaml"));
    auto placements  = ProductionMobPlacements(128U);
    std::erase_if(placements.spawns, [](const auto& spawn)
                  {
                      return spawn.id != 128347U;
                  });
    population.zones.push_back(std::move(placements));
    population.actorClasses.emplace(2106601U, data::ActorClass{});
    const auto loaded = QueryAmbientMobs{ population }.GetAmbientMobRows();
    REQUIRE(loaded.Succeeded());
    REQUIRE(loaded.rows.size() == 1U);
    CHECK(loaded.rows.front().spellListId == 3U);
    auto spawns = BuildAmbientMobSpawns(loaded.rows, {}, zones);
    REQUIRE(spawns.size() == 1U);
    const auto casterId           = spawns.front().spawn.actorId;
    spawns.front().spawn.position = { 15.0, 0.0, 0.0, 0.0 };
    spawns.front().roams          = false;
    runtime.SetAmbientMobSpawns(std::move(spawns));
    const auto lists = QueryMobSpellLists{}.GetMobSpellLists();
    REQUIRE(lists.Succeeded());
    runtime.SetMobSpellLists(lists.catalog);
    REQUIRE(runtime.Mobs().Get(casterId) != nullptr);
    auto& caster = runtime.Mobs().GetOrCreate(casterId);
    REQUIRE(caster.spellId == 0U);
    REQUIRE(caster.spellListId == 3U);
    REQUIRE(caster.level >= 37U);
    REQUIRE(caster.level <= 39U);
    constexpr std::array<std::uint16_t, 3> expectedHp = { 1246, 1331, 1421 };
    constexpr std::array<std::uint16_t, 3> expectedMp = { 6450, 6800, 7150 };
    CHECK(caster.hpMax == expectedHp[caster.level - 37U]);
    CHECK(caster.mpMax == expectedMp[caster.level - 37U]);
    REQUIRE(caster.mp == caster.mpMax);
    const auto initialMp   = caster.mp;
    const auto stoneCost   = CalculateSpellCost(caster.level, 75);
    const auto stoneraCost = CalculateSpellCost(caster.level, 150);
    REQUIRE(initialMp > stoneCost + stoneraCost);
    caster.combatDecisionDraw = []
    {
        return 0.0;
    };
    caster.magicAccuracy  = 1000U;
    caster.currentAIState = MobAIState::Engaged;
    caster.enmity.AddEnmity(player->ActorId(), 100.0);
    sol::state_view state(host.RawState());
    state.script(R"(
        require('combat.magic_damage')
        math.random = function() return 0.5 end
        local priorDefense = bahamut.combat.magicDamage.defensePower
        local priorCalculate = bahamut.combat.magicDamage.calculate
        bahamut.combat.magicDamage.defensePower = function(element, resistance)
            lastShellResistance = resistance
            lastShellDefense = priorDefense(element, resistance)
            return lastShellDefense
        end
        bahamut.combat.magicDamage.calculate = function(potency, attack, defense, sourceLevel, targetLevel, isMob)
            local result = priorCalculate(potency, attack, defense, sourceLevel, targetLevel, isMob)
            lastShellDamage = result
            lastUnresistedDamage = priorCalculate(potency, attack, priorDefense(0, 0), sourceLevel, targetLevel, isMob)
            return result
        end
    )");

    SECTION("an allied caster casts its behavior list at a hostile mob")
    {
        constexpr std::uint32_t kFoeActorId       = 0x9f0U;
        constexpr std::uint32_t kConjurerBehavior = 7023U;
        MobState&               foe               = runtime.Mobs().GetOrCreate(kFoeActorId);
        foe.actorId                               = kFoeActorId;
        foe.classId                               = 2201407U;
        foe.zoneId                                = caster.zoneId;
        // The Lv37-39 caster's Stone gains the full downhill level multiplier at Lv1.
        foe.hpMax          = 10000U;
        foe.hp             = 10000U;
        foe.position       = { caster.position.x - 2.0, 0.0, 0.0, 0.0 };
        foe.homePosition   = foe.position;
        foe.isHostile      = true;
        foe.currentAIState = MobAIState::Engaged;
        MobSpellListCatalog behavior;
        behavior.Add(kConjurerBehavior, 27355U);
        runtime.SetMobSpellLists(std::move(behavior));
        caster.enmity.Reset();
        caster.enmity.AddEnmity(kFoeActorId, 100.0);

        caster.isHostile   = false;
        caster.allegiance  = kPlayerTargetingAllegiance;
        caster.spellListId = kConjurerBehavior;
        caster.nextCastMs  = 0U;
        REQUIRE(runtime.TickMobAt(casterId, 200U).Succeeded());
        REQUIRE(caster.casting);
        CHECK(caster.spellId == 27355U);
        CHECK(caster.castTarget.has_value());
        REQUIRE(runtime.TickMobAt(casterId, 2200U).Succeeded());
        CHECK_FALSE(caster.casting);
        CHECK(foe.hp > 0U);
        CHECK(foe.hp < 10000U);
        CHECK(player->Hp() == 1000U);

        // Out of MP the ally keeps fighting in melee instead of holding the caster ring.
        const auto hpAfterStone = foe.hp;
        caster.mp               = 0U;
        caster.activeBattleCommand.MarkAttacked(2200U);
        REQUIRE(runtime.TickMobAt(casterId, 2200U + caster.combatDelayMs).Succeeded());
        CHECK_FALSE(caster.casting);
        CHECK(foe.hp < hpAfterStone);
        return;
    }
    SECTION("unknown lists and wrong command families refuse without a cast")
    {
        caster.spellListId = 9999U;
        const auto unknown = runtime.TickMobAt(casterId, 100U);
        CHECK_FALSE(caster.casting);
        CHECK(caster.spellId == 0U);
        MobSpellListCatalog invalid;
        invalid.Add(9999U, 23511U);
        // Fira is a class spell outside the hostile mob allowlist.
        invalid.Add(9999U, 27311U);
        runtime.SetMobSpellLists(std::move(invalid));
        caster.nextCastMs      = 0U;
        const auto wrongFamily = runtime.TickMobAt(casterId, 200U);
        CHECK_FALSE(caster.casting);
        CHECK(player->Hp() == 1000U);
        return;
    }
    SECTION("insufficient MP refuses admission without changing the pool")
    {
        caster.mp = 100U;
        REQUIRE(runtime.TickMobAt(casterId, 100U).Succeeded());
        CHECK_FALSE(caster.casting);
        CHECK(caster.mp == 100U);
        CHECK(caster.spellReadyAt.empty());
        CHECK(player->Hp() == 1000U);
        return;
    }
    // Only spells move the player's HP from here. The caster closes in between casts.
    caster.noAutoAttack = true;
    // Keep one ready candidate for each cast.
    caster.spellReadyAt[27356U] = 8000U;
    const auto start            = runtime.TickMobAt(casterId, 100U);
    REQUIRE(caster.casting);
    CHECK(caster.spellId == 27355U);
    CHECK(caster.castMs == 2000U);
    CHECK(caster.spellReadyAt.at(27355U) == 8100U);
    CHECK(caster.nextCastMs == 15100U);
    CHECK(caster.postSpellAbilityReadyAt == 8100U);
    CHECK(caster.mp == initialMp);
    const auto originalPosition = caster.position;
    const auto early            = runtime.TickMobAt(casterId, 2099U);
    CHECK(player->Hp() == 1000U);
    CHECK(caster.position.x == originalPosition.x);
    CHECK(caster.position.z == originalPosition.z);
    CHECK(early.clientSends.empty());
    const auto completed = runtime.TickMobAt(casterId, 2100U);
    CHECK_FALSE(caster.casting);
    CHECK_FALSE(caster.castTarget.has_value());
    CHECK(player->Hp() < 1000U);
    CHECK(caster.mp == initialMp - stoneCost);
    CHECK(state["lastShellResistance"].get<double>() == (shellActive ? 45.0 : 0.0));
    CHECK(std::abs(state["lastShellDefense"].get<double>() - (shellActive ? 45.0 : 0.0)) < 1e-9);
    CHECK(state["lastShellDamage"].get<double>() > 0.0);
    CHECK(state["lastShellDamage"].get<double>() <= state["lastUnresistedDamage"].get<double>());
    CHECK(std::count_if(completed.clientSends.begin(), completed.clientSends.end(), [&](const auto& packet)
                        {
                            if (packet.header.sourceId != casterId ||
                                !HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty))
                            {
                                return false;
                            }
                            const auto mp = FindProperty(packet, "charaWork.parameterSave.mp");
                            return mp.has_value() && mp->size == sizeof(std::uint16_t) &&
                                   ReadUInt16At(packet.payload, mp->valueOffset) == initialMp - stoneCost;
                        }) == 1);
    CHECK(caster.spellReadyAt.at(27355U) == 8100U);
    const auto hpAfter = player->Hp();
    SECTION("fresh engagement bypasses only the shared spell timer")
    {
        caster.enmity.Reset();
        REQUIRE(runtime.TickMobAt(casterId, 2101U).Succeeded());
        caster.spellReadyAt[27356U] = 0U;
        caster.enmity.AddEnmity(player->ActorId(), 100.0);
        REQUIRE(runtime.TickMobAt(casterId, 2102U).Succeeded());
        REQUIRE(runtime.TickMobAt(casterId, 2103U).Succeeded());
        REQUIRE(caster.casting);
        CHECK(caster.spellId == 27356U);
        CHECK(caster.spellReadyAt.at(27355U) == 8100U);
        CHECK(caster.nextCastMs == 17103U);
        return;
    }
    const auto next = runtime.TickMobAt(casterId, 2101U);
    CHECK_FALSE(caster.casting);
    CHECK(player->Hp() == hpAfter);
    // Stone is ready again at 8100, but the shared 15 s spell cooldown holds until 15100.
    const auto beforeSharedReady = runtime.TickMobAt(casterId, 15099U);
    CHECK_FALSE(caster.casting);
    caster.spellReadyAt[27355U] = 30000U;
    const auto sharedReady      = runtime.TickMobAt(casterId, 15100U);
    REQUIRE(caster.casting);
    CHECK(caster.spellId == 27356U);
    CHECK(caster.nextCastMs == 30100U);
    CHECK(player->Hp() == hpAfter);
    const auto second = runtime.TickMobAt(casterId, 18100U);
    CHECK_FALSE(caster.casting);
    CHECK(player->Hp() < hpAfter);
    CHECK(caster.spellReadyAt.at(27356U) == 18100U + caster.recastMs);
    CHECK(caster.mp == initialMp - stoneCost - stoneraCost);
    const auto hpAfterSecond = player->Hp();
    const auto repeated      = runtime.TickMobAt(casterId, 18100U);
    CHECK_FALSE(caster.casting);
    CHECK(player->Hp() == hpAfterSecond);
    CHECK(caster.mp == initialMp - stoneCost - stoneraCost);
    const auto beforeReady = runtime.TickMobAt(casterId, 30099U);
    CHECK_FALSE(caster.casting);
    caster.spellReadyAt[27356U] = 60000U;
    const auto ready            = runtime.TickMobAt(casterId, 30100U);
    REQUIRE(caster.casting);
    CHECK(caster.spellId == 27355U);
    CHECK(caster.nextCastMs == 45100U);
    CHECK(caster.spellReadyAt.at(27355U) == 38100U);

    SECTION("leash cancels a selected production spell")
    {
        caster.position.x = caster.homePosition.x + 51.0;
        const auto leash  = runtime.TickMobAt(casterId, 30200U);
        CHECK_FALSE(caster.casting);
        CHECK_FALSE(caster.castTarget.has_value());
        CHECK(caster.spellReadyAt.at(27355U) == 38100U);
        CHECK(player->Hp() == hpAfterSecond);
    }
    SECTION("positive damage interrupts a loaded selected spell without a late effect")
    {
        // The interrupt applies at any point of the cast, here 95 percent in.
        caster.castStartMs        = static_cast<std::uint64_t>(
                                        std::chrono::duration_cast<std::chrono::milliseconds>(
                                            std::chrono::system_clock::now().time_since_epoch())
                                            .count()) -
                                    caster.castMs * 95U / 100U;
        caster.attackMagicPotency = 0U;
        bool sawInterruptRow      = false;
        for (std::uint32_t hit = 0U; hit < 40U && !sawInterruptRow; ++hit)
        {
            // The roll is a clock hash capped at 95 percent; repeat on a new
            // millisecond until it lands.
            std::this_thread::sleep_for(std::chrono::milliseconds{ 2 });
            caster.hp              = caster.hpMax;
            const auto interrupted = runtime.DamageMob(
                casterId, player->ActorId(), 50U, DamageActionType::Skill, false, 1U, true, true);
            REQUIRE(interrupted.Succeeded());
            for (const auto& packet : interrupted.clientSends)
            {
                if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
                    ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultSourceActorOffset) == casterId &&
                    ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultAnimationOffset) == 0x7F000063U)
                {
                    sawInterruptRow = true;
                    // Mob casters send no interrupt text.
                    CHECK(ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == 0U);
                    CHECK(ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultCommandIdOffset) == 27355U);
                    CHECK(ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultX01TargetIdOffset) == casterId);
                }
            }
        }
        CHECK(sawInterruptRow);
        CHECK_FALSE(caster.casting);
        CHECK_FALSE(caster.castTarget.has_value());
        CHECK(caster.spellReadyAt.at(27355U) == 38100U);
        CHECK(caster.nextCastMs == 45100U);
        CHECK(caster.mp == initialMp - stoneCost - stoneraCost);
        const auto late = runtime.TickMobAt(casterId, 32100U);
        CHECK(player->Hp() == hpAfterSecond);
        CHECK_FALSE(caster.casting);
        const auto retry = runtime.TickMobAt(casterId, 45100U);
        CHECK(caster.casting);
        CHECK(caster.spellId == 27355U);
        CHECK(caster.spellReadyAt.at(27355U) == 53100U);
    }
    SECTION("a replaced target registration cannot receive the old spell")
    {
        ++player->registrationGeneration;
        const auto stale = runtime.TickMobAt(casterId, 32100U);
        CHECK_FALSE(caster.casting);
        CHECK_FALSE(caster.castTarget.has_value());
        CHECK(player->Hp() == hpAfterSecond);
    }
}

TEST_CASE("Regen on a mob uses the production status and three second tick path", "[map][lua][effects][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    PrepareSpellCaster(runtime, *player);
    REQUIRE(player->character->parameters.enhancementMagicPotency == 10U);
    sol::state_view state(host.RawState());
    state.script("math.random = function() error('beneficial Regen must not roll to land') end");
    constexpr std::uint32_t mobId = 0x40001001U;
    auto&                   mob   = runtime.Mobs().GetOrCreate(mobId);
    mob.zoneId                    = player->zoneId;
    mob.hp                        = 50U;
    mob.hpMax                     = 100U;
    mob.position                  = { 1.0, 0.0, 0.0, 0.0 };
    mob.isHostile                 = false;
    const auto cast               = CompletePlayerSpell(runtime, *player, 27358U, mobId, 1000U);
    REQUIRE(cast.Succeeded());
    const auto* regen = mob.statusEffects.Get(ToEffectId(23180U));
    REQUIRE(regen != nullptr);
    CHECK(regen->magnitude == 1U);
    CHECK(regen->sourceActorId == player->ActorId());
    CHECK(regen->tickIntervalMs == 3000U);
    CHECK(regen->durationMs == 45000U);
    CHECK(regen->lastTickAt == regen->appliedAt);
    CHECK(regen->ToCharacterRow().statusId == 223180U);
    const auto appliedAt          = regen->appliedAt;
    const auto originalGeneration = regen->instanceGeneration;
    CHECK(mob.hp == 50U);
    const auto early = runtime.TickMobAt(mobId, appliedAt + 2999U);
    CHECK(mob.hp == 50U);
    const auto due = runtime.TickMobAt(mobId, appliedAt + 3000U);
    CHECK(mob.hp == 51U);
    CHECK_FALSE(due.clientSends.empty());
    CHECK(std::any_of(due.clientSends.begin(), due.clientSends.end(), [](const auto& packet)
                      {
                          return packet.header.sourceId == mobId &&
                                 HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty);
                      }));
    const auto repeated = runtime.TickMobAt(mobId, appliedAt + 3000U);
    CHECK(mob.hp == 51U);
    CHECK(repeated.clientSends.empty());
    const auto large = runtime.TickMobAt(mobId, appliedAt + 33000U);
    CHECK(mob.hp == 52U);
    CHECK(mob.statusEffects.Get(ToEffectId(23180U))->tickCount == 2U);

    SECTION("expiry retains the existing single due tick before removal")
    {
        const auto expired = runtime.TickMobAt(mobId, appliedAt + 45000U);
        CHECK(mob.hp == 53U);
        CHECK_FALSE(mob.statusEffects.Has(ToEffectId(23180U)));
        CHECK(std::any_of(expired.clientSends.begin(), expired.clientSends.end(), [](const auto& packet)
                          {
                              return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorStatusAll);
                          }));
        const auto after = runtime.TickMobAt(mobId, appliedAt + 48000U);
        CHECK(mob.hp == 53U);
    }
    SECTION("reapplication replaces the contribution and restarts the schedule")
    {
        player->actorModifiers.push_back({ player->ActorId(), 25U, 178 });
        const auto refreshed = CompletePlayerSpell(runtime, *player, 27358U, mobId, appliedAt + 34000U);
        REQUIRE(refreshed.Succeeded());
        const auto* replacement = mob.statusEffects.Get(ToEffectId(23180U));
        REQUIRE(replacement != nullptr);
        CHECK(replacement->instanceGeneration != originalGeneration);
        CHECK(replacement->magnitude == 8U);
        CHECK(replacement->sourceActorId == player->ActorId());
        CHECK(mob.statusEffects.Size() == 1U);
        const auto resetAt = replacement->appliedAt;
        const auto before  = runtime.TickMobAt(mobId, resetAt + 2999U);
        CHECK(mob.hp == 52U);
        const auto tick = runtime.TickMobAt(mobId, resetAt + 3000U);
        CHECK(mob.hp == 60U);
        REQUIRE(mob.statusEffects.Remove(ToEffectId(23180U)));
        const auto removed = runtime.TickMobAt(mobId, resetAt + 6000U);
        CHECK(mob.hp == 60U);
    }
    SECTION("dead and ended registrations receive no periodic healing")
    {
        mob.currentAIState = MobAIState::Dead;
        mob.hp             = 0U;
        const auto dead    = runtime.TickMobAt(mobId, appliedAt + 36000U);
        REQUIRE(runtime.Mobs().Get(mobId) != nullptr);
        CHECK(runtime.Mobs().Get(mobId)->hp == 0U);
        runtime.Mobs().Remove(mobId);
        auto& replacement    = runtime.Mobs().GetOrCreate(mobId);
        replacement.zoneId   = player->zoneId;
        replacement.hp       = 10U;
        replacement.hpMax    = 100U;
        const auto endedTick = runtime.TickMobAt(mobId, appliedAt + 39000U);
        CHECK(replacement.hp == 10U);
        CHECK(replacement.statusEffects.Empty());
    }
}

TEST_CASE("Stoneskin absorbs magic once before reductions and positive damage wake", "[map][lua][effects][action-runtime]")
{
    using namespace bahamut::map;
    for (const bool mobRecipient : { false, true })
    {
        DYNAMIC_SECTION("mob recipient " << mobRecipient)
        {
            RealLuaActionRuntime application;
            auto& [seed, dbInterface, zones, host, lua, runtime] = application;
            REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
            auto* player = runtime.Sessions().GetSession(seed.sessionId);
            REQUIRE(player != nullptr);
            PrepareSpellCaster(runtime, *player);
            REQUIRE(player->character->parameters.enhancementMagicPotency == 10U);
            player->actorModifiers.push_back({ player->ActorId(), 25U, 100 });
            constexpr std::uint32_t mobId = 0x40001001U;
            auto&                   mob   = runtime.Mobs().GetOrCreate(mobId);
            mob.zoneId                    = player->zoneId;
            mob.hp = mob.hpMax   = 1000U;
            mob.position         = { 1.0, 0.0, 0.0, 0.0 };
            mob.isHostile        = false;
            const auto recipient = mobRecipient ? mobId : player->ActorId();
            const auto cast      = CompletePlayerSpell(runtime, *player, 27350U, recipient, 1000U);
            REQUIRE(cast.Succeeded());
            auto&      effects  = mobRecipient ? mob.statusEffects : player->statusEffects;
            const auto shieldId = ToEffectId(23133U);
            REQUIRE(effects.Get(shieldId) != nullptr);
            CHECK(effects.Get(shieldId)->magnitude == 172U);
            if (mobRecipient)
            {
                CHECK(mob.mobModifiers.at(129U) == 172);
            }
            const auto hp = [&]
            {
                return mobRecipient ? mob.hp : player->Hp();
            };
            const auto damage = [&](std::uint32_t amount, DamageActionType kind = DamageActionType::Spell, bool ranged = false, std::uint8_t direction = 1U)
            {
                if (mobRecipient)
                {
                    return runtime.DamageMob(mobId, player->ActorId(), amount, kind, ranged, direction).actualDamageTaken;
                }
                return runtime.DamagePlayer(player->sessionId, mobId, amount, 10000U, kind, ranged, direction).actualDamageTaken;
            };
            if (mobRecipient)
            {
                CharacterStatusEffect sleep{ 228001U, 30U, 0U, 0U, 1U, 0U };
                mob.statusEffects.Add(StatusEffect::FromCharacterRow(sleep, 1000U));
                mob.mobModifiers[137U] = 50;
                mob.mobModifiers[52U]  = 1;
                mob.mobModifiers[152U] = 50;
            }
            else
            {
                REQUIRE(runtime.AddActorStatusEffect(player->sessionId, recipient, 228001U, 1U, 0U, 30U, 0U).Succeeded());
                player->actorModifiers.push_back({ recipient, 137U, 50 });
                player->actorModifiers.push_back({ recipient, 52U, 1 });
                player->actorModifiers.push_back({ recipient, 152U, 50 });
            }
            CHECK(damage(0U) == 0U);
            CHECK(effects.Get(shieldId)->magnitude == 172U);
            CHECK(damage(50U) == 0U);
            REQUIRE(effects.Get(shieldId) != nullptr);
            CHECK(effects.Get(shieldId)->magnitude == 122U);
            CHECK(effects.Has(ToEffectId(28001U)));
            CHECK(hp() == 1000U);
            SECTION("partial absorption precedes magic reduction and wakes only final positive damage")
            {
                CHECK(damage(138U) == 8U);
                CHECK_FALSE(effects.Has(shieldId));
                CHECK_FALSE(effects.Has(ToEffectId(28001U)));
                CHECK(hp() == 992U);
                CHECK((mobRecipient ? player->Hp() : mob.hp) == 1000U);
                if (mobRecipient)
                {
                    CHECK_FALSE(mob.mobModifiers.contains(129U));
                }
            }
            SECTION("exact exhaustion removes the shield without waking sleep")
            {
                CHECK(damage(122U) == 0U);
                CHECK_FALSE(effects.Has(shieldId));
                CHECK(effects.Has(ToEffectId(28001U)));
                CHECK(hp() == 1000U);
                CHECK(damage(2U) == 1U);
                CHECK_FALSE(effects.Has(ToEffectId(28001U)));
                CHECK(hp() == 999U);
            }
            SECTION("ranged and rear physical hits are absorbed like any other")
            {
                CHECK(damage(10U, DamageActionType::Skill, true) == 0U);
                CHECK(effects.Get(shieldId)->magnitude == 112U);
                CHECK(damage(10U, DamageActionType::Skill, false, 4U) == 0U);
                CHECK(effects.Get(shieldId)->magnitude == 102U);
                CHECK(damage(10U, DamageActionType::Skill) == 0U);
                CHECK(effects.Get(shieldId)->magnitude == 92U);
                CHECK(hp() == 1000U);
            }
        }
    }
}

TEST_CASE("actual Stone completion consumes player and mob Stoneskin exactly once", "[map][lua][spells][effects][action-runtime]")
{
    using namespace bahamut::map;
    for (const bool mobRecipient : { false, true })
    {
        CAPTURE(mobRecipient);
        RealLuaActionRuntime application;
        auto& [seed, dbInterface, zones, host, lua, runtime] = application;
        REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
        auto* player = runtime.Sessions().GetSession(seed.sessionId);
        REQUIRE(player != nullptr);
        PrepareSpellCaster(runtime, *player);
        REQUIRE(player->character->parameters.enhancementMagicPotency == 10U);
        player->character->parameters.intelligence = 0U;
        player->intelligence                       = 0U;
        player->character->parameters.mind         = 0U;
        player->mind                               = 0U;
        player->character->parameters.mp = player->character->parameters.mpMax = 1400U;
        player->attackMagicPotencyBonus                                        = 0U;
        player->magicAccuracy                                                  = 1000U;
        player->magicEvasion                                                   = 0U;
        player->actorModifiers.push_back({ player->ActorId(), 25U, 100 });
        const auto plan = PlanLoginZoneIn(*player, zones);
        REQUIRE(plan.Succeeded());
        REQUIRE(runtime.Players().AddOrMovePlayer(*player, plan).Succeeded());
        constexpr std::uint32_t mobId = 0x40001001U;
        auto&                   mob   = runtime.Mobs().GetOrCreate(mobId);
        mob.zoneId                    = player->zoneId;
        mob.hp = mob.hpMax = 1000U;
        mob.level          = 50U;
        mob.mp = mob.mpMax   = 2000U;
        mob.magicAccuracy    = 1000U;
        mob.position         = { 15.0, 0.0, 0.0, 0.0 };
        mob.homePosition     = mob.position;
        mob.isHostile        = false;
        const auto recipient = mobRecipient ? mobId : player->ActorId();
        const auto shield    = CompletePlayerSpell(runtime, *player, 27350U, recipient, 1000U);
        REQUIRE(shield.Succeeded());
        auto& effects = mobRecipient ? mob.statusEffects : player->statusEffects;
        REQUIRE(effects.Get(ToEffectId(23133U)) != nullptr);
        REQUIRE(effects.Get(ToEffectId(23133U))->magnitude == 172U);
        mob.isHostile = true;
        sol::state_view state(host.RawState());
        state.script("math.random = function() return 0.5 end");
        const auto checkStoneResult = [&](const std::vector<bahamut::protocol::SubPacket>& sends,
                                          std::uint16_t                                    amount)
        {
            using namespace bahamut::protocol::map;
            const auto isStoneResult = [&](const auto& packet)
            {
                return (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) ||
                        HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX10)) &&
                       ReadUInt16At(packet.payload, kCommandResultCommandIdOffset) == 27355U;
            };
            REQUIRE(std::count_if(sends.begin(), sends.end(), isStoneResult) == 1);
            const auto result = std::find_if(sends.begin(), sends.end(), isStoneResult);
            CHECK(ReadUInt32At(result->payload, kCommandResultSourceActorOffset) ==
                  (mobRecipient ? player->ActorId() : mobId));
            // A kill adds the defeat row after the damage row.
            const bool x10 = HasOpcode(*result, bahamut::protocol::MapServerOpcode::CommandResultX10);
            if (x10)
            {
                CHECK(ReadUInt32At(result->payload, kCommandResultCountOffset) == 2U);
                CHECK(ReadUInt16At(result->payload, kCommandResultX10TextIdsOffset + 2U) == 30116U);
            }
            CHECK(ReadUInt32At(result->payload, x10 ? kCommandResultX10TargetIdsOffset : kCommandResultX01TargetIdOffset) == recipient);
            CHECK(ReadUInt16At(result->payload, x10 ? kCommandResultX10AmountsOffset : kCommandResultX01AmountOffset) == amount);
            CHECK(ReadUInt16At(result->payload, x10 ? kCommandResultX10TextIdsOffset : kCommandResultX01TextIdOffset) == 30301U);
        };
        // Stone rounds 0.95 * 1.1 * 237.47 * (0.5 * 240 / 291.25) to 102 for
        // a zero-stat Conjurer and 248 at mob ratio 1, with zero resistance.
        // The 172 shield leaves 70 after the first player hit and breaks on the second.
        const std::array<std::uint16_t, 6> finalDamage =
            mobRecipient ? std::array<std::uint16_t, 6>{ 0U, 32U, 102U, 102U, 102U, 102U }
                         : std::array<std::uint16_t, 6>{ 76U, 248U, 248U, 248U, 248U, 248U };
        const std::array<std::uint32_t, 6> remainingShield =
            mobRecipient ? std::array<std::uint32_t, 6>{ 70U, 0U, 0U, 0U, 0U, 0U }
                         : std::array<std::uint32_t, 6>{ 0U, 0U, 0U, 0U, 0U, 0U };
        const std::array<std::uint32_t, 6> remainingHp =
            mobRecipient ? std::array<std::uint32_t, 6>{ 1000U, 968U, 866U, 764U, 662U, 0U }
                         : std::array<std::uint32_t, 6>{ 924U, 676U, 428U, 180U, 1U, 0U };
        if (mobRecipient)
        {
            for (std::size_t index = 0; index < finalDamage.size(); ++index)
            {
                CAPTURE(index);
                if (index == 5U)
                {
                    mob.hp = 10U;
                }
                const auto now       = 10000U + static_cast<std::uint64_t>(index) * 30000U;
                const auto completed = CompletePlayerSpell(runtime, *player, 27355U, mobId, now);
                REQUIRE(completed.Succeeded());
                checkStoneResult(completed.clientSends, finalDamage[index]);
                CHECK(mob.hp == remainingHp[index]);
                if (remainingShield[index] != 0U)
                {
                    REQUIRE(effects.Get(ToEffectId(23133U)) != nullptr);
                    CHECK(effects.Get(ToEffectId(23133U))->magnitude == remainingShield[index]);
                }
                else
                {
                    CHECK_FALSE(effects.Has(ToEffectId(23133U)));
                }
                const auto repeat = runtime.TickBattleCommandsAt(player->sessionId, now + 3000U);
                CHECK_FALSE(repeat.finalized);
                CHECK(mob.hp == remainingHp[index]);
                if (remainingShield[index] != 0U)
                {
                    REQUIRE(effects.Get(ToEffectId(23133U)) != nullptr);
                    CHECK(effects.Get(ToEffectId(23133U))->magnitude == remainingShield[index]);
                }
            }
        }
        else
        {
            const auto lists = QueryMobSpellLists{}.GetMobSpellLists();
            REQUIRE(lists.Succeeded());
            runtime.SetMobSpellLists(lists.catalog);
            mob.combatDecisionDraw = []
            {
                return 0.0;
            };
            mob.isCaster             = true;
            mob.spellListId          = 3U;
            mob.spellReadyAt[27356U] = 1000000U;
            // Only Stone moves the player's HP. The caster closes in between casts.
            mob.noAutoAttack   = true;
            mob.currentAIState = MobAIState::Engaged;
            mob.enmity.AddEnmity(player->ActorId(), 100.0);
            for (std::size_t index = 0; index < finalDamage.size(); ++index)
            {
                CAPTURE(index);
                if (index == 4U)
                {
                    // Keep the fifth hit nonlethal so the sixth still exercises overkill.
                    player->character->parameters.hp = 249U;
                }
                if (index == 5U)
                {
                    player->character->parameters.hp = 10U;
                }
                const auto now     = 10000U + static_cast<std::uint64_t>(index) * 30000U;
                const auto started = runtime.TickMobAt(mobId, now);
                REQUIRE(started.Succeeded());
                REQUIRE(mob.casting);
                REQUIRE(mob.spellId == 27355U);
                const auto completed = runtime.TickMobAt(mobId, now + 2000U);
                REQUIRE(completed.Succeeded());
                checkStoneResult(completed.clientSends, finalDamage[index]);
                CHECK(player->Hp() == remainingHp[index]);
                if (remainingShield[index] != 0U)
                {
                    REQUIRE(effects.Get(ToEffectId(23133U)) != nullptr);
                    CHECK(effects.Get(ToEffectId(23133U))->magnitude == remainingShield[index]);
                }
                else
                {
                    CHECK_FALSE(effects.Has(ToEffectId(23133U)));
                }
                const auto repeat = runtime.TickMobAt(mobId, now + 2000U);
                REQUIRE(repeat.Succeeded());
                CHECK(player->Hp() == remainingHp[index]);
                if (remainingShield[index] != 0U)
                {
                    REQUIRE(effects.Get(ToEffectId(23133U)) != nullptr);
                    CHECK(effects.Get(ToEffectId(23133U))->magnitude == remainingShield[index]);
                }
            }
        }
    }
}

TEST_CASE("Stone resolves resistance and criticals before either Stoneskin pool", "[map][lua][spells][effects][action-runtime]")
{
    using namespace bahamut::map;

    struct Case
    {
        const char*   name;
        const char*   rolls;
        std::uint32_t playerCasterShield;
        std::uint32_t mobCasterShield;
        bool          fullResist = false;
    };

    // Zero-resistance Stone rounds 0.95 * 1.1 * 237.47 at mob ratio 1 to 248
    // and at zero-stat Conjurer ratio 0.5 * 240 / 291.25 to 102. Partial resistance
    // scales by 0.75 before rounding; criticals round the result times 1.21.
    // The 643 shield (enhancement potency 410) outlasts every landed hit.
    constexpr std::array<Case, 5> cases = { {
        { "normal", "{0.5, 0.5, 0.5}", 541U, 395U },
        { "partial resist", "{0.01, 0.5, 0.5, 0.5}", 566U, 457U },
        { "critical", "{0.5, 0.5, 0.0}", 520U, 343U },
        { "partial resist critical", "{0.01, 0.5, 0.5, 0.0}", 550U, 418U },
        { "full resist", "{0.0, 0.0, 0.0, 0.0}", 643U, 643U, true },
    } };
    for (const bool mobRecipient : { false, true })
    {
        for (const auto& test : cases)
        {
            DYNAMIC_SECTION(test.name << " mob recipient " << mobRecipient)
            {
                RealLuaActionRuntime application;
                auto& [seed, dbInterface, zones, host, lua, runtime] = application;
                REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
                auto* player = runtime.Sessions().GetSession(seed.sessionId);
                REQUIRE(player != nullptr);
                PrepareSpellCaster(runtime, *player);
                REQUIRE(player->character->parameters.enhancementMagicPotency == 10U);
                player->character->parameters.intelligence = 0U;
                player->intelligence                       = 0U;
                player->character->parameters.mind         = 0U;
                player->mind                               = 0U;
                player->character->parameters.mp = player->character->parameters.mpMax = 1400U;
                player->attackMagicPotencyBonus                                        = 0U;
                player->magicAccuracy                                                  = 1000U;
                player->magicEvasion                                                   = 0U;
                player->actorModifiers.push_back({ player->ActorId(), 25U, 400 });
                const auto plan = PlanLoginZoneIn(*player, zones);
                REQUIRE(plan.Succeeded());
                REQUIRE(runtime.Players().AddOrMovePlayer(*player, plan).Succeeded());
                constexpr std::uint32_t mobId = 0x40001001U;
                auto&                   mob   = runtime.Mobs().GetOrCreate(mobId);
                mob.zoneId                    = player->zoneId;
                mob.hp = mob.hpMax = 1000U;
                mob.level          = 50U;
                mob.mp = mob.mpMax   = 2000U;
                mob.magicAccuracy    = 1000U;
                mob.position         = { 15.0, 0.0, 0.0, 0.0 };
                mob.homePosition     = mob.position;
                mob.isHostile        = false;
                const auto recipient = mobRecipient ? mobId : player->ActorId();
                REQUIRE(CompletePlayerSpell(runtime, *player, 27350U, recipient, 1000U).Succeeded());
                auto& effects = mobRecipient ? mob.statusEffects : player->statusEffects;
                REQUIRE(effects.Get(ToEffectId(23133U)) != nullptr);
                REQUIRE(effects.Get(ToEffectId(23133U))->magnitude == 643U);
                if (mobRecipient)
                {
                    mob.statusEffects.Add(StatusEffect::FromCharacterRow({ 228001U, 30U, 0U, 0U, 1U, 0U }, 1000U));
                }
                else
                {
                    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, recipient, 228001U, 1U, 0U, 30U, 0U).Succeeded());
                }
                mob.isHostile = true;
                sol::state_view state(host.RawState());
                state.script(std::string("local rolls = ") + test.rolls +
                             "; local i = 0; math.random = function() i = i + 1; return rolls[i] or 0.5 end");
                const auto casterMp = [&]
                {
                    return mobRecipient ? player->character->parameters.mp : mob.mp;
                };
                const auto                                beforeMp = casterMp();
                std::vector<bahamut::protocol::SubPacket> sends;
                if (mobRecipient)
                {
                    auto completed = CompletePlayerSpell(runtime, *player, 27355U, mobId, 10000U);
                    REQUIRE(completed.Succeeded());
                    sends = std::move(completed.clientSends);
                }
                else
                {
                    const auto lists = QueryMobSpellLists{}.GetMobSpellLists();
                    REQUIRE(lists.Succeeded());
                    runtime.SetMobSpellLists(lists.catalog);
                    mob.combatDecisionDraw = []
                    {
                        return 0.0;
                    };
                    mob.isCaster             = true;
                    mob.spellListId          = 3U;
                    mob.spellReadyAt[27356U] = 1000000U;
                    // Only Stone moves the player's HP. The caster closes in between casts.
                    mob.noAutoAttack   = true;
                    mob.currentAIState = MobAIState::Engaged;
                    mob.enmity.AddEnmity(player->ActorId(), 100.0);
                    REQUIRE(runtime.TickMobAt(mobId, 10000U).Succeeded());
                    REQUIRE(mob.casting);
                    REQUIRE(mob.spellId == 27355U);
                    auto completed = runtime.TickMobAt(mobId, 12000U);
                    REQUIRE(completed.Succeeded());
                    sends = std::move(completed.clientSends);
                }
                REQUIRE(effects.Get(ToEffectId(23133U)) != nullptr);
                CHECK(effects.Get(ToEffectId(23133U))->magnitude == (mobRecipient ? test.playerCasterShield : test.mobCasterShield));
                CHECK((mobRecipient ? mob.hp : player->Hp()) == 1000U);
                CHECK(effects.Has(ToEffectId(28001U)));
                CHECK(casterMp() < beforeMp);
                const auto finalizedMp = casterMp();
                using namespace bahamut::protocol::map;
                // Mob full resistance emits the existing completion-only row.
                const auto expectedOpcode = test.fullResist && !mobRecipient
                                                ? bahamut::protocol::MapServerOpcode::CommandResultX00
                                                : bahamut::protocol::MapServerOpcode::CommandResultX01;
                const auto isStoneResult  = [&](const auto& packet)
                {
                    return HasOpcode(packet, expectedOpcode) &&
                           ReadUInt16At(packet.payload, kCommandResultCommandIdOffset) == 27355U;
                };
                REQUIRE(std::count_if(sends.begin(), sends.end(), isStoneResult) == 1);
                const auto result = std::find_if(sends.begin(), sends.end(), isStoneResult);
                if (expectedOpcode == bahamut::protocol::MapServerOpcode::CommandResultX01)
                {
                    CHECK(ReadUInt32At(result->payload, kCommandResultX01TargetIdOffset) == recipient);
                    CHECK(ReadUInt16At(result->payload, kCommandResultX01AmountOffset) == 0U);
                }
                else
                {
                    CHECK(ReadUInt16At(result->payload, kCommandResultCountOffset) == 0U);
                }
                if (mobRecipient)
                {
                    CHECK_FALSE(runtime.TickBattleCommandsAt(player->sessionId, 13000U).finalized);
                }
                else
                {
                    REQUIRE(runtime.TickMobAt(mobId, 12000U).Succeeded());
                }
                CHECK(casterMp() == finalizedMp);
                CHECK(effects.Get(ToEffectId(23133U))->magnitude == (mobRecipient ? test.playerCasterShield : test.mobCasterShield));
            }
        }
    }
}

TEST_CASE("content kills use persisted native EXP once per registration", "[map][lua][experience][action-runtime]")
{
    using namespace bahamut::map;
    for (const auto spawnId : { 166000U, 153003U, 150002U, 184000U, 193001U, 128001U, 192000U, 192001U, 170012U })
    {
        DYNAMIC_SECTION("production spawn " << spawnId)
        {
            const auto* spawnPoint = luaFixtures::ProductionMobSpawnPoints().FindByBattleNpcId(spawnId);
            REQUIRE(spawnPoint != nullptr);
            REQUIRE_FALSE(spawnPoint->noExperience);
            auto seed                                 = luaFixtures::MakeSession();
            seed.character->parameters.mainSkill      = bahamut::ClassId::Thm;
            seed.character->parameters.mainSkillLevel = spawnPoint->level;
            REQUIRE(seed.character->classLevels.SetLevelForClassId(bahamut::ClassId::Thm, spawnPoint->level));
            REQUIRE(seed.character->classExperience.SetExperienceForClassId(bahamut::ClassId::Thm, 0U));
            seed.character->restBonus = 0U;
            seed.character->statusEffects.clear();
            bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
            auto                                                      zones = luaFixtures::MakeZoneRegistry();
            SeededMapRuntime                                          runtime(zones);
            runtime.SetLevelGrowth(MakeTestLevelGrowth());
            REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
            auto* player = runtime.Sessions().GetSession(seed.sessionId);
            REQUIRE(player != nullptr);
            MapContentAreaState area;
            area.contentAreaId  = 12U;
            area.ownerSessionId = player->sessionId;
            area.starterActorId = player->ActorId();
            area.parentZoneId   = player->zoneId;
            area.areaName       = spawnPoint->contentAreaName;
            player->contentAreas.push_back(area);
            player->character->currentContentInstanceId = ContentInstanceIdOf(area);
            const auto spawn                            = [&](std::uint32_t actorId) -> MobState&
            {
                auto& mob               = runtime.Mobs().GetOrCreate(actorId);
                mob.classId             = spawnPoint->actorClassId;
                mob.level               = spawnPoint->level;
                mob.noExperience        = spawnPoint->noExperience;
                mob.owningSessionId     = player->sessionId;
                mob.owningContentAreaId = area.contentAreaId;
                mob.zoneId              = player->zoneId;
                mob.position            = player->character->position;
                mob.allegiance          = kEnemyTargetingAllegiance;
                mob.hp = mob.hpMax = 100U;
                return mob;
            };
            const auto experience = [&]()
            {
                return player->character->classExperience.GetExperienceForClassId(bahamut::ClassId::Thm).value();
            };
            const std::uint32_t base       = 150U;
            auto&               first      = spawn(0x40009001U);
            const auto          generation = first.registrationGeneration;
            const auto          killed     = runtime.DamageMob(first.actorId, player->ActorId(), 100U);
            REQUIRE(killed.Succeeded());
            CHECK(experience() == base);
            CHECK(std::any_of(killed.clientSends.begin(), killed.clientSends.end(), [&](const auto& packet)
                              {
                                  return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
                                         ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultCommandIdOffset) == 0U &&
                                         ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultX01TargetIdOffset) == player->ActorId() &&
                                         ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01AmountOffset) == base;
                              }));
            CHECK(first.experienceAwardedGeneration == generation);
            CHECK(player->experienceChain.stage == 1U);
            const auto chainRow = [&](const auto& packet)
            {
                return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
                       ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == 33919U;
            };
            CHECK_FALSE(std::any_of(killed.clientSends.begin(), killed.clientSends.end(), chainRow));
            CHECK(dbInterface.db.callsMatching(kSaveCharacterClassExperienceSql).size() == 1U);
            REQUIRE(runtime.DamageMob(first.actorId, player->ActorId(), 100U).Succeeded());
            CHECK(experience() == base);
            CHECK(dbInterface.db.callsMatching(kSaveCharacterClassExperienceSql).size() == 1U);

            auto&      second       = spawn(0x40009002U);
            const auto secondKilled = runtime.DamageMob(second.actorId, player->ActorId(), 100U);
            REQUIRE(secondKilled.Succeeded());
            const std::uint32_t chained = base + base * 120U / 100U;
            // Chain #1 with its 80 s window, just before the EXP row it boosts.
            const auto chainPacket = std::find_if(secondKilled.clientSends.begin(), secondKilled.clientSends.end(), chainRow);
            REQUIRE(chainPacket != secondKilled.clientSends.end());
            CHECK(ReadUInt32At(chainPacket->payload, bahamut::protocol::map::kCommandResultX01TargetIdOffset) == player->ActorId());
            CHECK(ReadUInt16At(chainPacket->payload, bahamut::protocol::map::kCommandResultX01AmountOffset) == 1U);
            CHECK(chainPacket->payload[bahamut::protocol::map::kCommandResultX01ParamOffset] == 80U);
            CHECK(ReadUInt32At(chainPacket->payload, bahamut::protocol::map::kCommandResultX01EffectIdOffset) == 0U);
            const auto earnedPacket = std::next(chainPacket);
            REQUIRE(earnedPacket != secondKilled.clientSends.end());
            CHECK(HasOpcode(*earnedPacket, bahamut::protocol::MapServerOpcode::CommandResultX01));
            // Chain #1 adds 20 percent, which the line reports.
            CHECK(earnedPacket->payload[bahamut::protocol::map::kCommandResultX01ParamOffset] == 20U);
            CHECK(ReadUInt16At(earnedPacket->payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == 33940U);
            CHECK(ReadUInt32At(earnedPacket->payload, bahamut::protocol::map::kCommandResultX01TargetIdOffset) == player->ActorId());
            CHECK(ReadUInt16At(earnedPacket->payload, bahamut::protocol::map::kCommandResultX01AmountOffset) == chained - base);
            CHECK(experience() == chained);
            CHECK(player->experienceChain.stage == 2U);

            auto& failed = spawn(0x40009003U);
            dbInterface.db.onFailureOnce(std::string(kSaveCharacterClassExperienceSql), 1);
            CHECK_FALSE(runtime.DamageMob(failed.actorId, player->ActorId(), 100U).Succeeded());
            CHECK(failed.hp == 100U);
            CHECK(failed.experienceAwardedGeneration == 0U);
            CHECK(experience() == chained);
            CHECK(player->experienceChain.stage == 2U);

            auto& empty = spawn(0x40009007U);
            empty.hp    = 0U;
            REQUIRE(runtime.DamageMob(empty.actorId, player->ActorId(), 0U).Succeeded());
            CHECK(experience() == chained);

            auto& uncredited = spawn(0x40009004U);
            REQUIRE(runtime.DamageMob(uncredited.actorId, 0U, 100U).Succeeded());
            CHECK(experience() == chained);
            auto& disabled        = spawn(0x40009005U);
            disabled.noExperience = true;
            REQUIRE(runtime.DamageMob(disabled.actorId, player->ActorId(), 100U).Succeeded());
            CHECK(experience() == chained);
            auto& finishedMob                       = spawn(0x40009006U);
            player->contentAreas.front().isFinished = true;
            REQUIRE(runtime.DamageMob(finishedMob.actorId, player->ActorId(), 100U).Succeeded());
            CHECK(experience() == chained);
            player->contentAreas.front().isFinished = false;

            runtime.Mobs().Remove(first.actorId);
            auto& replacement = spawn(0x40009001U);
            REQUIRE(replacement.registrationGeneration != generation);
            player->experienceChain.deadlineMillis = 0U;
            REQUIRE(runtime.DamageMob(replacement.actorId, player->ActorId(), 100U).Succeeded());
            CHECK(experience() == chained + base);
            CHECK(player->experienceChain.stage == 1U);

            auto& ally      = spawn(0x40009008U);
            ally.allegiance = kPlayerTargetingAllegiance;
            // Retry the previously failed save through an owned ally kill.
            auto& assisted                         = failed;
            player->experienceChain.deadlineMillis = 0U;
            REQUIRE(runtime.DamageMob(assisted.actorId, ally.actorId, 100U).Succeeded());
            // Lv1's 570 EXP threshold leaves 60 of the 630 total; higher levels retain all 630.
            const bool          levelsUp      = spawnPoint->level == 1U;
            const std::uint32_t afterAssisted = chained + 2U * base - (levelsUp ? 570U : 0U);
            CHECK(experience() == afterAssisted);
            CHECK(player->character->parameters.mainSkillLevel == spawnPoint->level + (levelsUp ? 1U : 0U));
            CHECK(assisted.experienceAwardedGeneration == assisted.registrationGeneration);

            auto& alliedVictim      = spawn(0x4000900CU);
            alliedVictim.allegiance = kPlayerTargetingAllegiance;
            REQUIRE_FALSE(alliedVictim.noExperience);
            const auto savesBeforeAlliedKill = dbInterface.db.callsMatching(kSaveCharacterClassExperienceSql).size();
            REQUIRE(runtime.DamageMob(alliedVictim.actorId, player->ActorId(), 100U).Succeeded());
            CHECK(alliedVictim.hp == 0U);
            CHECK(experience() == afterAssisted);
            CHECK(dbInterface.db.callsMatching(kSaveCharacterClassExperienceSql).size() == savesBeforeAlliedKill);
            CHECK(alliedVictim.experienceAwardedGeneration == 0U);

            auto& unrelated          = spawn(0x4000900AU);
            ally.owningContentAreaId = area.contentAreaId + 1U;
            REQUIRE(runtime.DamageMob(unrelated.actorId, ally.actorId, 100U).Succeeded());
            CHECK(experience() == afterAssisted);
            auto& outside                               = spawn(0x4000900BU);
            player->character->currentContentInstanceId = 0U;
            REQUIRE(runtime.DamageMob(outside.actorId, player->ActorId(), 100U).Succeeded());
            CHECK(experience() == afterAssisted);
            player->character->currentContentInstanceId = ContentInstanceIdOf(area);
        }
    }
}

TEST_CASE("crafting facility persists debit and replacement together", "[map][crafting][inventory][action-runtime]")
{
    using namespace bahamut::map;
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    luaFixtures::EnsureLoadedItemPackages(*seed.character);
    const auto currency = std::find_if(seed.character->itemPackages.begin(), seed.character->itemPackages.end(), [](const auto& package)
                                       {
                                           return package.packageId == kCharacterItemPackageCurrencyCrystals;
                                       });
    REQUIRE(currency != seed.character->itemPackages.end());
    currency->items = { luaFixtures::MakeInventoryItem(0xFE001U, 1000001U, 5000U) };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    CharacterCore                                             character = *seed.character;
    StatusEffectContainer                                     effects;
    const auto                                                gil = [&]()
    {
        const auto package = std::find_if(character.itemPackages.begin(), character.itemPackages.end(), [](const auto& value)
                                          {
                                              return value.packageId == kCharacterItemPackageCurrencyCrystals;
                                          });
        return package->items.front().quantity;
    };
    std::uint32_t expectedGil = 5000U;
    std::uint64_t now         = 100000U;
    for (const std::uint8_t tier : std::array<std::uint8_t, 5>{ 1U, 1U, 3U, 2U, 1U })
    {
        CAPTURE(tier);
        auto result = crafting::PurchaseCraftingFacility(character, effects, 1600017U, tier, now, nullptr);
        REQUIRE(result.has_value());
        CHECK_FALSE(result->clientSends.empty());
        CHECK_FALSE(result->statusSends.empty());
        CHECK(result->clientSends.size() > result->statusSends.size());
        expectedGil -= static_cast<std::uint32_t>(crafting::CraftingFacilityPrice(1600017U, tier));
        CHECK(gil() == expectedGil);
        REQUIRE(character.statusEffects.size() == 1U);
        CHECK(character.statusEffects.front().tier == tier);
        CHECK(character.statusEffects.front().duration == 3600U);
        CHECK(character.statusEffects.front().magnitude == 29U);
        REQUIRE(effects.Size() == 1U);
        CHECK(effects.Effects().front().appliedAt == now);
        now += 500U;
    }
    const auto beforeEffect = effects.Effects().front();
    dbInterface.db.onFailureOnce(std::string(kSavePlayerStatusEffectSql), 1);
    CHECK_FALSE(crafting::PurchaseCraftingFacility(character, effects, 1600017U, 3U, now, nullptr).has_value());
    CHECK(gil() == expectedGil);
    CHECK(effects.Effects().front().appliedAt == beforeEffect.appliedAt);
    CHECK(effects.Effects().front().tier == beforeEffect.tier);
    CHECK_FALSE(crafting::PurchaseCraftingFacility(character, effects, 0U, 1U, now, nullptr).has_value());
    CHECK_FALSE(crafting::PurchaseCraftingFacility(character, effects, 1000613U, 2U, now, nullptr).has_value());
    CHECK(gil() == expectedGil);
    auto staleCharacter = character;
    auto staleEffects   = effects;
    REQUIRE(crafting::PurchaseCraftingFacility(character, effects, 1600017U, 1U, now, nullptr).has_value());
    CHECK_FALSE(crafting::PurchaseCraftingFacility(staleCharacter, staleEffects, 1600017U, 1U, now, nullptr).has_value());
    CHECK(gil() == expectedGil - 200U);
    const auto poor              = std::find_if(staleCharacter.itemPackages.begin(), staleCharacter.itemPackages.end(), [](const auto& package)
                                                {
                                       return package.packageId == kCharacterItemPackageCurrencyCrystals;
                                                });
    poor->items.front().quantity = 199U;
    CHECK_FALSE(crafting::PurchaseCraftingFacility(staleCharacter, staleEffects, 1600017U, 1U, now, nullptr).has_value());
    CHECK(poor->items.front().quantity == 199U);
}

TEST_CASE("crafting facility times the presented status slot", "[map][crafting][inventory][action-runtime]")
{
    using namespace bahamut::map;
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    luaFixtures::EnsureLoadedItemPackages(*seed.character);
    const auto currency = std::find_if(seed.character->itemPackages.begin(), seed.character->itemPackages.end(), [](const auto& package)
                                       {
                                           return package.packageId == kCharacterItemPackageCurrencyCrystals;
                                       });
    REQUIRE(currency != seed.character->itemPackages.end());
    currency->items = { luaFixtures::MakeInventoryItem(0xFE001U, 1000001U, 5000U) };
    CharacterStatusEffect sense;
    sense.statusId = 230105U;
    sense.duration = 60U;
    seed.character->statusEffects.push_back(sense);
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    CharacterCore                                             character = *seed.character;
    StatusEffectContainer                                     effects;

    const auto result = crafting::PurchaseCraftingFacility(character, effects, 1600017U, 1U, 100000U, nullptr);
    REQUIRE(result.has_value());
    CHECK(LastStatusShownTime(result->statusSends, character.id, 0).value_or(0U) == 3700U);
    CHECK_FALSE(LastStatusShownTime(result->statusSends, character.id, 1).has_value());
}

TEST_CASE("Miounne production talk collects selects and revalidates normal routes", "[map][lua][quests][action-runtime]")
{
    bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
    REQUIRE(host.StartupSucceeded());
    sol::state_view state(host.RawState());
    const auto      result = state.safe_script_file(
        "src/test/tests/fixtures/lua/normal_npc_choices/miounne.lua", sol::script_pass_on_error);
    if (!result.valid())
    {
        const sol::error error = result;
        INFO(error.what());
    }
    REQUIRE(result.valid());
}

TEST_CASE("real Lua travel decoding preserves destinations and entrance overload", "[map][lua][travel][action-runtime]")
{
    using namespace bahamut::map;
    bahamut::lua::LuaHost host(std::filesystem::current_path() /
                               "src/test/tests/fixtures/lua/overnight_travel");
    LuaHostMapRuntime     runtime(host);
    auto                  player = luaFixtures::MakeSession();
    const auto            result = runtime.CallPlayerHook(MapLuaHookKind::OnLogin, player, player.zoneId, "test");
    REQUIRE(result.Succeeded());
    REQUIRE(result.runtimeActions.size() == 4U);
    const auto& publicTravel = result.runtimeActions[0];
    CHECK(publicTravel.destinationZoneId == 133U);
    CHECK_FALSE(publicTravel.destinationPrivateArea.has_value());
    CHECK(publicTravel.spawnType == 2U);
    CHECK(publicTravel.destinationPosition.x == 1.0);
    CHECK(publicTravel.destinationPosition.y == 2.0);
    CHECK(publicTravel.destinationPosition.z == 3.0);
    CHECK(publicTravel.destinationPosition.rotation == 4.0);
    const auto& privateTravel = result.runtimeActions[1];
    CHECK(privateTravel.destinationZoneId == 209U);
    CHECK(privateTravel.destinationPrivateArea == "PrivateAreaMasterPast");
    CHECK(privateTravel.destinationPrivateAreaType == 6);
    CHECK(privateTravel.spawnType == 15U);
    const auto& unpacked = result.runtimeActions[2];
    CHECK(unpacked.destinationZoneId == 155U);
    CHECK(unpacked.destinationPosition.x == 5.0);
    CHECK(unpacked.destinationPosition.rotation == 8.0);
    CHECK(result.runtimeActions[3].zoneEntranceId == 7U);
}

TEST_CASE("camp facility confirmation reaches one saved native purchase", "[map][lua][crafting][action-runtime]")
{
    using namespace bahamut::map;
    for (const int failure : { 0, 1, 2 })
    {
        const bool failSave = failure != 0;
        DYNAMIC_SECTION("facility failure boundary " << failure)
        {
            auto seed = luaFixtures::MakeSession();
            seed.character->statusEffects.clear();
            luaFixtures::EnsureLoadedItemPackages(*seed.character);
            auto currency = std::find_if(seed.character->itemPackages.begin(), seed.character->itemPackages.end(), [](const auto& package)
                                         {
                                             return package.packageId == kCharacterItemPackageCurrencyCrystals;
                                         });
            REQUIRE(currency != seed.character->itemPackages.end());
            currency->items = { luaFixtures::MakeInventoryItem(0xFE002U, 1000001U, 1000U) };
            bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
            auto                                                      zones         = luaFixtures::MakeZoneRegistry();
            const auto                                                npcId         = MakeNpcActorId(seed.zoneId, 9U);
            auto                                                      peerCharacter = *seed.character;
            peerCharacter.id                                                        = 0x200U;
            peerCharacter.name                                                      = "Facility Peer";
            dbInterface.db.AddCharacter(peerCharacter);
            MapLuaStaticActorEntry npc;
            npc.actorId      = npcId;
            npc.actorClassId = 1500094U;
            npc.actorName    = "Facility Provider";
            npc.classPath    = "chara/npc/populace/PopulaceCampSubMaster";
            npc.className    = "PopulaceCampSubMaster";
            bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
            LuaHostMapRuntime     lua(host, std::vector<MapLuaStaticActorEntry>{}, std::vector<MapLuaStaticActorEntry>{ npc });
            SeededMapRuntime      runtime(zones, lua);
            REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
            REQUIRE(runtime.ProcessSessionBegin({ peerCharacter.id, true }).Succeeded());
            auto* player = runtime.Sessions().GetSession(seed.sessionId);
            REQUIRE(player != nullptr);
            player->currentParty = MapPartyState{ 1U, player->ActorId(), { player->ActorId(), peerCharacter.id } };
            static_cast<void>(runtime.DrainPendingSessionSends(peerCharacter.id));
            player->streamedActorIds.push_back(npcId);
            const auto start = BuildEventStartPacket(seed.sessionId, seed.sessionId, npcId, 0x410U, 0x510U, 1U, "talkDefault", { 0x0F });
            REQUIRE(start.has_value());
            REQUIRE(luaFixtures::ProcessClientSubPacket(runtime, *start).Succeeded());
            const auto choose = BuildEventUpdatePacket(seed.sessionId, npcId, 0x411U, 0x511U, 0x611U, 1U, luaFixtures::LuaNumberTail({ 1 }));
            REQUIRE(choose.has_value());
            REQUIRE(luaFixtures::ProcessClientSubPacket(runtime, *choose).Succeeded());
            REQUIRE(player->eventCoroutineWait.has_value());
            CHECK(dbInterface.db.callsMatching(kSavePlayerStatusEffectSql).empty());
            if (failure == 1)
            {
                dbInterface.db.onFailureOnce(std::string(kSavePlayerStatusEffectSql), 1);
            }
            else if (failure == 2)
            {
                const auto worldGeneration = player->worldRegistrationGeneration;
                dbInterface.db.onNextCommit([&, worldGeneration]
                                            {
                                                CHECK(player->craftingFacilitySaving);
                                                CHECK(player->craftingFacilityReloadPending);
                                                auto begin                        = bahamut::ipc::SessionBegin{ seed.sessionId, true };
                                                begin.worldRegistrationGeneration = worldGeneration;
                                                CHECK_FALSE(runtime.ProcessSessionBegin(begin).Succeeded());
                                                auto end                        = bahamut::ipc::SessionEnd{ seed.sessionId };
                                                end.worldRegistrationGeneration = worldGeneration;
                                                CHECK_FALSE(runtime.ProcessSessionEnd(end).Succeeded());
                                            },
                                            true);
            }
            std::vector<std::uint8_t> answer;
            luaFixtures::AppendLuaBoolean(answer, true);
            luaFixtures::AppendLuaEnd(answer);
            const auto confirm = BuildEventUpdatePacket(seed.sessionId, npcId, 0x412U, 0x512U, 0x612U, 1U, answer);
            REQUIRE(confirm.has_value());
            static_cast<void>(runtime.DrainPendingSessionSends(peerCharacter.id));
            const auto result = luaFixtures::ProcessClientSubPacket(runtime, *confirm);
            CHECK(result.Succeeded() == !failSave);
            const auto peerSends = runtime.DrainPendingSessionSends(peerCharacter.id);
            CHECK(peerSends.size() == (failSave ? 0U : 2U));
            for (const auto& packet : peerSends)
            {
                CHECK((HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorStatus) ||
                       HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty)));
            }
            const auto liveCurrency = std::find_if(player->character->itemPackages.begin(), player->character->itemPackages.end(), [](const auto& package)
                                                   {
                                                       return package.packageId == kCharacterItemPackageCurrencyCrystals;
                                                   });
            REQUIRE(liveCurrency != player->character->itemPackages.end());
            CHECK(liveCurrency->items.front().quantity == (failSave ? 1000U : 800U));
            CHECK(player->character->statusEffects.size() == (failSave ? 0U : 1U));
            CHECK(dbInterface.db.callsMatching(kSavePlayerStatusEffectSql).size() == 1U);
            CHECK(player->craftingFacilityReloadPending == (failure == 2));
            CHECK_FALSE(player->craftingFacilitySaving);
            if (failure == 2)
            {
                static_cast<void>(luaFixtures::ProcessClientSubPacket(runtime, *confirm));
                CHECK(dbInterface.db.callsMatching(kSavePlayerStatusEffectSql).size() == 1U);
                auto end                        = bahamut::ipc::SessionEnd{ seed.sessionId };
                end.worldRegistrationGeneration = player->worldRegistrationGeneration;
                REQUIRE(runtime.ProcessSessionEnd(end).Succeeded());
                CHECK(runtime.Sessions().GetSession(seed.sessionId) == nullptr);
                REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
                const auto* recovered = runtime.Sessions().GetSession(seed.sessionId);
                REQUIRE(recovered);
                REQUIRE(recovered->character.has_value());
                CHECK_FALSE(recovered->craftingFacilityReloadPending);
                const auto savedGil = std::find_if(recovered->character->itemPackages.begin(), recovered->character->itemPackages.end(), [](const auto& package)
                                                   {
                                                       return package.packageId == kCharacterItemPackageCurrencyCrystals;
                                                   });
                REQUIRE(savedGil != recovered->character->itemPackages.end());
                REQUIRE(savedGil->items.size() == 1U);
                CHECK(savedGil->items.front().quantity == 800U);
                REQUIRE(recovered->character->statusEffects.size() == 1U);
                CHECK(recovered->character->statusEffects.front().tier == 1U);
            }
            if (!failSave)
            {
                static_cast<void>(luaFixtures::ProcessClientSubPacket(runtime, *confirm));
                CHECK(liveCurrency->items.front().quantity == 800U);
                CHECK(dbInterface.db.callsMatching(kSavePlayerStatusEffectSql).size() == 1U);
            }
        }
    }
}

TEST_CASE("item lookup accepts exact names and refuses ambiguous names", "[map][lua][gm][action-runtime]")
{
    bahamut::lua::LuaHost              host(luaFixtures::ProjectScriptsRoot());
    bahamut::lua::LuaCallbackItemEntry current;
    current.itemId                           = 1U;
    current.name                             = "Bronze Dagger";
    current.category                         = "Normal/WeaponItem";
    bahamut::lua::LuaCallbackItemEntry dated = current;
    dated.itemId                             = 2U;
    dated.name                               = "Dated Bronze Dagger";
    auto duplicate                           = current;
    duplicate.itemId                         = 3U;
    REQUIRE(host.SetGlobalCallbackFunction(bahamut::lua::LuaCallbackTableFunction::ItemLookupById(
                                               "getItemData", { current, dated, duplicate }))
                .Succeeded());
    sol::state_view state(host.RawState());
    const auto      result = state.safe_script(R"lua(
        local numeric, numericCandidates = getItemData(1)
        assert(numeric.itemId == 1 and numericCandidates == nil)
        local ambiguous, candidates = getItemData('Bronze_Dagger')
        assert(ambiguous == nil and #candidates == 2)
        assert(candidates[1] == 1 and candidates[2] == 3)
        local folded, foldedCandidates = getItemData('BRONZE DAGGER')
        assert(folded == nil and #foldedCandidates == 2)
        assert(foldedCandidates[1] == 1 and foldedCandidates[2] == 3)
        assert(getItemData('Dated Bronze Dagger').itemId == 2)
        assert(getItemData('dated_bronze_dagger').itemId == 2)
        for _, name in ipairs({ 'Bronze', 'Bronze Dagger%', 'Missing Item' }) do
            local item, missingCandidates = getItemData(name)
            assert(item == nil and missingCandidates == nil)
        end
        local missing, missingCandidates = getItemData(999)
        assert(missing == nil and missingCandidates == nil)
    )lua",
                                               sol::script_pass_on_error);
    REQUIRE(result.valid());
}

TEST_CASE("Lay of the Land ignores a nearer same-grade quarrying node", "[map][lua][gathering][action-runtime]")
{
    using namespace bahamut::map;
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    seed.character->position                  = {};
    seed.character->parameters.mainSkill      = gathering::kClassMiner;
    seed.character->parameters.mainSkillLevel = 50U;
    REQUIRE(seed.character->classLevels.SetLevelForClassId(bahamut::ClassId::Min, 50U));
    seed.character->acquiredCommands = { 29803U };
    seed.character->hotbar.classId   = gathering::kClassMiner;
    seed.character->hotbar.entries   = { { 0U, 29803U, 0U, 0U } };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    // Primary node at 30 yalms; the offhand quarrying node of the same grade is nearer at 5.
    // They sit 25 yalms apart, beyond the 20 yalm normal spacing, so both are selected.
    std::vector<gathering::GatheringPoint> points;
    for (const bool offhand : { false, true })
    {
        gathering::GatheringPoint point;
        point.id            = offhand ? 2U : 1U;
        point.zoneId        = seed.zoneId;
        point.placeId       = offhand ? 2U : 1U;
        point.gatheringType = offhand ? "quarrying" : "mining";
        point.classId       = gathering::kClassMiner;
        point.commandId     = offhand ? gathering::kCommandQuarry : gathering::kCommandMine;
        point.actorClassId  = offhand ? gathering::kActorQuarry : gathering::kActorMine;
        point.grade         = 3U;
        point.minLevel      = 1U;
        point.posX          = offhand ? 5.0F : 30.0F;
        point.radius        = 4.0F;
        point.itemPoolId    = offhand ? 2U : 1U;
        points.push_back(point);
    }
    bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
    const auto            activity = LoadActivityCatalogs();
    REQUIRE(activity.Succeeded());
    REQUIRE(activity.gathering->Policy().has_value());
    auto catalog = std::make_shared<const GatheringCatalog>(
        points,
        std::vector<gathering::LandGatheringPool>{ { 1U, 1U, gathering::kCommandMine, "mining", 1U, "Survey fixture" },
                                                   { 2U, 2U, gathering::kCommandQuarry, "quarrying", 1U, "Survey offhand fixture" } },
        std::vector<gathering::LandGatheringPoolEntry>{ { 1U, 3020006U, "Fixture", 100U, 1U, 1U, 0 },
                                                        { 2U, 3020007U, "Offhand fixture", 100U, 1U, 1U, 0 } },
        activity.gathering->Policy());
    auto                                                zones    = luaFixtures::MakeZoneRegistry();
    const std::vector<MapLuaGatheringPointActorBinding> bindings = {
        { 0x40001001U, 1U, seed.zoneId }, { 0x40001002U, 2U, seed.zoneId }
    };
    LuaHostMapRuntime lua(host, {}, {}, {}, {}, {}, {}, {}, {}, catalog, {}, bindings);
    SeededMapRuntime  runtime(zones, lua);
    runtime.Inventory().SetGatheringActions(LoadGatheringActionsList());
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    player->character->position                  = {};
    player->character->parameters.mainSkill      = gathering::kClassMiner;
    player->character->parameters.mainSkillLevel = 50U;
    player->character->acquiredCommands          = { 29803U };
    player->character->hotbar.classId            = gathering::kClassMiner;
    player->character->hotbar.entries            = { { 0U, 29803U, 0U, 0U } };
    // Both nodes must be in the player's normal selection, so only the type filter can
    // exclude the nearer offhand node.
    REQUIRE(catalog->Policy().has_value());
    std::vector<const gathering::GatheringPoint*> candidates = { catalog->PointById(1U), catalog->PointById(2U) };
    REQUIRE(candidates[0] != nullptr);
    REQUIRE(candidates[1] != nullptr);
    const auto& selected = player->normalGatheringNodes.Select(player->character->id, seed.zoneId, *catalog->Policy(), candidates);
    REQUIRE(std::count(selected.begin(), selected.end(), 1U) == 1);
    REQUIRE(std::count(selected.begin(), selected.end(), 2U) == 1);
    std::vector<std::uint8_t> params;
    bahamut::protocol::game::support::AppendLuaActor(params, seed.sessionId);
    params.push_back(bahamut::protocol::game::support::LUA_PARAM_END);
    const auto event = BuildEventStartPacket(seed.sessionId, seed.sessionId, kStaticActorIdBase | 29803U, 0x30400000U, 0U, 0U, "commandDefault", params);
    REQUIRE(event.has_value());
    const auto result = luaFixtures::ProcessClientSubPacket(runtime, *event);
    INFO(result.luaRuntimeStatus.message);
    REQUIRE(result.Succeeded());
    REQUIRE(result.luaRuntimeStatus.executed);
    const auto messageHas = [&](const std::string& text)
    {
        return std::any_of(result.clientSends.begin(), result.clientSends.end(), [&](const auto& packet)
                           {
                               const std::string bytes(packet.payload.begin(), packet.payload.end());
                               return bytes.find(text) != std::string::npos;
                           });
    };
    CHECK(messageHas("Survey: grade 3 mining node"));
    CHECK(messageHas("30 yalms away."));
    CHECK_FALSE(messageHas("5 yalms away."));
    REQUIRE(runtime.ProcessSessionEnd({ seed.sessionId }).Succeeded());
}

TEST_CASE("Truth of the Mountains still reveals a hidden quarrying node", "[map][lua][gathering][action-runtime]")
{
    using namespace bahamut::map;
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    seed.character->position                  = {};
    seed.character->parameters.mainSkill      = gathering::kClassMiner;
    seed.character->parameters.mainSkillLevel = 50U;
    REQUIRE(seed.character->classLevels.SetLevelForClassId(bahamut::ClassId::Min, 50U));
    seed.character->acquiredCommands = { 29727U };
    seed.character->hotbar.classId   = gathering::kClassMiner;
    seed.character->hotbar.entries   = { { 0U, 29727U, 0U, 0U } };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    bahamut::lua::LuaHost                                     host(luaFixtures::ProjectScriptsRoot());
    const auto                                                activity = LoadActivityCatalogs();
    REQUIRE(activity.Succeeded());
    // The only hidden node is an offhand quarrying node; the Truth query shares the miner pool
    // and must still select, reveal and report it.
    gathering::GatheringPoint point;
    point.id            = 1U;
    point.zoneId        = seed.zoneId;
    point.placeId       = 1U;
    point.gatheringType = "quarrying";
    point.classId       = gathering::kClassMiner;
    point.commandId     = gathering::kCommandQuarry;
    point.actorClassId  = gathering::kActorQuarry;
    point.grade         = 1U;
    point.minLevel      = 1U;
    point.posX          = 40.0F;
    point.radius        = 4.0F;
    point.itemPoolId    = 1U;
    point.hidden = point.requiresTruth = true;
    const auto                 actorId = MakeNpcActorId(seed.zoneId, 3U);
    ScriptActorSpawnDefinition actor;
    actor.actorId      = actorId;
    actor.actorNumber  = 3U;
    actor.actorClassId = point.actorClassId;
    actor.zoneId       = seed.zoneId;
    actor.zoneName     = "test";
    actor.classPath    = "/Chara/Npc/Object/MiningPoint";
    actor.className    = "MiningPoint";
    actor.position.x   = point.posX;
    ActorEventConditions conditions;
    conditions.noticeEventConditions.push_back({ 6, 0, "pushCommand" });
    conditions.pushWithCircleEventConditions.push_back({ "pushCommandIn", 4.0F, false, true, true });
    conditions.pushWithCircleEventConditions.push_back({ "pushCommandOut", 4.0F, true, true, false });
    actor.eventConditions                                        = std::move(conditions);
    const std::vector<MapLuaGatheringPointActorBinding> bindings = { { actorId, 1U, seed.zoneId, true, true } };
    auto                                                catalog  = std::make_shared<const GatheringCatalog>(
        std::vector<gathering::GatheringPoint>{ point },
        std::vector<gathering::LandGatheringPool>{ { 1U, 1U, gathering::kCommandQuarry, "quarrying", 1U, "Truth offhand fixture" } },
        std::vector<gathering::LandGatheringPoolEntry>{ { 1U, 3020007U, "Offhand fixture", 100U, 1U, 1U, 0 } },
        activity.gathering->Policy());
    auto              zones = luaFixtures::MakeZoneRegistry();
    LuaHostMapRuntime lua(host, {}, {}, {}, {}, {}, {}, {}, {}, catalog, {}, bindings);
    SeededMapRuntime  runtime(zones, lua);
    runtime.Inventory().SetGatheringActions(LoadGatheringActionsList());
    runtime.SetForcedInstanceActorSpawn({ actor });
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    player->truthGatheringNodes = gathering::TruthNodeSelector(9173, []
                                                               {
                                                                   return std::uint64_t{ 1200 };
                                                               });
    player->character->position = {};
    const auto plan             = PlanLoginZoneIn(*player, zones);
    REQUIRE(plan.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, plan).Succeeded());
    player->zoneInComplete = true;
    player->updatesLocked  = false;
    std::vector<std::uint8_t> params;
    bahamut::protocol::game::support::AppendLuaActor(params, seed.sessionId);
    params.push_back(bahamut::protocol::game::support::LUA_PARAM_END);
    const auto event = BuildEventStartPacket(seed.sessionId, seed.sessionId, kStaticActorIdBase | 29727U, 0x30400000U, 0U, 0U, "commandDefault", params);
    REQUIRE(event.has_value());
    const auto result = luaFixtures::ProcessClientSubPacket(runtime, *event);
    INFO(result.luaRuntimeStatus.message);
    REQUIRE(result.Succeeded());
    REQUIRE(result.luaRuntimeStatus.executed);
    REQUIRE(player->truthGatheringNodes.Reveal());
    CHECK(player->truthGatheringNodes.Reveal()->pointId == 1U);
    CHECK(player->streamedTruthGatheringActorIds == std::vector<std::uint32_t>{ actorId });
    CHECK(std::any_of(result.clientSends.begin(), result.clientSends.end(), [&](const auto& packet)
                      {
                          const std::string bytes(packet.payload.begin(), packet.payload.end());
                          return bytes.find("Survey: grade 1 mining node") != std::string::npos &&
                                 bytes.find("40 yalms away.") != std::string::npos;
                      }));
    REQUIRE(runtime.ProcessSessionEnd({ seed.sessionId }).Succeeded());
}

TEST_CASE("Lay of the Land III uses grade three through the production event", "[map][lua][gathering][action-runtime]")
{
    using namespace bahamut::map;
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    seed.character->position                  = {};
    seed.character->parameters.mainSkill      = gathering::kClassMiner;
    seed.character->parameters.mainSkillLevel = 50U;
    REQUIRE(seed.character->classLevels.SetLevelForClassId(bahamut::ClassId::Min, 50U));
    seed.character->acquiredCommands = { 29803U, 29836U };
    seed.character->hotbar.classId   = gathering::kClassMiner;
    seed.character->hotbar.entries   = { { 0U, 29803U, 0U, 0U }, { 1U, 29836U, 0U, 0U } };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    std::vector<gathering::GatheringPoint>                    points;
    for (const std::uint8_t grade : std::array<std::uint8_t, 2>{ 2U, 3U })
    {
        gathering::GatheringPoint point;
        point.id            = grade;
        point.zoneId        = seed.zoneId;
        point.placeId       = 1U;
        point.gatheringType = "mining";
        point.classId       = gathering::kClassMiner;
        point.commandId     = gathering::kCommandMine;
        point.actorClassId  = gathering::kActorMine;
        point.grade         = grade;
        point.minLevel      = 1U;
        // Keep grade three at 10 yalms and place the control exactly 20 yalms away.
        point.posX       = grade == 2U ? 30.0F : 10.0F;
        point.radius     = 4.0F;
        point.itemPoolId = 1U;
        points.push_back(point);
    }
    bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
    const auto            activity = LoadActivityCatalogs();
    REQUIRE(activity.Succeeded());
    REQUIRE(activity.gathering->Policy().has_value());
    auto                                                catalog  = std::make_shared<const GatheringCatalog>(points,
                                                                                                            std::vector<gathering::LandGatheringPool>{ { 1U, 1U, 22002U, "mining", 1U, "Survey fixture" } },
                                                                                                            std::vector<gathering::LandGatheringPoolEntry>{ { 1U, 3020006U, "Fixture", 100U, 1U, 1U, 0 } },
                                                                                                            activity.gathering->Policy());
    auto                                                zones    = luaFixtures::MakeZoneRegistry();
    const std::vector<MapLuaGatheringPointActorBinding> bindings = {
        { 0x40001001U, 2U, seed.zoneId }, { 0x40001002U, 3U, seed.zoneId }
    };
    LuaHostMapRuntime lua(host, {}, {}, {}, {}, {}, {}, {}, {}, catalog, {}, bindings);
    SeededMapRuntime  runtime(zones, lua);
    runtime.Inventory().SetGatheringActions(LoadGatheringActionsList());
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    player->character->position                  = {};
    player->character->parameters.mainSkill      = gathering::kClassMiner;
    player->character->parameters.mainSkillLevel = 50U;
    player->character->acquiredCommands          = { 29803U, 29836U };
    player->character->hotbar.classId            = gathering::kClassMiner;
    player->character->hotbar.entries            = { { 0U, 29803U, 0U, 0U }, { 1U, 29836U, 0U, 0U } };
    std::vector<std::uint8_t> params;
    bahamut::protocol::game::support::AppendLuaActor(params, seed.sessionId);
    params.push_back(bahamut::protocol::game::support::LUA_PARAM_END);
    const auto event = BuildEventStartPacket(seed.sessionId, seed.sessionId, kStaticActorIdBase | 29803U, 0x30400000U, 0U, 0U, "commandDefault", params);
    REQUIRE(event.has_value());
    dbInterface.db.onFailureOnce(std::string(kEquipCharacterHotbarSql), 1);
    const auto failedSave = luaFixtures::ProcessClientSubPacket(runtime, *event);
    CHECK(failedSave.error == MapRuntimeError::CharacterSaveFailed);
    CHECK_FALSE(failedSave.luaRuntimeStatus.executed);
    CHECK_FALSE(player->statusEffects.Has(ToEffectId(30105U)));
    CHECK(player->battleCommandReadyAt.empty());
    CHECK(player->character->hotbar.entries[0].recastTime == 0U);
    const auto result = luaFixtures::ProcessClientSubPacket(runtime, *event);
    INFO(result.luaRuntimeStatus.message);
    REQUIRE(result.Succeeded());
    REQUIRE(result.luaRuntimeStatus.executed);
    const std::string wanted   = "Survey: grade 3 mining node";
    const std::string distance = "10 yalms away.";
    CHECK(std::any_of(result.clientSends.begin(), result.clientSends.end(), [&](const auto& packet)
                      {
                          const std::string bytes(packet.payload.begin(), packet.payload.end());
                          return bytes.find(wanted) != std::string::npos && bytes.find(distance) != std::string::npos;
                      }));
    CHECK(player->currentEventOwner == 0U);
    CHECK(player->character->hotbar.entries[0].recastTime > 0U);
    CHECK(player->battleCommandReadyAt.contains(29803U));
    const auto deadline  = player->character->hotbar.entries[0].recastTime;
    bool       sawRecast = false;
    for (const auto& packet : result.clientSends)
    {
        const auto duration = FindProperty(packet, "charaWork.parameterTemp.maxCommandRecastTime[0]");
        const auto end      = FindProperty(packet, "charaWork.parameterSave.commandSlot_recastTime[0]");
        if (duration && end)
        {
            CHECK(duration->size == sizeof(std::uint16_t));
            CHECK(ReadUInt16At(packet.payload, duration->valueOffset) == 15U);
            CHECK(end->size == sizeof(std::uint32_t));
            CHECK(ReadUInt32At(packet.payload, end->valueOffset) == deadline);
            sawRecast = true;
        }
    }
    CHECK(sawRecast);
    const auto repeated = luaFixtures::ProcessClientSubPacket(runtime, *event);
    REQUIRE(repeated.Succeeded());
    CHECK_FALSE(repeated.luaRuntimeStatus.executed);
    CHECK(player->currentEventOwner == 0U);
    // End persists the live pools, so a zero-HP fixture would relog as a KO.
    REQUIRE(runtime.SetActorMaxHp(seed.sessionId, 100U).Succeeded());
    REQUIRE(runtime.SetActorHp(seed.sessionId, 100U).Succeeded());
    REQUIRE(runtime.ProcessSessionEnd({ seed.sessionId }).Succeeded());
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, false }).Succeeded());
    player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    CHECK(player->battleCommandReadyAt.empty());
    CHECK(player->character->hotbar.entries[0].recastTime == deadline);
    const auto afterRelog = luaFixtures::ProcessClientSubPacket(runtime, *event);
    REQUIRE(afterRelog.Succeeded());
    CHECK_FALSE(afterRelog.luaRuntimeStatus.executed);
    player->character->hotbar.entries[0].recastTime = 1U;
    player->battleCommandReadyAt[29803U]            = 1U;
    const auto expired                              = luaFixtures::ProcessClientSubPacket(runtime, *event);
    REQUIRE(expired.Succeeded());
    CHECK(expired.luaRuntimeStatus.executed);
    CHECK_FALSE(player->activeLandGatheringSession.has_value());
    CHECK(player->statusEffects.Has(ToEffectId(30105U)));
    CHECK(std::none_of(result.clientSends.begin(), result.clientSends.end(), [](const auto& packet)
                       {
                           return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorStatus) &&
                                  ReadUInt16At(packet.payload, 2) == 30105U;
                       }));

    const auto searchEvent = BuildEventStartPacket(seed.sessionId, seed.sessionId, kStaticActorIdBase | 29836U, 0x30400000U, 0U, 0U, "commandDefault", params);
    REQUIRE(searchEvent.has_value());
    const auto search = luaFixtures::ProcessClientSubPacket(runtime, *searchEvent);
    INFO(search.luaRuntimeStatus.message);
    REQUIRE(search.Succeeded());
    CHECK(player->statusEffects.Has(ToEffectId(30106U)));
    CHECK(std::none_of(search.clientSends.begin(), search.clientSends.end(), [](const auto& packet)
                       {
                           return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorStatus) &&
                                  ReadUInt16At(packet.payload, 2) == 30106U;
                       }));
}

TEST_CASE("Prospect grants Quick2 only while the nearest node is far", "[map][lua][gathering][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kProspectVi = 29836U;
    constexpr std::uint32_t kQuick2     = 223188U;
    auto                    seed        = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    seed.character->position                  = {};
    seed.character->parameters.mainSkill      = gathering::kClassMiner;
    seed.character->parameters.mainSkillLevel = 50U;
    REQUIRE(seed.character->classLevels.SetLevelForClassId(bahamut::ClassId::Min, 50U));
    seed.character->acquiredCommands = { kProspectVi };
    seed.character->hotbar.classId   = gathering::kClassMiner;
    seed.character->hotbar.entries   = { { 0U, kProspectVi, 0U, 0U } };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    std::vector<gathering::GatheringPoint>                    points;
    for (const std::uint8_t grade : std::array<std::uint8_t, 2>{ 2U, 3U })
    {
        gathering::GatheringPoint point;
        point.id            = grade;
        point.zoneId        = seed.zoneId;
        point.placeId       = 1U;
        point.gatheringType = "mining";
        point.classId       = gathering::kClassMiner;
        point.commandId     = gathering::kCommandMine;
        point.actorClassId  = gathering::kActorMine;
        point.grade         = grade;
        point.minLevel      = 1U;
        point.posX          = grade == 2U ? 30.0F : 10.0F;
        point.radius        = 4.0F;
        point.itemPoolId    = 1U;
        points.push_back(point);
    }
    bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
    const auto            activity = LoadActivityCatalogs();
    REQUIRE(activity.Succeeded());
    REQUIRE(activity.gathering->Policy().has_value());
    auto                                                catalog  = std::make_shared<const GatheringCatalog>(points,
                                                                                                            std::vector<gathering::LandGatheringPool>{ { 1U, 1U, 22002U, "mining", 1U, "Tracking fixture" } },
                                                                                                            std::vector<gathering::LandGatheringPoolEntry>{ { 1U, 3020006U, "Fixture", 100U, 1U, 1U, 0 } },
                                                                                                            activity.gathering->Policy());
    auto                                                zones    = luaFixtures::MakeZoneRegistry();
    const std::vector<MapLuaGatheringPointActorBinding> bindings = {
        { 0x40001001U, 2U, seed.zoneId }, { 0x40001002U, 3U, seed.zoneId }
    };
    LuaHostMapRuntime lua(host, {}, {}, {}, {}, {}, {}, {}, {}, catalog, {}, bindings);
    SeededMapRuntime  runtime(zones, lua);
    runtime.Inventory().SetGatheringActions(LoadGatheringActionsList());
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    player->character->parameters.mainSkill      = gathering::kClassMiner;
    player->character->parameters.mainSkillLevel = 50U;
    player->character->acquiredCommands          = { kProspectVi };
    player->character->hotbar.classId            = gathering::kClassMiner;
    player->character->hotbar.entries            = { { 0U, kProspectVi, 0U, 0U } };
    {
        const auto plan = PlanLoginZoneIn(*player, zones);
        REQUIRE(plan.Succeeded());
        REQUIRE(runtime.Players().AddOrMovePlayer(*player, plan).Succeeded());
    }

    std::vector<std::uint8_t> params;
    bahamut::protocol::game::support::AppendLuaActor(params, seed.sessionId);
    params.push_back(bahamut::protocol::game::support::LUA_PARAM_END);
    const auto prospect = BuildEventStartPacket(seed.sessionId, seed.sessionId, kStaticActorIdBase | kProspectVi, 0x30400000U, 0U, 0U, "commandDefault", params);
    REQUIRE(prospect.has_value());

    // The first node sits 10 yalms from x = 0; x = -100 is far from every node.
    const auto move = [&](const float x)
    {
        player->zoneInComplete = true;
        player->updatesLocked  = false;
        const auto packet      = BuildPositionUpdatePacket(seed.sessionId, x, 0.0F, 0.0F, 0.0F, 2);
        REQUIRE(packet);
        auto result = luaFixtures::ProcessClientSubPacket(runtime, *packet);
        INFO(ToString(result.error));
        REQUIRE(result.Succeeded());
        return result;
    };
    const auto cast = [&]
    {
        player->character->hotbar.entries[0].recastTime = 1U;
        player->battleCommandReadyAt[kProspectVi]       = 1U;
        auto result                                     = luaFixtures::ProcessClientSubPacket(runtime, *prospect);
        INFO(result.luaRuntimeStatus.message);
        REQUIRE(result.Succeeded());
        return result;
    };
    const auto quick2 = [&]() -> const CharacterStatusEffect*
    {
        const auto found = std::find_if(player->character->statusEffects.begin(), player->character->statusEffects.end(), [](const CharacterStatusEffect& row)
                                        {
                                            return row.statusId == kQuick2;
                                        });
        return found == player->character->statusEffects.end() ? nullptr : &*found;
    };
    const auto hasSearch = [&]
    {
        return std::any_of(player->character->statusEffects.begin(), player->character->statusEffects.end(), [](const CharacterStatusEffect& row)
                           {
                               return row.statusId == 230106U;
                           });
    };
    // The run band of the last SetActorSpeed in a send list.
    const auto runSpeed = [](const auto& sends) -> std::optional<float>
    {
        std::optional<float> run;
        for (const auto& packet : sends)
        {
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorSpeed))
            {
                run = ReadFloat32At(packet.payload, 0x10);
            }
        }
        return run;
    };
    const auto announcesQuick2 = [](const auto& sends)
    {
        return std::any_of(sends.begin(), sends.end(), [](const auto& packet)
                           {
                               return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorStatus) &&
                                      ReadUInt16At(packet.payload, 2) == 23188U;
                           });
    };

    // Without the stance, movement far from every node changes nothing.
    const auto idle = move(-100.0F);
    CHECK(quick2() == nullptr);
    CHECK_FALSE(runSpeed(idle.clientSends).has_value());

    // Casting the stance far from the nodes grants Quick2 and publishes its speed.
    const auto stance = cast();
    REQUIRE(hasSearch());
    REQUIRE(quick2() != nullptr);
    CHECK(player->statusEffects.Has(ToEffectId(23188U)));
    CHECK(announcesQuick2(stance.clientSends));
    const auto farRun = runSpeed(stance.clientSends);
    REQUIRE(farRun.has_value());
    const auto trackingTier = quick2()->tier;
    const auto foreignTier  = static_cast<std::uint8_t>(trackingTier + 1U);

    // Approaching a node drops the tracking-owned Quick2 and restores the base speed.
    const auto approached = move(0.0F);
    CHECK(quick2() == nullptr);
    CHECK_FALSE(player->statusEffects.Has(ToEffectId(23188U)));
    CHECK(hasSearch());
    const auto nearRun = runSpeed(approached.clientSends);
    REQUIRE(nearRun.has_value());
    CHECK(*nearRun > 0.0F);
    // Quick2 is faster than the base speed but weaker than normal Quick (1.25).
    CHECK(*farRun > *nearRun);
    CHECK(*farRun < *nearRun * 1.25F);

    // Leaving the node grants it again, once; further far movement stays quiet.
    const auto away = move(-100.0F);
    REQUIRE(quick2() != nullptr);
    CHECK(runSpeed(away.clientSends) == farRun);
    const auto stillAway = move(-101.0F);
    CHECK(quick2() != nullptr);
    CHECK_FALSE(runSpeed(stillAway.clientSends).has_value());
    CHECK_FALSE(announcesQuick2(stillAway.clientSends));

    // A Quick2 from another source is neither applied nor removed.
    static_cast<void>(move(0.0F));
    REQUIRE(quick2() == nullptr);
    REQUIRE(runtime.AddActorStatusEffect(seed.sessionId, player->ActorId(), kQuick2, foreignTier, 1U, 60U, 0U).Succeeded());
    const auto foreignAway = move(-100.0F);
    REQUIRE(quick2() != nullptr);
    CHECK(quick2()->tier == foreignTier);
    CHECK_FALSE(runSpeed(foreignAway.clientSends).has_value());
    static_cast<void>(move(0.0F));
    REQUIRE(quick2() != nullptr);
    CHECK(quick2()->tier == foreignTier);
    REQUIRE(runtime.RemoveActorStatusEffect(seed.sessionId, player->ActorId(), kQuick2).Succeeded());

    // Engaged, mounted and stealthed players lose the owned Quick2 and regain it afterwards.
    static_cast<void>(move(-100.0F));
    REQUIRE(quick2() != nullptr);
    CHECK(quick2()->tier == trackingTier);
    player->character->actorState = static_cast<std::uint16_t>(bahamut::protocol::map::kSetActorStateActive);
    const auto engaged            = move(-101.0F);
    CHECK(quick2() == nullptr);
    CHECK(runSpeed(engaged.clientSends) == nearRun);
    player->character->actorState = static_cast<std::uint16_t>(bahamut::protocol::map::kSetActorStatePassive);
    static_cast<void>(move(-100.0F));
    CHECK(quick2() != nullptr);

    player->character->chocobo.mountState = kCharacterMountStateChocobo;
    static_cast<void>(move(-101.0F));
    CHECK(quick2() == nullptr);
    player->character->chocobo.mountState = kCharacterMountStateNone;
    static_cast<void>(move(-100.0F));
    CHECK(quick2() != nullptr);

    REQUIRE(runtime.AddActorStatusEffect(seed.sessionId, player->ActorId(), 223201U, 1U, 1U, 60U, 0U).Succeeded());
    static_cast<void>(move(-101.0F));
    CHECK(quick2() == nullptr);
    REQUIRE(runtime.RemoveActorStatusEffect(seed.sessionId, player->ActorId(), 223201U).Succeeded());
    static_cast<void>(move(-100.0F));
    CHECK(quick2() != nullptr);

    // Toggling the stance off removes the owned Quick2 and restores the base speed.
    const auto stanceOff = cast();
    CHECK_FALSE(hasSearch());
    CHECK(quick2() == nullptr);
    CHECK(runSpeed(stanceOff.clientSends) == nearRun);
}

TEST_CASE("gathering sense and search keep visible status slots compact", "[map][status][action-runtime]")
{
    using namespace bahamut::map;
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    SeededMapRuntime                                          runtime(zones);
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* session = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(session != nullptr);
    const auto sense = runtime.AddActorStatusEffect(seed.sessionId, session->ActorId(), 230105U, 1U, 1U, 15U, 0U);
    REQUIRE(sense.Succeeded());
    CHECK(sense.clientSends.empty());
    const auto visible = runtime.AddActorStatusEffect(seed.sessionId, session->ActorId(), 223129U, 1U, 1U, 30U, 0U);
    REQUIRE(visible.Succeeded());
    REQUIRE(visible.clientSends.size() == 2U);
    CHECK(ReadUInt16At(visible.clientSends[0].payload, 0) == 0U);
    CHECK(ReadUInt16At(visible.clientSends[0].payload, 2) == 23129U);
    const auto search = runtime.AddActorStatusEffect(seed.sessionId, session->ActorId(), 230106U, 1U, 1U, 30U, 0U);
    REQUIRE(search.Succeeded());
    CHECK(search.clientSends.empty());
    const auto removed = runtime.RemoveActorStatusEffect(
        seed.sessionId, session->ActorId(), 230105U);
    REQUIRE(removed.Succeeded());
    CHECK(removed.clientSends.empty());
    CHECK(session->statusEffects.Has(ToEffectId(30106U)));
    CHECK(session->character->statusEffects.size() == 2U);
    const auto snapshot = BuildActorStatusSnapshotPacket(
        session->ActorId(), session->character->statusEffects);
    REQUIRE(snapshot.has_value());
    CHECK(ReadUInt16At(snapshot->payload, 0) == 23129U);
    CHECK(ReadUInt16At(snapshot->payload, 2) == 0U);
}

TEST_CASE("production quest kill hooks do not add fixed EXP", "[map][lua][experience][action-runtime]")
{
    using namespace bahamut::map;

    struct KillCase
    {
        std::uint32_t questId;
        std::int32_t  phase;
        std::uint32_t spawnId;
        const char*   script;
    };

    bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
    REQUIRE(host.StartupSucceeded());
    LuaHostMapRuntime lua(host);
    for (const auto& test : std::array{
             KillCase{ 110001U, 5, 193001U, "quests/main_scenario/Limsa_Lominsa/01_Shapeless_Melody" },
             KillCase{ 110002U, 50, 128001U, "quests/main_scenario/Limsa_Lominsa/02_Treasures_of_the_Main" },
             KillCase{ 110004U, 20, 192000U, "quests/main_scenario/Limsa_Lominsa/04_Never_the_Twain_Shall_Meet" },
             KillCase{ 110004U, 20, 192001U, "quests/main_scenario/Limsa_Lominsa/04_Never_the_Twain_Shall_Meet" },
             KillCase{ 110012U, 10, 170012U, "quests/main_scenario/Uldah/04_Calamity_Cometh" } })
    {
        INFO(test.questId << "/" << test.spawnId);
        const auto loaded = host.LoadScriptCached(test.script);
        INFO(loaded.message);
        REQUIRE(loaded.Succeeded());
        REQUIRE(host.HasCachedQuestById(test.questId));
        const auto* spawnPoint = luaFixtures::ProductionMobSpawnPoints().FindByBattleNpcId(test.spawnId);
        REQUIRE(spawnPoint != nullptr);
        auto player = luaFixtures::MakeSession();
        player.character->scenarioQuests.push_back({ 0, test.questId, "{}", 0, static_cast<std::uint16_t>(test.phase) });
        player.character->vars.push_back({ "Quest[" + std::to_string(test.questId) + "]Prog", test.phase, 0 });
        const auto killed = lua.CallQuestKillHookById(player, player.zoneId, "test", test.questId, spawnPoint->actorClassId);
        INFO(killed.message);
        REQUIRE(killed.Succeeded());
        CHECK(killed.runtimeActions.empty());
    }
}

TEST_CASE("Lua mob policy overrides native template initialization", "[map][lua][experience][action-runtime]")
{
    using namespace bahamut::map;
    auto selected           = *luaFixtures::ProductionMobSpawnPoints().FindByBattleNpcId(184000U);
    auto suppressedTemplate = *luaFixtures::ProductionMobSpawnPoints().FindByBattleNpcId(193001U);
    REQUIRE_FALSE(selected.noExperience);
    REQUIRE_FALSE(suppressedTemplate.noExperience);
    // Exercise future template exceptions without suppressing production mobs.
    suppressedTemplate.noExperience = true;
    int  policy                     = -1;
    bool respawn                    = false;
    int  objectiveReward            = 0;
    SECTION("objective rewards remain separate")
    {
        policy          = 1;
        objectiveReward = 50;
    }
    SECTION("template defaults")
    {
    }
    SECTION("Lua suppresses selected rewards")
    {
        policy = 1;
    }
    SECTION("Lua enables a suppressed template explicitly")
    {
        policy = 0;
    }
    SECTION("nonzero suppresses rewards")
    {
        policy = -2;
    }
    SECTION("respawn restores the template policy")
    {
        policy  = 1;
        respawn = true;
    }
    auto seed                                 = luaFixtures::MakeSession();
    seed.character->parameters.mainSkill      = bahamut::ClassId::Thm;
    seed.character->parameters.mainSkillLevel = 1U;
    REQUIRE(seed.character->classLevels.SetLevelForClassId(bahamut::ClassId::Thm, 1U));
    REQUIRE(seed.character->classExperience.SetExperienceForClassId(bahamut::ClassId::Thm, 0U));
    seed.character->restBonus = 0U;
    seed.character->statusEffects.clear();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host(std::filesystem::current_path() / "src/test/tests/fixtures/lua/mob_exp_policy");
    sol::state_view                                           state(host.RawState());
    REQUIRE(state.safe_script_file("scripts/enum/mob_modifier.lua", sol::script_pass_on_error).valid());
    state["EXP_POLICY"]       = policy;
    state["RESPAWN"]          = respawn;
    state["OBJECTIVE_REWARD"] = objectiveReward;
    LuaHostMapRuntime lua(host);
    SeededMapRuntime  runtime(zones, lua);
    runtime.SetLevelGrowth(MakeTestLevelGrowth());
    for (auto* spawnPoint : { &selected, &suppressedTemplate })
    {
        spawnPoint->zoneId          = seed.zoneId;
        spawnPoint->contentAreaName = "ExpPolicyProbe";
        spawnPoint->level = spawnPoint->maxLevel = 1U;
    }
    const MobSpawnPoints catalog({ selected, suppressedTemplate });
    lua.SetMobSpawnPoints(catalog);
    runtime.SetMobSpawnPoints(catalog);
    const auto login = runtime.ProcessSessionBegin({ seed.sessionId, true });
    INFO(login.luaRuntimeStatus.message);
    REQUIRE(login.Succeeded());
    const auto completed = BuildLanguageCodePacket(seed.sessionId, 1U);
    REQUIRE(completed.has_value());
    const auto stream = MakeStream({ *completed });
    REQUIRE(stream.has_value());
    const auto entered = runtime.ProcessClientPacketStream(*stream);
    INFO(entered.luaRuntimeStatus.message);
    REQUIRE(entered.Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->contentAreas.size() == 1U);
    CHECK(player->character->classExperience.GetExperienceForClassId(bahamut::ClassId::Thm).value() == static_cast<std::uint32_t>(objectiveReward));
    auto& area = player->contentAreas.front();
    REQUIRE(area.spawnedActors.size() == (respawn ? 4U : 2U));
    player->character->currentContentInstanceId = ContentInstanceIdOf(area);
    for (const auto& spawnPoint : { selected, suppressedTemplate })
    {
        const auto actor = std::find_if(area.spawnedActors.begin(), area.spawnedActors.end(), [&](const auto& entry)
                                        {
                                            return entry.battleNpcId == spawnPoint.battleNpcId;
                                        });
        REQUIRE(actor != area.spawnedActors.end());
        auto&      mob        = runtime.Mobs().GetOrCreate(actor->actorId);
        const bool suppressed = policy == -1 || respawn
                                    ? actor->battleNpcId == suppressedTemplate.battleNpcId
                                    : policy != 0;
        CHECK(mob.noExperience == suppressed);
        const auto before = player->character->classExperience.GetExperienceForClassId(bahamut::ClassId::Thm).value();
        const auto killed = runtime.DamageMob(mob.actorId, player->ActorId(), mob.hp);
        REQUIRE(killed.Succeeded());
        const auto after = player->character->classExperience.GetExperienceForClassId(bahamut::ClassId::Thm).value();
        CHECK((after > before) == !suppressed);
    }
}

TEST_CASE("ambient spawn and Lua policies gate native rewards", "[map][lua][experience][action-runtime]")
{
    using namespace bahamut::map;
    const auto& population = bahamut::test::ProductionMapStaticData()->population;
    const auto  rows       = QueryAmbientMobs{ population }.GetAmbientMobRows();
    INFO(rows.dbStatus.message);
    REQUIRE(rows.Succeeded());
    const auto found = std::find_if(rows.rows.begin(), rows.rows.end(), [](const auto& row)
                                    {
                                        return row.allegiance == kEnemyTargetingAllegiance && row.privateAreaName.empty() && row.sharedSlotKey.empty();
                                    });
    REQUIRE(found != rows.rows.end());
    for (const auto& [templateSuppressed, overrideValue] :
         std::array<std::pair<bool, int>, 4>{ { { false, -1 }, { true, -1 }, { false, 1 }, { true, 0 } } })
    {
        INFO("template suppressed=" << templateSuppressed << " Lua override=" << overrideValue);
        auto seed                                 = luaFixtures::MakeSession();
        seed.character->parameters.mainSkill      = bahamut::ClassId::Thm;
        seed.character->parameters.mainSkillLevel = 1U;
        REQUIRE(seed.character->classLevels.SetLevelForClassId(bahamut::ClassId::Thm, 1U));
        REQUIRE(seed.character->classExperience.SetExperienceForClassId(bahamut::ClassId::Thm, 0U));
        seed.character->restBonus = 0U;
        seed.character->statusEffects.clear();
        bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
        auto                                                      zones = luaFixtures::MakeZoneRegistry();
        auto                                                      row   = *found;
        row.zoneId                                                      = seed.zoneId;
        row.position                                                    = seed.character->position;
        row.level = row.maxLevel = 1U;
        row.spawnStartHour = row.spawnEndHour = 0U;
        row.spawnWeather                      = 0U;
        row.noExperience                      = templateSuppressed;
        const auto spawns                     = BuildAmbientMobSpawns({ row }, {}, zones);
        REQUIRE(spawns.size() == 1U);
        CHECK(spawns.front().noExperience == templateSuppressed);
        const auto&            spawn = spawns.front().spawn;
        MapLuaStaticActorEntry actor{ spawn.actorId, spawn.uniqueId, spawn.actorClassId, spawn.classPath, spawn.className };
        actor.hasPosition = true;
        actor.position    = spawn.position;
        bahamut::lua::LuaHost host(std::filesystem::current_path() / "src/test/tests/fixtures/lua/mob_exp_policy");
        sol::state_view       state(host.RawState());
        REQUIRE(state.safe_script_file("scripts/enum/mob_modifier.lua", sol::script_pass_on_error).valid());
        state["EXP_POLICY"]           = overrideValue;
        state["AMBIENT_ACTOR_ID"]     = spawn.actorId;
        state["LINK_RADIUS_OVERRIDE"] = templateSuppressed ? 20 : 0;
        state["NO_LINK_MODIFIER_ID"]  = bahamut::kNoLinkMobModifierId;
        state["NO_LINK_OVERRIDE"]     = overrideValue;
        LuaHostMapRuntime lua(host, std::vector<MapLuaStaticActorEntry>{}, std::vector<MapLuaStaticActorEntry>{ actor });
        SeededMapRuntime  runtime(zones, lua);
        runtime.SetLevelGrowth(MakeTestLevelGrowth());
        runtime.SetAmbientMobSpawns(spawns);
        const auto login = runtime.ProcessSessionBegin({ seed.sessionId, true });
        INFO(login.luaRuntimeStatus.message);
        REQUIRE(login.Succeeded());
        const auto completed = BuildLanguageCodePacket(seed.sessionId, 1U);
        REQUIRE(completed.has_value());
        const auto stream = MakeStream({ *completed });
        REQUIRE(stream.has_value());
        const auto entered = runtime.ProcessClientPacketStream(*stream);
        INFO(entered.luaRuntimeStatus.message);
        REQUIRE(entered.Succeeded());
        auto* player = runtime.Sessions().GetSession(seed.sessionId);
        REQUIRE(player != nullptr);
        const auto* mob = runtime.Mobs().Get(spawn.actorId);
        REQUIRE(mob != nullptr);
        REQUIRE(mob->hp > 0U);
        const bool suppressed = overrideValue == -1 ? templateSuppressed : overrideValue != 0;
        CHECK(mob->noExperience == suppressed);
        CHECK(mob->linkRadiusYalms == (templateSuppressed ? 20.0 : kDefaultMobLinkRadiusYalms));
        CHECK(mob->noLink == (overrideValue != 0));
        REQUIRE(runtime.DamageMob(mob->actorId, player->ActorId(), mob->hp).Succeeded());
        CHECK((player->character->classExperience.GetExperienceForClassId(bahamut::ClassId::Thm).value() > 0U) == !suppressed);
    }
}

TEST_CASE("Regen skips player KO callbacks while retaining status lifecycle", "[map][lua][effects][action-runtime]")
{
    using namespace bahamut::map;
    auto  seed          = luaFixtures::MakeSession();
    auto& seedCharacter = *seed.character;
    seedCharacter.statusEffects.clear();
    seedCharacter.parameters.hp             = 400U;
    seedCharacter.parameters.mp             = 500U;
    seedCharacter.parameters.mainSkill      = bahamut::ClassId::Cnj;
    seedCharacter.parameters.mainSkillLevel = 50U;
    REQUIRE(seedCharacter.classLevels.SetLevelForClassId(bahamut::ClassId::Cnj, 50U));
    seedCharacter.currentJob       = bahamut::ClassId::Whm;
    seedCharacter.actorState       = bahamut::protocol::map::kSetActorStateActive;
    seedCharacter.position         = {};
    seedCharacter.acquiredCommands = { 27358U };
    seedCharacter.hotbar.classId   = bahamut::ClassId::Cnj;
    seedCharacter.hotbar.entries   = { { 0U, 27358U, 0U } };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(seedCharacter);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime                                         lua(host);
    SeededMapRuntime                                          runtime(zones, lua);
    runtime.SetCommandAcquisition(LoadCommandAcquisition());
    const auto spells     = LoadSpellList();
    const auto definition = std::find_if(spells.begin(), spells.end(), [](const auto& spell)
                                         {
                                             return spell.id == 27358U;
                                         });
    REQUIRE(definition != spells.end());
    CHECK(definition->classId == 27U);
    CHECK(definition->level == 35U);
    CHECK(definition->battle.commandType == BattleCommandType::Magic);
    CHECK(definition->battle.scriptName == "actions/spells/regen");
    CHECK(definition->battle.statusId == 223180U);
    CHECK(definition->battle.statusDuration == 45U);
    CHECK(definition->battle.castTimeMs == 2000U);
    CHECK(definition->battle.recastSeconds == 5U);
    CHECK(definition->battle.mpCost == 20U);
    CHECK(definition->battle.tpCost == 0U);
    for (const auto& spell : spells)
    {
        REQUIRE(runtime.BattleCommands().Register(spell.id, spell.battle));
    }
    auto losses = LoadStatusEffectCatalog();
    REQUIRE(losses.Succeeded());
    const auto regenLoss = losses.catalog.FindLossText(223180U);
    REQUIRE(regenLoss.has_value());
    CHECK_FALSE(regenLoss->silentOnLoss);
    CHECK(regenLoss->lossTextId == 30331U);
    // The seed's Regen row is lost on death, so a KO clears it. This probe
    // covers the KO-time lifecycle of a status that outlasts the KO, so the
    // death bit is cleared on the otherwise unchanged row.
    losses.catalog.Add(
        223180U,
        *regenLoss,
        losses.catalog.FindAddPolicy(223180U),
        losses.catalog.FindFlags(223180U) & ~status_effect_flag::kLostOnDeath);
    runtime.SetStatusEffectCatalog(std::move(losses.catalog));
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    auto& character = *player->character;
    REQUIRE(character.parameters.mainSkill == bahamut::ClassId::Cnj);
    REQUIRE(character.parameters.mainSkillLevel == 50U);
    REQUIRE(character.currentJob == bahamut::ClassId::Whm);
    REQUIRE(character.actorState == bahamut::protocol::map::kSetActorStateActive);
    REQUIRE(player->actorModifiers.empty());
    REQUIRE(character.activeEquipment.entries.empty());
    REQUIRE(character.parameters.enhancementMagicPotency == 297U);
    // Keep the lifecycle probe at the first Regen breakpoint (176 potency).
    player->actorModifiers.push_back({ player->ActorId(), 25U, -121 });
    REQUIRE_FALSE(player->HasMinimumHpLock());
    REQUIRE_FALSE(player->IsKO());
    REQUIRE(player->Hp() == 400U);
    REQUIRE(player->HpMax() > player->Hp() + 1U);
    REQUIRE(character.parameters.mp == 500U);
    REQUIRE(player->statusEffects.Empty());
    const auto              actorId   = player->ActorId();
    const auto              initialHp = player->Hp();
    const auto              initialMp = character.parameters.mp;
    constexpr std::uint64_t startAt   = 1000U;
    const auto              started   = runtime.ProcessCommandRequest(seed.sessionId, 27358U, actorId, startAt);
    REQUIRE(started.Succeeded());
    CHECK(character.parameters.mp == initialMp);
    const auto utcMillis = []()
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::system_clock::now().time_since_epoch())
                                              .count());
    };
    const auto beforeCompletion = utcMillis();
    const auto completed        = runtime.TickBattleCommandsAt(seed.sessionId, startAt + definition->battle.castTimeMs + 1000U);
    const auto afterCompletion  = utcMillis();
    REQUIRE(completed.Succeeded());
    REQUIRE(completed.finalized);
    CHECK(character.parameters.mp == initialMp - CalculateSpellCost(50U, 20U));
    REQUIRE(player->battleCommandReadyAt.contains(27358U));
    const auto readyAt = player->battleCommandReadyAt.at(27358U);
    CHECK(readyAt >= beforeCompletion + 5000U);
    CHECK(readyAt <= afterCompletion + 5000U);
    CHECK(player->Hp() == initialHp);
    REQUIRE(player->statusEffects.Size() == 1U);
    const auto* regen = player->statusEffects.Get(ToEffectId(23180U));
    REQUIRE(regen != nullptr);
    const StatusEffect finalizedRegen = *regen;
    CHECK(finalizedRegen.magnitude == 1U);
    CHECK(finalizedRegen.sourceActorId == actorId);
    CHECK(finalizedRegen.instanceGeneration != 0U);
    CHECK(finalizedRegen.tickIntervalMs == 3000U);
    CHECK(finalizedRegen.durationMs == 45000U);
    CHECK(finalizedRegen.lastTickAt == finalizedRegen.appliedAt);
    CHECK(finalizedRegen.tickCount == 0U);
    REQUIRE(character.statusEffects.size() == 1U);
    CHECK(character.statusEffects.front().statusId == 223180U);
    CHECK(character.statusEffects.front().magnitude == 1U);
    CHECK(character.statusEffects.front().duration == 45U);
    CHECK(character.statusEffects.front().tick == 3U);

    const auto hasHpPublication = [&](const auto& sends)
    {
        return std::any_of(sends.begin(), sends.end(), [&](const auto& packet)
                           {
                               return packet.header.sourceId == actorId &&
                                      HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty) &&
                                      FindProperty(packet, "charaWork.parameterSave.hp[0]").has_value();
                           });
    };
    const auto lossCount = [&](const auto& sends)
    {
        return std::count_if(sends.begin(), sends.end(), [&](const auto& packet)
                             {
                                 return packet.header.sourceId == actorId &&
                                        HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
                                        ReadUInt32At(packet.payload, 0x04) == 0x7C000062U &&
                                        ReadUInt16At(packet.payload, 0x24) == 0U &&
                                        ReadUInt32At(packet.payload, 0x28) == actorId &&
                                        ReadUInt16At(packet.payload, 0x2E) == 30331U &&
                                        ReadUInt32At(packet.payload, 0x30) == (kStatusLossRowType | 223180U);
                             });
    };
    const auto enterKO = [&]()
    {
        constexpr std::uint32_t attackerId = 0x40001002U;
        auto&                   attacker   = runtime.Mobs().GetOrCreate(attackerId);
        attacker.zoneId                    = player->zoneId;
        attacker.level                     = character.parameters.mainSkillLevel;
        attacker.hp = attacker.hpMax = 1000U;
        attacker.position            = character.position;
        attacker.isHostile           = true;
        REQUIRE(player->statusEffects.Get(ToEffectId(23180U))->tickCount == 0U);
        const auto damage = runtime.DamagePlayer(seed.sessionId, attackerId, initialHp * 2U, finalizedRegen.appliedAt + 1000U);
        REQUIRE(damage.Succeeded());
        REQUIRE(damage.actualDamageTaken == initialHp);
        REQUIRE(player->IsKO());
        REQUIRE(player->Hp() == 0U);
        REQUIRE(character.actorState == bahamut::protocol::map::kSetActorStateDead);
        const auto* retained = player->statusEffects.Get(ToEffectId(23180U));
        REQUIRE(retained != nullptr);
        CHECK(retained->instanceGeneration == finalizedRegen.instanceGeneration);
        CHECK(retained->sourceActorId == actorId);
        CHECK(retained->appliedAt == finalizedRegen.appliedAt);
        CHECK(retained->tickCount == 0U);
        CHECK(character.statusEffects.size() == 1U);
        const auto mpAfterCast    = character.parameters.mp;
        const auto readyAfterCast = player->battleCommandReadyAt;
        CHECK(runtime.ProcessCommandRequest(seed.sessionId, 27358U, actorId, finalizedRegen.appliedAt + 1001U).error == MapCastBattleCommandError::CasterIsKO);
        CHECK(character.parameters.mp == mpAfterCast);
        CHECK(player->battleCommandReadyAt == readyAfterCast);

        auto peerCharacter = seedCharacter;
        peerCharacter.id   = 0x200U;
        peerCharacter.name = "Regen Peer";
        dbInterface.db.AddCharacter(peerCharacter);
        REQUIRE(runtime.ProcessSessionBegin({ peerCharacter.id, true }).Succeeded());
        auto* peer = runtime.Sessions().GetSession(peerCharacter.id);
        REQUIRE(peer != nullptr);
        REQUIRE(peer->character.has_value());
        REQUIRE_FALSE(peer->IsKO());
        REQUIRE(peer->character->parameters.mainSkill == bahamut::ClassId::Cnj);
        REQUIRE(peer->character->currentJob == bahamut::ClassId::Whm);
        REQUIRE(peer->character->parameters.mainSkillLevel == 50U);
        const auto peerMp    = peer->character->parameters.mp;
        const auto peerReady = peer->battleCommandReadyAt;
        // A KO lock-on cannot take Regen, so the request falls back to the caster.
        const auto fallbackAt = finalizedRegen.appliedAt + 1001U;
        const auto fallback   = runtime.ProcessCommandRequest(peerCharacter.id, 27358U, actorId, fallbackAt);
        REQUIRE(fallback.Succeeded());
        CHECK(fallback.targetActorId == peerCharacter.id);
        CHECK(peer->character->parameters.mp == peerMp);
        CHECK(peer->battleCommandReadyAt == peerReady);
        CHECK(peer->statusEffects.Empty());
        const auto landed = runtime.TickBattleCommandsAt(peerCharacter.id, fallbackAt + definition->battle.castTimeMs + 1000U);
        REQUIRE(landed.Succeeded());
        REQUIRE(landed.finalized);
        CHECK(peer->character->parameters.mp == peerMp - CalculateSpellCost(50U, 20U));
        REQUIRE(peer->statusEffects.Get(ToEffectId(23180U)) != nullptr);
        CHECK(peer->statusEffects.Get(ToEffectId(23180U))->sourceActorId == peerCharacter.id);
        CHECK(player->statusEffects.Get(ToEffectId(23180U))->instanceGeneration == finalizedRegen.instanceGeneration);
    };
    const auto checkSkippedTicks = [&]()
    {
        const auto early = runtime.TickStatusEffectsAt(seed.sessionId, finalizedRegen.appliedAt + 2999U);
        REQUIRE(early.Succeeded());
        CHECK(player->Hp() == 0U);
        CHECK_FALSE(hasHpPublication(early.clientSends));
        CHECK(player->statusEffects.Get(ToEffectId(23180U))->tickCount == 0U);
        const auto due = runtime.TickStatusEffectsAt(seed.sessionId, finalizedRegen.appliedAt + 3000U);
        REQUIRE(due.Succeeded());
        CHECK(player->Hp() == 0U);
        CHECK(player->IsKO());
        CHECK_FALSE(hasHpPublication(due.clientSends));
        REQUIRE(player->statusEffects.Get(ToEffectId(23180U)) != nullptr);
        CHECK(player->statusEffects.Get(ToEffectId(23180U))->tickCount == 1U);
        CHECK(player->statusEffects.Get(ToEffectId(23180U))->lastTickAt == finalizedRegen.appliedAt + 3000U);
        const auto repeated = runtime.TickStatusEffectsAt(seed.sessionId, finalizedRegen.appliedAt + 3000U);
        REQUIRE(repeated.Succeeded());
        CHECK(player->Hp() == 0U);
        CHECK_FALSE(hasHpPublication(repeated.clientSends));
        CHECK(player->statusEffects.Get(ToEffectId(23180U))->tickCount == 1U);
        const auto deathTimer = player->deathTimerMs;
        REQUIRE(deathTimer > 2000U);
        REQUIRE(runtime.TickPlayerKOAt(seed.sessionId, finalizedRegen.appliedAt + 3000U).Succeeded());
        CHECK(player->deathTimerMs == deathTimer - 2000U);
        CHECK(player->Hp() == 0U);
        CHECK(player->IsKO());
    };
    const auto checkRemoved = [&](const auto& sends)
    {
        CHECK(lossCount(sends) == 1);
        CHECK_FALSE(hasHpPublication(sends));
        CHECK(player->statusEffects.Empty());
        CHECK(character.statusEffects.empty());
        CHECK(player->Hp() == 0U);
        CHECK(player->IsKO());
        CHECK(std::any_of(sends.begin(), sends.end(), [&](const auto& packet)
                          {
                              return packet.header.sourceId == actorId &&
                                     HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorStatus) &&
                                     ReadUInt16At(packet.payload, 2) == 0U;
                          }));
    };

    SECTION("living player retains one non-saturating due heal")
    {
        REQUIRE(runtime.TickStatusEffectsAt(seed.sessionId, finalizedRegen.appliedAt + 2999U).Succeeded());
        CHECK(player->Hp() == initialHp);
        const auto due = runtime.TickStatusEffectsAt(seed.sessionId, finalizedRegen.appliedAt + 3000U);
        REQUIRE(due.Succeeded());
        CHECK(player->Hp() == initialHp + 1U);
        CHECK(hasHpPublication(due.clientSends));
        CHECK(player->statusEffects.Get(ToEffectId(23180U))->tickCount == 1U);
        const auto repeated = runtime.TickStatusEffectsAt(seed.sessionId, finalizedRegen.appliedAt + 3000U);
        REQUIRE(repeated.Succeeded());
        CHECK(player->Hp() == initialHp + 1U);
        CHECK_FALSE(hasHpPublication(repeated.clientSends));
        CHECK(character.parameters.mp == initialMp - CalculateSpellCost(50U, 20U));
    }
    SECTION("production player KO retains expiry and one wear-off row")
    {
        enterKO();
        checkSkippedTicks();
        const auto expired = runtime.TickStatusEffectsAt(seed.sessionId, finalizedRegen.ExpiresAt());
        REQUIRE(expired.Succeeded());
        checkRemoved(expired.clientSends);
        CHECK(runtime.TickStatusEffectsAt(seed.sessionId, finalizedRegen.ExpiresAt()).clientSends.empty());
        CHECK(runtime.TickStatusEffectsAt(seed.sessionId, finalizedRegen.ExpiresAt() + 3000U).clientSends.empty());
        CHECK(player->Hp() == 0U);
        CHECK(player->IsKO());
    }
    SECTION("production player KO retains explicit status removal")
    {
        enterKO();
        checkSkippedTicks();
        const auto removed = runtime.RemoveActorStatusEffect(seed.sessionId, actorId, 223180U);
        REQUIRE(removed.Succeeded());
        checkRemoved(removed.clientSends);
        CHECK(runtime.TickStatusEffectsAt(seed.sessionId, finalizedRegen.appliedAt + 6000U).clientSends.empty());
        CHECK(runtime.TickStatusEffectsAt(seed.sessionId, finalizedRegen.ExpiresAt()).clientSends.empty());
        CHECK(player->Hp() == 0U);
        CHECK(player->IsKO());
    }
}

TEST_CASE("resolved typed loot survives real Lua content spawning and replacement initialization", "[map][lua][loot][action-runtime]")
{
    using namespace bahamut::map;
    LootPopulationFiles files;
    files.Write("mob_pools.yaml", data::ReadFile("data/mob_pools.yaml"));
    files.Write("enums/item.yaml", data::ReadFile("data/enums/item.yaml"));
    files.Write("mob_race_parts.yaml", data::ReadFile("data/mob_race_parts.yaml"));
    files.Write("mob_part_rules.yaml", data::ReadFile("data/mob_part_rules.yaml"));
    files.Write("content_mob_drops.yaml", "classes: {}\n");
    auto selectedDocument = bahamut::yaml::Read(data::ReadFile("data/zones/uldah_184/mobs.yaml"));
    selectedDocument["templates"]["escaped_goobbue"]["loot"] =
        bahamut::yaml::Read("drops: [{item: GIGANTOAD_SKIN, quantity: 1, chance: 5.0}]");
    files.Write("zones/uldah_184/mobs.yaml", YAML::Dump(selectedDocument));
    files.Write("zones/rhotano_sea_193/mobs.yaml", data::ReadFile("data/zones/rhotano_sea_193/mobs.yaml"));
    const std::array catalogItems = {
        MapLuaItemEntry{ .itemId = static_cast<std::uint32_t>(bahamut::Item::GigantoadSkin) }
    };
    const auto population     = data::LoadMobPopulation(catalogItems, files.root);
    const auto spawnPointRows = QueryMobSpawnPoints{ population }.GetMobSpawnPoints({});
    REQUIRE(spawnPointRows.Succeeded());
    const MobSpawnPoints resolved(spawnPointRows.spawnPoints);
    const auto*          selectedSource = resolved.FindByBattleNpcId(184000U);
    const auto*          absentSource   = resolved.FindByBattleNpcId(193001U);
    REQUIRE(selectedSource != nullptr);
    REQUIRE(absentSource != nullptr);
    REQUIRE(selectedSource->loot);
    CHECK_FALSE(absentSource->loot);
    const auto selectedLoot = selectedSource->loot;
    REQUIRE(selectedLoot->drops.size() == 1U);
    CHECK(selectedLoot->drops.front().itemId == static_cast<std::uint32_t>(bahamut::Item::GigantoadSkin));
    CHECK(selectedLoot->drops.front().quantity == 1U);
    CHECK(selectedLoot->drops.front().chancePercent == 5.0);
    files.Write("zones/uldah_184/mobs.yaml", data::ReadFile("data/zones/uldah_184/mobs.yaml"));
    const auto omitted            = data::LoadMobPopulation(catalogItems, files.root);
    const auto omittedSpawnPoints = QueryMobSpawnPoints{ omitted }.GetMobSpawnPoints({});
    REQUIRE(omittedSpawnPoints.Succeeded());
    const MobSpawnPoints omittedCatalog(omittedSpawnPoints.spawnPoints);
    REQUIRE(omittedCatalog.FindByBattleNpcId(184000U) != nullptr);
    CHECK_FALSE(omittedCatalog.FindByBattleNpcId(184000U)->loot);

    // Copy the existing Login fixture; subsequent Login packets spawn into its real area.
    auto       playerScript = data::ReadFile("src/test/tests/fixtures/lua/mob_exp_policy/globals/player.lua");
    const auto hook         = playerScript.find("function onLogin(player)");
    REQUIRE(hook != std::string::npos);
    const auto lineEnd = playerScript.find('\n', hook);
    REQUIRE(lineEnd != std::string::npos);
    playerScript.insert(lineEnd + 1U, R"lua(    if LOOT_EXISTING_AREA_ID then
        local area = player:getZone():getContentArea(LOOT_EXISTING_AREA_ID)
        for _, id in ipairs({ 184000, 193001 }) do
            getWorldManager().spawnBattleNpcById(id, area)
        end
        return
    end
)lua");
    files.Write("lua/globals/player.lua", playerScript);
    auto                                                      seed = luaFixtures::MakeSession();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host(files.root / "lua");
    sol::state_view                                           state(host.RawState());
    REQUIRE(state.safe_script_file("scripts/enum/mob_modifier.lua", sol::script_pass_on_error).valid());
    state["EXP_POLICY"]       = -1;
    state["RESPAWN"]          = true;
    state["OBJECTIVE_REWARD"] = 0;
    LuaHostMapRuntime lua(host);
    SeededMapRuntime  runtime(zones, lua);
    const auto        login = runtime.ProcessSessionBegin({ seed.sessionId, true });
    INFO(login.luaRuntimeStatus.message);
    REQUIRE(login.Succeeded());
    const auto language = BuildLanguageCodePacket(seed.sessionId, 1U);
    REQUIRE(language.has_value());
    const auto stream = MakeStream({ *language });
    REQUIRE(stream.has_value());
    std::array<std::uint32_t, 2> actualActorIds{};
    for (std::size_t stage = 0; stage < 3; ++stage)
    {
        INFO(stage);
        const bool withLoot = stage != 1U;
        auto       selected = withLoot ? *selectedSource : *omittedCatalog.FindByBattleNpcId(184000U);
        auto       absent   = *absentSource;
        for (auto* spawnPoint : { &selected, &absent })
        {
            // Retain the existing fixture's zone/area spawn point, class, pool, IDs and positions.
            spawnPoint->zoneId          = seed.zoneId;
            spawnPoint->contentAreaName = "ExpPolicyProbe";
        }
        const MobSpawnPoints catalog({ selected, absent });
        lua.SetMobSpawnPoints(catalog);
        runtime.SetMobSpawnPoints(catalog);
        const auto entered = runtime.ProcessClientPacketStream(*stream);
        INFO(entered.luaRuntimeStatus.message);
        REQUIRE(entered.Succeeded());
        const auto* session = runtime.Sessions().GetSession(seed.sessionId);
        REQUIRE(session != nullptr);
        REQUIRE(session->contentAreas.size() == 1U);
        const auto& area = session->contentAreas.front();
        REQUIRE(area.spawnedActors.size() == 4U + stage * 2U);
        CHECK(session->loginLuaCallCount == stage + 1U);
        state["LOOT_EXISTING_AREA_ID"] = area.contentAreaId;
        for (const auto& spawned : area.spawnedActors)
        {
            const auto index = spawned.battleNpcId == 184000U ? 0U : 1U;
            CHECK((spawned.battleNpcId == 184000U || spawned.battleNpcId == 193001U));
            if (stage == 0U && actualActorIds[index] == 0U)
            {
                actualActorIds[index] = spawned.actorId;
            }
            CHECK(spawned.actorId == actualActorIds[index]);
            const auto* mob = runtime.Mobs().Get(spawned.actorId);
            REQUIRE(mob != nullptr);
            CHECK(mob->owningSessionId == seed.sessionId);
            CHECK(mob->owningContentAreaId == area.contentAreaId);
            if (spawned.battleNpcId == 184000U && withLoot)
            {
                CHECK(mob->loot == selectedLoot);
            }
            else
            {
                CHECK_FALSE(mob->loot);
            }
        }
    }
}

TEST_CASE("Truth EventStart publishes one complete actor before its hint and keeps its lease", "[map][lua][gathering][action-runtime]")
{
    using namespace bahamut::map;
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    seed.character->position                  = {};
    seed.character->parameters.mainSkill      = gathering::kClassMiner;
    seed.character->parameters.mainSkillLevel = 50U;
    REQUIRE(seed.character->classLevels.SetLevelForClassId(bahamut::ClassId::Min, 50U));
    REQUIRE(seed.character->classLevels.SetLevelForClassId(bahamut::ClassId::Btn, 50U));
    seed.character->gmLevel          = 3;
    seed.character->acquiredCommands = { 29727U };
    seed.character->hotbar.classId   = gathering::kClassMiner;
    seed.character->hotbar.entries   = { { 0U, 29727U, 0U, 0U } };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    bahamut::lua::LuaHost                                     host(luaFixtures::ProjectScriptsRoot());
    const auto                                                activity = LoadActivityCatalogs();
    REQUIRE(activity.Succeeded());
    std::vector<gathering::GatheringPoint>        points;
    std::vector<MapLuaGatheringPointActorBinding> bindings;
    std::vector<ScriptActorSpawnDefinition>       actors;
    for (std::uint32_t id : { 1U, 2U, 3U, 4U })
    {
        gathering::GatheringPoint point;
        point.id            = id;
        point.zoneId        = seed.zoneId;
        point.placeId       = 1U;
        point.gatheringType = "mining";
        point.classId       = gathering::kClassMiner;
        point.commandId     = gathering::kCommandMine;
        point.actorClassId  = gathering::kActorMine;
        point.grade         = 1;
        point.minLevel      = 1;
        point.radius        = 4;
        point.posX          = static_cast<float>(id * 100);
        point.itemPoolId    = 1;
        point.hidden = point.requiresTruth = id <= 2;
        if (id >= 3)
        {
            point.posX = static_cast<float>((id - 3) * 20);
        }
        if (id == 4)
        {
            point.gatheringType = "logging";
            point.classId       = gathering::kClassBotanist;
            point.commandId     = gathering::kCommandLog;
            point.actorClassId  = gathering::kActorLog;
            point.itemPoolId    = 2;
        }
        points.push_back(point);
        const auto actorId = MakeNpcActorId(seed.zoneId, id + 2);
        bindings.push_back({ actorId, id, seed.zoneId, point.hidden, point.requiresTruth });
        ScriptActorSpawnDefinition actor;
        actor.actorId      = actorId;
        actor.actorNumber  = id + 2;
        actor.actorClassId = point.actorClassId;
        actor.zoneId       = seed.zoneId;
        actor.zoneName     = "test";
        actor.classPath    = "/Chara/Npc/Object/MiningPoint";
        actor.className    = "MiningPoint";
        actor.position.x   = point.posX;
        ActorEventConditions conditions;
        conditions.noticeEventConditions.push_back({ 6, 0, "pushCommand" });
        conditions.pushWithCircleEventConditions.push_back({ "pushCommandIn", 4.0F, false, true, true });
        conditions.pushWithCircleEventConditions.push_back({ "pushCommandOut", 4.0F, true, true, false });
        actor.eventConditions = std::move(conditions);
        actors.push_back(actor);
    }
    auto              catalog = std::make_shared<const GatheringCatalog>(points,
                                                                         std::vector<gathering::LandGatheringPool>{ { 1U, 1U, gathering::kCommandMine, "mining", 1U, "Truth fixture" }, { 2U, 1U, gathering::kCommandLog, "logging", 1U, "Lifecycle fixture" } },
                                                                         std::vector<gathering::LandGatheringPoolEntry>{ { 1U, 3020006U, "Fixture", 100U, 1U, 1U, 0 }, { 2U, 3020006U, "Fixture", 100U, 1U, 1U, 0 } },
                                                                         activity.gathering->Policy());
    auto              zones   = luaFixtures::MakeZoneRegistry();
    LuaHostMapRuntime lua(host, {}, {}, {}, {}, {}, {}, {}, {}, catalog, {}, bindings);
    ZoneDefinition    away;
    away.id        = seed.zoneId + 1;
    away.zoneName  = "sea0Field02";
    away.regionId  = 101;
    away.classPath = "/Area/Zone/ZoneMasterSeaS0";
    REQUIRE(zones.AddZone(std::move(away)) == ZoneRegistryError::None);
    ZonePrivateAreaRegistry privateAreas;
    ZonePrivateArea         privateArea;
    privateArea.id              = 1;
    privateArea.parentZoneId    = seed.zoneId;
    privateArea.classPath       = "/Area/PrivateArea/PrivateAreaMasterPast";
    privateArea.privateAreaName = "PrivateAreaMasterPast";
    privateArea.privateAreaType = 1;
    REQUIRE(privateAreas.AddPrivateArea(std::move(privateArea)) == ZonePrivateAreaRegistryError::None);
    auto peerCharacter = *seed.character;
    peerCharacter.id   = seed.sessionId + 1;
    peerCharacter.name = "GatheringPeer";
    dbInterface.db.AddCharacter(peerCharacter);
    SeededMapRuntime runtime(zones, lua);
    runtime.SetZonePrivateAreaRegistry(privateAreas);
    runtime.SetLevelGrowth(MakeTestLevelGrowth());
    REQUIRE(runtime.LoadGmCommands(host).succeeded);
    runtime.Inventory().SetGatheringActions(LoadGatheringActionsList());
    runtime.SetForcedInstanceActorSpawn(actors);
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    std::uint64_t now           = 1200;
    player->truthGatheringNodes = gathering::TruthNodeSelector(9173, [&]
                                                               {
                                                                   return now;
                                                               });
    player->character->position = {};
    REQUIRE(runtime.ProcessSessionBegin({ peerCharacter.id, true }).Succeeded());
    auto* peer = runtime.Sessions().GetSession(peerCharacter.id);
    REQUIRE(peer != nullptr);
    for (const auto* session : { player, peer })
    {
        const auto plan = PlanLoginZoneIn(*session, zones);
        REQUIRE(plan.Succeeded());
        REQUIRE(runtime.Players().AddOrMovePlayer(*session, plan).Succeeded());
    }
    const auto stream = [&](MapSession& session)
    {
        session.zoneInComplete = true;
        session.updatesLocked  = false;
        const auto packet      = BuildPositionUpdatePacket(session.sessionId, 0.0F, 0.0F, 0.0F, 0.0F, 2);
        REQUIRE(packet);
        auto result = luaFixtures::ProcessClientSubPacket(runtime, *packet);
        INFO(ToString(result.error));
        INFO(result.luaRuntimeStatus.message);
        INFO(result.events.size());
        REQUIRE(result.Succeeded());
        return result;
    };
    const auto checkStatuses = [&](const auto& sends, std::size_t index, bool pushEnabled)
    {
        const auto plan = BuildActorEventStatusPacketPlan(actors[index].actorId, *actors[index].eventConditions, ActorEventConditionEnables{ true, true, true, pushEnabled });
        REQUIRE(plan.Succeeded());
        REQUIRE_FALSE(plan.entries.empty());
        for (const auto& entry : plan.entries)
        {
            REQUIRE(entry.packet);
            CHECK(std::any_of(sends.begin(), sends.end(), [&](const auto& packet)
                              {
                                  return packet.header.sourceId == entry.packet->header.sourceId && packet.GameOpcode() == entry.packet->GameOpcode() && packet.payload == entry.packet->payload;
                              }));
        }
    };
    const auto initialStream = stream(*player);
    checkStatuses(initialStream.clientSends, 2, true);
    checkStatuses(initialStream.clientSends, 3, false);
    CHECK(ContainsAddActorFromSource(initialStream.clientSends, bindings[3].actorId));
    const auto peerStream = stream(*peer);
    checkStatuses(peerStream.clientSends, 2, true);
    checkStatuses(peerStream.clientSends, 3, false);
    const auto peerNormal = peer->normalGatheringNodes.Cached(peer->ActorId(), peer->zoneId);
    REQUIRE(peerNormal);
    const auto peerBefore = *peerNormal;
    REQUIRE(player->streamedTruthGatheringActorIds.empty());
    REQUIRE(peer->streamedTruthGatheringActorIds.empty());
    const auto normal = player->normalGatheringNodes.Cached(player->ActorId(), player->zoneId);
    REQUIRE(normal);
    const auto normalBefore = *normal;
    CHECK((normalBefore == std::vector<std::uint32_t>{ 3U, 4U }));
    const auto use = [&]
    {
        player->character->hotbar.entries[0].recastTime = 0;
        player->battleCommandReadyAt.clear();
        std::vector<std::uint8_t> params;
        bahamut::protocol::game::support::AppendLuaActor(params, seed.sessionId);
        params.push_back(bahamut::protocol::game::support::LUA_PARAM_END);
        const auto event = BuildEventStartPacket(seed.sessionId, seed.sessionId, kStaticActorIdBase | 29727U, 0x30400000U, 0U, 0U, "commandDefault", params);
        REQUIRE(event);
        auto result = luaFixtures::ProcessClientSubPacket(runtime, *event);
        INFO(result.luaRuntimeStatus.message);
        REQUIRE(result.Succeeded());
        REQUIRE(result.luaRuntimeStatus.executed);
        return result;
    };
    const auto first = use();
    REQUIRE(player->truthGatheringNodes.Reveal());
    CHECK(player->truthGatheringNodes.Reveal()->pointId == 1);
    CHECK(player->truthGatheringNodes.Reveal()->expiresAt == 1800);
    CHECK(player->streamedTruthGatheringActorIds == std::vector<std::uint32_t>{ bindings[0].actorId });
    const auto hint = [](const auto& packet)
    {
        const std::string bytes(packet.payload.begin(), packet.payload.end());
        return bytes.find("Survey: grade 1 mining node") != std::string::npos;
    };
    const auto hintPosition = std::find_if(first.clientSends.begin(), first.clientSends.end(), hint);
    REQUIRE(hintPosition != first.clientSends.end());
    const auto plan = BuildScriptActorSpawnAndInitPlan(actors[0]);
    REQUIRE(plan.Succeeded());
    REQUIRE_FALSE(plan.entries.empty());
    for (const auto& entry : plan.entries)
    {
        REQUIRE(entry.packet);
        CHECK(std::any_of(first.clientSends.begin(), hintPosition, [&](const auto& packet)
                          {
                              return packet.header.sourceId == entry.packet->header.sourceId && packet.GameOpcode() == entry.packet->GameOpcode() && packet.payload == entry.packet->payload;
                          }));
    }
    const auto changeClass = [&](std::string_view name)
    {
        const std::string             text = "!setjob " + std::string(name);
        bahamut::protocol::ByteWriter payload(bahamut::protocol::map::kChatMessagePrefixSize + bahamut::protocol::map::kChatMessageTextSize);
        REQUIRE(payload.WriteUInt64(0));
        for (unsigned index = 0; index < 4; ++index)
        {
            REQUIRE(payload.WriteFloat32(0.0F));
        }
        REQUIRE(payload.WriteUInt32(bahamut::protocol::map::kMessageTypeGeneralInfo));
        for (const unsigned char value : text)
        {
            REQUIRE(payload.WriteUInt8(value));
        }
        REQUIRE(payload.WriteUInt8(0));
        const auto packet = bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::Chat), seed.sessionId, payload.Bytes());
        REQUIRE(packet);
        return luaFixtures::ProcessClientSubPacket(runtime, *packet);
    };
    const auto nodeStatus = [&](const auto& packet)
    {
        return packet.GameOpcode() == static_cast<std::uint16_t>(bahamut::protocol::MapServerOpcode::SetEventStatus) &&
               std::any_of(bindings.begin(), bindings.end(), [&](const auto& row)
                           {
                               return row.actorId == packet.header.sourceId;
                           });
    };
    dbInterface.db.onFailureOnce(std::string(kSavePlayerClassJobSql), 1);
    const auto failedClass = changeClass("BTN");
    CHECK_FALSE(failedClass.Succeeded());
    CHECK(player->character->parameters.mainSkill == bahamut::ClassId::Min);
    CHECK(std::none_of(failedClass.clientSends.begin(), failedClass.clientSends.end(), nodeStatus));
    const auto changedClass = changeClass("BTN");
    REQUIRE(changedClass.Succeeded());
    CHECK(player->character->parameters.mainSkill == bahamut::ClassId::Btn);
    checkStatuses(changedClass.clientSends, 0, false);
    checkStatuses(changedClass.clientSends, 2, false);
    checkStatuses(changedClass.clientSends, 3, true);
    CHECK_FALSE(ContainsAddActorFromSource(changedClass.clientSends, bindings[3].actorId));
    CHECK(player->normalGatheringNodes.Cached(player->ActorId(), seed.zoneId) == normal);
    CHECK(*normal == normalBefore);
    CHECK(player->truthGatheringNodes.Reveal()->expiresAt == 1800);
    CHECK(peer->character->parameters.mainSkill == bahamut::ClassId::Min);
    CHECK(*peerNormal == peerBefore);
    CHECK_FALSE(peer->truthGatheringNodes.Reveal());
    const auto peerPending = runtime.ProcessDrainPendingSends(peerCharacter.id);
    CHECK(std::none_of(peerPending.clientSends.begin(), peerPending.clientSends.end(), nodeStatus));
    const auto restoredClass = changeClass("MIN");
    REQUIRE(restoredClass.Succeeded());
    checkStatuses(restoredClass.clientSends, 0, true);
    checkStatuses(restoredClass.clientSends, 2, true);
    checkStatuses(restoredClass.clientSends, 3, false);
    CHECK(*normal == normalBefore);
    CHECK(player->truthGatheringNodes.Reveal()->expiresAt == 1800);
    now             = 1500;
    const auto same = use();
    CHECK(player->truthGatheringNodes.Reveal()->expiresAt == 1800);
    CHECK(std::any_of(same.clientSends.begin(), same.clientSends.end(), hint));
    std::erase(player->streamedActorIds, bindings[0].actorId);
    std::erase(player->streamedTruthGatheringActorIds, bindings[0].actorId);
    const auto repaired = use();
    CHECK(player->truthGatheringNodes.Reveal()->expiresAt == 1800);
    const auto repairedHint = std::find_if(repaired.clientSends.begin(), repaired.clientSends.end(), hint);
    REQUIRE(repairedHint != repaired.clientSends.end());
    for (const auto& entry : plan.entries)
    {
        CHECK(std::any_of(repaired.clientSends.begin(), repairedHint, [&](const auto& packet)
                          {
                              return packet.header.sourceId == entry.packet->header.sourceId && packet.GameOpcode() == entry.packet->GameOpcode() && packet.payload == entry.packet->payload;
                          }));
    }
    // Status removal and normal distance culling do not revoke the individual lease.
    while (!player->character->statusEffects.empty())
    {
        REQUIRE(runtime.RemoveActorStatusEffect(seed.sessionId, player->ActorId(), player->character->statusEffects.front().statusId).Succeeded());
    }
    CHECK(player->character->statusEffects.empty());
    player->zoneInComplete = true;
    player->updatesLocked  = false;
    const auto move        = BuildPositionUpdatePacket(seed.sessionId, 1000.0F, 0.0F, 0.0F, 0.0F, 2);
    REQUIRE(move);
    REQUIRE(luaFixtures::ProcessClientSubPacket(runtime, *move).Succeeded());
    CHECK(player->character->position.x == 1000.0);
    CHECK(player->truthGatheringNodes.IsRevealed(player->ActorId(), player->zoneId, 1));
    CHECK(player->streamedTruthGatheringActorIds == std::vector<std::uint32_t>{ bindings[0].actorId });
    player->character->position.x = 200;
    const auto replacement        = use();
    REQUIRE(player->truthGatheringNodes.Reveal());
    CHECK(player->truthGatheringNodes.Reveal()->pointId == 2);
    CHECK(player->truthGatheringNodes.Reveal()->expiresAt == 2100);
    CHECK(player->streamedTruthGatheringActorIds == std::vector<std::uint32_t>{ bindings[1].actorId });
    const auto removal = bahamut::protocol::map::BuildRemoveActorPacket(bindings[0].actorId);
    REQUIRE(removal);
    CHECK(std::any_of(replacement.clientSends.begin(), replacement.clientSends.end(), [&](const auto& packet)
                      {
                          return packet.header.sourceId == removal->header.sourceId && packet.GameOpcode() == removal->GameOpcode() && packet.payload == removal->payload;
                      }));
    now                = 2100;
    const auto expired = runtime.TickStatusEffectsAt(seed.sessionId, 2000);
    CHECK_FALSE(player->truthGatheringNodes.Reveal());
    CHECK(player->streamedTruthGatheringActorIds.empty());
    const auto expiredRemoval = bahamut::protocol::map::BuildRemoveActorPacket(bindings[1].actorId);
    REQUIRE(expiredRemoval);
    CHECK(std::any_of(expired.clientSends.begin(), expired.clientSends.end(), [&](const auto& packet)
                      {
                          return packet.header.sourceId == expiredRemoval->header.sourceId && packet.GameOpcode() == expiredRemoval->GameOpcode() && packet.payload == expiredRemoval->payload;
                      }));
    const auto normalAfter = player->normalGatheringNodes.Cached(player->ActorId(), player->zoneId);
    CHECK((normalAfter ? *normalAfter : std::vector<std::uint32_t>{}) == normalBefore);
    now = 2101;
    REQUIRE(use().Succeeded());
    REQUIRE(player->truthGatheringNodes.Reveal());
    const auto changeZone = [&](std::uint32_t zone, const std::optional<std::string>& area)
    {
        MapRuntimeResult result;
        REQUIRE(runtime.Movement().ChangePlayerZone(result, seed.sessionId, zone, {}, 3, area, area ? 1U : 0U));
        REQUIRE(result.error == MapRuntimeError::None);
        CHECK_FALSE(player->truthGatheringNodes.Reveal());
        CHECK(player->streamedTruthGatheringActorIds.empty());
        CHECK(player->normalGatheringNodes.Cached(player->ActorId(), seed.zoneId) == normal);
        CHECK(*normal == normalBefore);
        const auto ack = BuildZoneInCompletePacket(seed.sessionId, 1, 0);
        REQUIRE(ack);
        auto arrived = luaFixtures::ProcessClientSubPacket(runtime, *ack);
        REQUIRE(arrived.Succeeded());
        std::vector<bahamut::protocol::SubPacket> sends = std::move(result.clientSends);
        for (auto* output : { &result.zoneInClientSends, &arrived.clientSends, &arrived.zoneInClientSends })
        {
            for (auto& packet : *output)
            {
                sends.push_back(std::move(packet));
            }
        }
        return sends;
    };
    const auto awayResult = changeZone(seed.zoneId + 1, std::nullopt);
    CHECK_FALSE(ContainsAddActorFromSource(awayResult, bindings[2].actorId));
    const auto privateResult = changeZone(seed.zoneId, std::string("PrivateAreaMasterPast"));
    CHECK_FALSE(ContainsAddActorFromSource(privateResult, bindings[2].actorId));
    CHECK_FALSE(ContainsAddActorFromSource(privateResult, bindings[3].actorId));
    const auto returned = changeZone(seed.zoneId, std::nullopt);
    CHECK(ContainsAddActorFromSource(returned, bindings[2].actorId));
    CHECK(ContainsAddActorFromSource(returned, bindings[3].actorId));
    checkStatuses(returned, 2, true);
    checkStatuses(returned, 3, false);
    CHECK_FALSE(player->truthGatheringNodes.Reveal());
    CHECK(*peerNormal == peerBefore);
    REQUIRE(runtime.ProcessSessionEnd({ seed.sessionId }).Succeeded());
    CHECK_FALSE(runtime.Sessions().Contains(seed.sessionId));
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, false }).Succeeded());
    player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player);
    const auto reopenedNormal = player->normalGatheringNodes.Cached(player->ActorId(), seed.zoneId);
    REQUIRE(reopenedNormal);
    CHECK(*reopenedNormal == normalBefore);
    CHECK_FALSE(player->truthGatheringNodes.Reveal());
    CHECK(player->depletedGatheringPoints.empty());
    CHECK(player->pendingGatheringNodeCompletions.empty());
    CHECK(*peerNormal == peerBefore);
    REQUIRE(runtime.ProcessSessionEnd({ seed.sessionId }).Succeeded());
    REQUIRE(runtime.ProcessSessionEnd({ peerCharacter.id }).Succeeded());
}

TEST_CASE("loaded normal PGL86 completes all four authored skills", "[map][lua][PGL86][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::array<std::uint32_t, 4> ids{ 27110U, 27111U, 27114U, 27119U };
    for (const auto id : ids)
    {
        DYNAMIC_SECTION("command " << id)
        {
            auto seed                     = luaFixtures::MakeSession();
            seed.character->currentZoneId = 172U;
            seed.character->statusEffects.clear();
            bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
            ZoneRegistry                                              zones;
            ZoneDefinition                                            zone;
            zone.id        = 172U;
            zone.zoneName  = "wil0Field03";
            zone.classPath = "/Area/Zone/ZoneMasterWilW0";
            REQUIRE(zones.AddZone(std::move(zone)) == ZoneRegistryError::None);
            bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
            LuaHostMapRuntime     lua(host);
            SeededMapRuntime      runtime(zones, lua);
            REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
            auto* player = runtime.Sessions().GetSession(seed.sessionId);
            REQUIRE(player != nullptr);
            REQUIRE(player->character);
            player->character->parameters.hp = player->character->parameters.hpMax = 10000U;
            player->character->position                                            = { 0.0, 0.0, 0.0, 0.0 };
            data::Population population;
            population.pools = data::pools::Dataset::Decode(data::ReadFile("data/mob_pools.yaml"));
            auto placements  = ProductionMobPlacements(172U);
            std::erase_if(placements.spawns, [](const auto& spawn)
                          {
                              return spawn.id != 172130U;
                          });
            population.zones.push_back(std::move(placements));
            population.actorClasses.emplace(2162022U, data::ActorClass{});
            const auto loaded = QueryAmbientMobs{ population }.GetAmbientMobRows();
            REQUIRE(loaded.Succeeded());
            REQUIRE(loaded.rows.size() == 1U);
            CHECK(loaded.rows.front().skillListId == 86U);
            auto spawns = BuildAmbientMobSpawns(loaded.rows, {}, zones);
            REQUIRE(spawns.size() == 1U);
            const auto actor              = spawns.front().spawn.actorId;
            spawns.front().roams          = false;
            spawns.front().spawn.position = id == 27111U   ? CharacterPosition{ 2.0, 0.0, 0.0, 0.0 }
                                            : id == 27114U ? CharacterPosition{ 0.0, 0.0, -2.0, 0.0 }
                                                           : CharacterPosition{ 0.0, 0.0, 2.0, 0.0 };
            runtime.SetAmbientMobSpawns(std::move(spawns));
            RegisterFixtureMobSkillList(dbInterface.db, 86U, ids);
            auto lists = QueryMobSkillLists{}.GetMobSkillLists();
            REQUIRE(lists.Succeeded());
            const auto* list = lists.catalog.Find(86U);
            REQUIRE(list != nullptr);
            REQUIRE(*list == std::vector<std::uint32_t>(ids.begin(), ids.end()));
            runtime.SetMobSkillLists(std::move(lists.catalog));
            runtime.Commands() = LoadCommandAcquisition();
            for (const auto& row : LoadWeaponSkillsList())
            {
                REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
            }
            const auto spec = runtime.BattleCommands().Lookup(id);
            REQUIRE(spec);
            auto& caster = runtime.Mobs().GetOrCreate(actor);
            REQUIRE(InProductionMobBehavior(caster, "pugilist"));
            CHECK(caster.battleNpcId == 172130U);
            CHECK(caster.level >= 27U);
            CHECK(caster.level <= 29U);
            caster.accuracy           = 1000U;
            caster.combatDecisionDraw = []
            {
                return 0.0;
            };
            caster.tp             = 3000U;
            caster.combatDelayMs  = 100000U;
            caster.currentAIState = MobAIState::Engaged;
            caster.enmity.AddEnmity(player->ActorId(), 100.0);
            caster.activeBattleCommand.MarkAttacked(1000U);
            for (const auto other : ids)
            {
                if (other != id)
                {
                    caster.skillReadyAt[other] = 61000U;
                }
            }
            sol::state_view state(host.RawState());
            state.script("math.random = function() return 0.4 end");
            SECTION("one ready entry resolves its catalog debit, position and effect")
            {
                const auto hp = player->Hp();
                REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                REQUIRE(caster.activeSkillRequest);
                CHECK(caster.activeSkillRequest->commandId == id);
                REQUIRE(runtime.TickMobAt(actor, 1000U + spec->castTimeMs).Succeeded());
                CHECK_FALSE(caster.activeSkillRequest);
                CHECK(caster.tp == 3000U - spec->tpCost);
                CHECK(caster.nextSkillMillis == 2000U);
                CHECK(caster.skillReadyAt.at(id) == 1000U + spec->castTimeMs + spec->recastSeconds * 1000U);
                CHECK(player->Hp() < hp);
                if (id == 27111U || id == 27114U || id == 27119U)
                {
                    const auto* status = player->statusEffects.Get(ToEffectId(spec->statusId - kCharacterStatusEffectIdBase));
                    REQUIRE(status != nullptr);
                    CHECK(status->durationMs == spec->statusDuration * 1000U);
                    CHECK(status->magnitude == 0U);
                    CHECK(status->sourceActorId == actor);
                }
                else
                {
                    CHECK(player->statusEffects.Empty());
                }
                REQUIRE(runtime.TickMobAt(actor, 1001U).Succeeded());
                CHECK_FALSE(caster.activeSkillRequest);
            }
            if (id == 27111U)
            {
                SECTION("another ready command follows the shared delay before Concussive recast")
                {
                    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                    REQUIRE(runtime.TickMobAt(actor, 1000U + spec->castTimeMs).Succeeded());
                    const auto firstReady = caster.skillReadyAt.at(id);
                    REQUIRE(firstReady > 16000U);
                    caster.skillReadyAt[27110U] = 0U;
                    REQUIRE(runtime.TickMobAt(actor, 1999U).Succeeded());
                    CHECK_FALSE(caster.activeSkillRequest);
                    REQUIRE(runtime.TickMobAt(actor, 2000U).Succeeded());
                    REQUIRE(caster.activeSkillRequest);
                    CHECK(caster.activeSkillRequest->commandId == 27110U);
                    CHECK(caster.skillReadyAt.at(id) == firstReady);
                    CHECK(caster.nextSkillMillis == 3000U);
                    const auto follow = runtime.BattleCommands().Lookup(27110U);
                    REQUIRE(follow);
                    REQUIRE(runtime.TickMobAt(actor, 2000U + follow->castTimeMs).Succeeded());
                    CHECK(caster.tp == 3000U - spec->tpCost - follow->tpCost);
                    CHECK(caster.skillReadyAt.at(id) == firstReady);
                }
            }
            SECTION("the complete behavior refuses another pool without debit")
            {
                ++caster.poolId;
                REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                CHECK_FALSE(caster.activeSkillRequest);
                CHECK(caster.tp == 3000U);
            }
            SECTION("native complete immunity preserves damage and prevents status")
            {
                if (spec->statusId != 0U)
                {
                    player->actorModifiers.push_back({ player->ActorId(), id == 27111U ? 77U : 79U, 100 });
                    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                    REQUIRE(runtime.TickMobAt(actor, 1000U + spec->castTimeMs).Succeeded());
                    CHECK(player->Hp() < 10000U);
                    CHECK(player->statusEffects.Empty());
                }
            }
        }
    }
}

TEST_CASE("loaded normal LNC88 completes all four authored skills", "[map][lua][LNC88][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::array<std::uint32_t, 4> ids{ 27269U, 27273U, 27275U, 27278U };
    for (const auto id : ids)
    {
        DYNAMIC_SECTION("command " << id)
        {
            auto seed                     = luaFixtures::MakeSession();
            seed.character->currentZoneId = 173U;
            seed.character->statusEffects.clear();
            bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
            ZoneRegistry                                              zones;
            ZoneDefinition                                            zone;
            zone.id        = 173U;
            zone.zoneName  = "wil0Field04";
            zone.classPath = "/Area/Zone/ZoneMasterWilW0";
            REQUIRE(zones.AddZone(std::move(zone)) == ZoneRegistryError::None);
            bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
            LuaHostMapRuntime     lua(host);
            SeededMapRuntime      runtime(zones, lua);
            REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
            auto* player = runtime.Sessions().GetSession(seed.sessionId);
            REQUIRE(player != nullptr);
            REQUIRE(player->character);
            player->character->parameters.hp = player->character->parameters.hpMax = 10000U;
            player->character->position                                            = { 0.0, 0.0, 0.0, 0.0 };
            data::Population population;
            population.pools = data::pools::Dataset::Decode(data::ReadFile("data/mob_pools.yaml"));
            auto placements  = ProductionMobPlacements(173U);
            std::erase_if(placements.spawns, [](const auto& spawn)
                          {
                              return spawn.id != 173157U;
                          });
            population.zones.push_back(std::move(placements));
            population.actorClasses.emplace(2101805U, data::ActorClass{});
            const auto loaded = QueryAmbientMobs{ population }.GetAmbientMobRows();
            REQUIRE(loaded.Succeeded());
            REQUIRE(loaded.rows.size() == 1U);
            CHECK(loaded.rows.front().skillListId == 88U);
            auto spawns = BuildAmbientMobSpawns(loaded.rows, {}, zones);
            REQUIRE(spawns.size() == 1U);
            const auto actor              = spawns.front().spawn.actorId;
            spawns.front().roams          = false;
            spawns.front().spawn.position = id == 27275U ? CharacterPosition{ 2.0, 0.0, 0.0, 0.0 }
                                                         : CharacterPosition{ 0.0, 0.0, 2.0, 0.0 };
            runtime.SetAmbientMobSpawns(std::move(spawns));
            RegisterFixtureMobSkillList(dbInterface.db, 88U, ids);
            auto lists = QueryMobSkillLists{}.GetMobSkillLists();
            REQUIRE(lists.Succeeded());
            const auto* list = lists.catalog.Find(88U);
            REQUIRE(list != nullptr);
            REQUIRE(*list == std::vector<std::uint32_t>(ids.begin(), ids.end()));
            runtime.SetMobSkillLists(std::move(lists.catalog));
            runtime.Commands() = LoadCommandAcquisition();
            for (const auto& row : LoadWeaponSkillsList())
            {
                REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
            }
            const auto spec = runtime.BattleCommands().Lookup(id);
            REQUIRE(spec);
            auto& caster = runtime.Mobs().GetOrCreate(actor);
            REQUIRE(InProductionMobBehavior(caster, "lancer"));
            CHECK(caster.battleNpcId == 173157U);
            CHECK(caster.level >= 39U);
            CHECK(caster.level <= 41U);
            caster.accuracy           = 1000U;
            caster.combatDecisionDraw = []
            {
                return 0.0;
            };
            caster.tp             = 3000U;
            caster.combatDelayMs  = 100000U;
            caster.currentAIState = MobAIState::Engaged;
            caster.enmity.AddEnmity(player->ActorId(), 100.0);
            caster.activeBattleCommand.MarkAttacked(1000U);
            for (const auto other : ids)
            {
                if (other != id)
                {
                    caster.skillReadyAt[other] = 61000U;
                }
            }
            sol::state_view state(host.RawState());
            state.script("math.random = function() return 0.4 end");
            SECTION("one ready entry resolves its catalog debit, position and effect")
            {
                const auto hp = player->Hp();
                REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                REQUIRE(caster.activeSkillRequest);
                CHECK(caster.activeSkillRequest->commandId == id);
                REQUIRE(runtime.TickMobAt(actor, 1000U + spec->castTimeMs).Succeeded());
                CHECK_FALSE(caster.activeSkillRequest);
                CHECK(caster.tp == 3000U - spec->tpCost);
                CHECK(caster.nextSkillMillis == 2000U);
                CHECK(caster.skillReadyAt.at(id) == 1000U + spec->castTimeMs + spec->recastSeconds * 1000U);
                CHECK(player->Hp() < hp);
                if (id == 27273U)
                {
                    const auto* status = player->statusEffects.Get(ToEffectId(spec->statusId - kCharacterStatusEffectIdBase));
                    REQUIRE(status != nullptr);
                    CHECK(status->durationMs == spec->statusDuration * 1000U);
                    CHECK(status->magnitude == 0U);
                    CHECK(status->sourceActorId == actor);
                }
                else
                {
                    CHECK(player->statusEffects.Empty());
                }
                REQUIRE(runtime.TickMobAt(actor, 1001U).Succeeded());
                CHECK_FALSE(caster.activeSkillRequest);
            }
            if (id == 27273U)
            {
                SECTION("another ready command follows the shared delay before Heavy Thrust recast")
                {
                    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                    REQUIRE(runtime.TickMobAt(actor, 1000U + spec->castTimeMs).Succeeded());
                    const auto firstReady = caster.skillReadyAt.at(id);
                    REQUIRE(firstReady > 16000U);
                    caster.skillReadyAt[27269U] = 0U;
                    REQUIRE(runtime.TickMobAt(actor, 1999U).Succeeded());
                    CHECK_FALSE(caster.activeSkillRequest);
                    REQUIRE(runtime.TickMobAt(actor, 2000U).Succeeded());
                    REQUIRE(caster.activeSkillRequest);
                    CHECK(caster.activeSkillRequest->commandId == 27269U);
                    CHECK(caster.skillReadyAt.at(id) == firstReady);
                    CHECK(caster.nextSkillMillis == 3000U);
                    const auto follow = runtime.BattleCommands().Lookup(27269U);
                    REQUIRE(follow);
                    REQUIRE(runtime.TickMobAt(actor, 2000U + follow->castTimeMs).Succeeded());
                    CHECK(caster.tp == 3000U - spec->tpCost - follow->tpCost);
                    CHECK(caster.skillReadyAt.at(id) == firstReady);
                }
            }
            SECTION("the complete LNC behavior refuses another pool without debit")
            {
                ++caster.poolId;
                REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                CHECK_FALSE(caster.activeSkillRequest);
                CHECK(caster.tp == 3000U);
            }
            SECTION("the complete LNC behavior refuses another job without debit")
            {
                caster.currentJob = 2U;
                REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                CHECK_FALSE(caster.activeSkillRequest);
                CHECK(caster.tp == 3000U);
            }
            SECTION("native complete immunity preserves damage and prevents status")
            {
                if (spec->statusId != 0U)
                {
                    player->actorModifiers.push_back({ player->ActorId(), 79U, 100 });
                    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                    REQUIRE(runtime.TickMobAt(actor, 1000U + spec->castTimeMs).Succeeded());
                    CHECK(player->Hp() < 10000U);
                    CHECK(player->statusEffects.Empty());
                }
            }
        }
    }
}

TEST_CASE("PGL Blind and Stun retain holder resistance and cleanup", "[map][lua][PGL86][effects][action-runtime]")
{
    using namespace bahamut::map;
    StatusEffectContainer holder;
    CHECK(holder.AdjustControlDuration(223007U, 30U, 1000U) == 30U);
    CHECK(holder.AdjustControlDuration(223007U, 30U, 2000U) == 15U);
    holder.RemoveAll();
    CHECK(holder.AdjustControlDuration(223007U, 30U, 3000U) == 7U);
    CHECK(holder.AdjustControlDuration(223007U, 30U, 4000U) == 0U);
    CHECK(holder.AdjustControlDuration(223007U, 30U, 181000U) == 30U);
    CHECK(holder.AdjustControlDuration(223015U, 10U, 1000U) == 10U);
    CHECK(holder.AdjustControlDuration(223015U, 10U, 2000U) == 5U);
    CHECK(holder.AdjustControlDuration(223015U, 10U, 3000U) == 2U);
    CHECK(holder.AdjustControlDuration(223015U, 10U, 4000U) == 0U);
    CHECK(holder.AdjustControlDuration(223015U, 10U, 31000U) == 10U);
    StatusEffectContainer replacement;
    CHECK(replacement.AdjustControlDuration(223015U, 10U, 4000U) == 10U);

    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player);
    const auto modifier = [&]
    {
        std::int32_t value = 0;
        for (const auto& row : player->actorModifiers)
        {
            if (row.actorId == player->ActorId() && row.modifierId == 15U)
            {
                value += row.value;
            }
        }
        return value;
    };
    const auto initial = modifier();
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223007U, 0U, 17U, 30U, 0U).Succeeded());
    CHECK(modifier() == initial - 17);
    CHECK(RecordedStatusModifierTotal(*player, 23007U) == -17);
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223007U, 0U, 5U, 30U, 0U).Succeeded());
    CHECK(modifier() == initial - 5);
    CHECK(RecordedStatusModifierTotal(*player, 23007U) == -5);
    REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, player->ActorId(), 223007U).Succeeded());
    CHECK(modifier() == initial);
    CHECK(RecordedStatusModifierTotal(*player, 23007U) == 0);
    // The accuracy penalty ends with the status removal, which the tick performs.
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223007U, 0U, 17U, 30U, 0U).Succeeded());
    const auto* expiring = player->statusEffects.Get(ToEffectId(23007U));
    REQUIRE(expiring);
    const auto expiresAt = expiring->ExpiresAt();
    static_cast<void>(runtime.TickStatusEffectsAt(player->sessionId, expiresAt - 1U));
    CHECK(player->statusEffects.Has(ToEffectId(23007U)));
    CHECK(modifier() == initial - 17);
    static_cast<void>(runtime.TickStatusEffectsAt(player->sessionId, expiresAt));
    CHECK_FALSE(player->statusEffects.Has(ToEffectId(23007U)));
    CHECK(modifier() == initial);
    CHECK(RecordedStatusModifierTotal(*player, 23007U) == 0);
    BattleCommandRequest cast;
    cast.sourceActorId = player->ActorId();
    cast.commandType   = BattleCommandType::Magic;
    cast.commandId     = 27324U;
    REQUIRE(player->activeBattleCommand.QueuePlayerCommandWithTimings(cast, 1000U, 5000U, 1000U, 1000U) == BattleCommandQueueResult::Accepted);
    PendingPlayerBattleCommand pending;
    pending.commandType = BattleCommandType::Ability;
    pending.commandId   = 27070U;
    REQUIRE(player->activeBattleCommand.ReplacePendingPlayerCommand(pending));
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223015U, 0U, 0U, 10U, 0U).Succeeded());
    CHECK_FALSE(player->activeBattleCommand.IsExecuting());
    CHECK_FALSE(player->activeBattleCommand.HasPendingPlayerCommand());
    const auto* stun = player->statusEffects.Get(ToEffectId(23015U));
    REQUIRE(stun);
    CHECK(player->statusEffects.HasActiveStatus(223015U, stun->appliedAt + 9999U));
    CHECK_FALSE(player->statusEffects.HasActiveStatus(223015U, stun->appliedAt + 10000U));
}

TEST_CASE("persisted Blind applies its accuracy after relog and ends with the status", "[map][lua][PGL86][effects][action-runtime]")
{
    using namespace bahamut::map;
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    seed.character->statusEffects.push_back({ 223007U, 30U, 17U, 0U, 0U, 0U });
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime                                         lua(host);
    SeededMapRuntime                                          runtime(zones, lua);
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player);
    REQUIRE(player->character.has_value());
    const auto rawAccuracy = [&]
    {
        std::int32_t value = 0;
        for (const auto& row : player->actorModifiers)
        {
            if (row.actorId == player->ActorId() && row.modifierId == 15U)
            {
                value += row.value;
            }
        }
        return value;
    };
    const auto  loadedAccuracy = rawAccuracy();
    const auto* loadedBlind    = player->statusEffects.Get(ToEffectId(23007U));
    REQUIRE(loadedBlind);
    CHECK(RecordedStatusModifierTotal(*player, 23007U) == -17);

    REQUIRE(runtime.ProcessSessionEnd({ seed.sessionId }).Succeeded());
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, false }).Succeeded());
    player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player);
    REQUIRE(player->character.has_value());
    const auto* reloggedBlind = player->statusEffects.Get(ToEffectId(23007U));
    REQUIRE(reloggedBlind);
    CHECK(RecordedStatusModifierTotal(*player, 23007U) == -17);
    CHECK(rawAccuracy() == loadedAccuracy);
    REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, player->ActorId(), 223007U).Succeeded());
    // The removal measures the accuracy without Blind.
    const auto initial = rawAccuracy();
    CHECK(initial == loadedAccuracy + 17);
    CHECK(RecordedStatusModifierTotal(*player, 23007U) == 0);
    REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, player->ActorId(), 223007U).Succeeded());
    CHECK(rawAccuracy() == initial);

    REQUIRE(runtime.ProcessSessionEnd({ seed.sessionId }).Succeeded());
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, false }).Succeeded());
    player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player);
    REQUIRE(player->character.has_value());
    CHECK_FALSE(player->statusEffects.Has(ToEffectId(23007U)));
    CHECK(std::none_of(player->character->statusEffects.begin(), player->character->statusEffects.end(), [](const auto& row)
                       {
                           return row.statusId == 223007U;
                       }));
    CHECK(RecordedStatusModifierTotal(*player, 23007U) == 0);
    CHECK(rawAccuracy() == initial);

    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223007U, 0U, 17U, 30U, 0U).Succeeded());
    CHECK(rawAccuracy() == initial - 17);
    REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, player->ActorId(), 223007U).Succeeded());
    CHECK(rawAccuracy() == initial);
    CHECK(RecordedStatusModifierTotal(*player, 23007U) == 0);
}

TEST_CASE("loaded normal MRD90 completes all seven authored skills", "[map][lua][MRD90][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::array<std::uint32_t, 7> ids{ 27190U, 27191U, 27193U, 27194U, 27196U, 27198U, 27199U };
    for (const auto id : ids)
    {
        DYNAMIC_SECTION("command " << id)
        {
            auto seed                     = luaFixtures::MakeSession();
            seed.character->currentZoneId = 129U;
            seed.character->statusEffects.clear();
            bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
            ZoneRegistry                                              zones;
            ZoneDefinition                                            zone;
            zone.id        = 129U;
            zone.zoneName  = "sea0Field02";
            zone.classPath = "/Area/Zone/ZoneMasterSeaS0";
            REQUIRE(zones.AddZone(std::move(zone)) == ZoneRegistryError::None);
            bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
            LuaHostMapRuntime     lua(host);
            SeededMapRuntime      runtime(zones, lua);
            REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
            auto* player = runtime.Sessions().GetSession(seed.sessionId);
            REQUIRE(player != nullptr);
            REQUIRE(player->character);
            player->character->parameters.hp = player->character->parameters.hpMax = 10000U;
            player->character->position                                            = { 0.0, 0.0, 0.0, 0.0 };
            data::Population population;
            population.pools = data::pools::Dataset::Decode(data::ReadFile("data/mob_pools.yaml"));
            auto placements  = ProductionMobPlacements(129U);
            std::erase_if(placements.spawns, [](const auto& spawn)
                          {
                              return spawn.id != 129241U;
                          });
            population.zones.push_back(std::move(placements));
            population.actorClasses.emplace(2180217U, data::ActorClass{});
            const auto loaded = QueryAmbientMobs{ population }.GetAmbientMobRows();
            REQUIRE(loaded.Succeeded());
            REQUIRE(loaded.rows.size() == 1U);
            CHECK(loaded.rows.front().skillListId == 90U);
            auto spawns = BuildAmbientMobSpawns(loaded.rows, {}, zones);
            REQUIRE(spawns.size() == 1U);
            const auto actor              = spawns.front().spawn.actorId;
            spawns.front().roams          = false;
            spawns.front().spawn.position = id == 27193U   ? CharacterPosition{ 2.0, 0.0, 0.0, 0.0 }
                                            : id == 27196U ? CharacterPosition{ 0.0, 0.0, -2.0, 0.0 }
                                                           : CharacterPosition{ 0.0, 0.0, 2.0, 0.0 };
            runtime.SetAmbientMobSpawns(std::move(spawns));
            RegisterFixtureMobSkillList(dbInterface.db, 90U, ids);
            auto lists = QueryMobSkillLists{}.GetMobSkillLists();
            REQUIRE(lists.Succeeded());
            const auto* list = lists.catalog.Find(90U);
            REQUIRE(list != nullptr);
            REQUIRE(*list == std::vector<std::uint32_t>(ids.begin(), ids.end()));
            runtime.SetMobSkillLists(std::move(lists.catalog));
            runtime.Commands() = LoadCommandAcquisition();
            for (const auto& row : LoadWeaponSkillsList())
            {
                REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
            }
            const auto spec = runtime.BattleCommands().Lookup(id);
            REQUIRE(spec);
            auto& caster = runtime.Mobs().GetOrCreate(actor);
            REQUIRE(InProductionMobBehavior(caster, "marauder"));
            CHECK(caster.battleNpcId == 129241U);
            CHECK(caster.currentJob == 4U);
            CHECK(caster.level >= 43U);
            CHECK(caster.level <= 46U);
            caster.accuracy           = 1000U;
            caster.combatDecisionDraw = []
            {
                return 0.0;
            };
            caster.tp             = 3000U;
            caster.combatDelayMs  = 100000U;
            caster.currentAIState = MobAIState::Engaged;
            caster.enmity.AddEnmity(player->ActorId(), 100.0);
            caster.activeBattleCommand.MarkAttacked(1000U);
            for (const auto other : ids)
            {
                if (other != id)
                {
                    caster.skillReadyAt[other] = 61000U;
                }
            }
            sol::state_view state(host.RawState());
            state.script("math.random = function() return 0.4 end");
            SECTION("catalog debit and full effects are consumed through normal onBattleCommand")
            {
                const auto hp = player->Hp();
                REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                REQUIRE(caster.activeSkillRequest);
                CHECK(caster.activeSkillRequest->commandId == id);
                REQUIRE(runtime.TickMobAt(actor, 1000U + spec->castTimeMs).Succeeded());
                CHECK_FALSE(caster.activeSkillRequest);
                CHECK(caster.tp == 3000U - spec->tpCost);
                CHECK(caster.nextSkillMillis == 2000U);
                CHECK(caster.skillReadyAt.at(id) == 1000U + spec->castTimeMs + spec->recastSeconds * 1000U);
                CHECK(player->Hp() < hp);
                if (id == 27196U || id == 27198U)
                {
                    const auto* effect = player->statusEffects.Get(ToEffectId(spec->statusId - kCharacterStatusEffectIdBase));
                    REQUIRE(effect != nullptr);
                    CHECK(effect->durationMs == spec->statusDuration * 1000U);
                    CHECK(effect->sourceActorId == actor);
                    if (id == 27198U)
                    {
                        CHECK(spec->statusId == 223013U);
                    }
                    else
                    {
                        CHECK(spec->statusId == 228021U);
                    }
                }
                else
                {
                    CHECK(player->statusEffects.Empty());
                }
            }
            if (id == 27196U)
            {
                SECTION("Heavy full resistance preserves damage and prevents the effect")
                {
                    player->actorModifiers.push_back({ player->ActorId(), 82U, 100 });
                    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                    REQUIRE(runtime.TickMobAt(actor, 1000U + spec->castTimeMs).Succeeded());
                    CHECK(player->Hp() < 10000U);
                    CHECK(player->statusEffects.Empty());
                }
            }
            SECTION("Pacification prevents admission without catalog debit")
            {
                REQUIRE(caster.statusEffects.Add(StatusEffect::FromCharacterRow({ 223013U, 8U, 0U, 0U, 0U, 0U }, 1000U)) == AddResult::Applied);
                REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                CHECK_FALSE(caster.activeSkillRequest);
                CHECK(caster.tp == 3000U);
                CHECK(player->Hp() == 10000U);
            }
            SECTION("Pacification arriving after admission cancels before effects")
            {
                REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                REQUIRE(caster.activeSkillRequest);
                REQUIRE(caster.statusEffects.Add(StatusEffect::FromCharacterRow({ 223013U, 8U, 0U, 0U, 0U, 0U }, 1000U)) == AddResult::Applied);
                REQUIRE(runtime.TickMobAt(actor, 1000U + spec->castTimeMs).Succeeded());
                CHECK_FALSE(caster.activeSkillRequest);
                CHECK(caster.tp == 3000U);
                CHECK(player->Hp() == 10000U);
            }
            SECTION("wrong owning cohort never activates the borrowed player row")
            {
                ++caster.currentJob;
                REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                CHECK_FALSE(caster.activeSkillRequest);
                CHECK(caster.tp == 3000U);
            }
        }
    }
}

TEST_CASE("loaded normal ARC87 consumes its four commands and Raging hit tiers", "[map][lua][ARC87][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::array<std::uint32_t, 4> ids{ 27225U, 27228U, 27233U, 27259U };
    for (const auto id : ids)
    {
        DYNAMIC_SECTION("command " << id)
        {
            auto seed                     = luaFixtures::MakeSession();
            seed.character->currentZoneId = 172U;
            seed.character->statusEffects.clear();
            bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
            ZoneRegistry                                              zones;
            ZoneDefinition                                            zone;
            zone.id        = 172U;
            zone.zoneName  = "wil0Field03";
            zone.classPath = "/Area/Zone/ZoneMasterWilW0";
            REQUIRE(zones.AddZone(std::move(zone)) == ZoneRegistryError::None);
            bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
            LuaHostMapRuntime     lua(host);
            SeededMapRuntime      runtime(zones, lua);
            REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
            auto* player = runtime.Sessions().GetSession(seed.sessionId);
            REQUIRE(player != nullptr);
            REQUIRE(player->character);
            player->character->parameters.hp = player->character->parameters.hpMax = 10000U;
            player->character->position                                            = { 0.0, 0.0, 0.0, 0.0 };
            data::Population population;
            population.pools = data::pools::Dataset::Decode(data::ReadFile("data/mob_pools.yaml"));
            auto placements  = ProductionMobPlacements(172U);
            std::erase_if(placements.spawns, [](const auto& spawn)
                          {
                              return spawn.id != 172131U;
                          });
            population.zones.push_back(std::move(placements));
            population.actorClasses.emplace(2162004U, data::ActorClass{});
            const auto loaded = QueryAmbientMobs{ population }.GetAmbientMobRows();
            REQUIRE(loaded.Succeeded());
            REQUIRE(loaded.rows.size() == 1U);
            CHECK(loaded.rows.front().skillListId == 87U);
            auto spawns = BuildAmbientMobSpawns(loaded.rows, {}, zones);
            REQUIRE(spawns.size() == 1U);
            const auto actor              = spawns.front().spawn.actorId;
            spawns.front().roams          = false;
            spawns.front().spawn.position = { 0.0, 0.0, 2.0, 1.0 };
            runtime.SetAmbientMobSpawns(std::move(spawns));
            RegisterFixtureMobSkillList(dbInterface.db, 87U, ids);
            auto lists = QueryMobSkillLists{}.GetMobSkillLists();
            REQUIRE(lists.Succeeded());
            REQUIRE(lists.catalog.Find(87U) != nullptr);
            CHECK((*lists.catalog.Find(87U) == std::vector<std::uint32_t>(ids.begin(), ids.end())));
            runtime.SetMobSkillLists(std::move(lists.catalog));
            runtime.Commands() = LoadCommandAcquisition();
            for (const auto& row : LoadWeaponSkillsList())
            {
                REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
            }
            for (const auto& row : LoadAbilitiesList())
            {
                REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
            }
            const auto spec = runtime.BattleCommands().Lookup(id);
            REQUIRE(spec);
            auto& caster = runtime.Mobs().GetOrCreate(actor);
            REQUIRE(InProductionMobBehavior(caster, "archer"));
            CHECK(caster.battleNpcId == 172131U);
            CHECK(caster.currentJob == 7U);
            CHECK(caster.level >= 27U);
            CHECK(caster.level <= 29U);
            caster.accuracy           = 1000U;
            caster.combatDecisionDraw = []
            {
                return 0.0;
            };
            caster.tp             = 3000U;
            caster.combatDelayMs  = 100000U;
            caster.currentAIState = MobAIState::Engaged;
            caster.enmity.AddEnmity(player->ActorId(), 100.0);
            caster.activeBattleCommand.MarkAttacked(1000U);
            for (const auto other : ids)
            {
                if (other != id)
                {
                    caster.skillReadyAt[other] = 200000U;
                }
            }
            sol::state_view state(host.RawState());
            state.script("math.random = function() return 0.4 end");
            SECTION("one catalog debit and actual effect or damage")
            {
                const auto hp = player->Hp();
                REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                REQUIRE(caster.activeSkillRequest);
                CHECK(caster.activeSkillRequest->commandId == id);
                REQUIRE(runtime.TickMobAt(actor, 1000U + spec->castTimeMs).Succeeded());
                CHECK_FALSE(caster.activeSkillRequest);
                CHECK(caster.tp == 3000U - spec->tpCost);
                CHECK(caster.nextSkillMillis == 2000U);
                CHECK(caster.skillReadyAt.at(id) == 1000U + spec->castTimeMs + spec->recastSeconds * 1000U);
                if (id == 27225U)
                {
                    const auto* buff = caster.statusEffects.Get(ToEffectId(23221U));
                    REQUIRE(buff != nullptr);
                    const auto traits   = runtime.Commands().traitLevelIndex.CommandsUnlockedThrough(bahamut::ClassId::Arc, caster.level);
                    const bool enhanced = std::find(traits.begin(), traits.end(), 27243) != traits.end();
                    CHECK(buff->magnitude == (enhanced ? 150U : 100U));
                    CHECK(buff->tier == 0U);
                    CHECK(buff->IsPermanent());
                    CHECK(player->Hp() == hp);
                    const auto generation       = buff->instanceGeneration;
                    caster.skillReadyAt[27259U] = 0U;
                    caster.skillReadyAt[27225U] = 200000U;
                    for (std::uint64_t hit = 1U; hit <= 4U; ++hit)
                    {
                        const auto now = 1000U + 15000U * hit;
                        REQUIRE(runtime.TickMobAt(actor, now).Succeeded());
                        REQUIRE(caster.activeSkillRequest);
                        CHECK(caster.activeSkillRequest->commandId == 27259U);
                        REQUIRE(runtime.TickMobAt(actor, now).Succeeded());
                        buff = caster.statusEffects.Get(ToEffectId(23221U));
                        REQUIRE(buff != nullptr);
                        CHECK(buff->tier == std::min<std::uint64_t>(hit, 3U));
                        CHECK(buff->instanceGeneration == generation);
                    }
                    caster.skillReadyAt[27225U] = 0U;
                    caster.skillReadyAt[27259U] = 200000U;
                    REQUIRE(runtime.TickMobAt(actor, 76000U).Succeeded());
                    REQUIRE(caster.activeSkillRequest);
                    CHECK(caster.activeSkillRequest->commandId == 27225U);
                    REQUIRE(runtime.TickMobAt(actor, 76000U).Succeeded());
                    CHECK_FALSE(caster.activeSkillRequest);
                    CHECK_FALSE(caster.statusEffects.Has(ToEffectId(23221U)));
                }
                else
                {
                    CHECK(player->Hp() < hp);
                    CHECK(std::abs(caster.position.rotation - std::acos(-1.0)) < 0.000001);
                }
            }
            SECTION("wrong actual job cannot admit the normal behavior")
            {
                caster.currentJob = 2U;
                REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                CHECK_FALSE(caster.activeSkillRequest);
                CHECK(caster.tp == 3000U);
                CHECK(caster.statusEffects.Empty());
            }
            if (id != 27225U)
            {
                SECTION("a queued shot refuses a replaced target without debit")
                {
                    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                    REQUIRE(caster.activeSkillRequest);
                    REQUIRE(runtime.ProcessSessionEnd({ seed.sessionId }).Succeeded());
                    REQUIRE(runtime.TickMobAt(actor, 1000U + spec->castTimeMs).Succeeded());
                    CHECK(caster.tp == 3000U);
                    CHECK(caster.statusEffects.Empty());
                }
            }
        }
    }
}

TEST_CASE("Raging tier operation retains identity and refuses a replaced slot", "[map][status][ARC87][action-runtime]")
{
    using namespace bahamut::map;
    StatusEffectContainer holder;
    StatusEffect          effect;
    effect.id        = ToEffectId(23221U);
    effect.magnitude = 100U;
    REQUIRE(holder.Add(effect) == AddResult::Applied);
    const auto original = holder.Get(effect.id)->instanceGeneration;
    REQUIRE(holder.UpdateTier(effect.id, 1U, original));
    CHECK(holder.Get(effect.id)->tier == 1U);
    CHECK(holder.Get(effect.id)->instanceGeneration == original);
    CHECK(holder.SerializeForPersistence().front().tier == 1U);
    REQUIRE(holder.Remove(effect.id));
    REQUIRE(holder.Add(effect) == AddResult::Applied);
    CHECK_FALSE(holder.UpdateTier(effect.id, 2U, original));
    CHECK_FALSE(holder.UpdateTier(effect.id, 2U, 0U));
    CHECK(holder.Get(effect.id)->tier == 0U);
}

TEST_CASE("loaded normal THM89 executes abilities and spell2 with source hooks", "[map][lua][THM89][action-runtime]")
{
    using namespace bahamut::map;
    const std::string_view                 shellPhase   = GENERATE("none", "active", "removed");
    const bool                             shellProfile = shellPhase != "none";
    const bool                             shellActive  = shellPhase == "active";
    constexpr std::array<std::uint32_t, 4> ids{ 27300U, 27301U, 27310U, 27313U };
    for (const auto id : ids)
    {
        DYNAMIC_SECTION("command " << id)
        {
            auto seed                     = luaFixtures::MakeSession();
            seed.character->currentZoneId = 174U;
            seed.character->statusEffects.clear();
            bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
            ZoneRegistry                                              zones;
            ZoneDefinition                                            zone;
            zone.id        = 174U;
            zone.zoneName  = "wil0Field05";
            zone.classPath = "/Area/Zone/ZoneMasterWilW0";
            REQUIRE(zones.AddZone(std::move(zone)) == ZoneRegistryError::None);
            bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
            LuaHostMapRuntime     lua(host);
            SeededMapRuntime      runtime(zones, lua);
            REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
            auto* player = runtime.Sessions().GetSession(seed.sessionId);
            REQUIRE(player);
            REQUIRE(player->character);
            player->character->parameters.hp = player->character->parameters.hpMax = 10000U;
            player->character->position                                            = { 0.0, 0.0, 0.0, 0.0 };
            const auto plan                                                        = PlanLoginZoneIn(*player, zones);
            REQUIRE(plan.Succeeded());
            REQUIRE(runtime.Players().AddOrMovePlayer(*player, plan).Succeeded());
            if (shellProfile)
            {
                REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223130U, 1U, 45U, 300U, 0U).Succeeded());
                CHECK(RecordedStatusModifierTotal(*player, 23130U) == 45);
                if (!shellActive)
                {
                    REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, player->ActorId(), 223130U).Succeeded());
                    CHECK_FALSE(player->statusEffects.Has(ToEffectId(23130U)));
                    CHECK(RecordedStatusModifierTotal(*player, 23130U) == 0);
                }
            }
            data::Population population;
            population.pools = data::pools::Dataset::Decode(data::ReadFile("data/mob_pools.yaml"));
            auto placements  = ProductionMobPlacements(174U);
            std::erase_if(placements.spawns, [](const auto& spawn)
                          {
                              return spawn.id != 174398U;
                          });
            population.zones.push_back(std::move(placements));
            population.actorClasses.emplace(2162056U, data::ActorClass{});
            const auto loaded = QueryAmbientMobs{ population }.GetAmbientMobRows();
            REQUIRE(loaded.Succeeded());
            REQUIRE(loaded.rows.size() == 1U);
            auto spawns = BuildAmbientMobSpawns(loaded.rows, {}, zones);
            REQUIRE(spawns.size() == 1U);
            const auto actor              = spawns.front().spawn.actorId;
            spawns.front().spawn.position = { 15.0, 0.0, 0.0, 0.0 };
            spawns.front().roams          = false;
            runtime.SetAmbientMobSpawns(std::move(spawns));
            auto& caster = runtime.Mobs().GetOrCreate(actor);
            REQUIRE(InProductionMobBehavior(caster, "thaumaturge"));
            caster.combatDecisionDraw = []
            {
                return 0.0;
            };
            caster.tp             = 1000U;
            caster.currentAIState = MobAIState::Engaged;
            caster.enmity.AddEnmity(player->ActorId(), 100.0);
            caster.magicAccuracy = 10000U;
            caster.intelligence  = 77U;
            sol::state_view state(host.RawState());
            state.script(R"(
        require('combat.magic_damage')
        math.random = function() return 0.5 end
        local priorRun = assert(bahamut.actions.run)
        local priorDefense = bahamut.combat.magicDamage.defensePower
        local priorCalculate = bahamut.combat.magicDamage.calculate
        local currentTargetId
        shellTargetObservations = {}
        bahamut.actions.run = function(commandModule, source, target, command)
            local previousTargetId = currentTargetId
            currentTargetId = assert(tonumber(target.actorId))
            shellTargetObservations[currentTargetId] = {
                nativeResistance = command.targetMagicResistance,
                nativeIntelligence = command.sourceIntelligence
            }
            local result = priorRun(commandModule, source, target, command)
            currentTargetId = previousTargetId
            return result
        end
        bahamut.combat.magicDamage.defensePower = function(element, resistance)
            local result = priorDefense(element, resistance)
            local row = currentTargetId and shellTargetObservations[currentTargetId]
            if row then
                row.resistance = resistance
                row.defense = result
            end
            return result
        end
        bahamut.combat.magicDamage.calculate = function(potency, attack, defense, sourceLevel, targetLevel, isMob)
            local result = priorCalculate(potency, attack, defense, sourceLevel, targetLevel, isMob)
            local row = currentTargetId and shellTargetObservations[currentTargetId]
            if row then
                row.damage = result
                row.unresistedDamage = priorCalculate(
                    potency, attack, priorDefense(0, 0), sourceLevel, targetLevel, isMob)
            end
            return result
        end
    )");
            runtime.Commands() = LoadCommandAcquisition();
            for (const auto& row : LoadAbilitiesList())
            {
                REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
            }
            for (const auto& row : LoadSpellList())
            {
                REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
            }
            const auto spec = runtime.BattleCommands().Lookup(id);
            REQUIRE(spec);
            const bool          magic = spec->commandType == BattleCommandType::Magic;
            MobSkillListCatalog skills;
            if (!magic)
            {
                skills.Add(89U, id);
            }
            runtime.SetMobSkillLists(std::move(skills));
            MobSpellListCatalog spells;
            if (magic)
            {
                spells.Add(2U, id);
            }
            runtime.SetMobSpellLists(std::move(spells));
            const auto initialMp = caster.mp;
            const auto initialHp = player->Hp();
            SECTION("one complete outcome retains native quotes and clock owners")
            {
                REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                if (magic)
                {
                    REQUIRE(caster.activeSpellRequest);
                }
                else
                {
                    REQUIRE(caster.activeSkillRequest);
                }
                REQUIRE(runtime.TickMobAt(actor, 1000U + spec->castTimeMs).Succeeded());
                CHECK_FALSE(caster.casting);
                CHECK_FALSE(caster.activeSpellRequest);
                CHECK_FALSE(caster.activeSkillRequest);
                if (magic)
                {
                    CHECK(caster.mp == initialMp - CalculateSpellCost(55U, spec->mpCost));
                    CHECK(player->Hp() < initialHp);
                    sol::table  shellObservations = state["shellTargetObservations"];
                    sol::object shellPlayerObject = shellObservations[player->ActorId()];
                    REQUIRE(shellPlayerObject.get_type() == sol::type::table);
                    sol::table shellPlayer = shellPlayerObject.as<sol::table>();
                    CHECK(shellPlayer["nativeResistance"].get<double>() == (shellActive ? 45.0 : 0.0));
                    CHECK(shellPlayer["resistance"].get<double>() == (shellActive ? 45.0 : 0.0));
                    CHECK(std::abs(shellPlayer["defense"].get<double>() - (shellActive ? 45.0 : 0.0)) < 1e-9);
                    CHECK(shellPlayer["damage"].get<double>() > 0.0);
                    CHECK(shellPlayer["damage"].get<double>() <= shellPlayer["unresistedDamage"].get<double>());
                    CHECK(caster.nextCastMs == 9000U);
                    CHECK(caster.postSpellAbilityReadyAt == 9000U);
                    CHECK(caster.spellReadyAt.at(id) == 1000U + spec->castTimeMs + spec->recastSeconds * 1000U);
                }
                else
                {
                    CHECK(caster.mp == initialMp);
                    CHECK(player->Hp() == initialHp);
                    CHECK(caster.statusEffects.HasActiveStatus(spec->statusId, 1000U));
                    const auto recast = id == 27300U ? 60000U : 90000U;
                    CHECK(caster.skillReadyAt.at(id) == 1000U + spec->castTimeMs + recast);
                    CHECK(caster.nextSkillMillis == 2000U);
                }
            }
            SECTION("native quote refusal preserves MP and the target")
            {
                if (magic)
                {
                    caster.mp     = CalculateSpellCost(55U, spec->mpCost) - 1U;
                    const auto mp = caster.mp;
                    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                    CHECK_FALSE(caster.casting);
                    CHECK(caster.mp == mp);
                    CHECK(player->Hp() == initialHp);
                }
            }
            SECTION("cast cancellation retains Dark Seal and Resonance without charge")
            {
                if (magic)
                {
                    REQUIRE(caster.statusEffects.Add(StatusEffect::FromCharacterRow({ 223229U, 30U, 0U, 0U, 0U, 0U }, 1000U)) == AddResult::Applied);
                    REQUIRE(caster.statusEffects.Add(StatusEffect::FromCharacterRow({ 223230U, 30U, 0U, 0U, 0U, 0U }, 1000U)) == AddResult::Applied);
                    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                    REQUIRE(caster.casting);
                    caster.position.y += 0.01;
                    REQUIRE(runtime.TickMobAt(actor, 1100U).Succeeded());
                    CHECK_FALSE(caster.casting);
                    CHECK_FALSE(caster.activeSpellRequest);
                    CHECK(caster.mp == initialMp);
                    CHECK(player->Hp() == initialHp);
                    CHECK(caster.statusEffects.HasActiveStatus(223229U, 1100U));
                    CHECK(caster.statusEffects.HasActiveStatus(223230U, 1100U));
                }
            }
            SECTION("Resonance extends the cast range and both hooks consume on completion")
            {
                if (magic)
                {
                    caster.position = caster.homePosition = { 22.0, 0.0, 0.0, 0.0 };
                    REQUIRE(caster.statusEffects.Add(StatusEffect::FromCharacterRow({ 223229U, 30U, 0U, 0U, 0U, 0U }, 1000U)) == AddResult::Applied);
                    REQUIRE(caster.statusEffects.Add(StatusEffect::FromCharacterRow({ 223230U, 30U, 0U, 0U, 0U, 0U }, 1000U)) == AddResult::Applied);
                    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                    REQUIRE(caster.casting);
                    CHECK(caster.spellRange == 25.0);
                    CHECK(spec->range == 20U);
                    REQUIRE(runtime.TickMobAt(actor, 1000U + spec->castTimeMs).Succeeded());
                    CHECK_FALSE(caster.statusEffects.HasActiveStatus(223229U, 1000U + spec->castTimeMs));
                    CHECK_FALSE(caster.statusEffects.HasActiveStatus(223230U, 1000U + spec->castTimeMs));
                    CHECK(caster.mp == initialMp - CalculateSpellCost(55U, spec->mpCost));
                }
            }
            if (id == 27310U)
            {
                SECTION("Fire uses its target circle while charging the command once")
                {
                    auto& nearby   = runtime.Mobs().GetOrCreate(0x400C8901U);
                    nearby.actorId = 0x400C8901U;
                    nearby.zoneId  = 174U;
                    nearby.hp = nearby.hpMax = 10000U;
                    nearby.level             = 55U;
                    nearby.allegiance        = kPlayerTargetingAllegiance;
                    nearby.position = nearby.homePosition = { 1.0, 0.0, 0.0, 0.0 };
                    auto& outside                         = runtime.Mobs().GetOrCreate(0x400C8902U);
                    outside.actorId                       = 0x400C8902U;
                    outside.zoneId                        = 174U;
                    outside.hp = outside.hpMax = 10000U;
                    outside.level              = 55U;
                    outside.allegiance         = kPlayerTargetingAllegiance;
                    outside.position = outside.homePosition = { 9.0, 0.0, 0.0, 0.0 };
                    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                    REQUIRE(runtime.TickMobAt(actor, 4000U).Succeeded());
                    CHECK(player->Hp() < initialHp);
                    sol::table  shellObservations = state["shellTargetObservations"];
                    sol::object shellPlayerObject = shellObservations[player->ActorId()];
                    REQUIRE(shellPlayerObject.get_type() == sol::type::table);
                    sol::table shellPlayer = shellPlayerObject.as<sol::table>();
                    CHECK(shellPlayer["nativeResistance"].get<double>() == (shellActive ? 45.0 : 0.0));
                    CHECK(shellPlayer["resistance"].get<double>() == (shellActive ? 45.0 : 0.0));
                    CHECK(std::abs(shellPlayer["defense"].get<double>() - (shellActive ? 45.0 : 0.0)) < 1e-9);
                    CHECK(shellPlayer["damage"].get<double>() > 0.0);
                    CHECK(shellPlayer["damage"].get<double>() <= shellPlayer["unresistedDamage"].get<double>());
                    CHECK(nearby.Hp() < 10000U);
                    sol::object shellNearbyObject = shellObservations[nearby.actorId];
                    REQUIRE(shellNearbyObject.get_type() == sol::type::table);
                    sol::table shellNearby = shellNearbyObject.as<sol::table>();
                    CHECK(shellNearby["nativeResistance"].get<double>() == 0.0);
                    CHECK(shellPlayer["nativeIntelligence"].get<double>() == 77.0);
                    CHECK(shellNearby["nativeIntelligence"].get<double>() == 77.0);
                    CHECK(shellNearby["resistance"].get<double>() == 0.0);
                    CHECK(std::abs(shellNearby["defense"].get<double>()) < 1e-9);
                    CHECK(shellNearby["damage"].get<double>() > 0.0);
                    CHECK(shellNearby["damage"].get<double>() <= shellNearby["unresistedDamage"].get<double>());
                    CHECK(outside.Hp() == 10000U);
                    CHECK(caster.mp == initialMp - CalculateSpellCost(55U, spec->mpCost));
                }
            }
        }
    }
}

TEST_CASE("loaded normal GLA91 completes all seven authored commands", "[map][lua][GLA91][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::array<std::uint32_t, 7> ids{ 27145U, 27150U, 27151U, 27152U, 27154U, 27156U, 27158U };
    for (const auto id : ids)
    {
        DYNAMIC_SECTION("command " << id)
        {
            auto seed                     = luaFixtures::MakeSession();
            seed.character->currentZoneId = 129U;
            seed.character->statusEffects.clear();
            bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
            ZoneRegistry                                              zones;
            ZoneDefinition                                            zone;
            zone.id        = 129U;
            zone.zoneName  = "sea0Field02";
            zone.classPath = "/Area/Zone/ZoneMasterSeaS0";
            REQUIRE(zones.AddZone(std::move(zone)) == ZoneRegistryError::None);
            bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
            LuaHostMapRuntime     lua(host);
            SeededMapRuntime      runtime(zones, lua);
            REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
            auto* player = runtime.Sessions().GetSession(seed.sessionId);
            REQUIRE(player);
            REQUIRE(player->character);
            player->character->parameters.hp = player->character->parameters.hpMax = 10000U;
            player->character->position                                            = { 0.0, 0.0, 0.0, 0.0 };
            const auto plan                                                        = PlanLoginZoneIn(*player, zones);
            REQUIRE(plan.Succeeded());
            REQUIRE(runtime.Players().AddOrMovePlayer(*player, plan).Succeeded());
            data::Population population;
            population.pools = data::pools::Dataset::Decode(data::ReadFile("data/mob_pools.yaml"));
            auto placements  = ProductionMobPlacements(129U);
            std::erase_if(placements.spawns, [](const auto& spawn)
                          {
                              return spawn.id != 129240U;
                          });
            population.zones.push_back(std::move(placements));
            population.actorClasses.emplace(2180214U, data::ActorClass{});
            const auto loaded = QueryAmbientMobs{ population }.GetAmbientMobRows();
            REQUIRE(loaded.Succeeded());
            REQUIRE(loaded.rows.size() == 1U);
            CHECK(loaded.rows.front().skillListId == 91U);
            auto spawns = BuildAmbientMobSpawns(loaded.rows, {}, zones);
            REQUIRE(spawns.size() == 1U);
            const auto actor              = spawns.front().spawn.actorId;
            spawns.front().spawn.position = id == 27154U ? CharacterPosition{ 0.0, 0.0, -2.0, 0.0 }
                                                         : CharacterPosition{ 0.0, 0.0, 2.0, 0.0 };
            spawns.front().roams          = false;
            runtime.SetAmbientMobSpawns(std::move(spawns));
            RegisterFixtureMobSkillList(dbInterface.db, 91U, ids);
            auto lists = QueryMobSkillLists{}.GetMobSkillLists();
            REQUIRE(lists.Succeeded());
            const auto* list = lists.catalog.Find(91U);
            REQUIRE(list);
            REQUIRE(*list == std::vector<std::uint32_t>(ids.begin(), ids.end()));
            runtime.SetMobSkillLists(std::move(lists.catalog));
            runtime.Commands() = LoadCommandAcquisition();
            auto statusCatalog = LoadStatusEffectCatalog();
            REQUIRE(statusCatalog.Succeeded());
            runtime.SetStatusEffectCatalog(std::move(statusCatalog.catalog));
            for (const auto& row : LoadAbilitiesList())
            {
                REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
            }
            for (const auto& row : LoadWeaponSkillsList())
            {
                REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
            }
            const auto spec = runtime.BattleCommands().Lookup(id);
            REQUIRE(spec);
            auto& caster = runtime.Mobs().GetOrCreate(actor);
            REQUIRE(InProductionMobBehavior(caster, "gladiator"));
            CHECK(caster.battleNpcId == 129240U);
            caster.accuracy           = 1000U;
            caster.combatDecisionDraw = []
            {
                return 0.0;
            };
            caster.tp             = 3000U;
            caster.combatDelayMs  = 100000U;
            caster.currentAIState = MobAIState::Engaged;
            caster.enmity.AddEnmity(player->ActorId(), 100.0);
            caster.activeBattleCommand.MarkAttacked(1000U);
            for (const auto other : ids)
            {
                if (other != id)
                {
                    caster.skillReadyAt[other] = 61000U;
                }
            }
            sol::state_view state(host.RawState());
            state.script("math.random = function() return 0.4 end");
            SECTION("complete command preserves native price, clocks and selected status")
            {
                const auto hp = player->Hp();
                const auto mp = caster.mp;
                REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                REQUIRE(caster.activeSkillRequest);
                CHECK(caster.activeSkillRequest->commandId == id);
                REQUIRE(runtime.TickMobAt(actor, 1000U + spec->castTimeMs).Succeeded());
                CHECK_FALSE(caster.activeSkillRequest);
                CHECK(caster.tp == 3000U - spec->tpCost);
                CHECK(caster.mp == mp - spec->mpCost);
                CHECK(caster.nextSkillMillis == 2000U);
                CHECK(caster.skillReadyAt.at(id) == 1000U + spec->castTimeMs + spec->recastSeconds * 1000U);
                if (id == 27145U)
                {
                    CHECK(player->Hp() == hp);
                }
                else
                {
                    CHECK(player->Hp() < hp);
                }
                if (spec->statusId != 0U)
                {
                    const auto* status = player->statusEffects.Get(ToEffectId(spec->statusId - kCharacterStatusEffectIdBase));
                    REQUIRE(status);
                    CHECK(status->durationMs == spec->statusDuration * 1000U);
                    CHECK(status->magnitude == (id == 27154U ? 100U : 0U));
                    CHECK(status->sourceActorId == actor);
                }
                // Normal NPC Phalanx uses the source NPC CanUse contract;
                // its retained player proc reference is not a new block gate.
                // The unchanged SQL metadata retains Phalanx proc_requirement4.
            }
            SECTION("wrong actual class after admission cancels without price or effect")
            {
                const auto hp = player->Hp();
                REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                REQUIRE(caster.activeSkillRequest);
                ++caster.classId;
                REQUIRE(runtime.TickMobAt(actor, 1000U + spec->castTimeMs).Succeeded());
                CHECK_FALSE(caster.activeSkillRequest);
                CHECK(caster.tp == 3000U);
                CHECK(player->Hp() == hp);
                CHECK(player->statusEffects.Empty());
                CHECK_FALSE(caster.skillReadyAt.contains(id));
            }
            SECTION("insufficient native TP cannot enter execution")
            {
                if (spec->tpCost != 0U)
                {
                    caster.tp     = spec->tpCost - 1U;
                    const auto tp = caster.tp;
                    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                    CHECK_FALSE(caster.activeSkillRequest);
                    CHECK(caster.tp == tp);
                    CHECK(player->statusEffects.Empty());
                }
            }
            if (id == 27145U)
            {
                SECTION("Flash has its level28 Blind trait but no level48 circle")
                {
                    auto& nearby   = runtime.Mobs().GetOrCreate(0x400C9101U);
                    nearby.actorId = 0x400C9101U;
                    nearby.zoneId  = 129U;
                    nearby.hp = nearby.hpMax = 10000U;
                    nearby.level             = 40U;
                    nearby.allegiance        = kPlayerTargetingAllegiance;
                    nearby.position = nearby.homePosition = { 1.0, 0.0, 0.0, 0.0 };
                    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                    CHECK(player->statusEffects.Get(ToEffectId(23007U)) != nullptr);
                    CHECK(nearby.statusEffects.Empty());
                    CHECK(nearby.Hp() == 10000U);
                    CHECK(spec->aoeType == 0U);
                    CHECK(spec->aoeRange == 8.0);
                }
            }
            if (id == 27145U)
            {
                SECTION("a rejected Blind does not advance the control-resistance ladder")
                {
                    // Blind seeds overwrite 2, so Flash (magnitude 0) cannot replace a
                    // magnitude 5 Blind and must leave the holder's ladder untouched.
                    const auto wallNow = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count());
                    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223007U, 1U, 5U, 600U, 0U).Succeeded());
                    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                    REQUIRE(runtime.TickMobAt(actor, 1000U + spec->castTimeMs).Succeeded());
                    const auto* blind = player->statusEffects.Get(ToEffectId(23007U));
                    REQUIRE(blind);
                    CHECK(blind->magnitude == 5U);
                    CHECK(player->statusEffects.AdjustControlDuration(223007U, 30U, wallNow) == 30U);
                }
            }
            if (id == 27145U)
            {
                SECTION("Flash enmity reaches the existing native recipient mob enmity owner")
                {
                    auto& target   = runtime.Mobs().GetOrCreate(0x400C9102U);
                    target.actorId = 0x400C9102U;
                    target.zoneId  = 129U;
                    target.hp = target.hpMax = 10000U;
                    target.level             = 40U;
                    target.allegiance        = kPlayerTargetingAllegiance;
                    target.position = target.homePosition = { 0.0, 0.0, 0.0, 0.0 };
                    caster.enmity.Reset();
                    caster.enmity.AddEnmity(target.actorId, 100.0);
                    caster.level       = 40U;
                    double enmityScale = 1.0;
                    SECTION("without Sentinel")
                    {
                    }
                    SECTION("with Sentinel")
                    {
                        StatusEffect sentinel;
                        sentinel.id = ToEffectId(23062U);
                        caster.statusEffects.Add(sentinel);
                        enmityScale = 1.2;
                    }
                    SECTION("with Shroud of Saints")
                    {
                        StatusEffect shroud;
                        shroud.id = ToEffectId(23226U);
                        caster.statusEffects.Add(shroud);
                        enmityScale = 0.5;
                    }
                    SECTION("with Sentinel and tier 2 Antagonize")
                    {
                        StatusEffect sentinel;
                        sentinel.id = ToEffectId(23062U);
                        caster.statusEffects.Add(sentinel);
                        StatusEffect antagonize;
                        antagonize.id   = ToEffectId(23251U);
                        antagonize.tier = 2U;
                        caster.statusEffects.Add(antagonize);
                        enmityScale = 1.2 * 1.65;
                    }
                    SECTION("with Sentinel and tier 1 Antagonize")
                    {
                        StatusEffect sentinel;
                        sentinel.id = ToEffectId(23062U);
                        caster.statusEffects.Add(sentinel);
                        StatusEffect antagonize;
                        antagonize.id   = ToEffectId(23251U);
                        antagonize.tier = 1U;
                        caster.statusEffects.Add(antagonize);
                        enmityScale = 1.2 * 1.5;
                    }
                    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
                    CHECK(target.enmity.TopTarget() == actor);
                    // Flash is a flat 380 at any caster level. The epsilon keeps
                    // 380 * 1.2 * 1.5 on 684 despite the double product.
                    CHECK(target.enmity.EnmityForEntity(actor) == std::floor(380.0 * enmityScale + 1e-9));
                    CHECK(target.statusEffects.Get(ToEffectId(23007U)) != nullptr);
                    CHECK(target.Hp() == 10000U);
                }
            }
        }
    }
}

TEST_CASE("Defense Down uses existing modifier replacement and loss owners", "[map][GLA91][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player);
    const auto modifier = [&]
    {
        std::int32_t value = 0;
        for (const auto& row : player->actorModifiers)
        {
            if (row.actorId == player->ActorId() && row.modifierId == 18U)
            {
                value += row.value;
            }
        }
        return value;
    };
    const auto initial = modifier();
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223038U, 0U, 100U, 30U, 0U).Succeeded());
    CHECK(modifier() == initial - 100);
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223038U, 0U, 40U, 30U, 0U).Succeeded());
    CHECK(modifier() == initial - 40);
    REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, player->ActorId(), 223038U).Succeeded());
    CHECK(modifier() == initial);
}

TEST_CASE("real Stone completion transports live player INT and MND and ignores mob stats", "[map][lua][spells][INT][action-runtime]")
{
    using namespace bahamut::map;
    using namespace bahamut::protocol::map;
    for (const bool mobRecipient : { false, true })
    {
        // Stone weights INT and MND, so each stat moves a player caster alone.
        for (const auto [intelligence, mind] : { std::pair<std::uint16_t, std::uint16_t>{ 0U, 0U },
                                                 std::pair<std::uint16_t, std::uint16_t>{ 100U, 0U },
                                                 std::pair<std::uint16_t, std::uint16_t>{ 0U, 100U } })
        {
            CAPTURE(mobRecipient, intelligence, mind);
            RealLuaActionRuntime application;
            auto& [seed, dbInterface, zones, host, lua, runtime] = application;
            REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
            auto* player = runtime.Sessions().GetSession(seed.sessionId);
            REQUIRE(player);
            PrepareSpellCaster(runtime, *player);
            player->character->parameters.intelligence = intelligence;
            player->intelligence                       = intelligence;
            player->character->parameters.mind         = mind;
            player->mind                               = mind;
            player->attackMagicPotencyBonus            = 0U;
            player->magicAccuracy                      = 1000U;
            player->magicEvasion                       = 0U;
            player->actorModifiers.clear();
            const auto plan = PlanLoginZoneIn(*player, zones);
            REQUIRE(plan.Succeeded());
            REQUIRE(runtime.Players().AddOrMovePlayer(*player, plan).Succeeded());
            constexpr std::uint32_t mobId = 0x40001001U;
            auto&                   mob   = runtime.Mobs().GetOrCreate(mobId);
            mob.zoneId                    = player->zoneId;
            mob.hp = mob.hpMax = 1000U;
            mob.mp = mob.mpMax     = 2000U;
            mob.level              = 50U;
            mob.intelligence       = intelligence;
            mob.mind               = mind;
            mob.attackMagicPotency = 0U;
            mob.magicAccuracy      = 1000U;
            mob.magicEvasion       = 0U;
            mob.position           = { 15.0, 0.0, 0.0, 0.0 };
            mob.homePosition       = mob.position;
            mob.isHostile          = true;
            CHECK_FALSE(player->statusEffects.Has(ToEffectId(23133U)));
            CHECK_FALSE(mob.statusEffects.Has(ToEffectId(23133U)));
            const auto stone = runtime.BattleCommands().Lookup(27355U);
            REQUIRE(stone);
            REQUIRE(stone->basePotency == 950U);
            REQUIRE(stone->castTimeMs == 2000U);
            REQUIRE(stone->numHits == 1U);
            REQUIRE(stone->aoeType == 0U);
            REQUIRE(stone->mpCost == 75U);
            REQUIRE(ActiveMapSettings().mobMagicDamageMult == 1.0);
            sol::state_view state(host.RawState());
            state.script("math.random = function() return 0.5 end");
            const auto casterMp = [&]
            {
                return mobRecipient ? player->character->parameters.mp : mob.mp;
            };
            const auto                                beforeMp = casterMp();
            std::vector<bahamut::protocol::SubPacket> sends;
            if (mobRecipient)
            {
                auto completed = CompletePlayerSpell(runtime, *player, 27355U, mobId, 10000U);
                REQUIRE(completed.Succeeded());
                sends = std::move(completed.clientSends);
            }
            else
            {
                const auto lists = QueryMobSpellLists{}.GetMobSpellLists();
                REQUIRE(lists.Succeeded());
                runtime.SetMobSpellLists(lists.catalog);
                mob.combatDecisionDraw = []
                {
                    return 0.0;
                };
                mob.isCaster             = true;
                mob.spellListId          = 3U;
                mob.spellReadyAt[27356U] = 1000000U;
                // Only Stone moves the player's HP. The caster closes in between casts.
                mob.noAutoAttack   = true;
                mob.currentAIState = MobAIState::Engaged;
                mob.enmity.AddEnmity(player->ActorId(), 100.0);
                REQUIRE(runtime.TickMobAt(mobId, 10000U).Succeeded());
                REQUIRE(mob.casting);
                REQUIRE(mob.spellId == 27355U);
                auto completed = runtime.TickMobAt(mobId, 12000U);
                REQUIRE(completed.Succeeded());
                sends = std::move(completed.clientSends);
            }
            const auto isStone = [](const auto& packet)
            {
                return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
                       ReadUInt16At(packet.payload, kCommandResultCommandIdOffset) == 27355U;
            };
            REQUIRE(std::count_if(sends.begin(), sends.end(), isStone) == 1);
            const auto result = std::find_if(sends.begin(), sends.end(), isStone);
            // A Lv50 Conjurer's ratio is 0.5 * (240 + INT / 4) / 291.25 plus
            // 0.5 * (INT + MND) / (205 + 249), times 0.95 * 1.1 * 237.47:
            // 102 at zero stats, 140 with INT 100 and 130 with MND 100. A mob caster sits at ratio 1
            // and ignores both stats.
            const std::uint16_t amount    = mobRecipient ? (intelligence != 0U ? 140U : mind != 0U ? 130U
                                                                                                   : 102U)
                                                         : 248U;
            const auto          recipient = mobRecipient ? mobId : player->ActorId();
            CHECK(ReadUInt32At(result->payload, kCommandResultSourceActorOffset) == (mobRecipient ? player->ActorId() : mobId));
            CHECK(ReadUInt32At(result->payload, kCommandResultX01TargetIdOffset) == recipient);
            CHECK(ReadUInt16At(result->payload, kCommandResultX01AmountOffset) == amount);
            CHECK(ReadUInt16At(result->payload, kCommandResultX01TextIdOffset) == 30301U);
            CHECK((mobRecipient ? mob.hp : player->Hp()) == 1000U - amount);
            CHECK(casterMp() == beforeMp - CalculateSpellCost(50U, stone->mpCost));
            const auto finalizedMp = casterMp();
            if (mobRecipient)
            {
                const auto repeat = runtime.TickBattleCommandsAt(player->sessionId, 13000U);
                CHECK_FALSE(repeat.finalized);
                CHECK(std::none_of(repeat.clientSends.begin(), repeat.clientSends.end(), isStone));
            }
            else
            {
                const auto repeat = runtime.TickMobAt(mobId, 12000U);
                REQUIRE(repeat.Succeeded());
                CHECK(std::none_of(repeat.clientSends.begin(), repeat.clientSends.end(), isStone));
            }
            CHECK((mobRecipient ? mob.hp : player->Hp()) == 1000U - amount);
            CHECK(casterMp() == finalizedMp);
        }
    }
}

TEST_CASE("modifier-only status leaves apply onGain and revert onLose", "[map][lua][status][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player);
    const auto modifier = [&](const std::uint32_t modifierId)
    {
        std::int32_t value = 0;
        for (const auto& row : player->actorModifiers)
        {
            if (row.actorId == player->ActorId() && row.modifierId == modifierId)
            {
                value += row.value;
            }
        }
        return value;
    };

    SECTION("Cleric Stance leaves ratings for the final spell multipliers")
    {
        player->actorModifiers.clear();
        player->actorModifiers.push_back({ player->ActorId(), 23U, 101 });
        const auto initialAttack      = modifier(23U);
        const auto initialHealing     = modifier(24U);
        const auto checkContributions = [&]
        {
            CHECK(modifier(23U) == initialAttack);
            CHECK(modifier(24U) == initialHealing);
            const auto* stance = player->statusEffects.Get(ToEffectId(23227U));
            REQUIRE(stance != nullptr);
            CHECK(stance->magnitude == 0U);
            CHECK(stance->extra == 0U);
            const auto row = std::find_if(player->character->statusEffects.begin(), player->character->statusEffects.end(), [](const auto& effect)
                                          {
                                              return effect.statusId == 223227U;
                                          });
            REQUIRE(row != player->character->statusEffects.end());
            CHECK(row->magnitude == stance->magnitude);
            CHECK(row->extra == stance->extra);
        };
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223227U, 1U, 0U, 10U, 0U).Succeeded());
        checkContributions();
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223227U, 1U, 0U, 20U, 0U).Succeeded());
        checkContributions();
        REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, player->ActorId(), 223227U).Succeeded());
        CHECK(modifier(23U) == initialAttack);
        CHECK(modifier(24U) == initialHealing);
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223227U, 1U, 0U, 10U, 0U).Succeeded());
        checkContributions();
        const auto* stance = player->statusEffects.Get(ToEffectId(23227U));
        REQUIRE(stance != nullptr);
        const auto expiresAt = stance->appliedAt + stance->durationMs;
        REQUIRE(runtime.TickStatusEffectsAt(player->sessionId, expiresAt + 1U).Succeeded());
        CHECK(modifier(23U) == initialAttack);
        CHECK(modifier(24U) == initialHealing);
    }

    SECTION("one callback preserves magnitude and extra in either setter order")
    {
        const bool extraFirst = GENERATE(false, true);
        CAPTURE(extraFirst);
        REQUIRE(host.LoadScriptCached("effects/cleric_stance").Succeeded());
        sol::state_view state(host.RawState());
        state["extraFirst"] = extraFirst;
        state.script(R"(
            local script = bahamut.scriptCache._byScriptPath['effects/cleric_stance']
            script.onGain = function(owner, effect)
                if extraFirst then
                    effect.setExtra(73)
                    effect.setMagnitude(41)
                else
                    effect.setMagnitude(41)
                    effect.setExtra(73)
                end
                gainedMagnitude = effect.getMagnitude()
                gainedExtra = effect.getExtra()
            end
            script.onLose = function(owner, effect)
                lostMagnitude = effect.getMagnitude()
                lostExtra = effect.getExtra()
            end
        )");
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223227U, 1U, 0U, 10U, 0U).Succeeded());
        CHECK(state["gainedMagnitude"].get<std::uint64_t>() == 41U);
        CHECK(state["gainedExtra"].get<std::uint64_t>() == 73U);
        const auto* effect = player->statusEffects.Get(ToEffectId(23227U));
        REQUIRE(effect != nullptr);
        CHECK(effect->magnitude == 41U);
        CHECK(effect->extra == 73U);
        const auto row = std::find_if(player->character->statusEffects.begin(), player->character->statusEffects.end(), [](const auto& status)
                                      {
                                          return status.statusId == 223227U;
                                      });
        REQUIRE(row != player->character->statusEffects.end());
        CHECK(row->magnitude == 41U);
        CHECK(row->extra == 73U);
        const auto generation = effect->instanceGeneration;
        REQUIRE(runtime.UpdateActorStatusEffect(player->sessionId, player->ActorId(), 223227U, MapLuaStatusUpdateField::Extra, 79U, generation, true).Succeeded());
        effect = player->statusEffects.Get(ToEffectId(23227U));
        REQUIRE(effect != nullptr);
        CHECK(effect->instanceGeneration == generation);
        CHECK(effect->magnitude == 41U);
        CHECK(effect->extra == 79U);
        REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, player->ActorId(), 223227U).Succeeded());
        CHECK(state["lostMagnitude"].get<std::uint64_t>() == 41U);
        CHECK(state["lostExtra"].get<std::uint64_t>() == 79U);
    }

    SECTION("Hallowed Ground reverts on removal")
    {
        const auto initial = modifier(126U);
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223249U, 1U, 0U, 10U, 0U).Succeeded());
        CHECK(modifier(126U) == initial + 100);
        REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, player->ActorId(), 223249U).Succeeded());
        CHECK(modifier(126U) == initial);
    }

    SECTION("Aero reverts its magnitude on expiry and on refresh")
    {
        const auto initial = modifier(128U);
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223235U, 1U, 7U, 10U, 0U).Succeeded());
        CHECK(modifier(128U) == initial + 7);
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223235U, 1U, 9U, 10U, 0U).Succeeded());
        CHECK(modifier(128U) == initial + 9);
        const auto* aero = player->statusEffects.Get(ToEffectId(23235U));
        REQUIRE(aero != nullptr);
        const auto expiresAt = aero->appliedAt + aero->durationMs;
        REQUIRE(runtime.TickStatusEffectsAt(player->sessionId, expiresAt + 1U).Succeeded());
        CHECK_FALSE(player->statusEffects.Has(ToEffectId(23235U)));
        CHECK(modifier(128U) == initial);
    }

    SECTION("the sheet Attack and Defense follow their modifiers while stored values stay base")
    {
        const auto baseAttack  = player->character->parameters.attack;
        const auto baseDefense = player->character->parameters.defense;
        const auto sent        = [&](const std::vector<bahamut::protocol::SubPacket>& sends, const std::string_view name)
        {
            std::optional<std::uint16_t> value;
            for (const auto& packet : sends)
            {
                if (!HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty) || packet.header.sourceId != player->ActorId())
                {
                    continue;
                }
                if (const auto property = FindProperty(packet, name); property.has_value())
                {
                    value = ReadUInt16At(packet.payload, property->valueOffset);
                }
            }
            return value;
        };
        const auto gained = runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223143U, 1U, 7U, 10U, 0U);
        REQUIRE(gained.Succeeded());
        CHECK(sent(gained.clientSends, "charaWork.battleTemp.generalParameter[17]") == static_cast<std::uint16_t>(baseAttack + 7U));
        CHECK(player->character->parameters.attack == baseAttack);
        const auto lost = runtime.RemoveActorStatusEffect(player->sessionId, player->ActorId(), 223143U);
        REQUIRE(lost.Succeeded());
        CHECK(sent(lost.clientSends, "charaWork.battleTemp.generalParameter[17]") == baseAttack);
        const auto defended = runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223144U, 1U, 5U, 10U, 0U);
        REQUIRE(defended.Succeeded());
        CHECK(sent(defended.clientSends, "charaWork.battleTemp.generalParameter[18]") == static_cast<std::uint16_t>(baseDefense + 5U));
        CHECK(player->character->parameters.defense == baseDefense);
    }
}

TEST_CASE("player damage over time pulses every three seconds until the status ends", "[map][lua][status][dot][action-runtime]")
{
    using namespace bahamut::map;
    const std::uint32_t statusId = GENERATE(223011U, 223235U, 223148U, 223149U, 223150U); // Poison, Aero, Burn, Frost, Shock
    CAPTURE(statusId);
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player);
    player->character->parameters.hp = player->character->parameters.hpMax = 1000U;
    const auto actor                                                       = player->ActorId();
    const auto modifier                                                    = [&](const std::uint32_t modifierId)
    {
        std::int32_t value = 0;
        for (const auto& row : player->actorModifiers)
        {
            if (row.actorId == actor && row.modifierId == modifierId)
            {
                value += row.value;
            }
        }
        return value;
    };
    const auto pulses = [&](const MapStatusTickResult& tick)
    {
        std::vector<std::uint16_t> amounts;
        for (const auto& packet : tick.clientSends)
        {
            if (!HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) ||
                ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) != 10105U)
            {
                continue;
            }
            CHECK(ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultSourceActorOffset) == actor);
            CHECK(ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultX01TargetIdOffset) == actor);
            CHECK(ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultX01EffectIdOffset) == 0x30000022U);
            amounts.push_back(ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01AmountOffset));
        }
        return amounts;
    };
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, actor, statusId, 1U, 20U, 10U, 0U).Succeeded());
    const auto* status = player->statusEffects.Get(ToEffectId(statusId - kCharacterStatusEffectIdBase));
    REQUIRE(status);
    REQUIRE(modifier(128U) == 20);
    const std::uint64_t start = status->appliedAt + 1U;
    const auto          tick  = [&](const std::uint64_t offset)
    {
        auto result = runtime.TickStatusEffectsAt(player->sessionId, start + offset);
        REQUIRE(result.Succeeded());
        return result;
    };

    SECTION("pulses stop when the status ends")
    {
        CHECK(pulses(tick(0U)) == std::vector<std::uint16_t>{ 20U });
        CHECK(player->Hp() == 980U);
        CHECK(pulses(tick(1000U)).empty());
        CHECK(pulses(tick(2999U)).empty());
        CHECK(player->Hp() == 980U);
        CHECK(pulses(tick(3000U)) == std::vector<std::uint16_t>{ 20U });
        CHECK(player->Hp() == 960U);
        CHECK(pulses(tick(6000U)) == std::vector<std::uint16_t>{ 20U });
        CHECK(pulses(tick(9000U)) == std::vector<std::uint16_t>{ 20U });
        CHECK(player->Hp() == 920U);
        // The status expires at start + 9999; the next pulse would be due at 12000.
        CHECK(pulses(tick(10000U)).empty());
        CHECK_FALSE(player->statusEffects.Has(ToEffectId(statusId - kCharacterStatusEffectIdBase)));
        CHECK(modifier(128U) == 0);
        CHECK(pulses(tick(12000U)).empty());
        CHECK(player->Hp() == 920U);
    }

    SECTION("a knocked out holder takes no pulse")
    {
        player->playerState = PlayerLifeState::KO;
        CHECK(pulses(tick(0U)).empty());
        CHECK(player->Hp() == 1000U);
    }

    SECTION("a lethal pulse knocks the holder out once")
    {
        player->character->parameters.hp = 15U;
        CHECK(pulses(tick(0U)) == std::vector<std::uint16_t>{ 20U });
        CHECK(player->IsKO());
        CHECK(player->Hp() == 0U);
        CHECK(pulses(tick(3000U)).empty());
        CHECK(player->Hp() == 0U);
    }

    SECTION("a pulse neither interrupts natural recovery nor wakes Sleep")
    {
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, actor, 228001U, 1U, 0U, 60U, 0U).Succeeded());
        player->naturalRecoveryInterrupted = false;
        CHECK(pulses(tick(0U)).size() == 1U);
        CHECK_FALSE(player->naturalRecoveryInterrupted);
        CHECK(player->statusEffects.Has(ToEffectId(28001U)));
    }
}

TEST_CASE("Refresh and Regain restore MP and TP on the three second pulse", "[map][lua][status][refresh][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player);
    auto& parameters = player->character->parameters;
    parameters.hp = parameters.hpMax = 1000U;
    parameters.mpMax                 = 100U;
    parameters.mp                    = 10U;
    parameters.tp                    = 0U;
    const auto actor                 = player->ActorId();
    const auto tick                  = [&](const std::uint64_t at)
    {
        auto result = runtime.TickStatusEffectsAt(player->sessionId, at);
        REQUIRE(result.Succeeded());
        return result;
    };
    const auto apply = [&](const std::uint32_t statusId, const std::uint64_t magnitude)
    {
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, actor, statusId, 1U, magnitude, 10U, 0U).Succeeded());
        const auto* status = player->statusEffects.Get(ToEffectId(statusId - kCharacterStatusEffectIdBase));
        REQUIRE(status != nullptr);
        return status->appliedAt + 1U;
    };

    SECTION("Ballad of Magi restores MP per pulse and caps at mpMax")
    {
        const auto start = apply(223254U, 40U);
        tick(start);
        CHECK(parameters.mp == 50U);
        tick(start + 2999U);
        CHECK(parameters.mp == 50U);
        tick(start + 3000U);
        CHECK(parameters.mp == 90U);
        tick(start + 6000U);
        CHECK(parameters.mp == 100U);
        CHECK(parameters.tp == 0U);
    }

    SECTION("Paeon of War and Invigorate restore TP per pulse")
    {
        const std::uint32_t statusId = GENERATE(223255U, 223094U);
        CAPTURE(statusId);
        const auto start = apply(statusId, 100U);
        tick(start);
        CHECK(parameters.tp == 100U);
        tick(start + 1000U);
        CHECK(parameters.tp == 100U);
        tick(start + 3000U);
        CHECK(parameters.tp == 200U);
        CHECK(parameters.mp == 10U);
    }

    SECTION("removal and expiry stop the restore")
    {
        const auto start = apply(223254U, 5U);
        tick(start);
        CHECK(parameters.mp == 15U);
        REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, actor, 223254U).Succeeded());
        tick(start + 3000U);
        CHECK(parameters.mp == 15U);

        const auto second = apply(223255U, 50U);
        tick(second + 6000U);
        CHECK(parameters.tp == 50U);
        // The pulse runs before expiry, so the expiring tick still pays once.
        tick(second + 10000U);
        CHECK_FALSE(player->statusEffects.Has(ToEffectId(223255U - kCharacterStatusEffectIdBase)));
        CHECK(parameters.tp == 100U);
        tick(second + 13000U);
        CHECK(parameters.tp == 100U);
    }

    SECTION("a knocked out holder gets nothing")
    {
        const auto start    = apply(223254U, 40U);
        player->playerState = PlayerLifeState::KO;
        tick(start);
        CHECK(parameters.mp == 10U);
    }

    SECTION("a held damage over time and Refresh both apply on one pulse")
    {
        const auto start = apply(223011U, 20U);
        apply(223254U, 40U);
        tick(start);
        CHECK(player->Hp() == 980U);
        CHECK(parameters.mp == 50U);
        tick(start + 3000U);
        CHECK(player->Hp() == 960U);
        CHECK(parameters.mp == 90U);
    }
}

TEST_CASE("a restored Poison adds its modifier once and refresh and expiry pair with it", "[map][lua][status][dot][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kPoison = 223011U;
    auto                    seed    = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    seed.character->statusEffects.push_back({ kPoison, 30U, 20U, 0U, 1U, 0U });
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime                                         lua(host);
    SeededMapRuntime                                          runtime(zones, lua);
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player);
    player->character->parameters.hp = player->character->parameters.hpMax = 1000U;
    const auto actor                                                       = player->ActorId();
    const auto modifier                                                    = [&]
    {
        std::int32_t value = 0;
        for (const auto& row : player->actorModifiers)
        {
            if (row.actorId == actor && row.modifierId == 128U)
            {
                value += row.value;
            }
        }
        return value;
    };
    const auto effectId = ToEffectId(kPoison - kCharacterStatusEffectIdBase);

    const auto* status = player->statusEffects.Get(effectId);
    REQUIRE(status);
    CHECK(modifier() == 20);
    REQUIRE(runtime.TickStatusEffectsAt(player->sessionId, status->appliedAt + 1U).Succeeded());
    CHECK(player->Hp() == 980U);

    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, actor, kPoison, 1U, 20U, 30U, 0U).Succeeded());
    CHECK(modifier() == 20);
    status = player->statusEffects.Get(effectId);
    REQUIRE(status);
    REQUIRE(runtime.TickStatusEffectsAt(player->sessionId, status->appliedAt + 3001U).Succeeded());
    CHECK(player->Hp() == 960U);

    REQUIRE(runtime.TickStatusEffectsAt(player->sessionId, status->appliedAt + status->durationMs + 1U).Succeeded());
    CHECK_FALSE(player->statusEffects.Has(effectId));
    CHECK(modifier() == 0);
}

TEST_CASE("effect leaves own the gain and lose modifiers of the player stat statuses", "[map][lua][status][effects][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player);
    const auto actor    = player->ActorId();
    const auto modifier = [&](const std::uint32_t modifierId)
    {
        std::int32_t value = 0;
        for (const auto& row : player->actorModifiers)
        {
            if (row.actorId == actor && row.modifierId == modifierId)
            {
                value += row.value;
            }
        }
        return value;
    };
    const std::int32_t level = std::max<std::int32_t>(player->character->parameters.mainSkillLevel, 1);

    struct Case
    {
        std::uint32_t statusId;
        std::uint8_t  tier;
        std::uint64_t magnitude;
        std::uint32_t modifierId;
        std::int32_t  expected;
    };

    constexpr std::uint32_t    kAttack = 17U, kDefense = 18U, kAccuracy = 15U, kEvasion = 16U;
    constexpr std::uint32_t    kDamageTakenDown = 126U, kStoneskin = 129U;
    const std::array<Case, 18> cases = { {
        { 223064U, 1U, 0U, kDefense, 2 * level + 5 }, // Rampart
        { 223133U, 1U, 60U, kStoneskin, 60 },         // Stoneskin
        { 223240U, 1U, 0U, kDamageTakenDown, 25 },    // Sanguine Rite III
        { 223038U, 1U, 40U, kDefense, -40 },          // Defense Down
        { 223039U, 1U, 40U, kEvasion, 40 },           // Evasion Up
        { 223139U, 1U, 40U, kAttack, -40 },           // Attack Absorbed
        { 223140U, 1U, 40U, kDefense, -40 },          // Defense Absorbed
        { 223141U, 1U, 40U, kAccuracy, -40 },         // Accuracy Absorbed
        { 223142U, 1U, 40U, kEvasion, -40 },          // Evasion Absorbed
        { 223143U, 1U, 40U, kAttack, 40 },            // Absorb Attack
        { 223144U, 1U, 40U, kDefense, 40 },           // Absorb Defense
        { 223145U, 1U, 40U, kAccuracy, 40 },          // Absorb Accuracy
        { 223146U, 1U, 40U, kEvasion, 40 },           // Absorb Evasion
        // Magnitudes past int32 are clamped.
        { 223038U, 1U, 4294967295ULL, kDefense, -2147483647 },
        { 223146U, 1U, 4294967295ULL, kEvasion, 2147483647 },
        { 223133U, 1U, 4294967295ULL, kStoneskin, 2147483647 },
        { 223139U, 1U, 4294967295ULL, kAttack, -2147483647 },
        { 223039U, 1U, 4294967295ULL, kEvasion, 2147483647 },
    } };
    for (const Case& row : cases)
    {
        CAPTURE(row.statusId, row.tier);
        const std::int32_t baseline = modifier(row.modifierId);
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, actor, row.statusId, row.tier, row.magnitude, 30U, 0U).Succeeded());
        CHECK(modifier(row.modifierId) == baseline + row.expected);
        REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, actor, row.statusId).Succeeded());
        CHECK(modifier(row.modifierId) == baseline);
    }

    // A refresh with another tier reverses the old amount before it adds the new one.
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, actor, 223064U, 1U, 0U, 30U, 0U).Succeeded());
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, actor, 223064U, 2U, 0U, 30U, 0U).Succeeded());
    CHECK(modifier(kDefense) == 2 * level + 5);
    REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, actor, 223064U).Succeeded());
    CHECK(modifier(kDefense) == 0);

    // Expiry takes the same hook as removal.
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, actor, 223143U, 1U, 20U, 1U, 0U).Succeeded());
    CHECK(modifier(kAttack) == 20);
    static_cast<void>(runtime.TickStatusEffectsAt(player->sessionId, 9999999999999ULL));
    CHECK(modifier(kAttack) == 0);
}

TEST_CASE("restored player stat statuses keep their modifiers after relog", "[map][lua][status][effects][action-runtime]")
{
    using namespace bahamut::map;
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    seed.character->statusEffects.push_back({ 223064U, 30U, 0U, 0U, 1U, 0U });  // Rampart
    seed.character->statusEffects.push_back({ 223133U, 30U, 40U, 0U, 1U, 0U }); // Stoneskin
    seed.character->statusEffects.push_back({ 223143U, 30U, 20U, 0U, 1U, 0U }); // Absorb Attack
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime                                         lua(host);
    SeededMapRuntime                                          runtime(zones, lua);
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    for (const bool relog : { false, true })
    {
        CAPTURE(relog);
        if (relog)
        {
            REQUIRE(runtime.ProcessSessionEnd({ seed.sessionId }).Succeeded());
            REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, false }).Succeeded());
        }
        auto* player = runtime.Sessions().GetSession(seed.sessionId);
        REQUIRE(player);
        REQUIRE(player->character.has_value());
        const auto modifier = [&](const std::uint32_t modifierId)
        {
            std::int32_t value = 0;
            for (const auto& row : player->actorModifiers)
            {
                if (row.actorId == player->ActorId() && row.modifierId == modifierId)
                {
                    value += row.value;
                }
            }
            return value;
        };
        const std::int32_t level = std::max<std::int32_t>(player->character->parameters.mainSkillLevel, 1);
        CHECK(modifier(18U) == 2 * level + 5);
        CHECK(modifier(129U) == 40);
        CHECK(modifier(17U) == 20);
    }
}

TEST_CASE("a fresh login drops LOSE_ON_LOGOUT statuses and a transfer admission keeps them", "[map][status][effects][action-runtime]")
{
    using namespace bahamut::map;
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    seed.character->statusEffects.push_back({ 223005U, 30U, 0U, 0U, 1U, 0U }); // Paralysis
    seed.character->statusEffects.push_back({ 223002U, 30U, 0U, 0U, 1U, 0U }); // Haste
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime                                         lua(host);
    SeededMapRuntime                                          runtime(zones, lua);
    StatusEffectCatalog                                       catalog;
    catalog.Add(223005U, { false, 30331 }, AddPolicy::Replace, catalog_flag::kLoseOnLogout);
    catalog.Add(223002U, { false, 30331 }, AddPolicy::Replace, 0U);
    runtime.SetStatusEffectCatalog(std::move(catalog));

    const bool login = GENERATE(true, false);
    CAPTURE(login);
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, login }).Succeeded());
    const auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player);
    CHECK(player->statusEffects.Get(ToEffectId(23002U)) != nullptr);
    CHECK((player->statusEffects.Get(ToEffectId(23005U)) != nullptr) == !login);
}

TEST_CASE("a session end saves the time a timed status has left", "[map][status][effects][action-runtime]")
{
    using namespace bahamut::map;
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    seed.character->statusEffects.push_back({ 223002U, 60U, 0U, 0U, 1U, 0U }); // Haste, timed
    seed.character->statusEffects.push_back({ 223005U, 0U, 0U, 0U, 1U, 0U });  // Paralysis, permanent
    seed.character->statusEffects.push_back({ 223003U, 30U, 0U, 0U, 1U, 0U }); // timed, already elapsed
    constexpr auto medicated = static_cast<std::uint32_t>(bahamut::StatusEffect::Medicated);
    seed.character->statusEffects.push_back({ medicated, 60U, 0U, 0U, 1U, 0U }); // timed, like any other
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime                                         lua(host);
    SeededMapRuntime                                          runtime(zones, lua);

    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, false }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player);
    const auto backdate = [&](const std::uint32_t effectId, const std::uint64_t elapsedMs)
    {
        StatusEffect effect = *player->statusEffects.Get(ToEffectId(effectId));
        effect.appliedAt -= elapsedMs;
        player->statusEffects.Add(effect);
    };
    backdate(23002U, 45000U);
    backdate(23003U, 40000U);
    backdate(medicated - kCharacterStatusEffectIdBase, 45000U);

    const auto ended = runtime.ProcessSessionEnd({ seed.sessionId });
    REQUIRE(ended.Succeeded());
    const auto event = std::ranges::find_if(ended.events, [](const auto& candidate)
                                            {
                                                return candidate.action == MapSessionAction::SendSessionEndConfirm &&
                                                       candidate.persistenceCharacter.has_value();
                                            });
    REQUIRE(event != ended.events.end());
    const auto durationOf = [&](const std::uint32_t statusId) -> std::optional<std::uint32_t>
    {
        for (const auto& row : event->persistenceCharacter->statusEffects)
        {
            if (row.statusId == statusId)
            {
                return row.duration;
            }
        }
        return std::nullopt;
    };
    // The save reads the clock after the back-dating, so a slow run rounds lower.
    CHECK((durationOf(223002U) <= 15U && durationOf(223002U) >= 5U));
    CHECK((durationOf(medicated) <= 15U && durationOf(medicated) >= 5U));
    CHECK(durationOf(223005U) == 0U);
    CHECK(durationOf(223003U) == 1U);
}

TEST_CASE("a duration update is in seconds and a refresh keeps it", "[map][status][effects][action-runtime]")
{
    using namespace bahamut::map;
    auto seed = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    seed.character->statusEffects.push_back({ 223002U, 60U, 0U, 0U, 1U, 0U });
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime                                         lua(host);
    SeededMapRuntime                                          runtime(zones, lua);

    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, false }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player);
    REQUIRE(runtime.UpdateActorStatusEffect(player->sessionId, player->ActorId(), 223002U, MapLuaStatusUpdateField::Duration, 90U).Succeeded());
    const auto* effect = player->statusEffects.Get(ToEffectId(23002U));
    REQUIRE(effect != nullptr);
    CHECK(effect->durationMs == 90000U);
    CHECK(player->character->statusEffects.front().duration == 90U);

    StatusEffect aged = *effect;
    aged.appliedAt -= 50000U;
    player->statusEffects.Add(aged);
    REQUIRE(runtime.UpdateActorStatusEffect(player->sessionId, player->ActorId(), 223002U, MapLuaStatusUpdateField::RefreshTime, 0U).Succeeded());
    effect = player->statusEffects.Get(ToEffectId(23002U));
    REQUIRE(effect != nullptr);
    CHECK(effect->durationMs == 90000U);
    CHECK(effect->appliedAt > aged.appliedAt + 40000U);
}

TEST_CASE("replacing a modifier status with a non-replace-hook status leaves modifiers alone", "[map][lua][status][effects][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player);
    const auto actor    = player->ActorId();
    const auto snapshot = [&]()
    {
        std::map<std::uint32_t, std::int32_t> values;
        for (const auto& row : player->actorModifiers)
        {
            if (row.actorId == actor)
            {
                values[row.modifierId] += row.value;
            }
        }
        for (auto it = values.begin(); it != values.end();)
        {
            it = it->second == 0 ? values.erase(it) : std::next(it);
        }
        return values;
    };
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, actor, 223068U, 1U, 0U, 30U, 0U).Succeeded());
    const auto afterAdd = snapshot();
    REQUIRE(runtime.ReplaceActorStatusEffect(player->sessionId, actor, 223068U, 223236U, 1U, 0U, 30U).Succeeded());
    CHECK(snapshot() == afterAdd);
}

namespace
{

// Captures error logs for the scope; the text is read after the logger drains.
class StatusHookLogCapture
{
public:
    explicit StatusHookLogCapture(std::string& output)
    : output_(output)
    {
        bahamut::common::LogSettings settings;
        bahamut::common::SetActiveLogSettings(settings);
        std::error_code       errorCode;
        std::filesystem::path logDir = std::filesystem::temp_directory_path() / "bahamut_status_hook_tests";
        std::filesystem::create_directories(logDir, errorCode);
        bahamut::common::InitializeLog("statushooklogcapture", (logDir / "status-hook-tests.log").string());
        bahamut::common::SetPattern(bahamut::common::ActiveLogSettings().pattern);
        capture_.emplace();
    }

    ~StatusHookLogCapture()
    {
        bahamut::common::ShutdownLog();
        output_ = capture_->Text();
        capture_.reset();
        bahamut::common::SetActiveLogSettings(bahamut::common::LogSettings{});
    }

    StatusHookLogCapture(const StatusHookLogCapture&)            = delete;
    StatusHookLogCapture& operator=(const StatusHookLogCapture&) = delete;

private:
    std::string&                             output_;
    std::optional<bahamut::test::LogCapture> capture_;
};

} // namespace

TEST_CASE("a failing gain hook is logged and its loss hook is skipped", "[map][lua][status][effects][action-runtime]")
{
    using namespace bahamut::map;
    std::string log;
    {
        StatusHookLogCapture capture(log);
        RealLuaActionRuntime application;
        auto& [seed, dbInterface, zones, host, lua, runtime] = application;
        REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
        auto* player = runtime.Sessions().GetSession(seed.sessionId);
        REQUIRE(player);
        const auto actor    = player->ActorId();
        const auto modifier = [&](const std::uint32_t modifierId)
        {
            std::int32_t value = 0;
            for (const auto& row : player->actorModifiers)
            {
                if (row.actorId == actor && row.modifierId == modifierId)
                {
                    value += row.value;
                }
            }
            return value;
        };
        constexpr std::uint32_t kRegenDown = 128U;
        // Poison is unclamped, so a magnitude past int32 makes addMod fail.
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, actor, 223011U, 1U, 4294967295ULL, 30U, 0U).Succeeded());
        CHECK(modifier(kRegenDown) == 0);
        REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, actor, 223011U).Succeeded());
        CHECK(modifier(kRegenDown) == 0);
    }
    CHECK(log.find("status effect hook failed") != std::string::npos);
}

TEST_CASE("a failing loss hook reverts the recorded gain modifiers", "[map][lua][status][effects][action-runtime]")
{
    using namespace bahamut::map;
    std::string log;
    {
        StatusHookLogCapture capture(log);
        RealLuaActionRuntime application;
        auto& [seed, dbInterface, zones, host, lua, runtime] = application;
        REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
        auto* player = runtime.Sessions().GetSession(seed.sessionId);
        REQUIRE(player);
        const auto actor    = player->ActorId();
        const auto modifier = [&](const std::uint32_t modifierId)
        {
            std::int32_t value = 0;
            for (const auto& row : player->actorModifiers)
            {
                if (row.actorId == actor && row.modifierId == modifierId)
                {
                    value += row.value;
                }
            }
            return value;
        };
        constexpr std::uint32_t kRegenDown = 128U;
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, actor, 223011U, 1U, 20U, 30U, 0U).Succeeded());
        CHECK(modifier(kRegenDown) == 20);
        // The loss hook reads an over-range magnitude and fails.
        REQUIRE(player->statusEffects.UpdateMagnitude(ToEffectId(23011U), 4294967295ULL));
        REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, actor, 223011U).Succeeded());
        CHECK(modifier(kRegenDown) == 0);
    }
    CHECK(log.find("status effect hook failed") != std::string::npos);
}

TEST_CASE("real Absorb ATK applies matching player and mob modifiers", "[map][lua][spells][status][effects][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    PrepareSpellCaster(runtime, *player);
    constexpr std::uint16_t kAbsorbAtk = 28645U;
    auto&                   character  = *player->character;
    character.acquiredCommands         = { kAbsorbAtk };
    character.hotbar.entries           = { { 0U, kAbsorbAtk, 0U } };
    player->actorModifiers.clear();
    const auto login = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());

    constexpr std::uint32_t kMobId = 0x40001001U;
    auto&                   mob    = runtime.Mobs().GetOrCreate(kMobId);
    mob.zoneId                     = player->zoneId;
    mob.actorId                    = kMobId;
    mob.hp = mob.hpMax = 50000U;
    mob.level          = 50U;
    mob.magicEvasion   = 0U;
    mob.position       = { 5.0, 0.0, 0.0, 0.0 };
    mob.homePosition   = mob.position;
    mob.isHostile      = true;
    mob.currentAIState = MobAIState::Engaged;
    sol::state_view state(host.RawState());
    state.script("math.random = function() return 0.5 end");

    constexpr std::uint32_t kAttack        = 17U;
    const auto              casterModifier = [&]()
    {
        std::int32_t value = 0;
        for (const auto& row : player->actorModifiers)
        {
            if (row.actorId == player->ActorId() && row.modifierId == kAttack)
            {
                value += row.value;
            }
        }
        return value;
    };
    const auto mobModifier = [&]()
    {
        const auto it = mob.mobModifiers.find(kAttack);
        return it == mob.mobModifiers.end() ? 0 : it->second;
    };
    BattleCommandSpec absorbSpec;
    absorbSpec.commandType = BattleCommandType::Magic;
    absorbSpec.scriptName  = "actions/spells/absorb_atk";
    absorbSpec.range       = 20U;
    REQUIRE(runtime.BattleCommands().Register(kAbsorbAtk, absorbSpec));
    REQUIRE(runtime.CastBattleCommand(player->sessionId, kAbsorbAtk, kMobId, 0U).Succeeded());
    const auto done = runtime.TickBattleCommandsAt(player->sessionId, 2600U);
    REQUIRE(done.Succeeded());
    CHECK(casterModifier() == 20);
    CHECK(mobModifier() == -20);

    // The caster half returns to baseline on expiry.
    static_cast<void>(runtime.TickStatusEffectsAt(player->sessionId, 9999999999999ULL));
    CHECK(casterModifier() == 0);
}

// A player keeps the catalog behavior of the spells hostile mobs cast at their
// foe: the row's target, the generic path and the row's potency.
TEST_CASE("player casts of hostile mob list spells keep the catalog behavior", "[map][lua][spells][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    PrepareSpellCaster(runtime, *player);
    constexpr std::uint16_t kAbsorbAtk = 28645U;
    constexpr std::uint16_t kBind      = 28634U;
    constexpr std::uint16_t kFireII    = 28933U;
    auto&                   character  = *player->character;
    character.acquiredCommands         = { kAbsorbAtk, kBind, kFireII };
    character.hotbar.entries           = { { 0U, kAbsorbAtk, 0U }, { 1U, kBind, 0U }, { 2U, kFireII, 0U } };
    const auto login                   = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());

    constexpr std::uint32_t kMobId = 0x40001001U;
    auto&                   mob    = runtime.Mobs().GetOrCreate(kMobId);
    mob.zoneId                     = player->zoneId;
    mob.actorId                    = kMobId;
    mob.hp = mob.hpMax = 50000U;
    mob.level          = 50U;
    mob.magicEvasion   = 0U;
    mob.position       = { 5.0, 0.0, 0.0, 0.0 };
    mob.homePosition   = mob.position;
    mob.isHostile      = true;
    mob.currentAIState = MobAIState::Engaged;

    const auto bindSpec = runtime.BattleCommands().Lookup(kBind);
    const auto fireSpec = runtime.BattleCommands().Lookup(kFireII);
    REQUIRE(bindSpec.has_value());
    REQUIRE(fireSpec.has_value());
    CHECK(bindSpec->scriptName.empty());
    CHECK(fireSpec->scriptName.empty());
    CHECK(fireSpec->basePotency == 100U);
    CHECK(runtime.BattleCommands().Lookup(kAbsorbAtk)->scriptName == "actions/spells/absorb_atk");
    // Burn II, Frost II, Shock II and Scourge II keep the shared row for players.
    for (const std::uint32_t mobLeafId : { 28963U, 28967U, 28979U, 28593U })
    {
        CAPTURE(mobLeafId);
        const auto shared = runtime.BattleCommands().Lookup(mobLeafId);
        REQUIRE(shared.has_value());
        CHECK(shared->scriptName.empty());
        CHECK(shared->basePotency == 100U);
        CHECK(shared->statusId == 0U);
    }

    SECTION("Absorb ATK and Fire II resolve on the caster without a locked target")
    {
        const auto commandId = GENERATE_COPY(kAbsorbAtk, kFireII);
        CAPTURE(commandId);
        const auto cast = runtime.CastBattleCommand(player->sessionId, commandId, 0U, 0U);
        REQUIRE(cast.Succeeded());
        CHECK(cast.targetActorId == player->ActorId());
    }
    SECTION("Bind lands generic damage on its hostile target")
    {
        REQUIRE(runtime.CastBattleCommand(player->sessionId, kBind, kMobId, 0U).Succeeded());
        REQUIRE(runtime.TickBattleCommandsAt(player->sessionId, bindSpec->castTimeMs + 2600U).Succeeded());
        CHECK(mob.hp < 50000U);
    }
}

TEST_CASE("status overwrite compares duration as well as magnitude", "[map][lua][status][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player);
    const auto actor  = player->ActorId();
    const auto policy = GENERATE(AddPolicy::ReplaceIfNotWeaker, AddPolicy::ReplaceIfStronger);
    CAPTURE(static_cast<int>(policy));
    StatusEffectCatalog catalog;
    catalog.Add(223007U, StatusEffectLossText{}, policy);
    runtime.SetStatusEffectCatalog(std::move(catalog));
    const auto held = [&]() -> const StatusEffect&
    {
        const auto* effect = player->statusEffects.Get(ToEffectId(23007U));
        REQUIRE(effect != nullptr);
        return *effect;
    };
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, actor, 223007U, 1U, 10U, 30U, 0U).Succeeded());
    // Weaker and shorter loses.
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, actor, 223007U, 1U, 5U, 20U, 0U).Succeeded());
    CHECK(held().magnitude == 10U);
    CHECK(held().durationMs == 30000U);
    // Weaker but longer wins.
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, actor, 223007U, 1U, 5U, 60U, 0U).Succeeded());
    CHECK(held().magnitude == 5U);
    CHECK(held().durationMs == 60000U);
    // Stronger but shorter wins.
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, actor, 223007U, 1U, 20U, 10U, 0U).Succeeded());
    CHECK(held().magnitude == 20U);
    CHECK(held().durationMs == 10000U);
    // The stored row follows the live instance.
    const auto row = std::find_if(player->character->statusEffects.begin(), player->character->statusEffects.end(), [](const auto& value)
                                  {
                                      return value.statusId == 223007U;
                                  });
    REQUIRE(row != player->character->statusEffects.end());
    CHECK(row->magnitude == 20U);
    CHECK(row->duration == 10U);
}

namespace
{

// A real-Lua player swinging at one mob with every random draw fixed at 0.5,
// so equal rolls give equal hits and a landed hit is never a crit by chance.
class RealAutoSwing
{
public:
    RealAutoSwing(const std::uint16_t classId, const std::uint16_t job, const std::uint32_t weaponDelayMs = 0U)
    : lua_(host_, {}, {}, WeaponItems(weaponDelayMs))
    {
        using namespace bahamut::map;
        REQUIRE(runtime_.ProcessSessionBegin({ seed_.sessionId, true }).Succeeded());
        player_ = runtime_.Sessions().GetSession(seed_.sessionId);
        REQUIRE(player_ != nullptr);
        REQUIRE(player_->character.has_value());
        auto& character                     = *player_->character;
        character.parameters.mainSkill      = bahamut::ClassIdFromValue(static_cast<std::uint8_t>(classId));
        character.parameters.mainSkillLevel = 50U;
        REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassIdFromValue(static_cast<std::uint8_t>(classId)), 50U));
        character.currentJob    = bahamut::ClassIdFromValue(job);
        character.parameters.hp = character.parameters.hpMax = 1000U;
        character.parameters.mp = character.parameters.mpMax = 1000U;
        character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
        character.position                                   = {};
        character.statusEffects.clear();
        player_->statusEffects.RemoveAll();
        if (weaponDelayMs != 0U)
        {
            CharacterItemPackage normal;
            normal.packageId = kCharacterItemPackageNormal;
            normal.items.push_back({ 1U, 4020001U, 1U, 1U });
            character.itemPackages            = { normal };
            character.activeEquipment.entries = { { 0U, 1U, 4020001U } };
        }
        player_->accuracy = 1000U;
        const auto login  = PlanLoginZoneIn(*player_, zones_);
        REQUIRE(login.Succeeded());
        REQUIRE(runtime_.Players().AddOrMovePlayer(*player_, login).Succeeded());
        mob_         = &runtime_.Mobs().GetOrCreate(kMobId);
        mob_->zoneId = player_->zoneId;
        mob_->hp = mob_->hpMax       = 100000U;
        mob_->level                  = 50U;
        mob_->isHostile              = true;
        mob_->position               = { 2.0, 0.0, 0.0, 0.0 };
        mob_->homePosition           = mob_->position;
        player_->isAutoAttackEnabled = true;
        player_->attackTarget        = kMobId;
        sol::state_view state(host_.RawState());
        state.script("math.random = function() return 0.5 end");
    }

    // HP the mob loses to one auto-attack tick.
    std::uint32_t Swing()
    {
        const std::uint32_t before = mob_->hp;
        clock_ += 10000U;
        REQUIRE(runtime_.TickBattleCommandsAt(player_->sessionId, clock_).Succeeded());
        return before - mob_->hp;
    }

    [[nodiscard]] std::int32_t Modifier(const std::uint32_t modifierId) const
    {
        std::int32_t value = 0;
        for (const auto& row : player_->actorModifiers)
        {
            if (row.actorId == player_->ActorId() && row.modifierId == modifierId)
            {
                value += row.value;
            }
        }
        return value;
    }

    static constexpr std::uint32_t kMobId = 0x40001001U;

    bahamut::map::MapRuntime& Runtime()
    {
        return runtime_;
    }

    bahamut::map::MapSession& Player()
    {
        return *player_;
    }

    bahamut::map::ZoneRegistry& Zones()
    {
        return zones_;
    }

    bahamut::lua::LuaHost& Host()
    {
        return host_;
    }

    bahamut::map::MobState& Mob()
    {
        return *mob_;
    }

    [[nodiscard]] std::uint64_t Clock() const
    {
        return clock_;
    }

    // One tick ten seconds after the last one, keeping the whole result.
    bahamut::map::MapBattleCommandTickResult Tick()
    {
        clock_ += 10000U;
        auto result = runtime_.TickBattleCommandsAt(player_->sessionId, clock_);
        REQUIRE(result.Succeeded());
        return result;
    }

private:
    [[nodiscard]] static std::vector<bahamut::map::MapLuaItemEntry> WeaponItems(const std::uint32_t delay)
    {
        if (delay == 0U)
        {
            return {};
        }
        bahamut::map::MapLuaItemEntry item;
        item.itemId            = 4020001U;
        item.damageIntervalMs  = delay;
        item.weaponDamagePower = 8U;
        return { item };
    }

    [[nodiscard]] static bahamut::map::CharacterCore& Cleared(bahamut::map::MapSession& session)
    {
        session.character->statusEffects.clear();
        return *session.character;
    }

    bahamut::map::MapSession                                  seed_ = luaFixtures::MakeSession();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface_{ Cleared(seed_) };
    bahamut::map::ZoneRegistry                                zones_ = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host_{ luaFixtures::ProjectScriptsRoot() };
    bahamut::map::LuaHostMapRuntime                           lua_;
    bahamut::map::SeededMapRuntime                            runtime_{ zones_, lua_ };
    bahamut::map::MapSession*                                 player_ = nullptr;
    bahamut::map::MobState*                                   mob_    = nullptr;
    std::uint64_t                                             clock_  = 0U;
};

} // namespace

TEST_CASE("real Spinning Heel adds one auto-attack hit and Hundred Fists removes it", "[map][lua][effects][autoattack][action-runtime]")
{
    using namespace bahamut::map;
    RealAutoSwing           swing(2U, 15U, 2900U);
    auto&                   runtime   = swing.Runtime();
    auto&                   player    = swing.Player();
    constexpr std::uint32_t kHitCount = 119U;

    const std::uint32_t oneHit = swing.Swing();
    REQUIRE(oneHit > 0U);
    CHECK(swing.Modifier(kHitCount) == 0);

    REQUIRE(runtime.AddActorStatusEffect(player.sessionId, player.ActorId(), 223245U, 1U, 0U, 20U, 0U).Succeeded());
    CHECK(swing.Modifier(kHitCount) == 1);
    CHECK(swing.Swing() == 2U * oneHit);

    REQUIRE(runtime.RemoveActorStatusEffect(player.sessionId, player.ActorId(), 223245U).Succeeded());
    CHECK(swing.Modifier(kHitCount) == 0);
    CHECK(swing.Swing() == oneHit);

    // Hundred Fists clears the kick through the production ability.
    REQUIRE(runtime.AddActorStatusEffect(player.sessionId, player.ActorId(), 223245U, 1U, 0U, 20U, 0U).Succeeded());
    REQUIRE(swing.Modifier(kHitCount) == 1);
    player.character->acquiredCommands = { 27106U };
    player.character->hotbar.classId   = bahamut::ClassId::Pug;
    player.character->hotbar.entries   = { { 0U, 27106U, 0U } };
    runtime.Commands()                 = LoadCommandAcquisition();
    for (const auto& ability : LoadAbilitiesList())
    {
        REQUIRE(runtime.BattleCommands().Register(ability.id, ability.battle));
    }
    player.activeBattleCommand.Cancel(1000000U);
    const auto started = runtime.ProcessCommandRequest(player.sessionId, 27106U, player.ActorId(), 1000000U);
    INFO(ToString(started.error));
    REQUIRE(started.Succeeded());
    REQUIRE(runtime.TickBattleCommandsAt(player.sessionId, 1010000U).Succeeded());
    CHECK(player.statusEffects.Get(ToEffectId(23244U)) != nullptr);
    CHECK(player.statusEffects.Get(ToEffectId(23245U)) == nullptr);
    CHECK(swing.Modifier(kHitCount) == 0);

    CHECK(swing.Modifier(59U) == -957);
    const auto* hundredFists = player.statusEffects.Get(ToEffectId(23244U));
    REQUIRE(hundredFists != nullptr);
    CHECK(hundredFists->magnitude == 957U);

    player.battleCommandReadyAt.erase(27106U);
    player.activeBattleCommand.Cancel(1020000U);
    REQUIRE(runtime.ProcessCommandRequest(player.sessionId, 27106U, player.ActorId(), 1020000U).Succeeded());
    REQUIRE(runtime.TickBattleCommandsAt(player.sessionId, 1030000U).Succeeded());
    hundredFists = player.statusEffects.Get(ToEffectId(23244U));
    REQUIRE(hundredFists != nullptr);
    CHECK(hundredFists->magnitude == 957U);
    CHECK(swing.Modifier(59U) == -957);

    player.activeBattleCommand.MarkAttacked(2000000U);
    REQUIRE(runtime.TickBattleCommandsAt(player.sessionId, 2001942U).Succeeded());
    CHECK(player.activeBattleCommand.LastAttackAt() == 2000000U);
    REQUIRE(runtime.TickBattleCommandsAt(player.sessionId, 2001943U).Succeeded());
    CHECK(player.activeBattleCommand.LastAttackAt() == 2001943U);
    REQUIRE(runtime.AddActorStatusEffect(player.sessionId, player.ActorId(), 223003U, 1U, 25U, 60U, 0U).Succeeded());
    REQUIRE(runtime.TickBattleCommandsAt(player.sessionId, 2004370U).Succeeded());
    CHECK(player.activeBattleCommand.LastAttackAt() == 2001943U);
    REQUIRE(runtime.TickBattleCommandsAt(player.sessionId, 2004371U).Succeeded());
    CHECK(player.activeBattleCommand.LastAttackAt() == 2004371U);
    REQUIRE(runtime.RemoveActorStatusEffect(player.sessionId, player.ActorId(), 223003U).Succeeded());
    REQUIRE(runtime.RemoveActorStatusEffect(player.sessionId, player.ActorId(), 223244U).Succeeded());
    CHECK(swing.Modifier(59U) == 0);
    REQUIRE(runtime.TickBattleCommandsAt(player.sessionId, 2007270U).Succeeded());
    CHECK(player.activeBattleCommand.LastAttackAt() == 2004371U);
    REQUIRE(runtime.TickBattleCommandsAt(player.sessionId, 2007271U).Succeeded());
    CHECK(player.activeBattleCommand.LastAttackAt() == 2007271U);
}

TEST_CASE("real Mighty Strikes forces a Marauder auto-attack crit", "[map][lua][effects][autoattack][action-runtime]")
{
    using namespace bahamut::map;
    RealAutoSwing swing(4U, 0U);
    auto&         runtime = swing.Runtime();
    auto&         player  = swing.Player();

    REQUIRE(RecalculatePlayerParameters(*player.character));
    CopyPlayerParametersToBattleEntity(player.character->parameters, player);
    player.accuracy           = 1000U;
    const std::uint32_t plain = swing.Swing();
    REQUIRE(plain == 11U);
    REQUIRE(runtime.AddActorStatusEffect(player.sessionId, player.ActorId(), 223252U, 1U, 0U, 15U, 0U).Succeeded());
    CHECK(swing.Swing() == 13U);
}

TEST_CASE("a TP-quoted ability with a missing script or hook fails instead of skipping", "[map][lua][abilities][resources][action-runtime]")
{
    using namespace bahamut::map;
    auto                       session = luaFixtures::MakeSession();
    bahamut::lua::LuaHost      host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime          lua(host);
    BattleCommandRequest       request;
    BattleCommandDispatchStats stats;
    request.sourceActorId = session.ActorId();
    request.targetActorId = session.ActorId();
    request.commandType   = BattleCommandType::Ability;
    request.commandId     = 27262U;
    request.scriptName    = "actions/abilities/missing_tp_quote_fixture";
    // Without a quote a missing leaf is optional and nothing is charged.
    const auto optional = lua.FireBattleCommand(session, 23001U, "sea0Field01", request, stats);
    CHECK_FALSE(optional.executed);
    CHECK(optional.error == MapLuaRuntimeError::None);
    request.nominalTpQuote = 250U;
    const auto quoted      = lua.FireBattleCommand(session, 23001U, "sea0Field01", request, stats);
    CHECK_FALSE(quoted.executed);
    CHECK(quoted.error == MapLuaRuntimeError::HookFailed);
    // An effect leaf loads but has no onBattleCommand.
    request.scriptName  = "effects/aero";
    const auto hookless = lua.FireBattleCommand(session, 23001U, "sea0Field01", request, stats);
    CHECK_FALSE(hookless.executed);
    CHECK(hookless.error == MapLuaRuntimeError::HookFailed);
}

TEST_CASE("real spell dispatch applies status chance damage and heal critical formulas", "[map][lua][magic][action-runtime]")
{
    using namespace bahamut::map;
    auto session                                 = luaFixtures::MakeSession();
    session.character->parameters.mainSkill      = bahamut::ClassId::Cnj;
    session.character->parameters.mainSkillLevel = 50U;
    bahamut::lua::LuaHost      host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime          lua(host);
    sol::state_view            state(host.RawState());
    BattleCommandRequest       request;
    BattleCommandDispatchStats stats;
    request.sourceActorId     = session.ActorId();
    request.commandType       = BattleCommandType::Magic;
    stats.sourceLevel         = 50U;
    stats.targetLevel         = 50U;
    stats.sourceClassId       = 23U;
    stats.sourceIntelligence  = 205U;
    stats.sourceMind          = 249U;
    stats.sourceMagicAccuracy = 1000U;

    const auto dispatch = [&]()
    {
        auto result = lua.FireBattleCommand(session, 23001U, "sea0Field01", request, stats);
        REQUIRE(result.Succeeded());
        REQUIRE(result.executed);
        return result;
    };
    const auto resultRow = [&](const MapLuaRuntimeStatus& result)
    {
        const auto row = std::find_if(result.runtimeActions.begin(), result.runtimeActions.end(), [](const auto& action)
                                      {
                                          return action.kind == MapLuaRuntimeActionKind::PushActionResult;
                                      });
        REQUIRE(row != result.runtimeActions.end());
        return *row;
    };

    SECTION("pure Sleep rejects a roll above its cap")
    {
        request.commandId         = 27306U;
        request.scriptName        = "actions/spells/sleep";
        request.targetActorId     = 0x40001001U;
        stats.skillStatusId       = 228001U;
        stats.skillStatusChance   = 0.9F;
        stats.skillStatusDuration = 30U;
        state.script("math.random = function() return 0.8 end");
        const auto result = dispatch();
        CHECK(std::none_of(result.runtimeActions.begin(), result.runtimeActions.end(), [](const auto& action)
                           {
                               return action.kind == MapLuaRuntimeActionKind::StatusEffectAdd;
                           }));
    }

    SECTION("Stone applies its scale and percentage resistance")
    {
        request.commandId      = 27355U;
        request.scriptName     = "actions/spells/stone";
        request.targetActorId  = 0x40001001U;
        stats.skillBasePotency = 950U;
        state.script("math.random = function() return 0.5 end");
        // Expected CNJ ratio 1: 237.4736 * 0.95 * 1.1 = 248.159912.
        CHECK(resultRow(dispatch()).actionAmount == 248U);
        stats.targetMagicResistance = 20U;
        CHECK(resultRow(dispatch()).actionAmount == 199U); // round(248.159912 * 0.8).
    }

    SECTION("Cleric Stance scales derived attack potency before final spell damage")
    {
        StatusEffect stance;
        stance.id = ToEffectId(23227U);
        session.statusEffects.Add(stance);
        request.commandId      = 27355U;
        request.scriptName     = "actions/spells/stone";
        request.targetActorId  = 0x40001001U;
        stats.skillBasePotency = 950U;
        state.script("math.random = function() return 0.5 end");
        // The AMP ratio rises to 1.2, blended with the unchanged stat ratio 1.
        CHECK(resultRow(dispatch()).actionAmount == 327U); // floor(round(248.159912 * 1.1) * 1.2).
    }

    SECTION("Cleric Stance reads projected healing potency on every dispatch")
    {
        StatusEffect stance;
        stance.id = ToEffectId(23227U);
        session.statusEffects.Add(stance);
        session.character->parameters.healingMagicPotency = 100U;
        session.character->parameters.mind                = 0U;
        session.character->parameters.vitality            = 0U;
        request.targetActorId                             = session.ActorId();
        request.commandId                                 = 27346U;
        request.scriptName                                = "actions/spells/cure";
        stats.skillBasePotency                            = 1000U;
        stats.sourceHealingMagicPotency                   = 100U;
        state.script("math.random = function() return 0.5 end");
        CHECK(resultRow(dispatch()).actionAmount == 73U); // floor(1.15 * 100 * 0.8 * 0.8).
        stats.sourceHealingMagicPotency = 200U;
        CHECK(resultRow(dispatch()).actionAmount == 147U);
        CHECK(session.character->parameters.healingMagicPotency == 100U);
        REQUIRE(session.statusEffects.Remove(ToEffectId(23227U)));
        CHECK(resultRow(dispatch()).actionAmount == 115U);
    }

    SECTION("Cure and Cura emit critical heal flags")
    {
        session.character->parameters.mainSkill           = bahamut::ClassId::Gla;
        session.character->parameters.healingMagicPotency = 100U;
        session.character->parameters.mind                = 0U;
        session.character->parameters.vitality            = 0U;
        request.targetActorId                             = session.ActorId();
        request.commandId                                 = 27346U;
        request.scriptName                                = "actions/spells/cure";
        stats.skillBasePotency                            = 1000U;
        state.script("math.random = function() return 0 end");
        auto row = resultRow(dispatch());
        CHECK(row.actionAmount == 133U); // floor(1.10 * 100 * 1.21).
        CHECK(row.actionWasCrit);
        request.commandId      = 27347U;
        request.scriptName     = "actions/spells/cura";
        stats.skillBasePotency = 2000U;
        row                    = resultRow(dispatch());
        CHECK(row.actionAmount == 266U);
        CHECK(row.actionWasCrit);
    }

    SECTION("Curaga shares one varied critical pool across dispatches")
    {
        session.character->parameters.mainSkill           = bahamut::ClassId::Gla;
        session.character->parameters.healingMagicPotency = 1000U;
        session.character->parameters.mind                = 0U;
        session.character->parameters.vitality            = 0U;
        request.targetActorId                             = session.ActorId();
        request.commandId                                 = 27348U;
        request.scriptName                                = "actions/spells/curaga";
        request.queuedAt                                  = 30000U;
        stats.skillBasePotency                            = 3400U;
        stats.aoeTargetHp                                 = { 1000U, 1000U };
        stats.aoeTargetMaxHp                              = { 10000U, 10000U };
        state.script("math.random = function() error('Curaga must use its cast roll') end");
        for (const std::uint16_t index : std::array<std::uint16_t, 2>{ 1U, 2U })
        {
            stats.aoeTargetIndex = index;
            const auto row       = resultRow(dispatch());
            CHECK(row.actionAmount == 2329U); // floor(floor(3740 * 1.0295396) * 1.21) / 2.
            CHECK(row.actionWasCrit);
        }
        request.queuedAt = 0U;
        const auto row   = resultRow(dispatch());
        CHECK(row.actionAmount == 1816U); // floor(3740 * 0.9711311) / 2.
        CHECK_FALSE(row.actionWasCrit);
    }
}

TEST_CASE("real positional weaponskills multiply potency by 1.2", "[map][lua][weaponskill][action-runtime]")
{
    using namespace bahamut::map;
    auto                  session = luaFixtures::MakeSession();
    bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime     lua(host);
    sol::state_view       state(host.RawState());
    state.script("math.random = function() return 0.5 end");
    BattleCommandRequest request;
    request.sourceActorId = session.ActorId();
    request.targetActorId = 0x40001001U;
    request.commandType   = BattleCommandType::WeaponSkill;
    BattleCommandDispatchStats stats;
    stats.sourceAccuracy   = 1000U;
    stats.skillBasePotency = 100U;
    stats.skillActionType  = 1U;
    for (const bool brutalSwing : std::array{ false, true })
    {
        request.commandId        = brutalSwing ? 27193U : 27150U;
        request.scriptName       = brutalSwing ? "actions/weaponskills/brutal_swing" : "actions/weaponskills/fast_blade";
        stats.skillPositionBonus = static_cast<std::uint8_t>(brutalSwing ? 10U : 1U);
        for (const bool positional : std::array{ false, true })
        {
            stats.hitDirection = static_cast<std::uint8_t>(positional ? (brutalSwing ? 2U : 1U) : 4U);
            const auto result  = lua.FireBattleCommand(session, 23001U, "sea0Field01", request, stats);
            REQUIRE(result.Succeeded());
            REQUIRE(result.executed);
            const auto row = std::find_if(result.runtimeActions.begin(), result.runtimeActions.end(), [](const auto& action)
                                          {
                                              return action.kind == MapLuaRuntimeActionKind::PushActionResult;
                                          });
            REQUIRE(row != result.runtimeActions.end());
            CHECK(row->actionAmount == (positional ? 120U : 100U));
        }
    }
}

TEST_CASE("real spell completion carries ailment resistance and attack potency", "[map][lua][magic][dispatch][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player);
    PrepareSpellCaster(runtime, *player);
    player->actorModifiers.clear();
    player->character->parameters.attackMagicPotencyBonus = 101U;
    player->attackMagicPotencyBonus                       = 101U;
    player->magicAccuracy                                 = 302U;
    const auto plan                                       = PlanLoginZoneIn(*player, zones);
    REQUIRE(plan.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, plan).Succeeded());
    constexpr std::uint32_t mobId = 0x40001001U;
    auto&                   mob   = runtime.Mobs().GetOrCreate(mobId);
    mob.zoneId                    = player->zoneId;
    mob.hp = mob.hpMax = 10000U;
    mob.level          = 50U;
    mob.magicEvasion   = 0U;
    mob.position       = { 15.0, 0.0, 0.0, 0.0 };
    mob.homePosition   = mob.position;
    mob.isHostile      = true;
    sol::state_view state(host.RawState());
    state.script("math.random = function() return 0.4 end");
    const auto complete = [&](const std::uint16_t id, const std::uint64_t now, const std::uint32_t targetId = 0U)
    {
        player->activeBattleCommand.Cancel(now);
        player->battleCommandReadyAt.erase(id);
        REQUIRE(runtime.CastBattleCommand(player->sessionId, id, targetId == 0U ? mobId : targetId, now).Succeeded());
        const auto spec = runtime.BattleCommands().Lookup(id);
        REQUIRE(spec);
        const auto result = runtime.TickBattleCommandsAt(player->sessionId, now + spec->castTimeMs + 1000U);
        REQUIRE(result.Succeeded());
        REQUIRE(result.finalized);
        return ReadCommandResultRows(result.clientSends);
    };

    SECTION("NPC Sleep resistance changes the landing decision")
    {
        const bool resistant = GENERATE(false, true);
        auto       spec      = runtime.BattleCommands().Lookup(27306U);
        REQUIRE(spec);
        spec->statusChance = 0.5F;
        REQUIRE(runtime.BattleCommands().Register(27306U, *spec));
        mob.mobModifiers[80U] = resistant ? 100 : 0;
        REQUIRE(host.LoadScriptCached("actions/spells/sleep").Succeeded());
        state.script(R"(
            local script = bahamut.scriptCache._byScriptPath['actions/spells/sleep']
            local original = script.onBattleCommand
            script.onBattleCommand = function(source, target, command)
                targetHasNoGetMod = target.getMod == nil
                dispatchedSleepResistance = command.targetAilmentResistance[8]
                return original(source, target, command)
            end
        )");
        static_cast<void>(complete(27306U, 10000U));
        CHECK(state["targetHasNoGetMod"].get<bool>());
        CHECK(state["dispatchedSleepResistance"].get<int>() == (resistant ? 100 : 0));
        // MACC 302 is 0.25 below expected: chance 0.4995, or 0.2995 with resistance 100.
        // Roll 0.4 lands only against the unresistant target.
        CHECK(mob.statusEffects.Has(ToEffectId(28001U)) == !resistant);
    }

    SECTION("raw potency reaches both Cleric Stance stages")
    {
        REQUIRE(host.LoadScriptCached("actions/spells/stone").Succeeded());
        state.script(R"(
            local script = bahamut.scriptCache._byScriptPath['actions/spells/stone']
            local original = script.onBattleCommand
            script.onBattleCommand = function(source, target, command)
                dispatchedAttackPotency = command.sourceAttackMagicPotency
                return original(source, target, command)
            end
        )");
        const auto damage = [&](const std::uint64_t now)
        {
            const auto rows = complete(27355U, now);
            const auto row  = std::find_if(rows.begin(), rows.end(), [](const auto& value)
                                           {
                                              return value.commandId == 27355U;
                                           });
            REQUIRE(row != rows.end());
            return row->amount;
        };
        const auto projected = damage(10000U);
        CHECK(state["dispatchedAttackPotency"].get<int>() == 101);
        CHECK(projected == 157U);
        player->actorModifiers.push_back({ player->ActorId(), 23U, 19 });
        const auto normal = damage(30000U);
        CHECK(state["dispatchedAttackPotency"].get<int>() == 120);
        CHECK(normal == 165U);
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223227U, 1U, 0U, 600U, 0U).Succeeded());
        CHECK(damage(50000U) == 235U);
        CHECK(state["dispatchedAttackPotency"].get<int>() == 120);
        REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, player->ActorId(), 223227U).Succeeded());
        CHECK(damage(70000U) == normal);
    }

    SECTION("Cleric Stance reduces total healing potency and final healing")
    {
        player->character->parameters.healingMagicPotency = player->healingMagicPotency = 100U;
        player->character->parameters.mind = player->mind = 0U;
        player->character->parameters.vitality = player->vitality = 0U;
        player->actorModifiers.push_back({ player->ActorId(), 24U, 20 });
        player->character->parameters.hpMax = 10000U;
        REQUIRE(host.LoadScriptCached("actions/spells/cure").Succeeded());
        state.script(R"(
            local script = bahamut.scriptCache._byScriptPath['actions/spells/cure']
            local original = script.onBattleCommand
            script.onBattleCommand = function(source, target, command)
                dispatchedHealingPotency = command.sourceHealingMagicPotency
                return original(source, target, command)
            end
        )");
        const auto heal = [&](const std::uint64_t now)
        {
            player->character->parameters.hp = 100U;
            const auto rows                  = complete(27346U, now, player->ActorId());
            CHECK(state["dispatchedHealingPotency"].get<int>() == 120);
            const auto row = std::find_if(rows.begin(), rows.end(), [](const auto& value)
                                          {
                                              return value.commandId == 27346U;
                                          });
            REQUIRE(row != rows.end());
            return row->amount;
        };
        const auto normal = heal(10000U);
        REQUIRE(normal == 138U);
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223227U, 1U, 0U, 600U, 0U).Succeeded());
        CHECK(heal(30000U) == 88U);
        REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, player->ActorId(), 223227U).Succeeded());
        CHECK(heal(50000U) == normal);
    }
}

TEST_CASE("real auto attack dispatch retains weapon frequency", "[map][lua][autoattack][action-runtime]")
{
    using namespace bahamut::map;
    auto                  session = luaFixtures::MakeSession();
    bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime     lua(host);
    sol::state_view       state(host.RawState());
    state.script("math.random = function() return 0.5 end");
    BattleCommandRequest request;
    request.sourceActorId = session.ActorId();
    request.targetActorId = 0x40001001U;
    request.commandId     = 0U;
    request.commandType   = BattleCommandType::AutoAttack;
    request.scriptName    = "actions/auto_attack";
    BattleCommandDispatchStats stats;
    stats.sourceAccuracy          = 1000U;
    stats.sourceWeaponDamagePower = 7U;
    stats.sourceWeaponDelayMs     = 3000U;
    stats.sourceWeaponFrequency   = 2U;
    stats.sourceStrength          = 20U;
    stats.sourceDexterity         = 20U;
    const auto result             = lua.FireBattleCommand(session, 23001U, "sea0Field01", request, stats);
    INFO(result.message);
    REQUIRE(result.Succeeded());
    REQUIRE(result.executed);
    CHECK(std::count_if(result.runtimeActions.begin(), result.runtimeActions.end(), [](const auto& row)
                        {
                            return row.kind == MapLuaRuntimeActionKind::PushActionResult && row.actionAmount > 0U;
                        }) == 2);
}

TEST_CASE("real race affinities reach attack spells by element", "[map][lua][magic][affinity][action-runtime]")
{
    using namespace bahamut::map;
    static_cast<void>(bahamut::map::data::LoadMobPopulation(bahamut::test::ProductionMapStaticData()->items));
    const auto affinity = data::FindMobRaceAffinity(1073U);
    CHECK(affinity.element == 5U);
    const std::array<double, 6> expectedAffinity{ 0.7, 1.0, 1.2, 1.1, 0.9, 1.1 };
    for (std::size_t index = 0; index < expectedAffinity.size(); ++index)
    {
        CHECK(std::abs(affinity.multipliers[index] - expectedAffinity[index]) < 1e-9);
    }
    auto                  session = luaFixtures::MakeSession();
    bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime     lua(host);
    sol::state_view       state(host.RawState());
    state.script("math.random = function() return 0.5 end");
    BattleCommandRequest request;
    request.sourceActorId = session.ActorId();
    request.targetActorId = 0x40001001U;
    request.commandId     = 27310U;
    request.commandType   = BattleCommandType::Magic;
    request.scriptName    = "actions/spells/fire";
    BattleCommandDispatchStats stats;
    stats.sourceLevel = stats.targetLevel = 50U;
    stats.sourceClassId                   = 23U;
    stats.sourceIntelligence              = 205U;
    stats.sourceMind                      = 249U;
    stats.sourceMagicAccuracy             = 1000U;
    stats.skillBasePotency                = 1000U;
    stats.targetElementalAffinity         = affinity.multipliers;
    // An expected caster's neutral 1000 magnitude rounds 237.4736 to 237.
    const std::array<std::uint32_t, 6> expected{ 165U, 237U, 284U, 260U, 213U, 260U };
    for (std::size_t index = 0; index < expected.size(); ++index)
    {
        CAPTURE(index);
        stats.skillActionProperty = static_cast<std::uint8_t>(5U + index);
        const auto result         = lua.FireBattleCommand(session, 23001U, "sea0Field01", request, stats);
        INFO(result.message);
        REQUIRE(result.Succeeded());
        REQUIRE(result.executed);
        const auto row = std::find_if(result.runtimeActions.begin(), result.runtimeActions.end(), [](const auto& action)
                                      {
                                          return action.kind == MapLuaRuntimeActionKind::PushActionResult;
                                      });
        REQUIRE(row != result.runtimeActions.end());
        CHECK(row->actionAmount == expected[index]);
    }
}

TEST_CASE("a player magic row keeps text param 0 from any side", "[map][lua][magic][hit-direction][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE((player != nullptr && player->character.has_value()));
    PrepareSpellCaster(runtime, *player);
    player->actorModifiers.clear();
    player->character->parameters.mainSkill      = bahamut::ClassId::Thm;
    player->character->parameters.mainSkillLevel = 50U;
    player->character->classLevels.thm           = 50U;
    player->character->currentJob                = bahamut::ClassId::Blm;
    player->character->acquiredCommands          = { 27310U };
    player->character->hotbar.classId            = bahamut::ClassId::Thm;
    player->character->hotbar.entries            = { { 0U, 27310U, 0U } };
    player->magicAccuracy                        = 1000U;
    sol::state_view state(host.RawState());
    state.script("math.random = function() return 0.5 end");
    const auto plan = PlanLoginZoneIn(*player, zones);
    REQUIRE(plan.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, plan).Succeeded());
    constexpr std::uint32_t mobId = 0x40001001U;
    auto&                   mob   = runtime.Mobs().GetOrCreate(mobId);
    mob.zoneId                    = player->zoneId;
    mob.hp = mob.hpMax = 10000U;
    mob.level          = 50U;
    mob.magicEvasion   = 0U;
    mob.position = mob.homePosition = { 15.0, 0.0, 0.0, std::numbers::pi / 2.0 };
    mob.isHostile                   = true;

    const auto done = CompletePlayerSpell(runtime, *player, 27310U, mobId, 1000U);
    REQUIRE(done.Succeeded());
    const auto rows = ReadCommandResultRows(done.clientSends);
    const auto hit  = std::find_if(rows.begin(), rows.end(), [&](const auto& row)
                                   {
                                      return row.commandId == 27310U && row.targetActorId == mobId && row.amount > 0U;
                                   });
    REQUIRE(hit != rows.end());
    CHECK(hit->param == 0U);
}

TEST_CASE("Fire completion uses magic critical potency and resilience", "[map][lua][magic][dispatch][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE((player != nullptr && player->character.has_value()));
    PrepareSpellCaster(runtime, *player);
    player->actorModifiers.clear();
    player->character->parameters.mainSkill      = bahamut::ClassId::Thm;
    player->character->parameters.mainSkillLevel = 50U;
    player->character->classLevels.thm           = 50U;
    player->character->currentJob                = bahamut::ClassId::Blm;
    player->character->acquiredCommands          = { 27310U };
    player->character->hotbar.classId            = bahamut::ClassId::Thm;
    player->character->hotbar.entries            = { { 0U, 27310U, 0U } };
    player->attackMagicPotencyBonus = player->character->parameters.attackMagicPotencyBonus = 0U;
    player->magicAccuracy                                                                   = 1000U;
    sol::state_view state(host.RawState());
    REQUIRE(host.LoadScriptCached("combat/critical_hit_rate").Succeeded());
    const auto setup = state.safe_script(R"(
        math.random = function() return 0.5 end
        fireCriticalRate = 100
        bahamut.combat.criticalHitRate.calculate = function() return fireCriticalRate end
    )",
                                         sol::script_pass_on_error);
    REQUIRE(setup.valid());
    const auto expectedInt = static_cast<std::uint16_t>(CalculateExpectedStats(bahamut::ClassId::Thm, 50U).intelligence);
    player->intelligence = player->character->parameters.intelligence = expectedInt;
    const auto plan                                                   = PlanLoginZoneIn(*player, zones);
    REQUIRE(plan.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, plan).Succeeded());
    constexpr std::uint32_t mobId = 0x40001001U;
    auto&                   mob   = runtime.Mobs().GetOrCreate(mobId);
    mob.zoneId                    = player->zoneId;
    mob.hp = mob.hpMax = 10000U;
    mob.level          = 50U;
    mob.magicEvasion   = 0U;
    mob.position = mob.homePosition = { 15.0, 0.0, 0.0, 0.0 };
    mob.isHostile                   = true;
    std::uint32_t expected          = 273U;
    SECTION("a noncritical Fire establishes the base damage")
    {
        state["fireCriticalRate"] = 0;
        expected                  = 226U;
    }
    SECTION("zero magic potency keeps the base critical multiplier")
    {
        player->criticalHitAttackPower = 100U;
    }
    SECTION("100 magic potency adds 0.20 to the critical multiplier")
    {
        player->criticalHitAttackPower = 0U;
        player->actorModifiers.push_back({ player->ActorId(), 37U, 100 });
        mob.criticalHitResilience = 100U;
        expected                  = 319U;
    }
    SECTION("magic resilience cancels equal magic potency")
    {
        player->actorModifiers.push_back({ player->ActorId(), 37U, 100 });
        mob.mobModifiers[38U] = 100;
    }
    const auto result = CompletePlayerSpell(runtime, *player, 27310U, mobId, 10000U);
    REQUIRE(result.Succeeded());
    REQUIRE(result.finalized);
    const auto rows = ReadCommandResultRows(result.clientSends);
    const auto row  = std::find_if(rows.begin(), rows.end(), [](const auto& value)
                                   {
                                      return value.commandId == 27310U;
                                   });
    REQUIRE(row != rows.end());
    CHECK(row->amount == expected);
}

namespace
{

struct DefensiveReactionFixture
{
    RealLuaActionRuntime           app;
    bahamut::map::MapSession*      player = nullptr;
    static constexpr std::uint32_t mobId  = 0x40001001U;

    // The level decides which natural traits the player holds, so a plain control sits below its trait.
    explicit DefensiveReactionFixture(std::uint32_t command, bool enhanced = false, std::uint16_t level = 50U)
    {
        using namespace bahamut::map;
        auto& runtime = app.runtime;
        auto  catalog = LoadStatusEffectCatalog();
        REQUIRE(catalog.Succeeded());
        runtime.SetStatusEffectCatalog(std::move(catalog.catalog));
        REQUIRE(runtime.ProcessSessionBegin({ app.seed.sessionId, true }).Succeeded());
        player = runtime.Sessions().GetSession(app.seed.sessionId);
        REQUIRE(player);
        auto&              c        = *player->character;
        const std::uint8_t job      = command == 27103U ? 2U : command == 27181U ? 4U
                                                           : command == 27222U   ? 7U
                                                           : command == 27307U   ? 22U
                                                           : command == 27351U   ? 23U
                                                                                 : 3U;
        c.parameters.mainSkill      = bahamut::ClassIdFromValue(job);
        c.parameters.mainSkillLevel = level;
        REQUIRE(c.classLevels.SetLevelForClassId(bahamut::ClassIdFromValue(job), level));
        c.currentJob       = bahamut::kNoClassId;
        c.parameters.hp    = 1000U;
        c.parameters.hpMax = 5000U;
        c.parameters.mp = c.parameters.mpMax = 1000U;
        c.parameters.enhancementMagicPotency = 90U;
        c.position                           = {};
        c.actorState                         = bahamut::protocol::map::kSetActorStateActive;
        c.acquiredCommands                   = { command };
        if (enhanced)
        {
            c.acquiredCommands.push_back(command == 27103U ? 27123U : 27244U);
        }
        c.hotbar.classId   = bahamut::ClassIdFromValue(job);
        c.hotbar.entries   = { { 0U, command, 0U } };
        runtime.Commands() = LoadCommandAcquisition();
        for (const auto& ability : LoadAbilitiesList())
        {
            REQUIRE(runtime.BattleCommands().Register(ability.id, ability.battle));
        }
        for (const auto& spell : LoadSpellList())
        {
            REQUIRE(runtime.BattleCommands().Register(spell.id, spell.battle));
        }
        const auto login = PlanLoginZoneIn(*player, app.zones);
        REQUIRE(login.Succeeded());
        REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
        sol::state_view(app.host.RawState()).script("math.random = function() return 0.0 end");
    }

    void Use(std::uint32_t command)
    {
        REQUIRE(command <= UINT16_MAX);
        REQUIRE(app.runtime.ProcessCommandRequest(player->sessionId, static_cast<std::uint16_t>(command), player->ActorId(), 1000U).Succeeded());
        const auto result = app.runtime.TickBattleCommandsAt(player->sessionId, 10000U);
        INFO(bahamut::map::ToString(result.error));
        REQUIRE(result.Succeeded());
    }

    // The native reactions replace the dormant reaction callbacks of these leaves, so none may run.
    void WatchReactionLeaves()
    {
        sol::state_view state(app.host.RawState());
        state["reactionLeafCalls"] = 0;
        for (const char* path : { "effects/foresight", "effects/featherfoot" })
        {
            REQUIRE(app.host.LoadScriptCached(path).Succeeded());
        }
        const auto watched = state.safe_script(R"(
            for _, path in ipairs({ 'effects/foresight', 'effects/featherfoot' }) do
                local leaf = bahamut.scriptCache._byScriptPath[path]
                for _, hook in ipairs({ 'onBlock', 'onParry', 'onEvade' }) do
                    local original = leaf[hook]
                    if original ~= nil then
                        leaf[hook] = function(...)
                            reactionLeafCalls = reactionLeafCalls + 1
                            return original(...)
                        end
                    end
                end
            end
        )",
                                               sol::script_pass_on_error);
        REQUIRE(watched.valid());
    }

    int ReactionLeafCalls()
    {
        return sol::state_view(app.host.RawState())["reactionLeafCalls"].get<int>();
    }

    // The next defense roll finds no block or parry, so that hit lands as plain damage.
    void SkipFirstDefenseRoll()
    {
        REQUIRE(app.host.LoadScriptCached("combat/parry_block").Succeeded());
        sol::state_view(app.host.RawState()).script(R"(
            local parryBlock = bahamut.combat.parryBlock
            local roll = parryBlock.roll
            local skipped = false
            parryBlock.roll = function(...)
                if not skipped then
                    skipped = true
                    return parryBlock.NONE
                end
                return roll(...)
            end
        )");
    }

    bahamut::map::MobState& Mob()
    {
        using namespace bahamut::map;
        auto& mob   = app.runtime.Mobs().GetOrCreate(mobId);
        mob.actorId = mobId;
        mob.classId = 2201407U;
        mob.zoneId  = player->zoneId;
        mob.level   = 50U;
        mob.hp = mob.hpMax = 5000U;
        mob.position       = { 0.0, 0.0, 2.0, 0.0 };
        mob.homePosition   = mob.position;
        mob.combatDelayMs  = 3000U;
        mob.isHostile      = true;
        mob.currentAIState = MobAIState::Engaged;
        mob.enmity.AddEnmity(player->ActorId(), 100.0);
        mob.lastTickMillis = 18000U;
        return mob;
    }

    bahamut::map::MapMobTickResult Skill(bool magic = false, std::uint8_t hits = 1U)
    {
        using namespace bahamut::map;
        auto& mob       = Mob();
        mob.poolId      = 139008U;
        mob.battleNpcId = 135278U;
        mob.currentJob  = 2U;
        mob.skillListId = 5027U;
        BattleCommandSpec spec;
        spec.commandType   = BattleCommandType::WeaponSkill;
        spec.scriptName    = "actions/mobskills/default";
        spec.animationId   = 0x13004000U;
        spec.recastSeconds = 3U;
        spec.range         = 20U;
        spec.rangeHeight   = 10U;
        spec.basePotency   = 100U;
        spec.actionType    = magic ? 2U : 1U;
        spec.numHits       = hits;
        REQUIRE(app.runtime.BattleCommands().Register(23285U, spec));
        TargetFind           find(app.runtime.Sessions(), app.runtime.Mobs(), mobId);
        BattleCommandRequest request;
        request.sourceActorId       = mobId;
        request.targetActorId       = player->ActorId();
        request.commandType         = spec.commandType;
        request.commandId           = 23285U;
        request.scriptName          = spec.scriptName;
        request.validMobPoolId      = mob.poolId;
        request.validMobBattleNpcId = mob.battleNpcId;
        request.validMobClassId     = mob.classId;
        request.validJob            = mob.currentJob;
        request.validLevel          = mob.level;
        request.nominalTpQuote      = spec.tpCost;
        request.effectiveMpQuote    = spec.mpCost;
        request.validCasterHandle   = find.FindSingleTarget(mobId, { TargetRelation::Self, TargetLife::Alive });
        request.validTargetFilter   = { TargetRelation::Hostile, TargetLife::Alive };
        request.validTargetHandle   = find.FindSingleTarget(player->ActorId(), request.validTargetFilter);
        REQUIRE(request.validCasterHandle);
        REQUIRE(request.validTargetHandle);
        mob.activeSkillRequest = request;
        mob.skillResolveMillis = 20000U;
        return app.runtime.TickMobAt(mobId, 20000U);
    }

    std::int32_t Mod(std::uint32_t id) const
    {
        std::int32_t result = 0;
        for (const auto& row : player->actorModifiers)
        {
            if (row.actorId == player->ActorId() && row.modifierId == id)
            {
                result += row.value;
            }
        }
        return result;
    }

    bool Holds(std::uint32_t id) const
    {
        return player->statusEffects.Get(bahamut::map::ToEffectId(id - 200000U)) != nullptr;
    }
};

} // namespace

TEST_CASE("real defensive commands apply Rampart Protect and Decoy", "[map][lua][defensive-reactions][action-runtime]")
{
    using namespace bahamut::map;
    const std::uint32_t      command = GENERATE(27142U, 27351U, 27222U);
    DefensiveReactionFixture f(command, command == 27222U);
    const auto               before = f.Mod(18U);
    f.Use(command);
    if (command == 27222U)
    {
        REQUIRE(f.Holds(223238U));
        f.Mob();
        REQUIRE(f.app.runtime.TickMobAt(f.mobId, 20000U).Succeeded());
        CHECK(f.player->Hp() == 1000U);
        CHECK_FALSE(f.Holds(223238U));
    }
    else
    {
        const auto id = command == 27142U ? 223064U : 223239U;
        REQUIRE(f.Holds(id));
        CHECK(f.Mod(18U) == before + (command == 27142U ? 105 : 20));
        REQUIRE(f.app.runtime.RemoveActorStatusEffect(f.player->sessionId, f.player->ActorId(), id).Succeeded());
        CHECK(f.Mod(18U) == before);
    }
}

TEST_CASE("real Aegis Boon blocks once and restores capped HP", "[map][lua][defensive-reactions][action-runtime]")
{
    using namespace bahamut::map;
    const int                failure = GENERATE(0, 1, 2);
    const bool               failed  = failure != 0;
    DefensiveReactionFixture f(27141U);
    f.Use(27141U);
    REQUIRE(f.Holds(223058U));
    f.WatchReactionLeaves();
    f.player->actorModifiers.push_back({ f.player->ActorId(), 118U, 1 });
    f.Mob().combatDamageMultiplier = 10000.0;
    if (failed)
    {
        REQUIRE(f.app.host.LoadScriptCached("actions/auto_attack").Succeeded());
        sol::state_view(f.app.host.RawState())["reactionYield"] = failure == 2;
        sol::state_view(f.app.host.RawState()).script(R"(
            local leaf = bahamut.scriptCache._byScriptPath['actions/auto_attack']
            local original = leaf.onMobBattleCommand
            leaf.onMobBattleCommand = function(...)
                original(...)
                if reactionYield then coroutine.yield('waitTime', 1) end
                error('defensive reaction failure')
            end
        )");
    }
    const auto tick = f.app.runtime.TickMobAt(f.mobId, 20000U);
    REQUIRE(tick.Succeeded());
    CHECK(f.Holds(223058U) == failed);
    CHECK(f.ReactionLeafCalls() == 0);
    CHECK(f.player->Hp() == (failed ? 1000U : 1703U));
    const auto rows = ReadCommandResultRows(tick.clientSends);
    CHECK(std::count_if(rows.begin(), rows.end(), [](const auto& row)
                        {
                            return row.textId == 30306U && row.amount == 0U;
                        }) == (failed ? 0 : 1));
    CHECK(std::count_if(rows.begin(), rows.end(), [](const auto& row)
                        {
                            return row.textId == 33008U && row.amount == 703U;
                        }) == (failed ? 0 : 1));
}

TEST_CASE("real Foresight consumes its rating on one parry", "[map][lua][defensive-reactions][action-runtime]")
{
    DefensiveReactionFixture f(27181U);
    const auto               before = f.Mod(39U);
    f.Use(27181U);
    REQUIRE(f.Holds(223083U));
    CHECK(f.Mod(39U) == before + 200);
    f.WatchReactionLeaves();
    f.Mob();
    const auto tick = f.app.runtime.TickMobAt(f.mobId, 20000U);
    REQUIRE(tick.Succeeded());
    CHECK(f.ReactionLeafCalls() == 0);
    const auto rows = ReadCommandResultRows(tick.clientSends);
    CHECK(std::any_of(rows.begin(), rows.end(), [](const auto& row)
                      {
                          return row.textId == 30308U;
                      }));
    CHECK_FALSE(f.Holds(223083U));
    CHECK(f.Mod(39U) == before);
    REQUIRE(f.app.runtime.TickMobAt(f.mobId, 24000U).Succeeded());
    CHECK(f.Mod(39U) == before);
}

TEST_CASE("real Featherfoot changes the hit boundary and restores tiered MP once", "[map][lua][defensive-reactions][action-runtime]")
{
    const bool enhanced = GENERATE(false, true);
    // Enhanced Featherfoot is a Pugilist level 28 trait, so the plain row stays one level short.
    const std::uint16_t      level = enhanced ? 50U : 27U;
    DefensiveReactionFixture f(27103U, enhanced, level);
    f.Use(27103U);
    REQUIRE(f.Holds(223075U));
    CHECK(f.Mod(120U) == 15);
    f.WatchReactionLeaves();
    f.player->character->parameters.mp = 0U;
    auto&           mob                = f.Mob();
    sol::state_view state(f.app.host.RawState());
    mob.accuracy              = 228U;
    state["reactionAccuracy"] = mob.accuracy;
    state["reactionLevel"]    = level;
    REQUIRE(f.app.host.LoadScriptCached("combat/physical_hit_rate").Succeeded());
    const auto setup = state.safe_script(R"(
        local expected = bahamut.stats.expectedForLevel(0, reactionLevel)
        reactionEvasion = math.floor(expected.attack - expected.strength * 2 / 3)
        local options = { attackerIsPlayer=false, defenderIsMob=false, attackerLevel=50, defenderLevel=reactionLevel }
        local normal = bahamut.combat.physicalHitRate.calculate(reactionAccuracy, reactionEvasion, options)
        options.evadeBuff = 15
        local buffed = bahamut.combat.physicalHitRate.calculate(reactionAccuracy, reactionEvasion, options)
        assert(buffed < normal)
        math.random = function() return (normal + buffed) / 2 end
    )",
                                         sol::script_pass_on_error);
    if (!setup.valid())
    {
        const sol::error error = setup;
        INFO(error.what());
        REQUIRE(setup.valid());
    }
    f.player->evasion = state["reactionEvasion"].get<std::uint16_t>();
    const auto first  = f.app.runtime.TickMobAt(f.mobId, 20000U);
    REQUIRE(first.Succeeded());
    CHECK(f.ReactionLeafCalls() == 0);
    CHECK_FALSE(f.Holds(223075U));
    CHECK(f.Mod(120U) == 0);
    // The Lv50 mob's three-second swing is floor(1.6 * (7 + 50) * level factor) before the hit roll.
    // The factor is 1 against the Lv50 enhanced row and the 1.5 cap against the Lv27 plain row, so the
    // swing is 91 or 136; Featherfoot returns ceil(50 percent) when enhanced and ceil(25 percent) otherwise.
    const std::uint32_t expectedMp = enhanced ? 46U : 34U;
    CHECK(f.player->character->parameters.mp == expectedMp);
    CHECK(f.player->Hp() == 1000U);
    const auto rows = ReadCommandResultRows(first.clientSends);
    CHECK(std::any_of(rows.begin(), rows.end(), [](const auto& row)
                      {
                          return row.textId == 30310U;
                      }));
    REQUIRE(f.app.runtime.TickMobAt(f.mobId, 24000U).Succeeded());
    CHECK(f.player->Hp() < 1000U);
    CHECK(f.player->character->parameters.mp == expectedMp);
}

TEST_CASE("real Sanguine Rite restores a share of damage taken as published MP", "[map][lua][defensive-reactions][action-runtime]")
{
    // Enhanced Sanguine Rite is a level 44 trait that applies a different status, so the base control stays below it.
    DefensiveReactionFixture f(27307U, false, 43U);
    f.Use(27307U);
    REQUIRE(f.Holds(223234U));
    f.player->character->parameters.hp = f.player->character->parameters.hpMax;
    f.player->character->parameters.mp = 0U;
    f.Mob();
    const auto tick = f.app.runtime.TickMobAt(f.mobId, 20000U);
    REQUIRE(tick.Succeeded());
    const auto taken = f.player->character->parameters.hpMax - f.player->Hp();
    REQUIRE(taken > 0U);
    const auto restored = static_cast<std::uint32_t>(f.player->character->parameters.mp);
    CHECK(restored == static_cast<std::uint32_t>(taken * 0.30));
    const auto rows = ReadCommandResultRows(tick.clientSends);
    CHECK(std::count_if(rows.begin(), rows.end(), [&](const auto& row)
                        {
                            return row.textId == 33011U && static_cast<std::uint32_t>(row.amount) == restored;
                        }) == 1);
}

TEST_CASE("Outmaneuver II adds TP per block and MP at the enhanced tier without being spent", "[map][lua][defensive-reactions][action-runtime]")
{
    struct BlockOutcome
    {
        std::uint32_t tp    = 0U;
        std::uint32_t mp    = 0U;
        std::uint32_t taken = 0U;
        bool          held  = false;
    };

    // Tier 0 holds no status. Modifier 118 lets the unarmed defender block, and the fixed roll always blocks.
    const auto play = [](const std::uint8_t tier)
    {
        DefensiveReactionFixture f(27144U);
        f.player->actorModifiers.push_back({ f.player->ActorId(), 118U, 1 });
        if (tier != 0U)
        {
            REQUIRE(f.app.runtime.AddActorStatusEffect(f.player->sessionId, f.player->ActorId(), 223236U, tier, 0U, 30U, 0U).Succeeded());
        }
        f.player->character->parameters.tp = 0U;
        f.player->character->parameters.mp = 0U;
        f.Mob();
        REQUIRE(f.app.runtime.TickMobAt(f.mobId, 20000U).Succeeded());
        BlockOutcome outcome;
        outcome.tp    = f.player->character->parameters.tp;
        outcome.mp    = f.player->character->parameters.mp;
        outcome.taken = 1000U - f.player->Hp();
        outcome.held  = f.Holds(223236U);
        return outcome;
    };
    const BlockOutcome control = play(0U);
    const BlockOutcome plain   = play(1U);
    const BlockOutcome tiered  = play(2U);
    REQUIRE(control.taken > 0U);
    CHECK(plain.taken == control.taken);
    CHECK(plain.tp == control.tp + 200U);
    CHECK(plain.mp == 0U);
    CHECK(plain.held);
    CHECK(tiered.tp == control.tp + 200U);
    CHECK(tiered.mp == (tiered.taken * 10U + 99U) / 100U);
    CHECK(tiered.held);
}

TEST_CASE("Enhanced Outmaneuver restores MP from the blocked hit before Stoneskin absorbs it", "[map][lua][defensive-reactions][action-runtime]")
{
    // The unabsorbed block gives the post-block hit; a Stoneskin that soaks it all must restore the same MP.
    const auto play = [](const bool stoneskin)
    {
        DefensiveReactionFixture f(27144U);
        f.player->actorModifiers.push_back({ f.player->ActorId(), 118U, 1 });
        REQUIRE(f.app.runtime.AddActorStatusEffect(f.player->sessionId, f.player->ActorId(), 223236U, 2U, 0U, 30U, 0U).Succeeded());
        if (stoneskin)
        {
            REQUIRE(f.app.runtime.AddActorStatusEffect(f.player->sessionId, f.player->ActorId(), 223133U, 1U, 5000U, 30U, 0U).Succeeded());
        }
        f.player->character->parameters.mp = 0U;
        f.Mob();
        REQUIRE(f.app.runtime.TickMobAt(f.mobId, 20000U).Succeeded());
        return std::pair{ 1000U - static_cast<std::uint32_t>(f.player->Hp()), static_cast<std::uint32_t>(f.player->character->parameters.mp) };
    };
    const auto [openTaken, openMp] = play(false);
    REQUIRE(openTaken > 0U);
    CHECK(openMp == (openTaken * 10U + 99U) / 100U);
    const auto [absorbedTaken, absorbedMp] = play(true);
    CHECK(absorbedTaken == 0U);
    CHECK(absorbedMp == openMp);
}

TEST_CASE("an Aegis Boon block stacks Rampage without clearing Berserk", "[map][lua][defensive-reactions][action-runtime]")
{
    using namespace bahamut::map;
    DefensiveReactionFixture f(27141U);
    f.Use(27141U);
    REQUIRE(f.Holds(223058U));
    f.player->actorModifiers.push_back({ f.player->ActorId(), 118U, 1 });
    REQUIRE(f.app.runtime.AddActorStatusEffect(f.player->sessionId, f.player->ActorId(), 223207U, 2U, 0U, 60U, 0U).Succeeded());
    REQUIRE(f.app.runtime.AddActorStatusEffect(f.player->sessionId, f.player->ActorId(), 223208U, 1U, 0U, 60U, 0U).Succeeded());
    const auto* berserk = f.player->statusEffects.Get(ToEffectId(223207U - kCharacterStatusEffectIdBase));
    REQUIRE(berserk != nullptr);
    REQUIRE(f.app.runtime.UpdateActorStatusEffect(f.player->sessionId, f.player->ActorId(), 223207U, MapLuaStatusUpdateField::Extra, 4U, berserk->instanceGeneration, true).Succeeded());
    f.Mob();
    const auto tick = f.app.runtime.TickMobAt(f.mobId, 20000U);
    REQUIRE(tick.Succeeded());
    // The absorbed hit costs no HP; Aegis Boon restores the prevented amount, which is the only change.
    const auto rows     = ReadCommandResultRows(tick.clientSends);
    const auto recovery = std::find_if(rows.begin(), rows.end(), [](const auto& row)
                                       {
                                           return row.textId == 33008U;
                                       });
    REQUIRE(recovery != rows.end());
    CHECK((recovery->amount > 0U && recovery->amount <= 703U));
    CHECK(f.player->Hp() == 1000U + recovery->amount);
    const auto* rampage = f.player->statusEffects.Get(ToEffectId(223208U - kCharacterStatusEffectIdBase));
    REQUIRE(rampage != nullptr);
    CHECK(rampage->extra == 1U);
    berserk = f.player->statusEffects.Get(ToEffectId(223207U - kCharacterStatusEffectIdBase));
    REQUIRE(berserk != nullptr);
    CHECK(berserk->extra == 4U);
}

TEST_CASE("defensive reactions retain a replaced Aegis instance", "[map][lua][defensive-reactions][action-runtime]")
{
    using namespace bahamut::map;
    DefensiveReactionFixture f(27141U);
    f.Use(27141U);
    f.player->actorModifiers.push_back({ f.player->ActorId(), 118U, 1 });
    const auto generation = f.player->statusEffects.Get(ToEffectId(23058U))->instanceGeneration;
    REQUIRE(f.app.host.LoadScriptCached("actions/auto_attack").Succeeded());
    sol::state_view state(f.app.host.RawState());
    state.set_function("replaceAegis", [&]
                       {
                           REQUIRE(f.app.runtime.RemoveActorStatusEffect(f.player->sessionId, f.player->ActorId(), 223058U).Succeeded());
                           REQUIRE(f.app.runtime.AddActorStatusEffect(f.player->sessionId, f.player->ActorId(), 223058U, 1U, 0U, 30U, 0U).Succeeded());
                       });
    state.script(R"(
        local leaf = bahamut.scriptCache._byScriptPath['actions/auto_attack']
        local original = leaf.onMobBattleCommand
        leaf.onMobBattleCommand = function(...)
            original(...)
            replaceAegis()
        end
    )");
    f.Mob();
    REQUIRE(f.app.runtime.TickMobAt(f.mobId, 20000U).Succeeded());
    REQUIRE(f.Holds(223058U));
    CHECK(f.player->statusEffects.Get(ToEffectId(23058U))->instanceGeneration != generation);
    CHECK(f.player->Hp() == 1000U);
}

namespace
{

struct HitThenBlockOutcome
{
    std::uint32_t hit       = 0U;
    std::uint32_t recovered = 0U;
    bool          recovery  = false;
    bool          ko        = false;
    std::uint32_t hp        = 0U;
};

// A two-hit physical skill whose first hit lands and whose second hit is the Aegis Boon block.
// With blockFirst the first roll blocks and the second hit lands.
HitThenBlockOutcome PlayHitThenBlock(const std::uint32_t startingHp, const bool blockFirst = false)
{
    DefensiveReactionFixture f(27141U);
    f.Use(27141U);
    REQUIRE(f.Holds(223058U));
    f.player->actorModifiers.push_back({ f.player->ActorId(), 118U, 1 });
    f.player->character->parameters.hp = static_cast<std::uint16_t>(startingHp);
    if (!blockFirst)
    {
        f.SkipFirstDefenseRoll();
    }
    const auto tick = f.Skill(false, 2U);
    REQUIRE(tick.Succeeded());
    HitThenBlockOutcome outcome;
    for (const auto& row : ReadCommandResultRows(tick.clientSends))
    {
        if (row.commandId == 23285U && row.amount > 0U && outcome.hit == 0U)
        {
            outcome.hit = row.amount;
        }
        if (row.textId == 33008U)
        {
            outcome.recovery  = true;
            outcome.recovered = row.amount;
        }
    }
    outcome.hp = f.player->Hp();
    outcome.ko = f.player->IsKO();
    return outcome;
}

} // namespace

TEST_CASE("Aegis recovery follows the earlier hit of the same skill", "[map][lua][defensive-reactions][action-runtime]")
{
    // The fixture pool maximum.
    constexpr std::uint32_t fullHp = 5000U;
    const bool              lethal = GENERATE(true, false);
    // A pool equal to the first hit's damage is emptied by it.
    const std::uint32_t startingHp = lethal ? PlayHitThenBlock(fullHp).hit : fullHp;
    REQUIRE(startingHp > 0U);
    const auto outcome = PlayHitThenBlock(startingHp);
    REQUIRE(outcome.hit > 0U);
    if (lethal)
    {
        // The first hit empties the pool, so the later block restores nothing.
        CHECK(outcome.ko);
        CHECK_FALSE(outcome.recovery);
    }
    else
    {
        // The recovery lands on the pool the first hit left instead of being capped away first.
        CHECK_FALSE(outcome.ko);
        CHECK(outcome.recovery);
        CHECK(outcome.recovered > 0U);
        CHECK(outcome.hp == fullHp - outcome.hit + outcome.recovered);
    }
}

TEST_CASE("Aegis recovery from an earlier block lands before a later hit can empty the pool", "[map][lua][defensive-reactions][action-runtime]")
{
    constexpr std::uint32_t fullHp = 5000U;
    const auto              probe  = PlayHitThenBlock(fullHp, true);
    REQUIRE(probe.hit > 0U);
    // A pool equal to the later hit survives only if the block restored HP first.
    const auto outcome = PlayHitThenBlock(probe.hit, true);
    CHECK(outcome.recovery);
    CHECK_FALSE(outcome.ko);
    CHECK(outcome.hp > 0U);
}

TEST_CASE("zero defensive result rows retain their outcomes", "[map][defensive-reactions][action-runtime]")
{
    using namespace bahamut::map;
    ActionResult row;
    row.resolution = ActionResolution::Block;
    PopulateHitFields(row, 1000U);
    CHECK(row.worldMasterTextId == 30306U);
    row.resolution = ActionResolution::Evade;
    PopulateHitFields(row, 1000U);
    CHECK(row.worldMasterTextId == 30310U);
    row.resolution = ActionResolution::Hit;
    PopulateHitFields(row, 1000U);
    CHECK(row.worldMasterTextId == 30311U);
}

TEST_CASE("defensive reactions settle native physical skills only", "[map][lua][defensive-reactions][action-runtime]")
{
    const bool          magic   = GENERATE(false, true);
    const std::uint32_t command = GENERATE(27141U, 27181U, 27103U);
    // Plain Featherfoot returns a quarter of the pre-hit amount, so it stays below the level 28 Enhanced trait.
    DefensiveReactionFixture f(command, false, command == 27103U ? 27U : 50U);
    f.Use(command);
    const auto effect = command == 27141U ? 223058U : command == 27181U ? 223083U
                                                                        : 223075U;
    REQUIRE(f.Holds(effect));
    if (command == 27141U)
    {
        f.player->actorModifiers.push_back({ f.player->ActorId(), 118U, 1 });
    }
    if (command == 27103U)
    {
        f.player->character->parameters.mp = 0U;
        sol::state_view(f.app.host.RawState()).script("math.random = function() return 0.99999 end");
    }
    const auto tick = f.Skill(magic, 3U);
    REQUIRE(tick.Succeeded());
    CHECK(f.Holds(effect) == magic);
    const auto rows = ReadCommandResultRows(tick.clientSends);
    const auto text = command == 27141U ? 30306U : command == 27181U ? 30308U
                                                                     : 30310U;
    CHECK(std::count_if(rows.begin(), rows.end(), [text](const auto& row)
                        {
                            return row.commandId == 23285U && row.textId == text;
                        }) == (magic ? 0 : 1));
    if (!magic && command == 27103U)
    {
        CHECK(f.player->character->parameters.mp == 25U);
    }
}

TEST_CASE("defensive multi-hit resolution keeps command bookkeeping and normal rolls", "[map][lua][defensive-reactions][action-runtime]")
{
    DefensiveReactionFixture f(27141U);
    f.Use(27141U);
    sol::state_view state(f.app.host.RawState());
    const auto      result = state.safe_script(R"(
        local function run(aegis)
            local rolls, enmityCalls, landedCalls = 0, 0, 0
            math.random = function() rolls = rolls + 1; return 0 end
            local rows = {}
            local source = { actorId=0x40001001, isPlayer=false }
            function source:pushActionResult(target, amount, defense)
                rows[#rows+1] = { amount=amount, defense=defense }
            end
            function source:onNormalActionHit() landedCalls = landedCalls + 1 end
            local target = { actorId=100, enmityContainer={} }
            target.enmityContainer.addBaseEnmity = function(targetId, sourceId, amount)
                assert(amount == 17)
                enmityCalls = enmityCalls + 1
            end
            local leaf = {}
            function leaf.onMobWeaponSkill(caster, victim, params, action, container)
                action.amount, action.enmity = 100, 17
                action.doAction(caster, victim, params, container)
                assert(params.numHits == 3)
            end
            bahamut.actions.run(leaf, source, target, {
                commandId=23285, commandType=bahamut.commandType.WEAPONSKILL,
                actionType=bahamut.actionType.PHYSICAL, numHits=3,
                sourceLevel=50, targetLevel=50, sourceAccuracy=1000, targetEvasion=0,
                sourceWeaponDelayMs=3000, sourceCombatDamageMultiplier=1,
                targetAegisBoon=aegis and 1 or 0, targetCanBlock=1, hitDirection=1
            })
            assert(#rows == 3 and enmityCalls == 1 and landedCalls == 1)
            if aegis then
                assert(rows[1].amount == 0 and rows[1].defense == 2)
                assert(rows[2].amount > 0 and rows[2].amount == rows[3].amount)
                assert(rolls == 8)
            else
                assert(rows[1].amount > 0 and rows[1].amount == rows[2].amount and rows[2].amount == rows[3].amount)
                assert(rolls == 3)
            end
        end
        run(false)
        run(true)
    )",
                                               sol::script_pass_on_error);
    REQUIRE(result.valid());
}

TEST_CASE("Stone Throw is a held command of every Disciple of the Hand and Land", "[map][lua][action-runtime]")
{
    constexpr std::uint16_t  kStoneThrow = 22114U;
    const auto               classId     = GENERATE(bahamut::ClassId::Crp, bahamut::ClassId::Wvr, bahamut::ClassId::Min, bahamut::ClassId::Fsh);
    DefensiveReactionFixture f(kStoneThrow);
    auto&                    character  = *f.player->character;
    character.parameters.mainSkill      = classId;
    character.parameters.mainSkillLevel = 1U;
    REQUIRE(character.classLevels.SetLevelForClassId(classId, 1U));
    character.hotbar.classId = classId;
    character.acquiredCommands.clear();

    CHECK_FALSE(bahamut::map::IsAdditionalAction(character, f.app.runtime.Commands(), kStoneThrow));
    CHECK(bahamut::map::IsActionAcquired(character, f.app.runtime.Commands(), kStoneThrow));
    CHECK(bahamut::map::IsActionSourceCompatible(character, f.app.runtime.Commands(), kStoneThrow));

    auto&      mob     = f.Mob();
    const auto request = f.app.runtime.ProcessCommandRequest(f.player->sessionId, kStoneThrow, f.mobId, 1000U);
    INFO(bahamut::map::ToString(request.error));
    REQUIRE(request.Succeeded());
    const auto result = f.app.runtime.TickBattleCommandsAt(f.player->sessionId, 10000U);
    REQUIRE(result.Succeeded());
    CHECK(mob.hp < mob.hpMax);
}

TEST_CASE("defensive command admission enforces cross-class restrictions", "[map][lua][defensive-reactions][action-runtime]")
{
    const std::uint32_t      command = GENERATE(27141U, 27181U, 27103U);
    DefensiveReactionFixture f(command);
    auto&                    character  = *f.player->character;
    character.parameters.mainSkill      = bahamut::ClassId::Cnj;
    character.parameters.mainSkillLevel = 50U;
    character.classLevels.cnj           = 50U;
    character.hotbar.classId            = bahamut::ClassId::Cnj;
    REQUIRE(bahamut::map::IsAdditionalAction(character, f.app.runtime.Commands(), command));
    REQUIRE(bahamut::map::IsActionAcquired(character, f.app.runtime.Commands(), command));
    CAPTURE(command);
    if (command == 27141U)
    {
        // Aegis Boon's weapon-class mask excludes CNJ even when slotted.
        REQUIRE_FALSE(bahamut::map::IsActionSourceCompatible(character, f.app.runtime.Commands(), command));
        REQUIRE_FALSE(bahamut::map::CanUseAdditionalAction(character, f.app.runtime.Commands(), command));
    }
    else
    {
        REQUIRE(bahamut::map::CanUseAdditionalAction(character, f.app.runtime.Commands(), command));
    }
    character.hotbar.entries.clear();
    REQUIRE_FALSE(bahamut::map::CanUseAdditionalAction(character, f.app.runtime.Commands(), command));
    REQUIRE(command <= UINT16_MAX);
    const auto request = f.app.runtime.ProcessCommandRequest(f.player->sessionId, static_cast<std::uint16_t>(command), f.player->ActorId(), 1000U);
    CHECK_FALSE(request.Succeeded());
    CHECK_FALSE(f.Holds(223058U));
    CHECK_FALSE(f.Holds(223083U));
    CHECK_FALSE(f.Holds(223075U));
}

namespace
{

enum class CompletionDispatch
{
    PlayerSpell,
    PlayerAutoAttack,
    MobSpell,
    MobAutoAttack,
};

struct IncompleteBattleEnding
{
    std::string_view name;
    std::string_view lua;
};

constexpr std::array<IncompleteBattleEnding, 10> kIncompleteBattleEndings = { {
    { "signal", "waitForSignal('battleContract')" },
    { "alternate signal", "waitForSignalOr('battleContract', 'battleContractAlternate')" },
    { "event", "coroutine.yield('_WAIT_EVENT', source)" },
    { "time", "wait(1)" },
    { "error", "error('battleContract')" },
    { "unsupported reason", "coroutine.yield('_WAIT_BATTLE_CONTRACT')" },
    { "missing reason", "coroutine.yield()" },
    { "malformed signal", "coroutine.yield('_WAIT_SIGNAL', {})" },
    { "malformed event", "coroutine.yield('_WAIT_EVENT', {})" },
    { "malformed time", "coroutine.yield('_WAIT_TIME', {})" },
} };

// One real host and the public battle entry for a single dispatch kind.
struct CompletionHost
{
    bahamut::lua::LuaHost                    host{ luaFixtures::ProjectScriptsRoot() };
    bahamut::map::LuaHostMapRuntime          lua{ host };
    sol::state_view                          state{ host.RawState() };
    bahamut::map::MapSession                 session = SeedWithoutStatus();
    bahamut::map::MobState                   mob;
    bahamut::map::BattleCommandRequest       request;
    bahamut::map::BattleCommandDispatchStats stats;
    CompletionDispatch                       kind = CompletionDispatch::PlayerSpell;
    std::string                              scriptPath;
    std::string                              functionName  = "onBattleCommand";
    std::uint32_t                            targetActorId = 0x40001001U;

    explicit CompletionHost(const CompletionDispatch dispatch)
    : kind(dispatch)
    {
        using namespace bahamut::map;
        // MakeSession's zero MP capacity would clamp every recorded MP to zero.
        session.character->parameters.mp = session.character->parameters.mpMax = 100U;
        mob.actorId                                                            = 0x40001001U;
        mob.hp = mob.hpMax = 100U;
        mob.mp = mob.mpMax             = 100U;
        mob.isHostile                  = false;
        stats.sourceMagicAccuracy      = 1000U;
        stats.sourceAttackMagicPotency = 100U;
        stats.sourceLevel = stats.targetLevel = 20U;
        stats.skillBasePotency                = 100U;
        switch (dispatch)
        {
            case CompletionDispatch::PlayerSpell:
                request.sourceActorId = session.ActorId();
                request.targetActorId = targetActorId;
                request.commandType   = BattleCommandType::Magic;
                request.commandId     = 27355U;
                request.scriptName    = "actions/spells/stone";
                break;
            case CompletionDispatch::PlayerAutoAttack:
                request.sourceActorId = session.ActorId();
                request.targetActorId = targetActorId;
                request.commandType   = BattleCommandType::AutoAttack;
                request.commandId     = 0U;
                request.scriptName    = "actions/auto_attack";
                break;
            case CompletionDispatch::MobSpell:
                targetActorId         = 0x40001002U;
                request.sourceActorId = mob.actorId;
                request.targetActorId = targetActorId;
                request.commandType   = BattleCommandType::Magic;
                request.commandId     = 27313U;
                request.scriptName    = FindSpell(27313U)->battle.scriptName;
                break;
            case CompletionDispatch::MobAutoAttack:
                targetActorId         = 0x40001002U;
                request.sourceActorId = mob.actorId;
                request.targetActorId = targetActorId;
                request.commandType   = BattleCommandType::AutoAttack;
                request.commandId     = 0U;
                request.scriptName    = "actions/auto_attack";
                break;
        }
        scriptPath = request.scriptName;
        if (kind == CompletionDispatch::MobAutoAttack)
        {
            functionName = "onMobBattleCommand";
        }
    }

    [[nodiscard]] bool IsPlayer() const
    {
        return kind == CompletionDispatch::PlayerSpell || kind == CompletionDispatch::PlayerAutoAttack;
    }

    // Replaces the cached leaf function; the real script is loaded first so its cache entry exists.
    void Install(const std::string& body)
    {
        REQUIRE(host.LoadScriptCached(scriptPath).Succeeded());
        state.script("local script = bahamut.scriptCache._byScriptPath['" + scriptPath + "']\n" +
                     "script." + functionName + " = function(source, target, command)\n" + body + "\nend");
    }

    // The legitimate recorder forms of one damage row and one source MP write.
    [[nodiscard]] std::string Record(const std::uint32_t amount, const std::uint32_t mp) const
    {
        std::string body = "battleContractCalls = (battleContractCalls or 0) + 1\n"
                           "source:pushActionResult(" +
                           std::to_string(targetActorId) + ", " + std::to_string(amount) + ", 0, false)\n";
        if (IsPlayer())
        {
            body += "source:setMP(" + std::to_string(mp) + ")\n";
        }
        return body;
    }

    void ResetCounters()
    {
        state.script("battleContractCalls = 0\nbattleContractAfterWait = false");
    }

    [[nodiscard]] int Calls() const
    {
        return state["battleContractCalls"].get_or(0);
    }

    [[nodiscard]] bool AfterWait() const
    {
        return state["battleContractAfterWait"].get_or(false);
    }

    [[nodiscard]] bahamut::map::MapLuaRuntimeStatus Dispatch()
    {
        return IsPlayer()
                   ? lua.FireBattleCommand(session, 23001U, "sea0Field01", request, stats)
                   : lua.FireMobBattleCommand(mob, 23001U, "sea0Field01", request, stats);
    }

    // Cancelling every generation reports the coroutines the host still retains.
    [[nodiscard]] std::size_t RetainedCoroutines()
    {
        return host.CancelCoroutinesBeforeGeneration(
            host.ScriptGeneration() + 1U, [](std::uint64_t, std::string_view)
            {
            });
    }
};

void CheckRejectedBattleStatus(const bahamut::map::MapLuaRuntimeStatus& status)
{
    using namespace bahamut::map;
    CHECK(status.error == MapLuaRuntimeError::HookFailed);
    CHECK_FALSE(status.executed);
    CHECK_FALSE(status.message.empty());
    CHECK(status.runtimeActions.empty());
    CHECK(status.resolverIntents.empty());
    CHECK(status.returnValues.empty());
    CHECK_FALSE(status.playerPosition.has_value());
    CHECK(status.resolverRecordedCallStart == 0U);
    CHECK_FALSE(status.resolverIntentsMerged);
    CHECK(status.eventCoroutineId == 0U);
    CHECK(status.eventCoroutineActorId == 0U);
    CHECK_FALSE(status.eventCoroutineWaitKind.has_value());
    CHECK(status.eventCoroutineSignalName.empty());
    CHECK(status.eventCoroutineAlternateSignalName.empty());
    CHECK(status.eventCoroutineWaitSeconds == 0.0);
}

std::size_t CountResultRows(const bahamut::map::MapLuaRuntimeStatus& status, const std::uint16_t amount)
{
    return static_cast<std::size_t>(std::count_if(
        status.runtimeActions.begin(), status.runtimeActions.end(), [amount](const bahamut::map::MapLuaRuntimeAction& action)
        {
            return action.kind == bahamut::map::MapLuaRuntimeActionKind::PushActionResult && action.actionAmount == amount;
        }));
}

std::size_t CountSourceMpWrites(const bahamut::map::MapLuaRuntimeStatus& status, const std::uint32_t mp)
{
    return static_cast<std::size_t>(std::count_if(
        status.runtimeActions.begin(), status.runtimeActions.end(), [mp](const bahamut::map::MapLuaRuntimeAction& action)
        {
            return action.kind == bahamut::map::MapLuaRuntimeActionKind::PlayerSetMp && action.mpValue == mp;
        }));
}

// Cancelling every generation reports the coroutines a host still retains.
std::size_t RetainedHostCoroutines(bahamut::lua::LuaHost& host)
{
    return host.CancelCoroutinesBeforeGeneration(
        host.ScriptGeneration() + 1U, [](std::uint64_t, std::string_view)
        {
        });
}

// The valid normal ranger: pool, class, job, skill list, zone and level select its behavior.
void ConfigureNormalRanger(CompletionHost& fixture)
{
    using namespace bahamut::map;
    fixture.mob.poolId      = 101044U;
    fixture.mob.classId     = 2162004U;
    fixture.mob.currentJob  = 7U;
    fixture.mob.skillListId = 87U;
    fixture.mob.zoneId      = 172U;
    fixture.mob.level       = 28U;
    StatusEffect raging;
    raging.id        = ToEffectId(23221U);
    raging.magnitude = 100U;
    raging.tier      = 0U;
    REQUIRE(fixture.mob.statusEffects.Add(raging) == AddResult::Applied);
    fixture.request.commandType = BattleCommandType::Ability;
    fixture.request.commandId   = 27259U;
    fixture.request.scriptName  = "actions/abilities/light_shot";
    fixture.scriptPath          = fixture.request.scriptName;
    fixture.functionName        = "onBattleCommand";
}

std::size_t CountStatusUpdates(const bahamut::map::MapLuaRuntimeStatus& status)
{
    return static_cast<std::size_t>(std::count_if(
        status.runtimeActions.begin(), status.runtimeActions.end(), [](const bahamut::map::MapLuaRuntimeAction& action)
        {
            return action.kind == bahamut::map::MapLuaRuntimeActionKind::StatusEffectUpdate;
        }));
}

} // namespace

TEST_CASE("real battle callbacks reject incomplete output", "[map][lua][combat-completion][action-runtime]")
{
    using namespace bahamut::map;
    const auto dispatch = GENERATE(
        CompletionDispatch::PlayerSpell,
        CompletionDispatch::PlayerAutoAttack,
        CompletionDispatch::MobSpell,
        CompletionDispatch::MobAutoAttack);
    CompletionHost fixture(dispatch);
    for (const IncompleteBattleEnding& ending : kIncompleteBattleEndings)
    {
        CAPTURE(ending.name);
        fixture.ResetCounters();
        fixture.Install(fixture.Record(37U, 17U) + std::string(ending.lua) + "\nbattleContractAfterWait = true");
        const MapLuaRuntimeStatus rejected = fixture.Dispatch();
        INFO(rejected.message);
        CheckRejectedBattleStatus(rejected);
        CHECK(rejected.hook == MapLuaHookKind::BattleCommand);
        CHECK(rejected.scriptPath == fixture.scriptPath);
        CHECK(rejected.functionName == fixture.functionName);
        CHECK(fixture.Calls() == 1);
        CHECK_FALSE(fixture.AfterWait());
        CHECK(fixture.RetainedCoroutines() == 0U);

        // The same host accepts a fresh completed body without the old output.
        fixture.Install(fixture.Record(53U, 19U));
        const MapLuaRuntimeStatus retried = fixture.Dispatch();
        INFO(retried.message);
        REQUIRE(retried.Succeeded());
        REQUIRE(retried.executed);
        CHECK(fixture.Calls() == 2);
        CHECK(CountResultRows(retried, 53U) == 1U);
        CHECK(CountResultRows(retried, 37U) == 0U);
        if (fixture.IsPlayer())
        {
            CHECK(CountSourceMpWrites(retried, 19U) == 1U);
            CHECK(CountSourceMpWrites(retried, 17U) == 0U);
        }
        CHECK(fixture.RetainedCoroutines() == 0U);
    }
}

TEST_CASE("real battle callbacks preserve completed controls", "[map][lua][combat-completion][action-runtime]")
{
    using namespace bahamut::map;
    const auto dispatch = GENERATE(
        CompletionDispatch::PlayerSpell,
        CompletionDispatch::PlayerAutoAttack,
        CompletionDispatch::MobSpell,
        CompletionDispatch::MobAutoAttack);
    CompletionHost    fixture(dispatch);
    const std::string target  = std::to_string(fixture.targetActorId);
    const auto        findRow = [](const MapLuaRuntimeStatus& status)
    {
        const auto row = std::find_if(status.runtimeActions.begin(), status.runtimeActions.end(), [](const MapLuaRuntimeAction& action)
                                      {
                                          return action.kind == MapLuaRuntimeActionKind::PushActionResult;
                                      });
        REQUIRE(row != status.runtimeActions.end());
        return *row;
    };

    SECTION("a completed row and MP write are accepted")
    {
        fixture.Install(fixture.Record(37U, 17U));
        const MapLuaRuntimeStatus status = fixture.Dispatch();
        INFO(status.message);
        REQUIRE(status.Succeeded());
        CHECK(status.executed);
        CHECK(CountResultRows(status, 37U) == 1U);
        if (fixture.IsPlayer())
        {
            CHECK(CountSourceMpWrites(status, 17U) == 1U);
        }
        CHECK(fixture.RetainedCoroutines() == 0U);
    }

    SECTION("a completed empty function is an executed success")
    {
        fixture.Install("battleContractCalls = (battleContractCalls or 0) + 1");
        const MapLuaRuntimeStatus status = fixture.Dispatch();
        INFO(status.message);
        REQUIRE(status.Succeeded());
        CHECK(status.executed);
        CHECK(status.runtimeActions.empty());
        CHECK(fixture.Calls() == 1);
    }

    SECTION("a legitimate miss row stays a completed output")
    {
        fixture.Install("source:pushActionResult(" + target + ", 0, 0, false, 0, 30311, 1, 1, 0, 0)");
        const MapLuaRuntimeStatus status = fixture.Dispatch();
        INFO(status.message);
        REQUIRE(status.Succeeded());
        REQUIRE(status.executed);
        const MapLuaRuntimeAction row = findRow(status);
        CHECK(row.actionAmount == 0U);
        CHECK(row.actionHasResultFields);
        CHECK(row.actionTextId == 30311U);
        CHECK_FALSE(row.actionNoDamage);
        CHECK_FALSE(row.actionLanded);
    }

    SECTION("a withheld gathering status row is dropped at ingestion")
    {
        // 0x20000000 | 230109 is the gain row of Gathering Favor; 0x20000000 | 223239 is an ordinary status.
        fixture.Install(
            "source:pushActionResult(" + target + ", 0, 0, false, 537101021, 30328, 1, 1, 1, 1)\n" +
            "source:pushActionResult(" + target + ", 0, 0, false, 537101021, 30328, 1, 1, 1, 1)\n" +
            "source:pushActionResult(" + target + ", 0, 0, false, 536870912 + 223239, 30328, 1, 1, 1, 1)");
        const MapLuaRuntimeStatus status = fixture.Dispatch();
        INFO(status.message);
        REQUIRE(status.Succeeded());
        REQUIRE(status.executed);
        const auto rows = std::count_if(status.runtimeActions.begin(), status.runtimeActions.end(), [](const MapLuaRuntimeAction& action)
                                        {
                                            return action.kind == MapLuaRuntimeActionKind::PushActionResult;
                                        });
        CHECK(rows == 1);
        CHECK(findRow(status).actionEffectId == (0x20000000U | 223239U));
    }

    SECTION("a non-status or damaging row on a withheld id is kept")
    {
        fixture.Install(
            "source:pushActionResult(" + target + ", 0, 0, false, 805306368 + 230109, 30328, 1, 1, 1, 1)\n" +
            "source:pushActionResult(" + target + ", 25, 0, false, 536870912 + 230109, 30328, 1, 1, 0, 1)");
        const MapLuaRuntimeStatus status = fixture.Dispatch();
        INFO(status.message);
        REQUIRE(status.Succeeded());
        REQUIRE(status.executed);
        std::vector<MapLuaRuntimeAction> rows;
        for (const MapLuaRuntimeAction& action : status.runtimeActions)
        {
            if (action.kind == MapLuaRuntimeActionKind::PushActionResult)
            {
                rows.push_back(action);
            }
        }
        REQUIRE(rows.size() == 2U);
        CHECK(rows[0].actionEffectId == (0x30000000U | 230109U));
        CHECK(rows[1].actionEffectId == (0x20000000U | 230109U));
        CHECK(rows[1].actionAmount == 25U);
    }

    SECTION("a call whose only row is withheld completes with no result rows")
    {
        fixture.Install("source:pushActionResult(" + target + ", 0, 0, false, 537101021, 30328, 1, 1, 1, 1)");
        const MapLuaRuntimeStatus status = fixture.Dispatch();
        INFO(status.message);
        REQUIRE(status.Succeeded());
        CHECK(status.executed);
        const auto rows = std::count_if(status.runtimeActions.begin(), status.runtimeActions.end(), [](const MapLuaRuntimeAction& action)
                                        {
                                            return action.kind == MapLuaRuntimeActionKind::PushActionResult;
                                        });
        CHECK(rows == 0);
        CHECK(fixture.RetainedCoroutines() == 0U);
    }

    SECTION("a landed no-damage row stays a completed output")
    {
        fixture.Install("source:pushActionResult(" + target + ", 0, 0, false, 1610612736, 0, 1, 1, 1, 1)");
        const MapLuaRuntimeStatus status = fixture.Dispatch();
        INFO(status.message);
        REQUIRE(status.Succeeded());
        REQUIRE(status.executed);
        const MapLuaRuntimeAction row = findRow(status);
        CHECK(row.actionAmount == 0U);
        CHECK(row.actionHasResultFields);
        CHECK(row.actionEffectId == 1610612736U);
        CHECK(row.actionNoDamage);
        CHECK(row.actionLanded);
    }
}

TEST_CASE("real battle postprocessing failures discard primary output", "[map][lua][combat-completion][action-runtime]")
{
    using namespace bahamut::map;

    SECTION("an invalid primary recast override rejects the whole call")
    {
        CompletionHost fixture(CompletionDispatch::PlayerSpell);
        for (const std::string_view value : { "-1", "math.huge", "4294967296" })
        {
            CAPTURE(value);
            fixture.Install(fixture.Record(37U, 17U) + "return " + std::string(value));
            const MapLuaRuntimeStatus rejected = fixture.Dispatch();
            INFO(rejected.message);
            CheckRejectedBattleStatus(rejected);
            CHECK(fixture.RetainedCoroutines() == 0U);
        }
        fixture.Install(fixture.Record(37U, 17U) + "return 2500");
        const MapLuaRuntimeStatus accepted = fixture.Dispatch();
        INFO(accepted.message);
        REQUIRE(accepted.Succeeded());
        REQUIRE(accepted.executed);
        CHECK(CountResultRows(accepted, 37U) == 1U);
        const auto recast = std::find_if(accepted.runtimeActions.begin(), accepted.runtimeActions.end(), [](const MapLuaRuntimeAction& action)
                                         {
                                             return action.kind == MapLuaRuntimeActionKind::BattleCommandSetRecast;
                                         });
        REQUIRE(recast != accepted.runtimeActions.end());
        CHECK(recast->actionCommandId == 27355U);
        CHECK(recast->battleCommandRecastMs == 2500U);
    }

    SECTION("a Fists of Wind recast hook that does not complete rejects the primary output")
    {
        CompletionHost fixture(CompletionDispatch::PlayerSpell);
        fixture.request.commandType      = BattleCommandType::WeaponSkill;
        fixture.request.commandId        = 27150U;
        fixture.request.scriptName       = "actions/weaponskills/fast_blade";
        fixture.scriptPath               = fixture.request.scriptName;
        fixture.stats.skillRecastSeconds = 10U;
        StatusEffect wind;
        wind.id         = ToEffectId(23211U);
        wind.durationMs = 60000U;
        REQUIRE(fixture.session.statusEffects.Add(wind) == AddResult::Applied);
        const auto lastRecast = [](const MapLuaRuntimeStatus& status)
        {
            std::optional<std::uint32_t> recast;
            for (const MapLuaRuntimeAction& action : status.runtimeActions)
            {
                if (action.kind == MapLuaRuntimeActionKind::BattleCommandSetRecast)
                {
                    recast = action.battleCommandRecastMs;
                }
            }
            return recast;
        };

        fixture.Install(fixture.Record(37U, 17U) + "return 5000");
        const MapLuaRuntimeStatus original = fixture.Dispatch();
        INFO(original.message);
        REQUIRE(original.Succeeded());
        REQUIRE(original.executed);
        CHECK(lastRecast(original) == std::optional<std::uint32_t>{ 4000U });

        REQUIRE(fixture.host.LoadScriptCached("effects/fists_of_wind").Succeeded());
        const std::array<std::string_view, 4> replacements = {
            "function(effect, owner, command, actionContainer) coroutine.yield('_WAIT_SIGNAL', 'battleContract') end",
            "function(effect, owner, command, actionContainer) error('battleContract') end",
            "function(effect, owner, command, actionContainer) command.recastTimeMs = -1 end",
            "nil",
        };
        for (const std::string_view replacement : replacements)
        {
            CAPTURE(replacement);
            fixture.state.script("bahamut.scriptCache._byScriptPath['effects/fists_of_wind'].onCommandStart = " + std::string(replacement));
            const MapLuaRuntimeStatus rejected = fixture.Dispatch();
            INFO(rejected.message);
            CheckRejectedBattleStatus(rejected);
            CHECK(fixture.RetainedCoroutines() == 0U);
        }
    }

    SECTION("a normal ranger Raging Strike hook that does not complete rejects the primary output")
    {
        CompletionHost fixture(CompletionDispatch::MobAutoAttack);
        ConfigureNormalRanger(fixture);
        const auto* holder = fixture.mob.statusEffects.Get(ToEffectId(23221U));
        REQUIRE(holder != nullptr);
        const std::uint64_t generation = holder->instanceGeneration;
        REQUIRE(generation != 0U);
        fixture.Install(fixture.Record(37U, 17U) + "source:onNormalActionHit(command.commandId, target.actorId)");
        REQUIRE(fixture.host.LoadScriptCached("effects/raging_strike2").Succeeded());
        fixture.state.script("ragingStrikeOnHit = bahamut.scriptCache._byScriptPath['effects/raging_strike2'].onHit");

        // The completed hook raises the tier by one through the held instance, and the holder stays at tier 0.
        const auto checkCompleted = [&]
        {
            const MapLuaRuntimeStatus completed = fixture.Dispatch();
            INFO(completed.message);
            REQUIRE(completed.Succeeded());
            REQUIRE(completed.executed);
            CHECK(CountResultRows(completed, 37U) == 1U);
            REQUIRE(CountStatusUpdates(completed) == 1U);
            const auto update = std::find_if(completed.runtimeActions.begin(), completed.runtimeActions.end(), [](const MapLuaRuntimeAction& action)
                                             {
                                                 return action.kind == MapLuaRuntimeActionKind::StatusEffectUpdate;
                                             });
            REQUIRE(update != completed.runtimeActions.end());
            CHECK(update->actorId == fixture.mob.actorId);
            CHECK(update->statusEffectId == 223221U);
            CHECK(update->statusUpdateField == MapLuaStatusUpdateField::Tier);
            CHECK(update->statusUpdateValue == 1U);
            CHECK(update->statusExpectedInstanceGeneration == generation);
            CHECK(update->statusUpdateHasIdentity);
            const auto* live = fixture.mob.statusEffects.Get(ToEffectId(23221U));
            REQUIRE(live != nullptr);
            CHECK(live->tier == 0U);
            CHECK(live->instanceGeneration == generation);
            CHECK(fixture.RetainedCoroutines() == 0U);
        };
        checkCompleted();

        const std::array<std::string_view, 3> replacements = {
            "function(effect, attacker, defender, skill, action, actionContainer) coroutine.yield('_WAIT_SIGNAL', 'battleContract') end",
            "function(effect, attacker, defender, skill, action, actionContainer) error('battleContract') end",
            "nil",
        };
        for (const std::string_view replacement : replacements)
        {
            CAPTURE(replacement);
            fixture.state.script("bahamut.scriptCache._byScriptPath['effects/raging_strike2'].onHit = " + std::string(replacement));
            const MapLuaRuntimeStatus rejected = fixture.Dispatch();
            INFO(rejected.message);
            CheckRejectedBattleStatus(rejected);
            CHECK(fixture.RetainedCoroutines() == 0U);
            const auto* live = fixture.mob.statusEffects.Get(ToEffectId(23221U));
            REQUIRE(live != nullptr);
            CHECK(live->tier == 0U);
            CHECK(live->instanceGeneration == generation);
        }

        // The same host accepts the restored hook again.
        fixture.state.script("bahamut.scriptCache._byScriptPath['effects/raging_strike2'].onHit = ragingStrikeOnHit");
        checkCompleted();
    }

    SECTION("a completed Freeze without its signed cut rejects the primary output")
    {
        CompletionHost fixture(CompletionDispatch::PlayerSpell);
        fixture.request.commandId    = 27319U;
        fixture.request.scriptName   = "actions/spells/freeze";
        fixture.request.enmityCutMax = 720U;
        fixture.scriptPath           = fixture.request.scriptName;
        fixture.Install(fixture.Record(37U, 17U));
        const MapLuaRuntimeStatus rejected = fixture.Dispatch();
        INFO(rejected.message);
        CheckRejectedBattleStatus(rejected);
        CHECK(fixture.RetainedCoroutines() == 0U);
    }

    SECTION("a Freeze enmity cut must fit its declared limit and stand alone")
    {
        CompletionHost fixture(CompletionDispatch::PlayerSpell);
        fixture.request.commandId    = 27319U;
        fixture.request.scriptName   = "actions/spells/freeze";
        fixture.request.enmityCutMax = 720U;
        fixture.scriptPath           = fixture.request.scriptName;

        // The control: one cut at the limit is accepted.
        fixture.Install(fixture.Record(37U, 17U) + "target.enmityContainer.updateEnmity(source, -720)\n");
        const MapLuaRuntimeStatus accepted = fixture.Dispatch();
        INFO(accepted.message);
        REQUIRE(accepted.Succeeded());
        CHECK(std::count_if(accepted.runtimeActions.begin(), accepted.runtimeActions.end(), [](const MapLuaRuntimeAction& action)
                            {
                                return action.kind == MapLuaRuntimeActionKind::ContentActorEnmityCut && action.actionEnmityDelta == -720;
                            }) == 1);

        // One point over the limit, or a second cut beside a valid one, rejects the command.
        const std::string overLimit = "target.enmityContainer.updateEnmity(source, -721)\n";
        for (const std::string& cuts : { overLimit, "target.enmityContainer.updateEnmity(source, -720)\n" + overLimit })
        {
            CAPTURE(cuts);
            fixture.Install(fixture.Record(37U, 17U) + cuts);
            const MapLuaRuntimeStatus rejected = fixture.Dispatch();
            INFO(rejected.message);
            CheckRejectedBattleStatus(rejected);
            CHECK(fixture.RetainedCoroutines() == 0U);
        }
    }
}

TEST_CASE("real battle host retention observation finds live waits", "[map][lua][combat-completion][action-runtime]")
{
    bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
    sol::state_view       state(host.RawState());
    state.script("function battleContractProbe() coroutine.yield('_WAIT_SIGNAL', 'battleContractProbe') end");
    const auto probe = host.StartGlobalCoroutine("battleContractProbe", std::span<const bahamut::lua::LuaCallbackArgument>{});
    REQUIRE(probe.Succeeded());
    CHECK_FALSE(probe.completed);
    REQUIRE(probe.coroutineId != 0U);
    REQUIRE(host.HasCoroutine(probe.coroutineId));

    SECTION("an explicit release leaves nothing to cancel")
    {
        REQUIRE(host.ReleaseCoroutine(probe.coroutineId).Succeeded());
        CHECK_FALSE(host.HasCoroutine(probe.coroutineId));
        std::size_t callbacks = 0U;
        CHECK(host.CancelCoroutinesBeforeGeneration(host.ScriptGeneration() + 1U, [&](std::uint64_t, std::string_view)
                                                    {
                                                        ++callbacks;
                                                    }) == 0U);
        CHECK(callbacks == 0U);
    }

    SECTION("generation cancellation reports exactly the observed ID")
    {
        std::vector<std::uint64_t> cancelled;
        CHECK(host.CancelCoroutinesBeforeGeneration(host.ScriptGeneration() + 1U, [&](std::uint64_t id, std::string_view)
                                                    {
                                                        cancelled.push_back(id);
                                                    }) == 1U);
        CHECK(cancelled == std::vector<std::uint64_t>{ probe.coroutineId });
        CHECK_FALSE(host.HasCoroutine(probe.coroutineId));
    }
}

namespace
{

struct CuragaOutcome
{
    std::uint32_t              sourceActorId = 0U;
    std::vector<std::uint32_t> amounts;
    std::vector<std::uint32_t> hpAfter;
    std::uint32_t              mpQuote = 0U;
    std::uint32_t              mpSpent = 0U;
    std::string                projection;
    bool                       excruciateHeld = false;
};

// One real Curaga cast by a Conjurer with one party peer, both at 1000 of 10000 HP.
// A nonzero excruciateTicks gives the caster Excruciate with that many ticks.
CuragaOutcome CastRealCuraga(const std::uint64_t now, const std::uint32_t excruciateTicks = 0U)
{
    using namespace bahamut::map;
    constexpr std::uint16_t kCuraga      = 27348U;
    constexpr std::uint32_t kExcruciate  = 223231U;
    const EffectId          excruciateId = ToEffectId(kExcruciate - kCharacterStatusEffectIdBase);
    auto                    seed         = luaFixtures::MakeSession();
    seed.character->statusEffects.clear();
    auto peerCharacter = *seed.character;
    peerCharacter.id   = 0x200U;
    peerCharacter.name = "Curaga Peer";
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    dbInterface.db.AddCharacter(peerCharacter);
    auto                  zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime     lua(host);
    SeededMapRuntime      runtime(zones, lua);
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    REQUIRE(runtime.ProcessSessionBegin({ peerCharacter.id, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    auto* peer   = runtime.Sessions().GetSession(peerCharacter.id);
    REQUIRE(player != nullptr);
    REQUIRE(peer != nullptr);
    REQUIRE(player->character.has_value());
    REQUIRE(peer->character.has_value());
    PrepareSpellCaster(runtime, *player);
    auto& character                          = *player->character;
    character.currentJob                     = bahamut::kNoClassId;
    character.parameters.healingMagicPotency = 1000U;
    character.parameters.mind                = 0U;
    character.parameters.vitality            = 0U;
    character.acquiredCommands               = { kCuraga };
    character.hotbar.entries                 = { { 0U, kCuraga, 0U } };
    peer->character->position                = { 1.0, 0.0, 0.0, 0.0 };
    peer->character->actorState              = bahamut::protocol::map::kSetActorStateActive;
    peer->statusEffects.RemoveAll();
    peer->character->statusEffects.clear();
    player->statusEffects.RemoveAll();
    character.statusEffects.clear();
    player->currentParty = MapPartyState{ 1U, player->ActorId(), { player->ActorId(), peer->ActorId() } };
    peer->currentParty   = player->currentParty;
    for (auto* member : { player, peer })
    {
        const auto plan = PlanLoginZoneIn(*member, zones);
        REQUIRE(plan.Succeeded());
        REQUIRE(runtime.Players().AddOrMovePlayer(*member, plan).Succeeded());
    }
    player->actorModifiers.clear();
    player->healingMagicPotency = 1000U;
    player->mind                = 0U;
    player->vitality            = 0U;
    character.parameters.hp = character.parameters.mp = 1000U;
    character.parameters.hpMax                        = 10000U;
    character.parameters.mpMax                        = 1000U;
    peer->character->parameters.hp                    = 1000U;
    peer->character->parameters.hpMax                 = 10000U;
    if (excruciateTicks != 0U)
    {
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kExcruciate, 1U, 0U, 600U, 3U).Succeeded());
        REQUIRE(player->statusEffects.Get(excruciateId) != nullptr);
        StatusEffect ticked = *player->statusEffects.Get(excruciateId);
        ticked.tickCount    = excruciateTicks;
        REQUIRE(player->statusEffects.Remove(excruciateId));
        REQUIRE(player->statusEffects.Add(ticked) == AddResult::Applied);
    }
    sol::state_view state(host.RawState());
    REQUIRE(host.LoadScriptCached("actions/spells/curaga").Succeeded());
    // The cast roll, not math.random, varies the pool; the wrapper records each staged projection.
    state.script(R"(
        math.random = function() error('Curaga must use its cast roll') end
        curagaProjection = ''
        local script = bahamut.scriptCache._byScriptPath['actions/spells/curaga']
        local original = script.onBattleCommand
        script.onBattleCommand = function(source, target, command)
            curagaProjection = curagaProjection .. string.format('%d,%d,%d,%d,%d,%d,%d,%d;',
                command.aoeTargetIndex, command.targetCount,
                tonumber(command.sourceActorId) or -1, tonumber(command.queuedAt) or -1,
                command.aoeTargetHp[1], command.aoeTargetHp[2],
                command.aoeTargetMaxHp[1], command.aoeTargetMaxHp[2])
            return original(source, target, command)
        end
    )");

    const std::uint32_t mpBefore = character.parameters.mp;
    const auto          started  = runtime.ProcessCommandRequest(player->sessionId, kCuraga, player->ActorId(), now);
    INFO(ToString(started.error));
    REQUIRE(started.Succeeded());
    REQUIRE(player->activeBattleCommand.CurrentRequest().effectiveMpQuote.has_value());
    CuragaOutcome outcome;
    outcome.sourceActorId = player->ActorId();
    outcome.mpQuote       = *player->activeBattleCommand.CurrentRequest().effectiveMpQuote;
    const auto spec       = runtime.BattleCommands().Lookup(kCuraga);
    REQUIRE(spec.has_value());
    const auto done = runtime.TickBattleCommandsAt(player->sessionId, now + spec->castTimeMs + 1000U);
    REQUIRE(done.Succeeded());
    REQUIRE(done.finalized);
    const auto rows = ReadCommandResultRows(done.clientSends);
    for (const std::uint32_t targetId : { player->ActorId(), peer->ActorId() })
    {
        CAPTURE(targetId);
        const auto isRow = [&](const ObservedCommandRow& row)
        {
            return row.commandId == kCuraga && row.targetActorId == targetId;
        };
        CHECK(std::count_if(rows.begin(), rows.end(), isRow) == 1);
        const auto row = std::find_if(rows.begin(), rows.end(), isRow);
        REQUIRE(row != rows.end());
        outcome.amounts.push_back(row->amount);
    }
    outcome.hpAfter        = { player->Hp(), peer->Hp() };
    outcome.mpSpent        = mpBefore - character.parameters.mp;
    outcome.projection     = state["curagaProjection"].get<std::string>();
    outcome.excruciateHeld = player->statusEffects.Has(excruciateId);
    return outcome;
}

} // namespace

TEST_CASE("real player callback failure cancels the whole native command", "[map][lua][combat-completion][action-runtime]")
{
    using namespace bahamut::map;
    constexpr auto          flash            = static_cast<std::uint32_t>(bahamut::Action::Flash);
    constexpr std::uint32_t kEnhancedFlash   = 27161U;
    constexpr std::uint32_t kEnhancedFlashII = 27162U;
    const std::size_t       ending           = GENERATE(std::size_t{ 0 }, std::size_t{ 3 }, std::size_t{ 4 });
    CAPTURE(kIncompleteBattleEndings[ending].name);
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    auto& character                     = *player->character;
    character.parameters.mainSkill      = bahamut::ClassId::Gla;
    character.parameters.mainSkillLevel = 50U;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Gla, 50U));
    character.currentJob    = bahamut::kNoClassId;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
    character.position                                   = {};
    character.acquiredCommands                           = { flash, kEnhancedFlash, kEnhancedFlashII };
    character.hotbar.classId                             = bahamut::ClassId::Gla;
    character.hotbar.entries                             = { { 0U, flash, 0U } };
    player->statusEffects.RemoveAll();
    runtime.Commands() = LoadCommandAcquisition();
    for (const auto& ability : LoadAbilitiesList())
    {
        auto spec = ability.battle;
        LoadBattleCommandAoeOverride(host, spec);
        REQUIRE(runtime.BattleCommands().Register(ability.id, std::move(spec)));
    }
    const auto login = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
    // Enhanced Flash II centers the circle on the target: the near mob is 5 from it, the far mob 12, against the row's 8.
    constexpr std::uint32_t primaryId = 0x40001001U;
    constexpr std::uint32_t nearId    = 0x40001002U;
    constexpr std::uint32_t farId     = 0x40001003U;
    const std::array        placements{ std::pair{ primaryId, CharacterPosition{ 3.0, 0.0, 0.0, 0.0 } },
                                        std::pair{ nearId, CharacterPosition{ 3.0, 0.0, 5.0, 0.0 } },
                                        std::pair{ farId, CharacterPosition{ 3.0, 0.0, 12.0, 0.0 } } };
    for (const auto& [mobId, position] : placements)
    {
        auto& mob  = runtime.Mobs().GetOrCreate(mobId);
        mob.zoneId = player->zoneId;
        mob.hp = mob.hpMax = 100000U;
        mob.level          = 51U;
        mob.evasion        = 0U;
        mob.position       = position;
        mob.homePosition   = position;
        mob.isHostile      = true;
        mob.noExperience   = true;
        mob.currentAIState = MobAIState::Engaged;
    }
    player->accuracy = 1000U;
    sol::state_view state(host.RawState());
    REQUIRE(host.LoadScriptCached("actions/abilities/flash").Succeeded());
    // Every draw lands. The wrapper runs the original leaf for each target, then ends the second call incomplete.
    state.script(
        "flashCalls = 0\n"
        "flashFail = true\n"
        "flashOrder = ''\n"
        "math.random = function() return 0.0 end\n"
        "local script = bahamut.scriptCache._byScriptPath['actions/abilities/flash']\n"
        "local original = script.onBattleCommand\n"
        "script.onBattleCommand = function(source, target, command)\n"
        "    flashCalls = flashCalls + 1\n"
        "    flashOrder = flashOrder .. string.format('%d,', target.actorId)\n"
        "    local result = original(source, target, command)\n"
        "    if flashFail and flashCalls == 2 then\n"
        "        " +
        std::string(kIncompleteBattleEndings[ending].lua) +
        "\n"
        "    end\n"
        "    return result\n"
        "end");
    const auto enmityFor = [&](const std::uint32_t mobId)
    {
        return runtime.Mobs().Get(mobId)->enmity.EnmityForEntity(player->ActorId()).value_or(0.0);
    };
    const auto blinded = [&](const std::uint32_t mobId) -> const StatusEffect*
    {
        return runtime.Mobs().Get(mobId)->statusEffects.Get(ToEffectId(static_cast<std::uint32_t>(bahamut::StatusEffect::Blind) - kCharacterStatusEffectIdBase));
    };

    REQUIRE(runtime.ProcessCommandRequest(player->sessionId, flash, primaryId, 20000U).Succeeded());
    const auto failed = runtime.TickBattleCommandsAt(player->sessionId, 22000U);
    REQUIRE(failed.Succeeded());
    CHECK_FALSE(failed.finalized);
    CHECK_FALSE(failed.resultSent);
    CHECK(ReadCommandResultRows(failed.clientSends).empty());
    // The Lua counters are not rolled back: both reached mobs were dispatched in primary, near order.
    CHECK(state["flashCalls"].get<int>() == 2);
    CHECK(state["flashOrder"].get<std::string>() == std::to_string(primaryId) + "," + std::to_string(nearId) + ",");
    for (const std::uint32_t mobId : { primaryId, nearId, farId })
    {
        CAPTURE(mobId);
        CHECK(enmityFor(mobId) == 0.0);
        CHECK(blinded(mobId) == nullptr);
    }
    CHECK(player->battleCommandReadyAt.empty());
    CHECK(player->lastBattleCommandId == 0U);
    CHECK(player->activeBattleCommand.CurrentState() == BattleCommandState::Idle);
    CHECK(RetainedHostCoroutines(host) == 0U);

    // A fresh command on the same host dispatches completed callbacks and applies both reached mobs.
    state.script("flashFail = false\nflashOrder = ''");
    player->activeBattleCommand.Cancel(40000U);
    player->battleCommandReadyAt.erase(flash);
    REQUIRE(runtime.ProcessCommandRequest(player->sessionId, flash, primaryId, 60000U).Succeeded());
    const auto retried = runtime.TickBattleCommandsAt(player->sessionId, 62000U);
    REQUIRE(retried.Succeeded());
    CHECK(state["flashCalls"].get<int>() == 4);
    CHECK(state["flashOrder"].get<std::string>() == std::to_string(primaryId) + "," + std::to_string(nearId) + ",");
    constexpr double enmity = 380.0;
    CHECK(enmityFor(primaryId) == enmity);
    CHECK(enmityFor(nearId) == enmity);
    CHECK(enmityFor(farId) == 0.0);
    REQUIRE(blinded(primaryId) != nullptr);
    REQUIRE(blinded(nearId) != nullptr);
    CHECK(blinded(farId) == nullptr);
    CHECK(blinded(primaryId)->durationMs == 10000U);
    const auto rows = ReadCommandResultRows(retried.clientSends);
    for (const std::uint32_t mobId : { primaryId, nearId })
    {
        CAPTURE(mobId);
        const auto isRow = [&](const ObservedCommandRow& row)
        {
            return row.commandId == flash && row.targetActorId == mobId;
        };
        CHECK(std::count_if(rows.begin(), rows.end(), isRow) == 1);
        const auto row = std::find_if(rows.begin(), rows.end(), isRow);
        REQUIRE(row != rows.end());
        CHECK(row->textId == 30101U);
    }
    CHECK(RetainedHostCoroutines(host) == 0U);
}

TEST_CASE("real manual shot wait cannot reach arrow persistence", "[map][lua][combat-completion][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kHeavyShot = 27228U;
    constexpr std::uint32_t kMobId     = 0x40001001U;
    const std::size_t       ending     = GENERATE(std::size_t{ 0 }, std::size_t{ 4 });
    CAPTURE(kIncompleteBattleEndings[ending].name);
    const auto items = QueryItems{}.GetItems();
    REQUIRE(items.Succeeded());
    auto  seed                        = luaFixtures::MakeSession();
    auto& initial                     = *seed.character;
    initial.parameters.mainSkill      = bahamut::ClassId::Arc;
    initial.parameters.mainSkillLevel = initial.classLevels.arc = 50;
    initial.currentJob                                          = bahamut::kNoClassId;
    initial.statusEffects.clear();
    initial.itemPackages.clear();
    initial.itemPackages.push_back({ kCharacterItemPackageNormal });
    initial.itemPackages.back().items = {
        { 9100, 4070001, 1, 1, std::nullopt, std::nullopt },
        { 9101, 3920016, 17, 1, std::nullopt, std::nullopt },
        { 9102, 3920016, 29, 1, std::nullopt, std::nullopt }
    };
    initial.activeEquipment.entries = { { 0, 9100, 4070001, 0 }, { 5, 9101, 3920016, 1 } };
    initial.activeEquipment.classId = bahamut::ClassId::Arc;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(initial);
    auto                                                      zones = luaFixtures::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host(luaFixtures::ProjectScriptsRoot());
    LuaHostMapRuntime                                         lua(host, {}, {}, items.entries);
    SeededMapRuntime                                          runtime(zones, lua);
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    auto& character         = *player->character;
    character.actorState    = bahamut::protocol::map::kSetActorStateActive;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.parameters.mp = character.parameters.mpMax = 300U;
    character.parameters.tp                              = 1500U;
    runtime.Commands()                                   = LoadCommandAcquisition();
    for (const auto& row : LoadAbilitiesList())
    {
        REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
    }
    for (const auto& row : LoadWeaponSkillsList())
    {
        REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
    }
    auto& mob  = runtime.Mobs().GetOrCreate(kMobId);
    mob.zoneId = player->zoneId;
    mob.hp = mob.hpMax = 1000U;
    mob.isHostile      = true;
    mob.position       = character.position;
    sol::state_view state(host.RawState());
    REQUIRE(host.LoadScriptCached("actions/weaponskills/heavy_shot").Succeeded());
    // The valid row and MP prefix is recorded before the shot callback ends incomplete.
    state.script(
        "shotCalls = 0\n"
        "shotFail = true\n"
        "math.random = function() return 0.5 end\n"
        "local script = bahamut.scriptCache._byScriptPath['actions/weaponskills/heavy_shot']\n"
        "script.onBattleCommand = function(source, target, command)\n"
        "    shotCalls = shotCalls + 1\n"
        "    source:pushActionResult(target.actorId, 75, 0, false)\n"
        "    source:setMP(77)\n"
        "    if shotFail then\n"
        "        " +
        std::string(kIncompleteBattleEndings[ending].lua) +
        "\n"
        "    end\n"
        "end");
    const auto quantity = [&](const std::uint64_t serverItemId) -> std::uint32_t
    {
        for (const auto& package : character.itemPackages)
        {
            for (const auto& item : package.items)
            {
                if (item.serverItemId == serverItemId)
                {
                    return item.quantity;
                }
            }
        }
        return 0U;
    };
    const auto arrowStillLinked = [&]
    {
        return std::any_of(character.activeEquipment.entries.begin(), character.activeEquipment.entries.end(), [](const CharacterEquipmentEntry& entry)
                           {
                               return entry.equipSlot == 5U && entry.serverItemId == 9101U;
                           });
    };
    // Inventory writes after admission: quantity saves, stack deletes and equipment unlinks.
    const auto inventoryWrites = [&](const std::size_t from)
    {
        std::size_t writes = 0U;
        const auto& calls  = dbInterface.db.calls();
        for (std::size_t index = from; index < calls.size(); ++index)
        {
            const std::string_view query = calls[index].query;
            if (query == kUpdateServerItemQuantitySql || query == kUpdateGuardedServerItemQuantitySql ||
                query == kDeleteCharacterInventoryItemSql || query == kDeleteGuardedCharacterInventoryItemSql ||
                query == kUnlinkCharacterInventoryEquipmentSql)
            {
                ++writes;
            }
        }
        return writes;
    };

    REQUIRE(runtime.ProcessCommandRequest(player->sessionId, kHeavyShot, kMobId, 1000U).Succeeded());
    CHECK(quantity(9101U) == 17U);
    const std::size_t admitted = dbInterface.db.calls().size();
    const auto        failed   = runtime.TickBattleCommandsAt(player->sessionId, 10000U);
    REQUIRE(failed.Succeeded());
    CHECK_FALSE(failed.finalized);
    CHECK_FALSE(failed.resultSent);
    CHECK(ReadCommandResultRows(failed.clientSends).empty());
    CHECK(state["shotCalls"].get<int>() == 1);
    CHECK(quantity(9100U) == 1U);
    CHECK(quantity(9101U) == 17U);
    CHECK(quantity(9102U) == 29U);
    CHECK(arrowStillLinked());
    CHECK(inventoryWrites(admitted) == 0U);
    CHECK(character.parameters.tp == 1500U);
    CHECK(character.parameters.mp == 300U);
    CHECK(mob.hp == 1000U);
    CHECK(player->battleCommandReadyAt.empty());
    CHECK(player->lastBattleCommandId == 0U);
    CHECK(RetainedHostCoroutines(host) == 0U);

    // The same host persists exactly one arrow once the callback completes.
    state.script("shotFail = false");
    player->activeBattleCommand.Cancel(20000U);
    player->battleCommandReadyAt.erase(kHeavyShot);
    REQUIRE(runtime.ProcessCommandRequest(player->sessionId, kHeavyShot, kMobId, 30000U).Succeeded());
    const auto finalizedTick = runtime.TickBattleCommandsAt(player->sessionId, 40000U);
    REQUIRE(finalizedTick.Succeeded());
    CHECK(finalizedTick.finalized);
    CHECK(state["shotCalls"].get<int>() == 2);
    CHECK(quantity(9101U) == 16U);
    CHECK(quantity(9102U) == 29U);
    CHECK(character.parameters.tp == 500U);
    CHECK(character.parameters.mp == 77U);
    CHECK(mob.hp == 925U);
    CHECK(RetainedHostCoroutines(host) == 0U);
}

TEST_CASE("real player autoattack wait produces no swing result", "[map][lua][combat-completion][action-runtime]")
{
    using namespace bahamut::map;
    const std::size_t ending = GENERATE(std::size_t{ 0 }, std::size_t{ 3 }, std::size_t{ 4 });
    CAPTURE(kIncompleteBattleEndings[ending].name);
    RealAutoSwing   swing(2U, 15U, 2900U);
    auto&           player = swing.Player();
    sol::state_view state(swing.Host().RawState());
    REQUIRE(swing.Host().LoadScriptCached("actions/auto_attack").Succeeded());
    // The wrapper runs the original leaf, then ends incomplete while autoFail is set.
    state.script(
        "autoCalls = 0\n"
        "autoFail = false\n"
        "local script = bahamut.scriptCache._byScriptPath['actions/auto_attack']\n"
        "local original = script.onBattleCommand\n"
        "script.onBattleCommand = function(source, target, command)\n"
        "    autoCalls = autoCalls + 1\n"
        "    local result = original(source, target, command)\n"
        "    if autoFail then\n"
        "        " +
        std::string(kIncompleteBattleEndings[ending].lua) +
        "\n"
        "    end\n"
        "    return result\n"
        "end");

    const std::uint32_t accepted = swing.Swing();
    REQUIRE(accepted > 0U);
    CHECK(state["autoCalls"].get<int>() == 1);

    const std::uint32_t targetHp   = swing.Mob().hp;
    const std::uint32_t sourceTp   = player.character->parameters.tp;
    const std::uint64_t missWindow = player.timingCommandExpiresAtMs[static_cast<std::size_t>(TimingCommandFlag::Miss)];
    state["autoFail"]              = true;
    const auto failed              = swing.Tick();
    CHECK_FALSE(failed.finalized);
    CHECK(ReadCommandResultRows(failed.clientSends).empty());
    CHECK(state["autoCalls"].get<int>() == 2);
    CHECK(swing.Mob().hp == targetHp);
    CHECK(player.character->parameters.tp == sourceTp);
    CHECK(player.timingCommandExpiresAtMs[static_cast<std::size_t>(TimingCommandFlag::Miss)] == missWindow);
    // The attempted swing still spends its cadence.
    CHECK(player.activeBattleCommand.LastAttackAt() == swing.Clock());
    CHECK(RetainedHostCoroutines(swing.Host()) == 0U);

    // The next due swing on the same host uses the original arithmetic.
    state["autoFail"] = false;
    CHECK(swing.Swing() == accepted);
    CHECK(state["autoCalls"].get<int>() == 3);
    CHECK(RetainedHostCoroutines(swing.Host()) == 0U);
}

TEST_CASE("real AoE callbacks preserve source projections and pooled healing", "[map][lua][combat-completion][action-runtime]")
{
    using namespace bahamut::map;

    SECTION("Blindside forces a critical on the first of two rear Overpower targets")
    {
        constexpr std::uint32_t kOverpower = 27199U;
        constexpr std::uint32_t kFirstId   = 0x40001001U;
        constexpr std::uint32_t kSecondId  = 0x40001002U;
        RealLuaActionRuntime    application;
        auto& [seed, dbInterface, zones, host, lua, runtime] = application;
        auto losses                                          = LoadStatusEffectCatalog();
        REQUIRE(losses.Succeeded());
        runtime.SetStatusEffectCatalog(std::move(losses.catalog));
        REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
        auto* player = runtime.Sessions().GetSession(seed.sessionId);
        REQUIRE(player != nullptr);
        REQUIRE(player->character.has_value());
        auto& character                     = *player->character;
        character.parameters.mainSkill      = bahamut::ClassId::Mrd;
        character.parameters.mainSkillLevel = 50U;
        REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Mrd, 50U));
        character.currentJob    = bahamut::kNoClassId;
        character.parameters.hp = character.parameters.hpMax = 1000U;
        character.parameters.tp                              = 3000U;
        character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
        // Facing +x toward both mobs.
        character.position         = { 0.0, 0.0, 0.0, std::numbers::pi / 2.0 };
        character.acquiredCommands = { kOverpower };
        character.hotbar.classId   = bahamut::ClassId::Mrd;
        character.hotbar.entries   = { { 0U, kOverpower, 0U } };
        player->statusEffects.RemoveAll();
        character.statusEffects.clear();
        runtime.Commands() = LoadCommandAcquisition();
        for (const auto& skill : LoadWeaponSkillsList())
        {
            REQUIRE(runtime.BattleCommands().Register(skill.id, skill.battle));
        }
        const auto login = PlanLoginZoneIn(*player, zones);
        REQUIRE(login.Succeeded());
        REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
        player->accuracy          = 1000U;
        player->criticalHitRating = 0U;
        player->actorModifiers.clear();
        constexpr auto kBlindside = static_cast<std::uint32_t>(bahamut::StatusEffect::Blindside);
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kBlindside, 1U, 0U, 30U, 0U).Succeeded());
        REQUIRE(player->statusEffects.Has(ToEffectId(kBlindside - kCharacterStatusEffectIdBase)));
        // Both mobs face away from the caster, so each swing lands on the rear.
        const std::array placements{ std::pair{ kFirstId, CharacterPosition{ 2.0, 0.0, 0.0, std::numbers::pi / 2.0 } },
                                     std::pair{ kSecondId, CharacterPosition{ 3.0, 0.0, 0.5, std::numbers::pi / 2.0 } } };
        for (const auto& [mobId, position] : placements)
        {
            auto& mob  = runtime.Mobs().GetOrCreate(mobId);
            mob.zoneId = player->zoneId;
            mob.hp = mob.hpMax     = 100000U;
            mob.level              = 50U;
            mob.evasion            = 0U;
            mob.criticalHitEvasion = 0U;
            mob.position           = position;
            mob.homePosition       = position;
            mob.isHostile          = true;
            mob.noExperience       = true;
            mob.currentAIState     = MobAIState::Engaged;
        }
        sol::state_view state(host.RawState());
        REQUIRE(host.LoadScriptCached("actions/weaponskills/overpower").Succeeded());
        // The projection of each staged dispatch: target, forced critical, target index and count.
        state.script(R"(
            math.random = function() return 0.5 end
            overpowerProjection = ''
            local script = bahamut.scriptCache._byScriptPath['actions/weaponskills/overpower']
            local original = script.onBattleCommand
            script.onBattleCommand = function(source, target, command)
                overpowerProjection = overpowerProjection .. string.format('%d:%d:%d:%d;',
                    target.actorId, command.sourceForcedCritical, command.aoeTargetIndex, command.targetCount)
                return original(source, target, command)
            end
        )");
        const auto spec = runtime.BattleCommands().Lookup(kOverpower);
        REQUIRE(spec.has_value());
        // Overpower answers a timing condition; hold its window open for the press.
        if (spec->procRequirement != 0U)
        {
            player->timingCommandExpiresAtMs[spec->procRequirement - 1U] = 1000000U;
        }
        const auto started = runtime.ProcessCommandRequest(player->sessionId, kOverpower, kFirstId, 20000U);
        INFO(ToString(started.error));
        REQUIRE(started.Succeeded());
        const auto completed = runtime.TickBattleCommandsAt(player->sessionId, 20000U + spec->castTimeMs + 1500U);
        REQUIRE(completed.Succeeded());
        CHECK(state["overpowerProjection"].get<std::string>() ==
              std::to_string(kFirstId) + ":1:1:2;" + std::to_string(kSecondId) + ":0:2:2;");
        const auto rows    = ReadCommandResultRows(completed.clientSends);
        const auto hitText = [&](const std::uint32_t mobId, const std::uint16_t textId)
        {
            return std::count_if(rows.begin(), rows.end(), [&](const ObservedCommandRow& row)
                                 {
                                     return row.commandId == kOverpower && row.targetActorId == mobId && row.textId == textId;
                                 });
        };
        CHECK(hitText(kFirstId, 30302U) == 1);
        CHECK(hitText(kFirstId, 30301U) == 0);
        CHECK(hitText(kSecondId, 30301U) == 1);
        CHECK(hitText(kSecondId, 30302U) == 0);
        CHECK(runtime.Mobs().Get(kFirstId)->hp < 100000U);
        CHECK(runtime.Mobs().Get(kSecondId)->hp < 100000U);
        // One TP payment covers the whole area.
        CHECK(character.parameters.tp == 3000U - (spec->tpCost != 0U ? spec->tpCost : 1000U));
        CHECK_FALSE(player->statusEffects.Has(ToEffectId(kBlindside - kCharacterStatusEffectIdBase)));
        CHECK(RetainedHostCoroutines(host) == 0U);
    }

    SECTION("Curaga keeps one captured pool, source seed and MP quote across the cast")
    {
        const CuragaOutcome seeded             = CastRealCuraga(30000U);
        const CuragaOutcome zero               = CastRealCuraga(0U);
        const auto          expectedProjection = [](const CuragaOutcome& outcome, const std::uint64_t queuedAt)
        {
            const std::string tail = "," + std::to_string(outcome.sourceActorId) + "," + std::to_string(queuedAt) + ",1000,1000,10000,10000;";
            return "1,2" + tail + "2,2" + tail;
        };
        for (const auto& [outcome, queuedAt] : { std::pair{ &seeded, std::uint64_t{ 30000 } }, std::pair{ &zero, std::uint64_t{ 0 } } })
        {
            CAPTURE(queuedAt);
            REQUIRE(outcome->amounts.size() == 2U);
            REQUIRE(outcome->hpAfter.size() == 2U);
            // Both holders start at the same HP, so they take equal shares of one pool.
            CHECK(outcome->amounts[0] > 0U);
            CHECK(outcome->amounts[0] == outcome->amounts[1]);
            CHECK(outcome->hpAfter[0] == 1000U + outcome->amounts[0]);
            CHECK(outcome->hpAfter[1] == 1000U + outcome->amounts[1]);
            CHECK(outcome->mpQuote > 0U);
            CHECK(outcome->mpSpent == outcome->mpQuote);
            CHECK(outcome->projection == expectedProjection(*outcome, queuedAt));
        }
        // The queue time seeds the cast rolls; math.random cannot, so the two casts differ.
        CHECK(seeded.amounts != zero.amounts);
    }
}

// Excruciate adds critical rating per tick and the first critical heal spends it.
// Every member's dispatch is staged before that removal applies, so each reads
// the same rating and the whole cast crits together.
TEST_CASE("real Curaga with Excruciate rolls one critical for every member and spends it once", "[map][lua][spells][party-actions][action-runtime]")
{
    using namespace bahamut::map;
    // This queue time makes the cast roll 15.2 percent: above the 7.5 percent
    // base critical rate, below the 23.5 percent that four ticks (rating 100) reach.
    constexpr std::uint64_t kQueuedAt = 36000U;
    const CuragaOutcome     plain     = CastRealCuraga(kQueuedAt);
    const CuragaOutcome     ramped    = CastRealCuraga(kQueuedAt, 4U);

    REQUIRE(plain.amounts.size() == 2U);
    REQUIRE(ramped.amounts.size() == 2U);
    CHECK(plain.amounts[0] > 0U);
    CHECK(plain.amounts[0] == plain.amounts[1]);
    // Both holders start at the same HP, so a shared critical gives equal shares;
    // a member that missed the roll the other made would take a smaller one.
    CHECK(ramped.amounts[0] > plain.amounts[0]);
    CHECK(ramped.amounts[0] == ramped.amounts[1]);
    CHECK(ramped.hpAfter[0] == 1000U + ramped.amounts[0]);
    CHECK(ramped.hpAfter[1] == 1000U + ramped.amounts[1]);
    CHECK_FALSE(ramped.excruciateHeld);
}

TEST_CASE("real Steel Cyclone spends the Rampage stacks without modifier writes", "[map][lua][combat-completion][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kSteelCyclone = 27192U;
    constexpr std::uint32_t kRampage2     = 223208U;
    constexpr std::uint32_t kFirstId      = 0x40001001U;
    constexpr std::uint32_t kSecondId     = 0x40001002U;
    RealLuaActionRuntime    application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    auto& character                     = *player->character;
    character.parameters.mainSkill      = bahamut::ClassId::Mrd;
    character.parameters.mainSkillLevel = 50U;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Mrd, 50U));
    character.currentJob    = bahamut::ClassId::War;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.parameters.tp                              = 3000U;
    character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
    // Facing +x toward both mobs.
    character.position         = { 0.0, 0.0, 0.0, std::numbers::pi / 2.0 };
    character.acquiredCommands = { kSteelCyclone };
    character.hotbar.classId   = bahamut::ClassId::Mrd;
    character.hotbar.entries   = { { 0U, kSteelCyclone, 0U } };
    player->statusEffects.RemoveAll();
    character.statusEffects.clear();
    runtime.Commands() = LoadCommandAcquisition();
    for (const auto& skill : LoadWeaponSkillsList())
    {
        REQUIRE(runtime.BattleCommands().Register(skill.id, skill.battle));
    }
    const auto login = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
    player->accuracy          = 1000U;
    player->criticalHitRating = 0U;
    player->actorModifiers.clear();
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kRampage2, 1U, 0U, 60U, 0U).Succeeded());
    const auto* rampage = player->statusEffects.Get(ToEffectId(kRampage2 - kCharacterStatusEffectIdBase));
    REQUIRE(rampage != nullptr);
    REQUIRE(runtime.UpdateActorStatusEffect(player->sessionId, player->ActorId(), kRampage2, MapLuaStatusUpdateField::Extra, 3U, rampage->instanceGeneration, true).Succeeded());
    const auto heldExtra = [&]() -> std::uint64_t
    {
        const auto* held = player->statusEffects.Get(ToEffectId(kRampage2 - kCharacterStatusEffectIdBase));
        return held != nullptr ? held->extra : 0U;
    };
    REQUIRE(heldExtra() == 3U);
    // Two targets inside the caster-centered circle.
    const std::array placements{ std::pair{ kFirstId, CharacterPosition{ 2.0, 0.0, 0.0, 0.0 } },
                                 std::pair{ kSecondId, CharacterPosition{ 3.0, 0.0, 2.0, 0.0 } } };
    for (const auto& [mobId, position] : placements)
    {
        auto& mob  = runtime.Mobs().GetOrCreate(mobId);
        mob.zoneId = player->zoneId;
        mob.hp = mob.hpMax     = 100000U;
        mob.level              = 50U;
        mob.evasion            = 0U;
        mob.criticalHitEvasion = 0U;
        mob.position           = position;
        mob.homePosition       = position;
        mob.isHostile          = true;
        mob.noExperience       = true;
        mob.currentAIState     = MobAIState::Engaged;
    }
    sol::state_view state(host.RawState());
    REQUIRE(host.LoadScriptCached("actions/weaponskills/steel_cyclone").Succeeded());
    // The wrapper records the Rampage extra each staged dispatch reads and the potency factor the start hook applies.
    state.script(R"(
        math.random = function() return 0.5 end
        steelCalls = 0
        steelExtras = ''
        steelFactors = ''
        local script = bahamut.scriptCache._byScriptPath['actions/weaponskills/steel_cyclone']
        local original = script.onWeaponSkillStart
        script.onWeaponSkillStart = function(caster, target, params)
            steelCalls = steelCalls + 1
            local rampage = caster.statusEffects.getStatusEffect(bahamut.statusEffect.RAMPAGE2)
            steelExtras = steelExtras .. string.format('%d,', rampage ~= nil and rampage.getExtra() or -1)
            local before = params.basePotency
            local result = original(caster, target, params)
            steelFactors = steelFactors .. string.format('%.2f,', params.basePotency / before)
            return result
        end
    )");
    const auto started = runtime.ProcessCommandRequest(player->sessionId, kSteelCyclone, kFirstId, 20000U);
    INFO(ToString(started.error));
    REQUIRE(started.Succeeded());
    const auto done = runtime.TickBattleCommandsAt(player->sessionId, 22000U);
    REQUIRE(done.Succeeded());
    // Both staged calls read the three stacks, and the stacks reset with no modifier write.
    CHECK(state["steelCalls"].get<int>() == 2);
    CHECK(state["steelExtras"].get<std::string>() == "3,3,");
    CHECK(state["steelFactors"].get<std::string>() == "1.50,1.50,");
    CHECK(heldExtra() == 0U);
    CHECK(player->actorModifiers.empty());
    CHECK(runtime.Mobs().Get(kFirstId)->hp < 100000U);
    CHECK(runtime.Mobs().Get(kSecondId)->hp < 100000U);
    CHECK(RetainedHostCoroutines(host) == 0U);
}

namespace
{

struct BerserkWeaponskillOutcome
{
    std::uint64_t extra   = 0U;
    std::size_t   damaged = 0U;
};

// Runs one real Marauder weaponskill against two mobs while the caster holds Berserk II.
BerserkWeaponskillOutcome RunBerserkWeaponskill(const std::uint16_t commandId, const bool combo, const std::uint64_t stacks)
{
    using namespace bahamut::map;
    constexpr std::uint32_t kPathOfTheStorm = 27196U;
    constexpr std::uint32_t kBerserk2       = 223207U;
    constexpr std::uint32_t kFirstId        = 0x40001001U;
    constexpr std::uint32_t kSecondId       = 0x40001002U;
    RealLuaActionRuntime    application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    auto& character                     = *player->character;
    character.parameters.mainSkill      = bahamut::ClassId::Mrd;
    character.parameters.mainSkillLevel = 50U;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Mrd, 50U));
    character.currentJob    = bahamut::ClassId::War;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.parameters.tp                              = 3000U;
    character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
    // Facing +x toward both mobs.
    character.position         = { 0.0, 0.0, 0.0, std::numbers::pi / 2.0 };
    character.acquiredCommands = { commandId };
    character.hotbar.classId   = bahamut::ClassId::Mrd;
    character.hotbar.entries   = { { 0U, commandId, 0U } };
    player->statusEffects.RemoveAll();
    character.statusEffects.clear();
    runtime.Commands() = LoadCommandAcquisition();
    for (const auto& skill : LoadWeaponSkillsList())
    {
        REQUIRE(runtime.BattleCommands().Register(skill.id, skill.battle));
    }
    const auto login = PlanLoginZoneIn(*player, zones);
    REQUIRE(login.Succeeded());
    REQUIRE(runtime.Players().AddOrMovePlayer(*player, login).Succeeded());
    player->accuracy          = 1000U;
    player->criticalHitRating = 0U;
    player->actorModifiers.clear();
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kBerserk2, 2U, 0U, 60U, 0U).Succeeded());
    const auto  berserkEffectId = ToEffectId(kBerserk2 - kCharacterStatusEffectIdBase);
    const auto* berserk         = player->statusEffects.Get(berserkEffectId);
    REQUIRE(berserk != nullptr);
    REQUIRE(runtime.UpdateActorStatusEffect(player->sessionId, player->ActorId(), kBerserk2, MapLuaStatusUpdateField::Extra, stacks, berserk->instanceGeneration, true).Succeeded());
    REQUIRE(player->statusEffects.Get(berserkEffectId)->extra == stacks);
    if (combo)
    {
        // Path of the Storm opens the chain that Whirlwind continues.
        constexpr auto kCombo = static_cast<std::uint32_t>(bahamut::StatusEffect::Combo);
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kCombo, 1U, 0U, 12U, 0U).Succeeded());
        player->lastBattleCommandId   = kPathOfTheStorm;
        player->lastBattleCommandAtMs = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    }
    const std::array placements{ std::pair{ kFirstId, CharacterPosition{ 2.0, 0.0, 0.0, 0.0 } },
                                 std::pair{ kSecondId, CharacterPosition{ 3.0, 0.0, 2.0, 0.0 } } };
    for (const auto& [mobId, position] : placements)
    {
        auto& mob  = runtime.Mobs().GetOrCreate(mobId);
        mob.zoneId = player->zoneId;
        mob.hp = mob.hpMax     = 100000U;
        mob.level              = 50U;
        mob.evasion            = 0U;
        mob.criticalHitEvasion = 0U;
        mob.position           = position;
        mob.homePosition       = position;
        mob.isHostile          = true;
        mob.noExperience       = true;
        mob.currentAIState     = MobAIState::Engaged;
    }
    sol::state_view state(host.RawState());
    state.script("math.random = function() return 0.5 end");
    const auto started = runtime.ProcessCommandRequest(player->sessionId, commandId, kFirstId, 20000U);
    INFO(ToString(started.error));
    REQUIRE(started.Succeeded());
    CHECK(player->activeBattleCommand.CurrentRequest().isCombo == combo);
    const auto done = runtime.TickBattleCommandsAt(player->sessionId, 22000U);
    REQUIRE(done.Succeeded());
    const auto* held = player->statusEffects.Get(berserkEffectId);
    REQUIRE(held != nullptr);
    BerserkWeaponskillOutcome outcome;
    outcome.extra = held->extra;
    for (const auto mobId : { kFirstId, kSecondId })
    {
        outcome.damaged += runtime.Mobs().Get(mobId)->hp < 100000U ? 1U : 0U;
    }
    return outcome;
}

} // namespace

TEST_CASE("Godsbane resets held Berserk stacks and its hits add none", "[map][lua][effects][action-runtime]")
{
    constexpr std::uint16_t kGodsbane = 27195U;
    const auto              outcome   = RunBerserkWeaponskill(kGodsbane, false, 3U);
    CHECK(outcome.damaged >= 1U);
    CHECK(outcome.extra == 0U);
}

TEST_CASE("Whirlwind combo reset leaves Berserk at zero across every target", "[map][lua][effects][action-runtime]")
{
    constexpr std::uint16_t kWhirlwind = 27197U;
    const auto              outcome    = RunBerserkWeaponskill(kWhirlwind, true, 3U);
    CHECK(outcome.damaged == 2U);
    CHECK(outcome.extra == 0U);
}

TEST_CASE("Whirlwind without the combo reset still gains a Berserk stack per landed hit", "[map][lua][effects][action-runtime]")
{
    constexpr std::uint16_t kWhirlwind = 27197U;
    const auto              outcome    = RunBerserkWeaponskill(kWhirlwind, false, 3U);
    CHECK(outcome.damaged == 2U);
    CHECK(outcome.extra == 3U + outcome.damaged);
}

TEST_CASE("Berserk clears and Rampage stacks on damage taken, and the extra drives the stat reads", "[map][lua][effects][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kBerserk2 = 223207U;
    constexpr std::uint32_t kRampage2 = 223208U;
    constexpr std::uint32_t kMobId    = 0x40001001U;
    RealLuaActionRuntime    application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    player->character->parameters.hp = player->character->parameters.hpMax = 1000U;
    player->statusEffects.RemoveAll();
    player->character->statusEffects.clear();
    player->actorModifiers.clear();
    const auto held = [&](const std::uint32_t statusId)
    {
        const auto* effect = player->statusEffects.Get(ToEffectId(statusId - kCharacterStatusEffectIdBase));
        REQUIRE(effect != nullptr);
        return effect;
    };
    const auto setExtra = [&](const std::uint32_t statusId, const std::uint64_t extra)
    {
        REQUIRE(runtime.UpdateActorStatusEffect(player->sessionId, player->ActorId(), statusId, MapLuaStatusUpdateField::Extra, extra, held(statusId)->instanceGeneration, true).Succeeded());
    };
    const auto hit = [&](const DamageActionType type)
    {
        REQUIRE(runtime.DamagePlayer(player->sessionId, kMobId, 10U, 10000U, type).Succeeded());
    };
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kBerserk2, 2U, 0U, 60U, 0U).Succeeded());
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kRampage2, 1U, 0U, 60U, 0U).Succeeded());
    setExtra(kBerserk2, 4U);
    CHECK(BerserkAttackModifier(player->statusEffects) == 96);
    CHECK(BerserkDefenseModifier(player->statusEffects) == -80);

    // Damage-over-time pulses neither clear Berserk nor stack Rampage.
    hit(DamageActionType::PoisonPulse);
    CHECK(held(kBerserk2)->extra == 4U);
    CHECK(held(kRampage2)->extra == 0U);
    // A spell clears Berserk but does not stack Rampage.
    hit(DamageActionType::Spell);
    CHECK(held(kBerserk2)->extra == 0U);
    CHECK(held(kRampage2)->extra == 0U);
    // Swings and skills stack Rampage up to ten.
    hit(DamageActionType::AutoAttack);
    hit(DamageActionType::Skill);
    CHECK(held(kRampage2)->extra == 2U);
    CHECK(RampageParryModifier(player->statusEffects) == 40);
    CHECK(StatusAdjustedAttackDelay(3000U, player->statusEffects) == 2800U);
    // A magical skill passes stackRampage false and adds no stack.
    REQUIRE(runtime.DamagePlayer(player->sessionId, kMobId, 10U, 10000U, DamageActionType::Skill, false, 1U, false, true, false, true, false, false).Succeeded());
    CHECK(held(kRampage2)->extra == 2U);
    for (int index = 0; index < 12; ++index)
    {
        hit(DamageActionType::Skill);
    }
    CHECK(held(kRampage2)->extra == 10U);
    CHECK(player->actorModifiers.empty());
}

TEST_CASE("A fully absorbed physical hit stacks Rampage and keeps Berserk, and a miss stacks nothing", "[map][lua][effects][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kBerserk2  = 223207U;
    constexpr std::uint32_t kRampage2  = 223208U;
    constexpr std::uint32_t kStoneskin = 223133U;
    constexpr std::uint32_t kMobId     = 0x40001001U;
    RealLuaActionRuntime    application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    player->character->parameters.hp = player->character->parameters.hpMax = 1000U;
    player->statusEffects.RemoveAll();
    player->character->statusEffects.clear();
    player->actorModifiers.clear();
    const auto held = [&](const std::uint32_t statusId)
    {
        const auto* effect = player->statusEffects.Get(ToEffectId(statusId - kCharacterStatusEffectIdBase));
        REQUIRE(effect != nullptr);
        return effect;
    };
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kBerserk2, 2U, 0U, 60U, 0U).Succeeded());
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kRampage2, 1U, 0U, 60U, 0U).Succeeded());
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), kStoneskin, 1U, 100U, 60U, 0U).Succeeded());
    REQUIRE(runtime.UpdateActorStatusEffect(player->sessionId, player->ActorId(), kBerserk2, MapLuaStatusUpdateField::Extra, 4U, held(kBerserk2)->instanceGeneration, true).Succeeded());

    // Stoneskin absorbs the whole swing: no HP is lost, Rampage gains a stack and Berserk stays.
    REQUIRE(runtime.DamagePlayer(player->sessionId, kMobId, 10U, 10000U, DamageActionType::AutoAttack).Succeeded());
    CHECK(player->character->parameters.hp == 1000U);
    CHECK(held(kRampage2)->extra == 1U);
    CHECK(held(kBerserk2)->extra == 4U);
    // An absorbed spell stacks nothing.
    REQUIRE(runtime.DamagePlayer(player->sessionId, kMobId, 10U, 10000U, DamageActionType::Spell).Succeeded());
    CHECK(held(kRampage2)->extra == 1U);
    // A hit absorbed before it reached the player (Aegis Boon) still stacks Rampage and costs no HP.
    REQUIRE(runtime.DamagePlayer(player->sessionId, kMobId, 0U, 10000U, DamageActionType::AutoAttack, false, 1U, false, true, false, true, false, true, true).Succeeded());
    CHECK(held(kRampage2)->extra == 2U);
    CHECK(held(kBerserk2)->extra == 4U);
    // A miss carries no amount and no absorbed flag.
    REQUIRE(runtime.DamagePlayer(player->sessionId, kMobId, 0U, 10000U, DamageActionType::AutoAttack).Succeeded());
    CHECK(held(kRampage2)->extra == 2U);
    CHECK(held(kBerserk2)->extra == 4U);
    // Damage that gets through still clears Berserk.
    REQUIRE(runtime.DamagePlayer(player->sessionId, kMobId, 500U, 10000U, DamageActionType::AutoAttack).Succeeded());
    CHECK(player->character->parameters.hp < 1000U);
    CHECK(held(kRampage2)->extra == 3U);
    CHECK(held(kBerserk2)->extra == 0U);
}

namespace
{

bahamut::map::ZoneRegistry SingleZoneRegistry(const std::uint32_t zoneId, std::string zoneName, std::string classPath)
{
    using namespace bahamut::map;
    ZoneRegistry   zones;
    ZoneDefinition zone;
    zone.id        = zoneId;
    zone.zoneName  = std::move(zoneName);
    zone.classPath = std::move(classPath);
    REQUIRE(zones.AddZone(std::move(zone)) == ZoneRegistryError::None);
    return zones;
}

// Result packets (X00, X01, X10 and X18) one source sent.
std::size_t CountMobResultPackets(const std::vector<bahamut::protocol::SubPacket>& sends, const std::uint32_t sourceActorId)
{
    return static_cast<std::size_t>(std::count_if(
        sends.begin(), sends.end(), [sourceActorId](const bahamut::protocol::SubPacket& packet)
        {
            const bool result = HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX00) ||
                                HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) ||
                                HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX10) ||
                                HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX18);
            return result &&
                   packet.payload.size() >= bahamut::protocol::map::kCommandResultSourceActorOffset + 4U &&
                   ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultSourceActorOffset) == sourceActorId;
        }));
}

std::uint64_t MobStatusGeneration(const bahamut::map::StatusEffectContainer& statuses, const std::uint32_t fullId)
{
    const auto* effect = statuses.Get(bahamut::map::ToEffectId(fullId - 200000U));
    return effect != nullptr ? effect->instanceGeneration : 0U;
}

// One legitimate row and source MP write the recorder pushes for a target.
struct MobRecordedRow
{
    std::uint32_t targetActorId;
    std::uint16_t amount;
    std::uint32_t sourceMp;
};

// A real host and runtime in one zone, with the harness player as the only session.
struct RealMobRuntime
{
    // Member order preserves teardown dependencies.
    bahamut::map::MapSession                                  seed;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface;
    bahamut::map::ZoneRegistry                                zones;
    bahamut::lua::LuaHost                                     host{ luaFixtures::ProjectScriptsRoot() };
    bahamut::map::LuaHostMapRuntime                           lua{ host };
    bahamut::map::SeededMapRuntime                            runtime{ zones, lua };
    bahamut::map::MapSession*                                 player = nullptr;

    RealMobRuntime(const std::uint32_t zoneId, bahamut::map::ZoneRegistry registry)
    : seed(SeedInZone(zoneId))
    , dbInterface(*seed.character)
    , zones(std::move(registry))
    {
        REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
        player = runtime.Sessions().GetSession(seed.sessionId);
        REQUIRE(player != nullptr);
        REQUIRE(player->character.has_value());
    }

    RealMobRuntime(const RealMobRuntime&)            = delete;
    RealMobRuntime& operator=(const RealMobRuntime&) = delete;

    // Replaces one function of the real cached leaf with the recorder. Each call logs its target and the
    // source pools it saw, then pushes that target's row and source MP write. The failing target ends
    // with the given Lua after those writes.
    void InstallRecorder(
        const std::string&                 scriptPath,
        const std::string&                 functionName,
        const std::vector<MobRecordedRow>& rows,
        const std::uint32_t                failTarget,
        const std::string_view             ending)
    {
        REQUIRE(host.LoadScriptCached(scriptPath).Succeeded());
        std::string table;
        for (const MobRecordedRow& row : rows)
        {
            table += "[" + std::to_string(row.targetActorId) + "] = { " + std::to_string(row.amount) + ", " + std::to_string(row.sourceMp) + " }, ";
        }
        sol::state_view state(host.RawState());
        state.script(
            "math.random = function() return 0.5 end\n"
            "mobContractRows = { " +
            table +
            "}\n"
            "mobContractFail = " +
            std::to_string(failTarget) +
            "\n"
            "mobContractCalls = 0\n"
            "mobContractSeen = ''\n"
            "mobContractLate = 0\n"
            "local script = bahamut.scriptCache._byScriptPath['" +
            scriptPath + "']\n" +
            "script." + functionName + " = function(source, target, command)\n"
                                       "    mobContractCalls = mobContractCalls + 1\n"
                                       "    mobContractSeen = mobContractSeen .. string.format('%d:%d:%d,', target.actorId, source.mp, source.tp)\n"
                                       "    local row = mobContractRows[target.actorId]\n"
                                       "    if row then\n"
                                       "        source:pushActionResult(target.actorId, row[1], 0, false)\n"
                                       "        source:setMP(row[2])\n"
                                       "    end\n"
                                       "    if mobContractFail == target.actorId then\n"
                                       "        " +
            std::string(ending) +
            "\n"
            "        mobContractLate = mobContractLate + 1\n"
            "    end\n"
            "end");
    }

    // Clears the counters and the failing target for the control dispatch.
    void ResetRecorder(const std::uint32_t failTarget)
    {
        sol::state_view state(host.RawState());
        state.script("mobContractCalls = 0\nmobContractSeen = ''\nmobContractLate = 0");
        state["mobContractFail"] = failTarget;
    }

    [[nodiscard]] int Calls()
    {
        return sol::state_view(host.RawState())["mobContractCalls"].get_or(-1);
    }

    [[nodiscard]] int Late()
    {
        return sol::state_view(host.RawState())["mobContractLate"].get_or(-1);
    }

    [[nodiscard]] std::string Seen()
    {
        return sol::state_view(host.RawState())["mobContractSeen"].get_or(std::string{});
    }

private:
    [[nodiscard]] static bahamut::map::MapSession SeedInZone(const std::uint32_t zoneId)
    {
        bahamut::map::MapSession session = SeedWithoutStatus();
        session.character->currentZoneId = zoneId;
        return session;
    }
};

// Loads one production ambient spawn from the pool YAML and zone placements.
bahamut::map::MobState& AddProductionAmbientMob(
    RealMobRuntime& rig, const std::uint32_t zoneId, const std::uint32_t spawnId, const std::uint32_t actorClassId, const bahamut::map::CharacterPosition& position)
{
    using namespace bahamut::map;
    data::Population population;
    population.pools = data::pools::Dataset::Decode(data::ReadFile("data/mob_pools.yaml"));
    auto placements  = ProductionMobPlacements(zoneId);
    std::erase_if(placements.spawns, [spawnId](const auto& spawn)
                  {
                      return spawn.id != spawnId;
                  });
    population.zones.push_back(std::move(placements));
    population.actorClasses.emplace(actorClassId, data::ActorClass{});
    const auto loaded = QueryAmbientMobs{ population }.GetAmbientMobRows();
    REQUIRE(loaded.Succeeded());
    REQUIRE(loaded.rows.size() == 1U);
    auto spawns = BuildAmbientMobSpawns(loaded.rows, {}, rig.zones);
    REQUIRE(spawns.size() == 1U);
    const auto actor              = spawns.front().spawn.actorId;
    spawns.front().spawn.position = position;
    spawns.front().roams          = false;
    rig.runtime.SetAmbientMobSpawns(std::move(spawns));
    REQUIRE(rig.runtime.Mobs().Get(actor) != nullptr);
    MobState& mob = rig.runtime.Mobs().GetOrCreate(actor);
    mob.position = mob.homePosition = position;
    return mob;
}

// The player is the primary target and the mob under test may add nearby targets.
struct MobCompletionRig : RealMobRuntime
{
    // State a rejected completion must leave exactly as admission wrote it.
    struct Admission
    {
        std::uint32_t                                    hp                      = 0U;
        std::uint32_t                                    mp                      = 0U;
        std::uint16_t                                    tp                      = 0U;
        std::uint64_t                                    nextCastMs              = 0U;
        std::uint64_t                                    postSpellAbilityReadyAt = 0U;
        std::uint64_t                                    nextSkillMillis         = 0U;
        std::unordered_map<std::uint32_t, std::uint64_t> spellReadyAt;
        std::unordered_map<std::uint32_t, std::uint64_t> skillReadyAt;
        bool                                             darkSealActive  = false;
        bool                                             resonanceActive = false;
        std::uint64_t                                    darkSeal        = 0U;
        std::uint64_t                                    resonance       = 0U;
    };

    static constexpr std::uint32_t kDarkSealId  = 223229U;
    static constexpr std::uint32_t kResonanceId = 223230U;

    bahamut::map::MobState*    caster = nullptr;
    std::vector<std::uint32_t> mates;
    Admission                  admission;

    using RealMobRuntime::RealMobRuntime;

    void LoginPlayerAt(const bahamut::map::CharacterPosition& position)
    {
        using namespace bahamut::map;
        player->character->parameters.hp = player->character->parameters.hpMax = 10000U;
        player->character->position                                            = position;
        const auto plan                                                        = PlanLoginZoneIn(*player, zones);
        REQUIRE(plan.Succeeded());
        REQUIRE(runtime.Players().AddOrMovePlayer(*player, plan).Succeeded());
        player->character->position = position;
    }

    bahamut::map::MobState& AddMate(const std::uint32_t id, const bahamut::map::CharacterPosition& position)
    {
        bahamut::map::MobState& mate = runtime.Mobs().GetOrCreate(id);
        mate.actorId                 = id;
        mate.zoneId                  = player->zoneId;
        mate.level                   = 55U;
        mate.allegiance              = bahamut::map::kPlayerTargetingAllegiance;
        mate.hp = mate.hpMax = 10000U;
        mate.position = mate.homePosition = position;
        mate.bodyRadius                   = 0.0;
        mates.push_back(id);
        return mate;
    }

    // Full pools, one fixed decision draw and no swings, so the only action is the one under test.
    void ArmCaster(bahamut::map::MobState& source)
    {
        source.mp = source.mpMax  = 1000U;
        source.tp                 = 1000U;
        source.noAutoAttack       = true;
        source.combatDelayMs      = 100000U;
        source.combatDecisionDraw = []
        {
            return 0.0;
        };
        source.currentAIState = bahamut::map::MobAIState::Engaged;
        source.enmity.AddEnmity(player->ActorId(), 100.0);
        source.activeBattleCommand.MarkAttacked(1000U);
        caster = &source;
    }

    // Records the state admission left and drops the packets it queued.
    void Snapshot()
    {
        admission.hp                      = caster->hp;
        admission.mp                      = caster->mp;
        admission.tp                      = caster->tp;
        admission.nextCastMs              = caster->nextCastMs;
        admission.postSpellAbilityReadyAt = caster->postSpellAbilityReadyAt;
        admission.nextSkillMillis         = caster->nextSkillMillis;
        admission.spellReadyAt            = caster->spellReadyAt;
        admission.skillReadyAt            = caster->skillReadyAt;
        admission.darkSealActive          = caster->statusEffects.HasActiveStatus(kDarkSealId, 1000U);
        admission.resonanceActive         = caster->statusEffects.HasActiveStatus(kResonanceId, 1000U);
        admission.darkSeal                = MobStatusGeneration(caster->statusEffects, kDarkSealId);
        admission.resonance               = MobStatusGeneration(caster->statusEffects, kResonanceId);
        static_cast<void>(runtime.ProcessDrainPendingSends(player->sessionId));
    }

    // Result packets in the tick and in what the viewing player still has pending.
    [[nodiscard]] std::size_t CountResults(const bahamut::map::MapMobTickResult& tick)
    {
        const bahamut::map::MapRuntimeResult pending = runtime.ProcessDrainPendingSends(player->sessionId);
        return CountMobResultPackets(tick.clientSends, caster->actorId) + CountMobResultPackets(pending.clientSends, caster->actorId);
    }

    // A rejected completion spends, applies and publishes nothing, and keeps every clock and status instance.
    void ExpectNothingFinalized(const bahamut::map::MapMobTickResult& tick, const std::uint64_t now)
    {
        CHECK(caster->hp == admission.hp);
        CHECK(caster->mp == admission.mp);
        CHECK(caster->tp == admission.tp);
        CHECK(player->Hp() == 10000U);
        for (const std::uint32_t mateId : mates)
        {
            CAPTURE(mateId);
            CHECK(runtime.Mobs().Get(mateId)->Hp() == 10000U);
        }
        CHECK(caster->nextCastMs == admission.nextCastMs);
        CHECK(caster->postSpellAbilityReadyAt == admission.postSpellAbilityReadyAt);
        CHECK(caster->nextSkillMillis == admission.nextSkillMillis);
        CHECK(caster->spellReadyAt == admission.spellReadyAt);
        CHECK(caster->skillReadyAt == admission.skillReadyAt);
        CHECK(caster->statusEffects.HasActiveStatus(kDarkSealId, now) == admission.darkSealActive);
        CHECK(caster->statusEffects.HasActiveStatus(kResonanceId, now) == admission.resonanceActive);
        CHECK(MobStatusGeneration(caster->statusEffects, kDarkSealId) == admission.darkSeal);
        CHECK(MobStatusGeneration(caster->statusEffects, kResonanceId) == admission.resonance);
        CHECK(CountResults(tick) == 0U);
        CHECK(RetainedHostCoroutines(host) == 0U);
    }
};

} // namespace

TEST_CASE("real mob Fire rejects a late target before native application", "[map][lua][combat-completion][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kFire      = 27310U;
    constexpr std::uint32_t kMateId    = 0x400C8901U;
    constexpr std::uint32_t kOutsideId = 0x400C8902U;
    const std::size_t       ending     = GENERATE(std::size_t{ 0 }, std::size_t{ 2 }, std::size_t{ 3 }, std::size_t{ 4 });
    CAPTURE(kIncompleteBattleEndings[ending].name);
    MobCompletionRig rig(174U, SingleZoneRegistry(174U, "wil0Field05", "/Area/Zone/ZoneMasterWilW0"));
    rig.LoginPlayerAt({ 0.0, 0.0, 0.0, 0.0 });
    rig.runtime.Commands() = LoadCommandAcquisition();
    for (const auto& row : LoadAbilitiesList())
    {
        REQUIRE(rig.runtime.BattleCommands().Register(row.id, row.battle));
    }
    for (const auto& row : LoadSpellList())
    {
        REQUIRE(rig.runtime.BattleCommands().Register(row.id, row.battle));
    }
    MobSpellListCatalog spells;
    spells.Add(2U, kFire);
    rig.runtime.SetMobSpellLists(std::move(spells));
    rig.runtime.SetMobSkillLists(MobSkillListCatalog{});
    MobState& source = AddProductionAmbientMob(rig, 174U, 174398U, 2162056U, { 15.0, 0.0, 0.0, 0.0 });
    REQUIRE(InProductionMobBehavior(source, "thaumaturge"));
    REQUIRE(source.poolId == 139804U);
    REQUIRE(source.currentJob == 22U);
    REQUIRE(source.level == 55U);
    REQUIRE(source.skillListId == 89U);
    REQUIRE(source.spellListId == 2U);
    rig.ArmCaster(source);
    REQUIRE(source.statusEffects.Add(StatusEffect::FromCharacterRow({ MobCompletionRig::kDarkSealId, 30U, 0U, 0U, 0U, 0U }, 1000U)) == AddResult::Applied);
    REQUIRE(source.statusEffects.Add(StatusEffect::FromCharacterRow({ MobCompletionRig::kResonanceId, 30U, 0U, 0U, 0U, 0U }, 1000U)) == AddResult::Applied);
    rig.AddMate(kMateId, { 1.0, 0.0, 0.0, 0.0 });
    rig.AddMate(kOutsideId, { 9.0, 0.0, 0.0, 0.0 });

    const auto spec = rig.runtime.BattleCommands().Lookup(kFire);
    REQUIRE(spec.has_value());
    REQUIRE(spec->castTimeMs == 3000U);
    REQUIRE(CalculateSpellCost(55U, spec->mpCost) == 363U);
    const std::string playerId = std::to_string(rig.player->ActorId());
    const std::string seenBoth = playerId + ":1000:1000," + std::to_string(kMateId) + ":1000:1000,";
    rig.InstallRecorder(
        "actions/spells/fire", "onBattleCommand", { { rig.player->ActorId(), 7U, 777U }, { kMateId, 11U, 778U } }, kMateId, kIncompleteBattleEndings[ending].lua);

    REQUIRE(rig.runtime.TickMobAt(source.actorId, 1000U).Succeeded());
    REQUIRE(source.casting);
    REQUIRE(source.activeSpellRequest.has_value());
    CHECK(source.castMs == 3000U);
    CHECK(source.spellReadyAt.at(kFire) == 12000U);
    CHECK(source.nextCastMs == 9000U);
    CHECK(source.postSpellAbilityReadyAt == 9000U);
    rig.Snapshot();
    REQUIRE(rig.admission.darkSealActive);
    REQUIRE(rig.admission.resonanceActive);

    // The second target ends incomplete after its row and MP write, so nothing is applied.
    const MapMobTickResult failed = rig.runtime.TickMobAt(source.actorId, 4000U);
    REQUIRE(failed.Succeeded());
    CHECK(rig.Calls() == 2);
    CHECK(rig.Seen() == seenBoth);
    CHECK(rig.Late() == 0);
    rig.ExpectNothingFinalized(failed, 4000U);
    CHECK_FALSE(source.casting);
    CHECK_FALSE(source.castTarget.has_value());
    CHECK_FALSE(source.activeSpellRequest.has_value());

    // The same host completes a fresh cast: one cost before the actions, then both MP writes land in order.
    rig.ResetRecorder(0U);
    REQUIRE(rig.runtime.TickMobAt(source.actorId, 17000U).Succeeded());
    REQUIRE(source.casting);
    REQUIRE(source.activeSpellRequest.has_value());
    const MapMobTickResult retried = rig.runtime.TickMobAt(source.actorId, 20000U);
    REQUIRE(retried.Succeeded());
    CHECK(rig.Calls() == 2);
    CHECK(rig.Seen() == seenBoth);
    CHECK(rig.Late() == 0);
    CHECK(source.mp == 778U);
    CHECK(source.tp == 1000U - spec->tpCost);
    // A mob spell on a player passes the native level-delta scaling, so row 7 lands larger.
    CHECK(rig.player->Hp() < 10000U);
    CHECK(rig.runtime.Mobs().Get(kMateId)->Hp() == 10000U - 11U);
    CHECK(rig.runtime.Mobs().Get(kOutsideId)->Hp() == 10000U);
    CHECK_FALSE(source.statusEffects.HasActiveStatus(MobCompletionRig::kDarkSealId, 20000U));
    CHECK_FALSE(source.statusEffects.HasActiveStatus(MobCompletionRig::kResonanceId, 20000U));
    CHECK(source.spellReadyAt.at(kFire) == 17000U + spec->castTimeMs + spec->recastSeconds * 1000U);
    CHECK_FALSE(source.casting);
    CHECK_FALSE(source.activeSpellRequest.has_value());
    CHECK(rig.CountResults(retried) != 0U);
    CHECK(RetainedHostCoroutines(rig.host) == 0U);
}

TEST_CASE("real mob Stone rejects completion output and preserves fallback", "[map][lua][combat-completion][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kStone = 27355U;
    const std::size_t       ending = GENERATE(std::size_t{ 0 }, std::size_t{ 2 }, std::size_t{ 3 }, std::size_t{ 4 });
    CAPTURE(kIncompleteBattleEndings[ending].name);
    MobCompletionRig rig(128U, SingleZoneRegistry(128U, "sea0Field01", "/Area/Zone/ZoneMasterSeaS0"));
    PrepareSpellCaster(rig.runtime, *rig.player);
    rig.LoginPlayerAt({ 0.0, 0.0, 0.0, 0.0 });
    const auto lists = QueryMobSpellLists{}.GetMobSpellLists();
    REQUIRE(lists.Succeeded());
    const auto* production = lists.catalog.Find(3U);
    REQUIRE(production != nullptr);
    REQUIRE(std::find(production->begin(), production->end(), kStone) != production->end());
    MobSpellListCatalog stoneOnly;
    stoneOnly.Add(3U, kStone);
    rig.runtime.SetMobSpellLists(std::move(stoneOnly));
    MobState& source = AddProductionAmbientMob(rig, 128U, 128347U, 2106601U, { 15.0, 0.0, 0.0, 0.0 });
    REQUIRE(source.spellListId == 3U);
    REQUIRE(source.level >= 37U);
    REQUIRE(source.level <= 39U);
    source.level = 37U;
    rig.ArmCaster(source);

    const auto spec = rig.runtime.BattleCommands().Lookup(kStone);
    REQUIRE(spec.has_value());
    REQUIRE(spec->castTimeMs == 2000U);
    REQUIRE(spec->recastSeconds == 6U);
    const std::uint32_t stoneCost = CalculateSpellCost(37U, spec->mpCost);
    REQUIRE(stoneCost == 97U);
    const std::string seenPlayer = std::to_string(rig.player->ActorId()) + ":1000:1000,";
    rig.InstallRecorder(
        "actions/spells/stone", "onBattleCommand", { { rig.player->ActorId(), 7U, 777U } }, rig.player->ActorId(), kIncompleteBattleEndings[ending].lua);

    REQUIRE(rig.runtime.TickMobAt(source.actorId, 1000U).Succeeded());
    REQUIRE(source.casting);
    CHECK(source.castMs == 2000U);
    CHECK(source.spellReadyAt.at(kStone) == 9000U);
    CHECK(source.nextCastMs == 16000U);
    CHECK(source.postSpellAbilityReadyAt == 9000U);
    rig.Snapshot();

    // The only target ends incomplete after its row and MP write, so no output reaches the native completion.
    const MapMobTickResult failed = rig.runtime.TickMobAt(source.actorId, 3000U);
    REQUIRE(failed.Succeeded());
    CHECK(rig.Calls() == 1);
    CHECK(rig.Seen() == seenPlayer);
    CHECK(rig.Late() == 0);
    rig.ExpectNothingFinalized(failed, 3000U);
    CHECK_FALSE(source.casting);
    CHECK_FALSE(source.castTarget.has_value());

    // The same host completes a fresh cast after the 15 s spell cooldown: the
    // catalog cost follows the accepted MP write.
    rig.ResetRecorder(0U);
    REQUIRE(rig.runtime.TickMobAt(source.actorId, 15999U).Succeeded());
    REQUIRE_FALSE(source.casting);
    REQUIRE(rig.runtime.TickMobAt(source.actorId, 16000U).Succeeded());
    REQUIRE(source.casting);
    const MapMobTickResult retried = rig.runtime.TickMobAt(source.actorId, 18000U);
    REQUIRE(retried.Succeeded());
    CHECK(rig.Calls() == 1);
    CHECK(rig.Seen() == seenPlayer);
    CHECK(rig.Late() == 0);
    CHECK(source.mp == 777U - stoneCost);
    CHECK(source.tp == 1000U);
    CHECK(rig.player->Hp() == 10000U - 7U);
    CHECK(source.spellReadyAt.at(kStone) == 16000U + spec->castTimeMs + spec->recastSeconds * 1000U);
    CHECK_FALSE(source.casting);
    CHECK_FALSE(source.castTarget.has_value());
    CHECK(rig.CountResults(retried) != 0U);
    CHECK(RetainedHostCoroutines(rig.host) == 0U);
}

TEST_CASE("real mob Overpower rejects a late target before one debit", "[map][lua][combat-completion][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kOverpower = 27199U;
    constexpr std::uint32_t kMateId    = 0x400C8901U;
    const std::size_t       ending     = GENERATE(std::size_t{ 0 }, std::size_t{ 2 }, std::size_t{ 3 }, std::size_t{ 4 });
    CAPTURE(kIncompleteBattleEndings[ending].name);
    MobCompletionRig rig(129U, SingleZoneRegistry(129U, "sea0Field02", "/Area/Zone/ZoneMasterSeaS0"));
    rig.LoginPlayerAt({ 0.0, 0.0, 3.0, 0.0 });
    rig.runtime.Commands() = LoadCommandAcquisition();
    for (const auto& row : LoadWeaponSkillsList())
    {
        REQUIRE(rig.runtime.BattleCommands().Register(row.id, row.battle));
    }
    constexpr std::array<std::uint32_t, 1> skillIds{ kOverpower };
    RegisterFixtureMobSkillList(rig.dbInterface.db, 90U, skillIds);
    auto lists = QueryMobSkillLists{}.GetMobSkillLists();
    REQUIRE(lists.Succeeded());
    const auto* list = lists.catalog.Find(90U);
    REQUIRE(list != nullptr);
    REQUIRE(*list == std::vector<std::uint32_t>(skillIds.begin(), skillIds.end()));
    rig.runtime.SetMobSkillLists(std::move(lists.catalog));
    MobState& source = AddProductionAmbientMob(rig, 129U, 129241U, 2180217U, { 0.0, 0.0, 0.0, 0.0 });
    REQUIRE(InProductionMobBehavior(source, "marauder"));
    REQUIRE(source.poolId == 101066U);
    REQUIRE(source.battleNpcId == 129241U);
    REQUIRE(source.currentJob == 4U);
    REQUIRE(source.skillListId == 90U);
    rig.ArmCaster(source);
    rig.AddMate(kMateId, { 1.0, 0.0, 3.0, 0.0 });

    const auto spec = rig.runtime.BattleCommands().Lookup(kOverpower);
    REQUIRE(spec.has_value());
    REQUIRE(spec->tpCost == 250U);
    REQUIRE(spec->mpCost == 0U);
    const std::string playerId = std::to_string(rig.player->ActorId());
    const std::string seenBoth = playerId + ":1000:1000," + std::to_string(kMateId) + ":1000:1000,";
    rig.InstallRecorder(
        "actions/weaponskills/overpower", "onBattleCommand", { { rig.player->ActorId(), 7U, 777U }, { kMateId, 11U, 778U } }, kMateId, kIncompleteBattleEndings[ending].lua);

    REQUIRE(rig.runtime.TickMobAt(source.actorId, 1000U).Succeeded());
    REQUIRE(source.activeSkillRequest.has_value());
    CHECK(source.activeSkillRequest->commandId == kOverpower);
    CHECK(source.nextSkillMillis == 2000U);
    CHECK_FALSE(source.skillReadyAt.contains(kOverpower));
    rig.Snapshot();

    // The second target ends incomplete after its row and MP write, so neither pool is debited.
    const MapMobTickResult failed = rig.runtime.TickMobAt(source.actorId, 1000U);
    REQUIRE(failed.Succeeded());
    CHECK(rig.Calls() == 2);
    CHECK(rig.Seen() == seenBoth);
    CHECK(rig.Late() == 0);
    rig.ExpectNothingFinalized(failed, 1000U);
    CHECK_FALSE(source.activeSkillRequest.has_value());
    CHECK_FALSE(source.skillReadyAt.contains(kOverpower));

    // The same host completes a fresh skill: one debit, then both MP writes land in order.
    rig.ResetRecorder(0U);
    REQUIRE(rig.runtime.TickMobAt(source.actorId, 2000U).Succeeded());
    REQUIRE(source.activeSkillRequest.has_value());
    const MapMobTickResult retried = rig.runtime.TickMobAt(source.actorId, 2000U);
    REQUIRE(retried.Succeeded());
    CHECK(rig.Calls() == 2);
    CHECK(rig.Seen() == seenBoth);
    CHECK(rig.Late() == 0);
    CHECK(source.tp == 1000U - spec->tpCost);
    CHECK(source.mp == 778U);
    CHECK(rig.player->Hp() == 10000U - 7U);
    CHECK(rig.runtime.Mobs().Get(kMateId)->Hp() == 10000U - 11U);
    CHECK(source.skillReadyAt.at(kOverpower) == 2000U + spec->recastSeconds * 1000U);
    CHECK_FALSE(source.activeSkillRequest.has_value());
    CHECK(rig.CountResults(retried) != 0U);
    CHECK(RetainedHostCoroutines(rig.host) == 0U);
}

TEST_CASE("real mob autoattack rejects yielded rows without a free hit", "[map][lua][combat-completion][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kMobId = 0x902U;
    const std::size_t       ending = GENERATE(std::size_t{ 0 }, std::size_t{ 2 }, std::size_t{ 3 }, std::size_t{ 4 });
    CAPTURE(kIncompleteBattleEndings[ending].name);
    MobCompletionRig rig(23001U, luaFixtures::MakeZoneRegistry());
    rig.player->character->parameters.mainSkillLevel = 30U;
    rig.LoginPlayerAt({ 0.0, 0.0, 0.0, 0.0 });
    MobState& source = rig.runtime.Mobs().GetOrCreate(kMobId);
    source.actorId   = kMobId;
    source.classId   = 2201407U;
    source.zoneId    = rig.player->zoneId;
    source.level     = 30U;
    source.hp = source.hpMax = 5000U;
    source.mp = source.mpMax = 1000U;
    source.tp                = 1000U;
    source.isHostile         = true;
    source.position = source.homePosition = { 2.0, 0.0, 0.0, 0.0 };
    source.combatDelayMs                  = 4200U;
    source.currentAIState                 = MobAIState::Engaged;
    source.enmity.AddEnmity(rig.player->ActorId(), 100.0);
    source.lastTickMillis = 2900U;
    rig.caster            = &source;
    rig.Snapshot();
    const std::string seenPlayer = std::to_string(rig.player->ActorId()) + ":1000:1000,";
    rig.InstallRecorder(
        "actions/auto_attack", "onMobBattleCommand", { { rig.player->ActorId(), 7U, 777U } }, rig.player->ActorId(), kIncompleteBattleEndings[ending].lua);

    // The yielded row and MP write never reach the swing, so no hit, TP gain or timing window follows.
    const MapMobTickResult failed = rig.runtime.TickMobAt(kMobId, 4200U);
    REQUIRE(failed.Succeeded());
    CHECK(rig.Calls() == 1);
    CHECK(rig.Seen() == seenPlayer);
    CHECK(rig.Late() == 0);
    rig.ExpectNothingFinalized(failed, 4200U);
    CHECK(source.activeBattleCommand.LastAttackAt() == 4200U);
    CHECK(rig.player->timingCommandExpiresAtMs == std::array<std::uint64_t, 4>{});

    // The next due swing on the same host lands its row. This row-only owner ignores the MP write.
    rig.ResetRecorder(0U);
    const MapMobTickResult retried = rig.runtime.TickMobAt(kMobId, 8400U);
    REQUIRE(retried.Succeeded());
    CHECK(rig.Calls() == 1);
    CHECK(rig.Seen() == seenPlayer);
    CHECK(rig.Late() == 0);
    CHECK(rig.player->Hp() == 10000U - 7U);
    CHECK(source.tp == 1300U);
    CHECK(source.mp == 1000U);
    CHECK(source.activeBattleCommand.LastAttackAt() == 8400U);
    CHECK(rig.CountResults(retried) != 0U);
    CHECK(RetainedHostCoroutines(rig.host) == 0U);
}

TEST_CASE("a player auto-attack row carries the hit direction as text param", "[map][lua][autoattack][hit-direction][action-runtime]")
{
    using namespace bahamut::map;
    const bool rear = GENERATE(true, false);
    CAPTURE(rear);
    RealAutoSwing swing(4U, 0U);
    REQUIRE(RecalculatePlayerParameters(*swing.Player().character));
    CopyPlayerParametersToBattleEntity(swing.Player().character->parameters, swing.Player());
    swing.Player().accuracy = 1000U;
    // Facing away from the player puts the swing at the mob's rear.
    swing.Mob().position = { 2.0, 0.0, 0.0, rear ? std::numbers::pi / 2.0 : -std::numbers::pi / 2.0 };
    const auto rows      = ReadCommandResultRows(swing.Tick().clientSends);
    const auto hit       = std::find_if(rows.begin(), rows.end(), [&](const auto& row)
                                        {
                                      return row.targetActorId == RealAutoSwing::kMobId && row.amount > 0U;
                                        });
    REQUIRE(hit != rows.end());
    CHECK(hit->textId == 30301U);
    CHECK(hit->param == (rear ? 4U : 1U));
}

TEST_CASE("a mob auto-attack row carries the hit direction on the struck player", "[map][lua][autoattack][hit-direction][mob][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kMobId = 0x902U;
    // The player faces +z, so a mob at +x strikes the right side and one at -x the left.
    const bool right = GENERATE(true, false);
    CAPTURE(right);
    MobCompletionRig rig(23001U, luaFixtures::MakeZoneRegistry());
    rig.player->character->parameters.mainSkillLevel = 30U;
    rig.LoginPlayerAt({ 0.0, 0.0, 0.0, 0.0 });
    MobState& source = rig.runtime.Mobs().GetOrCreate(kMobId);
    source.actorId   = kMobId;
    source.classId   = 2201407U;
    source.zoneId    = rig.player->zoneId;
    source.level     = 30U;
    source.hp = source.hpMax = 5000U;
    source.mp = source.mpMax = 1000U;
    source.tp                = 1000U;
    source.isHostile         = true;
    source.position = source.homePosition = { right ? 2.0 : -2.0, 0.0, 0.0, 0.0 };
    source.combatDelayMs                  = 4200U;
    source.currentAIState                 = MobAIState::Engaged;
    source.enmity.AddEnmity(rig.player->ActorId(), 100.0);
    source.lastTickMillis = 2900U;
    rig.caster            = &source;
    rig.Snapshot();
    rig.InstallRecorder("actions/auto_attack", "onMobBattleCommand", { { rig.player->ActorId(), 7U, 777U } }, 0U, "");

    const MapMobTickResult swung = rig.runtime.TickMobAt(kMobId, 4200U);
    REQUIRE(swung.Succeeded());
    auto sends = swung.clientSends;
    for (auto& packet : rig.runtime.ProcessDrainPendingSends(rig.player->sessionId).clientSends)
    {
        sends.push_back(std::move(packet));
    }
    const auto rows = ReadCommandResultRows(sends);
    const auto hit  = std::find_if(rows.begin(), rows.end(), [&](const auto& row)
                                   {
                                      return row.sourceActorId == kMobId && row.targetActorId == rig.player->ActorId() && row.amount > 0U;
                                   });
    REQUIRE(hit != rows.end());
    CHECK(hit->textId == 30301U);
    CHECK(hit->param == (right ? 2U : 8U));
}

TEST_CASE("a mob spell row keeps text param 0", "[map][lua][combat-completion][hit-direction][mob][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kFire = 27310U;
    MobCompletionRig        rig(174U, SingleZoneRegistry(174U, "wil0Field05", "/Area/Zone/ZoneMasterWilW0"));
    rig.LoginPlayerAt({ 0.0, 0.0, 0.0, 0.0 });
    rig.runtime.Commands() = LoadCommandAcquisition();
    for (const auto& row : LoadAbilitiesList())
    {
        REQUIRE(rig.runtime.BattleCommands().Register(row.id, row.battle));
    }
    for (const auto& row : LoadSpellList())
    {
        REQUIRE(rig.runtime.BattleCommands().Register(row.id, row.battle));
    }
    MobSpellListCatalog spells;
    spells.Add(2U, kFire);
    rig.runtime.SetMobSpellLists(std::move(spells));
    rig.runtime.SetMobSkillLists(MobSkillListCatalog{});
    MobState& source = AddProductionAmbientMob(rig, 174U, 174398U, 2162056U, { 15.0, 0.0, 0.0, 0.0 });
    REQUIRE(source.spellListId == 2U);
    rig.ArmCaster(source);
    rig.InstallRecorder("actions/spells/fire", "onBattleCommand", { { rig.player->ActorId(), 7U, 777U } }, 0U, "");

    REQUIRE(rig.runtime.TickMobAt(source.actorId, 1000U).Succeeded());
    REQUIRE(source.casting);
    const MapMobTickResult cast = rig.runtime.TickMobAt(source.actorId, 4000U);
    REQUIRE(cast.Succeeded());
    auto sends = cast.clientSends;
    for (auto& packet : rig.runtime.ProcessDrainPendingSends(rig.player->sessionId).clientSends)
    {
        sends.push_back(std::move(packet));
    }
    const auto rows = ReadCommandResultRows(sends);
    const auto hit  = std::find_if(rows.begin(), rows.end(), [&](const auto& row)
                                   {
                                      return row.sourceActorId == source.actorId && row.targetActorId == rig.player->ActorId() && row.amount > 0U;
                                   });
    REQUIRE(hit != rows.end());
    CHECK(hit->param == 0U);
}

TEST_CASE("Blissful Mind has a registered tick script", "[map][lua][effects][action-runtime]")
{
    using namespace bahamut::map;
    CHECK(BuildEffectScriptPath(ToEffectId(23228U)) == "effects/blissful_mind");
}

TEST_CASE("Blissful Mind at a full store becomes Fully Blissful Mind", "[map][lua][effects][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto& [seed, dbInterface, zones, host, lua, runtime] = application;
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE((player != nullptr && player->character.has_value()));
    player->character->parameters.mpMax = 1000U;
    // One tier 1 tick stores 3 MP of a 3 MP store, so the first tick fills it.
    REQUIRE(runtime.AddActorStatusEffect(seed.sessionId, player->ActorId(), 223228U, 1U, 3U, 600U, 3U).Succeeded());
    const StatusEffect* held = player->statusEffects.Get(ToEffectId(23228U));
    REQUIRE(held != nullptr);

    REQUIRE(runtime.TickStatusEffectsAt(seed.sessionId, held->appliedAt + 3000U).Succeeded());

    // The tick's handle carries the runtime id; the replacement must still find the stored row.
    CHECK(player->statusEffects.Get(ToEffectId(23228U)) == nullptr);
    const StatusEffect* full = player->statusEffects.Get(ToEffectId(23242U));
    REQUIRE(full != nullptr);
    CHECK(full->magnitude == 3U);
    const auto& rows = player->character->statusEffects;
    CHECK(std::none_of(rows.begin(), rows.end(), [](const CharacterStatusEffect& row)
                       {
                           return row.statusId == 223228U;
                       }));
    CHECK(std::any_of(rows.begin(), rows.end(), [](const CharacterStatusEffect& row)
                      {
                          return row.statusId == 223242U && row.magnitude == 3U;
                      }));
}

TEST_CASE("Aerora and combo Demolish dispel a buff from a mob target", "[map][lua][dispel][resolver][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kMobId         = 0x40001001U;
    constexpr std::uint32_t kDispellableId = 23001U; // Quick, seeded with the dispel flag
    constexpr std::uint32_t kPlainId       = 23003U; // Slow, seeded without it

    struct Case
    {
        const char*       scriptName;
        std::uint32_t     commandId;
        BattleCommandType commandType;
    };

    auto                                                      seed = luaFixtures::MakeSession();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    const auto                                                loaded = LoadStatusEffectCatalog();
    REQUIRE(loaded.Succeeded());
    // Mob statuses take their flags from the catalog when they are created.
    const auto makeMobEffect = [&](const std::uint32_t id)
    {
        StatusEffect effect;
        effect.id         = ToEffectId(id);
        effect.durationMs = 30000U;
        effect.appliedAt  = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                           std::chrono::system_clock::now().time_since_epoch())
                                                           .count());
        effect.flags      = loaded.catalog.FindFlags(id);
        return effect;
    };
    const std::array<Case, 2> cases = { {
        { "actions/spells/aerora", 27354U, BattleCommandType::Magic },
        { "actions/weaponskills/demolish", 27115U, BattleCommandType::WeaponSkill },
    } };
    for (const Case& scripted : cases)
    {
        for (const bool held : { false, true })
        {
            CAPTURE(scripted.scriptName, held);
            auto                  session = luaFixtures::MakeSession();
            bahamut::lua::LuaHost host(luaFixtures::ProjectScriptsRoot());
            LuaHostMapRuntime     lua(host);
            sol::state_view       state(host.RawState());
            state.script("math.random = function() return 0.5 end");
            BattleCommandRequest request;
            request.sourceActorId = session.ActorId();
            request.targetActorId = kMobId;
            request.commandId     = scripted.commandId;
            request.commandType   = scripted.commandType;
            request.scriptName    = scripted.scriptName;
            BattleCommandDispatchStats stats;
            stats.sourceLevel = stats.targetLevel = 50U;
            stats.sourceClassId                   = 23U;
            stats.sourceIntelligence              = 205U;
            stats.sourceMind                      = 249U;
            stats.sourceStrength                  = 20U;
            stats.sourceDexterity                 = 20U;
            stats.sourceAccuracy                  = 1000U;
            stats.sourceMagicAccuracy             = 1000U;
            stats.skillBasePotency                = 100U;
            stats.isCombo                         = scripted.commandType == BattleCommandType::WeaponSkill;
            stats.targetStatusEffects.push_back(makeMobEffect(kPlainId));
            if (held)
            {
                stats.targetStatusEffects.push_back(makeMobEffect(kDispellableId));
            }

            const auto result = lua.FireBattleCommand(session, 23001U, "sea0Field01", request, stats);
            INFO(result.message);
            REQUIRE(result.Succeeded());
            REQUIRE(result.executed);
            std::vector<MapLuaRuntimeAction> removals;
            std::copy_if(result.runtimeActions.begin(), result.runtimeActions.end(), std::back_inserter(removals), [](const MapLuaRuntimeAction& action)
                         {
                             return action.kind == MapLuaRuntimeActionKind::StatusEffectRemove;
                         });
            REQUIRE(removals.size() == (held ? 1U : 0U));
            if (held)
            {
                CHECK(removals.front().actorId == kMobId);
                CHECK(removals.front().statusEffectId == kDispellableId);
            }
            // The dispel text row names the removed status; a mob target keeps it, flagged as a removal row.
            const auto dispelRows = std::count_if(result.runtimeActions.begin(), result.runtimeActions.end(), [](const MapLuaRuntimeAction& action)
                                                  {
                                                      return action.kind == MapLuaRuntimeActionKind::PushActionResult && action.actionTextId == 30336U &&
                                                             action.actionEffectId == 223001U && action.targetActorId == kMobId && action.actionRemovalRow;
                                                  });
            CHECK(dispelRows == (held ? 1 : 0));
        }
    }
}

namespace
{

constexpr std::uint32_t kReactionAttackerId = 0x40001001U;
constexpr std::uint32_t kReactionMobId      = 0x40001002U;

// Starts the seeded player; vitals are set last because adding a status can
// recalculate them.
bahamut::map::MapSession& BeginReactionPlayer(RealLuaActionRuntime& application)
{
    REQUIRE(application.runtime.ProcessSessionBegin({ application.seed.sessionId, true }).Succeeded());
    auto* player = application.runtime.Sessions().GetSession(application.seed.sessionId);
    REQUIRE(player != nullptr);
    return *player;
}

void SetReactionVitals(
    bahamut::map::MapSession& player,
    const std::uint16_t       hp,
    const std::uint16_t       hpMax,
    const std::uint16_t       mp,
    const std::uint16_t       mpMax)
{
    player.character->parameters.hp    = hp;
    player.character->parameters.hpMax = hpMax;
    player.character->parameters.mp    = mp;
    player.character->parameters.mpMax = mpMax;
}

void AddReactionStatus(
    RealLuaActionRuntime&     application,
    bahamut::map::MapSession& player,
    const std::uint32_t       fullStatusId,
    const std::uint8_t        tier,
    const std::uint64_t       magnitude = 0U)
{
    REQUIRE(application.runtime.AddActorStatusEffect(player.sessionId, player.ActorId(), fullStatusId, tier, magnitude, 30U, 0U).Succeeded());
}

bool HoldsReactionStatus(const bahamut::map::MapSession& player, const std::uint32_t fullStatusId)
{
    return player.statusEffects.Has(bahamut::map::ToEffectId(fullStatusId - 200000U));
}

bahamut::map::MapPlayerDamageResult ReactionHit(
    RealLuaActionRuntime&                application,
    const std::uint32_t                  amount,
    const bahamut::map::DamageActionType type,
    const std::uint32_t                  attackerId     = kReactionAttackerId,
    const bool                           mergeVengeance = false)
{
    return application.runtime.DamagePlayer(
        application.seed.sessionId, attackerId, amount, 10000U, type, false, 1U, false, true, mergeVengeance, false);
}

std::size_t CountMpRecoveryRows(const std::vector<bahamut::protocol::SubPacket>& sends, const std::uint16_t expectedAmount)
{
    std::size_t rows = 0U;
    for (const bahamut::protocol::SubPacket& packet : sends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
            ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == 33011U)
        {
            CHECK(ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01AmountOffset) == expectedAmount);
            ++rows;
        }
    }
    return rows;
}

bahamut::map::MobState& SeedReactionMob(RealLuaActionRuntime& application, const bahamut::map::MapSession& player)
{
    bahamut::map::MobState& mob = application.runtime.Mobs().GetOrCreate(kReactionMobId);
    mob.actorId                 = kReactionMobId;
    mob.classId                 = 2201407;
    mob.zoneId                  = player.zoneId;
    mob.level                   = 30;
    mob.hpMax                   = 5000;
    mob.hp                      = 5000;
    mob.position                = { 2.000, 0.000, 0.000, 0.000 };
    mob.isHostile               = true;
    return mob;
}

} // namespace

TEST_CASE("Dread Spike heals a tier-scaled share of a physical hit and consumes itself", "[map][lua][effects][damage-taken][action-runtime]")
{
    using namespace bahamut::map;

    struct Row
    {
        std::uint8_t  tier;
        std::uint16_t hit;
        std::uint16_t hpBefore;
        std::uint16_t expectedHp;
    };

    // Odd hits floor the half share, the heal clamps to maximum HP, and a
    // share of 0 still consumes the status.
    for (const Row row : { Row{ 1U, 101U, 500U, 550U }, Row{ 2U, 101U, 500U, 601U }, Row{ 2U, 101U, 950U, 1000U }, Row{ 1U, 1U, 500U, 500U } })
    {
        CAPTURE(row.tier, row.hit, row.hpBefore);
        RealLuaActionRuntime application;
        auto&                player = BeginReactionPlayer(application);
        AddReactionStatus(application, player, 223218U, row.tier);
        REQUIRE(HoldsReactionStatus(player, 223218U));
        SetReactionVitals(player, row.hpBefore, 1000U, 0U, 100U);
        const auto result = ReactionHit(application, row.hit, DamageActionType::AutoAttack);
        CHECK(result.postReactionDamage == 0U);
        CHECK(result.actualDamageTaken == 0U);
        CHECK(player.character->parameters.hp == row.expectedHp);
        CHECK_FALSE(HoldsReactionStatus(player, 223218U));
    }
}

TEST_CASE("Dread Spike ignores a spell hit", "[map][lua][effects][damage-taken][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto&                player = BeginReactionPlayer(application);
    AddReactionStatus(application, player, 223218U, 1U);
    SetReactionVitals(player, 500U, 1000U, 0U, 100U);
    const auto result = ReactionHit(application, 101U, DamageActionType::Spell);
    CHECK(result.actualDamageTaken == 101U);
    CHECK(player.character->parameters.hp == 399U);
    CHECK(HoldsReactionStatus(player, 223218U));
}

TEST_CASE("Sanguine Rite returns thirty percent of the final hit as MP with one recovery row", "[map][lua][effects][damage-taken][action-runtime]")
{
    using namespace bahamut::map;
    SECTION("Rite II alone")
    {
        RealLuaActionRuntime application;
        auto&                player = BeginReactionPlayer(application);
        AddReactionStatus(application, player, 223234U, 1U);
        SetReactionVitals(player, 1000U, 1000U, 0U, 500U);
        const auto result = ReactionHit(application, 101U, DamageActionType::AutoAttack);
        CHECK(result.actualDamageTaken == 101U);
        CHECK(player.character->parameters.mp == 30U);
        CHECK(CountMpRecoveryRows(result.clientSends, 30U) == 1U);
    }
    SECTION("Rite III wins when both are held, after its own damage reduction")
    {
        RealLuaActionRuntime application;
        auto&                player = BeginReactionPlayer(application);
        AddReactionStatus(application, player, 223234U, 1U);
        AddReactionStatus(application, player, 223240U, 1U);
        SetReactionVitals(player, 1000U, 1000U, 0U, 500U);
        // Rite III takes 25 percent off 101 (75), and 30 percent of 75 is 22.
        const auto result = ReactionHit(application, 101U, DamageActionType::AutoAttack);
        CHECK(result.actualDamageTaken == 75U);
        CHECK(player.character->parameters.mp == 22U);
        CHECK(CountMpRecoveryRows(result.clientSends, 22U) == 1U);
    }
    SECTION("Sentinel and Rite III multiply their reductions")
    {
        RealLuaActionRuntime application;
        auto&                player = BeginReactionPlayer(application);
        AddReactionStatus(application, player, 223062U, 1U);
        AddReactionStatus(application, player, 223240U, 1U);
        SetReactionVitals(player, 2000U, 2000U, 0U, 500U);
        // Sentinel leaves 700 of 1000 and Rite III takes 25 percent off that.
        const auto result = ReactionHit(application, 1000U, DamageActionType::AutoAttack);
        CHECK(result.actualDamageTaken == 525U);
    }
    SECTION("Sentinel alone takes thirty percent off")
    {
        RealLuaActionRuntime application;
        auto&                player = BeginReactionPlayer(application);
        AddReactionStatus(application, player, 223062U, 1U);
        SetReactionVitals(player, 2000U, 2000U, 0U, 500U);
        const auto result = ReactionHit(application, 1000U, DamageActionType::AutoAttack);
        CHECK(result.actualDamageTaken == 700U);
    }
    SECTION("a spell hit restores the same share")
    {
        RealLuaActionRuntime application;
        auto&                player = BeginReactionPlayer(application);
        AddReactionStatus(application, player, 223234U, 1U);
        SetReactionVitals(player, 1000U, 1000U, 0U, 500U);
        const auto result = ReactionHit(application, 101U, DamageActionType::Spell);
        CHECK(player.character->parameters.mp == 30U);
        CHECK(CountMpRecoveryRows(result.clientSends, 30U) == 1U);
    }
    SECTION("full MP ships no recovery row")
    {
        RealLuaActionRuntime application;
        auto&                player = BeginReactionPlayer(application);
        AddReactionStatus(application, player, 223234U, 1U);
        SetReactionVitals(player, 1000U, 1000U, 500U, 500U);
        const auto result = ReactionHit(application, 101U, DamageActionType::AutoAttack);
        CHECK(player.character->parameters.mp == 500U);
        CHECK(CountMpRecoveryRows(result.clientSends, 0U) == 0U);
    }
}

TEST_CASE("Cover returns a quarter of the final hit as MP only at tier 2", "[map][lua][effects][damage-taken][action-runtime]")
{
    using namespace bahamut::map;
    const std::uint8_t tier = GENERATE(std::uint8_t{ 1U }, std::uint8_t{ 2U });
    CAPTURE(tier);
    RealLuaActionRuntime application;
    auto&                player = BeginReactionPlayer(application);
    AddReactionStatus(application, player, 223063U, tier);
    SetReactionVitals(player, 1000U, 1000U, 0U, 500U);
    const auto result = ReactionHit(application, 101U, DamageActionType::AutoAttack);
    CHECK(result.actualDamageTaken == 101U);
    CHECK(player.character->parameters.mp == (tier == 2U ? 25U : 0U));
    CHECK(CountMpRecoveryRows(result.clientSends, 0U) == 0U);
}

TEST_CASE("Vengeance halves the hit before Stoneskin and counters the halved amount plus one", "[map][lua][effects][damage-taken][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto&                player = BeginReactionPlayer(application);
    MobState&            mob    = SeedReactionMob(application, player);
    AddReactionStatus(application, player, 223250U, 1U);
    AddReactionStatus(application, player, 223133U, 1U, 20U);
    SetReactionVitals(player, 2000U, 2000U, 0U, 100U);
    player.character->parameters.mainSkillLevel = 30;
    // 101 halves to 50, Stoneskin soaks 20, so 30 lands; the counter is 51.
    const auto result = ReactionHit(application, 101U, DamageActionType::AutoAttack, kReactionMobId, true);
    CHECK(result.actualDamageTaken == 30U);
    CHECK(result.vengeanceCounter == 51U);
    CHECK(player.character->parameters.hp == 1970U);
    CHECK(mob.hp == 5000U - 51U);
    CHECK_FALSE(HoldsReactionStatus(player, 223133U));
    CHECK(HoldsReactionStatus(player, 223250U));
}

TEST_CASE("Vengeance reacts to a spell only at tier 2 and never to a non-mob attacker", "[map][lua][effects][damage-taken][action-runtime]")
{
    using namespace bahamut::map;
    const std::uint8_t tier = GENERATE(std::uint8_t{ 1U }, std::uint8_t{ 2U });
    CAPTURE(tier);
    RealLuaActionRuntime application;
    auto&                player = BeginReactionPlayer(application);
    MobState&            mob    = SeedReactionMob(application, player);
    AddReactionStatus(application, player, 223250U, tier);
    SetReactionVitals(player, 2000U, 2000U, 0U, 100U);
    player.character->parameters.mainSkillLevel = 30;
    const auto spell                            = ReactionHit(application, 101U, DamageActionType::Spell, kReactionMobId);
    CHECK(spell.actualDamageTaken == (tier == 2U ? 50U : 101U));
    CHECK(mob.hp == (tier == 2U ? 5000U - 51U : 5000U));
    const auto other = ReactionHit(application, 101U, DamageActionType::AutoAttack, kReactionAttackerId);
    CHECK(other.actualDamageTaken == 101U);
}

TEST_CASE("Damage-over-time pulses run only Stoneskin and cap at 9999", "[map][lua][effects][damage-taken][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto&                player = BeginReactionPlayer(application);
    MobState&            mob    = SeedReactionMob(application, player);
    AddReactionStatus(application, player, 223250U, 2U);
    AddReactionStatus(application, player, 223218U, 2U);
    AddReactionStatus(application, player, 223133U, 1U, 100U);
    SetReactionVitals(player, 30000U, 30000U, 0U, 100U);
    player.character->parameters.mainSkillLevel = 30;

    const auto soaked = ReactionHit(application, 40U, DamageActionType::PoisonPulse, kReactionMobId);
    CHECK(soaked.actualDamageTaken == 0U);
    REQUIRE(player.statusEffects.Get(ToEffectId(23133U)) != nullptr);
    CHECK(player.statusEffects.Get(ToEffectId(23133U))->magnitude == 60U);

    const auto spent = ReactionHit(application, 80U, DamageActionType::PoisonPulse, kReactionMobId);
    CHECK(spent.actualDamageTaken == 20U);
    CHECK_FALSE(HoldsReactionStatus(player, 223133U));

    const auto capped = ReactionHit(application, 20000U, DamageActionType::PoisonPulse, kReactionMobId);
    CHECK(capped.actualDamageTaken == 9999U);
    // Neither Vengeance nor Dread Spike reacts to a pulse.
    CHECK(HoldsReactionStatus(player, 223250U));
    CHECK(HoldsReactionStatus(player, 223218U));
    CHECK(mob.hp == 5000U);
}

namespace
{

std::filesystem::path DamageTakenFixtureRoot()
{
    return std::filesystem::current_path() / "src" / "test" / "tests" / "fixtures" / "lua" / "damage_taken_hooks";
}

// Answers each declared status with a scripted outcome (Ran with no requests
// when none is set) and records which statuses were dispatched, in order.
class ScriptedDamageTakenRuntime final : public bahamut::map::IMapLuaRuntime
{
public:
    std::vector<std::uint32_t>                                dispatched;
    std::map<std::uint32_t, bahamut::map::DamageTakenOutcome> outcomes;
    std::uint64_t                                             generation = 1U;

    [[nodiscard]] bahamut::map::DamageTakenOutcome RunDamageTakenHook(
        std::uint32_t fullStatusId, const bahamut::map::StatusEffect&, const bahamut::map::DamageTakenHit&) override
    {
        dispatched.push_back(fullStatusId);
        bahamut::map::DamageTakenOutcome outcome;
        outcome.status = bahamut::map::DamageTakenStatus::Ran;
        if (const auto found = outcomes.find(fullStatusId); found != outcomes.end())
        {
            outcome = found->second;
        }
        outcome.scriptGeneration = generation;
        return outcome;
    }

    [[nodiscard]] bahamut::map::MapLuaRuntimeStatus CallPlayerHook(
        bahamut::map::MapLuaHookKind hook,
        bahamut::map::MapSession&    session,
        std::uint32_t                zoneId,
        std::string_view             zoneName) override
    {
        bahamut::map::MapLuaRuntimeStatus status;
        status.hook        = hook;
        status.sessionId   = session.sessionId;
        status.characterId = session.character.has_value() ? session.character->id : 0U;
        status.zoneId      = zoneId;
        status.zoneName    = std::string(zoneName);
        status.executed    = true;
        return status;
    }
};

} // namespace

TEST_CASE("a damage-taken hook that errors or returns a malformed request contributes nothing", "[map][lua][effects][damage-taken][action-runtime]")
{
    using namespace bahamut::map;
    bahamut::lua::LuaHost host(DamageTakenFixtureRoot());
    const StatusEffect    effect{};
    const DamageTakenHit  hit{ 100U, true, true, 0 };

    // Vengeance: the hook raises an error.
    const auto raised = EvaluateDamageTakenHook(host, 223250U, effect, hit);
    CHECK(raised.status == DamageTakenStatus::Failed);
    CHECK(raised.requests.empty());
    CHECK_FALSE(raised.message.empty());

    // Dread Spike: the same request kind twice is refused.
    const auto repeated = EvaluateDamageTakenHook(host, 223218U, effect, hit);
    CHECK(repeated.status == DamageTakenStatus::Failed);
    CHECK(repeated.requests.empty());

    // Sanguine Rite III: the recovery flag must be a boolean.
    const auto mistyped = EvaluateDamageTakenHook(host, 223240U, effect, hit);
    CHECK(mistyped.status == DamageTakenStatus::Failed);
    CHECK(mistyped.requests.empty());

    // Sleep: valid requests come back in the order the hook made them.
    const auto ran = EvaluateDamageTakenHook(host, 228001U, effect, hit);
    REQUIRE(ran.status == DamageTakenStatus::Ran);
    REQUIRE(ran.requests.size() == 3U);
    CHECK(ran.requests[0].kind == DamageTakenRequestKind::SetAmount);
    CHECK(ran.requests[0].value == 107U);
    CHECK(ran.requests[1].kind == DamageTakenRequestKind::RestoreMp);
    CHECK(ran.requests[1].value == 3U);
    CHECK(ran.requests[1].showRecovery);
    CHECK(ran.requests[2].kind == DamageTakenRequestKind::RemoveHolder);

    // An id with no declared hook is absent, whatever leaf it may have.
    CHECK(EvaluateDamageTakenHook(host, 223001U, effect, hit).status == DamageTakenStatus::Absent);

    // Cover has no hook; Sanguine Rite II and Sentinel have no leaf: all are absent.
    CHECK(EvaluateDamageTakenHook(host, 223063U, effect, hit).status == DamageTakenStatus::Absent);
    CHECK(EvaluateDamageTakenHook(host, 223234U, effect, hit).status == DamageTakenStatus::Absent);
    CHECK(EvaluateDamageTakenHook(host, 223062U, effect, hit).status == DamageTakenStatus::Absent);
    CHECK(FindMissingDamageTakenHooks(host).size() == 3U);
}

TEST_CASE("a damage-taken request is refused unless it is a whole in-range value", "[map][lua][effects][damage-taken][action-runtime]")
{
    using namespace bahamut::map;
    bahamut::lua::LuaHost host(DamageTakenFixtureRoot());
    const StatusEffect    effect{};

    // The Stoneskin fixture makes one request chosen by the hit amount.
    struct Refused
    {
        std::uint32_t    selector;
        std::string_view what;
    };

    for (const Refused& refused : {
             Refused{ 1U, "fractional heal" },
             Refused{ 2U, "negative heal" },
             Refused{ 3U, "NaN heal" },
             Refused{ 4U, "infinite shield pool" },
             Refused{ 5U, "unknown request" },
             Refused{ 6U, "missing argument" },
             Refused{ 7U, "amount above uint32" },
             Refused{ 8U, "MP without a row above int32" },
             Refused{ 9U, "shield pool above int32" },
             Refused{ 10U, "counter of zero" },
         })
    {
        CAPTURE(refused.what);
        const DamageTakenHit hit{ refused.selector, true, true, 0 };
        const auto           outcome = EvaluateDamageTakenHook(host, 223133U, effect, hit);
        CHECK(outcome.status == DamageTakenStatus::Failed);
        CHECK(outcome.requests.empty());
    }

    struct Accepted
    {
        std::uint32_t          selector;
        DamageTakenRequestKind kind;
        std::uint32_t          value;
        bool                   showRecovery;
    };

    for (const Accepted& accepted : {
             Accepted{ 11U, DamageTakenRequestKind::RestoreMp, 4294967295U, true },
             Accepted{ 12U, DamageTakenRequestKind::RestoreMp, 2147483647U, false },
             Accepted{ 13U, DamageTakenRequestKind::SetAmount, 4294967295U, false },
             Accepted{ 14U, DamageTakenRequestKind::HealHp, 4294967295U, false },
             Accepted{ 15U, DamageTakenRequestKind::SetShieldPool, 2147483647U, false },
         })
    {
        CAPTURE(accepted.selector);
        const DamageTakenHit hit{ accepted.selector, true, true, 0 };
        const auto           outcome = EvaluateDamageTakenHook(host, 223133U, effect, hit);
        REQUIRE(outcome.status == DamageTakenStatus::Ran);
        REQUIRE(outcome.requests.size() == 1U);
        CHECK(outcome.requests[0].kind == accepted.kind);
        CHECK(outcome.requests[0].value == accepted.value);
        CHECK(outcome.requests[0].showRecovery == accepted.showRecovery);
    }
}

namespace
{

struct DamageTakenScriptedFixture
{
    PrimedMapRuntime<ScriptedDamageTakenRuntime> primed{ MakeCharacter() };
    bahamut::map::MapSession*                    player = nullptr;

    DamageTakenScriptedFixture()
    {
        player = primed.runtime.Sessions().GetSession(0x100U);
        REQUIRE(player != nullptr);
        player->character->parameters.hp    = 2000;
        player->character->parameters.hpMax = 2000;
        player->character->parameters.mp    = 100;
        player->character->parameters.mpMax = 500;
    }

    void Hold(const std::uint32_t fullStatusId) const
    {
        bahamut::map::StatusEffect held;
        held.id = bahamut::map::ToEffectId(fullStatusId);
        player->statusEffects.Add(held);
    }

    bahamut::map::MapPlayerDamageResult Hit(const std::uint32_t amount, const bahamut::map::DamageActionType type)
    {
        return primed.runtime.DamagePlayer(0x100U, 0x500U, amount, 1000U, type, false, 1U, false, true, false, false);
    }

    ScriptedDamageTakenRuntime& Lua()
    {
        return primed.luaRuntime;
    }
};

bahamut::map::DamageTakenOutcome ScriptedRan(const bahamut::map::DamageTakenRequest request)
{
    bahamut::map::DamageTakenOutcome outcome;
    outcome.status = bahamut::map::DamageTakenStatus::Ran;
    outcome.requests.push_back(request);
    return outcome;
}

} // namespace

TEST_CASE("a failing damage-taken hook is logged once per status until it succeeds or scripts reload", "[map][lua][effects][damage-taken][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::string_view kFailureText = "damage-taken hook failed";
    std::string                log;
    {
        StatusHookLogCapture       capture(log);
        DamageTakenScriptedFixture fixture;
        fixture.Hold(223218U);
        DamageTakenOutcome failed;
        failed.status  = DamageTakenStatus::Failed;
        failed.message = "forced hook failure";
        failed.requests.push_back({ DamageTakenRequestKind::SetAmount, 0U, false });

        const auto unchanged = [&]
        {
            const auto result = fixture.Hit(100U, DamageActionType::AutoAttack);
            CHECK(result.actualDamageTaken == 100U);
            CHECK(fixture.player->statusEffects.Has(ToEffectId(223218U)));
        };
        fixture.Lua().outcomes[223218U] = failed;
        // Three failures at one generation log once.
        unchanged();
        unchanged();
        unchanged();
        // A reload makes the next failure log again.
        ++fixture.Lua().generation;
        unchanged();
        // A run that succeeds re-arms the log.
        fixture.Lua().outcomes.erase(223218U);
        unchanged();
        fixture.Lua().outcomes[223218U] = failed;
        unchanged();
        unchanged();
    }
    std::size_t failures = 0U;
    for (std::size_t at = log.find(kFailureText); at != std::string::npos; at = log.find(kFailureText, at + 1U))
    {
        ++failures;
    }
    CHECK(failures == 3U);
}

TEST_CASE("declared damage-taken hooks dispatch in phase and order and one exclusive name runs its first holder", "[map][lua][effects][damage-taken][action-runtime]")
{
    using namespace bahamut::map;
    using Ids = std::vector<std::uint32_t>;
    DamageTakenScriptedFixture fixture;

    SECTION("every held status runs, before-phase first, one Sanguine Rite only")
    {
        for (const std::uint32_t id : { 223063U, 223234U, 223240U, 228001U, 223218U, 223133U, 223250U })
        {
            fixture.Hold(id);
        }
        static_cast<void>(fixture.Hit(100U, DamageActionType::AutoAttack));
        CHECK(fixture.Lua().dispatched == Ids{ 223250U, 223133U, 223218U, 228001U, 223240U, 223063U });
    }
    SECTION("Rite II runs when Rite III is not held")
    {
        fixture.Hold(223234U);
        static_cast<void>(fixture.Hit(100U, DamageActionType::AutoAttack));
        CHECK(fixture.Lua().dispatched == Ids{ 223234U });
    }
    SECTION("a damage-over-time pulse runs only the statuses that declare pulses")
    {
        for (const std::uint32_t id : { 223063U, 223133U, 223218U, 223250U })
        {
            fixture.Hold(id);
        }
        static_cast<void>(fixture.Hit(100U, DamageActionType::PoisonPulse));
        CHECK(fixture.Lua().dispatched == Ids{ 223133U });
    }
    SECTION("after-phase hooks do not run for a hit reduced to nothing")
    {
        fixture.Hold(223133U);
        fixture.Hold(223240U);
        fixture.Lua().outcomes[223133U] = ScriptedRan({ DamageTakenRequestKind::SetAmount, 0U, false });
        static_cast<void>(fixture.Hit(100U, DamageActionType::AutoAttack));
        CHECK(fixture.Lua().dispatched == Ids{ 223133U });
    }
}

TEST_CASE("damage-taken healing and MP restores clamp instead of wrapping", "[map][lua][effects][damage-taken][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t    kMax32 = 4294967295U;
    DamageTakenScriptedFixture fixture;

    SECTION("a heal of UINT32_MAX fills HP and the hit still lands")
    {
        fixture.Hold(223218U);
        fixture.player->character->parameters.hp = 1000;
        fixture.Lua().outcomes[223218U]          = ScriptedRan({ DamageTakenRequestKind::HealHp, kMax32, false });
        const auto result                        = fixture.Hit(10U, DamageActionType::AutoAttack);
        CHECK(result.actualDamageTaken == 10U);
        CHECK(fixture.player->character->parameters.hp == 1990U);
    }
    SECTION("a published MP restore of UINT32_MAX fills MP once")
    {
        fixture.Hold(223063U);
        fixture.Lua().outcomes[223063U] = ScriptedRan({ DamageTakenRequestKind::RestoreMp, kMax32, true });
        const auto result               = fixture.Hit(10U, DamageActionType::AutoAttack);
        CHECK(fixture.player->character->parameters.mp == 500U);
        CHECK(CountMpRecoveryRows(result.clientSends, 400U) == 1U);
    }
    SECTION("a silent MP restore of INT32_MAX fills MP without a row")
    {
        fixture.Hold(223234U);
        fixture.player->character->parameters.mp = 400;
        fixture.Lua().outcomes[223234U]          = ScriptedRan({ DamageTakenRequestKind::RestoreMp, 2147483647U, false });
        const auto result                        = fixture.Hit(10U, DamageActionType::AutoAttack);
        CHECK(fixture.player->character->parameters.mp == 500U);
        CHECK(CountMpRecoveryRows(result.clientSends, 0U) == 0U);
    }
    SECTION("a restore at full MP changes nothing")
    {
        fixture.Hold(223063U);
        fixture.player->character->parameters.mp = 500;
        fixture.Lua().outcomes[223063U]          = ScriptedRan({ DamageTakenRequestKind::RestoreMp, kMax32, true });
        const auto result                        = fixture.Hit(10U, DamageActionType::AutoAttack);
        CHECK(fixture.player->character->parameters.mp == 500U);
        CHECK(CountMpRecoveryRows(result.clientSends, 0U) == 0U);
    }
}

namespace
{

constexpr std::uint16_t kRetaliationTextId = 30379U;

// Counts the Vengeance counter rows (text 30379) and checks each one's amount.
std::size_t CountRetaliationRows(const std::vector<bahamut::protocol::SubPacket>& sends, const std::uint16_t expectedAmount)
{
    std::size_t rows = 0U;
    for (const bahamut::protocol::SubPacket& packet : sends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
            ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == kRetaliationTextId)
        {
            CHECK(ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01AmountOffset) == expectedAmount);
            ++rows;
        }
    }
    return rows;
}

std::size_t CountMobStatusSnapshots(const std::vector<bahamut::protocol::SubPacket>& sends, const std::uint32_t mobId)
{
    return static_cast<std::size_t>(std::count_if(sends.begin(), sends.end(), [mobId](const bahamut::protocol::SubPacket& packet)
                                                  {
                                                      return packet.header.sourceId == mobId &&
                                                             HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorStatusAll);
                                                  }));
}

void HoldOnMob(bahamut::map::MobState& mob, const std::uint32_t fullStatusId, const std::uint8_t tier)
{
    REQUIRE(mob.statusEffects.Add(bahamut::map::StatusEffect::FromCharacterRow({ fullStatusId, 30U, 0U, 0U, tier, 0U }, 1000U)) ==
            bahamut::map::AddResult::Applied);
}

// Stoneskin on a mob: the status magnitude and the shield modifier both hold the pool.
void HoldMobShield(bahamut::map::MobState& mob, const std::uint32_t pool)
{
    REQUIRE(mob.statusEffects.Add(bahamut::map::StatusEffect::FromCharacterRow({ 223133U, 30U, pool, 0U, 1U, 0U }, 1000U)) ==
            bahamut::map::AddResult::Applied);
    mob.mobModifiers[129U] = static_cast<std::int32_t>(pool);
}

} // namespace

TEST_CASE("A mob's Stoneskin absorbs from its pool and is erased when spent", "[map][lua][effects][damage-taken][mob][action-runtime]")
{
    using namespace bahamut::map;

    struct Row
    {
        std::uint32_t pool;
        std::uint32_t hit;
        std::uint32_t taken;
        std::uint32_t remaining;
    };

    // Partial absorb, exact absorb to zero, and a hit larger than the pool.
    for (const Row row : { Row{ 100U, 40U, 0U, 60U }, Row{ 40U, 40U, 0U, 0U }, Row{ 30U, 40U, 10U, 0U } })
    {
        CAPTURE(row.pool, row.hit);
        RealLuaActionRuntime application;
        auto&                player = BeginReactionPlayer(application);
        MobState&            mob    = SeedReactionMob(application, player);
        mob.isAttackable            = true;
        HoldMobShield(mob, row.pool);
        const auto result = application.runtime.DamageMob(kReactionMobId, player.ActorId(), row.hit);
        REQUIRE(result.Succeeded());
        CHECK(result.postReactionDamage == row.taken);
        CHECK(mob.hp == 5000U - row.taken);
        const bool spent = row.remaining == 0U;
        CHECK(CountMobStatusSnapshots(result.clientSends, kReactionMobId) == (spent ? 1U : 0U));
        if (spent)
        {
            CHECK_FALSE(mob.mobModifiers.contains(129U));
            CHECK_FALSE(mob.statusEffects.Has(ToEffectId(23133U)));
            CHECK_FALSE(mob.statusEffects.Has(ToEffectId(223133U)));
        }
        else
        {
            CHECK(mob.mobModifiers.at(129U) == static_cast<std::int32_t>(row.remaining));
            REQUIRE(mob.statusEffects.Get(ToEffectId(23133U)) != nullptr);
            CHECK(mob.statusEffects.Get(ToEffectId(23133U))->magnitude == row.remaining);
        }
    }
}

TEST_CASE("A damage-over-time pulse on a mob runs only Stoneskin and caps at 9999", "[map][lua][effects][damage-taken][mob][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto&                player = BeginReactionPlayer(application);
    MobState&            mob    = SeedReactionMob(application, player);
    mob.hp = mob.hpMax = 30000U;
    HoldMobShield(mob, 100U);
    HoldOnMob(mob, 223250U, 2U);
    HoldOnMob(mob, 228001U, 1U);
    SetReactionVitals(player, 2000U, 2000U, 0U, 100U);
    player.character->parameters.mainSkillLevel = 30;

    const auto soaked = application.runtime.DamageMob(kReactionMobId, player.ActorId(), 40U, DamageActionType::PoisonPulse);
    CHECK(soaked.postReactionDamage == 0U);
    CHECK(mob.mobModifiers.at(129U) == 60);

    const auto spent = application.runtime.DamageMob(kReactionMobId, player.ActorId(), 80U, DamageActionType::PoisonPulse);
    CHECK(spent.postReactionDamage == 20U);
    CHECK_FALSE(mob.mobModifiers.contains(129U));
    CHECK_FALSE(mob.statusEffects.Has(ToEffectId(23133U)));

    const auto capped = application.runtime.DamageMob(kReactionMobId, player.ActorId(), 20000U, DamageActionType::PoisonPulse);
    CHECK(capped.postReactionDamage == 9999U);
    // Neither Vengeance nor Sleep reacts to a pulse.
    CHECK(mob.statusEffects.Has(ToEffectId(23250U)));
    CHECK(mob.statusEffects.Has(ToEffectId(28001U)));
    CHECK(CountRetaliationRows(capped.clientSends, 0U) == 0U);
    CHECK(player.character->parameters.hp == 2000U);
}

TEST_CASE("A mob's Vengeance halves a hit and counters a player or a mob attacker", "[map][lua][effects][damage-taken][mob][action-runtime]")
{
    using namespace bahamut::map;
    const std::uint8_t     tier           = GENERATE(std::uint8_t{ 1U }, std::uint8_t{ 2U });
    const DamageActionType type           = GENERATE(DamageActionType::AutoAttack, DamageActionType::Spell);
    const bool             playerAttacker = GENERATE(true, false);
    CAPTURE(tier, static_cast<int>(type), playerAttacker);
    RealLuaActionRuntime application;
    auto&                player = BeginReactionPlayer(application);
    {
        // The attacker mob is seeded first so no reference outlives a registry insert.
        MobState& seeded = application.runtime.Mobs().GetOrCreate(kReactionAttackerId);
        seeded.actorId   = kReactionAttackerId;
        seeded.classId   = 2201407;
        seeded.zoneId    = player.zoneId;
        seeded.level     = 30;
        seeded.hpMax     = 5000;
        seeded.hp        = 5000;
        seeded.position  = { 3.000, 0.000, 0.000, 0.000 };
        seeded.isHostile = seeded.isAttackable = true;
    }
    MobState& mob    = SeedReactionMob(application, player);
    mob.isAttackable = true;
    HoldOnMob(mob, 223250U, tier);
    SetReactionVitals(player, 2000U, 2000U, 0U, 100U);
    player.character->parameters.mainSkillLevel = 30;
    const MobState* attacker                    = application.runtime.Mobs().Get(kReactionAttackerId);
    REQUIRE(attacker != nullptr);

    // A physical hit always reacts; a spell only at tier 2. 101 halves to 50 and counters 51.
    const bool          reacts     = type != DamageActionType::Spell || tier == 2U;
    const std::uint32_t attackerId = playerAttacker ? player.ActorId() : kReactionAttackerId;
    const auto          result     = application.runtime.DamageMob(kReactionMobId, attackerId, 101U, type);
    REQUIRE(result.Succeeded());
    CHECK(result.postReactionDamage == (reacts ? 50U : 101U));
    CHECK(mob.hp == 5000U - (reacts ? 50U : 101U));
    CHECK(CountRetaliationRows(result.clientSends, 51U) == (reacts ? 1U : 0U));
    CHECK(mob.statusEffects.Has(ToEffectId(23250U)));
    if (playerAttacker)
    {
        CHECK(player.character->parameters.hp == (reacts ? 2000U - 51U : 2000U));
        CHECK(attacker->hp == 5000U);
    }
    else
    {
        CHECK(attacker->hp == (reacts ? 5000U - 51U : 5000U));
        CHECK(player.character->parameters.hp == 2000U);
    }
}

TEST_CASE("A mob's Vengeance halves before Stoneskin and still counters an absorbed hit", "[map][lua][effects][damage-taken][mob][action-runtime]")
{
    using namespace bahamut::map;
    RealLuaActionRuntime application;
    auto&                player = BeginReactionPlayer(application);
    MobState&            mob    = SeedReactionMob(application, player);
    mob.isAttackable            = true;
    HoldOnMob(mob, 223250U, 1U);
    HoldMobShield(mob, 20U);
    SetReactionVitals(player, 2000U, 2000U, 0U, 100U);
    player.character->parameters.mainSkillLevel = 30;
    // 101 halves to 50, Stoneskin soaks 20, so 30 lands; the counter is 51.
    const auto result = application.runtime.DamageMob(kReactionMobId, player.ActorId(), 101U);
    REQUIRE(result.Succeeded());
    CHECK(result.postReactionDamage == 30U);
    CHECK(mob.hp == 5000U - 30U);
    CHECK(player.character->parameters.hp == 2000U - 51U);
    CHECK(CountRetaliationRows(result.clientSends, 51U) == 1U);
    CHECK_FALSE(mob.mobModifiers.contains(129U));
    CHECK_FALSE(mob.statusEffects.Has(ToEffectId(23133U)));
    CHECK(mob.statusEffects.Has(ToEffectId(23250U)));
}

TEST_CASE("Damage wakes a sleeping mob with one snapshot and a mob that is awake ships none", "[map][lua][effects][damage-taken][mob][action-runtime]")
{
    using namespace bahamut::map;
    const bool asleep = GENERATE(true, false);
    CAPTURE(asleep);
    RealLuaActionRuntime application;
    auto&                player = BeginReactionPlayer(application);
    MobState&            mob    = SeedReactionMob(application, player);
    mob.isAttackable            = true;
    if (asleep)
    {
        HoldOnMob(mob, 228001U, 1U);
        // A hit reduced to nothing leaves the sleeper asleep.
        REQUIRE(application.runtime.DamageMob(kReactionMobId, player.ActorId(), 0U).Succeeded());
        CHECK(mob.statusEffects.Has(ToEffectId(28001U)));
    }
    const auto result = application.runtime.DamageMob(kReactionMobId, player.ActorId(), 100U);
    REQUIRE(result.Succeeded());
    CHECK(result.postReactionDamage == 100U);
    CHECK_FALSE(mob.statusEffects.Has(ToEffectId(28001U)));
    CHECK_FALSE(mob.statusEffects.Has(ToEffectId(228001U)));
    CHECK(CountMobStatusSnapshots(result.clientSends, kReactionMobId) == (asleep ? 1U : 0U));
}

TEST_CASE("A mob holding Dread Spike, Sanguine Rite or Cover takes the full hit with no hook dispatched", "[map][lua][effects][damage-taken][mob][action-runtime]")
{
    using namespace bahamut::map;
    using Ids = std::vector<std::uint32_t>;
    DamageTakenScriptedFixture fixture;
    MobState&                  mob = fixture.primed.runtime.Mobs().GetOrCreate(kReactionMobId);
    mob.actorId                    = kReactionMobId;
    mob.classId                    = 2201407;
    mob.zoneId                     = fixture.player->zoneId;
    mob.level                      = 30;
    mob.hpMax                      = 5000;
    mob.hp                         = 5000;
    mob.position                   = { 2.000, 0.000, 0.000, 0.000 };
    mob.isHostile = mob.isAttackable = true;

    SECTION("statuses that declare no mob holder never dispatch")
    {
        for (const std::uint32_t id : { 223218U, 223240U, 223234U, 223063U })
        {
            HoldOnMob(mob, id, 2U);
        }
        const auto result = fixture.primed.runtime.DamageMob(kReactionMobId, fixture.player->ActorId(), 101U);
        REQUIRE(result.Succeeded());
        CHECK(result.postReactionDamage == 101U);
        CHECK(mob.hp == 5000U - 101U);
        CHECK(fixture.Lua().dispatched.empty());
    }
    SECTION("Vengeance, Stoneskin and Sleep dispatch in phase order")
    {
        for (const std::uint32_t id : { 228001U, 223250U, 223133U, 223218U, 223063U })
        {
            HoldOnMob(mob, id, 1U);
        }
        const auto result = fixture.primed.runtime.DamageMob(kReactionMobId, fixture.player->ActorId(), 101U);
        REQUIRE(result.Succeeded());
        CHECK(fixture.Lua().dispatched == Ids{ 223250U, 223133U, 228001U });
    }
}

TEST_CASE("A failing hook or a request a mob cannot take contributes nothing and logs once per status", "[map][lua][effects][damage-taken][mob][action-runtime]")
{
    using namespace bahamut::map;
    constexpr std::string_view kFailureText = "damage-taken hook failed";
    std::string                log;
    {
        StatusHookLogCapture       capture(log);
        DamageTakenScriptedFixture fixture;
        MobState&                  mob = fixture.primed.runtime.Mobs().GetOrCreate(kReactionMobId);
        mob.actorId                    = kReactionMobId;
        mob.classId                    = 2201407;
        mob.zoneId                     = fixture.player->zoneId;
        mob.level                      = 30;
        mob.hpMax                      = 5000;
        mob.hp                         = 5000;
        mob.position                   = { 2.000, 0.000, 0.000, 0.000 };
        mob.isHostile = mob.isAttackable = true;
        HoldOnMob(mob, 223250U, 1U);
        HoldMobShield(mob, 100U);

        DamageTakenOutcome failed;
        failed.status  = DamageTakenStatus::Failed;
        failed.message = "forced hook failure";
        failed.requests.push_back({ DamageTakenRequestKind::SetAmount, 0U, false });
        fixture.Lua().outcomes[223133U] = failed;
        // Healing has no meaning for a mob, so the whole outcome is refused.
        DamageTakenOutcome healing = ScriptedRan({ DamageTakenRequestKind::SetAmount, 1U, false });
        healing.requests.push_back({ DamageTakenRequestKind::HealHp, 5U, false });
        fixture.Lua().outcomes[223250U] = healing;

        for (int hit = 0; hit < 3; ++hit)
        {
            const auto result = fixture.primed.runtime.DamageMob(kReactionMobId, fixture.player->ActorId(), 101U);
            REQUIRE(result.Succeeded());
            CHECK(result.postReactionDamage == 101U);
            CHECK(mob.mobModifiers.at(129U) == 100);
            CHECK(mob.statusEffects.Has(ToEffectId(23133U)));
            CHECK(mob.statusEffects.Has(ToEffectId(23250U)));
        }
    }
    std::size_t failures = 0U;
    for (std::size_t at = log.find(kFailureText); at != std::string::npos; at = log.find(kFailureText, at + 1U))
    {
        ++failures;
    }
    CHECK(failures == 2U);
}

namespace
{

// Seeds a hostile attacker mob; call before the holder so no reference outlives an insert.
void SeedReactionAttackerMob(RealLuaActionRuntime& application, const bahamut::map::MapSession& player, const std::uint32_t hp)
{
    bahamut::map::MobState& seeded = application.runtime.Mobs().GetOrCreate(kReactionAttackerId);
    seeded.actorId                 = kReactionAttackerId;
    seeded.classId                 = 2201407;
    seeded.zoneId                  = player.zoneId;
    seeded.level                   = 30;
    seeded.hpMax                   = 5000;
    seeded.hp                      = hp;
    seeded.position                = { 3.000, 0.000, 0.000, 0.000 };
    seeded.isHostile = seeded.isAttackable = true;
}

} // namespace

TEST_CASE("A mob's Vengeance does nothing when retaliation is disabled", "[map][lua][effects][damage-taken][mob][action-runtime]")
{
    using namespace bahamut::map;
    const bool playerAttacker = GENERATE(true, false);
    CAPTURE(playerAttacker);
    RealLuaActionRuntime application;
    auto&                player = BeginReactionPlayer(application);
    SeedReactionAttackerMob(application, player, 5000U);
    MobState& mob    = SeedReactionMob(application, player);
    mob.isAttackable = true;
    HoldOnMob(mob, 223250U, 1U);
    SetReactionVitals(player, 2000U, 2000U, 0U, 100U);
    player.character->parameters.mainSkillLevel = 30;
    const MobState* attacker                    = application.runtime.Mobs().Get(kReactionAttackerId);
    REQUIRE(attacker != nullptr);

    const std::uint32_t attackerId = playerAttacker ? player.ActorId() : kReactionAttackerId;
    const auto          result     = application.runtime.DamageMob(kReactionMobId, attackerId, 101U, DamageActionType::AutoAttack, false, 1U, false);
    REQUIRE(result.Succeeded());
    CHECK(result.postReactionDamage == 101U);
    CHECK(mob.hp == 5000U - 101U);
    CHECK(CountRetaliationRows(result.clientSends, 51U) == 0U);
    CHECK(player.character->parameters.hp == 2000U);
    CHECK(attacker->hp == 5000U);
}

TEST_CASE("A mob's Vengeance counter does not counter back off an attacker holding Vengeance", "[map][lua][effects][damage-taken][mob][action-runtime]")
{
    using namespace bahamut::map;
    const bool playerAttacker = GENERATE(true, false);
    CAPTURE(playerAttacker);
    RealLuaActionRuntime application;
    auto&                player = BeginReactionPlayer(application);
    SeedReactionAttackerMob(application, player, 5000U);
    MobState& mob    = SeedReactionMob(application, player);
    mob.isAttackable = true;
    HoldOnMob(mob, 223250U, 1U);
    MobState* attacker = &application.runtime.Mobs().GetOrCreate(kReactionAttackerId);
    REQUIRE(attacker != nullptr);
    if (playerAttacker)
    {
        AddReactionStatus(application, player, 223250U, 1U);
    }
    else
    {
        HoldOnMob(*attacker, 223250U, 1U);
    }
    SetReactionVitals(player, 2000U, 2000U, 0U, 100U);
    player.character->parameters.mainSkillLevel = 30;

    // 101 halves to 50 and counters 51; the attacker's own Vengeance neither halves nor counters it.
    const std::uint32_t attackerId = playerAttacker ? player.ActorId() : kReactionAttackerId;
    const auto          result     = application.runtime.DamageMob(kReactionMobId, attackerId, 101U);
    REQUIRE(result.Succeeded());
    CHECK(result.postReactionDamage == 50U);
    CHECK(mob.hp == 5000U - 50U);
    CHECK(CountRetaliationRows(result.clientSends, 51U) == 1U);
    CHECK(player.character->parameters.hp == (playerAttacker ? 2000U - 51U : 2000U));
    CHECK(attacker->hp == (playerAttacker ? 5000U : 5000U - 51U));
    CHECK(mob.statusEffects.Has(ToEffectId(23250U)));
}

TEST_CASE("A mob's Vengeance counter can kill the attacker", "[map][lua][effects][damage-taken][mob][action-runtime]")
{
    using namespace bahamut::map;
    const bool playerAttacker = GENERATE(true, false);
    CAPTURE(playerAttacker);
    RealLuaActionRuntime application;
    auto&                player = BeginReactionPlayer(application);
    SeedReactionAttackerMob(application, player, 40U);
    MobState& mob    = SeedReactionMob(application, player);
    mob.isAttackable = true;
    HoldOnMob(mob, 223250U, 1U);
    SetReactionVitals(player, playerAttacker ? 40U : 2000U, 2000U, 0U, 100U);
    player.character->parameters.mainSkillLevel = 30;

    // The 51 point counter exceeds the attacker's 40 HP; the holder still takes its halved 50.
    const std::uint32_t attackerId = playerAttacker ? player.ActorId() : kReactionAttackerId;
    const auto          result     = application.runtime.DamageMob(kReactionMobId, attackerId, 101U);
    REQUIRE(result.Succeeded());
    CHECK(result.postReactionDamage == 50U);
    CHECK(mob.hp == 5000U - 50U);
    CHECK(CountRetaliationRows(result.clientSends, 51U) == 1U);
    if (playerAttacker)
    {
        CHECK(player.character->parameters.hp == 0U);
    }
    else
    {
        const MobState* attacker = application.runtime.Mobs().Get(kReactionAttackerId);
        CHECK((attacker == nullptr || attacker->hp == 0U));
        CHECK(player.character->parameters.hp == 2000U);
    }
}

namespace
{

// The amounts of the damage-over-time pulse rows (text 10105) in a send list.
std::vector<std::uint16_t> PulseRowAmounts(const std::vector<bahamut::protocol::SubPacket>& sends)
{
    std::vector<std::uint16_t> amounts;
    for (const bahamut::protocol::SubPacket& packet : sends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
            ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == 10105U)
        {
            amounts.push_back(ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01AmountOffset));
        }
    }
    return amounts;
}

} // namespace

TEST_CASE("A damage-over-time pulse row shows the damage after Stoneskin", "[map][lua][effects][damage-taken][dot][action-runtime]")
{
    using namespace bahamut::map;
    // A 30 point pulse against a 20 point shield shows and deals 10.
    SECTION("player")
    {
        RealLuaActionRuntime application;
        auto&                player = BeginReactionPlayer(application);
        AddReactionStatus(application, player, 223133U, 1U, 20U);
        player.actorModifiers.push_back({ player.ActorId(), 128U, 30 });
        SetReactionVitals(player, 2000U, 2000U, 0U, 100U);
        const auto tick = application.runtime.TickStatusEffectsAt(player.sessionId, 10000U);
        CHECK(PulseRowAmounts(tick.clientSends) == std::vector<std::uint16_t>{ 10U });
        CHECK(player.character->parameters.hp == 2000U - 10U);
    }
    SECTION("mob")
    {
        RealLuaActionRuntime    application;
        auto&                   player      = BeginReactionPlayer(application);
        constexpr std::uint32_t kPulseMobId = 0x400B0011U;
        MobState&               mob         = application.runtime.Mobs().GetOrCreate(kPulseMobId);
        mob.actorId                         = kPulseMobId;
        mob.zoneId                          = player.zoneId;
        mob.hp = mob.hpMax = 500U;
        mob.isHostile = mob.isAttackable = true;
        mob.position = mob.homePosition = player.character->position;
        mob.position.x += 100.0;
        HoldMobShield(mob, 20U);
        mob.mobModifiers[128U] = 30;
        const auto tick        = application.runtime.TickMobAt(kPulseMobId, 1000U);
        REQUIRE(tick.Succeeded());
        CHECK(PulseRowAmounts(tick.clientSends) == std::vector<std::uint16_t>{ 10U });
        CHECK(mob.hp == 500U - 10U);
    }
}

TEST_CASE("A damage-over-time pulse row equals the HP lost when the Stoneskin hook fails", "[map][lua][effects][damage-taken][dot][action-runtime]")
{
    using namespace bahamut::map;
    std::string log;
    {
        StatusHookLogCapture       capture(log);
        DamageTakenScriptedFixture fixture;
        DamageTakenOutcome         failed;
        failed.status                   = DamageTakenStatus::Failed;
        failed.message                  = "forced hook failure";
        fixture.Lua().outcomes[223133U] = failed;

        SECTION("player")
        {
            fixture.Hold(223133U);
            fixture.player->actorModifiers.push_back({ fixture.player->ActorId(), 128U, 30 });
            fixture.player->actorModifiers.push_back({ fixture.player->ActorId(), 129U, 20 });
            const auto tick = fixture.primed.runtime.TickStatusEffectsAt(fixture.player->sessionId, 10000U);
            CHECK(PulseRowAmounts(tick.clientSends) == std::vector<std::uint16_t>{ 30U });
            CHECK(fixture.player->character->parameters.hp == 2000U - 30U);
        }
        SECTION("mob")
        {
            constexpr std::uint32_t kPulseMobId = 0x400B0011U;
            MobState&               mob         = fixture.primed.runtime.Mobs().GetOrCreate(kPulseMobId);
            mob.actorId                         = kPulseMobId;
            mob.zoneId                          = fixture.player->zoneId;
            mob.hp = mob.hpMax = 500U;
            mob.isHostile = mob.isAttackable = true;
            mob.position = mob.homePosition = fixture.player->character->position;
            mob.position.x += 100.0;
            HoldMobShield(mob, 20U);
            mob.mobModifiers[128U] = 30;
            const auto tick        = fixture.primed.runtime.TickMobAt(kPulseMobId, 1000U);
            REQUIRE(tick.Succeeded());
            CHECK(PulseRowAmounts(tick.clientSends) == std::vector<std::uint16_t>{ 30U });
            CHECK(mob.hp == 500U - 30U);
        }
    }
}

namespace bahamut::map
{

// Reaches the private mob modifier dispatch the status owners call.
struct MapRuntimeMobModifierTestAccess
{
    static void Fire(MapRuntime& runtime, MobState& mob, const StatusEffect& effect, std::uint32_t fullStatusId, int sign)
    {
        runtime.FireMobStatusModifierHook(mob, effect, fullStatusId, sign);
    }

    static void Finalize(MapRuntime& runtime, MobState& mob, std::uint32_t fullStatusId)
    {
        runtime.FinalizeMobStatusRecord(mob, fullStatusId);
    }
};

} // namespace bahamut::map

namespace
{

using MobModifierMap = std::unordered_map<std::uint32_t, std::int32_t>;

constexpr std::uint32_t kMobModActor          = 0x40001001U;
constexpr std::uint32_t kMobModAccuracy       = 15U;
constexpr std::uint32_t kMobModEvasion        = 16U;
constexpr std::uint32_t kMobModAttack         = 17U;
constexpr std::uint32_t kMobModDefense        = 18U;
constexpr std::uint32_t kMobModRegenDown      = 128U;
constexpr std::uint32_t kMobModStoneskin      = 129U;
constexpr std::uint32_t kMobModBystander      = 3U;
constexpr std::int32_t  kMobModBystanderValue = 7;
constexpr std::int32_t  kMobModInt32Max       = std::numeric_limits<std::int32_t>::max();

bahamut::map::StatusEffect MakeMobModEffect(
    const std::uint32_t fullStatusId,
    const std::uint64_t magnitude,
    const std::uint32_t source = 0U,
    const std::uint8_t  tier   = 0U)
{
    bahamut::map::StatusEffect effect;
    effect.id            = bahamut::map::ToEffectId(fullStatusId - 200000U);
    effect.magnitude     = magnitude;
    effect.sourceActorId = source;
    effect.tier          = tier;
    return effect;
}

MobModifierMap MobModBaseline()
{
    return { { kMobModBystander, kMobModBystanderValue } };
}

// One mob under the production scripts, with no player.
struct MobModifierRealFixture
{
    RealLuaActionRuntime    application;
    bahamut::map::MobState& mob = application.runtime.Mobs().GetOrCreate(kMobModActor);

    MobModifierRealFixture()
    {
        mob.actorId      = kMobModActor;
        mob.mobModifiers = MobModBaseline();
    }

    void Gain(const bahamut::map::StatusEffect& effect, const std::uint32_t fullStatusId)
    {
        bahamut::map::MapRuntimeMobModifierTestAccess::Fire(application.runtime, mob, effect, fullStatusId, +1);
    }

    void Lose(const bahamut::map::StatusEffect& effect, const std::uint32_t fullStatusId)
    {
        bahamut::map::MapRuntimeMobModifierTestAccess::Fire(application.runtime, mob, effect, fullStatusId, -1);
    }
};

// Answers each gain and loss with a scripted outcome (absent when none is set).
class ScriptedMobModifierRuntime final : public bahamut::map::IMapLuaRuntime
{
public:
    std::map<bool, bahamut::map::MobModifierOutcome> outcomes;
    std::vector<bool>                                calls;
    std::uint64_t                                    generation = 1U;

    [[nodiscard]] bahamut::map::MobModifierOutcome RunMobModifierHook(
        std::uint32_t, const bahamut::map::MobState&, const bahamut::map::StatusEffect&, const bool gain) override
    {
        calls.push_back(gain);
        bahamut::map::MobModifierOutcome outcome;
        if (const auto found = outcomes.find(gain); found != outcomes.end())
        {
            outcome = found->second;
        }
        outcome.scriptGeneration = generation;
        return outcome;
    }

    [[nodiscard]] bahamut::map::MapLuaRuntimeStatus CallPlayerHook(
        bahamut::map::MapLuaHookKind hook,
        bahamut::map::MapSession&    session,
        std::uint32_t                zoneId,
        std::string_view             zoneName) override
    {
        bahamut::map::MapLuaRuntimeStatus status;
        status.hook        = hook;
        status.sessionId   = session.sessionId;
        status.characterId = session.character.has_value() ? session.character->id : 0U;
        status.zoneId      = zoneId;
        status.zoneName    = std::string(zoneName);
        status.executed    = true;
        return status;
    }
};

constexpr std::uint32_t kMobModPoison = 223011U;

struct MobModifierScriptedFixture
{
    PrimedMapRuntime<ScriptedMobModifierRuntime> primed{ MakeCharacter() };
    bahamut::map::MobState&                      mob    = primed.runtime.Mobs().GetOrCreate(kMobModActor);
    bahamut::map::StatusEffect                   effect = MakeMobModEffect(kMobModPoison, 5U);

    MobModifierScriptedFixture()
    {
        mob.actorId      = kMobModActor;
        mob.mobModifiers = MobModBaseline();
    }

    static bahamut::map::MobModifierOutcome Ran(std::vector<bahamut::map::MobModifierRequest> requests)
    {
        bahamut::map::MobModifierOutcome outcome;
        outcome.status   = bahamut::map::MobModifierStatus::Ran;
        outcome.requests = std::move(requests);
        return outcome;
    }

    static bahamut::map::MobModifierOutcome Failed()
    {
        bahamut::map::MobModifierOutcome outcome;
        outcome.status  = bahamut::map::MobModifierStatus::Failed;
        outcome.message = "forced hook failure";
        return outcome;
    }

    ScriptedMobModifierRuntime& Lua()
    {
        return primed.luaRuntime;
    }

    void Gain()
    {
        bahamut::map::MapRuntimeMobModifierTestAccess::Fire(primed.runtime, mob, effect, kMobModPoison, +1);
    }

    void Lose()
    {
        bahamut::map::MapRuntimeMobModifierTestAccess::Fire(primed.runtime, mob, effect, kMobModPoison, -1);
    }
};

std::filesystem::path MobModifierFixtureRoot()
{
    return std::filesystem::current_path() / "src" / "test" / "tests" / "fixtures" / "lua" / "mob_modifier_hooks";
}

std::size_t CountOccurrences(const std::string& text, const std::string_view needle)
{
    std::size_t count = 0U;
    for (std::size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1U))
    {
        ++count;
    }
    return count;
}

} // namespace

// Every modifier status adds sign * scale * magnitude on gain, and its loss
// takes it back, erasing an entry that returns to zero.
TEST_CASE("a mob gaining and losing each modifier status returns its modifiers to baseline", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    struct Row
    {
        std::uint32_t statusId;
        std::uint32_t modifierId;
        std::int32_t  perMagnitude;
    };

    const std::vector<Row> rows = {
        { 223007U, kMobModAccuracy, -1 },  // Blind
        { 223034U, kMobModAttack, -1 },    // Attack Down
        { 223139U, kMobModAttack, -1 },    // Attack Absorbed
        { 223143U, kMobModAttack, +1 },    // Absorb Attack
        { 223038U, kMobModDefense, -1 },   // Defense Down
        { 223140U, kMobModDefense, -1 },   // Defense Absorbed
        { 223144U, kMobModDefense, +1 },   // Absorb Defense
        { 223141U, kMobModAccuracy, -1 },  // Accuracy Absorbed
        { 223145U, kMobModAccuracy, +1 },  // Absorb Accuracy
        { 223142U, kMobModEvasion, -1 },   // Evasion Absorbed
        { 223039U, kMobModEvasion, +1 },   // Evasion Up
        { 223146U, kMobModEvasion, +1 },   // Absorb Evasion
        { 223011U, kMobModRegenDown, +1 }, // Poison
        { 223206U, kMobModRegenDown, +1 }, // Goring Blade
        { 223235U, kMobModRegenDown, +1 }, // Aero
        { 223262U, kMobModRegenDown, +1 }, // Flare II
    };
    for (const Row& row : rows)
    {
        CAPTURE(row.statusId);
        MobModifierRealFixture fixture;
        const auto             effect = MakeMobModEffect(row.statusId, 25U);
        fixture.Gain(effect, row.statusId);
        REQUIRE(fixture.mob.mobModifiers.contains(row.modifierId));
        CHECK(fixture.mob.mobModifiers.at(row.modifierId) == row.perMagnitude * 25);
        CHECK(fixture.mob.mobModifiers.at(kMobModBystander) == kMobModBystanderValue);
        fixture.Lose(effect, row.statusId);
        CHECK(fixture.mob.mobModifiers == MobModBaseline());
        CHECK(fixture.mob.statusModifierRecords.empty());
    }
}

TEST_CASE("a mob holding either Bloodletter carries a fixed 15 Regen Down", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    for (const std::uint32_t statusId : { 223127U, 223241U })
    {
        CAPTURE(statusId);
        MobModifierRealFixture fixture;
        const auto             effect = MakeMobModEffect(statusId, 99U);
        fixture.Gain(effect, statusId);
        CHECK(fixture.mob.mobModifiers.at(kMobModRegenDown) == 15);
        fixture.Lose(effect, statusId);
        CHECK(fixture.mob.mobModifiers == MobModBaseline());
    }
}

TEST_CASE("a mob's Stoneskin assigns the shared pool and erases it on loss", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    MobModifierRealFixture fixture;
    const auto             first = MakeMobModEffect(223133U, 40U);
    fixture.Gain(first, 223133U);
    CHECK(fixture.mob.mobModifiers.at(kMobModStoneskin) == 40);
    // Damage has spent part of the pool; the loss still clears all of it.
    fixture.mob.mobModifiers[kMobModStoneskin] = 12;
    fixture.Lose(first, 223133U);
    CHECK_FALSE(fixture.mob.mobModifiers.contains(kMobModStoneskin));
    // A replacement assigns its own pool rather than stacking on a remnant.
    const auto second                          = MakeMobModEffect(223133U, 25U);
    fixture.mob.mobModifiers[kMobModStoneskin] = 3;
    fixture.Gain(second, 223133U);
    CHECK(fixture.mob.mobModifiers.at(kMobModStoneskin) == 25);
    fixture.Lose(second, 223133U);
    CHECK(fixture.mob.mobModifiers == MobModBaseline());
}

TEST_CASE("an over-range magnitude clamps to 32 bits for a mob", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    constexpr std::uint64_t kHuge = 4294967295ULL;

    struct Row
    {
        std::uint32_t statusId;
        std::uint32_t modifierId;
        std::int32_t  expected;
    };

    const std::vector<Row> rows = {
        { 223011U, kMobModRegenDown, kMobModInt32Max },
        { 223143U, kMobModAttack, kMobModInt32Max },
        { 223007U, kMobModAccuracy, -kMobModInt32Max },
        { 223133U, kMobModStoneskin, kMobModInt32Max },
    };
    for (const Row& row : rows)
    {
        CAPTURE(row.statusId);
        MobModifierRealFixture fixture;
        const auto             effect = MakeMobModEffect(row.statusId, kHuge);
        fixture.Gain(effect, row.statusId);
        CHECK(fixture.mob.mobModifiers.at(row.modifierId) == row.expected);
        fixture.Lose(effect, row.statusId);
        CHECK(fixture.mob.mobModifiers == MobModBaseline());
    }
}

TEST_CASE("two sources of one modifier add and unwind independently on a mob", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    MobModifierRealFixture fixture;
    SECTION("Poison and Aero in either order")
    {
        const auto poison = MakeMobModEffect(223011U, 10U);
        const auto aero   = MakeMobModEffect(223235U, 4U);
        fixture.Gain(poison, 223011U);
        fixture.Gain(aero, 223235U);
        CHECK(fixture.mob.mobModifiers.at(kMobModRegenDown) == 14);
        fixture.Lose(poison, 223011U);
        CHECK(fixture.mob.mobModifiers.at(kMobModRegenDown) == 4);
        fixture.Lose(aero, 223235U);
        CHECK(fixture.mob.mobModifiers == MobModBaseline());
    }
    SECTION("Attack Absorbed and Absorb Attack, loss in both orders")
    {
        const bool absorbedFirst = GENERATE(true, false);
        CAPTURE(absorbedFirst);
        const auto absorbed = MakeMobModEffect(223139U, 20U);
        const auto absorb   = MakeMobModEffect(223143U, 5U);
        fixture.Gain(absorbed, 223139U);
        CHECK(fixture.mob.mobModifiers.at(kMobModAttack) == -20);
        fixture.Gain(absorb, 223143U);
        CHECK(fixture.mob.mobModifiers.at(kMobModAttack) == -15);
        if (absorbedFirst)
        {
            fixture.Lose(absorbed, 223139U);
            CHECK(fixture.mob.mobModifiers.at(kMobModAttack) == 5);
            fixture.Lose(absorb, 223143U);
        }
        else
        {
            fixture.Lose(absorb, 223143U);
            CHECK(fixture.mob.mobModifiers.at(kMobModAttack) == -20);
            fixture.Lose(absorbed, 223139U);
        }
        CHECK(fixture.mob.mobModifiers == MobModBaseline());
    }
    SECTION("an exact cancel erases the entry")
    {
        const auto absorbed = MakeMobModEffect(223139U, 5U);
        const auto absorb   = MakeMobModEffect(223143U, 5U);
        fixture.Gain(absorbed, 223139U);
        fixture.Gain(absorb, 223143U);
        CHECK_FALSE(fixture.mob.mobModifiers.contains(kMobModAttack));
        fixture.Lose(absorbed, 223139U);
        fixture.Lose(absorb, 223143U);
        CHECK(fixture.mob.mobModifiers == MobModBaseline());
    }
}

TEST_CASE("a replacement reverses the old magnitude before adding the new one on a mob", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    MobModifierRealFixture fixture;
    const auto             old = MakeMobModEffect(223011U, 10U);
    fixture.Gain(old, 223011U);
    CHECK(fixture.mob.mobModifiers.at(kMobModRegenDown) == 10);
    // The replace path removes the old effect, then gains the new one.
    fixture.Lose(old, 223011U);
    CHECK_FALSE(fixture.mob.mobModifiers.contains(kMobModRegenDown));
    const auto replacement = MakeMobModEffect(223011U, 6U);
    fixture.Gain(replacement, 223011U);
    CHECK(fixture.mob.mobModifiers.at(kMobModRegenDown) == 6);
    fixture.Lose(replacement, 223011U);
    CHECK(fixture.mob.mobModifiers == MobModBaseline());
}

TEST_CASE("Taunted locks a mob's enmity to the source and clears on loss", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    MobModifierRealFixture fixture;
    const auto             taunt = MakeMobModEffect(223073U, 0U, 0x100U);
    CHECK_FALSE(fixture.mob.enmity.EnmityLockTarget().has_value());
    fixture.Gain(taunt, 223073U);
    REQUIRE(fixture.mob.enmity.EnmityLockTarget().has_value());
    CHECK(*fixture.mob.enmity.EnmityLockTarget() == 0x100U);
    CHECK(fixture.mob.mobModifiers == MobModBaseline());
    // The production loss hook is what clears the lock, not the record.
    const auto lossHook = bahamut::map::EvaluateMobModifierHook(fixture.application.host, 223073U, fixture.mob, taunt, false);
    REQUIRE(lossHook.status == bahamut::map::MobModifierStatus::Ran);
    REQUIRE(lossHook.requests.size() == 1U);
    CHECK(lossHook.requests[0].op == bahamut::map::MobModifierOp::ClearEnmityLock);
    fixture.Lose(taunt, 223073U);
    CHECK_FALSE(fixture.mob.enmity.EnmityLockTarget().has_value());
    CHECK(fixture.mob.statusModifierRecords.empty());
}

TEST_CASE("a status outside the mob modifier set leaves a mob's modifiers untouched", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    // Glare and Sanguine Rite III have player leaves but no mob holder; Stun
    // has no leaf.
    for (const std::uint32_t statusId : { 223010U, 223240U, 223015U })
    {
        CAPTURE(statusId);
        MobModifierRealFixture fixture;
        const auto             effect = MakeMobModEffect(statusId, 30U);
        fixture.Gain(effect, statusId);
        CHECK(fixture.mob.mobModifiers == MobModBaseline());
        CHECK(fixture.mob.statusModifierRecords.empty());
        fixture.Lose(effect, statusId);
        CHECK(fixture.mob.mobModifiers == MobModBaseline());
    }
}

TEST_CASE("a mob without a script runtime gets no status modifier", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    PrimedMapRuntime<void>  primed{ MakeCharacter() };
    bahamut::map::MobState& mob = primed.runtime.Mobs().GetOrCreate(kMobModActor);
    mob.actorId                 = kMobModActor;
    bahamut::map::MapRuntimeMobModifierTestAccess::Fire(
        primed.runtime, mob, MakeMobModEffect(223011U, 30U), 223011U, +1);
    CHECK(mob.mobModifiers.empty());
    CHECK(mob.statusModifierRecords.empty());
}

TEST_CASE("a mob gain that fails leaves nothing applied and is logged once per generation", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    constexpr std::string_view kFailureText = "mob status modifier hook failed";
    std::string                log;
    {
        StatusHookLogCapture       capture(log);
        MobModifierScriptedFixture fixture;
        fixture.Lua().outcomes[true]  = MobModifierScriptedFixture::Failed();
        fixture.Lua().outcomes[false] = MobModifierScriptedFixture::Ran({ { bahamut::map::MobModifierOp::AddModifier, kMobModRegenDown, -5 } });
        fixture.Gain();
        CHECK(fixture.mob.mobModifiers == MobModBaseline());
        REQUIRE(fixture.mob.statusModifierRecords.contains(kMobModPoison));
        CHECK(fixture.mob.statusModifierRecords.at(kMobModPoison).gainFailed);
        // The marker makes the loss skip its hook, so nothing is subtracted.
        fixture.Lose();
        CHECK(fixture.Lua().calls == std::vector<bool>{ true });
        CHECK(fixture.mob.mobModifiers == MobModBaseline());
        CHECK(fixture.mob.statusModifierRecords.empty());
        // Same generation: not logged again.
        fixture.Gain();
        fixture.Lose();
        // A run that succeeds re-arms the log.
        fixture.Lua().outcomes[true]  = MobModifierScriptedFixture::Ran({});
        fixture.Lua().outcomes[false] = MobModifierScriptedFixture::Ran({});
        fixture.Gain();
        fixture.Lose();
        fixture.Lua().outcomes[true] = MobModifierScriptedFixture::Failed();
        fixture.Gain();
        fixture.Lose();
        // A reload makes the next failure log again.
        ++fixture.Lua().generation;
        fixture.Gain();
        fixture.Lose();
        CHECK(fixture.mob.mobModifiers == MobModBaseline());
    }
    CHECK(CountOccurrences(log, kFailureText) == 3U);
    CHECK(log.find("statusId=223011") != std::string::npos);
}

TEST_CASE("a mob loss that fails or is absent applies the recorded inverse", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    std::string log;
    {
        StatusHookLogCapture       capture(log);
        MobModifierScriptedFixture fixture;
        std::int32_t               base   = 0;
        const auto                 gained = MobModifierScriptedFixture::Ran({ { bahamut::map::MobModifierOp::AddModifier, kMobModRegenDown, 5 },
                                                                              { bahamut::map::MobModifierOp::AddModifier, kMobModAttack, -2 },
                                                                              { bahamut::map::MobModifierOp::LockEnmity, 0x100U, 0 } });
        fixture.Lua().outcomes[true]      = gained;
        SECTION("the loss hook errors")
        {
            fixture.Lua().outcomes[false] = MobModifierScriptedFixture::Failed();
        }
        SECTION("the loss hook is absent")
        {
        }
        SECTION("the loss hook records a sum out of range")
        {
            base                                       = 100;
            fixture.mob.mobModifiers[kMobModRegenDown] = base;
            fixture.Lua().outcomes[false]              = MobModifierScriptedFixture::Ran({ { bahamut::map::MobModifierOp::AddModifier, kMobModRegenDown, kMobModInt32Max } });
        }
        fixture.Gain();
        CHECK(fixture.mob.mobModifiers.at(kMobModRegenDown) == base + 5);
        CHECK(fixture.mob.mobModifiers.at(kMobModAttack) == -2);
        REQUIRE(fixture.mob.enmity.EnmityLockTarget().has_value());
        fixture.Lose();
        CHECK(fixture.mob.statusModifierRecords.empty());
        CHECK_FALSE(fixture.mob.enmity.EnmityLockTarget().has_value());
        CHECK_FALSE(fixture.mob.mobModifiers.contains(kMobModAttack));
        CHECK(fixture.mob.mobModifiers.at(kMobModBystander) == kMobModBystanderValue);
        if (base == 0)
        {
            CHECK_FALSE(fixture.mob.mobModifiers.contains(kMobModRegenDown));
        }
        else
        {
            CHECK(fixture.mob.mobModifiers.at(kMobModRegenDown) == base);
        }
    }
}

TEST_CASE("a mob gain whose modifier sum leaves 32 bits applies nothing", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    std::string log;
    {
        StatusHookLogCapture       capture(log);
        MobModifierScriptedFixture fixture;
        fixture.mob.mobModifiers[kMobModRegenDown] = kMobModInt32Max - 1;
        fixture.Lua().outcomes[true]               = MobModifierScriptedFixture::Ran({ { bahamut::map::MobModifierOp::AddModifier, kMobModAttack, 3 },
                                                                                       { bahamut::map::MobModifierOp::AddModifier, kMobModRegenDown, 5 } });
        fixture.Gain();
        MobModifierMap expected    = MobModBaseline();
        expected[kMobModRegenDown] = kMobModInt32Max - 1;
        CHECK(fixture.mob.mobModifiers == expected);
        REQUIRE(fixture.mob.statusModifierRecords.contains(kMobModPoison));
        CHECK(fixture.mob.statusModifierRecords.at(kMobModPoison).gainFailed);
    }
    CHECK(log.find("modifier out of range") != std::string::npos);
}

TEST_CASE("a mob modifier hook reads the leaf and records only validated owner calls", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    using namespace bahamut::map;
    bahamut::lua::LuaHost host(MobModifierFixtureRoot());
    MobState              mob;
    mob.actorId                        = kMobModActor;
    mob.mobModifiers[kMobModStoneskin] = 15;
    StatusEffect effect                = MakeMobModEffect(223262U, 9U, 0x100U, 2U);

    // The gain reads the map as it stood and the effect's getters.
    const auto gain = EvaluateMobModifierHook(host, 223262U, mob, effect, true);
    REQUIRE(gain.status == MobModifierStatus::Ran);
    REQUIRE(gain.requests.size() == 4U);
    CHECK(gain.requests[0].op == MobModifierOp::AddModifier);
    CHECK(gain.requests[0].id == kMobModStoneskin);
    CHECK(gain.requests[0].delta == 25);
    CHECK(gain.requests[1].id == kMobModAttack);
    CHECK(gain.requests[1].delta == 9);
    CHECK(gain.requests[2].id == kMobModDefense);
    CHECK(gain.requests[2].delta == -2);
    CHECK(gain.requests[3].op == MobModifierOp::LockEnmity);
    CHECK(gain.requests[3].id == 0x100U);

    // onMobLose wins over an onLose that would fail.
    const auto lose = EvaluateMobModifierHook(host, 223262U, mob, effect, false);
    REQUIRE(lose.status == MobModifierStatus::Ran);
    REQUIRE(lose.requests.size() == 1U);
    CHECK(lose.requests[0].op == MobModifierOp::ClearEnmityLock);

    // An over-range magnitude reaches the leaf clamped.
    effect.magnitude   = 4294967295ULL;
    const auto clamped = EvaluateMobModifierHook(host, 223262U, mob, effect, true);
    REQUIRE(clamped.status == MobModifierStatus::Ran);
    REQUIRE(clamped.requests.size() == 4U);
    CHECK(clamped.requests[1].delta == kMobModInt32Max);
}

TEST_CASE("a mob modifier hook that errors or records a refused call contributes nothing", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    using namespace bahamut::map;
    bahamut::lua::LuaHost host(MobModifierFixtureRoot());
    MobState              mob;
    const StatusEffect    effect = MakeMobModEffect(223011U, 5U);

    // Poison: the gain raises an error.
    const auto raised = EvaluateMobModifierHook(host, 223011U, mob, effect, true);
    CHECK(raised.status == MobModifierStatus::Failed);
    CHECK(raised.requests.empty());
    CHECK_FALSE(raised.message.empty());

    // Aero: delHP has no mob meaning, so the hook fails.
    const auto unsupported = EvaluateMobModifierHook(host, 223235U, mob, effect, true);
    CHECK(unsupported.status == MobModifierStatus::Failed);
    CHECK(unsupported.requests.empty());

    // Goring Blade: a fractional amount is refused and the valid call before it is dropped.
    const auto fractional = EvaluateMobModifierHook(host, 223206U, mob, effect, true);
    CHECK(fractional.status == MobModifierStatus::Failed);
    CHECK(fractional.requests.empty());

    // Bloodletter II has no loss hook, so its loss is absent.
    CHECK(EvaluateMobModifierHook(host, 223241U, mob, effect, true).status == MobModifierStatus::Ran);
    CHECK(EvaluateMobModifierHook(host, 223241U, mob, effect, false).status == MobModifierStatus::Absent);

    // Blind declares mob hooks but this root has no leaf: absent, not failed.
    CHECK(EvaluateMobModifierHook(host, 223007U, mob, effect, true).status == MobModifierStatus::Absent);

    // A status that declares no mob hooks is absent whatever its leaf holds.
    CHECK(EvaluateMobModifierHook(host, 223240U, mob, effect, true).status == MobModifierStatus::Absent);

    // Twenty-four statuses declare mob hooks; the fixture root completes four.
    CHECK(FindMissingMobModifierHooks(host).size() == 20U);
}

TEST_CASE("a drained mob Stoneskin whose loss fails or is missing ends erased", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    std::string log;
    {
        StatusHookLogCapture       capture(log);
        MobModifierScriptedFixture fixture;
        fixture.Lua().outcomes[true] = MobModifierScriptedFixture::Ran({ { bahamut::map::MobModifierOp::AssignModifier, kMobModStoneskin, 40 } });
        SECTION("the loss hook errors")
        {
            fixture.Lua().outcomes[false] = MobModifierScriptedFixture::Failed();
        }
        SECTION("the loss hook is missing")
        {
        }
        fixture.Gain();
        CHECK(fixture.mob.mobModifiers.at(kMobModStoneskin) == 40);
        // Damage drained the pool to 12; the loss still erases all of it.
        fixture.mob.mobModifiers[kMobModStoneskin] = 12;
        fixture.Lose();
        CHECK(fixture.mob.mobModifiers == MobModBaseline());
        CHECK(fixture.mob.statusModifierRecords.empty());
    }
}

TEST_CASE("a mob gain with no hook leaves its later loss from touching other contributions", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    MobModifierScriptedFixture fixture;
    // Another source already holds 7 Regen Down; Poison's gain has no hook.
    fixture.mob.mobModifiers[kMobModRegenDown] = 7;
    fixture.Gain();
    REQUIRE(fixture.mob.statusModifierRecords.contains(kMobModPoison));
    CHECK(fixture.mob.statusModifierRecords.at(kMobModPoison).gainFailed);
    // The leaf now exists; its loss must not subtract what was never added.
    fixture.Lua().outcomes[false] = MobModifierScriptedFixture::Ran({ { bahamut::map::MobModifierOp::AddModifier, kMobModRegenDown, -5 } });
    fixture.Lose();
    CHECK(fixture.Lua().calls == std::vector<bool>{ true });
    CHECK(fixture.mob.mobModifiers.at(kMobModRegenDown) == 7);
    CHECK(fixture.mob.statusModifierRecords.empty());
}

TEST_CASE("a mob loss that differs from its recorded gain is corrected and logged", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    constexpr std::string_view kMismatchText = "loss did not match the recorded gain";
    std::string                log;
    {
        StatusHookLogCapture       capture(log);
        MobModifierScriptedFixture fixture;
        fixture.Lua().outcomes[true]  = MobModifierScriptedFixture::Ran({ { bahamut::map::MobModifierOp::AddModifier, kMobModRegenDown, 15 } });
        fixture.Lua().outcomes[false] = MobModifierScriptedFixture::Ran({ { bahamut::map::MobModifierOp::AddModifier, kMobModRegenDown, -10 } });
        for (int round = 0; round < 2; ++round)
        {
            // Another source holds 4; the leaf was reloaded to subtract 10, not 15.
            fixture.mob.mobModifiers[kMobModRegenDown] = 4;
            fixture.Gain();
            CHECK(fixture.mob.mobModifiers.at(kMobModRegenDown) == 19);
            fixture.Lose();
            CHECK(fixture.mob.mobModifiers.at(kMobModRegenDown) == 4);
            CHECK(fixture.mob.statusModifierRecords.empty());
        }
    }
    // Each round's mismatch is logged; a successful gain re-arms the log.
    CHECK(CountOccurrences(log, kMismatchText) == 2U);
}

TEST_CASE("a mob status removed without its loss hook settles its record", "[map][lua][mob][status][effects][mob-status-modifiers]")
{
    MobModifierRealFixture fixture;
    const auto             poison = MakeMobModEffect(223011U, 10U);
    const auto             taunt  = MakeMobModEffect(223073U, 0U, 0x100U);
    fixture.Gain(poison, 223011U);
    fixture.Gain(taunt, 223073U);
    bahamut::map::MapRuntimeMobModifierTestAccess::Finalize(fixture.application.runtime, fixture.mob, 223011U);
    bahamut::map::MapRuntimeMobModifierTestAccess::Finalize(fixture.application.runtime, fixture.mob, 223073U);
    CHECK(fixture.mob.mobModifiers == MobModBaseline());
    CHECK_FALSE(fixture.mob.enmity.EnmityLockTarget().has_value());
    CHECK(fixture.mob.statusModifierRecords.empty());
}
