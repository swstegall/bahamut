#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "ability.h"
#include "actor/player_init.h"
#include "battle/battle_command_request.h"
#include "battle/body_radius.h"
#include "battle/spell_interruption.h"
#include "data/enums/command.h"
#include "data/enums/status_effect.h"
#include "harness/require.h"
#include "harness/starter_actions.h"
#include "harness/test_game_messages.h"
#include "inventory/item_persistence.h"
#include "lua/items.h"
#include "map/map_runtime_movement.h"
#include "map_constants.h"
#include "map_lua_runtime_tests_common.h"
#include "map_runtime_tests_common.h"
#include "map_settings.h"
#include "spell.h"

#include "battle/spell_interruption.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <limits>
#include <numbers>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

TEST_CASE("Active job does not grant an unlearned action", "[map][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(MakeCharacter());
    auto                                                      zones = MakeZoneRegistry();
    SeededMapRuntime                                          runtime(zones);
    PrimeLoggedInRuntime(runtime);
    auto& character                     = *runtime.Sessions().GetSession(0x100)->character;
    character.parameters.mainSkill      = bahamut::ClassId::Mrd;
    character.parameters.mainSkillLevel = 50;
    character.classLevels.mrd           = 50;
    character.currentJob                = bahamut::ClassId::War;
    character.acquiredCommands.clear();
    runtime.Commands().availabilityIndex.Add(bahamut::ClassId::War, 1, 27186);
    runtime.Commands().levelIndex.Add(bahamut::ClassId::War, 1, 27186);
    runtime.BattleCommands().Register(27186, { BattleCommandType::Ability, "actions/abilities/vengeance" });
    INFO("Level 50 Warrior has no explicit Vengeance grant");
    REQUIRE_FALSE(IsActionAcquired(character, runtime.Commands(), 27186));
    character.hotbar.entries = { { 0, 27186, 0 } };
    REQUIRE_FALSE(PrepareAdditionalActionLayout(character, runtime.Commands()).compatibility[0]);
    REQUIRE(runtime.ProcessCommandRequest(0x100, 27186, character.id, 0).error == MapCastBattleCommandError::CommandNotAvailable);
    REQUIRE(runtime.CastBattleCommand(0x100, 27186, character.id, 0).error == MapCastBattleCommandError::CommandNotAvailable);
    INFO("A learned action becomes usable only for its own active job");
    character.acquiredCommands = { 27186 };
    REQUIRE(CanUseAdditionalAction(character, runtime.Commands(), 27186));
    character.currentJob = bahamut::kNoClassId;
    REQUIRE_FALSE(CanUseAdditionalAction(character, runtime.Commands(), 27186));
    character.currentJob = bahamut::ClassId::Blm;
    REQUIRE_FALSE(CanUseAdditionalAction(character, runtime.Commands(), 27186));
}

TEST_CASE("Learned job action survives stone removal", "[map][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    auto character                      = MakeCharacter();
    character.parameters.mainSkill      = bahamut::ClassId::Thm;
    character.parameters.mainSkillLevel = 30;
    character.classLevels.thm           = 30;
    character.currentJob                = bahamut::ClassId::Blm;
    character.acquiredCommands          = { 27305 };
    character.completedQuests.push_back(111261);
    ::FindCharacterItemPackage(character, kCharacterItemPackageKeyItems)->items.push_back({ 5001, 2000207, 1, 1 });
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(character);
    auto                                                      zones = MakeZoneRegistry();
    FakeMapLuaRuntime                                         lua;
    lua.runtimeActionHook = MapLuaHookKind::OnLogin;
    MapLuaRuntimeAction change;
    change.kind          = MapLuaRuntimeActionKind::PlayerChangeJob;
    change.playerJobMode = 2;
    lua.runtimeActions   = { change };
    SeededMapRuntime runtime(zones, lua);
    PrimeLoggedInRuntime(runtime);
    auto& removed = *runtime.Sessions().GetSession(0x100)->character;
    ::FindCharacterItemPackage(removed, kCharacterItemPackageKeyItems)->items.clear();
    INFO("Removing Black Mage and its stone preserves Convert, without learning Burst");
    REQUIRE(removed.currentJob == bahamut::kNoClassId);
    REQUIRE(IsActionAcquired(removed, runtime.Commands(), 27305));
    REQUIRE_FALSE(IsActionAcquired(removed, runtime.Commands(), 27316));
    change.playerJobMode = 1;
    lua.runtimeActions   = { change };
    PrimeLoggedInRuntime(runtime);
    const auto& restored = *runtime.Sessions().GetSession(0x100)->character;
    REQUIRE(restored.currentJob == bahamut::ClassId::Blm);
    REQUIRE(restored.acquiredCommands == std::vector<std::uint32_t>{ 27305 });
    REQUIRE_FALSE(IsActionAcquired(restored, runtime.Commands(), 27316));
    REQUIRE(dbInterface.db.callsMatching(kSaveCharacterCommandSql).empty());
}

TEST_CASE("Job action grant publishes once after the save", "[map][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(MakeCharacter());
    auto                                                      zones = MakeZoneRegistry();
    SeededMapRuntime                                          runtime(zones);
    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(dbInterface.db, runtime, 0x200);
    INFO("A visible peer must receive no owner acquisition state");
    REQUIRE(EstablishPeerVisibilityPair(runtime, 0x100, 0x200));
    const std::string sql(kSaveCharacterCommandSql);
    dbInterface.db.onFailureOnce(sql, 1);
    INFO("A failed autocommitted command save must publish no acquisition property");
    const auto refused = runtime.LearnCommand(0x100, 0x100, 27186);
    REQUIRE_FALSE(refused.Succeeded());
    REQUIRE(refused.clientSends.empty());
    bool savedBeforePublication = false;
    dbInterface.db.onNextRealQuery(sql, [&]
                                   {
                                       const auto reloaded    = LoadCharacterCore(0x100);
                                       savedBeforePublication = reloaded.Succeeded() &&
                                                                reloaded.character->acquiredCommands == std::vector<std::uint32_t>{ 27186 } &&
                                                                runtime.Sessions().GetSession(0x100)->character->acquiredCommands.empty() &&
                                                                runtime.ProcessDrainPendingSends(0x100).clientSends.empty();
                                   });
    const auto granted = runtime.LearnCommand(0x100, 0x100, 27186);
    INFO("Vengeance uses native index 5, hash 0xFCA1FFCD, width 1 and value 1");
    REQUIRE(granted.Succeeded());
    REQUIRE(savedBeforePublication);
    std::size_t properties = 0;
    for (const auto& packet : granted.clientSends)
    {
        if (!HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty))
        {
            continue;
        }
        const auto property = FindProperty(packet, "charaWork.additionalCommandAcquired[5]");
        if (property.has_value())
        {
            REQUIRE(packet.header.sourceId == 0x100);
            INFO("LearnCommand returns owner sends before the dispatcher stamps their target");
            REQUIRE(packet.header.targetId == 0);
            REQUIRE(property->size == 1);
            REQUIRE(ReadUInt32At(packet.payload, property->valueOffset - 4) == 0xFCA1FFCDU);
            REQUIRE(packet.payload[property->valueOffset] == 1);
            ++properties;
        }
    }
    REQUIRE(properties == 1);
    INFO("Retry is silent and never repeats the write; peers receive no learned state");
    const auto repeated = runtime.LearnCommand(0x100, 0x100, 27186);
    REQUIRE(repeated.Succeeded());
    REQUIRE(repeated.clientSends.empty());
    REQUIRE(dbInterface.db.callsMatching(kSaveCharacterCommandSql).size() == 2);
    REQUIRE(runtime.ProcessDrainPendingSends(0x200).clientSends.empty());
}

TEST_CASE("Class hotbar only places learned job actions", "[map][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    auto character                      = MakeCharacter();
    character.parameters.mainSkill      = bahamut::ClassId::Mrd;
    character.parameters.mainSkillLevel = 50;
    character.classLevels.mrd           = 50;
    character.acquiredCommands          = { 27187 };
    character.completedQuests.push_back(111201);
    ::FindCharacterItemPackage(character, kCharacterItemPackageKeyItems)->items.push_back({ 5001, 2000203, 1, 1 });
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(character);
    auto                                                      zones = MakeZoneRegistry();
    FakeMapLuaRuntime                                         lua;
    lua.runtimeActionHook = MapLuaHookKind::OnLogin;
    MapLuaRuntimeAction change;
    change.kind          = MapLuaRuntimeActionKind::PlayerChangeJob;
    change.playerJobMode = 1;
    lua.runtimeActions   = { change };
    SeededMapRuntime runtime(zones, lua);
    for (const auto commandId : { 27186U, 27187U })
    {
        runtime.Commands().Register(commandId, {});
        runtime.Commands().levelIndex.Add(bahamut::ClassId::War, 1, commandId);
        runtime.Commands().availabilityIndex.Add(bahamut::ClassId::War, 1, commandId);
    }
    PrimeLoggedInRuntime(runtime);
    const auto& activated = *runtime.Sessions().GetSession(0x100)->character;
    INFO("Only the explicitly granted Antagonize may be placed on the Warrior hotbar");
    REQUIRE(activated.currentJob == bahamut::ClassId::War);
    REQUIRE_FALSE(std::ranges::any_of(activated.hotbar.entries, [](const CharacterHotbarEntry& entry)
                                      {
                                          return entry.commandId == 27186;
                                      }));
    REQUIRE(std::ranges::any_of(activated.hotbar.entries, [](const CharacterHotbarEntry& entry)
                                {
                                    return entry.commandId == 27187;
                                }));
}

TEST_CASE("Non-job grant does not publish job flags", "[map][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(MakeCharacter());
    auto                                                      zones = MakeZoneRegistry();
    SeededMapRuntime                                          runtime(zones);
    PrimeLoggedInRuntime(runtime);
    for (const auto commandId : { 29742U, static_cast<std::uint32_t>(bahamut::Command::Parley) })
    {
        INFO("Command " << commandId << " has no job action acquisition flag");
        const auto granted = runtime.LearnCommand(0x100, 0x100, commandId);
        REQUIRE(granted.Succeeded());
        for (const auto& packet : granted.clientSends)
        {
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty))
            {
                for (std::size_t index = 0; index < 36; ++index)
                {
                    INFO("Additional-command index " << index);
                    REQUIRE_FALSE(FindProperty(packet, "charaWork.additionalCommandAcquired[" + std::to_string(index) + "]").has_value());
                }
            }
        }
    }
}

// The helpers defined in this file are used by this domain only, so they
// carry internal linkage; anything a second domain needs lives in
// map_runtime_tests_common.h instead of being copied here.

bool HasPlayerCastStateGroup(const bahamut::protocol::SubPacket& packet)
{
    constexpr std::string_view group = "playerWork/castState";
    if (packet.payload.empty() || packet.payload[0] < group.size() + 1U)
    {
        return false;
    }
    const std::size_t markerOffset = packet.payload[0] - group.size();
    return markerOffset + group.size() < packet.payload.size() &&
           packet.payload[markerOffset] == 0x82U + group.size() &&
           std::equal(group.begin(), group.end(), packet.payload.begin() + markerOffset + 1U);
}

bool HasPlayerCastStateValues(
    const std::vector<bahamut::protocol::SubPacket>& sends,
    std::uint32_t                                    actorId,
    std::uint32_t                                    commandId,
    std::uint32_t                                    castEnd)
{
    for (const bahamut::protocol::SubPacket& packet : sends)
    {
        if (packet.header.sourceId != actorId ||
            !HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty) ||
            !HasPlayerCastStateGroup(packet))
        {
            continue;
        }
        const std::optional<PropertyView> command =
            FindProperty(packet, "playerWork.castCommandClient");
        const std::optional<PropertyView> end =
            FindProperty(packet, "playerWork.castEndClient");
        if (command.has_value() && command->size == sizeof(std::uint32_t) &&
            end.has_value() && end->size == sizeof(std::uint32_t) &&
            ReadUInt32At(packet.payload, command->valueOffset) == commandId &&
            ReadUInt32At(packet.payload, end->valueOffset) == castEnd)
        {
            return true;
        }
    }
    return false;
}

bool HasPlayerCastStateStart(
    const std::vector<bahamut::protocol::SubPacket>& sends,
    std::uint32_t                                    actorId,
    std::uint32_t                                    commandId)
{
    for (const bahamut::protocol::SubPacket& packet : sends)
    {
        if (packet.header.sourceId != actorId ||
            !HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty) ||
            !HasPlayerCastStateGroup(packet))
        {
            continue;
        }
        const std::optional<PropertyView> command =
            FindProperty(packet, "playerWork.castCommandClient");
        const std::optional<PropertyView> end =
            FindProperty(packet, "playerWork.castEndClient");
        if (command.has_value() && command->size == sizeof(std::uint32_t) &&
            end.has_value() && end->size == sizeof(std::uint32_t) &&
            ReadUInt32At(packet.payload, command->valueOffset) == commandId &&
            ReadUInt32At(packet.payload, end->valueOffset) != 0U)
        {
            return true;
        }
    }
    return false;
}

std::size_t CountPlayerChantStates(
    const std::vector<bahamut::protocol::SubPacket>& sends,
    std::uint32_t                                    actorId,
    std::uint8_t                                     chantId)
{
    return std::count_if(sends.begin(), sends.end(), [actorId, chantId](const auto& packet)
                         {
                             return packet.header.sourceId == actorId &&
                                    HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorSubStat) &&
                                    packet.payload.size() >= 8U && packet.payload[1] == chantId;
                         });
}

class ProvokeMapLuaRuntime final : public bahamut::map::IMapLuaRuntime
{
public:
    [[nodiscard]] bahamut::map::MapLuaRuntimeStatus CallPlayerHook(
        bahamut::map::MapLuaHookKind hook,
        bahamut::map::MapSession&    session,
        std::uint32_t                zoneId,
        std::string_view) override
    {
        bahamut::map::MapLuaRuntimeStatus status;
        status.hook        = hook;
        status.sessionId   = session.sessionId;
        status.characterId = session.ActorId();
        status.zoneId      = zoneId;
        return status;
    }

    [[nodiscard]] bahamut::map::MapLuaRuntimeStatus FireBattleCommand(
        const bahamut::map::MapSession& session,
        std::uint32_t                   zoneId,
        std::string_view,
        const bahamut::map::BattleCommandRequest& request,
        const bahamut::map::BattleCommandDispatchStats&) override
    {
        ++calls;
        lastRequest = request;

        bahamut::map::MapLuaRuntimeAction action;
        action.kind          = bahamut::map::MapLuaRuntimeActionKind::ContentActorAddBaseEnmity;
        action.actorId       = request.targetActorId;
        action.targetActorId = request.sourceActorId;
        action.actionAmount  = 550U;

        bahamut::map::MapLuaRuntimeStatus status;
        status.hook        = bahamut::map::MapLuaHookKind::BattleCommand;
        status.sessionId   = session.sessionId;
        status.characterId = session.ActorId();
        status.zoneId      = zoneId;
        status.executed    = execute;
        if (execute)
        {
            status.runtimeActions.push_back(action);
        }
        return status;
    }

    std::size_t                        calls = 0;
    bahamut::map::BattleCommandRequest lastRequest;
    bool                               execute = true;
};

// A weaponskill with War Drum's shape: flat enmity plus one damage row.
class FlatEnmityWeaponSkillRuntime final : public bahamut::map::IMapLuaRuntime
{
public:
    [[nodiscard]] bahamut::map::MapLuaRuntimeStatus CallPlayerHook(
        bahamut::map::MapLuaHookKind hook,
        bahamut::map::MapSession&    session,
        std::uint32_t                zoneId,
        std::string_view) override
    {
        bahamut::map::MapLuaRuntimeStatus status;
        status.hook        = hook;
        status.sessionId   = session.sessionId;
        status.characterId = session.ActorId();
        status.zoneId      = zoneId;
        return status;
    }

    [[nodiscard]] bahamut::map::MapLuaRuntimeStatus FireBattleCommand(
        const bahamut::map::MapSession& session,
        std::uint32_t                   zoneId,
        std::string_view,
        const bahamut::map::BattleCommandRequest& request,
        const bahamut::map::BattleCommandDispatchStats&) override
    {
        bahamut::map::MapLuaRuntimeAction enmity;
        enmity.kind          = bahamut::map::MapLuaRuntimeActionKind::ContentActorAddBaseEnmity;
        enmity.actorId       = request.targetActorId;
        enmity.targetActorId = request.sourceActorId;
        enmity.actionAmount  = 380U;

        bahamut::map::MapLuaRuntimeAction hit;
        hit.kind          = bahamut::map::MapLuaRuntimeActionKind::PushActionResult;
        hit.targetActorId = request.targetActorId;
        hit.actionAmount  = damage;

        bahamut::map::MapLuaRuntimeStatus status;
        status.hook        = bahamut::map::MapLuaHookKind::BattleCommand;
        status.sessionId   = session.sessionId;
        status.characterId = session.ActorId();
        status.zoneId      = zoneId;
        status.executed    = true;
        status.runtimeActions.push_back(enmity);
        status.runtimeActions.push_back(hit);
        return status;
    }

    std::uint16_t damage = 0U;
};

class PairedStatusBattleRuntime final : public bahamut::map::IMapLuaRuntime
{
public:
    // The Absorbed and Absorb statuses carry attack through the production mob hooks.
    [[nodiscard]] bahamut::map::MobModifierOutcome RunMobModifierHook(
        std::uint32_t                     fullStatusId,
        const bahamut::map::MobState&     mob,
        const bahamut::map::StatusEffect& effect,
        bool                              gain) override
    {
        return mobModifierHooks.RunMobModifier(fullStatusId, mob, effect, gain);
    }

    ProductionDamageTakenHooks mobModifierHooks;

    [[nodiscard]] bahamut::map::MapLuaRuntimeStatus CallPlayerHook(
        bahamut::map::MapLuaHookKind hook,
        bahamut::map::MapSession&    session,
        std::uint32_t                zoneId,
        std::string_view) override
    {
        bahamut::map::MapLuaRuntimeStatus status;
        status.hook        = hook;
        status.sessionId   = session.sessionId;
        status.characterId = session.ActorId();
        status.zoneId      = zoneId;
        return status;
    }

    [[nodiscard]] bahamut::map::MapLuaRuntimeStatus FireBattleCommand(
        const bahamut::map::MapSession&           session,
        std::uint32_t                             zoneId,
        std::string_view                          zoneName,
        const bahamut::map::BattleCommandRequest& request,
        const bahamut::map::BattleCommandDispatchStats&) override
    {
        ++calls;
        lastRequest = request;
        bahamut::map::MapLuaRuntimeStatus status;
        status.hook         = bahamut::map::MapLuaHookKind::BattleCommand;
        status.sessionId    = session.sessionId;
        status.characterId  = session.ActorId();
        status.zoneId       = zoneId;
        status.zoneName     = std::string(zoneName);
        status.functionName = "onBattleCommand";
        status.executed     = true;

        if (drainMode)
        {
            bahamut::map::MapLuaRuntimeAction damage;
            damage.kind          = bahamut::map::MapLuaRuntimeActionKind::PushActionResult;
            damage.targetActorId = request.targetActorId;
            damage.actionAmount  = 100U;
            status.runtimeActions.push_back(damage);

            bahamut::map::MapLuaRuntimeAction absorb;
            absorb.kind           = bahamut::map::MapLuaRuntimeActionKind::PushActionResult;
            absorb.targetActorId  = request.sourceActorId;
            absorb.actionAmount   = 100U;
            absorb.actionHpAbsorb = true;
            status.runtimeActions.push_back(absorb);
            return status;
        }

        bahamut::map::MapLuaRuntimeAction targetDebuff;
        targetDebuff.kind            = bahamut::map::MapLuaRuntimeActionKind::StatusEffectAdd;
        targetDebuff.actorId         = request.targetActorId;
        targetDebuff.statusEffectId  = 223139U;
        targetDebuff.statusMagnitude = 20U;
        targetDebuff.statusDuration  = 30U;
        status.runtimeActions.push_back(targetDebuff);

        bahamut::map::MapLuaRuntimeAction casterBuff = targetDebuff;
        casterBuff.actorId                           = request.sourceActorId;
        casterBuff.statusEffectId                    = 223143U;
        status.runtimeActions.push_back(casterBuff);

        bahamut::map::MapLuaRuntimeAction hit;
        hit.kind          = bahamut::map::MapLuaRuntimeActionKind::PushActionResult;
        hit.targetActorId = request.targetActorId;
        hit.actionAmount  = 10U;
        status.runtimeActions.push_back(hit);
        return status;
    }

    bool                               drainMode = false;
    std::size_t                        calls     = 0;
    bahamut::map::BattleCommandRequest lastRequest;
};

void TestBattleCommandLuaArgumentIncludesDispatchStats()
{
    bahamut::map::BattleCommandRequest request;
    request.sourceActorId = 0x100U;
    request.targetActorId = 0x200U;
    request.commandType   = bahamut::map::BattleCommandType::AutoAttack;

    bahamut::map::BattleCommandDispatchStats stats{ 321U, 654U, 17U, 23U, 29U };
    stats.sourceIntelligence           = 100U;
    stats.sourceAttackModifier         = -20;
    stats.sourceIsNotorious            = true;
    stats.sourceStrength               = 246U;
    stats.sourceAttack                 = 31U;
    stats.sourceDexterity              = 88U;
    stats.sourceWeaponDelayMs          = 4200U;
    stats.sourceCombatDamageMultiplier = 0.5;
    stats.sourceWeaponAmmoDamagePower  = 23U;
    stats.targetCount                  = 3U;
    const bahamut::lua::LuaCallbackArgument argument =
        bahamut::map::MakeBattleCommandArgument(request, stats);
    const auto findField = [&](std::string_view name) -> const bahamut::lua::LuaCallbackTableField*
    {
        const auto found = std::find_if(
            argument.tableFields.begin(),
            argument.tableFields.end(),
            [name](const bahamut::lua::LuaCallbackTableField& field)
            {
                return field.name == name;
            });
        return found == argument.tableFields.end() ? nullptr : &*found;
    };

    const auto* sourceIntelligence      = findField("sourceIntelligence");
    const auto  defaultArgument         = bahamut::map::MakeBattleCommandArgument(request, bahamut::map::BattleCommandDispatchStats{});
    const auto  defaultIntelligence     = std::find_if(defaultArgument.tableFields.begin(), defaultArgument.tableFields.end(), [](const auto& field)
                                                       {
                                                      return field.name == "sourceIntelligence";
                                                       });
    const auto* sourceAccuracy          = findField("sourceAccuracy");
    const auto* sourceAttackModifier    = findField("sourceAttackModifier");
    const auto* sourceIsNotorious       = findField("sourceIsNotorious");
    const auto* targetEvasion           = findField("targetEvasion");
    const auto* sourceWeaponDamagePower = findField("sourceWeaponDamagePower");
    const auto* targetDefense           = findField("targetDefense");
    const auto* targetVitality          = findField("targetVitality");
    BAHAMUT_REQUIRE(argument.type == bahamut::lua::LuaCallbackArgumentType::Table, "battle command dispatch argument should be a table");
    BAHAMUT_REQUIRE((sourceIntelligence != nullptr && sourceIntelligence->type == bahamut::lua::LuaCallbackArgumentType::Number && sourceIntelligence->numberValue == 100.0), "dispatch should expose the live source INT");
    BAHAMUT_REQUIRE((defaultIntelligence != defaultArgument.tableFields.end() && defaultIntelligence->type == bahamut::lua::LuaCallbackArgumentType::Number && defaultIntelligence->numberValue == 0.0), "dispatch should expose default source INT as numeric zero");
    BAHAMUT_REQUIRE((sourceAccuracy != nullptr && sourceAccuracy->numberValue == 321.0), "battle command dispatch should expose source accuracy");
    BAHAMUT_REQUIRE((sourceAttackModifier != nullptr && sourceAttackModifier->numberValue == -20.0), "battle command dispatch should preserve the signed source attack modifier");
    BAHAMUT_REQUIRE((sourceIsNotorious != nullptr && sourceIsNotorious->numberValue == 1.0), "battle command dispatch should expose the mob notoriety flag");
    BAHAMUT_REQUIRE((targetEvasion != nullptr && targetEvasion->numberValue == 654.0), "battle command dispatch should expose target evasion");
    BAHAMUT_REQUIRE((sourceWeaponDamagePower != nullptr && sourceWeaponDamagePower->numberValue == 17.0), "battle command dispatch should expose source weapon damage power");
    BAHAMUT_REQUIRE((targetDefense != nullptr && targetDefense->numberValue == 23.0), "battle command dispatch should expose target defense");
    BAHAMUT_REQUIRE((targetVitality != nullptr && targetVitality->numberValue == 29.0), "battle command dispatch should expose target vitality");
    BAHAMUT_REQUIRE((findField("sourceStrength") != nullptr && findField("sourceStrength")->numberValue == 246.0), "battle command dispatch should expose source STR");
    BAHAMUT_REQUIRE((findField("sourceAttack") != nullptr && findField("sourceAttack")->numberValue == 31.0), "battle command dispatch should expose source displayed attack");
    BAHAMUT_REQUIRE((findField("sourceDexterity") != nullptr && findField("sourceDexterity")->numberValue == 88.0), "battle command dispatch should expose source DEX");
    BAHAMUT_REQUIRE((findField("sourceWeaponDelayMs") != nullptr && findField("sourceWeaponDelayMs")->numberValue == 4200.0), "battle command dispatch should expose the weapon delay");
    BAHAMUT_REQUIRE((findField("sourceCombatDamageMultiplier") != nullptr && findField("sourceCombatDamageMultiplier")->numberValue == 0.5), "battle command dispatch should expose the mob combat_dmg_mult");
    BAHAMUT_REQUIRE((findField("sourceWeaponAmmoDamagePower") != nullptr && findField("sourceWeaponAmmoDamagePower")->numberValue == 23.0), "battle command dispatch should expose the bow ammo damage");
    BAHAMUT_REQUIRE((findField("targetCount") != nullptr && findField("targetCount")->numberValue == 3.0), "battle command dispatch should expose the target count");
}

TEST_CASE("Battle command Lua argument includes dispatch stats", "[map][map-runtime-battle-command]")
{
    TestBattleCommandLuaArgumentIncludesDispatchStats();
}

TEST_CASE("Battle command Lua argument includes skill fields", "[map][map-runtime-battle-command]")
{
    bahamut::map::BattleCommandRequest request;
    request.sourceActorId = 0x100U;
    request.targetActorId = 0x200U;
    request.commandType   = bahamut::map::BattleCommandType::WeaponSkill;

    bahamut::map::BattleCommandDispatchStats stats;
    stats.skillBasePotency      = 100U;
    stats.skillTpCost           = 1000U;
    stats.skillMpCost           = 75U;
    stats.skillStatusId         = 999U;
    stats.skillStatusDuration   = 30U;
    stats.skillStatusChance     = 0.5F;
    stats.skillAccuracyModifier = 1.5F;
    stats.skillAoeType          = 2U;
    stats.skillAoeRange         = 6U;
    stats.skillAoeTarget        = 1U;
    stats.skillComboStep        = 1U;
    stats.skillComboId1         = 27150U;
    stats.skillComboId2         = 27151U;
    const bahamut::lua::LuaCallbackArgument argument =
        bahamut::map::MakeBattleCommandArgument(request, stats);
    const auto findField = [&](std::string_view name) -> const bahamut::lua::LuaCallbackTableField*
    {
        const auto found = std::find_if(
            argument.tableFields.begin(),
            argument.tableFields.end(),
            [name](const bahamut::lua::LuaCallbackTableField& field)
            {
                return field.name == name;
            });
        return found == argument.tableFields.end() ? nullptr : &*found;
    };

    const auto* basePotency      = findField("basePotency");
    const auto* tpCost           = findField("tpCost");
    const auto* mpCost           = findField("mpCost");
    const auto* statusId         = findField("statusId");
    const auto* statusDuration   = findField("statusDuration");
    const auto* statusChance     = findField("statusChance");
    const auto* accuracyModifier = findField("accuracyModifier");
    const auto* aoeType          = findField("aoeType");
    const auto* comboStep        = findField("comboStep");
    const auto* comboId1         = findField("comboId1");
    const auto* comboId2         = findField("comboId2");
    BAHAMUT_REQUIRE((basePotency != nullptr && basePotency->numberValue == 100.0), "dispatch should expose skill base potency");
    BAHAMUT_REQUIRE((tpCost != nullptr && tpCost->numberValue == 1000.0), "dispatch should expose skill tp cost");
    BAHAMUT_REQUIRE((mpCost != nullptr && mpCost->numberValue == 75.0), "dispatch should expose skill mp cost");
    BAHAMUT_REQUIRE((statusId != nullptr && statusId->numberValue == 999.0), "dispatch should expose skill status id");
    BAHAMUT_REQUIRE((statusDuration != nullptr && statusDuration->numberValue == 30.0), "dispatch should expose skill status duration");
    BAHAMUT_REQUIRE((statusChance != nullptr && statusChance->numberValue == 0.5), "dispatch should expose skill status chance");
    BAHAMUT_REQUIRE((accuracyModifier != nullptr && accuracyModifier->numberValue == 1.5), "dispatch should expose skill accuracy modifier");
    BAHAMUT_REQUIRE((aoeType != nullptr && aoeType->numberValue == 2.0), "dispatch should expose skill aoe type");
    BAHAMUT_REQUIRE((comboStep != nullptr && comboStep->numberValue == 1.0), "dispatch should expose skill combo step");
    BAHAMUT_REQUIRE((comboId1 != nullptr && comboId1->numberValue == 27150.0), "dispatch should expose skill combo id 1");
    BAHAMUT_REQUIRE((comboId2 != nullptr && comboId2->numberValue == 27151.0), "dispatch should expose skill combo id 2");
}

TEST_CASE("Friendly target guard blocks engage and auto-attack", "[map][map-runtime-battle-command]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime              luaRuntime;
    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    std::optional<std::vector<std::uint8_t>>    bytes =
        login.has_value() ? MakeStream({ *login }) : std::nullopt;
    BAHAMUT_REQUIRE(bytes.has_value(), "friendly-guard login stream should build");
    static_cast<void>(RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes));

    bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "friendly-guard session should exist");

    const std::uint32_t zoneId      = session->zoneId;
    const std::uint32_t allyActorId = bahamut::map::MakeNpcActorId(zoneId, 4);

    bahamut::map::MapContentAreaState contentArea;
    contentArea.contentAreaId  = 0;
    contentArea.ownerSessionId = 0x100;
    contentArea.starterActorId = session->character->id;
    contentArea.parentZoneId   = zoneId;
    contentArea.areaName       = "FriendlyGuardArea";
    bahamut::map::MapContentActorState ally;
    ally.contentAreaId = 0;
    ally.actorNumber   = 4;
    ally.actorId       = allyActorId;
    ally.isBattleNpc   = true;
    ally.isHostile     = false;
    ally.hp            = 100;
    ally.hpMax         = 100;
    contentArea.spawnedActorIds.push_back(ally.actorId);
    contentArea.spawnedActors.push_back(std::move(ally));
    session->contentAreas.push_back(std::move(contentArea));

    bahamut::map::EventRuntimeResult engage = runtime.EngagePlayer(0x100, allyActorId);

    session->attackTarget                         = allyActorId;
    session->isAutoAttackEnabled                  = true;
    session->character->actorState                = bahamut::protocol::map::kSetActorStateActive;
    bahamut::map::MapBattleCommandTickResult tick = runtime.TickBattleCommandsAt(0x100, 1000);

    const bahamut::map::MapSession* after = runtime.Sessions().GetSession(0x100);

    BAHAMUT_REQUIRE(engage.error == bahamut::map::EventRuntimeError::InvalidArgument, "EngagePlayer on a non-hostile ally should return InvalidArgument");
    BAHAMUT_REQUIRE(std::none_of(tick.clientSends.begin(), tick.clientSends.end(), [](const auto& packet)
                                 {
                                     using bahamut::protocol::MapServerOpcode;
                                     return (HasOpcode(packet, MapServerOpcode::CommandResultX00) || HasOpcode(packet, MapServerOpcode::CommandResultX01) || HasOpcode(packet, MapServerOpcode::CommandResultX10) || HasOpcode(packet, MapServerOpcode::CommandResultX18)) && ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultCommandIdOffset) == static_cast<std::uint16_t>(bahamut::Command::AutoAttack);
                                 }),
                    "the auto-attack tick should perform no swing against a friendly target");
    BAHAMUT_REQUIRE((after != nullptr && after->attackTarget == bahamut::protocol::map::kSetTargetNoAttackTarget), "the friendly gate should reset attackTarget to the no-target sentinel");
    BAHAMUT_REQUIRE((after != nullptr && !after->isAutoAttackEnabled), "the friendly gate should disable auto-attack");
}

TEST_CASE("Casting a battle command accepts a weapon skill", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint16_t kWhirlwindCommandId = 11001U;
    runtime.BattleCommands().Register(
        kWhirlwindCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::WeaponSkill,
            "actions/weaponskills/whirlwind" });

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.tp = 1500U;

    bahamut::map::MobState& target = runtime.Mobs().GetOrCreate(0x200);
    target.actorId                 = 0x200;
    target.classId                 = 2201407U;
    target.zoneId                  = caster->zoneId;
    target.isHostile               = true;
    target.hpMax                   = 1000U;
    target.hp                      = 1000U;
    target.position                = caster->character->position;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kWhirlwindCommandId, 0x200, 0U);

    BAHAMUT_REQUIRE(castResult.Succeeded(), "CastBattleCommand should accept a weaponskill with sufficient TP");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Animating, "caster should enter Animating after a weaponskill cast (castMs=0)");
}

TEST_CASE("Casting a battle command auto-draws a weapon skill from passive", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint16_t kWhirlwindCommandId = 11001U;
    runtime.BattleCommands().Register(
        kWhirlwindCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::WeaponSkill,
            "actions/weaponskills/whirlwind" });

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStatePassive;
    caster->character->parameters.tp = 1500U;

    bahamut::map::MobState& target = runtime.Mobs().GetOrCreate(0x200);
    target.actorId                 = 0x200;
    target.classId                 = 2201407U;
    target.zoneId                  = caster->zoneId;
    target.isHostile               = true;
    target.hpMax                   = 1000U;
    target.hp                      = 1000U;
    target.position                = caster->character->position;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kWhirlwindCommandId, 0x200, 0U);

    bool sawActiveState = false;
    for (const bahamut::protocol::SubPacket& packet : castResult.clientSends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorState))
        {
            sawActiveState = true;
            break;
        }
    }

    BAHAMUT_REQUIRE(castResult.Succeeded(), "a weaponskill from passive stance should auto-draw instead of refusing");
    BAHAMUT_REQUIRE(caster->character->actorState == bahamut::protocol::map::kSetActorStateActive, "auto-draw should leave the caster Active");
    BAHAMUT_REQUIRE(sawActiveState, "auto-draw should publish the Active state to the client");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Animating, "caster should enter Animating after the auto-drawn cast");
}

TEST_CASE("Casting an out-of-range weapon skill leaves the weapon sheathed", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint16_t         kWhirlwindCommandId = 11001U;
    bahamut::map::BattleCommandSpec spec{
        bahamut::map::BattleCommandType::WeaponSkill,
        "actions/weaponskills/whirlwind"
    };
    spec.range       = 5U;
    spec.rangeHeight = 10U;
    runtime.BattleCommands().Register(kWhirlwindCommandId, std::move(spec));

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStatePassive;
    caster->character->parameters.tp = 1500U;

    bahamut::map::MobState& target = runtime.Mobs().GetOrCreate(0x200);
    target.actorId                 = 0x200;
    target.classId                 = 2201407U;
    target.zoneId                  = caster->zoneId;
    target.isHostile               = true;
    target.hpMax                   = 1000U;
    target.hp                      = 1000U;
    target.bodyRadius              = 3.0;
    // Reach is measured edge to edge: 5y past both bodies.
    const double edge = 5.0 + 3.0 + bahamut::map::battle::BodyRadius(*caster);
    target.position   = caster->character->position;
    target.position.x += edge + 0.01;

    const bahamut::map::MapCastBattleCommandResult refused =
        runtime.CastBattleCommand(0x100, kWhirlwindCommandId, 0x200, 0U);
    const bool sheathed =
        caster->character->actorState == bahamut::protocol::map::kSetActorStatePassive &&
        std::none_of(refused.clientSends.begin(), refused.clientSends.end(), [](const bahamut::protocol::SubPacket& packet)
                     {
                         return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorState);
                     });

    target.position.x -= 0.02;
    const bahamut::map::MapCastBattleCommandResult admitted =
        runtime.CastBattleCommand(0x100, kWhirlwindCommandId, 0x200, 0U);

    BAHAMUT_REQUIRE(refused.error == bahamut::map::MapCastBattleCommandError::TargetTooFar, "a weaponskill past its reach from the target's surface should be refused");
    BAHAMUT_REQUIRE(sheathed, "a refused weaponskill must not draw the weapon");
    BAHAMUT_REQUIRE(admitted.Succeeded(), "a weaponskill within reach of a large target's surface should be admitted");
    BAHAMUT_REQUIRE(caster->character->actorState == bahamut::protocol::map::kSetActorStateActive, "a valid weaponskill from passive stance should draw the weapon");
}

TEST_CASE("Casting an ability from passive is still refused", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint16_t kSelfHealFixtureCommandId = 21001U;
    runtime.BattleCommands().Register(
        kSelfHealFixtureCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Ability,
            "actions/abilities/second_wind" });

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStatePassive;

    bahamut::map::MobState& target = runtime.Mobs().GetOrCreate(0x200);
    target.actorId                 = 0x200;
    target.classId                 = 2201407U;
    target.zoneId                  = caster->zoneId;
    target.isHostile               = true;
    target.hpMax                   = 1000U;
    target.hp                      = 1000U;
    target.position                = caster->character->position;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kSelfHealFixtureCommandId, 0x200, 0U);

    BAHAMUT_REQUIRE(!castResult.Succeeded(), "an ability from passive stance should still be refused");
    BAHAMUT_REQUIRE(castResult.error == bahamut::map::MapCastBattleCommandError::NotActive, "error should be NotActive");
    BAHAMUT_REQUIRE(caster->character->actorState == bahamut::protocol::map::kSetActorStatePassive, "a refused ability must not draw the weapon");
}

TEST_CASE("Casting a self ability from passive runs it", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint16_t         kSelfBuffFixtureCommandId = 21002U;
    bahamut::map::BattleCommandSpec spec{
        bahamut::map::BattleCommandType::Ability,
        "actions/abilities/second_wind"
    };
    spec.mainTarget = 31U;
    runtime.BattleCommands().Register(kSelfBuffFixtureCommandId, spec);

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStatePassive;
    // A self target must be alive; the fixture character starts with no HP.
    caster->character->parameters.hp = 100U;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kSelfBuffFixtureCommandId, 0x100, 1000U);

    CAPTURE(static_cast<int>(castResult.error));
    BAHAMUT_REQUIRE(castResult.Succeeded(), "an ability aimed at the caster should run from passive stance");
    BAHAMUT_REQUIRE(caster->character->actorState == bahamut::protocol::map::kSetActorStatePassive, "a self ability must not draw the weapon");
}

TEST_CASE("Casting a weapon skill without TP is rejected", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint16_t kWhirlwindCommandId = 11001U;
    runtime.BattleCommands().Register(
        kWhirlwindCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::WeaponSkill,
            "actions/weaponskills/whirlwind" });

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.tp = 500U;

    bahamut::map::MobState& target = runtime.Mobs().GetOrCreate(0x200);
    target.actorId                 = 0x200;
    target.classId                 = 2201407U;
    target.zoneId                  = caster->zoneId;
    target.isHostile               = true;
    target.hpMax                   = 1000U;
    target.hp                      = 1000U;
    target.position                = caster->character->position;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kWhirlwindCommandId, 0x200, 0U);

    BAHAMUT_REQUIRE(!castResult.Succeeded(), "CastBattleCommand should reject a weaponskill below the TP threshold");
    BAHAMUT_REQUIRE(castResult.error == bahamut::map::MapCastBattleCommandError::InsufficientTp, "error should be InsufficientTp");
}

TEST_CASE("Casting a battle command accepts an ability", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint16_t kSelfHealFixtureCommandId = 21001U;
    runtime.BattleCommands().Register(
        kSelfHealFixtureCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Ability,
            "actions/abilities/second_wind" });

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;

    bahamut::map::MobState& target = runtime.Mobs().GetOrCreate(0x200);
    target.actorId                 = 0x200;
    target.classId                 = 2201407U;
    target.zoneId                  = caster->zoneId;
    target.isHostile               = true;
    target.hpMax                   = 1000U;
    target.hp                      = 1000U;
    target.position                = caster->character->position;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kSelfHealFixtureCommandId, 0x200, 0U);

    BAHAMUT_REQUIRE(castResult.Succeeded(), "CastBattleCommand should accept an ability (no resource gate yet)");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Animating, "caster should enter Animating after an ability cast (castMs=0)");
}

TEST_CASE("Weapon skill resolution consumes TP", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint16_t kWhirlwindCommandId = 11001U;
    runtime.BattleCommands().Register(
        kWhirlwindCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::WeaponSkill,
            "actions/weaponskills/whirlwind" });

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.tp = 1500U;

    bahamut::map::MobState& target = runtime.Mobs().GetOrCreate(0x200);
    target.actorId                 = 0x200;
    target.classId                 = 2201407U;
    target.zoneId                  = caster->zoneId;
    target.isHostile               = true;
    target.hpMax                   = 1000U;
    target.hp                      = 1000U;
    target.position                = caster->character->position;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kWhirlwindCommandId, 0x200, 0U);
    BAHAMUT_REQUIRE(castResult.Succeeded(), "precondition: WS cast should be accepted");

    bahamut::map::MapBattleCommandTickResult tickResult =
        runtime.TickBattleCommandsAt(0x100, 1600U);

    BAHAMUT_REQUIRE(tickResult.Succeeded(), "WS tick should succeed");
    BAHAMUT_REQUIRE(caster->character->parameters.tp == 500U, "WS resolution should deduct the stub TP cost (1500 -> 500)");
}

TEST_CASE("Weapon skill resolution floors at the minimum TP lock", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint16_t kWhirlwindCommandId = 11001U;
    runtime.BattleCommands().Register(
        kWhirlwindCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::WeaponSkill,
            "actions/weaponskills/whirlwind" });

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.tp = 1500U;

    bahamut::map::MobState& target = runtime.Mobs().GetOrCreate(0x200);
    target.actorId                 = 0x200;
    target.classId                 = 2201407U;
    target.zoneId                  = caster->zoneId;
    target.isHostile               = true;
    target.hpMax                   = 1000U;
    target.hp                      = 1000U;
    target.position                = caster->character->position;

    bahamut::map::MapActorModifierState minimumTpLock;
    minimumTpLock.actorId    = caster->character->id;
    minimumTpLock.modifierId = 116U; // MINIMUM_TP_LOCK
    minimumTpLock.value      = 1000;
    caster->actorModifiers.push_back(minimumTpLock);

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kWhirlwindCommandId, 0x200, 0U);
    BAHAMUT_REQUIRE(castResult.Succeeded(), "precondition: WS cast should be accepted with MinimumTpLock set");

    bahamut::map::MapBattleCommandTickResult tickResult =
        runtime.TickBattleCommandsAt(0x100, 1600U);

    BAHAMUT_REQUIRE(tickResult.Succeeded(), "WS tick should succeed under MinimumTpLock");
    BAHAMUT_REQUIRE(caster->character->parameters.tp == 1000U, "MinimumTpLock=1000 should floor the deduction (1500 -> clamp to 1000)");
}

TEST_CASE("Damage interrupts an early player cast", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime<ScriptedDamageMapLuaRuntime> primed(MakeCharacter());
    bahamut::map::MapRuntime&                     runtime = primed.runtime;

    constexpr std::uint16_t         kTestSpellCommandId = 27313U;
    bahamut::map::BattleCommandSpec interruptSpec;
    interruptSpec.commandType = bahamut::map::BattleCommandType::Magic;
    interruptSpec.scriptName  = "actions/spells/default";
    interruptSpec.mpCost      = 75U;
    runtime.BattleCommands().Register(
        kTestSpellCommandId,
        interruptSpec);

    bahamut::map::MapSession* caster    = runtime.Sessions().GetSession(0x100);
    caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.hp    = 100U;
    caster->character->parameters.hpMax = 100U;
    caster->character->parameters.mp    = 100U;
    caster->character->parameters.mpMax = 100U;

    bahamut::map::MobState& attacker = runtime.Mobs().GetOrCreate(0x200);
    attacker.actorId                 = 0x200;
    attacker.classId                 = 2201407U;
    attacker.zoneId                  = caster->zoneId;
    attacker.isHostile               = true;
    // Level-matched so mob level-delta scaling reads exactly 1.0 here;
    // scaling itself is covered by the level-delta unit tests.
    attacker.level    = caster->character->parameters.mainSkillLevel;
    attacker.hpMax    = 1000U;
    attacker.hp       = 1000U;
    attacker.position = caster->character->position;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kTestSpellCommandId, 0x200, 0U);
    BAHAMUT_REQUIRE(castResult.Succeeded(), "precondition: spell cast should be accepted");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting, "precondition: caster should be Casting");
    const bool sawCastStart = HasPlayerCastStateStart(
        castResult.clientSends,
        caster->character->id,
        kTestSpellCommandId);

    const bahamut::map::CharacterCore& character = *caster->character;
    const std::uint32_t                damage    = character.parameters.hp > 1U ? character.parameters.hp - 1U : 0U;
    BAHAMUT_REQUIRE(damage > 0U, "precondition: fixture character should have HP to lose");
    const double expectedRate = bahamut::map::CalculateSpellInterruptRate(
        character.parameters.mainSkillLevel,
        std::max<std::uint16_t>(character.parameters.mainSkillLevel, 1U),
        std::max<std::uint32_t>(character.parameters.hpMax, 1U),
        damage,
        static_cast<double>(character.parameters.attackMagicPotencyBonus),
        0.0,
        false);
    const bool expectedInterrupted =
        bahamut::map::RollSpellInterrupt(expectedRate, 100U, character.id, damage);

    bahamut::map::MapPlayerDamageResult damageResult =
        runtime.DamagePlayer(0x100, 0x200, damage, 100U);

    const bool interrupted =
        caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Idle;
    const bool sawCastClear = HasPlayerCastStateValues(
        damageResult.clientSends,
        caster->character->id,
        0U,
        0U);
    if (expectedInterrupted)
    {
        const bahamut::map::MapBattleCommandTickResult afterInterrupt =
            runtime.TickBattleCommandsAt(0x100, 2600U);
        BAHAMUT_REQUIRE(damageResult.Succeeded(), "damage during a cast should succeed");
        BAHAMUT_REQUIRE(sawCastStart, "Magic admission should publish the named cast start properties");
        BAHAMUT_REQUIRE(interrupted, "the deterministic early-damage interrupt should cancel the cast");
        BAHAMUT_REQUIRE(sawCastClear, "an interrupted Magic cast should clear both named cast properties");
        BAHAMUT_REQUIRE(CountPlayerChantStates(damageResult.clientSends, caster->character->id, 0U) == 1U, "an interrupted Magic cast should end the player's chant animation");
        BAHAMUT_REQUIRE(afterInterrupt.Succeeded(), "the post-interrupt tick should succeed");
        BAHAMUT_REQUIRE(attacker.hp == attacker.hpMax, "an interrupted cast must not apply its later effect");
        BAHAMUT_REQUIRE(caster->character->parameters.mp == 100U, "an interrupted cast must not charge MP");
        return;
    }
    BAHAMUT_REQUIRE(damageResult.Succeeded(), "damage during a cast should succeed");
    BAHAMUT_REQUIRE(sawCastStart, "Magic admission should publish the named cast start properties");
    BAHAMUT_REQUIRE(interrupted == expectedInterrupted, "early damage should interrupt exactly when the deterministic draw fires");
}

TEST_CASE("Disengage cancels a player cast", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime<ScriptedDamageMapLuaRuntime> primed(MakeCharacter());
    bahamut::map::MapRuntime&                     runtime = primed.runtime;

    constexpr std::uint16_t         kTestSpellCommandId = 27313U;
    bahamut::map::BattleCommandSpec cancelSpec;
    cancelSpec.commandType = bahamut::map::BattleCommandType::Magic;
    cancelSpec.scriptName  = "actions/spells/default";
    cancelSpec.mpCost      = 75U;
    runtime.BattleCommands().Register(kTestSpellCommandId, cancelSpec);

    bahamut::map::MapSession* caster    = runtime.Sessions().GetSession(0x100);
    caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.mp    = 100U;
    caster->character->parameters.mpMax = 100U;

    bahamut::map::MobState& target = runtime.Mobs().GetOrCreate(0x200);
    target.actorId                 = 0x200;
    target.classId                 = 2201407U;
    target.zoneId                  = caster->zoneId;
    target.isHostile               = true;
    target.hpMax                   = 1000U;
    target.hp                      = 1000U;
    target.position                = caster->character->position;

    const bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kTestSpellCommandId, target.actorId, 0U);
    BAHAMUT_REQUIRE(castResult.Succeeded(), "precondition: spell cast should be accepted");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting, "precondition: caster should be Casting");

    const bahamut::map::EventRuntimeResult         disengage = runtime.DisengagePlayer(0x100);
    const bahamut::map::MapBattleCommandTickResult afterCancel =
        runtime.TickBattleCommandsAt(0x100, 2600U);
    BAHAMUT_REQUIRE(disengage.Succeeded(), "disengage should cancel the active cast");
    BAHAMUT_REQUIRE(HasPlayerCastStateStart(castResult.clientSends, caster->character->id, kTestSpellCommandId), "Magic admission should publish the named cast start properties");
    BAHAMUT_REQUIRE(HasPlayerCastStateValues(disengage.clientSends, caster->character->id, 0U, 0U), "disengage should clear both named cast properties");
    BAHAMUT_REQUIRE(afterCancel.Succeeded(), "the post-cancel tick should succeed");
    BAHAMUT_REQUIRE(target.hp == target.hpMax, "a canceled cast must not apply its later effect");
    BAHAMUT_REQUIRE(caster->character->parameters.mp == 100U, "a canceled cast must not charge MP");

    caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.hp    = 5U;
    caster->character->parameters.hpMax = 100U;
    const auto lethalCast =
        runtime.CastBattleCommand(0x100, kTestSpellCommandId, target.actorId, 0U);
    BAHAMUT_REQUIRE(lethalCast.Succeeded(), "precondition: damaging cast before KO should be admitted");
    const auto lethalDamage = runtime.DamagePlayer(0x100, target.actorId, 999U, 100U);
    BAHAMUT_REQUIRE((lethalDamage.Succeeded() && caster->playerState == bahamut::map::PlayerLifeState::KO), "lethal damage should put the caster in KO");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Idle, "KO must cancel the queued damaging cast");
    BAHAMUT_REQUIRE(HasPlayerCastStateValues(lethalDamage.clientSends, caster->character->id, 0U, 0U), "KO must clear the owned cast presentation");
    BAHAMUT_REQUIRE(caster->character->parameters.mp == 100U, "KO cancellation must not charge MP");
    BAHAMUT_REQUIRE((std::count_if(lethalDamage.clientSends.begin(), lethalDamage.clientSends.end(), [](const auto& packet)
                                   {
                                       return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX00);
                                   }) == 1 &&
                     std::count_if(lethalDamage.clientSends.begin(), lethalDamage.clientSends.end(), [](const auto& packet)
                                   {
                                       return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01);
                                   }) == 1),
                    "lethal damage during a cast must emit the dead-state flush pair exactly once");
    const auto revived       = runtime.RevivePlayer(0x100);
    const auto mpAfterRevive = caster->character->parameters.mp;
    const auto afterRevive   = runtime.TickBattleCommandsAt(0x100, 100000U);
    BAHAMUT_REQUIRE((revived.Succeeded() && caster->playerState == bahamut::map::PlayerLifeState::Normal), "revival should restore the canceled caster");
    BAHAMUT_REQUIRE((afterRevive.Succeeded() && target.hp == target.hpMax), "a cast canceled by KO must not apply damage after revival");
    BAHAMUT_REQUIRE(caster->character->parameters.mp == mpAfterRevive, "a cast canceled by KO must not charge MP after revival");
}

TEST_CASE("Damage outside the cast window never interrupts", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint16_t kTestSpellCommandId = 27999U;
    runtime.BattleCommands().Register(
        kTestSpellCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Magic, "actions/spells/default" });

    bahamut::map::MapSession* caster    = runtime.Sessions().GetSession(0x100);
    caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.hp    = 1000U;
    caster->character->parameters.hpMax = 1000U;

    bahamut::map::MobState& attacker = runtime.Mobs().GetOrCreate(0x200);
    attacker.actorId                 = 0x200;
    attacker.classId                 = 2201407U;
    attacker.zoneId                  = caster->zoneId;
    attacker.isHostile               = true;
    // Level-matched so mob level-delta scaling reads exactly 1.0 here.
    attacker.level    = caster->character->parameters.mainSkillLevel;
    attacker.hpMax    = 1000U;
    attacker.hp       = 1000U;
    attacker.position = caster->character->position;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kTestSpellCommandId, 0x200, 0U);
    BAHAMUT_REQUIRE(castResult.Succeeded(), "precondition: spell cast should be accepted");

    constexpr std::uint32_t             damage = 100U;
    bahamut::map::MapPlayerDamageResult damageResult =
        runtime.DamagePlayer(0x100, 0x200, damage, 2000U);

    BAHAMUT_REQUIRE(damageResult.Succeeded(), "late damage should succeed");
    BAHAMUT_REQUIRE(caster->playerState == bahamut::map::PlayerLifeState::Normal, "late-window damage must remain nonlethal to test interruption");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting, "damage past fifteen percent of the cast should never interrupt");
}

TEST_CASE("Weapon skill resolution honors save TP", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint16_t kWhirlwindCommandId = 11001U;
    runtime.BattleCommands().Register(
        kWhirlwindCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::WeaponSkill,
            "actions/weaponskills/whirlwind" });

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.tp = 1500U;

    bahamut::map::MobState& target = runtime.Mobs().GetOrCreate(0x200);
    target.actorId                 = 0x200;
    target.classId                 = 2201407U;
    target.zoneId                  = caster->zoneId;
    target.isHostile               = true;
    target.hpMax                   = 1000U;
    target.hp                      = 1000U;
    target.position                = caster->character->position;

    bahamut::map::MapActorModifierState saveTp;
    saveTp.actorId    = caster->character->id;
    saveTp.modifierId = 139U; // SAVE_TP
    saveTp.value      = 1000;
    caster->actorModifiers.push_back(saveTp);

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kWhirlwindCommandId, 0x200, 0U);
    BAHAMUT_REQUIRE(castResult.Succeeded(), "precondition: WS cast should be accepted with SaveTp set");

    bahamut::map::MapBattleCommandTickResult tickResult =
        runtime.TickBattleCommandsAt(0x100, 1600U);

    BAHAMUT_REQUIRE(tickResult.Succeeded(), "WS tick should succeed under SaveTp");
    BAHAMUT_REQUIRE(caster->character->parameters.tp == 1000U, "SaveTp=1000 should cap the stub cost at 500 (1500 -> 1000)");
}

TEST_CASE("Weapon skill tick emits a command result packet", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime<ScriptedDamageMapLuaRuntime> primed(MakeCharacter());
    bahamut::map::MapRuntime&                     runtime = primed.runtime;

    constexpr std::uint16_t kWhirlwindCommandId = 11001U;
    runtime.BattleCommands().Register(
        kWhirlwindCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::WeaponSkill,
            "actions/weaponskills/whirlwind" });

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.tp = 1500U;

    bahamut::map::MobState& target = runtime.Mobs().GetOrCreate(0x200);
    target.actorId                 = 0x200;
    target.classId                 = 2201407U;
    target.zoneId                  = caster->zoneId;
    target.isHostile               = true;
    target.hpMax                   = 1000U;
    target.hp                      = 1000U;
    target.position                = caster->character->position;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kWhirlwindCommandId, 0x200, 0U);
    BAHAMUT_REQUIRE(castResult.Succeeded(), "precondition: WS cast should be accepted");

    bahamut::map::MapBattleCommandTickResult tickResult =
        runtime.TickBattleCommandsAt(0x100, 1600U);

    bool hasCommandResult = false;
    for (const bahamut::protocol::SubPacket& packet : tickResult.clientSends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01))
        {
            hasCommandResult = true;
            break;
        }
    }

    BAHAMUT_REQUIRE(tickResult.Succeeded(), "WS tick should succeed");
    BAHAMUT_REQUIRE(hasCommandResult, "WS resolution should ship a CommandResultX01 hit-row packet");
}

TEST_CASE("Ability tick emits a command result packet", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime<ScriptedDamageMapLuaRuntime> primed(MakeCharacter());
    bahamut::map::MapRuntime&                     runtime = primed.runtime;

    constexpr std::uint16_t kSelfHealFixtureCommandId = 21001U;
    runtime.BattleCommands().Register(
        kSelfHealFixtureCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Ability,
            "actions/abilities/second_wind" });

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;

    bahamut::map::MobState& target = runtime.Mobs().GetOrCreate(0x200);
    target.actorId                 = 0x200;
    target.classId                 = 2201407U;
    target.zoneId                  = caster->zoneId;
    target.isHostile               = true;
    target.hpMax                   = 1000U;
    target.hp                      = 1000U;
    target.position                = caster->character->position;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kSelfHealFixtureCommandId, 0x200, 0U);
    BAHAMUT_REQUIRE(castResult.Succeeded(), "precondition: ability cast should be accepted");

    bahamut::map::MapBattleCommandTickResult tickResult =
        runtime.TickBattleCommandsAt(0x100, 2100U);

    bool hasCommandResult = false;
    for (const bahamut::protocol::SubPacket& packet : tickResult.clientSends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01))
        {
            hasCommandResult = true;
            break;
        }
    }

    BAHAMUT_REQUIRE(tickResult.Succeeded(), "ability tick should succeed");
    BAHAMUT_REQUIRE(hasCommandResult, "ability resolution should ship a CommandResultX01 hit-row packet");
}

TEST_CASE("Provoke adds enmity without damage", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime<ProvokeMapLuaRuntime> primed(MakeCharacter());
    auto& [characterFixture, zoneRegistry, luaRuntime, runtime] = primed;

    constexpr std::uint16_t         kProvokeCommandId = 27180U;
    bahamut::map::BattleCommandSpec provoke;
    provoke.commandType   = bahamut::map::BattleCommandType::Ability;
    provoke.scriptName    = "actions/abilities/provoke";
    provoke.animationId   = 234889816U;
    provoke.recastSeconds = 30U;
    provoke.range         = 15U;
    provoke.rangeHeight   = 10U;
    provoke.mainTarget    = 768U;
    runtime.BattleCommands().Register(kProvokeCommandId, provoke);

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;

    constexpr std::uint32_t kMobActorId = 0x500U;
    bahamut::map::MobState& target      = runtime.Mobs().GetOrCreate(kMobActorId);
    target.actorId                      = kMobActorId;
    target.classId                      = 2201407U;
    target.zoneId                       = caster->zoneId;
    target.isHostile                    = true;
    target.hpMax                        = 1000U;
    target.hp                           = 1000U;
    target.position                     = caster->character->position;

    const bahamut::map::MapCastBattleCommandResult cast =
        runtime.CastBattleCommand(0x100, kProvokeCommandId, kMobActorId, 0U);
    BAHAMUT_REQUIRE(cast.Succeeded(), "precondition: Provoke cast should be accepted");

    const bahamut::map::MapBattleCommandTickResult tick =
        runtime.TickBattleCommandsAt(0x100, 2100U);
    const bahamut::map::MobState* after = runtime.Mobs().Get(kMobActorId);
    const std::optional<double>   enmity =
        after == nullptr ? std::nullopt : after->enmity.EnmityForEntity(caster->character->id);
    const bool sawDamageRow = std::any_of(
        tick.clientSends.begin(),
        tick.clientSends.end(),
        [](const bahamut::protocol::SubPacket& packet)
        {
            return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01);
        });
    const bool sawAnimation = std::any_of(
        tick.clientSends.begin(),
        tick.clientSends.end(),
        [](const bahamut::protocol::SubPacket& packet)
        {
            return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX00);
        });

    BAHAMUT_REQUIRE(tick.Succeeded(), "Provoke resolution should succeed");
    BAHAMUT_REQUIRE((luaRuntime.calls == 1U && luaRuntime.lastRequest.scriptName == "actions/abilities/provoke"), "Provoke should dispatch its explicit Lua handler once");
    BAHAMUT_REQUIRE((after != nullptr && after->hp == after->hpMax), "Provoke should not damage its target");
    BAHAMUT_REQUIRE((enmity.has_value() && *enmity == 550.0), "Provoke should add exactly 550 enmity toward its caster");
    BAHAMUT_REQUIRE((!sawDamageRow && sawAnimation), "Provoke should ship its animation without a generic damage row");

    constexpr std::uint32_t kFailedTargetActorId = 0x501U;
    bahamut::map::MobState& failedTarget =
        runtime.Mobs().GetOrCreate(kFailedTargetActorId);
    failedTarget.actorId   = kFailedTargetActorId;
    failedTarget.classId   = 2201407U;
    failedTarget.zoneId    = caster->zoneId;
    failedTarget.isHostile = true;
    failedTarget.hpMax     = 1000U;
    failedTarget.hp        = 1000U;
    failedTarget.position  = caster->character->position;
    caster->battleCommandReadyAt.clear();
    luaRuntime.execute = false;
    static_cast<void>(runtime.TickBattleCommandsAt(0x100, 40000U));

    const bahamut::map::MapCastBattleCommandResult failedCast =
        runtime.CastBattleCommand(0x100, kProvokeCommandId, kFailedTargetActorId, 0U);
    const bahamut::map::MapBattleCommandTickResult failedTick =
        runtime.TickBattleCommandsAt(0x100, 42100U);
    const bahamut::map::MobState* failedAfter =
        runtime.Mobs().Get(kFailedTargetActorId);

    BAHAMUT_REQUIRE((failedCast.Succeeded() && failedTick.Succeeded()), "a missing Provoke handler should finish without generic damage");
    BAHAMUT_REQUIRE((failedAfter != nullptr && failedAfter->hp == failedAfter->hpMax), "a failed supported handler must not fall back to potency damage");
}

TEST_CASE("Magic cast resolution emits a command result packet", "[map][map-runtime-battle-command]")
{
    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(
        bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime              zeroEffectRuntime;
    bahamut::map::SeededMapRuntime runtime(zoneRegistry, zeroEffectRuntime);

    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characterFixtures, runtime, 0x200);

    bahamut::map::MapSession* target    = runtime.Sessions().GetSession(0x200);
    target->character->parameters.hp    = 5;
    target->character->parameters.hpMax = 100;
    target->character->actorState =
        bahamut::protocol::map::kSetActorStatePassive;
    static_cast<void>(runtime.DamagePlayer(0x200, 0x300, 999, 1000));

    bahamut::map::MapSession* caster    = runtime.Sessions().GetSession(0x100);
    caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.hp    = 100U;
    caster->character->parameters.hpMax = 100U;
    BAHAMUT_REQUIRE((caster->Hp() > 0U && !caster->IsKO()), "spell fixture caster must be alive");

    constexpr std::uint16_t kRaiseCommandId = 27349U;
    runtime.BattleCommands().Register(
        kRaiseCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Magic,
            "actions/spells/raise" });

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kRaiseCommandId, 0x200, 0U);
    BAHAMUT_REQUIRE(castResult.Succeeded(), "precondition: Raise cast should be accepted");
    const bool sawCastStart = HasPlayerCastStateStart(
        castResult.clientSends,
        caster->character->id,
        kRaiseCommandId);

    bahamut::map::MapBattleCommandTickResult tickResult =
        runtime.TickBattleCommandsAt(0x100, 2600U);

    bool hasCommandResult = false;
    for (const bahamut::protocol::SubPacket& packet : tickResult.clientSends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX00))
        {
            hasCommandResult = true;
            break;
        }
    }

    const bool sawCastClear = HasPlayerCastStateValues(
        tickResult.clientSends,
        caster->character->id,
        0U,
        0U);

    BAHAMUT_REQUIRE(tickResult.Succeeded(), "Magic tick should succeed");
    BAHAMUT_REQUIRE(sawCastStart, "Magic admission should publish the named cast start properties");
    BAHAMUT_REQUIRE(sawCastClear, "a zero-effect Magic completion should clear both named cast properties");
    BAHAMUT_REQUIRE(hasCommandResult, "Raise resolution should ship the animation-only CommandResultX00 packet");
}

TEST_CASE("Weapon skill tick emits the weaponskill used signal", "[map][map-runtime-battle-command]")
{
    bahamut::test::TestChar           characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry        zoneRegistry     = MakeZoneRegistry();
    FakeMapLuaRuntime                 luaRuntime;
    bahamut::map::MapLuaRuntimeStatus resumeStatus;
    resumeStatus.executed = true;
    luaRuntime.eventResumeStatuses.push_back(resumeStatus);

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    PrimeLoggedInRuntime(runtime);

    constexpr std::uint16_t kWhirlwindCommandId = 11001U;
    runtime.BattleCommands().Register(
        kWhirlwindCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::WeaponSkill,
            "actions/weaponskills/whirlwind" });

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.tp = 1500U;

    bahamut::map::MobState& target = runtime.Mobs().GetOrCreate(0x200);
    target.actorId                 = 0x200;
    target.classId                 = 2201407U;
    target.zoneId                  = caster->zoneId;
    target.isHostile               = true;
    target.hpMax                   = 1000U;
    target.hp                      = 1000U;
    target.position                = caster->character->position;

    bahamut::map::MapEventCoroutineWait wsWait;
    wsWait.coroutineId              = 0xC0F;
    wsWait.actorId                  = caster->character->id;
    wsWait.waitKind                 = bahamut::map::MapCoroutineWaitKind::Signal;
    wsWait.signalName               = "weaponskillUsed";
    caster->backgroundCoroutineWait = wsWait;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kWhirlwindCommandId, 0x200, 0U);
    BAHAMUT_REQUIRE(castResult.Succeeded(), "precondition: WS cast should be accepted");

    bahamut::map::MapBattleCommandTickResult tickResult =
        runtime.TickBattleCommandsAt(0x100, 1600U);

    BAHAMUT_REQUIRE(tickResult.Succeeded(), "WS tick past animateMs should succeed");
    BAHAMUT_REQUIRE(luaRuntime.eventResumeCalls.size() == 1, "WS animation completion should resume the waiting coroutine once");
    BAHAMUT_REQUIRE((luaRuntime.eventResumeCalls.size() >= 1 && luaRuntime.eventResumeCalls[0].coroutineId == 0xC0F), "WS resume should target the weaponskillUsed coroutine id");
}

TEST_CASE("Ability tick emits the ability used signal", "[map][map-runtime-battle-command]")
{
    bahamut::test::TestChar           characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry        zoneRegistry     = MakeZoneRegistry();
    FakeMapLuaRuntime                 luaRuntime;
    bahamut::map::MapLuaRuntimeStatus resumeStatus;
    resumeStatus.executed = true;
    luaRuntime.eventResumeStatuses.push_back(resumeStatus);

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    PrimeLoggedInRuntime(runtime);

    constexpr std::uint16_t kSelfHealFixtureCommandId = 21001U;
    runtime.BattleCommands().Register(
        kSelfHealFixtureCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Ability,
            "actions/abilities/second_wind" });

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;

    bahamut::map::MobState& target = runtime.Mobs().GetOrCreate(0x200);
    target.actorId                 = 0x200;
    target.classId                 = 2201407U;
    target.zoneId                  = caster->zoneId;
    target.isHostile               = true;
    target.hpMax                   = 1000U;
    target.hp                      = 1000U;
    target.position                = caster->character->position;

    bahamut::map::MapEventCoroutineWait abilityWait;
    abilityWait.coroutineId         = 0xC10;
    abilityWait.actorId             = caster->character->id;
    abilityWait.waitKind            = bahamut::map::MapCoroutineWaitKind::Signal;
    abilityWait.signalName          = "abilityUsed";
    caster->backgroundCoroutineWait = abilityWait;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kSelfHealFixtureCommandId, 0x200, 0U);
    BAHAMUT_REQUIRE(castResult.Succeeded(), "precondition: ability cast should be accepted");

    bahamut::map::MapBattleCommandTickResult tickResult =
        runtime.TickBattleCommandsAt(0x100, 2100U);

    BAHAMUT_REQUIRE(tickResult.Succeeded(), "ability tick past animateMs should succeed");
    BAHAMUT_REQUIRE(luaRuntime.eventResumeCalls.size() == 1, "ability animation completion should resume the waiting coroutine once");
    BAHAMUT_REQUIRE((luaRuntime.eventResumeCalls.size() >= 1 && luaRuntime.eventResumeCalls[0].coroutineId == 0xC10), "ability resume should target the abilityUsed coroutine id");
}

TEST_CASE("Casting a battle command stamps the script name on the request", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint16_t kWhirlwindCommandId = 11001U;
    runtime.BattleCommands().Register(
        kWhirlwindCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::WeaponSkill,
            "actions/weaponskills/whirlwind" });

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.tp = 1500U;

    bahamut::map::MobState& target = runtime.Mobs().GetOrCreate(0x200);
    target.actorId                 = 0x200;
    target.classId                 = 2201407U;
    target.zoneId                  = caster->zoneId;
    target.isHostile               = true;
    target.hpMax                   = 1000U;
    target.hp                      = 1000U;
    target.position                = caster->character->position;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kWhirlwindCommandId, 0x200, 0U);
    BAHAMUT_REQUIRE(castResult.Succeeded(), "precondition: WS cast should be accepted");

    const bahamut::map::BattleCommandRequest& queued =
        caster->activeBattleCommand.CurrentRequest();
    BAHAMUT_REQUIRE(queued.scriptName == "actions/weaponskills/whirlwind", "queued request should carry the registry-supplied scriptName");
}

TEST_CASE("Battle command script path prefers the request script name", "[map][map-runtime-battle-command]")
{
    bahamut::map::BattleCommandRequest request;
    request.commandType = bahamut::map::BattleCommandType::WeaponSkill;
    request.commandId   = 11001U;
    request.scriptName  = "actions/weaponskills/whirlwind";

    BAHAMUT_REQUIRE(bahamut::map::BuildBattleCommandScriptPath(request) == "actions/weaponskills/whirlwind", "BuildBattleCommandScriptPath should prefer request.scriptName when set");
}

TEST_CASE("Battle command script path falls back to the type prefix", "[map][map-runtime-battle-command]")
{
    bahamut::map::BattleCommandRequest request;
    request.commandType = bahamut::map::BattleCommandType::Magic;
    request.commandId   = 0U;

    BAHAMUT_REQUIRE(bahamut::map::BuildBattleCommandScriptPath(request) == "actions/spells/default", "BuildBattleCommandScriptPath should fall back to the type-keyed default path");
}

TEST_CASE("Command request processing routes a registered command", "[map][map-runtime-battle-command]")
{
    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(
        bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characterFixtures, runtime, 0x200);

    bahamut::map::MapSession* target    = runtime.Sessions().GetSession(0x200);
    target->character->parameters.hp    = 5;
    target->character->parameters.hpMax = 100;
    target->character->actorState =
        bahamut::protocol::map::kSetActorStatePassive;
    static_cast<void>(runtime.DamagePlayer(0x200, 0x300, 999, 1000));

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;

    constexpr std::uint16_t kRaiseCommandId = 27349U;
    runtime.BattleCommands().Register(
        kRaiseCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Magic,
            "actions/spells/raise" });

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.ProcessCommandRequest(0x100, kRaiseCommandId, 0x200, 0U);

    BAHAMUT_REQUIRE(castResult.Succeeded(), "ProcessCommandRequest should route a registered command into CastBattleCommand");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting, "caster should enter Casting after ProcessCommandRequest routes a registered command");
}

TEST_CASE("Command request processing rejects an unregistered command", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.ProcessCommandRequest(0x100, 0xBEEF, 0x200, 0U);

    BAHAMUT_REQUIRE(!castResult.Succeeded(), "ProcessCommandRequest should reject an unregistered commandId");
    BAHAMUT_REQUIRE(castResult.error == bahamut::map::MapCastBattleCommandError::InvalidCommandId, "error should be InvalidCommandId for an unregistered command");
}

TEST_CASE("Command request processing rejects a wrong class command", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::map::MapSession* caster        = runtime.Sessions().GetSession(0x100);
    caster->character->parameters.mainSkill = bahamut::ClassId::Thm;
    caster->character->classLevels.thm      = 17;
    caster->character->currentJob           = bahamut::kNoClassId;

    constexpr std::uint16_t kCommandId = 27349U;
    runtime.BattleCommands().Register(
        kCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Magic,
            "actions/spells/raise" });

    bahamut::map::CommandAvailabilityIndex availabilityIndex;
    availabilityIndex.Add(bahamut::ClassId::Cnj, 1, kCommandId);
    runtime.SetCommandAvailabilityIndex(std::move(availabilityIndex));

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.ProcessCommandRequest(0x100, kCommandId, 0x200, 0U);

    BAHAMUT_REQUIRE(!castResult.Succeeded(), "ProcessCommandRequest should reject a command not available to the caster's class");
    BAHAMUT_REQUIRE(castResult.error == bahamut::map::MapCastBattleCommandError::CommandNotAvailable, "error should be CommandNotAvailable for a wrong-class command");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() != bahamut::map::BattleCommandState::Casting, "caster should not enter Casting when the command is not available");
}

TEST_CASE("Command request processing rejects an over-level command", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::map::MapSession* caster        = runtime.Sessions().GetSession(0x100);
    caster->character->parameters.mainSkill = bahamut::ClassId::Thm;
    caster->character->classLevels.thm      = 10;
    caster->character->currentJob           = bahamut::kNoClassId;

    constexpr std::uint16_t kCommandId = 27349U;
    runtime.BattleCommands().Register(
        kCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Magic,
            "actions/spells/raise" });

    bahamut::map::CommandAvailabilityIndex availabilityIndex;
    availabilityIndex.Add(bahamut::ClassId::Thm, 17, kCommandId);
    runtime.SetCommandAvailabilityIndex(std::move(availabilityIndex));

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.ProcessCommandRequest(0x100, kCommandId, 0x200, 0U);

    BAHAMUT_REQUIRE(!castResult.Succeeded(), "ProcessCommandRequest should reject a command above the caster's level");
    BAHAMUT_REQUIRE(castResult.error == bahamut::map::MapCastBattleCommandError::CommandNotAvailable, "error should be CommandNotAvailable for an over-level command");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() != bahamut::map::BattleCommandState::Casting, "caster should not enter Casting when the command is above their level");
}

TEST_CASE("Command request processing allows an available command", "[map][map-runtime-battle-command]")
{
    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(
        bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characterFixtures, runtime, 0x200);

    bahamut::map::MapSession* target    = runtime.Sessions().GetSession(0x200);
    target->character->parameters.hp    = 5;
    target->character->parameters.hpMax = 100;
    target->character->actorState =
        bahamut::protocol::map::kSetActorStatePassive;
    static_cast<void>(runtime.DamagePlayer(0x200, 0x300, 999, 1000));

    bahamut::map::MapSession* caster        = runtime.Sessions().GetSession(0x100);
    caster->character->actorState           = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.mainSkill = bahamut::ClassId::Thm;
    caster->character->classLevels.thm      = 17;
    caster->character->currentJob           = bahamut::kNoClassId;

    constexpr std::uint16_t kCommandId = 27349U;
    runtime.BattleCommands().Register(
        kCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Magic,
            "actions/spells/raise" });

    bahamut::map::CommandAvailabilityIndex availabilityIndex;
    availabilityIndex.Add(bahamut::ClassId::Thm, 17, kCommandId);
    runtime.SetCommandAvailabilityIndex(std::move(availabilityIndex));

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.ProcessCommandRequest(0x100, kCommandId, 0x200, 0U);

    BAHAMUT_REQUIRE(castResult.Succeeded(), "ProcessCommandRequest should route a command available to the caster's class/level");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting, "caster should enter Casting after ProcessCommandRequest routes an available command");
}

TEST_CASE("Command request processing allows an index-absent command", "[map][map-runtime-battle-command]")
{
    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(
        bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characterFixtures, runtime, 0x200);

    bahamut::map::MapSession* target    = runtime.Sessions().GetSession(0x200);
    target->character->parameters.hp    = 5;
    target->character->parameters.hpMax = 100;
    target->character->actorState =
        bahamut::protocol::map::kSetActorStatePassive;
    static_cast<void>(runtime.DamagePlayer(0x200, 0x300, 999, 1000));

    bahamut::map::MapSession* caster        = runtime.Sessions().GetSession(0x100);
    caster->character->actorState           = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.mainSkill = bahamut::ClassId::Thm;
    caster->character->classLevels.thm      = 17;
    caster->character->currentJob           = bahamut::kNoClassId;

    constexpr std::uint16_t kCommandId = 27349U;
    runtime.BattleCommands().Register(
        kCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Magic,
            "actions/spells/raise" });

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.ProcessCommandRequest(0x100, kCommandId, 0x200, 0U);

    BAHAMUT_REQUIRE(castResult.Succeeded(), "ProcessCommandRequest should route a registered command with no availability rows");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting, "caster should enter Casting when the availability index carries no rows for the command");
}

TEST_CASE("Command request processing allows a job command", "[map][map-runtime-battle-command]")
{
    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(
        bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characterFixtures, runtime, 0x200);
    PrimeSecondSession(characterFixtures, runtime, 0x300);

    bahamut::map::MapSession* target    = runtime.Sessions().GetSession(0x200);
    target->character->parameters.hp    = 5;
    target->character->parameters.hpMax = 100;
    target->character->actorState =
        bahamut::protocol::map::kSetActorStatePassive;
    static_cast<void>(runtime.DamagePlayer(0x200, 0x300, 999, 1000));

    bahamut::map::MapSession* jobCaster        = runtime.Sessions().GetSession(0x100);
    jobCaster->character->actorState           = bahamut::protocol::map::kSetActorStateActive;
    jobCaster->character->parameters.mainSkill = bahamut::ClassId::Thm;
    jobCaster->character->classLevels.thm      = 17;
    jobCaster->character->currentJob           = bahamut::ClassId::Mnk; // job id, distinct from any class id

    bahamut::map::MapSession* noJobCaster        = runtime.Sessions().GetSession(0x300);
    noJobCaster->character->actorState           = bahamut::protocol::map::kSetActorStateActive;
    noJobCaster->character->parameters.mainSkill = bahamut::ClassId::Thm;
    noJobCaster->character->classLevels.thm      = 17;
    noJobCaster->character->currentJob           = bahamut::kNoClassId;

    constexpr std::uint16_t kCommandId = 27349U;
    runtime.BattleCommands().Register(
        kCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Magic,
            "actions/spells/raise" });

    bahamut::map::CommandAvailabilityIndex availabilityIndex;
    availabilityIndex.Add(bahamut::ClassId::Mnk, 17, kCommandId);
    runtime.SetCommandAvailabilityIndex(std::move(availabilityIndex));

    bahamut::map::MapCastBattleCommandResult jobResult =
        runtime.ProcessCommandRequest(0x100, kCommandId, 0x200, 0U);
    bahamut::map::MapCastBattleCommandResult noJobResult =
        runtime.ProcessCommandRequest(0x300, kCommandId, 0x200, 0U);

    BAHAMUT_REQUIRE(jobResult.Succeeded(), "ProcessCommandRequest should route a command available only to the caster's active job");
    BAHAMUT_REQUIRE(jobCaster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting, "job caster should enter Casting after routing a job-gated command");
    BAHAMUT_REQUIRE(!noJobResult.Succeeded(), "ProcessCommandRequest should reject a job-gated command for a caster with no active job");
    BAHAMUT_REQUIRE(noJobResult.error == bahamut::map::MapCastBattleCommandError::CommandNotAvailable, "error should be CommandNotAvailable when currentJob is 0 for a job-gated command");
    BAHAMUT_REQUIRE(noJobCaster->activeBattleCommand.CurrentState() != bahamut::map::BattleCommandState::Casting, "caster with no active job should not enter Casting for a job-gated command");
}

TEST_CASE("A class job action updates the character and authorizes a job command", "[map][map-runtime-battle-command]")
{
    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(
        bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime              lua;
    bahamut::map::SeededMapRuntime runtime(zoneRegistry, lua);

    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characterFixtures, runtime, 0x200);

    bahamut::map::MapSession* target    = runtime.Sessions().GetSession(0x200);
    target->character->parameters.hp    = 5;
    target->character->parameters.hpMax = 100;
    target->character->actorState =
        bahamut::protocol::map::kSetActorStatePassive;
    static_cast<void>(runtime.DamagePlayer(0x200, 0x300, 999, 1000));

    bahamut::map::MapSession* caster        = runtime.Sessions().GetSession(0x100);
    caster->character->actorState           = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.mainSkill = bahamut::ClassId::Thm;
    caster->character->classLevels.thm      = 17;
    caster->character->currentJob           = bahamut::kNoClassId;

    constexpr std::uint16_t    kCommandId = 27349U;
    constexpr bahamut::ClassId kJobId     = bahamut::ClassId::Blm;
    runtime.BattleCommands().Register(
        kCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Magic,
            "actions/spells/raise" });

    bahamut::map::CommandAvailabilityIndex availabilityIndex;
    availabilityIndex.Add(kJobId, 17, kCommandId);
    runtime.SetCommandAvailabilityIndex(std::move(availabilityIndex));

    bahamut::map::MapCastBattleCommandResult beforeResult =
        runtime.ProcessCommandRequest(0x100, kCommandId, 0x200, 0U);
    BAHAMUT_REQUIRE(!beforeResult.Succeeded(), "command should be unavailable before ClassJobAction mirrors the job");
    BAHAMUT_REQUIRE(beforeResult.error == bahamut::map::MapCastBattleCommandError::CommandNotAvailable, "error should be CommandNotAvailable before ClassJobAction mirrors the job");

    bahamut::map::MapLuaRuntimeAction changeJob;
    changeJob.kind          = bahamut::map::MapLuaRuntimeActionKind::PlayerSetClassJob;
    changeJob.playerClassId = 22;
    changeJob.playerJobId   = bahamut::ClassIdValue<std::uint8_t>(kJobId);
    lua.runtimeActionHook   = bahamut::map::MapLuaHookKind::OnLogin;
    lua.runtimeActions      = { changeJob };
    PrimeLoggedInRuntime(runtime);
    caster                        = runtime.Sessions().GetSession(0x100);
    caster->character->actorState = bahamut::protocol::map::kSetActorStateActive;
    BAHAMUT_REQUIRE(caster->character->currentJob == kJobId, "ClassJobAction should mirror the job id onto the character");

    bahamut::map::MapCastBattleCommandResult afterResult =
        runtime.ProcessCommandRequest(0x100, kCommandId, 0x200, 0U);

    BAHAMUT_REQUIRE(afterResult.Succeeded(), "ProcessCommandRequest should route the job-gated command after ClassJobAction");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting, "caster should enter Casting after ClassJobAction authorizes the job-gated command");
}

TEST_CASE("Command request processing allows level one for an unleveled class", "[map][map-runtime-battle-command]")
{
    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(
        bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characterFixtures, runtime, 0x200);

    bahamut::map::MapSession* target    = runtime.Sessions().GetSession(0x200);
    target->character->parameters.hp    = 5;
    target->character->parameters.hpMax = 100;
    target->character->actorState =
        bahamut::protocol::map::kSetActorStatePassive;
    static_cast<void>(runtime.DamagePlayer(0x200, 0x300, 999, 1000));

    bahamut::map::MapSession* caster        = runtime.Sessions().GetSession(0x100);
    caster->character->actorState           = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.mainSkill = bahamut::ClassId::Thm;
    caster->character->classLevels.thm      = 0; // unleveled: chara_class_levels row never written
    caster->character->currentJob           = bahamut::kNoClassId;

    constexpr std::uint16_t kCommandId = 27349U;
    runtime.BattleCommands().Register(
        kCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Magic,
            "actions/spells/raise" });

    bahamut::map::CommandAvailabilityIndex availabilityIndex;
    availabilityIndex.Add(bahamut::ClassId::Thm, 1, kCommandId);
    runtime.SetCommandAvailabilityIndex(std::move(availabilityIndex));

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.ProcessCommandRequest(0x100, kCommandId, 0x200, 0U);

    BAHAMUT_REQUIRE(castResult.Succeeded(), "ProcessCommandRequest should route a level-1 command for an unleveled class");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting, "caster should enter Casting when the clamped level satisfies a level-1 availability row");
}

TEST_CASE("Event start with a registered command routes to the battle command", "[map][map-runtime-battle-command]")
{
    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(
        bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characterFixtures, runtime, 0x200);

    bahamut::map::MapSession* target    = runtime.Sessions().GetSession(0x200);
    target->character->parameters.hp    = 5;
    target->character->parameters.hpMax = 100;
    target->character->actorState =
        bahamut::protocol::map::kSetActorStatePassive;
    static_cast<void>(runtime.DamagePlayer(0x200, 0x300, 999, 1000));

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    caster->currentTarget            = 0x200;

    constexpr std::uint16_t kRaiseCommandId = 27349U;
    runtime.BattleCommands().Register(
        kRaiseCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Magic,
            "actions/spells/raise" });

    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x100, kRaiseCommandId, 0, 0, 0, "commandRequest", { 0x0F });
    BAHAMUT_REQUIRE(eventStart.has_value(), "command-request event start packet should build");

    bahamut::map::MapRuntimeResult result =
        ProcessClientPacket(runtime, *eventStart);

    BAHAMUT_REQUIRE(result.Succeeded(), "runtime should accept the command-request EventStart");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting, "EventStart with registered commandId should drive caster into Casting");
}

TEST_CASE("Event start without a registered command preserves the Lua path", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x100, kEventOwnerActorId, 0, 0, 0, "warpInn", { 0x0F });
    BAHAMUT_REQUIRE(eventStart.has_value(), "non-command event start packet should build");

    bahamut::map::MapRuntimeResult result =
        ProcessClientPacket(runtime, *eventStart);

    bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(result.Succeeded(), "non-command EventStart should still process");
    BAHAMUT_REQUIRE((session != nullptr && session->currentEventOwner == kEventOwnerActorId), "session should retain the non-command owner id");
    BAHAMUT_REQUIRE((session != nullptr && session->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Idle), "non-command EventStart should NOT queue a battle command");
}

TEST_CASE("Hotbar weapon skill event start resolves synchronously", "[map][map-runtime-battle-command]")
{
    constexpr std::uint16_t kFastBladeCommandId  = 27150U;
    constexpr std::uint16_t kFastBladeHotbarSlot = 2U;

    bahamut::map::CharacterCore character = MakeCharacter();
    character.hotbar.classId              = character.parameters.mainSkill;
    character.hotbar.entries.push_back(
        bahamut::map::CharacterHotbarEntry{ kFastBladeHotbarSlot, kFastBladeCommandId, 0 });

    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(std::move(character));
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.scriptedBattleDamage = true;
    bahamut::map::MapLuaRuntimeStatus resumeStatus;
    resumeStatus.executed = true;
    luaRuntime.eventResumeStatuses.push_back(resumeStatus);

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    PrimeLoggedInRuntime(runtime);

    constexpr std::uint32_t kMobActorId = 0x500;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001U;
    mob.isHostile                       = true;
    mob.hpMax                           = 1000;
    mob.hp                              = 1000;

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.tp = 1500U;
    caster->currentTarget            = kMobActorId;

    bahamut::map::MapEventCoroutineWait wsWait;
    wsWait.coroutineId              = 0xC2E;
    wsWait.actorId                  = caster->character->id;
    wsWait.waitKind                 = bahamut::map::MapCoroutineWaitKind::Signal;
    wsWait.signalName               = "weaponskillUsed";
    caster->backgroundCoroutineWait = wsWait;

    constexpr std::uint32_t kFastBladeOwnerActorId =
        bahamut::map::kStaticActorIdBase | kFastBladeCommandId;
    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x100, kFastBladeOwnerActorId, 0, 0, 0, "commandDefault", { 0x0F });
    BAHAMUT_REQUIRE(eventStart.has_value(), "hotbar weaponskill EventStart packet should build");

    bahamut::map::MapRuntimeResult result =
        ProcessClientPacket(runtime, *eventStart);

    const std::string recastMaxProperty =
        "charaWork.parameterTemp.maxCommandRecastTime[" + std::to_string(kFastBladeHotbarSlot) + "]";
    const std::string recastEndProperty =
        "charaWork.parameterSave.commandSlot_recastTime[" + std::to_string(kFastBladeHotbarSlot) + "]";

    bool sawEndEvent  = false;
    bool sawRecast    = false;
    bool sawRecastEnd = false;
    bool sawHitRow    = false;
    for (const bahamut::protocol::SubPacket& packet : result.clientSends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::EndEvent))
        {
            sawEndEvent = true;
        }
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty))
        {
            const std::optional<PropertyView> recast =
                FindProperty(packet, recastMaxProperty);
            if (recast.has_value() && recast->size == sizeof(std::uint16_t) && ReadUInt16At(packet.payload, recast->valueOffset) == 10U)
            {
                sawRecast = true;
            }
            const std::optional<PropertyView> recastEnd =
                FindProperty(packet, recastEndProperty);
            if (recastEnd.has_value() && recastEnd->size == sizeof(std::uint32_t))
            {
                sawRecastEnd = true;
            }
        }
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01))
        {
            sawHitRow = true;
        }
    }

    const bahamut::map::MobState* damagedMob = runtime.Mobs().Get(kMobActorId);

    BAHAMUT_REQUIRE(result.Succeeded(), "hotbar weaponskill EventStart should process");
    BAHAMUT_REQUIRE(sawEndEvent, "hotbar weaponskill press should close its own command event");
    BAHAMUT_REQUIRE(sawRecast, "hotbar weaponskill press should ship the commandDetailForSelf recast property for the pressed slot, not slot 0");
    BAHAMUT_REQUIRE(sawRecastEnd, "hotbar weaponskill press should ship the commandSlot_recastTime property for the pressed slot");
    BAHAMUT_REQUIRE(sawHitRow, "hotbar weaponskill press should ship a CommandResultX01 hit row");
    BAHAMUT_REQUIRE(caster->character->parameters.tp == 500U, "Fast Blade (retail tpCost 1000) should deduct from 1500 -> 500");
    BAHAMUT_REQUIRE((damagedMob != nullptr && damagedMob->hp < damagedMob->hpMax), "hotbar weaponskill press should apply damage to the registered mob target");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Recasting, "hotbar weaponskill press should resolve into Recasting within the same response");
    BAHAMUT_REQUIRE((luaRuntime.eventResumeCalls.size() == 1 && luaRuntime.eventResumeCalls[0].coroutineId == 0xC2E), "hotbar weaponskill press should resume the quest coroutine parked on weaponskillUsed");
}

TEST_CASE("Hotbar weapon skill event start refuses on insufficient TP", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint32_t kMobActorId = 0x500;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001U;
    mob.isHostile                       = true;
    mob.hpMax                           = 1000;
    mob.hp                              = 1000;

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.tp = 200U;
    caster->currentTarget            = kMobActorId;

    constexpr std::uint16_t kFastBladeCommandId = 27150U;
    constexpr std::uint32_t kFastBladeOwnerActorId =
        bahamut::map::kStaticActorIdBase | kFastBladeCommandId;
    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x100, kFastBladeOwnerActorId, 0, 0, 0, "commandDefault", { 0x0F });
    BAHAMUT_REQUIRE(eventStart.has_value(), "insufficient-TP hotbar EventStart packet should build");

    bahamut::map::MapRuntimeResult result =
        ProcessClientPacket(runtime, *eventStart);

    bool sawEndEvent = false;
    bool sawRefusal  = false;
    for (const bahamut::protocol::SubPacket& packet : result.clientSends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::EndEvent))
        {
            sawEndEvent = true;
        }
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01))
        {
            sawRefusal = true;
        }
    }

    BAHAMUT_REQUIRE(result.Succeeded(), "insufficient-TP hotbar EventStart should still process");
    BAHAMUT_REQUIRE(!result.clientSends.empty(), "an insufficient-TP press must never be a zero-packet drop");
    BAHAMUT_REQUIRE(sawEndEvent, "insufficient-TP press should still close its event");
    BAHAMUT_REQUIRE(sawRefusal, "insufficient-TP press should ship a refusal CommandResultX01 row");
    BAHAMUT_REQUIRE(caster->character->parameters.tp == 200U, "insufficient-TP press should deduct no TP");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Idle, "insufficient-TP press should never queue the command slot");
}

TEST_CASE("Phalanx weapon skill resolves as damage and not a self buff", "[map][map-runtime-battle-command]")
{
    bahamut::test::TestChar    characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry     = MakeZoneRegistry();
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.scriptedBattleDamage = true;
    bahamut::map::MapLuaRuntimeStatus resumeStatus;
    resumeStatus.executed = true;
    luaRuntime.eventResumeStatuses.push_back(resumeStatus);

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    PrimeLoggedInRuntime(runtime);

    constexpr std::uint32_t kMobActorId = 0x500;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001U;
    mob.isHostile                       = true;
    mob.hpMax                           = 1000;
    mob.hp                              = 1000;

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.tp = 1500U;
    caster->currentTarget            = kMobActorId;

    bahamut::map::MapEventCoroutineWait wsWait;
    wsWait.coroutineId              = 0xC2E;
    wsWait.actorId                  = caster->character->id;
    wsWait.waitKind                 = bahamut::map::MapCoroutineWaitKind::Signal;
    wsWait.signalName               = "weaponskillUsed";
    caster->backgroundCoroutineWait = wsWait;

    // Phalanx 27158 uses enemy target band 768.
    constexpr std::uint16_t kPhalanxCommandId = 27158U;
    constexpr std::uint32_t kPhalanxOwnerActorId =
        bahamut::map::kStaticActorIdBase | kPhalanxCommandId;
    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x100, kPhalanxOwnerActorId, 0, 0, 0, "commandDefault", { 0x0F });
    BAHAMUT_REQUIRE(eventStart.has_value(), "Phalanx EventStart packet should build");

    bahamut::map::MapRuntimeResult result =
        ProcessClientPacket(runtime, *eventStart);

    // The struck monster's combat entry carries its own X00/X01 weapon flush;
    // only the caster's rows describe the Phalanx resolution.
    bool          sawZeroRowResult = false;
    bool          sawHitRow        = false;
    std::uint16_t hitRowAmount     = 0;
    for (const bahamut::protocol::SubPacket& packet : result.clientSends)
    {
        if (packet.header.sourceId != caster->character->id)
        {
            continue;
        }
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX00))
        {
            sawZeroRowResult = true;
        }
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01))
        {
            sawHitRow    = true;
            hitRowAmount = ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01AmountOffset);
        }
    }

    const bahamut::map::MobState* damagedMob = runtime.Mobs().Get(kMobActorId);

    BAHAMUT_REQUIRE(result.Succeeded(), "Phalanx EventStart should process");
    BAHAMUT_REQUIRE(!sawZeroRowResult, "Phalanx must not ship a zero-row CommandResultX00 (that is the self-buff no-op path)");
    BAHAMUT_REQUIRE((sawHitRow && hitRowAmount > 0), "Phalanx press should ship a per-target CommandResultX01 row with a nonzero amount");
    BAHAMUT_REQUIRE(caster->character->parameters.tp == 1250U, "Phalanx (retail tpCost 250) should deduct from 1500 -> 1250");
    BAHAMUT_REQUIRE((damagedMob != nullptr && damagedMob->hp < damagedMob->hpMax), "Phalanx press should apply damage to the registered mob target");
}

TEST_CASE("Login stamps hotbar max recast from the registry", "[map][map-runtime-battle-command]")
{
    // Fast Blade uses its 10-second registry recast.
    constexpr std::uint16_t kFastBladeCommandId     = 27150U;
    constexpr std::uint16_t kFastBladeHotbarSlot    = 3U;
    constexpr std::uint16_t kFastBladeRecastSeconds = 10U;

    bahamut::map::CharacterCore character = MakeCharacter();
    character.hotbar.classId              = character.parameters.mainSkill;
    character.hotbar.entries.push_back(
        bahamut::map::CharacterHotbarEntry{ kFastBladeHotbarSlot, kFastBladeCommandId, 0 });

    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(std::move(character));
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    std::optional<std::vector<std::uint8_t>>    bytes =
        login.has_value() ? MakeStream({ *login }) : std::nullopt;
    BAHAMUT_REQUIRE(bytes.has_value(), "registry-recast login stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);

    const std::string recastMaxProperty =
        "charaWork.parameterTemp.maxCommandRecastTime[" + std::to_string(kFastBladeHotbarSlot) + "]";

    bool sawRegistryRecast = false;
    for (const bahamut::protocol::SubPacket& packet : result.zoneInClientSends)
    {
        if (packet.header.sourceId != 0x100 ||
            !HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty))
        {
            continue;
        }
        const std::optional<PropertyView> recast = FindProperty(packet, recastMaxProperty);
        if (recast.has_value() && recast->size == sizeof(std::uint16_t) && ReadUInt16At(packet.payload, recast->valueOffset) == kFastBladeRecastSeconds)
        {
            sawRegistryRecast = true;
        }
    }

    BAHAMUT_REQUIRE(result.Succeeded(), "registry-recast login should process");
    BAHAMUT_REQUIRE(sawRegistryRecast, "login should stamp maxCommandRecastTime[slot] from the battle command registry (FastBlade -> 10), not the unknown-command fallback of 1");
}

static constexpr std::uint16_t kThunderCommandId = 27313U;

static bahamut::map::BattleCommandSpec MakeThunderSpec()
{
    bahamut::map::BattleCommandSpec spec;
    spec.commandType   = bahamut::map::BattleCommandType::Magic;
    spec.scriptName    = "actions/spells/thunder";
    spec.animationId   = 0x010011F7U;
    spec.basePotency   = 100U;
    spec.mpCost        = 75U;
    spec.recastSeconds = 6U;
    spec.range         = 20U;
    spec.minRange      = 0U;
    spec.rangeHeight   = 10U;
    spec.castType      = 2U;
    return spec;
}

class PendingSpellRuntime final : public bahamut::map::IMapLuaRuntime
{
public:
    enum class Outcome
    {
        Damage,
        Empty,
        Failed,
        InvalidAction,
        Waiting
    };
    Outcome     outcome = Outcome::Damage;
    std::size_t calls   = 0U;
    // An Empty outcome stands in for a Raise leaf that only offers revival.
    bool offersRaise = false;
    // The 1-based dispatch that fails; zero never fails a call.
    std::size_t                              failOnCall         = 0U;
    std::uint64_t                            waitingCoroutineId = 77U;
    std::vector<std::uint64_t>               releasedCoroutines;
    bahamut::map::BattleCommandRequest       lastRequest;
    std::function<void()>                    onPrepare;
    std::optional<std::uint32_t>             statusToRemove;
    std::optional<std::uint32_t>             statusToAdd;
    std::optional<std::uint32_t>             statusToApplyOnTarget;
    std::optional<std::uint32_t>             pendingMp;
    std::optional<std::uint32_t>             pendingRecast;
    std::uint16_t                            resultAmount = 100U;
    bahamut::map::BattleCommandDispatchStats lastStats;

    void ReleaseCoroutine(std::uint64_t coroutineId) override
    {
        releasedCoroutines.push_back(coroutineId);
    }

    bahamut::map::MapLuaRuntimeStatus CallPlayerHook(
        bahamut::map::MapLuaHookKind hook, bahamut::map::MapSession& session, std::uint32_t zoneId, std::string_view) override
    {
        bahamut::map::MapLuaRuntimeStatus status;
        status.hook        = hook;
        status.sessionId   = session.sessionId;
        status.characterId = session.ActorId();
        status.zoneId      = zoneId;
        return status;
    }

    bahamut::map::MapLuaRuntimeStatus FireBattleCommand(
        const bahamut::map::MapSession& session, std::uint32_t zoneId, std::string_view, const bahamut::map::BattleCommandRequest& request, const bahamut::map::BattleCommandDispatchStats& stats) override
    {
        ++calls;
        lastRequest = request;
        lastStats   = stats;
        if (onPrepare)
        {
            onPrepare();
        }
        bahamut::map::MapLuaRuntimeStatus status;
        status.sessionId   = session.sessionId;
        status.characterId = session.ActorId();
        status.zoneId      = zoneId;
        status.executed    = outcome != Outcome::Empty;
        if (outcome == Outcome::Failed || (failOnCall != 0U && calls == failOnCall))
        {
            status.error = bahamut::map::MapLuaRuntimeError::HookFailed;
            return status;
        }
        if (outcome == Outcome::Empty)
        {
            if (offersRaise)
            {
                bahamut::map::MapLuaRuntimeAction offer;
                offer.kind      = bahamut::map::MapLuaRuntimeActionKind::PlayerOfferRaise;
                offer.actorId   = request.targetActorId;
                status.executed = true;
                status.runtimeActions.push_back(offer);
            }
            return status;
        }
        if (outcome == Outcome::Waiting)
        {
            // A damage row rides along so an ungated caller would apply it.
            status.eventCoroutineId = waitingCoroutineId;
            bahamut::map::MapLuaRuntimeAction pending;
            pending.kind          = bahamut::map::MapLuaRuntimeActionKind::PushActionResult;
            pending.targetActorId = request.targetActorId;
            pending.actionAmount  = resultAmount;
            status.runtimeActions.push_back(pending);
            return status;
        }
        if (statusToRemove.has_value())
        {
            bahamut::map::MapLuaRuntimeAction removal;
            removal.kind           = bahamut::map::MapLuaRuntimeActionKind::StatusEffectRemove;
            removal.actorId        = request.sourceActorId;
            removal.statusEffectId = *statusToRemove;
            status.runtimeActions.push_back(removal);
        }
        if (pendingMp.has_value())
        {
            bahamut::map::MapLuaRuntimeAction pool;
            pool.kind    = bahamut::map::MapLuaRuntimeActionKind::PlayerSetMp;
            pool.actorId = request.sourceActorId;
            pool.mpValue = *pendingMp;
            status.runtimeActions.push_back(pool);
        }
        if (statusToAdd.has_value())
        {
            bahamut::map::MapLuaRuntimeAction buff;
            buff.kind           = bahamut::map::MapLuaRuntimeActionKind::StatusEffectAdd;
            buff.actorId        = request.sourceActorId;
            buff.statusEffectId = *statusToAdd;
            buff.statusDuration = 60U;
            status.runtimeActions.push_back(buff);
        }
        if (statusToApplyOnTarget.has_value())
        {
            bahamut::map::MapLuaRuntimeAction control;
            control.kind           = bahamut::map::MapLuaRuntimeActionKind::StatusEffectAdd;
            control.actorId        = request.targetActorId;
            control.statusEffectId = *statusToApplyOnTarget;
            control.statusDuration = 30U;
            status.runtimeActions.push_back(control);
        }
        bahamut::map::MapLuaRuntimeAction damage;
        damage.kind          = bahamut::map::MapLuaRuntimeActionKind::PushActionResult;
        damage.targetActorId = request.targetActorId;
        damage.actionAmount  = statusToAdd.has_value() ? 0U : resultAmount;
        status.runtimeActions.push_back(damage);
        if (pendingRecast.has_value())
        {
            status.hook                  = bahamut::map::MapLuaHookKind::BattleCommand;
            status.sourceBattleCommandId = request.commandId;
            bahamut::map::MapLuaRuntimeAction recast;
            recast.kind                  = bahamut::map::MapLuaRuntimeActionKind::BattleCommandSetRecast;
            recast.actionCommandId       = static_cast<std::uint16_t>(request.commandId);
            recast.battleCommandRecastMs = *pendingRecast;
            status.runtimeActions.push_back(recast);
        }
        if (outcome == Outcome::InvalidAction)
        {
            bahamut::map::MapLuaRuntimeAction buff;
            buff.kind           = bahamut::map::MapLuaRuntimeActionKind::StatusEffectAdd;
            buff.actorId        = request.sourceActorId;
            buff.statusEffectId = 223139U;
            status.runtimeActions.push_back(buff);
            buff.actorId = 0xDEADU;
            status.runtimeActions.push_back(buff);
        }
        return status;
    }
};

TEST_CASE("Normal MP finalization follows the quoted effective cost", "[map][map-runtime-battle-command]")
{
    enum class Scenario
    {
        Exact,
        Below,
        Drain,
        Class,
        Level,
        Job,
        PrivateArea,
        ReusedTarget,
        HandlerFailure,
        InvalidAction,
        Empty,
        Zero,
        Cancel,
        Large,
        Aoe,
        MissingHandler
    };
    for (const Scenario scenario : { Scenario::Exact, Scenario::Below, Scenario::Drain, Scenario::Class, Scenario::Level, Scenario::Job, Scenario::PrivateArea, Scenario::ReusedTarget, Scenario::HandlerFailure, Scenario::InvalidAction, Scenario::Empty, Scenario::Zero, Scenario::Cancel, Scenario::Large, Scenario::Aoe, Scenario::MissingHandler })
    {
        bahamut::test::TestChar        fixture = bahamut::test::TestChar::Create(MakeCharacter());
        auto                           zones   = MakeZoneRegistry();
        PendingSpellRuntime            luaRuntime;
        bahamut::map::SeededMapRuntime runtime(zones);
        bahamut::map::SeededMapRuntime scriptedRuntime(zones, luaRuntime);
        auto&                          activeRuntime = scenario == Scenario::MissingHandler ? runtime : scriptedRuntime;
        PrimeLoggedInRuntime(activeRuntime);
        auto* caster                        = activeRuntime.Sessions().GetSession(0x100);
        caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
        caster->character->parameters.hp    = 100U;
        caster->character->parameters.hpMax = 100U;
        BAHAMUT_REQUIRE((caster->Hp() > 0U && !caster->IsKO()), "spell fixture caster must be alive");
        caster->character->parameters.mp    = scenario == Scenario::Below ? 25U : 26U;
        caster->character->parameters.mpMax = 100U;
        const auto addMob                   = [&activeRuntime, caster](std::uint32_t actorId)
        {
            auto& mob     = activeRuntime.Mobs().GetOrCreate(actorId);
            mob.actorId   = actorId;
            mob.classId   = 2201407U;
            mob.zoneId    = caster->zoneId;
            mob.isHostile = true;
            mob.hp        = 1000U;
            mob.hpMax     = 1000U;
            mob.position  = caster->character->position;
        };
        addMob(0x500U);
        auto spec = MakeThunderSpec();
        if (scenario == Scenario::Zero)
        {
            spec.mpCost = 0U;
        }
        if (scenario == Scenario::Aoe)
        {
            spec.aoeType  = 1U;
            spec.aoeRange = 10U;
            addMob(0x501U);
        }
        activeRuntime.BattleCommands().Register(kThunderCommandId, spec);
        const auto cast = activeRuntime.CastBattleCommand(0x100, kThunderCommandId, 0x500U, 0U);
        if (scenario == Scenario::Below)
        {
            const auto later = activeRuntime.TickBattleCommandsAt(0x100, 100000U);
            BAHAMUT_REQUIRE((cast.error == bahamut::map::MapCastBattleCommandError::InsufficientMp && later.Succeeded() && luaRuntime.calls == 0U && caster->character->parameters.mp == 25U && activeRuntime.Mobs().Get(0x500U)->hp == 1000U), "one MP below the effective 26 quote must refuse without later work");
            continue;
        }
        BAHAMUT_REQUIRE((cast.Succeeded() && caster->activeBattleCommand.CurrentRequest().effectiveMpQuote == std::optional<std::uint32_t>{ scenario == Scenario::Zero ? 0U : 26U }), "admission must retain one effective quote including explicit zero");
        std::vector<bahamut::protocol::SubPacket> cancelSends;
        switch (scenario)
        {
            case Scenario::Drain:
                BAHAMUT_REQUIRE((activeRuntime.AddMP(0x100, -1).error == bahamut::map::MapRuntimeError::None && caster->character->parameters.mp == 25U), "supported MP drain should leave one below the valid quote");
                break;
            case Scenario::Class:
                caster->character->parameters.mainSkill = bahamut::ClassId::Cnj;
                break;
            case Scenario::Level:
                caster->character->parameters.mainSkillLevel = 18U;
                break;
            case Scenario::Job:
                caster->character->currentJob = bahamut::ClassIdFromValue(1U);
                break;
            case Scenario::PrivateArea:
            {
                bahamut::map::MapRuntimeResult changed;
                BAHAMUT_REQUIRE(activeRuntime.Movement().ChangePlayerZone(changed, 0x100U, caster->zoneId, caster->character->position, 0U, std::string("p9-test-other-area"), 1U), "supported private-area transfer should change the admitted context");
                break;
            }
            case Scenario::ReusedTarget:
                activeRuntime.Mobs().Remove(0x500U);
                addMob(0x500U);
                break;
            case Scenario::HandlerFailure:
                luaRuntime.outcome = PendingSpellRuntime::Outcome::Failed;
                break;
            case Scenario::InvalidAction:
                luaRuntime.outcome = PendingSpellRuntime::Outcome::InvalidAction;
                break;
            case Scenario::Empty:
                luaRuntime.outcome = PendingSpellRuntime::Outcome::Empty;
                break;
            case Scenario::Cancel:
                cancelSends = activeRuntime.DisengagePlayer(0x100).clientSends;
                break;
            default:
                break;
        }
        const bool  refused       = scenario == Scenario::Drain || scenario == Scenario::Class ||
                                    scenario == Scenario::Level || scenario == Scenario::Job || scenario == Scenario::PrivateArea || scenario == Scenario::ReusedTarget ||
                                    scenario == Scenario::HandlerFailure || scenario == Scenario::InvalidAction ||
                                    scenario == Scenario::Cancel || scenario == Scenario::MissingHandler;
        const auto  beforeMp      = caster->character->parameters.mp;
        const auto  tick          = activeRuntime.TickBattleCommandsAt(0x100,
                                                                       scenario == Scenario::Large ? 100000U : 2600U);
        const auto* target        = activeRuntime.Mobs().Get(0x500U);
        const bool  noEffect      = refused || scenario == Scenario::Empty;
        std::size_t paidSnapshots = 0U;
        std::size_t paidIndex     = tick.clientSends.size();
        std::size_t resultIndex   = tick.clientSends.size();
        for (std::size_t index = 0U; index < tick.clientSends.size(); ++index)
        {
            const auto& packet = tick.clientSends[index];
            if (packet.header.sourceId != caster->character->id)
            {
                continue;
            }
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty))
            {
                const auto mp = FindProperty(packet, "charaWork.parameterSave.mp");
                if (mp.has_value() && mp->size == sizeof(std::uint16_t) &&
                    ReadUInt16At(packet.payload, mp->valueOffset) == 0U)
                {
                    ++paidSnapshots;
                    paidIndex = std::min(paidIndex, index);
                }
            }
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) ||
                HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX00))
            {
                resultIndex = std::min(resultIndex, index);
            }
        }
        BAHAMUT_REQUIRE((tick.Succeeded() && tick.finalized == !refused && target->hp == (noEffect ? 1000U : 900U)), "finalization must govern every pending effect");
        BAHAMUT_REQUIRE(caster->character->parameters.mp == (refused || scenario == Scenario::Zero ? beforeMp : 0U), "finalization must debit the stored quote exactly once");
        BAHAMUT_REQUIRE((refused ? !caster->battleCommandReadyAt.contains(kThunderCommandId) && caster->lastBattleCommandId == 0U && caster->character->statusEffects.empty() : HasPlayerCastStateValues(tick.clientSends, caster->character->id, 0U, 0U)), "refusal must suppress success bookkeeping and success must clear casting");
        BAHAMUT_REQUIRE((!refused || (caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Idle && HasPlayerCastStateValues(scenario == Scenario::Cancel ? cancelSends : tick.clientSends, caster->character->id, 0U, 0U))), "closure must clear the owned cast and leave Idle");
        BAHAMUT_REQUIRE(CountPlayerChantStates(scenario == Scenario::Cancel ? cancelSends : tick.clientSends, caster->character->id, 0U) == 1U, "Magic completion, refusal and cancellation must clear the player's chant");
        BAHAMUT_REQUIRE((paidSnapshots == (refused || scenario == Scenario::Zero ? 0U : 1U) && (refused || scenario == Scenario::Zero || paidIndex < resultIndex)), "selected MP finalization must publish its paid pool once before the effect result");
        const auto calls    = luaRuntime.calls;
        const auto mpAfter  = caster->character->parameters.mp;
        const auto repeated = activeRuntime.TickBattleCommandsAt(0x100, 200000U);
        BAHAMUT_REQUIRE((repeated.Succeeded() && luaRuntime.calls == calls && target->hp == (noEffect ? 1000U : 900U) && caster->character->parameters.mp == mpAfter), "repeated ticks must not dispatch or apply another effect");
        BAHAMUT_REQUIRE((scenario != Scenario::Aoe || (calls == 2U && activeRuntime.Mobs().Get(0x501U)->hp == 900U)), "AoE must prepare all recipients and debit only one quote");
    }
    PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
    auto& [fixture, zones, luaRuntime, runtime]  = primed;
    auto* caster                                 = runtime.Sessions().GetSession(0x100U);
    caster->character->actorState                = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.mainSkill      = bahamut::ClassId::Cnj;
    caster->character->parameters.mainSkillLevel = 17U;
    caster->character->parameters.hp             = 50U;
    caster->character->parameters.hpMax          = 100U;
    caster->character->parameters.mp             = 26U;
    caster->character->parameters.mpMax          = 100U;
    bahamut::map::MapRuntimeResult entered;
    BAHAMUT_REQUIRE(runtime.Movement().ChangePlayerZone(entered, 0x100U, caster->zoneId, caster->character->position, 0U, std::string("p9-self-area"), 1U), "self Cure fixture must enter a named private area");
    auto spec       = *runtime.BattleCommands().Lookup(27346U);
    spec.scriptName = "actions/spells/cure";
    spec.mpCost     = 40U;
    runtime.BattleCommands().Register(27346U, spec);
    const auto                     cast = runtime.CastBattleCommand(0x100U, 27346U, caster->character->id, 0U);
    bahamut::map::MapRuntimeResult changed;
    BAHAMUT_REQUIRE((cast.Succeeded() && caster->activeBattleCommand.CurrentRequest().effectiveMpQuote == std::optional<std::uint32_t>{ 14U } && runtime.Movement().ChangePlayerZone(changed, 0x100U, caster->zoneId, caster->character->position, 0U, std::string("p9-self-area"), 2U)), "supported private-area type transfer must retain the name but change its boundary");
    const auto tick     = runtime.TickBattleCommandsAt(0x100U, 2600U);
    const auto repeated = runtime.TickBattleCommandsAt(0x100U, 200000U);
    BAHAMUT_REQUIRE((tick.Succeeded() && repeated.Succeeded() && !tick.finalized && luaRuntime.calls == 0U && caster->character->parameters.hp == 50U && caster->character->parameters.mp == 26U && !caster->battleCommandReadyAt.contains(27346U) && caster->lastBattleCommandId == 0U && caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Idle && HasPlayerCastStateValues(tick.clientSends, caster->character->id, 0U, 0U)), "self-target finalization must refuse a private-area type change before effect or debit");
}

TEST_CASE("Raise finalization keeps a valid identity", "[map][map-runtime-battle-command]")
{
    struct RestoreSettings
    {
        bahamut::map::MapSettings previous = bahamut::map::ActiveMapSettings();

        ~RestoreSettings()
        {
            bahamut::map::SetActiveMapSettings(previous);
        }
    } restoreSettings;
    enum class Scenario
    {
        Scheduled,
        Inline,
        Drain,
        ReusedTarget,
        FailedHandler
    };
    for (const auto scenario : { Scenario::Scheduled, Scenario::Inline, Scenario::Drain, Scenario::ReusedTarget, Scenario::FailedHandler })
    {
        auto settings          = restoreSettings.previous;
        settings.forceCastMult = scenario == Scenario::Inline ? 0.000001 : 1.0;
        bahamut::map::SetActiveMapSettings(settings);
        std::vector<bahamut::test::TestChar> fixtures;
        fixtures.push_back(bahamut::test::TestChar::Create(MakeCharacter()));
        auto                zones = MakeZoneRegistry();
        PendingSpellRuntime luaRuntime;
        luaRuntime.outcome     = PendingSpellRuntime::Outcome::Empty;
        luaRuntime.offersRaise = true;
        bahamut::map::SeededMapRuntime runtime(zones, luaRuntime);
        PrimeLoggedInRuntime(runtime);
        PrimeSecondSession(fixtures, runtime, 0x200U);
        auto* caster                        = runtime.Sessions().GetSession(0x100U);
        auto* target                        = runtime.Sessions().GetSession(0x200U);
        caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
        caster->character->parameters.hp    = 100U;
        caster->character->parameters.hpMax = 100U;
        BAHAMUT_REQUIRE((caster->Hp() > 0U && !caster->IsKO()), "spell fixture caster must be alive");
        caster->character->parameters.mp    = 26U;
        caster->character->parameters.mpMax = 100U;
        caster->character->acquiredCommands.push_back(27349U);
        caster->currentTarget               = target->character->id;
        target->character->parameters.hp    = 5U;
        target->character->parameters.hpMax = 100U;
        static_cast<void>(runtime.DamagePlayer(0x200U, 0x300U, 999U, 1000U));
        bahamut::map::BattleCommandSpec spec;
        spec.commandType  = bahamut::map::BattleCommandType::Magic;
        spec.scriptName   = "actions/spells/raise";
        spec.mpCost       = 75U;
        spec.targetPolicy = bahamut::map::BattleCommandTargetPolicy::FriendlyKO;
        runtime.BattleCommands().Register(27349U, spec);
        std::vector<bahamut::protocol::SubPacket> casterSends;
        std::vector<bahamut::protocol::SubPacket> targetSends;
        if (scenario == Scenario::Inline)
        {
            const auto event = BuildEventStartPacket(0x100U, 0x100U, bahamut::map::kStaticActorIdBase | 27349U, 0U, 0U, 0U, "commandDefault", { 0x0F });
            BAHAMUT_REQUIRE(event.has_value(), "inline Raise EventStart must build");
            casterSends = ProcessClientPacket(runtime, *event).clientSends;
            targetSends = runtime.DrainPendingSessionSends(0x200U);
        }
        else
        {
            const auto cast = runtime.CastBattleCommand(0x100U, 27349U, 0x200U, 0U);
            BAHAMUT_REQUIRE((cast.Succeeded() && caster->activeBattleCommand.CurrentRequest().effectiveMpQuote == std::optional<std::uint32_t>{ 26U }), "cross-class Raise must scale pricing and retain valid identity");
            if (scenario == Scenario::Drain)
            {
                static_cast<void>(runtime.AddMP(0x100U, -1));
            }
            else if (scenario == Scenario::ReusedTarget)
            {
                static_cast<void>(runtime.ProcessSessionBegin({ 0x200U, true }));
                target                              = runtime.Sessions().GetSession(0x200U);
                target->character->parameters.hp    = 5U;
                target->character->parameters.hpMax = 100U;
                static_cast<void>(runtime.DamagePlayer(0x200U, 0x300U, 999U, 1000U));
            }
            else if (scenario == Scenario::FailedHandler)
            {
                luaRuntime.outcome = PendingSpellRuntime::Outcome::Failed;
            }
            const auto tick = runtime.TickBattleCommandsAt(0x100U, 100000U);
            casterSends     = tick.clientSends;
            if (!tick.crossSessionSends.empty())
            {
                targetSends = tick.crossSessionSends.front().second;
            }
        }
        const bool refused = scenario == Scenario::Drain || scenario == Scenario::ReusedTarget ||
                             scenario == Scenario::FailedHandler;
        if (targetSends.empty())
        {
            targetSends = runtime.DrainPendingSessionSends(0x200U);
        }
        const auto mpAfter = caster->character->parameters.mp;
        const auto calls   = luaRuntime.calls;
        static_cast<void>(runtime.TickBattleCommandsAt(0x100U, std::numeric_limits<std::uint64_t>::max() / 2U));
        BAHAMUT_REQUIRE((refused ? target->playerState == bahamut::map::PlayerLifeState::KO && targetSends.empty() && !caster->battleCommandReadyAt.contains(27349U) : target->playerState == bahamut::map::PlayerLifeState::KO && target->pendingRaiseOffer.has_value() && !targetSends.empty()), "Raise continuation must require finalization and the same admitted KO handle");
        BAHAMUT_REQUIRE((mpAfter == (scenario == Scenario::Drain ? 25U : refused ? 26U
                                                                                 : 0U) &&
                         caster->character->parameters.mp == mpAfter && luaRuntime.calls == calls),
                        "refused/repeated Raise must never debit or dispatch again");
        BAHAMUT_REQUIRE(HasPlayerCastStateValues(casterSends, caster->character->id, 0U, 0U), "scheduled and inline Raise closure must clear named cast state");
    }
}

TEST_CASE("Absorb pair is atomic when caster status slots are full", "[map][map-runtime-battle-command]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    PairedStatusBattleRuntime      luaRuntime;
    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);
    {
        INFO("paired-status login should succeed");
        PrimeLoggedInRuntime(runtime);
    }

    constexpr std::uint32_t kMobActorId     = 0x500U;
    constexpr std::uint32_t kAbsorbedAttack = 223139U;
    constexpr std::uint32_t kAbsorbAttack   = 223143U;
    bahamut::map::MobState& mob             = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                             = kMobActorId;
    mob.zoneId                              = 23001U;
    mob.hpMax                               = 1000U;
    mob.hp                                  = 1000U;
    mob.isHostile                           = true;

    bahamut::map::BattleCommandSpec absorbSpec;
    absorbSpec.commandType = bahamut::map::BattleCommandType::Magic;
    absorbSpec.scriptName  = "actions/spells/absorb_atk";
    absorbSpec.range       = 20U;
    runtime.BattleCommands().Register(28645U, absorbSpec);

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100U);
    BAHAMUT_REQUIRE((caster != nullptr && caster->character.has_value()), "paired-status caster should resolve");
    caster->character->actorState = bahamut::protocol::map::kSetActorStateActive;
    caster->character->statusEffects.clear();
    for (std::uint32_t index = 0; index < bahamut::protocol::map::kSetActorStatusAllCount; ++index)
    {
        bahamut::map::CharacterStatusEffect occupied;
        occupied.statusId = bahamut::map::kCharacterStatusEffectIdBase + 1000U + index;
        caster->character->statusEffects.push_back(occupied);
    }

    const bahamut::map::MapCastBattleCommandResult cast =
        runtime.CastBattleCommand(0x100U, 28645U, kMobActorId, 0U);
    BAHAMUT_REQUIRE(cast.Succeeded(), "Absorb ATK should be accepted before resolution");
    const bahamut::map::MapBattleCommandTickResult tick =
        runtime.TickBattleCommandsAt(0x100U, 2600U);

    const std::uint32_t normalizedTargetStatus = kAbsorbedAttack -
                                                 bahamut::map::kCharacterStatusEffectIdBase;
    const bool          mobUntouched =
        !mob.statusEffects.Has(bahamut::map::ToEffectId(normalizedTargetStatus)) &&
        mob.mobModifiers.find(17U) == mob.mobModifiers.end();
    const bool casterUntouched = std::none_of(
                                     caster->character->statusEffects.begin(), caster->character->statusEffects.end(), [kAbsorbAttack](const bahamut::map::CharacterStatusEffect& effect)
                                     {
                                         return effect.statusId == kAbsorbAttack;
                                     }) &&
                                 std::none_of(caster->actorModifiers.begin(), caster->actorModifiers.end(), [](const bahamut::map::MapActorModifierState& modifier)
                                              {
                                                  return modifier.modifierId == 17U;
                                              });
    const bool noHitRow        = std::none_of(
        tick.clientSends.begin(), tick.clientSends.end(), [](const bahamut::protocol::SubPacket& packet)
        {
            return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01);
        });

    BAHAMUT_REQUIRE(tick.Succeeded(), "paired-status resolution tick should complete");
    BAHAMUT_REQUIRE(mob.hp == 1000U, "failed pair preflight should suppress the associated hit");
    BAHAMUT_REQUIRE(mobUntouched, "a full caster status bar should not leave the target debuff");
    BAHAMUT_REQUIRE(casterUntouched, "a full caster status bar should not add its absorb buff");
    BAHAMUT_REQUIRE(noHitRow, "a failed paired-status dispatch should not emit the hit row");
}

TEST_CASE("Drain heal uses the applied damage", "[map][map-runtime-battle-command]")
{
    struct RestoreMapSettings
    {
        bahamut::map::MapSettings previous = bahamut::map::ActiveMapSettings();

        ~RestoreMapSettings()
        {
            bahamut::map::SetActiveMapSettings(previous);
        }
    } restoreMapSettings;

    bahamut::map::MapSettings drainSettings = restoreMapSettings.previous;
    drainSettings.blmMagicDamageMult        = 1.5;
    bahamut::map::SetActiveMapSettings(drainSettings);

    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    PairedStatusBattleRuntime  luaRuntime;
    luaRuntime.drainMode = true;
    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);
    {
        INFO("Drain login should succeed");
        PrimeLoggedInRuntime(runtime);
    }

    constexpr std::uint32_t kMobActorId = 0x500U;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.zoneId                          = 23001U;
    mob.hpMax                           = 500U;
    mob.hp                              = 500U;
    mob.isHostile                       = true;

    bahamut::map::BattleCommandSpec drainSpec;
    drainSpec.commandType = bahamut::map::BattleCommandType::Magic;
    drainSpec.scriptName  = "actions/spells/drain";
    drainSpec.range       = 20U;
    runtime.BattleCommands().Register(28610U, drainSpec);

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100U);
    BAHAMUT_REQUIRE((caster != nullptr && caster->character.has_value()), "Drain caster should resolve");
    caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.hp    = 1U;
    caster->character->parameters.hpMax = 500U;
    caster->character->currentJob       = bahamut::ClassId::Blm;

    const bahamut::map::MapCastBattleCommandResult cast =
        runtime.CastBattleCommand(0x100U, 28610U, kMobActorId, 0U);
    BAHAMUT_REQUIRE(cast.Succeeded(), "Drain should be accepted before resolution");
    const bahamut::map::MapBattleCommandTickResult tick =
        runtime.TickBattleCommandsAt(0x100U, 2600U);
    const std::uint32_t actualDamage = 500U - mob.hp;
    const std::uint32_t recovered    = caster->character->parameters.hp - 1U;
    BAHAMUT_REQUIRE(tick.Succeeded(), "Drain resolution tick should complete");
    BAHAMUT_REQUIRE((luaRuntime.calls == 1U && luaRuntime.lastRequest.targetActorId == kMobActorId), "Drain should dispatch its selected target to the battle runtime");
    BAHAMUT_REQUIRE(actualDamage == 150U, "the BLM multiplier should scale the target's applied Drain damage; actual=" + std::to_string(actualDamage) + " hp=" + std::to_string(mob.hp));
    BAHAMUT_REQUIRE(recovered == actualDamage, "Drain should heal by actual damage after the BLM multiplier");
}

TEST_CASE("Magic resolution applies damage and MP exactly once", "[map][map-runtime-battle-command]")
{
    constexpr std::uint16_t kThunderHotbarSlot = 4U;

    bahamut::map::CharacterCore character = MakeCharacter();
    character.hotbar.classId              = character.parameters.mainSkill;
    character.hotbar.entries.push_back(
        bahamut::map::CharacterHotbarEntry{ kThunderHotbarSlot, kThunderCommandId, 0 });

    PrimedMapRuntime<ScriptedDamageMapLuaRuntime> primed(std::move(character));
    bahamut::map::MapRuntime&                     runtime = primed.runtime;

    constexpr std::uint32_t kMobActorId = 0x500;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001U;
    mob.isHostile                       = true;
    mob.hpMax                           = 1000;
    mob.hp                              = 1000;

    runtime.BattleCommands().Register(kThunderCommandId, MakeThunderSpec());

    bahamut::map::MapSession* caster    = runtime.Sessions().GetSession(0x100);
    caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.hp    = 100U;
    caster->character->parameters.hpMax = 100U;
    BAHAMUT_REQUIRE((caster->Hp() > 0U && !caster->IsKO()), "spell fixture caster must be alive");
    caster->character->parameters.mp    = 200U;
    caster->character->parameters.mpMax = 200U;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kThunderCommandId, kMobActorId, 0U);
    BAHAMUT_REQUIRE(castResult.Succeeded(), "precondition: Thunder cast should be accepted");
    const bool sawCastStart = HasPlayerCastStateStart(
        castResult.clientSends,
        caster->character->id,
        kThunderCommandId);

    bahamut::map::MapBattleCommandTickResult castCompleteTick =
        runtime.TickBattleCommandsAt(0x100, 2600U);
    BAHAMUT_REQUIRE(castCompleteTick.Succeeded(), "cast-completion tick should succeed");

    const bahamut::map::MobState* mobAfterCast       = runtime.Mobs().Get(kMobActorId);
    const bool                    hpDroppedByPotency = mobAfterCast != nullptr && mobAfterCast->hp == 900U;

    const std::string recastMaxProperty =
        "charaWork.parameterTemp.maxCommandRecastTime[" + std::to_string(kThunderHotbarSlot) + "]";

    // The struck monster's combat entry carries its own X01 weapon flush.
    std::uint32_t commandResultRows = 0;
    bool          sawRecast         = false;
    const bool    sawCastClear      = HasPlayerCastStateValues(
        castCompleteTick.clientSends,
        caster->character->id,
        0U,
        0U);
    for (const bahamut::protocol::SubPacket& packet : castCompleteTick.clientSends)
    {
        if (packet.header.sourceId == caster->character->id &&
            HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01))
        {
            ++commandResultRows;
        }
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty) &&
            FindProperty(packet, recastMaxProperty).has_value())
        {
            sawRecast = true;
        }
    }

    bahamut::map::MapBattleCommandTickResult recastEdgeTick =
        runtime.TickBattleCommandsAt(0x100, 3600U);
    const bahamut::map::MobState* mobAfterRecastEdge = runtime.Mobs().Get(kMobActorId);

    BAHAMUT_REQUIRE(hpDroppedByPotency, "mob HP should drop by exactly basePotency at cast completion (1000 -> 900)");
    BAHAMUT_REQUIRE(sawCastStart, "Magic admission should publish the named cast start properties");
    BAHAMUT_REQUIRE(CountPlayerChantStates(castResult.clientSends, caster->character->id, 0x50U) == 1U, "Magic admission should start retail's thaumaturgy chant (0x50)");
    BAHAMUT_REQUIRE(sawCastClear, "an effective Magic completion should clear both named cast properties");
    BAHAMUT_REQUIRE(CountPlayerChantStates(castCompleteTick.clientSends, caster->character->id, 0U) == 1U, "an effective Magic completion should end the player's chant animation");
    BAHAMUT_REQUIRE(commandResultRows == 1, "cast completion should ship exactly one CommandResultX01 row (one SendBattleActionResult)");
    BAHAMUT_REQUIRE(sawRecast, "cast completion should ship the commandDetailForSelf recast property for the pressed slot, not slot 0");
    BAHAMUT_REQUIRE(caster->character->parameters.mp == 174U, "Thunder (effective MP quote=26) should deduct MP once (200 -> 174)");
    BAHAMUT_REQUIRE(recastEdgeTick.Succeeded(), "Animating -> Recasting tick should succeed");
    BAHAMUT_REQUIRE((mobAfterRecastEdge != nullptr && mobAfterRecastEdge->hp == 900U), "the Animating -> Recasting edge must not re-apply Magic damage (double-resolve guard)");
    BAHAMUT_REQUIRE(caster->character->parameters.mp == 174U, "the Animating -> Recasting edge must not deduct MP a second time");
}

TEST_CASE("Magic cascade tick past animating still resolves", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime<ScriptedDamageMapLuaRuntime> primed(MakeCharacter());
    bahamut::map::MapRuntime&                     runtime = primed.runtime;

    constexpr std::uint32_t kMobActorId = 0x500;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001U;
    mob.isHostile                       = true;
    mob.hpMax                           = 1000;
    mob.hp                              = 1000;

    runtime.BattleCommands().Register(kThunderCommandId, MakeThunderSpec());

    bahamut::map::MapSession* caster    = runtime.Sessions().GetSession(0x100);
    caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.hp    = 100U;
    caster->character->parameters.hpMax = 100U;
    BAHAMUT_REQUIRE((caster->Hp() > 0U && !caster->IsKO()), "spell fixture caster must be alive");
    caster->character->parameters.mp    = 200U;
    caster->character->parameters.mpMax = 200U;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kThunderCommandId, kMobActorId, 0U);
    BAHAMUT_REQUIRE(castResult.Succeeded(), "precondition: Thunder cast should be accepted");

    bahamut::map::MapBattleCommandTickResult cascadeTick =
        runtime.TickBattleCommandsAt(0x100, 3600U);

    // The struck monster's combat entry carries its own X01 weapon flush.
    std::uint32_t commandResultRows = 0;
    for (const bahamut::protocol::SubPacket& packet : cascadeTick.clientSends)
    {
        if (packet.header.sourceId == caster->character->id &&
            HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01))
        {
            ++commandResultRows;
        }
    }

    const bahamut::map::MobState*                  mobAfter = runtime.Mobs().Get(kMobActorId);
    const bahamut::map::MapBattleCommandTickResult repeatedTick =
        runtime.TickBattleCommandsAt(0x100, 100000U);
    BAHAMUT_REQUIRE(cascadeTick.Succeeded(), "cascade tick should succeed");
    BAHAMUT_REQUIRE(HasPlayerCastStateValues(cascadeTick.clientSends, caster->character->id, 0U, 0U), "a large completion tick should clear the named cast properties");
    BAHAMUT_REQUIRE((repeatedTick.Succeeded() && repeatedTick.clientSends.empty()), "a repeated idle tick must not repeat cast clear or resolution");
    BAHAMUT_REQUIRE((mobAfter != nullptr && mobAfter->hp == 900U), "a Casting -> Recasting cascade tick must still apply Magic damage (1000 -> 900)");
    BAHAMUT_REQUIRE(commandResultRows == 1, "a cascade tick should ship exactly one CommandResultX01 row");
    BAHAMUT_REQUIRE(caster->character->parameters.mp == 174U, "a cascade tick should deduct MP exactly once (200 -> 174)");
}

TEST_CASE("Command refusals with no live target carry the client null handle", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;
    runtime.BattleCommands().Register(kThunderCommandId, MakeThunderSpec());

    static constexpr std::uint32_t kMobActorId = 0x500;
    bahamut::map::MobState&        mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                                = kMobActorId;
    mob.classId                                = 2201407;
    mob.zoneId                                 = 23001U;
    mob.isHostile                              = true;
    mob.hp = mob.hpMax = 1000;

    bahamut::map::MapSession* caster    = runtime.Sessions().GetSession(0x100);
    caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.mp    = 0U;
    caster->character->parameters.mpMax = 200U;
    // The no-target sentinel, a selection that no longer resolves, then a live one.
    const auto [selected, written] = GENERATE(table<std::uint32_t, std::uint32_t>(
        { { 0xC0000000U, 0xE0000000U }, { 0x4F0U, 0xE0000000U }, { kMobActorId, kMobActorId } }));
    caster->currentTarget          = selected;

    std::optional<bahamut::protocol::SubPacket> eventStart = BuildEventStartPacket(
        0x100, 0x100, bahamut::map::kStaticActorIdBase | kThunderCommandId, 0, 0, 0, "commandDefault", { 0x0F });
    REQUIRE(eventStart.has_value());
    const bahamut::map::MapRuntimeResult result = ProcessClientPacket(runtime, *eventStart);
    REQUIRE(result.Succeeded());

    std::size_t refusals = 0;
    for (const bahamut::protocol::SubPacket& packet : result.clientSends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01))
        {
            ++refusals;
            CHECK(ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultX01TargetIdOffset) == written);
        }
    }
    CHECK(refusals == 1U);
}

TEST_CASE("Hotbar magic event start refuses on insufficient MP", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint32_t kMobActorId = 0x500;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001U;
    mob.isHostile                       = true;
    mob.hpMax                           = 1000;
    mob.hp                              = 1000;

    runtime.BattleCommands().Register(kThunderCommandId, MakeThunderSpec());

    bahamut::map::MapSession* caster    = runtime.Sessions().GetSession(0x100);
    caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.mp    = 25U; // One below the effective level-17 quote of 26.
    caster->character->parameters.mpMax = 200U;
    caster->currentTarget               = kMobActorId;

    constexpr std::uint32_t kThunderOwnerActorId =
        bahamut::map::kStaticActorIdBase | kThunderCommandId;
    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x100, kThunderOwnerActorId, 0, 0, 0, "commandDefault", { 0x0F });
    BAHAMUT_REQUIRE(eventStart.has_value(), "insufficient-MP hotbar EventStart packet should build");

    bahamut::map::MapRuntimeResult result =
        ProcessClientPacket(runtime, *eventStart);

    bool sawEndEvent      = false;
    bool sawRefusalTextId = false;
    for (const bahamut::protocol::SubPacket& packet : result.clientSends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::EndEvent))
        {
            sawEndEvent = true;
        }
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
            ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == 32545U)
        {
            sawRefusalTextId = true;
        }
    }

    const bahamut::map::MobState* mobAfter = runtime.Mobs().Get(kMobActorId);

    BAHAMUT_REQUIRE(result.Succeeded(), "insufficient-MP hotbar EventStart should still process");
    BAHAMUT_REQUIRE(sawEndEvent, "insufficient-MP press should still close its event");
    BAHAMUT_REQUIRE(sawRefusalTextId, "insufficient-MP press should ship a refusal row with worldMasterTextId 32545");
    BAHAMUT_REQUIRE(caster->character->parameters.mp == 25U, "insufficient-MP press should deduct no MP");
    BAHAMUT_REQUIRE((mobAfter != nullptr && mobAfter->hp == 1000U), "insufficient-MP press should apply no damage to the mob");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Idle, "insufficient-MP press should never queue the command slot");
}

void TestRuntimeHotbarMagicEventStartCommandSlotBusyRefusal()
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint32_t kMobActorId = 0x500;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001U;
    mob.isHostile                       = true;
    mob.hpMax                           = 1000;
    mob.hp                              = 1000;

    runtime.BattleCommands().Register(kThunderCommandId, MakeThunderSpec());

    bahamut::map::MapSession* caster    = runtime.Sessions().GetSession(0x100);
    caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.hp    = 100U;
    caster->character->parameters.hpMax = 100U;
    caster->character->parameters.mp    = 200U;
    caster->character->parameters.mpMax = 200U;
    caster->currentTarget               = kMobActorId;

    constexpr std::uint32_t kThunderOwnerActorId =
        bahamut::map::kStaticActorIdBase | kThunderCommandId;
    std::optional<bahamut::protocol::SubPacket> firstPress =
        BuildEventStartPacket(0x100, 0x100, kThunderOwnerActorId, 0, 0, 0, "commandDefault", { 0x0F });
    std::optional<bahamut::protocol::SubPacket> secondPress =
        BuildEventStartPacket(0x100, 0x100, kThunderOwnerActorId, 0, 0, 0, "commandDefault", { 0x0F });
    BAHAMUT_REQUIRE((firstPress.has_value() && secondPress.has_value()), "busy-slot hotbar EventStart packets should build");

    bahamut::map::MapRuntimeResult firstResult = ProcessClientPacket(runtime, *firstPress);
    BAHAMUT_REQUIRE((firstResult.Succeeded() && caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting), "precondition: first Thunder press should enter Casting (Magic has a real cast bar)");

    bahamut::map::MapRuntimeResult secondResult = ProcessClientPacket(runtime, *secondPress);

    bool sawRefusalTextId = false;
    for (const bahamut::protocol::SubPacket& packet : secondResult.clientSends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
            ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == 32535U)
        {
            sawRefusalTextId = true;
        }
    }

    BAHAMUT_REQUIRE(secondResult.Succeeded(), "busy-slot second press should still process");
    BAHAMUT_REQUIRE(!HasPlayerCastStateValues(secondResult.clientSends, caster->character->id, 0U, 0U), "busy admission must not clear the first command's cast presentation");
    BAHAMUT_REQUIRE(CountPlayerChantStates(secondResult.clientSends, caster->character->id, 0U) == 0U, "busy admission must not end the first command's chant animation");
    BAHAMUT_REQUIRE(!sawRefusalTextId, "buffered input must not ship the busy refusal");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting, "buffered second press should not disturb the in-flight cast");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.HasPendingPlayerCommand(), "actual hotbar input should retain one pending command");
    BAHAMUT_REQUIRE(caster->character->parameters.mp == 200U, "buffered hotbar input must not charge either spell early");
}

TEST_CASE("Hotbar magic event start casts from passive", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint32_t kMobActorId = 0x500;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001U;
    mob.isHostile                       = true;
    mob.hpMax                           = 1000;
    mob.hp                              = 1000;

    runtime.BattleCommands().Register(kThunderCommandId, MakeThunderSpec());

    bahamut::map::MapSession* caster    = runtime.Sessions().GetSession(0x100);
    caster->character->parameters.mp    = 200U;
    caster->character->parameters.mpMax = 200U;
    caster->currentTarget               = kMobActorId;

    constexpr std::uint32_t kThunderOwnerActorId =
        bahamut::map::kStaticActorIdBase | kThunderCommandId;
    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x100, kThunderOwnerActorId, 0, 0, 0, "commandDefault", { 0x0F });
    BAHAMUT_REQUIRE(eventStart.has_value(), "passive hotbar EventStart packet should build");

    bahamut::map::MapRuntimeResult result =
        ProcessClientPacket(runtime, *eventStart);

    const bool sawSystemLine = bahamut::test::HasGameMessage(result.clientSends, 32503U);

    bool sawCastBegin    = false;
    bool sawExecutionRow = false;
    for (const bahamut::protocol::SubPacket& packet : result.clientSends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) ||
            HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX00) ||
            HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX10) ||
            HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX18))
        {
            const bool castBegin = HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
                                   ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultCommandIdOffset) == kThunderCommandId &&
                                   ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == 30128U &&
                                   ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultX01TargetIdOffset) == kMobActorId;
            sawCastBegin         = sawCastBegin || castBegin;
            sawExecutionRow      = sawExecutionRow || !castBegin;
        }
    }

    const bahamut::map::MobState* mobAfter = runtime.Mobs().Get(kMobActorId);

    BAHAMUT_REQUIRE(result.Succeeded(), "passive hotbar EventStart should process");
    BAHAMUT_REQUIRE(!sawSystemLine, "passive magic must not report NotActive");
    BAHAMUT_REQUIRE(sawCastBegin, "passive magic should publish the cast-begin row, not a completed action");
    BAHAMUT_REQUIRE(!sawExecutionRow, "the cast must not publish an execution result before completion");
    BAHAMUT_REQUIRE(HasPlayerCastStateStart(result.clientSends, caster->character->id, kThunderCommandId), "passive magic should publish its cast gauge");
    BAHAMUT_REQUIRE(caster->character->parameters.mp == 200U, "casting must not spend MP before completion");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting, "passive magic should enter Casting");
    BAHAMUT_REQUIRE(caster->character->actorState == bahamut::protocol::map::kSetActorStatePassive, "casting should leave the weapon sheathed");
    BAHAMUT_REQUIRE((mobAfter != nullptr && mobAfter->hp == 1000U), "casting should apply no damage before completion");
}

TEST_CASE("Casting a battle command rejects a target beyond range", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint32_t kMobActorId = 0x500;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001U;
    mob.isHostile                       = true;
    mob.hpMax                           = 1000;
    mob.hp                              = 1000;
    mob.position.x                      = 30.000; // beyond Thunder's range=20y (caster at origin)

    runtime.BattleCommands().Register(kThunderCommandId, MakeThunderSpec());

    bahamut::map::MapSession* caster    = runtime.Sessions().GetSession(0x100);
    caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.mp    = 200U;
    caster->character->parameters.mpMax = 200U;

    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kThunderCommandId, kMobActorId, 0U);

    const bahamut::map::BattleCommandState initialState =
        caster->activeBattleCommand.CurrentState();
    const std::uint16_t initialMp = caster->character->parameters.mp;
    const std::uint16_t initialTp = caster->character->parameters.tp;

    auto expectMissingTarget =
        [&runtime, caster, initialState, initialMp, initialTp](
            std::uint32_t targetActorId,
            const char*   targetDescription)
    {
        const bahamut::map::MapCastBattleCommandResult result =
            runtime.CastBattleCommand(0x100, kThunderCommandId, targetActorId, 0U);
        BAHAMUT_REQUIRE(!result.Succeeded(), targetDescription);
        BAHAMUT_REQUIRE(result.error == bahamut::map::MapCastBattleCommandError::MissingTarget, "an invalid offensive target should return MissingTarget");
        BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == initialState, "an invalid offensive target should not queue the command");
        BAHAMUT_REQUIRE((caster->character->parameters.mp == initialMp && caster->character->parameters.tp == initialTp), "an invalid offensive target should not change resources");
    };

    constexpr std::uint32_t kDeadTargetActorId           = 0x501;
    constexpr std::uint32_t kFriendlyTargetActorId       = 0x502;
    constexpr std::uint32_t kDifferentZoneTargetActorId  = 0x503;
    constexpr std::uint32_t kForeignContentTargetActorId = 0x504;

    bahamut::map::MobState& deadTarget =
        runtime.Mobs().GetOrCreate(kDeadTargetActorId);
    deadTarget.actorId   = kDeadTargetActorId;
    deadTarget.zoneId    = caster->zoneId;
    deadTarget.isHostile = true;
    deadTarget.hpMax     = 1000U;
    deadTarget.hp        = 0U;
    deadTarget.position  = caster->character->position;

    bahamut::map::MobState& friendlyTarget =
        runtime.Mobs().GetOrCreate(kFriendlyTargetActorId);
    friendlyTarget.actorId   = kFriendlyTargetActorId;
    friendlyTarget.zoneId    = caster->zoneId;
    friendlyTarget.isHostile = false;
    friendlyTarget.hpMax     = 1000U;
    friendlyTarget.hp        = 1000U;
    friendlyTarget.position  = caster->character->position;

    bahamut::map::MobState& differentZoneTarget =
        runtime.Mobs().GetOrCreate(kDifferentZoneTargetActorId);
    differentZoneTarget.actorId   = kDifferentZoneTargetActorId;
    differentZoneTarget.zoneId    = caster->zoneId + 1U;
    differentZoneTarget.isHostile = true;
    differentZoneTarget.hpMax     = 1000U;
    differentZoneTarget.hp        = 1000U;
    differentZoneTarget.position  = caster->character->position;

    bahamut::map::MobState& foreignContentTarget =
        runtime.Mobs().GetOrCreate(kForeignContentTargetActorId);
    foreignContentTarget.actorId             = kForeignContentTargetActorId;
    foreignContentTarget.zoneId              = caster->zoneId;
    foreignContentTarget.owningSessionId     = 0x200U;
    foreignContentTarget.owningContentAreaId = 1U;
    foreignContentTarget.isHostile           = true;
    foreignContentTarget.hpMax               = 1000U;
    foreignContentTarget.hp                  = 1000U;
    foreignContentTarget.position            = caster->character->position;

    BAHAMUT_REQUIRE(!castResult.Succeeded(), "CastBattleCommand should reject a target beyond Thunder's range");
    BAHAMUT_REQUIRE(castResult.error == bahamut::map::MapCastBattleCommandError::TargetTooFar, "error should be TargetTooFar");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Idle, "an out-of-range cast must not queue the command slot");
    expectMissingTarget(0x600U, "a nonexistent offensive target should be rejected");
    expectMissingTarget(kDeadTargetActorId, "a defeated offensive target should be rejected");
    expectMissingTarget(kFriendlyTargetActorId, "a friendly offensive target should be rejected");
    expectMissingTarget(kDifferentZoneTargetActorId, "an offensive target in another zone should be rejected");
    expectMissingTarget(kForeignContentTargetActorId, "a foreign content-owned offensive target should be rejected");
}

TEST_CASE("A friendly command on an enemy falls back to the caster", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint32_t kMobActorId = 0x500;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001U;
    mob.isHostile                       = true;
    mob.hpMax                           = 1000;
    mob.hp                              = 1000;
    mob.position.x                      = 5.0;

    // Cure: self or a party member.
    constexpr std::uint16_t         kCureId = 27346U;
    bahamut::map::BattleCommandSpec cure;
    cure.commandType = bahamut::map::BattleCommandType::Magic;
    cure.scriptName  = "actions/spells/cure";
    cure.mainTarget  = 53U;
    cure.validTarget = 0x4009U;
    cure.range       = 20U;
    cure.rangeHeight = 10U;
    cure.castType    = 3U;
    runtime.BattleCommands().Register(kCureId, cure);

    // Cover: a party member other than the caster.
    constexpr std::uint16_t         kCoverId = 27146U;
    bahamut::map::BattleCommandSpec cover;
    cover.commandType = bahamut::map::BattleCommandType::Ability;
    cover.scriptName  = "actions/abilities/cover";
    cover.mainTarget  = 60U;
    cover.validTarget = 0x401CU;
    cover.range       = 20U;
    cover.rangeHeight = 10U;
    runtime.BattleCommands().Register(kCoverId, cover);

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    // Cover is a Paladin job action: it must be acquired and match the job to reach target policy.
    caster->character->currentJob       = bahamut::ClassId::Pld;
    caster->character->acquiredCommands = { kCoverId };
    // A caster at zero HP counts as dead, and a dead caster cannot stand in as the target.
    caster->character->parameters.hp = 100U;

    const auto refused = runtime.CastBattleCommand(0x100, kCoverId, kMobActorId, 0U);
    BAHAMUT_REQUIRE(refused.error == bahamut::map::MapCastBattleCommandError::MissingTarget, "a command the caster may not take stays refused on an enemy");

    const auto cast = runtime.CastBattleCommand(0x100, kCureId, kMobActorId, 0U);
    BAHAMUT_REQUIRE(cast.Succeeded(), "a friendly spell locked onto an enemy should still cast");
    BAHAMUT_REQUIRE(cast.targetActorId == caster->character->id, "the spell lands on the caster, as the sub-target cursor would");
}

TEST_CASE("Hotbar commandDefault still routes a registered static actor", "[map][map-runtime-battle-command]")
{
    bahamut::test::TestChar    characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry     = MakeZoneRegistry();
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.eventHookExecuted = true;

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    PrimeLoggedInRuntime(runtime);

    const std::uint32_t commandActorId =
        bahamut::map::kStaticActorIdBase | 0x00005209U;
    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x100, commandActorId, 0, 0, 0, "commandDefault", { 0x0F });
    BAHAMUT_REQUIRE(eventStart.has_value(), "registered static actor commandDefault packet should build");

    bahamut::map::MapRuntimeResult result =
        ProcessClientPacket(runtime, *eventStart);

    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(result.Succeeded(), "registered static actor commandDefault should process");
    BAHAMUT_REQUIRE(luaRuntime.eventHookCalls.size() == 1, "an unseeded command-band owner should still dispatch via CallEventStartedHook");
    BAHAMUT_REQUIRE(luaRuntime.eventHookCalls[0].eventOwner == commandActorId, "the Lua dispatch should see the real (unmasked) owner actor id");
    BAHAMUT_REQUIRE((session != nullptr && session->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Idle), "a non-seeded command-band press must not enter the battle-command state machine");
}

TEST_CASE("A recast refusal sends the recast text", "[map][recast][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(0x500U);
    mob.actorId                 = 0x500U;
    mob.zoneId                  = 23001U;
    mob.isHostile               = true;
    mob.hp = mob.hpMax = 1000U;
    REQUIRE(runtime.BattleCommands().Register(kThunderCommandId, MakeThunderSpec()));

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.hp = caster->character->parameters.hpMax = 100U;
    caster->character->parameters.mp = caster->character->parameters.mpMax = 200U;
    caster->currentTarget                                                  = 0x500U;
    caster->battleCommandReadyAt[kThunderCommandId]                        = std::numeric_limits<std::uint64_t>::max();

    const auto press = BuildEventStartPacket(0x100, 0x100, bahamut::map::kStaticActorIdBase | kThunderCommandId, 0, 0, 0, "commandDefault", { 0x0F });
    REQUIRE(press.has_value());
    const auto result = ProcessClientPacket(runtime, *press);
    CHECK(std::any_of(result.clientSends.begin(), result.clientSends.end(), [](const auto& packet)
                      {
                          return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
                                 ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == 32544U;
                      }));
}

TEST_CASE("A spell with zero catalog recast is ready again at once", "[map][recast][map-runtime-battle-command]")
{
    PrimedMapRuntime<FakeMapLuaRuntime> primed(MakeCharacter());
    bahamut::map::MapRuntime&           runtime = primed.runtime;

    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(0x500U);
    mob.actorId                 = 0x500U;
    mob.zoneId                  = 23001U;
    mob.isHostile               = true;
    mob.hp = mob.hpMax = 1000U;
    auto spec          = MakeThunderSpec();
    spec.recastSeconds = 0U;
    REQUIRE(runtime.BattleCommands().Register(kThunderCommandId, spec));

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.hp = caster->character->parameters.hpMax = 100U;
    caster->character->parameters.mp = caster->character->parameters.mpMax = 200U;

    REQUIRE(runtime.CastBattleCommand(0x100, kThunderCommandId, 0x500U, 1000U).Succeeded());
    REQUIRE(runtime.TickBattleCommandsAt(0x100, 10000U).Succeeded());
    REQUIRE(caster->battleCommandReadyAt.contains(kThunderCommandId));
    CHECK(caster->battleCommandReadyAt.at(kThunderCommandId) <=
          static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::system_clock::now().time_since_epoch())
                                         .count()));
}

TEST_CASE("Battle command recast is per command", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    // Zero-cost weapon skills use the 1000 TP cast-gate stub.
    caster->character->parameters.tp = 3000;

    const std::uint32_t     targetActorId = bahamut::map::MakeNpcActorId(23001, 31);
    bahamut::map::MobState& target        = runtime.Mobs().GetOrCreate(targetActorId);
    target.actorId                        = targetActorId;
    target.zoneId                         = 23001U;
    target.isHostile                      = true;
    target.hp                             = 100;
    target.hpMax                          = 100;

    constexpr std::uint16_t kCommandA = 27150U;
    constexpr std::uint16_t kCommandB = 27158U;
    runtime.BattleCommands().Register(
        kCommandA,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::WeaponSkill,
            "actions/weaponskills/fast_blade" });
    runtime.BattleCommands().Register(
        kCommandB,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::WeaponSkill,
            "actions/weaponskills/phalanx" });

    // A per-command recast must not block another command.
    caster->battleCommandReadyAt[kCommandA] = 10000U;

    bahamut::map::MapCastBattleCommandResult refused =
        runtime.CastBattleCommand(0x100, kCommandA, targetActorId, 1000U);
    bahamut::map::MapCastBattleCommandResult accepted =
        runtime.CastBattleCommand(0x100, kCommandB, targetActorId, 1000U);

    BAHAMUT_REQUIRE(refused.error == bahamut::map::MapCastBattleCommandError::RecastNotReady, "a command inside its own recast must refuse");
    BAHAMUT_REQUIRE(accepted.Succeeded(), "a different command must cast while the first cools down");
}

TEST_CASE("Casting Raise revives a KO target", "[map][map-runtime-battle-command]")
{
    const auto raiseClock = []()
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::system_clock::now().time_since_epoch())
                                              .count());
    };
    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(
        bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime          zeroEffectRuntime;
    zeroEffectRuntime.raiseOfferSuppressesPenalty = [](const bahamut::map::BattleCommandDispatchStats&)
    {
        return false;
    };
    bahamut::map::SeededMapRuntime runtime(zoneRegistry, zeroEffectRuntime);

    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characterFixtures, runtime, 0x200);

    bahamut::map::MapSession* target    = runtime.Sessions().GetSession(0x200);
    target->character->parameters.hp    = 5;
    target->character->parameters.hpMax = 100;
    target->character->actorState =
        bahamut::protocol::map::kSetActorStatePassive;
    static_cast<void>(runtime.DamagePlayer(0x200, 0x300, 999, 1000));
    BAHAMUT_REQUIRE(target->playerState == bahamut::map::PlayerLifeState::KO, "precondition: DamagePlayer should land KO on target");

    bahamut::map::MapSession* caster    = runtime.Sessions().GetSession(0x100);
    caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.hp    = 100U;
    caster->character->parameters.hpMax = 100U;
    BAHAMUT_REQUIRE((caster->Hp() > 0U && !caster->IsKO()), "spell fixture caster must be alive");

    constexpr std::uint16_t kRaiseCommandId = 27349U;
    runtime.BattleCommands().Register(
        kRaiseCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Magic,
            "actions/spells/raise" });
    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kRaiseCommandId, 0x200, 0U);
    BAHAMUT_REQUIRE(castResult.Succeeded(), "CastBattleCommand should accept raise on KO'd target");

    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting, "caster should transition to Casting state after CastBattleCommand");

    constexpr std::uint64_t                  kCastResolveMs = 2600U;
    const auto                               beforeRaise    = raiseClock();
    bahamut::map::MapBattleCommandTickResult tickResult =
        runtime.TickBattleCommandsAt(0x100, kCastResolveMs);

    BAHAMUT_REQUIRE((target->IsKO() && target->pendingRaiseOffer.has_value() && target->raiseCommandLockUntilMs == 0U), "Raise should publish an offer without reviving or starting the lock");
    const auto accepted = runtime.ResolveConfirmationOffer(0x200U, false, target->pendingRaiseOffer->variation, 1U);

    BAHAMUT_REQUIRE((tickResult.Succeeded() && accepted.error == bahamut::map::MapRuntimeError::None), "TickBattleCommandsAt should drive the cast through resolve");
    BAHAMUT_REQUIRE(target->playerState == bahamut::map::PlayerLifeState::Normal, "target should be revived to Normal life state");
    BAHAMUT_REQUIRE(target->character->parameters.hp == 100, "target HP should be restored to hpMax");
    BAHAMUT_REQUIRE(target->deathTimerMs == 0U, "target death timer should be cleared");
    BAHAMUT_REQUIRE((target->raiseCommandLockUntilMs >= beforeRaise + 7000U && target->raiseCommandLockUntilMs <= raiseClock() + 7000U), "in-place Raise must start the command lock");
    BAHAMUT_REQUIRE(caster->activeBattleCommand.CurrentState() != bahamut::map::BattleCommandState::Casting, "caster should transition out of Casting once the cast resolves");
}

TEST_CASE("Ticking battle commands delivers self and cross-session sends", "[map][map-runtime-battle-command]")
{
    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(
        bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime          zeroEffectRuntime;
    zeroEffectRuntime.raiseOfferSuppressesPenalty = [](const bahamut::map::BattleCommandDispatchStats&)
    {
        return false;
    };
    bahamut::map::SeededMapRuntime runtime(zoneRegistry, zeroEffectRuntime);

    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characterFixtures, runtime, 0x200);

    bahamut::map::MapSession* target    = runtime.Sessions().GetSession(0x200);
    target->character->parameters.hp    = 5;
    target->character->parameters.hpMax = 100;
    target->character->actorState =
        bahamut::protocol::map::kSetActorStatePassive;
    static_cast<void>(runtime.DamagePlayer(0x200, 0x300, 999, 1000));
    BAHAMUT_REQUIRE(target->playerState == bahamut::map::PlayerLifeState::KO, "precondition: target should be KO before raise");

    bahamut::map::MapSession* caster    = runtime.Sessions().GetSession(0x100);
    caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.hp    = 100U;
    caster->character->parameters.hpMax = 100U;
    BAHAMUT_REQUIRE((caster->Hp() > 0U && !caster->IsKO()), "spell fixture caster must be alive");

    constexpr std::uint16_t kRaiseCommandId = 27349U;
    runtime.BattleCommands().Register(
        kRaiseCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Magic,
            "actions/spells/raise" });
    BAHAMUT_REQUIRE(runtime.CastBattleCommand(0x100, kRaiseCommandId, 0x200, 0U).Succeeded(), "precondition: raise cast should be accepted");

    constexpr std::uint64_t kCastResolveMs = 2600U;
    runtime.TickBattleCommands(kCastResolveMs);

    BAHAMUT_REQUIRE((target->IsKO() && target->pendingRaiseOffer.has_value()), "precondition: Raise should offer revival to the target");

    std::vector<bahamut::protocol::SubPacket> casterSends =
        runtime.DrainPendingSessionSends(0x100);
    std::vector<bahamut::protocol::SubPacket> targetSends =
        runtime.DrainPendingSessionSends(0x200);

    bool casterHasFeedback = false;
    bool casterHasRevive   = false;
    for (const bahamut::protocol::SubPacket& packet : casterSends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX00))
        {
            casterHasFeedback = true;
        }
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorState))
        {
            casterHasRevive = true;
        }
    }

    bool targetHasOffer = false;
    for (const bahamut::protocol::SubPacket& packet : targetSends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty))
        {
            targetHasOffer = true;
            break;
        }
    }

    BAHAMUT_REQUIRE(casterHasFeedback, "caster queue should carry the self-targeted cast feedback");
    BAHAMUT_REQUIRE(targetHasOffer, "target queue should carry the cross-session confirmation work");
    BAHAMUT_REQUIRE(!casterHasRevive, "revive sends must not leak into the caster queue");
}

TEST_CASE("Casting a battle command rejects a KO caster", "[map][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::map::MapSession* caster    = runtime.Sessions().GetSession(0x100);
    caster->character->parameters.hp    = 5;
    caster->character->parameters.hpMax = 100;
    caster->character->actorState =
        bahamut::protocol::map::kSetActorStatePassive;
    static_cast<void>(runtime.DamagePlayer(0x100, 0x300, 999, 1000));

    constexpr std::uint16_t                  kRaiseCommandId = 27349U;
    bahamut::map::MapCastBattleCommandResult castResult =
        runtime.CastBattleCommand(0x100, kRaiseCommandId, 0x999, 0U);

    BAHAMUT_REQUIRE(!castResult.Succeeded(), "CastBattleCommand should reject a KO'd caster");
    BAHAMUT_REQUIRE(castResult.error == bahamut::map::MapCastBattleCommandError::CasterIsKO, "error should be CasterIsKO");
}

TEST_CASE("Casting a battle command rejects a busy command slot", "[map][map-runtime-battle-command]")
{
    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(
        bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characterFixtures, runtime, 0x200);

    bahamut::map::MapSession* target    = runtime.Sessions().GetSession(0x200);
    target->character->parameters.hp    = 5;
    target->character->parameters.hpMax = 100;
    target->character->actorState =
        bahamut::protocol::map::kSetActorStatePassive;
    static_cast<void>(runtime.DamagePlayer(0x200, 0x300, 999, 1000));

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;

    constexpr std::uint16_t kRaiseCommandId = 27349U;
    runtime.BattleCommands().Register(
        kRaiseCommandId,
        bahamut::map::BattleCommandSpec{
            bahamut::map::BattleCommandType::Magic,
            "actions/spells/raise" });
    bahamut::map::MapCastBattleCommandResult firstCast =
        runtime.CastBattleCommand(0x100, kRaiseCommandId, 0x200, 0U);
    bahamut::map::MapCastBattleCommandResult secondCast =
        runtime.CastBattleCommand(0x100, kRaiseCommandId, 0x200, 100U);

    BAHAMUT_REQUIRE(firstCast.Succeeded(), "first cast should be accepted");
    BAHAMUT_REQUIRE(!secondCast.Succeeded(), "second concurrent cast should be rejected");
    BAHAMUT_REQUIRE(secondCast.error == bahamut::map::MapCastBattleCommandError::CommandSlotBusy, "error should be CommandSlotBusy");
    BAHAMUT_REQUIRE(!HasPlayerCastStateValues(secondCast.clientSends, caster->character->id, 0U, 0U), "a busy refusal must preserve the active command's cast presentation");
}

namespace
{

bahamut::map::CharacterCore MakeManualShotCharacter()
{
    using namespace bahamut::map;
    CharacterCore character         = MakeCharacter();
    character.itemPackages[0].items = {
        { 9100, 4070001, 1, 1, std::nullopt, std::nullopt },
        { 9101, 3920016, 17, 1, std::nullopt, std::nullopt },
        { 9102, 3920016, 29, 1, std::nullopt, std::nullopt }
    };
    character.activeEquipment.entries = { { 0, 9100, 4070001, 0 }, { 5, 9101, 3920016, 1 } };
    return character;
}

class ManualShotTestRuntime final : public bahamut::map::IMapLuaRuntime
{
public:
    FakeMapLuaRuntime     metadata;
    std::function<void()> duringFire;
    std::size_t           calls = 0;
    bool                  miss  = false;
    bool                  fail  = false;
    // The dispatch stats of each command that reached Lua.
    std::vector<bahamut::map::BattleCommandDispatchStats> dispatched;

    ManualShotTestRuntime()
    {
        for (const auto& [itemId, equipPoint] :
             { std::pair{ 4070001U, 36 }, std::pair{ 3920016U, 6 } })
        {
            bahamut::map::MapLuaItemEntry item;
            item.itemId         = itemId;
            item.mainSkill      = static_cast<std::uint8_t>(bahamut::ClassId::Arc);
            item.equipPoint     = equipPoint;
            item.equipmentLevel = 1;
            item.compatibility  = 2133;
            item.isEquipment    = true;
            item.maxStack       = equipPoint == 6 ? 999 : 1;
            if (equipPoint == 36)
            {
                item.weaponDamagePower      = 46;
                item.damageIntervalMs       = 3000;
                item.ammoVirtualDamagePower = 23;
            }
            metadata.itemDataEntries.push_back(item);
        }
    }

    std::optional<bahamut::map::PlayerEquipmentBonuses> CalculateEquipmentBonuses(
        const bahamut::map::CharacterCore&) override
    {
        return bahamut::map::PlayerEquipmentBonuses{};
    }

    std::optional<bahamut::map::MapLuaItemEntry> FindItemData(std::uint32_t itemId) const override
    {
        return metadata.FindItemData(itemId);
    }

    bahamut::map::MapLuaRuntimeStatus CallPlayerHook(
        bahamut::map::MapLuaHookKind hook, bahamut::map::MapSession& session, std::uint32_t zoneId, std::string_view zoneName) override
    {
        return metadata.CallPlayerHook(hook, session, zoneId, zoneName);
    }

    bahamut::map::MapLuaRuntimeStatus FireBattleCommand(
        const bahamut::map::MapSession& session, std::uint32_t zoneId, std::string_view, const bahamut::map::BattleCommandRequest& request, const bahamut::map::BattleCommandDispatchStats& stats) override
    {
        ++calls;
        dispatched.push_back(stats);
        if (duringFire)
        {
            duringFire();
        }
        bahamut::map::MapLuaRuntimeStatus status;
        status.hook        = bahamut::map::MapLuaHookKind::BattleCommand;
        status.sessionId   = session.sessionId;
        status.characterId = session.ActorId();
        status.zoneId      = zoneId;
        status.executed    = true;
        if (fail)
        {
            status.error = bahamut::map::MapLuaRuntimeError::HookFailed;
            return status;
        }
        bahamut::map::MapLuaRuntimeAction row;
        row.kind          = bahamut::map::MapLuaRuntimeActionKind::PushActionResult;
        row.targetActorId = request.targetActorId;
        row.actionAmount  = miss ? 0 : 75;
        status.runtimeActions.push_back(row);
        return status;
    }
};

// Records the native combo flag of each dispatched weaponskill and pushes one
// result row per entry of amounts (a zero amount is a miss).
class ComboTestRuntime final : public bahamut::map::IMapLuaRuntime
{
public:
    FakeMapLuaRuntime                                     metadata;
    std::vector<bool>                                     combos;
    std::vector<std::uint16_t>                            amounts{ 10U };
    std::vector<bahamut::map::BattleCommandDispatchStats> dispatched;
    std::vector<bahamut::map::BattleCommandRequest>       mobRequests;
    // A nonzero ID makes every swing park instead of finishing; the failure flag errors it.
    std::uint64_t              parkedCoroutineId = 0U;
    bool                       failSwings        = false;
    std::vector<std::uint64_t> releasedCoroutines;

    void ReleaseCoroutine(std::uint64_t coroutineId) override
    {
        releasedCoroutines.push_back(coroutineId);
    }

    // A shielded mob in the combo fixtures needs the production Stoneskin hook.
    [[nodiscard]] bahamut::map::DamageTakenOutcome RunDamageTakenHook(
        std::uint32_t                       fullStatusId,
        const bahamut::map::StatusEffect&   effect,
        const bahamut::map::DamageTakenHit& hit) override
    {
        return metadata.RunDamageTakenHook(fullStatusId, effect, hit);
    }

    [[nodiscard]] bahamut::map::MobModifierOutcome RunMobModifierHook(
        std::uint32_t                     fullStatusId,
        const bahamut::map::MobState&     mob,
        const bahamut::map::StatusEffect& effect,
        bool                              gain) override
    {
        return metadata.RunMobModifierHook(fullStatusId, mob, effect, gain);
    }

    std::optional<bahamut::map::PlayerEquipmentBonuses> CalculateEquipmentBonuses(
        const bahamut::map::CharacterCore&) override
    {
        return bahamut::map::PlayerEquipmentBonuses{};
    }

    std::optional<bahamut::map::MapLuaItemEntry> FindItemData(std::uint32_t itemId) const override
    {
        return metadata.FindItemData(itemId);
    }

    bahamut::map::MapLuaRuntimeStatus CallPlayerHook(
        bahamut::map::MapLuaHookKind hook, bahamut::map::MapSession& session, std::uint32_t zoneId, std::string_view zoneName) override
    {
        return metadata.CallPlayerHook(hook, session, zoneId, zoneName);
    }

    bahamut::map::MapLuaRuntimeStatus FireBattleCommand(
        const bahamut::map::MapSession& session, std::uint32_t zoneId, std::string_view, const bahamut::map::BattleCommandRequest& request, const bahamut::map::BattleCommandDispatchStats& stats) override
    {
        combos.push_back(stats.isCombo);
        dispatched.push_back(stats);
        bahamut::map::MapLuaRuntimeStatus status;
        status.hook        = bahamut::map::MapLuaHookKind::BattleCommand;
        status.sessionId   = session.sessionId;
        status.characterId = session.ActorId();
        status.zoneId      = zoneId;
        status.executed    = true;
        if (failSwings)
        {
            status.error = bahamut::map::MapLuaRuntimeError::HookFailed;
        }
        status.eventCoroutineId = parkedCoroutineId;
        for (const std::uint16_t amount : amounts)
        {
            bahamut::map::MapLuaRuntimeAction row;
            row.kind          = bahamut::map::MapLuaRuntimeActionKind::PushActionResult;
            row.targetActorId = request.targetActorId;
            row.actionAmount  = amount;
            status.runtimeActions.push_back(row);
        }
        return status;
    }

    bahamut::map::MapLuaRuntimeStatus FireMobBattleCommand(
        const bahamut::map::MobState&, std::uint32_t, std::string_view, const bahamut::map::BattleCommandRequest& request, const bahamut::map::BattleCommandDispatchStats&) override
    {
        mobRequests.push_back(request);
        bahamut::map::MapLuaRuntimeStatus status;
        status.executed = true;
        return status;
    }
};

void SetUpManualShot(bahamut::map::MapRuntime& runtime, std::uint16_t commandId, std::uint32_t aoeRange = 0U)
{
    using namespace bahamut::map;
    MapSession* session                      = runtime.Sessions().GetSession(0x100);
    session->character->parameters.mainSkill = bahamut::ClassId::Arc;
    session->character->currentJob           = bahamut::kNoClassId;
    session->character->actorState           = bahamut::protocol::map::kSetActorStateActive;
    session->character->parameters.tp        = 1500;
    session->character->parameters.hp        = 100;
    session->character->parameters.hpMax     = 100;
    for (CharacterItemPackage& package : session->character->itemPackages)
    {
        if (package.packageId == kCharacterItemPackageNormal)
        {
            package.items = { { 9100, 4070001, 1, 1, std::nullopt, std::nullopt }, { 9101, 3920016, 17, 1, std::nullopt, std::nullopt }, { 9102, 3920016, 29, 1, std::nullopt, std::nullopt } };
        }
    }
    session->character->activeEquipment.entries = {
        { 0, 9100, 4070001, 0 }, { 5, 9101, 3920016, 99 }
    };
    BattleCommandSpec spec;
    spec.commandType   = commandId == 27228 ? BattleCommandType::WeaponSkill : BattleCommandType::Ability;
    spec.scriptName    = "manual-shot-fixture";
    spec.tpCost        = commandId == 27228 ? 1000 : 0;
    spec.range         = 20;
    spec.rangeHeight   = 10;
    spec.recastSeconds = 5;
    spec.aoeType       = aoeRange != 0U ? 1U : 0U;
    spec.aoeRange      = aoeRange;
    REQUIRE(runtime.BattleCommands().Register(commandId, spec));
    MobState& target = runtime.Mobs().GetOrCreate(0x200);
    target.actorId   = 0x200;
    target.classId   = 2201407;
    target.zoneId    = session->zoneId;
    target.isHostile = true;
    target.hpMax     = 1000;
    target.hp        = 1000;
    target.position  = session->character->position;
}

} // namespace

TEST_CASE("Combo window spans 12 seconds and shows the combo status", "[map][battle][combo][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kOpenerId   = 27190U;
    constexpr std::uint16_t kFollowerId = 27191U;
    const EffectId          comboEffect = ToEffectId(223205U - kCharacterStatusEffectIdBase);
    for (const std::uint64_t gapMs : { std::uint64_t{ 11900 }, std::uint64_t{ 12100 } })
    {
        INFO("gap " << gapMs << " ms");
        PrimedMapRuntime<ComboTestRuntime> primed(MakeCharacter());
        auto& [character, zones, lua, runtime] = primed;
        MapSession* session                    = runtime.Sessions().GetSession(0x100);
        session->character->actorState         = bahamut::protocol::map::kSetActorStateActive;
        session->character->parameters.hp      = 100;
        session->character->parameters.hpMax   = 100;
        session->character->parameters.tp      = 3000;
        for (const auto [commandId, step, followUp] :
             { std::tuple{ kOpenerId, 1U, kFollowerId }, std::tuple{ kFollowerId, 2U, std::uint16_t{ 0 } } })
        {
            BattleCommandSpec spec;
            spec.commandType = BattleCommandType::WeaponSkill;
            spec.scriptName  = "combo-fixture";
            spec.range       = 20;
            spec.rangeHeight = 10;
            spec.comboStep   = static_cast<std::uint8_t>(step);
            spec.comboId1    = followUp;
            REQUIRE(runtime.BattleCommands().Register(commandId, spec));
        }
        MobState& target = runtime.Mobs().GetOrCreate(0x200);
        target.actorId   = 0x200;
        target.classId   = 2201407;
        target.zoneId    = session->zoneId;
        target.isHostile = true;
        target.hpMax     = 1000;
        target.hp        = 1000;
        target.position  = session->character->position;

        const MapCastBattleCommandResult opened = runtime.CastBattleCommand(0x100, kOpenerId, 0x200, 1000);
        INFO("cast error " << ToString(opened.error));
        REQUIRE(opened.Succeeded());
        REQUIRE(runtime.TickBattleCommandsAt(0x100, 4000).Succeeded());
        REQUIRE(lua.combos.size() == 1U);
        const StatusEffect* combo = session->statusEffects.Get(comboEffect);
        REQUIRE(combo != nullptr);
        CHECK(combo->durationMs == 12000U);

        // The window reads wall-clock time; age the opener by the gap.
        session->lastBattleCommandAtMs -= gapMs;
        REQUIRE(runtime.CastBattleCommand(0x100, kFollowerId, 0x200, 10000).Succeeded());
        REQUIRE(runtime.TickBattleCommandsAt(0x100, 14000).Succeeded());
        REQUIRE(lua.combos.size() == 2U);
        CHECK_FALSE(lua.combos[0]);
        CHECK(lua.combos[1] == (gapMs < 12000U));
        // A step without a follow-up ends the combo.
        CHECK_FALSE(session->statusEffects.Has(comboEffect));
    }
}

TEST_CASE("Player weaponskills dispatch catalog positionals as wire bits", "[map][battle][positional][map-runtime-battle-command]")
{
    using namespace bahamut::map;

    // Catalog bits: Front 1, Rear 2, Flank 4. Lua reads wire bits: Front 1,
    // Right 2, Rear 4, Left 8. The attacker stands around a target at the
    // origin facing +z, and turns to face it.
    struct Side
    {
        CharacterPosition position;
        std::uint8_t      wire;
    };

    const std::array<Side, 4> sides{ {
        { { 0.0, 0.0, 2.0, std::numbers::pi }, 1U },
        { { 2.0, 0.0, 0.0, -std::numbers::pi / 2.0 }, 2U },
        { { 0.0, 0.0, -2.0, 0.0 }, 4U },
        { { -2.0, 0.0, 0.0, std::numbers::pi / 2.0 }, 8U },
    } };

    struct Bonus
    {
        std::uint8_t catalog;
        std::uint8_t sidesMask;
    };

    for (const Bonus bonus : { Bonus{ 1U, 1U }, Bonus{ 2U, 4U }, Bonus{ 4U, 2U | 8U } })
    {
        for (const Side& side : sides)
        {
            INFO("catalog " << static_cast<int>(bonus.catalog) << " from wire side " << static_cast<int>(side.wire));
            PrimedMapRuntime<ComboTestRuntime> primed(MakeCharacter());
            auto& [character, zones, lua, runtime] = primed;
            MapSession* session                    = runtime.Sessions().GetSession(0x100);
            session->character->actorState         = bahamut::protocol::map::kSetActorStateActive;
            session->character->parameters.hp      = 100;
            session->character->parameters.hpMax   = 100;
            session->character->parameters.tp      = 3000;
            session->character->position           = side.position;
            BattleCommandSpec spec;
            spec.commandType   = BattleCommandType::WeaponSkill;
            spec.scriptName    = "positional-fixture";
            spec.range         = 20;
            spec.rangeHeight   = 10;
            spec.positionBonus = bonus.catalog;
            REQUIRE(runtime.BattleCommands().Register(27190U, spec));
            MobState& target = runtime.Mobs().GetOrCreate(0x200);
            target.actorId   = 0x200;
            target.classId   = 2201407;
            target.zoneId    = session->zoneId;
            target.isHostile = true;
            target.hpMax     = 1000;
            target.hp        = 1000;
            target.position  = { 0.0, 0.0, 0.0, 0.0 };

            REQUIRE(runtime.CastBattleCommand(0x100, 27190U, 0x200, 1000).Succeeded());
            REQUIRE(runtime.TickBattleCommandsAt(0x100, 4000).Succeeded());
            REQUIRE(lua.dispatched.size() == 1U);
            const BattleCommandDispatchStats& stats = lua.dispatched.front();
            CHECK(stats.hitDirection == side.wire);
            const bool fires = (stats.skillPositionBonus & stats.hitDirection) != 0U;
            CHECK(fires == ((bonus.sidesMask & side.wire) != 0U));
        }
    }
}

TEST_CASE("Manual shots require linked arrows and preserve existing costs", "[map][battle][ammo][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const std::uint16_t commandId : { std::uint16_t{ 27259 }, std::uint16_t{ 27228 } })
    {
        for (const bool miss : { false, true })
        {
            bahamut::test::TestChar character = bahamut::test::TestChar::Create(MakeManualShotCharacter());
            ZoneRegistry            zones     = MakeZoneRegistry();
            ManualShotTestRuntime   lua;
            lua.miss = miss;
            SeededMapRuntime runtime(zones, lua);
            PrimeLoggedInRuntime(runtime);
            SetUpManualShot(runtime, commandId);
            MapSession* session = runtime.Sessions().GetSession(0x100);
            const auto  pack    = session->character->activeEquipment.entries.back();
            session->character->activeEquipment.entries.pop_back();
            CHECK_FALSE(runtime.CastBattleCommand(0x100, commandId, 0x200, 1000).Succeeded());
            CHECK(session->activeBattleCommand.CurrentState() == BattleCommandState::Idle);
            CHECK(session->battleCommandReadyAt.empty());
            CHECK(session->character->parameters.tp == 1500);
            CHECK(lua.calls == 0U);
            session->character->activeEquipment.entries.push_back(pack);
            REQUIRE(runtime.CastBattleCommand(0x100, commandId, 0x200, 1000).Succeeded());
            const BattleCommandRequest admitted = session->activeBattleCommand.CurrentRequest();
            REQUIRE(admitted.manualShotEquipment.has_value());
            REQUIRE(admitted.validCasterHandle.has_value());
            REQUIRE(admitted.validTargetHandle.has_value());
            CHECK(admitted.manualShotEquipment->arrowInstanceId == 9101);
            const MapBattleCommandTickResult resolved = runtime.TickBattleCommandsAt(0x100, 4000);
            CHECK(resolved.finalized);
            CHECK(lua.calls == 1U);
            CHECK(runtime.Mobs().Get(0x200)->hp == (miss ? 1000U : 925U));
            CHECK(session->character->parameters.tp == (commandId == 27228 ? 500 : 1500));
            if (commandId == 27228)
            {
                std::size_t tpSnapshots = 0;
                for (const auto& packet : resolved.clientSends)
                {
                    const auto tp = FindProperty(packet, "charaWork.parameterTemp.tp");
                    if (packet.header.sourceId == 0x100 && tp.has_value())
                    {
                        ++tpSnapshots;
                        CHECK(ReadUInt16At(packet.payload, tp->valueOffset) == 500);
                        CHECK(FindProperty(packet, "charaWork.parameterSave.hp[0]").has_value());
                        CHECK(FindProperty(packet, "charaWork.parameterSave.mp").has_value());
                    }
                }
                CHECK(tpSnapshots == 1);
            }
            CHECK(session->battleCommandReadyAt.contains(commandId));
            CHECK(session->lastBattleCommandId == (commandId == 27228 ? commandId : 0U));
            CHECK(session->character->itemPackages[0].items[1].quantity == 16);
            CHECK(session->character->itemPackages[0].items[2].quantity == 29);
            static_cast<void>(runtime.TickBattleCommandsAt(0x100, 10000));
            CHECK(lua.calls == 1U);
            CHECK(runtime.Mobs().Get(0x200)->hp == (miss ? 1000U : 925U));
        }
    }
}

TEST_CASE("Normal lethal weaponskill stops after the acknowledged kill when wear replaces the caster", "[map][battle][inventory][database][map-runtime-battle-command]")
{
    using namespace bahamut::map;

    struct SettingsRestore
    {
        MapSettings previous = ActiveMapSettings();

        ~SettingsRestore()
        {
            SetActiveMapSettings(previous);
        }
    } restore;

    auto settings              = restore.previous;
    settings.spiritbondEnabled = true;
    SetActiveMapSettings(settings);
    auto character                = MakeCharacter();
    character.classLevels.thm     = 17U;
    character.classExperience.thm = 0U;
    character.restBonus           = 0U;
    CharacterInventoryItem item;
    item.serverItemId = 7100U;
    item.itemId       = 4030010U;
    item.quantity = item.quality = 1U;
    item.modifiers.emplace();
    item.modifiers->durability = 1000U;
    auto* normal               = FindCharacterItemPackage(character, kCharacterItemPackageNormal);
    BAHAMUT_REQUIRE(normal != nullptr, "weaponskill caster must own Normal inventory");
    normal->items.push_back(item);
    character.activeEquipment.entries = { { 0U, item.serverItemId, item.itemId, normal->items.size() - 1U } };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
    auto                                                      zones = MakeZoneRegistry();
    ComboTestRuntime                                          lua;
    lua.amounts           = { 50U, 25U };
    lua.metadata.itemData = MapLuaItemEntry{ .itemId = item.itemId, .durability = 2405U, .equipmentLevel = 17 };
    SeededMapRuntime runtime(zones, lua);
    runtime.SetLevelGrowth(MakeTestLevelGrowth());
    PrimeLoggedInRuntime(runtime);
    auto* caster = runtime.Sessions().GetSession(0x100U);
    BAHAMUT_REQUIRE((caster != nullptr && caster->character.has_value()), "weaponskill caster must load");
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.tp = 3000U;
    caster->SetHp(caster->HpMax());
    const auto              generation = caster->registrationGeneration;
    constexpr std::uint16_t commandId  = 27190U;
    BattleCommandSpec       spec;
    spec.commandType = BattleCommandType::WeaponSkill;
    spec.scriptName  = "kill-wear-fixture";
    spec.range       = 20U;
    spec.rangeHeight = 10U;
    spec.tpCost      = 1000U;
    BAHAMUT_REQUIRE(runtime.BattleCommands().Register(commandId, spec), "weaponskill must register");
    auto& mob   = runtime.Mobs().GetOrCreate(0x550U);
    mob.actorId = 0x550U;
    mob.classId = 2100509U;
    mob.level   = 17U;
    mob.hpMax = mob.hp = 50U;
    mob.position       = caster->character->position;
    mob.zoneId         = caster->zoneId;
    mob.isHostile      = false;
    mob.allegiance     = kEnemyTargetingAllegiance;
    BAHAMUT_REQUIRE(runtime.CastBattleCommand(0x100U, commandId, mob.actorId, 1000U).Succeeded(), "lethal weaponskill must be admitted");
    static_cast<void>(runtime.ProcessDrainPendingSends(0x100U));
    bool               wearSaved        = false;
    BattleCommandState replacementState = BattleCommandState::Idle;
    dbInterface.db.onNextRealQuery(std::string(kUpdateItemDurabilitySql), [&]
                                   {
                                       dbInterface.db.onNextCommit([&]
                                                                   {
                                                                       wearSaved = true;
                                                                       BAHAMUT_REQUIRE(runtime.ProcessSessionBegin({ 0x100U, true }).Succeeded(), "replacement caster must load saved wear");
                                                                       auto* replacement = runtime.Sessions().GetSession(0x100U);
                                                                       BAHAMUT_REQUIRE((replacement == caster && replacement->registrationGeneration != generation), "caster address must now belong to a new registration");
                                                                       replacement->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
                                                                       replacement->character->parameters.tp = 3000U;
                                                                       BAHAMUT_REQUIRE(runtime.CastBattleCommand(0x100U, commandId, mob.actorId, 10000U).Succeeded(), "replacement must own an independent command");
                                                                       replacementState                            = replacement->activeBattleCommand.CurrentState();
                                                                       replacement->character->parameters.hp       = 73U;
                                                                       replacement->character->parameters.tp       = 1234U;
                                                                       replacement->character->classExperience.thm = 777U;
                                                                       replacement->lastBattleCommandId            = 27299U;
                                                                       replacement->lastBattleCommandAtMs          = 888U;
                                                                       static_cast<void>(runtime.ProcessDrainPendingSends(0x100U));
                                                                   });
                                   });
    const auto result = runtime.TickBattleCommandsAt(0x100U, 4000U);
    BAHAMUT_REQUIRE(wearSaved, "real command resolution must reach kill wear save");
    BAHAMUT_REQUIRE((result.clientSends.empty() && result.crossSessionSends.empty()), "abandoned weaponskill must publish no result or pending sends");
    BAHAMUT_REQUIRE((mob.hp == 50U && mob.experienceAwardedGeneration == mob.registrationGeneration), "owner loss must abort both damage rows without retrying EXP");
    const auto* replacement = runtime.Sessions().GetSession(0x100U);
    BAHAMUT_REQUIRE((replacement != nullptr && replacement->registrationGeneration != generation), "replacement caster must survive resolution");
    BAHAMUT_REQUIRE((replacement->character->parameters.hp == 73U && replacement->character->parameters.tp == 1234U && replacement->character->classExperience.thm == 777U), "old resolution must not use replacement pools or progress");
    BAHAMUT_REQUIRE((replacement->lastBattleCommandId == 27299U && replacement->lastBattleCommandAtMs == 888U && replacement->activeBattleCommand.CurrentState() == replacementState), "old resolution must not use replacement command state");
    BAHAMUT_REQUIRE(replacement->airshipInventoryStatus == AirshipInventoryStatus::Current, "acknowledged wear must not hold the replacement");
    BAHAMUT_REQUIRE(runtime.ProcessDrainPendingSends(0x100U).clientSends.empty(), "replacement must receive no old result or EXP publication");
    const auto saved = LoadCharacterCore(0x100U);
    BAHAMUT_REQUIRE((saved.Succeeded() && saved.character.has_value()), "acknowledged kill wear must remain saved");
    const auto* stored = FindCharacterItemPackage(*saved.character, kCharacterItemPackageNormal);
    BAHAMUT_REQUIRE(stored != nullptr, "saved caster must retain Normal inventory");
    const auto worn = std::ranges::find(stored->items, item.serverItemId, &CharacterInventoryItem::serverItemId);
    BAHAMUT_REQUIRE((worn != stored->items.end() && worn->modifiers.has_value() && worn->modifiers->spiritbind > 0U), "real kill wear must save before the owner disappears");
}

TEST_CASE("Normal ammunition continuation rejects a replaced registration", "[map][battle][ammo][database][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    enum class Owner
    {
        Current,
        Replaced,
        Erased
    };
    for (const bool lostReply : { false, true })
    {
        for (const auto owner : { Owner::Current, Owner::Replaced, Owner::Erased })
        {
            bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(MakeManualShotCharacter());
            auto                                                      zones = MakeZoneRegistry();
            ManualShotTestRuntime                                     lua;
            SeededMapRuntime                                          runtime(zones, lua);
            PrimeLoggedInRuntime(runtime);
            SetUpManualShot(runtime, 27228U);
            auto* old = runtime.Sessions().GetSession(0x100U);
            BAHAMUT_REQUIRE((old != nullptr && old->character.has_value()), "manual-shot owner must exist");
            const auto generation = old->registrationGeneration;
            BAHAMUT_REQUIRE(runtime.CastBattleCommand(0x100U, 27228U, 0x200U, 1000U).Succeeded(), "manual shot must be admitted");
            static_cast<void>(runtime.ProcessDrainPendingSends(0x100U));
            bool               privateAtCommit         = false;
            BattleCommandState replacementCommandState = BattleCommandState::Idle;
            dbInterface.db.onNextCommit([&]
                                        {
                                            privateAtCommit = old->character->itemPackages[0].items[1].quantity == 17U &&
                                                              old->character->parameters.tp == 1500U && runtime.Mobs().Get(0x200U)->hp == 1000U;
                                            if (owner == Owner::Erased)
                                            {
                                                bahamut::ipc::SessionEnd end;
                                                end.sessionId                   = 0x100U;
                                                end.worldRegistrationGeneration = old->worldRegistrationGeneration;
                                                BAHAMUT_REQUIRE(runtime.Sessions().ApplySessionEnd(end).Succeeded(), "manual-shot owner must end");
                                            }
                                            else if (owner == Owner::Replaced)
                                            {
                                                BAHAMUT_REQUIRE(runtime.ProcessSessionBegin({ 0x100U, true }).Succeeded(), "manual-shot replacement must load");
                                                auto* replacement = runtime.Sessions().GetSession(0x100U);
                                                BAHAMUT_REQUIRE((replacement == old && replacement->registrationGeneration != generation), "manual-shot replacement must reuse its address with new identity");
                                                replacement->character->parameters.mainSkill = bahamut::ClassId::Arc;
                                                replacement->character->actorState           = bahamut::protocol::map::kSetActorStateActive;
                                                replacement->character->parameters.hp        = 73U;
                                                replacement->character->parameters.tp        = 1500U;
                                                BAHAMUT_REQUIRE(runtime.CastBattleCommand(0x100U, 27228U, 0x200U, 5000U).Succeeded(), "replacement must own an independent shot");
                                                replacementCommandState                                   = replacement->activeBattleCommand.CurrentState();
                                                replacement->character->parameters.tp                     = 1234U;
                                                replacement->character->itemPackages[0].items[1].quantity = 31U;
                                                static_cast<void>(runtime.ProcessDrainPendingSends(0x100U));
                                            }
                                        },
                                        lostReply);
            const auto result = runtime.TickBattleCommandsAt(0x100U, 4000U);
            BAHAMUT_REQUIRE(privateAtCommit, "manual-shot debit must stay private before its continuation");
            const bool finalized = owner == Owner::Current && !lostReply;
            BAHAMUT_REQUIRE(result.finalized == finalized, "only the matching acknowledged shot must finalize gameplay");
            BAHAMUT_REQUIRE((result.error == MapBattleCommandTickError::MissingSession) == (owner != Owner::Current), "only a lost owner must report a missing session");
            BAHAMUT_REQUIRE((owner == Owner::Current || result.crossSessionSends.empty()), "old shot must queue nothing for other sessions after owner loss");
            BAHAMUT_REQUIRE(runtime.Mobs().Get(0x200U)->hp == (finalized ? 925U : 1000U), "old shot must not apply pending damage after owner loss or uncertainty");
            const auto saved = LoadCharacterCore(0x100U);
            BAHAMUT_REQUIRE((saved.Succeeded() && saved.character.has_value()), "saved ammunition must load");
            BAHAMUT_REQUIRE(saved.character->itemPackages[0].items[1].quantity == 16U, "real save must debit exactly one linked arrow");
            auto* current = runtime.Sessions().GetSession(0x100U);
            if (owner == Owner::Erased)
            {
                BAHAMUT_REQUIRE((current == nullptr && result.clientSends.empty()), "erased caster must have no old continuation");
            }
            else if (owner == Owner::Replaced)
            {
                runtime.TickInventoryReload();
                BAHAMUT_REQUIRE((current != nullptr && current->registrationGeneration != generation), "replacement must retain its generation");
                BAHAMUT_REQUIRE((current->character->parameters.hp == 73U && current->character->parameters.tp == 1234U && current->character->itemPackages[0].items[1].quantity == 31U), "old shot must not overwrite replacement pools or ammunition");
                BAHAMUT_REQUIRE(current->activeBattleCommand.CurrentState() == replacementCommandState, "old save failure must not cancel the replacement command");
                BAHAMUT_REQUIRE(current->airshipInventoryStatus == AirshipInventoryStatus::Current, "old uncertainty must not hold replacement ammunition");
                BAHAMUT_REQUIRE((result.clientSends.empty() && runtime.ProcessDrainPendingSends(0x100U).clientSends.empty()), "old shot must publish no candidate or action packets into replacement");
            }
            else
            {
                BAHAMUT_REQUIRE((current != nullptr && current->registrationGeneration == generation), "same-generation caster must remain current");
                BAHAMUT_REQUIRE(current->character->parameters.tp == (finalized ? 500U : 1500U), "only acknowledged shot must pay its TP quote");
                BAHAMUT_REQUIRE(current->character->itemPackages[0].items[1].quantity == (finalized ? 16U : 17U), "only acknowledged shot must apply ammunition");
                if (lostReply)
                {
                    BAHAMUT_REQUIRE(current->airshipInventoryStatus == AirshipInventoryStatus::CacheResyncRequired, "uncertain ammunition must hold normal operation");
                    const auto before   = dbInterface.db.calls().size();
                    const auto admitted = runtime.CastBattleCommand(0x100U, 27228U, 0x200U, 10000U);
                    if (admitted.Succeeded())
                    {
                        BAHAMUT_REQUIRE(!runtime.TickBattleCommandsAt(0x100U, 14000U).finalized, "held caster must refuse another shot at finalization");
                    }
                    BAHAMUT_REQUIRE(dbInterface.db.calls().size() == before, "held shot must not debit more ammunition");
                    BAHAMUT_REQUIRE((current->character->parameters.tp == 1500U && runtime.Mobs().Get(0x200U)->hp == 1000U), "blocked shot must apply no costs or effects");
                    const auto operationsBefore = SavedItemChangeCalls(dbInterface.db).size();
                    static_cast<void>(runtime.ProcessDrainPendingSends(0x100U));
                    runtime.TickInventoryReload();
                    current = runtime.Sessions().GetSession(0x100U);
                    BAHAMUT_REQUIRE((current != nullptr && current->registrationGeneration == generation && current->airshipInventoryStatus == AirshipInventoryStatus::Current), "ammunition reload must release only its owner");
                    BAHAMUT_REQUIRE((current->character->itemPackages[0].items[1].quantity == 16U && current->character->parameters.tp == 1500U && runtime.Mobs().Get(0x200U)->hp == 1000U), "reload must install saved arrows without replaying shot costs or damage");
                    const auto publication = runtime.ProcessDrainPendingSends(0x100U);
                    BAHAMUT_REQUIRE((CountOpcode(publication.clientSends, bahamut::protocol::MapServerOpcode::InventoryBeginChange) == 1U && CountOpcode(publication.clientSends, bahamut::protocol::MapServerOpcode::InventoryEndChange) == 1U), "ammunition must resync once");
                    runtime.TickInventoryReload();
                    BAHAMUT_REQUIRE(runtime.ProcessDrainPendingSends(0x100U).clientSends.empty(), "terminal ammunition reload must publish nothing");
                    BAHAMUT_REQUIRE(!runtime.TickBattleCommandsAt(0x100U, 20000U).finalized, "reload must not resume the original shot");
                    BAHAMUT_REQUIRE((current->character->parameters.tp == 1500U && runtime.Mobs().Get(0x200U)->hp == 1000U), "terminal reload must preserve unspent shot costs and effects");
                    BAHAMUT_REQUIRE(SavedItemChangeCalls(dbInterface.db).size() == operationsBefore, "reload must never debit ammunition again");
                }
            }
        }
    }
}

TEST_CASE("Manual shots recheck equipment context before effects", "[map][battle][ammo][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const std::uint16_t commandId : { std::uint16_t{ 27259 }, std::uint16_t{ 27228 } })
    {
        for (int change = 0; change < (commandId == 27228 ? 10 : 9); ++change)
        {
            PrimedMapRuntime<ManualShotTestRuntime> primed(MakeManualShotCharacter());
            auto& [character, zones, lua, runtime] = primed;
            SetUpManualShot(runtime, commandId);
            MapSession* session = runtime.Sessions().GetSession(0x100);
            REQUIRE(runtime.CastBattleCommand(0x100, commandId, 0x200, 1000).Succeeded());
            const auto invalidate = [&]()
            {
                switch (change)
                {
                    case 0:
                        session->character->activeEquipment.entries.back().serverItemId = 9102;
                        break;
                    case 1:
                        session->character->itemPackages[0].items[1].quantity = 0;
                        break;
                    case 2:
                        session->character->parameters.mainSkill = bahamut::ClassId::Gla;
                        break;
                    case 3:
                        runtime.Mobs().GetOrCreate(0x200).position.x += 21;
                        break;
                    case 4:
                        ++session->currentContentGroupId;
                        break;
                    case 5:
                        session->character->activeEquipment.entries[0].serverItemId = 9999;
                        break;
                    case 6:
                        session->character->itemPackages[0].items[1].quality = 2;
                        break;
                    case 7:
                        ++runtime.Mobs().GetOrCreate(0x200).registrationGeneration;
                        break;
                    case 8:
                        ++session->registrationGeneration;
                        break;
                    case 9:
                        session->character->parameters.tp = 999;
                        break;
                }
            };
            // The same checks run after Lua has pending its result rows.
            if (change % 2 == 0)
            {
                lua.duringFire = invalidate;
            }
            else
            {
                invalidate();
            }
            const MapBattleCommandTickResult refused = runtime.TickBattleCommandsAt(0x100, 4000);
            CHECK(lua.calls == (change % 2 == 0 ? 1 : 0));
            CHECK_FALSE(refused.finalized);
            CHECK(refused.clientSends.empty());
            CHECK(runtime.Mobs().Get(0x200)->hp == 1000);
            CHECK(session->character->parameters.tp == (change == 9 ? 999 : 1500));
            CHECK(session->battleCommandReadyAt.empty());
            CHECK(session->lastBattleCommandId == 0U);
            CHECK(session->activeBattleCommand.CurrentState() == BattleCommandState::Idle);
        }
    }
}

TEST_CASE("Manual shot event start rechecks before the inline finalize", "[map][battle][ammo][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const std::uint16_t commandId : { std::uint16_t{ 27259 }, std::uint16_t{ 27228 } })
    {
        PrimedMapRuntime<ManualShotTestRuntime> primed(MakeManualShotCharacter());
        auto& [character, zones, lua, runtime] = primed;
        SetUpManualShot(runtime, commandId);
        MapSession* session    = runtime.Sessions().GetSession(0x100);
        session->currentTarget = 0x200;
        lua.duringFire         = [&]()
        {
            session->character->activeEquipment.entries.back().serverItemId = 9102;
        };
        const auto event = BuildEventStartPacket(0x100, 0x100, commandId, 0, 0, 0, "commandRequest", { 0x0F });
        REQUIRE(event.has_value());
        const MapRuntimeResult result = ProcessClientPacket(runtime, *event);
        REQUIRE(result.Succeeded());
        CHECK(lua.calls == 1U);
        CHECK(runtime.Mobs().Get(0x200)->hp == 1000);
        CHECK(session->character->parameters.tp == 1500);
        CHECK(session->battleCommandReadyAt.empty());
        CHECK(session->lastBattleCommandId == 0U);
    }
}

TEST_CASE("Manual shot tracks its instance across normal package compaction", "[map][battle][ammo][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<ManualShotTestRuntime> primed(MakeManualShotCharacter());
    auto& [character, zones, lua, runtime] = primed;
    SetUpManualShot(runtime, 27259);
    MapSession* session = runtime.Sessions().GetSession(0x100);
    auto&       normal  = session->character->itemPackages[0];
    normal.items.insert(normal.items.begin(), { 9199, 6001, 1, 1, std::nullopt, std::nullopt });
    REQUIRE(runtime.CastBattleCommand(0x100, 27259, 0x200, 1000).Succeeded());
    normal.items.erase(normal.items.begin());
    const MapBattleCommandTickResult result = runtime.TickBattleCommandsAt(0x100, 4000);
    CHECK(result.finalized);
    CHECK(lua.calls == 1U);
    CHECK(runtime.Mobs().Get(0x200)->hp == 925);
    CHECK(normal.items[1].serverItemId == 9101);
    CHECK(normal.items[1].quantity == 16);
}

TEST_CASE("Manual shot debit unlinks the final stack and rolls back failures", "[map][battle][ammo][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const std::uint16_t commandId : { std::uint16_t{ 27259 }, std::uint16_t{ 27228 } })
    {
        for (const int failure : { 0, 1, 2, 3 })
        {
            CAPTURE(commandId, failure);
            auto character                              = MakeManualShotCharacter();
            character.itemPackages[0].items[1].quantity = 1;
            bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(character);
            auto                                                      zones = MakeZoneRegistry();
            ManualShotTestRuntime                                     lua;
            SeededMapRuntime                                          runtime(zones, lua);
            PrimeLoggedInRuntime(runtime);
            SetUpManualShot(runtime, commandId);
            auto* session                                         = runtime.Sessions().GetSession(0x100);
            session->character->itemPackages[0].items[1].quantity = 1;
            if (failure == 1)
            {
                lua.fail = true;
            }
            else if (failure == 2)
            {
                dbInterface.db.onFailureOnce(std::string(kDeleteCharacterInventoryItemSql), 1);
            }
            else if (failure == 3)
            {
                dbInterface.db.onFailureOnce(std::string(kUnlinkCharacterInventoryEquipmentSql), 1);
            }
            REQUIRE(runtime.CastBattleCommand(0x100, commandId, 0x200, 1000).Succeeded());
            const auto result = runtime.TickBattleCommandsAt(0x100, 4000);
            CHECK(result.finalized == (failure == 0));
            CHECK(lua.calls == 1U);
            CHECK(runtime.Mobs().Get(0x200)->hp == (failure == 0 ? 925U : 1000U));
            CHECK(session->character->parameters.tp == (failure == 0 && commandId == 27228 ? 500 : 1500));
            const auto loaded = LoadCharacterCore(0x100);
            REQUIRE(loaded.Succeeded());
            REQUIRE(loaded.character.has_value());
            const auto checkInventory = [failure](const CharacterCore& state)
            {
                const auto& items = state.itemPackages[0].items;
                CHECK(std::ranges::count(items, 9101ULL, &CharacterInventoryItem::serverItemId) == (failure == 0 ? 0 : 1));
                CHECK(std::ranges::count(items, 9102ULL, &CharacterInventoryItem::serverItemId) == 1);
                CHECK(items.back().quantity == 29);
                CHECK(std::ranges::count(state.activeEquipment.entries, 5U, &CharacterEquipmentEntry::equipSlot) == (failure == 0 ? 0 : 1));
            };
            checkInventory(*session->character);
            checkInventory(*loaded.character);
            if (failure != 0)
            {
                CHECK(result.clientSends.empty());
                CHECK(session->battleCommandReadyAt.empty());
                CHECK(session->lastBattleCommandId == 0U);
            }
            else
            {
                CHECK(session->battleCommandReadyAt.contains(commandId));
                static_cast<void>(runtime.TickBattleCommandsAt(0x100, 10000));
                CHECK(lua.calls == 1U);
                CHECK_FALSE(runtime.CastBattleCommand(0x100, commandId, 0x200, 20000).Succeeded());
            }
        }
    }
}

TEST_CASE("Bow ammo damage and target count reach the Lua dispatch", "[map][battle][ammo][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const std::uint16_t commandId : { std::uint16_t{ 27228 }, std::uint16_t{ 27259 } })
    {
        CAPTURE(commandId);
        PrimedMapRuntime<ManualShotTestRuntime> primed(MakeManualShotCharacter());
        auto& [character, zones, lua, runtime] = primed;
        SetUpManualShot(runtime, commandId, 10U);
        MapSession* session = runtime.Sessions().GetSession(0x100);
        MobState&   second  = runtime.Mobs().GetOrCreate(0x201);
        second.actorId      = 0x201;
        second.classId      = 2201407;
        second.zoneId       = session->zoneId;
        second.isHostile    = true;
        second.hpMax        = 1000;
        second.hp           = 400;
        second.position     = session->character->position;
        REQUIRE(runtime.CastBattleCommand(0x100, commandId, 0x200, 1000).Succeeded());
        REQUIRE(runtime.TickBattleCommandsAt(0x100, 4000).finalized);
        REQUIRE(session != nullptr);
        // The bow's sheet ammo rides every player dispatch, and the Lua
        // weaponskill alone adds it. Each target sees the whole target count.
        REQUIRE(lua.dispatched.size() == 2U);
        for (const BattleCommandDispatchStats& stats : lua.dispatched)
        {
            CHECK(stats.sourceWeaponDamagePower == 46U);
            CHECK(stats.sourceWeaponAmmoDamagePower == 23U);
            CHECK(stats.targetCount == 2U);
            // Both dispatches carry the same HP of every target, in order.
            CHECK(stats.aoeTargetHp == std::vector<std::uint32_t>{ 1000U, 400U });
            CHECK(stats.aoeTargetMaxHp == std::vector<std::uint32_t>{ 1000U, 1000U });
        }
        CHECK(lua.dispatched[0].aoeTargetIndex == 1U);
        CHECK(lua.dispatched[1].aoeTargetIndex == 2U);
    }
}

TEST_CASE("Manual shot partial stack save failure preserves resources", "[map][battle][ammo][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(MakeManualShotCharacter());
    auto                                                      zones = MakeZoneRegistry();
    ManualShotTestRuntime                                     lua;
    SeededMapRuntime                                          runtime(zones, lua);
    PrimeLoggedInRuntime(runtime);
    SetUpManualShot(runtime, 27228);
    dbInterface.db.onFailureOnce(std::string(kUpdateServerItemQuantitySql), 1);
    REQUIRE(runtime.CastBattleCommand(0x100, 27228, 0x200, 1000).Succeeded());
    const auto  result  = runtime.TickBattleCommandsAt(0x100, 4000);
    const auto* session = runtime.Sessions().GetSession(0x100);
    CHECK_FALSE(result.finalized);
    CHECK(result.clientSends.empty());
    CHECK(session->character->itemPackages[0].items[1].quantity == 17);
    CHECK(session->character->parameters.tp == 1500);
    CHECK(runtime.Mobs().Get(0x200)->hp == 1000);
    CHECK(session->battleCommandReadyAt.empty());
    const auto loaded = LoadCharacterCore(0x100);
    REQUIRE(loaded.Succeeded());
    CHECK(loaded.character->itemPackages[0].items[1].quantity == 17);
}

TEST_CASE("Additional action admission requires an acquired visible placement", "[map][battle][class-actions][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const bool acquired : { false, true })
    {
        for (const bool equipped : { false, true })
        {
            CAPTURE(acquired, equipped);
            PrimedMapRuntime          primed(MakeCharacter());
            bahamut::map::MapRuntime& runtime = primed.runtime;
            auto*                     session = runtime.Sessions().GetSession(0x100);
            REQUIRE(session != nullptr);
            auto& character                     = *session->character;
            character.parameters.hp             = 100U;
            character.parameters.mainSkill      = bahamut::ClassId::Gla;
            character.parameters.mainSkillLevel = 5;
            character.classLevels.gla           = 5;
            character.classLevels.cnj           = acquired ? 50 : 0;
            character.currentJob                = bahamut::kNoClassId;
            character.actorState                = bahamut::protocol::map::kSetActorStateActive;
            character.hotbar.classId            = bahamut::ClassId::Gla;
            character.hotbar.entries.clear();
            if (equipped)
            {
                character.hotbar.entries.push_back({ 2, 27342, 0, 5 });
            }
            runtime.Commands().Register(27342, { 5 });
            runtime.Commands().availabilityIndex.Add(bahamut::ClassId::Cnj, 1, 27342);
            runtime.Commands().levelIndex.Add(bahamut::ClassId::Cnj, 1, 27342);
            BattleCommandSpec spec;
            spec.commandType = BattleCommandType::Ability;
            spec.mainTarget  = 31;
            runtime.BattleCommands().Register(27342, spec);
            const auto hp     = character.parameters.hp;
            const auto mp     = character.parameters.mp;
            const auto tp     = character.parameters.tp;
            const auto result = runtime.CastBattleCommand(0x100, 27342, 0x100, 1000);
            if (acquired && equipped)
            {
                CHECK(result.Succeeded());
            }
            else
            {
                CHECK(result.error == MapCastBattleCommandError::CommandNotAvailable);
                CHECK(result.clientSends.empty());
                CHECK(session->activeBattleCommand.CurrentState() == BattleCommandState::Idle);
                CHECK(character.parameters.hp == hp);
                CHECK(character.parameters.mp == mp);
                CHECK(character.parameters.tp == tp);
                CHECK(session->battleCommandReadyAt.empty());
            }
        }
    }
}

TEST_CASE("Additional action admission refuses unsupported job sources", "[map][battle][class-actions][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;
    auto*                     session = runtime.Sessions().GetSession(0x100);
    REQUIRE(session != nullptr);
    auto& character                = *session->character;
    character.parameters.mainSkill = bahamut::ClassId::Gla;
    character.currentJob           = bahamut::ClassId::Pld;
    character.classLevels.arc      = 50;
    character.hotbar.classId       = bahamut::ClassId::Gla;
    character.hotbar.entries       = { { 2, 27225, 0, 10 } };
    character.actorState           = bahamut::protocol::map::kSetActorStateActive;
    runtime.Commands().availabilityIndex.Add(bahamut::ClassId::Arc, 14, 27225);
    runtime.Commands().levelIndex.Add(bahamut::ClassId::Arc, 14, 27225);
    BattleCommandSpec spec;
    spec.commandType = BattleCommandType::Ability;
    spec.mainTarget  = 31;
    runtime.BattleCommands().Register(27225, spec);
    const auto mp     = character.parameters.mp;
    const auto tp     = character.parameters.tp;
    const auto result = runtime.CastBattleCommand(0x100, 27225, 0x100, 1000);
    CHECK(result.error == MapCastBattleCommandError::CommandNotAvailable);
    CHECK(result.clientSends.empty());
    CHECK(character.parameters.mp == mp);
    CHECK(character.parameters.tp == tp);
    CHECK(session->battleCommandReadyAt.empty());
}

TEST_CASE("Queued additional actions recheck their pending placement before effects", "[map][battle][class-actions][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const bool afterPreparation : { false, true })
    {
        for (const bool changeJob : { false, true })
        {
            for (const BattleCommandType type : { BattleCommandType::Ability, BattleCommandType::WeaponSkill })
            {
                CAPTURE(afterPreparation, changeJob, static_cast<int>(type));
                PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
                auto& [fixture, zones, lua, runtime] = primed;
                auto* session                        = runtime.Sessions().GetSession(0x100);
                REQUIRE(session != nullptr);
                auto& character                     = *session->character;
                character.parameters.mainSkill      = bahamut::ClassId::Gla;
                character.parameters.mainSkillLevel = 50;
                character.classLevels.gla           = 50;
                character.classLevels.arc           = 50;
                character.currentJob                = bahamut::kNoClassId;
                character.parameters.hp             = 100;
                character.parameters.hpMax          = 100;
                character.parameters.tp             = 1000;
                character.actorState                = bahamut::protocol::map::kSetActorStateActive;
                character.hotbar.classId            = bahamut::ClassId::Gla;
                character.hotbar.entries            = { { 2, 27225, 0, 10 } };
                runtime.Commands().availabilityIndex.Add(bahamut::ClassId::Arc, 14, 27225);
                BattleCommandSpec spec;
                spec.commandType   = type;
                spec.mainTarget    = 31;
                spec.scriptName    = "actions/abilities/raging_strike";
                spec.tpCost        = type == BattleCommandType::WeaponSkill ? 1000 : 0;
                spec.recastSeconds = 10;
                runtime.BattleCommands().Register(27225, spec);
                const auto mp = character.parameters.mp;
                const auto tp = character.parameters.tp;
                REQUIRE(runtime.CastBattleCommand(0x100, 27225, 0x100, 1000).Succeeded());
                REQUIRE(session->activeBattleCommand.CurrentRequest().validCasterHandle.has_value());
                REQUIRE(session->activeBattleCommand.CurrentRequest().validTargetHandle.has_value());
                const auto invalidate = [&]
                {
                    if (changeJob)
                    {
                        character.currentJob = bahamut::ClassId::Pld;
                    }
                    else
                    {
                        character.hotbar.entries.clear();
                    }
                };
                if (afterPreparation)
                {
                    lua.onPrepare = invalidate;
                }
                else
                {
                    invalidate();
                }
                const auto result = runtime.TickBattleCommandsAt(0x100, 5000);
                CHECK_FALSE(result.finalized);
                CHECK(lua.calls == (afterPreparation ? 1U : 0U));
                CHECK(character.parameters.mp == mp);
                CHECK(character.parameters.tp == tp);
                CHECK(session->battleCommandReadyAt.empty());
                CHECK(session->lastBattleCommandId == 0U);
                CHECK(result.clientSends.empty());
            }
        }
    }
}

TEST_CASE("Additional magic freezes the scaled MP cost and finalizes it once before effects", "[map][battle][class-actions][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const std::uint32_t commandId : { 27346U, 27355U })
    {
        for (const bool drain : { false, true })
        {
            CAPTURE(commandId, drain);
            PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
            auto& [fixture, zones, lua, runtime] = primed;
            auto* session                        = runtime.Sessions().GetSession(0x100);
            REQUIRE(session != nullptr);
            auto& character                     = *session->character;
            character.parameters.mainSkill      = bahamut::ClassId::Gla;
            character.parameters.mainSkillLevel = 17;
            character.classLevels.gla           = 17;
            character.classLevels.cnj           = 50;
            character.currentJob                = bahamut::kNoClassId;
            character.parameters.hp             = 50;
            character.parameters.hpMax          = 500;
            character.actorState                = bahamut::protocol::map::kSetActorStateActive;
            character.hotbar.classId            = bahamut::ClassId::Gla;
            character.hotbar.entries            = { { 2, commandId, 0, 5 } };
            const bool          cure            = commandId == 27346U;
            const std::uint16_t cost            = cure ? 14 : 26;
            character.parameters.mp             = cost + 10;
            character.parameters.mpMax          = 500;
            auto& mob                           = runtime.Mobs().GetOrCreate(0x500);
            mob.actorId                         = 0x500;
            mob.classId                         = 2201407;
            mob.zoneId                          = session->zoneId;
            mob.isHostile                       = true;
            mob.hp = mob.hpMax = 1000;
            mob.position       = character.position;
            runtime.Commands().availabilityIndex.Add(bahamut::ClassId::Cnj, cure ? 2 : 1, commandId);
            runtime.Commands().levelIndex.Add(bahamut::ClassId::Cnj, cure ? 2 : 1, commandId);
            BattleCommandSpec spec;
            spec.commandType   = BattleCommandType::Magic;
            spec.mainTarget    = cure ? 53 : 768;
            spec.scriptName    = cure ? "actions/spells/cure" : "actions/spells/stone";
            spec.mpCost        = cure ? 40 : 75;
            spec.castTimeMs    = 2000;
            spec.recastSeconds = 5;
            runtime.BattleCommands().Register(commandId, spec);
            const auto started = runtime.ProcessCommandRequest(0x100, static_cast<std::uint16_t>(commandId), cure ? 0x100 : 0x500, 1000);
            REQUIRE(started.Succeeded());
            REQUIRE(session->activeBattleCommand.CurrentRequest().additionalAction);
            CHECK(session->activeBattleCommand.CurrentRequest().effectiveMpQuote == std::optional<std::uint32_t>{ cost });
            CHECK(character.parameters.mp == cost + 10);
            if (drain)
            {
                REQUIRE(runtime.AddMP(0x100, -11).error == MapRuntimeError::None);
            }
            // Updating catalog data cannot change an already valid quote.
            spec.mpCost = 200;
            runtime.BattleCommands().Register(commandId, spec);
            const auto result = runtime.TickBattleCommandsAt(0x100, 4000);
            CHECK(result.finalized == !drain);
            CHECK(lua.calls == (drain ? 0 : 1));
            CHECK(character.parameters.mp == (drain ? cost - 1 : 10));
            CHECK(character.parameters.hp == (cure && !drain ? 150 : 50));
            CHECK(mob.hp == (!cure && !drain ? 900U : 1000U));
            CHECK(session->battleCommandReadyAt.contains(static_cast<std::uint16_t>(commandId)) == !drain);
            const auto again = runtime.TickBattleCommandsAt(0x100, 100000);
            CHECK_FALSE(again.finalized);
            CHECK(lua.calls == (drain ? 0 : 1));
            CHECK(character.parameters.mp == (drain ? cost - 1 : 10));
            CHECK(character.parameters.hp == (cure && !drain ? 150 : 50));
            CHECK(mob.hp == (!cure && !drain ? 900U : 1000U));
        }
    }
}

TEST_CASE("Cross class Cure quotes and finalizes level six MP", "[map][battle][class-actions][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    enum class Scenario
    {
        Finalize,
        Below,
        Drain,
        ClassChange,
        HandlerFailure
    };
    for (const auto scenario : { Scenario::Finalize, Scenario::Below, Scenario::Drain, Scenario::ClassChange, Scenario::HandlerFailure })
    {
        CAPTURE(static_cast<int>(scenario));
        PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
        auto& [fixture, zones, lua, runtime] = primed;
        auto* session                        = runtime.Sessions().GetSession(0x100U);
        auto& caster                         = *session->character;
        caster.parameters.mainSkill          = bahamut::ClassId::Thm;
        caster.parameters.mainSkillLevel     = 6U;
        caster.classLevels.thm               = 6U;
        caster.classLevels.cnj               = 2U;
        caster.currentJob                    = bahamut::kNoClassId;
        caster.actorState                    = bahamut::protocol::map::kSetActorStateActive;
        caster.parameters.hp                 = 50U;
        caster.parameters.hpMax              = 500U;
        caster.parameters.mp                 = scenario == Scenario::Below ? 6U : 7U;
        caster.parameters.mpMax              = 500U;
        caster.hotbar.classId                = bahamut::ClassId::Thm;
        caster.hotbar.entries                = { { 2U, 27346U, 0U, 5U } };
        runtime.Commands().availabilityIndex.Add(bahamut::ClassId::Cnj, 2U, 27346U);
        runtime.Commands().levelIndex.Add(bahamut::ClassId::Cnj, 2U, 27346U);
        const auto spells = LoadSpellList();
        const auto cure   = std::find_if(spells.begin(), spells.end(), [](const Spell& spell)
                                         {
                                           return spell.id == 27346U;
                                         });
        REQUIRE(cure != spells.end());
        REQUIRE(cure->battle.mpCost == 40U);
        REQUIRE(cure->battle.castTimeMs == 2000U);
        REQUIRE(runtime.BattleCommands().Register(27346U, cure->battle));
        const auto started = runtime.ProcessCommandRequest(0x100U, 27346U, 0x100U, 1000U);
        if (scenario == Scenario::Below)
        {
            CHECK_FALSE(started.Succeeded());
            CHECK(session->activeBattleCommand.CurrentState() == BattleCommandState::Idle);
        }
        else
        {
            REQUIRE(started.Succeeded());
            REQUIRE(session->activeBattleCommand.CurrentState() == BattleCommandState::Casting);
            REQUIRE(session->activeBattleCommand.CurrentRequest().additionalAction);
            CHECK(session->activeBattleCommand.CurrentRequest().effectiveMpQuote == 7U);
        }
        if (scenario == Scenario::Drain)
        {
            REQUIRE(runtime.AddMP(0x100U, -1).error == MapRuntimeError::None);
        }
        if (scenario == Scenario::ClassChange)
        {
            caster.parameters.mainSkill = bahamut::ClassId::Cnj;
        }
        if (scenario == Scenario::HandlerFailure)
        {
            lua.outcome = PendingSpellRuntime::Outcome::Failed;
        }
        const auto tick      = runtime.TickBattleCommandsAt(0x100U, 10000U);
        const bool finalized = scenario == Scenario::Finalize;
        CHECK(tick.finalized == finalized);
        CHECK(caster.parameters.mp == (finalized ? 0U : scenario == Scenario::Below || scenario == Scenario::Drain ? 6U
                                                                                                                   : 7U));
        CHECK(caster.parameters.hp == (finalized ? 150U : 50U));
        CHECK(session->battleCommandReadyAt.contains(27346U) == finalized);
        CHECK(lua.calls == (finalized || scenario == Scenario::HandlerFailure ? 1U : 0U));
        CHECK_FALSE(runtime.TickBattleCommandsAt(0x100U, 100000U).finalized);
    }
}

TEST_CASE("Magic TP quotes survive preparation and refuse changed finalization", "[map][battle][resources][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    enum class Scenario
    {
        Aoe,
        DrainBefore,
        DrainDuring,
        HandlerFailure,
        InvalidAction,
        JobDuring
    };
    for (const Scenario scenario : { Scenario::Aoe, Scenario::DrainBefore, Scenario::DrainDuring, Scenario::HandlerFailure, Scenario::InvalidAction, Scenario::JobDuring })
    {
        CAPTURE(scenario);
        PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
        auto& [fixture, zones, lua, runtime] = primed;
        auto* session                        = runtime.Sessions().GetSession(0x100U);
        REQUIRE(session != nullptr);
        auto& character            = *session->character;
        character.actorState       = bahamut::protocol::map::kSetActorStateActive;
        character.parameters.hp    = 100U;
        character.parameters.hpMax = 100U;
        character.parameters.mp    = 26U;
        character.parameters.mpMax = 100U;
        character.parameters.tp    = scenario == Scenario::Aoe ? 1500U : 1000U;
        character.statusEffects.clear();
        session->StatusEffects().RemoveAll();
        std::uint64_t priorGeneration = 0U;
        if (scenario != Scenario::Aoe)
        {
            REQUIRE(runtime.AddActorStatusEffect(0x100U, character.id, 223254U, 1U, 12U, 180U, 0U, character.id).Succeeded());
            const auto* prior = session->StatusEffects().Get(ToEffectId(23254U));
            REQUIRE(prior != nullptr);
            priorGeneration    = prior->instanceGeneration;
            lua.statusToRemove = 223254U;
        }
        const auto addMob = [&runtime, session](std::uint32_t actorId)
        {
            auto& mob     = runtime.Mobs().GetOrCreate(actorId);
            mob.actorId   = actorId;
            mob.classId   = 2201407U;
            mob.zoneId    = session->zoneId;
            mob.isHostile = true;
            mob.hp = mob.hpMax = 1000U;
            mob.position       = session->character->position;
        };
        addMob(0x500U);
        auto spec       = MakeThunderSpec();
        spec.tpCost     = 1000U;
        spec.castTimeMs = 2000U;
        if (scenario == Scenario::Aoe)
        {
            spec.aoeType  = 1U;
            spec.aoeRange = 10U;
            addMob(0x501U);
        }
        REQUIRE(runtime.BattleCommands().Register(kThunderCommandId, spec));
        REQUIRE(runtime.CastBattleCommand(0x100U, kThunderCommandId, 0x500U, 1000U).Succeeded());
        CHECK(session->activeBattleCommand.CurrentRequest().effectiveMpQuote == std::optional<std::uint32_t>{ 26U });
        CHECK(session->activeBattleCommand.CurrentRequest().nominalTpQuote == std::optional<std::uint32_t>{ 1000U });
        CHECK(character.parameters.mp == 26U);
        CHECK(character.parameters.tp == (scenario == Scenario::Aoe ? 1500U : 1000U));
        // A valid command retains its price when the registry changes.
        spec.tpCost = 2000U;
        REQUIRE(runtime.BattleCommands().Register(kThunderCommandId, spec));
        if (scenario == Scenario::DrainBefore)
        {
            REQUIRE(runtime.AddTP(0x100U, -1).error == MapRuntimeError::None);
        }
        else if (scenario == Scenario::DrainDuring)
        {
            lua.onPrepare = [&runtime]
            {
                REQUIRE(runtime.AddTP(0x100U, -1).error == MapRuntimeError::None);
            };
        }
        else if (scenario == Scenario::HandlerFailure)
        {
            lua.outcome = PendingSpellRuntime::Outcome::Failed;
        }
        else if (scenario == Scenario::InvalidAction)
        {
            lua.outcome = PendingSpellRuntime::Outcome::InvalidAction;
        }
        else if (scenario == Scenario::JobDuring)
        {
            lua.onPrepare = [&character]
            {
                character.currentJob = bahamut::ClassIdFromValue(1U);
            };
        }
        const bool success = scenario == Scenario::Aoe;
        const auto result  = runtime.TickBattleCommandsAt(0x100U, 100000U);
        REQUIRE(result.Succeeded());
        CHECK(result.finalized == success);
        CHECK(lua.calls == (success ? 2U : scenario == Scenario::DrainBefore ? 0U
                                                                             : 1U));
        CHECK(character.parameters.mp == (success ? 0U : 26U));
        CHECK(character.parameters.tp == (success ? 500U : scenario == Scenario::DrainBefore || scenario == Scenario::DrainDuring ? 999U
                                                                                                                                  : 1000U));
        CHECK(runtime.Mobs().Get(0x500U)->hp == (success ? 900U : 1000U));
        CHECK(character.statusEffects.size() == (success ? 0U : 1U));
        if (!success)
        {
            const auto* prior = session->StatusEffects().Get(ToEffectId(23254U));
            REQUIRE(prior != nullptr);
            CHECK(prior->instanceGeneration == priorGeneration);
            CHECK(prior->magnitude == 12U);
            CHECK(prior->sourceActorId == character.id);
        }
        CHECK(session->battleCommandReadyAt.contains(kThunderCommandId) == success);
        CHECK(session->lastBattleCommandId == (success ? kThunderCommandId : 0U));
        CHECK(session->activeBattleCommand.CurrentState() == BattleCommandState::Idle);
        CHECK(HasPlayerCastStateValues(result.clientSends, character.id, 0U, 0U));
        CHECK(CountPlayerChantStates(result.clientSends, character.id, 0U) == 1U);
        std::size_t paidSnapshots = 0U;
        std::size_t paidIndex     = result.clientSends.size();
        std::size_t resultIndex   = result.clientSends.size();
        for (std::size_t index = 0U; index < result.clientSends.size(); ++index)
        {
            const auto& packet = result.clientSends[index];
            if (packet.header.sourceId != character.id)
            {
                continue;
            }
            const auto tp = FindProperty(packet, "charaWork.parameterTemp.tp");
            if (tp.has_value())
            {
                ++paidSnapshots;
                paidIndex = std::min(paidIndex, index);
                REQUIRE(tp->size == sizeof(std::uint16_t));
                CHECK(ReadUInt16At(packet.payload, tp->valueOffset) == 500U);
                const auto mp = FindProperty(packet, "charaWork.parameterSave.mp");
                REQUIRE(mp.has_value());
                REQUIRE(mp->size == sizeof(std::uint16_t));
                CHECK(ReadUInt16At(packet.payload, mp->valueOffset) == 0U);
            }
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX00) ||
                HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01))
            {
                resultIndex = std::min(resultIndex, index);
            }
        }
        CHECK(paidSnapshots == (success ? 1U : 0U));
        CHECK((success ? paidIndex < resultIndex : resultIndex == result.clientSends.size()));
        if (success)
        {
            CHECK(runtime.Mobs().Get(0x501U)->hp == 900U);
        }
        const auto calls    = lua.calls;
        const auto mpAfter  = character.parameters.mp;
        const auto tpAfter  = character.parameters.tp;
        const auto repeated = runtime.TickBattleCommandsAt(0x100U, 200000U);
        CHECK_FALSE(repeated.finalized);
        CHECK(repeated.clientSends.empty());
        CHECK(lua.calls == calls);
        CHECK(character.parameters.mp == mpAfter);
        CHECK(character.parameters.tp == tpAfter);
        CHECK(runtime.Mobs().Get(0x500U)->hp == (success ? 900U : 1000U));
    }
}

TEST_CASE("A zero quoted magic leaves below-floor TP untouched", "[map][battle][resources][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
    auto& [fixture, zones, lua, runtime] = primed;
    auto* session                        = runtime.Sessions().GetSession(0x100U);
    REQUIRE(session != nullptr);
    auto& character         = *session->character;
    character.actorState    = bahamut::protocol::map::kSetActorStateActive;
    character.parameters.hp = character.parameters.hpMax = 100U;
    character.parameters.mp                              = 26U;
    character.parameters.mpMax                           = 100U;
    character.parameters.tp                              = 0U;
    MapActorModifierState floor;
    floor.actorId    = character.id;
    floor.modifierId = 116U; // MINIMUM_TP_LOCK
    floor.value      = 1000;
    session->actorModifiers.push_back(floor);
    auto& mob     = runtime.Mobs().GetOrCreate(0x500U);
    mob.actorId   = 0x500U;
    mob.classId   = 2201407U;
    mob.zoneId    = session->zoneId;
    mob.isHostile = true;
    mob.hp = mob.hpMax = 1000U;
    mob.position       = character.position;
    const auto spec    = MakeThunderSpec();
    REQUIRE(spec.tpCost == 0U);
    REQUIRE(runtime.BattleCommands().Register(kThunderCommandId, spec));
    REQUIRE(runtime.CastBattleCommand(0x100U, kThunderCommandId, 0x500U, 1000U).Succeeded());
    REQUIRE(session->activeBattleCommand.CurrentRequest().nominalTpQuote == std::optional<std::uint32_t>{ 0U });
    const auto completed = runtime.TickBattleCommandsAt(0x100U, 100000U);
    REQUIRE(completed.finalized);
    CHECK(lua.calls == 1U);
    CHECK(character.parameters.mp == 0U);
    CHECK(character.parameters.tp == 0U);
    CHECK(mob.hp == 900U);
    const auto repeated = runtime.TickBattleCommandsAt(0x100U, 200000U);
    CHECK_FALSE(repeated.finalized);
    CHECK(repeated.clientSends.empty());
    CHECK(lua.calls == 1U);
    CHECK(character.parameters.tp == 0U);
}

TEST_CASE("Guarded additional weaponskills publish their TP debit once", "[map][battle][class-actions][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
    auto& [fixture, zones, lua, runtime] = primed;
    auto* session                        = runtime.Sessions().GetSession(0x100);
    REQUIRE(session != nullptr);
    auto& character                     = *session->character;
    character.parameters.mainSkill      = bahamut::ClassId::Mrd;
    character.parameters.mainSkillLevel = 50;
    character.classLevels.mrd           = 50;
    character.classLevels.gla           = 50;
    character.currentJob                = bahamut::kNoClassId;
    character.parameters.hp             = 100;
    character.parameters.hpMax          = 100;
    character.parameters.tp             = 1500;
    character.actorState                = bahamut::protocol::map::kSetActorStateActive;
    character.hotbar.classId            = bahamut::ClassId::Mrd;
    character.hotbar.entries            = { { 2, 27150, 0, 10 } };
    auto& mob                           = runtime.Mobs().GetOrCreate(0x500);
    mob.actorId                         = 0x500;
    mob.classId                         = 2201407;
    mob.zoneId                          = session->zoneId;
    mob.isHostile                       = true;
    mob.hp = mob.hpMax = 1000;
    mob.position       = character.position;
    runtime.Commands().availabilityIndex.Add(bahamut::ClassId::Gla, 1, 27150);
    BattleCommandSpec spec;
    spec.commandType   = BattleCommandType::WeaponSkill;
    spec.mainTarget    = 768;
    spec.scriptName    = "actions/weaponskills/fast_blade";
    spec.tpCost        = 1000;
    spec.recastSeconds = 10;
    runtime.BattleCommands().Register(27150, spec);
    REQUIRE(runtime.CastBattleCommand(0x100, 27150, 0x500, 1000).Succeeded());
    REQUIRE(session->activeBattleCommand.CurrentRequest().validCasterHandle.has_value());
    REQUIRE(session->activeBattleCommand.CurrentRequest().validTargetHandle.has_value());
    CHECK(character.parameters.tp == 1500);
    const auto result = runtime.TickBattleCommandsAt(0x100, 5000);
    REQUIRE(result.finalized);
    CHECK(lua.calls == 1U);
    CHECK(character.parameters.tp == 500);
    CHECK(mob.hp == 900);
    std::size_t tpSnapshots = 0;
    for (const auto& packet : result.clientSends)
    {
        const auto tp = FindProperty(packet, "charaWork.parameterTemp.tp");
        if (packet.header.sourceId == character.id && tp.has_value())
        {
            ++tpSnapshots;
            CHECK(ReadUInt16At(packet.payload, tp->valueOffset) == 500);
            CHECK(FindProperty(packet, "charaWork.parameterSave.hp[0]").has_value());
            CHECK(FindProperty(packet, "charaWork.parameterSave.mp").has_value());
        }
    }
    CHECK(tpSnapshots == 1);
    CHECK_FALSE(runtime.TickBattleCommandsAt(0x100, 100000).finalized);
    CHECK(character.parameters.tp == 500);
}

TEST_CASE("Catalog Decoy quotes active Archer bands and preserves held admission", "[map][battle][abilities][resources][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    const auto abilities = LoadAbilitiesList();
    const auto decoy     = std::find_if(abilities.begin(), abilities.end(), [](const Ability& ability)
                                        {
                                        return ability.id == 27222U;
                                        });
    REQUIRE(decoy != abilities.end());
    CHECK(decoy->classId == 7U);
    CHECK(decoy->level == 2U);
    CHECK(decoy->battle.commandType == BattleCommandType::Ability);
    CHECK(decoy->battle.scriptName == "actions/abilities/decoy");
    CHECK(decoy->battle.mpCost == 100U);
    CHECK(decoy->battle.tpCost == 0U);
    CHECK(decoy->battle.castTimeMs == 0U);
    CHECK(decoy->battle.recastSeconds == 90U);
    CHECK(decoy->battle.mainTarget == 31U);
    const std::array<std::pair<std::uint16_t, std::uint32_t>, 10> quotes = { { { 2U, 12U }, { 10U, 20U }, { 11U, 22U }, { 20U, 40U }, { 21U, 44U }, { 30U, 80U }, { 31U, 87U }, { 40U, 150U }, { 41U, 163U }, { 50U, 280U } } };
    for (const auto& [level, payable] : quotes)
    {
        CAPTURE(level, payable);
        PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
        auto& [fixture, zones, lua, runtime] = primed;
        auto* session                        = runtime.Sessions().GetSession(0x100U);
        REQUIRE(session != nullptr);
        auto& character                     = *session->character;
        character.parameters.hp             = 100U;
        character.actorState                = bahamut::protocol::map::kSetActorStateActive;
        character.parameters.mainSkill      = bahamut::ClassId::Arc;
        character.parameters.mainSkillLevel = level;
        character.classLevels.arc           = 50U;
        character.currentJob                = bahamut::kNoClassId;
        character.parameters.mp             = 1000U;
        character.parameters.mpMax          = 1000U;
        character.parameters.tp             = 0U;
        runtime.Commands()                  = LoadCommandAcquisition();
        REQUIRE(runtime.BattleCommands().Register(decoy->id, decoy->battle));
        REQUIRE(runtime.CastBattleCommand(0x100U, 27222U, character.id, 1000U).Succeeded());
        const auto& request = session->activeBattleCommand.CurrentRequest();
        CHECK(request.effectiveMpQuote == std::optional<std::uint32_t>{ payable });
        CHECK_FALSE(request.nominalTpQuote.has_value());
        CHECK(request.validLevel == level);
        CHECK(character.parameters.mp == 1000U);
        CHECK(character.parameters.tp == 0U);
        CHECK(session->activeBattleCommand.CurrentState() == BattleCommandState::Animating);
        CHECK(session->activeBattleCommand.CastDurationMs() == 0U);
        CHECK(lua.calls == 0U);
    }
    enum class Admission
    {
        BelowUnlock,
        Unacquired,
        AboveFifty,
        CrossClass
    };
    for (const Admission admission : { Admission::BelowUnlock, Admission::Unacquired, Admission::AboveFifty, Admission::CrossClass })
    {
        CAPTURE(admission);
        PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
        auto& [fixture, zones, lua, runtime] = primed;
        auto* session                        = runtime.Sessions().GetSession(0x100U);
        REQUIRE(session != nullptr);
        auto& character                     = *session->character;
        character.parameters.hp             = 100U;
        character.actorState                = bahamut::protocol::map::kSetActorStateActive;
        character.parameters.mainSkill      = admission == Admission::CrossClass ? bahamut::ClassId::Cnj : bahamut::ClassId::Arc;
        character.parameters.mainSkillLevel = admission == Admission::BelowUnlock  ? 1U
                                              : admission == Admission::AboveFifty ? 51U
                                                                                   : 20U;
        character.classLevels.arc           = admission == Admission::Unacquired ? 1U : 50U;
        character.classLevels.cnj           = 20U;
        character.currentJob                = bahamut::kNoClassId;
        const bool held                     = admission == Admission::AboveFifty || admission == Admission::CrossClass;
        character.parameters.mp             = held ? 0U : 1000U;
        character.parameters.mpMax          = 1000U;
        character.hotbar.classId            = character.parameters.mainSkill;
        character.hotbar.entries            = { { 4U, 27222U, 0U } };
        runtime.Commands()                  = LoadCommandAcquisition();
        REQUIRE(runtime.BattleCommands().Register(decoy->id, decoy->battle));
        const auto result = runtime.CastBattleCommand(0x100U, 27222U, character.id, 1000U);
        CHECK(result.Succeeded() == held);
        CHECK(result.error == (held ? MapCastBattleCommandError::None : MapCastBattleCommandError::CommandNotAvailable));
        CHECK_FALSE(session->activeBattleCommand.CurrentRequest().effectiveMpQuote.has_value());
        CHECK_FALSE(session->activeBattleCommand.CurrentRequest().nominalTpQuote.has_value());
        CHECK(lua.calls == 0U);
        CHECK(character.parameters.mp == (held ? 0U : 1000U));
        CHECK_FALSE(session->battleCommandReadyAt.contains(27222U));
    }
}

TEST_CASE("A quoted Decoy retains eligibility and one debit across preparation", "[map][battle][abilities][resources][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    const auto abilities = LoadAbilitiesList();
    const auto decoy     = std::find_if(abilities.begin(), abilities.end(), [](const Ability& ability)
                                        {
                                        return ability.id == 27222U;
                                        });
    REQUIRE(decoy != abilities.end());
    enum class Scenario
    {
        Success,
        PendingPool,
        DrainBefore,
        DrainDuring,
        ClassBefore,
        ClassDuring,
        BelowBefore,
        BelowDuring,
        AboveBefore,
        AboveDuring,
        JobBefore,
        JobDuring,
        BoundaryBefore,
        BoundaryDuring,
        AcquisitionBefore,
        AcquisitionDuring,
        Interrupted,
        HandlerFailure,
        InvalidAction
    };
    for (const Scenario scenario : { Scenario::Success, Scenario::PendingPool, Scenario::DrainBefore, Scenario::DrainDuring, Scenario::ClassBefore, Scenario::ClassDuring, Scenario::BelowBefore, Scenario::BelowDuring, Scenario::AboveBefore, Scenario::AboveDuring, Scenario::JobBefore, Scenario::JobDuring, Scenario::BoundaryBefore, Scenario::BoundaryDuring, Scenario::AcquisitionBefore, Scenario::AcquisitionDuring, Scenario::Interrupted, Scenario::HandlerFailure, Scenario::InvalidAction })
    {
        CAPTURE(scenario);
        PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
        auto& [fixture, zones, lua, runtime] = primed;
        auto* session                        = runtime.Sessions().GetSession(0x100U);
        REQUIRE(session != nullptr);
        auto& character                     = *session->character;
        character.actorState                = bahamut::protocol::map::kSetActorStateActive;
        character.parameters.mainSkill      = bahamut::ClassId::Arc;
        character.parameters.mainSkillLevel = character.classLevels.arc = 20U;
        character.classLevels.cnj                                       = 20U;
        character.currentJob                                            = bahamut::kNoClassId;
        character.parameters.hp = character.parameters.hpMax = 100U;
        character.parameters.mpMax                           = 100U;
        const bool drained                                   = scenario == Scenario::DrainBefore || scenario == Scenario::DrainDuring;
        character.parameters.mp                              = drained ? 40U : 80U;
        character.parameters.tp                              = 0U;
        character.statusEffects.clear();
        session->StatusEffects().RemoveAll();
        character.hotbar.classId = bahamut::ClassId::Arc;
        character.hotbar.entries = { { 4U, 27222U, 0U } };
        session->actorModifiers.push_back({ character.id, 116U, 1000 });
        runtime.Commands() = LoadCommandAcquisition();
        REQUIRE(runtime.BattleCommands().Register(decoy->id, decoy->battle));
        REQUIRE(runtime.AddActorStatusEffect(0x100U, character.id, 223254U, 1U, 12U, 180U, 0U, character.id).Succeeded());
        const auto* prior = session->StatusEffects().Get(ToEffectId(23254U));
        REQUIRE(prior != nullptr);
        const StatusEffect priorStatus = *prior;
        lua.statusToRemove             = 223254U;
        lua.statusToAdd                = 223108U;
        REQUIRE(runtime.CastBattleCommand(0x100U, 27222U, character.id, 1000U).Succeeded());
        CHECK(session->activeBattleCommand.CurrentRequest().effectiveMpQuote == std::optional<std::uint32_t>{ 40U });
        CHECK_FALSE(session->activeBattleCommand.CurrentRequest().nominalTpQuote.has_value());
        CHECK(character.parameters.mp == (drained ? 40U : 80U));
        const auto early = runtime.TickBattleCommandsAt(0x100U, 1002U);
        CHECK_FALSE(early.finalized);
        CHECK(lua.calls == 0U);
        auto repriced   = decoy->battle;
        repriced.mpCost = 200U;
        REQUIRE(runtime.BattleCommands().Register(decoy->id, repriced));
        const auto invalidate = [&]
        {
            if (drained)
            {
                REQUIRE(runtime.AddMP(0x100U, -1).error == MapRuntimeError::None);
            }
            else if (scenario == Scenario::ClassBefore || scenario == Scenario::ClassDuring)
            {
                character.parameters.mainSkill = bahamut::ClassId::Cnj;
                character.hotbar.classId       = bahamut::ClassId::Cnj;
            }
            else if (scenario == Scenario::BelowBefore || scenario == Scenario::BelowDuring)
            {
                character.parameters.mainSkillLevel = 1U;
            }
            else if (scenario == Scenario::AboveBefore || scenario == Scenario::AboveDuring)
            {
                character.parameters.mainSkillLevel = 51U;
            }
            else if (scenario == Scenario::JobBefore || scenario == Scenario::JobDuring)
            {
                character.currentJob = bahamut::ClassId::Brd;
            }
            else if (scenario == Scenario::BoundaryBefore || scenario == Scenario::BoundaryDuring)
            {
                ++session->currentContentGroupId;
            }
            else if (scenario == Scenario::AcquisitionBefore || scenario == Scenario::AcquisitionDuring)
            {
                character.classLevels.arc = 1U;
            }
        };
        const bool before = scenario == Scenario::DrainBefore || scenario == Scenario::ClassBefore ||
                            scenario == Scenario::BelowBefore || scenario == Scenario::AboveBefore ||
                            scenario == Scenario::JobBefore || scenario == Scenario::BoundaryBefore ||
                            scenario == Scenario::AcquisitionBefore;
        const bool during = scenario == Scenario::DrainDuring || scenario == Scenario::ClassDuring ||
                            scenario == Scenario::BelowDuring || scenario == Scenario::AboveDuring ||
                            scenario == Scenario::JobDuring || scenario == Scenario::BoundaryDuring ||
                            scenario == Scenario::AcquisitionDuring;
        if (before)
        {
            invalidate();
        }
        else if (during)
        {
            lua.onPrepare = invalidate;
        }
        else if (scenario == Scenario::Interrupted)
        {
            session->activeBattleCommand.Interrupt(4000U);
        }
        else if (scenario == Scenario::HandlerFailure)
        {
            lua.outcome = PendingSpellRuntime::Outcome::Failed;
        }
        else if (scenario == Scenario::InvalidAction)
        {
            lua.outcome = PendingSpellRuntime::Outcome::InvalidAction;
        }
        else if (scenario == Scenario::PendingPool)
        {
            lua.pendingMp = 90U;
        }
        const bool success = scenario == Scenario::Success || scenario == Scenario::PendingPool;
        const auto result  = runtime.TickBattleCommandsAt(0x100U, 100000U);
        REQUIRE(result.Succeeded());
        CHECK(result.finalized == success);
        CHECK(lua.calls == (before || scenario == Scenario::Interrupted ? 0U : 1U));
        const std::uint16_t expectedMp = success ? (scenario == Scenario::PendingPool ? 50U : 40U) : drained ? 39U
                                                                                                             : 80U;
        CHECK(character.parameters.mp == expectedMp);
        CHECK(character.parameters.hp == 100U);
        CHECK(character.parameters.tp == 0U);
        CHECK(session->battleCommandReadyAt.contains(27222U) == success);
        // An ability neither opens nor breaks a combo chain, so it records nothing.
        CHECK(session->lastBattleCommandId == 0U);
        CHECK(session->activeBattleCommand.CurrentState() == BattleCommandState::Idle);
        const auto* retained = session->StatusEffects().Get(ToEffectId(23254U));
        const auto* granted  = session->StatusEffects().Get(ToEffectId(23108U));
        if (success)
        {
            CHECK(retained == nullptr);
            REQUIRE(granted != nullptr);
            CHECK(granted->sourceActorId == character.id);
            CHECK(granted->durationMs == 60000U);
        }
        else
        {
            REQUIRE(retained != nullptr);
            CHECK(retained->instanceGeneration == priorStatus.instanceGeneration);
            CHECK(retained->sourceActorId == priorStatus.sourceActorId);
            CHECK(retained->magnitude == priorStatus.magnitude);
            CHECK(retained->appliedAt == priorStatus.appliedAt);
            CHECK(retained->durationMs == priorStatus.durationMs);
            CHECK(granted == nullptr);
            CHECK(character.statusEffects.size() == 1U);
        }
        std::size_t poolSnapshots  = 0U;
        std::size_t finalSnapshots = 0U;
        std::size_t feedback       = 0U;
        for (const auto& packet : result.clientSends)
        {
            if (packet.header.sourceId != character.id)
            {
                continue;
            }
            const auto mp = FindProperty(packet, "charaWork.parameterSave.mp");
            if (mp.has_value())
            {
                ++poolSnapshots;
                REQUIRE(mp->size == sizeof(std::uint16_t));
                const auto value = ReadUInt16At(packet.payload, mp->valueOffset);
                finalSnapshots += value == expectedMp;
                CHECK((value == expectedMp || (scenario == Scenario::PendingPool && value == 90U)));
                const auto tp = FindProperty(packet, "charaWork.parameterTemp.tp");
                REQUIRE(tp.has_value());
                CHECK(ReadUInt16At(packet.payload, tp->valueOffset) == 0U);
            }
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX00) ||
                HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01))
            {
                ++feedback;
            }
        }
        CHECK(poolSnapshots == (success ? scenario == Scenario::PendingPool ? 2U : 1U : 0U));
        CHECK(finalSnapshots == (success ? 1U : 0U));
        CHECK(feedback == (success ? 1U : 0U));
        const auto calls            = lua.calls;
        const auto statusGeneration = success ? granted->instanceGeneration : retained->instanceGeneration;
        const auto repeated         = runtime.TickBattleCommandsAt(0x100U, 200000U);
        CHECK_FALSE(repeated.finalized);
        CHECK(repeated.clientSends.empty());
        CHECK(lua.calls == calls);
        CHECK(character.parameters.mp == expectedMp);
        CHECK(character.parameters.tp == 0U);
        const auto* remaining = session->StatusEffects().Get(ToEffectId(success ? 23108U : 23254U));
        REQUIRE(remaining != nullptr);
        CHECK(remaining->instanceGeneration == statusGeneration);
    }
}

TEST_CASE("Catalog Life Surge charges its raw TP once on finalization", "[map][battle][abilities][resources][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    const auto abilities = LoadAbilitiesList();
    const auto lifeSurge = std::find_if(abilities.begin(), abilities.end(), [](const Ability& ability)
                                        {
                                            return ability.id == 27262U;
                                        });
    REQUIRE(lifeSurge != abilities.end());
    CHECK(lifeSurge->classId == static_cast<std::uint8_t>(bahamut::ClassId::Lnc));
    CHECK(lifeSurge->level == 22U);
    CHECK(lifeSurge->battle.commandType == BattleCommandType::Ability);
    CHECK(lifeSurge->battle.mpCost == 0U);
    CHECK(lifeSurge->battle.tpCost == 250U);
    enum class Scenario
    {
        Success,
        Short,
        DrainBefore,
        DrainDuring
    };
    for (const Scenario scenario : { Scenario::Success, Scenario::Short, Scenario::DrainBefore, Scenario::DrainDuring })
    {
        CAPTURE(scenario);
        PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
        auto& [fixture, zones, lua, runtime] = primed;
        auto* session                        = runtime.Sessions().GetSession(0x100U);
        REQUIRE(session != nullptr);
        auto& character                     = *session->character;
        character.actorState                = bahamut::protocol::map::kSetActorStateActive;
        character.parameters.mainSkill      = bahamut::ClassId::Lnc;
        character.parameters.mainSkillLevel = character.classLevels.lnc = 30U;
        character.currentJob                                            = bahamut::kNoClassId;
        character.parameters.hp = character.parameters.hpMax = 100U;
        character.parameters.mp = character.parameters.mpMax = 100U;
        character.parameters.tp                              = scenario == Scenario::Short ? 249U : 400U;
        character.hotbar.classId                             = bahamut::ClassId::Lnc;
        character.hotbar.entries                             = { { 4U, 27262U, 0U } };
        runtime.Commands()                                   = LoadCommandAcquisition();
        REQUIRE(runtime.BattleCommands().Register(lifeSurge->id, lifeSurge->battle));
        const auto cast = runtime.CastBattleCommand(0x100U, 27262U, character.id, 1000U);
        if (scenario == Scenario::Short)
        {
            CHECK(cast.error == MapCastBattleCommandError::InsufficientTp);
            CHECK(character.parameters.tp == 249U);
            CHECK(lua.calls == 0U);
            CHECK_FALSE(session->battleCommandReadyAt.contains(27262U));
            continue;
        }
        REQUIRE(cast.Succeeded());
        CHECK(session->activeBattleCommand.CurrentRequest().nominalTpQuote == std::optional<std::uint32_t>{ 250U });
        CHECK_FALSE(session->activeBattleCommand.CurrentRequest().effectiveMpQuote.has_value());
        CHECK(character.parameters.tp == 400U);
        const auto drain = [&]
        {
            REQUIRE(runtime.AddTP(0x100U, -151).error == MapRuntimeError::None);
        };
        if (scenario == Scenario::DrainBefore)
        {
            drain();
        }
        else if (scenario == Scenario::DrainDuring)
        {
            lua.onPrepare = drain;
        }
        const bool success = scenario == Scenario::Success;
        const auto result  = runtime.TickBattleCommandsAt(0x100U, 100000U);
        REQUIRE(result.Succeeded());
        CHECK(result.finalized == success);
        CHECK(lua.calls == (scenario == Scenario::DrainBefore ? 0U : 1U));
        const std::uint16_t expectedTp = success ? 150U : 249U;
        CHECK(character.parameters.tp == expectedTp);
        CHECK(character.parameters.mp == 100U);
        CHECK(session->battleCommandReadyAt.contains(27262U) == success);
        CHECK(session->activeBattleCommand.CurrentState() == BattleCommandState::Idle);
        const auto repeated = runtime.TickBattleCommandsAt(0x100U, 200000U);
        CHECK_FALSE(repeated.finalized);
        CHECK(character.parameters.tp == expectedTp);
    }
}

TEST_CASE("Pending player input waits through resolution and uses current native gates", "[map][battle][pending-input][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    enum class Scenario
    {
        Complete,
        RecastChanged,
        ResourceChanged,
        Interrupted
    };
    for (const auto type : { BattleCommandType::Ability, BattleCommandType::Magic, BattleCommandType::WeaponSkill })
    {
        for (const auto scenario : { Scenario::Complete, Scenario::RecastChanged, Scenario::ResourceChanged, Scenario::Interrupted })
        {
            // Generic abilities have no invented resource cost. Their negative
            // branch is the existing per-command recast owner instead.
            if (type == BattleCommandType::Ability && scenario == Scenario::ResourceChanged)
            {
                continue;
            }
            CAPTURE(type, scenario);
            PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
            auto& [fixture, zones, lua, runtime] = primed;
            auto* session                        = runtime.Sessions().GetSession(0x100U);
            REQUIRE(session != nullptr);
            auto& character         = *session->character;
            session->zoneInComplete = true;
            session->updatesLocked  = false;
            character.actorState    = bahamut::protocol::map::kSetActorStateActive;
            character.parameters.hp = character.parameters.hpMax = 500U;
            character.parameters.mp = character.parameters.mpMax = 300U;
            character.parameters.tp                              = 2000U;
            auto& mob                                            = runtime.Mobs().GetOrCreate(0x500U);
            mob.actorId                                          = 0x500U;
            mob.classId                                          = 2201407U;
            mob.zoneId                                           = session->zoneId;
            mob.isHostile                                        = true;
            mob.hp = mob.hpMax   = 1000U;
            mob.position         = character.position;
            auto firstSpec       = MakeThunderSpec();
            firstSpec.castTimeMs = 2000U;
            runtime.BattleCommands().Register(kThunderCommandId, firstSpec);
            const std::uint16_t pendingId = type == BattleCommandType::Magic ? 27355U : type == BattleCommandType::Ability ? 21001U
                                                                                                                           : 11001U;
            BattleCommandSpec   pendingSpec;
            pendingSpec.commandType = type;
            pendingSpec.scriptName  = type == BattleCommandType::Magic ? "actions/spells/stone" : type == BattleCommandType::Ability ? "actions/abilities/second_wind"
                                                                                                                                     : "actions/weaponskills/whirlwind";
            pendingSpec.mainTarget  = 768U;
            pendingSpec.mpCost      = type == BattleCommandType::Magic ? 30U : 0U;
            pendingSpec.tpCost      = type == BattleCommandType::WeaponSkill ? 400U : 0U;
            pendingSpec.castTimeMs  = type == BattleCommandType::Magic ? 2000U : 0U;
            runtime.BattleCommands().Register(pendingId, pendingSpec);
            runtime.Commands().availabilityIndex.Add(bahamut::ClassId::Thm, 1U, pendingId);
            const auto first = runtime.ProcessCommandRequest(0x100U, kThunderCommandId, 0x500U, 1000U);
            REQUIRE(first.Succeeded());
            CHECK(first.admission == MapBattleCommandAdmission::Started);
            const auto firstQuote = session->activeBattleCommand.CurrentRequest().effectiveMpQuote;
            REQUIRE(firstQuote.has_value());
            const auto replaced = runtime.ProcessCommandRequest(0x100U, kThunderCommandId, 0x500U, 1400U);
            REQUIRE(replaced.Succeeded());
            CHECK(replaced.admission == MapBattleCommandAdmission::Buffered);
            const auto buffered = runtime.ProcessCommandRequest(0x100U, pendingId, 0x500U, 1500U);
            REQUIRE(buffered.Succeeded());
            CHECK(buffered.admission == MapBattleCommandAdmission::Buffered);
            CHECK(buffered.clientSends.empty());
            CHECK(character.parameters.mp == 300U);
            CHECK(character.parameters.tp == 2000U);
            CHECK(lua.calls == 0U);
            // An invalid later press leaves the last valid input intact.
            CHECK_FALSE(runtime.ProcessCommandRequest(0x100U, 0xFFFFU, 0x500U, 1600U).Succeeded());
            CHECK(session->activeBattleCommand.HasPendingPlayerCommand());
            // A waiting input has not frozen the catalog price. Normal native
            // admission quotes the current Stone row after Thunder completes.
            pendingSpec.mpCost = type == BattleCommandType::Magic ? 45U : 0U;
            runtime.BattleCommands().Register(pendingId, pendingSpec);
            if (scenario == Scenario::RecastChanged)
            {
                session->battleCommandReadyAt[pendingId] = 100000U;
            }
            if (scenario == Scenario::ResourceChanged)
            {
                if (type == BattleCommandType::Magic)
                {
                    character.parameters.mp = static_cast<std::uint16_t>(*firstQuote + 15U);
                }
                else
                {
                    character.parameters.tp = 399U;
                }
            }
            if (scenario == Scenario::Interrupted)
            {
                session->activeBattleCommand.Interrupt(1700U);
                CHECK_FALSE(session->activeBattleCommand.HasPendingPlayerCommand());
            }
            bool nestedInputBuffered = false;
            lua.onPrepare            = [&]
            {
                if (lua.calls == 1U && scenario == Scenario::Complete)
                {
                    const auto nestedInput = runtime.ProcessCommandRequest(0x100U, pendingId, 0x500U, 3000U);
                    nestedInputBuffered    = nestedInput.Succeeded() &&
                                             nestedInput.admission == MapBattleCommandAdmission::Buffered;
                    CHECK(session->activeBattleCommand.CurrentRequest().commandId == kThunderCommandId);
                    const auto nestedTick = runtime.TickBattleCommandsAt(0x100U, 3000U);
                    CHECK_FALSE(nestedTick.finalized);
                    CHECK(lua.calls == 1U);
                }
            };
            const auto firstTick = runtime.TickBattleCommandsAt(0x100U, 3000U);
            CHECK(firstTick.Succeeded());
            auto tick = firstTick;
            if (scenario != Scenario::Interrupted)
            {
                // The first result holds the 1000 ms floor, so the waiting
                // input drains at 4000.
                CHECK(session->activeBattleCommand.HasPendingPlayerCommand());
                CHECK(lua.calls == 1U);
                const auto floorTick = runtime.TickBattleCommandsAt(0x100U, 3999U);
                CHECK_FALSE(floorTick.finalized);
                CHECK(session->activeBattleCommand.HasPendingPlayerCommand());
                const auto drainTick = runtime.TickBattleCommandsAt(0x100U, 4000U);
                CHECK(drainTick.Succeeded());
                tick.clientSends.insert(tick.clientSends.end(), drainTick.clientSends.begin(), drainTick.clientSends.end());
            }
            CHECK_FALSE(session->activeBattleCommand.HasPendingPlayerCommand());
            if (scenario == Scenario::Interrupted)
            {
                CHECK_FALSE(tick.finalized);
                CHECK(lua.calls == 0U);
                CHECK(mob.hp == 1000U);
            }
            else if (scenario != Scenario::Complete)
            {
                CHECK(firstTick.finalized);
                CHECK(lua.calls == 1U);
                CHECK(mob.hp == 900U);
                const auto refused = runtime.TickBattleCommandsAt(0x100U, 200000U);
                CHECK_FALSE(refused.finalized);
                CHECK(lua.calls == 1U);
            }
            else
            {
                CHECK(nestedInputBuffered);
                CHECK(HasPlayerCastStateValues(tick.clientSends, character.id, 0U, 0U));
                if (type == BattleCommandType::Magic)
                {
                    CHECK(lua.calls == 1U);
                    CHECK(session->activeBattleCommand.CurrentState() == BattleCommandState::Casting);
                    CHECK(session->activeBattleCommand.CurrentRequest().commandId == pendingId);
                    CHECK(session->activeBattleCommand.CurrentRequest().effectiveMpQuote ==
                          std::optional<std::uint32_t>{ 16U });
                    CHECK(character.parameters.mp == 300U - *firstQuote);
                    CHECK(HasPlayerCastStateStart(tick.clientSends, character.id, pendingId));
                    const auto next = runtime.TickBattleCommandsAt(0x100U, 6000U);
                    CHECK(next.finalized);
                    CHECK(lua.calls == 2U);
                    CHECK(character.parameters.mp == 300U - *firstQuote - 16U);
                }
                else
                {
                    CHECK(lua.calls == 2U);
                    CHECK(character.parameters.mp == 300U - *firstQuote);
                    CHECK(character.parameters.tp == (type == BattleCommandType::WeaponSkill ? 1600U : 2000U));
                }
                CHECK(mob.hp == 800U);
                const auto again = runtime.TickBattleCommandsAt(0x100U, 200000U);
                CHECK_FALSE(again.finalized);
                CHECK(lua.calls == 2U);
                CHECK(mob.hp == 800U);
            }
        }
    }
}

TEST_CASE("Player Ability Magic and Weaponskill results keep a 1000 ms floor", "[map][battle][lockout][map-runtime-battle-command]")
{
    using namespace bahamut::map;

    struct Case
    {
        BattleCommandType type;
        std::uint16_t     firstId;
        std::uint16_t     secondId;
        std::uint64_t     firstResultAt;
    };

    // Tick-driven results land at start + animate (2000 Ability, 1500
    // Weaponskill) or at the end of a 100 ms cast.
    for (const Case& c : { Case{ BattleCommandType::Ability, 21001U, 21002U, 3000U },
                           Case{ BattleCommandType::WeaponSkill, 11001U, 11002U, 2500U },
                           Case{ BattleCommandType::Magic, kThunderCommandId, 27355U, 1100U } })
    {
        CAPTURE(c.type);
        PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
        auto& [fixture, zones, lua, runtime] = primed;
        auto* session                        = runtime.Sessions().GetSession(0x100U);
        REQUIRE(session != nullptr);
        auto& character         = *session->character;
        session->zoneInComplete = true;
        session->updatesLocked  = false;
        character.actorState    = bahamut::protocol::map::kSetActorStateActive;
        character.parameters.hp = character.parameters.hpMax = 500U;
        character.parameters.mp = character.parameters.mpMax = 300U;
        character.parameters.tp                              = 2000U;
        auto& mob                                            = runtime.Mobs().GetOrCreate(0x500U);
        mob.actorId                                          = 0x500U;
        mob.classId                                          = 2201407U;
        mob.zoneId                                           = session->zoneId;
        mob.isHostile                                        = true;
        mob.hp = mob.hpMax = 1000U;
        mob.position       = character.position;

        const auto makeSpec = [&](const bool first)
        {
            if (c.type == BattleCommandType::Magic && first)
            {
                auto spec       = MakeThunderSpec();
                spec.castTimeMs = 100U;
                return spec;
            }
            BattleCommandSpec spec;
            spec.commandType = c.type;
            spec.scriptName  = c.type == BattleCommandType::Magic ? "actions/spells/stone" : c.type == BattleCommandType::Ability ? "actions/abilities/second_wind"
                                                                                                                                  : "actions/weaponskills/whirlwind";
            spec.mainTarget  = 768U;
            spec.mpCost      = c.type == BattleCommandType::Magic ? 30U : 0U;
            spec.tpCost      = c.type == BattleCommandType::WeaponSkill ? 400U : 0U;
            spec.castTimeMs  = c.type == BattleCommandType::Magic ? 100U : 0U;
            return spec;
        };
        runtime.BattleCommands().Register(c.firstId, makeSpec(true));
        runtime.BattleCommands().Register(c.secondId, makeSpec(false));
        runtime.Commands().availabilityIndex.Add(bahamut::ClassId::Thm, 1U, c.firstId);
        runtime.Commands().availabilityIndex.Add(bahamut::ClassId::Thm, 1U, c.secondId);

        const auto first = runtime.ProcessCommandRequest(0x100U, c.firstId, 0x500U, 1000U);
        REQUIRE(first.Succeeded());
        REQUIRE(first.admission == MapBattleCommandAdmission::Started);
        REQUIRE(runtime.TickBattleCommandsAt(0x100U, c.firstResultAt).Succeeded());
        REQUIRE(lua.calls == 1U);

        const std::uint64_t t0    = c.firstResultAt;
        const auto          early = runtime.ProcessCommandRequest(0x100U, c.secondId, 0x500U, t0 + 999U);
        CAPTURE(ToString(early.error));
        REQUIRE(early.Succeeded());
        CHECK(early.admission == MapBattleCommandAdmission::Buffered);
        CHECK(session->activeBattleCommand.HasPendingPlayerCommand());
        static_cast<void>(runtime.TickBattleCommandsAt(0x100U, t0 + 999U));
        CHECK(lua.calls == 1U);
        CHECK(session->activeBattleCommand.HasPendingPlayerCommand());

        static_cast<void>(runtime.TickBattleCommandsAt(0x100U, t0 + 1000U));
        CHECK_FALSE(session->activeBattleCommand.HasPendingPlayerCommand());
        if (c.type == BattleCommandType::Magic)
        {
            // The cast starts at the floor; its result follows the cast time.
            CHECK(session->activeBattleCommand.CurrentState() == BattleCommandState::Casting);
            CHECK(session->activeBattleCommand.CurrentRequest().commandId == c.secondId);
            CHECK(lua.calls == 1U);
        }
        else
        {
            CHECK(lua.calls == 2U);
        }
    }
}

TEST_CASE("A resolution that sends no result holds no result floor", "[map][battle][lockout][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
    auto& [fixture, zones, lua, runtime] = primed;
    auto* session                        = runtime.Sessions().GetSession(0x100U);
    REQUIRE(session != nullptr);
    auto& character         = *session->character;
    session->zoneInComplete = true;
    session->updatesLocked  = false;
    character.actorState    = bahamut::protocol::map::kSetActorStateActive;
    character.parameters.hp = character.parameters.hpMax = 500U;
    character.parameters.mp = character.parameters.mpMax = 300U;
    auto& mob                                            = runtime.Mobs().GetOrCreate(0x500U);
    mob.actorId                                          = 0x500U;
    mob.classId                                          = 2201407U;
    mob.zoneId                                           = session->zoneId;
    mob.isHostile                                        = true;
    mob.hp = mob.hpMax = 1000U;
    mob.position       = character.position;

    auto spec       = MakeThunderSpec();
    spec.castTimeMs = 100U;
    runtime.BattleCommands().Register(kThunderCommandId, spec);
    runtime.Commands().availabilityIndex.Add(bahamut::ClassId::Thm, 1U, kThunderCommandId);

    REQUIRE(runtime.ProcessCommandRequest(0x100U, kThunderCommandId, 0x500U, 1000U).Succeeded());
    // Losing the MP before the cast completes makes the guarded finalization fail
    // inside the resolution, which then sends no result.
    character.parameters.mp = 0U;
    const auto cancelled    = runtime.TickBattleCommandsAt(0x100U, 1100U);
    CHECK(cancelled.Succeeded());
    CHECK_FALSE(cancelled.finalized);
    CHECK(lua.calls == 0U);
    CHECK_FALSE(session->activeBattleCommand.InResultFloor(1101U));

    character.parameters.mp = 300U;
    const auto next         = runtime.ProcessCommandRequest(0x100U, kThunderCommandId, 0x500U, 1101U);
    REQUIRE(next.Succeeded());
    CHECK(next.admission == MapBattleCommandAdmission::Started);
}

TEST_CASE("Completion-time control cancellation releases the player resolver", "[map][battle][resolution-cancel][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const std::uint32_t control : { 223005U, 223013U, 223006U })
    {
        const bool pacified = control == 223013U;
        CAPTURE(control);
        PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
        auto& [fixture, zones, lua, runtime] = primed;
        auto* session                        = runtime.Sessions().GetSession(0x100U);
        REQUIRE(session != nullptr);
        auto& character         = *session->character;
        session->zoneInComplete = true;
        session->updatesLocked  = false;
        character.actorState    = bahamut::protocol::map::kSetActorStateActive;
        character.parameters.hp = character.parameters.hpMax = 500U;
        character.parameters.mp = character.parameters.mpMax = 300U;
        character.parameters.tp                              = 2000U;
        auto& mob                                            = runtime.Mobs().GetOrCreate(0x500U);
        mob.actorId                                          = 0x500U;
        mob.classId                                          = 2201407U;
        mob.zoneId                                           = session->zoneId;
        mob.isHostile                                        = true;
        mob.hp = mob.hpMax            = 1000U;
        mob.position                  = character.position;
        auto spec                     = MakeThunderSpec();
        spec.commandType              = pacified ? BattleCommandType::WeaponSkill : BattleCommandType::Magic;
        spec.scriptName               = pacified ? "actions/weaponskills/whirlwind" : "actions/spells/thunder";
        spec.mainTarget               = 768U;
        spec.castTimeMs               = pacified ? 0U : 2000U;
        spec.mpCost                   = pacified ? 0U : 30U;
        spec.tpCost                   = pacified ? 400U : 0U;
        const std::uint16_t commandId = pacified ? 11001U : kThunderCommandId;
        REQUIRE(runtime.BattleCommands().Register(commandId, spec));
        runtime.Commands().availabilityIndex.Add(bahamut::ClassId::Thm, 1U, commandId);
        const auto first = runtime.ProcessCommandRequest(0x100U, commandId, 0x500U, 1000U);
        REQUIRE(first.Succeeded());
        REQUIRE(first.admission == MapBattleCommandAdmission::Started);
        const auto blocked = StatusEffect::FromCharacterRow(
            { control, 60U, control == 223005U ? 100U : 0U, 0U, 0U, 0U }, 1000U);
        REQUIRE(session->statusEffects.Add(blocked) == AddResult::Applied);
        const auto cancelled = runtime.TickBattleCommandsAt(0x100U, 10000U);
        CHECK(cancelled.Succeeded());
        CHECK_FALSE(cancelled.finalized);
        CHECK_FALSE(session->activeBattleCommand.IsExecuting());
        CHECK_FALSE(session->activeBattleCommand.HasPendingPlayerCommand());
        CHECK(lua.calls == 0U);
        CHECK(mob.hp == 1000U);
        CHECK(character.parameters.mp == 300U);
        CHECK(character.parameters.tp == 2000U);
        if (control == 223006U)
        {
            const auto admission = runtime.ProcessCommandRequest(0x100U, commandId, 0x500U, 10001U);
            CHECK(admission.error == MapCastBattleCommandError::CommandNotAvailable);
            CHECK_FALSE(session->activeBattleCommand.HasPendingPlayerCommand());
            CHECK(character.parameters.mp == 300U);
            CHECK(character.parameters.tp == 2000U);
        }
        REQUIRE(session->statusEffects.Remove(blocked.id));
        const auto following = runtime.ProcessCommandRequest(0x100U, commandId, 0x500U, 10001U);
        REQUIRE(following.Succeeded());
        CHECK(following.admission == MapBattleCommandAdmission::Started);
        const auto completed = runtime.TickBattleCommandsAt(0x100U, 20000U);
        CHECK(completed.Succeeded());
        CHECK(completed.finalized == !pacified);
        CHECK(lua.calls == 1U);
        CHECK(mob.hp == 900U);
        CHECK_FALSE(session->activeBattleCommand.IsExecuting());
    }
}

TEST_CASE("Busy hotbar input retains its pending command", "[map][battle][pending-input][map-runtime-battle-command]")
{
    TestRuntimeHotbarMagicEventStartCommandSlotBusyRefusal();
}

TEST_CASE("Sleep cancels Magic weaponskill and ability before resource writes", "[map][battle][resolution-cancel][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const BattleCommandType commandType : { BattleCommandType::Magic, BattleCommandType::WeaponSkill, BattleCommandType::Ability })
    {
        constexpr std::uint32_t control  = 228001U;
        const bool              pacified = commandType != BattleCommandType::Magic;
        CAPTURE(commandType);
        PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
        auto& [fixture, zones, lua, runtime] = primed;
        auto* session                        = runtime.Sessions().GetSession(0x100U);
        REQUIRE(session != nullptr);
        auto& character         = *session->character;
        session->zoneInComplete = true;
        session->updatesLocked  = false;
        character.actorState    = bahamut::protocol::map::kSetActorStateActive;
        character.parameters.hp = character.parameters.hpMax = 500U;
        character.parameters.mp = character.parameters.mpMax = 300U;
        character.parameters.tp                              = 2000U;
        auto& mob                                            = runtime.Mobs().GetOrCreate(0x500U);
        mob.actorId                                          = 0x500U;
        mob.classId                                          = 2201407U;
        mob.zoneId                                           = session->zoneId;
        mob.isHostile                                        = true;
        mob.hp = mob.hpMax            = 1000U;
        mob.position                  = character.position;
        auto spec                     = MakeThunderSpec();
        spec.commandType              = commandType;
        spec.scriptName               = pacified ? "actions/weaponskills/whirlwind" : "actions/spells/thunder";
        spec.mainTarget               = 768U;
        spec.castTimeMs               = pacified ? 0U : 2000U;
        spec.mpCost                   = pacified ? 0U : 30U;
        spec.tpCost                   = pacified ? 400U : 0U;
        const std::uint16_t commandId = pacified ? 11001U : kThunderCommandId;
        REQUIRE(runtime.BattleCommands().Register(commandId, spec));
        runtime.Commands().availabilityIndex.Add(bahamut::ClassId::Thm, 1U, commandId);
        const auto first = runtime.ProcessCommandRequest(0x100U, commandId, 0x500U, 1000U);
        REQUIRE(first.Succeeded());
        REQUIRE(first.admission == MapBattleCommandAdmission::Started);
        const auto blocked = StatusEffect::FromCharacterRow(
            { control, 60U, control == 223005U ? 100U : 0U, 0U, 0U, 0U }, 1000U);
        REQUIRE(session->statusEffects.Add(blocked) == AddResult::Applied);
        const auto cancelled = runtime.TickBattleCommandsAt(0x100U, 10000U);
        CHECK(cancelled.Succeeded());
        CHECK_FALSE(cancelled.finalized);
        CHECK_FALSE(session->activeBattleCommand.IsExecuting());
        CHECK_FALSE(session->activeBattleCommand.HasPendingPlayerCommand());
        CHECK(lua.calls == 0U);
        CHECK(mob.hp == 1000U);
        CHECK(character.parameters.mp == 300U);
        CHECK(character.parameters.tp == 2000U);
        if constexpr (control == 228001U)
        {
            const auto admission = runtime.ProcessCommandRequest(0x100U, commandId, 0x500U, 10001U);
            CHECK(admission.error == MapCastBattleCommandError::CommandNotAvailable);
            CHECK_FALSE(session->activeBattleCommand.HasPendingPlayerCommand());
            CHECK(character.parameters.mp == 300U);
            CHECK(character.parameters.tp == 2000U);
        }
        REQUIRE(session->statusEffects.Remove(blocked.id));
        const auto following = runtime.ProcessCommandRequest(0x100U, commandId, 0x500U, 10001U);
        REQUIRE(following.Succeeded());
        CHECK(following.admission == MapBattleCommandAdmission::Started);
        const auto completed = runtime.TickBattleCommandsAt(0x100U, 20000U);
        CHECK(completed.Succeeded());
        // An ability's raw TP cost takes the guarded finalization, like a spell's MP.
        CHECK(completed.finalized == (commandType != BattleCommandType::WeaponSkill));
        if (commandType == BattleCommandType::Ability)
        {
            CHECK(character.parameters.tp == 1600U);
        }
        CHECK(lua.calls == 1U);
        CHECK(mob.hp == 900U);
        CHECK_FALSE(session->activeBattleCommand.IsExecuting());
    }
}

TEST_CASE("A player spell applying Sleep diminishes on repeated casts", "[map][battle][status][control][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    bahamut::test::TestChar fixture = bahamut::test::TestChar::Create(MakeCharacter());
    auto                    zones   = MakeZoneRegistry();
    PendingSpellRuntime     lua;
    lua.statusToApplyOnTarget = 228001U;
    lua.resultAmount          = 0U;
    SeededMapRuntime runtime(zones, lua);
    PrimeLoggedInRuntime(runtime);
    auto* session = runtime.Sessions().GetSession(0x100U);
    REQUIRE(session != nullptr);
    auto& character         = *session->character;
    session->zoneInComplete = true;
    session->updatesLocked  = false;
    character.actorState    = bahamut::protocol::map::kSetActorStateActive;
    character.parameters.hp = character.parameters.hpMax = 500U;
    auto& mob                                            = runtime.Mobs().GetOrCreate(0x500U);
    mob.actorId                                          = 0x500U;
    mob.classId                                          = 2201407U;
    mob.zoneId                                           = session->zoneId;
    mob.isHostile                                        = true;
    mob.hp = mob.hpMax = 1000U;
    mob.position       = character.position;
    auto spec          = MakeThunderSpec();
    spec.scriptName    = "actions/spells/sleep";
    spec.mpCost        = 30U;
    spec.castTimeMs    = 2000U;
    spec.mainTarget    = 768U;
    REQUIRE(runtime.BattleCommands().Register(kThunderCommandId, spec));
    runtime.Commands().availabilityIndex.Add(bahamut::ClassId::Thm, 1U, kThunderCommandId);

    // Full, half and quarter of 30 s, then the group is immune.
    constexpr std::array<std::uint32_t, 4> expectedMs{ 30000U, 15000U, 7000U, 7000U };
    std::uint64_t                          now = 1000U;
    for (const std::uint32_t expected : expectedMs)
    {
        CAPTURE(expected);
        character.parameters.mp = character.parameters.mpMax = 300U;
        // Recasts publish against the wall clock; this test steps a fake one.
        session->battleCommandReadyAt.clear();
        const auto cast = runtime.ProcessCommandRequest(0x100U, kThunderCommandId, 0x500U, now);
        INFO(ToString(cast.error));
        REQUIRE(cast.Succeeded());
        const auto done = runtime.TickBattleCommandsAt(0x100U, now + 9000U);
        REQUIRE(done.Succeeded());
        CHECK(done.finalized);
        const StatusEffect* sleep = mob.statusEffects.Get(ToEffectId(28001U));
        REQUIRE(sleep != nullptr);
        CHECK(sleep->durationMs == expected);
        now += 20000U;
    }
    CHECK(lua.calls == 4U);
}

TEST_CASE("Heal enmity splits 0.6 per restored HP across engaged mobs", "[map][battle][enmity][map-runtime-battle-command]")
{
    for (const std::uint32_t mobCount : { 1U, 2U, 0U })
    {
        // Zero mobs stands for the full-HP case: one engaged mob, no HP restored.
        const bool fullHp = mobCount == 0U;
        CAPTURE(mobCount);
        PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
        auto& [fixture, zones, luaRuntime, runtime] = primed;
        luaRuntime.resultAmount                     = 200U;
        auto* caster                                = runtime.Sessions().GetSession(0x100U);
        caster->character->actorState               = bahamut::protocol::map::kSetActorStateActive;
        caster->character->parameters.hpMax         = 1000U;
        caster->character->parameters.hp            = fullHp ? 1000U : 700U;
        caster->character->parameters.mp            = 100U;
        caster->character->parameters.mpMax         = 100U;
        const std::uint32_t healer                  = caster->character->id;
        const std::uint32_t mobs                    = fullHp ? 1U : mobCount;
        for (std::uint32_t index = 0U; index < mobs; ++index)
        {
            auto& mob   = runtime.Mobs().GetOrCreate(0x500U + index);
            mob.actorId = 0x500U + index;
            mob.zoneId  = caster->zoneId;
            mob.hp = mob.hpMax = 1000U;
            mob.enmity.AddEnmity(healer, 10.0);
        }
        auto spec       = *runtime.BattleCommands().Lookup(27346U);
        spec.scriptName = "actions/spells/cure";
        spec.mpCost     = 0U;
        runtime.BattleCommands().Register(27346U, spec);
        REQUIRE(runtime.CastBattleCommand(0x100U, 27346U, healer, 0U).Succeeded());
        REQUIRE(runtime.TickBattleCommandsAt(0x100U, 100000U).Succeeded());
        REQUIRE(luaRuntime.calls == 1U);
        CHECK(caster->character->parameters.hp == (fullHp ? 1000U : 900U));
        const double expected = fullHp ? 10.0 : 10.0 + 120.0 / static_cast<double>(mobs);
        for (std::uint32_t index = 0U; index < mobs; ++index)
        {
            const auto enmity = runtime.Mobs().Get(0x500U + index)->enmity.EnmityForEntity(healer);
            REQUIRE(enmity.has_value());
            CHECK(std::abs(*enmity - expected) < 1e-9);
        }
    }
}

TEST_CASE("Player HP snapshot reaches the heal Lua dispatch", "[map][battle][heal][map-runtime-battle-command]")
{
    PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
    auto& [fixture, zones, luaRuntime, runtime] = primed;
    auto* caster                                = runtime.Sessions().GetSession(0x100U);
    caster->character->actorState               = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.hpMax         = 1000U;
    caster->character->parameters.hp            = 700U;
    caster->character->parameters.mp            = 100U;
    caster->character->parameters.mpMax         = 100U;
    auto spec                                   = *runtime.BattleCommands().Lookup(27346U);
    spec.scriptName                             = "actions/spells/cure";
    spec.mpCost                                 = 0U;
    runtime.BattleCommands().Register(27346U, spec);
    REQUIRE(runtime.CastBattleCommand(0x100U, 27346U, caster->character->id, 0U).Succeeded());
    REQUIRE(runtime.TickBattleCommandsAt(0x100U, 100000U).Succeeded());
    REQUIRE(luaRuntime.calls == 1U);
    // The snapshot is the pre-cast HP, not the HP after the heal row applies.
    CHECK(luaRuntime.lastStats.aoeTargetHp == std::vector<std::uint32_t>{ 700U });
    CHECK(luaRuntime.lastStats.aoeTargetMaxHp == std::vector<std::uint32_t>{ 1000U });
    CHECK(luaRuntime.lastStats.aoeTargetIndex == 1U);
}

namespace
{

[[nodiscard]] std::uint64_t WallClockMillis()
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

[[nodiscard]] const bahamut::protocol::SubPacket* FindInterruptRow(
    const std::vector<bahamut::protocol::SubPacket>& sends,
    const std::uint32_t                              casterActorId)
{
    for (const bahamut::protocol::SubPacket& packet : sends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
            ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultSourceActorOffset) == casterActorId &&
            ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == 30209U)
        {
            return &packet;
        }
    }
    return nullptr;
}

// The client applies the chant clear at a result that follows it.
[[nodiscard]] bool ChantClearPrecedesInterruptRow(
    const std::vector<bahamut::protocol::SubPacket>& sends,
    const std::uint32_t                              casterActorId)
{
    const bahamut::protocol::SubPacket* row = FindInterruptRow(sends, casterActorId);
    return row != nullptr &&
           std::any_of(sends.data(), row, [casterActorId](const bahamut::protocol::SubPacket& packet)
                       {
                           return packet.header.sourceId == casterActorId &&
                                  HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorSubStat) &&
                                  packet.payload.size() >= 8U && packet.payload[1] == 0U;
                       });
}

} // namespace

TEST_CASE("Player cast interrupts carry 30209 and honor movement and Sanguine Rite", "[map][battle][interrupt][map-runtime-battle-command]")
{
    PrimedMapRuntime<ScriptedDamageMapLuaRuntime> primed(MakeCharacter());
    bahamut::map::MapRuntime&                     runtime = primed.runtime;

    runtime.BattleCommands().Register(kThunderCommandId, MakeThunderSpec());
    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    REQUIRE(caster != nullptr);
    REQUIRE(caster->character.has_value());
    caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.hp    = 100U;
    caster->character->parameters.hpMax = 100U;
    caster->character->parameters.mp    = 200U;
    caster->character->parameters.mpMax = 200U;
    caster->updatesLocked               = false;
    caster->zoneInComplete              = true;
    const std::uint32_t casterId        = caster->character->id;

    bahamut::map::MobState& attacker = runtime.Mobs().GetOrCreate(0x200);
    attacker.actorId                 = 0x200;
    attacker.classId                 = 2201407U;
    attacker.zoneId                  = caster->zoneId;
    attacker.isHostile               = true;
    attacker.level                   = caster->character->parameters.mainSkillLevel;
    attacker.hpMax                   = 1000U;
    attacker.hp                      = 1000U;
    attacker.position                = caster->character->position;

    const auto castAt = [&](const std::uint64_t nowMillis)
    {
        const bahamut::map::MapCastBattleCommandResult cast =
            runtime.CastBattleCommand(0x100, kThunderCommandId, 0x200, nowMillis);
        REQUIRE(cast.Succeeded());
        REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting);
    };
    const auto moveTo = [&](const double x, const double yOffset = 0.0, const std::uint8_t moveState = 0U)
    {
        const bahamut::map::CharacterPosition&      from = caster->character->position;
        std::optional<bahamut::protocol::SubPacket> move = BuildPositionUpdatePacket(
            0x100, static_cast<float>(x), static_cast<float>(from.y + yOffset), static_cast<float>(from.z), static_cast<float>(from.rotation), moveState);
        REQUIRE(move.has_value());
        bahamut::map::MapRuntimeResult result = ProcessClientPacket(runtime, *move);
        REQUIRE(result.Succeeded());
        return result;
    };

    SECTION("a damage interrupt row runs from the caster to itself with the spell id")
    {
        castAt(0U);
        constexpr std::uint32_t kDamage = 99U;
        const double            rate    = bahamut::map::CalculateSpellInterruptRate(
            attacker.level,
            std::max<std::uint16_t>(caster->character->parameters.mainSkillLevel, 1U),
            100U,
            kDamage,
            static_cast<double>(caster->character->parameters.attackMagicPotencyBonus),
            0.0,
            false);
        std::optional<std::uint64_t> hitAt;
        for (std::uint64_t at = 1U; at <= 300U && !hitAt.has_value(); ++at)
        {
            if (bahamut::map::RollSpellInterrupt(rate, at, casterId, kDamage))
            {
                hitAt = at;
            }
        }
        REQUIRE(hitAt.has_value());

        const bahamut::map::MapPlayerDamageResult damage = runtime.DamagePlayer(0x100, 0x200, kDamage, *hitAt);
        REQUIRE(damage.Succeeded());
        CHECK(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Idle);
        const bahamut::protocol::SubPacket* row = FindInterruptRow(damage.clientSends, casterId);
        REQUIRE(row != nullptr);
        CHECK(ReadUInt32At(row->payload, bahamut::protocol::map::kCommandResultAnimationOffset) == 0x7F000002U);
        CHECK(ReadUInt16At(row->payload, bahamut::protocol::map::kCommandResultCommandIdOffset) == kThunderCommandId);
        CHECK(ReadUInt32At(row->payload, bahamut::protocol::map::kCommandResultX01TargetIdOffset) == casterId);
        CHECK(ChantClearPrecedesInterruptRow(damage.clientSends, casterId));
    }

    SECTION("the interrupt rate reads the gear-only potency, not the displayed value")
    {
        castAt(0U);
        caster->character->parameters.attackMagicPotency      = 393U;
        caster->character->parameters.attackMagicPotencyBonus = 0U;
        constexpr std::uint32_t kDamage                       = 99U;
        const auto              rateAt                        = [&](const std::uint16_t potency)
        {
            return bahamut::map::CalculateSpellInterruptRate(
                attacker.level, std::max<std::uint16_t>(caster->character->parameters.mainSkillLevel, 1U), 100U, kDamage, static_cast<double>(potency), 0.0, false);
        };
        const double bonusRate = rateAt(0U);
        const double fullRate  = rateAt(393U);
        INFO("bonus rate " << bonusRate << ", full rate " << fullRate);
        REQUIRE(bonusRate > fullRate);
        std::optional<std::uint64_t> hitAt;
        for (std::uint64_t at = 1U; at <= 300U && !hitAt.has_value(); ++at)
        {
            if (bahamut::map::RollSpellInterrupt(bonusRate, at, casterId, kDamage) &&
                !bahamut::map::RollSpellInterrupt(fullRate, at, casterId, kDamage))
            {
                hitAt = at;
            }
        }
        REQUIRE(hitAt.has_value());

        const bahamut::map::MapPlayerDamageResult damage = runtime.DamagePlayer(0x100, 0x200, kDamage, *hitAt);
        REQUIRE(damage.Succeeded());
        REQUIRE(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Idle);
    }

    SECTION("damage late in the cast still interrupts it")
    {
        castAt(0U);
        const std::uint64_t castMs = caster->activeBattleCommand.CastDurationMs();
        REQUIRE(castMs > 1000U);
        constexpr std::uint32_t kDamage = 99U;
        const double            rate    = bahamut::map::CalculateSpellInterruptRate(
            attacker.level,
            std::max<std::uint16_t>(caster->character->parameters.mainSkillLevel, 1U),
            100U,
            kDamage,
            static_cast<double>(caster->character->parameters.attackMagicPotencyBonus),
            0.0,
            false);
        // Well past the first 15 percent of the cast.
        std::optional<std::uint64_t> hitAt;
        for (std::uint64_t at = castMs * 9U / 10U; at < castMs && !hitAt.has_value(); ++at)
        {
            if (bahamut::map::RollSpellInterrupt(rate, at, casterId, kDamage))
            {
                hitAt = at;
            }
        }
        REQUIRE(hitAt.has_value());

        const bahamut::map::MapPlayerDamageResult damage = runtime.DamagePlayer(0x100, 0x200, kDamage, *hitAt);
        REQUIRE(damage.Succeeded());
        CHECK(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Idle);
        const bahamut::protocol::SubPacket* row = FindInterruptRow(damage.clientSends, casterId);
        REQUIRE(row != nullptr);
        CHECK(ReadUInt16At(row->payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == 30209U);
    }

    SECTION("Sanguine Rite keeps the cast through damage")
    {
        bahamut::map::StatusEffect sanguine;
        sanguine.id = bahamut::map::ToEffectId(223240U);
        caster->statusEffects.Add(sanguine);
        castAt(0U);
        for (std::uint64_t at = 1U; at <= 300U; at += 13U)
        {
            const bahamut::map::MapPlayerDamageResult damage = runtime.DamagePlayer(0x100, 0x200, 1U, at);
            REQUIRE(damage.Succeeded());
            CHECK(FindInterruptRow(damage.clientSends, casterId) == nullptr);
        }
        CHECK(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting);
    }

    SECTION("moving past the tolerance after the grace interrupts the cast")
    {
        const double startX = caster->character->position.x;
        castAt(WallClockMillis() - 1000U);
        const bahamut::map::MapRuntimeResult small = moveTo(startX + 0.1);
        CHECK(FindInterruptRow(small.clientSends, casterId) == nullptr);
        CHECK(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting);

        const bahamut::map::MapRuntimeResult moved = moveTo(startX + 0.3);
        const bahamut::protocol::SubPacket*  row   = FindInterruptRow(moved.clientSends, casterId);
        REQUIRE(row != nullptr);
        CHECK(ReadUInt16At(row->payload, bahamut::protocol::map::kCommandResultCommandIdOffset) == kThunderCommandId);
        CHECK(ChantClearPrecedesInterruptRow(moved.clientSends, casterId));
        CHECK(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Idle);
    }

    SECTION("a stopped update inside the grace re-anchors the cast")
    {
        const double startX = caster->character->position.x;
        castAt(WallClockMillis());
        const bahamut::map::MapRuntimeResult moved = moveTo(startX + 0.3);
        CHECK(FindInterruptRow(moved.clientSends, casterId) == nullptr);
        CHECK(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting);
        CHECK(std::abs(caster->castAnchorX - (startX + 0.3)) < 1e-4);
    }

    SECTION("continued movement interrupts inside the grace")
    {
        const double startX = caster->character->position.x;
        castAt(WallClockMillis());
        const auto moved = moveTo(startX + 0.3, 0.0, 2U);
        CHECK(FindInterruptRow(moved.clientSends, casterId) != nullptr);
        CHECK(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Idle);
    }

    SECTION("vertical movement interrupts after the grace")
    {
        const double startX = caster->character->position.x;
        castAt(WallClockMillis() - 1000U);
        const auto moved = moveTo(startX, 0.3);
        CHECK(FindInterruptRow(moved.clientSends, casterId) != nullptr);
    }
}

TEST_CASE("A moving cast waits for a stop before starting or refusing with 30211", "[map][battle][interrupt][map-runtime-battle-command]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    constexpr std::uint32_t kMobActorId = 0x500;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001U;
    mob.isHostile                       = true;
    mob.hpMax                           = 1000;
    mob.hp                              = 1000;
    auto spec                           = MakeThunderSpec();
    spec.castTimeMs                     = 2000U;
    runtime.BattleCommands().Register(kThunderCommandId, spec);

    bahamut::map::MapSession* caster = runtime.Sessions().GetSession(0x100);
    REQUIRE(caster != nullptr);
    REQUIRE(caster->character.has_value());
    caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
    caster->character->parameters.hp    = 100U;
    caster->character->parameters.hpMax = 100U;
    caster->character->parameters.mp    = 200U;
    caster->character->parameters.mpMax = 200U;
    caster->currentTarget               = kMobActorId;
    caster->moveState                   = 2U;
    caster->updatesLocked               = false;
    caster->zoneInComplete              = true;

    constexpr std::uint32_t                     kThunderOwnerActorId = bahamut::map::kStaticActorIdBase | kThunderCommandId;
    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x100, kThunderOwnerActorId, 0, 0, 0, "commandDefault", { 0x0F });
    REQUIRE(eventStart.has_value());
    const bahamut::map::MapRuntimeResult result = ProcessClientPacket(runtime, *eventStart);
    REQUIRE(result.Succeeded());

    REQUIRE(caster->castWaitingForStopSince.has_value());
    const std::uint64_t waitingSince = *caster->castWaitingForStopSince;
    CHECK(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Idle);
    CHECK(caster->activeBattleCommand.HasPendingPlayerCommand());
    CHECK(runtime.TickBattleCommandsAt(0x100, waitingSince + 499U).clientSends.empty());

    SECTION("a stop starts the cast without charging resources")
    {
        caster->moveState  = 0U;
        const auto stopped = runtime.TickBattleCommandsAt(0x100, waitingSince + 499U);
        CHECK(stopped.Succeeded());
        CHECK(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Casting);
        CHECK(caster->activeBattleCommand.CastStartedAt() == waitingSince + 499U);
        CHECK_FALSE(caster->activeBattleCommand.HasPendingPlayerCommand());
        CHECK_FALSE(caster->castWaitingForStopSince.has_value());
        CHECK(caster->character->parameters.mp == 200U);
        return;
    }

    SECTION("continued movement refuses at the grace deadline")
    {
        const auto timedOut   = runtime.TickBattleCommandsAt(0x100, waitingSince + 500U);
        bool       sawRefusal = false;
        for (const bahamut::protocol::SubPacket& packet : timedOut.clientSends)
        {
            sawRefusal = sawRefusal ||
                         (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
                          ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == 30211U);
        }
        CHECK(sawRefusal);
        CHECK(caster->character->parameters.mp == 200U);
        CHECK(caster->activeBattleCommand.CurrentState() == bahamut::map::BattleCommandState::Idle);
    }
}

TEST_CASE("An instant Presence of Mind spell can start while moving", "[map][battle][interrupt][map-runtime-battle-command]")
{
    for (const bool presenceOfMind : { false, true })
    {
        INFO("presence of mind " << presenceOfMind);
        PrimedMapRuntime          primed(MakeCharacter());
        bahamut::map::MapRuntime& runtime = primed.runtime;

        constexpr std::uint32_t kMobActorId = 0x500;
        bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
        mob.actorId                         = kMobActorId;
        mob.classId                         = 2201407;
        mob.zoneId                          = 23001U;
        mob.isHostile                       = true;
        mob.hpMax                           = 1000;
        mob.hp                              = 1000;
        auto spec                           = MakeThunderSpec();
        spec.castTimeMs                     = 2000U;
        runtime.BattleCommands().Register(kThunderCommandId, spec);

        bahamut::map::MapSession* caster    = runtime.Sessions().GetSession(0x100);
        caster->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
        caster->character->parameters.mp    = 200U;
        caster->character->parameters.mpMax = 200U;
        caster->currentTarget               = kMobActorId;
        caster->moveState                   = 2U;
        if (presenceOfMind)
        {
            bahamut::map::StatusEffect pom;
            pom.id = bahamut::map::ToEffectId(static_cast<std::uint32_t>(bahamut::StatusEffect::PresenceOfMind2));
            caster->statusEffects.Add(pom);
        }

        const bahamut::map::MapCastBattleCommandResult cast =
            runtime.CastBattleCommand(0x100, kThunderCommandId, kMobActorId, 0U);
        if (presenceOfMind)
        {
            CHECK(cast.Succeeded());
            CHECK(caster->activeBattleCommand.CastDurationMs() == 0U);
            CHECK_FALSE(caster->activeBattleCommand.HasPendingPlayerCommand());
        }
        else
        {
            CHECK(cast.error == bahamut::map::MapCastBattleCommandError::CasterMoving);
        }
    }
}

TEST_CASE("Sentinel damage enmity scales with Antagonize", "[map][battle][enmity][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kDamage = 10U;
    for (const std::uint8_t tier : { std::uint8_t{ 0U }, std::uint8_t{ 1U }, std::uint8_t{ 2U } })
    {
        INFO("Antagonize tier " << static_cast<unsigned>(tier));
        bahamut::test::TestChar character = bahamut::test::TestChar::Create(MakeCharacter());
        ZoneRegistry            zones     = MakeZoneRegistry();
        ComboTestRuntime        lua;
        lua.amounts = { kDamage };
        SeededMapRuntime runtime(zones, lua);
        PrimeLoggedInRuntime(runtime);
        MapSession* session                  = runtime.Sessions().GetSession(0x100);
        session->character->actorState       = bahamut::protocol::map::kSetActorStateActive;
        session->character->parameters.hp    = 100;
        session->character->parameters.hpMax = 100;
        session->character->parameters.tp    = 3000;
        StatusEffect sentinel;
        sentinel.id = ToEffectId(static_cast<std::uint32_t>(bahamut::StatusEffect::Sentinel) - kCharacterStatusEffectIdBase);
        session->statusEffects.Add(sentinel);
        if (tier != 0U)
        {
            StatusEffect marker;
            marker.id   = ToEffectId(static_cast<std::uint32_t>(bahamut::StatusEffect::Antagonize));
            marker.tier = tier;
            session->statusEffects.Add(marker);
        }
        BattleCommandSpec spec;
        spec.commandType = BattleCommandType::WeaponSkill;
        spec.scriptName  = "sentinel-fixture";
        spec.range       = 20;
        spec.rangeHeight = 10;
        REQUIRE(runtime.BattleCommands().Register(27190U, spec));
        MobState& target = runtime.Mobs().GetOrCreate(0x200);
        target.actorId   = 0x200;
        target.classId   = 2201407;
        target.zoneId    = session->zoneId;
        target.isHostile = true;
        target.hpMax     = 1000;
        target.hp        = 1000;
        target.position  = session->character->position;

        REQUIRE(runtime.CastBattleCommand(0x100, 27190U, 0x200, 1000).Succeeded());
        REQUIRE(runtime.TickBattleCommandsAt(0x100, 4000).Succeeded());
        const std::optional<double> enmity = runtime.Mobs().Get(0x200)->enmity.EnmityForEntity(session->character->id);
        REQUIRE(enmity.has_value());
        const double scale = tier == 0U ? 1.0 : tier == 2U ? 1.65
                                                           : 1.5;
        CHECK(std::abs(*enmity - kDamage * 1.2 * scale) < 1e-9);
        REQUIRE(runtime.DamageMob(0x200U, session->character->id, 100U).Succeeded());
        CHECK(std::abs(*target.enmity.EnmityForEntity(session->character->id) - (kDamage + 100.0) * 1.2 * scale) < 1e-9);
    }
}

TEST_CASE("Collusion carries a weaponskill's flat enmity with its landed hit", "[map][battle][enmity][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const bool landed : { true, false })
    {
        INFO("landed " << landed);
        std::vector<bahamut::test::TestChar> characterFixtures;
        characterFixtures.push_back(bahamut::test::TestChar::Create(MakeCharacter()));
        ZoneRegistry                 zones = MakeZoneRegistry();
        FlatEnmityWeaponSkillRuntime luaRuntime;
        luaRuntime.damage = landed ? 100U : 0U;
        SeededMapRuntime runtime(zones, luaRuntime);
        PrimeLoggedInRuntime(runtime);
        PrimeSecondSession(characterFixtures, runtime, 0x200U);
        MapSession* holder = runtime.Sessions().GetSession(0x100U);
        MapSession* source = runtime.Sessions().GetSession(0x200U);
        REQUIRE(holder != nullptr);
        REQUIRE(holder->character);
        REQUIRE(source != nullptr);
        REQUIRE(source->character);
        source->zoneId                              = holder->zoneId;
        source->character->currentContentInstanceId = holder->character->currentContentInstanceId;
        source->character->position                 = holder->character->position;
        holder->statusEffects.RemoveAll();
        holder->character->statusEffects.clear();
        holder->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
        holder->character->parameters.tp = 3000U;

        constexpr std::uint16_t kWeaponSkillId = 27157U;
        BattleCommandSpec       weaponSkill;
        weaponSkill.commandType = BattleCommandType::WeaponSkill;
        weaponSkill.scriptName  = "actions/weaponskills/war_drum";
        weaponSkill.range       = 15U;
        weaponSkill.rangeHeight = 10U;
        weaponSkill.mainTarget  = 768U;
        weaponSkill.tpCost      = 1000U;
        runtime.BattleCommands().Register(kWeaponSkillId, weaponSkill);

        const std::uint32_t holderId   = holder->character->id;
        const std::uint32_t sourceId   = source->character->id;
        constexpr auto      kCollusion = static_cast<std::uint32_t>(bahamut::StatusEffect::Collusion);
        REQUIRE(runtime.AddActorStatusEffect(0x100U, holderId, kCollusion, 1U, 0U, 30U, 0U, sourceId).Succeeded());

        MobState& target = runtime.Mobs().GetOrCreate(0x40001001U);
        target.actorId   = 0x40001001U;
        target.classId   = 2201407U;
        target.zoneId    = holder->zoneId;
        target.isHostile = true;
        target.hpMax     = 1000U;
        target.hp        = 1000U;
        target.position  = holder->character->position;

        REQUIRE(runtime.CastBattleCommand(0x100U, kWeaponSkillId, 0x40001001U, 0U).Succeeded());
        static_cast<void>(runtime.TickBattleCommandsAt(0x100U, 2100U));
        if (landed)
        {
            CHECK(target.enmity.EnmityForEntity(sourceId).value_or(0.0) > 380.0);
            CHECK_FALSE(target.enmity.EnmityForEntity(holderId).has_value());
            CHECK_FALSE(holder->statusEffects.Has(ToEffectId(kCollusion - kCharacterStatusEffectIdBase)));
        }
        else
        {
            CHECK(target.enmity.EnmityForEntity(holderId) == 380.0);
            CHECK_FALSE(target.enmity.EnmityForEntity(sourceId).has_value());
            CHECK(holder->statusEffects.Has(ToEffectId(kCollusion - kCharacterStatusEffectIdBase)));
        }
    }
}

TEST_CASE("Collusion moves one landed hit's enmity to a live source", "[map][battle][enmity][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    // 0: live source, 1: relogged source, 2: no source, 3: live source beyond 8 yalms.
    for (const int sourceCase : { 0, 1, 2, 3 })
    {
        INFO("source case " << sourceCase);
        std::vector<bahamut::test::TestChar> characterFixtures;
        characterFixtures.push_back(bahamut::test::TestChar::Create(MakeCharacter()));
        ZoneRegistry     zones = MakeZoneRegistry();
        SeededMapRuntime runtime(zones);
        PrimeLoggedInRuntime(runtime);
        PrimeSecondSession(characterFixtures, runtime, 0x200U);
        MapSession* holder = runtime.Sessions().GetSession(0x100U);
        MapSession* source = runtime.Sessions().GetSession(0x200U);
        REQUIRE(holder != nullptr);
        REQUIRE(holder->character);
        REQUIRE(source != nullptr);
        REQUIRE(source->character);
        REQUIRE(source->character->id != holder->character->id);
        source->zoneId                              = holder->zoneId;
        source->character->currentContentInstanceId = holder->character->currentContentInstanceId;
        source->character->position                 = holder->character->position;
        source->character->position.x += sourceCase == 3 ? 8.5 : 7.5;
        holder->statusEffects.RemoveAll();
        holder->character->statusEffects.clear();
        const std::uint32_t holderId   = holder->character->id;
        const std::uint32_t sourceId   = source->character->id;
        constexpr auto      kCollusion = static_cast<std::uint32_t>(bahamut::StatusEffect::Collusion);
        REQUIRE(runtime.AddActorStatusEffect(0x100U, holderId, kCollusion, 1U, 0U, 30U, 0U, sourceCase == 2 ? 0U : sourceId).Succeeded());
        if (sourceCase == 1)
        {
            ++source->registrationGeneration;
        }
        MobState& target = runtime.Mobs().GetOrCreate(0x40001001U);
        target.actorId   = 0x40001001U;
        target.zoneId    = holder->zoneId;
        target.isHostile = true;
        target.hpMax     = 1000U;
        target.hp        = 1000U;
        target.position  = holder->character->position;

        // A hit that deals nothing leaves Collusion for the next landed damage.
        REQUIRE(runtime.DamageMob(0x40001001U, holderId, 0U, DamageActionType::Skill).Succeeded());
        REQUIRE(holder->statusEffects.Has(ToEffectId(kCollusion - kCharacterStatusEffectIdBase)));
        REQUIRE(runtime.DamageMob(0x40001001U, holderId, 40U, DamageActionType::Skill).Succeeded());
        if (sourceCase == 0)
        {
            CHECK(target.enmity.EnmityForEntity(sourceId) == 40.0);
            CHECK_FALSE(target.enmity.EnmityForEntity(holderId).has_value());
        }
        else
        {
            CHECK(target.enmity.EnmityForEntity(holderId) == 40.0);
            CHECK_FALSE(target.enmity.EnmityForEntity(sourceId).has_value());
        }
        // Out of range the effect waits for a hit landed within 8 yalms.
        CHECK(holder->statusEffects.Has(ToEffectId(kCollusion - kCharacterStatusEffectIdBase)) == (sourceCase == 3));
        if (sourceCase == 3)
        {
            source->character->position.x -= 1.0;
            REQUIRE(runtime.DamageMob(0x40001001U, holderId, 20U, DamageActionType::Skill).Succeeded());
            CHECK(target.enmity.EnmityForEntity(sourceId) == 20.0);
            CHECK_FALSE(holder->statusEffects.Has(ToEffectId(kCollusion - kCharacterStatusEffectIdBase)));
        }
        REQUIRE(runtime.DamageMob(0x40001001U, holderId, 10U, DamageActionType::AutoAttack).Succeeded());
        CHECK(target.enmity.EnmityForEntity(holderId) == (sourceCase == 0 ? 10.0 : 50.0));

        // A lethal hit spends it as well.
        REQUIRE(runtime.AddActorStatusEffect(0x100U, holderId, kCollusion, 1U, 0U, 30U, 0U, sourceCase == 2 ? 0U : sourceId).Succeeded());
        MobState& weak = runtime.Mobs().GetOrCreate(0x40001002U);
        weak.actorId   = 0x40001002U;
        weak.zoneId    = holder->zoneId;
        weak.isHostile = true;
        weak.hpMax     = 10U;
        weak.hp        = 10U;
        weak.position  = holder->character->position;
        REQUIRE(runtime.DamageMob(0x40001002U, holderId, 40U, DamageActionType::Skill).Succeeded());
        CHECK(weak.currentAIState == MobAIState::Dead);
        CHECK_FALSE(holder->statusEffects.Has(ToEffectId(kCollusion - kCharacterStatusEffectIdBase)));
    }
}

namespace
{

constexpr std::uint16_t kChainFirstId   = 27190U;
constexpr std::uint16_t kChainSecondId  = 27191U;
constexpr std::uint16_t kChainThirdId   = 27192U;
constexpr std::uint16_t kChainAbilityId = 27193U;

// A three-step chain of weaponskills with one ability to use between steps.
struct ComboChainFixture
{
    bahamut::test::TestChar        character = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zones     = MakeZoneRegistry();
    ComboTestRuntime               lua;
    bahamut::map::SeededMapRuntime runtime{ zones, lua };
    bahamut::map::MapSession*      session = nullptr;
    std::uint64_t                  clock   = 1000U;
    bahamut::map::EffectId         comboEffect =
        bahamut::map::ToEffectId(223205U - bahamut::map::kCharacterStatusEffectIdBase);

    ComboChainFixture()
    {
        using namespace bahamut::map;
        PrimeLoggedInRuntime(runtime);
        session                                  = runtime.Sessions().GetSession(0x100);
        session->character->actorState           = bahamut::protocol::map::kSetActorStateActive;
        session->character->parameters.hp        = 100;
        session->character->parameters.hpMax     = 100;
        session->character->parameters.mp        = 100;
        session->character->parameters.mpMax     = 100;
        session->character->parameters.tp        = 3000;
        session->character->parameters.mainSkill = bahamut::ClassId::Mrd;
        session->character->classLevels.mrd      = session->character->parameters.mainSkillLevel;
        session->character->currentJob           = bahamut::ClassId::War;
        INFO("The synthetic finisher uses Steel Cyclone's ID and needs an explicit grant");
        REQUIRE(runtime.LearnCommand(0x100, 0x100, kChainThirdId).Succeeded());
        Register(kChainFirstId, BattleCommandType::WeaponSkill, 1U, kChainSecondId);
        Register(kChainSecondId, BattleCommandType::WeaponSkill, 2U, kChainThirdId);
        Register(kChainThirdId, BattleCommandType::WeaponSkill, 3U, 0U);
        Register(kChainAbilityId, BattleCommandType::Ability, 0U, 0U);
        MobState& target = runtime.Mobs().GetOrCreate(0x200);
        target.actorId   = 0x200;
        target.classId   = 2201407;
        target.zoneId    = session->zoneId;
        target.isHostile = true;
        target.hpMax     = 100000;
        target.hp        = 100000;
        target.position  = session->character->position;
    }

    void Register(
        const std::uint16_t                   commandId,
        const bahamut::map::BattleCommandType type,
        const std::uint8_t                    step,
        const std::uint16_t                   followUp,
        const std::uint16_t                   tpCost = 0U)
    {
        bahamut::map::BattleCommandSpec spec;
        spec.commandType = type;
        spec.scriptName  = "combo-fixture";
        spec.range       = 20;
        spec.rangeHeight = 10;
        spec.comboStep   = step;
        spec.comboId1    = followUp;
        spec.tpCost      = tpCost;
        REQUIRE(runtime.BattleCommands().Register(commandId, spec));
    }

    [[nodiscard]] bahamut::map::MapCastBattleCommandResult Cast(const std::uint16_t commandId)
    {
        return runtime.CastBattleCommand(0x100, commandId, 0x200, clock);
    }

    // Queue and resolve one command, then move the clock past its recast.
    bahamut::map::MapBattleCommandTickResult Use(const std::uint16_t commandId)
    {
        const bahamut::map::MapCastBattleCommandResult cast = Cast(commandId);
        INFO("cast error " << ToString(cast.error));
        REQUIRE(cast.Succeeded());
        auto result = runtime.TickBattleCommandsAt(0x100, clock + 6000U);
        REQUIRE(result.Succeeded());
        clock += 20000U;
        return result;
    }

    [[nodiscard]] bool ChainOpen() const
    {
        return session->statusEffects.Has(comboEffect);
    }
};

void RequireComboProperties(
    const std::vector<bahamut::protocol::SubPacket>& sends, const std::uint32_t first, const std::uint32_t second, const bool discounted = true)
{
    INFO("exact playerWork/combo payload: " << first << ", " << second);
    // Three length-4 values, then single-target marker 0x92 and the 16-byte group.
    std::vector<std::uint8_t> expected{
        0x2c, 4, 0xae, 0xfb, 0x36, 0xb2, 0, 0, 0, 0, 4, 0xba, 0x87, 0xfc, 0x1c, 0, 0, 0, 0, 4, 0x27, 0xc6, 0x5e, 0x78, 0, 0, 0, 0, 0x92
    };
    for (const char byte : std::string_view{ "playerWork/combo" })
    {
        expected.push_back(static_cast<std::uint8_t>(byte));
    }
    expected.resize(0x88U, 0U);
    const std::array<std::uint32_t, 3> values{ discounted && (first != 0U || second != 0U) ? 0x3f800000U : 0U, first, second };
    for (std::size_t index = 0; index < values.size(); ++index)
    {
        for (unsigned byte = 0; byte < 4U; ++byte)
        {
            expected[6U + 9U * index + byte] = static_cast<std::uint8_t>(values[index] >> (8U * byte));
        }
    }
    unsigned matches = 0U;
    for (const auto& packet : sends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty) &&
            FindProperty(packet, "playerWork.comboCostBonusRate").has_value())
        {
            REQUIRE(packet.header.sourceId == 0x100U);
            REQUIRE(packet.payload == expected);
            ++matches;
        }
    }
    REQUIRE(matches == 1U);
}

std::vector<std::uint32_t> ComboHitBits(
    const std::vector<bahamut::protocol::SubPacket>& sends, const std::uint16_t commandId)
{
    using namespace bahamut::protocol::map;
    std::vector<std::uint32_t> bits;
    for (const auto& packet : sends)
    {
        const auto        opcode = packet.GameOpcode();
        const std::size_t offset = opcode == 0x139U   ? kCommandResultX01EffectIdOffset
                                   : opcode == 0x13aU ? kCommandResultX10EffectIdsOffset
                                   : opcode == 0x13bU ? kCommandResultX18EffectIdsOffset
                                                      : 0U;
        if (offset == 0U || ReadUInt16At(packet.payload, kCommandResultCommandIdOffset) != commandId)
        {
            continue;
        }
        const auto count = ReadUInt32At(packet.payload, kCommandResultCountOffset);
        for (std::uint32_t index = 0; index < count; ++index)
        {
            bits.push_back(ReadUInt32At(packet.payload, offset + index * 4U) & 0x18000U);
        }
    }
    return bits;
}

} // namespace

TEST_CASE("Combo properties follow registry links and clear at a zero step finisher", "[map][battle][combo][map-runtime-battle-command]")
{
    ComboChainFixture fixture;
    auto              starter = *fixture.runtime.BattleCommands().Lookup(kChainFirstId);
    starter.comboId2          = kChainThirdId;
    REQUIRE(fixture.runtime.BattleCommands().Register(kChainFirstId, starter));
    fixture.Register(kChainThirdId, bahamut::map::BattleCommandType::WeaponSkill, 0U, 0U);
    const auto opened = fixture.Use(kChainFirstId);
    RequireComboProperties(opened.clientSends, kChainSecondId, kChainThirdId);
    INFO("a starter has no continuation confirmation");
    REQUIRE(ComboHitBits(opened.clientSends, kChainFirstId) == std::vector<std::uint32_t>{ 0U });
    const auto ability = fixture.Use(kChainAbilityId);
    INFO("an intervening ability preserves both status and published links");
    REQUIRE(fixture.ChainOpen());
    REQUIRE(fixture.session->lastBattleCommandId == kChainFirstId);
    REQUIRE(std::ranges::none_of(ability.clientSends, [](const auto& packet)
                                 {
                                     return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty) &&
                                            FindProperty(packet, "playerWork.comboCostBonusRate").has_value();
                                 }));
    const auto finished = fixture.Use(kChainThirdId);
    RequireComboProperties(finished.clientSends, 0U, 0U);
    REQUIRE_FALSE(fixture.ChainOpen());
    INFO("a zero-step finisher after step one confirms visual step two");
    REQUIRE(ComboHitBits(finished.clientSends, kChainThirdId) == std::vector<std::uint32_t>{ 2U << 15U });
}

TEST_CASE("A spell follow-up publishes no combo cost discount", "[map][battle][combo][map-runtime-battle-command]")
{
    ComboChainFixture fixture;
    fixture.Register(kChainSecondId, bahamut::map::BattleCommandType::Magic, 2U, 0U);
    RequireComboProperties(fixture.Use(kChainFirstId).clientSends, kChainSecondId, 0U, false);
}

TEST_CASE("Combo properties clear when the status expires or a chain breaks", "[map][battle][combo][map-runtime-battle-command]")
{
    ComboChainFixture fixture;
    RequireComboProperties(fixture.Use(kChainFirstId).clientSends, kChainSecondId, 0U);
    std::vector<bahamut::protocol::SubPacket> sends;
    bool                                      sessionEnded = false;
    SECTION("window expiry")
    {
        const auto* combo = fixture.session->statusEffects.Get(fixture.comboEffect);
        REQUIRE(combo != nullptr);
        auto expired = fixture.runtime.TickStatusEffectsAt(0x100U, combo->appliedAt + combo->durationMs + 1U);
        REQUIRE(expired.Succeeded());
        sends = std::move(expired.clientSends);
    }
    SECTION("unrelated spell")
    {
        fixture.Register(kChainAbilityId, bahamut::map::BattleCommandType::Magic, 0U, 0U);
        sends = fixture.Use(kChainAbilityId).clientSends;
    }
    SECTION("missed continuation")
    {
        fixture.lua.amounts = { 0U };
        sends               = fixture.Use(kChainSecondId).clientSends;
        INFO("a missed continuation never confirms a combo hit");
        REQUIRE(ComboHitBits(sends, kChainSecondId) == std::vector<std::uint32_t>{ 0U });
    }
    SECTION("lethal damage")
    {
        auto dead = fixture.runtime.DamagePlayer(0x100U, 0x200U, 9999U, fixture.clock);
        REQUIRE(dead.Succeeded());
        sends = std::move(dead.clientSends);
    }
    SECTION("logout")
    {
        auto ended = fixture.runtime.ProcessSessionEnd({ 0x100U });
        REQUIRE(ended.Succeeded());
        sends        = std::move(ended.clientSends);
        sessionEnded = true;
    }
    RequireComboProperties(sends, 0U, 0U);
    if (sessionEnded)
    {
        REQUIRE(fixture.runtime.Sessions().GetSession(0x100U) == nullptr);
    }
    else
    {
        REQUIRE_FALSE(fixture.ChainOpen());
    }
}

TEST_CASE("Scripted HP zero knocks out and clears native combo", "[map][battle][combo][map-runtime-battle-command]")
{
    ComboChainFixture fixture;
    RequireComboProperties(fixture.Use(kChainFirstId).clientSends, kChainSecondId, 0U);
    REQUIRE(fixture.ChainOpen());

    const auto dead = fixture.runtime.SetActorHp(0x100U, 0U);
    REQUIRE(dead.Succeeded());
    REQUIRE(fixture.session->Hp() == 0U);
    REQUIRE(fixture.session->character->actorState == bahamut::protocol::map::kSetActorStateDead);
    RequireComboProperties(dead.clientSends, 0U, 0U);
    REQUIRE_FALSE(fixture.ChainOpen());
}

TEST_CASE("Combo status is excluded from the session end snapshot", "[map][battle][combo][map-runtime-battle-command]")
{
    ComboChainFixture fixture;
    fixture.Use(kChainFirstId);
    INFO("session end snapshots the open combo before the logout clear callback");
    REQUIRE(fixture.ChainOpen());
    const auto ended = fixture.runtime.ProcessSessionEnd({ 0x100U });
    REQUIRE(ended.Succeeded());
    REQUIRE(std::ranges::any_of(ended.events, [](const auto& event)
                                {
                                    return event.action == bahamut::map::MapSessionAction::SendSessionEndConfirm &&
                                           event.persistenceCharacter.has_value() &&
                                           std::ranges::any_of(event.persistenceCharacter->statusEffects, [](const auto& effect)
                                                               {
                                                                   return effect.statusId == static_cast<std::uint32_t>(bahamut::StatusEffect::Combo);
                                                               });
                                }));
    const auto saved = bahamut::map::LoadCharacterCore(0x100U);
    REQUIRE(saved.Succeeded());
    INFO("the snapshot bypasses the live clear and must exclude Combo from storage");
    REQUIRE(std::ranges::none_of(saved.character->statusEffects, [](const auto& effect)
                                 {
                                     return effect.statusId == static_cast<std::uint32_t>(bahamut::StatusEffect::Combo);
                                 }));
}

TEST_CASE("Combo zone-in publishes one clear even after bulk status removal", "[map][battle][combo][map-runtime-battle-command]")
{
    ComboChainFixture fixture;
    fixture.Use(kChainFirstId);
    SECTION("Combo is still present")
    {
        REQUIRE(fixture.ChainOpen());
    }
    SECTION("bulk removal already erased Combo")
    {
        REQUIRE(fixture.session->statusEffects.Remove(fixture.comboEffect));
        std::erase_if(fixture.session->character->statusEffects, [](const auto& effect)
                      {
                          return effect.statusId == static_cast<std::uint32_t>(bahamut::StatusEffect::Combo);
                      });
        REQUIRE_FALSE(fixture.ChainOpen());
    }
    bahamut::map::MapRuntimeResult zoned;
    INFO("zone-in clears hotbar state even when Combo was removed before its clear");
    REQUIRE(fixture.runtime.Movement().ChangePlayerZone(
        zoned, 0x100U, fixture.session->zoneId, fixture.session->character->position, 0U, std::nullopt, 0U));
    REQUIRE(zoned.error == bahamut::map::MapRuntimeError::None);
    RequireComboProperties(zoned.clientSends, 0U, 0U);
    REQUIRE_FALSE(fixture.ChainOpen());
    REQUIRE(fixture.session->lastBattleCommandId == 0U);
    REQUIRE(fixture.session->lastBattleCommandAtMs == 0U);
}

TEST_CASE("Combo clear publishes nothing without combo state", "[map][battle][combo][map-runtime-battle-command]")
{
    ComboChainFixture fixture;
    REQUIRE_FALSE(fixture.ChainOpen());
    REQUIRE(fixture.session->lastBattleCommandId == 0U);
    bahamut::map::MapRuntimeResult zoned;
    REQUIRE(fixture.runtime.Movement().ChangePlayerZone(
        zoned, 0x100U, fixture.session->zoneId, fixture.session->character->position, 0U, std::nullopt, 0U));
    REQUIRE(zoned.error == bahamut::map::MapRuntimeError::None);
    constexpr std::string_view kComboGroup{ "playerWork/combo" };
    const bool                 published = std::ranges::any_of(zoned.clientSends, [&](const bahamut::protocol::SubPacket& packet)
                                                               {
                                                   return std::ranges::search(packet.payload, kComboGroup).size() != 0U;
                                                               });
    INFO("a session that never held combo state must not publish a combo clear");
    REQUIRE_FALSE(published);
}

TEST_CASE("Combo starter cannot open after lethal retaliation", "[map][battle][combo][map-runtime-battle-command]")
{
    ComboChainFixture fixture;
    fixture.runtime.Mobs().GetOrCreate(0x200U).mobModifiers[52U] = 100;
    const auto resolved                                          = fixture.Use(kChainFirstId);
    INFO("the landed starter kills its caster through the target's Spikes");
    REQUIRE(fixture.session->Hp() == 0U);
    REQUIRE_FALSE(fixture.ChainOpen());
    INFO("a dead caster publishes no combo links or discount");
    REQUIRE(std::ranges::none_of(resolved.clientSends, [](const auto& packet)
                                 {
                                     return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty) &&
                                            FindProperty(packet, "playerWork.comboCostBonusRate").has_value();
                                 }));
}

TEST_CASE("Combo confirmation marks only the first landed hit across area targets", "[map][battle][combo][map-runtime-battle-command]")
{
    ComboChainFixture fixture;
    fixture.Use(kChainFirstId);
    auto followUp       = *fixture.runtime.BattleCommands().Lookup(kChainSecondId);
    followUp.aoeType    = 3U;
    followUp.aoeTarget  = 1U;
    followUp.aoeRange   = 5U;
    followUp.rangeWidth = 2U;
    REQUIRE(fixture.runtime.BattleCommands().Register(kChainSecondId, followUp));
    fixture.session->character->position                = {};
    fixture.runtime.Mobs().GetOrCreate(0x200U).position = { 0, 0, 3, 0 };
    auto& other                                         = fixture.runtime.Mobs().GetOrCreate(0x201U);
    other.zoneId                                        = fixture.session->zoneId;
    other.isHostile                                     = true;
    other.hp = other.hpMax = 100000U;
    other.position         = { 1, 0, 4, 0 };
    fixture.lua.amounts    = { 0U, 10U, 10U };
    const auto continued   = fixture.Use(kChainSecondId);
    INFO("one miss and two hits per target, with a single step-two confirmation");
    const std::vector<std::uint32_t> expected{ 0U, 2U << 15U, 0U, 0U, 0U, 0U };
    REQUIRE(ComboHitBits(continued.clientSends, kChainSecondId) == expected);
    RequireComboProperties(continued.clientSends, kChainThirdId, 0U);
    fixture.lua.amounts = { 10U };
    fixture.Register(kChainThirdId, bahamut::map::BattleCommandType::WeaponSkill, 0U, 0U);
    const auto finished = fixture.Use(kChainThirdId);
    INFO("a zero-step finisher after step two confirms visual step three");
    REQUIRE(ComboHitBits(finished.clientSends, kChainThirdId) == std::vector<std::uint32_t>{ 3U << 15U });
    RequireComboProperties(finished.clientSends, 0U, 0U);
}

TEST_CASE("Combo chain is untouched by abilities", "[map][battle][combo][map-runtime-battle-command]")
{
    ComboChainFixture fixture;
    fixture.Use(kChainFirstId);
    REQUIRE(fixture.ChainOpen());
    fixture.Use(kChainAbilityId);
    CHECK(fixture.ChainOpen());
    CHECK(fixture.session->lastBattleCommandId == kChainFirstId);
    fixture.Use(kChainSecondId);
    REQUIRE(fixture.lua.combos.size() == 3U);
    CHECK(fixture.lua.combos[2]);
    CHECK(fixture.ChainOpen());
}

TEST_CASE("Raise lock blocks battle commands for seven seconds but allows items", "[map][battle][raise][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const auto type : { BattleCommandType::Ability, BattleCommandType::Magic, BattleCommandType::WeaponSkill, BattleCommandType::Range, BattleCommandType::Item })
    {
        CAPTURE(static_cast<int>(type));
        ComboChainFixture fixture;
        fixture.Register(kChainAbilityId, type, 0U, 0U);
        fixture.session->raiseCommandLockUntilMs = 17000U;
        if (type == BattleCommandType::Item)
        {
            CHECK(fixture.runtime.CastBattleCommand(0x100U, kChainAbilityId, 0x200U, 13000U).Succeeded());
            continue;
        }
        for (const auto elapsed : { 3000U, 6000U, 6999U })
        {
            CHECK(fixture.runtime.CastBattleCommand(0x100U, kChainAbilityId, 0x200U, 10000U + elapsed).error == MapCastBattleCommandError::RaiseCommandLocked);
        }
        CHECK(fixture.runtime.CastBattleCommand(0x100U, kChainAbilityId, 0x200U, 17000U).Succeeded());
    }
    SECTION("auto-attacks wait for the same deadline")
    {
        ComboChainFixture fixture;
        fixture.session->attackTarget            = 0x200U;
        fixture.session->isAutoAttackEnabled     = true;
        fixture.session->raiseCommandLockUntilMs = 17000U;
        REQUIRE(fixture.runtime.TickBattleCommandsAt(0x100U, 16000U).Succeeded());
        CHECK(fixture.lua.dispatched.empty());
        REQUIRE(fixture.runtime.TickBattleCommandsAt(0x100U, 19000U).Succeeded());
        CHECK_FALSE(fixture.lua.dispatched.empty());
    }
}

TEST_CASE("Return clears the lock after Raise and another KO", "[map][battle][raise][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    std::vector<bahamut::test::TestChar> characters;
    characters.push_back(bahamut::test::TestChar::Create(MakeCharacter()));
    ZoneRegistry      zones = MakeZoneRegistry();
    FakeMapLuaRuntime lua;
    lua.raiseOfferSuppressesPenalty = [](const BattleCommandDispatchStats&)
    {
        return false;
    };
    SeededMapRuntime runtime(zones, lua);
    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characters, runtime, 0x200U);
    auto* caster                     = runtime.Sessions().GetSession(0x100U);
    auto* target                     = runtime.Sessions().GetSession(0x200U);
    caster->character->parameters.hp = 100U;
    caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    target->character->parameters.hp = 5U;
    REQUIRE(runtime.DamagePlayer(0x200U, 0x300U, 9999U, 1000U).Succeeded());
    REQUIRE(target->IsKO());
    REQUIRE(runtime.BattleCommands().Register(
        27349U, BattleCommandSpec{ BattleCommandType::Magic, "actions/spells/raise" }));
    REQUIRE(runtime.CastBattleCommand(0x100U, 27349U, 0x200U, 1000U).Succeeded());
    const auto beforeRaise = WallClockMillis();
    REQUIRE(runtime.TickBattleCommandsAt(0x100U, 4000U).Succeeded());
    REQUIRE(target->IsKO());
    REQUIRE(target->pendingRaiseOffer);
    REQUIRE(runtime.ResolveConfirmationOffer(0x200U, false, target->pendingRaiseOffer->variation, 1U).error == bahamut::map::MapRuntimeError::None);
    REQUIRE_FALSE(target->IsKO());
    REQUIRE(target->raiseCommandLockUntilMs >= beforeRaise + 7000U);
    REQUIRE(target->raiseCommandLockUntilMs <= WallClockMillis() + 7000U);
    const auto deadline = target->raiseCommandLockUntilMs;

    target->character->parameters.hp = 5U;
    REQUIRE(runtime.DamagePlayer(0x200U, 0x300U, 9999U, WallClockMillis()).Succeeded());
    REQUIRE(target->IsKO());
    REQUIRE(target->raiseCommandLockUntilMs == deadline);
    SECTION("warp-home revive")
    {
        REQUIRE(runtime.RevivePlayer(0x200U).Succeeded());
    }
    SECTION("native Return revive after the zone-in")
    {
        target->returnRevivePending = true;
        target->returnReviveAtMs    = 1U;
        REQUIRE(runtime.TickPlayerKOAt(0x200U, 2U).Succeeded());
    }
    CHECK_FALSE(target->IsKO());
    CHECK(target->raiseCommandLockUntilMs == 0U);
}

TEST_CASE("Scripted PlayerRaise does not start a command lock", "[map][battle][raise][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    std::vector<bahamut::test::TestChar> characters;
    characters.push_back(bahamut::test::TestChar::Create(MakeCharacter()));
    ZoneRegistry      zones = MakeZoneRegistry();
    FakeMapLuaRuntime lua;
    SeededMapRuntime  runtime(zones, lua);
    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characters, runtime, 0x200U);
    auto* target                     = runtime.Sessions().GetSession(0x200U);
    target->character->parameters.hp = 5U;
    REQUIRE(runtime.DamagePlayer(0x200U, 0x300U, 9999U, 1000U).Succeeded());
    REQUIRE(target->IsKO());
    REQUIRE(target->raiseCommandLockUntilMs == 0U);
    // GM and rescue scripts are neither bound by the item's reach nor rolled.
    target->character->position.x += 500.0F;
    std::uint32_t draws = 0U;
    runtime.SetRaiseItemDraw([&]
                             {
                                 ++draws;
                                 return 0.99;
                             });

    MapLuaRuntimeAction rescue;
    rescue.kind               = MapLuaRuntimeActionKind::PlayerRaise;
    rescue.actorId            = target->ActorId();
    rescue.raiseSuccessChance = 0.6;
    lua.eventRuntimeActions   = { rescue };
    const auto event          = BuildEventStartPacket(
        0x100U, 0x100U, kEventOwnerActorId, 0U, 0U, 2U, "talkDefault", { 0x0F });
    REQUIRE(event);
    REQUIRE(ProcessClientPacket(runtime, *event).Succeeded());
    CHECK(draws == 0U);
    CHECK_FALSE(target->IsKO());
    CHECK(target->Hp() > 0U);
    CHECK(target->raiseCommandLockUntilMs == 0U);
}

TEST_CASE("An item raise checks its target", "[map][battle][raise][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    const std::string_view scenario = GENERATE("valid", "other-zone", "other-instance", "other-private-area", "other-content-group", "unseen", "self-KO", "KO-source", "live-target", "inside-range", "outside-range", "held-target", "held-status");
    // Item value 0.6: a draw below it revives.
    const double draw = GENERATE(0.59, 0.6);
    CAPTURE(scenario, draw);
    std::vector<bahamut::test::TestChar> characters;
    characters.push_back(bahamut::test::TestChar::Create(MakeCharacter()));
    ZoneRegistry      zones = MakeZoneRegistry();
    FakeMapLuaRuntime lua;
    SeededMapRuntime  runtime(zones, lua);
    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characters, runtime, 0x200U);
    auto* source                     = runtime.Sessions().GetSession(0x100U);
    auto* target                     = runtime.Sessions().GetSession(0x200U);
    source->character->parameters.hp = 100U;
    source->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    target->character->parameters.hp = 100U;
    target->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    if (scenario != "live-target")
    {
        target->character->parameters.hp = 5U;
        REQUIRE(runtime.DamagePlayer(0x200U, 0x300U, 9999U, 1000U).Succeeded());
        REQUIRE(target->IsKO());
    }
    if (scenario == "self-KO" || scenario == "KO-source")
    {
        source->character->parameters.hp = 5U;
        REQUIRE(runtime.DamagePlayer(0x100U, 0x300U, 9999U, 1000U).Succeeded());
        REQUIRE(source->IsKO());
    }
    source->knownPlayerActorIds = { target->ActorId() };
    if (scenario == "other-zone")
    {
        ++target->zoneId;
    }
    else if (scenario == "other-instance")
    {
        target->character->currentContentInstanceId = source->character->currentContentInstanceId + 1U;
    }
    else if (scenario == "other-private-area")
    {
        target->character->currentPrivateArea = "OtherArea";
    }
    else if (scenario == "other-content-group")
    {
        target->currentContentGroupId = source->currentContentGroupId + 1U;
    }
    else if (scenario == "unseen")
    {
        source->knownPlayerActorIds.clear();
    }
    else if (scenario == "inside-range" || scenario == "outside-range")
    {
        // Use Item reaches 15 between body surfaces.
        target->character->position = source->character->position;
        target->character->position.x += 15.0F + static_cast<float>(battle::BodyRadius(*source) + battle::BodyRadius(*target)) +
                                         (scenario == "inside-range" ? -0.01F : 0.01F);
    }

    if (scenario == "held-target")
    {
        target->tonicMedicineRaisePending = true;
    }
    if (scenario == "held-status")
    {
        CharacterStatusEffect protect;
        protect.statusId = static_cast<std::uint32_t>(bahamut::StatusEffect::Protect);
        protect.duration = 300U;
        auto catalog     = LoadStatusEffectCatalog();
        REQUIRE((catalog.catalog.FindFlags(protect.statusId) & status_effect_flag::kLostOnDeath) != 0U);
        runtime.SetStatusEffectCatalog(std::move(catalog.catalog));
        target->character->statusEffects.push_back(protect);
        target->friendlyProtectMedicinePending  = true;
        target->friendlyProtectMedicineStatusId = protect.statusId;
    }
    std::uint32_t draws = 0U;
    runtime.SetRaiseItemDraw([&]
                             {
                                 ++draws;
                                 return draw;
                             });

    MapLuaRuntimeAction rescue;
    rescue.kind               = MapLuaRuntimeActionKind::PlayerRaise;
    rescue.actorId            = scenario == "self-KO" ? source->ActorId() : target->ActorId();
    rescue.raiseSuccessChance = 0.6;
    // Stands for the rest of the item batch: marker, debit and animation.
    MapLuaRuntimeAction followOn;
    followOn.kind           = MapLuaRuntimeActionKind::PlayerSetTp;
    followOn.actorId        = source->ActorId();
    followOn.tpValue        = 1234U;
    lua.eventHookScriptPath = "commands/client/ItemCommand";
    lua.eventRuntimeActions = { rescue, followOn };
    const auto event        = BuildEventStartPacket(
        0x100U, 0x100U, kStaticActorIdBase | 21007U, 0U, 0U, 0U, "commandContent", { 0x0F });
    REQUIRE(event);
    static_cast<void>(ProcessClientPacket(runtime, *event));

    REQUIRE(lua.eventHookCalls.size() == 1U);
    if (scenario == "valid" || scenario == "inside-range")
    {
        CHECK(draws == 1U);
        CHECK(target->IsKO() == (draw >= 0.6));
        // A failed roll still runs the rest of the item batch.
        CHECK(source->character->parameters.tp == 1234U);
        return;
    }
    CHECK(draws == 0U);
    CHECK(target->IsKO() == (scenario != "live-target"));
    CHECK(source->IsKO() == (scenario == "self-KO" || scenario == "KO-source"));
    CHECK(source->character->parameters.tp != 1234U);
    CHECK(source->currentEventOwner == 0U);
}

TEST_CASE("Transfixion allows self abilities and items", "[map][battle][status][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const auto type : { BattleCommandType::Ability, BattleCommandType::Item })
    {
        CAPTURE(static_cast<int>(type));
        ComboChainFixture fixture;
        BattleCommandSpec spec;
        spec.commandType = type;
        spec.scriptName  = "self-fixture";
        spec.mainTarget  = 31U;
        REQUIRE(fixture.runtime.BattleCommands().Register(kChainAbilityId, spec));
        StatusEffect effect;
        effect.id = ToEffectId(223012U);
        fixture.session->statusEffects.Add(effect);

        const auto cast = fixture.runtime.CastBattleCommand(0x100U, kChainAbilityId, 0U, 1000U);
        REQUIRE(cast.Succeeded());
        CHECK(cast.targetActorId == fixture.session->ActorId());
        REQUIRE(fixture.runtime.TickBattleCommandsAt(0x100U, 7000U).Succeeded());
        CHECK(fixture.lua.dispatched.size() == 1U);
        CHECK(fixture.session->statusEffects.Has(effect.id));
    }
}

TEST_CASE("Control statuses gate admission and interrupt commands", "[map][battle][status][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const auto id : { 223004U, 223015U, 223016U, 228001U, 223008U, 223014U })
    {
        const auto type = id == 223008U ? BattleCommandType::Magic : BattleCommandType::Ability;
        CAPTURE(id);
        ComboChainFixture fixture;
        fixture.Register(kChainAbilityId, type, 0U, 0U);
        StatusEffect effect;
        effect.id = ToEffectId(id);
        fixture.session->statusEffects.Add(effect);
        CHECK_FALSE(fixture.Cast(kChainAbilityId).Succeeded());
        fixture.session->statusEffects.Remove(effect.id);
        REQUIRE(fixture.Cast(kChainAbilityId).Succeeded());
        fixture.session->statusEffects.Add(effect);
        REQUIRE(fixture.runtime.TickBattleCommandsAt(0x100U, 7000U).Succeeded());
        CHECK(fixture.lua.dispatched.empty());
        CHECK(fixture.session->activeBattleCommand.CurrentState() == BattleCommandState::Idle);
    }
    SECTION("full control leaves items admissible")
    {
        ComboChainFixture fixture;
        fixture.Register(kChainAbilityId, BattleCommandType::Item, 0U, 0U);
        StatusEffect effect;
        effect.id = ToEffectId(static_cast<std::uint32_t>(bahamut::StatusEffect::Petrification));
        fixture.session->statusEffects.Add(effect);
        CHECK(fixture.Cast(kChainAbilityId).Succeeded());
    }
    SECTION("Transfixion prevents admission and interrupts a queued attack on its bearer")
    {
        ComboChainFixture fixture;
        auto*             target = &fixture.runtime.Mobs().GetOrCreate(0x200U);
        StatusEffect      effect;
        effect.id = ToEffectId(223012U);
        target->statusEffects.Add(effect);
        CHECK(fixture.Cast(kChainAbilityId).error == MapCastBattleCommandError::MissingTarget);
        target->statusEffects.Remove(effect.id);
        REQUIRE(fixture.Cast(kChainAbilityId).Succeeded());
        target->statusEffects.Add(effect);
        REQUIRE(fixture.runtime.TickBattleCommandsAt(0x100U, 7000U).Succeeded());
        CHECK(fixture.lua.dispatched.empty());
    }
}

TEST_CASE("Mob control statuses stop actions and Bind stops only movement", "[map][battle][mob][status][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const auto id : { 223004U, 223015U, 223016U, 228001U, 228011U })
    {
        CAPTURE(id);
        ComboChainFixture fixture;
        auto&             mob = fixture.runtime.Mobs().GetOrCreate(0x200U);
        mob.position.x += 10.0;
        mob.position.rotation = 0.0;
        mob.homePosition      = mob.position;
        mob.currentAIState    = MobAIState::Engaged;
        mob.lastTickMillis    = 1000U;
        mob.enmity.AddEnmity(fixture.session->ActorId(), 100.0);
        mob.noAutoAttack = true;
        StatusEffect effect;
        effect.id = ToEffectId(id);
        mob.statusEffects.Add(effect);
        const auto before = mob.position;
        if (id != 228011U)
        {
            BattleCommandRequest request;
            request.commandType    = BattleCommandType::Ability;
            mob.activeSkillRequest = request;
            mob.skillResolveMillis = 2000U;
            mob.casting            = true;
        }
        REQUIRE(fixture.runtime.TickMobAt(mob.actorId, 2000U).Succeeded());
        CHECK(mob.position.x == before.x);
        CHECK(mob.position.y == before.y);
        CHECK(mob.position.z == before.z);
        CHECK_FALSE(mob.activeSkillRequest);
        CHECK_FALSE(mob.casting);
        if (id == 228011U)
        {
            CHECK(mob.position.rotation != before.rotation);
        }
        else
        {
            CHECK(mob.position.rotation == before.rotation);
        }
    }
}

TEST_CASE("Command refusals emit the Raise and control texts", "[map][battle][raise][status][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const bool raiseLock : { false, true })
    {
        CAPTURE(raiseLock);
        ComboChainFixture fixture;
        fixture.session->currentTarget = 0x200U;
        CommandAvailabilityIndex availability;
        availability.Add(fixture.session->character->parameters.mainSkill, 1U, kChainAbilityId);
        fixture.runtime.SetCommandAvailabilityIndex(std::move(availability));
        if (raiseLock)
        {
            fixture.session->raiseCommandLockUntilMs = WallClockMillis() + 7000U;
        }
        else
        {
            StatusEffect amnesia;
            amnesia.id = ToEffectId(223014U);
            fixture.session->statusEffects.Add(amnesia);
        }
        const auto event = BuildEventStartPacket(0x100U, 0x100U, kStaticActorIdBase | kChainAbilityId, 0U, 0U, 0U, "commandDefault", { 0x0F });
        REQUIRE(event.has_value());
        const auto result = ProcessClientPacket(fixture.runtime, *event);
        REQUIRE(result.Succeeded());
        CHECK(std::any_of(result.clientSends.begin(), result.clientSends.end(), [&](const auto& packet)
                          {
                              return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
                                     ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == (raiseLock ? 32708U : 32553U);
                          }));
    }
}

TEST_CASE("Area commands keep the main target and seven nearest", "[map][battle][aoe][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    ComboChainFixture fixture;
    auto              spec = *fixture.runtime.BattleCommands().Lookup(kChainAbilityId);
    spec.aoeType           = 1U;
    spec.aoeTarget         = 1U;
    spec.aoeRange          = 20U;
    REQUIRE(fixture.runtime.BattleCommands().Register(kChainAbilityId, spec));
    const auto center = fixture.session->character->position;
    fixture.runtime.Mobs().GetOrCreate(0x200U).position.z += 19.0;
    for (std::uint32_t index = 1; index <= 10; ++index)
    {
        auto& mob     = fixture.runtime.Mobs().GetOrCreate(0x200U + index);
        mob.zoneId    = fixture.session->zoneId;
        mob.isHostile = true;
        mob.hp = mob.hpMax = 100000U;
        mob.position       = center;
        mob.position.z += 11.0 - index;
    }
    fixture.Use(kChainAbilityId);
    REQUIRE(fixture.lua.dispatched.size() == 8U);
    CHECK(fixture.runtime.Mobs().Get(0x200U)->hp < 100000U);
    for (std::uint32_t index = 1; index <= 10; ++index)
    {
        CHECK((fixture.runtime.Mobs().Get(0x200U + index)->hp < 100000U) == (index >= 4U));
    }
}

TEST_CASE("Box commands use width instead of a cylinder", "[map][battle][aoe][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    ComboChainFixture fixture;
    auto              spec = *fixture.runtime.BattleCommands().Lookup(kChainAbilityId);
    spec.aoeType           = 3U;
    spec.aoeTarget         = 1U;
    spec.aoeRange          = 5U;
    spec.rangeWidth        = 2U;
    spec.rangeHeight       = 10U;
    REQUIRE(fixture.runtime.BattleCommands().Register(kChainAbilityId, spec));
    fixture.session->character->position                = {};
    fixture.runtime.Mobs().GetOrCreate(0x200U).position = { 0, 0, 3, 0 };
    for (std::uint32_t index = 1; index <= 3; ++index)
    {
        auto& mob     = fixture.runtime.Mobs().GetOrCreate(0x200U + index);
        mob.zoneId    = fixture.session->zoneId;
        mob.isHostile = true;
        mob.hp = mob.hpMax = 100000U;
    }
    fixture.runtime.Mobs().GetOrCreate(0x201U).position = { 1, 5, 5, 0 };
    fixture.runtime.Mobs().GetOrCreate(0x202U).position = { 1.51, 0, 3, 0 };
    fixture.runtime.Mobs().GetOrCreate(0x203U).position = { 0, 0, -1, 0 };
    fixture.Use(kChainAbilityId);
    REQUIRE(fixture.lua.dispatched.size() == 2U);
    CHECK(fixture.runtime.Mobs().Get(0x201U)->hp < 100000U);
    CHECK(fixture.runtime.Mobs().Get(0x202U)->hp == 100000U);
    CHECK(fixture.runtime.Mobs().Get(0x203U)->hp == 100000U);
}

TEST_CASE("Mob box skills use geometry and the eight target limit", "[map][battle][mob][aoe][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    ComboChainFixture fixture;
    fixture.session->character->position = { 0, 0, 19, 0 };
    auto& caster                         = fixture.runtime.Mobs().GetOrCreate(0x200U);
    caster.position = caster.homePosition = {};
    caster.currentAIState                 = MobAIState::Engaged;
    caster.enmity.AddEnmity(fixture.session->ActorId(), 100.0);
    caster.noAutoAttack = true;
    BattleCommandSpec spec;
    spec.commandType = BattleCommandType::WeaponSkill;
    spec.scriptName  = "mob-box-fixture";
    spec.range       = 20U;
    spec.rangeHeight = 10U;
    spec.aoeType     = 3U;
    spec.aoeTarget   = 1U;
    spec.aoeRange    = 20U;
    spec.rangeWidth  = 2U;
    REQUIRE(fixture.runtime.BattleCommands().Register(23984U, spec));
    for (std::uint32_t index = 1; index <= 13; ++index)
    {
        auto& mob     = fixture.runtime.Mobs().GetOrCreate(0x300U + index);
        mob.zoneId    = fixture.session->zoneId;
        mob.isHostile = false;
        mob.hp = mob.hpMax = 100000U;
        mob.position       = { 0, 0, static_cast<double>(11U - std::min(index, 10U)), 0 };
    }
    fixture.runtime.Mobs().GetOrCreate(0x30BU).position = { 1.51, 0, 1, 0 };
    fixture.runtime.Mobs().GetOrCreate(0x30CU).position = { 0, 5.01, 1, 0 };
    fixture.runtime.Mobs().GetOrCreate(0x30DU).position = { 0, 0, -1, 0 };
    const TargetFind     find(fixture.runtime.Sessions(), fixture.runtime.Mobs(), caster.actorId);
    BattleCommandRequest request;
    request.sourceActorId     = caster.actorId;
    request.targetActorId     = fixture.session->ActorId();
    request.commandType       = BattleCommandType::WeaponSkill;
    request.commandId         = 23984U;
    request.scriptName        = spec.scriptName;
    request.validCasterHandle = find.FindSingleTarget(caster.actorId, { TargetRelation::Self, TargetLife::Alive });
    request.validTargetHandle = find.FindSingleTarget(request.targetActorId, { TargetRelation::Hostile, TargetLife::Alive });
    request.validMobClassId   = caster.classId;
    request.validJob          = caster.currentJob;
    request.validLevel        = caster.level;
    request.nominalTpQuote    = 0U;
    request.effectiveMpQuote  = 0U;
    caster.activeSkillRequest = request;
    caster.skillResolveMillis = 1000U;
    REQUIRE(fixture.runtime.TickMobAt(caster.actorId, 1000U).Succeeded());
    REQUIRE(fixture.lua.mobRequests.size() == 8U);
    CHECK(fixture.lua.mobRequests.front().targetActorId == fixture.session->ActorId());
    for (std::size_t index = 1; index < fixture.lua.mobRequests.size(); ++index)
    {
        CHECK(fixture.lua.mobRequests[index].targetActorId == 0x30BU - index);
    }
}

TEST_CASE("Hallowed Ground spreads flat enmity to living hating mobs", "[map][battle][lua][enmity][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    namespace luaFixtures = bahamut::test::map_lua_runtime;
    for (const auto level : { 1U, 17U, 50U })
    {
        CAPTURE(level);
        auto seed = luaFixtures::MakeSession();
        seed.character->statusEffects.clear();
        bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
        auto                                                      zones = luaFixtures::MakeZoneRegistry();
        bahamut::lua::LuaHost                                     host(luaFixtures::ProjectScriptsRoot());
        REQUIRE(host.StartupSucceeded());
        LuaHostMapRuntime lua(host);
        SeededMapRuntime  runtime(zones, lua);
        REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
        auto* player = runtime.Sessions().GetSession(seed.sessionId);
        REQUIRE(player != nullptr);
        auto& caster         = *player->character;
        caster.actorState    = bahamut::protocol::map::kSetActorStateActive;
        caster.parameters.hp = caster.parameters.hpMax = 1000U;
        caster.parameters.mainSkill                    = bahamut::ClassId::Gla;
        caster.parameters.mainSkillLevel               = static_cast<std::uint16_t>(level);
        caster.currentJob                              = bahamut::ClassId::Pld;
        caster.position                                = {};
        INFO("Hallowed Ground is explicitly granted independently of the caster level");
        REQUIRE(runtime.LearnCommand(player->sessionId, caster.id, 27148U).Succeeded());
        player->statusEffects.RemoveAll();
        const auto abilities = LoadAbilitiesList();
        const auto hallowed  = std::find_if(abilities.begin(), abilities.end(), [](const Ability& ability)
                                            {
                                               return ability.id == 27148U;
                                            });
        REQUIRE(hallowed != abilities.end());
        REQUIRE(hallowed->battle.mainTarget == 31U);
        REQUIRE(runtime.BattleCommands().Register(27148U, hallowed->battle));
        for (std::uint32_t index = 0; index < 6; ++index)
        {
            auto& mob     = runtime.Mobs().GetOrCreate(0x40001000U + index);
            mob.zoneId    = player->zoneId;
            mob.isHostile = true;
            mob.hp = mob.hpMax = 100U;
            mob.position       = {};
            if (index != 4U)
            {
                mob.enmity.AddEnmity(caster.id, 1.0);
            }
        }
        runtime.Mobs().GetOrCreate(0x40001001U).position.x = 50.0;
        runtime.Mobs().GetOrCreate(0x40001002U).position.x = 50.01;
        runtime.Mobs().GetOrCreate(0x40001003U).hp         = 0U;
        runtime.Mobs().GetOrCreate(0x40001005U).zoneId += 1U;
        REQUIRE(runtime.CastBattleCommand(player->sessionId, 27148U, caster.id, 1000U).Succeeded());
        REQUIRE(runtime.TickBattleCommandsAt(player->sessionId, 7000U).Succeeded());
        const double share = 570.0;
        CHECK(runtime.Mobs().Get(0x40001000U)->enmity.EnmityForEntity(caster.id) == 1.0 + share);
        CHECK(runtime.Mobs().Get(0x40001001U)->enmity.EnmityForEntity(caster.id) == 1.0 + share);
        CHECK(runtime.Mobs().Get(0x40001002U)->enmity.EnmityForEntity(caster.id) == 1.0);
        CHECK(runtime.Mobs().Get(0x40001003U)->enmity.EnmityForEntity(caster.id) == 1.0);
        CHECK_FALSE(runtime.Mobs().Get(0x40001004U)->enmity.EnmityForEntity(caster.id).has_value());
        CHECK(runtime.Mobs().Get(0x40001005U)->enmity.EnmityForEntity(caster.id) == 1.0);
        REQUIRE(runtime.TickBattleCommandsAt(player->sessionId, 20000U).Succeeded());
        CHECK(runtime.Mobs().Get(0x40001000U)->enmity.EnmityForEntity(caster.id) == 1.0 + share);
    }
}

TEST_CASE("Combo chain opens only from a landed step one or a valid follow-up", "[map][battle][combo][map-runtime-battle-command]")
{
    SECTION("a missed opener does not open the chain")
    {
        ComboChainFixture fixture;
        fixture.lua.amounts = { 0U };
        fixture.Use(kChainFirstId);
        CHECK_FALSE(fixture.ChainOpen());
        fixture.lua.amounts = { 10U };
        fixture.Use(kChainSecondId);
        CHECK_FALSE(fixture.lua.combos.back());
        CHECK_FALSE(fixture.ChainOpen());
    }
    SECTION("a cold step two does not open the chain")
    {
        ComboChainFixture fixture;
        fixture.Use(kChainSecondId);
        CHECK_FALSE(fixture.ChainOpen());
        fixture.Use(kChainThirdId);
        CHECK_FALSE(fixture.lua.combos.back());
    }
    SECTION("a landed follow-up keeps the chain open")
    {
        ComboChainFixture fixture;
        fixture.Use(kChainFirstId);
        fixture.Use(kChainSecondId);
        CHECK(fixture.lua.combos.back());
        CHECK(fixture.ChainOpen());
        CHECK(fixture.session->lastBattleCommandId == kChainSecondId);
    }
    SECTION("a missed follow-up ends the chain")
    {
        ComboChainFixture fixture;
        fixture.Use(kChainFirstId);
        fixture.lua.amounts = { 0U };
        fixture.Use(kChainSecondId);
        CHECK_FALSE(fixture.ChainOpen());
    }
}

TEST_CASE("Combo chain follows the landed outcome and not the mitigated damage", "[map][battle][combo][map-runtime-battle-command]")
{
    using bahamut::map::BattleCommandType;
    // Stoneskin soaks the whole hit, so the row reaches the client with no damage.
    const auto shield = [](ComboChainFixture& fixture)
    {
        bahamut::map::MobState& target = fixture.runtime.Mobs().GetOrCreate(0x200);
        REQUIRE(target.statusEffects.Add(bahamut::map::StatusEffect::FromCharacterRow(
                    { static_cast<std::uint32_t>(bahamut::StatusEffect::Stoneskin), 60U, 1000U, 0U, 1U, 0U }, 1000U)) ==
                bahamut::map::AddResult::Applied);
        target.mobModifiers[129U] = 1000;
    };
    const auto registerSpellOpener = [](ComboChainFixture& fixture)
    {
        bahamut::map::BattleCommandSpec spell;
        spell.commandType = BattleCommandType::Magic;
        spell.scriptName  = "combo-fixture";
        spell.range       = 20;
        spell.rangeHeight = 10;
        spell.comboStep   = 1U;
        spell.comboId1    = kChainSecondId;
        REQUIRE(fixture.runtime.BattleCommands().Register(kChainFirstId, spell));
    };
    SECTION("a spell that landed and was fully absorbed opens the chain")
    {
        ComboChainFixture fixture;
        registerSpellOpener(fixture);
        shield(fixture);
        fixture.Use(kChainFirstId);
        CHECK(fixture.runtime.Mobs().Get(0x200)->hp == 100000U);
        CHECK(fixture.ChainOpen());
        fixture.Use(kChainSecondId);
        CHECK(fixture.lua.combos.back());
        CHECK(fixture.ChainOpen());
    }
    SECTION("a weaponskill that landed and was fully absorbed opens the chain")
    {
        ComboChainFixture fixture;
        shield(fixture);
        fixture.Use(kChainFirstId);
        CHECK(fixture.runtime.Mobs().Get(0x200)->hp == 100000U);
        CHECK(fixture.ChainOpen());
    }
    SECTION("a resisted spell does not open the chain whatever shields the target")
    {
        ComboChainFixture fixture;
        registerSpellOpener(fixture);
        shield(fixture);
        fixture.lua.amounts = { 0U };
        fixture.Use(kChainFirstId);
        CHECK_FALSE(fixture.ChainOpen());
    }
}

TEST_CASE("Combo follow-up costs no TP and an ineligible skill pays", "[map][battle][combo][map-runtime-battle-command]")
{
    using bahamut::map::BattleCommandType;
    SECTION("a valid follow-up debits no TP")
    {
        ComboChainFixture fixture;
        fixture.Register(kChainFirstId, BattleCommandType::WeaponSkill, 1U, kChainSecondId, 500U);
        fixture.Register(kChainSecondId, BattleCommandType::WeaponSkill, 2U, kChainThirdId, 700U);
        fixture.Use(kChainFirstId);
        CHECK(fixture.session->character->parameters.tp == 2500U);
        fixture.Use(kChainSecondId);
        CHECK(fixture.session->character->parameters.tp == 2500U);
    }
    SECTION("a cold skill debits its cost")
    {
        ComboChainFixture cold;
        cold.Register(kChainSecondId, BattleCommandType::WeaponSkill, 2U, kChainThirdId, 700U);
        cold.Use(kChainSecondId);
        CHECK(cold.session->character->parameters.tp == 2300U);
    }
    SECTION("admission lets a follow-up through with no TP")
    {
        ComboChainFixture fixture;
        fixture.Register(kChainFirstId, BattleCommandType::WeaponSkill, 1U, kChainSecondId, 500U);
        fixture.Register(kChainSecondId, BattleCommandType::WeaponSkill, 2U, kChainThirdId, 700U);
        fixture.Use(kChainFirstId);
        fixture.session->character->parameters.tp = 0U;
        fixture.Use(kChainSecondId);
        CHECK(fixture.lua.combos.back());
        CHECK(fixture.session->character->parameters.tp == 0U);
    }
    SECTION("admission refuses a cold skill without TP")
    {
        ComboChainFixture cold;
        cold.Register(kChainSecondId, BattleCommandType::WeaponSkill, 2U, kChainThirdId, 700U);
        cold.session->character->parameters.tp = 0U;
        CHECK(cold.Cast(kChainSecondId).error == bahamut::map::MapCastBattleCommandError::InsufficientTp);
    }
    SECTION("a spell follow-up pays its normal TP and MP")
    {
        ComboChainFixture fixture;
        fixture.Register(kChainFirstId, BattleCommandType::WeaponSkill, 1U, kChainSecondId, 500U);
        bahamut::map::BattleCommandSpec spell;
        spell.commandType = BattleCommandType::Magic;
        spell.scriptName  = "combo-fixture";
        spell.range       = 20;
        spell.rangeHeight = 10;
        spell.comboStep   = 2U;
        spell.tpCost      = 400U;
        spell.mpCost      = 10U;
        REQUIRE(fixture.runtime.BattleCommands().Register(kChainSecondId, spell));
        fixture.Use(kChainFirstId);
        REQUIRE(fixture.session->character->parameters.tp == 2500U);
        // The fixture id is not a catalog spell, so the quote is the raw 10 MP.
        fixture.session->character->parameters.mp = 0U;
        CHECK(fixture.Cast(kChainSecondId).error == bahamut::map::MapCastBattleCommandError::InsufficientMp);
        fixture.session->character->parameters.mp = 25U;
        fixture.Use(kChainSecondId);
        CHECK(fixture.lua.combos.back());
        CHECK(fixture.session->character->parameters.tp == 2100U);
        CHECK(fixture.session->character->parameters.mp == 15U);
    }
}

TEST_CASE("Presence of Mind makes the next spell instant and is consumed", "[map][battle][spell][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
    bahamut::map::MapRuntime&             runtime = primed.runtime;
    MapSession*                           session = runtime.Sessions().GetSession(0x100U);
    session->character->actorState                = bahamut::protocol::map::kSetActorStateActive;
    session->character->parameters.hp             = 100U;
    session->character->parameters.hpMax          = 100U;
    session->character->parameters.mp             = 1000U;
    session->character->parameters.mpMax          = 1000U;
    auto& mob                                     = runtime.Mobs().GetOrCreate(0x500U);
    mob.actorId                                   = 0x500U;
    mob.classId                                   = 2201407U;
    mob.zoneId                                    = session->zoneId;
    mob.isHostile                                 = true;
    mob.hp = mob.hpMax = 100000U;
    mob.position       = session->character->position;
    auto spec          = MakeThunderSpec();
    spec.castTimeMs    = 2000U;
    REQUIRE(runtime.BattleCommands().Register(kThunderCommandId, spec));
    BattleCommandSpec ability;
    ability.commandType = BattleCommandType::Ability;
    ability.scriptName  = "actions/abilities/provoke";
    ability.range       = 20U;
    ability.rangeHeight = 10U;
    REQUIRE(runtime.BattleCommands().Register(kChainAbilityId, ability));
    const EffectId presence    = ToEffectId(223116U - kCharacterStatusEffectIdBase);
    const auto     addPresence = [&]()
    {
        REQUIRE(runtime.AddActorStatusEffect(0x100U, 0x100U, 223116U, 1U, 0U, 30U, 0U).Succeeded());
        REQUIRE(session->statusEffects.Has(presence));
    };

    // Without the status the spell takes its cast time and its recast.
    std::uint64_t clock = 1000U;
    REQUIRE(runtime.CastBattleCommand(0x100U, kThunderCommandId, 0x500U, clock).Succeeded());
    CHECK(session->activeBattleCommand.CastDurationMs() > 0U);
    const std::uint64_t normalStart = WallClockMillis();
    REQUIRE(runtime.TickBattleCommandsAt(0x100U, clock + 10000U).finalized);
    CHECK(session->battleCommandReadyAt.at(kThunderCommandId) >= normalStart + 5000U);
    clock += 100000U;
    session->battleCommandReadyAt.clear();

    // An ability leaves the status alone.
    addPresence();
    REQUIRE(runtime.CastBattleCommand(0x100U, kChainAbilityId, 0x500U, clock).Succeeded());
    REQUIRE(runtime.TickBattleCommandsAt(0x100U, clock + 10000U).Succeeded());
    CHECK(session->statusEffects.Has(presence));
    clock += 100000U;

    // The next spell is instant, has no recast and consumes the status.
    REQUIRE(runtime.CastBattleCommand(0x100U, kThunderCommandId, 0x500U, clock).Succeeded());
    CHECK(session->activeBattleCommand.CastDurationMs() == 0U);
    const std::uint64_t instantStart = WallClockMillis();
    REQUIRE(runtime.TickBattleCommandsAt(0x100U, clock + 10000U).finalized);
    CHECK(session->battleCommandReadyAt.at(kThunderCommandId) <= instantStart + 2000U);
    CHECK_FALSE(session->statusEffects.Has(presence));
    clock += 100000U;
    session->battleCommandReadyAt.clear();

    // The following spell is back to its normal cast time.
    const auto normalAgain = runtime.CastBattleCommand(0x100U, kThunderCommandId, 0x500U, clock);
    INFO(ToString(normalAgain.error));
    REQUIRE(normalAgain.Succeeded());
    CHECK(session->activeBattleCommand.CastDurationMs() > 0U);
}

TEST_CASE("Antagonize scales native damage and heal enmity", "[map][battle][enmity][map-runtime-battle-command]")
{
    using namespace bahamut::map;

    struct Row
    {
        std::uint8_t tier;
        double       scale;
    };

    for (const Row row : { Row{ 0U, 1.0 }, Row{ 1U, 1.5 }, Row{ 2U, 1.65 } })
    {
        CAPTURE(row.tier);
        PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
        auto& [fixture, zones, lua, runtime] = primed;
        lua.resultAmount                     = 200U;
        MapSession* caster                   = runtime.Sessions().GetSession(0x100U);
        caster->character->actorState        = bahamut::protocol::map::kSetActorStateActive;
        caster->character->parameters.hpMax  = 1000U;
        caster->character->parameters.hp     = 700U;
        caster->character->parameters.mp     = 100U;
        caster->character->parameters.mpMax  = 100U;
        const std::uint32_t healer           = caster->character->id;
        auto&               mob              = runtime.Mobs().GetOrCreate(0x500U);
        mob.actorId                          = 0x500U;
        mob.classId                          = 2201407U;
        mob.zoneId                           = caster->zoneId;
        mob.isHostile                        = true;
        mob.hp = mob.hpMax = 100000U;
        if (row.tier != 0U)
        {
            REQUIRE(runtime.AddActorStatusEffect(0x100U, healer, 223251U, row.tier, 0U, 15U, 0U).Succeeded());
        }

        REQUIRE(runtime.DamageMob(0x500U, healer, 100U).Succeeded());
        REQUIRE(mob.enmity.EnmityForEntity(healer).has_value());
        CHECK(std::abs(*mob.enmity.EnmityForEntity(healer) - 100.0 * row.scale) < 1e-9);

        mob.enmity.Reset();
        mob.enmity.AddEnmity(healer, 10.0);
        auto spec       = *runtime.BattleCommands().Lookup(27346U);
        spec.scriptName = "actions/spells/cure";
        spec.mpCost     = 0U;
        runtime.BattleCommands().Register(27346U, spec);
        REQUIRE(runtime.CastBattleCommand(0x100U, 27346U, healer, 0U).Succeeded());
        REQUIRE(runtime.TickBattleCommandsAt(0x100U, 100000U).Succeeded());
        REQUIRE(lua.calls == 1U);
        CHECK(caster->character->parameters.hp == 900U);
        CHECK(std::abs(*mob.enmity.EnmityForEntity(healer) - (10.0 + 120.0 * row.scale)) < 1e-9);
    }
}

TEST_CASE("Auto-attack TP follows each landed hit", "[map][battle][autoattack][map-runtime-battle-command]")
{
    using namespace bahamut::map;

    struct Row
    {
        std::vector<std::uint16_t> amounts;
        std::uint16_t              landed; // rows that land on the mob
        std::uint32_t              mobHp;
        std::uint16_t              expectedTp;
    };

    // The last row kills a 1 HP mob with its first hit, so the second never lands.
    for (const Row row : { Row{ { 1U }, 1U, 8000U, 300U }, Row{ { 1U, 1U }, 2U, 8000U, 450U }, Row{ { 0U, 1U }, 1U, 8000U, 150U }, Row{ { 1U, 1U }, 1U, 1U, 300U } })
    {
        CAPTURE(row.amounts.size(), row.landed);
        bahamut::test::TestChar fixture = bahamut::test::TestChar::Create(MakeCharacter());
        auto                    zones   = MakeZoneRegistry();
        ComboTestRuntime        lua;
        lua.amounts = row.amounts;
        SeededMapRuntime runtime(zones, lua);
        PrimeLoggedInRuntime(runtime);
        MapSession* session               = runtime.Sessions().GetSession(0x100U);
        session->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
        session->character->parameters.tp = 0U;
        auto& mob                         = runtime.Mobs().GetOrCreate(0x200U);
        mob.actorId                       = 0x200U;
        mob.classId                       = 2201407U;
        mob.zoneId                        = session->zoneId;
        mob.isHostile                     = true;
        mob.hp = mob.hpMax                     = row.mobHp;
        mob.position                           = session->character->position;
        session->isAutoAttackEnabled           = true;
        session->attackTarget                  = 0x200U;
        const MapBattleCommandTickResult swing = runtime.TickBattleCommandsAt(0x100U, 10000U);
        REQUIRE(swing.Succeeded());

        // Each landed 1 HP row grants the mob ceil(1 * 1600 / 8000) = 1 TP; a
        // lethal row grants none.
        CHECK(mob.tp == (row.mobHp == 1U ? 0U : row.landed));
        CHECK(mob.hp == row.mobHp - row.landed);
        // A 3 s unarmed swing pays 300 TP; row 2 is a 150 TP kick even if row 1 misses.
        CHECK(session->character->parameters.tp == row.expectedTp);
        if (row.amounts.size() == 2U)
        {
            // A kill appends the defeat row after both hits.
            const std::uint32_t resultRows = row.mobHp == 1U ? 3U : 2U;
            bool                sawHitNums = false;
            for (const auto& packet : swing.clientSends)
            {
                if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX10) &&
                    ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultCountOffset) == resultRows)
                {
                    CHECK(packet.payload[bahamut::protocol::map::kCommandResultX10HitNumsOffset] == 1U);
                    CHECK(packet.payload[bahamut::protocol::map::kCommandResultX10HitNumsOffset + 1U] == 2U);
                    sawHitNums = true;
                }
            }
            CHECK(sawHitNums);
        }
    }
}

TEST_CASE("Quelling Strike adds TP to the next auto-attack only when it lands, and ends", "[map][battle][autoattack][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kQuellingStrike = 223104U;
    for (const bool lands : { true, false })
    {
        CAPTURE(lands);
        bahamut::test::TestChar fixture = bahamut::test::TestChar::Create(MakeCharacter());
        auto                    zones   = MakeZoneRegistry();
        ComboTestRuntime        lua;
        lua.amounts = { static_cast<std::uint16_t>(lands ? 1U : 0U) };
        SeededMapRuntime runtime(zones, lua);
        PrimeLoggedInRuntime(runtime);
        MapSession* session               = runtime.Sessions().GetSession(0x100U);
        session->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
        session->character->parameters.tp = 0U;
        auto& mob                         = runtime.Mobs().GetOrCreate(0x200U);
        mob.actorId                       = 0x200U;
        mob.classId                       = 2201407U;
        mob.zoneId                        = session->zoneId;
        mob.isHostile                     = true;
        mob.hp = mob.hpMax           = 8000U;
        mob.position                 = session->character->position;
        session->isAutoAttackEnabled = true;
        session->attackTarget        = 0x200U;
        REQUIRE(runtime.AddActorStatusEffect(0x100U, session->character->id, kQuellingStrike, 0U, 300U, 30U, 0U, session->character->id).Succeeded());
        const EffectId held = ToEffectId(kQuellingStrike - kCharacterStatusEffectIdBase);
        REQUIRE(session->statusEffects.Has(held));

        REQUIRE(runtime.TickBattleCommandsAt(0x100U, 10000U).Succeeded());

        // A landed unarmed swing pays 300 TP itself, so the status adds 300 more.
        CHECK(session->character->parameters.tp == (lands ? 600U : 0U));
        CHECK_FALSE(session->statusEffects.Has(held));
    }
}

TEST_CASE("Quelling Strike adds its TP to the next weaponskill payment and ends", "[map][battle][abilities][resources][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kQuellingStrike = 223104U;

    struct Row
    {
        BattleCommandType type;
        std::uint64_t     magnitude;
        std::uint16_t     startTp;
        std::uint16_t     expectedTp;
        bool              ends;
    };

    // The bonus joins the cost in one payment, so a full pool is clamped once:
    // 3000 - 1000 + 300. An ability pays nothing and leaves the status.
    for (const Row row : { Row{ BattleCommandType::WeaponSkill, 300U, 2000U, 1300U, true },
                           Row{ BattleCommandType::WeaponSkill, 450U, 2000U, 1450U, true },
                           Row{ BattleCommandType::WeaponSkill, 300U, 3000U, 2300U, true },
                           Row{ BattleCommandType::Ability, 300U, 2000U, 2000U, false } })
    {
        CAPTURE(static_cast<int>(row.type), row.magnitude, row.startTp);
        PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
        auto& [fixture, zones, lua, runtime] = primed;
        auto* session                        = runtime.Sessions().GetSession(0x100U);
        REQUIRE(session != nullptr);
        auto& character         = *session->character;
        character.actorState    = bahamut::protocol::map::kSetActorStateActive;
        character.parameters.tp = row.startTp;
        auto& mob               = runtime.Mobs().GetOrCreate(0x500U);
        mob.actorId             = 0x500U;
        mob.classId             = 2201407U;
        mob.zoneId              = session->zoneId;
        mob.isHostile           = true;
        mob.hp = mob.hpMax = 1000U;
        mob.position       = character.position;
        BattleCommandSpec spec;
        spec.commandType = row.type;
        spec.scriptName  = row.type == BattleCommandType::WeaponSkill ? "actions/weaponskills/whirlwind" : "actions/abilities/second_wind";
        spec.mainTarget  = 768U;
        spec.tpCost      = row.type == BattleCommandType::WeaponSkill ? 1000U : 0U;
        runtime.BattleCommands().Register(11001U, spec);
        REQUIRE(runtime.AddActorStatusEffect(0x100U, character.id, kQuellingStrike, 0U, row.magnitude, 30U, 0U, character.id).Succeeded());
        const auto held = ToEffectId(kQuellingStrike - kCharacterStatusEffectIdBase);
        REQUIRE(session->statusEffects.Has(held));

        REQUIRE(runtime.CastBattleCommand(0x100U, 11001U, 0x500U, 1000U).Succeeded());
        REQUIRE(runtime.TickBattleCommandsAt(0x100U, 100000U).Succeeded());

        CHECK(character.parameters.tp == row.expectedTp);
        CHECK(session->statusEffects.Has(held) == !row.ends);
    }
}

namespace
{

// A killed mob's 0x0134: main state Dead, sub state 3 [RCAP].
constexpr std::uint64_t kMobKoState =
    bahamut::protocol::map::kSetActorStateDead | (std::uint64_t{ 3U } << 8U);
constexpr std::uint16_t kDefeatTextId      = 30116U;
constexpr std::uint32_t kStateFlushAnimId  = 0x7C000062U;
constexpr std::uint32_t kKillCasterActorId = 0x100U;
constexpr std::uint32_t kKillMobActorId    = 0x200U;

struct KillResultRow
{
    std::uint32_t targetId;
    std::uint16_t amount;
    std::uint16_t textId;
    std::uint8_t  hitNum;
};

bool IsCommandResult(const bahamut::protocol::SubPacket& packet)
{
    return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) ||
           HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX10) ||
           HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX18);
}

std::vector<KillResultRow> KillResultRows(const bahamut::protocol::SubPacket& packet)
{
    using namespace bahamut::protocol::map;
    const bool                 x01   = HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01);
    const bool                 x10   = HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX10);
    const auto                 count = x01 ? 1U : ReadUInt32At(packet.payload, kCommandResultCountOffset);
    std::vector<KillResultRow> rows;
    for (std::uint32_t i = 0U; i < count; ++i)
    {
        const std::size_t target = x01 ? kCommandResultX01TargetIdOffset : (x10 ? kCommandResultX10TargetIdsOffset : kCommandResultX18TargetIdsOffset) + i * 4U;
        const std::size_t amount = x01 ? kCommandResultX01AmountOffset : (x10 ? kCommandResultX10AmountsOffset : kCommandResultX18AmountsOffset) + i * 2U;
        const std::size_t text   = x01 ? kCommandResultX01TextIdOffset : (x10 ? kCommandResultX10TextIdsOffset : kCommandResultX18TextIdsOffset) + i * 2U;
        const std::size_t hitNum = x01 ? kCommandResultX01HitNumOffset : (x10 ? kCommandResultX10HitNumsOffset : kCommandResultX18HitNumsOffset) + i;
        rows.push_back({ ReadUInt32At(packet.payload, target),
                         ReadUInt16At(packet.payload, amount),
                         ReadUInt16At(packet.payload, text),
                         ReadUInt8At(packet.payload, hitNum) });
    }
    return rows;
}

// Indexes of the caster's command results for commandId.
std::vector<std::size_t> CasterResults(const std::vector<bahamut::protocol::SubPacket>& sends, std::uint16_t commandId)
{
    std::vector<std::size_t> indexes;
    for (std::size_t i = 0U; i < sends.size(); ++i)
    {
        if (IsCommandResult(sends[i]) &&
            ReadUInt32At(sends[i].payload, bahamut::protocol::map::kCommandResultSourceActorOffset) == kKillCasterActorId &&
            ReadUInt16At(sends[i].payload, bahamut::protocol::map::kCommandResultCommandIdOffset) == commandId)
        {
            indexes.push_back(i);
        }
    }
    return indexes;
}

// Indexes of every Dead 0x0134 the mob sent, whatever its sub state.
std::vector<std::size_t> MobDeathStates(const std::vector<bahamut::protocol::SubPacket>& sends)
{
    std::vector<std::size_t> indexes;
    for (std::size_t i = 0U; i < sends.size(); ++i)
    {
        if (sends[i].header.sourceId == kKillMobActorId &&
            HasOpcode(sends[i], bahamut::protocol::MapServerOpcode::SetActorState) &&
            sends[i].payload[0] == static_cast<std::uint8_t>(bahamut::protocol::map::kSetActorStateDead))
        {
            indexes.push_back(i);
        }
    }
    return indexes;
}

// The mob's own state-flush X00/X01 pair, which would play the death at once.
bool MobFlushCompanionAfter(const std::vector<bahamut::protocol::SubPacket>& sends, std::size_t from)
{
    using namespace bahamut::protocol::map;
    for (std::size_t i = from; i < sends.size(); ++i)
    {
        const bahamut::protocol::SubPacket& packet = sends[i];
        const bool                          x00    = HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX00);
        const bool                          x01    = HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01);
        if ((!x00 && !x01) || ReadUInt32At(packet.payload, kCommandResultSourceActorOffset) != kKillMobActorId)
        {
            continue;
        }
        if (x00)
        {
            return true;
        }
        if (ReadUInt32At(packet.payload, kCommandResultAnimationOffset) == kStateFlushAnimId &&
            ReadUInt16At(packet.payload, kCommandResultCommandIdOffset) == static_cast<std::uint16_t>(bahamut::Command::ActiveMode))
        {
            return true;
        }
    }
    return false;
}

bahamut::map::MobState& PlaceKillTarget(bahamut::map::MapRuntime& runtime, const bahamut::map::MapSession& session, std::uint32_t hp)
{
    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(kKillMobActorId);
    mob.actorId                 = kKillMobActorId;
    mob.classId                 = 2201407U;
    mob.zoneId                  = session.zoneId;
    mob.isHostile               = true;
    mob.noExperience            = true;
    mob.hp = mob.hpMax = hp;
    mob.position       = session.character->position;
    return mob;
}

void CheckKillOrder(const std::vector<bahamut::protocol::SubPacket>& sends, std::uint16_t commandId)
{
    const auto isDefeat = [](const KillResultRow& row)
    {
        return row.textId == kDefeatTextId;
    };
    const std::vector<std::size_t> deaths = MobDeathStates(sends);
    // The trio's own 0x0134 is replaced, not sent beside the KO state.
    REQUIRE(deaths.size() == 1U);
    CHECK(ReadUInt64At(sends[deaths[0]].payload, 0U) == kMobKoState);
    CHECK_FALSE(MobFlushCompanionAfter(sends, deaths[0]));

    std::optional<std::size_t> killing;
    for (const std::size_t index : CasterResults(sends, commandId))
    {
        const std::vector<KillResultRow> rows = KillResultRows(sends[index]);
        if (std::any_of(rows.begin(), rows.end(), isDefeat))
        {
            REQUIRE_FALSE(killing.has_value());
            killing = index;
        }
    }
    REQUIRE(killing.has_value());
    CHECK(deaths[0] < *killing);

    const std::vector<KillResultRow> rows = KillResultRows(sends[*killing]);
    REQUIRE(rows.size() >= 2U);
    CHECK(std::any_of(rows.begin(), rows.end(), [](const KillResultRow& row)
                      {
                          return row.targetId == kKillMobActorId && row.textId != kDefeatTextId;
                      }));
    CHECK(rows.back().targetId == kKillMobActorId);
    CHECK(rows.back().textId == kDefeatTextId);
    CHECK(rows.back().amount == 0U);
    CHECK(rows.back().hitNum == 1U);
    CHECK(std::count_if(rows.begin(), rows.end(), isDefeat) == 1);
}

void CheckNoKill(const std::vector<bahamut::protocol::SubPacket>& sends, std::uint16_t commandId)
{
    CHECK(MobDeathStates(sends).empty());
    const std::vector<std::size_t> results = CasterResults(sends, commandId);
    REQUIRE_FALSE(results.empty());
    for (const std::size_t index : results)
    {
        const std::vector<KillResultRow> rows = KillResultRows(sends[index]);
        CHECK(std::none_of(rows.begin(), rows.end(), [](const KillResultRow& row)
                           {
                               return row.textId == kDefeatTextId;
                           }));
    }
}

} // namespace

TEST_CASE("A weaponskill kill sends the mob death ahead of its defeat result", "[map][battle][kill][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t kWhirlwindCommandId = 11001U;
    for (const bool lethal : { true, false })
    {
        CAPTURE(lethal);
        bahamut::test::TestChar fixture = bahamut::test::TestChar::Create(MakeCharacter());
        auto                    zones   = MakeZoneRegistry();
        ComboTestRuntime        lua;
        lua.amounts = { 100U };
        SeededMapRuntime runtime(zones, lua);
        PrimeLoggedInRuntime(runtime);
        REQUIRE(runtime.BattleCommands().Register(
            kWhirlwindCommandId,
            BattleCommandSpec{ BattleCommandType::WeaponSkill, "actions/weaponskills/whirlwind" }));
        MapSession* caster               = runtime.Sessions().GetSession(0x100U);
        caster->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
        caster->character->parameters.tp = 1500U;
        MobState& mob                    = PlaceKillTarget(runtime, *caster, lethal ? 50U : 1000U);

        REQUIRE(runtime.CastBattleCommand(0x100U, kWhirlwindCommandId, kKillMobActorId, 0U).Succeeded());
        const MapBattleCommandTickResult tick = runtime.TickBattleCommandsAt(0x100U, 1600U);
        REQUIRE(tick.Succeeded());
        CHECK((lethal ? mob.hp == 0U : mob.hp > 0U && mob.hp < 1000U));
        if (lethal)
        {
            CheckKillOrder(tick.clientSends, kWhirlwindCommandId);
        }
        else
        {
            CheckNoKill(tick.clientSends, kWhirlwindCommandId);
        }
    }
}

TEST_CASE("An auto-attack kill rebuilds the swing with a defeat row after the death", "[map][battle][autoattack][kill][map-runtime-battle-command]")
{
    using namespace bahamut::map;

    struct Row
    {
        std::vector<std::uint16_t> amounts;
        std::uint32_t              mobHp;
        bool                       lethal;
    };

    // The two-row swing kills with its first hit.
    for (const Row row : { Row{ { 100U }, 50U, true }, Row{ { 1U, 1U }, 1U, true }, Row{ { 100U }, 8000U, false } })
    {
        CAPTURE(row.amounts.size(), row.mobHp);
        bahamut::test::TestChar fixture = bahamut::test::TestChar::Create(MakeCharacter());
        auto                    zones   = MakeZoneRegistry();
        ComboTestRuntime        lua;
        lua.amounts = row.amounts;
        SeededMapRuntime runtime(zones, lua);
        PrimeLoggedInRuntime(runtime);
        MapSession* session            = runtime.Sessions().GetSession(0x100U);
        session->character->actorState = bahamut::protocol::map::kSetActorStateActive;
        MobState& mob                  = PlaceKillTarget(runtime, *session, row.mobHp);
        session->isAutoAttackEnabled   = true;
        session->attackTarget          = kKillMobActorId;

        const MapBattleCommandTickResult swing = runtime.TickBattleCommandsAt(0x100U, 10000U);
        REQUIRE(swing.Succeeded());
        REQUIRE(lua.dispatched.size() == 1U);
        constexpr auto kAutoAttackCommandId = static_cast<std::uint16_t>(bahamut::Command::AutoAttack);
        if (row.lethal)
        {
            CHECK(mob.hp == 0U);
            CheckKillOrder(swing.clientSends, kAutoAttackCommandId);
            const std::vector<std::size_t> results = CasterResults(swing.clientSends, kAutoAttackCommandId);
            REQUIRE(results.size() == 1U);
            // Every swing row stays, then the defeat row.
            CHECK(KillResultRows(swing.clientSends[results[0]]).size() == row.amounts.size() + 1U);
        }
        else
        {
            CHECK(mob.hp == 7900U);
            CheckNoKill(swing.clientSends, kAutoAttackCommandId);
        }
    }
}

TEST_CASE("The first auto-attack waits three quarters of the weapon delay", "[map][battle][autoattack][map-runtime-battle-command]")
{
    using namespace bahamut::map;

    struct Timing
    {
        std::uint32_t weaponDelay;
        std::int32_t  modifier;
        std::uint32_t slow;
        std::uint64_t interval;
    };

    for (const Timing timing : { Timing{ 3000U, 0, 0U, 3000U }, Timing{ 4200U, 0, 0U, 4200U }, Timing{ 2900U, 0, 0U, 2900U }, Timing{ 2900U, -957, 0U, 1943U }, Timing{ 2900U, -957, 25U, 2428U } })
    {
        const auto delayMs = timing.interval;
        for (const bool alreadyDrawn : { false, true })
        {
            CAPTURE(delayMs, alreadyDrawn);
            bahamut::test::TestChar fixture = bahamut::test::TestChar::Create(MakeCharacterWithTwoNormalItems());
            auto                    zones   = MakeZoneRegistry();
            ComboTestRuntime        lua;
            lua.metadata.itemData = MapLuaItemEntry{ .itemId = 6001U, .damageIntervalMs = timing.weaponDelay };
            SeededMapRuntime runtime(zones, lua);
            PrimeLoggedInRuntime(runtime);
            auto* session = runtime.Sessions().GetSession(0x100U);
            session->actorModifiers.push_back({ session->ActorId(), 59U, timing.modifier });
            if (timing.slow != 0U)
            {
                StatusEffect slow;
                slow.id        = ToEffectId(223003U);
                slow.magnitude = timing.slow;
                REQUIRE(session->statusEffects.Add(slow) == AddResult::Applied);
            }
            session->character->activeEquipment.entries = { { 0U, 5001U, 6001U, 0U } };
            session->character->actorState              = alreadyDrawn
                                                              ? bahamut::protocol::map::kSetActorStateActive
                                                              : bahamut::protocol::map::kSetActorStatePassive;
            auto& mob                                   = runtime.Mobs().GetOrCreate(0x200U);
            mob.actorId                                 = 0x200U;
            mob.zoneId                                  = session->zoneId;
            mob.isHostile                               = true;
            mob.hp = mob.hpMax = 8000U;
            mob.position       = session->character->position;

            const auto before = WallClockMillis();
            REQUIRE(runtime.EngagePlayer(0x100U, mob.actorId).Succeeded());
            const auto after = WallClockMillis();
            const auto due   = session->activeBattleCommand.LastAttackAt() + delayMs;
            CHECK(due >= before + delayMs - delayMs / 4U);
            CHECK(due <= after + delayMs - delayMs / 4U);
            REQUIRE(runtime.EngagePlayer(0x100U, mob.actorId).Succeeded());
            CHECK(session->activeBattleCommand.LastAttackAt() + delayMs == due);
            REQUIRE(runtime.TickBattleCommandsAt(0x100U, due - 1U).Succeeded());
            CHECK(lua.dispatched.empty());
            REQUIRE(runtime.TickBattleCommandsAt(0x100U, due).Succeeded());
            REQUIRE(lua.dispatched.size() == 1U);
            REQUIRE(runtime.TickBattleCommandsAt(0x100U, due + delayMs - 1U).Succeeded());
            CHECK(lua.dispatched.size() == 1U);
            REQUIRE(runtime.TickBattleCommandsAt(0x100U, due + delayMs).Succeeded());
            CHECK(lua.dispatched.size() == 2U);
        }
    }
}

TEST_CASE("Combat cadence preserves 2500ms weapon spacing", "[map][battle][autoattack][cadence][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    REQUIRE(kCombatTickInterval == std::chrono::milliseconds{ 333 });
    auto             fixture = bahamut::test::TestChar::Create(MakeCharacterWithTwoNormalItems());
    auto             zones   = MakeZoneRegistry();
    ComboTestRuntime lua;
    lua.metadata.itemData = MapLuaItemEntry{ .itemId = 6001U, .damageIntervalMs = 2500U };
    SeededMapRuntime runtime(zones, lua);
    PrimeLoggedInRuntime(runtime);
    auto* session                               = runtime.Sessions().GetSession(0x100U);
    session->character->activeEquipment.entries = { { 0U, 5001U, 6001U, 0U } };
    session->character->actorState              = bahamut::protocol::map::kSetActorStateActive;
    auto& mob                                   = runtime.Mobs().GetOrCreate(0x200U);
    mob.actorId                                 = 0x200U;
    mob.zoneId                                  = session->zoneId;
    mob.isHostile                               = true;
    mob.noAutoAttack                            = true;
    mob.hp = mob.hpMax            = 100000U;
    mob.position                  = session->character->position;
    session->isAutoAttackEnabled  = true;
    session->attackTarget         = mob.actorId;
    constexpr std::uint64_t start = 10000U;
    session->activeBattleCommand.MarkAttacked(start);
    std::vector<std::uint64_t> swings;
    const auto                 tickMs = static_cast<std::uint64_t>(kCombatTickInterval.count());
    for (std::uint64_t now = start + tickMs; now <= start + 51000U; now += tickMs)
    {
        const auto before = lua.dispatched.size();
        runtime.TickCombat(now);
        if (lua.dispatched.size() != before)
        {
            REQUIRE(lua.dispatched.size() == before + 1U);
            swings.push_back(now);
            const auto due = start + swings.size() * 2500U;
            CHECK(now >= due);
            CHECK(now - due < tickMs);
            CHECK(session->activeBattleCommand.LastAttackAt() == due);
        }
    }
    REQUIRE(swings.size() == 20U);
    bool shorterGap = false;
    bool longerGap  = false;
    for (std::size_t index = 1U; index < swings.size(); ++index)
    {
        const auto gap = swings[index] - swings[index - 1U];
        CHECK((gap == 2331U || gap == 2664U));
        shorterGap = shorterGap || gap == 2331U;
        longerGap  = longerGap || gap == 2664U;
    }
    CHECK(shorterGap);
    CHECK(longerGap);
    const auto span      = swings.back() - swings.front();
    const auto idealSpan = (swings.size() - 1U) * 2500U;
    CHECK(std::abs(static_cast<double>(span) - static_cast<double>(idealSpan)) < static_cast<double>(tickMs));

    const auto beforePause = lua.dispatched.size();
    runtime.TickCombat(start + 100000U);
    REQUIRE(lua.dispatched.size() == beforePause + 1U);
    runtime.TickCombat(start + 100000U + tickMs);
    CHECK(lua.dispatched.size() == beforePause + 1U);
}

TEST_CASE("Combat cadence restarts the delay after a held swing", "[map][battle][autoattack][cadence][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    auto             fixture = bahamut::test::TestChar::Create(MakeCharacterWithTwoNormalItems());
    auto             zones   = MakeZoneRegistry();
    ComboTestRuntime lua;
    lua.metadata.itemData = MapLuaItemEntry{ .itemId = 6001U, .damageIntervalMs = 2500U };
    SeededMapRuntime runtime(zones, lua);
    PrimeLoggedInRuntime(runtime);
    auto* session                               = runtime.Sessions().GetSession(0x100U);
    session->character->activeEquipment.entries = { { 0U, 5001U, 6001U, 0U } };
    session->character->actorState              = bahamut::protocol::map::kSetActorStateActive;
    auto& mob                                   = runtime.Mobs().GetOrCreate(0x200U);
    mob.actorId                                 = 0x200U;
    mob.zoneId                                  = session->zoneId;
    mob.isHostile                               = true;
    mob.noAutoAttack                            = true;
    mob.hp = mob.hpMax            = 100000U;
    mob.position                  = session->character->position;
    session->isAutoAttackEnabled  = true;
    session->attackTarget         = mob.actorId;
    constexpr std::uint64_t start = 10000U;
    session->activeBattleCommand.MarkAttacked(start);
    const auto tickMs = static_cast<std::uint64_t>(kCombatTickInterval.count());

    // The swing was held back 1.7 delays, so it lands late and restarts the delay.
    const std::uint64_t heldSwing = start + 13U * tickMs;
    runtime.TickCombat(heldSwing);
    REQUIRE(lua.dispatched.size() == 1U);
    CHECK(session->activeBattleCommand.LastAttackAt() == heldSwing);

    std::uint64_t nextSwing = 0U;
    for (std::uint64_t now = heldSwing + tickMs; now <= heldSwing + 4U * 2500U && nextSwing == 0U; now += tickMs)
    {
        runtime.TickCombat(now);
        if (lua.dispatched.size() == 2U)
        {
            nextSwing = now;
        }
    }
    REQUIRE(nextSwing != 0U);
    CHECK(nextSwing - heldSwing >= 2500U);
}

TEST_CASE("Combat cadence resolves a cast on the next tick", "[map][battle][cast][cadence][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    constexpr std::uint64_t start = 10000U;
    // Ticks the cast at the given step and returns when its action resolved.
    const auto resolveAt = [](const std::uint64_t stepMs) -> std::uint64_t
    {
        PrimedMapRuntime<PendingSpellRuntime> primed(MakeCharacter());
        auto& [fixture, zones, lua, runtime] = primed;
        auto* caster                         = runtime.Sessions().GetSession(0x100U);
        caster->character->actorState        = bahamut::protocol::map::kSetActorStateActive;
        // Guarded spells require a living caster handle at admission and resolution.
        caster->character->parameters.hp = caster->character->parameters.hpMax = 100U;
        auto& mob                                                              = runtime.Mobs().GetOrCreate(0x500U);
        mob.actorId                                                            = 0x500U;
        mob.classId                                                            = 2201407U;
        mob.zoneId                                                             = caster->zoneId;
        mob.isHostile                                                          = true;
        mob.noAutoAttack                                                       = true;
        mob.hp = mob.hpMax = 1000U;
        mob.position       = caster->character->position;
        auto spec          = MakeThunderSpec();
        spec.mpCost        = 0U;
        REQUIRE(runtime.BattleCommands().Register(kThunderCommandId, spec));
        REQUIRE(runtime.CastBattleCommand(0x100U, kThunderCommandId, mob.actorId, start).Succeeded());
        REQUIRE(caster->activeBattleCommand.CurrentRequest().validCasterHandle.has_value());
        REQUIRE(caster->activeBattleCommand.CurrentRequest().validTargetHandle.has_value());
        REQUIRE(caster->activeBattleCommand.CastDurationMs() > 0U);
        const auto castEnd = caster->activeBattleCommand.CastStartedAt() + caster->activeBattleCommand.CastDurationMs();
        for (std::uint64_t now = start + stepMs; now < start + 60000U; now += stepMs)
        {
            runtime.TickCombat(now);
            if (lua.calls != 0U)
            {
                CHECK(now >= castEnd);
                CHECK(lua.calls == 1U);
                CHECK(mob.hp == 900U);
                runtime.TickCombat(now + stepMs);
                CHECK(lua.calls == 1U);
                return now;
            }
        }
        FAIL("the cast never resolved");
        return 0U;
    };
    const auto exact   = resolveAt(1U);
    const auto tickMs  = static_cast<std::uint64_t>(kCombatTickInterval.count());
    const auto cadence = resolveAt(tickMs);
    CHECK(cadence >= exact);
    CHECK(cadence - exact < tickMs);
}

TEST_CASE("A passive Cure completes or cancels without drawing", "[map][battle][lua][cast][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const bool cancel : { false, true })
    {
        CAPTURE(cancel);
        auto seed = bahamut::test::map_lua_runtime::MakeSession();
        seed.character->statusEffects.clear();
        bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
        auto                                                      zones = bahamut::test::map_lua_runtime::MakeZoneRegistry();
        bahamut::lua::LuaHost                                     host(bahamut::test::map_lua_runtime::ProjectScriptsRoot());
        REQUIRE(host.StartupSucceeded());
        LuaHostMapRuntime lua(host);
        SeededMapRuntime  runtime(zones, lua);
        REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
        auto* player = runtime.Sessions().GetSession(seed.sessionId);
        REQUIRE(player != nullptr);
        auto& caster                     = *player->character;
        caster.actorState                = bahamut::protocol::map::kSetActorStatePassive;
        caster.parameters.mainSkill      = bahamut::ClassId::Cnj;
        caster.parameters.mainSkillLevel = 6U;
        caster.classLevels.cnj           = 6U;
        caster.currentJob                = bahamut::kNoClassId;
        caster.parameters.hp             = 50U;
        caster.parameters.hpMax          = 1000U;
        caster.parameters.mp             = 7U;
        caster.parameters.mpMax          = 1000U;
        caster.hotbar.classId            = bahamut::ClassId::Cnj;
        caster.hotbar.entries            = { { 5U, 27346U, 0U } };
        runtime.Commands().availabilityIndex.Add(bahamut::ClassId::Cnj, 2U, 27346U);
        runtime.Commands().levelIndex.Add(bahamut::ClassId::Cnj, 2U, 27346U);
        player->statusEffects.RemoveAll();
        const auto spells = LoadSpellList();
        const auto cure   = std::find_if(spells.begin(), spells.end(), [](const Spell& spell)
                                         {
                                           return spell.id == 27346U;
                                         });
        REQUIRE(cure != spells.end());
        REQUIRE(cure->battle.mpCost == 40U);
        REQUIRE(cure->battle.castTimeMs == 2000U);
        REQUIRE(runtime.BattleCommands().Register(27346U, cure->battle));
        const auto started = runtime.ProcessCommandRequest(player->sessionId, 27346U, caster.id, 1000U);
        REQUIRE(started.Succeeded());
        CHECK(caster.actorState == bahamut::protocol::map::kSetActorStatePassive);
        CHECK(player->activeBattleCommand.CastStartedAt() == 1000U);
        CHECK(HasPlayerCastStateStart(started.clientSends, caster.id, 27346U));
        CHECK(std::none_of(started.clientSends.begin(), started.clientSends.end(), [](const auto& packet)
                           {
                               return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorState);
                           }));
        if (cancel)
        {
            const auto cancelled = runtime.DisengagePlayer(player->sessionId);
            CHECK(HasPlayerCastStateValues(cancelled.clientSends, caster.id, 0U, 0U));
        }
        const auto tick = runtime.TickBattleCommandsAt(player->sessionId, 10000U);
        CHECK(tick.finalized == !cancel);
        CHECK(caster.parameters.mp == (cancel ? 7U : 0U));
        CHECK((cancel ? caster.parameters.hp == 50U : caster.parameters.hp > 50U));
        CHECK(caster.actorState == bahamut::protocol::map::kSetActorStatePassive);
        CHECK(player->battleCommandReadyAt.contains(27346U) == !cancel);
        const auto hp = caster.parameters.hp;
        CHECK_FALSE(runtime.TickBattleCommandsAt(player->sessionId, 100000U).finalized);
        CHECK(caster.parameters.hp == hp);
    }
}

TEST_CASE("Real Light Shot recast uses the fractional bow delay", "[map][battle][lua][recast][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    auto                  fixture = bahamut::test::TestChar::Create(MakeManualShotCharacter());
    auto                  zones   = MakeZoneRegistry();
    bahamut::lua::LuaHost host(bahamut::test::map_lua_runtime::ProjectScriptsRoot());
    REQUIRE(host.StartupSucceeded());
    const auto catalog = QueryItems{}.GetItems();
    REQUIRE(catalog.Succeeded());
    LuaHostMapRuntime lua(host, {}, {}, catalog.entries);
    SeededMapRuntime  runtime(zones, lua);
    PrimeLoggedInRuntime(runtime);
    SetUpManualShot(runtime, 27259U);
    auto* player                      = runtime.Sessions().GetSession(0x100U);
    player->character->hotbar.entries = { { 5U, 27259U, 0U } };
    const auto abilities              = LoadAbilitiesList();
    const auto shot                   = std::find_if(abilities.begin(), abilities.end(), [](const Ability& ability)
                                                     {
                                       return ability.id == 27259U;
                                                     });
    REQUIRE(shot != abilities.end());
    REQUIRE(shot->battle.recastSeconds == 0U);
    REQUIRE(runtime.BattleCommands().Register(27259U, shot->battle));
    // Shortbow 4070001 has a 3.5-second damage_interval in the weapon table.
    const auto bow = lua.FindItemData(4070001U);
    REQUIRE(bow.has_value());
    REQUIRE(bow->damageIntervalMs == 3500U);
    REQUIRE(runtime.CastBattleCommand(0x100U, 27259U, 0x200U, 1000U).Succeeded());
    const auto before = WallClockMillis();
    const auto tick   = runtime.TickBattleCommandsAt(0x100U, 10000U);
    const auto after  = WallClockMillis();
    REQUIRE(tick.finalized);
    const auto ready = player->battleCommandReadyAt.at(27259U);
    CHECK(ready >= before + 3500U);
    CHECK(ready <= after + 3500U);
    std::size_t recastPackets = 0U;
    for (const auto& packet : tick.clientSends)
    {
        const auto value = FindProperty(packet, "charaWork.parameterTemp.maxCommandRecastTime[5]");
        if (value.has_value())
        {
            CHECK(ReadUInt16At(packet.payload, value->valueOffset) == 4U);
            ++recastPackets;
        }
    }
    CHECK(recastPackets == 1U);
    CHECK(player->character->itemPackages[0].items[1].quantity == 16U);
    player->activeBattleCommand.Cancel(ready - 1U);
    CHECK(runtime.CastBattleCommand(0x100U, 27259U, 0x200U, ready - 1U).error == MapCastBattleCommandError::RecastNotReady);
    CHECK(runtime.CastBattleCommand(0x100U, 27259U, 0x200U, ready).Succeeded());
}

TEST_CASE("Real script recasts reach native admission and the hotbar", "[map][battle][lua][recast][map-runtime-battle-command]")
{
    using namespace bahamut::map;

    struct Recast
    {
        std::uint16_t command;
        std::uint16_t trait;
        std::uint32_t seconds;
        bool          zeroCatalogRecast = false;
    };

    for (const Recast row : { Recast{ 27102U, 0U, 60U }, Recast{ 27102U, 27122U, 45U }, Recast{ 27182U, 27202U, 45U }, Recast{ 27303U, 27322U, 60U }, Recast{ 27102U, 27122U, 0U, true } })
    {
        CAPTURE(row.command, row.trait, row.zeroCatalogRecast);
        auto seed = bahamut::test::map_lua_runtime::MakeSession();
        seed.character->statusEffects.clear();
        bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
        auto                                                      zones = bahamut::test::map_lua_runtime::MakeZoneRegistry();
        bahamut::lua::LuaHost                                     host(bahamut::test::map_lua_runtime::ProjectScriptsRoot());
        REQUIRE(host.StartupSucceeded());
        LuaHostMapRuntime lua(host);
        SeededMapRuntime  runtime(zones, lua);
        REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
        auto* player = runtime.Sessions().GetSession(seed.sessionId);
        REQUIRE(player != nullptr);
        auto& caster         = *player->character;
        caster.actorState    = bahamut::protocol::map::kSetActorStateActive;
        caster.parameters.hp = caster.parameters.hpMax = 1000U;
        caster.parameters.mainSkillLevel               = 50U;
        caster.hotbar.entries                          = { { 5U, row.command, 0U } };
        caster.acquiredCommands                        = { row.command, row.trait };
        player->statusEffects.RemoveAll();
        auto& mob     = runtime.Mobs().GetOrCreate(0x40001000U);
        mob.zoneId    = player->zoneId;
        mob.isHostile = true;
        mob.hp = mob.hpMax   = 1000U;
        mob.position         = caster.position;
        const auto abilities = LoadAbilitiesList();
        const auto ability   = std::find_if(abilities.begin(), abilities.end(), [&row](const Ability& value)
                                            {
                                              return value.id == row.command;
                                            });
        REQUIRE(ability != abilities.end());
        auto spec = ability->battle;
        if (row.zeroCatalogRecast)
        {
            spec.recastSeconds = 0U;
        }
        REQUIRE(runtime.BattleCommands().Register(row.command, spec));
        const auto target = row.command == 27102U ? mob.actorId : caster.id;
        REQUIRE(runtime.CastBattleCommand(player->sessionId, row.command, target, 1000U).Succeeded());
        const auto before = WallClockMillis();
        const auto tick   = runtime.TickBattleCommandsAt(player->sessionId, 10000U);
        const auto after  = WallClockMillis();
        REQUIRE(tick.Succeeded());
        const auto ready = player->battleCommandReadyAt.at(row.command);
        CHECK(ready >= before + row.seconds * 1000U);
        CHECK(ready <= after + row.seconds * 1000U);
        std::size_t recastPackets = 0U;
        for (const auto& packet : tick.clientSends)
        {
            const auto value = FindProperty(packet, "charaWork.parameterTemp.maxCommandRecastTime[5]");
            if (value.has_value())
            {
                REQUIRE(value->size == sizeof(std::uint16_t));
                CHECK(ReadUInt16At(packet.payload, value->valueOffset) == row.seconds);
                ++recastPackets;
            }
        }
        CHECK(recastPackets == 1U);
        player->activeBattleCommand.Cancel(ready - 1U);
        CHECK(runtime.CastBattleCommand(player->sessionId, row.command, target, ready - 1U).error ==
              MapCastBattleCommandError::RecastNotReady);
        CHECK(runtime.CastBattleCommand(player->sessionId, row.command, target, ready).Succeeded());
    }
}

TEST_CASE("Real Fists of Wind recasts weaponskills at eighty percent", "[map][battle][lua][recast][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    std::uint32_t baseSeconds = 10U;
    SECTION("catalog recast is reduced")
    {
    }
    SECTION("zero catalog recast starts no cooldown")
    {
        baseSeconds = 0U;
    }
    const std::uint32_t expectedSeconds = baseSeconds == 0U ? 0U : 8U;
    auto                seed            = bahamut::test::map_lua_runtime::MakeSession();
    seed.character->statusEffects.clear();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*seed.character);
    auto                                                      zones = bahamut::test::map_lua_runtime::MakeZoneRegistry();
    bahamut::lua::LuaHost                                     host(bahamut::test::map_lua_runtime::ProjectScriptsRoot());
    REQUIRE(host.StartupSucceeded());
    LuaHostMapRuntime lua(host);
    SeededMapRuntime  runtime(zones, lua);
    REQUIRE(runtime.ProcessSessionBegin({ seed.sessionId, true }).Succeeded());
    auto* player = runtime.Sessions().GetSession(seed.sessionId);
    REQUIRE(player != nullptr);
    auto& caster         = *player->character;
    caster.actorState    = bahamut::protocol::map::kSetActorStateActive;
    caster.parameters.hp = caster.parameters.hpMax = 1000U;
    caster.parameters.tp                           = 3000U;
    caster.parameters.mainSkillLevel               = 50U;
    caster.hotbar.entries                          = { { 5U, 27150U, 0U } };
    player->statusEffects.RemoveAll();
    auto& mob     = runtime.Mobs().GetOrCreate(0x40001000U);
    mob.zoneId    = player->zoneId;
    mob.isHostile = true;
    mob.hp = mob.hpMax = 100000U;
    mob.position       = caster.position;
    BattleCommandSpec spec;
    spec.commandType   = BattleCommandType::WeaponSkill;
    spec.scriptName    = "actions/weaponskills/fast_blade";
    spec.recastSeconds = baseSeconds;
    spec.range         = 20U;
    spec.rangeHeight   = 10U;
    REQUIRE(runtime.BattleCommands().Register(27150U, spec));
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, caster.id, 223211U, 1U, 0U, 60U, 0U).Succeeded());
    REQUIRE(runtime.CastBattleCommand(player->sessionId, 27150U, mob.actorId, 1000U).Succeeded());
    const auto before = WallClockMillis();
    const auto tick   = runtime.TickBattleCommandsAt(player->sessionId, 10000U);
    const auto after  = WallClockMillis();
    REQUIRE(tick.Succeeded());
    const auto ready = player->battleCommandReadyAt.at(27150U);
    CHECK(ready >= before + expectedSeconds * 1000U);
    CHECK(ready <= after + expectedSeconds * 1000U);
    bool published = false;
    for (const auto& packet : tick.clientSends)
    {
        const auto value = FindProperty(packet, "charaWork.parameterTemp.maxCommandRecastTime[5]");
        if (value.has_value())
        {
            CHECK(ReadUInt16At(packet.payload, value->valueOffset) == expectedSeconds);
            published = true;
        }
    }
    CHECK(published);
}

TEST_CASE("Recast publication follows guarded and unguarded dispatch", "[map][battle][recast][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const bool guarded : { false, true })
    {
        CAPTURE(guarded);
        auto                fixture = bahamut::test::TestChar::Create(MakeCharacter());
        auto                zones   = MakeZoneRegistry();
        PendingSpellRuntime lua;
        lua.pendingRecast = 1234U;
        SeededMapRuntime runtime(zones, lua);
        PrimeLoggedInRuntime(runtime);
        auto* session                     = runtime.Sessions().GetSession(0x100U);
        session->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
        session->character->parameters.hp = session->character->parameters.hpMax = 1000U;
        session->character->parameters.mp = session->character->parameters.mpMax = 1000U;
        const std::uint16_t commandId                                            = guarded ? kThunderCommandId : 27102U;
        session->character->hotbar.entries                                       = { { 5U, commandId, 0U } };
        auto& mob                                                                = runtime.Mobs().GetOrCreate(0x500U);
        mob.zoneId                                                               = session->zoneId;
        mob.isHostile                                                            = true;
        mob.hp = mob.hpMax = 1000U;
        mob.position       = session->character->position;
        auto spec          = MakeThunderSpec();
        if (!guarded)
        {
            spec.commandType = BattleCommandType::Ability;
            spec.scriptName  = "actions/abilities/taunt";
            spec.mpCost      = 0U;
        }
        REQUIRE(runtime.BattleCommands().Register(commandId, spec));
        lua.onPrepare = [&]
        {
            CHECK_FALSE(session->battleCommandReadyAt.contains(commandId));
        };
        REQUIRE(runtime.CastBattleCommand(session->sessionId, commandId, mob.actorId, 1000U).Succeeded());
        const auto mpQuote = session->activeBattleCommand.CurrentRequest().effectiveMpQuote;
        const auto before  = WallClockMillis();
        const auto tick    = runtime.TickBattleCommandsAt(session->sessionId, 10000U);
        const auto after   = WallClockMillis();
        REQUIRE(tick.Succeeded());
        REQUIRE(lua.calls == 1U);
        if (guarded)
        {
            REQUIRE(mpQuote.has_value());
            REQUIRE(*mpQuote > 0U);
            REQUIRE(tick.finalized);
            CHECK(session->character->parameters.mp == 1000U - *mpQuote);
        }
        REQUIRE(session->battleCommandReadyAt.contains(commandId));
        CHECK(session->battleCommandReadyAt.at(commandId) >= before + 1234U);
        CHECK(session->battleCommandReadyAt.at(commandId) <= after + 1234U);
        std::size_t published = 0U;
        for (const auto& packet : tick.clientSends)
        {
            const auto value = FindProperty(packet, "charaWork.parameterTemp.maxCommandRecastTime[5]");
            if (value.has_value())
            {
                CHECK(ReadUInt16At(packet.payload, value->valueOffset) == 2U);
                ++published;
            }
        }
        CHECK(published == 1U);
    }
}

namespace
{

struct CommandCancelFixture
{
    bahamut::test::TestChar        character = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zones     = MakeZoneRegistry();
    PendingSpellRuntime            lua;
    bahamut::map::SeededMapRuntime runtime{ zones, lua };
    bahamut::map::MapSession*      session      = nullptr;
    std::uint64_t                  completionAt = 0U;

    void StartCast()
    {
        using namespace bahamut::map;
        PrimeLoggedInRuntime(runtime);
        session = runtime.Sessions().GetSession(0x100U);
        REQUIRE(session != nullptr);
        session->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
        session->character->parameters.hp = session->character->parameters.hpMax = 1000U;
        session->character->parameters.mp = session->character->parameters.mpMax = 1000U;
        session->character->parameters.tp                                        = 1000U;
        session->character->hotbar.entries                                       = { { 5U, kThunderCommandId, 0U } };
        auto& mob                                                                = runtime.Mobs().GetOrCreate(0x500U);
        mob.zoneId                                                               = session->zoneId;
        mob.isHostile                                                            = true;
        mob.hp = mob.hpMax = 1000U;
        mob.position       = session->character->position;
        REQUIRE(runtime.BattleCommands().Register(kThunderCommandId, MakeThunderSpec()));
        REQUIRE(runtime.CastBattleCommand(session->sessionId, kThunderCommandId, mob.actorId, 1000U).Succeeded());
        REQUIRE(session->activeBattleCommand.CurrentState() == BattleCommandState::Casting);
        completionAt = session->activeBattleCommand.CastStartedAt() + session->activeBattleCommand.CastDurationMs();
    }

    bahamut::map::MapRuntimeResult Cancel(const std::vector<std::uint8_t>& params)
    {
        const auto packet = BuildEventStartPacket(
            session->sessionId, session->ActorId(), bahamut::map::kStaticActorIdBase | static_cast<std::uint32_t>(bahamut::Command::CommandCancel21006), 0U, 0U, 0U, "commandForced", params);
        REQUIRE(packet.has_value());
        return ProcessClientPacket(runtime, *packet);
    }
};

} // namespace

TEST_CASE("CommandCancel21006 matching category interrupts a cast", "[map][battle][cancel][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    CommandCancelFixture fixture;
    fixture.StartCast();
    const auto result = fixture.Cancel({ 0x00, 0x00, 0x00, 0x00, kCharacterHotbarCommandCategory, 0x0F });
    REQUIRE(result.Succeeded());
    CHECK(fixture.session->activeBattleCommand.CurrentState() == BattleCommandState::Idle);
    CHECK(HasPlayerCastStateValues(result.clientSends, fixture.session->ActorId(), 0U, 0U));
    CHECK(CountPlayerChantStates(result.clientSends, fixture.session->ActorId(), 0U) == 1U);
    CHECK(fixture.session->currentEventOwner == 0U);
    CHECK(fixture.session->battleCommandReadyAt.empty());
    CHECK(fixture.session->character->hotbar.entries[0].recastTime == 0U);
    REQUIRE(fixture.runtime.TickBattleCommandsAt(fixture.session->sessionId, fixture.completionAt).Succeeded());
    REQUIRE(fixture.runtime.TickBattleCommandsAt(fixture.session->sessionId, fixture.completionAt + 10000U).Succeeded());
    CHECK(fixture.lua.calls == 0U);
    CHECK(fixture.runtime.Mobs().Get(0x500U)->hp == 1000U);
    CHECK(fixture.session->character->parameters.mp == 1000U);
    CHECK(fixture.session->character->parameters.tp == 1000U);
    std::size_t interruptRows = 0U;
    for (const auto& packet : result.clientSends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01))
        {
            ++interruptRows;
            CHECK(ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultCommandIdOffset) == kThunderCommandId);
        }
    }
    CHECK(interruptRows == 1U);
}

TEST_CASE("CommandCancel21006 ignores a mismatched or absent category", "[map][battle][cancel][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    CommandCancelFixture fixture;
    fixture.StartCast();
    std::vector<std::uint8_t> params;
    SECTION("mismatched category")
    {
        params = { 0x00, 0x00, 0x00, 0x00, 0x06, 0x0F };
    }
    SECTION("spell id is not a category")
    {
        bahamut::protocol::game::support::AppendLuaInt32(params, kThunderCommandId);
        bahamut::protocol::game::support::AppendLuaEnd(params);
    }
    SECTION("absent category")
    {
        params = { 0x0F };
    }
    SECTION("nil category does not use the ready hand")
    {
        params = { 0x05, 0x05, 0x00, 0x00, 0x00, 0x00, kCharacterHotbarCommandCategory, 0x0F };
    }
    const auto result = fixture.Cancel(params);
    REQUIRE(result.Succeeded());
    CHECK(fixture.session->activeBattleCommand.CurrentState() == BattleCommandState::Casting);
    CHECK_FALSE(HasPlayerCastStateValues(result.clientSends, fixture.session->ActorId(), 0U, 0U));
    CHECK(fixture.session->character->parameters.mp == 1000U);
    CHECK(fixture.session->currentEventOwner == 0U);
    REQUIRE(fixture.runtime.TickBattleCommandsAt(fixture.session->sessionId, fixture.completionAt).Succeeded());
    CHECK(fixture.lua.calls == 1U);
    CHECK(fixture.runtime.Mobs().Get(0x500U)->hp == 900U);
}

TEST_CASE("CommandCancel21006 without an active cast is ignored", "[map][battle][cancel][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    CommandCancelFixture fixture;
    fixture.StartCast();
    SECTION("idle")
    {
        fixture.session->activeBattleCommand.Interrupt(1001U);
    }
    SECTION("completion tick resolves before cancel")
    {
        REQUIRE(fixture.runtime.TickBattleCommandsAt(fixture.session->sessionId, fixture.completionAt).Succeeded());
        REQUIRE(fixture.lua.calls == 1U);
    }
    const auto state   = fixture.session->activeBattleCommand.CurrentState();
    const auto mp      = fixture.session->character->parameters.mp;
    const auto hp      = fixture.runtime.Mobs().Get(0x500U)->hp;
    const auto calls   = fixture.lua.calls;
    const auto recasts = fixture.session->battleCommandReadyAt;
    const auto result  = fixture.Cancel({ 0x00, 0x00, 0x00, 0x00, kCharacterHotbarCommandCategory, 0x0F });
    REQUIRE(result.Succeeded());
    CHECK(fixture.session->activeBattleCommand.CurrentState() == state);
    CHECK_FALSE(HasPlayerCastStateValues(result.clientSends, fixture.session->ActorId(), 0U, 0U));
    CHECK(fixture.session->battleCommandReadyAt == recasts);
    REQUIRE(fixture.runtime.TickBattleCommandsAt(fixture.session->sessionId, fixture.completionAt).Succeeded());
    REQUIRE(fixture.runtime.TickBattleCommandsAt(fixture.session->sessionId, fixture.completionAt + 10000U).Succeeded());
    CHECK(fixture.lua.calls == calls);
    CHECK(fixture.runtime.Mobs().Get(0x500U)->hp == hp);
    CHECK(fixture.session->character->parameters.mp == mp);
}

TEST_CASE("Incomplete player callbacks are terminal and release once", "[map][battle][combat-completion][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const bool guarded : { false, true })
    {
        for (const auto outcome : { PendingSpellRuntime::Outcome::Failed, PendingSpellRuntime::Outcome::Waiting })
        {
            const bool waiting = outcome == PendingSpellRuntime::Outcome::Waiting;
            CAPTURE(guarded, waiting);
            auto                fixture = bahamut::test::TestChar::Create(MakeCharacter());
            auto                zones   = MakeZoneRegistry();
            PendingSpellRuntime lua;
            lua.outcome = outcome;
            SeededMapRuntime runtime(zones, lua);
            PrimeLoggedInRuntime(runtime);
            auto* session                     = runtime.Sessions().GetSession(0x100U);
            session->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
            session->character->parameters.hp = session->character->parameters.hpMax = 1000U;
            session->character->parameters.mp = session->character->parameters.mpMax = 1000U;
            const std::uint16_t commandId                                            = guarded ? kThunderCommandId : 27102U;
            session->character->hotbar.entries                                       = { { 5U, commandId, 0U } };
            auto& mob                                                                = runtime.Mobs().GetOrCreate(0x500U);
            mob.zoneId                                                               = session->zoneId;
            mob.isHostile                                                            = true;
            mob.hp = mob.hpMax = 1000U;
            mob.position       = session->character->position;
            auto spec          = MakeThunderSpec();
            if (!guarded)
            {
                spec.commandType = BattleCommandType::Ability;
                spec.scriptName  = "actions/abilities/taunt";
                spec.mpCost      = 0U;
            }
            REQUIRE(runtime.BattleCommands().Register(commandId, spec));
            REQUIRE(runtime.CastBattleCommand(session->sessionId, commandId, mob.actorId, 1000U).Succeeded());
            const auto mpBefore = session->character->parameters.mp;
            const auto tick     = runtime.TickBattleCommandsAt(session->sessionId, 10000U);
            REQUIRE(tick.Succeeded());
            CHECK(lua.calls == 1U);
            CHECK_FALSE(tick.finalized);
            CHECK(mob.hp == 1000U);
            CHECK(session->character->parameters.mp == mpBefore);
            CHECK_FALSE(session->battleCommandReadyAt.contains(commandId));
            CHECK(session->activeBattleCommand.CurrentState() == BattleCommandState::Idle);
            CHECK(lua.releasedCoroutines == (waiting ? std::vector<std::uint64_t>{ 77U } : std::vector<std::uint64_t>{}));
            REQUIRE(runtime.TickBattleCommandsAt(session->sessionId, 20000U).Succeeded());
            CHECK(lua.calls == 1U);
            CHECK(mob.hp == 1000U);
        }
    }
}

TEST_CASE("AoE callback failure applies no target", "[map][battle][combat-completion][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const bool guarded : { false, true })
    {
        CAPTURE(guarded);
        auto                fixture = bahamut::test::TestChar::Create(MakeCharacter());
        auto                zones   = MakeZoneRegistry();
        PendingSpellRuntime lua;
        lua.failOnCall = 2U;
        SeededMapRuntime runtime(zones, lua);
        PrimeLoggedInRuntime(runtime);
        auto* session                     = runtime.Sessions().GetSession(0x100U);
        session->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
        session->character->parameters.hp = session->character->parameters.hpMax = 1000U;
        session->character->parameters.mp = session->character->parameters.mpMax = 1000U;
        const std::uint16_t commandId                                            = guarded ? kThunderCommandId : 27102U;
        session->character->hotbar.entries                                       = { { 5U, commandId, 0U } };
        for (const std::uint32_t actorId : { 0x500U, 0x501U })
        {
            auto& mob     = runtime.Mobs().GetOrCreate(actorId);
            mob.actorId   = actorId;
            mob.zoneId    = session->zoneId;
            mob.isHostile = true;
            mob.hp = mob.hpMax = 1000U;
            mob.position       = session->character->position;
        }
        auto spec     = MakeThunderSpec();
        spec.aoeType  = 1U;
        spec.aoeRange = 10U;
        if (!guarded)
        {
            spec.commandType = BattleCommandType::Ability;
            spec.scriptName  = "actions/abilities/taunt";
            spec.mpCost      = 0U;
        }
        REQUIRE(runtime.BattleCommands().Register(commandId, spec));
        REQUIRE(runtime.CastBattleCommand(session->sessionId, commandId, 0x500U, 1000U).Succeeded());
        const auto mpBefore = session->character->parameters.mp;
        const auto tick     = runtime.TickBattleCommandsAt(session->sessionId, 10000U);
        REQUIRE(tick.Succeeded());
        // The first target's valid callback must not apply once the second fails.
        CHECK(lua.calls == 2U);
        CHECK_FALSE(tick.finalized);
        CHECK(runtime.Mobs().Get(0x500U)->hp == 1000U);
        CHECK(runtime.Mobs().Get(0x501U)->hp == 1000U);
        CHECK(session->character->parameters.mp == mpBefore);
        CHECK_FALSE(session->battleCommandReadyAt.contains(commandId));
    }
}

TEST_CASE("An incomplete auto-attack callback applies nothing and keeps cadence", "[map][battle][autoattack][combat-completion][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const bool waiting : { false, true })
    {
        CAPTURE(waiting);
        bahamut::test::TestChar fixture = bahamut::test::TestChar::Create(MakeCharacter());
        auto                    zones   = MakeZoneRegistry();
        ComboTestRuntime        lua;
        lua.amounts           = { 100U };
        lua.failSwings        = !waiting;
        lua.parkedCoroutineId = waiting ? 91U : 0U;
        SeededMapRuntime runtime(zones, lua);
        PrimeLoggedInRuntime(runtime);
        MapSession* session            = runtime.Sessions().GetSession(0x100U);
        session->character->actorState = bahamut::protocol::map::kSetActorStateActive;
        MobState& mob                  = PlaceKillTarget(runtime, *session, 8000U);
        session->isAutoAttackEnabled   = true;
        session->attackTarget          = kKillMobActorId;

        const MapBattleCommandTickResult swing = runtime.TickBattleCommandsAt(0x100U, 10000U);
        REQUIRE(swing.Succeeded());
        REQUIRE(lua.dispatched.size() == 1U);
        CHECK(mob.hp == 8000U);
        constexpr auto kAutoAttackCommandId = static_cast<std::uint16_t>(bahamut::Command::AutoAttack);
        CHECK(CasterResults(swing.clientSends, kAutoAttackCommandId).empty());
        CHECK(lua.releasedCoroutines == (waiting ? std::vector<std::uint64_t>{ 91U } : std::vector<std::uint64_t>{}));
        // The rejected swing still spends its delay instead of retrying every tick.
        REQUIRE(runtime.TickBattleCommandsAt(0x100U, 10001U).Succeeded());
        CHECK(lua.dispatched.size() == 1U);
        CHECK(mob.hp == 8000U);
    }
}

namespace
{

// One scripted answer of a player battle callback. The pushed rows and pool
// writes are the output an accepted callback would have recorded.
struct ScriptedCallback
{
    bahamut::map::MapLuaRuntimeError error       = bahamut::map::MapLuaRuntimeError::None;
    bool                             executed    = true;
    std::uint64_t                    coroutineId = 0U;
    std::uint32_t                    rows        = 1U;
    std::uint16_t                    rowAmount   = 75U;
    // A landed zero-damage row, the shape of a status-only hit.
    bool                         noDamageRow = false;
    std::optional<std::uint32_t> sourceMp;
    // Absolute MP writes against other actors, as {actorId, mp}.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> poolWrites;
};

// Answers the Nth dispatch with script[N - 1]; later dispatches use the fallback.
class ScriptedCallbackRuntime final : public bahamut::map::IMapLuaRuntime
{
public:
    FakeMapLuaRuntime                                     metadata;
    ManualShotTestRuntime                                 shotItems;
    std::vector<ScriptedCallback>                         script;
    ScriptedCallback                                      fallback;
    std::vector<bahamut::map::BattleCommandDispatchStats> dispatched;
    std::vector<bahamut::map::BattleCommandRequest>       requests;
    std::vector<std::uint64_t>                            releasedCoroutines;

    void ReleaseCoroutine(std::uint64_t coroutineId) override
    {
        releasedCoroutines.push_back(coroutineId);
    }

    std::optional<bahamut::map::PlayerEquipmentBonuses> CalculateEquipmentBonuses(
        const bahamut::map::CharacterCore&) override
    {
        return bahamut::map::PlayerEquipmentBonuses{};
    }

    std::optional<bahamut::map::MapLuaItemEntry> FindItemData(std::uint32_t itemId) const override
    {
        return shotItems.FindItemData(itemId);
    }

    bahamut::map::MapLuaRuntimeStatus CallPlayerHook(
        bahamut::map::MapLuaHookKind hook, bahamut::map::MapSession& session, std::uint32_t zoneId, std::string_view zoneName) override
    {
        return metadata.CallPlayerHook(hook, session, zoneId, zoneName);
    }

    bahamut::map::MapLuaRuntimeStatus ResumeEventCoroutine(
        bahamut::map::MapSession&                                  session,
        std::uint32_t                                              zoneId,
        std::string_view                                           zoneName,
        std::uint64_t                                              coroutineId,
        std::span<const bahamut::map::MapLuaRuntimeActionArgument> arguments) override
    {
        return metadata.ResumeEventCoroutine(session, zoneId, zoneName, coroutineId, arguments);
    }

    bahamut::map::MapLuaRuntimeStatus FireBattleCommand(
        const bahamut::map::MapSession& session, std::uint32_t zoneId, std::string_view, const bahamut::map::BattleCommandRequest& request, const bahamut::map::BattleCommandDispatchStats& stats) override
    {
        dispatched.push_back(stats);
        requests.push_back(request);
        const ScriptedCallback&           step = dispatched.size() <= script.size() ? script[dispatched.size() - 1U] : fallback;
        bahamut::map::MapLuaRuntimeStatus status;
        status.hook                  = bahamut::map::MapLuaHookKind::BattleCommand;
        status.sessionId             = session.sessionId;
        status.characterId           = session.ActorId();
        status.zoneId                = zoneId;
        status.sourceBattleCommandId = request.commandId;
        status.executed              = step.executed;
        status.error                 = step.error;
        status.eventCoroutineId      = step.coroutineId;
        if (step.sourceMp.has_value())
        {
            bahamut::map::MapLuaRuntimeAction pool;
            pool.kind    = bahamut::map::MapLuaRuntimeActionKind::PlayerSetMp;
            pool.actorId = request.sourceActorId;
            pool.mpValue = *step.sourceMp;
            status.runtimeActions.push_back(pool);
        }
        for (const auto& [actorId, mp] : step.poolWrites)
        {
            bahamut::map::MapLuaRuntimeAction pool;
            pool.kind    = bahamut::map::MapLuaRuntimeActionKind::PlayerSetMp;
            pool.actorId = actorId;
            pool.mpValue = mp;
            status.runtimeActions.push_back(pool);
        }
        for (std::uint32_t row = 0U; row < step.rows; ++row)
        {
            bahamut::map::MapLuaRuntimeAction push;
            push.kind          = bahamut::map::MapLuaRuntimeActionKind::PushActionResult;
            push.targetActorId = request.targetActorId;
            push.actionAmount  = step.rowAmount;
            if (step.noDamageRow)
            {
                push.actionHasResultFields = true;
                push.actionLanded          = true;
                push.actionNoDamage        = true;
                push.actionEffectId        = 1610612736U;
            }
            status.runtimeActions.push_back(push);
        }
        return status;
    }
};

// Animation-only X00 results the caster sent.
std::size_t CasterAnimationResults(const std::vector<bahamut::protocol::SubPacket>& sends)
{
    return static_cast<std::size_t>(std::count_if(sends.begin(), sends.end(), [](const bahamut::protocol::SubPacket& packet)
                                                  {
                                                      return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX00) &&
                                                             ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultSourceActorOffset) == kKillCasterActorId;
                                                  }));
}

// An unguarded weaponskill with a scripted callback: source 0x100 (HP 500, MP 300,
// TP 2000) and a hostile primary 0x200 (HP 1000, MP 100, TP 0), queued at 1000 and
// resolved at 7000 with a weaponskillUsed signal parked behind it.
struct PlayerCompletionFixture
{
    bahamut::test::TestChar        character = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zones     = MakeZoneRegistry();
    ScriptedCallbackRuntime        lua;
    bahamut::map::SeededMapRuntime runtime{ zones, lua };
    bahamut::map::MapSession*      session = nullptr;

    explicit PlayerCompletionFixture(const std::string_view scriptName = "callback-fixture", const std::uint16_t basePotency = 0U)
    {
        using namespace bahamut::map;
        PrimeLoggedInRuntime(runtime);
        session                                  = runtime.Sessions().GetSession(0x100);
        session->character->actorState           = bahamut::protocol::map::kSetActorStateActive;
        session->character->parameters.hp        = 500U;
        session->character->parameters.hpMax     = 500U;
        session->character->parameters.mp        = 300U;
        session->character->parameters.mpMax     = 300U;
        session->character->parameters.tp        = 2000U;
        session->character->parameters.mainSkill = bahamut::ClassId::Mrd;
        session->character->classLevels.mrd      = session->character->parameters.mainSkillLevel;
        session->character->currentJob           = bahamut::ClassId::War;
        session->isAutoAttackEnabled             = false;

        BattleCommandSpec spec;
        spec.commandType   = BattleCommandType::WeaponSkill;
        spec.scriptName    = std::string(scriptName);
        spec.tpCost        = 400U;
        spec.recastSeconds = 5U;
        spec.basePotency   = basePotency;
        spec.range         = 20U;
        spec.rangeHeight   = 10U;
        spec.comboStep     = 1U;
        spec.comboId1      = kChainSecondId;
        REQUIRE(runtime.BattleCommands().Register(kChainFirstId, spec));
        spec.comboStep = 2U;
        spec.comboId1  = 0U;
        REQUIRE(runtime.BattleCommands().Register(kChainSecondId, spec));

        MobState& primary = AddMob(0x200U, 0.0);
        primary.mp        = 100U;
        primary.mpMax     = 100U;
        primary.tp        = 0U;

        MapEventCoroutineWait wait;
        wait.coroutineId                 = 0xC0F;
        wait.actorId                     = session->character->id;
        wait.waitKind                    = MapCoroutineWaitKind::Signal;
        wait.signalName                  = "weaponskillUsed";
        session->backgroundCoroutineWait = wait;
        MapLuaRuntimeStatus resumed;
        resumed.executed = true;
        lua.metadata.eventResumeStatuses.push_back(resumed);
    }

    // A hostile mob standing distance units east of the caster.
    bahamut::map::MobState& AddMob(const std::uint32_t actorId, const double distance)
    {
        bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(actorId);
        mob.actorId                 = actorId;
        mob.classId                 = 2201407;
        mob.zoneId                  = session->zoneId;
        mob.isHostile               = true;
        mob.hpMax                   = 1000U;
        mob.hp                      = 1000U;
        mob.position                = session->character->position;
        mob.position.x += distance;
        return mob;
    }

    // Queues the weaponskill and proves it carries no guarded quote, equipment or additional action.
    void Queue()
    {
        using namespace bahamut::map;
        const MapCastBattleCommandResult cast = runtime.CastBattleCommand(0x100, kChainFirstId, 0x200, 1000U);
        INFO("cast error " << ToString(cast.error));
        REQUIRE(cast.Succeeded());
        const BattleCommandRequest queued = session->activeBattleCommand.CurrentRequest();
        CHECK_FALSE(queued.effectiveMpQuote.has_value());
        CHECK_FALSE(queued.nominalTpQuote.has_value());
        CHECK_FALSE(queued.manualShotEquipment.has_value());
        CHECK_FALSE(queued.additionalAction);
    }

    [[nodiscard]] bahamut::map::MapBattleCommandTickResult Resolve()
    {
        return runtime.TickBattleCommandsAt(0x100, 7000U);
    }

    [[nodiscard]] std::size_t SignalResumes() const
    {
        return lua.metadata.eventResumeCalls.size();
    }

    [[nodiscard]] std::uint32_t MobHp(const std::uint32_t actorId) const
    {
        return runtime.Mobs().Get(actorId)->hp;
    }
};

// A manual shot over the linked-arrow fixture (bow 9100, arrow 9101 x17, unrelated
// arrows 9102 x29, MP 300, TP 1500, target 0x200 HP 1000), queued at 1000 and
// resolved at 4000. SQL counts read only the suffix after admission.
struct ManualShotCompletionFixture
{
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface;
    bahamut::map::ZoneRegistry                                zones;
    ScriptedCallbackRuntime                                   lua;
    bahamut::map::SeededMapRuntime                            runtime;
    bahamut::map::MapSession*                                 session = nullptr;
    std::uint16_t                                             commandId;
    std::size_t                                               suffixStart = 0U;

    explicit ManualShotCompletionFixture(const std::uint16_t shotCommandId)
    : dbInterface(MakeManualShotCharacter())
    , zones(MakeZoneRegistry())
    , runtime(zones, lua)
    , commandId(shotCommandId)
    {
        PrimeLoggedInRuntime(runtime);
        SetUpManualShot(runtime, commandId);
        session                              = runtime.Sessions().GetSession(0x100);
        session->character->parameters.mp    = 300U;
        session->character->parameters.mpMax = 300U;
    }

    void Queue()
    {
        REQUIRE(runtime.CastBattleCommand(0x100, commandId, 0x200, 1000U).Succeeded());
        suffixStart = dbInterface.db.calls().size();
    }

    [[nodiscard]] bahamut::map::MapBattleCommandTickResult Tick()
    {
        return runtime.TickBattleCommandsAt(0x100, 4000U);
    }

    [[nodiscard]] std::size_t SqlCalls(const std::string_view query) const
    {
        const auto& calls = dbInterface.db.calls();
        return static_cast<std::size_t>(std::count_if(calls.begin() + static_cast<std::ptrdiff_t>(suffixStart), calls.end(), [query](const auto& call)
                                                      {
                                                          return call.query == query;
                                                      }));
    }

    // The arrow stack, its equipment link and the saved copy of both.
    void CheckArrows(const std::uint32_t quantity)
    {
        using namespace bahamut::map;
        CHECK(session->character->itemPackages[0].items[1].quantity == quantity);
        CHECK(session->character->itemPackages[0].items[2].quantity == 29U);
        CHECK(std::ranges::count(session->character->activeEquipment.entries, 5U, &CharacterEquipmentEntry::equipSlot) == 1);
        const auto loaded = LoadCharacterCore(0x100);
        REQUIRE(loaded.Succeeded());
        REQUIRE(loaded.character.has_value());
        CHECK(loaded.character->itemPackages[0].items[1].quantity == quantity);
        CHECK(loaded.character->itemPackages[0].items[2].quantity == 29U);
        CHECK(std::ranges::count(loaded.character->activeEquipment.entries, 5U, &CharacterEquipmentEntry::equipSlot) == 1);
    }

    // A rejected shot spends nothing and never reaches arrow persistence.
    void CheckNothingSpent(const bahamut::map::MapBattleCommandTickResult& result)
    {
        using namespace bahamut::map;
        CHECK_FALSE(result.finalized);
        CHECK(result.clientSends.empty());
        CHECK(session->activeBattleCommand.CurrentState() == BattleCommandState::Idle);
        CHECK(session->character->parameters.mp == 300U);
        CHECK(session->character->parameters.tp == 1500U);
        CHECK(runtime.Mobs().Get(0x200U)->hp == 1000U);
        CHECK(session->battleCommandReadyAt.empty());
        CHECK(session->lastBattleCommandId == 0U);
        CHECK(SqlCalls(kUpdateServerItemQuantitySql) == 0U);
        CHECK(SqlCalls(kDeleteCharacterInventoryItemSql) == 0U);
        CHECK(SqlCalls(kUnlinkCharacterInventoryEquipmentSql) == 0U);
        CheckArrows(17U);
    }
};

} // namespace

TEST_CASE("Player validates all eight callbacks after rows fill", "[map][battle][combat-completion][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kPrimaryId = 0x200U;
    for (const bool completes : { false, true })
    {
        CAPTURE(completes);
        PlayerCompletionFixture fixture;
        // Eight others at distinct distances: the farthest is the ninth target and falls outside the area cap.
        for (std::uint32_t index = 1U; index <= 8U; ++index)
        {
            fixture.AddMob(kPrimaryId + index, static_cast<double>(index));
        }
        auto spec      = *fixture.runtime.BattleCommands().Lookup(kChainFirstId);
        spec.aoeType   = 1U;
        spec.aoeTarget = 1U;
        spec.aoeRange  = 20U;
        REQUIRE(fixture.runtime.BattleCommands().Register(kChainFirstId, spec));

        // The first callback fills 18 rows; every later one adds a row and an MP write; the eighth fails unless it completes.
        for (std::uint32_t call = 1U; call <= 8U; ++call)
        {
            ScriptedCallback step;
            step.rows      = call == 1U ? 18U : 1U;
            step.rowAmount = 1U;
            step.sourceMp  = 100U + call;
            if (call == 8U && !completes)
            {
                step.error = MapLuaRuntimeError::HookFailed;
            }
            fixture.lua.script.push_back(step);
        }

        fixture.Queue();
        const MapBattleCommandTickResult tick = fixture.Resolve();
        REQUIRE(tick.Succeeded());

        // Validation visits all eight targets once, primary first, and never the ninth.
        REQUIRE(fixture.lua.requests.size() == 8U);
        REQUIRE(fixture.lua.dispatched.size() == 8U);
        for (std::uint32_t index = 0U; index < 8U; ++index)
        {
            CAPTURE(index);
            CHECK(fixture.lua.requests[index].targetActorId == kPrimaryId + index);
            CHECK(fixture.lua.dispatched[index].aoeTargetIndex == index + 1U);
            CHECK(fixture.lua.dispatched[index].targetCount == 8U);
            CHECK(fixture.lua.dispatched[index].aoeTargetHp == std::vector<std::uint32_t>(8U, 1000U));
        }
        CHECK(fixture.lua.releasedCoroutines.empty());
        CHECK(fixture.runtime.Mobs().Get(kPrimaryId)->mp == 100U);
        // Replayed hits give the primary defender TP; a rejected batch gives none.
        CHECK((fixture.runtime.Mobs().Get(kPrimaryId)->tp == 0U) == !completes);
        CHECK(fixture.MobHp(kPrimaryId + 8U) == 1000U);
        for (std::uint32_t index = 1U; index <= 7U; ++index)
        {
            CHECK(fixture.MobHp(kPrimaryId + index) == 1000U);
        }
        CHECK(fixture.session->character->parameters.hp == 500U);
        if (completes)
        {
            // Replay stops at the first callback's 18 rows, before any later callback.
            CHECK(fixture.MobHp(kPrimaryId) == 982U);
            CHECK(fixture.session->character->parameters.mp == 101U);
            CHECK(fixture.session->character->parameters.tp == 1600U);
            CHECK(ComboHitBits(tick.clientSends, kChainFirstId).size() == 18U);
            CHECK(fixture.session->battleCommandReadyAt.contains(kChainFirstId));
            CHECK(fixture.SignalResumes() == 1U);
        }
        else
        {
            CHECK(fixture.MobHp(kPrimaryId) == 1000U);
            CHECK(fixture.session->character->parameters.mp == 300U);
            CHECK(fixture.session->character->parameters.tp == 2000U);
            CHECK_FALSE(tick.finalized);
            CHECK(CasterResults(tick.clientSends, kChainFirstId).empty());
            CHECK(ComboHitBits(tick.clientSends, kChainFirstId).empty());
            CHECK(CasterAnimationResults(tick.clientSends) == 0U);
            CHECK_FALSE(fixture.session->battleCommandReadyAt.contains(kChainFirstId));
            CHECK(fixture.session->activeBattleCommand.CurrentState() == BattleCommandState::Idle);
            CHECK(fixture.SignalResumes() == 0U);
        }
    }
}

TEST_CASE("A guarded shot rejects retained callbacks before the arrow save", "[map][battle][combat-completion][map-runtime-battle-command]")
{
    using namespace bahamut::map;

    struct Variant
    {
        const char*        name;
        bool               completes;
        MapLuaRuntimeError error;
        bool               executed;
        std::uint64_t      coroutineId;
    };

    const std::vector<Variant> variants{
        { "completed", true, MapLuaRuntimeError::None, true, 0U },
        { "failed without a coroutine", false, MapLuaRuntimeError::HookFailed, true, 0U },
        { "succeeded and retained", false, MapLuaRuntimeError::None, true, 0xB001U },
        { "failed and retained", false, MapLuaRuntimeError::HookFailed, true, 0xB001U },
        { "no effect and retained", false, MapLuaRuntimeError::None, false, 0xB001U },
    };
    for (const std::uint16_t commandId : { std::uint16_t{ 27228 }, std::uint16_t{ 27259 } })
    {
        for (const Variant& variant : variants)
        {
            CAPTURE(commandId, variant.name);
            ManualShotCompletionFixture fixture(commandId);
            ScriptedCallback            step;
            step.error       = variant.error;
            step.executed    = variant.executed;
            step.coroutineId = variant.coroutineId;
            // A rejected callback carries a valid MP prefix that must never be applied.
            if (!variant.completes)
            {
                step.sourceMp = 77U;
            }
            fixture.lua.script.push_back(step);
            fixture.Queue();
            const MapBattleCommandTickResult result = fixture.Tick();
            REQUIRE(result.Succeeded());
            CHECK(fixture.lua.dispatched.size() == 1U);
            CHECK(fixture.lua.releasedCoroutines == (variant.coroutineId != 0U ? std::vector<std::uint64_t>{ variant.coroutineId } : std::vector<std::uint64_t>{}));
            if (variant.completes)
            {
                CHECK(result.finalized);
                CHECK_FALSE(CasterResults(result.clientSends, commandId).empty());
                CHECK(fixture.SqlCalls(kUpdateServerItemQuantitySql) == 1U);
                CHECK(fixture.SqlCalls(kDeleteCharacterInventoryItemSql) == 0U);
                CHECK(fixture.SqlCalls(kUnlinkCharacterInventoryEquipmentSql) == 0U);
                CHECK(fixture.runtime.Mobs().Get(0x200U)->hp == 925U);
                CHECK(fixture.session->character->parameters.tp == (commandId == 27228 ? 500U : 1500U));
                CHECK(fixture.session->character->parameters.mp == 300U);
                CHECK(fixture.session->battleCommandReadyAt.contains(commandId));
                fixture.CheckArrows(16U);
            }
            else
            {
                fixture.CheckNothingSpent(result);
            }
        }
    }
}

TEST_CASE("A completed shot preflight failure precedes the arrow save", "[map][battle][combat-completion][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const std::uint16_t commandId : { std::uint16_t{ 27228 }, std::uint16_t{ 27259 } })
    {
        CAPTURE(commandId);
        ManualShotCompletionFixture fixture(commandId);
        // A completed callback whose pool write names no actor fails strict target preflight, not a yielded callback.
        ScriptedCallback step;
        step.poolWrites = { { 0xDEADU, 77U } };
        fixture.lua.script.push_back(step);
        fixture.Queue();
        const MapBattleCommandTickResult result = fixture.Tick();
        REQUIRE(result.Succeeded());
        CHECK(fixture.lua.dispatched.size() == 1U);
        CHECK(fixture.lua.releasedCoroutines.empty());
        fixture.CheckNothingSpent(result);
    }
}

TEST_CASE("A shot apply failure keeps the existing persistence limit", "[map][battle][combat-completion][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    for (const std::uint16_t commandId : { std::uint16_t{ 27228 }, std::uint16_t{ 27259 } })
    {
        CAPTURE(commandId);
        ManualShotCompletionFixture fixture(commandId);
        MobState&                   secondary = fixture.runtime.Mobs().GetOrCreate(0x201U);
        secondary.actorId                     = 0x201U;
        secondary.classId                     = 2201407;
        secondary.zoneId                      = fixture.session->zoneId;
        secondary.isHostile                   = true;
        secondary.hpMax                       = 1000U;
        secondary.hp                          = 1000U;
        secondary.mp                          = 100U;
        secondary.mpMax                       = 100U;
        secondary.position                    = fixture.session->character->position;

        ScriptedCallback step;
        step.sourceMp   = 77U;
        step.poolWrites = { { 0x201U, 40U } };
        fixture.lua.script.push_back(step);
        fixture.Queue();
        // The secondary passes strict preflight, then leaves once the real arrow save has saved.
        bool secondaryRemoved = false;
        fixture.dbInterface.db.onNextCommit([&]
                                            {
                                                fixture.runtime.Mobs().Remove(0x201U);
                                                secondaryRemoved = true;
                                            });
        const MapBattleCommandTickResult result = fixture.Tick();
        REQUIRE(secondaryRemoved);
        REQUIRE(result.Succeeded());
        CHECK(fixture.lua.dispatched.size() == 1U);
        CHECK(fixture.lua.releasedCoroutines.empty());
        // The saved arrow and the first pool write stay; nothing after the failed write runs.
        CHECK(fixture.SqlCalls(kUpdateServerItemQuantitySql) == 1U);
        CHECK(fixture.SqlCalls(kDeleteCharacterInventoryItemSql) == 0U);
        CHECK(fixture.SqlCalls(kUnlinkCharacterInventoryEquipmentSql) == 0U);
        fixture.CheckArrows(16U);
        CHECK(fixture.session->character->parameters.mp == 77U);
        CHECK(fixture.session->character->parameters.tp == 1500U);
        CHECK(fixture.runtime.Mobs().Get(0x200U)->hp == 1000U);
        CHECK_FALSE(result.finalized);
        CHECK(CasterResults(result.clientSends, commandId).empty());
        CHECK(fixture.session->battleCommandReadyAt.empty());
        CHECK(fixture.session->lastBattleCommandId == 0U);
    }
}

TEST_CASE("Completed no-effect and unsupported commands keep their outcomes", "[map][battle][combat-completion][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    enum class Section
    {
        NoEffect,
        Miss,
        LandedNoDamage,
        Unsupported,
        HookFailed
    };
    for (const Section section : { Section::NoEffect, Section::Miss, Section::LandedNoDamage, Section::Unsupported, Section::HookFailed })
    {
        CAPTURE(static_cast<int>(section));
        const bool unsupported = section == Section::Unsupported;
        // Every scripted command also carries basePotency 25, so a fallback would show as 975 HP.
        PlayerCompletionFixture fixture(unsupported ? "" : "callback-fixture", 25U);
        ScriptedCallback        step;
        step.sourceMp = 77U;
        switch (section)
        {
            case Section::NoEffect:
                step.executed = false;
                break;
            case Section::Miss:
                step.rowAmount = 0U;
                break;
            case Section::LandedNoDamage:
                step.rowAmount   = 0U;
                step.noDamageRow = true;
                break;
            case Section::HookFailed:
                step.error = MapLuaRuntimeError::HookFailed;
                break;
            case Section::Unsupported:
                break;
        }
        fixture.lua.script.push_back(step);
        fixture.Queue();
        const MapBattleCommandTickResult tick = fixture.Resolve();
        REQUIRE(tick.Succeeded());
        CHECK(fixture.lua.dispatched.size() == (unsupported ? 0U : 1U));
        CHECK(fixture.lua.releasedCoroutines.empty());
        // Only a completed effect applies the scripted MP write.
        CHECK(fixture.session->character->parameters.mp == (section == Section::Miss || section == Section::LandedNoDamage ? 77U : 300U));
        if (section == Section::HookFailed)
        {
            // A supported failure never becomes the generic potency fallback.
            CHECK(fixture.MobHp(0x200U) == 1000U);
            CHECK(fixture.session->character->parameters.tp == 2000U);
            CHECK(ComboHitBits(tick.clientSends, kChainFirstId).empty());
            CHECK(CasterAnimationResults(tick.clientSends) == 0U);
            CHECK_FALSE(fixture.session->battleCommandReadyAt.contains(kChainFirstId));
            CHECK(fixture.SignalResumes() == 0U);
            continue;
        }
        CHECK(fixture.MobHp(0x200U) == (unsupported ? 975U : 1000U));
        CHECK(fixture.session->character->parameters.tp == 1600U);
        CHECK(fixture.session->battleCommandReadyAt.contains(kChainFirstId));
        CHECK(fixture.SignalResumes() == 1U);
        const std::size_t rows = ComboHitBits(tick.clientSends, kChainFirstId).size();
        CHECK(rows == (section == Section::NoEffect ? 0U : 1U));
        CHECK(CasterAnimationResults(tick.clientSends) == (section == Section::NoEffect ? 1U : 0U));
    }
}

TEST_CASE("Fire combo spells halve the queued cast and the published deadline", "[map][battle][combo][map-runtime-battle-command]")
{
    using namespace bahamut::map;
    constexpr std::uint16_t            kFireId   = 27310U;
    constexpr std::uint16_t            kFiraId   = 27311U;
    constexpr std::uint16_t            kFiragaId = 27312U;
    PrimedMapRuntime<ComboTestRuntime> primed(MakeCharacter());
    auto& [character, zones, lua, runtime] = primed;
    MapSession* session                    = runtime.Sessions().GetSession(0x100);
    session->character->actorState         = bahamut::protocol::map::kSetActorStateActive;
    session->character->parameters.hp      = 100;
    session->character->parameters.hpMax   = 100;
    session->character->parameters.mp      = 200;
    session->character->parameters.mpMax   = 200;
    session->updatesLocked                 = false;
    session->zoneInComplete                = true;
    const auto registerSpell               = [&](const std::uint16_t id, const std::uint8_t step, const std::uint16_t next, const std::uint32_t castMs)
    {
        BattleCommandSpec spec;
        spec.commandType = BattleCommandType::Magic;
        spec.scriptName  = "combo-fixture";
        spec.range       = 20;
        spec.rangeHeight = 10;
        spec.castType    = 2U;
        spec.castTimeMs  = castMs;
        spec.comboStep   = step;
        spec.comboId1    = next;
        REQUIRE(runtime.BattleCommands().Register(id, spec));
        REQUIRE(runtime.LearnCommand(0x100, 0x100, id).Succeeded());
    };
    registerSpell(kFireId, 1U, kFiraId, 1000U);
    registerSpell(kFiraId, 2U, kFiragaId, 5000U);
    registerSpell(kFiragaId, 3U, 0U, 8000U);
    MobState& target = runtime.Mobs().GetOrCreate(0x200);
    target.actorId   = 0x200;
    target.classId   = 2201407;
    target.zoneId    = session->zoneId;
    target.isHostile = true;
    target.hpMax     = 100000;
    target.hp        = 100000;
    target.position  = session->character->position;

    std::uint64_t clock = 1000U;
    // Queue one spell, check its scheduled duration and published deadline,
    // then resolve it and move the clock past its recast.
    const auto useSpell = [&](const std::uint16_t id, const std::uint64_t expectedCastMs)
    {
        const MapCastBattleCommandResult cast = runtime.CastBattleCommand(0x100, id, 0x200, clock);
        INFO("cast error " << ToString(cast.error));
        REQUIRE(cast.Succeeded());
        CHECK(session->activeBattleCommand.CastDurationMs() == expectedCastMs);
        const std::uint64_t endMs      = clock + expectedCastMs;
        const auto          endSeconds = static_cast<std::uint32_t>(endMs / 1000U + (endMs % 1000U != 0U ? 1U : 0U));
        CHECK(HasPlayerCastStateValues(cast.clientSends, 0x100, id, endSeconds));
        REQUIRE(runtime.TickBattleCommandsAt(0x100, clock + 10000U).Succeeded());
        clock += 20000U;
    };

    SECTION("Fira and Firaga halve their cast only as chained follow-ups")
    {
        useSpell(kFireId, 1000U);
        useSpell(kFiraId, 2500U);
        useSpell(kFiragaId, 4000U);
    }

    SECTION("a cold Fira keeps the catalog cast")
    {
        useSpell(kFiraId, 5000U);
    }

    SECTION("an out-of-order follow-up keeps the catalog cast")
    {
        useSpell(kFireId, 1000U);
        useSpell(kFiragaId, 8000U);
    }
}

TEST_CASE("Physical result rows carry the hit direction as text param", "[map][map-runtime-battle-command][hit-direction]")
{
    using bahamut::map::ActionResolution;
    using bahamut::map::ActionResult;
    const auto populate = [](ActionResolution resolution, std::uint16_t amount, std::uint8_t direction, bool resultFields = false)
    {
        ActionResult row;
        row.resolution      = resolution;
        row.amount          = amount;
        row.hitDirection    = direction;
        row.hasResultFields = resultFields;
        bahamut::map::PopulateHitFields(row, 1000U);
        return row;
    };
    CHECK(populate(ActionResolution::Hit, 10U, 4U).param == 4U);
    CHECK(populate(ActionResolution::Critical, 10U, 2U).param == 2U);
    CHECK(populate(ActionResolution::Block, 10U, 8U).param == 8U);
    CHECK(populate(ActionResolution::Parry, 10U, 1U).param == 1U);
    const ActionResult miss = populate(ActionResolution::Hit, 0U, 8U);
    CHECK(miss.worldMasterTextId == 30311U);
    CHECK(miss.param == 8U);
    // Evade has no retail row, a row without a direction stays 0, and script rows keep their own param.
    CHECK(populate(ActionResolution::Evade, 10U, 4U).param == 0U);
    CHECK(populate(ActionResolution::Hit, 10U, 0U).param == 0U);
    CHECK(populate(ActionResolution::Hit, 10U, 4U, true).param == 0U);
    ActionResult heal;
    heal.hitDirection = 4U;
    bahamut::map::PopulateHealFields(heal, true);
    CHECK(heal.param == 0U);
}
