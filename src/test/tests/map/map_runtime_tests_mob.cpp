#include "harness/require.h"
#include "harness/starter_actions.h"
#include "map/map_runtime_inventory.h"
#include "map/map_runtime_movement.h"
#include "map_runtime_tests_common.h"

#include "ability.h"
#include "actor/status_effect_catalog.h"
#include "ai/helpers/mob_detection.h"
#include "battle/body_radius.h"
#include "battle/combat_status.h"
#include "battle/retaliation.h"
#include "client_session.h"
#include "command/action_owner.h"
#include "common/db/fake_database.h"
#include "crafting/recipe_support.h"
#include "data/enums/status_effect.h"
#include "data/loader.h"
#include "fixtures/mob_part_rules.h"
#include "harness/test_player.h"
#include "inventory/item_operations.h"
#include "lua/items.h"
#include "lua/lua_host.h"
#include "lua/lua_host_runtime.h"
#include "map/map_runtime_social.h"
#include "map_settings.h"
#include "map_static_data.h"
#include "mob/mob_claim.h"
#include "mob/mob_movement_speed.h"
#include "mob/mob_skill_list.h"
#include "mob/mob_spell_list.h"
#include "mobskill.h"
#include "protocol/game/s2c/0x0187_set_occupancy_group.h"
#include "protocol/game/support/group_wire.h"
#include "protocol/game/support/lua_params.h"
#include "route/character_zone.h"
#include "spell.h"
#include "tests/map/item_change_saves.h"
#include "weapon_skill.h"
#include "world_session_key.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <numbers>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <vector>

TEST_CASE("Damage taken up increases mob and player hits by fifty percent", "[map][mob][damage][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;
    auto*                     player  = runtime.Sessions().GetSession(0x100U);
    REQUIRE(player);
    player->character->parameters.hp = player->character->parameters.hpMax = 2000U;
    constexpr std::uint32_t actor                                          = 0x400B0012U;
    auto&                   mob                                            = runtime.Mobs().GetOrCreate(actor);
    mob.actorId                                                            = actor;
    mob.zoneId                                                             = player->zoneId;
    mob.hp = mob.hpMax = 2000U;
    mob.isHostile = mob.isAttackable = true;
    mob.position = mob.homePosition = player->character->position;

    const auto baselineMob = runtime.DamageMob(actor, player->ActorId(), 100U);
    REQUIRE(baselineMob.Succeeded());
    CHECK(baselineMob.postReactionDamage == 100U);
    const auto baselinePlayer = runtime.DamagePlayer(player->sessionId, actor, 100U, 1000U);
    REQUIRE(baselinePlayer.Succeeded());
    CHECK(baselinePlayer.postReactionDamage == 100U);

    const auto up           = GENERATE(50, -50, 150);
    mob.mobModifiers[5057U] = up; // scripts/enum/modifier.lua DAMAGE_TAKEN_UP.
    player->actorModifiers.push_back({ player->ActorId(), 5057U, up });
    const auto down        = GENERATE(0, -50, 50, 150);
    mob.mobModifiers[126U] = down;
    player->actorModifiers.push_back({ player->ActorId(), 126U, down });
    const auto expected     = static_cast<std::uint32_t>((100 - std::clamp(down, 0, 100)) * (100 + std::max(up, 0)) / 100);
    const auto increasedMob = runtime.DamageMob(actor, player->ActorId(), 100U);
    REQUIRE(increasedMob.Succeeded());
    CHECK(increasedMob.postReactionDamage == expected);
    const auto increasedPlayer = runtime.DamagePlayer(player->sessionId, actor, 100U, 2000U);
    REQUIRE(increasedPlayer.Succeeded());
    CHECK(increasedPlayer.postReactionDamage == expected);
}

TEST_CASE("Their Finest Hour Earthbreaker walkthrough lowers the same golem's attack and defense", "[map][lua][mob][quest][database][map-runtime-mob]")
{
    using namespace bahamut::map;
    bahamut::test::TestApplication app{ bahamut::test::ProductionMapStaticData() };
    bahamut::test::PlayerSpec      spec;
    spec.zoneId         = 154U;
    spec.position       = { 1605.010, 0.125, 1275.280, 0.000 };
    spec.mainSkill      = 3U;
    spec.mainSkillLevel = 25U;
    spec.quests         = { { 111605U, 2U } };
    app.RegisterPlayer(spec);
    bahamut::test::TestPlayer player(app, spec.sessionId);
    REQUIRE(player.Login().succeeded);
    player.SeedCharVar("Quest[111605]Prog", 30);
    const auto entry = bahamut::test::ProductionScriptActorId(154U, "Com0g5_Battle_Entry");
    REQUIRE(entry != 0U);
    player.SeedStreamedActor(entry);
    REQUIRE(player.StartEvent(entry, "pushDefault", 2U).succeeded);
    REQUIRE(player.UpdateEvent(0U, std::nullopt, { 0x00U, 0U, 0U, 0U, 1U }).succeeded);
    app.TrackRuntimeItemIdsForCleanup(spec.sessionId);
    REQUIRE(player.CurrentPrivateAreaName() == "SimpleContentCom0g501");
    const auto director = player.FindDirector("Quest/QuestDirectorCom0g501");
    REQUIRE(director != 0U);
    REQUIRE(player.StartEvent(director, "noticeEvent", 5U).succeeded);
    REQUIRE(player.UpdateEvent().succeeded);
    REQUIRE(player.CompleteZoneIn().succeeded);
    player.TickContentUpdate();

    // Client class 2208903 is the clay golem. Its three tenders share the duty.
    std::uint32_t golemId = 0U;
    for (const std::uint32_t mobId : app.Runtime().Mobs().MobIds())
    {
        const MobState* mob = app.Runtime().Mobs().Get(mobId);
        if (mob != nullptr && mob->classId == 2208903U && mob->owningSessionId == spec.sessionId)
        {
            golemId = mobId;
        }
    }
    REQUIRE(golemId != 0U);
    const MobState* golem = app.Runtime().Mobs().Get(golemId);
    REQUIRE(golem);
    REQUIRE(golem->statusEffects.Get(ToEffectId(23034U)) == nullptr);
    REQUIRE(golem->statusEffects.Get(ToEffectId(23038U)) == nullptr);
    auto* session = app.Runtime().Sessions().GetSession(spec.sessionId);
    REQUIRE(session);

    const auto* keys = ::FindCharacterItemPackage(*session->character, kCharacterItemPackageKeyItems);
    REQUIRE(keys);
    const auto earthbreaker = std::find_if(keys->items.begin(), keys->items.end(), [](const auto& item)
                                           {
                                               return item.itemId == 11000272U;
                                           });
    REQUIRE(earthbreaker != keys->items.end());
    const auto slot = static_cast<std::uint16_t>(std::distance(keys->items.begin(), earthbreaker));
    player.SeedCurrentTarget(golemId);
    const auto                      actor = session->ActorId();
    const std::vector<std::uint8_t> reference{
        0x07U, static_cast<std::uint8_t>(actor >> 24U), static_cast<std::uint8_t>(actor >> 16U), static_cast<std::uint8_t>(actor >> 8U), static_cast<std::uint8_t>(actor), static_cast<std::uint8_t>(slot >> 8U), static_cast<std::uint8_t>(slot), static_cast<std::uint8_t>(kCharacterItemPackageKeyItems), 0x0FU
    };
    // scripts/enum/modifier.lua ATTACK, DEFENSE and DAMAGE_TAKEN_UP.
    constexpr std::uint32_t kAttack        = 17U;
    constexpr std::uint32_t kDefense       = 18U;
    constexpr std::uint32_t kDamageTakenUp = 5057U;
    // A second use refreshes both debuffs instead of stacking them.
    for (int use = 0; use < 2; ++use)
    {
        REQUIRE(player.StartEvent(kStaticActorIdBase | 21007U, "commandContent", 0U, 0U, reference).succeeded);
        golem = app.Runtime().Mobs().Get(golemId);
        REQUIRE(golem);
        const StatusEffect* attackDown  = golem->statusEffects.Get(ToEffectId(23034U));
        const StatusEffect* defenseDown = golem->statusEffects.Get(ToEffectId(23038U));
        REQUIRE(attackDown != nullptr);
        REQUIRE(defenseDown != nullptr);
        CHECK(attackDown->durationMs == 30000U);
        CHECK(defenseDown->durationMs == 30000U);
        REQUIRE(golem->mobModifiers.contains(kAttack));
        REQUIRE(golem->mobModifiers.contains(kDefense));
        CHECK(golem->mobModifiers.at(kAttack) == -100);
        CHECK(golem->mobModifiers.at(kDefense) == -100);
        CHECK_FALSE(golem->mobModifiers.contains(kDamageTakenUp));
    }

    // Both debuffs wear off after 30 s and take their modifiers with them.
    const StatusEffect* refreshed = golem->statusEffects.Get(ToEffectId(23034U));
    REQUIRE(refreshed != nullptr);
    const std::uint64_t expiresAt = refreshed->appliedAt + refreshed->durationMs;
    REQUIRE(app.Runtime().TickMobAt(golemId, expiresAt - 1U).Succeeded());
    golem = app.Runtime().Mobs().Get(golemId);
    REQUIRE(golem);
    CHECK(golem->statusEffects.Get(ToEffectId(23034U)) != nullptr);
    REQUIRE(app.Runtime().TickMobAt(golemId, expiresAt + 1U).Succeeded());
    golem = app.Runtime().Mobs().Get(golemId);
    REQUIRE(golem);
    CHECK(golem->statusEffects.Get(ToEffectId(23034U)) == nullptr);
    CHECK(golem->statusEffects.Get(ToEffectId(23038U)) == nullptr);
    CHECK_FALSE(golem->mobModifiers.contains(kAttack));
    CHECK_FALSE(golem->mobModifiers.contains(kDefense));
}

// The helpers defined in this file are used by this domain only, so they
// carry internal linkage; anything a second domain needs lives in
// map_runtime_tests_common.h instead of being copied here.

struct PursuitNavmeshCalls
{
    std::size_t path = 0;
};

class RecordingPursuitNavmesh final : public bahamut::map::NavmeshProvider
{
public:
    RecordingPursuitNavmesh(
        std::shared_ptr<PursuitNavmeshCalls> calls,
        bool                                 pathAvailable = true)
    : calls_(std::move(calls))
    , pathAvailable_(pathAvailable)
    {
    }

    [[nodiscard]] std::vector<bahamut::map::CharacterPosition> GetPath(
        const bahamut::map::CharacterPosition& start,
        const bahamut::map::CharacterPosition& end,
        double                                 stepSize,
        std::size_t                            maxPoints) const override
    {
        static_cast<void>(start);
        static_cast<void>(stepSize);
        ++calls_->path;
        return !pathAvailable_ || maxPoints == 0U
                   ? std::vector<bahamut::map::CharacterPosition>{}
                   : std::vector<bahamut::map::CharacterPosition>{ end };
    }

    [[nodiscard]] std::optional<bahamut::map::CharacterPosition> SnapToGround(
        const bahamut::map::CharacterPosition& position) const override
    {
        static_cast<void>(position);
        return std::nullopt;
    }

private:
    std::shared_ptr<PursuitNavmeshCalls> calls_;
    bool                                 pathAvailable_;
};

// One callback outcome, chosen by the request's target actor. The row, resource
// write and failing effect ride along on any status, so an owner that skips the
// completion gate would still apply them.
struct MobBattleOutcome
{
    bahamut::map::MapLuaRuntimeError error            = bahamut::map::MapLuaRuntimeError::None;
    bool                             executed         = true;
    std::uint64_t                    eventCoroutineId = 0U;
    std::optional<std::uint16_t>     rowAmount;
    std::uint8_t                     rowDefense = 0U;
    std::optional<std::uint32_t>     sourceMp;
    bool                             failsEffect = false;
};

class RecordingMobBattleCommandRuntime : public bahamut::map::IMapLuaRuntime
{
public:
    [[nodiscard]] bahamut::map::DamageTakenOutcome RunDamageTakenHook(
        std::uint32_t                       fullStatusId,
        const bahamut::map::StatusEffect&   effect,
        const bahamut::map::DamageTakenHit& hit) override
    {
        return damageTakenHooks.Run(fullStatusId, effect, hit);
    }

    [[nodiscard]] bahamut::map::MobModifierOutcome RunMobModifierHook(
        std::uint32_t                     fullStatusId,
        const bahamut::map::MobState&     mob,
        const bahamut::map::StatusEffect& effect,
        bool                              gain) override
    {
        return damageTakenHooks.RunMobModifier(fullStatusId, mob, effect, gain);
    }

    ProductionDamageTakenHooks damageTakenHooks;

    // When set, a player's status modifiers run through the production effect leaves.
    bool                        productionPlayerStatusHooks = false;
    ProductionPlayerEffectHooks playerEffectHooks;

    [[nodiscard]] bahamut::map::MapLuaRuntimeStatus FireEffectHook(
        const bahamut::map::MapSession&   session,
        std::uint32_t                     zoneId,
        std::string_view                  zoneName,
        const bahamut::map::StatusEffect& effect,
        std::string_view                  hookName) override
    {
        if (productionPlayerStatusHooks)
        {
            return playerEffectHooks.Fire(session, zoneId, zoneName, effect, hookName);
        }
        return bahamut::map::IMapLuaRuntime::FireEffectHook(session, zoneId, zoneName, effect, hookName);
    }

    [[nodiscard]] std::shared_ptr<const bahamut::map::MobBehaviorCatalog> GetMobBehaviorCatalog() const override
    {
        return ProductionMobBehaviors();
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

    [[nodiscard]] std::optional<bahamut::map::MapLuaItemEntry> FindItemData(
        std::uint32_t itemId) const override
    {
        if (itemData.has_value() && itemData->itemId == itemId)
        {
            return itemData;
        }
        return std::nullopt;
    }

    [[nodiscard]] bahamut::map::MapLuaRuntimeStatus FireBattleCommand(
        const bahamut::map::MapSession&                 session,
        std::uint32_t                                   zoneId,
        std::string_view                                zoneName,
        const bahamut::map::BattleCommandRequest&       request,
        const bahamut::map::BattleCommandDispatchStats& dispatchStats) override
    {
        playerDispatchStats.push_back(dispatchStats);
        bahamut::map::MapLuaRuntimeStatus status;
        status.hook         = bahamut::map::MapLuaHookKind::BattleCommand;
        status.sessionId    = session.sessionId;
        status.characterId  = session.character.has_value() ? session.character->id : 0U;
        status.zoneId       = zoneId;
        status.zoneName     = std::string(zoneName);
        status.functionName = "onBattleCommand";
        if (playerBattleActionAmount.has_value())
        {
            status.executed = true;
            bahamut::map::MapLuaRuntimeAction action;
            action.kind          = bahamut::map::MapLuaRuntimeActionKind::PushActionResult;
            action.targetActorId = request.targetActorId;
            action.actionAmount  = *playerBattleActionAmount;
            action.actionWasCrit = playerBattleActionCrit;
            status.runtimeActions.push_back(std::move(action));
        }
        return status;
    }

    [[nodiscard]] bahamut::map::MapLuaRuntimeStatus FireMobBattleCommand(
        const bahamut::map::MobState&                   mob,
        std::uint32_t                                   zoneId,
        std::string_view                                zoneName,
        const bahamut::map::BattleCommandRequest&       request,
        const bahamut::map::BattleCommandDispatchStats& dispatchStats) override
    {
        mobDispatchStats.push_back(dispatchStats);
        actorIds.push_back(mob.actorId);
        requests.push_back(request);
        if (mobBattleObserver)
        {
            mobBattleObserver(mob, request);
        }

        bahamut::map::MapLuaRuntimeStatus status;
        status.hook         = bahamut::map::MapLuaHookKind::BattleCommand;
        status.characterId  = mob.actorId;
        status.zoneId       = zoneId;
        status.zoneName     = std::string(zoneName);
        status.functionName = "onMobBattleCommand";
        status.executed     = true;
        if (mobBattleCallbackFails)
        {
            status.error = bahamut::map::MapLuaRuntimeError::HookFailed;
        }
        status.eventCoroutineId = mobBattleParkedCoroutineId;
        if (mobBattleActionFailsEffect)
        {
            bahamut::map::MapLuaRuntimeAction action;
            action.kind    = bahamut::map::MapLuaRuntimeActionKind::PlayerSetMp;
            action.actorId = 0xDEADU;
            status.runtimeActions.push_back(std::move(action));
        }
        if (mobBattleActionProducesResult)
        {
            bahamut::map::MapLuaRuntimeAction action;
            action.kind          = bahamut::map::MapLuaRuntimeActionKind::PushActionResult;
            action.targetActorId = request.targetActorId;
            action.actionAmount  = mobBattleActionAmount.value_or(7U);
            action.actionWasCrit = mobBattleActionCrit;
            action.actionDefense = mobBattleActionDefense;
            status.runtimeActions.push_back(std::move(action));
        }
        for (const bahamut::map::MapLuaRuntimeAction& extra : mobBattleExtraActions)
        {
            status.runtimeActions.push_back(extra);
        }
        if (const auto outcome = mobBattleOutcomes.find(request.targetActorId); outcome != mobBattleOutcomes.end())
        {
            const MobBattleOutcome& configured = outcome->second;
            status.error                       = configured.error;
            status.executed                    = configured.executed;
            status.eventCoroutineId            = configured.eventCoroutineId;
            status.runtimeActions.clear();
            if (configured.sourceMp.has_value())
            {
                bahamut::map::MapLuaRuntimeAction action;
                action.kind    = bahamut::map::MapLuaRuntimeActionKind::PlayerSetMp;
                action.actorId = mob.actorId;
                action.mpValue = *configured.sourceMp;
                status.runtimeActions.push_back(std::move(action));
            }
            if (configured.failsEffect)
            {
                bahamut::map::MapLuaRuntimeAction action;
                action.kind    = bahamut::map::MapLuaRuntimeActionKind::PlayerSetMp;
                action.actorId = 0xDEADU;
                status.runtimeActions.push_back(std::move(action));
            }
            if (configured.rowAmount.has_value())
            {
                bahamut::map::MapLuaRuntimeAction action;
                action.kind          = bahamut::map::MapLuaRuntimeActionKind::PushActionResult;
                action.targetActorId = request.targetActorId;
                action.actionAmount  = *configured.rowAmount;
                action.actionDefense = configured.rowDefense;
                status.runtimeActions.push_back(std::move(action));
            }
        }
        return status;
    }

    void ReleaseCoroutine(std::uint64_t coroutineId) override
    {
        releasedCoroutines.push_back(coroutineId);
    }

    [[nodiscard]] bahamut::map::MapLuaRuntimeStatus CallEventStartedHook(
        bahamut::map::MapSession& session,
        std::uint32_t             zoneId,
        std::string_view          zoneName) override
    {
        bahamut::map::MapLuaRuntimeStatus status;
        status.hook               = bahamut::map::MapLuaHookKind::Event;
        status.sessionId          = session.sessionId;
        status.sessionGeneration  = session.registrationGeneration;
        status.characterId        = session.character.has_value() ? session.character->id : 0U;
        status.zoneId             = zoneId;
        status.zoneName           = std::string(zoneName);
        status.functionName       = "onEventStarted";
        status.dispatchProvenance = bahamut::map::MapLuaDispatchProvenance::EventStart;
        status.executed           = !eventRuntimeActions.empty();
        status.runtimeActions     = eventRuntimeActions;
        return status;
    }

    std::vector<bahamut::map::MapLuaRuntimeAction> eventRuntimeActions;

    // The rows still ride along so an ungated owner would apply them.
    bool                                                                                          mobBattleCallbackFails     = false;
    std::uint64_t                                                                                 mobBattleParkedCoroutineId = 0U;
    std::vector<std::uint64_t>                                                                    releasedCoroutines;
    std::map<std::uint32_t, MobBattleOutcome>                                                     mobBattleOutcomes;
    std::function<void(const bahamut::map::MobState&, const bahamut::map::BattleCommandRequest&)> mobBattleObserver;
    std::vector<bahamut::map::MapLuaRuntimeAction>                                                mobBattleExtraActions;
    std::vector<std::uint32_t>                                                                    actorIds;
    std::vector<bahamut::map::BattleCommandRequest>                                               requests;
    std::vector<bahamut::map::BattleCommandDispatchStats>                                         playerDispatchStats;
    std::vector<bahamut::map::BattleCommandDispatchStats>                                         mobDispatchStats;
    std::optional<bahamut::map::MapLuaItemEntry>                                                  itemData;
    std::optional<std::uint16_t>                                                                  playerBattleActionAmount;
    std::optional<std::uint16_t>                                                                  mobBattleActionAmount;
    bool                                                                                          mobBattleActionProducesResult = true;
    bool                                                                                          playerBattleActionCrit        = false;
    bool                                                                                          mobBattleActionCrit           = false;
    std::uint8_t                                                                                  mobBattleActionDefense        = 0U;
    bool                                                                                          mobBattleActionFailsEffect    = false;
};

class RecordingPursuitNavmeshLoader final : public bahamut::map::NavmeshLoader
{
public:
    RecordingPursuitNavmeshLoader(
        std::shared_ptr<PursuitNavmeshCalls> calls,
        bool                                 pathAvailable = true)
    : calls_(std::move(calls))
    , pathAvailable_(pathAvailable)
    {
    }

    [[nodiscard]] bahamut::map::NavmeshLoadResult Load(
        std::string_view zoneName) const override
    {
        bahamut::map::NavmeshHandle handle;
        handle.zoneName = zoneName;
        return { std::move(handle), {} };
    }

    [[nodiscard]] std::unique_ptr<bahamut::map::NavmeshProvider> Provider(
        const bahamut::map::NavmeshHandle& handle) const override
    {
        static_cast<void>(handle);
        return std::make_unique<RecordingPursuitNavmesh>(
            calls_, pathAvailable_);
    }

private:
    std::shared_ptr<PursuitNavmeshCalls> calls_;
    bool                                 pathAvailable_;
};

static bool HasActorOpcode(
    const std::vector<bahamut::protocol::SubPacket>& sends,
    bahamut::protocol::MapServerOpcode               opcode,
    std::uint32_t                                    actorId)
{
    return std::any_of(
        sends.begin(),
        sends.end(),
        [opcode, actorId](const bahamut::protocol::SubPacket& packet)
        {
            return HasOpcode(packet, opcode) && packet.header.sourceId == actorId;
        });
}

static bool IsNpcHateTypeUpdate(
    const bahamut::protocol::SubPacket& packet,
    std::uint32_t                       actorId,
    std::uint8_t                        hateType)
{
    return packet.header.sourceId == actorId &&
           HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty) &&
           packet.payload.size() > 0x06 &&
           ReadUInt32At(packet.payload, 0x02) == bahamut::hash::MurmurHash2("npcWork.hateType") &&
           ReadUInt8At(packet.payload, 0x06) == hateType;
}

// Mobs drop a target at 0 HP, and the harness player logs in with none.
static void GiveHarnessPlayerHp(bahamut::map::MapRuntime& runtime)
{
    bahamut::map::MapSession* player = runtime.Sessions().GetSession(0x100);
    player->character->parameters.hp = player->character->parameters.hpMax = 100U;
}

// Owner-minus-target LookAt convention the server uses for 0x00CF rotation.
static double FacingToward(double ownerX, double ownerZ, double x, double z)
{
    return std::numbers::pi - std::atan2(ownerZ - z, ownerX - x) + std::numbers::pi / 2.0;
}

static bool SameRotation(double left, double right)
{
    const double delta = std::fmod(std::abs(left - right), 2.0 * std::numbers::pi);
    return std::min(delta, 2.0 * std::numbers::pi - delta) < 1e-3;
}

static double ReadWireFloatAt(const bahamut::protocol::SubPacket& packet, std::size_t offset);

static std::vector<bahamut::protocol::SubPacket> MovesFrom(
    const std::vector<bahamut::protocol::SubPacket>& sends,
    std::uint32_t                                    actorId)
{
    std::vector<bahamut::protocol::SubPacket> moves;
    for (const bahamut::protocol::SubPacket& packet : sends)
    {
        if (packet.header.sourceId == actorId &&
            HasOpcode(packet, bahamut::protocol::MapServerOpcode::MoveActorToPosition))
        {
            moves.push_back(packet);
        }
    }
    return moves;
}

static bool IsStationaryFacingPacket(
    const bahamut::protocol::SubPacket&    packet,
    const std::uint32_t                    actorId,
    const bahamut::map::CharacterPosition& position,
    const bahamut::map::CharacterPosition& targetPosition)
{
    return packet.header.sourceId == actorId &&
           HasOpcode(packet, bahamut::protocol::MapServerOpcode::MoveActorToPosition) &&
           packet.payload.size() >= 0x1AU &&
           std::abs(ReadWireFloatAt(packet, 0x08) - position.x) < 1e-6 &&
           std::abs(ReadWireFloatAt(packet, 0x0C) - position.y) < 1e-6 &&
           std::abs(ReadWireFloatAt(packet, 0x10) - position.z) < 1e-6 &&
           SameRotation(
               ReadWireFloatAt(packet, 0x14),
               FacingToward(position.x, position.z, targetPosition.x, targetPosition.z)) &&
           ReadUInt16At(packet.payload, 0x18) == 0U;
}

static bahamut::map::AmbientMobSpawn MakeLeashTestSpawn(
    std::uint32_t                   bnpcId,
    std::uint32_t                   actorId,
    std::uint32_t                   zoneId,
    bahamut::map::CharacterPosition position,
    std::uint32_t                   respawnSeconds = 60U)
{
    const auto                    templates = bahamut::test::ProductionActorSpawnDefinitions(166);
    bahamut::map::AmbientMobSpawn spawn;
    spawn.bnpcId            = bnpcId;
    spawn.spawn             = templates.front();
    spawn.spawn.actorId     = actorId;
    spawn.spawn.actorNumber = actorId & 0xFFFFU;
    spawn.spawn.zoneId      = zoneId;
    spawn.spawn.position    = position;
    spawn.spawn.battleKind =
        bahamut::map::ScriptActorBattleKind::HostileBattleNpc;
    spawn.poolOverrides.hp   = 100U;
    spawn.poolOverrides.mp   = 4U;
    spawn.respawnTimeSeconds = respawnSeconds;
    return spawn;
}

TEST_CASE("Imported ambient pool overrides use normal behavior", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    {
        INFO("imported ambient profile login should process");
        PrimeLoggedInRuntime(runtime);
    }

    constexpr std::uint32_t kZoneId = 23001U;
    const std::uint32_t     actorId = bahamut::map::MakeNpcActorId(
        kZoneId, bahamut::map::kAmbientMobActorNumberBase + 50U);
    bahamut::map::AmbientMobSpawn spawn = MakeLeashTestSpawn(
        950U, actorId, kZoneId, { 0.000, 0.000, 0.000, 0.000 });
    spawn.level               = 4U;
    spawn.maxLevel            = 5U;
    spawn.roams               = false;
    spawn.behaviorFlags       = bahamut::map::MobBehaviorFlags::Aggressive |
                                bahamut::map::MobBehaviorFlags::Scent;
    spawn.poolOverrides.hp    = 100U;
    spawn.poolOverrides.mp    = 4U;
    spawn.isHostile           = true;
    spawn.detectionRangeYalms = 12U;
    const auto parameters     = bahamut::map::ResolveMobSpawnParameters(
        spawn.level, spawn.poolOverrides, 0U, 0U, 0U, 0U, false, false, 0U, 0U, 0U);
    BAHAMUT_REQUIRE(parameters.has_value(), "imported ambient pool overrides should calculate minimum-level parameters");
    spawn.parameters = *parameters;

    runtime.SetAmbientMobSpawns({ spawn });
    const bahamut::map::MobState* mob = runtime.Mobs().Get(actorId);
    BAHAMUT_REQUIRE(mob != nullptr, "imported ambient pool overrides should spawn");
    BAHAMUT_REQUIRE((mob->level >= 4U && mob->level <= 5U), "pool minimum and maximum levels should bound the spawned level");
    BAHAMUT_REQUIRE((mob->roamRadius == 0.0 && mob->isHostile && mob->detectionRangeYalms == 12.0 && bahamut::map::HasMobBehaviorFlag(mob->behaviorFlags, bahamut::map::MobBehaviorFlags::Scent)), "normal pool hostility and placement behavior should reach mob AI");
}

// The map thread serves client requests between ticks, so a tick that grows with
// the square of the population stalls every reply.
TEST_CASE("Ambient mob tick cost grows linearly with the population", "[map][map-runtime-mob]")
{
    const auto bestTickSeconds = [](const std::uint32_t population)
    {
        constexpr std::uint32_t        kZoneId      = 23001U;
        bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
        bahamut::map::SeededMapRuntime runtime(zoneRegistry);

        std::vector<bahamut::map::AmbientMobSpawn> spawns;
        for (std::uint32_t index = 0; index < population; ++index)
        {
            spawns.push_back(MakeLeashTestSpawn(
                index + 1U,
                bahamut::map::MakeNpcActorId(kZoneId, bahamut::map::kAmbientMobActorNumberBase + index),
                kZoneId,
                { 0.000, 0.000, 0.000, 0.000 }));
        }
        runtime.SetAmbientMobSpawns(std::move(spawns));
        BAHAMUT_REQUIRE(runtime.Mobs().Get(bahamut::map::MakeNpcActorId(kZoneId, bahamut::map::kAmbientMobActorNumberBase)) != nullptr, "the population should spawn");

        double best = std::numeric_limits<double>::max();
        for (std::uint64_t tick = 1; tick <= 20; ++tick)
        {
            const auto start = std::chrono::steady_clock::now();
            runtime.TickCombat(tick * 1000U);
            best = std::min(best, std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
        }
        return best;
    };

    const double small = bestTickSeconds(1000U);
    const double large = bestTickSeconds(16000U);
    INFO("1000 mobs: " << small << " s, 16000 mobs: " << large << " s");
    // Sixteen times the mobs: 16x when linear, more once they outgrow the CPU cache, about 256x when quadratic.
    REQUIRE(large < small * 120.0);
}

struct AmbientCallForHelpFixture
{
    bahamut::test::TestChar        characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry;
    bahamut::map::SeededMapRuntime runtime;
    bahamut::map::MapSession*      session = nullptr;
    std::vector<std::uint32_t>     actorIds;

    static bahamut::map::ZoneRegistry MakeZones(const bool loadNavMesh)
    {
        auto zone        = MakeZone(23001U);
        zone.loadNavMesh = loadNavMesh;
        bahamut::map::ZoneRegistry zones;
        REQUIRE(zones.AddZone(std::move(zone)) == bahamut::map::ZoneRegistryError::None);
        return zones;
    }

    explicit AmbientCallForHelpFixture(
        const std::uint16_t                          playerLevel,
        std::unique_ptr<bahamut::map::NavmeshLoader> loader = nullptr)
    : zoneRegistry(MakeZones(loader != nullptr))
    , runtime(zoneRegistry, std::move(loader))
    {
        PrimeLoggedInRuntime(runtime);
        session = runtime.Sessions().GetSession(0x100U);
        REQUIRE(session != nullptr);
        REQUIRE(session->character.has_value());
        session->SetHp(100U);
        session->character->parameters.mainSkillLevel = playerLevel;
        REQUIRE(session->character->classLevels.SetLevelForClassId(
            session->character->parameters.mainSkill, playerLevel));
        REQUIRE(session->character->classExperience.SetExperienceForClassId(
            session->character->parameters.mainSkill, 0U));
        session->character->restBonus = 0U;
        runtime.SetLevelGrowth(MakeTestLevelGrowth());
    }

    void Spawn(const std::vector<double>& offsets, const bool sharedGroup = false, const std::uint16_t mobLevel = 30U)
    {
        actorIds.clear();
        std::vector<bahamut::map::AmbientMobSpawn> spawns;
        for (std::size_t index = 0; index < offsets.size(); ++index)
        {
            const auto          localId = static_cast<std::uint32_t>(index);
            const std::uint32_t actorId = bahamut::map::MakeNpcActorId(
                23001U, bahamut::map::kAmbientMobActorNumberBase + 51U + localId);
            auto spawn = MakeLeashTestSpawn(
                951U + localId, actorId, 23001U, session->character->position);
            spawn.spawn.position.x += offsets[index];
            spawn.level     = mobLevel;
            spawn.maxLevel  = mobLevel;
            spawn.roams     = false;
            spawn.linkGroup = sharedGroup ? "shared" : "";
            spawns.push_back(std::move(spawn));
            actorIds.push_back(actorId);
        }
        runtime.SetAmbientMobSpawns(std::move(spawns));
        for (const std::uint32_t actorId : actorIds)
        {
            REQUIRE(runtime.Mobs().Get(actorId) != nullptr);
            runtime.Mobs().GetOrCreate(actorId).noAutoAttack = true;
        }
    }

    bahamut::map::MobState& Mob(const std::size_t index)
    {
        return runtime.Mobs().GetOrCreate(actorIds.at(index));
    }

    bahamut::map::MapMobDamageResult Engage(const std::size_t index = 0U)
    {
        return runtime.DamageMob(actorIds.at(index), session->character->id, 1U);
    }
};

void TestImportedAmbientLinkGroupAssistsNearbyMember()
{
    AmbientCallForHelpFixture fixture(30U);
    fixture.Spawn({ 0.0, 5.0 }, true);
    BAHAMUT_REQUIRE(fixture.Engage().Succeeded(), "even-level engagement should succeed");
    BAHAMUT_REQUIRE(fixture.runtime.TickMobAt(fixture.actorIds[1], 1000U).Succeeded(), "idle neighbor tick should succeed");
    const auto& caller     = fixture.Mob(0U);
    const auto& neighbor   = fixture.Mob(1U);
    const auto  experience = bahamut::map::CalculateExperiencePoints(
        { 30U, caller.level, 1U, 0U, 1000U, {}, caller.linkCount });
    const bool noHelpers = caller.linkCount == 0U && neighbor.linkCount == 0U && neighbor.enmity.Size() == 0U;
    BAHAMUT_REQUIRE(fixture.runtime.DamageMob(fixture.actorIds[0], fixture.session->ActorId(), 100000U).Succeeded(), "even-level kill should succeed");
    BAHAMUT_REQUIRE(noHelpers, "even-level engagement should recruit no helpers");
    BAHAMUT_REQUIRE(experience.total == 260U, "an even-level Lv30 kill should retain base EXP 260");
    BAHAMUT_REQUIRE(fixture.session->character->classExperience.GetExperienceForClassId(fixture.session->character->parameters.mainSkill) == 260U, "even-level kill should award base EXP 260");
}

TEST_CASE("even-level engagement recruits no link helpers", "[map][mob][experience][link][map-runtime-mob]")
{
    TestImportedAmbientLinkGroupAssistsNearbyMember();
}

TEST_CASE("call for help recruits nearest monsters and credits caller", "[map][mob][experience][link][map-runtime-mob]")
{
    AmbientCallForHelpFixture fixture(36U);
    fixture.Spawn({ 0.0, 14.0, 15.0, 2.0 });
    fixture.Mob(3U).mobRaceId = fixture.Mob(0U).mobRaceId + 1U;
    REQUIRE(fixture.Engage().Succeeded());
    CHECK(fixture.Mob(0U).linkCount == 2U);
    CHECK(fixture.Mob(1U).enmity.TopTarget() == fixture.session->character->id);
    CHECK(fixture.Mob(3U).enmity.TopTarget() == fixture.session->character->id);
    CHECK(fixture.Mob(2U).enmity.Size() == 0U);
    CHECK(fixture.Mob(1U).linkCount == 0U);
    CHECK(fixture.Mob(3U).linkCount == 0U);
    CHECK(fixture.Mob(1U).linked);
    CHECK(fixture.Mob(3U).linked);
    const auto callerExp = bahamut::map::CalculateExperiencePoints(
        { 36U, 30U, 1U, 0U, 1000U, {}, fixture.Mob(0U).linkCount });
    const auto helperExp = bahamut::map::CalculateExperiencePoints(
        { 36U, 30U, 1U, 0U, 1000U, {}, fixture.Mob(3U).linkCount });
    CHECK(callerExp.base == 127U);
    CHECK(callerExp.linkPercent == 50U);
    CHECK(callerExp.total == 190U);
    CHECK(helperExp.total == 127U);

    REQUIRE(fixture.runtime.TickMobAt(fixture.actorIds[3], 1000U).Succeeded());
    REQUIRE(fixture.runtime.TickMobAt(fixture.actorIds[0], 1000U).Succeeded());
    CHECK(fixture.Mob(2U).enmity.Size() == 0U);
    CHECK(fixture.Mob(0U).linkCount == 2U);
    CHECK(fixture.Mob(3U).linkCount == 0U);

    REQUIRE(fixture.runtime.DamageMob(fixture.actorIds[0], fixture.session->ActorId(), 100000U).Succeeded());
    CHECK(fixture.session->character->classExperience.GetExperienceForClassId(
              fixture.session->character->parameters.mainSkill) == 190U);
    REQUIRE(fixture.runtime.DamageMob(fixture.actorIds[3], fixture.session->ActorId(), 100000U).Succeeded());
    CHECK(fixture.session->character->classExperience.GetExperienceForClassId(
              fixture.session->character->parameters.mainSkill) == 317U);
}

TEST_CASE("call for help excludes unavailable monsters", "[map][mob][link][map-runtime-mob]")
{
    AmbientCallForHelpFixture fixture(36U);
    fixture.Spawn({ 0.0, 15.01, 1.0, 2.0, 3.0, 4.0, 15.0, 5.0, 6.0, 7.0 });
    fixture.Mob(2U).currentAIState = bahamut::map::MobAIState::Engaged;
    fixture.Mob(2U).enmity.AddEnmity(fixture.session->character->id, 1.0);
    fixture.Mob(3U).isNotorious    = true;
    fixture.Mob(4U).currentAIState = bahamut::map::MobAIState::Returning;
    fixture.Mob(5U).hp             = 0U;
    fixture.Mob(7U).noLink         = true;
    fixture.Mob(8U).allegiance     = bahamut::map::kPlayerTargetingAllegiance;
    fixture.Mob(9U).enmity.AddEnmity(fixture.session->ActorId(), 1.0);
    REQUIRE(fixture.Engage().Succeeded());
    CHECK(fixture.Mob(0U).linkCount == 1U);
    CHECK(fixture.Mob(1U).enmity.Size() == 0U);
    CHECK(fixture.Mob(2U).enmity.Size() == 1U);
    CHECK(fixture.Mob(3U).enmity.Size() == 0U);
    CHECK(fixture.Mob(4U).enmity.Size() == 0U);
    CHECK(fixture.Mob(5U).enmity.Size() == 0U);
    CHECK(fixture.Mob(6U).enmity.TopTarget() == fixture.session->character->id);
    CHECK(fixture.Mob(6U).linkCount == 0U);
    CHECK(fixture.Mob(7U).enmity.Size() == 0U);
    CHECK(fixture.Mob(8U).enmity.Size() == 0U);
    CHECK(fixture.Mob(9U).currentAIState == bahamut::map::MobAIState::Idle);
}

TEST_CASE("call for help respects level gap bounds", "[map][mob][link][map-runtime-mob]")
{
    const auto                playerLevel = GENERATE(std::uint16_t{ 32U }, std::uint16_t{ 33U }, std::uint16_t{ 39U }, std::uint16_t{ 40U }, std::uint16_t{ 41U });
    AmbientCallForHelpFixture fixture(playerLevel);
    fixture.Spawn({ 0.0, 1.0, 2.0, 3.0, 4.0 });
    REQUIRE(fixture.Engage().Succeeded());
    const std::size_t wanted = playerLevel == 33U ? 1U : playerLevel == 39U || playerLevel == 40U ? 3U
                                                                                                  : 0U;
    CHECK(fixture.Mob(0U).linkCount == wanted);
    for (std::size_t index = 1U; index < fixture.actorIds.size(); ++index)
    {
        CHECK((fixture.Mob(index).enmity.Size() != 0U) == (index <= wanted));
        CHECK(fixture.Mob(index).linkCount == 0U);
    }
}

TEST_CASE("level-1 field monsters never call for help", "[map][mob][link][map-runtime-mob]")
{
    // A Lv5 player is in the usual 3-10 link gap of Lv1 monsters.
    AmbientCallForHelpFixture fixture(5U);
    fixture.Spawn({ 0.0, 1.0, 2.0 }, false, 1U);
    REQUIRE(fixture.Engage().Succeeded());
    CHECK(fixture.Mob(0U).linkCount == 0U);
    CHECK(fixture.Mob(1U).enmity.Size() == 0U);
    CHECK(fixture.Mob(2U).enmity.Size() == 0U);
}

TEST_CASE("call for help starts on passive detection", "[map][mob][link][map-runtime-mob]")
{
    AmbientCallForHelpFixture fixture(36U);
    fixture.Spawn({ 0.0, 2.0, 4.0 });
    fixture.Mob(0U).behaviorFlags       = bahamut::map::MobBehaviorFlags::Aggressive |
                                          bahamut::map::MobBehaviorFlags::Scent;
    fixture.Mob(0U).detectionRangeYalms = 15.0;
    REQUIRE(fixture.runtime.TickMobAt(fixture.actorIds[0], 1000U).Succeeded());
    CHECK(fixture.Mob(0U).linkCount == 2U);
    CHECK(fixture.Mob(1U).enmity.TopTarget() == fixture.session->ActorId());
    CHECK(fixture.Mob(2U).enmity.TopTarget() == fixture.session->ActorId());
}

TEST_CASE("call for help rejects powerful callers", "[map][mob][link][map-runtime-mob]")
{
    AmbientCallForHelpFixture fixture(36U);
    fixture.Spawn({ 0.0, 1.0, 2.0 });
    SECTION("notorious")
    {
        fixture.Mob(0U).isNotorious = true;
    }
    SECTION("NoLink")
    {
        fixture.Mob(0U).noLink = true;
    }
    REQUIRE(fixture.Engage().Succeeded());
    CHECK(fixture.Mob(0U).linkCount == 0U);
    CHECK(fixture.Mob(1U).enmity.Size() == 0U);
    CHECK(fixture.Mob(2U).enmity.Size() == 0U);
}

TEST_CASE("call for help honors caller radius", "[map][mob][link][map-runtime-mob]")
{
    AmbientCallForHelpFixture fixture(36U);
    fixture.Spawn({ 0.0, 20.0, 21.0 });
    fixture.Mob(0U).linkRadiusYalms = 20.0;
    REQUIRE(fixture.Engage().Succeeded());
    CHECK(fixture.Mob(0U).linkCount == 1U);
    CHECK(fixture.Mob(1U).linked);
    CHECK(fixture.Mob(2U).enmity.Size() == 0U);
}

TEST_CASE("call for help excludes unreachable helpers", "[map][mob][link][map-runtime-mob]")
{
    const auto                calls = std::make_shared<PursuitNavmeshCalls>();
    AmbientCallForHelpFixture fixture(36U,
                                      std::make_unique<RecordingPursuitNavmeshLoader>(calls, false));
    fixture.Spawn({ 0.0, 1.0, 2.0 });
    const auto expectedCount = GENERATE(std::uint8_t{ 0U }, std::uint8_t{ 1U });
    if (expectedCount != 0U)
    {
        fixture.Mob(1U).position = fixture.session->character->position;
    }
    REQUIRE(fixture.Engage().Succeeded());
    CHECK(calls->path > 0U);
    CHECK(fixture.Mob(0U).linkCount == expectedCount);
    CHECK(fixture.Mob(1U).enmity.Size() == expectedCount);
    CHECK(fixture.Mob(2U).enmity.Size() == 0U);
}

TEST_CASE("call for help runs once until disengagement", "[map][mob][link][map-runtime-mob]")
{
    AmbientCallForHelpFixture fixture(36U);
    fixture.Spawn({ 0.0, 20.0, 21.0 });
    REQUIRE(fixture.Engage().Succeeded());
    CHECK(fixture.Mob(0U).hasCalledForHelp);
    CHECK(fixture.Mob(0U).linkCount == 0U);
    fixture.Mob(1U).position.x = fixture.Mob(0U).position.x + 1.0;
    fixture.Mob(2U).position.x = fixture.Mob(0U).position.x + 2.0;
    REQUIRE(fixture.runtime.TickMobAt(fixture.actorIds[0], 1000U).Succeeded());
    REQUIRE(fixture.Engage().Succeeded());
    CHECK(fixture.Mob(1U).enmity.Size() == 0U);
    CHECK(fixture.Mob(2U).enmity.Size() == 0U);

    fixture.Mob(0U).enmity.Reset();
    REQUIRE(fixture.runtime.TickMobAt(fixture.actorIds[0], 1100U).Succeeded());
    CHECK_FALSE(fixture.Mob(0U).hasCalledForHelp);
    CHECK_FALSE(fixture.Mob(0U).linked);
    REQUIRE(fixture.Engage().Succeeded());
    CHECK(fixture.Mob(0U).linkCount == 2U);
}

TEST_CASE("leashing clears caller and helper link state", "[map][mob][link][map-runtime-mob]")
{
    AmbientCallForHelpFixture fixture(36U);
    fixture.Spawn({ 0.0, 1.0, 2.0 });
    REQUIRE(fixture.Engage().Succeeded());
    for (const std::size_t index : { 0U, 1U })
    {
        auto& mob      = fixture.Mob(index);
        mob.position.x = mob.homePosition.x + 51.0;
        REQUIRE(fixture.runtime.TickMobAt(fixture.actorIds[index], 1000U).Succeeded());
        CHECK(mob.linkCount == 0U);
        CHECK_FALSE(mob.hasCalledForHelp);
        CHECK_FALSE(mob.linked);
    }
}

TEST_CASE("spawning clears caller and helper link state", "[map][mob][link][map-runtime-mob]")
{
    AmbientCallForHelpFixture fixture(36U);
    fixture.Spawn({ 0.0, 1.0, 2.0 });
    REQUIRE(fixture.Engage().Succeeded());
    REQUIRE(fixture.Mob(0U).linkCount == 2U);
    REQUIRE(fixture.Mob(1U).linked);
    fixture.Spawn({ 0.0, 1.0, 2.0 });
    for (std::size_t index = 0U; index < fixture.actorIds.size(); ++index)
    {
        CHECK(fixture.Mob(index).linkCount == 0U);
        CHECK_FALSE(fixture.Mob(index).hasCalledForHelp);
        CHECK_FALSE(fixture.Mob(index).linked);
    }
}

TEST_CASE("Ambient spawn conditions match time and weather", "[map][map-runtime-mob]")
{
    const bahamut::map::AmbientSpawnConditions wrapped{ 20, 8, 8017 };
    const bahamut::map::AmbientSpawnConditions unrestricted{ 0, 0, 0 };
    const bahamut::map::EorzeaTime             atStart{ 20, 0, 0 };
    const bahamut::map::EorzeaTime             beforeEnd{ 7, 59, 59 };
    const bahamut::map::EorzeaTime             atEnd{ 8, 0, 0 };
    const bahamut::map::EorzeaTime             outside{ 12, 0, 0 };

    BAHAMUT_REQUIRE(bahamut::map::IsAmbientSpawnEligible(wrapped, atStart, 8017), "ambient condition window should include its start hour");
    BAHAMUT_REQUIRE(bahamut::map::IsAmbientSpawnEligible(wrapped, beforeEnd, 8017), "ambient wrapped condition window should include its late segment");
    BAHAMUT_REQUIRE(!bahamut::map::IsAmbientSpawnEligible(wrapped, atEnd, 8017), "ambient condition window should exclude its end hour");
    BAHAMUT_REQUIRE(!bahamut::map::IsAmbientSpawnEligible(wrapped, outside, 8017), "ambient condition window should reject its daytime gap");
    BAHAMUT_REQUIRE(!bahamut::map::IsAmbientSpawnEligible(wrapped, atStart, 8001), "ambient condition should reject a different weather");
    BAHAMUT_REQUIRE(bahamut::map::IsAmbientSpawnEligible(unrestricted, outside, 8001), "zeroed ambient conditions should remain unrestricted");
}

TEST_CASE("Ambient spawn handler timer honors delay generation and cancel", "[map][map-runtime-mob]")
{
    bahamut::map::SpawnHandler handler;
    BAHAMUT_REQUIRE(!handler.ScheduleRespawn(17, 1000, 0, 1), "zero respawn delay should not create a pending timer");
    BAHAMUT_REQUIRE(handler.ScheduleRespawn(17, 1000, 60, 1), "positive respawn delay should create a pending timer");

    BAHAMUT_REQUIRE(handler.ScheduleSlotRespawn("23001:PrivateAreaPast:2:local_slot", 1000, 60, 1), "positive slot respawn delay should create one pending slot timer");
    BAHAMUT_REQUIRE(handler.ScheduleSlotRespawn("23001:PrivateAreaPast:2:local_slot", 2000, 60, 2), "rearming a slot should replace its pending generation");
    BAHAMUT_REQUIRE(!handler.SlotRespawnReady("23001:PrivateAreaPast:2:local_slot", 61000, 1), "stale slot generation should not fire after a rearm");
    BAHAMUT_REQUIRE(handler.SlotRespawnReady("23001:PrivateAreaPast:2:local_slot", 62000, 2), "current slot generation should fire at its replaced deadline");

    BAHAMUT_REQUIRE(handler.RespawnPending(17), "scheduled ambient respawn should remain pending");
    BAHAMUT_REQUIRE(!handler.RespawnReady(17, 60999, 1), "ambient respawn should not fire before its delay");
    BAHAMUT_REQUIRE(handler.RespawnReady(17, 61000, 1), "ambient respawn should fire at its delay");
    BAHAMUT_REQUIRE(!handler.RespawnReady(17, 61000, 2), "stale ambient registration generation should not fire");
    handler.CancelRespawn(17);
    handler.CancelSlotRespawn("23001:PrivateAreaPast:2:local_slot");
    BAHAMUT_REQUIRE((!handler.RespawnPending(17) && !handler.SlotRespawnPending("23001:PrivateAreaPast:2:local_slot")), "ambient respawn cancellation should clear source and slot entries");
}

TEST_CASE("Ambient mob leash returns and recovers gradually", "[map][map-runtime-mob]")
{
    constexpr std::uint32_t        kZoneId      = 23001U;
    constexpr std::uint32_t        kActorId     = 0x23001071U;
    constexpr std::uint32_t        kTargetId    = 0x23001072U;
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry({ kZoneId });
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    runtime.SetAmbientMobSpawns({ MakeLeashTestSpawn(
        971U, kActorId, kZoneId, { 0.000, 0.000, 0.000, 0.000 }) });

    bahamut::map::MobState& mob =
        runtime.Mobs().GetOrCreate(kActorId);
    mob.position.x     = 50.000;
    mob.hp             = 50U;
    mob.mp             = 1U;
    mob.movementSpeed  = 0.01;
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(kTargetId, 100.0);
    mob.casting = true;
    bahamut::map::BattleCommandRequest request;
    request.sourceActorId = kActorId;
    request.targetActorId = kTargetId;
    static_cast<void>(mob.activeBattleCommand.QueueWithTimings(request, 0U, 0U, 0U, 0U));

    bahamut::map::MobState& target =
        runtime.Mobs().GetOrCreate(kTargetId);
    target.actorId    = kTargetId;
    target.zoneId     = kZoneId;
    target.position.x = 100.000;
    target.hp         = 100U;
    target.hpMax      = 100U;

    static_cast<void>(runtime.TickMobAt(kActorId, 1000U));
    BAHAMUT_REQUIRE(mob.currentAIState == bahamut::map::MobAIState::Engaged, "ambient leash should include exactly 50 yalms");

    mob.position.x = 50.010;
    const bahamut::map::MapMobTickResult leash =
        runtime.TickMobAt(kActorId, 1100U);
    const double positionAfterLeash = mob.position.x;
    BAHAMUT_REQUIRE(mob.currentAIState == bahamut::map::MobAIState::Returning, "ambient leash should return a mob beyond 50 yalms");
    BAHAMUT_REQUIRE((mob.enmity.Size() == 0U && !mob.activeBattleCommand.IsBusy() && !mob.casting), "ambient leash should clear combat work");
    BAHAMUT_REQUIRE(positionAfterLeash < 50.01, "ambient leash should move toward home through pathing");
    BAHAMUT_REQUIRE(HasActorOpcode(leash.clientSends, bahamut::protocol::MapServerOpcode::SetActorState, kActorId), "ambient leash should publish its passive transition");

    static_cast<void>(runtime.TickMobAt(kActorId, 11099U));
    const std::uint32_t                  hpBeforeRecovery = mob.hp;
    const std::uint32_t                  mpBeforeRecovery = mob.mp;
    const bahamut::map::MapMobTickResult recovery =
        runtime.TickMobAt(kActorId, 11100U);

    BAHAMUT_REQUIRE((hpBeforeRecovery == 50U && mpBeforeRecovery == 1U), "ambient recovery should wait ten seconds after disengagement");
    BAHAMUT_REQUIRE((mob.hp == 60U && mob.mp == 2U), "ambient recovery should restore ten percent with a nonzero MP step");
    BAHAMUT_REQUIRE(HasActorOpcode(recovery.clientSends, bahamut::protocol::MapServerOpcode::SetActorProperty, kActorId), "ambient recovery should publish current HP and MP");
}

TEST_CASE("Ambient mob leash arrival does not refill resources", "[map][map-runtime-mob]")
{
    constexpr std::uint32_t        kZoneId      = 23001U;
    constexpr std::uint32_t        kActorId     = 0x23001073U;
    constexpr std::uint32_t        kTargetId    = 0x23001074U;
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry({ kZoneId });
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    runtime.SetAmbientMobSpawns({ MakeLeashTestSpawn(
        972U, kActorId, kZoneId, { 0.000, 0.000, 0.000, 0.000 }) });

    bahamut::map::MobState& mob =
        runtime.Mobs().GetOrCreate(kActorId);
    mob.position.x     = 50.010;
    mob.hp             = 50U;
    mob.mp             = 1U;
    mob.movementSpeed  = 100.0;
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(kTargetId, 100.0);

    bahamut::map::MobState& target =
        runtime.Mobs().GetOrCreate(kTargetId);
    target.actorId = kTargetId;
    target.zoneId  = kZoneId;
    target.hp      = 100U;
    target.hpMax   = 100U;

    static_cast<void>(runtime.TickMobAt(kActorId, 1000U));
    const auto arrival = runtime.TickMobAt(kActorId, 2000U);

    BAHAMUT_REQUIRE(mob.currentAIState == bahamut::map::MobAIState::Idle, "ambient return should become idle on arrival");
    BAHAMUT_REQUIRE(std::abs(mob.position.x) < 0.001, "ambient return should reach its home position");
    BAHAMUT_REQUIRE((mob.hp == mob.hpMax && mob.mp == 1U), "ambient arrival should refill HP");
    BAHAMUT_REQUIRE(HasActorOpcode(arrival.clientSends, bahamut::protocol::MapServerOpcode::SetActorProperty, kActorId), "ambient arrival should publish restored HP");
}

TEST_CASE("Ambient mob recovery handles zero timestamp", "[map][map-runtime-mob]")
{
    constexpr std::uint32_t        kZoneId      = 23001U;
    constexpr std::uint32_t        kActorId     = 0x23001075U;
    constexpr std::uint32_t        kTargetId    = 0x23001076U;
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry({ kZoneId });
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    runtime.SetAmbientMobSpawns({ MakeLeashTestSpawn(
        973U, kActorId, kZoneId, { 0.000, 0.000, 0.000, 0.000 }) });

    bahamut::map::MobState& mob =
        runtime.Mobs().GetOrCreate(kActorId);
    mob.position.x     = 60.000;
    mob.hp             = 50U;
    mob.mp             = 1U;
    mob.movementSpeed  = 0.01;
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(kTargetId, 100.0);

    bahamut::map::MobState& target =
        runtime.Mobs().GetOrCreate(kTargetId);
    target.actorId = kTargetId;
    target.zoneId  = kZoneId;
    target.hp      = 100U;
    target.hpMax   = 100U;

    static_cast<void>(runtime.TickMobAt(kActorId, 0U));
    static_cast<void>(runtime.TickMobAt(kActorId, 9999U));
    const bool waited = mob.hp == 50U && mob.mp == 1U;
    static_cast<void>(runtime.TickMobAt(kActorId, 10000U));

    BAHAMUT_REQUIRE(waited, "ambient recovery should wait ten seconds from a zero-time disengagement");
    BAHAMUT_REQUIRE((mob.hp == 60U && mob.mp == 2U), "ambient recovery should fire at ten seconds from zero");
}

TEST_CASE("Mob leash excludes content and respawns on no path", "[map][map-runtime-mob]")
{
    constexpr std::uint32_t      kZoneId    = 23001U;
    constexpr std::uint32_t      kContentId = 0x23001075U;
    constexpr std::uint32_t      kAmbientId = 0x23001076U;
    constexpr std::uint32_t      kTargetId  = 0x23001077U;
    bahamut::map::ZoneDefinition zone       = MakeZone(kZoneId);
    zone.loadNavMesh                        = true;
    bahamut::map::ZoneRegistry zoneRegistry;
    static_cast<void>(zoneRegistry.AddZone(zone));
    auto                           calls = std::make_shared<PursuitNavmeshCalls>();
    bahamut::map::SeededMapRuntime runtime(
        zoneRegistry,
        std::make_unique<RecordingPursuitNavmeshLoader>(calls, false));
    runtime.SetAmbientMobSpawns({ MakeLeashTestSpawn(
        973U, kAmbientId, kZoneId, { 0.000, 0.000, 0.000, 0.000 }, 1U) });

    bahamut::map::MobState& target =
        runtime.Mobs().GetOrCreate(kTargetId);
    target.actorId = kTargetId;
    target.zoneId  = kZoneId;
    target.hp      = 100U;
    target.hpMax   = 100U;

    bahamut::map::MobState& content =
        runtime.Mobs().GetOrCreate(kContentId);
    content.actorId         = kContentId;
    content.zoneId          = kZoneId;
    content.position.x      = 60.000;
    content.owningSessionId = 1U;
    content.currentAIState  = bahamut::map::MobAIState::Engaged;
    content.enmity.AddEnmity(kTargetId, 100.0);
    static_cast<void>(runtime.TickMobAt(kContentId, 1000U));
    BAHAMUT_REQUIRE((content.currentAIState == bahamut::map::MobAIState::Engaged && content.enmity.Size() == 1U), "mob leash should exclude content-owned actors");

    bahamut::map::MobState& ambient =
        runtime.Mobs().GetOrCreate(kAmbientId);
    const std::uint64_t initialGeneration = ambient.registrationGeneration;
    ambient.position.x                    = 60.000;
    ambient.currentAIState                = bahamut::map::MobAIState::Engaged;
    ambient.enmity.AddEnmity(kTargetId, 100.0);
    const bahamut::map::MapMobTickResult noPath =
        runtime.TickMobAt(kAmbientId, 1000U);
    const bool removed = runtime.Mobs().Get(kAmbientId) == nullptr;
    runtime.TickMobs(1999U);
    const bool early = runtime.Mobs().Get(kAmbientId) != nullptr;
    runtime.TickMobs(2000U);
    const bahamut::map::MobState* respawned =
        runtime.Mobs().Get(kAmbientId);

    BAHAMUT_REQUIRE((removed && calls->path != 0U), "ambient return should despawn when navmesh supplies no path");
    BAHAMUT_REQUIRE(noPath.clientSends.empty(), "ambient no-path despawn should not return actor updates after removal");
    BAHAMUT_REQUIRE(!early, "ambient no-path respawn should honor its delay");
    BAHAMUT_REQUIRE((respawned != nullptr && respawned->registrationGeneration != initialGeneration), "ambient no-path respawn should use the normal fresh generation");
}

TEST_CASE("Mob roam uses path movement and waits after arrival", "[map][map-runtime-mob]")
{
    constexpr std::uint32_t      kZoneId   = 23001U;
    constexpr std::uint32_t      kActorId  = 0x23001078U;
    constexpr std::uint32_t      kTargetId = 0x23001079U;
    bahamut::map::ZoneDefinition zone      = MakeZone(kZoneId);
    zone.loadNavMesh                       = true;
    bahamut::map::ZoneRegistry zoneRegistry;
    static_cast<void>(zoneRegistry.AddZone(zone));
    auto                           calls = std::make_shared<PursuitNavmeshCalls>();
    bahamut::map::SeededMapRuntime runtime(
        zoneRegistry,
        std::make_unique<RecordingPursuitNavmeshLoader>(calls));

    bahamut::map::MobState& mob =
        runtime.Mobs().GetOrCreate(kActorId);
    mob.actorId       = kActorId;
    mob.zoneId        = kZoneId;
    mob.roamRadius    = 10.0;
    mob.movementSpeed = 0.1;

    static_cast<void>(runtime.TickMobAt(kActorId, 0U));
    const bahamut::map::MapMobTickResult selection =
        runtime.TickMobAt(kActorId, 15000U);
    const auto destination = mob.roamDestination;
    const bool selectedWithoutMove =
        destination.has_value() && std::abs(mob.position.x) < 0.001 &&
        std::abs(mob.position.z) < 0.001 && selection.clientSends.empty();

    const bahamut::map::MapMobTickResult movement =
        runtime.TickMobAt(kActorId, 15100U);
    const bool movedIncrementally =
        destination.has_value() &&
        (std::abs(mob.position.x) > 0.0001 ||
         std::abs(mob.position.z) > 0.0001) &&
        (std::abs(mob.position.x - destination->x) > 0.0001 ||
         std::abs(mob.position.z - destination->z) > 0.0001);

    mob.movementSpeed = 100.0;
    static_cast<void>(runtime.TickMobAt(kActorId, 16000U));
    const bool arrived = mob.currentAIState ==
                             bahamut::map::MobAIState::Idle &&
                         !mob.roamDestination.has_value();
    static_cast<void>(runtime.TickMobAt(kActorId, 16001U));
    const bool waited = mob.currentAIState ==
                            bahamut::map::MobAIState::Idle &&
                        !mob.roamDestination.has_value();

    bahamut::map::MobState& target =
        runtime.Mobs().GetOrCreate(kTargetId);
    target.actorId      = kTargetId;
    target.zoneId       = kZoneId;
    target.hp           = 100U;
    target.hpMax        = 100U;
    mob.currentAIState  = bahamut::map::MobAIState::Roam;
    mob.roamDestination = bahamut::map::CharacterPosition{ 2.000, 0.000, 0.000, 0.000 };
    mob.enmity.AddEnmity(kTargetId, 100.0);
    static_cast<void>(runtime.TickMobAt(kActorId, 16100U));
    const bool interrupted =
        mob.currentAIState == bahamut::map::MobAIState::Aggro &&
        !mob.roamDestination.has_value();

    BAHAMUT_REQUIRE(selectedWithoutMove, "roam selection should not move before elapsed tick time");
    BAHAMUT_REQUIRE(movedIncrementally, "roam should advance incrementally toward its retained destination");
    BAHAMUT_REQUIRE(HasActorOpcode(movement.clientSends, bahamut::protocol::MapServerOpcode::MoveActorToPosition, kActorId), "roam movement should emit MoveActorToPosition");
    BAHAMUT_REQUIRE(calls->path >= 2U, "roam should route movement through the zone navmesh");
    BAHAMUT_REQUIRE((arrived && waited), "roam should become idle and wait after reaching its destination");
    BAHAMUT_REQUIRE(interrupted, "aggro should clear a retained roam destination");
}

TEST_CASE("Mob roam with no path abandons until a later interval", "[map][map-runtime-mob]")
{
    constexpr std::uint32_t      kZoneId  = 23001U;
    constexpr std::uint32_t      kActorId = 0x2300107AU;
    bahamut::map::ZoneDefinition zone     = MakeZone(kZoneId);
    zone.loadNavMesh                      = true;
    bahamut::map::ZoneRegistry zoneRegistry;
    static_cast<void>(zoneRegistry.AddZone(zone));
    auto                           calls = std::make_shared<PursuitNavmeshCalls>();
    bahamut::map::SeededMapRuntime runtime(
        zoneRegistry,
        std::make_unique<RecordingPursuitNavmeshLoader>(calls, false));

    bahamut::map::MobState& mob =
        runtime.Mobs().GetOrCreate(kActorId);
    mob.actorId    = kActorId;
    mob.zoneId     = kZoneId;
    mob.roamRadius = 10.0;

    static_cast<void>(runtime.TickMobAt(kActorId, 0U));
    const std::size_t firstAttempts = calls->path;
    // A no-path waits a roam delay of 15 to 35 s before the next attempt.
    static_cast<void>(runtime.TickMobAt(kActorId, 14000U));
    const bool heldSameInterval = calls->path == firstAttempts;
    static_cast<void>(runtime.TickMobAt(kActorId, 51000U));
    const bool retriedLater = calls->path == firstAttempts + 1U;
    const bool retained     = runtime.Mobs().Get(kActorId) != nullptr;

    BAHAMUT_REQUIRE((firstAttempts == 1U && heldSameInterval), "roam no-path should abandon its target for the current interval");
    BAHAMUT_REQUIRE(retriedLater, "roam no-path should retry after a later interval opens");
    BAHAMUT_REQUIRE(retained, "roam no-path should not despawn the mob");
}

TEST_CASE("Ambient mob respawns after corpse removal", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    {
        INFO("ambient respawn test login should process");
        PrimeLoggedInRuntime(runtime);
    }

    const bahamut::map::MapSession* session   = runtime.Sessions().GetSession(0x100);
    const auto                      templates = bahamut::test::ProductionActorSpawnDefinitions(166);
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "ambient respawn test should resolve its player");
    BAHAMUT_REQUIRE(!templates.empty(), "ambient respawn test should resolve a template");

    constexpr std::uint32_t kZoneId = 23001;
    constexpr std::uint32_t kBnpcId = 901;
    constexpr std::uint32_t kActorNumber =
        bahamut::map::kAmbientMobActorNumberBase + 31;
    const std::uint32_t kActorId = bahamut::map::MakeNpcActorId(kZoneId, kActorNumber);

    bahamut::map::AmbientMobSpawn spawn;
    spawn.bnpcId                 = kBnpcId;
    spawn.spawn                  = templates[0];
    spawn.spawn.actorId          = kActorId;
    spawn.spawn.actorNumber      = kActorNumber;
    spawn.spawn.zoneId           = kZoneId;
    spawn.spawn.position         = session->character->position;
    spawn.spawn.battleKind       = bahamut::map::ScriptActorBattleKind::HostileBattleNpc;
    spawn.poolOverrides          = { 50, 4, 4, 4, 4, 4, 4, 4 };
    spawn.combatDelayMs          = 4200U;
    spawn.combatDamageMultiplier = 0.5;
    spawn.respawnTimeSeconds     = 60;

    runtime.SetAmbientMobSpawns({ spawn });
    const auto                    initialSends = runtime.ProcessDrainPendingSends(0x100);
    const bahamut::map::MobState* initial      = runtime.Mobs().Get(kActorId);
    BAHAMUT_REQUIRE((initial != nullptr && initial->roamRadius == bahamut::map::kDefaultAmbientMobRoamRadius), "ambient respawn should apply the runtime roam radius");
    BAHAMUT_REQUIRE(HasActorOpcode(initialSends.clientSends, bahamut::protocol::MapServerOpcode::AddActor, kActorId), "ambient respawn test should stream the initial actor");
    runtime.Mobs().GetOrCreate(kActorId).tp = 420U;
    runtime.Mobs().GetOrCreate(kActorId).scriptDamageBase.emplace(0.5);
    runtime.Mobs().GetOrCreate(kActorId).combatDamageMultiplier = 0.25;
    const std::uint64_t initialGeneration                       = initial->registrationGeneration;

    const bahamut::map::MapMobDamageResult damage =
        runtime.DamageMob(kActorId, 0x999, 100);
    BAHAMUT_REQUIRE(damage.Succeeded(), "ambient respawn test should kill the mob");

    static_cast<void>(runtime.TickMobAt(kActorId, 1000));
    const bahamut::map::MapMobTickResult corpseRemoval =
        runtime.TickMobAt(kActorId, 20000);
    BAHAMUT_REQUIRE(runtime.Mobs().Get(kActorId) == nullptr, "ambient respawn should remove the corpse before timing respawn");
    BAHAMUT_REQUIRE(CountOpcode(corpseRemoval.clientSends, bahamut::protocol::MapServerOpcode::RemoveActor) != 0U, "ambient corpse removal should emit RemoveActor");

    runtime.TickMobs(79000);
    const bool early = runtime.Mobs().Get(kActorId) != nullptr;
    runtime.TickMobs(80000);
    const bahamut::map::MobState* respawned    = runtime.Mobs().Get(kActorId);
    const auto                    respawnSends = runtime.ProcessDrainPendingSends(0x100);

    BAHAMUT_REQUIRE(!early, "ambient respawn should wait for the full 60 second delay");
    BAHAMUT_REQUIRE((respawned != nullptr && respawned->registrationGeneration != initialGeneration), "ambient respawn should allocate a fresh registry generation");
    BAHAMUT_REQUIRE((respawned->combatDelayMs == 4200U && respawned->combatDamageMultiplier == 0.5 && !respawned->scriptDamageBase.has_value() && respawned->tp == 0U && respawned->roamRadius == bahamut::map::kDefaultAmbientMobRoamRadius), "ambient respawn should retain base delay and roam radius while resetting transient TP");
    BAHAMUT_REQUIRE(HasActorOpcode(respawnSends.clientSends, bahamut::protocol::MapServerOpcode::AddActor, kActorId), "ambient respawn should stream a fresh actor bundle");

    spawn.respawnTimeSeconds = 0;
    runtime.SetAmbientMobSpawns({ spawn });
    const auto reloadSends = runtime.ProcessDrainPendingSends(0x100);
    BAHAMUT_REQUIRE(HasActorOpcode(reloadSends.clientSends, bahamut::protocol::MapServerOpcode::RemoveActor, kActorId), "ambient definition reload should remove the previous actor");
    static_cast<void>(runtime.DamageMob(kActorId, 0x999, 100));
    static_cast<void>(runtime.TickMobAt(kActorId, 2000));
    static_cast<void>(runtime.TickMobAt(kActorId, 12000));
    runtime.TickMobs(1000000);

    BAHAMUT_REQUIRE(runtime.Mobs().Get(kActorId) == nullptr, "zero respawn time should disable automatic respawn after corpse removal");
}

TEST_CASE("Ambient mob condition end waits for disengagement", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    {
        INFO("ambient condition test login should process");
        PrimeLoggedInRuntime(runtime);
    }

    const bahamut::map::MapSession* session   = runtime.Sessions().GetSession(0x100);
    const auto                      templates = bahamut::test::ProductionActorSpawnDefinitions(166);
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "ambient condition test should resolve its player");
    BAHAMUT_REQUIRE(!templates.empty(), "ambient condition test should resolve a template");
    bahamut::map::MapSession* mutableSession = runtime.Sessions().GetSession(0x100);
    mutableSession->zoneInComplete           = true;

    constexpr std::uint32_t kZoneId = 23001;
    constexpr std::uint32_t kBnpcId = 902;
    constexpr std::uint32_t kActorNumber =
        bahamut::map::kAmbientMobActorNumberBase + 32;
    const std::uint32_t kActorId = bahamut::map::MakeNpcActorId(kZoneId, kActorNumber);

    static_cast<void>(runtime.SetWeatherZoneWide(0x100, 8018));
    bahamut::map::AmbientMobSpawn spawn;
    spawn.bnpcId            = kBnpcId;
    spawn.spawn             = templates[0];
    spawn.spawn.actorId     = kActorId;
    spawn.spawn.actorNumber = kActorNumber;
    spawn.spawn.zoneId      = kZoneId;
    spawn.spawn.position    = session->character->position;
    spawn.spawn.battleKind  = bahamut::map::ScriptActorBattleKind::HostileBattleNpc;
    spawn.poolOverrides     = { 50, 4, 4, 4, 4, 4, 4, 4 };
    spawn.spawnWeather      = 8017;
    runtime.SetAmbientMobSpawns({ spawn });
    BAHAMUT_REQUIRE(runtime.Mobs().Get(kActorId) == nullptr, "ambient startup should wait for its required weather");

    static_cast<void>(runtime.SetWeatherZoneWide(0x100, 8017));
    static_cast<void>(runtime.ProcessDrainPendingSends(0x100));
    BAHAMUT_REQUIRE(runtime.Mobs().Get(kActorId) != nullptr, "ambient condition match should spawn the waiting mob");

    runtime.Mobs().GetOrCreate(kActorId).currentAIState =
        bahamut::map::MobAIState::Engaged;
    static_cast<void>(runtime.SetWeatherZoneWide(0x100, 8018));
    const bool heldDuringCombat = runtime.Mobs().Get(kActorId) != nullptr;
    static_cast<void>(runtime.SetWeatherZoneWide(0x100, 8017));
    const bool latchSurvivesRestore = runtime.Mobs().Get(kActorId) != nullptr;

    runtime.Mobs().GetOrCreate(kActorId).currentAIState =
        bahamut::map::MobAIState::Idle;
    runtime.TickMobs(2000);
    const auto disengagedSends = runtime.ProcessDrainPendingSends(0x100);

    BAHAMUT_REQUIRE(heldDuringCombat, "condition loss should retain an engaged ambient mob");
    BAHAMUT_REQUIRE(latchSurvivesRestore, "condition-end despawn should remain latched after weather restores");
    BAHAMUT_REQUIRE(runtime.Mobs().Get(kActorId) == nullptr, "condition-end despawn should run after disengagement");
    BAHAMUT_REQUIRE(HasActorOpcode(disengagedSends.clientSends, bahamut::protocol::MapServerOpcode::RemoveActor, kActorId), "condition-end despawn should stream RemoveActor after disengagement");
}

TEST_CASE("Imported ambient condition loss keeps live actor", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    {
        INFO("imported ambient condition login should process");
        PrimeLoggedInRuntime(runtime);
    }
    constexpr std::uint32_t kZoneId = 23001U;
    const std::uint32_t     actorId = bahamut::map::MakeNpcActorId(
        kZoneId, bahamut::map::kAmbientMobActorNumberBase + 53U);
    bahamut::map::AmbientMobSpawn spawn = MakeLeashTestSpawn(
        953U, actorId, kZoneId, { 0.000, 0.000, 0.000, 0.000 });
    spawn.spawnWeather           = 8017U;
    spawn.despawnOnConditionLoss = false;
    static_cast<void>(runtime.SetWeatherZoneWide(0x100, 8017U));
    runtime.SetAmbientMobSpawns({ spawn });
    BAHAMUT_REQUIRE(runtime.Mobs().Get(actorId) != nullptr, "imported ambient condition should allow initial spawn");
    static_cast<void>(runtime.SetWeatherZoneWide(0x100, 8018U));
    runtime.TickMobs(2000U);
    BAHAMUT_REQUIRE(runtime.Mobs().Get(actorId) != nullptr, "condition loss policy should keep the live actor");
}

TEST_CASE("Ambient manual spawn survives condition loss until death", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    constexpr std::uint32_t kZoneId = 23001;
    constexpr std::uint32_t kBnpcId = 903;
    constexpr std::uint32_t kActorNumber =
        bahamut::map::kAmbientMobActorNumberBase + 33;
    const std::uint32_t kActorId = bahamut::map::MakeNpcActorId(kZoneId, kActorNumber);
    luaRuntime.runtimeActions    = {
        bahamut::map::MapLuaRuntimeAction{
            .kind        = bahamut::map::MapLuaRuntimeActionKind::WorldManagerSpawnAmbientMob,
            .battleNpcId = kBnpcId }
    };

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);
    const auto                     templates = bahamut::test::ProductionActorSpawnDefinitions(166);
    BAHAMUT_REQUIRE(!templates.empty(), "ambient manual spawn test should resolve a template");

    bahamut::map::AmbientMobSpawn spawn;
    spawn.bnpcId             = kBnpcId;
    spawn.spawn              = templates[0];
    spawn.spawn.actorId      = kActorId;
    spawn.spawn.actorNumber  = kActorNumber;
    spawn.spawn.zoneId       = kZoneId;
    spawn.spawn.battleKind   = bahamut::map::ScriptActorBattleKind::HostileBattleNpc;
    spawn.poolOverrides      = { 50, 4, 4, 4, 4, 4, 4, 4 };
    spawn.respawnTimeSeconds = 1;
    spawn.spawnWeather       = 65535;
    runtime.SetAmbientMobSpawns({ spawn });

    {
        INFO("ambient manual spawn test login should process");
        PrimeLoggedInRuntime(runtime);
    }
    BAHAMUT_REQUIRE(runtime.Mobs().Get(kActorId) != nullptr, "explicit ambient spawn should ignore the active condition");

    static_cast<void>(runtime.SetWeatherZoneWide(0x100, 8017));
    runtime.TickMobs(1000);
    BAHAMUT_REQUIRE(runtime.Mobs().Get(kActorId) != nullptr, "explicit ambient spawn should survive condition loss");

    static_cast<void>(runtime.DamageMob(kActorId, 0x999, 100));
    static_cast<void>(runtime.TickMobAt(kActorId, 1000));
    static_cast<void>(runtime.TickMobAt(kActorId, 20000));
    runtime.TickMobs(21000);

    BAHAMUT_REQUIRE(runtime.Mobs().Get(kActorId) == nullptr, "automatic respawn after manual spawn death should honor conditions");
}

TEST_CASE("Ambient death removal reaches seamless partner", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry({ 23001, 24002 });
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    bahamut::map::SeamlessBoundary boundary;
    boundary.id       = 14;
    boundary.regionId = 101;
    boundary.zoneId1  = 23001;
    boundary.zoneId2  = 24002;
    boundary.zone1Box = { 0.000, 0.000, 10.000, 10.000 };
    boundary.zone2Box = { 20.000, 20.000, 30.000, 30.000 };
    boundary.mergeBox = { 10.000, 10.000, 20.000, 20.000 };
    bahamut::map::SeamlessBoundaryRegistry seamlessRegistry =
        MakeSeamlessBoundaryRegistry({ boundary });
    runtime.Movement().SetSeamlessBoundaryRegistry(seamlessRegistry);

    const auto templates = bahamut::test::ProductionActorSpawnDefinitions(166);
    BAHAMUT_REQUIRE(!templates.empty(), "seamless ambient removal test should resolve a template");

    constexpr std::uint32_t kZoneId = 23001;
    constexpr std::uint32_t kBnpcId = 904;
    constexpr std::uint32_t kActorNumber =
        bahamut::map::kAmbientMobActorNumberBase + 34;
    const std::uint32_t kActorId = bahamut::map::MakeNpcActorId(kZoneId, kActorNumber);

    bahamut::map::AmbientMobSpawn spawn;
    spawn.bnpcId            = kBnpcId;
    spawn.spawn             = templates[0];
    spawn.spawn.actorId     = kActorId;
    spawn.spawn.actorNumber = kActorNumber;
    spawn.spawn.zoneId      = kZoneId;
    spawn.spawn.position    = { 25.000, 5.000, 25.000, 0.000 };
    spawn.spawn.battleKind  = bahamut::map::ScriptActorBattleKind::HostileBattleNpc;
    spawn.poolOverrides     = { 50, 4, 4, 4, 4, 4, 4, 4 };
    runtime.SetAmbientMobSpawns({ spawn });

    {
        INFO("seamless ambient removal login should process");
        PrimeLoggedInRuntime(runtime);
    }

    const auto position = BuildPositionUpdatePacket(
        0x100,
        25.0F,
        5.0F,
        25.0F,
        1.5F,
        2);
    BAHAMUT_REQUIRE(position.has_value(), "seamless ambient removal position should build");
    const auto bytes = MakeStream({ *position });
    BAHAMUT_REQUIRE(bytes.has_value(), "seamless ambient removal stream should build");

    const bahamut::map::MapRuntimeResult crossing =
        runtime.ProcessClientPacketStream(*bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(crossing.Succeeded(), "seamless ambient removal crossing should process");
    BAHAMUT_REQUIRE((session != nullptr && session->zoneId == 24002), "seamless ambient removal should move the session to its partner zone");
    BAHAMUT_REQUIRE((session != nullptr && std::find(session->streamedActorIds.begin(), session->streamedActorIds.end(), kActorId) != session->streamedActorIds.end()), "seamless ambient removal should retain the partner-streamed actor");

    static_cast<void>(runtime.DamageMob(kActorId, 0x999, 100));
    runtime.TickMobs(1000);
    runtime.TickMobs(20000);
    const auto removal = runtime.ProcessDrainPendingSends(0x100);

    BAHAMUT_REQUIRE(HasActorOpcode(removal.clientSends, bahamut::protocol::MapServerOpcode::RemoveActor, kActorId), "ambient death should remove an actor streamed from a partner zone");
}

static bool IsStreamedFor(
    const bahamut::map::MapRuntime& runtime,
    std::uint32_t                   sessionId,
    std::uint32_t                   actorId)
{
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(sessionId);
    return session != nullptr &&
           std::find(session->streamedActorIds.begin(), session->streamedActorIds.end(), actorId) !=
               session->streamedActorIds.end();
}

static std::optional<bahamut::map::MapRuntimeResult> MovePlayerTo(
    bahamut::map::MapRuntime& runtime,
    float                     x,
    std::uint32_t             sessionId = 0x100U)
{
    const auto position = BuildPositionUpdatePacket(sessionId, x, 0.0F, 0.0F, 1.5F, 2);
    if (!position.has_value())
    {
        return std::nullopt;
    }
    bahamut::map::MapRuntimeResult result = ProcessClientPacket(runtime, *position);
    if (!result.Succeeded())
    {
        return std::nullopt;
    }
    return result;
}

TEST_CASE("Ambient mob stream range follows live position", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    constexpr std::uint32_t kZoneId = 23001U;
    const std::uint32_t     kMob    = bahamut::map::MakeNpcActorId(
        kZoneId, bahamut::map::kAmbientMobActorNumberBase + 40U);
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry({ kZoneId });
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    runtime.SetAmbientMobSpawns({ MakeLeashTestSpawn(
        990U, kMob, kZoneId, { 30.000, 0.000, 0.000, 0.000 }) });
    {
        INFO("live-pose stream login should process");
        PrimeLoggedInRuntime(runtime);
    }
    BAHAMUT_REQUIRE(IsStreamedFor(runtime, 0x100, kMob), "live-pose stream should deliver the mob at zone-in");

    // Spawn point 70y away, live pose 10y away.
    runtime.Mobs().GetOrCreate(kMob).position = { -30.000, 0.000, 0.000, 0.000 };

    const auto kept = MovePlayerTo(runtime, -40.0F);
    BAHAMUT_REQUIRE((kept.has_value() && !HasActorOpcode(kept->clientSends, bahamut::protocol::MapServerOpcode::RemoveActor, kMob)), "a mob that walked toward the player should be kept by its live pose");
    BAHAMUT_REQUIRE(IsStreamedFor(runtime, 0x100, kMob), "a kept mob should stay delivered");

    // Spawn point 30y away, live pose 70y away.
    runtime.Mobs().GetOrCreate(kMob).position = { -70.000, 0.000, 0.000, 0.000 };

    const auto removed = MovePlayerTo(runtime, 0.0F);
    BAHAMUT_REQUIRE((removed.has_value() && HasActorOpcode(removed->clientSends, bahamut::protocol::MapServerOpcode::RemoveActor, kMob)), "a mob whose live pose left the removal radius should be removed");
    BAHAMUT_REQUIRE(!IsStreamedFor(runtime, 0x100, kMob), "a removed mob should leave the delivered record");

    const auto held = MovePlayerTo(runtime, 0.5F);
    BAHAMUT_REQUIRE((held.has_value() && !HasActorOpcode(held->clientSends, bahamut::protocol::MapServerOpcode::AddActor, kMob)), "a mob near its spawn point but far by live pose should not be re-streamed");

    runtime.Mobs().GetOrCreate(kMob).position = { 20.000, 0.000, 0.000, 0.000 };

    const auto restream = MovePlayerTo(runtime, 0.0F);
    BAHAMUT_REQUIRE((restream.has_value() && HasActorOpcode(restream->clientSends, bahamut::protocol::MapServerOpcode::AddActor, kMob)), "a mob whose live pose returned within the spawn radius should be re-streamed");
    const auto spawnPosition = std::find_if(
        restream->clientSends.begin(),
        restream->clientSends.end(),
        [kMob](const bahamut::protocol::SubPacket& packet)
        {
            return packet.header.sourceId == kMob &&
                   HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorPosition);
        });
    const std::optional<float> spawnX =
        spawnPosition != restream->clientSends.end() ? ReadFloat32At(spawnPosition->payload, 0x08)
                                                     : std::nullopt;
    BAHAMUT_REQUIRE((spawnX.has_value() && std::abs(*spawnX - 20.0F) < 1e-4F), "a re-streamed mob should spawn at its live pose");

    runtime.Mobs().GetOrCreate(kMob).currentAIState = bahamut::map::MobAIState::Dead;
    runtime.Mobs().GetOrCreate(kMob).position       = { -70.000, 0.000, 0.000, 0.000 };
    static_cast<void>(MovePlayerTo(runtime, 0.5F));
    runtime.Mobs().GetOrCreate(kMob).position = { 20.000, 0.000, 0.000, 0.000 };

    const auto corpse = MovePlayerTo(runtime, 0.0F);
    BAHAMUT_REQUIRE((!IsStreamedFor(runtime, 0x100, kMob) && corpse.has_value() && !HasActorOpcode(corpse->clientSends, bahamut::protocol::MapServerOpcode::AddActor, kMob)), "a KO mob should not be re-streamed");
}

TEST_CASE("Ambient KO mob not spawned at zone in", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    constexpr std::uint32_t kZoneId = 23001U;
    const std::uint32_t     kMob    = bahamut::map::MakeNpcActorId(
        kZoneId, bahamut::map::kAmbientMobActorNumberBase + 41U);
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry({ kZoneId });
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    runtime.SetAmbientMobSpawns({ MakeLeashTestSpawn(
        991U, kMob, kZoneId, { 10.000, 0.000, 0.000, 0.000 }) });
    BAHAMUT_REQUIRE(runtime.Mobs().Get(kMob) != nullptr, "KO replay mob should spawn before login");
    runtime.Mobs().GetOrCreate(kMob).currentAIState = bahamut::map::MobAIState::Dead;
    runtime.Mobs().GetOrCreate(kMob).hp             = 0U;

    {
        INFO("KO replay login should process");
        PrimeLoggedInRuntime(runtime);
    }
    BAHAMUT_REQUIRE(!IsStreamedFor(runtime, 0x100, kMob), "a zone-in spawn should not resurrect a KO ambient mob");
}

TEST_CASE("Ambient corpse removal reaches streamed session beyond AOI", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    constexpr std::uint32_t kZoneId = 23001U;
    const std::uint32_t     kMob    = bahamut::map::MakeNpcActorId(
        kZoneId, bahamut::map::kAmbientMobActorNumberBase + 42U);
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry({ kZoneId });
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    runtime.SetAmbientMobSpawns({ MakeLeashTestSpawn(
        992U, kMob, kZoneId, { 30.000, 0.000, 0.000, 0.000 }) });
    {
        INFO("corpse leak login should process");
        PrimeLoggedInRuntime(runtime);
    }
    BAHAMUT_REQUIRE(IsStreamedFor(runtime, 0x100, kMob), "corpse leak mob should be delivered at zone-in");
    runtime.Sessions().GetSession(0x100)->zoneInComplete = true;
    static_cast<void>(runtime.ProcessDrainPendingSends(0x100));

    // Inside the removal radius, outside the area of interest.
    runtime.Mobs().GetOrCreate(kMob).position = { 55.000, 0.000, 0.000, 0.000 };
    static_cast<void>(runtime.DamageMob(kMob, 0x999, 1000));
    runtime.TickMobs(1000);
    runtime.TickMobs(20000);
    const auto removal = runtime.ProcessDrainPendingSends(0x100);

    BAHAMUT_REQUIRE(runtime.Mobs().Get(kMob) == nullptr, "corpse leak mob should despawn");
    BAHAMUT_REQUIRE(HasActorOpcode(removal.clientSends, bahamut::protocol::MapServerOpcode::RemoveActor, kMob), "corpse removal should reach a same-zone session that streamed it beyond the area of interest");
    BAHAMUT_REQUIRE(CountOpcode(removal.clientSends, bahamut::protocol::MapServerOpcode::RemoveActor) == 1U, "corpse removal should reach that session once");
}

TEST_CASE("Ambient condition despawn reaches streamed session beyond AOI", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    constexpr std::uint32_t kZoneId = 23001U;
    const std::uint32_t     kMob    = bahamut::map::MakeNpcActorId(
        kZoneId, bahamut::map::kAmbientMobActorNumberBase + 43U);
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry({ kZoneId });
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    {
        INFO("condition leak login should process");
        PrimeLoggedInRuntime(runtime);
    }
    runtime.Sessions().GetSession(0x100)->zoneInComplete = true;
    static_cast<void>(runtime.SetWeatherZoneWide(0x100, 8017U));
    bahamut::map::AmbientMobSpawn spawn = MakeLeashTestSpawn(
        993U, kMob, kZoneId, { 30.000, 0.000, 0.000, 0.000 });
    spawn.spawnWeather = 8017U;
    runtime.SetAmbientMobSpawns({ spawn });
    static_cast<void>(runtime.ProcessDrainPendingSends(0x100));
    BAHAMUT_REQUIRE((runtime.Mobs().Get(kMob) != nullptr && IsStreamedFor(runtime, 0x100, kMob)), "condition leak mob should spawn and stream");

    runtime.Mobs().GetOrCreate(kMob).position = { 55.000, 0.000, 0.000, 0.000 };
    static_cast<void>(runtime.SetWeatherZoneWide(0x100, 8018U));
    runtime.TickMobs(2000U);
    const auto removal = runtime.ProcessDrainPendingSends(0x100);

    BAHAMUT_REQUIRE(runtime.Mobs().Get(kMob) == nullptr, "condition leak mob should despawn");
    BAHAMUT_REQUIRE(HasActorOpcode(removal.clientSends, bahamut::protocol::MapServerOpcode::RemoveActor, kMob), "condition despawn should reach a same-zone session that streamed it beyond the area of interest");
    BAHAMUT_REQUIRE(CountOpcode(removal.clientSends, bahamut::protocol::MapServerOpcode::RemoveActor) == 1U, "condition despawn should reach that session once");
}

TEST_CASE("Ambient corpse removal reaches streamed session in AOI once", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    constexpr std::uint32_t kZoneId = 23001U;
    const std::uint32_t     kMob    = bahamut::map::MakeNpcActorId(
        kZoneId, bahamut::map::kAmbientMobActorNumberBase + 44U);
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry({ kZoneId });
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    runtime.SetAmbientMobSpawns({ MakeLeashTestSpawn(
        994U, kMob, kZoneId, { 30.000, 0.000, 0.000, 0.000 }) });
    {
        INFO("in-AOI corpse login should process");
        PrimeLoggedInRuntime(runtime);
    }
    BAHAMUT_REQUIRE(IsStreamedFor(runtime, 0x100, kMob), "in-AOI corpse mob should be delivered at zone-in");
    runtime.Sessions().GetSession(0x100)->zoneInComplete = true;
    static_cast<void>(runtime.ProcessDrainPendingSends(0x100));

    static_cast<void>(runtime.DamageMob(kMob, 0x999, 1000));
    runtime.TickMobs(1000);
    runtime.TickMobs(20000);
    const auto removal = runtime.ProcessDrainPendingSends(0x100);

    BAHAMUT_REQUIRE(runtime.Mobs().Get(kMob) == nullptr, "in-AOI corpse mob should despawn");
    BAHAMUT_REQUIRE((CountOpcode(removal.clientSends, bahamut::protocol::MapServerOpcode::RemoveActor) == 1U && HasActorOpcode(removal.clientSends, bahamut::protocol::MapServerOpcode::RemoveActor, kMob)), "corpse removal should reach a streamed session inside the area of interest exactly once");
}

TEST_CASE("Ambient condition despawn reaches streamed session in AOI once", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    constexpr std::uint32_t kZoneId = 23001U;
    const std::uint32_t     kMob    = bahamut::map::MakeNpcActorId(
        kZoneId, bahamut::map::kAmbientMobActorNumberBase + 45U);
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry({ kZoneId });
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    {
        INFO("in-AOI condition login should process");
        PrimeLoggedInRuntime(runtime);
    }
    runtime.Sessions().GetSession(0x100)->zoneInComplete = true;
    static_cast<void>(runtime.SetWeatherZoneWide(0x100, 8017U));
    bahamut::map::AmbientMobSpawn spawn = MakeLeashTestSpawn(
        995U, kMob, kZoneId, { 30.000, 0.000, 0.000, 0.000 });
    spawn.spawnWeather = 8017U;
    runtime.SetAmbientMobSpawns({ spawn });
    static_cast<void>(runtime.ProcessDrainPendingSends(0x100));
    BAHAMUT_REQUIRE((runtime.Mobs().Get(kMob) != nullptr && IsStreamedFor(runtime, 0x100, kMob)), "in-AOI condition mob should spawn and stream");

    static_cast<void>(runtime.SetWeatherZoneWide(0x100, 8018U));
    runtime.TickMobs(2000U);
    const auto removal = runtime.ProcessDrainPendingSends(0x100);

    BAHAMUT_REQUIRE(runtime.Mobs().Get(kMob) == nullptr, "in-AOI condition mob should despawn");
    BAHAMUT_REQUIRE((CountOpcode(removal.clientSends, bahamut::protocol::MapServerOpcode::RemoveActor) == 1U && HasActorOpcode(removal.clientSends, bahamut::protocol::MapServerOpcode::RemoveActor, kMob)), "condition despawn should reach a streamed session inside the area of interest exactly once");
}

TEST_CASE("Stream prune spares engaged ambient mob", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    constexpr std::uint32_t kZoneId = 23001U;
    const std::uint32_t     kMob    = bahamut::map::MakeNpcActorId(
        kZoneId, bahamut::map::kAmbientMobActorNumberBase + 46U);
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry({ kZoneId });
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    runtime.SetAmbientMobSpawns({ MakeLeashTestSpawn(
        996U, kMob, kZoneId, { 30.000, 0.000, 0.000, 0.000 }) });
    {
        INFO("engaged prune login should process");
        PrimeLoggedInRuntime(runtime);
    }
    BAHAMUT_REQUIRE(IsStreamedFor(runtime, 0x100, kMob), "engaged prune mob should be delivered at zone-in");

    // Live pose 70y away, past the removal radius.
    runtime.Mobs().GetOrCreate(kMob).position       = { 70.000, 0.000, 0.000, 0.000 };
    runtime.Mobs().GetOrCreate(kMob).currentAIState = bahamut::map::MobAIState::Engaged;

    const auto engaged = MovePlayerTo(runtime, 0.0F);
    BAHAMUT_REQUIRE((engaged.has_value() && !HasActorOpcode(engaged->clientSends, bahamut::protocol::MapServerOpcode::RemoveActor, kMob)), "an engaged mob past the removal radius should not be removed");
    BAHAMUT_REQUIRE(IsStreamedFor(runtime, 0x100, kMob), "an engaged mob should stay delivered");
}

TEST_CASE("Lethal damage kills the mob and fires the quest kill hook for the active quest", "[map][map-runtime-mob]")
{
    bahamut::map::CharacterCore character = MakeCharacter();
    character.scenarioQuests.push_back({ 0, 110656, "{}", 1, 0 });

    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(std::move(character));
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime          luaRuntime;

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    BAHAMUT_REQUIRE(login.has_value(), "DamageMob kill-hook setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "DamageMob kill-hook stream should build");

    bahamut::map::MapRuntimeResult loginResult = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    BAHAMUT_REQUIRE(loginResult.Succeeded(), "DamageMob kill-hook login should process");

    constexpr std::uint32_t kMobActorId        = 0x500;
    constexpr std::uint32_t kPopotoOptoClassId = 2100509;
    bahamut::map::MobState& mob                = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                                = kMobActorId;
    mob.classId                                = kPopotoOptoClassId;
    mob.hpMax                                  = 50;
    mob.hp                                     = 50;

    bahamut::map::MapMobDamageResult damageResult =
        runtime.DamageMob(kMobActorId, 0x100, 100);

    const bahamut::map::MobState* deadMob = runtime.Mobs().Get(kMobActorId);

    BAHAMUT_REQUIRE(damageResult.Succeeded(), "DamageMob on existing mob should succeed");
    BAHAMUT_REQUIRE((deadMob != nullptr && deadMob->currentAIState == bahamut::map::MobAIState::Dead), "DamageMob lethal damage should transition mob to Dead");
    BAHAMUT_REQUIRE(luaRuntime.questKillHookCalls.size() == 1, "DamageMob death should dispatch onKillBNpc per active quest");
    BAHAMUT_REQUIRE(luaRuntime.questKillHookCalls[0].questId == 110656, "DamageMob kill hook should forward active quest id");
    BAHAMUT_REQUIRE(luaRuntime.questKillHookCalls[0].bnpcClassId == kPopotoOptoClassId, "DamageMob kill hook should forward mob class id");
    BAHAMUT_REQUIRE(luaRuntime.questKillHookCalls[0].sessionId == 0x100, "DamageMob kill hook should resolve killer session by character id");
}

TEST_CASE("Passive sight detection targets player once", "[map][map-runtime-mob]")
{
    bahamut::map::CharacterCore detectionCharacter = MakeCharacter();
    detectionCharacter.parameters.hp               = 100;
    detectionCharacter.parameters.hpMax            = 100;
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(std::move(detectionCharacter));
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    {
        INFO("passive detection test login should process");
        PrimeLoggedInRuntime(runtime);
    }

    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "passive detection test should resolve the player");

    constexpr std::uint32_t kMobActorId = 0x5A0;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.zoneId                          = session->zoneId;
    mob.position                        = session->character->position;
    mob.hp                              = 100;
    mob.hpMax                           = 100;
    mob.isHostile                       = true;
    mob.level                           = session->character->parameters.mainSkillLevel;
    mob.behaviorFlags                   = bahamut::map::MobBehaviorFlags::Aggressive;

    const bahamut::map::MapMobTickResult firstTick =
        runtime.TickMobAt(kMobActorId, 1000);
    const bahamut::map::MobState*      afterFirst = runtime.Mobs().Get(kMobActorId);
    const std::optional<std::uint32_t> firstTarget =
        afterFirst == nullptr ? std::nullopt : afterFirst->enmity.TopTarget();
    const std::optional<double> firstEnmity =
        afterFirst == nullptr || !firstTarget.has_value()
            ? std::nullopt
            : afterFirst->enmity.EnmityForEntity(*firstTarget);

    const bahamut::map::MapMobTickResult secondTick =
        runtime.TickMobAt(kMobActorId, 1500);
    const bahamut::map::MobState* afterSecond = runtime.Mobs().Get(kMobActorId);
    const std::optional<double>   secondEnmity =
        afterSecond == nullptr || !firstTarget.has_value()
            ? std::nullopt
            : afterSecond->enmity.EnmityForEntity(*firstTarget);
    const bahamut::map::MapMobTickResult thirdTick =
        runtime.TickMobAt(kMobActorId, 3000);
    const bahamut::map::MobState* afterThird = runtime.Mobs().Get(kMobActorId);
    const std::optional<double>   thirdEnmity =
        afterThird == nullptr || !firstTarget.has_value()
            ? std::nullopt
            : afterThird->enmity.EnmityForEntity(*firstTarget);

    BAHAMUT_REQUIRE((firstTick.Succeeded() && secondTick.Succeeded() && thirdTick.Succeeded()), "passive detection ticks should succeed");
    BAHAMUT_REQUIRE((firstTarget.has_value() && *firstTarget == session->character->id), "passive sight should seed the logged-in player");
    BAHAMUT_REQUIRE((firstEnmity.has_value() && *firstEnmity == 1.0), "passive sight should add exactly 1 enmity");
    BAHAMUT_REQUIRE((afterSecond != nullptr && afterSecond->enmity.Size() == 1U && afterSecond->enmity.TopTarget() == firstTarget && secondEnmity == firstEnmity && afterThird != nullptr && afterThird->enmity.Size() == 1U && afterThird->enmity.TopTarget() == firstTarget && thirdEnmity == firstEnmity), "passive sight enmity should persist without reseeding or time decay");
}

TEST_CASE("Passive sight detection excludes content owned mob", "[map][map-runtime-mob]")
{
    bahamut::map::CharacterCore detectionCharacter = MakeCharacter();
    detectionCharacter.parameters.hp               = 100;
    detectionCharacter.parameters.hpMax            = 100;
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(std::move(detectionCharacter));
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    {
        INFO("content exclusion detection test login should process");
        PrimeLoggedInRuntime(runtime);
    }

    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "content exclusion detection test should resolve the player");

    constexpr std::uint32_t kMobActorId = 0x5A1;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.zoneId                          = session->zoneId;
    mob.position                        = session->character->position;
    mob.hp                              = 100;
    mob.hpMax                           = 100;
    mob.isHostile                       = true;
    mob.owningSessionId                 = session->sessionId;
    mob.owningContentAreaId             = 1U;
    mob.behaviorFlags                   = bahamut::map::MobBehaviorFlags::Aggressive |
                                          bahamut::map::MobBehaviorFlags::Sight;

    static_cast<void>(runtime.TickMobAt(kMobActorId, 1000));
    const bahamut::map::MobState* afterTick = runtime.Mobs().Get(kMobActorId);
    BAHAMUT_REQUIRE((afterTick != nullptr && afterTick->currentAIState == bahamut::map::MobAIState::Idle), "content-owned mobs should remain idle for ambient detection");
    BAHAMUT_REQUIRE(afterTick->enmity.Size() == 0U, "content-owned mobs should not seed ambient passive enmity");
}

TEST_CASE("Ambient mob kill awards experience", "[map][map-runtime-mob]")
{
    bahamut::map::CharacterCore character = MakeCharacter();
    character.classLevels.thm             = 17;
    character.classExperience.thm         = 0;
    character.restBonus                   = 100;
    character.restBonusCheckpoint         = 1000;

    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(std::move(character));
    bahamut::map::ZoneRegistry                                zoneRegistry;
    bahamut::map::ZoneDefinition                              innZone = MakeZone(23001, "testInn");
    innZone.isInn                                                     = true;
    static_cast<void>(zoneRegistry.AddZone(std::move(innZone)));
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    runtime.SetLevelGrowth(MakeTestLevelGrowth());

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    BAHAMUT_REQUIRE(login.has_value(), "ambient EXP login packet should build");
    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "ambient EXP login stream should build");
    const bahamut::map::MapRuntimeResult loginResult = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    BAHAMUT_REQUIRE(loginResult.Succeeded(), "ambient EXP login should process");

    bahamut::map::MapSession* mutableSession = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((mutableSession != nullptr && mutableSession->character.has_value()), "ambient EXP session should retain its character");
    mutableSession->character->restBonus           = 0;
    mutableSession->character->restBonusCheckpoint = 1000;
    runtime.TickRestedExperience(1060000);
    BAHAMUT_REQUIRE((mutableSession->character->restBonus == 2 && mutableSession->character->restBonusCheckpoint == 1060), "one online inn minute should accrue two rested EXP");
    BAHAMUT_REQUIRE(runtime.HasPendingSessionSends(0x100), "rested accrual should queue its client projection");
    const auto publishesRestRate = [](const std::vector<bahamut::protocol::SubPacket>& packets)
    {
        for (const bahamut::protocol::SubPacket& packet : packets)
        {
            const std::optional<PropertyView> rate = FindProperty(packet, "playerWork.restBonusExpRate");
            if (rate.has_value())
            {
                return PayloadMatchesString(packet, rate->valueOffset + sizeof(float) + 1, "playerWork/expBonus");
            }
        }
        return false;
    };
    BAHAMUT_REQUIRE(publishesRestRate(runtime.DrainPendingSessionSends(0x100)), "rested accrual should publish the rate under playerWork/expBonus");
    mutableSession->character->restBonus           = 100;
    mutableSession->character->restBonusCheckpoint = 1000;

    constexpr std::uint32_t kMobActorId = 0x550;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2100509;
    mob.level                           = 17;
    mob.hpMax                           = 50;
    mob.hp                              = 50;
    mob.position                        = {};
    mob.isHostile                       = false;
    mob.allegiance                      = bahamut::map::kEnemyTargetingAllegiance;

    const bahamut::map::MapMobDamageResult damage =
        runtime.DamageMob(kMobActorId, 0x100, 50);
    const bahamut::map::MapSession*    session = runtime.Sessions().GetSession(0x100);
    const std::optional<std::uint32_t> experience =
        session != nullptr && session->character.has_value()
            ? session->character->classExperience.GetExperienceForClassId(bahamut::ClassId::Thm)
            : std::nullopt;

    BAHAMUT_REQUIRE(damage.Succeeded(), "ambient lethal hit should award and kill");
    BAHAMUT_REQUIRE(publishesRestRate(damage.clientSends), "rested consumption should publish the rate under playerWork/expBonus");
    BAHAMUT_REQUIRE((experience.has_value() && *experience == 225), "equal-level solo kill should add base 150 plus 50 percent rested");
    BAHAMUT_REQUIRE((session != nullptr && session->character->restBonus == 25), "ambient kill should consume only the 75 rested EXP awarded");
    BAHAMUT_REQUIRE((session != nullptr && session->character->restBonusCheckpoint == 1000), "ambient kill should preserve the rested checkpoint remainder");
    BAHAMUT_REQUIRE((session != nullptr && session->experienceChain.stage == 1), "first qualifying kill should seed chain stage one");
    BAHAMUT_REQUIRE(characterInterface.db.callsMatching(bahamut::map::kSaveCharacterClassExperienceSql).size() == 1, "ambient award should persist class EXP once");
    BAHAMUT_REQUIRE(characterInterface.db.callsMatching(bahamut::map::kSaveRestedExperienceSql).size() == 1, "ambient award should persist rested EXP once");

    characterInterface.db.onFailureOnce(
        std::string(bahamut::map::kSaveCharacterClassExperienceSql),
        1);
    constexpr std::uint32_t kFailureMobActorId = 0x551;
    bahamut::map::MobState& failureMob =
        runtime.Mobs().GetOrCreate(kFailureMobActorId);
    failureMob.actorId   = kFailureMobActorId;
    failureMob.classId   = 2100509;
    failureMob.level     = 17;
    failureMob.hpMax     = 50;
    failureMob.hp        = 50;
    failureMob.isHostile = true;

    const bahamut::map::MapMobDamageResult failed =
        runtime.DamageMob(kFailureMobActorId, 0x100, 50);
    const bahamut::map::MobState* unchanged =
        runtime.Mobs().Get(kFailureMobActorId);
    const std::optional<std::uint32_t> unchangedExperience =
        session != nullptr && session->character.has_value()
            ? session->character->classExperience.GetExperienceForClassId(bahamut::ClassId::Thm)
            : std::nullopt;

    constexpr std::uint32_t kContentMobActorId = 0x552;
    bahamut::map::MobState& contentMob =
        runtime.Mobs().GetOrCreate(kContentMobActorId);
    contentMob.actorId             = kContentMobActorId;
    contentMob.classId             = 2100509;
    contentMob.level               = 17;
    contentMob.hpMax               = 50;
    contentMob.hp                  = 50;
    contentMob.isHostile           = true;
    contentMob.owningSessionId     = 0x100;
    contentMob.owningContentAreaId = 1;
    const bahamut::map::MapMobDamageResult contentKill =
        runtime.DamageMob(kContentMobActorId, 0x100, 50);
    const std::optional<std::uint32_t> afterContentExperience =
        session != nullptr && session->character.has_value()
            ? session->character->classExperience.GetExperienceForClassId(bahamut::ClassId::Thm)
            : std::nullopt;

    constexpr std::uint32_t kAllyMobActorId = 0x553;
    bahamut::map::MobState& allyMob =
        runtime.Mobs().GetOrCreate(kAllyMobActorId);
    allyMob.actorId    = kAllyMobActorId;
    allyMob.classId    = 2100509;
    allyMob.level      = 17;
    allyMob.hpMax      = 50;
    allyMob.hp         = 50;
    allyMob.allegiance = bahamut::map::kPlayerTargetingAllegiance;
    const bahamut::map::MapMobDamageResult allyKill =
        runtime.DamageMob(kAllyMobActorId, 0x100, 50);
    const std::optional<std::uint32_t> afterAllyExperience =
        session != nullptr && session->character.has_value()
            ? session->character->classExperience.GetExperienceForClassId(bahamut::ClassId::Thm)
            : std::nullopt;

    BAHAMUT_REQUIRE(!failed.Succeeded(), "failed ambient persistence should fail the lethal hit");
    BAHAMUT_REQUIRE((unchanged != nullptr && unchanged->hp == 50 && unchanged->currentAIState != bahamut::map::MobAIState::Dead), "failed ambient persistence should leave the mob alive");
    BAHAMUT_REQUIRE(unchangedExperience == experience, "failed ambient persistence should leave character EXP unchanged");
    BAHAMUT_REQUIRE(characterInterface.db.callsMatching("ROLLBACK").size() == 1, "failed ambient persistence should roll back its party transaction");
    BAHAMUT_REQUIRE(contentKill.Succeeded(), "content-owned kill should retain normal death handling");
    BAHAMUT_REQUIRE(afterContentExperience == unchangedExperience, "content-owned mobs should not enter ambient EXP policy");
    BAHAMUT_REQUIRE(allyKill.Succeeded(), "ambient ally kill should retain normal death handling");
    BAHAMUT_REQUIRE(afterAllyExperience == afterContentExperience, "ambient allies should not enter hostile EXP policy");
}

namespace
{

class BonusPointCommandLuaRuntime final : public bahamut::map::IMapLuaRuntime
{
public:
    explicit BonusPointCommandLuaRuntime(
        bahamut::map::LuaHostMapRuntime& commandRuntime)
    : commandRuntime_(&commandRuntime)
    {
    }

    [[nodiscard]] bahamut::map::MapLuaRuntimeStatus CallPlayerHook(
        bahamut::map::MapLuaHookKind,
        bahamut::map::MapSession&,
        std::uint32_t,
        std::string_view) override
    {
        return {};
    }

    [[nodiscard]] bahamut::map::MapLuaRuntimeStatus CallEventStartedHook(
        bahamut::map::MapSession& session,
        const std::uint32_t       zoneId,
        const std::string_view    zoneName) override
    {
        return commandRuntime_->CallEventStartedHook(session, zoneId, zoneName);
    }

    [[nodiscard]] bahamut::map::MapLuaRuntimeStatus ResumeEventCoroutine(
        bahamut::map::MapSession& session,
        const std::uint32_t       zoneId,
        const std::string_view    zoneName,
        const std::uint64_t       coroutineId,
        const std::span<const bahamut::map::MapLuaRuntimeActionArgument>
            arguments) override
    {
        return commandRuntime_->ResumeEventCoroutine(session, zoneId, zoneName, coroutineId, arguments);
    }

    void ReleaseCoroutine(const std::uint64_t coroutineId) override
    {
        commandRuntime_->ReleaseCoroutine(coroutineId);
    }

private:
    bahamut::map::LuaHostMapRuntime* commandRuntime_;
};

std::vector<std::uint8_t> BonusPointConfirmTail(
    const bahamut::map::CharacterAttributeAllocation& allocation)
{
    std::vector<std::uint8_t> bytes{ 0x03 };
    const auto                appendNumber = [&bytes](const std::uint32_t value)
    {
        bytes.push_back(0x00);
        bytes.push_back(static_cast<std::uint8_t>((value >> 24) & 0xFFU));
        bytes.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFFU));
        bytes.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFU));
        bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    };
    appendNumber(allocation.strength);
    appendNumber(allocation.vitality);
    appendNumber(allocation.dexterity);
    appendNumber(allocation.intelligence);
    appendNumber(allocation.mind);
    appendNumber(allocation.piety);
    bytes.push_back(0x0F);
    return bytes;
}

std::optional<std::uint8_t> FindBytePropertyValue(
    const std::vector<bahamut::protocol::SubPacket>& packets,
    const std::string_view                           name)
{
    for (const bahamut::protocol::SubPacket& packet : packets)
    {
        const std::optional<PropertyView> property = FindProperty(packet, name);
        if (property.has_value())
        {
            return ReadUInt8At(packet.payload, property->valueOffset);
        }
    }
    return std::nullopt;
}

void RunNaturalLevelUpAllotmentScenario(
    const std::uint16_t                               priorLevel,
    const std::uint32_t                               priorExperience,
    const bahamut::map::CharacterAttributeAllocation& priorAllocation,
    const std::uint16_t                               expectedLevel,
    const std::uint32_t                               expectedBudget,
    const std::uint32_t                               expectedCap,
    const bahamut::map::CharacterAttributeAllocation& requestedAllocation)
{
    bahamut::map::CharacterCore character = MakeCharacter();
    character.parameters.mainSkillLevel   = priorLevel;
    character.classLevels.thm             = priorLevel;
    character.classExperience.thm         = priorExperience;
    character.attributeAllocation         = priorAllocation;
    character.restBonus                   = 0;
    character.restBonusCheckpoint         = 0;

    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(
        std::move(character));
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::lua::LuaHost      host(std::filesystem::current_path() / "scripts");

    constexpr std::uint32_t kCommandActorId =
        bahamut::map::kStaticActorIdBase | 0x00005900U;
    const std::array staticActorEntries = {
        bahamut::map::StaticActorEntry{
            kCommandActorId,
            "BonusPointCommand",
            bahamut::map::StaticActorKind::Command }
    };
    const bahamut::map::StaticActorsBuildResult staticActors =
        bahamut::map::BuildStaticActors(staticActorEntries);
    BAHAMUT_REQUIRE(staticActors.Succeeded(), "natural allotment static actor catalog should build");

    bahamut::map::LuaHostMapRuntime commandRuntime(
        host,
        bahamut::map::BuildMapLuaStaticActorEntries(staticActors.actors),
        {});
    BonusPointCommandLuaRuntime    luaRuntime(commandRuntime);
    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);
    runtime.SetLevelGrowth(MakeTestLevelGrowth());

    const std::optional<bahamut::protocol::SubPacket> login =
        BuildLanguageCodePacket(0x100, 1);
    const std::optional<std::vector<std::uint8_t>> loginBytes =
        login.has_value() ? MakeStream({ *login }) : std::nullopt;
    BAHAMUT_REQUIRE(loginBytes.has_value(), "natural allotment login stream should build");

    const bahamut::map::MapRuntimeResult loginResult = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *loginBytes);
    BAHAMUT_REQUIRE(loginResult.Succeeded(), "natural allotment login should process");

    constexpr std::uint32_t kMobActorId = 0x570;
    bahamut::map::MobState& mob =
        runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId   = kMobActorId;
    mob.classId   = 2100509;
    mob.level     = priorLevel;
    mob.hpMax     = 50;
    mob.hp        = 50;
    mob.position  = {};
    mob.isHostile = true;

    const bahamut::map::MapMobDamageResult damage =
        runtime.DamageMob(kMobActorId, 0x100, 50);
    const bahamut::map::MapSession*   leveled    = runtime.Sessions().GetSession(0x100);
    const std::optional<std::uint8_t> earnedFlag = FindBytePropertyValue(
        damage.clientSends, "playerWork.isRemainBonusPoint");
    BAHAMUT_REQUIRE(damage.Succeeded(), "natural allotment threshold kill should succeed");
    BAHAMUT_REQUIRE((leveled != nullptr && leveled->character.has_value() && leveled->character->classLevels.thm == expectedLevel), "natural allotment threshold kill should save the new level");
    BAHAMUT_REQUIRE((leveled->bonusPointBudget == expectedBudget && leveled->bonusPointCap == expectedCap), "natural allotment threshold kill should refresh the active-class policy");
    BAHAMUT_REQUIRE(earnedFlag == 1, "natural allotment threshold kill should expose unspent points");

    const std::uint16_t strengthBeforeSpend =
        leveled->character->parameters.strength;
    const std::uint32_t spentBefore = priorAllocation.strength +
                                      priorAllocation.vitality +
                                      priorAllocation.dexterity +
                                      priorAllocation.intelligence +
                                      priorAllocation.mind +
                                      priorAllocation.piety;
    const std::uint32_t spentAfter  = requestedAllocation.strength +
                                      requestedAllocation.vitality +
                                      requestedAllocation.dexterity +
                                      requestedAllocation.intelligence +
                                      requestedAllocation.mind +
                                      requestedAllocation.piety;

    const std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x100, kCommandActorId, 0x410, 0x510, 0, "commandContent", { 0x0F });
    const std::optional<bahamut::protocol::SubPacket> eventUpdate =
        BuildEventUpdatePacket(0x100, kCommandActorId, 0x411, 0x511, 0x611, 0, BonusPointConfirmTail(requestedAllocation));
    BAHAMUT_REQUIRE((eventStart.has_value() && eventUpdate.has_value()), "natural allotment command packets should build");

    const bahamut::map::MapRuntimeResult startResult =
        ProcessClientPacket(runtime, *eventStart);
    const bahamut::map::MapSession* parked = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((startResult.Succeeded() && parked != nullptr && parked->eventCoroutineWait.has_value() && ContainsOpcode(startResult, bahamut::protocol::MapServerOpcode::RunEventFunction)), "natural allotment command should open operateUI without relogging");

    const bahamut::map::MapRuntimeResult updateResult =
        ProcessClientPacket(runtime, *eventUpdate);
    const bahamut::map::MapSession* allocated = runtime.Sessions().GetSession(0x100);
    const auto                      saves     = characterInterface.db.callsMatching(
        bahamut::map::kSaveCharacterAttributeAllocationSql);
    const std::optional<std::uint8_t> remainingFlag = FindBytePropertyValue(
        updateResult.clientSends, "playerWork.isRemainBonusPoint");
    BAHAMUT_REQUIRE((updateResult.Succeeded() && ContainsOpcode(updateResult, bahamut::protocol::MapServerOpcode::EndEvent)), "natural allotment confirmed response should complete");
    BAHAMUT_REQUIRE((saves.size() == 1 && saves.front().params.size() == 14), "natural allotment confirmed response should persist once");
    BAHAMUT_REQUIRE((allocated != nullptr && allocated->character.has_value() && allocated->character->attributeAllocation.strength == requestedAllocation.strength && allocated->character->attributeAllocation.vitality == requestedAllocation.vitality), "natural allotment confirmed response should update the active-class allocation");
    BAHAMUT_REQUIRE(allocated->character->parameters.strength == strengthBeforeSpend + (requestedAllocation.strength - priorAllocation.strength), "natural allotment confirmed response should recalculate projected stats");
    BAHAMUT_REQUIRE((spentAfter > spentBefore && spentAfter <= expectedBudget), "natural allotment fixture should spend newly available budget");
    BAHAMUT_REQUIRE(remainingFlag == (spentAfter < expectedBudget ? 1 : 0), "natural allotment confirmed response should refresh the remaining-point flag");

    const auto& save = saves.front();
    BAHAMUT_REQUIRE((ParamAs<std::uint32_t>(save.params[0]) == 0x100 && ParamAs<std::uint8_t>(save.params[1]) == static_cast<std::uint8_t>(bahamut::ClassId::Thm)), "natural allotment save should target the active class");
    BAHAMUT_REQUIRE((ParamAs<std::uint32_t>(save.params[2]) == requestedAllocation.strength && ParamAs<std::uint32_t>(save.params[3]) == requestedAllocation.vitality), "natural allotment save should carry the confirmed values");
}

} // namespace

TEST_CASE("Natural level up supplies bonus point command", "[map][map-runtime-mob]")
{
    RunNaturalLevelUpAllotmentScenario(
        9,
        4299,
        {},
        10,
        5,
        3,
        { 1, 0, 0, 0, 0, 0 });
    RunNaturalLevelUpAllotmentScenario(
        10,
        4999,
        { 3, 0, 0, 0, 0, 0 },
        11,
        6,
        3,
        { 3, 1, 0, 0, 0, 0 });
}

TEST_CASE("Natural level up hotbar fallbacks preserve acquisition", "[map][map-runtime-mob]")
{
    const auto runScenario = [](const bool fullBar, const bool failWrite)
    {
        constexpr std::uint32_t     kCommandId = 27350;
        bahamut::map::CharacterCore character  = MakeCharacter();
        character.parameters.mainSkillLevel    = 1;
        character.classLevels.thm              = 1;
        character.classExperience.thm          = 500;
        character.hotbar.classId               = bahamut::ClassId::Thm;
        character.hotbar.entries.clear();
        character.restBonus           = 0;
        character.restBonusCheckpoint = 0;
        if (fullBar)
        {
            for (std::uint16_t slot = 0; slot < 30; ++slot)
            {
                character.hotbar.entries.push_back(
                    { slot, static_cast<std::uint32_t>(10000 + slot), 0 });
            }
        }

        bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(std::move(character));
        if (failWrite)
        {
            characterInterface.db.onFailure(std::string(bahamut::map::kEquipCharacterHotbarSql), 1);
        }
        bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
        bahamut::map::SeededMapRuntime runtime(zoneRegistry);
        runtime.SetLevelGrowth(MakeTestLevelGrowth());
        bahamut::map::CommandLevelIndex commandIndex;
        commandIndex.Add(bahamut::ClassId::Thm, 2, kCommandId);
        runtime.SetCommandLevelIndex(std::move(commandIndex));
        runtime.BattleCommands().Register(kCommandId, bahamut::map::BattleCommandSpec{});

        const std::optional<bahamut::protocol::SubPacket> login =
            BuildLanguageCodePacket(0x100, 1);
        const std::optional<std::vector<std::uint8_t>> bytes =
            login.has_value() ? MakeStream({ *login }) : std::nullopt;
        BAHAMUT_REQUIRE(bytes.has_value(), "natural hotbar fallback login stream should build");
        const bahamut::map::MapRuntimeResult loginResult = RunControlThenClientStream(
            runtime,
            runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
            *bytes);
        BAHAMUT_REQUIRE(loginResult.Succeeded(), "natural hotbar fallback login should process");

        constexpr std::uint32_t kMobActorId = 0x571;
        bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
        mob.actorId                         = kMobActorId;
        mob.classId                         = 2100509;
        mob.level                           = 1;
        mob.hpMax                           = 50;
        mob.hp                              = 50;
        mob.position                        = {};
        mob.isHostile                       = true;

        const bahamut::map::MapMobDamageResult damage =
            runtime.DamageMob(kMobActorId, 0x100, 50);
        const bahamut::map::MapSession*   session  = runtime.Sessions().GetSession(0x100);
        const std::optional<std::uint8_t> acquired = FindBytePropertyValue(
            damage.clientSends, "charaWork.commandAcquired[1350]");
        const std::size_t expectedEntries = fullBar ? 30U : 0U;

        BAHAMUT_REQUIRE(damage.Succeeded(), "natural level-up should survive hotbar fallback");
        BAHAMUT_REQUIRE((session != nullptr && session->character.has_value() && session->character->classLevels.thm == 2), "natural hotbar fallback should retain the gained level");
        BAHAMUT_REQUIRE((session != nullptr && session->character.has_value() && session->character->hotbar.entries.size() == expectedEntries), "natural hotbar fallback should leave the in-memory bar unchanged");
        BAHAMUT_REQUIRE(acquired == 1, "natural hotbar fallback should still project the learned command as acquired");
        BAHAMUT_REQUIRE((!failWrite || characterInterface.db.callsMatching("ROLLBACK").size() == 1), "natural hotbar write failure should roll back its transaction");
    };

    runScenario(true, false);
    runScenario(false, true);
}

TEST_CASE("Party kill EXP hotbar save ends member session", "[map][map-runtime-mob]")
{
    constexpr std::uint32_t     kCommandId = 27350;
    bahamut::map::CharacterCore character  = MakeCharacter();
    character.parameters.mainSkillLevel    = 1;
    character.classLevels.thm              = 1;
    character.classExperience.thm          = 500;
    character.hotbar.classId               = bahamut::ClassId::Thm;
    character.hotbar.entries.clear();
    character.restBonus           = 0;
    character.restBonusCheckpoint = 0;

    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime                            runtime(zoneRegistry);
    runtime.SetLevelGrowth(MakeTestLevelGrowth());
    bahamut::map::CommandLevelIndex commandIndex;
    commandIndex.Add(bahamut::ClassId::Thm, 2, kCommandId);
    runtime.SetCommandLevelIndex(std::move(commandIndex));
    runtime.BattleCommands().Register(kCommandId, bahamut::map::BattleCommandSpec{});
    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(dbInterface.db, runtime, 0x200U);
    auto* killer = runtime.Sessions().GetSession(0x100U);
    auto* member = runtime.Sessions().GetSession(0x200U);
    REQUIRE((killer != nullptr && killer->character.has_value()));
    REQUIRE((member != nullptr && member->character.has_value()));
    for (auto* player : { killer, member })
    {
        player->character->parameters.mainSkill      = bahamut::ClassId::Thm;
        player->character->parameters.mainSkillLevel = 1;
        player->character->classLevels.thm           = 1;
        player->character->classExperience.thm       = 500;
        player->character->restBonus                 = 0;
        player->character->position                  = killer->character->position;
        player->currentParty                         = bahamut::map::MapPartyState{
            // Candidate order follows memberActorIds, so the ended member precedes the survivor.
            0x4000000000001000ULL,
            killer->ActorId(),
            { member->ActorId(), killer->ActorId() }
        };
    }
    static_cast<void>(runtime.DrainPendingSessionSends(0x200U));

    // Ends the member's session after its hotbar save commits; the killer's save is left alone.
    std::function<void()> arm;
    bool                  memberEnded = false;
    arm                               = [&]
    {
        dbInterface.db.onNextRealQuery(
            std::string(bahamut::map::kEquipCharacterHotbarSql),
            [&]
            {
                const auto saves = dbInterface.db.callsMatching(bahamut::map::kEquipCharacterHotbarSql);
                if (!saves.empty() && ParamAs<std::uint32_t>(saves.back().params[0]) == 0x200U)
                {
                    dbInterface.db.onNextCommit([&]
                                                {
                                                    memberEnded = runtime.ProcessSessionEnd({ 0x200U }).Succeeded();
                                                });
                }
                else
                {
                    arm();
                }
            });
    };
    arm();

    constexpr std::uint32_t kMobActorId = 0x572;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2100509;
    mob.zoneId                          = killer->zoneId;
    mob.level                           = 1;
    mob.hpMax                           = 50;
    mob.hp                              = 50;
    mob.position                        = killer->character->position;
    mob.isHostile                       = true;

    const bahamut::map::MapMobDamageResult damage = runtime.DamageMob(kMobActorId, 0x100U, 50);
    REQUIRE(damage.Succeeded());
    REQUIRE(memberEnded);
    CHECK(runtime.Sessions().GetSession(0x200U) == nullptr);
    // The ended member gets nothing routed, and the killer still publishes its level-up.
    CHECK(runtime.DrainPendingSessionSends(0x200U).empty());
    const bahamut::map::MapSession* survivor = runtime.Sessions().GetSession(0x100U);
    REQUIRE((survivor != nullptr && survivor->character.has_value()));
    CHECK(survivor->character->classLevels.thm == 2);
    CHECK(FindBytePropertyValue(damage.clientSends, "charaWork.commandAcquired[1350]") == 1);
}

TEST_CASE("Ambient mob kill level up refreshes EXP group", "[map][map-runtime-mob]")
{
    bahamut::map::CharacterCore character = MakeCharacter();
    character.classLevels.thm             = 17;
    // One point short of the level-17 threshold, so the 150 EXP an equal-level
    // solo kill awards crosses it.
    character.classExperience.thm = 11999;
    character.restBonus           = 0;
    character.restBonusCheckpoint = 0;

    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(std::move(character));
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime                            runtime(zoneRegistry);
    runtime.SetLevelGrowth(MakeTestLevelGrowth());
    runtime.SetMobSpawnPoints(ProductionMobSpawnPoints());

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    std::optional<bahamut::protocol::SubPacket> expRequest =
        BuildActorWorkUpdatePacket(0x100, 0x100, "charaWork/exp");
    std::optional<std::vector<std::uint8_t>> bytes =
        login.has_value() ? MakeStream({ *login }) : std::nullopt;
    BAHAMUT_REQUIRE((bytes.has_value() && expRequest.has_value()), "kill level-up setup packets should build");

    const bahamut::map::MapRuntimeResult loginResult = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    BAHAMUT_REQUIRE(loginResult.Succeeded(), "kill level-up login should process");

    // Page the exp group before the kill so the rewind assertion has a cursor to move.
    const bahamut::map::MapRuntimeResult primeResult = ProcessClientPacket(runtime, *expRequest);
    const bahamut::map::MapSession*      primed      = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(primeResult.Succeeded(), "kill level-up exp paging request should process");
    BAHAMUT_REQUIRE((primed != nullptr && primed->charaExperiencePosition == bahamut::map::kCharaExperienceChunkSize), "kill level-up exp paging request should advance the paging cursor");

    constexpr std::uint32_t kMobActorId = 0x560;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2100509;
    mob.level                           = 17;
    mob.hpMax                           = 50;
    mob.hp                              = 50;
    mob.position                        = {};
    mob.isHostile                       = true;

    const bahamut::map::MapMobDamageResult damage =
        runtime.DamageMob(kMobActorId, 0x100, 50);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);

    std::optional<std::size_t> levelPropertyIndex;
    std::size_t                expPagesAfterLevel = 0;
    for (std::size_t index = 0; index < damage.clientSends.size(); ++index)
    {
        const bahamut::protocol::SubPacket& packet = damage.clientSends[index];
        if (!levelPropertyIndex.has_value() &&
            FindProperty(packet, "charaWork.parameterSave.state_mainSkillLevel").has_value())
        {
            levelPropertyIndex = index;
            continue;
        }
        if (levelPropertyIndex.has_value() &&
            (FindProperty(packet, "charaWork.battleSave.skillLevel").has_value() ||
             FindProperty(packet, "charaWork.battleSave.skillLevelCap").has_value()))
        {
            ++expPagesAfterLevel;
        }
    }
    const std::optional<PropertyView> mainSkillLevel =
        levelPropertyIndex.has_value()
            ? FindProperty(damage.clientSends[*levelPropertyIndex],
                           "charaWork.parameterSave.state_mainSkillLevel")
            : std::nullopt;

    // EXP and level rows are message-only; animation 0 would restart the
    // player's motion over the killing blow.
    bool sawEarnRow      = false;
    bool sawAttainRow    = false;
    bool messageRowsHold = true;
    for (const bahamut::protocol::SubPacket& packet : damage.clientSends)
    {
        if (!HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) ||
            ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultSourceActorOffset) != 0x100U)
        {
            continue;
        }
        const std::uint16_t textId =
            ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01TextIdOffset);
        if (textId != 33940U && textId != 33909U && textId != 33926U)
        {
            continue;
        }
        sawEarnRow      = sawEarnRow || textId == 33940U;
        sawAttainRow    = sawAttainRow || textId == 33909U;
        messageRowsHold = messageRowsHold &&
                          ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultAnimationOffset) == 0x7C000062U;
    }

    BAHAMUT_REQUIRE(damage.Succeeded(), "kill level-up lethal hit should succeed");
    BAHAMUT_REQUIRE((sawEarnRow && sawAttainRow), "kill level-up should send the EXP earned and level attained rows");
    BAHAMUT_REQUIRE(messageRowsHold, "kill EXP and level rows should carry the no-motion message animation 0x7C000062");
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value() && session->character->classLevels.thm == 18), "a threshold-crossing kill should raise the class level");
    BAHAMUT_REQUIRE((mainSkillLevel.has_value() && ReadUInt16At(damage.clientSends[*levelPropertyIndex].payload, mainSkillLevel->valueOffset) == 18), "kill level-up should push the new state_mainSkillLevel");
    BAHAMUT_REQUIRE(expPagesAfterLevel == bahamut::map::kCharaExperiencePageCount, "kill level-up should push the whole charaWork/exp group behind the level property");
    BAHAMUT_REQUIRE((session != nullptr && session->charaExperienceStep == 0 && session->charaExperiencePosition == 0), "kill level-up should rewind the client's exp paging cursor");
}

TEST_CASE("Mob death broadcasts state trio", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    constexpr std::uint32_t kMobActorId = 0x500;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.hpMax                           = 50;
    mob.hp                              = 50;

    bahamut::map::MapMobDamageResult result =
        runtime.DamageMob(kMobActorId, 0x999, 100);

    const std::vector<bahamut::protocol::SubPacket>& sends       = result.clientSends;
    bool                                             trioInOrder = false;
    for (std::size_t i = 0; i + 2 < sends.size(); ++i)
    {
        if (HasOpcode(sends[i], bahamut::protocol::MapServerOpcode::SetActorState) && HasOpcode(sends[i + 1], bahamut::protocol::MapServerOpcode::CommandResultX00) && HasOpcode(sends[i + 2], bahamut::protocol::MapServerOpcode::CommandResultX01))
        {
            trioInOrder = true;
            break;
        }
    }

    // deathStateIndex names the trio's 0x0134 so a killing blow can send the
    // death ahead of itself.
    const std::optional<std::size_t> deathIndex = result.deathStateIndex;
    const bool                       indexNamesTrio =
        deathIndex.has_value() && *deathIndex + 2U < sends.size() &&
        sends[*deathIndex].header.sourceId == kMobActorId &&
        HasOpcode(sends[*deathIndex], bahamut::protocol::MapServerOpcode::SetActorState) &&
        ReadUInt64At(sends[*deathIndex].payload, 0U) == bahamut::protocol::map::kSetActorStateDead &&
        HasOpcode(sends[*deathIndex + 1U], bahamut::protocol::MapServerOpcode::CommandResultX00) &&
        HasOpcode(sends[*deathIndex + 2U], bahamut::protocol::MapServerOpcode::CommandResultX01) &&
        ReadUInt32At(sends[*deathIndex + 2U].payload, bahamut::protocol::map::kCommandResultSourceActorOffset) == kMobActorId;

    constexpr std::uint32_t kSurvivorActorId = 0x501;
    bahamut::map::MobState& survivor         = runtime.Mobs().GetOrCreate(kSurvivorActorId);
    survivor.actorId                         = kSurvivorActorId;
    survivor.classId                         = 2201407;
    survivor.hpMax                           = 500;
    survivor.hp                              = 500;
    const bahamut::map::MapMobDamageResult glancing =
        runtime.DamageMob(kSurvivorActorId, 0x999, 100);
    const bool survivorSentDeath = std::any_of(
        glancing.clientSends.begin(),
        glancing.clientSends.end(),
        [](const bahamut::protocol::SubPacket& packet)
        {
            return packet.header.sourceId == kSurvivorActorId &&
                   HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorState) &&
                   ReadUInt64At(packet.payload, 0U) == bahamut::protocol::map::kSetActorStateDead;
        });

    BAHAMUT_REQUIRE(result.Succeeded(), "DamageMob lethal hit should succeed");
    BAHAMUT_REQUIRE(trioInOrder, "mob death should broadcast the State trio (0x0134 + X00 + X01) for the collapse");
    BAHAMUT_REQUIRE(indexNamesTrio, "a lethal DamageMob should point deathStateIndex at the trio's Dead 0x0134");
    BAHAMUT_REQUIRE((glancing.Succeeded() && survivor.hp == 400U), "a non-lethal DamageMob should apply the hit");
    BAHAMUT_REQUIRE(!glancing.deathStateIndex.has_value(), "a non-lethal DamageMob should leave deathStateIndex empty");
    BAHAMUT_REQUIRE(!survivorSentDeath, "a non-lethal DamageMob should send no death state");
}

TEST_CASE("Mob engage and disengage broadcast state trio", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    constexpr std::uint32_t kMobActorId = 0x600;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.hpMax                           = 200;
    mob.hp                              = 200;
    mob.currentAIState                  = bahamut::map::MobAIState::Idle;

    const auto findTrioStateIndex =
        [](const std::vector<bahamut::protocol::SubPacket>& sends) -> int
    {
        for (std::size_t i = 0; i + 2 < sends.size(); ++i)
        {
            if (HasOpcode(sends[i], bahamut::protocol::MapServerOpcode::SetActorState) && HasOpcode(sends[i + 1], bahamut::protocol::MapServerOpcode::CommandResultX00) && HasOpcode(sends[i + 2], bahamut::protocol::MapServerOpcode::CommandResultX01))
            {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    const auto hasSyncMemory =
        [](const std::vector<bahamut::protocol::SubPacket>& sends)
    {
        for (const bahamut::protocol::SubPacket& packet : sends)
        {
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty))
            {
                return true;
            }
        }
        return false;
    };
    const auto findHateTypeValue =
        [](const std::vector<bahamut::protocol::SubPacket>& sends) -> std::optional<std::uint8_t>
    {
        for (const bahamut::protocol::SubPacket& packet : sends)
        {
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty))
            {
                return ReadUInt8At(packet.payload, 0x06);
            }
        }
        return std::nullopt;
    };
    const auto findEnmityIndicator =
        [](const std::vector<bahamut::protocol::SubPacket>& sends)
        -> std::optional<bahamut::protocol::SubPacket>
    {
        for (const bahamut::protocol::SubPacket& packet : sends)
        {
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetEnmityIndicator))
            {
                return packet;
            }
        }
        return std::nullopt;
    };

    mob.enmity.AddEnmity(0x999, 100.0);
    const bahamut::map::MapMobTickResult engageTick =
        runtime.TickMobAt(kMobActorId, 1000);
    const int                     engageTrioIndex = findTrioStateIndex(engageTick.clientSends);
    const bool                    engageIsActive  = engageTrioIndex >= 0 && !engageTick.clientSends[engageTrioIndex].payload.empty() && engageTick.clientSends[engageTrioIndex].payload[0] == static_cast<std::uint8_t>(bahamut::protocol::map::kSetActorStateActive);
    const bahamut::map::MobState* afterEngage =
        runtime.Mobs().Get(kMobActorId);
    const bool                                        mobEnteredCombat = afterEngage != nullptr && afterEngage->currentAIState == bahamut::map::MobAIState::Aggro;
    const std::optional<std::uint8_t>                 engageHateType   = findHateTypeValue(engageTick.clientSends);
    const std::optional<bahamut::protocol::SubPacket> engageEnmity =
        findEnmityIndicator(engageTick.clientSends);

    runtime.Mobs().GetOrCreate(kMobActorId).enmity.Reset();
    const bahamut::map::MapMobTickResult disengageTick =
        runtime.TickMobAt(kMobActorId, 2000);
    const int  disengageTrioIndex = findTrioStateIndex(disengageTick.clientSends);
    const bool disengageIsPassive = disengageTrioIndex >= 0 && !disengageTick.clientSends[disengageTrioIndex].payload.empty() && disengageTick.clientSends[disengageTrioIndex].payload[0] == static_cast<std::uint8_t>(bahamut::protocol::map::kSetActorStatePassive);

    BAHAMUT_REQUIRE(engageTrioIndex >= 0, "mob engage should broadcast the State trio (0x0134 + X00 + X01)");
    BAHAMUT_REQUIRE(engageIsActive, "engage State trio should carry the ACTIVE main state");
    BAHAMUT_REQUIRE(mobEnteredCombat, "the mob should transition into combat on the engage tick");
    BAHAMUT_REQUIRE((engageHateType.has_value() && *engageHateType == 2U), "engage should flip npcWork.hateType to 2 (HATE_TYPE_ENGAGED), re-coloring off spawn's passive 1");
    BAHAMUT_REQUIRE(!engageEnmity.has_value(), "engage without viewers should send no enmity indicator");
    BAHAMUT_REQUIRE(disengageTrioIndex >= 0, "mob disengage (leash) should broadcast the State trio");
    BAHAMUT_REQUIRE(disengageIsPassive, "disengage State trio should carry the PASSIVE main state");
    BAHAMUT_REQUIRE(hasSyncMemory(disengageTick.clientSends), "disengage should emit an npcWork.hateType release (gauge off)");
}

TEST_CASE("Mob drops cross zone player target", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry   zoneRegistry;
    bahamut::map::ZoneDefinition sourceZone = MakeZone(23001);
    sourceZone.loadNavMesh                  = true;
    static_cast<void>(zoneRegistry.AddZone(std::move(sourceZone)));
    static_cast<void>(zoneRegistry.AddZone(MakeZone(24002, "sea0Field02")));

    auto navmeshCalls = std::make_shared<PursuitNavmeshCalls>();
    auto navmeshLoader =
        std::make_unique<RecordingPursuitNavmeshLoader>(navmeshCalls);
    bahamut::map::SeededMapRuntime runtime(zoneRegistry, std::move(navmeshLoader));

    {
        INFO("cross-zone pursuit test player login should succeed");
        PrimeLoggedInRuntime(runtime);
    }

    bahamut::map::MapSession* player = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((player != nullptr && player->character.has_value()), "cross-zone pursuit test should keep the player character");
    player->SetHp(1000);

    const auto seedEngaged = [&runtime](std::uint32_t actorId, double x)
    {
        bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(actorId);
        mob.actorId                 = actorId;
        mob.classId                 = 2201407;
        mob.zoneId                  = 23001;
        mob.hpMax                   = 500;
        mob.hp                      = 500;
        mob.position                = { x, 0.000, 0.000, 0.000 };
        mob.homePosition            = mob.position;
        mob.currentAIState          = bahamut::map::MobAIState::Engaged;
        mob.enmity.AddEnmity(0x100, 100.0);
        mob.lastTickMillis = 2900;
    };

    constexpr std::uint32_t kAttackMobId  = 0x720;
    constexpr std::uint32_t kPursuitMobId = 0x721;
    seedEngaged(kAttackMobId, 2.0);
    seedEngaged(kPursuitMobId, 20.0);

    bahamut::map::MapRuntimeResult transferResult;
    const bool                     transferred = runtime.Movement().ChangePlayerZone(
        transferResult,
        0x100,
        24002,
        bahamut::map::CharacterPosition{},
        0,
        std::nullopt,
        0);
    const std::size_t   pathCallsBeforeTicks = navmeshCalls->path;
    const std::uint32_t hpBeforeTicks        = player->Hp();

    const bahamut::map::MapMobTickResult attackTick =
        runtime.TickMobAt(kAttackMobId, 3000);
    const bahamut::map::MapMobTickResult pursuitTick =
        runtime.TickMobAt(kPursuitMobId, 3000);
    const bahamut::map::MobState* attackMob =
        runtime.Mobs().Get(kAttackMobId);
    const bahamut::map::MobState* pursuitMob =
        runtime.Mobs().Get(kPursuitMobId);

    BAHAMUT_REQUIRE((transferred && transferResult.error == bahamut::map::MapRuntimeError::None), "cross-zone pursuit setup should transfer the player");
    BAHAMUT_REQUIRE(player->character->currentZoneId == 24002, "cross-zone pursuit setup should update the resolved player zone");
    BAHAMUT_REQUIRE((attackMob != nullptr && attackMob->currentAIState == bahamut::map::MobAIState::Idle && !attackMob->enmity.EnmityForEntity(0x100).has_value()), "a melee mob should drop and disengage from a cross-zone player");
    BAHAMUT_REQUIRE((pursuitMob != nullptr && pursuitMob->currentAIState == bahamut::map::MobAIState::Idle && !pursuitMob->enmity.EnmityForEntity(0x100).has_value()), "a distant mob should drop and disengage from a cross-zone player");
    BAHAMUT_REQUIRE(player->Hp() == hpBeforeTicks, "the departure tick must not land the in-range mob attack");
    BAHAMUT_REQUIRE(navmeshCalls->path == pathCallsBeforeTicks, "the departure tick must not submit a pursuit path query");
    BAHAMUT_REQUIRE((CountOpcode(attackTick.clientSends, bahamut::protocol::MapServerOpcode::MoveActorToPosition) == 0U && CountOpcode(pursuitTick.clientSends, bahamut::protocol::MapServerOpcode::MoveActorToPosition) == 0U), "the departure tick must not emit pursuit movement");
}

TEST_CASE("Mob keeps same zone warp target", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    {
        INFO("same-zone pursuit test player login should succeed");
        PrimeLoggedInRuntime(runtime);
    }
    GiveHarnessPlayerHp(runtime);

    constexpr std::uint32_t kMobActorId = 0x722;
    bahamut::map::MobState& mob =
        runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId        = kMobActorId;
    mob.classId        = 2201407;
    mob.zoneId         = 23001;
    mob.hpMax          = 500;
    mob.hp             = 500;
    mob.position       = {};
    mob.homePosition   = mob.position;
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100, 100.0);
    mob.lastTickMillis = 2900;

    const bahamut::map::SameZoneMoveRuntimeResult warpResult =
        runtime.Movement().MovePlayerWithinZone(
            0x100,
            bahamut::map::CharacterPosition{ 20.000, 0.000, 0.000, 0.000 });
    const bahamut::map::MapMobTickResult tickResult =
        runtime.TickMobAt(kMobActorId, 3000);
    const bahamut::map::MobState* afterTick =
        runtime.Mobs().Get(kMobActorId);

    BAHAMUT_REQUIRE(warpResult.Succeeded(), "same-zone pursuit setup should warp the player");
    BAHAMUT_REQUIRE((afterTick != nullptr && afterTick->currentAIState == bahamut::map::MobAIState::Engaged && afterTick->enmity.EnmityForEntity(0x100).has_value()), "a same-zone player warp should preserve mob engagement");
    BAHAMUT_REQUIRE(CountOpcode(tickResult.clientSends, bahamut::protocol::MapServerOpcode::MoveActorToPosition) == 1U, "the mob should pursue the same-zone warped position");
}

TEST_CASE("Mob drops cross zone mob target", "[map][map-runtime-mob]")
{
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry({ 23001, 24002 });
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    constexpr std::uint32_t kPursuerActorId = 0x723;
    constexpr std::uint32_t kTargetActorId  = 0x724;
    bahamut::map::MobState& pursuer =
        runtime.Mobs().GetOrCreate(kPursuerActorId);
    pursuer.actorId        = kPursuerActorId;
    pursuer.zoneId         = 23001;
    pursuer.hp             = 500;
    pursuer.hpMax          = 500;
    pursuer.currentAIState = bahamut::map::MobAIState::Engaged;
    pursuer.enmity.AddEnmity(kTargetActorId, 100.0);

    bahamut::map::MobState& target =
        runtime.Mobs().GetOrCreate(kTargetActorId);
    target.actorId = kTargetActorId;
    target.zoneId  = 24002;
    target.hp      = 500;
    target.hpMax   = 500;

    const bahamut::map::MapMobTickResult tickResult =
        runtime.TickMobAt(kPursuerActorId, 3000);
    const bahamut::map::MobState* afterTick =
        runtime.Mobs().Get(kPursuerActorId);

    BAHAMUT_REQUIRE(tickResult.Succeeded(), "cross-zone mob-target tick should succeed");
    BAHAMUT_REQUIRE((afterTick != nullptr && afterTick->currentAIState == bahamut::map::MobAIState::Idle && !afterTick->enmity.EnmityForEntity(kTargetActorId).has_value()), "the mob-registry target branch should drop cross-zone enmity");
}

static constexpr std::size_t kStateAtQuicklyForAllTpOffset = 0x22;

static constexpr std::size_t kStateAtQuicklyForAllTargetOffset = 0x25;

static std::optional<bahamut::protocol::SubPacket> FindStateAtQuicklyForAll(
    const std::vector<bahamut::protocol::SubPacket>& sends,
    std::uint32_t                                    sourceActorId)
{
    for (const bahamut::protocol::SubPacket& packet : sends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty) &&
            packet.header.sourceId == sourceActorId &&
            PayloadMatchesString(packet, kStateAtQuicklyForAllTargetOffset, "charaWork/stateAtQuicklyForAll"))
        {
            return packet;
        }
    }
    return std::nullopt;
}

// Hooks are live before login so the persisted Blind row replays through its effect leaf.
struct ProductionHookMobBattleRuntime : RecordingMobBattleCommandRuntime
{
    ProductionHookMobBattleRuntime()
    {
        productionPlayerStatusHooks = true;
    }
};

TEST_CASE("Player auto attack emits hit text effect and state sync", "[map][map-runtime-mob]")
{
    constexpr std::uint32_t     kMainHandItemId       = 6001U;
    constexpr std::uint64_t     kMainHandServerItemId = 7100U;
    constexpr std::uint32_t     kArrowItemId          = 3920001U;
    constexpr std::uint64_t     kArrowServerItemId    = 7101U;
    constexpr std::uint32_t     kArrowQuantity        = 99U;
    bahamut::map::CharacterCore character             = MakeCharacter();
    character.statusEffects.clear();
    character.statusEffects.push_back({ 223007U, 30U, 17U, 0U, 0U, 0U });
    for (bahamut::map::CharacterItemPackage& package : character.itemPackages)
    {
        if (package.packageId == bahamut::map::kCharacterItemPackageNormal)
        {
            package.items.push_back({ kMainHandServerItemId, kMainHandItemId, 1, 1 });
            package.items.push_back({ kArrowServerItemId, kArrowItemId, kArrowQuantity, 1 });
            break;
        }
    }
    PrimedMapRuntime<ProductionHookMobBattleRuntime> primed(std::move(character));
    auto& [characterFixture, zoneRegistry, luaRuntime, runtime] = primed;

    bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "auto-attack test session should resolve");
    const auto rawAccuracy = [&]
    {
        std::int32_t value = 0;
        for (const auto& row : session->actorModifiers)
        {
            if (row.actorId == session->ActorId() && row.modifierId == 15U)
            {
                value += row.value;
            }
        }
        return value;
    };
    BAHAMUT_REQUIRE(
        session->statusEffects.Has(bahamut::map::ToEffectId(23007U)),
        "login replay should restore the persisted Blind row");
    const auto initialRawAccuracy           = rawAccuracy() + 17;
    session->character->parameters.hp       = 100;
    session->character->parameters.hpMax    = 100;
    session->character->parameters.mp       = 50;
    session->character->parameters.mpMax    = 50;
    session->character->parameters.tp       = 0;
    session->character->parameters.strength = 246;
    session->strength                       = 246;

    bahamut::map::MapLuaItemEntry mainHandItem;
    mainHandItem.itemId            = kMainHandItemId;
    mainHandItem.damageIntervalMs  = 2900U;
    mainHandItem.weaponDamagePower = 11U;
    luaRuntime.itemData            = mainHandItem;
    session->character->activeEquipment.entries.clear();
    std::uint64_t              mainHandServerItemId = 0;
    std::optional<std::size_t> mainHandNormalItemIndex;
    for (const bahamut::map::CharacterItemPackage& package : session->character->itemPackages)
    {
        if (package.packageId != bahamut::map::kCharacterItemPackageNormal)
        {
            continue;
        }
        for (std::size_t index = 0; index < package.items.size(); ++index)
        {
            if (package.items[index].itemId == kMainHandItemId)
            {
                mainHandServerItemId    = package.items[index].serverItemId;
                mainHandNormalItemIndex = index;
                break;
            }
        }
        break;
    }
    BAHAMUT_REQUIRE((mainHandServerItemId != 0 && mainHandNormalItemIndex.has_value()), "auto-attack test should resolve the owned main-hand instance");
    bahamut::map::CharacterEquipmentEntry mainHand;
    mainHand.equipSlot       = 0U;
    mainHand.serverItemId    = mainHandServerItemId;
    mainHand.itemId          = kMainHandItemId;
    mainHand.normalItemIndex = mainHandNormalItemIndex;
    session->character->activeEquipment.entries.push_back(mainHand);
    std::optional<std::size_t> arrowNormalItemIndex;
    for (const bahamut::map::CharacterItemPackage& package : session->character->itemPackages)
    {
        if (package.packageId != bahamut::map::kCharacterItemPackageNormal)
        {
            continue;
        }
        for (std::size_t index = 0; index < package.items.size(); ++index)
        {
            if (package.items[index].serverItemId == kArrowServerItemId)
            {
                arrowNormalItemIndex = index;
                break;
            }
        }
        break;
    }
    BAHAMUT_REQUIRE(arrowNormalItemIndex.has_value(), "auto-attack test should resolve the owned arrow stack");
    bahamut::map::CharacterEquipmentEntry pack;
    pack.equipSlot       = 5U;
    pack.serverItemId    = kArrowServerItemId;
    pack.itemId          = kArrowItemId;
    pack.normalItemIndex = arrowNormalItemIndex;
    session->character->activeEquipment.entries.push_back(pack);

    constexpr std::uint32_t kMobActorId = 0x900;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001;
    mob.hpMax                           = 500;
    mob.hp                              = 500;
    mob.evasion                         = 68;
    mob.defense                         = 4;
    mob.vitality                        = 6;
    mob.isHostile                       = true;

    session->isAutoAttackEnabled        = true;
    session->attackTarget               = kMobActorId;
    session->character->actorState      = bahamut::protocol::map::kSetActorStateActive;
    luaRuntime.playerBattleActionAmount = 10U;

    const bahamut::map::MapBattleCommandTickResult earlyTickResult =
        runtime.TickBattleCommandsAt(0x100, 2899U);
    const bahamut::map::MapBattleCommandTickResult tickResult =
        runtime.TickBattleCommandsAt(0x100, 2900U);

    const std::optional<std::size_t> resultRowIndex = FindOpcodeIndex(
        tickResult.clientSends, bahamut::protocol::MapServerOpcode::CommandResultX01);
    const bool rowHasHitTextAndEffect =
        resultRowIndex.has_value() &&
        ReadUInt16At(
            tickResult.clientSends[*resultRowIndex].payload,
            bahamut::protocol::map::kCommandResultX01TextIdOffset) == 30301U &&
        ReadUInt32At(
            tickResult.clientSends[*resultRowIndex].payload,
            bahamut::protocol::map::kCommandResultX01EffectIdOffset) == 0x08000608U;

    const std::optional<bahamut::protocol::SubPacket> defenderSync =
        FindStateAtQuicklyForAll(tickResult.clientSends, kMobActorId);
    const std::optional<bahamut::protocol::SubPacket> attackerSync =
        FindStateAtQuicklyForAll(tickResult.clientSends, 0x100);
    const bool dispatchStatsMatch =
        luaRuntime.playerDispatchStats.size() == 1U &&
        luaRuntime.playerDispatchStats.front().sourceAccuracy == 88U &&
        luaRuntime.playerDispatchStats.front().targetEvasion == 68U &&
        luaRuntime.playerDispatchStats.front().sourceWeaponDamagePower == 11U &&
        luaRuntime.playerDispatchStats.front().targetDefense == 4U &&
        luaRuntime.playerDispatchStats.front().targetVitality == 6U &&
        luaRuntime.playerDispatchStats.front().sourceStrength == 246U &&
        luaRuntime.playerDispatchStats.front().sourceWeaponDelayMs == 2900U;
    BAHAMUT_REQUIRE(runtime.RemoveActorStatusEffect(0x100, 0x100, 223007U).Succeeded(), "auto-attack should remove its Blind row");
    BAHAMUT_REQUIRE(rawAccuracy() == initialRawAccuracy, "Blind loss must restore the raw accuracy");
    luaRuntime.playerBattleActionAmount = 0U;
    const bahamut::map::MapBattleCommandTickResult missTickResult =
        runtime.TickBattleCommandsAt(0x100, 5800U);
    const bool accuracyRestoredAfterBlind =
        luaRuntime.playerDispatchStats.size() == 2U &&
        luaRuntime.playerDispatchStats[1].sourceAccuracy == 105U;
    const std::optional<bahamut::protocol::SubPacket> missAttackerSync =
        FindStateAtQuicklyForAll(missTickResult.clientSends, 0x100);
    luaRuntime.itemData->damageIntervalMs = 0U;
    luaRuntime.playerBattleActionAmount.reset();
    const std::uint32_t                            hpBeforeNoResult = mob.hp;
    const bahamut::map::MapBattleCommandTickResult defaultDelayEarlyTickResult =
        runtime.TickBattleCommandsAt(0x100, 8799U);
    const bahamut::map::MapBattleCommandTickResult noResultTickResult =
        runtime.TickBattleCommandsAt(0x100, 8800U);
    const bool noResultPresentation =
        CountOpcode(noResultTickResult.clientSends,
                    bahamut::protocol::MapServerOpcode::CommandResultX00) == 1U;
    const bool originalNoResultDamage = mob.hp == hpBeforeNoResult;
    const bool originalTpGain         = session->character->parameters.tp == 290U;

    mob.position                        = { 8.000, 0.000, 0.000, 0.000 };
    luaRuntime.playerBattleActionAmount = 10U;
    const std::uint64_t attackClockBeforeRangeRefusal =
        session->activeBattleCommand.LastAttackAt();
    const std::uint32_t hpBeforeRangeRefusal = mob.hp;
    const std::size_t   dispatchCountBeforeRangeRefusal =
        luaRuntime.playerDispatchStats.size();
    const std::uint16_t                            tpBeforeRangeRefusal = session->character->parameters.tp;
    const bahamut::map::MapBattleCommandTickResult rangeRefusal =
        runtime.TickBattleCommandsAt(0x100, 11800U);
    const bool rangeRefusedWithoutEffects =
        rangeRefusal.clientSends.empty() &&
        luaRuntime.playerDispatchStats.size() == dispatchCountBeforeRangeRefusal &&
        mob.hp == hpBeforeRangeRefusal &&
        session->character->parameters.tp == tpBeforeRangeRefusal &&
        attackClockBeforeRangeRefusal == 8800U &&
        session->activeBattleCommand.LastAttackAt() == 8800U;
    mob.position                      = { 0.000, 0.000, 0.000, 0.000 };
    luaRuntime.playerBattleActionCrit = true;
    const bahamut::map::MapBattleCommandTickResult returnToRange =
        runtime.TickBattleCommandsAt(0x100, 11801U);
    luaRuntime.playerBattleActionCrit             = false;
    const std::optional<std::size_t> critRowIndex = FindOpcodeIndex(
        returnToRange.clientSends, bahamut::protocol::MapServerOpcode::CommandResultX01);
    const bool critRowHasCritTextAndEffect =
        critRowIndex.has_value() &&
        ReadUInt16At(
            returnToRange.clientSends[*critRowIndex].payload,
            bahamut::protocol::map::kCommandResultX01TextIdOffset) == 30302U &&
        ReadUInt32At(
            returnToRange.clientSends[*critRowIndex].payload,
            bahamut::protocol::map::kCommandResultX01EffectIdOffset) == 0x0800060BU;

    const auto setMainHandItem = [&](const std::uint32_t itemId)
    {
        for (bahamut::map::CharacterItemPackage& package : session->character->itemPackages)
        {
            if (package.packageId != bahamut::map::kCharacterItemPackageNormal)
            {
                continue;
            }
            for (bahamut::map::CharacterInventoryItem& item : package.items)
            {
                if (item.serverItemId == kMainHandServerItemId)
                {
                    item.itemId = itemId;
                }
            }
            break;
        }
        session->character->activeEquipment.entries.front().itemId = itemId;
        luaRuntime.itemData->itemId                                = itemId;
    };

    constexpr std::uint32_t kRangedItemId = 4070001U;
    setMainHandItem(kRangedItemId);
    session->character->position.rotation = std::numbers::pi / 2.0;
    mob.position                          = { 25.000, 0.000, 0.000, 0.000 };
    session->statusEffects.RemoveAll();
    const std::uint64_t attackClockBeforeFarshot =
        session->activeBattleCommand.LastAttackAt();
    const bahamut::map::MapBattleCommandTickResult rangedRefusal =
        runtime.TickBattleCommandsAt(0x100, 14801U);
    const bool rangedRefusedBeforeFarshot =
        rangedRefusal.clientSends.empty() &&
        session->activeBattleCommand.LastAttackAt() == attackClockBeforeFarshot;
    bahamut::map::StatusEffect farshot;
    farshot.id = bahamut::map::ToEffectId(223103U);
    session->statusEffects.Add(farshot);
    const bahamut::map::MapBattleCommandTickResult farshotSwing =
        runtime.TickBattleCommandsAt(0x100, 14802U);
    const bool farshotValid =
        farshotSwing.Succeeded() && session->activeBattleCommand.LastAttackAt() == 14800U;

    const auto exerciseCategory = [&](const std::uint32_t itemId,
                                      const double        range,
                                      const std::uint64_t boundaryAt)
    {
        setMainHandItem(itemId);
        session->statusEffects.RemoveAll();
        session->character->position.rotation = std::numbers::pi / 2.0;
        // Reach is surface to surface: the boundary sits both body radii out.
        const double bodies                                             = bahamut::map::battle::BodyRadius(*session) + bahamut::map::battle::BodyRadius(mob);
        mob.position                                                    = { range + bodies - 1e-9, 0.000, 0.000, 0.000 };
        luaRuntime.playerBattleActionAmount                             = 10U;
        const std::size_t                              dispatchBefore   = luaRuntime.playerDispatchStats.size();
        const std::uint32_t                            hpBefore         = mob.hp;
        const std::uint64_t                            expectedAttackAt = session->activeBattleCommand.LastAttackAt() + 3000U;
        const bahamut::map::MapBattleCommandTickResult boundary =
            runtime.TickBattleCommandsAt(0x100, boundaryAt);
        // Every boundary lies beyond melee reach, where only a bow plays the shot motion.
        const std::optional<std::size_t> boundaryRow =
            FindOpcodeIndex(boundary.clientSends, bahamut::protocol::MapServerOpcode::CommandResultX01);
        const bool validAtBoundary =
            boundary.Succeeded() && !boundary.clientSends.empty() &&
            luaRuntime.playerDispatchStats.size() == dispatchBefore + 1U &&
            mob.hp < hpBefore &&
            session->activeBattleCommand.LastAttackAt() == expectedAttackAt &&
            boundaryRow.has_value() &&
            ReadUInt32At(boundary.clientSends[*boundaryRow].payload, bahamut::protocol::map::kCommandResultAnimationOffset) ==
                (itemId / 10000U == 407U ? 0x11001000U : 0x19001000U);
        const std::uint64_t attackClock   = session->activeBattleCommand.LastAttackAt();
        const std::size_t   dispatchAfter = luaRuntime.playerDispatchStats.size();
        const std::uint32_t hpAfter       = mob.hp;
        const std::uint16_t tpAfter       = session->character->parameters.tp;
        mob.position                      = { range + bodies + 0.001, 0.000, 0.000, 0.000 };
        const bahamut::map::MapBattleCommandTickResult outside =
            runtime.TickBattleCommandsAt(0x100, boundaryAt + 3000U);
        const bool refusedOutside =
            outside.clientSends.empty() &&
            luaRuntime.playerDispatchStats.size() == dispatchAfter &&
            mob.hp == hpAfter &&
            session->character->parameters.tp == tpAfter &&
            session->activeBattleCommand.LastAttackAt() == attackClock;
        return validAtBoundary && refusedOutside;
    };

    std::uint64_t nextCategoryAt = 17803U;
    const bool    categoryRanges =
        exerciseCategory(4080001U, 6.0, nextCategoryAt) &&
        (nextCategoryAt += 3001U, exerciseCategory(4070001U, 20.0, nextCategoryAt)) &&
        (nextCategoryAt += 3001U, exerciseCategory(4090001U, 20.0, nextCategoryAt)) &&
        (nextCategoryAt += 3001U, exerciseCategory(4050001U, 20.0, nextCategoryAt)) &&
        (nextCategoryAt += 3001U, exerciseCategory(3910001U, 20.0, nextCategoryAt)) &&
        (nextCategoryAt += 3001U, exerciseCategory(kMainHandItemId, 5.0, nextCategoryAt));

    // Within melee reach a bow swings with the shared auto-attack motion.
    setMainHandItem(kRangedItemId);
    session->statusEffects.RemoveAll();
    session->character->position.rotation = std::numbers::pi / 2.0;
    mob.position                          = { 2.000, 0.000, 0.000, 0.000 };
    nextCategoryAt += 3001U;
    const bahamut::map::MapBattleCommandTickResult bowMeleeSwing =
        runtime.TickBattleCommandsAt(0x100, nextCategoryAt);
    const std::optional<std::size_t> bowMeleeRow =
        FindOpcodeIndex(bowMeleeSwing.clientSends, bahamut::protocol::MapServerOpcode::CommandResultX01);
    const bool bowMeleeUsesSharedMotion =
        bowMeleeRow.has_value() &&
        ReadUInt32At(bowMeleeSwing.clientSends[*bowMeleeRow].payload, bahamut::protocol::map::kCommandResultAnimationOffset) == 0x19001000U;

    setMainHandItem(kMainHandItemId);
    session->statusEffects.RemoveAll();
    session->character->position.rotation                                 = std::numbers::pi / 2.0;
    mob.position                                                          = { 4.000, 5.000, 0.000, 0.000 };
    const std::uint64_t                            heightBoundaryAt       = nextCategoryAt + 3001U;
    const std::size_t                              dispatchBeforeHeight   = luaRuntime.playerDispatchStats.size();
    const std::uint32_t                            hpBeforeHeight         = mob.hp;
    const std::uint16_t                            tpBeforeHeight         = session->character->parameters.tp;
    const std::uint64_t                            expectedHeightAttackAt = session->activeBattleCommand.LastAttackAt() + 3000U;
    const bahamut::map::MapBattleCommandTickResult heightBoundary =
        runtime.TickBattleCommandsAt(0x100, heightBoundaryAt);
    const bool heightBoundaryValid =
        heightBoundary.Succeeded() && !heightBoundary.clientSends.empty() &&
        luaRuntime.playerDispatchStats.size() == dispatchBeforeHeight + 1U &&
        mob.hp < hpBeforeHeight &&
        session->character->parameters.tp > tpBeforeHeight &&
        session->activeBattleCommand.LastAttackAt() == expectedHeightAttackAt;
    const std::size_t   dispatchAfterHeight = luaRuntime.playerDispatchStats.size();
    const std::uint32_t hpAfterHeight       = mob.hp;
    const std::uint16_t tpAfterHeight       = session->character->parameters.tp;
    mob.position.y                          = 5.000001;
    const bahamut::map::MapBattleCommandTickResult heightRefusal =
        runtime.TickBattleCommandsAt(0x100, heightBoundaryAt + 3000U);
    const bool heightRefusedWithoutEffects =
        heightRefusal.clientSends.empty() &&
        luaRuntime.playerDispatchStats.size() == dispatchAfterHeight &&
        mob.hp == hpAfterHeight &&
        session->character->parameters.tp == tpAfterHeight &&
        session->activeBattleCommand.LastAttackAt() == expectedHeightAttackAt;

    const auto noAutomaticAmmunitionDebit = [&]
    {
        const bahamut::map::CharacterInventoryItem* arrow = nullptr;
        for (const bahamut::map::CharacterItemPackage& package : session->character->itemPackages)
        {
            if (package.packageId != bahamut::map::kCharacterItemPackageNormal)
            {
                continue;
            }
            for (const bahamut::map::CharacterInventoryItem& item : package.items)
            {
                if (item.serverItemId == kArrowServerItemId)
                {
                    arrow = &item;
                    break;
                }
            }
            break;
        }
        const auto packAfter = std::find_if(
            session->character->activeEquipment.entries.begin(),
            session->character->activeEquipment.entries.end(),
            [](const bahamut::map::CharacterEquipmentEntry& entry)
            {
                return entry.equipSlot == 5U;
            });
        return arrow != nullptr && arrow->quantity == kArrowQuantity &&
               packAfter != session->character->activeEquipment.entries.end() &&
               packAfter->serverItemId == kArrowServerItemId &&
               packAfter->itemId == kArrowItemId &&
               packAfter->normalItemIndex == arrowNormalItemIndex;
    }();

    BAHAMUT_REQUIRE((earlyTickResult.Succeeded() && earlyTickResult.clientSends.empty()), "player auto-attack should remain gated before weapon delay elapses");
    BAHAMUT_REQUIRE(tickResult.Succeeded(), "player auto-attack tick should succeed");
    BAHAMUT_REQUIRE(dispatchStatsMatch, "player auto-attack should dispatch projected accuracy and target evasion");
    BAHAMUT_REQUIRE(accuracyRestoredAfterBlind, "the next native dispatch should restore accuracy 105 after Blind loss");
    BAHAMUT_REQUIRE(rowHasHitTextAndEffect, "auto-attack CommandResultX01 row should carry Hit textId 30301 and effectId 0x08000608");
    BAHAMUT_REQUIRE(critRowHasCritTextAndEffect, "a crit auto-attack row should carry textId 30302 and effectId 0x0800060b");
    BAHAMUT_REQUIRE(defenderSync.has_value(), "a landed swing should sync the defender's stateAtQuicklyForAll");
    BAHAMUT_REQUIRE(attackerSync.has_value(), "a player attacker should always sync stateAtQuicklyForAll");
    BAHAMUT_REQUIRE(ReadUInt16At(attackerSync->payload, kStateAtQuicklyForAllTpOffset) == 290U, "attacker stateAtQuicklyForAll should carry delay_ms / 10 from the 2.9-second weapon");
    BAHAMUT_REQUIRE(originalTpGain, "attacker session TP should increase by delay_ms / 10");
    BAHAMUT_REQUIRE(missTickResult.Succeeded(), "player miss tick should succeed");
    BAHAMUT_REQUIRE(missAttackerSync.has_value(), "a missed player swing should still sync stateAtQuicklyForAll");
    BAHAMUT_REQUIRE(ReadUInt16At(missAttackerSync->payload, kStateAtQuicklyForAllTpOffset) == 290U, "a missed player swing should leave attacker TP unchanged");
    BAHAMUT_REQUIRE(originalTpGain, "a missed player swing should grant no attacker TP");
    BAHAMUT_REQUIRE((defaultDelayEarlyTickResult.Succeeded() && defaultDelayEarlyTickResult.clientSends.empty()), "invalid weapon delay should remain gated before the 3000ms fallback");
    BAHAMUT_REQUIRE((noResultTickResult.Succeeded() && noResultPresentation), "a player auto-attack without a Lua result should emit animation-only presentation");
    BAHAMUT_REQUIRE(originalNoResultDamage, "a player auto-attack without a Lua result should deal no damage");
    BAHAMUT_REQUIRE(rangeRefusedWithoutEffects, "an out-of-range player swing should preserve its clock and effects");
    BAHAMUT_REQUIRE(returnToRange.Succeeded(), "a player should swing after returning to range");
    BAHAMUT_REQUIRE(rangedRefusedBeforeFarshot, "a ranged category should retain its base range before Farshot");
    BAHAMUT_REQUIRE(farshotValid, "Farshot should extend a ranged automatic swing to 30 yalms");
    BAHAMUT_REQUIRE(categoryRanges, "lance, bow, gun, long-range, throw, and normal ranges should admit boundaries with their motion and refuse outside");
    BAHAMUT_REQUIRE(bowMeleeUsesSharedMotion, "a bow swing within melee reach should keep the shared auto-attack animation");
    BAHAMUT_REQUIRE((heightBoundaryValid && heightRefusedWithoutEffects), "height 5 should admit and height above 5 should refuse without effects");
    BAHAMUT_REQUIRE(noAutomaticAmmunitionDebit, "automatic spatial admission should not debit ammunition");
}

TEST_CASE("Player auto attack TP gain uses the base delay under Rampage", "[map][map-runtime-mob]")
{
    constexpr std::uint32_t     kMainHandItemId       = 6001U;
    constexpr std::uint64_t     kMainHandServerItemId = 7100U;
    bahamut::map::CharacterCore character             = MakeCharacter();
    character.statusEffects.clear();
    for (bahamut::map::CharacterItemPackage& package : character.itemPackages)
    {
        if (package.packageId == bahamut::map::kCharacterItemPackageNormal)
        {
            package.items.push_back({ kMainHandServerItemId, kMainHandItemId, 1, 1 });
            break;
        }
    }
    PrimedMapRuntime<ProductionHookMobBattleRuntime> primed(std::move(character));
    auto& [characterFixture, zoneRegistry, luaRuntime, runtime] = primed;

    bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "base-delay TP test session should resolve");
    session->character->parameters.hp    = 100;
    session->character->parameters.hpMax = 100;
    session->character->parameters.tp    = 0;

    bahamut::map::MapLuaItemEntry mainHandItem;
    mainHandItem.itemId            = kMainHandItemId;
    mainHandItem.damageIntervalMs  = 3000U;
    mainHandItem.weaponDamagePower = 11U;
    luaRuntime.itemData            = mainHandItem;
    bahamut::map::CharacterEquipmentEntry mainHand;
    mainHand.equipSlot    = 0U;
    mainHand.serverItemId = kMainHandServerItemId;
    mainHand.itemId       = kMainHandItemId;
    session->character->activeEquipment.entries.clear();
    session->character->activeEquipment.entries.push_back(mainHand);

    // Two Rampage stacks cut the 3000ms swing to 2800ms; TP still follows 3000ms.
    bahamut::map::StatusEffect rampage;
    rampage.id    = bahamut::map::ToEffectId(static_cast<std::uint32_t>(bahamut::StatusEffect::Rampage2));
    rampage.extra = 2U;
    session->statusEffects.Add(rampage);
    BAHAMUT_REQUIRE(
        bahamut::map::StatusAdjustedAttackDelay(3000U, session->statusEffects) == 2800U,
        "two Rampage stacks should shorten the swing delay to 2800ms");

    constexpr std::uint32_t kMobActorId = 0x900;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001;
    mob.hpMax                           = 500;
    mob.hp                              = 500;
    mob.isHostile                       = true;

    session->isAutoAttackEnabled        = true;
    session->attackTarget               = kMobActorId;
    session->character->actorState      = bahamut::protocol::map::kSetActorStateActive;
    luaRuntime.playerBattleActionAmount = 10U;

    const bahamut::map::MapBattleCommandTickResult earlyTickResult =
        runtime.TickBattleCommandsAt(0x100, 2799U);
    const bahamut::map::MapBattleCommandTickResult tickResult =
        runtime.TickBattleCommandsAt(0x100, 2800U);

    BAHAMUT_REQUIRE((earlyTickResult.Succeeded() && earlyTickResult.clientSends.empty()), "the swing should stay gated until the Rampage-adjusted 2800ms");
    BAHAMUT_REQUIRE((tickResult.Succeeded() && mob.hp < 500U), "the swing should land at the adjusted delay");
    BAHAMUT_REQUIRE(session->character->parameters.tp == 300U, "landed swing TP should be base delay_ms / 10, not the 280 from the adjusted delay");
}

// Story allies carry setMod 132 -50 and 114 1: the swing reaches combat at half
// the multiplier, the HP floor holds under lethal damage, and the hit does not
// touch the mob-modifier store that feeds spikes and counter damage.
TEST_CASE("Content ally damage percent halves the swing and the HP floor holds", "[map][map-runtime-mob]")
{
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
    auto& [characterFixture, zoneRegistry, luaRuntime, runtime] = primed;

    bahamut::map::MapSession* player = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((player != nullptr && player->character.has_value()), "ally damage test session should resolve");
    player->character->parameters.hp    = 100;
    player->character->parameters.hpMax = 100;

    constexpr std::uint32_t kMobActorId = 0x902;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001;
    mob.hpMax                           = 500;
    mob.hp                              = 500;
    mob.position                        = { 1.300, 0.000, 0.000, 0.000 };
    mob.homePosition                    = mob.position;
    mob.combatDelayMs                   = 4200U;
    mob.combatDamageMultiplier          = 1.0;
    mob.level                           = 30U;
    mob.currentAIState                  = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100, 100.0);
    mob.lastTickMillis               = 2900;
    luaRuntime.mobBattleActionAmount = 10U;

    const auto makeSetMod = [](std::uint32_t modifierId, std::int32_t value)
    {
        bahamut::map::MapLuaRuntimeAction action;
        action.kind          = bahamut::map::MapLuaRuntimeActionKind::ContentActorSetMod;
        action.actorId       = kMobActorId;
        action.modifierId    = modifierId;
        action.modifierValue = value;
        return action;
    };
    luaRuntime.eventRuntimeActions = { makeSetMod(132U, -50), makeSetMod(114U, 1) };
    const std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x200, kEventOwnerActorId, 0x400, 0x500, 2, "talkDefault", { 0x0F });
    BAHAMUT_REQUIRE(eventStart.has_value(), "ally damage EventStart should build");
    BAHAMUT_REQUIRE(ProcessClientPacket(runtime, *eventStart).Succeeded(), "ally setMod batch should process");

    const bahamut::map::MapMobTickResult tickResult = runtime.TickMobAt(kMobActorId, 4200U);
    BAHAMUT_REQUIRE(tickResult.Succeeded(), "ally swing tick should succeed");
    BAHAMUT_REQUIRE((luaRuntime.mobDispatchStats.size() == 1U && luaRuntime.mobDispatchStats.front().sourceCombatDamageMultiplier == 0.5), "setMod 132 -50 should halve the multiplier the swing dispatches");
    BAHAMUT_REQUIRE(player->character->parameters.hp == 90U, "the swing should still land its Lua amount");
    BAHAMUT_REQUIRE((mob.mobModifiers.find(132U) == mob.mobModifiers.end()), "setMod 132 should not write the counter damage modifier store");

    const bahamut::map::MapMobDamageResult overkill = runtime.DamageMob(kMobActorId, 0x100, 9999);
    BAHAMUT_REQUIRE(overkill.Succeeded(), "lethal damage on a floored ally should succeed");
    BAHAMUT_REQUIRE((mob.hp == 1U && mob.currentAIState != bahamut::map::MobAIState::Dead), "the HP floor should hold at 1 under lethal damage");
    const bahamut::map::MapMobTickResult afterFloor = runtime.TickMobAt(kMobActorId, 8400U);
    BAHAMUT_REQUIRE((afterFloor.Succeeded() && mob.hp == 1U), "a floored ally should survive the next combat tick");
}

TEST_CASE("Mob auto attack grants defender TP and state sync", "[map][map-runtime-mob]")
{
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
    auto& [characterFixture, zoneRegistry, luaRuntime, runtime] = primed;

    bahamut::map::MapSession* player = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((player != nullptr && player->character.has_value()), "defender TP test session should resolve");
    player->character->parameters.hp             = 100;
    player->character->parameters.hpMax          = 100;
    player->character->parameters.tp             = 0;
    player->character->parameters.mainSkillLevel = 17;
    player->defense                              = 3U;
    player->vitality                             = 5U;

    constexpr std::uint32_t kMobActorId = 0x901;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001;
    mob.hpMax                           = 500;
    mob.hp                              = 500;
    mob.accuracy                        = 81;
    // At its melee stop (body radii 0.5 + 0.3 plus the 0.5 gap) the mob only turns.
    mob.position               = { 1.300, 0.000, 0.000, 0.000 };
    mob.homePosition           = mob.position;
    mob.combatDelayMs          = 4200U;
    mob.combatDamageMultiplier = 0.5;
    // Thirteen levels above the defender: the swing must not stack the
    // native level-delta multiplier on the Lua level factor.
    mob.level          = 30U;
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100, 100.0);
    mob.lastTickMillis               = 2900;
    luaRuntime.mobBattleActionAmount = 10U;

    const std::uint32_t                   playerHpBeforeDelay       = player->character->parameters.hp;
    const std::uint16_t                   playerTpBeforeDelay       = player->character->parameters.tp;
    const std::uint16_t                   mobTpBeforeDelay          = mob.tp;
    const std::size_t                     dispatchCountBeforeDelay  = luaRuntime.mobDispatchStats.size();
    const std::uint64_t                   lastAttackAtBeforeDelay   = mob.activeBattleCommand.LastAttackAt();
    const bahamut::map::CharacterPosition mobPositionBeforeDelay    = mob.position;
    const bahamut::map::CharacterPosition playerPositionBeforeDelay = player->character->position;
    const bahamut::map::MapMobTickResult  earlyTickResult =
        runtime.TickMobAt(kMobActorId, 4199U);
    const std::vector<bahamut::protocol::SubPacket> earlyMoves =
        MovesFrom(earlyTickResult.clientSends, kMobActorId);
    const bool earlyFacingOnly =
        earlyMoves.size() == 1U &&
        earlyTickResult.clientSends.size() == earlyMoves.size() &&
        IsStationaryFacingPacket(
            earlyMoves.front(),
            kMobActorId,
            mobPositionBeforeDelay,
            playerPositionBeforeDelay);
    const bool earlyAttackWasGated =
        earlyTickResult.Succeeded() &&
        CountOpcode(earlyTickResult.clientSends,
                    bahamut::protocol::MapServerOpcode::CommandResultX00) == 0U &&
        CountOpcode(earlyTickResult.clientSends,
                    bahamut::protocol::MapServerOpcode::CommandResultX01) == 0U &&
        player->character->parameters.hp == playerHpBeforeDelay &&
        player->character->parameters.tp == playerTpBeforeDelay && mob.tp == mobTpBeforeDelay &&
        luaRuntime.mobDispatchStats.size() == dispatchCountBeforeDelay &&
        mob.activeBattleCommand.LastAttackAt() == lastAttackAtBeforeDelay;
    // An off-hand shield sets CAN_BLOCK and adds its sheet effect rate and
    // magnitude to BLOCK_RATE and BLOCK for a player defender.
    constexpr std::uint64_t       kShieldServerItemId = 0x7001U;
    bahamut::map::MapLuaItemEntry shield;
    shield.itemId                                   = 4100502U;
    shield.effectRate                               = 31;
    shield.effectMagnitude                          = 25;
    luaRuntime.itemData                             = shield;
    bahamut::map::CharacterItemPackage* normalItems = nullptr;
    for (bahamut::map::CharacterItemPackage& itemPackage : player->character->itemPackages)
    {
        if (itemPackage.packageId == bahamut::map::kCharacterItemPackageNormal)
        {
            normalItems = &itemPackage;
            break;
        }
    }
    if (normalItems == nullptr)
    {
        normalItems            = &player->character->itemPackages.emplace_back();
        normalItems->packageId = bahamut::map::kCharacterItemPackageNormal;
    }
    normalItems->items.push_back({ kShieldServerItemId, shield.itemId, 1U });
    player->character->activeEquipment.entries.push_back({ 1U, kShieldServerItemId, shield.itemId });
    player->actorModifiers.push_back({ player->character->id, 40U, 12 });
    luaRuntime.mobBattleActionCrit = true;
    const bahamut::map::MapMobTickResult tickResult =
        runtime.TickMobAt(kMobActorId, 4200U);
    luaRuntime.mobBattleActionCrit                   = false;
    const std::uint32_t              hpAfterSwing    = player->character->parameters.hp;
    const std::optional<std::size_t> mobCritRowIndex = FindOpcodeIndex(
        tickResult.clientSends, bahamut::protocol::MapServerOpcode::CommandResultX01);
    const bool mobCritRowFlagged =
        mobCritRowIndex.has_value() &&
        ReadUInt16At(
            tickResult.clientSends[*mobCritRowIndex].payload,
            bahamut::protocol::map::kCommandResultX01TextIdOffset) == 30302U &&
        ReadUInt32At(
            tickResult.clientSends[*mobCritRowIndex].payload,
            bahamut::protocol::map::kCommandResultX01EffectIdOffset) == 0x0800060BU;

    const std::optional<bahamut::protocol::SubPacket> defenderSync =
        FindStateAtQuicklyForAll(tickResult.clientSends, 0x100);
    const std::optional<bahamut::protocol::SubPacket> attackerSync =
        FindStateAtQuicklyForAll(tickResult.clientSends, kMobActorId);
    const bool dispatchStatsMatch =
        luaRuntime.mobDispatchStats.size() == 1U &&
        luaRuntime.mobDispatchStats.front().sourceAccuracy == 81U &&
        luaRuntime.mobDispatchStats.front().targetEvasion == 105U &&
        luaRuntime.mobDispatchStats.front().targetDefense == 3U &&
        luaRuntime.mobDispatchStats.front().targetVitality == 5U &&
        luaRuntime.mobDispatchStats.front().sourceWeaponDelayMs == 4200U &&
        luaRuntime.mobDispatchStats.front().sourceCombatDamageMultiplier == 0.5 &&
        luaRuntime.mobDispatchStats.front().targetCanBlock &&
        luaRuntime.mobDispatchStats.front().targetBlockRate == 43 &&
        luaRuntime.mobDispatchStats.front().targetBlockReduction == 25;
    luaRuntime.mobBattleActionAmount = 0U;
    const bahamut::map::MapMobTickResult missTickResult =
        runtime.TickMobAt(kMobActorId, 8400U);
    luaRuntime.mobBattleActionProducesResult              = false;
    const std::uint32_t                  hpBeforeNoResult = player->character->parameters.hp;
    const bahamut::map::MapMobTickResult noResultTickResult =
        runtime.TickMobAt(kMobActorId, 12600U);
    const bool noResultPresentation =
        CountOpcode(noResultTickResult.clientSends,
                    bahamut::protocol::MapServerOpcode::CommandResultX00) == 1U;

    // TP gain: ceil(k(17) * 10) with k(17) = 0.827 * e^(0.065 * 9).
    constexpr std::uint16_t kExpectedTpGain = 15U;

    // Runs last in the result chain: the extra swings change TP and HP.
    const auto defendedRowsMap = [&]()
    {
        luaRuntime.mobBattleActionProducesResult = true;
        luaRuntime.mobBattleActionAmount         = 5U;
        const auto defendedRow                   = [&](std::uint8_t code, std::uint64_t atMillis)
        {
            luaRuntime.mobBattleActionDefense              = code;
            const bahamut::map::MapMobTickResult defended  = runtime.TickMobAt(kMobActorId, atMillis);
            luaRuntime.mobBattleActionDefense              = 0U;
            const std::optional<std::size_t> defendedIndex = FindOpcodeIndex(
                defended.clientSends, bahamut::protocol::MapServerOpcode::CommandResultX01);
            if (!defendedIndex.has_value())
            {
                return std::pair<std::uint16_t, std::uint32_t>{ 0U, 0U };
            }
            const auto& payload = defended.clientSends[*defendedIndex].payload;
            return std::pair{ ReadUInt16At(payload, bahamut::protocol::map::kCommandResultX01TextIdOffset),
                              ReadUInt32At(payload, bahamut::protocol::map::kCommandResultX01EffectIdOffset) };
        };
        const auto parried = defendedRow(3U, 16800U);
        const auto blocked = defendedRow(2U, 21000U);
        return parried.first == 30308U && parried.second == 0x08000E04U &&
               blocked.first == 30306U && blocked.second == 0x08001004U;
    };

    BAHAMUT_REQUIRE(mobCritRowFlagged, "a crit mob auto-attack row should carry textId 30302 and effectId 0x0800060b");
    BAHAMUT_REQUIRE(earlyAttackWasGated, "mob auto-attack should remain gated before combat_delay elapses");
    BAHAMUT_REQUIRE(earlyFacingOnly, "a pre-delay in-range mob may send only its stationary facing update");
    BAHAMUT_REQUIRE(tickResult.Succeeded(), "mob auto-attack tick should succeed");
    BAHAMUT_REQUIRE(dispatchStatsMatch, "mob auto-attack should dispatch accuracy, evasion, delay, combat_dmg_mult and shield block stats");
    BAHAMUT_REQUIRE(hpAfterSwing == 90U, "a higher-level mob swing should land its Lua amount without the native level-delta multiplier");
    BAHAMUT_REQUIRE(player->character->parameters.tp == kExpectedTpGain, "a landed mob swing should grant the defender TP formula gain");
    BAHAMUT_REQUIRE(defenderSync.has_value(), "a landed mob swing should sync the defender's stateAtQuicklyForAll");
    BAHAMUT_REQUIRE(ReadUInt16At(defenderSync->payload, kStateAtQuicklyForAllTpOffset) == kExpectedTpGain, "defender stateAtQuicklyForAll should carry the freshly gained TP");
    BAHAMUT_REQUIRE(attackerSync.has_value(), "a landed mob swing should sync the attacker stateAtQuicklyForAll");
    BAHAMUT_REQUIRE(ReadUInt16At(attackerSync->payload, kStateAtQuicklyForAllTpOffset) == 300U, "mob attacker stateAtQuicklyForAll should carry the flat 300 swing TP");
    BAHAMUT_REQUIRE(mob.tp == 300U, "a landed mob swing should add 300 TP regardless of its 4200 ms delay");
    BAHAMUT_REQUIRE(missTickResult.Succeeded(), "mob miss tick should succeed");
    BAHAMUT_REQUIRE(mob.tp == 300U, "a missed mob swing should grant no attacker TP");
    BAHAMUT_REQUIRE(player->character->parameters.tp == kExpectedTpGain, "a missed mob swing should grant no defender TP");
    BAHAMUT_REQUIRE((noResultTickResult.Succeeded() && noResultPresentation), "a mob auto-attack without a Lua result should emit animation-only presentation");
    BAHAMUT_REQUIRE(player->character->parameters.hp == hpBeforeNoResult, "a mob auto-attack without a Lua result should deal no damage");
    BAHAMUT_REQUIRE((mob.tp == 300U && player->character->parameters.tp == kExpectedTpGain), "a mob auto-attack without a Lua result should grant no TP");
    BAHAMUT_REQUIRE(defendedRowsMap(), "parry and block codes should map to text 30308 and 30306 with their effect bits");
}

TEST_CASE("Mob landed swing grants attacker TP unless it assists players", "[map][map-runtime-mob]")
{
    for (const bool assists : { false, true })
    {
        PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
        auto& [characterFixture, zoneRegistry, luaRuntime, runtime] = primed;

        bahamut::map::MapSession* player = runtime.Sessions().GetSession(0x100);
        BAHAMUT_REQUIRE((player != nullptr && player->character.has_value()), "swing TP test session should resolve");
        player->character->parameters.hp    = 100;
        player->character->parameters.hpMax = 100;

        constexpr std::uint32_t kMobActorId = 0x901;
        bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
        mob.actorId                         = kMobActorId;
        mob.classId                         = 2201407;
        mob.zoneId                          = 23001;
        mob.hpMax                           = 500;
        mob.hp                              = 500;
        mob.position                        = { 1.300, 0.000, 0.000, 0.000 };
        mob.homePosition                    = mob.position;
        mob.combatDelayMs                   = 4200U;
        mob.level                           = 30U;
        mob.currentAIState                  = bahamut::map::MobAIState::Engaged;
        mob.assistsPlayers                  = assists;
        mob.enmity.AddEnmity(0x100, 100.0);
        mob.lastTickMillis               = 2900;
        luaRuntime.mobBattleActionAmount = 10U;

        const bahamut::map::MapMobTickResult tickResult = runtime.TickMobAt(kMobActorId, 4200U);
        BAHAMUT_REQUIRE((tickResult.Succeeded() && player->character->parameters.hp < 100U), "the swing should land");
        BAHAMUT_REQUIRE(
            mob.tp == (assists ? 0U : 300U),
            "a landed swing adds 300 TP to a plain mob and none to an assisting ally");
    }
}

TEST_CASE("Mob damage taken grants defender TP", "[map][map-runtime-mob]")
{
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    const auto makeMob = [&runtime](
                             const std::uint32_t actorId,
                             const std::uint32_t hp,
                             const std::uint16_t tp) -> bahamut::map::MobState&
    {
        bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(actorId);
        mob.actorId                 = actorId;
        mob.level                   = 17U;
        mob.hpMax                   = hp;
        mob.hp                      = hp;
        mob.tp                      = tp;
        return mob;
    };

    bahamut::map::MobState&                damaged = makeMob(0x911U, 100U, 0U);
    const bahamut::map::MapMobDamageResult damage =
        runtime.DamageMob(damaged.actorId, 0x100U, 10U);

    bahamut::map::MobState&                capped = makeMob(0x912U, 100U, 2990U);
    const bahamut::map::MapMobDamageResult capDamage =
        runtime.DamageMob(capped.actorId, 0x100U, 10U);

    bahamut::map::MobState& pinned = makeMob(0x913U, 10U, 0U);
    pinned.minimumHpLock           = true;
    const bahamut::map::MapMobDamageResult pinnedDamage =
        runtime.DamageMob(pinned.actorId, 0x100U, 100U);
    const std::optional<double> pinnedEnmity = pinned.enmity.EnmityForEntity(0x100U);

    bahamut::map::MobState&                untouched = makeMob(0x914U, 10U, 123U);
    const bahamut::map::MapMobDamageResult zeroDamage =
        runtime.DamageMob(untouched.actorId, 0x100U, 0U);

    bahamut::map::MobState&                killed = makeMob(0x915U, 10U, 123U);
    const bahamut::map::MapMobDamageResult lethalDamage =
        runtime.DamageMob(killed.actorId, 0x100U, 10U);

    BAHAMUT_REQUIRE((damage.Succeeded() && damaged.hp == 90U && damaged.tp == 160U), "nonlethal mob damage should grant defender TP");
    BAHAMUT_REQUIRE((capDamage.Succeeded() && capped.tp == 3000U), "mob defender TP should stop at the shared cap");
    BAHAMUT_REQUIRE((pinnedDamage.Succeeded() && pinned.hp == 1U && pinned.tp == 1440U), "mob defender TP should use actual HP lost through the floor");
    BAHAMUT_REQUIRE((pinnedEnmity.has_value() && *pinnedEnmity == 9.0), "mob enmity should use actual HP lost through the floor");
    BAHAMUT_REQUIRE((zeroDamage.Succeeded() && untouched.tp == 123U), "zero mob damage should grant no defender TP");
    BAHAMUT_REQUIRE((lethalDamage.Succeeded() && killed.tp == 123U), "lethal mob damage should grant no defender TP");
}

// A per-mille mob keeps real HP on the server and sends hp[0] in tenths of a
// percent with hpMax[0] 1000 (ifrit_fight.xiv, 1.23b, packet 212).
TEST_CASE("Per-mille mob state sync scales HP", "[map][map-runtime-mob]")
{
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    bahamut::map::MobState& boss = runtime.Mobs().GetOrCreate(0x916U);
    boss.actorId                 = 0x916U;
    boss.level                   = 50U;
    boss.hpMax                   = 32000U;
    boss.hp                      = 32000U;
    boss.mpMax                   = 4400U;
    boss.mp                      = 4400U;
    boss.hpPerMille              = true;
    const bahamut::map::MapMobDamageResult damage =
        runtime.DamageMob(boss.actorId, 0x100U, 321U);

    bahamut::map::MobState& nail = runtime.Mobs().GetOrCreate(0x917U);
    nail.actorId                 = 0x917U;
    nail.level                   = 50U;
    nail.hpMax                   = 2857U;
    nail.hp                      = 2857U;
    const bahamut::map::MapMobDamageResult nailDamage =
        runtime.DamageMob(nail.actorId, 0x100U, 209U);

    const auto wireHp = [&runtime](std::uint32_t actorId)
    {
        std::vector<bahamut::protocol::SubPacket>              sends;
        std::optional<std::pair<std::uint16_t, std::uint16_t>> values;
        if (!runtime.AppendActorStateAtQuicklyForAll(sends, actorId) || sends.size() != 1U)
        {
            return values;
        }
        const std::optional<PropertyView> hp =
            FindProperty(sends.front(), "charaWork.parameterSave.hp[0]");
        const std::optional<PropertyView> hpMax =
            FindProperty(sends.front(), "charaWork.parameterSave.hpMax[0]");
        if (hp.has_value() && hpMax.has_value())
        {
            values = std::make_pair(
                ReadUInt16At(sends.front().payload, hp->valueOffset),
                ReadUInt16At(sends.front().payload, hpMax->valueOffset));
        }
        return values;
    };
    const std::uint32_t bossHp   = boss.hp;
    const auto          bossWire = wireHp(boss.actorId);
    const auto          nailWire = wireHp(nail.actorId);

    boss.hp            = 1U;
    const auto lowWire = wireHp(boss.actorId);

    BAHAMUT_REQUIRE((damage.Succeeded() && bossHp == 31679U && boss.hpMax == 32000U), "a per-mille mob should keep its real HP on the server");
    BAHAMUT_REQUIRE((bossWire.has_value() && bossWire->first == 990U && bossWire->second == 1000U), "a per-mille mob should send hp in tenths of a percent with hpMax 1000");
    BAHAMUT_REQUIRE((lowWire.has_value() && lowWire->first == 1U), "a living per-mille mob should never show 0 hp");
    BAHAMUT_REQUIRE((nailDamage.Succeeded() && nailWire.has_value() && nailWire->first == 2648U && nailWire->second == 2857U), "a normal mob should send its real hp and hpMax");
}

// Swings a mob built from the starter spawn fixture.
// and returns the CommandResultX01 animation id (payload offset 0x04), so the
// mob's actorClassId/mobRaceId pairing comes from the seed mirror, not
// a hand-picked pair of numbers.
static std::optional<std::uint32_t> SwingAnimationForStarterSpawnPoint(
    bahamut::map::MapRuntime&                       runtime,
    std::uint32_t                                   actorId,
    const bahamut::map::MapContentBattleSpawnPoint& spawnPoint)
{
    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(actorId);
    mob.actorId                 = actorId;
    mob.classId                 = spawnPoint.actorClassId;
    mob.mobRaceId               = spawnPoint.mobRaceId;
    mob.zoneId                  = 23001;
    mob.hpMax                   = 500;
    mob.hp                      = 500;
    mob.position                = { 2.000, 0.000, 0.000, 0.000 };
    mob.homePosition            = mob.position;
    mob.currentAIState          = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100, 100.0);
    mob.lastTickMillis = 2900;

    const bahamut::map::MapMobTickResult tickResult =
        runtime.TickMobAt(actorId, 3000);

    const std::optional<std::size_t> resultRowIndex = FindOpcodeIndex(
        tickResult.clientSends, bahamut::protocol::MapServerOpcode::CommandResultX01);
    if (!resultRowIndex.has_value())
    {
        return std::nullopt;
    }
    return ReadUInt32At(
        tickResult.clientSends[*resultRowIndex].payload,
        bahamut::protocol::map::kCommandResultAnimationOffset);
}

TEST_CASE("Mob auto attack animation follows mob race", "[map][map-runtime-mob]")
{
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
    bahamut::map::MapRuntime&                          runtime = primed.runtime;

    bahamut::map::MapSession* player = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((player != nullptr && player->character.has_value()), "mob race animation test session should resolve");
    player->character->parameters.hp    = 100;
    player->character->parameters.hpMax = 100;

    // Yda (pool 3, mob_races 1101 'Person') and a Gridania starter
    // wolf (pool 2, race 1014), both from sql/mob_pools.sql.
    const bahamut::map::MapContentBattleSpawnPoint* humanoidSpawnPoint =
        ProductionMobSpawnPoints().FindByBattleNpcId(166003);
    const bahamut::map::MapContentBattleSpawnPoint* beastSpawnPoint =
        ProductionMobSpawnPoints().FindByBattleNpcId(166000);
    BAHAMUT_REQUIRE((humanoidSpawnPoint != nullptr && beastSpawnPoint != nullptr), "mob race animation test should resolve its starter spawn points");

    const std::optional<std::uint32_t> humanoidAnimation =
        SwingAnimationForStarterSpawnPoint(runtime, 0x902, *humanoidSpawnPoint);
    const std::optional<std::uint32_t> beastAnimation =
        SwingAnimationForStarterSpawnPoint(runtime, 0x903, *beastSpawnPoint);

    BAHAMUT_REQUIRE((humanoidAnimation.has_value() && *humanoidAnimation == 0x19001000U), "a race-1101 humanoid mob should swing with the player auto-attack animation");
    BAHAMUT_REQUIRE((beastAnimation.has_value() && *beastAnimation == 0x11001000U), "a race-1014 beast mob should keep the beast auto-attack animation");
}

TEST_CASE("Mob ally skill list targets hostile mob only", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry       zoneRegistry = MakeZoneRegistry();
    RecordingMobBattleCommandRuntime luaRuntime;
    bahamut::map::SeededMapRuntime   runtime(zoneRegistry, luaRuntime);

    {
        INFO("ally skill list test player login should succeed");
        PrimeLoggedInRuntime(runtime);
    }
    GiveHarnessPlayerHp(runtime);

    constexpr std::uint32_t           kAllyActorId   = 0x905;
    constexpr std::uint32_t           kFoeActorId    = 0x906;
    constexpr std::uint32_t           kHeavyThrustId = 27757U;
    constexpr std::uint32_t           kLancerList    = 7008U;
    bahamut::map::MobSkillListCatalog skillLists;
    skillLists.Add(kLancerList, kHeavyThrustId);
    runtime.SetMobSkillLists(std::move(skillLists));
    bahamut::map::BattleCommandSpec heavyThrustSpec;
    heavyThrustSpec.commandType   = bahamut::map::BattleCommandType::WeaponSkill;
    heavyThrustSpec.scriptName    = "actions/mobskills/default";
    heavyThrustSpec.animationId   = 0x13004000U;
    heavyThrustSpec.recastSeconds = 3U;
    heavyThrustSpec.castTimeMs    = 1000U;
    heavyThrustSpec.range         = 6U;
    heavyThrustSpec.rangeHeight   = 10U;
    runtime.BattleCommands().Register(kHeavyThrustId, heavyThrustSpec);

    bahamut::map::MobState& foe = runtime.Mobs().GetOrCreate(kFoeActorId);
    foe.actorId                 = kFoeActorId;
    foe.classId                 = 2201407U;
    foe.zoneId                  = 23001U;
    foe.hpMax                   = 500U;
    foe.hp                      = 500U;
    foe.position                = { 4.000, 0.000, 0.000, 0.000 };
    foe.homePosition            = foe.position;
    foe.isHostile               = true;
    foe.currentAIState          = bahamut::map::MobAIState::Engaged;

    bahamut::map::MobState& ally = runtime.Mobs().GetOrCreate(kAllyActorId);
    ally.actorId                 = kAllyActorId;
    ally.classId                 = 1070017U;
    ally.zoneId                  = 23001U;
    ally.hpMax                   = 500U;
    ally.hp                      = 500U;
    ally.position                = { 2.000, 0.000, 0.000, 0.000 };
    ally.homePosition            = ally.position;
    ally.isHostile               = false;
    ally.allegiance              = bahamut::map::kPlayerTargetingAllegiance;
    ally.skillListId             = kLancerList;
    ally.combatDelayMs           = 3000U;
    ally.currentAIState          = bahamut::map::MobAIState::Engaged;
    ally.activeBattleCommand.MarkAttacked(3000U);

    // The player is friendly to the ally, so enmity on the player alone queues nothing.
    ally.enmity.AddEnmity(0x100, 100.0);
    static_cast<void>(runtime.TickMobAt(kAllyActorId, 4000U));
    const bool noFriendlyRequest = !ally.activeSkillRequest.has_value();

    ally.enmity.Reset();
    ally.enmity.AddEnmity(kFoeActorId, 100.0);
    ally.activeBattleCommand.MarkAttacked(5000U);
    static_cast<void>(runtime.TickMobAt(kAllyActorId, 6000U));
    const bool hostileRequest = ally.activeSkillRequest.has_value() &&
                                ally.activeSkillRequest->commandId == kHeavyThrustId &&
                                ally.activeSkillRequest->targetActorId == kFoeActorId;

    BAHAMUT_REQUIRE(noFriendlyRequest, "an ally should not queue a skill against the player it hates");
    BAHAMUT_REQUIRE(hostileRequest, "an ally with a behavior skill list should queue it against the hostile mob");
}

TEST_CASE("Mob foul bite uses skill list range and recast", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry       zoneRegistry = MakeZoneRegistry();
    RecordingMobBattleCommandRuntime luaRuntime;
    bahamut::map::SeededMapRuntime   runtime(zoneRegistry, luaRuntime);

    {
        INFO("Foul Bite test player login should succeed");
        PrimeLoggedInRuntime(runtime);
    }

    bahamut::map::MapSession* player = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((player != nullptr && player->character.has_value()), "Foul Bite test player should resolve");
    player->character->parameters.hp    = 100;
    player->character->parameters.hpMax = 100;

    constexpr std::uint32_t           kMobActorId = 0x904;
    constexpr std::uint32_t           kFoulBiteId = 23144U;
    bahamut::map::MobSkillListCatalog skillLists;
    skillLists.Add(2U, kFoulBiteId);
    runtime.SetMobSkillLists(std::move(skillLists));
    bahamut::map::BattleCommandSpec foulBiteSpec;
    foulBiteSpec.commandType   = bahamut::map::BattleCommandType::WeaponSkill;
    foulBiteSpec.scriptName    = "actions/mobskills/default";
    foulBiteSpec.animationId   = 0x13004000U;
    foulBiteSpec.recastSeconds = 3U;
    foulBiteSpec.castTimeMs    = 1000U;
    foulBiteSpec.range         = 6U;
    foulBiteSpec.rangeHeight   = 10U;
    runtime.BattleCommands().Register(kFoulBiteId, foulBiteSpec);

    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                 = kMobActorId;
    mob.classId                 = 2201407U;
    mob.zoneId                  = 23001U;
    mob.hpMax                   = 500U;
    mob.hp                      = 500U;
    mob.position                = { 2.000, 0.000, 0.000, 0.000 };
    mob.homePosition            = mob.position;
    mob.isHostile               = true;
    mob.skillListId             = 2U;
    mob.combatDelayMs           = 3000U;
    mob.currentAIState          = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100, 100.0);
    mob.activeBattleCommand.MarkAttacked(3000U);

    const auto findFoulBite = [](const bahamut::map::MapMobTickResult& tick)
    {
        for (const bahamut::protocol::SubPacket& packet : tick.clientSends)
        {
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
                ReadUInt16At(
                    packet.payload,
                    bahamut::protocol::map::kCommandResultCommandIdOffset) == 23144U)
            {
                return std::optional<std::uint32_t>(ReadUInt32At(
                    packet.payload,
                    bahamut::protocol::map::kCommandResultAnimationOffset));
            }
        }
        return std::optional<std::uint32_t>{};
    };
    const auto hasFoulBitePresentationOnly =
        [](const bahamut::map::MapMobTickResult& tick)
    {
        return std::any_of(
            tick.clientSends.begin(),
            tick.clientSends.end(),
            [](const bahamut::protocol::SubPacket& packet)
            {
                return HasOpcode(
                           packet,
                           bahamut::protocol::MapServerOpcode::CommandResultX00) &&
                       ReadUInt16At(
                           packet.payload,
                           bahamut::protocol::map::kCommandResultCommandIdOffset) == 23144U;
            });
    };

    mob.isHostile = false;
    const bahamut::map::MapMobTickResult invalidTargetTick =
        runtime.TickMobAt(kMobActorId, 3000U);
    mob.isHostile = true;
    const bahamut::map::MapMobTickResult firstTick =
        runtime.TickMobAt(kMobActorId, 4000U);
    const std::optional<std::uint32_t>   firstAnimation = findFoulBite(firstTick);
    const bahamut::map::MapMobTickResult castTick =
        runtime.TickMobAt(kMobActorId, 4999U);
    const bool requestDispatchedBeforeResolve =
        luaRuntime.requests.empty() && castTick.clientSends.empty() &&
        mob.activeSkillRequest.has_value();
    const bahamut::map::MapMobTickResult resolveTick =
        runtime.TickMobAt(kMobActorId, 5000U);
    const std::optional<std::uint32_t> resolvedAnimation = findFoulBite(resolveTick);
    const std::uint32_t                hpAfterFirst      = player->character->parameters.hp;
    const bool                         requestDispatched = luaRuntime.requests.size() == 1U &&
                                                           luaRuntime.actorIds.front() == kMobActorId &&
                                                           luaRuntime.requests.front().sourceActorId == kMobActorId &&
                                                           luaRuntime.requests.front().targetActorId == 0x100U &&
                                                           luaRuntime.requests.front().commandId == kFoulBiteId &&
                                                           luaRuntime.requests.front().commandType ==
                                                               bahamut::map::BattleCommandType::WeaponSkill;

    mob.position        = { 7.000, 0.000, 0.000, 0.000 };
    mob.nextSkillMillis = 5000U;
    const bahamut::map::MapMobTickResult outOfRangeTick =
        runtime.TickMobAt(kMobActorId, 5001U);
    const bool rangeBlocked = !findFoulBite(outOfRangeTick).has_value() &&
                              luaRuntime.requests.size() == 1U;
    mob.position            = { 2.000, 6.000, 0.000, 0.000 };
    mob.nextSkillMillis     = 5001U;
    const bahamut::map::MapMobTickResult outOfHeightTick =
        runtime.TickMobAt(kMobActorId, 5002U);
    const bool heightBlocked = !findFoulBite(outOfHeightTick).has_value() &&
                               luaRuntime.requests.size() == 1U;
    mob.position             = { 2.000, 0.000, 0.000, 0.000 };
    mob.nextSkillMillis      = 8000U;

    const bahamut::map::MapMobTickResult autoAttackTick =
        runtime.TickMobAt(kMobActorId, 6000U);
    const bool separateAttackClock = !findFoulBite(autoAttackTick).has_value() &&
                                     luaRuntime.requests.size() == 2U &&
                                     luaRuntime.requests.back().commandType ==
                                         bahamut::map::BattleCommandType::AutoAttack;

    const bahamut::map::MapMobTickResult cooldownTick =
        runtime.TickMobAt(kMobActorId, 7999U);
    const bool cooldownBlocked = !findFoulBite(cooldownTick).has_value() &&
                                 luaRuntime.requests.size() == 2U;

    const bahamut::map::MapMobTickResult secondCastTick =
        runtime.TickMobAt(kMobActorId, 8000U);
    const bool secondSkillStarted =
        secondCastTick.clientSends.empty() && mob.activeSkillRequest.has_value();
    const bahamut::map::MapMobTickResult secondResolveTick =
        runtime.TickMobAt(kMobActorId, 9000U);
    const bahamut::map::MapMobTickResult recastBoundaryTick =
        runtime.TickMobAt(kMobActorId, 12000U);
    luaRuntime.mobBattleActionProducesResult                = false;
    const std::uint32_t                  hpBeforeEmptySkill = player->character->parameters.hp;
    const bahamut::map::MapMobTickResult thirdResolveTick =
        runtime.TickMobAt(kMobActorId, 13000U);
    const bool recastBoundaryAllowed =
        !findFoulBite(recastBoundaryTick).has_value() &&
        hasFoulBitePresentationOnly(thirdResolveTick) &&
        luaRuntime.requests.size() == 4U &&
        !mob.activeSkillRequest.has_value() &&
        player->character->parameters.hp == hpBeforeEmptySkill;

    luaRuntime.mobBattleActionFailsEffect = true;
    static_cast<void>(runtime.TickMobAt(kMobActorId, 16000U));
    static_cast<void>(runtime.TickMobAt(kMobActorId, 16999U));
    const std::uint32_t                  hpBeforeFailedEffect = player->character->parameters.hp;
    const bahamut::map::MapMobTickResult failedEffectTick =
        runtime.TickMobAt(kMobActorId, 17000U);
    const bool failedEffectSuppressesHit =
        !findFoulBite(failedEffectTick).has_value() &&
        player->character->parameters.hp == hpBeforeFailedEffect;

    BAHAMUT_REQUIRE(!findFoulBite(invalidTargetTick).has_value(), "Foul Bite should require the existing hostile single-target policy");
    BAHAMUT_REQUIRE((!firstAnimation.has_value() && resolvedAnimation.has_value()), "Foul Bite should wait for its one-second cast before resolving");
    BAHAMUT_REQUIRE(requestDispatchedBeforeResolve, "Foul Bite should suppress movement and attacks while casting");
    BAHAMUT_REQUIRE(*resolvedAnimation == 0x13004000U, "an engaged wolf should emit Foul Bite with its evidenced animation");
    BAHAMUT_REQUIRE(requestDispatched, "Foul Bite should dispatch command 23144 through the mob Lua boundary");
    BAHAMUT_REQUIRE(hpAfterFirst == 93U, "Foul Bite should reuse the provisional mob damage behavior");
    BAHAMUT_REQUIRE(cooldownBlocked, "Foul Bite should remain on cooldown before its client recast elapses");
    BAHAMUT_REQUIRE(separateAttackClock, "Foul Bite should not reset the mob's auto-attack clock");
    BAHAMUT_REQUIRE(secondSkillStarted, "Foul Bite should begin a second cast after its recast expires");
    BAHAMUT_REQUIRE(recastBoundaryAllowed, "an empty Foul Bite handler should present without damage and retain its recast");
    BAHAMUT_REQUIRE(failedEffectSuppressesHit, "a failed Lua resource effect should suppress the associated mob hit row");
    BAHAMUT_REQUIRE(rangeBlocked, "Foul Bite should not select a target outside its client melee range");
    BAHAMUT_REQUIRE(heightBlocked, "Foul Bite should honor half of its client vertical range");
}

namespace
{

struct CasterSkillOutcome
{
    std::optional<std::uint32_t> selectedCommandId;
    std::size_t                  dispatched      = 0U;
    std::size_t                  swings          = 0U;
    std::uint64_t                nextSkillMillis = 0U;
};

// An enemy caster-job mob with no behavior entry, a mobskill-family command in its
// skill list, and the given spell list.
CasterSkillOutcome RunCasterSkillScenario(const std::uint32_t spellListId)
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry       zoneRegistry = MakeZoneRegistry();
    RecordingMobBattleCommandRuntime luaRuntime;
    bahamut::map::SeededMapRuntime   runtime(zoneRegistry, luaRuntime);

    PrimeLoggedInRuntime(runtime);
    bahamut::map::MapSession* player = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((player != nullptr && player->character.has_value()), "caster skill test player should resolve");
    player->character->parameters.hp    = 100;
    player->character->parameters.hpMax = 100;

    constexpr std::uint32_t           kMobActorId = 0x907;
    constexpr std::uint32_t           kWaveId     = 23151U;
    constexpr std::uint32_t           kSkillList  = 94U;
    bahamut::map::MobSkillListCatalog skillLists;
    skillLists.Add(kSkillList, kWaveId);
    runtime.SetMobSkillLists(std::move(skillLists));
    bahamut::map::BattleCommandSpec waveSpec;
    waveSpec.commandType   = bahamut::map::BattleCommandType::WeaponSkill;
    waveSpec.scriptName    = "actions/mobskills/default";
    waveSpec.animationId   = 0x13004000U;
    waveSpec.recastSeconds = 10U;
    waveSpec.castTimeMs    = 3000U;
    waveSpec.range         = 20U;
    waveSpec.rangeHeight   = 10U;
    runtime.BattleCommands().Register(kWaveId, waveSpec);

    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                 = kMobActorId;
    mob.classId                 = 2201407U;
    mob.zoneId                  = 23001U;
    mob.hpMax                   = 500U;
    mob.hp                      = 500U;
    mob.position                = { 2.000, 0.000, 0.000, 0.000 };
    mob.homePosition            = mob.position;
    mob.isHostile               = true;
    mob.isCaster                = true;
    mob.skillListId             = kSkillList;
    mob.spellListId             = spellListId;
    mob.combatDelayMs           = 3000U;
    mob.currentAIState          = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100, 100.0);
    mob.activeBattleCommand.MarkAttacked(3000U);

    CasterSkillOutcome outcome;
    static_cast<void>(runtime.TickMobAt(kMobActorId, 4000U));
    if (mob.activeSkillRequest.has_value())
    {
        outcome.selectedCommandId = mob.activeSkillRequest->commandId;
    }
    static_cast<void>(runtime.TickMobAt(kMobActorId, 6999U));
    static_cast<void>(runtime.TickMobAt(kMobActorId, 7000U));
    // A caster that fights in melee may swing, so swings are counted apart from skills.
    static_cast<void>(runtime.TickMobAt(kMobActorId, 8000U));
    for (const bahamut::map::BattleCommandRequest& request : luaRuntime.requests)
    {
        (request.commandType == bahamut::map::BattleCommandType::AutoAttack ? outcome.swings : outcome.dispatched) += 1U;
    }
    outcome.nextSkillMillis = mob.nextSkillMillis;
    return outcome;
}

} // namespace

TEST_CASE("Mob caster with no spells uses its skill list", "[map][map-runtime-mob]")
{
    const CasterSkillOutcome outcome = RunCasterSkillScenario(0U);

    BAHAMUT_REQUIRE((outcome.selectedCommandId.has_value() && *outcome.selectedCommandId == 23151U), "a caster with no spells and no behavior should select from its skill list");
    BAHAMUT_REQUIRE(outcome.dispatched == 1U, "the skill should resolve once after its cast time and nothing else should dispatch");
    BAHAMUT_REQUIRE(outcome.nextSkillMillis == 17000U, "the skill should hold its ten second recast from the resolve tick");
}

TEST_CASE("Mob enemy caster with a spell list also uses its skill list", "[map][map-runtime-mob]")
{
    // List 7 is not seeded, so no spell is ready and no spell lockout applies.
    const CasterSkillOutcome outcome = RunCasterSkillScenario(7U);

    BAHAMUT_REQUIRE((outcome.selectedCommandId.has_value() && *outcome.selectedCommandId == 23151U), "an enemy list caster should select from its skill list between spells");
    BAHAMUT_REQUIRE(outcome.dispatched == 1U, "the skill should resolve once after its cast time");
    BAHAMUT_REQUIRE(outcome.nextSkillMillis == 17000U, "the skill should hold its ten second recast from the resolve tick");
}

// A readied skill sends the chant, then a self-targeted begin-cast line with
// text 30127, and clears the chant before its result (ifrit_fight.xiv, 1.23b,
// Eruption packets 4103-4104 and 4126-4127). Both chant packets keep the mob's
// sub-stat mode.
TEST_CASE("Mob skill readies sends chant and begin cast", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry       zoneRegistry = MakeZoneRegistry();
    RecordingMobBattleCommandRuntime luaRuntime;
    bahamut::map::SeededMapRuntime   runtime(zoneRegistry, luaRuntime);

    {
        INFO("readies test player login should succeed");
        PrimeLoggedInRuntime(runtime);
    }

    bahamut::map::MapSession* player = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((player != nullptr && player->character.has_value()), "readies test player should resolve");
    player->character->parameters.hp    = 5000;
    player->character->parameters.hpMax = 5000;

    constexpr std::uint32_t           kMobActorId = 0x905;
    constexpr std::uint16_t           kEruptionId = 23364U;
    bahamut::map::MobSkillListCatalog skillLists;
    skillLists.Add(30U, kEruptionId);
    runtime.SetMobSkillLists(std::move(skillLists));
    bahamut::map::BattleCommandSpec eruptionSpec;
    eruptionSpec.commandType   = bahamut::map::BattleCommandType::WeaponSkill;
    eruptionSpec.scriptName    = "actions/mobskills/default";
    eruptionSpec.animationId   = 0x21005000U;
    eruptionSpec.recastSeconds = 10U;
    eruptionSpec.castTimeMs    = 3000U;
    eruptionSpec.castType      = 13U;
    runtime.BattleCommands().Register(kEruptionId, eruptionSpec);

    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                 = kMobActorId;
    mob.classId                 = 2201407U;
    mob.zoneId                  = 23001U;
    mob.hpMax                   = 500U;
    mob.hp                      = 500U;
    mob.position                = { 2.000, 0.000, 0.000, 0.000 };
    mob.homePosition            = mob.position;
    mob.isHostile               = true;
    mob.skillListId             = 30U;
    mob.combatDelayMs           = 3000U;
    mob.currentAIState          = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100, 100.0);
    mob.activeBattleCommand.MarkAttacked(4000U);
    constexpr std::uint8_t kSubStatMode = 0x40U;
    mob.subStatMode                     = kSubStatMode;

    const auto isChant = [](const bahamut::protocol::SubPacket& packet, std::uint8_t chantId)
    {
        return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorSubStat) &&
               packet.header.sourceId == kMobActorId &&
               ReadUInt8At(packet.payload, 0x01) == chantId &&
               ReadUInt8At(packet.payload, 0x04) == kSubStatMode;
    };
    const auto isEruption = [](const bahamut::protocol::SubPacket& packet, std::uint32_t animationId)
    {
        return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
               ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultCommandIdOffset) == kEruptionId &&
               ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultAnimationOffset) == animationId;
    };

    const bahamut::map::MapMobTickResult readiesTick = runtime.TickMobAt(kMobActorId, 4000U);
    const auto                           readiesLine = std::find_if(
        readiesTick.clientSends.begin(),
        readiesTick.clientSends.end(),
        [&isEruption](const bahamut::protocol::SubPacket& packet)
        {
            return isEruption(packet, 0x6F00000DU);
        });
    const bool readies = readiesLine != readiesTick.clientSends.end() &&
                         readiesLine != readiesTick.clientSends.begin() &&
                         isChant(*(readiesLine - 1), 0xD0U);
    const bool readiesRow =
        readies &&
        ReadUInt32At(readiesLine->payload, bahamut::protocol::map::kCommandResultX01TargetIdOffset) == kMobActorId &&
        ReadUInt16At(readiesLine->payload, bahamut::protocol::map::kCommandResultX01AmountOffset) == 0U &&
        ReadUInt16At(readiesLine->payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == 30127U &&
        ReadUInt32At(readiesLine->payload, bahamut::protocol::map::kCommandResultX01EffectIdOffset) == 1U &&
        ReadUInt8At(readiesLine->payload, bahamut::protocol::map::kCommandResultX01ParamOffset) == 0U &&
        ReadUInt8At(readiesLine->payload, bahamut::protocol::map::kCommandResultX01HitNumOffset) == 1U;

    const bahamut::map::MapMobTickResult windupTick   = runtime.TickMobAt(kMobActorId, 6999U);
    const bool                           windupSilent = windupTick.clientSends.empty() && mob.readyingSkill;

    const bahamut::map::MapMobTickResult resolveTick = runtime.TickMobAt(kMobActorId, 7000U);
    const auto                           chantClear  = std::find_if(
        resolveTick.clientSends.begin(),
        resolveTick.clientSends.end(),
        [&isChant](const bahamut::protocol::SubPacket& packet)
        {
            return isChant(packet, 0U);
        });
    const auto result = std::find_if(
        resolveTick.clientSends.begin(),
        resolveTick.clientSends.end(),
        [&isEruption](const bahamut::protocol::SubPacket& packet)
        {
            return isEruption(packet, 0x21005000U);
        });
    const bool clearedBeforeResult = chantClear != resolveTick.clientSends.end() &&
                                     result != resolveTick.clientSends.end() &&
                                     chantClear < result && !mob.readyingSkill;

    mob.nextSkillMillis = 0U;

    const bahamut::map::MapMobTickResult secondReadiesTick = runtime.TickMobAt(kMobActorId, 8000U);
    const bool                           secondReadies =
        mob.readyingSkill &&
        std::any_of(
            secondReadiesTick.clientSends.begin(),
            secondReadiesTick.clientSends.end(),
            [&isEruption](const bahamut::protocol::SubPacket& packet)
            {
                return isEruption(packet, 0x6F00000DU);
            });
    mob.enmity.Reset();
    const bahamut::map::MapMobTickResult disengageTick = runtime.TickMobAt(kMobActorId, 8100U);
    const bool                           cancelClears =
        !mob.readyingSkill && !mob.activeSkillRequest.has_value() &&
        std::any_of(
            disengageTick.clientSends.begin(),
            disengageTick.clientSends.end(),
            [&isChant](const bahamut::protocol::SubPacket& packet)
            {
                return isChant(packet, 0U);
            });

    BAHAMUT_REQUIRE(readies, "a readied skill should send the chant, then its begin-cast line");
    BAHAMUT_REQUIRE(readiesRow, "the readies line should target the mob itself with text 30127 and effect 1");
    BAHAMUT_REQUIRE(windupSilent, "the windup should hold silently with the chant on");
    BAHAMUT_REQUIRE(clearedBeforeResult, "the chant should clear before the skill result");
    BAHAMUT_REQUIRE(secondReadies, "the next readied skill should send its readies again");
    BAHAMUT_REQUIRE(cancelClears, "a cancelled readied skill should clear the chant");
}

TEST_CASE("Mob skill list cycles target and self areas", "[map][map-runtime-mob]")
{
    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::ZoneRegistry       zoneRegistry = MakeZoneRegistry();
    RecordingMobBattleCommandRuntime luaRuntime;
    bahamut::map::SeededMapRuntime   runtime(zoneRegistry, luaRuntime);

    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characterFixtures, runtime, 0x200U);
    PrimeSecondSession(characterFixtures, runtime, 0x300U);

    for (const std::uint32_t actorId : { 0x100U, 0x200U, 0x300U })
    {
        bahamut::map::MapSession* session = runtime.Sessions().GetSession(actorId);
        BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "Haughtpox area target should resolve");
        session->character->parameters.hp    = 100U;
        session->character->parameters.hpMax = 100U;
    }
    runtime.Sessions().GetSession(0x100U)->character->position.x = 10.000;
    runtime.Sessions().GetSession(0x200U)->character->position.x = 15.000;
    runtime.Sessions().GetSession(0x300U)->character->position.x = 25.000;

    bahamut::map::MobSkillListCatalog skillLists;
    for (const std::uint32_t commandId : { 23311U, 23312U, 23315U })
    {
        skillLists.Add(20U, commandId);
    }
    runtime.SetMobSkillLists(std::move(skillLists));

    const auto registerSkill = [&runtime](
                                   const std::uint32_t commandId,
                                   const std::uint32_t animationId,
                                   const std::uint32_t castTimeMs,
                                   const std::uint32_t range,
                                   const std::uint32_t areaRange,
                                   const std::uint8_t  areaTarget)
    {
        bahamut::map::BattleCommandSpec spec;
        spec.commandType   = bahamut::map::BattleCommandType::WeaponSkill;
        spec.scriptName    = "actions/mobskills/default";
        spec.animationId   = animationId;
        spec.recastSeconds = 3U;
        spec.castTimeMs    = castTimeMs;
        spec.range         = range;
        spec.rangeHeight   = 10U;
        spec.aoeType       = 1U;
        spec.aoeRange      = areaRange;
        spec.aoeTarget     = areaTarget;
        runtime.BattleCommands().Register(commandId, std::move(spec));
    };
    registerSkill(23311U, 0x13002000U, 2000U, 20U, 6U, 0U);
    registerSkill(23312U, 0x13003000U, 5000U, 8U, 8U, 1U);
    registerSkill(23315U, 0x13005000U, 2000U, 8U, 8U, 1U);

    constexpr std::uint32_t kMobActorId = 0x904U;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2110312U;
    mob.zoneId                          = 23001U;
    mob.hpMax                           = 500U;
    mob.hp                              = 500U;
    mob.position                        = { 0.000, 0.000, 0.000, 0.000 };
    mob.homePosition                    = mob.position;
    mob.isHostile                       = true;
    mob.skillListId                     = 20U;
    mob.combatDelayMs                   = 3000U;
    mob.currentAIState                  = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100U, 100.0);
    mob.activeBattleCommand.MarkAttacked(1000U);

    static_cast<void>(runtime.TickMobAt(kMobActorId, 1000U));
    const bool                           firstSelected = mob.activeSkillRequest.has_value() &&
                                                         mob.activeSkillRequest->commandId == 23311U;
    const bahamut::map::MapMobTickResult beforeFirstResolve =
        runtime.TickMobAt(kMobActorId, 2999U);
    const bool firstCastWaited = luaRuntime.requests.empty() &&
                                 beforeFirstResolve.clientSends.empty();
    static_cast<void>(runtime.TickMobAt(kMobActorId, 3000U));

    bahamut::map::MapSession* primary       = runtime.Sessions().GetSession(0x100U);
    bahamut::map::MapSession* nearby        = runtime.Sessions().GetSession(0x200U);
    bahamut::map::MapSession* outside       = runtime.Sessions().GetSession(0x300U);
    const bool                targetAreaHit = luaRuntime.requests.size() == 2U &&
                                              luaRuntime.requests[0].commandId == 23311U &&
                                              luaRuntime.requests[0].targetActorId == 0x100U &&
                                              luaRuntime.requests[1].targetActorId == 0x200U &&
                                              primary->Hp() == 93U && nearby->Hp() == 93U &&
                                              outside->Hp() == 100U;

    primary->character->position.x = 4.000;
    nearby->character->position.x  = 7.000;
    outside->character->position.x = 12.000;
    static_cast<void>(runtime.TickMobAt(kMobActorId, 6000U));
    const bool secondSelected = mob.activeSkillRequest.has_value() &&
                                mob.activeSkillRequest->commandId == 23312U;
    static_cast<void>(runtime.TickMobAt(kMobActorId, 11000U));
    const bool selfBombHit = luaRuntime.requests.size() == 4U &&
                             luaRuntime.requests[2].commandId == 23312U &&
                             luaRuntime.requests[2].targetActorId == 0x100U &&
                             luaRuntime.requests[3].targetActorId == 0x200U &&
                             primary->Hp() == 86U && nearby->Hp() == 86U &&
                             outside->Hp() == 100U;

    static_cast<void>(runtime.TickMobAt(kMobActorId, 14000U));
    const bool thirdSelected = mob.activeSkillRequest.has_value() &&
                               mob.activeSkillRequest->commandId == 23315U;
    static_cast<void>(runtime.TickMobAt(kMobActorId, 16000U));
    const bool showerHit = luaRuntime.requests.size() == 6U &&
                           luaRuntime.requests[4].commandId == 23315U &&
                           luaRuntime.requests[5].commandId == 23315U &&
                           primary->Hp() == 79U && nearby->Hp() == 79U &&
                           outside->Hp() == 100U;

    static_cast<void>(runtime.TickMobAt(kMobActorId, 19000U));
    primary->character->parameters.hp = 0U;
    const bahamut::map::MapMobTickResult invalidatedResolve =
        runtime.TickMobAt(kMobActorId, 21000U);
    const bool resolveRevalidated = luaRuntime.requests.size() == 6U &&
                                    invalidatedResolve.clientSends.empty();
    const bool hailMaryAbsent     = std::none_of(
        luaRuntime.requests.begin(),
        luaRuntime.requests.end(),
        [](const bahamut::map::BattleCommandRequest& request)
        {
            return request.commandId == 23313U || request.commandId == 23314U;
        });

    BAHAMUT_REQUIRE((firstSelected && secondSelected && thirdSelected), "mob skill lists should cycle deterministically");
    BAHAMUT_REQUIRE(firstCastWaited, "mob weapon skills should wait for their command cast time");
    BAHAMUT_REQUIRE(targetAreaHit, "targeted Bomb Toss should hit hostile actors within its target circle");
    BAHAMUT_REQUIRE(selfBombHit, "self Bomb Toss should hit hostile actors within its caster circle");
    BAHAMUT_REQUIRE(showerHit, "Firecracker Shower should use the same evidenced caster circle");
    BAHAMUT_REQUIRE(resolveRevalidated, "mob weapon skills should revalidate the primary target at resolve");
    BAHAMUT_REQUIRE(hailMaryAbsent, "the evidence-blocked Hail Mary commands should remain unselected");
}

// The (target, amount) rows of every result packet a source sent, X01 and X10 alike.
static std::vector<std::pair<std::uint32_t, std::uint16_t>> CommandResultRowsFrom(
    std::span<const bahamut::protocol::SubPacket> sends,
    std::uint32_t                                 sourceActorId)
{
    namespace wire = bahamut::protocol::map;
    std::vector<std::pair<std::uint32_t, std::uint16_t>> rows;
    for (const bahamut::protocol::SubPacket& packet : sends)
    {
        if (packet.payload.size() < wire::kCommandResultX01PayloadSize ||
            ReadUInt32At(packet.payload, wire::kCommandResultSourceActorOffset) != sourceActorId)
        {
            continue;
        }
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01))
        {
            rows.emplace_back(
                ReadUInt32At(packet.payload, wire::kCommandResultX01TargetIdOffset),
                ReadUInt16At(packet.payload, wire::kCommandResultX01AmountOffset));
        }
        else if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX10) &&
                 packet.payload.size() >= wire::kCommandResultX10PayloadSize)
        {
            const std::uint32_t count = std::min<std::uint32_t>(
                ReadUInt32At(packet.payload, wire::kCommandResultCountOffset),
                static_cast<std::uint32_t>(wire::kCommandResultX10Capacity));
            for (std::uint32_t index = 0; index < count; ++index)
            {
                rows.emplace_back(
                    ReadUInt32At(packet.payload, wire::kCommandResultX10TargetIdsOffset + (index * sizeof(std::uint32_t))),
                    ReadUInt16At(packet.payload, wire::kCommandResultX10AmountsOffset + (index * sizeof(std::uint16_t))));
            }
        }
    }
    return rows;
}

// The relation is what the skill's leaf declares: the cannon strikes every combatant in its circle.
static void RegisterGroundBlastSkill(
    bahamut::map::MapRuntime& runtime,
    std::uint32_t             commandId,
    bahamut::map::AoeRelation relation = bahamut::map::AoeRelation::Hostile)
{
    bahamut::map::BattleCommandSpec spec;
    spec.commandType   = bahamut::map::BattleCommandType::WeaponSkill;
    spec.scriptName    = "actions/mobskills/default";
    spec.animationId   = 0x13002000U;
    spec.recastSeconds = 0U;
    spec.castTimeMs    = 0U;
    spec.range         = 100U;
    spec.rangeHeight   = 30U;
    spec.aoeType       = 1U;
    spec.aoeRange      = 12U;
    spec.aoeTarget     = 0U;
    spec.aoeRelation   = relation;
    runtime.BattleCommands().Register(commandId, std::move(spec));
}

static bahamut::map::BattleCommandRequest MakeGroundBlastRequest(
    std::uint32_t                          sourceActorId,
    std::uint32_t                          targetActorId,
    std::uint32_t                          commandId,
    const bahamut::map::CharacterPosition& point)
{
    bahamut::map::BattleCommandRequest request;
    request.sourceActorId = sourceActorId;
    request.targetActorId = targetActorId;
    request.commandType   = bahamut::map::BattleCommandType::WeaponSkill;
    request.commandId     = commandId;
    request.scriptName    = "actions/mobskills/default";
    request.hasAoeOrigin  = true;
    request.aoeOriginX    = point.x;
    request.aoeOriginY    = point.y;
    request.aoeOriginZ    = point.z;
    return request;
}

static bahamut::map::MobState& SeedGroundBlastCaster(
    bahamut::map::MapRuntime& runtime,
    std::uint32_t             actorId,
    std::uint32_t             targetActorId)
{
    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(actorId);
    mob.actorId                 = actorId;
    mob.classId                 = 2202401U;
    mob.zoneId                  = 23001U;
    mob.hpMax                   = 500U;
    mob.hp                      = 500U;
    mob.position                = { 0.000, 0.000, 0.000, 0.000 };
    mob.homePosition            = mob.position;
    mob.isHostile               = true;
    mob.combatDelayMs           = 3000U;
    mob.currentAIState          = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(targetActorId, 100.0);
    return mob;
}

// A ground blast resolves on the point frozen when it was aimed: the target who
// walked out reads a miss, and whoever walked in is hit.
TEST_CASE("Mob ground skill resolves at frozen point", "[map][map-runtime-mob]")
{
    constexpr std::uint32_t kMagitekCannonId = 23224U;
    constexpr std::uint32_t kMobActorId      = 0x904U;

    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::ZoneRegistry       zoneRegistry = MakeZoneRegistry();
    RecordingMobBattleCommandRuntime luaRuntime;
    bahamut::map::SeededMapRuntime   runtime(zoneRegistry, luaRuntime);
    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characterFixtures, runtime, 0x200U);

    bahamut::map::MapSession* aimed  = runtime.Sessions().GetSession(0x100U);
    bahamut::map::MapSession* walker = runtime.Sessions().GetSession(0x200U);
    BAHAMUT_REQUIRE((aimed != nullptr && aimed->character.has_value() && walker != nullptr && walker->character.has_value()), "ground blast sessions should resolve");
    for (bahamut::map::MapSession* session : { aimed, walker })
    {
        session->character->parameters.hp    = 100U;
        session->character->parameters.hpMax = 100U;
    }
    aimed->character->position.x                  = 10.000;
    walker->character->position                   = aimed->character->position;
    walker->character->position.x                 = 25.000;
    const bahamut::map::CharacterPosition aimedAt = aimed->character->position;

    RegisterGroundBlastSkill(runtime, kMagitekCannonId, bahamut::map::AoeRelation::AllCombatants);
    bahamut::map::MobState& mob = SeedGroundBlastCaster(runtime, kMobActorId, 0x100U);
    mob.activeSkillRequest      = MakeGroundBlastRequest(kMobActorId, 0x100U, kMagitekCannonId, aimedAt);
    mob.skillResolveMillis      = 9000U;

    const bahamut::map::MapMobTickResult windup = runtime.TickMobAt(kMobActorId, 8999U);
    const bool                           waited = luaRuntime.requests.empty() && windup.clientSends.empty();

    aimed->character->position.x                = 30.000;
    walker->character->position.x               = 12.000;
    const bahamut::map::MapMobTickResult impact = runtime.TickMobAt(kMobActorId, 9000U);
    const auto                           rows   = CommandResultRowsFrom(impact.clientSends, kMobActorId);
    const auto                           hasRow = [&rows](std::uint32_t targetActorId, std::uint32_t amount)
    {
        return std::any_of(
            rows.begin(),
            rows.end(),
            [targetActorId, amount](const std::pair<std::uint32_t, std::uint16_t>& row)
            {
                return row.first == targetActorId && row.second == amount;
            });
    };

    BAHAMUT_REQUIRE(waited, "a ground blast should wait out its windup");
    BAHAMUT_REQUIRE((luaRuntime.requests.size() == 1U && luaRuntime.requests[0].targetActorId == 0x200U), "the blast should dispatch only for the actor standing in the frozen circle");
    BAHAMUT_REQUIRE((walker->Hp() == 93U && aimed->Hp() == 100U), "the blast should damage the actor in the frozen circle and spare the target who left it");
    BAHAMUT_REQUIRE((hasRow(0x200U, 7U) && hasRow(0x100U, 0U)), "the result should carry the hit and the dodged target's miss");
}

// The cannon hits every combatant in its circle, the imperials beside the player
// included, and never turns them on the juggernaut. A hostile-only blast spares them.
TEST_CASE("Mob friendly fire skill spares ally enmity", "[map][map-runtime-mob]")
{
    static constexpr std::uint32_t kMagitekCannonId = 23224U;
    static constexpr std::uint32_t kBombTossId      = 23311U;
    static constexpr std::uint32_t kCasterActorId   = 0x904U;
    static constexpr std::uint32_t kEscortActorId   = 0x905U;
    static constexpr std::uint32_t kLeaderActorId   = 0x906U;

    bahamut::test::TestChar characterFixture = bahamut::test::TestChar::Create(MakeCharacter());

    struct BlastOutcome
    {
        bool                       primed = false;
        std::vector<std::uint32_t> requestTargets;
        std::uint32_t              playerHp        = 0U;
        bool                       escortDead      = false;
        std::uint32_t              escortHp        = 0U;
        std::uint32_t              leaderHp        = 0U;
        bool                       leaderAlive     = false;
        bool                       leaderIdle      = false;
        bool                       leaderEnmity    = false;
        bool                       escortEnmity    = false;
        bool                       leaderHasEnmity = false;
        bool                       escortHasRow    = false;
        bool                       leaderHasRow    = false;
    };

    const auto runBlast = [](std::uint32_t commandId, bahamut::map::AoeRelation relation)
    {
        BlastOutcome                     outcome;
        bahamut::map::ZoneRegistry       zoneRegistry = MakeZoneRegistry();
        RecordingMobBattleCommandRuntime luaRuntime;
        luaRuntime.mobBattleActionAmount = 600U;
        bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);
        PrimeLoggedInRuntime(runtime);
        bahamut::map::MapSession* player = runtime.Sessions().GetSession(0x100U);
        if (player == nullptr || !player->character.has_value())
        {
            return outcome;
        }
        player->character->parameters.hp           = 3000U;
        player->character->parameters.hpMax        = 3000U;
        player->character->position.x              = 10.000;
        const bahamut::map::CharacterPosition spot = player->character->position;

        RegisterGroundBlastSkill(runtime, commandId, relation);
        const auto seedImperial = [&runtime, &spot](std::uint32_t actorId, double offsetX, std::uint32_t hp, bool locked)
        {
            bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(actorId);
            mob.actorId                 = actorId;
            mob.classId                 = 2280003U;
            mob.zoneId                  = 23001U;
            mob.hpMax                   = 500U;
            mob.hp                      = hp;
            mob.position                = { spot.x + offsetX, spot.y, spot.z, 0.000 };
            mob.homePosition            = mob.position;
            mob.isHostile               = true;
            mob.minimumHpLock           = locked;
        };
        seedImperial(kEscortActorId, 1.000, 5U, false);
        seedImperial(kLeaderActorId, -2.000, 500U, true);

        bahamut::map::MobState& caster              = SeedGroundBlastCaster(runtime, kCasterActorId, 0x100U);
        caster.activeSkillRequest                   = MakeGroundBlastRequest(kCasterActorId, 0x100U, commandId, spot);
        caster.skillResolveMillis                   = 9000U;
        const bahamut::map::MapMobTickResult impact = runtime.TickMobAt(kCasterActorId, 9000U);

        const auto rows   = CommandResultRowsFrom(impact.clientSends, kCasterActorId);
        const auto rowFor = [&rows](std::uint32_t actorId)
        {
            return std::any_of(
                rows.begin(),
                rows.end(),
                [actorId](const std::pair<std::uint32_t, std::uint16_t>& row)
                {
                    return row.first == actorId && row.second > 0U;
                });
        };
        const bahamut::map::MobState* escort = runtime.Mobs().Get(kEscortActorId);
        const bahamut::map::MobState* leader = runtime.Mobs().Get(kLeaderActorId);
        outcome.primed                       = escort != nullptr && leader != nullptr;
        for (const bahamut::map::BattleCommandRequest& request : luaRuntime.requests)
        {
            outcome.requestTargets.push_back(request.targetActorId);
        }
        outcome.playerHp     = player->Hp();
        outcome.escortDead   = escort != nullptr && escort->currentAIState == bahamut::map::MobAIState::Dead;
        outcome.escortHp     = escort != nullptr ? escort->hp : 0U;
        outcome.leaderHp     = leader != nullptr ? leader->hp : 0U;
        outcome.leaderAlive  = leader != nullptr && leader->currentAIState != bahamut::map::MobAIState::Dead;
        outcome.leaderIdle   = leader != nullptr && leader->currentAIState == bahamut::map::MobAIState::Idle;
        outcome.leaderEnmity = std::any_of(
            impact.clientSends.begin(),
            impact.clientSends.end(),
            [](const bahamut::protocol::SubPacket& packet)
            {
                return packet.header.sourceId == kLeaderActorId &&
                       HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetEnmityIndicator);
            });
        outcome.escortEnmity = escort != nullptr && escort->enmity.EnmityForEntity(kCasterActorId).has_value();
        outcome.leaderEnmity = leader != nullptr && leader->enmity.EnmityForEntity(kCasterActorId).has_value();
        outcome.escortHasRow = rowFor(kEscortActorId);
        outcome.leaderHasRow = rowFor(kLeaderActorId);
        return outcome;
    };

    const auto targeted = [](const BlastOutcome& outcome, std::uint32_t actorId)
    {
        return std::find(outcome.requestTargets.begin(), outcome.requestTargets.end(), actorId) !=
               outcome.requestTargets.end();
    };

    const BlastOutcome cannon = runBlast(kMagitekCannonId, bahamut::map::AoeRelation::AllCombatants);
    const BlastOutcome bomb   = runBlast(kBombTossId, bahamut::map::AoeRelation::Hostile);
    BAHAMUT_REQUIRE((cannon.primed && bomb.primed), "friendly fire runs should seed their imperials");
    BAHAMUT_REQUIRE((targeted(cannon, kEscortActorId) && targeted(cannon, kLeaderActorId) && cannon.escortHasRow && cannon.leaderHasRow), "the cannon should dispatch and land on both imperials in its circle");
    BAHAMUT_REQUIRE((cannon.escortDead && cannon.leaderAlive && cannon.leaderHp == 1U), "the cannon should kill the escort and leave the locked leader at 1 HP");
    BAHAMUT_REQUIRE((!cannon.escortEnmity && !cannon.leaderEnmity), "a blast between mobs of one allegiance should seed no enmity on the caster");
    BAHAMUT_REQUIRE((cannon.leaderIdle && !cannon.leaderEnmity), "an idle ally the blast spares should stay idle and paint no enmity on the caster");
    BAHAMUT_REQUIRE((targeted(cannon, 0x100U) && cannon.playerHp == 2400U), "the cannon should still hit the player");
    BAHAMUT_REQUIRE((!targeted(bomb, kEscortActorId) && !targeted(bomb, kLeaderActorId) && bomb.escortHp == 5U && bomb.leaderHp == 500U && bomb.playerHp == 2400U), "a hostile-only blast should leave the caster's allies untouched");
}

// NO_AUTO_ATTACK holds an engaged mob's swing across every delay, while a ground
// skill it was handed still resolves on time.
TEST_CASE("A mob with the no-auto-attack modifier holds its swing", "[map][map-runtime-mob]")
{
    constexpr std::uint32_t kMagitekCannonId = 23224U;
    constexpr std::uint32_t kMobActorId      = 0x904U;

    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
    auto& [characterFixture, zoneRegistry, luaRuntime, runtime] = primed;
    bahamut::map::MapSession* player                            = runtime.Sessions().GetSession(0x100U);
    BAHAMUT_REQUIRE((player != nullptr && player->character.has_value()), "swing hold player should resolve");
    player->character->parameters.hp           = 3000U;
    player->character->parameters.hpMax        = 3000U;
    const bahamut::map::CharacterPosition spot = player->character->position;

    RegisterGroundBlastSkill(runtime, kMagitekCannonId, bahamut::map::AoeRelation::AllCombatants);
    bahamut::map::MobState& mob = SeedGroundBlastCaster(runtime, kMobActorId, 0x100U);
    mob.position                = { spot.x + 1.000, spot.y, spot.z, 0.000 };
    mob.homePosition            = mob.position;
    mob.lastTickMillis          = 2900U;

    const auto swingsSince = [&luaRuntime](std::size_t from)
    {
        return std::count_if(
            luaRuntime.requests.begin() + static_cast<std::ptrdiff_t>(from),
            luaRuntime.requests.end(),
            [](const bahamut::map::BattleCommandRequest& request)
            {
                return request.commandType == bahamut::map::BattleCommandType::AutoAttack;
            });
    };

    static_cast<void>(runtime.TickMobAt(kMobActorId, 3000U));
    const bool swungUnheld = swingsSince(0U) == 1;

    runtime.Mobs().GetOrCreate(kMobActorId).noAutoAttack = true;
    const std::size_t heldFrom                           = luaRuntime.requests.size();
    for (const std::uint64_t now : { 6000U, 9000U, 12000U })
    {
        static_cast<void>(runtime.TickMobAt(kMobActorId, now));
    }
    const bool heldAcrossDelays = swingsSince(heldFrom) == 0 && luaRuntime.requests.size() == heldFrom;

    bahamut::map::MobState& held = runtime.Mobs().GetOrCreate(kMobActorId);
    held.activeSkillRequest      = MakeGroundBlastRequest(kMobActorId, 0x100U, kMagitekCannonId, spot);
    held.skillResolveMillis      = 13000U;
    static_cast<void>(runtime.TickMobAt(kMobActorId, 13000U));
    const bool skillResolved = luaRuntime.requests.size() == heldFrom + 1U &&
                               luaRuntime.requests.back().commandId == kMagitekCannonId &&
                               luaRuntime.requests.back().targetActorId == 0x100U;

    BAHAMUT_REQUIRE(swungUnheld, "an engaged mob in reach should swing once its delay passes");
    BAHAMUT_REQUIRE(heldAcrossDelays, "NO_AUTO_ATTACK should hold the swing across three delays");
    BAHAMUT_REQUIRE(skillResolved, "a held mob's queued ground skill should still resolve at its time");
}

TEST_CASE("Mob corpse despawns after delay", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    constexpr std::uint32_t kMobActorId = 0x601;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.hpMax                           = 50;
    mob.hp                              = 50;

    static_cast<void>(runtime.DamageMob(kMobActorId, 0x999, 100));

    const auto hasRemoveActor =
        [](const std::vector<bahamut::protocol::SubPacket>& sends)
    {
        for (const bahamut::protocol::SubPacket& packet : sends)
        {
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::RemoveActor))
            {
                return true;
            }
        }
        return false;
    };

    const bahamut::map::MapMobTickResult stampTick =
        runtime.TickMobAt(kMobActorId, 1000);
    const bool stillRegisteredAfterStamp =
        runtime.Mobs().Get(kMobActorId) != nullptr;

    const bahamut::map::MapMobTickResult earlyTick =
        runtime.TickMobAt(kMobActorId, 1000 + 18999);
    const bool stillRegisteredBeforeDelay =
        runtime.Mobs().Get(kMobActorId) != nullptr;

    const bahamut::map::MapMobTickResult despawnTick =
        runtime.TickMobAt(kMobActorId, 1000 + 19000);
    const bool removedAfterDelay =
        runtime.Mobs().Get(kMobActorId) == nullptr;

    BAHAMUT_REQUIRE(stillRegisteredAfterStamp, "the first dead-tick should stamp the clock, not despawn");
    BAHAMUT_REQUIRE(!hasRemoveActor(stampTick.clientSends), "the stamp tick should not broadcast RemoveActor");
    BAHAMUT_REQUIRE(stillRegisteredBeforeDelay, "the corpse should linger until the despawn delay elapses");
    BAHAMUT_REQUIRE(!hasRemoveActor(earlyTick.clientSends), "a tick before the despawn delay should not broadcast RemoveActor");
    BAHAMUT_REQUIRE(hasRemoveActor(despawnTick.clientSends), "reaching the despawn delay should broadcast RemoveActor");
    BAHAMUT_REQUIRE(removedAfterDelay, "the despawned corpse should be dropped from the registry");
}

TEST_CASE("Broadcast to zone filters sourced broadcasts by area of interest and lets addressed packets ignore it", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry({ 23001 });
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    constexpr std::uint32_t kZoneA      = 23001;
    constexpr std::uint32_t kNear       = 0x100;
    constexpr std::uint32_t kFar        = 0x200;
    constexpr std::uint32_t kMobActorId = 0x500;

    BAHAMUT_REQUIRE((RegisterZonePlayer(runtime, zoneRegistry, kNear, kZoneA, 0.0, 0.0) && RegisterZonePlayer(runtime, zoneRegistry, kFar, kZoneA, 1000.0, 1000.0)), "AoI test should register a near and a far player");

    std::optional<bahamut::protocol::SubPacket> move =
        bahamut::protocol::map::BuildMoveActorToPositionPacket(
            kMobActorId, 0.0f, 0.0f, 0.0f, 0.0f, 0);
    BAHAMUT_REQUIRE(move.has_value(), "AoI move packet should build");
    const bahamut::map::CharacterPosition source; // origin

    runtime.BroadcastToZone(
        kZoneA, { *move }, 0, source, bahamut::map::PublicBroadcastScope());
    const bool aoiFiltered =
        runtime.HasPendingSessionSends(kNear) && !runtime.HasPendingSessionSends(kFar);
    static_cast<void>(runtime.DrainPendingSessionSends(kNear));

    runtime.BroadcastToZone(
        kZoneA, { *move }, 0, std::nullopt, bahamut::map::PublicBroadcastScope());
    const bool zoneWideWithoutSource =
        runtime.HasPendingSessionSends(kNear) && runtime.HasPendingSessionSends(kFar);
    static_cast<void>(runtime.DrainPendingSessionSends(kNear));
    static_cast<void>(runtime.DrainPendingSessionSends(kFar));

    std::optional<bahamut::protocol::SubPacket> addressed =
        bahamut::protocol::map::BuildMoveActorToPositionPacket(
            kMobActorId, 0.0f, 0.0f, 0.0f, 0.0f, 0);
    BAHAMUT_REQUIRE(addressed.has_value(), "AoI addressed packet should build");
    addressed->header.targetId = kFar;
    runtime.BroadcastToZone(
        kZoneA, { *addressed }, 0, source, bahamut::map::PublicBroadcastScope());
    const bool addressedIgnoresAoi = runtime.HasPendingSessionSends(kFar);

    BAHAMUT_REQUIRE(aoiFiltered, "a sourced broadcast should reach the near player and skip the far one");
    BAHAMUT_REQUIRE(zoneWideWithoutSource, "a broadcast with no source position should fan zone-wide");
    BAHAMUT_REQUIRE(addressedIgnoresAoi, "an addressed packet should ignore AoI and reach its far target");
}

TEST_CASE("Broadcast to zone routes by target and zone", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry({ 23001, 24001 });
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    constexpr std::uint32_t kZoneA      = 23001;
    constexpr std::uint32_t kZoneB      = 24001;
    constexpr std::uint32_t kSessionA1  = 0x100;
    constexpr std::uint32_t kSessionA2  = 0x200;
    constexpr std::uint32_t kSessionB   = 0x300;
    constexpr std::uint32_t kMobActorId = 0x500;

    BAHAMUT_REQUIRE((RegisterZonePlayer(runtime, zoneRegistry, kSessionA1, kZoneA) && RegisterZonePlayer(runtime, zoneRegistry, kSessionA2, kZoneA) && RegisterZonePlayer(runtime, zoneRegistry, kSessionB, kZoneB)), "broadcast test should register two zone-A players and one zone-B player");

    std::optional<bahamut::protocol::SubPacket> move =
        bahamut::protocol::map::BuildMoveActorToPositionPacket(
            kMobActorId, 1.0f, 2.0f, 3.0f, 0.0f, 0);
    BAHAMUT_REQUIRE((move.has_value() && move->header.targetId == 0), "mob move send should build unaddressed (targetId == 0)");
    runtime.BroadcastToZone(
        kZoneA, { *move }, 0, std::nullopt, bahamut::map::PublicBroadcastScope());

    const bool fannedToZoneA =
        runtime.HasPendingSessionSends(kSessionA1) && runtime.HasPendingSessionSends(kSessionA2);
    const bool skippedZoneB = !runtime.HasPendingSessionSends(kSessionB);

    std::vector<bahamut::protocol::SubPacket> drainA1 =
        runtime.DrainPendingSessionSends(kSessionA1);
    std::vector<bahamut::protocol::SubPacket> drainA2 =
        runtime.DrainPendingSessionSends(kSessionA2);

    const bool a1GotCopy = drainA1.size() == 1 && HasOpcode(drainA1[0], bahamut::protocol::MapServerOpcode::MoveActorToPosition);
    const bool a2GotCopy = drainA2.size() == 1 && HasOpcode(drainA2[0], bahamut::protocol::MapServerOpcode::MoveActorToPosition);

    std::optional<bahamut::protocol::SubPacket> addressed =
        bahamut::protocol::map::BuildMoveActorToPositionPacket(
            kMobActorId, 4.0f, 5.0f, 6.0f, 0.0f, 0);
    BAHAMUT_REQUIRE(addressed.has_value(), "addressed send should build");
    addressed->header.targetId = kSessionA1;
    runtime.BroadcastToZone(
        kZoneA, { *addressed }, 0, std::nullopt, bahamut::map::PublicBroadcastScope());
    const bool addressedOnlyToA1 =
        runtime.HasPendingSessionSends(kSessionA1) && !runtime.HasPendingSessionSends(kSessionA2);
    static_cast<void>(runtime.DrainPendingSessionSends(kSessionA1));

    runtime.BroadcastToZone(
        kZoneA, { *move }, kSessionA1, std::nullopt, bahamut::map::PublicBroadcastScope());
    const bool excludeHonored =
        !runtime.HasPendingSessionSends(kSessionA1) && runtime.HasPendingSessionSends(kSessionA2);
    static_cast<void>(runtime.DrainPendingSessionSends(kSessionA2));

    std::optional<bahamut::protocol::SubPacket> addressedToB =
        bahamut::protocol::map::BuildMoveActorToPositionPacket(
            kMobActorId, 7.0f, 8.0f, 9.0f, 0.0f, 0);
    BAHAMUT_REQUIRE(addressedToB.has_value(), "out-of-zone addressed send should build");
    addressedToB->header.targetId = kSessionB; // in zone B, not zone A
    runtime.BroadcastToZone(
        kZoneA,
        { *addressedToB },
        0,
        std::nullopt,
        bahamut::map::PublicBroadcastScope());
    const bool addressedOutOfZoneDropped =
        !runtime.HasPendingSessionSends(kSessionB) && !runtime.HasPendingSessionSends(kSessionA1) && !runtime.HasPendingSessionSends(kSessionA2);

    std::optional<bahamut::protocol::SubPacket> addressedToA2 =
        bahamut::protocol::map::BuildMoveActorToPositionPacket(
            kMobActorId, 1.0f, 1.0f, 1.0f, 0.0f, 0);
    BAHAMUT_REQUIRE(addressedToA2.has_value(), "addressed-exclude send should build");
    addressedToA2->header.targetId = kSessionA2;
    runtime.BroadcastToZone(
        kZoneA,
        { *addressedToA2 },
        kSessionA2,
        std::nullopt,
        bahamut::map::PublicBroadcastScope());
    const bool addressedExcludeHonored = !runtime.HasPendingSessionSends(kSessionA2);

    std::optional<bahamut::protocol::SubPacket> p1 =
        bahamut::protocol::map::BuildMoveActorToPositionPacket(0x501, 0.0f, 0.0f, 0.0f, 0.0f, 0);
    std::optional<bahamut::protocol::SubPacket> p2 =
        bahamut::protocol::map::BuildMoveActorToPositionPacket(0x502, 0.0f, 0.0f, 0.0f, 0.0f, 0);
    std::optional<bahamut::protocol::SubPacket> p3 =
        bahamut::protocol::map::BuildMoveActorToPositionPacket(0x503, 0.0f, 0.0f, 0.0f, 0.0f, 0);
    BAHAMUT_REQUIRE((p1.has_value() && p2.has_value() && p3.has_value()), "ordering-batch sends should build");
    std::vector<bahamut::protocol::SubPacket> batch{ *p1, *p2, *p3 };
    runtime.BroadcastToZone(
        kZoneA, batch, 0, std::nullopt, bahamut::map::PublicBroadcastScope());
    std::vector<bahamut::protocol::SubPacket> drainOrdered =
        runtime.DrainPendingSessionSends(kSessionA1);
    const bool orderPreserved = drainOrdered.size() == 3 && drainOrdered[0].header.sourceId == 0x501 && drainOrdered[1].header.sourceId == 0x502 && drainOrdered[2].header.sourceId == 0x503;

    BAHAMUT_REQUIRE(fannedToZoneA, "an unaddressed send should fan to every zone-A session");
    BAHAMUT_REQUIRE(skippedZoneB, "a zone-A broadcast must never reach a zone-B session");
    BAHAMUT_REQUIRE((a1GotCopy && a2GotCopy), "each zone-A session should drain exactly one copy of the move");
    BAHAMUT_REQUIRE(addressedOnlyToA1, "an addressed send should route only to its targetId session");
    BAHAMUT_REQUIRE(excludeHonored, "excludeSessionId should drop that recipient from the fan");
    BAHAMUT_REQUIRE(addressedOutOfZoneDropped, "an addressed send to an out-of-zone target should be dropped, not fanned");
    BAHAMUT_REQUIRE(addressedExcludeHonored, "the addressed branch should honor excludeSessionId");
    BAHAMUT_REQUIRE(orderPreserved, "a multi-packet batch should land in each bucket in batch order");
}

TEST_CASE("Tick mobs broadcasts to zone audience", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry({ 23001, 24001 });
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    constexpr std::uint32_t kZoneA      = 23001;
    constexpr std::uint32_t kZoneB      = 24001;
    constexpr std::uint32_t kSessionA1  = 0x100;
    constexpr std::uint32_t kSessionA2  = 0x200;
    constexpr std::uint32_t kSessionB   = 0x300;
    constexpr std::uint32_t kMobActorId = 0x601;

    BAHAMUT_REQUIRE((RegisterZonePlayer(runtime, zoneRegistry, kSessionA1, kZoneA) && RegisterZonePlayer(runtime, zoneRegistry, kSessionA2, kZoneA) && RegisterZonePlayer(runtime, zoneRegistry, kSessionB, kZoneB)), "tick-broadcast test should register the zone audiences");

    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                 = kMobActorId;
    mob.classId                 = 2201407;
    mob.zoneId                  = kZoneA;
    mob.hpMax                   = 50;
    mob.hp                      = 50;

    static_cast<void>(runtime.DamageMob(kMobActorId, 0x999, 100));
    runtime.TickMobs(1000);
    const bool quietBeforeDespawn =
        !runtime.HasPendingSessionSends(kSessionA1) && !runtime.HasPendingSessionSends(kSessionA2);
    runtime.TickMobs(1000 + 19000);

    std::vector<bahamut::protocol::SubPacket> drainA1 =
        DrainViaStageBPoll(runtime, kSessionA1);
    std::vector<bahamut::protocol::SubPacket> drainA2 =
        DrainViaStageBPoll(runtime, kSessionA2);
    std::vector<bahamut::protocol::SubPacket> drainB =
        DrainViaStageBPoll(runtime, kSessionB);

    const auto isRemoveActorStampedTo =
        [](const std::vector<bahamut::protocol::SubPacket>& sends, std::uint32_t target)
    {
        return sends.size() == 1 && HasOpcode(sends[0], bahamut::protocol::MapServerOpcode::RemoveActor) && sends[0].header.targetId == target;
    };

    BAHAMUT_REQUIRE(quietBeforeDespawn, "the stamp tick should not broadcast (no RemoveActor yet)");
    BAHAMUT_REQUIRE(isRemoveActorStampedTo(drainA1, kSessionA1), "the despawn should broadcast RemoveActor stamped to zone-A session 1");
    BAHAMUT_REQUIRE(isRemoveActorStampedTo(drainA2, kSessionA2), "the despawn should broadcast RemoveActor stamped to zone-A session 2");
    BAHAMUT_REQUIRE(drainB.empty(), "the despawn must not reach a session in another zone");
}

static double ReadWireFloatAt(const bahamut::protocol::SubPacket& packet, std::size_t offset)
{
    float value = 0.0f;
    std::memcpy(&value, packet.payload.data() + offset, sizeof(float));
    return static_cast<double>(value);
}

TEST_CASE("Mob pursues target to melee ring", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    BAHAMUT_REQUIRE(LoginHarnessPlayer(runtime, 0x100), "movement test player login should succeed");
    GiveHarnessPlayerHp(runtime);

    constexpr std::uint32_t kMobActorId = 0x700;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001;
    mob.hpMax                           = 500;
    mob.hp                              = 500;
    mob.position                        = { 9.000, 0.000, 0.000, 0.000 }; // 9y out along +x from the origin player
    mob.homePosition                    = mob.position;
    mob.currentAIState                  = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100, 100.0);
    mob.lastTickMillis = 1000;

    // The ring is centre to centre: both body radii plus the melee stop gap.
    const double ring = bahamut::map::battle::MeleeStopDistance(
        bahamut::map::battle::BodyRadius(mob),
        bahamut::map::battle::BodyRadius(*runtime.Sessions().GetSession(0x100)),
        mob.attackRange);
    const auto expectedSteps =
        static_cast<std::size_t>(std::ceil((9.0 - ring) / 0.5 - 1e-9));

    std::vector<std::uint16_t> moveStates;
    bool                       everInsideRing = false;
    double                     lastWireX      = 0.000;
    for (int i = 1; i <= 24; ++i)
    {
        const std::uint64_t                  now = 1000 + static_cast<std::uint64_t>(i) * 100;
        const bahamut::map::MapMobTickResult tick =
            runtime.TickMobAt(kMobActorId, now);
        for (const bahamut::protocol::SubPacket& packet : tick.clientSends)
        {
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::MoveActorToPosition))
            {
                moveStates.push_back(ReadUInt16At(packet.payload, 0x18));
                lastWireX = ReadWireFloatAt(packet, 0x08);
                if (lastWireX < ring - 1e-2)
                {
                    everInsideRing = true;
                }
            }
        }
        const bahamut::map::MobState* live = runtime.Mobs().Get(kMobActorId);
        if (live != nullptr && live->position.x < ring - 1e-2)
        {
            everInsideRing = true;
        }
    }

    const bahamut::map::MobState* finalMob  = runtime.Mobs().Get(kMobActorId);
    const double                  finalDist = finalMob != nullptr
                                                  ? std::sqrt(finalMob->position.x * finalMob->position.x + finalMob->position.z * finalMob->position.z)
                                                  : 0.0;

    const bool cadenceOk = moveStates.size() == expectedSteps && moveStates.back() == 0 &&
                           std::all_of(moveStates.begin(), moveStates.end() - 1, [](const std::uint16_t state)
                                       {
                                           return state == 2;
                                       });

    BAHAMUT_REQUIRE((finalMob != nullptr && std::abs(finalDist - ring) < 1e-2), "the mob should converge onto the melee stop ring");
    BAHAMUT_REQUIRE(!everInsideRing, "the mob must never report a position inside its stop ring");
    BAHAMUT_REQUIRE(cadenceOk, "0x00CF should emit on every step (running) and on arrival (state 0)");
    BAHAMUT_REQUIRE(std::abs(lastWireX - ring) < 1e-2, "the arrival packet should report the ring position");
}

// A fight the player starts flips the monster straight to Aggro inside
// DamageMob, so the tick never sees the idle-to-combat edge. The combat
// entry has to ride the damage result, once.
TEST_CASE("Player started fight sends combat entry once", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    BAHAMUT_REQUIRE(LoginHarnessPlayer(runtime, 0x100), "combat entry player login should succeed");
    bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "combat entry session should hold a character");
    session->zoneInComplete           = true;
    session->updatesLocked            = false;
    const std::uint32_t playerActorId = session->character->id;
    session->character->position      = { 0.0, 0.0, 0.0, 0.0 };
    // A claim outlives only a living holder.
    session->character->parameters.hpMax = session->character->parameters.hp = 2000U;

    constexpr std::uint32_t kMobActorId = 0x700;
    bahamut::map::MobState& monster     = runtime.Mobs().GetOrCreate(kMobActorId);
    monster.classId                     = 2201407;
    monster.zoneId                      = session->zoneId;
    monster.isHostile                   = true;
    monster.hpMax                       = 500;
    monster.hp                          = 500;
    monster.position                    = { 1.0, 0.0, 0.0, 0.0 };
    monster.homePosition                = monster.position;
    monster.currentAIState              = bahamut::map::MobAIState::Idle;

    BAHAMUT_REQUIRE(RegisterZonePlayer(runtime, zoneRegistry, session->sessionId, session->zoneId), "combat entry viewer should register in the zone");
    session->streamedActorIds.push_back(kMobActorId);

    const bahamut::map::MapMobDamageResult hit =
        runtime.DamageMob(kMobActorId, playerActorId, 10);
    const std::vector<bahamut::protocol::SubPacket>& sends = hit.clientSends;

    const auto enmity = std::find_if(
        sends.begin(),
        sends.end(),
        [](const bahamut::protocol::SubPacket& packet)
        {
            return packet.header.sourceId == kMobActorId &&
                   HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetEnmityIndicator);
        });
    bool activeTrio = false;
    for (std::size_t i = 0; i + 2 < sends.size(); ++i)
    {
        if (sends[i].header.sourceId == kMobActorId &&
            HasOpcode(sends[i], bahamut::protocol::MapServerOpcode::SetActorState) &&
            !sends[i].payload.empty() &&
            sends[i].payload[0] == static_cast<std::uint8_t>(bahamut::protocol::map::kSetActorStateActive) &&
            HasOpcode(sends[i + 1], bahamut::protocol::MapServerOpcode::CommandResultX00) &&
            HasOpcode(sends[i + 2], bahamut::protocol::MapServerOpcode::CommandResultX01))
        {
            activeTrio = true;
        }
    }
    // A player-started fight claims the mob: the occupancy group precedes
    // hateType 3, and the unclaimed engaged plate never shows.
    const auto occupancySet = std::find_if(
        sends.begin(),
        sends.end(),
        [](const bahamut::protocol::SubPacket& packet)
        {
            return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetOccupancyGroup) &&
                   ReadUInt64At(packet.payload, 0x10) != 0U;
        });
    const auto claimedPlate = std::find_if(
        sends.begin(),
        sends.end(),
        [](const bahamut::protocol::SubPacket& packet)
        {
            return IsNpcHateTypeUpdate(packet, kMobActorId, 3U);
        });
    const bool                                      engagedPlate = occupancySet != sends.end() && claimedPlate != sends.end() &&
                                                                   occupancySet < claimedPlate &&
                                                                   !std::any_of(
                                                                       sends.begin(),
                                                                       sends.end(),
                                                                       [](const bahamut::protocol::SubPacket& packet)
                                                                       {
                                      return IsNpcHateTypeUpdate(packet, kMobActorId, 2U);
                                                                       });
    const std::vector<bahamut::protocol::SubPacket> facing       = MovesFrom(sends, kMobActorId);

    const bahamut::map::MobState* afterHit = runtime.Mobs().Get(kMobActorId);
    BAHAMUT_REQUIRE(hit.Succeeded(), "a non-lethal hit should succeed");
    BAHAMUT_REQUIRE((afterHit != nullptr && afterHit->currentAIState == bahamut::map::MobAIState::Aggro), "the hit should put the idle monster into Aggro");
    BAHAMUT_REQUIRE((enmity != sends.end() && enmity->header.targetId == session->sessionId && ReadUInt32At(enmity->payload, 0x00) == playerActorId && ReadUInt16At(enmity->payload, 0x04) == 100U), "the hit should paint the enmity gem onto the attacker");
    BAHAMUT_REQUIRE(activeTrio, "the hit should send SetActorState Active followed by X00 and X01");
    BAHAMUT_REQUIRE(engagedPlate, "the hit should send the occupancy group, then npcWork.hateType 3");
    BAHAMUT_REQUIRE((facing.size() == 1 && SameRotation(ReadWireFloatAt(facing[0], 0x14), FacingToward(1.0, 0.0, 0.0, 0.0)) && std::abs(ReadWireFloatAt(facing[0], 0x08) - 1.0) < 1e-6 && ReadUInt16At(facing[0].payload, 0x18) == 0U), "the hit should turn the monster in place toward the attacker");

    const bahamut::map::MapMobTickResult tick =
        runtime.TickMobAt(kMobActorId, 2000);
    const bool repeated = std::any_of(
        tick.clientSends.begin(),
        tick.clientSends.end(),
        [](const bahamut::protocol::SubPacket& packet)
        {
            return packet.header.sourceId == kMobActorId &&
                   (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetEnmityIndicator) ||
                    HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorState) ||
                    HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetOccupancyGroup) ||
                    IsNpcHateTypeUpdate(packet, kMobActorId, 2U) ||
                    IsNpcHateTypeUpdate(packet, kMobActorId, 3U));
        });
    const bahamut::map::MobState* afterTick = runtime.Mobs().Get(kMobActorId);

    BAHAMUT_REQUIRE((afterTick != nullptr && afterTick->currentAIState == bahamut::map::MobAIState::Engaged), "the next tick should move the monster from Aggro to Engaged");
    BAHAMUT_REQUIRE(!repeated, "the next tick should not send the combat entry a second time");
    BAHAMUT_REQUIRE(MovesFrom(tick.clientSends, kMobActorId).empty(), "the next tick should not resend a facing the client already has");
}

// An engaged melee monster inside its stop ring turns in place: one 0x00CF per
// facing change past the threshold, none while the target stands still or
// shifts slightly.
TEST_CASE("Engaged mob faces target inside stop ring", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    BAHAMUT_REQUIRE(LoginHarnessPlayer(runtime, 0x100), "facing test player login should succeed");
    GiveHarnessPlayerHp(runtime);
    bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "facing test session should hold a character");
    const std::uint32_t playerActorId = session->character->id;
    session->character->position      = { 0.0, 0.0, 0.0, 0.0 };

    constexpr std::uint32_t kMobActorId = 0x700;
    bahamut::map::MobState& monster     = runtime.Mobs().GetOrCreate(kMobActorId);
    monster.classId                     = 2201407;
    monster.zoneId                      = session->zoneId;
    monster.isHostile                   = true;
    monster.hpMax                       = 500;
    monster.hp                          = 500;
    monster.combatDelayMs               = 1000000;
    monster.position                    = { 1.0, 0.0, 0.0, FacingToward(1.0, 0.0, 0.0, 0.0) };
    monster.homePosition                = monster.position;
    monster.currentAIState              = bahamut::map::MobAIState::Engaged;
    monster.enmity.AddEnmity(playerActorId, 100.0);
    monster.lastTickMillis = 1000;

    std::uint64_t now  = 1000;
    const auto    tick = [&]()
    {
        now += 100;
        return MovesFrom(runtime.TickMobAt(kMobActorId, now).clientSends, kMobActorId);
    };
    const auto moveTarget = [&](double x, double z)
    {
        runtime.Sessions().GetSession(0x100)->character->position = { x, 0.0, z, 0.0 };
    };

    const std::vector<bahamut::protocol::SubPacket> still      = tick();
    const std::vector<bahamut::protocol::SubPacket> stillAgain = tick();
    moveTarget(1.0, 1.0);
    const std::vector<bahamut::protocol::SubPacket> quarterTurn = tick();
    const std::vector<bahamut::protocol::SubPacket> afterTurn   = tick();
    moveTarget(1.05, 1.0);
    const std::vector<bahamut::protocol::SubPacket> smallShift = tick();
    moveTarget(2.0, 0.0);
    const std::vector<bahamut::protocol::SubPacket> secondTurn   = tick();
    const std::vector<bahamut::protocol::SubPacket> afterSecond  = tick();
    const bahamut::map::MobState*                   finalMonster = runtime.Mobs().Get(kMobActorId);

    const auto turnedTo = [](const std::vector<bahamut::protocol::SubPacket>& moves, double x, double z)
    {
        return moves.size() == 1 &&
               SameRotation(ReadWireFloatAt(moves[0], 0x14), FacingToward(1.0, 0.0, x, z)) &&
               std::abs(ReadWireFloatAt(moves[0], 0x08) - 1.0) < 1e-6 &&
               std::abs(ReadWireFloatAt(moves[0], 0x10)) < 1e-6 &&
               ReadUInt16At(moves[0].payload, 0x18) == 0U;
    };

    BAHAMUT_REQUIRE((still.empty() && stillAgain.empty()), "a monster already facing a still target should send no 0x00CF");
    BAHAMUT_REQUIRE(turnedTo(quarterTurn, 1.0, 1.0), "a quarter turn of the target should send one in-place 0x00CF");
    BAHAMUT_REQUIRE(afterTurn.empty(), "the facing should not repeat while the target holds still");
    BAHAMUT_REQUIRE(smallShift.empty(), "a shift under the facing threshold should send nothing");
    BAHAMUT_REQUIRE(turnedTo(secondTurn, 2.0, 0.0), "a second turn past the threshold should send one more 0x00CF");
    BAHAMUT_REQUIRE(afterSecond.empty(), "the second facing should not repeat");
    BAHAMUT_REQUIRE((finalMonster != nullptr && std::abs(finalMonster->position.x - 1.0) < 1e-9 && std::abs(finalMonster->position.z) < 1e-9), "a monster inside its stop ring should not move while it turns");
}

TEST_CASE("Mob caster stands back from target", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    BAHAMUT_REQUIRE(LoginHarnessPlayer(runtime, 0x100), "caster standback test player login should succeed");
    GiveHarnessPlayerHp(runtime);

    constexpr std::uint32_t kMobActorId = 0x701;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001;
    mob.hpMax                           = 500;
    mob.hp                              = 500;
    mob.isCaster                        = true;
    mob.spellId                         = 27313U; // a fixed-spell caster between casts holds its ring
    mob.nextCastMs                      = 1000000U;
    mob.isHostile                       = true;
    mob.position                        = { 20.000, 0.000, 0.000, 0.000 }; // 20y out, beyond the 15y ring
    mob.homePosition                    = mob.position;
    mob.currentAIState                  = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100, 100.0);
    mob.lastTickMillis = 1000;

    std::size_t moveCount           = 0;
    bool        everInsideStandback = false;
    for (int i = 1; i <= 16; ++i)
    {
        const std::uint64_t                  now = 1000 + static_cast<std::uint64_t>(i) * 100;
        const bahamut::map::MapMobTickResult tick =
            runtime.TickMobAt(kMobActorId, now);
        moveCount += CountOpcode(
            tick.clientSends,
            bahamut::protocol::MapServerOpcode::MoveActorToPosition);
        const bahamut::map::MobState* live = runtime.Mobs().Get(kMobActorId);
        if (live != nullptr && live->position.x < 15.0 - 1e-2)
        {
            everInsideStandback = true;
        }
    }

    const bahamut::map::MobState* finalMob  = runtime.Mobs().Get(kMobActorId);
    const double                  finalDist = finalMob != nullptr
                                                  ? std::sqrt(finalMob->position.x * finalMob->position.x + finalMob->position.z * finalMob->position.z)
                                                  : 0.0;

    BAHAMUT_REQUIRE((finalMob != nullptr && std::abs(finalDist - 15.0) < 1e-2), "a caster should park on the 15y standback ring, not close to melee");
    BAHAMUT_REQUIRE(moveCount >= 1, "the caster should actually pursue from 20y to the ring (not spawn parked)");
    BAHAMUT_REQUIRE(!everInsideStandback, "the caster must never step inside its 15y standback ring");
}

// An enemy caster-job mob with nothing to cast fights like a melee mob. One with
// a fixed spell keeps the standback ring and never swings.
TEST_CASE("Idle caster mob closes to melee and swings", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    BAHAMUT_REQUIRE(LoginHarnessPlayer(runtime, 0x100), "idle caster test player login should succeed");
    GiveHarnessPlayerHp(runtime);

    const auto seed = [&runtime](const std::uint32_t actorId, const std::uint16_t spellId)
    {
        bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(actorId);
        mob.actorId                 = actorId;
        mob.classId                 = 2201407;
        mob.zoneId                  = 23001;
        mob.hpMax                   = 500;
        mob.hp                      = 500;
        mob.isHostile               = true;
        mob.isCaster                = true;
        mob.spellId                 = spellId;
        mob.nextCastMs              = 1000000U;
        mob.skillListId             = 0U;
        mob.position                = { 9.000, 0.000, 0.000, 0.000 }; // inside the 15y standback ring
        mob.homePosition            = mob.position;
        mob.currentAIState          = bahamut::map::MobAIState::Engaged;
        mob.enmity.AddEnmity(0x100, 100.0);
        mob.lastTickMillis = 2900;
    };
    constexpr std::uint32_t kIdleCaster  = 0x710;
    constexpr std::uint32_t kSpellCaster = 0x711;
    seed(kIdleCaster, 0U);
    seed(kSpellCaster, 27313U);

    std::size_t idleSwings  = 0U;
    std::size_t spellSwings = 0U;
    for (int i = 0; i <= 31; ++i)
    {
        const std::uint64_t now = 3000 + static_cast<std::uint64_t>(i) * 100;
        idleSwings += CountOpcode(runtime.TickMobAt(kIdleCaster, now).clientSends, bahamut::protocol::MapServerOpcode::CommandResultX00);
        spellSwings += CountOpcode(runtime.TickMobAt(kSpellCaster, now).clientSends, bahamut::protocol::MapServerOpcode::CommandResultX00);
    }

    const bahamut::map::MobState* idle  = runtime.Mobs().Get(kIdleCaster);
    const bahamut::map::MobState* spell = runtime.Mobs().Get(kSpellCaster);
    BAHAMUT_REQUIRE((idle != nullptr && spell != nullptr), "idle caster test mobs should resolve");
    const double ring = bahamut::map::battle::MeleeStopDistance(
        bahamut::map::battle::BodyRadius(*idle),
        bahamut::map::battle::BodyRadius(*runtime.Sessions().GetSession(0x100)),
        idle->attackRange);

    BAHAMUT_REQUIRE(std::abs(std::hypot(idle->position.x, idle->position.z) - ring) < 1e-2, "a caster with nothing to cast should close to the melee ring");
    BAHAMUT_REQUIRE(idleSwings >= 1U, "a caster with nothing to cast should land auto-attack swings");
    BAHAMUT_REQUIRE(std::abs(spell->position.x - 9.0) < 1e-6, "a caster with a fixed spell should hold its standback ring");
    BAHAMUT_REQUIRE(spellSwings == 0U, "a caster with a fixed spell should not swing");
}

// An engaged melee mob that has arrived stays put while the target drifts less
// than kMeleeSpreadHoldSlackYalms, and steps again once the target is farther.
TEST_CASE("Engaged mob holds its ring through small target drift", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    BAHAMUT_REQUIRE(LoginHarnessPlayer(runtime, 0x100), "hold slack test player login should succeed");
    GiveHarnessPlayerHp(runtime);
    bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "hold slack test session should hold a character");
    const std::uint32_t playerActorId = session->character->id;
    session->character->position      = { 0.0, 0.0, 0.0, 0.0 };

    constexpr std::uint32_t kMobActorId = 0x712;
    bahamut::map::MobState& monster     = runtime.Mobs().GetOrCreate(kMobActorId);
    monster.classId                     = 2201407;
    monster.zoneId                      = session->zoneId;
    monster.isHostile                   = true;
    monster.hpMax                       = 500;
    monster.hp                          = 500;
    monster.combatDelayMs               = 1000000;
    const double ring                   = bahamut::map::battle::MeleeStopDistance(
        bahamut::map::battle::BodyRadius(monster), bahamut::map::battle::BodyRadius(*session), monster.attackRange);
    monster.position       = { ring, 0.0, 0.0, FacingToward(ring, 0.0, 0.0, 0.0) };
    monster.homePosition   = monster.position;
    monster.currentAIState = bahamut::map::MobAIState::Engaged;
    monster.enmity.AddEnmity(playerActorId, 100.0);
    monster.lastTickMillis = 1000;

    std::uint64_t now  = 1000;
    const auto    tick = [&]()
    {
        now += 100;
        return MovesFrom(runtime.TickMobAt(kMobActorId, now).clientSends, kMobActorId);
    };
    const auto moveTarget = [&](const double x)
    {
        runtime.Sessions().GetSession(0x100)->character->position = { x, 0.0, 0.0, 0.0 };
    };

    const std::vector<bahamut::protocol::SubPacket> atRing = tick();
    moveTarget(-0.2);
    const std::vector<bahamut::protocol::SubPacket> withinSlack = tick();
    const double                                    heldX       = runtime.Mobs().Get(kMobActorId)->position.x;
    moveTarget(-0.5);
    const std::vector<bahamut::protocol::SubPacket> pastSlack = tick();
    const double                                    steppedX  = runtime.Mobs().Get(kMobActorId)->position.x;

    BAHAMUT_REQUIRE(atRing.empty(), "a mob on its ring should send no step");
    BAHAMUT_REQUIRE((withinSlack.empty() && std::abs(heldX - ring) < 1e-9), "target drift within the slack should not move the mob or send a step");
    BAHAMUT_REQUIRE((!pastSlack.empty() && steppedX < ring - 1e-6), "target drift past the slack should step the mob again");
}

TEST_CASE("Mob auto attack is gated by range", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    BAHAMUT_REQUIRE(LoginHarnessPlayer(runtime, 0x100), "range-gate test player login should succeed");
    GiveHarnessPlayerHp(runtime);
    const bahamut::map::MapSession* player = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((player != nullptr && player->character.has_value()), "range-gate test player should have a character");
    const bahamut::map::CharacterPosition targetPosition = player->character->position;

    const auto seedEngaged =
        [&runtime](std::uint32_t actorId, double x, bool isCaster)
    {
        bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(actorId);
        mob.actorId                 = actorId;
        mob.classId                 = 2201407;
        mob.zoneId                  = 23001;
        mob.hpMax                   = 500;
        mob.hp                      = 500;
        mob.isCaster                = isCaster;
        mob.spellId                 = isCaster ? 27313U : 0U; // a fixed-spell caster between casts holds its ring
        mob.nextCastMs              = 1000000U;
        mob.isHostile               = isCaster;
        mob.position                = { x, 0.000, 0.000, 0.000 };
        mob.homePosition            = mob.position;
        mob.currentAIState          = bahamut::map::MobAIState::Engaged;
        mob.enmity.AddEnmity(0x100, 100.0);
        mob.lastTickMillis = 2900;
    };

    constexpr std::uint32_t kMeleeInRange    = 0x702;
    constexpr std::uint32_t kMeleeOutOfRange = 0x703;
    constexpr std::uint32_t kCasterInRange   = 0x704;
    seedEngaged(kMeleeInRange, 1.0, false);    // inside the melee stop ring
    seedEngaged(kMeleeOutOfRange, 9.0, false); // beyond melee reach
    seedEngaged(kCasterInRange, 2.0, true);    // in range but a caster
    const bahamut::map::CharacterPosition inRangePosition =
        runtime.Mobs().Get(kMeleeInRange)->position;
    const bahamut::map::CharacterPosition outRangePosition =
        runtime.Mobs().Get(kMeleeOutOfRange)->position;
    const bahamut::map::CharacterPosition casterPosition =
        runtime.Mobs().Get(kCasterInRange)->position;

    const bahamut::map::MapMobTickResult inRangeTick =
        runtime.TickMobAt(kMeleeInRange, 3000);
    const bahamut::map::MapMobTickResult outRangeTick =
        runtime.TickMobAt(kMeleeOutOfRange, 3000);
    const bahamut::map::MapMobTickResult casterTick =
        runtime.TickMobAt(kCasterInRange, 3000);

    const std::vector<bahamut::protocol::SubPacket> inRangeMoves =
        MovesFrom(inRangeTick.clientSends, kMeleeInRange);
    const std::vector<bahamut::protocol::SubPacket> outRangeMoves =
        MovesFrom(outRangeTick.clientSends, kMeleeOutOfRange);
    const std::vector<bahamut::protocol::SubPacket> casterMoves =
        MovesFrom(casterTick.clientSends, kCasterInRange);
    const bahamut::map::MobState* inRangeMobAfter  = runtime.Mobs().Get(kMeleeInRange);
    const bahamut::map::MobState* outRangeMobAfter = runtime.Mobs().Get(kMeleeOutOfRange);
    const bahamut::map::MobState* casterAfter      = runtime.Mobs().Get(kCasterInRange);
    const bool                    inRangeStayedStill =
        inRangeMobAfter != nullptr &&
        std::abs(inRangeMobAfter->position.x - inRangePosition.x) < 1e-6 &&
        std::abs(inRangeMobAfter->position.y - inRangePosition.y) < 1e-6 &&
        std::abs(inRangeMobAfter->position.z - inRangePosition.z) < 1e-6;
    const bool outRangePursued =
        outRangeMobAfter != nullptr &&
        std::hypot(outRangeMobAfter->position.x - targetPosition.x,
                   outRangeMobAfter->position.z - targetPosition.z) <
            std::hypot(outRangePosition.x - targetPosition.x,
                       outRangePosition.z - targetPosition.z);
    const bool outRangeSentTranslation = std::any_of(
        outRangeMoves.begin(),
        outRangeMoves.end(),
        [&outRangePosition](const bahamut::protocol::SubPacket& packet)
        {
            return packet.payload.size() >= 0x1AU &&
                   (std::abs(ReadWireFloatAt(packet, 0x08) - outRangePosition.x) >= 1e-6 ||
                    std::abs(ReadWireFloatAt(packet, 0x0C) - outRangePosition.y) >= 1e-6 ||
                    std::abs(ReadWireFloatAt(packet, 0x10) - outRangePosition.z) >= 1e-6);
        });
    const bool casterStayedStill =
        casterAfter != nullptr &&
        std::abs(casterAfter->position.x - casterPosition.x) < 1e-6 &&
        std::abs(casterAfter->position.y - casterPosition.y) < 1e-6 &&
        std::abs(casterAfter->position.z - casterPosition.z) < 1e-6;
    const auto reArmedAt3000 = [&runtime](std::uint32_t actorId)
    {
        const bahamut::map::MobState* mob = runtime.Mobs().Get(actorId);
        return mob != nullptr && mob->activeBattleCommand.LastAttackAt() == 3000U;
    };
    const auto swingStillReady = [&runtime](std::uint32_t actorId)
    {
        const bahamut::map::MobState* mob = runtime.Mobs().Get(actorId);
        return mob != nullptr && mob->activeBattleCommand.LastAttackAt() != 3000U;
    };

    BAHAMUT_REQUIRE((inRangeMoves.size() == 1U && IsStationaryFacingPacket(inRangeMoves.front(), kMeleeInRange, inRangePosition, targetPosition) && inRangeStayedStill), "an in-range melee mob should face its target without translating");
    BAHAMUT_REQUIRE((CountOpcode(inRangeTick.clientSends, bahamut::protocol::MapServerOpcode::CommandResultX00) == 1U && CountOpcode(inRangeTick.clientSends, bahamut::protocol::MapServerOpcode::CommandResultX01) == 0U), "an in-range melee mob should emit its animation-only auto-attack");
    BAHAMUT_REQUIRE((!outRangeMoves.empty() && outRangePursued && outRangeSentTranslation && CountOpcode(outRangeTick.clientSends, bahamut::protocol::MapServerOpcode::CommandResultX00) == 0U && CountOpcode(outRangeTick.clientSends, bahamut::protocol::MapServerOpcode::CommandResultX01) == 0U), "an out-of-range mob should translate toward its target without attacking");
    BAHAMUT_REQUIRE((casterMoves.size() == 1U && IsStationaryFacingPacket(casterMoves.front(), kCasterInRange, casterPosition, targetPosition) && casterStayedStill && CountOpcode(casterTick.clientSends, bahamut::protocol::MapServerOpcode::CommandResultX00) == 0U && CountOpcode(casterTick.clientSends, bahamut::protocol::MapServerOpcode::CommandResultX01) == 0U), "an in-range caster should face its target without moving or attacking");
    BAHAMUT_REQUIRE(swingStillReady(kMeleeOutOfRange), "an out-of-range mob keeps its swing ready for when it closes");
    BAHAMUT_REQUIRE(reArmedAt3000(kMeleeInRange), "an in-range melee mob should arm its auto-attack clock");
    BAHAMUT_REQUIRE(swingStillReady(kCasterInRange), "a caster that never swings leaves its swing clock alone");
}

TEST_CASE("Mob pursues then swings in range", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    BAHAMUT_REQUIRE(LoginHarnessPlayer(runtime, 0x100), "pursue-then-swing test player login should succeed");
    GiveHarnessPlayerHp(runtime);

    constexpr std::uint32_t kMobActorId = 0x705;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001;
    mob.hpMax                           = 500;
    mob.hp                              = 500;
    mob.position                        = { 9.000, 0.000, 0.000, 0.000 }; // out of melee reach
    mob.homePosition                    = mob.position;
    mob.currentAIState                  = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100, 100.0);
    mob.lastTickMillis = 2900;

    std::size_t moveCount         = 0;
    bool        swingOnFirstTick  = false;
    bool        swingedEventually = false;
    for (int i = 0; i <= 31; ++i)
    {
        const std::uint64_t                  now = 3000 + static_cast<std::uint64_t>(i) * 100;
        const bahamut::map::MapMobTickResult tick =
            runtime.TickMobAt(kMobActorId, now);
        moveCount += CountOpcode(
            tick.clientSends,
            bahamut::protocol::MapServerOpcode::MoveActorToPosition);
        const bool swung = std::any_of(
            tick.clientSends.begin(), tick.clientSends.end(), [](const bahamut::protocol::SubPacket& packet)
            {
                return HasOpcode(
                    packet, bahamut::protocol::MapServerOpcode::CommandResultX00);
            });
        if (swung)
        {
            swingedEventually = true;
            if (i == 0)
            {
                swingOnFirstTick = true;
            }
        }
    }

    const bahamut::map::MobState* finalMob  = runtime.Mobs().Get(kMobActorId);
    const double                  finalDist = finalMob != nullptr
                                                  ? std::sqrt(finalMob->position.x * finalMob->position.x + finalMob->position.z * finalMob->position.z)
                                                  : 0.0;

    BAHAMUT_REQUIRE(moveCount >= 1, "the mob should pursue (emit 0x00CF) while closing from out of range");
    BAHAMUT_REQUIRE(!swingOnFirstTick, "no swing should land on the first tick while the target is out of reach");
    BAHAMUT_REQUIRE(swingedEventually, "a swing should land once the mob has closed into attackRange");
    BAHAMUT_REQUIRE((finalMob != nullptr && std::abs(finalDist - bahamut::map::battle::MeleeStopDistance(bahamut::map::battle::BodyRadius(*finalMob), bahamut::map::battle::BodyRadius(*runtime.Sessions().GetSession(0x100)), finalMob->attackRange)) < 1e-2), "the mob should settle on the melee stop ring after closing");
}

TEST_CASE("Mob caster casts spell on cadence", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    BAHAMUT_REQUIRE(LoginHarnessPlayer(runtime, 0x100), "caster cast-loop player login should succeed");

    bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "caster cast-loop test session should resolve");
    session->SetHp(1000);

    constexpr std::uint32_t kMobActorId = 0x706;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001;
    mob.hpMax                           = 500;
    mob.hp                              = 500;
    mob.isCaster                        = true;
    mob.combatDecisionDraw              = []
    {
        return 0.0;
    };
    mob.position       = { 15.000, 0.000, 0.000, 0.000 }; // on the standback ring, in spell range
    mob.homePosition   = mob.position;
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100, 100.0);
    mob.spellId    = 27313;
    mob.spellRange = 20.0;
    mob.castMs     = 2000;
    mob.recastMs   = 6000;
    mob.castType   = 2;
    mob.nextCastMs = 0;

    const auto chantIdOf =
        [](const bahamut::map::MapMobTickResult& tick) -> std::optional<std::uint8_t>
    {
        for (const bahamut::protocol::SubPacket& packet : tick.clientSends)
        {
            if (HasOpcode(packet,
                          bahamut::protocol::MapServerOpcode::SetActorSubStat))
            {
                return ReadUInt8At(packet.payload, 0x01);
            }
        }
        return std::nullopt;
    };
    const auto actionAnimationOf =
        [](const bahamut::map::MapMobTickResult& tick) -> std::optional<std::uint32_t>
    {
        for (const bahamut::protocol::SubPacket& packet : tick.clientSends)
        {
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX00) ||
                HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01))
            {
                return ReadUInt32At(packet.payload, 0x04);
            }
        }
        return std::nullopt;
    };

    const bahamut::map::MapMobTickResult startTick =
        runtime.TickMobAt(kMobActorId, 100);
    const std::optional<std::uint8_t>  startChant = chantIdOf(startTick);
    const std::optional<std::uint32_t> startAnim  = actionAnimationOf(startTick);

    const bahamut::map::MapMobTickResult midCastTick =
        runtime.TickMobAt(kMobActorId, 1000);
    const bool midCastSilent = midCastTick.clientSends.empty();

    const std::uint32_t                  hpBefore = session->Hp();
    const bahamut::map::MapMobTickResult completeTick =
        runtime.TickMobAt(kMobActorId, 2100);
    const std::optional<std::uint8_t>  completeChant = chantIdOf(completeTick);
    const std::optional<std::uint32_t> completeAnim  = actionAnimationOf(completeTick);
    const bool                         completionHasZeroRows =
        CountOpcode(completeTick.clientSends,
                    bahamut::protocol::MapServerOpcode::CommandResultX00) == 1U;
    const std::uint32_t hpAfter = session->Hp();

    const bahamut::map::MapMobTickResult cooldownTick =
        runtime.TickMobAt(kMobActorId, 5000);
    const bool noRecastDuringCooldown = !chantIdOf(cooldownTick).has_value();

    const bahamut::map::MapMobTickResult preGateTick =
        runtime.TickMobAt(kMobActorId, 8099);
    const bool noRecastBeforeGate = !chantIdOf(preGateTick).has_value();

    const bahamut::map::MapMobTickResult recastTick =
        runtime.TickMobAt(kMobActorId, 8100);
    const std::optional<std::uint8_t> recastChant = chantIdOf(recastTick);

    BAHAMUT_REQUIRE((startChant.has_value() && *startChant == 0x50), "a motion-2 cast should start retail's thaumaturgy chant (0x0144 chantId 0x50)");
    BAHAMUT_REQUIRE((startAnim.has_value() && *startAnim == 0x6F000002U), "cast start should emit the begin-cast line (0x0139 anim 0x6F000002)");
    BAHAMUT_REQUIRE(midCastSilent, "a mid-cast tick should hold silently (no re-begin, no re-arm)");
    BAHAMUT_REQUIRE((completeChant.has_value() && *completeChant == 0U), "cast completion should clear the chant glow (0x0144 chantId 0)");
    BAHAMUT_REQUIRE((completeAnim.has_value() && *completeAnim == 0x010011F7U && completionHasZeroRows), "a zero-damage spell should retain its completion presentation");
    BAHAMUT_REQUIRE(hpAfter == hpBefore, "a zero-damage spell should not receive fallback damage");
    BAHAMUT_REQUIRE(noRecastDuringCooldown, "no re-cast should fire inside the recast window");
    BAHAMUT_REQUIRE(noRecastBeforeGate, "no re-cast should fire one ms before the recast gate elapses");
    BAHAMUT_REQUIRE((recastChant.has_value() && *recastChant == 0x50), "the cast should re-fire once the recast cadence elapses");
}

// The client prints the battle log line from the row's text id, so a
// damaging cast carries the hit text and effect the way a melee row does.
TEST_CASE("Mob caster damage row carries hit text", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry       zoneRegistry = MakeZoneRegistry();
    RecordingMobBattleCommandRuntime luaRuntime;
    bahamut::map::SeededMapRuntime   runtime(zoneRegistry, luaRuntime);

    // A script-owned spell, the way Thunder ships: the amount comes from the
    // script's pushed result.
    bahamut::map::BattleCommandSpec thunder;
    thunder.commandType = bahamut::map::BattleCommandType::Magic;
    thunder.scriptName  = "actions/spells/thunder";
    thunder.range       = 20U;
    thunder.actionType  = 2U;
    runtime.BattleCommands().Register(27313U, std::move(thunder));
    luaRuntime.mobBattleActionAmount = 24U;

    PrimeLoggedInRuntime(runtime);

    bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "caster damage-row test session should resolve");
    session->SetHp(1000);

    constexpr std::uint32_t kMobActorId = 0x707;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001;
    mob.hpMax                           = 500;
    mob.hp                              = 500;
    mob.isCaster                        = true;
    mob.combatDecisionDraw              = []
    {
        return 0.0;
    };
    mob.position       = { 15.000, 0.000, 0.000, 0.000 };
    mob.homePosition   = mob.position;
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100, 100.0);
    mob.spellId    = 27313;
    mob.spellRange = 20.0;
    mob.castMs     = 2000;
    mob.recastMs   = 6000;
    mob.castType   = 2;
    mob.nextCastMs = 0;
    // Status AMP adds to the base rating the way a player's does.
    mob.attackMagicPotency = 40U;
    mob.mobModifiers[23U]  = 12;

    static_cast<void>(runtime.TickMobAt(kMobActorId, 100));
    const bahamut::map::MapMobTickResult completeTick = runtime.TickMobAt(kMobActorId, 2100);

    // The begin-cast line rides its own X01 row (animation 0x6F000002); the
    // completion row is the other one for this command.
    std::optional<bahamut::protocol::SubPacket> damageRow;
    for (const bahamut::protocol::SubPacket& packet : completeTick.clientSends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
            ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultCommandIdOffset) == 27313U &&
            ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultAnimationOffset) != 0x6F000002U)
        {
            damageRow = packet;
        }
    }

    BAHAMUT_REQUIRE(damageRow.has_value(), "a damaging cast should ship a result row");
    BAHAMUT_REQUIRE((!luaRuntime.mobDispatchStats.empty() && luaRuntime.mobDispatchStats.back().sourceAttackMagicPotency == 52U), "the cast should carry base plus status AMP");
    BAHAMUT_REQUIRE((damageRow.has_value() && ReadUInt16At(damageRow->payload, bahamut::protocol::map::kCommandResultX01AmountOffset) == 24U), "the cast row should carry the script's damage");
    BAHAMUT_REQUIRE((damageRow.has_value() && ReadUInt16At(damageRow->payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == 30301U), "the cast row should carry the hit text so the battle log prints it");
    BAHAMUT_REQUIRE((damageRow.has_value() && (ReadUInt32At(damageRow->payload, bahamut::protocol::map::kCommandResultX01EffectIdOffset) & 0x08000600U) == 0x08000600U), "the cast row should carry the hit effect bits");
}

TEST_CASE("Mob caster absorbs use resource and status runtime actions", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry      zoneRegistry = MakeZoneRegistry();
    bahamut::lua::LuaHost           host(std::filesystem::current_path() / "scripts");
    bahamut::map::LuaHostMapRuntime luaRuntime(host);
    bahamut::map::SeededMapRuntime  runtime(zoneRegistry, luaRuntime);
    for (const auto& [commandId, scriptName] : {
             std::pair{ 28614U, "actions/spells/aspir" },
             std::pair{ 28657U, "actions/spells/absorb_tp" },
         })
    {
        bahamut::map::BattleCommandSpec spell;
        spell.commandType    = bahamut::map::BattleCommandType::Magic;
        spell.scriptName     = scriptName;
        spell.basePotency    = 100U;
        spell.range          = 20U;
        spell.statusId       = 230119U;
        spell.statusDuration = 1U;
        spell.statusChance   = 0.75F;
        spell.actionType     = 2U;
        runtime.BattleCommands().Register(commandId, std::move(spell));
    }
    const bahamut::map::MapRuntimeResult begin =
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100U, true });
    BAHAMUT_REQUIRE(begin.Succeeded(), "mob absorb test player session should load");

    bahamut::map::MapSession* target = runtime.Sessions().GetSession(0x100U);
    BAHAMUT_REQUIRE((target != nullptr && target->character.has_value()), "mob absorb target should resolve");
    const bahamut::map::ZoneInPlan targetZonePlan =
        bahamut::map::PlanLoginZoneIn(*target, zoneRegistry);
    BAHAMUT_REQUIRE((targetZonePlan.Succeeded() && runtime.Players().AddOrMovePlayer(*target, targetZonePlan).Succeeded()), "mob absorb target should enter the zone registry");
    target->character->parameters.hp             = 900U;
    target->character->parameters.hpMax          = 1000U;
    target->character->parameters.mp             = 60U;
    target->character->parameters.mpMax          = 60U;
    target->character->parameters.tp             = 2995U;
    target->character->parameters.mainSkillLevel = 20U;

    const std::uint32_t mobActorId =
        bahamut::map::MakeContentNpcActorId(23001U, 13U);
    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(mobActorId);
    mob.actorId                 = mobActorId;
    mob.classId                 = 2201407U;
    mob.zoneId                  = 23001U;
    mob.hp = mob.hpMax     = 500U;
    mob.mp                 = 98U;
    mob.mpMax              = 100U;
    mob.tp                 = 2990U;
    mob.level              = 20U;
    mob.magicAccuracy      = 1000U;
    mob.isCaster           = true;
    mob.combatDecisionDraw = []
    {
        return 0.0;
    };
    mob.isHostile      = true;
    mob.position       = { 15.000, 0.000, 0.000, 0.000 };
    mob.homePosition   = mob.position;
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(target->ActorId(), 100.0);
    mob.spellRange = 20.0;
    mob.castMs     = 100U;
    mob.recastMs   = 1000U;
    mob.castType   = 2U;

    sol::state_view                      lua(host.RawState());
    const sol::protected_function_result installRandom = lua.safe_script(
        "bahamut_test_saved_random = math.random\n"
        "bahamut_test_reset_random = function()\n"
        "  local values = { 0.99, 0.0 }\n"
        "  local index = 0\n"
        "  math.random = function() index = index + 1; return values[index] or 0.99 end\n"
        "end",
        sol::script_pass_on_error);
    BAHAMUT_REQUIRE(installRandom.valid(), "mob absorb test should install its deterministic random sequence");
    static_cast<void>(lua.safe_script("bahamut_test_reset_random()", sol::script_pass_on_error));
    bahamut::map::BattleCommandRequest aspirProbeRequest;
    aspirProbeRequest.sourceActorId = mobActorId;
    aspirProbeRequest.targetActorId = target->ActorId();
    aspirProbeRequest.commandType   = bahamut::map::BattleCommandType::Magic;
    aspirProbeRequest.commandId     = 28614U;
    aspirProbeRequest.scriptName    = "actions/spells/aspir";
    bahamut::map::BattleCommandDispatchStats aspirProbeStats;
    aspirProbeStats.sourceMagicAccuracy                = 1000U;
    aspirProbeStats.sourceAttackMagicPotency           = 100U;
    aspirProbeStats.sourceLevel                        = 20U;
    aspirProbeStats.targetLevel                        = 20U;
    aspirProbeStats.skillBasePotency                   = 100U;
    aspirProbeStats.skillStatusId                      = 230119U;
    aspirProbeStats.skillStatusChance                  = 0.75F;
    aspirProbeStats.skillActionType                    = 2U;
    aspirProbeStats.targetMp                           = target->character->parameters.mp;
    aspirProbeStats.targetMpMax                        = target->character->parameters.mpMax;
    const bahamut::map::MapLuaRuntimeStatus aspirProbe = luaRuntime.FireMobBattleCommand(
        mob, 23001U, "sea0Field01", aspirProbeRequest, aspirProbeStats);
    const bool probeHasTargetDebit = std::any_of(
        aspirProbe.runtimeActions.begin(), aspirProbe.runtimeActions.end(), [&](const bahamut::map::MapLuaRuntimeAction& action)
        {
            return action.kind == bahamut::map::MapLuaRuntimeActionKind::PlayerSetMp &&
                   action.actorId == target->ActorId() && action.mpValue == 58U;
        });
    const bool probeHasCasterCredit = std::any_of(
        aspirProbe.runtimeActions.begin(), aspirProbe.runtimeActions.end(), [&](const bahamut::map::MapLuaRuntimeAction& action)
        {
            return action.kind == bahamut::map::MapLuaRuntimeActionKind::PlayerSetMp &&
                   action.actorId == mobActorId && action.mpValue == 100U;
        });
    std::string aspirProbeSummary =
        "path=" + aspirProbe.scriptPath + " hook=" + aspirProbe.functionName +
        " executed=" + (aspirProbe.executed ? "true" : "false") +
        " error=" + std::to_string(static_cast<int>(aspirProbe.error)) +
        " message=" + aspirProbe.message + " actions=";
    for (const bahamut::map::MapLuaRuntimeAction& action : aspirProbe.runtimeActions)
    {
        aspirProbeSummary += std::to_string(static_cast<int>(action.kind)) + ":" +
                             std::to_string(action.actorId) + ":" + std::to_string(action.mpValue) + ",";
    }
    BAHAMUT_REQUIRE((aspirProbe.Succeeded() && aspirProbe.executed && probeHasTargetDebit && probeHasCasterCredit), "mob Aspir Lua dispatch should queue target debit and capped caster credit; " + aspirProbeSummary);

    const auto castCurrentSpell = [&](std::uint64_t startMs, std::uint64_t completeMs)
    {
        mob.casting      = false;
        mob.nextCastMs   = 0U;
        const auto start = runtime.TickMobAt(mobActorId, startMs);
        static_cast<void>(lua.safe_script("bahamut_test_reset_random()", sol::script_pass_on_error));
        const auto complete = runtime.TickMobAt(mobActorId, completeMs);
        return std::pair{ start, complete };
    };

    mob.spellId                            = 28614U;
    mob.spellDamage                        = 100U;
    const auto [aspirStart, aspirComplete] = castCurrentSpell(100U, 200U);
    static_cast<void>(aspirStart);
    BAHAMUT_REQUIRE(aspirComplete.Succeeded(), "mob Aspir cast should complete");
    const bool aspirTransferred =
        target->character->parameters.mp == 58U && mob.mp == 100U;
    const bool aspirDidNotDamage =
        target->character->parameters.hp == 900U && mob.hp == 500U;

    target->character->parameters.tp         = 2995U;
    mob.tp                                   = 2990U;
    mob.spellId                              = 28657U;
    const auto [absorbStart, absorbComplete] = castCurrentSpell(300U, 400U);
    static_cast<void>(absorbStart);
    static_cast<void>(lua.safe_script(
        "math.random = bahamut_test_saved_random\n"
        "bahamut_test_saved_random = nil\n"
        "bahamut_test_reset_random = nil",
        sol::script_pass_on_error));
    BAHAMUT_REQUIRE(aspirTransferred, "mob Aspir should debit target MP and cap caster MP; target=" + std::to_string(target->character->parameters.mp) + " caster=" + std::to_string(mob.mp));
    BAHAMUT_REQUIRE(aspirDidNotDamage, "mob Aspir's zero-damage result must not become HP damage");
    BAHAMUT_REQUIRE(absorbComplete.Succeeded(), "mob Absorb TP cast should complete");
    BAHAMUT_REQUIRE((target->character->parameters.tp == 2985U && mob.tp == 3000U), "mob Absorb TP should debit and cap from SQL potency 100; target=" + std::to_string(target->character->parameters.tp) + " caster=" + std::to_string(mob.tp));
    BAHAMUT_REQUIRE((target->character->parameters.hp == 900U && mob.hp == 500U), "mob Absorb TP's zero-damage result must not become HP damage");
}

TEST_CASE("Mob caster suppresses movement while casting", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    BAHAMUT_REQUIRE(LoginHarnessPlayer(runtime, 0x100), "caster movement-suppression player login should succeed");
    GiveHarnessPlayerHp(runtime);

    constexpr std::uint32_t kMobActorId = 0x707;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001;
    mob.hpMax                           = 500;
    mob.hp                              = 500;
    mob.isCaster                        = true;
    mob.combatDecisionDraw              = []
    {
        return 0.0;
    };
    mob.position       = { 18.000, 0.000, 0.000, 0.000 }; // outside the 15y ring, in spell range
    mob.homePosition   = mob.position;
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100, 100.0);
    mob.lastTickMillis = 0;
    mob.spellId        = 27313;
    mob.spellRange     = 20.0;
    mob.castMs         = 2000;
    mob.recastMs       = 6000;
    mob.castType       = 2;
    mob.nextCastMs     = 0;

    const auto movedThisTick = [](const bahamut::map::MapMobTickResult& tick)
    {
        return CountOpcode(
                   tick.clientSends,
                   bahamut::protocol::MapServerOpcode::MoveActorToPosition) > 0;
    };

    const bahamut::map::MapMobTickResult startTick =
        runtime.TickMobAt(kMobActorId, 100);
    const bahamut::map::MapMobTickResult midTick =
        runtime.TickMobAt(kMobActorId, 1000);
    const bahamut::map::MapMobTickResult completeTick =
        runtime.TickMobAt(kMobActorId, 2100);

    BAHAMUT_REQUIRE(!movedThisTick(startTick), "a caster must not step the tick it starts a cast");
    BAHAMUT_REQUIRE(!movedThisTick(midTick), "a caster must hold position while the cast is in flight");
    BAHAMUT_REQUIRE(movedThisTick(completeTick), "movement should resume on the tick the cast completes");
}

// The client applies a queued 0x0144 at a later result naming the actor.
[[nodiscard]] static bool ChantClearIsCommitted(const std::vector<bahamut::protocol::SubPacket>& sends, std::uint32_t actorId)
{
    const auto clear = std::find_if(sends.begin(), sends.end(), [actorId](const bahamut::protocol::SubPacket& packet)
                                    {
                                        return packet.header.sourceId == actorId &&
                                               HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorSubStat) &&
                                               ReadUInt8At(packet.payload, 0x01) == 0U;
                                    });
    return std::any_of(clear, sends.end(), [actorId](const bahamut::protocol::SubPacket& packet)
                       {
                           return packet.header.sourceId == actorId &&
                                  HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
                                  ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultAnimationOffset) == 0x7C000062U;
                       });
}

TEST_CASE("Mob caster leash clears cast", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    BAHAMUT_REQUIRE(LoginHarnessPlayer(runtime, 0x100), "caster leash player login should succeed");
    GiveHarnessPlayerHp(runtime);

    constexpr std::uint32_t kMobActorId = 0x708;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001;
    mob.hpMax                           = 500;
    mob.hp                              = 500;
    mob.isCaster                        = true;
    mob.combatDecisionDraw              = []
    {
        return 0.0;
    };
    mob.position       = { 15.000, 0.000, 0.000, 0.000 };
    mob.homePosition   = mob.position;
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100, 100.0);
    mob.spellId    = 27313;
    mob.spellRange = 20.0;
    mob.castMs     = 2000;
    mob.recastMs   = 6000;
    mob.castType   = 2;
    mob.nextCastMs = 0;

    static_cast<void>(runtime.TickMobAt(kMobActorId, 100));
    const bahamut::map::MobState* afterStart     = runtime.Mobs().Get(kMobActorId);
    const bool                    castingStarted = afterStart != nullptr && afterStart->casting;

    runtime.Mobs().GetOrCreate(kMobActorId).enmity.Reset();
    const bahamut::map::MapMobTickResult leashTick =
        runtime.TickMobAt(kMobActorId, 200);

    const auto chantOffEmitted =
        [](const bahamut::map::MapMobTickResult& tick)
    {
        for (const bahamut::protocol::SubPacket& packet : tick.clientSends)
        {
            if (HasOpcode(packet,
                          bahamut::protocol::MapServerOpcode::SetActorSubStat) &&
                ReadUInt8At(packet.payload, 0x01) == 0U)
            {
                return true;
            }
        }
        return false;
    };

    const bahamut::map::MobState* afterLeash  = runtime.Mobs().Get(kMobActorId);
    const bool                    castCleared = afterLeash != nullptr && !afterLeash->casting && afterLeash->castStartMs == 0U;

    BAHAMUT_REQUIRE(castingStarted, "precondition: the caster should be mid-cast before the leash");
    BAHAMUT_REQUIRE(chantOffEmitted(leashTick), "leaving combat mid-cast should emit a chant-off (no stuck glow)");
    BAHAMUT_REQUIRE(castCleared, "leaving combat should clear the casting flag + cast clock (no phantom)");
    BAHAMUT_REQUIRE(ChantClearIsCommitted(leashTick.clientSends, kMobActorId), "a chant-off with no result of its own needs a commit");
}

TEST_CASE("A mob death by an attacker without a session fires no kill hook", "[map][map-runtime-mob]")
{
    bahamut::map::CharacterCore character = MakeCharacter();
    bahamut::test::TestChar     characterFixture =
        bahamut::test::TestChar::Create(std::move(character));
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime          luaRuntime;

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    constexpr std::uint32_t kMobActorId = 0x501;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2100509;
    mob.hpMax                           = 10;
    mob.hp                              = 10;

    bahamut::map::MapMobDamageResult damageResult =
        runtime.DamageMob(kMobActorId, 0xABCD, 10);

    BAHAMUT_REQUIRE(damageResult.Succeeded(), "DamageMob with unknown attacker should still succeed");
    BAHAMUT_REQUIRE(luaRuntime.questKillHookCalls.empty(), "DamageMob should not fire kill hooks when attacker has no session");
}

TEST_CASE("Runtime battle NPC appearance installs and looks up", "[map][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    const bool emptyBeforeInstall =
        runtime.LookupBattleNpcAppearance(2201407) == nullptr;

    bahamut::map::CharacterAppearance wolf;
    wolf.baseId  = 10023;
    wolf.modelId = 10023;
    std::unordered_map<std::uint32_t, bahamut::map::CharacterAppearance> appearances;
    appearances.insert_or_assign(2201407U, wolf);
    runtime.SetBattleNpcAppearances(std::move(appearances));

    const bahamut::map::CharacterAppearance* wolfAppearance =
        runtime.LookupBattleNpcAppearance(2201407);
    const bool hitsInstalled = wolfAppearance != nullptr && wolfAppearance->baseId == 10023 && wolfAppearance->modelId == 10023;
    const bool missesUnknown =
        runtime.LookupBattleNpcAppearance(999999) == nullptr;

    BAHAMUT_REQUIRE(emptyBeforeInstall, "BattleNpc appearance lookup should miss before any install");
    BAHAMUT_REQUIRE(hitsInstalled, "BattleNpc appearance lookup should return the installed appearance");
    BAHAMUT_REQUIRE(missesUnknown, "BattleNpc appearance lookup should miss an unknown actor-class id");
}

TEST_CASE("Mob death purges other actors enmity same tick", "[map][map-runtime-mob]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    const std::uint32_t biterActorId = bahamut::map::MakeNpcActorId(133, 21);
    const std::uint32_t allyActorId  = bahamut::map::MakeNpcActorId(133, 22);

    bahamut::map::MobState& biter = runtime.Mobs().GetOrCreate(biterActorId);
    biter.actorId                 = biterActorId;
    biter.hp                      = 10;
    biter.hpMax                   = 10;
    biter.currentAIState          = bahamut::map::MobAIState::Engaged;

    bahamut::map::MobState& ally = runtime.Mobs().GetOrCreate(allyActorId);
    ally.actorId                 = allyActorId;
    ally.hp                      = 100;
    ally.hpMax                   = 100;
    ally.currentAIState          = bahamut::map::MobAIState::Engaged;
    ally.enmity.AddEnmity(biterActorId, 100);

    bahamut::map::MapMobDamageResult damage =
        runtime.DamageMob(biterActorId, 0x100, 100);

    bool allyWentPassiveOnWire = false;
    for (const bahamut::protocol::SubPacket& packet : damage.clientSends)
    {
        if (packet.GameOpcode().value_or(0) == 0x0134 &&
            packet.header.sourceId == allyActorId && !packet.payload.empty() &&
            packet.payload[0] == 0)
        {
            allyWentPassiveOnWire = true;
        }
    }

    bahamut::map::MobState& allyAfter = runtime.Mobs().GetOrCreate(allyActorId);
    // Death clears peer enmity and combat state in the same tick.
    BAHAMUT_REQUIRE(runtime.Mobs().Get(biterActorId)->currentAIState == bahamut::map::MobAIState::Dead, "the damaged biter should die");
    BAHAMUT_REQUIRE(!allyAfter.enmity.TopTarget().has_value(), "the ally's enmity on the dead biter must be purged synchronously");
    BAHAMUT_REQUIRE(allyAfter.currentAIState == bahamut::map::MobAIState::Idle, "a now-target-less fighter must return to Idle in the same tick");
    BAHAMUT_REQUIRE(allyWentPassiveOnWire, "the released fighter must broadcast its Passive state in the kill result");
}

TEST_CASE("Ambient shared slots use injected selection and context scope", "[map][map-runtime-mob]")
{
    constexpr std::uint32_t    kZoneId       = 23001U;
    constexpr std::uint32_t    kOtherZoneId  = 23002U;
    constexpr std::uint32_t    kCandidateA   = 0x23001100U;
    constexpr std::uint32_t    kCandidateB   = 0x23001101U;
    constexpr std::uint32_t    kOtherContext = 0x23002100U;
    constexpr std::uint32_t    kNoEligible   = 0x23001102U;
    constexpr std::uint32_t    kFixed        = 0x23001103U;
    bahamut::map::ZoneRegistry zoneRegistry;
    static_cast<void>(zoneRegistry.AddZone(MakeZone(kZoneId)));
    static_cast<void>(zoneRegistry.AddZone(MakeZone(kOtherZoneId)));
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    bahamut::map::AmbientMobSpawn candidateA = MakeLeashTestSpawn(
        1100U,
        kCandidateA,
        kZoneId,
        { 0.000, 0.000, 0.000, 0.000 },
        1U);
    candidateA.sharedSlotKey                 = "local_slot";
    bahamut::map::AmbientMobSpawn candidateB = MakeLeashTestSpawn(
        1101U,
        kCandidateB,
        kZoneId,
        { 2.000, 0.000, 0.000, 0.000 },
        1U);
    candidateB.sharedSlotKey                   = "local_slot";
    bahamut::map::AmbientMobSpawn otherContext = MakeLeashTestSpawn(
        1102U,
        kOtherContext,
        kZoneId,
        { 4.000, 0.000, 0.000, 0.000 },
        1U);
    otherContext.sharedSlotKey               = "local_slot";
    otherContext.spawn.zoneId                = kOtherZoneId;
    bahamut::map::AmbientMobSpawn noEligible = MakeLeashTestSpawn(
        1103U,
        kNoEligible,
        kZoneId,
        { 6.000, 0.000, 0.000, 0.000 },
        1U);
    noEligible.sharedSlotKey            = "no_eligible";
    noEligible.spawnStartHour           = 24U;
    bahamut::map::AmbientMobSpawn fixed = MakeLeashTestSpawn(
        1104U,
        kFixed,
        kZoneId,
        { 8.000, 0.000, 0.000, 0.000 },
        1U);

    runtime.SetAmbientMobSpawns({ candidateA, candidateB, otherContext, noEligible, fixed });
    const bool closedWithoutPolicy =
        runtime.Mobs().Get(kCandidateA) == nullptr &&
        runtime.Mobs().Get(kCandidateB) == nullptr &&
        runtime.Mobs().Get(kOtherContext) == nullptr &&
        runtime.Mobs().Get(kNoEligible) == nullptr &&
        runtime.Mobs().Get(kFixed) != nullptr;

    bool chooseSecondCandidate = false;
    runtime.SetAmbientMobSlotSelector(
        [&chooseSecondCandidate](std::string_view slotKey, std::span<const std::uint32_t> candidates)
            -> std::optional<std::uint32_t>
        {
            if (slotKey == "23001::0:local_slot" && candidates.size() > 1U)
            {
                return candidates[chooseSecondCandidate ? 1U : 0U];
            }
            return candidates.empty() ? std::nullopt : std::optional<std::uint32_t>(candidates.front());
        });
    const bahamut::map::MobState* selected = runtime.Mobs().Get(kCandidateA);
    const bahamut::map::MobState* other    = runtime.Mobs().Get(kOtherContext);
    BAHAMUT_REQUIRE(closedWithoutPolicy, "shared slots must fail closed without a production selector");
    BAHAMUT_REQUIRE((selected != nullptr && runtime.Mobs().Get(kCandidateB) == nullptr), "an injected selector must choose exactly one slot candidate");
    BAHAMUT_REQUIRE(other != nullptr, "the same local slot key must remain isolated by private-area context");

    const std::uint64_t initialGeneration = selected->registrationGeneration;
    static_cast<void>(runtime.DamageMob(kCandidateA, 0x999U, selected->hp));
    static_cast<void>(runtime.TickMobAt(kCandidateA, 1000U));
    static_cast<void>(runtime.TickMobAt(kCandidateA, 20000U));
    chooseSecondCandidate = true;
    runtime.TickMobs(20999U);
    const bool waited = runtime.Mobs().Get(kCandidateB) == nullptr;
    runtime.TickMobs(21000U);
    const bahamut::map::MobState* respawned = runtime.Mobs().Get(kCandidateB);
    const bool                    freshGeneration =
        respawned != nullptr && respawned->registrationGeneration != initialGeneration;
    const auto respawnGeneration = respawned != nullptr
                                       ? std::optional<std::uint64_t>(respawned->registrationGeneration)
                                       : std::nullopt;

    static_cast<void>(runtime.DamageMob(kCandidateB, 0x999U, respawned != nullptr ? respawned->hp : 0U));
    static_cast<void>(runtime.TickMobAt(kCandidateB, 22000U));
    static_cast<void>(runtime.TickMobAt(kCandidateB, 41000U));
    chooseSecondCandidate = false;
    runtime.TickMobs(41999U);
    const bool repeatedDeathWaited = runtime.Mobs().Get(kCandidateA) == nullptr;
    runtime.TickMobs(42000U);
    const bool repeatedDeathRespawned = runtime.Mobs().Get(kCandidateA) != nullptr;

    runtime.SetAmbientMobSpawns({});
    BAHAMUT_REQUIRE(waited, "shared-slot respawn must keep one pending timer and honor its delay");
    BAHAMUT_REQUIRE(freshGeneration, "shared-slot respawn must register a fresh actor generation initial=" + std::to_string(initialGeneration) + " respawn=" + (!respawnGeneration.has_value() ? std::string("missing") : std::to_string(*respawnGeneration)));
    BAHAMUT_REQUIRE((repeatedDeathWaited && repeatedDeathRespawned), "repeated shared-slot death and removal must leave one replacement");
    BAHAMUT_REQUIRE((runtime.Mobs().Get(kCandidateB) == nullptr && runtime.Mobs().Get(kCandidateA) == nullptr && runtime.Mobs().Get(kOtherContext) == nullptr && runtime.Mobs().Get(kNoEligible) == nullptr && runtime.Mobs().Get(kFixed) == nullptr), "shared-slot teardown must remove live members from every context");
}

TEST_CASE("Ambient private instances isolate actors and packet audience", "[map][map-runtime-mob]")
{
    constexpr std::uint32_t kZoneId = 23001U;
    constexpr std::uint32_t kBnpcId = 1201U;

    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(
        bahamut::test::TestChar::Create(MakeCharacter(kZoneId)));
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry({ kZoneId });
    FakeMapLuaRuntime              luaRuntime;
    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);
    {
        INFO("private ambient isolation should login the owner");
        PrimeLoggedInRuntime(runtime);
    }
    {
        INFO("private ambient isolation should login the second owner");
        PrimeSecondSession(characterFixtures, runtime, 0x200U);
    }

    bahamut::map::MapSession* first  = runtime.Sessions().GetSession(0x100U);
    bahamut::map::MapSession* second = runtime.Sessions().GetSession(0x200U);
    BAHAMUT_REQUIRE((first != nullptr && second != nullptr && first->character.has_value() && second->character.has_value()), "private ambient isolation should retain both sessions");

    bahamut::map::MapContentAreaState firstArea;
    firstArea.contentAreaId   = 1U;
    firstArea.ownerSessionId  = first->sessionId;
    firstArea.parentZoneId    = kZoneId;
    firstArea.privateAreaType = 1U;
    firstArea.areaName        = "SameNamedInstance";
    firstArea.instanceSlot    = 7U;
    firstArea.directorPath    = "/Director/Guildleve/RegionalBattle";
    firstArea.guildleveId     = 120U;
    first->contentAreas.push_back(firstArea);

    bahamut::map::MapContentAreaState secondArea = firstArea;
    secondArea.ownerSessionId                    = second->sessionId;
    secondArea.instanceSlot                      = 8U;
    secondArea.directorPath                      = "/Director/Quest/Battle";
    secondArea.guildleveId                       = 0U;
    second->contentAreas.push_back(secondArea);

    first->character->currentPrivateArea     = firstArea.areaName;
    first->character->currentPrivateAreaType = firstArea.privateAreaType;
    first->character->currentContentInstanceId =
        bahamut::map::ContentInstanceIdOf(first->contentAreas.back());
    second->character->currentPrivateArea     = secondArea.areaName;
    second->character->currentPrivateAreaType = secondArea.privateAreaType;
    second->character->currentContentInstanceId =
        bahamut::map::ContentInstanceIdOf(second->contentAreas.back());
    first->zoneInComplete  = true;
    second->zoneInComplete = true;

    bahamut::map::AmbientMobSpawn spawn = MakeLeashTestSpawn(
        kBnpcId,
        bahamut::map::MakeNpcActorId(kZoneId, bahamut::map::kAmbientMobActorNumberBase + 1U),
        kZoneId,
        first->character->position,
        0U);
    spawn.privateAreaName                        = firstArea.areaName;
    spawn.privateAreaLevel                       = firstArea.privateAreaType;
    spawn.sharedSlotKey                          = "same_named_slot";
    spawn.level                                  = 50U;
    spawn.maxLevel                               = 50U;
    bahamut::map::AmbientMobSpawn noLiveInstance = spawn;
    noLiveInstance.bnpcId                        = kBnpcId + 1U;
    noLiveInstance.privateAreaName               = "NoLiveInstance";
    noLiveInstance.sharedSlotKey                 = "no_live_slot";
    runtime.SetAmbientMobSpawns({ spawn, noLiveInstance });
    runtime.SetAmbientMobSlotSelector(
        [](std::string_view, std::span<const std::uint32_t> candidates)
            -> std::optional<std::uint32_t>
        {
            return candidates.empty() ? std::nullopt
                                      : std::optional<std::uint32_t>(candidates.front());
        });

    const std::uint32_t firstActor = bahamut::map::MakeContentBattleNpcActorId(
        kZoneId,
        first->contentAreas.back().instanceSlot,
        kBnpcId);
    const std::uint32_t secondActor = bahamut::map::MakeContentBattleNpcActorId(
        kZoneId,
        second->contentAreas.back().instanceSlot,
        kBnpcId);
    BAHAMUT_REQUIRE(firstActor != secondActor, "same-named private instances must use disjoint actor ids");
    BAHAMUT_REQUIRE((runtime.Mobs().Get(firstActor) != nullptr && runtime.Mobs().Get(secondActor) != nullptr), "each live private instance must own its ambient actor");
    BAHAMUT_REQUIRE((runtime.Mobs().Get(firstActor)->strength == 172U && runtime.Mobs().Get(secondActor)->strength == 192U), "private ambient stats must use each instance's director profile");
    BAHAMUT_REQUIRE(runtime.Mobs().Get(bahamut::map::MakeContentBattleNpcActorId(kZoneId, first->contentAreas.back().instanceSlot, noLiveInstance.bnpcId)) == nullptr, "private ambient definitions without a live instance must fail closed");

    const auto firstSpawnSends  = runtime.ProcessDrainPendingSends(first->sessionId);
    const auto secondSpawnSends = runtime.ProcessDrainPendingSends(second->sessionId);
    BAHAMUT_REQUIRE((HasActorOpcode(firstSpawnSends.clientSends, bahamut::protocol::MapServerOpcode::AddActor, firstActor) && !HasActorOpcode(firstSpawnSends.clientSends, bahamut::protocol::MapServerOpcode::AddActor, secondActor)), "private ambient spawn packets must stay in the first instance");
    BAHAMUT_REQUIRE((HasActorOpcode(secondSpawnSends.clientSends, bahamut::protocol::MapServerOpcode::AddActor, secondActor) && !HasActorOpcode(secondSpawnSends.clientSends, bahamut::protocol::MapServerOpcode::AddActor, firstActor)), "private ambient spawn packets must stay in the second instance");

    {
        INFO("private ambient isolation should login a same-instance peer");
        PrimeSecondSession(characterFixtures, runtime, 0x300U);
    }
    first                               = runtime.Sessions().GetSession(0x100U);
    second                              = runtime.Sessions().GetSession(0x200U);
    bahamut::map::MapSession* firstPeer = runtime.Sessions().GetSession(0x300U);
    BAHAMUT_REQUIRE((first != nullptr && second != nullptr && firstPeer != nullptr && first->character.has_value() && second->character.has_value() && firstPeer->character.has_value()), "private ambient isolation should retain the instance audience");
    firstPeer->contentAreas.push_back(first->contentAreas.back());
    firstPeer->character->currentPrivateArea     = firstArea.areaName;
    firstPeer->character->currentPrivateAreaType = firstArea.privateAreaType;
    firstPeer->character->currentContentInstanceId =
        bahamut::map::ContentInstanceIdOf(firstPeer->contentAreas.back());
    firstPeer->currentContentGroupId = first->currentContentGroupId;
    firstPeer->zoneInComplete        = true;
    static_cast<void>(runtime.ProcessDrainPendingSends(firstPeer->sessionId));

    const std::uint64_t firstGeneration =
        runtime.Mobs().Get(firstActor)->registrationGeneration;
    const std::uint64_t secondGeneration =
        runtime.Mobs().Get(secondActor)->registrationGeneration;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnZoneIn;
    luaRuntime.runtimeActions    = {
        bahamut::map::MapLuaRuntimeAction{
            .kind        = bahamut::map::MapLuaRuntimeActionKind::WorldManagerDespawnAmbientMob,
            .battleNpcId = kBnpcId },
        bahamut::map::MapLuaRuntimeAction{
            .kind        = bahamut::map::MapLuaRuntimeActionKind::WorldManagerSpawnAmbientMob,
            .battleNpcId = kBnpcId }
    };
    first->zoneInComplete    = false;
    const auto managerPacket = BuildZoneInCompletePacket(first->sessionId, 1U, 0U);
    const auto managerBytes =
        managerPacket.has_value() ? MakeStream({ *managerPacket }) : std::nullopt;
    const auto managerResult = managerBytes.has_value()
                                   ? runtime.ProcessClientPacketStream(*managerBytes)
                                   : bahamut::map::MapRuntimeResult{};
    BAHAMUT_REQUIRE(managerResult.Succeeded(), "private WorldManager actions should resolve the caller instance");
    BAHAMUT_REQUIRE((runtime.Mobs().Get(firstActor) != nullptr && runtime.Mobs().Get(secondActor) != nullptr && runtime.Mobs().Get(firstActor)->registrationGeneration != firstGeneration && runtime.Mobs().Get(secondActor)->registrationGeneration == secondGeneration), "private WorldManager respawn must replace only the caller instance");
    static_cast<void>(runtime.ProcessDrainPendingSends(first->sessionId));
    const auto firstPeerManagerSends =
        runtime.ProcessDrainPendingSends(firstPeer->sessionId);
    const auto secondManagerSends = runtime.ProcessDrainPendingSends(second->sessionId);
    BAHAMUT_REQUIRE(HasActorOpcode(firstPeerManagerSends.clientSends, bahamut::protocol::MapServerOpcode::RemoveActor, firstActor), "private WorldManager removal must reach the caller instance");
    BAHAMUT_REQUIRE(HasActorOpcode(firstPeerManagerSends.clientSends, bahamut::protocol::MapServerOpcode::AddActor, firstActor), "private WorldManager respawn must reach the caller instance");
    BAHAMUT_REQUIRE((!HasActorOpcode(secondManagerSends.clientSends, bahamut::protocol::MapServerOpcode::RemoveActor, firstActor) && !HasActorOpcode(secondManagerSends.clientSends, bahamut::protocol::MapServerOpcode::AddActor, firstActor)), "private WorldManager packets must stay in the caller instance");

    static_cast<void>(runtime.DamageMob(firstActor, 0x999U, runtime.Mobs().Get(firstActor)->hp));
    runtime.TickMobs(1000U);
    runtime.TickMobs(20000U);
    const auto firstRemovalSends  = runtime.ProcessDrainPendingSends(first->sessionId);
    const auto secondRemovalSends = runtime.ProcessDrainPendingSends(second->sessionId);
    BAHAMUT_REQUIRE(runtime.Mobs().Get(firstActor) == nullptr, "private ambient teardown should remove only the dead instance actor");
    BAHAMUT_REQUIRE(runtime.Mobs().Get(secondActor) != nullptr, "private ambient lifecycle must preserve the concurrent instance");
    BAHAMUT_REQUIRE(HasActorOpcode(firstRemovalSends.clientSends, bahamut::protocol::MapServerOpcode::RemoveActor, firstActor), "private ambient removal must reach the owning session");
    BAHAMUT_REQUIRE(!HasActorOpcode(secondRemovalSends.clientSends, bahamut::protocol::MapServerOpcode::RemoveActor, firstActor), "private ambient removal must not reach a sibling instance");
}

namespace
{

struct PartyLootWorldPublication
{
    bahamut::ipc::SessionBegin begin;
    bahamut::ipc::PartySync    party;
};

PartyLootWorldPublication MakePartyLootWorldPublication(const bahamut::test::TestChar& character)
{
    using namespace bahamut;
    const ZoneEndpoint                  endpoint{ "127.0.0.1", 1989 };
    const std::vector<ServerZoneRecord> records{ { 135U, endpoint } };
    auto                                routes = world::BuildRouteTable(records);
    REQUIRE(routes.Succeeded());
    REQUIRE(routes.table.has_value());
    world::WorldClientSessionRegistry world(world::WorldAdmissionConfig{ true, true, 1 });
    PartyLootWorldPublication         publication;
    auto*                             previous = &db::GetDatabase();
    {
        db::testing::ScopedFakeDatabase fake;
        using db::testing::Row;
        fake.db.enqueueSelect({ "character_id" }, { Row{ static_cast<std::int64_t>(character.CharacterId()) } });
        fake.db.enqueueSelect({ "current_zone_id", "destination_zone_id", "name", "current_active_linkshell" },
                              { Row{ std::int64_t{ 135 }, std::int64_t{ 0 }, std::string(character.Character().name), std::string() } });
        fake.db.enqueueSelect({ "zone_id" });
        fake.db.enqueueUpdate(1);
        std::vector<std::uint8_t> payload(0x20, 0);
        const std::string         credential = "000000000901";
        std::copy(credential.begin(), credential.end(), payload.begin() + 0x04);
        const auto sessionFrame = protocol::MakeDirectSubPacket(static_cast<std::uint16_t>(protocol::ClientSubPacketType::SessionId), 0, payload);
        REQUIRE(sessionFrame);
        const auto admitted = world.ApplySessionId(*sessionFrame, protocol::ConnectionType::Zone, 135U, *routes.table, "192.0.2.90");
        REQUIRE(admitted.Succeeded());
        REQUIRE(admitted.backendSend);
        const auto* begin = std::get_if<ipc::SessionBegin>(&admitted.backendSend->message);
        REQUIRE(begin != nullptr);
        auto decodedBegin = ipc::FromBytesWithHeader<ipc::SessionBegin>(ipc::ToBytesWithHeader(*begin));
        REQUIRE(decodedBegin);
        publication.begin = *decodedBegin;
        CHECK(publication.begin.worldRegistrationGeneration != 0U);
        const auto login = protocol::MakeGameMessageSubPacket(static_cast<std::uint16_t>(protocol::WorldClientOpcode::Login), character.CharacterId(), std::vector<std::uint8_t>{ 0, 0, 0, 0, 1, 0, 0, 0 });
        REQUIRE(login);
        const auto replay = world.BuildLoginReplayPlan(character.CharacterId(), *login);
        REQUIRE(replay.Succeeded());
        const ipc::PartySync* selected = nullptr;
        for (const auto& send : replay.backendSends)
        {
            const auto* sync = std::get_if<ipc::PartySync>(&send.message);
            if (sync && sync->sessionId == character.CharacterId())
            {
                REQUIRE(selected == nullptr);
                CHECK(send.target == endpoint);
                selected = sync;
            }
        }
        REQUIRE(selected != nullptr);
        auto decoded = ipc::FromBytesWithHeader<ipc::PartySync>(ipc::ToBytesWithHeader(*selected));
        REQUIRE(decoded);
        publication.party = *decoded;
        CHECK(publication.party.ownerActorId == character.CharacterId());
        REQUIRE(publication.party.memberActorIds.size() == 1U);
        CHECK(publication.party.memberActorIds.front() == character.CharacterId());
    }
    REQUIRE(db::OverrideDatabase() == nullptr);
    REQUIRE(&db::GetDatabase() == previous);
    return publication;
}

bahamut::test::TestChar MakePartyLootMobCharacter(bool chocoboIssuance = false, bool fullBag = false, std::uint16_t level = 50U, bool openLootList = false)
{
    auto seed = MakeCharacter(135U);
    seed.id   = 0;
    seed.name = "Loot Terminal";
    seed.scenarioQuests.clear();
    seed.statusEffects.clear();
    seed.itemPackages.clear();
    seed.parameters.mainSkill      = bahamut::ClassId::Arc;
    seed.parameters.mainSkillLevel = seed.classLevels.arc = level;
    seed.itemPackages.push_back({ bahamut::map::kCharacterItemPackageNormal,
                                  { { 9100U, 4070001U, 1U, 1U }, { 9101U, 3920016U, 99U, 1U }, { 0U, 10007005U, 5U, 1U } } });
    seed.activeEquipment.entries = { { 0U, 9100U, 4070001U, 0U }, { 5U, 9101U, 3920016U, 1U } };
    seed.activeEquipment.classId = bahamut::ClassId::Arc;
    if (fullBag)
    {
        // Fill the Normal package so a won drop has no room.
        auto& normal = seed.itemPackages.front().items;
        normal.pop_back();
        const auto capacity = bahamut::map::GetCharacterItemPackageCapacity(bahamut::map::kCharacterItemPackageNormal);
        while (capacity && normal.size() < *capacity)
        {
            normal.push_back({ 0U, 4070001U, 1U, 1U });
        }
        if (!openLootList)
        {
            // Without a free loot slot the overflow has nowhere to wait.
            bahamut::map::CharacterItemPackage loot;
            loot.packageId          = bahamut::map::kCharacterItemPackageLoot;
            const auto lootCapacity = bahamut::map::GetCharacterItemPackageCapacity(bahamut::map::kCharacterItemPackageLoot);
            while (lootCapacity && loot.items.size() < *lootCapacity)
            {
                loot.items.push_back({ 0U, 4070001U, 1U, 1U });
            }
            seed.itemPackages.push_back(std::move(loot));
        }
    }
    if (chocoboIssuance)
    {
        seed.itemPackages.push_back({ bahamut::map::kCharacterItemPackageKeyItems,
                                      { { 0U, bahamut::map::kStormChocoboIssuanceItemId, 1U, 1U } } });
    }
    return bahamut::test::TestChar::Create(std::move(seed));
}

struct PartyLootMobFixture
{
    bahamut::test::TestChar   character;
    PartyLootWorldPublication publication;
    // The fake admission scope has closed before real Map/Lua construction.
    bahamut::test::TestApplication app{ bahamut::test::ProductionMapStaticData() };

    explicit PartyLootMobFixture(bool confirmed = true, bool chocoboIssuance = false, bool fullBag = false, std::uint16_t level = 50U, bool openLootList = false)
    : character(MakePartyLootMobCharacter(chocoboIssuance, fullBag, level, openLootList))
    , publication(MakePartyLootWorldPublication(character))
    {
        REQUIRE(character.Error().empty());
        REQUIRE(app.Runtime().ProcessSessionBegin(publication.begin).Succeeded());
        if (confirmed)
        {
            REQUIRE(app.Runtime().Social().ProcessPartySync(publication.party).Succeeded());
        }
    }

    ~PartyLootMobFixture()
    {
        auto current = bahamut::map::LoadCharacterCore(character.CharacterId());
        if (current.Succeeded())
        {
            for (const auto& package : current.character->itemPackages)
            {
                for (const auto& item : package.items)
                {
                    character.TrackServerItemIdForCleanup(item.serverItemId);
                }
            }
        }
    }

    std::vector<std::uint32_t> SelectedMobs(bool fullLoot = false)
    {
        const auto& zones = bahamut::test::ProductionMapStaticData()->population.zones;
        const auto  zone  = std::find_if(zones.begin(), zones.end(), [](const auto& entry)
                                         {
                                           return entry.zoneId == 135U;
                                         });
        REQUIRE(zone != zones.end());
        const auto& definition = zone->templates.at("gigantoad_39008");
        REQUIRE(definition.loot);
        std::vector<std::uint32_t> result;
        for (const auto id : app.Runtime().Mobs().MobIds())
        {
            const auto* mob = app.Runtime().Mobs().Get(id);
            if (mob && mob->zoneId == 135U && mob->classId == 2103103U && mob->loot)
            {
                // A second selection in one fixture sees the already isolated skin.
                REQUIRE((mob->loot->drops.size() == definition.loot->drops.size() || (!fullLoot && mob->loot->drops.size() == 1U)));
                const auto skin = std::find_if(mob->loot->drops.begin(), mob->loot->drops.end(), [](const auto& drop)
                                               {
                                                   return drop.itemId == 10007005U;
                                               });
                REQUIRE(skin != mob->loot->drops.end());
                CHECK(skin->quantity == 1U);
                CHECK(skin->chancePercent == 5.0);
                if (!fullLoot)
                {
                    // Transaction lifecycle fixtures isolate the skin through the runtime definition interface.
                    app.Runtime().Mobs().GetOrCreate(id).loot = std::make_shared<const bahamut::map::data::mobs::LootDefinition>(
                        bahamut::map::data::mobs::LootDefinition{ { *skin } });
                }
                result.push_back(id);
            }
        }
        REQUIRE(static_cast<std::ptrdiff_t>(result.size()) == std::count_if(zone->spawns.begin(), zone->spawns.end(), [](const auto& spawn)
                                                                            {
                                                                                return spawn.templateName == "gigantoad_39008";
                                                                            }));
        REQUIRE(!result.empty());
        return result;
    }

    std::uint32_t Quantity(std::uint32_t itemId = 10007005U, std::uint16_t packageId = bahamut::map::kCharacterItemPackageNormal)
    {
        auto loaded = bahamut::map::LoadCharacterCore(character.CharacterId());
        REQUIRE(loaded.Succeeded());
        std::uint32_t result = 0U;
        for (const auto& package : loaded.character->itemPackages)
        {
            if (package.packageId != packageId)
            {
                continue;
            }
            for (const auto& item : package.items)
            {
                if (item.itemId == itemId)
                {
                    result += item.quantity;
                }
            }
        }
        return result;
    }
};

void KillPartyLootThroughRealAutoAttack(PartyLootMobFixture& fixture, std::uint32_t mobId)
{
    using namespace bahamut::map;
    auto& runtime = fixture.app.Runtime();
    auto* session = runtime.Sessions().GetSession(fixture.character.CharacterId());
    REQUIRE((session && session->character));
    const auto* initial = runtime.Mobs().Get(mobId);
    REQUIRE((initial && initial->hp > 0U));
    session->zoneInComplete           = true;
    session->character->position      = initial->position;
    session->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
    session->character->parameters.hp = session->character->parameters.hpMax = 10000U;
    session->isAutoAttackEnabled                                             = true;
    session->attackTarget                                                    = mobId;
    for (std::uint64_t tick = 4000U; tick <= 1600000U; tick += 4000U)
    {
        const auto result = runtime.TickBattleCommandsAt(session->sessionId, tick);
        REQUIRE(result.Succeeded());
        const auto* mob = runtime.Mobs().Get(mobId);
        REQUIRE(mob != nullptr);
        if (mob->hp == 0U)
        {
            break;
        }
    }
    REQUIRE(runtime.Mobs().Get(mobId)->hp == 0U);
    CHECK(runtime.Mobs().Get(mobId)->currentAIState == MobAIState::Dead);
    session->isAutoAttackEnabled = false;
}

std::uint32_t PartyLootWinningQuantity(const std::vector<bahamut::map::data::mobs::LootDrop>& drops, std::uint32_t itemId)
{
    std::uint32_t quantity = 0U;
    for (const auto& drop : drops)
    {
        if (drop.itemId == itemId && drop.chancePercent > 0.0)
        {
            quantity += drop.quantity;
        }
    }
    return quantity;
}

} // namespace

TEST_CASE("Party loot saved mob drops persist modifier rows", "[map][party-loot][loot][lua][database][map-runtime-mob]")
{
    using namespace bahamut::map;
    PartyLootMobFixture fixture;
    auto&               runtime = fixture.app.Runtime();
    const auto          actor   = fixture.SelectedMobs().front();
    auto&               mob     = runtime.Mobs().GetOrCreate(actor);
    mob.loot                    = std::make_shared<const data::mobs::LootDefinition>(data::mobs::LootDefinition{
        { { 4030010U, 1U, 100.0 } } });
    runtime.SetNormalLootDraw([]
                              {
                                  return 0.0;
                              });
    KillPartyLootThroughRealAutoAttack(fixture, actor);
    CHECK(runtime.PendingNormalLootCount() == 0U);
    CHECK(fixture.Quantity(4030010U) == 1U);
    auto row = bahamut::db::PreparedStmt(
        "SELECT modifiers.durability,modifiers.spiritbind FROM chara_inventory AS inventory "
        "INNER JOIN item_instances AS instance ON instance.id=inventory.item_instance_id "
        "INNER JOIN item_instance_modifiers AS modifiers ON modifiers.item_instance_id=instance.id "
        "WHERE inventory.character_id=? AND instance.item_id=?",
        fixture.character.CharacterId(),
        4030010U);
    REQUIRE(row);
    REQUIRE(row->Next());
    CHECK(row->Get<std::uint32_t>("durability") == 87840U);
    CHECK(row->Get<std::uint16_t>("spiritbind") == 0U);
    CHECK_FALSE(row->Next());
}

TEST_CASE("Party loot full Gigantoad rows independently grant multiple successes", "[map][party-loot][loot][lua][database][map-runtime-mob]")
{
    using namespace bahamut::map;
    PartyLootMobFixture fixture(true, false, false, 49U);
    auto&               runtime = fixture.app.Runtime();
    const auto          actor   = fixture.SelectedMobs(true).front();
    auto&               mob     = runtime.Mobs().GetOrCreate(actor);
    mob.level                   = 50U;
    const auto drops            = mob.loot->drops;
    const auto skinBefore       = fixture.Quantity();
    unsigned   draws            = 0U;
    runtime.SetNormalLootDraw([&]
                              {
                                  ++draws;
                                  return 0.0;
                              });
    KillPartyLootThroughRealAutoAttack(fixture, actor);
    CHECK(draws == drops.size());
    CHECK(fixture.Quantity() == skinBefore + PartyLootWinningQuantity(drops, 10007005U));
    for (const auto& drop : drops)
    {
        if (drop.itemId != 10007005U)
        {
            CHECK(fixture.Quantity(drop.itemId, kCharacterItemPackageCurrencyCrystals) == PartyLootWinningQuantity(drops, drop.itemId));
            CHECK(fixture.Quantity(drop.itemId) == 0U);
        }
    }
    runtime.RetryNormalLoot();
    REQUIRE(runtime.DamageMob(actor, fixture.character.CharacterId(), 100000U).Succeeded());
    CHECK(draws == drops.size());
    CHECK(runtime.PendingNormalLootCount() == 0U);
}

TEST_CASE("Party loot full drop vector awards part rows only after the required break", "[map][party-loot][loot][parts][lua][database][map-runtime-mob]")
{
    using namespace bahamut::map;
    const auto brokenMask = GENERATE(std::uint8_t{ 0U }, PartMaskBit(MobPart::Legs), PartMaskBit(MobPart::Head));
    INFO(static_cast<unsigned>(brokenMask));
    PartyLootMobFixture fixture(true, false, false, 49U);
    auto&               runtime = fixture.app.Runtime();
    const auto          actor   = fixture.SelectedMobs(true).front();
    auto&               mob     = runtime.Mobs().GetOrCreate(actor);
    mob.level                   = 50U;
    auto       loot             = std::make_shared<data::mobs::LootDefinition>(*mob.loot);
    const auto skin             = std::find_if(loot->drops.begin(), loot->drops.end(), [](const auto& drop)
                                               {
                                       return drop.itemId == 10007005U;
                                               });
    REQUIRE(skin != loot->drops.end());
    skin->requiredPart    = static_cast<std::uint8_t>(MobPart::Head);
    mob.loot              = loot;
    mob.parts.brokenMask  = brokenMask;
    const auto skinBefore = fixture.Quantity();
    const bool headBroke  = (brokenMask & PartMaskBit(MobPart::Head)) != 0U;
    unsigned   draws      = 0U;
    runtime.SetNormalLootDraw([&]
                              {
                                  ++draws;
                                  return 0.0;
                              });
    KillPartyLootThroughRealAutoAttack(fixture, actor);
    CHECK(draws == loot->drops.size() - (headBroke ? 0U : 1U));
    CHECK(fixture.Quantity() == skinBefore + (headBroke ? skin->quantity : 0U));
    for (const auto& drop : loot->drops)
    {
        if (crafting::IsCrystalIngredient(drop.itemId))
        {
            CHECK(fixture.Quantity(drop.itemId, kCharacterItemPackageCurrencyCrystals) == PartyLootWinningQuantity(loot->drops, drop.itemId));
        }
    }
    CHECK(runtime.PendingNormalLootCount() == 0U);
}

TEST_CASE("Party loot full drop vector can miss every independent roll", "[map][party-loot][loot][lua][database][map-runtime-mob]")
{
    PartyLootMobFixture fixture(true, false, false, 49U);
    auto&               runtime             = fixture.app.Runtime();
    const auto          actor               = fixture.SelectedMobs(true).front();
    runtime.Mobs().GetOrCreate(actor).level = 50U;
    const auto expectedDraws                = runtime.Mobs().Get(actor)->loot->drops.size();
    unsigned   draws                        = 0U;
    runtime.SetNormalLootDraw([&]
                              {
                                  ++draws;
                                  return 99.0;
                              });
    KillPartyLootThroughRealAutoAttack(fixture, actor);
    CHECK(draws == expectedDraws);
    CHECK(fixture.Quantity() == 5U);
    CHECK(runtime.PendingNormalLootCount() == 0U);
    runtime.RetryNormalLoot();
    CHECK(draws == expectedDraws);
}

TEST_CASE("Party loot a full normal bag still receives successful crystal rows", "[map][party-loot][loot][lua][database][map-runtime-mob]")
{
    using namespace bahamut::map;
    PartyLootMobFixture fixture(true, false, true, 49U);
    auto&               runtime             = fixture.app.Runtime();
    const auto          actor               = fixture.SelectedMobs(true).front();
    runtime.Mobs().GetOrCreate(actor).level = 50U;
    const auto drops                        = runtime.Mobs().Get(actor)->loot->drops;
    unsigned   draws                        = 0U;
    runtime.SetNormalLootDraw([&]
                              {
                                  ++draws;
                                  return 0.0;
                              });
    KillPartyLootThroughRealAutoAttack(fixture, actor);
    CHECK(draws == drops.size());
    CHECK(fixture.Quantity() == 0U);
    // A full loot list leaves the overflow nowhere to wait.
    CHECK(fixture.Quantity(10007005U, kCharacterItemPackageLoot) == 0U);
    for (const auto& drop : drops)
    {
        if (crafting::IsCrystalIngredient(drop.itemId))
        {
            CHECK(fixture.Quantity(drop.itemId, kCharacterItemPackageCurrencyCrystals) == PartyLootWinningQuantity(drops, drop.itemId));
        }
    }
    CHECK(runtime.PendingNormalLootCount() == 0U);
}

TEST_CASE("Party loot a solo kill with a full bag holds the reward in the loot list until it is claimed once", "[map][party-loot][loot][lua][database][map-runtime-mob]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kSkin             = 10007005U;
    constexpr std::uint16_t kLootListContains = 25033U;
    constexpr std::uint16_t kObtain           = 25047U;
    // Class-path id of ItemMovePackageCommand in data/staticactor_class_paths.json.
    constexpr std::uint32_t kItemMovePackageCommand = 24223U;
    PartyLootMobFixture     fixture(true, false, true, 50U, true);
    auto&                   runtime                = fixture.app.Runtime();
    const auto              actor                  = fixture.SelectedMobs().front();
    runtime.Mobs().GetOrCreate(actor).noExperience = true;
    unsigned draws                                 = 0U;
    runtime.SetNormalLootDraw([&]
                              {
                                  ++draws;
                                  return 0.0;
                              });
    const auto characterId = fixture.character.CharacterId();
    REQUIRE(runtime.Sessions().GetSession(characterId) != nullptr);

    KillPartyLootThroughRealAutoAttack(fixture, actor);

    // The frozen win is saved to the loot list, not dropped and not redrawn.
    CHECK(draws == 1U);
    CHECK(fixture.Quantity(kSkin, kCharacterItemPackageNormal) == 0U);
    CHECK(fixture.Quantity(kSkin, kCharacterItemPackageLoot) == 1U);
    CHECK(runtime.PendingNormalLootCount() == 0U);
    const auto* session = runtime.Sessions().GetSession(characterId);
    REQUIRE((session && session->character));
    const auto* liveLoot = FindCharacterItemPackage(*session->character, kCharacterItemPackageLoot);
    REQUIRE(liveLoot != nullptr);
    CHECK(liveLoot->items.size() == 1U);
    const auto countText = [](const std::vector<bahamut::protocol::SubPacket>& sends, std::uint16_t textId)
    {
        return std::count_if(sends.begin(), sends.end(), [textId](const bahamut::protocol::SubPacket& packet)
                             {
                                 const auto opcode = packet.GameOpcode();
                                 return (opcode == static_cast<std::uint16_t>(bahamut::protocol::MapServerOpcode::GameMessageWithoutActor2) ||
                                         opcode == static_cast<std::uint16_t>(bahamut::protocol::MapServerOpcode::GameMessageWithoutActor3) ||
                                         opcode == static_cast<std::uint16_t>(bahamut::protocol::MapServerOpcode::GameMessageWithoutActor4)) &&
                                        packet.payload.size() > 0x06U &&
                                        (packet.payload[0x04] | (packet.payload[0x05] << 8)) == textId;
                             });
    };
    CHECK(countText(runtime.DrainPendingSessionSends(characterId), kLootListContains) == 1);

    // A full bag and later ticks leave the held reward alone.
    runtime.RetryNormalLoot();
    runtime.TickLootList(std::numeric_limits<std::uint64_t>::max());
    CHECK(fixture.Quantity(kSkin, kCharacterItemPackageLoot) == 1U);
    CHECK(fixture.Quantity(kSkin, kCharacterItemPackageNormal) == 0U);

    // Make room, then claim through the real loot-list Take command.
    const auto lastSlot = static_cast<std::uint16_t>(GetCharacterItemPackageCapacity(kCharacterItemPackageNormal).value() - 1U);
    REQUIRE(runtime.Inventory().ItemPackageRemoveItemAtSlot(characterId, characterId, kCharacterItemPackageNormal, lastSlot, 1U).Succeeded());
    std::vector<std::uint8_t> params;
    bahamut::protocol::game::support::AppendLuaItemRef(params, characterId, 0U, 0U, static_cast<std::uint8_t>(kCharacterItemPackageLoot));
    bahamut::protocol::game::support::AppendLuaInt32(params, kCharacterItemPackageNormal);
    bahamut::protocol::game::support::AppendLuaEnd(params);
    const auto take = BuildEventStartPacket(characterId, characterId, kStaticActorIdBase | kItemMovePackageCommand, 0U, 0U, 0U, "commandRequest", params);
    REQUIRE(take);
    const auto claimed = ProcessClientPacket(runtime, *take);
    REQUIRE(claimed.Succeeded());
    CHECK(countText(claimed.clientSends, kObtain) == 1);
    CHECK(fixture.Quantity(kSkin, kCharacterItemPackageNormal) == 1U);
    CHECK(fixture.Quantity(kSkin, kCharacterItemPackageLoot) == 0U);

    // The settled outcome never grants a second copy.
    runtime.RetryNormalLoot();
    runtime.TickLootList(std::numeric_limits<std::uint64_t>::max());
    CHECK(draws == 1U);
    CHECK(fixture.Quantity(kSkin, kCharacterItemPackageNormal) == 1U);
    CHECK(fixture.Quantity(kSkin, kCharacterItemPackageLoot) == 0U);
    CHECK(runtime.PendingNormalLootCount() == 0U);
}

TEST_CASE("Party loot a party drop with one admitted member still waits for a lot", "[map][party-loot][loot][lua][database][map-runtime-mob]")
{
    PartyLootMobFixture fixture;
    auto&               runtime = fixture.app.Runtime();
    auto                party   = fixture.publication.party;
    party.memberActorIds.push_back(0x12345678U);
    REQUIRE(runtime.Social().ProcessPartySync(party).Succeeded());
    const auto actor = fixture.SelectedMobs().front();
    unsigned   draws = 0U;
    runtime.SetNormalLootDraw([&]
                              {
                                  ++draws;
                                  return 0.0;
                              });
    KillPartyLootThroughRealAutoAttack(fixture, actor);
    CHECK(draws == 1U);
    CHECK(fixture.Quantity() == 5U);
    CHECK(runtime.PendingPartyLootCount() == 1U);
    REQUIRE(runtime.Social().ProcessPartySync(fixture.publication.party).Succeeded());
    runtime.RetryNormalLoot();
    REQUIRE(runtime.DamageMob(actor, fixture.character.CharacterId(), 100000U).Succeeded());
    CHECK(draws == 1U);
    CHECK(runtime.PendingNormalLootCount() == 0U);
    runtime.TickPartyLoot(std::numeric_limits<std::uint64_t>::max());
    CHECK(runtime.PendingPartyLootCount() == 0U);
    CHECK(fixture.Quantity() == 5U);
}

TEST_CASE("Party loot crystal rows require positive base EXP while normal rows remain eligible", "[map][party-loot][loot][lua][database][map-runtime-mob]")
{
    using namespace bahamut::map;
    // Gate 3 is a level 50 player: the level cap removes EXP but not crystals.
    const auto gate = GENERATE(0U, 1U, 2U, 3U, 4U, 5U);
    INFO(gate);
    const bool          crystalsAwarded = gate == 0U || gate == 3U;
    PartyLootMobFixture fixture(true, false, false, gate == 3U ? 50U : 49U);
    auto&               runtime = fixture.app.Runtime();
    const auto          actor   = fixture.SelectedMobs(true).front();
    auto&               mob     = runtime.Mobs().GetOrCreate(actor);
    mob.level                   = gate == 1U ? 1U : 50U;
    mob.noExperience            = gate == 2U;
    if (gate == 1U)
    {
        // Isolate zero-base EXP from ranged combat duration and ammunition.
        mob.hp = 1U;
    }

    struct SettingsRestore
    {
        MapSettings previous = ActiveMapSettings();

        ~SettingsRestore()
        {
            SetActiveMapSettings(previous);
        }
    } restore;

    auto settings    = restore.previous;
    settings.expRate = gate == 4U ? 0.0 : gate == 5U ? 0.001
                                                     : 1.0;
    SetActiveMapSettings(settings);
    const auto drops         = mob.loot->drops;
    const auto skinBefore    = fixture.Quantity();
    const auto expectedDraws = std::count_if(drops.begin(), drops.end(), [crystalsAwarded](const auto& drop)
                                             {
                                                 return crystalsAwarded || !crafting::IsCrystalIngredient(drop.itemId);
                                             });
    unsigned   draws         = 0U;
    runtime.SetNormalLootDraw([&]
                              {
                                  ++draws;
                                  return 0.0;
                              });
    KillPartyLootThroughRealAutoAttack(fixture, actor);
    CHECK(draws == expectedDraws);
    CHECK(fixture.Quantity() == skinBefore + PartyLootWinningQuantity(drops, 10007005U));
    for (const auto& drop : drops)
    {
        if (crafting::IsCrystalIngredient(drop.itemId))
        {
            CHECK(fixture.Quantity(drop.itemId, kCharacterItemPackageCurrencyCrystals) == (crystalsAwarded ? PartyLootWinningQuantity(drops, drop.itemId) : 0U));
        }
    }
}

TEST_CASE("Party loot mapped terminal skin grants through real Lua auto attack death once", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootMobFixture fixture;
    auto&               runtime  = fixture.app.Runtime();
    const auto          selected = fixture.SelectedMobs();
    unsigned            draws    = 0U;
    runtime.SetNormalLootDraw([&]
                              {
                                  ++draws;
                                  return 0.0;
                              });
    const auto actor      = selected.front();
    const auto skinLoot   = runtime.Mobs().Get(actor)->loot;
    const auto generation = runtime.Mobs().Get(actor)->registrationGeneration;
    const auto receipt    = runtime.NormalLootReceiptName(actor, generation);
    CHECK(receipt.size() == 61U);
    KillPartyLootThroughRealAutoAttack(fixture, actor);
    CHECK(draws == 1U);
    CHECK(fixture.Quantity() == 6U);
    CHECK(runtime.PendingNormalLootCount() == 0U);
    CHECK(runtime.Mobs().Get(actor)->normalLootOpportunityGeneration == generation);
    CHECK(runtime.Mobs().Get(actor)->experienceAwardedGeneration == generation);
    const auto repeated = runtime.DamageMob(actor, fixture.character.CharacterId(), 100000U);
    CHECK(repeated.Succeeded());
    runtime.TickMobs(2000000U);
    CHECK(draws == 1U);
    CHECK(fixture.Quantity() == 6U);
    REQUIRE(runtime.TickMobAt(actor, 2020000U).Succeeded());
    REQUIRE(runtime.Mobs().Get(actor) == nullptr);
    // The frozen Gigantoad definition retains its existing 60 second respawn.
    runtime.TickMobs(2079999U);
    CHECK(runtime.Mobs().Get(actor) == nullptr);
    runtime.TickMobs(2080000U);
    REQUIRE(runtime.Mobs().Get(actor) != nullptr);
    const auto freshGeneration = runtime.Mobs().Get(actor)->registrationGeneration;
    CHECK(freshGeneration != generation);
    CHECK(runtime.NormalLootReceiptName(actor, freshGeneration) != receipt);
    runtime.Mobs().GetOrCreate(actor).loot = skinLoot;
    KillPartyLootThroughRealAutoAttack(fixture, actor);
    CHECK(draws == 2U);
    CHECK(fixture.Quantity() == 7U);
    CHECK(runtime.Mobs().Get(actor)->normalLootOpportunityGeneration == freshGeneration);
    CHECK(runtime.PendingNormalLootCount() == 0U);
}

TEST_CASE("Party loot no drop consumes the generation and noExperience keeps independent skin eligibility", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootMobFixture fixture;
    auto&               runtime  = fixture.app.Runtime();
    const auto          selected = fixture.SelectedMobs();
    unsigned            draws    = 0U;
    runtime.SetNormalLootDraw([&]
                              {
                                  ++draws;
                                  return 5.0;
                              });
    KillPartyLootThroughRealAutoAttack(fixture, selected[0]);
    CHECK(draws == 1U);
    CHECK(fixture.Quantity() == 5U);
    CHECK(runtime.PendingNormalLootCount() == 0U);
    runtime.SetNormalLootDraw([&]
                              {
                                  ++draws;
                                  return 0.0;
                              });
    auto* second = runtime.Mobs().Get(selected[1]);
    REQUIRE(second != nullptr);
    runtime.Mobs().GetOrCreate(selected[1]).noExperience = true; // explicit negative EXP control, definition values unchanged
    const auto xpGeneration                              = second->experienceAwardedGeneration;
    KillPartyLootThroughRealAutoAttack(fixture, selected[1]);
    CHECK(draws == 2U);
    CHECK(fixture.Quantity() == 6U);
    CHECK(runtime.Mobs().Get(selected[1])->experienceAwardedGeneration == xpGeneration);
}

TEST_CASE("Party loot a part-gated skin row needs its part broken before death", "[map][party-loot][lua][database][parts][map-runtime-mob]")
{
    using namespace bahamut::map;
    PartyLootMobFixture fixture;
    auto&               runtime  = fixture.app.Runtime();
    const auto          selected = fixture.SelectedMobs();
    unsigned            draws    = 0U;
    runtime.SetNormalLootDraw([&]
                              {
                                  ++draws;
                                  return 0.0;
                              });
    const auto gate = [&](const std::uint32_t actor, const std::uint8_t brokenMask)
    {
        auto& mob  = runtime.Mobs().GetOrCreate(actor);
        auto  loot = std::make_shared<data::mobs::LootDefinition>();
        loot->drops.push_back({ 10007005U, 1U, 5.0, static_cast<std::uint8_t>(MobPart::Head) });
        mob.loot             = loot;
        mob.parts.brokenMask = brokenMask;
    };

    // A broken arm does not release the head row, and no draw is spent on it.
    gate(selected[0], PartMaskBit(MobPart::RightArm));
    KillPartyLootThroughRealAutoAttack(fixture, selected[0]);
    CHECK(draws == 0U);
    CHECK(fixture.Quantity() == 5U);

    // The head broke once before death, so the row rolls and wins.
    gate(selected[1], PartMaskBit(MobPart::Head));
    KillPartyLootThroughRealAutoAttack(fixture, selected[1]);
    CHECK(draws == 1U);
    CHECK(fixture.Quantity() == 6U);
    CHECK(runtime.PendingNormalLootCount() == 0U);
}

TEST_CASE("Party loot unconfirmed local solo stays held and later publication cannot reroll the corpse", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootMobFixture fixture(false);
    auto&               runtime = fixture.app.Runtime();
    unsigned            draws   = 0U;
    runtime.SetNormalLootDraw([&]
                              {
                                  ++draws;
                                  return 0.0;
                              });
    const auto actor = fixture.SelectedMobs().front();
    KillPartyLootThroughRealAutoAttack(fixture, actor);
    CHECK(draws == 0U);
    CHECK(fixture.Quantity() == 5U);
    REQUIRE(runtime.Social().ProcessPartySync(fixture.publication.party).Succeeded());
    REQUIRE(runtime.DamageMob(actor, fixture.character.CharacterId(), 100000U).Succeeded());
    runtime.RetryNormalLoot();
    CHECK(draws == 0U);
    CHECK(fixture.Quantity() == 5U);
    CHECK(runtime.PendingNormalLootCount() == 0U);
}

TEST_CASE("Party loot Runtime nonces are independent of combat reseeding and receipts bind native mob generations", "[map][party-loot][database][map-runtime-mob]")
{
    std::uint32_t actor      = 0U;
    std::uint64_t generation = 0U;
    std::string   receipt;
    {
        PartyLootMobFixture first;
        actor         = first.SelectedMobs().front();
        auto& runtime = first.app.Runtime();
        generation    = runtime.Mobs().Get(actor)->registrationGeneration;
        receipt       = runtime.NormalLootReceiptName(actor, generation);
        first.app.ReseedRandomForTesting(1U);
        CHECK(runtime.NormalLootReceiptName(actor, generation) == receipt);
        auto* mob = runtime.Mobs().Get(actor);
        REQUIRE(mob != nullptr);
        runtime.Mobs().Remove(actor);
        auto& fresh = runtime.Mobs().GetOrCreate(actor);
        CHECK(fresh.registrationGeneration != generation);
        CHECK(runtime.NormalLootReceiptName(actor, fresh.registrationGeneration) != receipt);
    }
    bahamut::test::TestApplication second{ bahamut::test::ProductionMapStaticData() };
    second.ReseedRandomForTesting(1U);
    CHECK(second.Runtime().NormalLootReceiptName(actor, generation) != receipt);
}

namespace
{

class PartyLootRuntimeSaveObservation final : public bahamut::db::Database
{
public:
    PartyLootRuntimeSaveObservation()
    : real_(&bahamut::db::GetDatabase())
    {
    }

    std::unique_ptr<bahamut::db::ResultSet> Execute(const std::string& query, const std::vector<bahamut::db::BoundValue>& params) override
    {
        if (query == std::string(bahamut::map::kUpdateServerItemQuantitySql) && !params.empty() && ParamAs<std::uint32_t>(params[0]) == skinQuantity)
        {
            ++skinWrites;
            if (failSkin)
            {
                bahamut::db::detail::SetLastErrorNumber(1U);
                return nullptr;
            }
            skinTransaction = true;
        }
        auto result = real_->Execute(query, params);
        if (query == "COMMIT" && loseNextCommit && result)
        {
            loseNextCommit = false;
            bahamut::db::detail::SetLastErrorNumber(2013U);
            return nullptr;
        }
        if (query == "COMMIT" && skinTransaction && result)
        {
            skinTransaction = false;
            if (loseSkinCommit)
            {
                loseSkinCommit = false;
                bahamut::db::detail::SetLastErrorNumber(2013U);
                return nullptr;
            }
        }
        if (query == "ROLLBACK")
        {
            skinTransaction = false;
        }
        return result;
    }

    std::string GetVersion() override
    {
        return real_->GetVersion();
    }

    std::string GetDriverVersion() override
    {
        return real_->GetDriverVersion();
    }

    bool          failSkin       = false;
    bool          loseSkinCommit = false;
    bool          loseNextCommit = false;
    unsigned      skinWrites     = 0U;
    std::uint32_t skinQuantity   = 6U;

private:
    bool                   skinTransaction = false;
    bahamut::db::Database* real_;
};

} // namespace

namespace
{

struct PartyLootWindow
{
    std::uint64_t identity = 0U;
    std::uint16_t slot     = 0U;
    std::uint32_t quantity = 0U;
};

bool PartyLootChatContains(const bahamut::map::MapRuntimeResult& result, const std::string& expected)
{
    return std::any_of(result.clientSends.begin(), result.clientSends.end(), [&](const auto& packet)
                       {
                           return packet.GameOpcode() == 0x0003U && packet.payload.size() > 0x24U &&
                                  std::string(packet.payload.begin() + 0x24U, packet.payload.end()).find(expected) != std::string::npos;
                       });
}

struct PartyLootRow
{
    std::uint64_t identity = 0U;
    std::uint16_t slot     = 0U;
    std::uint32_t itemId   = 0U;
    std::uint32_t quantity = 0U;
};

// Item records of one list packet. Records are 0x70 bytes; the X08 form carries its count at 0x380.
std::vector<PartyLootRow> PartyLootPacketRows(const bahamut::protocol::SubPacket& packet)
{
    std::vector<PartyLootRow> rows;
    const auto                opcode = packet.GameOpcode();
    const bool                single = opcode == static_cast<std::uint16_t>(bahamut::protocol::MapServerOpcode::InventoryListX01);
    if (!single && opcode != static_cast<std::uint16_t>(bahamut::protocol::MapServerOpcode::InventoryListX08))
    {
        return rows;
    }
    const std::size_t count = single ? 1U : ReadUInt32At(packet.payload, 0x380U);
    for (std::size_t i = 0U; i < count; ++i)
    {
        const auto base = static_cast<std::uint32_t>(i * 0x70U);
        rows.push_back({ ReadUInt64At(packet.payload, base), ReadUInt16At(packet.payload, base + 16U), ReadUInt32At(packet.payload, base + 12U), ReadUInt32At(packet.payload, base + 8U) });
    }
    return rows;
}

bahamut::map::MapRuntimeResult PartyLootRequestPartyPackage(bahamut::map::MapRuntime& runtime, std::uint32_t characterId)
{
    bahamut::protocol::ByteWriter payload(8U);
    REQUIRE(payload.WriteUInt32(characterId));
    REQUIRE(payload.WriteUInt8(5U));
    REQUIRE(payload.WriteUInt8(0U));
    REQUIRE(payload.WriteUInt16(0U));
    const auto packet = bahamut::protocol::MakeGameMessageSubPacket(0x0131U, characterId, payload.Bytes());
    REQUIRE(packet);
    const auto result = ProcessClientPacket(runtime, *packet);
    REQUIRE(result.Succeeded());
    REQUIRE(result.events.size() == 1U);
    CHECK(result.events.front().action == bahamut::map::MapSessionAction::SendItemPackage);
    for (const auto& send : result.clientSends)
    {
        CHECK(send.header.targetId == characterId);
    }
    return result;
}

PartyLootWindow PartyLootReadPartyWindow(bahamut::map::MapRuntime& runtime, std::uint32_t characterId)
{
    const auto      result    = PartyLootRequestPartyPackage(runtime, characterId);
    bool            projected = false;
    bool            partyView = false;
    PartyLootWindow window;
    for (const auto& send : result.clientSends)
    {
        if (send.GameOpcode() == 0x0146U)
        {
            const auto capacity = ReadUInt16At(send.payload, 4U);
            CHECK((capacity == 10U || capacity == 4U));
            // The party view is the wire loot package; a closed pool restores the meld request view.
            CHECK(ReadUInt16At(send.payload, 6U) == (capacity == 10U ? bahamut::map::kCharacterItemPackageLoot : bahamut::map::kCharacterItemPackageMeldRequest));
            partyView = capacity == 10U;
            projected = true;
        }
        for (const auto& row : PartyLootPacketRows(send))
        {
            REQUIRE(projected);
            REQUIRE(partyView);
            window.identity = row.identity;
            window.quantity = row.quantity;
            CHECK(row.itemId == 10007005U);
            window.slot = row.slot;
            CHECK(send.payload[18U] == 0U);
            CHECK(send.payload[19U] == 0U);
        }
    }
    CHECK(projected);
    return window;
}

bahamut::map::MapRuntimeResult PartyLootReply(bahamut::map::MapRuntime& runtime, std::uint32_t characterId, const PartyLootWindow& window, bool pass, bool metadata = true, std::uint32_t command = 0U)
{
    using namespace bahamut::protocol::game::support;
    std::vector<std::uint8_t> params;
    AppendLuaItemRef(params, characterId, 0U, static_cast<std::uint8_t>(window.slot), 5U);
    AppendLuaInt32(params, pass ? 5 : bahamut::map::kCharacterItemPackageNormal);
    if (pass)
    {
        for (unsigned i = 2U; i < 9U; ++i)
        {
            AppendLuaNil(params);
        }
    }
    else
    {
        AppendLuaInt32(params, 5);
        AppendLuaNil(params);
        AppendLuaNil(params);
        AppendLuaInt32(params, static_cast<std::int32_t>(window.quantity));
        AppendLuaNil(params);
        AppendLuaNil(params);
        AppendLuaNil(params);
    }
    if (metadata)
    {
        params.push_back(LUA_PARAM_TYPE9);
        for (const auto value : { window.identity, std::uint64_t{ 0U } })
        {
            for (unsigned i = 8U; i != 0U; --i)
            {
                params.push_back(static_cast<std::uint8_t>(value >> ((i - 1U) * 8U)));
            }
        }
    }
    AppendLuaEnd(params);
    const auto packet = BuildEventStartPacket(characterId, characterId, bahamut::map::kStaticActorIdBase | (command != 0U ? command : pass ? 24226U
                                                                                                                                           : 24223U),
                                              0U,
                                              0U,
                                              0U,
                                              "commandRequest",
                                              params);
    REQUIRE(packet);
    return ProcessClientPacket(runtime, *packet);
}

std::uint32_t PartyLootSavedSkinQuantity(std::uint32_t characterId)
{
    const auto loaded = bahamut::map::LoadCharacterCore(characterId);
    REQUIRE(loaded.Succeeded());
    const auto* normal = FindCharacterItemPackage(*loaded.character, bahamut::map::kCharacterItemPackageNormal);
    REQUIRE(normal);
    std::uint32_t quantity = 0U;
    for (const auto& item : normal->items)
    {
        if (item.itemId == 10007005U)
        {
            quantity += item.quantity;
        }
    }
    return quantity;
}

struct PartyLootFixture
{
    PartyLootMobFixture       first;
    bahamut::test::TestChar   second;
    PartyLootWorldPublication secondPublication;
    bahamut::ipc::PartySync   party;
    unsigned                  dropDraws = 0U;
    unsigned                  lotDraws  = 0U;
    std::uint16_t             nextLot   = 999U;

    explicit PartyLootFixture(bool firstFull = false)
    : first(true, false, firstFull, 50U, firstFull)
    , second(MakePartyLootMobCharacter())
    , secondPublication(MakePartyLootWorldPublication(second))
    , party(first.publication.party)
    {
        auto& runtime = first.app.Runtime();
        REQUIRE(runtime.ProcessSessionBegin(secondPublication.begin).Succeeded());
        party.memberActorIds.push_back(second.CharacterId());
        REQUIRE(runtime.Social().ProcessPartySync(party).Succeeded());
        runtime.SetNormalLootDraw([this]
                                  {
                                      ++dropDraws;
                                      return 0.0;
                                  });
        runtime.SetPartyLootLotDraw([this]
                                    {
                                        ++lotDraws;
                                        return nextLot;
                                    });
    }

    ~PartyLootFixture()
    {
        const auto loaded = bahamut::map::LoadCharacterCore(second.CharacterId());
        if (loaded.Succeeded())
        {
            for (const auto& pack : loaded.character->itemPackages)
            {
                for (const auto& item : pack.items)
                {
                    second.TrackServerItemIdForCleanup(item.serverItemId);
                }
            }
        }
    }

    std::uint32_t Kill(std::size_t index = 0U, double peerOffset = 0.000)
    {
        auto&      runtime = first.app.Runtime();
        const auto mobs    = first.SelectedMobs();
        REQUIRE(index < mobs.size());
        const auto actor = mobs[index];
        auto*      peer  = runtime.Sessions().GetSession(second.CharacterId());
        REQUIRE((peer && peer->character));
        peer->character->position = runtime.Mobs().Get(actor)->position;
        peer->character->position.x += peerOffset;
        peer->zoneInComplete = true;
        KillPartyLootThroughRealAutoAttack(first, actor);
        return actor;
    }
};

// One package-4 publication bracket: the 0x016D mode byte, the 0x0146 capacity and the rows in order.
struct PartyLootPublication
{
    bool                      found    = false;
    std::uint8_t              mode     = 0xFFU;
    std::uint16_t             capacity = 0U;
    std::vector<PartyLootRow> rows;
};

PartyLootPublication PartyLootLastPublication(const std::vector<bahamut::protocol::SubPacket>& sends)
{
    PartyLootPublication last;
    PartyLootPublication current;
    std::uint8_t         mode      = 0xFFU;
    bool                 inPackage = false;
    for (const auto& send : sends)
    {
        const auto opcode = send.GameOpcode();
        if (opcode == 0x016DU && !send.payload.empty())
        {
            mode = send.payload[0];
        }
        else if (opcode == 0x0146U && ReadUInt16At(send.payload, 6U) == bahamut::map::kCharacterItemPackageLoot)
        {
            current          = {};
            current.mode     = mode;
            current.capacity = ReadUInt16At(send.payload, 4U);
            inPackage        = true;
        }
        else if (opcode == 0x0147U && inPackage)
        {
            current.found = true;
            last          = current;
            inPackage     = false;
        }
        else if (inPackage)
        {
            for (const auto& row : PartyLootPacketRows(send))
            {
                current.rows.push_back(row);
            }
        }
    }
    return last;
}

PartyLootPublication PartyLootReadView(bahamut::map::MapRuntime& runtime, std::uint32_t characterId)
{
    return PartyLootLastPublication(PartyLootRequestPartyPackage(runtime, characterId).clientSends);
}

PartyLootWindow PartyLootRowWindow(const PartyLootRow& row)
{
    return { row.identity, row.slot, row.quantity };
}

void PartyLootSeedListed(bahamut::map::MapRuntime& runtime, std::uint32_t characterId, std::size_t count)
{
    auto* session = runtime.Sessions().GetSession(characterId);
    REQUIRE((session && session->character));
    auto* loot = FindCharacterItemPackage(*session->character, bahamut::map::kCharacterItemPackageLoot);
    if (!loot)
    {
        session->character->itemPackages.push_back({ bahamut::map::kCharacterItemPackageLoot, {} });
        loot = FindCharacterItemPackage(*session->character, bahamut::map::kCharacterItemPackageLoot);
    }
    for (std::size_t i = 0U; i < count; ++i)
    {
        loot->items.push_back({ 8000U + static_cast<std::uint64_t>(i), 4070001U, 1U, 1U });
    }
}

std::size_t PartyLootLiveListedCount(bahamut::map::MapRuntime& runtime, std::uint32_t characterId)
{
    const auto* session = runtime.Sessions().GetSession(characterId);
    REQUIRE((session && session->character));
    const auto* loot = FindCharacterItemPackage(*session->character, bahamut::map::kCharacterItemPackageLoot);
    return loot ? loot->items.size() : 0U;
}

} // namespace

TEST_CASE("Party loot resolved offer is removed by a mode 2 replacement", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    fixture.Kill();
    const auto firstId  = fixture.first.character.CharacterId();
    const auto secondId = fixture.second.CharacterId();
    const auto first    = PartyLootReadView(runtime, firstId);
    const auto second   = PartyLootReadView(runtime, secondId);
    REQUIRE(first.rows.size() == 1U);
    REQUIRE(second.rows.size() == 1U);
    REQUIRE(PartyLootReply(runtime, firstId, PartyLootRowWindow(first.rows[0]), true).Succeeded());
    static_cast<void>(runtime.ProcessDrainPendingSends(firstId));
    static_cast<void>(runtime.ProcessDrainPendingSends(secondId));
    REQUIRE(PartyLootReply(runtime, secondId, PartyLootRowWindow(second.rows[0]), true).Succeeded());
    REQUIRE(runtime.PendingPartyLootCount() == 0U);
    for (const auto id : { firstId, secondId })
    {
        const auto cleared = PartyLootLastPublication(runtime.ProcessDrainPendingSends(id).clientSends);
        REQUIRE(cleared.found);
        CHECK(cleared.mode == 2U);
        CHECK(cleared.capacity == 10U);
        CHECK(cleared.rows.empty());
    }
}

TEST_CASE("Party loot two offers compact after the first resolves", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    fixture.Kill(0U);
    fixture.Kill(1U);
    const auto firstId  = fixture.first.character.CharacterId();
    const auto secondId = fixture.second.CharacterId();
    REQUIRE(runtime.PendingPartyLootCount() == 2U);
    const auto before = PartyLootReadView(runtime, firstId);
    REQUIRE(before.rows.size() == 2U);
    CHECK(before.rows[0].slot == 0U);
    CHECK(before.rows[1].slot == 1U);
    const auto secondBefore = PartyLootReadView(runtime, secondId);
    REQUIRE(secondBefore.rows.size() == 2U);
    REQUIRE(PartyLootReply(runtime, firstId, PartyLootRowWindow(before.rows[0]), true).Succeeded());
    REQUIRE(PartyLootReply(runtime, secondId, PartyLootRowWindow(secondBefore.rows[0]), true).Succeeded());
    REQUIRE(runtime.PendingPartyLootCount() == 1U);

    const auto after = PartyLootReadView(runtime, firstId);
    REQUIRE(after.rows.size() == 1U);
    CHECK(after.rows[0].slot == 0U);
    CHECK(after.rows[0].identity == before.rows[1].identity);
    // A reply that still names the old slot is stale.
    REQUIRE(PartyLootReply(runtime, firstId, PartyLootRowWindow(before.rows[1]), false).Succeeded());
    CHECK(fixture.lotDraws == 0U);
    REQUIRE(PartyLootReply(runtime, firstId, PartyLootRowWindow(after.rows[0]), false).Succeeded());
    CHECK(fixture.lotDraws == 1U);
}

TEST_CASE("Party loot offer is placed after persisted loot list items", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime     = fixture.first.app.Runtime();
    const auto       firstId     = fixture.first.character.CharacterId();
    const auto       secondId    = fixture.second.CharacterId();
    constexpr auto   kListedItem = 4030010U;
    REQUIRE(runtime.Inventory().ItemPackageAddItem(firstId, firstId, bahamut::map::kCharacterItemPackageLoot, kListedItem, 1U, 1U).Succeeded());
    const auto* session = runtime.Sessions().GetSession(firstId);
    REQUIRE((session && session->character));
    const auto* loot = FindCharacterItemPackage(*session->character, bahamut::map::kCharacterItemPackageLoot);
    REQUIRE((loot && loot->items.size() == 1U));
    const auto listedIdentity = loot->items[0].serverItemId;

    fixture.Kill();
    const auto view = PartyLootReadView(runtime, firstId);
    CHECK(view.mode == 2U);
    CHECK(view.capacity == 10U);
    REQUIRE(view.rows.size() == 2U);
    CHECK(view.rows[0].slot == 0U);
    CHECK(view.rows[0].identity == listedIdentity);
    CHECK(view.rows[0].itemId == kListedItem);
    CHECK(view.rows[1].slot == 1U);
    CHECK(view.rows[1].itemId == 10007005U);
    // The other member has no listed item, so the offer leads its list.
    const auto peer = PartyLootReadView(runtime, secondId);
    REQUIRE(peer.rows.size() == 1U);
    CHECK(peer.rows[0].slot == 0U);

    CHECK(PartyLootLiveListedCount(runtime, firstId) == 1U);
    const auto saved = bahamut::map::LoadCharacterCore(firstId);
    REQUIRE(saved.Succeeded());
    const auto* savedLoot = FindCharacterItemPackage(*saved.character, bahamut::map::kCharacterItemPackageLoot);
    REQUIRE((savedLoot && savedLoot->items.size() == 1U));
    CHECK(savedLoot->items[0].serverItemId == listedIdentity);
}

TEST_CASE("Party loot window leaves listed rows to the loot list commands", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime  = fixture.first.app.Runtime();
    const auto       firstId  = fixture.first.character.CharacterId();
    const auto       secondId = fixture.second.CharacterId();
    REQUIRE(runtime.Inventory().ItemPackageAddItem(firstId, firstId, bahamut::map::kCharacterItemPackageLoot, 4030010U, 1U, 1U).Succeeded());
    fixture.Kill();
    const auto view = PartyLootReadView(runtime, firstId);
    REQUIRE(view.rows.size() == 2U);

    // A wrong echo on a listed row changes nothing.
    PartyLootWindow wrong = PartyLootRowWindow(view.rows[0]);
    wrong.identity += 77U;
    REQUIRE(PartyLootReply(runtime, firstId, wrong, true).Succeeded());
    CHECK(PartyLootLiveListedCount(runtime, firstId) == 1U);
    CHECK(runtime.PendingPartyLootCount() == 1U);

    // A listed row's own echo reaches the Waste command while the offer survives.
    REQUIRE(PartyLootReply(runtime, firstId, PartyLootRowWindow(view.rows[0]), true).Succeeded());
    CHECK(PartyLootLiveListedCount(runtime, firstId) == 0U);
    CHECK(runtime.PendingPartyLootCount() == 1U);
    CHECK(fixture.lotDraws == 0U);

    // The offer row still answers at its own slot and echo.
    const auto offer = PartyLootReadView(runtime, firstId);
    REQUIRE(offer.rows.size() == 1U);
    CHECK(offer.rows[0].identity == view.rows[1].identity);
    REQUIRE(PartyLootReply(runtime, firstId, PartyLootRowWindow(offer.rows[0]), true).Succeeded());
    REQUIRE(PartyLootReply(runtime, secondId, PartyLootRowWindow(PartyLootReadView(runtime, secondId).rows.at(0)), true).Succeeded());
    CHECK(runtime.PendingPartyLootCount() == 0U);
}

TEST_CASE("Party loot listed removal re-keys held offers", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    const auto       firstId = fixture.first.character.CharacterId();
    REQUIRE(runtime.Inventory().ItemPackageAddItem(firstId, firstId, bahamut::map::kCharacterItemPackageLoot, 4030010U, 1U, 1U).Succeeded());
    fixture.Kill();
    const auto view = PartyLootReadView(runtime, firstId);
    REQUIRE(view.rows.size() == 2U);
    static_cast<void>(runtime.ProcessDrainPendingSends(firstId));

    const auto wasted = PartyLootReply(runtime, firstId, PartyLootRowWindow(view.rows[0]), true);
    REQUIRE(wasted.Succeeded());
    CHECK(PartyLootLiveListedCount(runtime, firstId) == 0U);
    const auto rekeyed = PartyLootLastPublication(runtime.ProcessDrainPendingSends(firstId).clientSends);
    REQUIRE(rekeyed.found);
    CHECK(rekeyed.mode == 2U);
    CHECK(rekeyed.capacity == 10U);
    REQUIRE(rekeyed.rows.size() == 1U);
    CHECK(rekeyed.rows[0].slot == 0U);
    CHECK(rekeyed.rows[0].identity == view.rows[1].identity);
}

TEST_CASE("Party loot admission counts listed loot items", "[map][party-loot][lua][database][map-runtime-mob]")
{
    const bool       full = GENERATE(false, true);
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    for (const auto id : { fixture.first.character.CharacterId(), fixture.second.CharacterId() })
    {
        PartyLootSeedListed(runtime, id, full ? 10U : 9U);
    }
    fixture.Kill();
    CHECK(runtime.PendingPartyLootCount() == (full ? 0U : 1U));
    if (!full)
    {
        const auto view = PartyLootReadView(runtime, fixture.first.character.CharacterId());
        REQUIRE(view.rows.size() == 10U);
        CHECK(view.rows[9].itemId == 10007005U);
    }
}

TEST_CASE("normal Waste removes the whole selected stack", "[map][inventory][lua][database][map-runtime-mob]")
{
    using namespace bahamut::protocol::game::support;
    PartyLootMobFixture fixture(false);
    auto&               runtime     = fixture.app.Runtime();
    const auto          characterId = fixture.character.CharacterId();

    const auto quantityOf = [](const bahamut::map::CharacterCore& core, std::uint32_t itemId)
    {
        const auto*   normal = FindCharacterItemPackage(core, bahamut::map::kCharacterItemPackageNormal);
        std::uint32_t total  = 0U;
        REQUIRE(normal);
        for (const auto& item : normal->items)
        {
            if (item.itemId == itemId)
            {
                total += item.quantity;
            }
        }
        return total;
    };
    const auto* session = runtime.Sessions().GetSession(characterId);
    REQUIRE((session && session->character));
    // The seeded Normal package holds two worn items before the 5 unit stack at slot 2.
    REQUIRE(quantityOf(*session->character, 10007005U) == 5U);
    REQUIRE(quantityOf(*session->character, 3920016U) == 99U);
    REQUIRE(quantityOf(*session->character, 4070001U) == 1U);

    std::vector<std::uint8_t> params;
    AppendLuaItemRef(params, characterId, 0U, 2U, bahamut::map::kCharacterItemPackageNormal);
    AppendLuaEnd(params);
    const auto packet = BuildEventStartPacket(
        characterId, characterId, bahamut::map::kStaticActorIdBase | 24226U, 0U, 0U, 0U, "commandRequest", params);
    REQUIRE(packet);
    const auto wasted = ProcessClientPacket(runtime, *packet);
    REQUIRE(wasted.Succeeded());
    CHECK(std::any_of(wasted.clientSends.begin(), wasted.clientSends.end(), [](const auto& send)
                      {
                          return HasOpcode(send, bahamut::protocol::MapServerOpcode::InventoryRemoveX01);
                      }));

    session = runtime.Sessions().GetSession(characterId);
    REQUIRE((session && session->character));
    const auto saved = bahamut::map::LoadCharacterCore(characterId);
    REQUIRE(saved.Succeeded());
    for (const bahamut::map::CharacterCore* core : std::array<const bahamut::map::CharacterCore*, 2>{ &*session->character, &*saved.character })
    {
        // The whole stack is gone; the adjacent instances are untouched.
        CHECK(quantityOf(*core, 10007005U) == 0U);
        CHECK(quantityOf(*core, 3920016U) == 99U);
        CHECK(quantityOf(*core, 4070001U) == 1U);
    }
}

TEST_CASE("Party loot two member stock loot Move and Waste save one winner", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    fixture.Kill();
    const auto firstId  = fixture.first.character.CharacterId();
    const auto secondId = fixture.second.CharacterId();
    const auto first    = PartyLootReadPartyWindow(runtime, firstId);
    const auto second   = PartyLootReadPartyWindow(runtime, secondId);
    REQUIRE(first.identity != 0U);
    CHECK(second.identity != 0U);
    REQUIRE(PartyLootReply(runtime, firstId, first, false).Succeeded());
    CHECK(PartyLootChatContains(runtime.ProcessDrainPendingSends(secondId), "lots 999 on "));
    CHECK(fixture.lotDraws == 1U);
    REQUIRE(PartyLootReply(runtime, firstId, first, false).Succeeded());
    REQUIRE(PartyLootReply(runtime, firstId, first, true).Succeeded());
    CHECK(fixture.lotDraws == 1U);
    CHECK(PartyLootSavedSkinQuantity(firstId) == 5U);
    REQUIRE(PartyLootReply(runtime, secondId, second, true).Succeeded());
    CHECK(runtime.PendingPartyLootCount() == 0U);
    CHECK(PartyLootSavedSkinQuantity(firstId) == 6U);
    CHECK(PartyLootSavedSkinQuantity(secondId) == 5U);
    CHECK(PartyLootReadPartyWindow(runtime, firstId).identity == 0U);
    REQUIRE(PartyLootReply(runtime, secondId, second, false).Succeeded());
    runtime.RetryNormalLoot();
    CHECK(fixture.lotDraws == 1U);
    CHECK(fixture.dropDraws == 1U);
    REQUIRE(runtime.ProcessSessionBegin(fixture.first.publication.begin).Succeeded());
    CHECK(PartyLootSavedSkinQuantity(firstId) == 6U);
    const auto* session = runtime.Sessions().GetSession(firstId);
    REQUIRE((session && session->character));
    const auto* normal = FindCharacterItemPackage(*session->character, bahamut::map::kCharacterItemPackageNormal);
    REQUIRE(normal);
    const auto skin = std::find_if(normal->items.begin(), normal->items.end(), [](const auto& item)
                                   {
                                       return item.itemId == 10007005U;
                                   });
    REQUIRE(skin != normal->items.end());
    CHECK(skin->quantity == 6U);
}

TEST_CASE("Party loot leader with only a trust beside it loots solo", "[map][party-loot][trust][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    const auto       firstId = fixture.first.character.CharacterId();
    // The second member is a trust: it never lots, so the party is one human.
    auto* trust = runtime.Sessions().GetSession(fixture.second.CharacterId());
    REQUIRE((trust && trust->character));
    trust->isClientless = true;
    fixture.Kill();
    CHECK(PartyLootReadPartyWindow(runtime, firstId).identity == 0U);
    CHECK(runtime.PendingPartyLootCount() == 0U);
    CHECK(fixture.lotDraws == 0U);
    CHECK(fixture.dropDraws == 1U);
    CHECK(PartyLootSavedSkinQuantity(firstId) == 6U);
    CHECK(PartyLootSavedSkinQuantity(fixture.second.CharacterId()) == 5U);
}

TEST_CASE("normal Waste refuses equipped Normal items", "[map][inventory][lua][database][map-runtime-mob]")
{
    using namespace bahamut::protocol::game::support;
    PartyLootMobFixture fixture(false);
    auto&               runtime     = fixture.app.Runtime();
    const auto          characterId = fixture.character.CharacterId();

    // The script ignores the ref's actor id, so every spelling must be refused.
    const auto waste = [&](std::uint8_t slot, std::uint32_t refActorId)
    {
        std::vector<std::uint8_t> params;
        AppendLuaItemRef(params, refActorId, 0U, slot, bahamut::map::kCharacterItemPackageNormal);
        AppendLuaEnd(params);
        const auto packet = BuildEventStartPacket(
            characterId, characterId, bahamut::map::kStaticActorIdBase | 24226U, 0U, 0U, 0U, "commandRequest", params);
        REQUIRE(packet);
        return ProcessClientPacket(runtime, *packet);
    };
    const auto normalIds = [&](const bahamut::map::CharacterCore& core)
    {
        std::vector<std::uint64_t> ids;
        const auto*                normal = FindCharacterItemPackage(core, bahamut::map::kCharacterItemPackageNormal);
        REQUIRE(normal);
        for (const auto& item : normal->items)
        {
            ids.push_back(item.serverItemId);
        }
        return ids;
    };
    const auto equippedIds = [&](const bahamut::map::CharacterCore& core)
    {
        std::vector<std::uint64_t> ids;
        for (const auto& entry : core.activeEquipment.entries)
        {
            ids.push_back(entry.serverItemId);
        }
        return ids;
    };
    const auto* session = runtime.Sessions().GetSession(characterId);
    REQUIRE((session && session->character));
    const auto itemsBefore     = normalIds(*session->character);
    const auto equipmentBefore = equippedIds(*session->character);
    const auto savedBefore     = bahamut::map::LoadCharacterCore(characterId);
    REQUIRE(savedBefore.Succeeded());
    REQUIRE(itemsBefore.size() == 3U);
    REQUIRE(equipmentBefore.size() == 2U);

    const std::uint32_t refActors[] = { characterId, 0U, characterId + 1U };
    for (const std::uint8_t slot : { std::uint8_t{ 0U }, std::uint8_t{ 1U } })
    {
        for (const std::uint32_t refActorId : refActors)
        {
            const auto refused = waste(slot, refActorId);
            CHECK(refused.Succeeded());
            CHECK_FALSE(std::any_of(refused.clientSends.begin(), refused.clientSends.end(), [](const auto& packet)
                                    {
                                        return HasOpcode(packet, bahamut::protocol::MapServerOpcode::InventoryBeginChange);
                                    }));
            session = runtime.Sessions().GetSession(characterId);
            REQUIRE((session && session->character));
            CHECK(normalIds(*session->character) == itemsBefore);
            CHECK(equippedIds(*session->character) == equipmentBefore);
            const auto saved = bahamut::map::LoadCharacterCore(characterId);
            REQUIRE(saved.Succeeded());
            CHECK(normalIds(*saved.character) == normalIds(*savedBefore.character));
            CHECK(equippedIds(*saved.character) == equippedIds(*savedBefore.character));
        }
    }

    // Control: the unequipped skin stack still wastes through the same command.
    // The stack quantity rule is separate; only the unprotected change is asserted.
    REQUIRE(waste(2U, characterId).Succeeded());
    CHECK(PartyLootSavedSkinQuantity(characterId) < 5U);
    session = runtime.Sessions().GetSession(characterId);
    REQUIRE((session && session->character));
    CHECK(equippedIds(*session->character) == equipmentBefore);
}

TEST_CASE("Party loot party inventory refusal tries the original next lotter", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture(true);
    auto&            runtime = fixture.first.app.Runtime();
    fixture.Kill();
    const auto firstId  = fixture.first.character.CharacterId();
    const auto secondId = fixture.second.CharacterId();
    const auto first    = PartyLootReadPartyWindow(runtime, firstId);
    const auto second   = PartyLootReadPartyWindow(runtime, secondId);
    REQUIRE(PartyLootReply(runtime, firstId, first, false).Succeeded());
    fixture.nextLot = 1U;
    REQUIRE(PartyLootReply(runtime, secondId, second, false).Succeeded());
    CHECK(runtime.PendingPartyLootCount() == 0U);
    CHECK(PartyLootSavedSkinQuantity(firstId) == 0U);
    CHECK(PartyLootSavedSkinQuantity(secondId) == 6U);
    CHECK(fixture.lotDraws == 2U);
    CHECK(fixture.dropDraws == 1U);
}

TEST_CASE("Party loot party save failure freezes the winner beyond the response deadline", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    fixture.Kill();
    const auto firstId  = fixture.first.character.CharacterId();
    const auto secondId = fixture.second.CharacterId();
    const auto first    = PartyLootReadPartyWindow(runtime, firstId);
    const auto second   = PartyLootReadPartyWindow(runtime, secondId);
    REQUIRE(PartyLootReply(runtime, firstId, first, false).Succeeded());
    fixture.nextLot = 1U;
    PartyLootRuntimeSaveObservation observer;
    observer.failSkin = true;
    {
        bahamut::db::testing::ScopedDatabaseInstall install(&observer);
        REQUIRE(PartyLootReply(runtime, secondId, second, false).Succeeded());
        runtime.TickPartyLoot(std::numeric_limits<std::uint64_t>::max());
    }
    CHECK(observer.skinWrites > 0U);
    CHECK(runtime.PendingPartyLootCount() == 1U);
    CHECK(PartyLootSavedSkinQuantity(firstId) == 5U);
    CHECK(PartyLootSavedSkinQuantity(secondId) == 5U);
    auto removed           = fixture.party;
    removed.memberActorIds = { secondId };
    removed.ownerActorId   = secondId;
    REQUIRE(runtime.Social().ProcessPartySync(removed).Succeeded());
    runtime.TickPartyLoot(std::numeric_limits<std::uint64_t>::max());
    CHECK(runtime.PendingPartyLootCount() == 0U);
    CHECK(PartyLootSavedSkinQuantity(firstId) == 6U);
    CHECK(PartyLootSavedSkinQuantity(secondId) == 5U);
    CHECK(fixture.lotDraws == 2U);
    CHECK(fixture.dropDraws == 1U);
}

TEST_CASE("Party loot party reply requires the echoed drop identity after slot reuse", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    fixture.Kill();
    const auto firstId  = fixture.first.character.CharacterId();
    const auto secondId = fixture.second.CharacterId();
    const auto old      = PartyLootReadPartyWindow(runtime, firstId);
    REQUIRE(PartyLootReply(runtime, firstId, old, true).Succeeded());
    REQUIRE(PartyLootReply(runtime, secondId, PartyLootReadPartyWindow(runtime, secondId), true).Succeeded());
    CHECK(runtime.PendingPartyLootCount() == 0U);
    fixture.Kill(1U);
    const auto fresh = PartyLootReadPartyWindow(runtime, firstId);
    REQUIRE(fresh.identity != old.identity);
    CHECK(fresh.slot == old.slot);
    REQUIRE(PartyLootReply(runtime, firstId, old, false).Succeeded());
    REQUIRE(PartyLootReply(runtime, firstId, fresh, false, false).Succeeded());
    REQUIRE(PartyLootReply(runtime, firstId, fresh, false, true, 24225U).Succeeded());
    CHECK(fixture.lotDraws == 0U);
    REQUIRE(PartyLootReply(runtime, firstId, fresh, false).Succeeded());
    REQUIRE(PartyLootReply(runtime, secondId, PartyLootReadPartyWindow(runtime, secondId), true).Succeeded());
    CHECK(fixture.lotDraws == 1U);
    CHECK(PartyLootSavedSkinQuantity(firstId) == 6U);
    CHECK(PartyLootSavedSkinQuantity(secondId) == 5U);
}

TEST_CASE("Party loot party removal and rejoining never restore the original lot", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    fixture.Kill();
    const auto firstId  = fixture.first.character.CharacterId();
    const auto secondId = fixture.second.CharacterId();
    const auto first    = PartyLootReadPartyWindow(runtime, firstId);
    REQUIRE(PartyLootReply(runtime, firstId, first, false).Succeeded());
    auto removed           = fixture.party;
    removed.memberActorIds = { secondId };
    removed.ownerActorId   = secondId;
    REQUIRE(runtime.Social().ProcessPartySync(removed).Succeeded());
    REQUIRE(runtime.Social().ProcessPartySync(fixture.party).Succeeded());
    REQUIRE(PartyLootReply(runtime, firstId, first, false).Succeeded());
    CHECK(fixture.lotDraws == 1U);
    CHECK(PartyLootReadPartyWindow(runtime, firstId).identity == 0U);
    fixture.nextLot = 1U;
    REQUIRE(PartyLootReply(runtime, secondId, PartyLootReadPartyWindow(runtime, secondId), false).Succeeded());
    CHECK(runtime.PendingPartyLootCount() == 0U);
    CHECK(PartyLootSavedSkinQuantity(firstId) == 5U);
    CHECK(PartyLootSavedSkinQuantity(secondId) == 6U);
}

TEST_CASE("loot-list Take moves the whole selected stack", "[map][loot][inventory][lua][database][map-runtime-mob]")
{
    using namespace bahamut::map;
    using namespace bahamut::protocol::game::support;
    constexpr std::uint32_t kSkin = 10007005U;
    // Class-path id of ItemMovePackageCommand in data/staticactor_class_paths.json.
    constexpr std::uint32_t kItemMovePackageCommand = 24223U;
    PartyLootMobFixture     fixture(false);
    auto&                   runtime     = fixture.app.Runtime();
    const auto              characterId = fixture.character.CharacterId();

    // The seeded Normal package already holds a 5 unit skin stack; a 5 unit stack waits in the loot list.
    REQUIRE(runtime.Inventory().ItemPackageAddItem(characterId, characterId, kCharacterItemPackageLoot, kSkin, 5U, 1U).Succeeded());
    REQUIRE(fixture.Quantity(kSkin, kCharacterItemPackageNormal) == 5U);
    REQUIRE(fixture.Quantity(kSkin, kCharacterItemPackageLoot) == 5U);

    std::vector<std::uint8_t> params;
    AppendLuaItemRef(params, characterId, 0U, 0U, static_cast<std::uint8_t>(kCharacterItemPackageLoot));
    AppendLuaInt32(params, kCharacterItemPackageNormal);
    AppendLuaEnd(params);
    const auto take = BuildEventStartPacket(characterId, characterId, kStaticActorIdBase | kItemMovePackageCommand, 0U, 0U, 0U, "commandRequest", params);
    REQUIRE(take);
    REQUIRE(ProcessClientPacket(runtime, *take).Succeeded());

    // The bag gains the stack once and the loot list keeps none of it, live and saved.
    CHECK(fixture.Quantity(kSkin, kCharacterItemPackageNormal) == 10U);
    CHECK(fixture.Quantity(kSkin, kCharacterItemPackageLoot) == 0U);
    const auto* session = runtime.Sessions().GetSession(characterId);
    REQUIRE((session && session->character));
    const auto* loot = FindCharacterItemPackage(*session->character, kCharacterItemPackageLoot);
    REQUIRE(loot != nullptr);
    CHECK(loot->items.empty());
}

TEST_CASE("Party loot party disband solo syncs forfeit pending lots", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    fixture.Kill();
    const auto firstId  = fixture.first.character.CharacterId();
    const auto secondId = fixture.second.CharacterId();
    const auto first    = PartyLootReadPartyWindow(runtime, firstId);
    REQUIRE(PartyLootReply(runtime, firstId, first, false).Succeeded());

    auto solo           = fixture.party;
    solo.partyGroupId   = fixture.party.partyGroupId + 1U;
    solo.memberActorIds = { firstId };
    solo.ownerActorId   = firstId;
    REQUIRE(runtime.Social().ProcessPartySync(solo).Succeeded());
    CHECK(PartyLootReadPartyWindow(runtime, firstId).identity == 0U);
    REQUIRE(PartyLootReply(runtime, firstId, first, false).Succeeded());
    CHECK(fixture.lotDraws == 1U);
    CHECK(runtime.PendingPartyLootCount() == 1U);

    solo.sessionId      = secondId;
    solo.partyGroupId   = fixture.party.partyGroupId + 2U;
    solo.memberActorIds = { secondId };
    solo.ownerActorId   = secondId;
    REQUIRE(runtime.Social().ProcessPartySync(solo).Succeeded());
    CHECK(runtime.PendingPartyLootCount() == 0U);
    CHECK(PartyLootReadPartyWindow(runtime, secondId).identity == 0U);
    CHECK(PartyLootSavedSkinQuantity(firstId) == 5U);
    CHECK(PartyLootSavedSkinQuantity(secondId) == 5U);
}

TEST_CASE("Party loot party leave with offline remainder forfeits the leaver lot", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    fixture.Kill();
    const auto firstId  = fixture.first.character.CharacterId();
    const auto secondId = fixture.second.CharacterId();
    const auto first    = PartyLootReadPartyWindow(runtime, firstId);
    REQUIRE(PartyLootReply(runtime, firstId, first, false).Succeeded());
    REQUIRE(runtime.ProcessSessionEnd({ secondId, {}, fixture.secondPublication.begin.worldRegistrationGeneration }).Succeeded());
    REQUIRE(runtime.Sessions().GetSession(secondId) == nullptr);

    auto solo           = fixture.party;
    solo.partyGroupId   = fixture.party.partyGroupId + 1U;
    solo.memberActorIds = { firstId };
    solo.ownerActorId   = firstId;
    REQUIRE(runtime.Social().ProcessPartySync(solo).Succeeded());
    CHECK(PartyLootReadPartyWindow(runtime, firstId).identity == 0U);
    REQUIRE(PartyLootReply(runtime, firstId, first, false).Succeeded());
    CHECK(fixture.lotDraws == 1U);
    runtime.TickPartyLoot(std::numeric_limits<std::uint64_t>::max());
    CHECK(runtime.PendingPartyLootCount() == 0U);
    CHECK(PartyLootSavedSkinQuantity(firstId) == 5U);
    CHECK(PartyLootSavedSkinQuantity(secondId) == 5U);
}

TEST_CASE("Party loot closed party pool restores the normal meld request projection", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    fixture.Kill();
    const auto firstId  = fixture.first.character.CharacterId();
    const auto secondId = fixture.second.CharacterId();
    REQUIRE(PartyLootReply(runtime, firstId, PartyLootReadPartyWindow(runtime, firstId), true).Succeeded());
    REQUIRE(PartyLootReply(runtime, secondId, PartyLootReadPartyWindow(runtime, secondId), true).Succeeded());
    REQUIRE(runtime.PendingPartyLootCount() == 0U);

    auto* session = runtime.Sessions().GetSession(firstId);
    REQUIRE((session && session->character));
    auto meld = std::find_if(session->character->itemPackages.begin(), session->character->itemPackages.end(), [](const auto& pack)
                             {
                                 return pack.packageId == bahamut::map::kCharacterItemPackageMeldRequest;
                             });
    REQUIRE(meld != session->character->itemPackages.end());
    meld->items          = { { 123456U, 10007005U, 2U, 1U } };
    const auto result    = PartyLootRequestPartyPackage(runtime, firstId);
    bool       foundSet  = false;
    bool       foundItem = false;
    for (const auto& send : result.clientSends)
    {
        if (send.GameOpcode() == 0x0146U)
        {
            CHECK(ReadUInt16At(send.payload, 4U) == 4U);
            CHECK(ReadUInt16At(send.payload, 6U) == bahamut::map::kCharacterItemPackageMeldRequest);
            foundSet = true;
        }
        if (send.GameOpcode() == static_cast<std::uint16_t>(bahamut::protocol::MapServerOpcode::InventoryListX01))
        {
            CHECK(ReadUInt64At(send.payload, 0U) == 123456U);
            CHECK(ReadUInt32At(send.payload, 8U) == 2U);
            foundItem = true;
        }
    }
    CHECK(foundSet);
    CHECK(foundItem);
}

TEST_CASE("Party loot closed party save retry releases every other participant slot", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    fixture.Kill();
    const auto firstId  = fixture.first.character.CharacterId();
    const auto secondId = fixture.second.CharacterId();
    const auto first    = PartyLootReadPartyWindow(runtime, firstId);
    const auto second   = PartyLootReadPartyWindow(runtime, secondId);
    REQUIRE(PartyLootReply(runtime, firstId, first, false).Succeeded());
    fixture.nextLot = 1U;
    static_cast<void>(runtime.ProcessDrainPendingSends(secondId));
    PartyLootRuntimeSaveObservation observer;
    observer.failSkin = true;
    {
        bahamut::db::testing::ScopedDatabaseInstall install(&observer);
        REQUIRE(PartyLootReply(runtime, secondId, second, false).Succeeded());
        runtime.TickPartyLoot(std::numeric_limits<std::uint64_t>::max());
        REQUIRE(runtime.PendingPartyLootCount() == 1U);
        CHECK(PartyLootReadPartyWindow(runtime, firstId).identity == first.identity);
        CHECK(PartyLootReadPartyWindow(runtime, secondId).identity == 0U);
        const auto cleared = PartyLootLastPublication(runtime.ProcessDrainPendingSends(secondId).clientSends);
        REQUIRE(cleared.found);
        CHECK(cleared.mode == 2U);
        CHECK(cleared.capacity == 10U);
        CHECK(cleared.rows.empty());

        fixture.Kill(1U);
        CHECK(runtime.PendingPartyLootCount() == 2U);
        CHECK(PartyLootReadPartyWindow(runtime, secondId).slot == second.slot);
        CHECK(PartyLootReadPartyWindow(runtime, firstId).slot != first.slot);
    }
    CHECK(observer.skinWrites > 1U);
    runtime.TickPartyLoot(std::numeric_limits<std::uint64_t>::max());
    CHECK(runtime.PendingPartyLootCount() == 0U);
    CHECK(PartyLootSavedSkinQuantity(firstId) == 6U);
    CHECK(PartyLootSavedSkinQuantity(secondId) == 5U);
    CHECK(fixture.lotDraws == 2U);
}

TEST_CASE("Party loot party disconnect and rebind preserve replies until settlement", "[map][party-loot][lua][database][map-runtime-mob]")
{
    const bool       reconnect = GENERATE(false, true);
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    fixture.Kill();
    const auto firstId  = fixture.first.character.CharacterId();
    const auto secondId = fixture.second.CharacterId();
    const auto first    = PartyLootReadPartyWindow(runtime, firstId);
    REQUIRE(PartyLootReply(runtime, firstId, first, false).Succeeded());
    REQUIRE(runtime.ProcessSessionEnd({ firstId, {}, fixture.first.publication.begin.worldRegistrationGeneration }).Succeeded());
    REQUIRE(runtime.Sessions().GetSession(firstId) == nullptr);
    CHECK(runtime.PendingPartyLootCount() == 1U);
    if (reconnect)
    {
        REQUIRE(runtime.ProcessSessionBegin(fixture.first.publication.begin).Succeeded());
        REQUIRE(runtime.Social().ProcessPartySync(fixture.party).Succeeded());
        const auto rebound = PartyLootReadPartyWindow(runtime, firstId);
        CHECK(rebound.identity != first.identity);
        REQUIRE(PartyLootReply(runtime, firstId, rebound, false).Succeeded());
        CHECK(fixture.lotDraws == 1U);
    }
    fixture.nextLot = 1U;
    REQUIRE(PartyLootReply(runtime, secondId, PartyLootReadPartyWindow(runtime, secondId), false).Succeeded());
    CHECK(runtime.PendingPartyLootCount() == 0U);
    CHECK(PartyLootSavedSkinQuantity(firstId) == (reconnect ? 6U : 5U));
    CHECK(PartyLootSavedSkinQuantity(secondId) == (reconnect ? 5U : 6U));
}

TEST_CASE("Party loot party stale registration cannot answer an unanswered drop", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    fixture.Kill();
    const auto firstId  = fixture.first.character.CharacterId();
    const auto secondId = fixture.second.CharacterId();
    const auto old      = PartyLootReadPartyWindow(runtime, firstId);
    REQUIRE(runtime.ProcessSessionBegin(fixture.first.publication.begin).Succeeded());
    REQUIRE(runtime.Social().ProcessPartySync(fixture.party).Succeeded());
    REQUIRE(PartyLootReply(runtime, firstId, old, false).Succeeded());
    CHECK(fixture.lotDraws == 0U);
    const auto fresh = PartyLootReadPartyWindow(runtime, firstId);
    REQUIRE(fresh.identity != old.identity);
    REQUIRE(PartyLootReply(runtime, firstId, old, false).Succeeded());
    CHECK(fixture.lotDraws == 0U);
    REQUIRE(PartyLootReply(runtime, firstId, fresh, false).Succeeded());
    REQUIRE(PartyLootReply(runtime, secondId, PartyLootReadPartyWindow(runtime, secondId), true).Succeeded());
    CHECK(PartyLootSavedSkinQuantity(firstId) == 6U);
}

TEST_CASE("Party loot party moving to another zone preserves its pending lot", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    fixture.Kill();
    const auto firstId  = fixture.first.character.CharacterId();
    const auto secondId = fixture.second.CharacterId();
    const auto first    = PartyLootReadPartyWindow(runtime, firstId);
    REQUIRE(PartyLootReply(runtime, firstId, first, false).Succeeded());
    auto* session = runtime.Sessions().GetSession(firstId);
    REQUIRE((session && session->character));
    session->zoneId = session->character->currentZoneId = 133U;
    session->character->position                        = { 1000.000, 0.000, 1000.000, 0.000 };
    const auto afterZone                                = PartyLootReadPartyWindow(runtime, firstId);
    CHECK(afterZone.identity == first.identity);
    REQUIRE(PartyLootReply(runtime, secondId, PartyLootReadPartyWindow(runtime, secondId), true).Succeeded());
    CHECK(PartyLootSavedSkinQuantity(firstId) == 6U);
    CHECK(PartyLootSavedSkinQuantity(secondId) == 5U);
}

TEST_CASE("Party loot party capacity failure never gives an item to a passer", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture(true);
    auto&            runtime = fixture.first.app.Runtime();
    fixture.Kill();
    const auto firstId  = fixture.first.character.CharacterId();
    const auto secondId = fixture.second.CharacterId();
    REQUIRE(PartyLootReply(runtime, firstId, PartyLootReadPartyWindow(runtime, firstId), false).Succeeded());
    REQUIRE(PartyLootReply(runtime, secondId, PartyLootReadPartyWindow(runtime, secondId), true).Succeeded());
    CHECK(runtime.PendingPartyLootCount() == 0U);
    CHECK(PartyLootSavedSkinQuantity(firstId) == 0U);
    CHECK(PartyLootSavedSkinQuantity(secondId) == 5U);
}

TEST_CASE("Party loot party uncertain save resolves without a second grant or draw", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    fixture.Kill();
    const auto firstId  = fixture.first.character.CharacterId();
    const auto secondId = fixture.second.CharacterId();
    REQUIRE(PartyLootReply(runtime, firstId, PartyLootReadPartyWindow(runtime, firstId), false).Succeeded());
    PartyLootRuntimeSaveObservation observer;
    observer.loseSkinCommit = true;
    {
        bahamut::db::testing::ScopedDatabaseInstall install(&observer);
        REQUIRE(PartyLootReply(runtime, secondId, PartyLootReadPartyWindow(runtime, secondId), true).Succeeded());
    }
    CHECK(PartyLootSavedSkinQuantity(firstId) == 6U);
    CHECK(runtime.PendingPartyLootCount() == 1U);
    const auto writes = observer.skinWrites;
    runtime.TickPartyLoot(std::numeric_limits<std::uint64_t>::max());
    runtime.TickPartyLoot(std::numeric_limits<std::uint64_t>::max());
    CHECK(runtime.PendingPartyLootCount() == 0U);
    CHECK(PartyLootSavedSkinQuantity(firstId) == 6U);
    CHECK(PartyLootSavedSkinQuantity(secondId) == 5U);
    CHECK(observer.skinWrites == writes);
    CHECK(fixture.dropDraws == 1U);
    CHECK(fixture.lotDraws == 1U);
}

TEST_CASE("Party loot party admission snapshots the calibrated range", "[map][party-loot][lua][database][map-runtime-mob]")
{
    const double     distance = GENERATE(40.000, 40.001);
    PartyLootFixture fixture;
    auto&            runtime  = fixture.first.app.Runtime();
    const auto       actor    = fixture.Kill(0U, distance);
    const auto       firstId  = fixture.first.character.CharacterId();
    const auto       secondId = fixture.second.CharacterId();
    const auto       first    = PartyLootReadPartyWindow(runtime, firstId);
    REQUIRE(first.identity != 0U);
    if (distance == 40.000)
    {
        REQUIRE(PartyLootReadPartyWindow(runtime, secondId).identity != 0U);
        REQUIRE(PartyLootReply(runtime, secondId, PartyLootReadPartyWindow(runtime, secondId), true).Succeeded());
    }
    else
    {
        auto* peer = runtime.Sessions().GetSession(secondId);
        REQUIRE((peer && peer->character));
        peer->character->position = runtime.Mobs().Get(actor)->position;
        REQUIRE(runtime.Social().ProcessPartySync(fixture.party).Succeeded());
        REQUIRE(PartyLootReply(runtime, secondId, first, false).Succeeded());
        CHECK(fixture.lotDraws == 0U);
    }
    REQUIRE(PartyLootReply(runtime, firstId, first, false).Succeeded());
    CHECK(runtime.PendingPartyLootCount() == 0U);
    CHECK(PartyLootSavedSkinQuantity(firstId) == 6U);
    CHECK(PartyLootSavedSkinQuantity(secondId) == 5U);
}

TEST_CASE("Party loot party admission reserves ten slots without reopening skipped drops", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootFixture fixture;
    auto&            runtime = fixture.first.app.Runtime();
    const auto       actor   = fixture.first.SelectedMobs().front();
    auto             loot    = std::make_shared<bahamut::map::data::mobs::LootDefinition>();
    loot->drops.assign(11U, { 10007005U, 1U, 100.0 });
    runtime.Mobs().GetOrCreate(actor).loot = loot;
    auto* peer                             = runtime.Sessions().GetSession(fixture.second.CharacterId());
    REQUIRE((peer && peer->character));
    peer->character->position = runtime.Mobs().Get(actor)->position;
    KillPartyLootThroughRealAutoAttack(fixture.first, actor);
    CHECK(fixture.dropDraws == 11U);
    CHECK(runtime.PendingPartyLootCount() == 10U);
    const auto firstId  = fixture.first.character.CharacterId();
    const auto secondId = fixture.second.CharacterId();
    REQUIRE(PartyLootReply(runtime, firstId, PartyLootReadPartyWindow(runtime, firstId), true).Succeeded());
    REQUIRE(PartyLootReply(runtime, secondId, PartyLootReadPartyWindow(runtime, secondId), true).Succeeded());
    CHECK(runtime.PendingPartyLootCount() == 9U);
    REQUIRE(runtime.Social().ProcessPartySync(fixture.party).Succeeded());
    CHECK(runtime.PendingPartyLootCount() == 9U);
    runtime.TickPartyLoot(std::numeric_limits<std::uint64_t>::max());
    CHECK(runtime.PendingPartyLootCount() == 0U);
    CHECK(PartyLootSavedSkinQuantity(firstId) == 5U);
    CHECK(PartyLootSavedSkinQuantity(secondId) == 5U);
}

TEST_CASE("Party loot party crystals include members at the level cap in either credit ordering", "[map][party-loot][lua][database][map-runtime-mob]")
{
    using namespace bahamut::map;
    const bool creditedAtCap = GENERATE(false, true);
    const bool reachesCap    = GENERATE(false, true);
    INFO("credited level = " << (creditedAtCap ? 50U : 49U) << ", eligible member reaches cap = " << reachesCap);
    PartyLootFixture fixture;
    auto&            runtime    = fixture.first.app.Runtime();
    const auto       firstId    = fixture.first.character.CharacterId();
    const auto       secondId   = fixture.second.CharacterId();
    const auto       eligibleId = creditedAtCap ? secondId : firstId;
    const auto       cappedId   = creditedAtCap ? firstId : secondId;
    auto*            eligible   = runtime.Sessions().GetSession(eligibleId);
    REQUIRE((eligible && eligible->character));
    auto& character = *eligible->character;
    REQUIRE(character.classLevels.SetLevelForClassId(character.parameters.mainSkill, 49U));
    character.parameters.mainSkillLevel = 49U;
    runtime.SetLevelGrowth(MakeTestLevelGrowth());
    REQUIRE(character.classExperience.SetExperienceForClassId(character.parameters.mainSkill, reachesCap ? 99999U : 0U));
    const auto actor = fixture.first.SelectedMobs().front();
    auto&      mob   = runtime.Mobs().GetOrCreate(actor);
    mob.level        = 50U;
    mob.loot         = std::make_shared<const data::mobs::LootDefinition>(data::mobs::LootDefinition{
        { { 10007005U, 1U, 100.0 }, { 1000004U, 7U, 100.0 }, { 1000014U, 1U, 0.0 } } });
    auto* peer       = runtime.Sessions().GetSession(secondId);
    REQUIRE((peer && peer->character));
    peer->character->position = mob.position;
    peer->zoneInComplete      = true;
    KillPartyLootThroughRealAutoAttack(fixture.first, actor);

    INFO("each admitted row is rolled once for the party, including the losing crystal row");
    REQUIRE(fixture.dropDraws == 3U);
    INFO("the level-up scenario must publish level 50 before pool admission");
    REQUIRE(character.classLevels.GetLevelForClassId(character.parameters.mainSkill) == (reachesCap ? 50U : 49U));
    for (const auto id : { eligibleId, cappedId })
    {
        INFO("loot window for actor " << id);
        std::vector<std::uint32_t> items;
        const auto                 window = PartyLootRequestPartyPackage(runtime, id);
        for (const auto& packet : window.clientSends)
        {
            for (const auto& row : PartyLootPacketRows(packet))
            {
                items.push_back(row.itemId);
            }
        }
        std::sort(items.begin(), items.end());
        INFO("both members see the normal row and the winning crystal; the level cap removes EXP, not crystals");
        REQUIRE(items == std::vector<std::uint32_t>{ 1000004U, 10007005U });
    }
}

TEST_CASE("Party loot party crystals exclude members the EXP roster excludes", "[map][party-loot][lua][database][map-runtime-mob]")
{
    using namespace bahamut::map;
    const bool knockedOut = GENERATE(false, true);
    INFO("peer excluded by " << (knockedOut ? "KO" : "level gap"));
    PartyLootFixture fixture;
    auto&            runtime  = fixture.first.app.Runtime();
    const auto       killerId = fixture.first.character.CharacterId();
    const auto       peerId   = fixture.second.CharacterId();
    runtime.SetLevelGrowth(MakeTestLevelGrowth());
    const auto setLevel = [&](std::uint32_t id, std::uint16_t level)
    {
        auto* member = runtime.Sessions().GetSession(id);
        REQUIRE((member && member->character));
        auto& character = *member->character;
        REQUIRE(character.classLevels.SetLevelForClassId(character.parameters.mainSkill, level));
        character.parameters.mainSkillLevel = static_cast<std::uint8_t>(level);
    };
    setLevel(killerId, 49U);
    // Lv38 still earns positive base EXP from a Lv50 mob, so only the roster rule removes it.
    setLevel(peerId, knockedOut ? 49U : 38U);
    const auto actor = fixture.first.SelectedMobs().front();
    auto&      mob   = runtime.Mobs().GetOrCreate(actor);
    mob.level        = 50U;
    mob.loot         = std::make_shared<const data::mobs::LootDefinition>(data::mobs::LootDefinition{
        { { 10007005U, 1U, 100.0 }, { 1000004U, 7U, 100.0 }, { 1000014U, 1U, 0.0 } } });
    auto* peer       = runtime.Sessions().GetSession(peerId);
    REQUIRE((peer && peer->character));
    peer->character->position = mob.position;
    peer->zoneInComplete      = true;
    if (knockedOut)
    {
        peer->playerState = PlayerLifeState::KO;
    }
    KillPartyLootThroughRealAutoAttack(fixture.first, actor);
    // Revive before opening the window so only kill-time eligibility decides the crystal.
    peer->playerState = PlayerLifeState::Normal;

    for (const auto id : { killerId, peerId })
    {
        INFO("loot window for actor " << id);
        std::vector<std::uint32_t> items;
        const auto                 window = PartyLootRequestPartyPackage(runtime, id);
        for (const auto& packet : window.clientSends)
        {
            for (const auto& row : PartyLootPacketRows(packet))
            {
                items.push_back(row.itemId);
            }
        }
        std::sort(items.begin(), items.end());
        INFO("both members retain the normal row and only the EXP-roster member sees the crystal");
        const std::vector<std::uint32_t> expected = id == killerId
                                                        ? std::vector<std::uint32_t>{ 1000004U, 10007005U }
                                                        : std::vector<std::uint32_t>{ 10007005U };
        REQUIRE(items == expected);
    }
}

TEST_CASE("Party loot fixed quantities and multiple captured wins survive save retry without draws", "[map][party-loot][loot][lua][database][map-runtime-mob]")
{
    using namespace bahamut::map;
    PartyLootMobFixture fixture(true, false, false, 49U);
    auto&               runtime = fixture.app.Runtime();
    const auto          actor   = fixture.SelectedMobs(true).front();
    auto&               mob     = runtime.Mobs().GetOrCreate(actor);
    mob.level                   = 50U;
    mob.loot                    = std::make_shared<const data::mobs::LootDefinition>(data::mobs::LootDefinition{
        { { 10007005U, 3U, 100.0 }, { 1000004U, 7U, 100.0 }, { 10007005U, 2U, 100.0 }, { 1000014U, 1U, 0.0 } } });
    const auto expectedDraws    = mob.loot->drops.size();
    unsigned   draws            = 0U;
    runtime.SetNormalLootDraw([&]
                              {
                                  ++draws;
                                  return 0.0;
                              });
    PartyLootRuntimeSaveObservation observer;
    observer.skinQuantity = 8U;
    observer.failSkin     = true;
    {
        bahamut::db::testing::ScopedDatabaseInstall install(&observer);
        KillPartyLootThroughRealAutoAttack(fixture, actor);
    }
    REQUIRE(observer.skinWrites > 0U);
    CHECK(draws == expectedDraws);
    REQUIRE(runtime.PendingNormalLootCount() == 1U);
    CHECK(fixture.Quantity() == 5U);
    CHECK(fixture.Quantity(1000004U, kCharacterItemPackageCurrencyCrystals) == 0U);
    // Neither replacement definitions nor player eligibility changes can change a captured award.
    runtime.Mobs().GetOrCreate(actor).loot.reset();
    runtime.Sessions().GetSession(fixture.character.CharacterId())->character->classLevels.arc = 1U;
    runtime.SetNormalLootDraw([&]
                              {
                                  ++draws;
                                  return 99.0;
                              });
    runtime.RetryNormalLoot();
    CHECK(draws == expectedDraws);
    CHECK(fixture.Quantity() == 10U);
    CHECK(fixture.Quantity(1000004U, kCharacterItemPackageCurrencyCrystals) == 7U);
    CHECK(fixture.Quantity(1000014U, kCharacterItemPackageCurrencyCrystals) == 0U);
    CHECK(runtime.PendingNormalLootCount() == 0U);
    runtime.RetryNormalLoot();
    CHECK(draws == expectedDraws);
    CHECK(fixture.Quantity() == 10U);
}

TEST_CASE("Party loot failed grant holds real admission and retries the same captured death draw", "[map][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootMobFixture fixture;
    auto&               runtime                          = fixture.app.Runtime();
    const auto          selected                         = fixture.SelectedMobs();
    const auto          actor                            = selected.front();
    runtime.Mobs().GetOrCreate(actor).noExperience       = true;
    runtime.Mobs().GetOrCreate(selected[1]).noExperience = true;
    unsigned draws                                       = 0U;
    runtime.SetNormalLootDraw([&]
                              {
                                  ++draws;
                                  return 0.0;
                              });
    const auto                      oldMap = runtime.Sessions().GetSession(fixture.character.CharacterId())->registrationGeneration;
    PartyLootRuntimeSaveObservation observer;
    observer.failSkin = true;
    {
        bahamut::db::testing::ScopedDatabaseInstall install(&observer);
        KillPartyLootThroughRealAutoAttack(fixture, actor);
        CHECK(runtime.PendingNormalLootCount() == 1U);
        CHECK(runtime.Sessions().GetSession(fixture.character.CharacterId())->normalLootInventoryUnknown);
        const auto refused = runtime.ProcessSessionBegin(fixture.publication.begin);
        CHECK_FALSE(refused.Succeeded());
        CHECK(runtime.Sessions().GetSession(fixture.character.CharacterId())->registrationGeneration == oldMap);
        const auto failedWrites = observer.skinWrites;
        REQUIRE(failedWrites > 0U);
        observer.failSkin = false;
        KillPartyLootThroughRealAutoAttack(fixture, selected[1]);
        CHECK(draws == 2U);
        CHECK(runtime.PendingNormalLootCount() == 2U);
        CHECK(observer.skinWrites == failedWrites);
        CHECK(fixture.Quantity() == 5U);
    }
    CHECK(fixture.Quantity() == 5U);
    runtime.RetryNormalLoot();
    CHECK(draws == 2U);
    CHECK(fixture.Quantity() == 7U);
    CHECK(runtime.PendingNormalLootCount() == 0U);
    CHECK_FALSE(runtime.Sessions().GetSession(fixture.character.CharacterId())->normalLootInventoryUnknown);
    REQUIRE(runtime.ProcessSessionBegin(fixture.publication.begin).Succeeded());
}

static void CheckIssuanceAppliedThroughLoot(bool fullBag)
{
    PartyLootMobFixture fixture(true, true, fullBag);
    auto&               runtime                               = fixture.app.Runtime();
    const auto          selected                              = fixture.SelectedMobs();
    runtime.Mobs().GetOrCreate(selected.front()).noExperience = true;
    runtime.SetNormalLootDraw([]
                              {
                                  return 0.0;
                              });
    const std::uint32_t characterId = fixture.character.CharacterId();
    auto*               session     = runtime.Sessions().GetSession(characterId);
    REQUIRE((session && session->character));
    const std::uint32_t sessionId = session->sessionId;

    PartyLootRuntimeSaveObservation observer;
    {
        bahamut::db::testing::ScopedDatabaseInstall install(&observer);
        // The issuance saves but its reply is lost.
        observer.loseNextCommit = true;
        const auto issued       = runtime.IssueChocobo(
            sessionId, characterId, bahamut::map::kStormChocoboIssuanceItemId, 1U, "Boko");
        REQUIRE(issued.error == bahamut::map::ChocoboIssuanceError::Unknown);
        session = runtime.Sessions().GetSession(characterId);
        REQUIRE((session && session->character));
        CHECK(session->airshipInventoryStatus == bahamut::map::AirshipInventoryStatus::CacheResyncRequired);
        CHECK_FALSE(session->character->chocobo.hasChocobo);

        // The won drop recovers the held inventory before the issuance tick
        // runs, and a refused drop settles without a retry.
        KillPartyLootThroughRealAutoAttack(fixture, selected.front());
        CHECK(runtime.PendingNormalLootCount() == 0U);
    }
    session = runtime.Sessions().GetSession(characterId);
    REQUIRE((session && session->character));
    CHECK(session->airshipInventoryStatus == bahamut::map::AirshipInventoryStatus::Current);
    CHECK(session->character->chocobo.hasChocobo);
    CHECK(session->character->chocobo.chocoboName == "Boko");
    CHECK(session->character->chocobo.chocoboAppearance.value_or(0U) == 1U);

    const auto published = runtime.DrainPendingSessionSends(sessionId);
    const auto count     = [&published](bahamut::protocol::MapServerOpcode opcode)
    {
        return std::count_if(published.begin(), published.end(), [opcode](const bahamut::protocol::SubPacket& packet)
                             {
                                 return packet.GameOpcode() == static_cast<std::uint16_t>(opcode);
                             });
    };
    CHECK(count(bahamut::protocol::MapServerOpcode::SetHasChocobo) == 1);
    CHECK(count(bahamut::protocol::MapServerOpcode::SetChocoboName) == 1);
    // The recovered key items (issuance gone, whistle added) are published whole.
    // A granted drop adds its own change pair after the recovered one.
    CHECK(count(bahamut::protocol::MapServerOpcode::InventoryBeginChange) == (fullBag ? 1 : 2));
    CHECK(count(bahamut::protocol::MapServerOpcode::InventoryEndChange) == (fullBag ? 1 : 2));
    CHECK(std::any_of(session->character->itemPackages.begin(), session->character->itemPackages.end(), [](const auto& package)
                      {
                          return package.packageId == bahamut::map::kCharacterItemPackageKeyItems &&
                                 std::any_of(package.items.begin(), package.items.end(), [](const auto& item)
                                             {
                                                 return item.itemId == bahamut::map::kChocoboWhistleItemId;
                                             });
                      }));

    // The issuance tick finds nothing left to apply or publish.
    runtime.TickInventoryReload();
    CHECK(runtime.DrainPendingSessionSends(sessionId).empty());
    CHECK(runtime.IssueChocobo(sessionId, characterId, bahamut::map::kStormChocoboIssuanceItemId, 1U, "Boko").error ==
          bahamut::map::ChocoboIssuanceError::AlreadyOwned);
    CHECK(fixture.Quantity() == (fullBag ? 0U : 6U));
}

TEST_CASE("an unknown chocobo issuance is applied by the normal loot reload route", "[map][party-loot][chocobo][lua][database][map-runtime-mob]")
{
    CheckIssuanceAppliedThroughLoot(false);
}

TEST_CASE("a full bag refusing the drop still publishes the recovered issuance once", "[map][party-loot][chocobo][lua][database][map-runtime-mob]")
{
    CheckIssuanceAppliedThroughLoot(true);
}

TEST_CASE("Party loot save reply loss survives corpse removal and final SessionEnd without another grant", "[map][party-loot][lua][database][map-runtime-mob]")
{
    using namespace bahamut::map;
    PartyLootMobFixture fixture;
    auto&               runtime = fixture.app.Runtime();
    const auto          actor   = fixture.SelectedMobs().front();
    auto*               mob     = runtime.Mobs().Get(actor);
    REQUIRE(mob != nullptr);
    runtime.Mobs().GetOrCreate(actor).noExperience = true;
    const auto generation                          = mob->registrationGeneration;
    const auto marker                              = runtime.NormalLootReceiptName(actor, generation);
    unsigned   draws                               = 0U;
    runtime.SetNormalLootDraw([&]
                              {
                                  ++draws;
                                  return 0.0;
                              });
    PartyLootRuntimeSaveObservation observer;
    observer.loseSkinCommit = true;
    {
        bahamut::db::testing::ScopedDatabaseInstall install(&observer);
        KillPartyLootThroughRealAutoAttack(fixture, actor);
    }
    REQUIRE(fixture.Quantity() == 6U);
    CHECK(runtime.PendingNormalLootCount() == 1U);
    runtime.Mobs().Remove(actor);
    bahamut::ipc::SessionEnd end;
    end.sessionId                   = fixture.character.CharacterId();
    end.worldRegistrationGeneration = fixture.publication.begin.worldRegistrationGeneration;
    REQUIRE(runtime.ProcessSessionEnd(end).Succeeded());
    REQUIRE(runtime.Sessions().GetSession(end.sessionId) == nullptr);
    auto saved = LoadCharacterCore(end.sessionId);
    REQUIRE(saved.Succeeded());
    const auto& items = saved.character->itemPackages.front().items;
    const auto  skin  = std::find_if(items.begin(), items.end(), [](const auto& item)
                                     {
                                       return item.itemId == 10007005U;
                                     });
    REQUIRE(skin != items.end());
    ItemChange consume;
    consume.kind             = ItemChangeKind::UpdateItemQuantity;
    consume.packageId        = kCharacterItemPackageNormal;
    consume.item             = *skin;
    consume.item.quantity    = 5U;
    consume.expectedQuantity = 6U;
    REQUIRE(bahamut::test::SaveItemChange(end.sessionId, consume).Succeeded());
    const auto alias = std::string("\xc3\xb2l:") + marker.substr(3);
    CHECK(ApplyGenericCharacterVar(end.sessionId, alias, GenericVarOperation::Set, 0).resultCode == GenericVarResultCode::Reserved);
    REQUIRE(ApplyGenericCharacterVar(end.sessionId, "", GenericVarOperation::ClearPrefix).Succeeded());
    runtime.RetryNormalLoot();
    CHECK(draws == 1U);
    CHECK(fixture.Quantity() == 5U);
    CHECK(runtime.PendingNormalLootCount() == 0U);
    CHECK_FALSE(runtime.HasPendingSessionSends(end.sessionId));
    REQUIRE(runtime.ProcessSessionBegin(fixture.publication.begin).Succeeded());
    CHECK(fixture.Quantity() == 5U);
}

TEST_CASE("Bee93 preserves zero TP cost cast and recast", "[map][mob][Bee93][map-runtime-mob]")
{
    using namespace bahamut::map;
    auto seed                      = MakeCharacter(152U);
    seed.parameters.mainSkillLevel = seed.classLevels.thm = 47U;
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(seed, { 152U });
    auto& [character, zones, lua, runtime] = primed;
    auto* player                           = runtime.Sessions().GetSession(0x100);
    REQUIRE(player != nullptr);
    REQUIRE(player->character);
    player->character->parameters.hp = player->character->parameters.hpMax = 1000;
    player->character->position                                            = { 0, 0, 0, 0 };
    auto       skillRows                                                   = LoadMobSkillsList();
    const auto selected                                                    = std::find_if(skillRows.begin(), skillRows.end(), [](const MobSkill& row)
                                                                                          {
                                           return row.id == 23001U;
                                                                                          });
    REQUIRE(selected != skillRows.end());
    CHECK(selected->battle.tpCost == 0U);
    CHECK(selected->battle.mpCost == 0U);
    CHECK(selected->battle.castTimeMs == 3000U);
    CHECK(selected->battle.recastSeconds == 10U);
    CHECK(selected->battle.range == 8U);
    REQUIRE(runtime.BattleCommands().Register(23001U, selected->battle));
    MobSkillListCatalog lists;
    lists.Add(93U, 23001U);
    runtime.SetMobSkillLists(std::move(lists));
    constexpr std::uint32_t actor = 0x400B0093;
    auto&                   mob   = runtime.Mobs().GetOrCreate(actor);
    mob.actorId                   = actor;
    mob.classId                   = 2105313U;
    mob.poolId                    = 101119U;
    mob.battleNpcId               = 152457U;
    mob.currentJob                = 2U;
    mob.level                     = 47U;
    mob.zoneId                    = player->character->currentZoneId;
    mob.hp = mob.hpMax = 500;
    mob.position = mob.homePosition = { 2, 0, 0, 0 };
    mob.isHostile                   = true;
    mob.skillListId                 = 93;
    mob.combatDecisionDraw          = []
    {
        return 0.0;
    };
    mob.combatDelayMs  = 100000U;
    mob.currentAIState = MobAIState::Engaged;
    mob.enmity.AddEnmity(player->character->id, 100.0);
    mob.activeBattleCommand.MarkAttacked(1000);
    SECTION("a caster excluded from skills consumes no TP clock or draw")
    {
        // A fixed spell keeps it a caster with something to cast.
        mob.isCaster           = true;
        mob.spellId            = 27313U;
        mob.tp                 = 1000U;
        mob.nextCastMs         = 100000U;
        std::size_t draws      = 0U;
        mob.combatDecisionDraw = [&]
        {
            ++draws;
            return 0.0;
        };
        REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
        CHECK_FALSE(mob.activeSkillRequest);
        CHECK(mob.nextSkillMillis == 0U);
        CHECK(draws == 0U);
    }
    SECTION("a selection draw at the upper endpoint stays inside the skill list")
    {
        mob.tp                 = 1000U;
        std::size_t draws      = 0U;
        mob.combatDecisionDraw = [&]
        {
            return draws++ == 0U ? 0.0 : 1.0;
        };
        REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
        REQUIRE(mob.activeSkillRequest);
        CHECK(mob.activeSkillRequest->commandId == 23001U);
        CHECK(draws == 2U);
    }
    SECTION("TP threshold and the one second 35 percent check")
    {
        double      roll       = 0.35;
        std::size_t draws      = 0U;
        mob.combatDecisionDraw = [&]
        {
            ++draws;
            return roll;
        };
        mob.tp = 999U;
        REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
        CHECK_FALSE(mob.activeSkillRequest);
        CHECK(draws == 0U);
        CHECK(mob.nextSkillMillis == 2000U);
        mob.tp = 1000U;
        REQUIRE(runtime.TickMobAt(actor, 1999U).Succeeded());
        CHECK(draws == 0U);
        REQUIRE(runtime.TickMobAt(actor, 2000U).Succeeded());
        CHECK_FALSE(mob.activeSkillRequest);
        CHECK(draws == 1U);
        CHECK(mob.nextSkillMillis == 3000U);
        roll = 0.349999;
        REQUIRE(runtime.TickMobAt(actor, 2999U).Succeeded());
        CHECK(draws == 1U);
        REQUIRE(runtime.TickMobAt(actor, 3000U).Succeeded());
        CHECK(mob.activeSkillRequest.has_value());
        CHECK(draws == 3U);
        CHECK(mob.nextSkillMillis == 4000U);
    }
    SECTION("zero catalog TP cost and independent recast")
    {
        mob.tp = 1000U;
        REQUIRE(runtime.TickMobAt(actor, 1000).Succeeded());
        REQUIRE(mob.activeSkillRequest);
        CHECK(mob.activeSkillRequest->commandId == 23001U);
        CHECK(mob.activeSkillRequest->nominalTpQuote == 0U);
        CHECK(mob.activeSkillRequest->validMobPoolId == 101119U);
        CHECK(mob.skillResolveMillis == 4000U);
        REQUIRE(runtime.TickMobAt(actor, 3999).Succeeded());
        CHECK(lua.requests.empty());
        REQUIRE(runtime.TickMobAt(actor, 4000).Succeeded());
        REQUIRE(lua.requests.size() == 1U);
        CHECK(lua.requests.front().commandId == 23001U);
        CHECK(player->character->parameters.hp == 993U);
        CHECK(mob.tp == 1000U);
        CHECK_FALSE(mob.activeSkillRequest);
        CHECK(mob.skillReadyAt.at(23001U) == 14000U);
        CHECK(mob.nextSkillMillis == 2000U);
        REQUIRE(runtime.TickMobAt(actor, 14000).Succeeded());
        CHECK(mob.activeSkillRequest.has_value());
    }
}

TEST_CASE("Queued catalog debit rechecks owner and target", "[map][mob][Bee93][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter(152U), { 152U });
    auto& [character, zones, lua, runtime] = primed;
    auto* player                           = runtime.Sessions().GetSession(0x100);
    REQUIRE(player != nullptr);
    REQUIRE(player->character);
    player->character->parameters.hp = player->character->parameters.hpMax = 1000;
    player->character->position                                            = { 0, 0, 0, 0 };
    BattleCommandSpec spec;
    spec.commandType = BattleCommandType::WeaponSkill;
    spec.scriptName  = "actions/mobskills/default";
    spec.tpCost      = 500U;
    spec.mpCost      = 10U;
    spec.castTimeMs  = 1000U;
    spec.range       = 8U;
    spec.rangeHeight = 10U;
    REQUIRE(runtime.BattleCommands().Register(23001U, spec));
    MobSkillListCatalog lists;
    lists.Add(93U, 23001U);
    runtime.SetMobSkillLists(std::move(lists));
    constexpr std::uint32_t actor = 0x400B0093;
    auto&                   mob   = runtime.Mobs().GetOrCreate(actor);
    mob.actorId                   = actor;
    mob.classId                   = 2105313U;
    mob.poolId                    = 101119U;
    mob.battleNpcId               = 152457U;
    mob.currentJob                = 2U;
    mob.level                     = 47U;
    mob.zoneId                    = player->character->currentZoneId;
    mob.hp = mob.hpMax = 500U;
    mob.mp = mob.mpMax = 100U;
    mob.tp             = 1000U;
    mob.position = mob.homePosition = { 2, 0, 0, 0 };
    mob.isHostile                   = true;
    mob.skillListId                 = 93;
    mob.combatDecisionDraw          = []
    {
        return 0.0;
    };
    mob.combatDelayMs  = 100000U;
    mob.currentAIState = MobAIState::Engaged;
    mob.enmity.AddEnmity(player->character->id, 100.0);
    mob.activeBattleCommand.MarkAttacked(1000);
    REQUIRE(runtime.TickMobAt(actor, 1000).Succeeded());
    REQUIRE(mob.activeSkillRequest);
    SECTION("one accepted execution debits once")
    {
        REQUIRE(runtime.TickMobAt(actor, 2000).Succeeded());
        REQUIRE(lua.requests.size() == 1U);
        CHECK(mob.tp == 500U);
        CHECK(mob.mp == 90U);
        CHECK_FALSE(mob.activeSkillRequest);
    }
    SECTION("pool changes refuse before debit")
    {
        ++mob.poolId;
        REQUIRE(runtime.TickMobAt(actor, 2000).Succeeded());
        CHECK(lua.requests.empty());
        CHECK(mob.tp == 1000U);
        CHECK(mob.mp == 100U);
    }
    SECTION("actual job changes refuse before debit")
    {
        mob.currentJob = 3U;
        REQUIRE(runtime.TickMobAt(actor, 2000).Succeeded());
        CHECK(lua.requests.empty());
        CHECK(mob.tp == 1000U);
    }
    SECTION("departed target refuses before debit")
    {
        ++player->character->currentZoneId;
        ++player->zoneId;
        REQUIRE(runtime.TickMobAt(actor, 2000).Succeeded());
        CHECK(lua.requests.empty());
        CHECK(mob.tp == 1000U);
    }
    SECTION("target range is rechecked at resolution")
    {
        player->character->position.x = 11.0;
        REQUIRE(runtime.TickMobAt(actor, 2000).Succeeded());
        CHECK(lua.requests.empty());
        CHECK(mob.tp == 1000U);
    }
    SECTION("resources are rechecked at resolution")
    {
        mob.tp = 499U;
        REQUIRE(runtime.TickMobAt(actor, 2000).Succeeded());
        CHECK(lua.requests.empty());
        CHECK(mob.tp == 499U);
        CHECK(mob.mp == 100U);
    }
}

TEST_CASE("Stun preserves cleanup while preventing mob and client movement", "[map][mob][PGL86][effects][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
    auto& [character, zones, lua, runtime] = primed;
    auto* player                           = runtime.Sessions().GetSession(0x100);
    REQUIRE(player);
    REQUIRE(player->character);
    const auto position  = player->character->position;
    const auto timestamp = player->positionUpdateTimestamp;
    const auto moveState = player->moveState;
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223015U, 0U, 0U, 10U, 0U).Succeeded());
    const auto packet = BuildPositionUpdatePacket(player->sessionId, 8.0F, 9.0F, 10.0F, 1.5F, 3U);
    REQUIRE(packet);
    CHECK(runtime.Sessions().ApplyPositionUpdate(*packet).Succeeded());
    CHECK(player->character->position.x == position.x);
    CHECK(player->character->position.y == position.y);
    CHECK(player->character->position.z == position.z);
    CHECK(player->character->position.rotation == position.rotation);
    CHECK(player->positionUpdateTimestamp == timestamp);
    CHECK(player->moveState == moveState);
    REQUIRE(runtime.RemoveActorStatusEffect(player->sessionId, player->ActorId(), 223015U).Succeeded());
    CHECK(runtime.Sessions().ApplyPositionUpdate(*packet).Succeeded());
    CHECK(player->character->position.x == 8.0);
    CHECK(player->character->position.rotation == 1.5);

    constexpr std::uint32_t actor = 0x400B0086U;
    auto&                   mob   = runtime.Mobs().GetOrCreate(actor);
    mob.actorId                   = actor;
    mob.zoneId                    = player->character->currentZoneId;
    mob.hp = mob.hpMax = 500U;
    mob.position = mob.homePosition = { 9.0, 9.0, 10.0, 0.0 };
    mob.isHostile                   = true;
    mob.currentAIState              = MobAIState::Engaged;
    mob.enmity.AddEnmity(player->ActorId(), 100.0);
    BattleCommandRequest request;
    request.sourceActorId  = actor;
    request.targetActorId  = player->ActorId();
    request.commandType    = BattleCommandType::WeaponSkill;
    request.commandId      = 27114U;
    mob.activeSkillRequest = request;
    mob.skillResolveMillis = 1001U;
    mob.casting            = true;
    mob.castStartMs        = 1000U;
    REQUIRE(mob.statusEffects.Add(StatusEffect::FromCharacterRow({ 223015U, 10U, 0U, 0U, 0U, 0U }, 1000U)) == AddResult::Applied);
    SECTION("Stun stops casting, queued skill, facing and movement")
    {
        REQUIRE(runtime.TickMobAt(actor, 1001U).Succeeded());
        CHECK_FALSE(mob.activeSkillRequest);
        CHECK_FALSE(mob.casting);
        CHECK(lua.requests.empty());
        CHECK(mob.position.x == 9.0);
        CHECK(mob.position.y == 9.0);
        CHECK(mob.position.z == 10.0);
        CHECK(mob.position.rotation == 0.0);
        REQUIRE(runtime.TickMobAt(actor, 11000U).Succeeded());
        CHECK_FALSE(mob.statusEffects.HasActiveStatus(223015U, 11000U));
    }
    SECTION("native unattackable cleanup keeps precedence")
    {
        mob.isAttackable = false;
        REQUIRE(runtime.TickMobAt(actor, 1001U).Succeeded());
        CHECK(mob.enmity.Size() == 0U);
        CHECK(mob.currentAIState == MobAIState::Idle);
        CHECK_FALSE(mob.activeSkillRequest);
        CHECK_FALSE(mob.casting);
    }
}

TEST_CASE("MRD Overpower consumes the native cone and one catalog debit", "[map][mob][MRD90][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter(129U), { 129U });
    auto& [character, zones, lua, runtime] = primed;
    auto* player                           = runtime.Sessions().GetSession(0x100U);
    REQUIRE(player != nullptr);
    REQUIRE(player->character);
    player->character->parameters.hp = player->character->parameters.hpMax = 1000U;
    player->character->position                                            = { 0.0, 0.0, 3.0, 0.0 };
    for (const auto& row : LoadWeaponSkillsList())
    {
        REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
    }
    MobSkillListCatalog lists;
    for (const auto id : { 27190U, 27191U, 27193U, 27194U, 27196U, 27198U, 27199U })
    {
        lists.Add(90U, id);
    }
    runtime.SetMobSkillLists(std::move(lists));
    constexpr std::uint32_t actor  = 0x400B0090U;
    auto&                   caster = runtime.Mobs().GetOrCreate(actor);
    caster.actorId                 = actor;
    caster.poolId                  = 101066U;
    caster.battleNpcId             = 129241U;
    caster.classId                 = 2180217U;
    caster.currentJob              = 4U;
    caster.level                   = 43U;
    caster.zoneId                  = 129U;
    caster.skillListId             = 90U;
    std::size_t draws              = 0U;
    caster.combatDecisionDraw      = [&]
    {
        return ++draws == 1U ? 0.0 : 0.999999;
    };
    caster.position = caster.homePosition = { 0.0, 0.0, 0.0, 0.0 };
    caster.hp = caster.hpMax = 1000U;
    caster.tp                = 1000U;
    caster.isHostile         = true;
    caster.currentAIState    = MobAIState::Engaged;
    caster.combatDelayMs     = 100000U;
    caster.enmity.AddEnmity(player->ActorId(), 100.0);
    caster.activeBattleCommand.MarkAttacked(1000U);
    const auto addTarget = [&](std::uint32_t id, CharacterPosition position)
    {
        auto& target   = runtime.Mobs().GetOrCreate(id);
        target.actorId = id;
        target.zoneId  = 129U;
        target.hp = target.hpMax = 1000U;
        target.isHostile         = false;
        target.position = target.homePosition = position;
        // Centres pin the cone's edges.
        target.bodyRadius = 0.0;
    };
    addTarget(0x400C0091U, { 1.0, 0.0, 3.0, 0.0 });
    addTarget(0x400C0092U, { 0.0, 5.0, 3.0, 0.0 });
    addTarget(0x400C0093U, { 4.0, 0.0, 3.0, 0.0 });
    addTarget(0x400C0094U, { 0.0, 5.01, 3.0, 0.0 });
    addTarget(0x400C0095U, { 0.0, 0.0, 6.0, 0.0 });
    addTarget(0x400C0096U, { 0.0, 0.0, -1.0, 0.0 });
    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
    REQUIRE(caster.activeSkillRequest);
    CHECK(caster.activeSkillRequest->commandId == 27199U);
    CHECK(draws == 2U);
    CHECK(caster.tp == 1000U);
    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
    CHECK(caster.tp == 750U);
    REQUIRE(lua.requests.size() == 3U);
    std::vector<std::uint32_t> targets;
    for (const auto& request : lua.requests)
    {
        targets.push_back(request.targetActorId);
    }
    std::sort(targets.begin(), targets.end());
    CHECK((targets == std::vector<std::uint32_t>{ 0x100U, 0x400C0091U, 0x400C0092U }));
    CHECK(caster.nextSkillMillis == 2000U);
    CHECK(caster.skillReadyAt.at(27199U) == 6000U);
    CHECK_FALSE(caster.activeSkillRequest);
    REQUIRE(runtime.TickMobAt(actor, 1001U).Succeeded());
    CHECK(lua.requests.size() == 3U);
}

TEST_CASE("MRD Heavy derives speed once and restores native profiles", "[map][mob][MRD90][effects][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;
    auto*                     player  = runtime.Sessions().GetSession(0x100U);
    REQUIRE(player != nullptr);
    REQUIRE(player->character);
    player->character->statusEffects.clear();
    player->statusEffects.RemoveAll();
    REQUIRE(runtime.Movement().SetActorSpeed(0x100U, 0x100U, 0.0F, 2.0F, 5.0F, 5.0F).Succeeded());
    REQUIRE(runtime.Movement().SetPlayerSpeedMultiplier(0x100U, 0x100U, 2.0F).Succeeded());
    const auto speedFrom = [](const EventRuntimeResult& result)
    {
        const auto found = std::find_if(result.clientSends.begin(), result.clientSends.end(), [](const auto& packet)
                                        {
                                            return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorSpeed);
                                        });
        REQUIRE(found != result.clientSends.end());
        return ReadFloat32At(found->payload, 0x10).value();
    };
    const auto gain = runtime.AddActorStatusEffect(0x100U, 0x100U, 228021U, 0U, 0U, 30U, 0U);
    REQUIRE(gain.Succeeded());
    CHECK(speedFrom(gain) == 8.0F);
    const auto replace = runtime.AddActorStatusEffect(0x100U, 0x100U, 228021U, 0U, 0U, 30U, 0U);
    REQUIRE(replace.Succeeded());
    CHECK(speedFrom(replace) == 8.0F);
    CHECK(player->speedMultiplier == 2.0F);
    CHECK(player->speedProfile.run == 5.0F);
    const auto remove = runtime.RemoveActorStatusEffect(0x100U, 0x100U, 228021U);
    REQUIRE(remove.Succeeded());
    CHECK(speedFrom(remove) == 10.0F);
    REQUIRE(runtime.AddActorStatusEffect(0x100U, 0x100U, 228021U, 0U, 0U, 30U, 0U).Succeeded());
    auto* effect = player->statusEffects.Get(ToEffectId(28021U));
    REQUIRE(effect != nullptr);
    const auto expires = effect->appliedAt + effect->durationMs;
    REQUIRE(runtime.TickStatusEffectsAt(0x100U, expires).Succeeded());
    CHECK(StatusPlayerSpeedMultiplier(*player->character, player->speedMultiplier) == 2.0F);
    REQUIRE(runtime.Movement().SetPlayerMovementSpeed(0x100U, 0x100U, 30.0F).Succeeded());
    const auto absolute = runtime.AddActorStatusEffect(0x100U, 0x100U, 228021U, 0U, 0U, 30U, 0U);
    REQUIRE(absolute.Succeeded());
    CHECK(speedFrom(absolute) == 3.0F);
    CHECK(player->speedProfile.absoluteSpeed == 3.0F);

    StatusEffectContainer holder;
    CHECK(holder.AdjustControlDuration(228021U, 30U, 1000U) == 30U);
    CHECK(holder.AdjustControlDuration(228021U, 30U, 2000U) == 15U);
    holder.RemoveAll();
    CHECK(holder.AdjustControlDuration(228021U, 30U, 3000U) == 7U);
    CHECK(holder.AdjustControlDuration(228021U, 30U, 4000U) == 0U);
    CHECK(holder.AdjustControlDuration(228021U, 30U, 181000U) == 30U);
    CHECK(holder.AdjustControlDuration(223013U, 8U, 1000U) == 8U);
    CHECK(holder.AdjustControlDuration(223013U, 8U, 2000U) == 4U);
    CHECK(holder.AdjustControlDuration(223013U, 8U, 3000U) == 2U);
    CHECK(holder.AdjustControlDuration(223013U, 8U, 4000U) == 0U);
    CHECK(holder.AdjustControlDuration(223013U, 8U, 181000U) == 0U);
    CHECK(holder.AdjustControlDuration(223013U, 8U, 301000U) == 8U);
    MobState mob;
    mob.movementSpeed = 4.0;
    REQUIRE(mob.statusEffects.Add(StatusEffect::FromCharacterRow({ 228021U, 30U, 0U, 0U, 0U, 0U }, 1000U)) == AddResult::Applied);
    CHECK(mob.movementSpeed * HeavyMobMovementMultiplier(mob, 1001U) == 3.2);
    CHECK(mob.movementSpeed * HeavyMobMovementMultiplier(mob, 31000U) == 4.0);
    CHECK(mob.movementSpeed == 4.0);
}

TEST_CASE("Fists of Wind scales player speed and stacks with Heavy", "[map][mob][effects][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;
    auto*                     player  = runtime.Sessions().GetSession(0x100U);
    REQUIRE(player != nullptr);
    REQUIRE(player->character);
    player->character->statusEffects.clear();
    player->statusEffects.RemoveAll();
    REQUIRE(runtime.Movement().SetActorSpeed(0x100U, 0x100U, 0.0F, 2.0F, 5.0F, 5.0F).Succeeded());
    constexpr auto kWind     = static_cast<std::uint32_t>(bahamut::StatusEffect::FistsOfWind);
    constexpr auto kHeavy    = static_cast<std::uint32_t>(bahamut::StatusEffect::Heavy);
    const auto     speedFrom = [](const EventRuntimeResult& result)
    {
        const auto found = std::find_if(result.clientSends.begin(), result.clientSends.end(), [](const auto& packet)
                                        {
                                            return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorSpeed);
                                        });
        REQUIRE(found != result.clientSends.end());
        return ReadFloat32At(found->payload, 0x10).value();
    };
    // Mirrors the double-precision projection of the 5.0 run band.
    const auto runAt = [](float multiplier)
    {
        return static_cast<float>(5.0 * static_cast<double>(multiplier));
    };
    const auto wind = runtime.AddActorStatusEffect(0x100U, 0x100U, kWind, 0U, 0U, 30U, 0U);
    REQUIRE(wind.Succeeded());
    CHECK(speedFrom(wind) == runAt(1.1F));
    const auto heavy = runtime.AddActorStatusEffect(0x100U, 0x100U, kHeavy, 0U, 0U, 30U, 0U);
    REQUIRE(heavy.Succeeded());
    CHECK(speedFrom(heavy) == runAt(0.8F * 1.1F));
    const auto calm = runtime.RemoveActorStatusEffect(0x100U, 0x100U, kWind);
    REQUIRE(calm.Succeeded());
    CHECK(speedFrom(calm) == runAt(0.8F));
    CHECK(player->speedMultiplier == 1.0F);
    CHECK(player->speedProfile.run == 5.0F);
}

TEST_CASE("Quick Swiftsong and Enduring March scale player speed", "[map][mob][effects][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;
    auto*                     player  = runtime.Sessions().GetSession(0x100U);
    REQUIRE(player != nullptr);
    REQUIRE(player->character);
    player->character->statusEffects.clear();
    player->statusEffects.RemoveAll();
    REQUIRE(runtime.Movement().SetActorSpeed(0x100U, 0x100U, 0.0F, 2.0F, 5.0F, 5.0F).Succeeded());
    const auto speedFrom = [](const EventRuntimeResult& result)
    {
        const auto found = std::find_if(result.clientSends.begin(), result.clientSends.end(), [](const auto& packet)
                                        {
                                            return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorSpeed);
                                        });
        REQUIRE(found != result.clientSends.end());
        return ReadFloat32At(found->payload, 0x10).value();
    };
    // Mirrors the double-precision projection of the 5.0 run band.
    const auto runAt = [](float multiplier)
    {
        return static_cast<float>(5.0 * static_cast<double>(multiplier));
    };
    const auto status = GENERATE(bahamut::StatusEffect::Quick, bahamut::StatusEffect::Swiftsong);
    const auto id     = static_cast<std::uint32_t>(status);
    const auto gain   = runtime.AddActorStatusEffect(0x100U, 0x100U, id, 0U, 0U, 30U, 0U);
    REQUIRE(gain.Succeeded());
    CHECK(speedFrom(gain) == runAt(1.25F));
    const auto lose = runtime.RemoveActorStatusEffect(0x100U, 0x100U, id);
    REQUIRE(lose.Succeeded());
    CHECK(speedFrom(lose) == runAt(1.0F));

    constexpr auto kMarch = static_cast<std::uint32_t>(bahamut::StatusEffect::EnduringMarch);
    const auto     march  = runtime.AddActorStatusEffect(0x100U, 0x100U, kMarch, 1U, 0U, 30U, 0U);
    REQUIRE(march.Succeeded());
    CHECK(speedFrom(march) == runAt(0.8F));
    const auto enhanced = runtime.AddActorStatusEffect(0x100U, 0x100U, kMarch, 2U, 0U, 30U, 0U);
    REQUIRE(enhanced.Succeeded());
    CHECK(speedFrom(enhanced) == runAt(1.2F));
}

TEST_CASE("THM89 retains inactive Blizzard and exact caster context", "[map][mob][THM89][map-runtime-mob]")
{
    using namespace bahamut::map;
    MobState mob;
    mob.poolId      = 139804U;
    mob.classId     = 2162056U;
    mob.currentJob  = 22U;
    mob.zoneId      = 174U;
    mob.level       = 55U;
    mob.skillListId = 89U;
    mob.spellListId = 2U;
    mob.isCaster    = true;
    REQUIRE(InProductionMobBehavior(mob, "thaumaturge"));
    const MobBehavior* behavior = ProductionMobBehaviors()->BehaviorFor(mob);
    REQUIRE(behavior != nullptr);
    CHECK(behavior->HasSpell(27310U));
    CHECK(behavior->HasSpell(27313U));
    CHECK_FALSE(behavior->HasSpell(27308U));
    CHECK(CalculateSpellCost(55U, 105U) == 363U);
    CHECK(CalculateSpellCost(55U, 75U) == 259U);
    ++mob.currentJob;
    CHECK_FALSE(InProductionMobBehavior(mob, "thaumaturge"));
}

TEST_CASE("GLA91 keeps exact selected context and separate ability controls", "[map][mob][GLA91][map-runtime-mob]")
{
    using namespace bahamut::map;
    MobState mob;
    mob.poolId      = 101067U;
    mob.classId     = 2180214U;
    mob.currentJob  = 3U;
    mob.zoneId      = 129U;
    mob.skillListId = 91U;
    mob.level       = 40U;
    REQUIRE(InProductionMobBehavior(mob, "gladiator"));
    const MobBehaviorCatalog& behaviors = *ProductionMobBehaviors();
    CHECK(behaviors.AdmittedCommand(mob, 27145U) != nullptr);
    CHECK(behaviors.AdmittedCommand(mob, 27158U) != nullptr);
    CHECK(behaviors.AdmittedCommand(mob, 27159U) == nullptr);
    auto wrong = mob;
    ++wrong.poolId;
    CHECK_FALSE(InProductionMobBehavior(wrong, "gladiator"));
    wrong       = mob;
    wrong.level = 43U;
    CHECK_FALSE(InProductionMobBehavior(wrong, "gladiator"));
    wrong                     = mob;
    wrong.owningContentAreaId = 1U;
    CHECK_FALSE(InProductionMobBehavior(wrong, "gladiator"));
    StatusEffect control;
    control.id         = ToEffectId(23013U);
    control.flags      = 1U << 23U;
    control.durationMs = 1000U;
    control.appliedAt  = 1000U;
    REQUIRE(mob.statusEffects.Add(control, AddPolicy::Replace) == AddResult::Applied);
    CHECK(behaviors.TypePrevented(mob, BattleCommandType::WeaponSkill, 1500U));
    CHECK_FALSE(behaviors.TypePrevented(mob, BattleCommandType::Ability, 1500U));
    CHECK_FALSE(behaviors.TypePrevented(mob, BattleCommandType::WeaponSkill, 2000U));
    control.flags = 1U << 24U;
    REQUIRE(mob.statusEffects.Add(control, AddPolicy::Replace) == AddResult::Applied);
    CHECK(behaviors.TypePrevented(mob, BattleCommandType::Ability, 1500U));
    CHECK_FALSE(behaviors.TypePrevented(mob, BattleCommandType::WeaponSkill, 1500U));
}

TEST_CASE("Silence prevents generic and selected mob casts without flag metadata", "[map][mob][Silence][medicine][map-runtime-mob]")
{
    using namespace bahamut::map;
    const bool                                         selected = GENERATE(false, true);
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter(174U), { 174U });
    auto& [character, zones, lua, runtime] = primed;
    auto* player                           = runtime.Sessions().GetSession(0x100U);
    REQUIRE(player);
    player->character->parameters.hp = player->character->parameters.hpMax = 1000U;
    player->character->position                                            = { 0.0, 0.0, 3.0, 0.0 };
    constexpr std::uint32_t actor                                          = 0x400B0006U;
    auto&                   mob                                            = runtime.Mobs().GetOrCreate(actor);
    mob.actorId                                                            = actor;
    mob.zoneId                                                             = 174U;
    mob.hp = mob.hpMax = 1000U;
    mob.isHostile = mob.isAttackable = mob.isCaster = true;
    mob.position = mob.homePosition = { 0.0, 0.0, 0.0, 0.0 };
    mob.currentAIState              = MobAIState::Engaged;
    mob.enmity.AddEnmity(player->ActorId(), 100.0);
    mob.combatDelayMs = 100000U;
    mob.activeBattleCommand.MarkAttacked(1000U);
    mob.spellId     = 27313U;
    mob.spellRange  = 20.0;
    mob.castMs      = 2000U;
    mob.casting     = true;
    mob.castStartMs = 1000U;
    if (selected)
    {
        mob.poolId      = 139804U;
        mob.classId     = 2162056U;
        mob.currentJob  = 22U;
        mob.level       = 55U;
        mob.skillListId = 89U;
        mob.spellListId = 2U;
        REQUIRE(InProductionMobBehavior(mob, "thaumaturge"));
        BattleCommandRequest request;
        request.sourceActorId  = actor;
        request.targetActorId  = player->ActorId();
        request.commandType    = BattleCommandType::Magic;
        request.commandId      = 27313U;
        mob.activeSpellRequest = request;
    }
    auto silence = StatusEffect::FromCharacterRow({ 223006U, 10U, 0U, 0U, 1U, 0U }, 1000U);
    CHECK(silence.flags == 0U);
    REQUIRE(mob.statusEffects.Add(silence) == AddResult::Applied);
    const auto hp   = player->Hp();
    const auto mp   = mob.mp;
    const auto tick = runtime.TickMobAt(actor, 3000U);
    REQUIRE(tick.Succeeded());
    CHECK(ChantClearIsCommitted(tick.clientSends, actor));
    CHECK_FALSE(mob.casting);
    CHECK_FALSE(mob.activeSpellRequest);
    CHECK(lua.requests.empty());
    CHECK(player->Hp() == hp);
    CHECK(mob.mp == mp);
    CHECK(mob.enmity.Size() != 0U);
}

TEST_CASE("Sleep holds mob combat and wakes only for positive final damage", "[map][mob][Sleep][medicine][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
    auto& [character, zones, lua, runtime] = primed;
    auto* player                           = runtime.Sessions().GetSession(0x100U);
    REQUIRE(player);
    constexpr std::uint32_t actor = 0x400B0001U;
    auto&                   mob   = runtime.Mobs().GetOrCreate(actor);
    mob.actorId                   = actor;
    mob.zoneId                    = player->character->currentZoneId;
    mob.hp = mob.hpMax = 500U;
    mob.mp             = 300U;
    mob.tp             = 2000U;
    mob.isHostile = mob.isAttackable = true;
    mob.position = mob.homePosition = player->character->position;
    mob.position.x += 9.0;
    const auto position = mob.position;
    mob.currentAIState  = MobAIState::Engaged;
    mob.enmity.AddEnmity(player->ActorId(), 100.0);
    BattleCommandRequest request;
    request.sourceActorId  = actor;
    request.targetActorId  = player->ActorId();
    request.commandType    = BattleCommandType::WeaponSkill;
    request.commandId      = 27114U;
    mob.activeSkillRequest = request;
    mob.skillResolveMillis = 1001U;
    mob.casting            = true;
    mob.castStartMs        = 1000U;
    auto sleep             = StatusEffect::FromCharacterRow({ 228001U, 10U, 0U, 0U, 1U, 0U }, 1000U);
    CHECK(sleep.flags == 0U);
    REQUIRE(mob.statusEffects.Add(sleep) == AddResult::Applied);
    REQUIRE(runtime.TickMobAt(actor, 1001U).Succeeded());
    CHECK_FALSE(mob.activeSkillRequest);
    CHECK_FALSE(mob.casting);
    CHECK(lua.requests.empty());
    CHECK(mob.position.x == position.x);
    CHECK(mob.position.y == position.y);
    CHECK(mob.position.z == position.z);
    CHECK(mob.position.rotation == position.rotation);
    CHECK(mob.mp == 300U);
    CHECK(mob.tp == 2000U);
    CHECK(mob.enmity.Size() != 0U);
    SECTION("zero and fully absorbed hits preserve Sleep")
    {
        REQUIRE(runtime.DamageMob(actor, player->ActorId(), 0U).Succeeded());
        CHECK(mob.statusEffects.Has(ToEffectId(28001U)));
        auto shield = StatusEffect::FromCharacterRow(
            { static_cast<std::uint32_t>(bahamut::StatusEffect::Stoneskin), 60U, 5U, 0U, 1U, 0U }, 1000U);
        REQUIRE(mob.statusEffects.Add(shield) == AddResult::Applied);
        mob.mobModifiers[129U] = 5; // Match the native Stoneskin gain projection.
        const auto absorbed    = runtime.DamageMob(actor, player->ActorId(), 5U);
        REQUIRE(absorbed.Succeeded());
        CHECK(absorbed.postReactionDamage == 0U);
        CHECK(mob.statusEffects.Has(ToEffectId(28001U)));
        const auto landed = runtime.DamageMob(actor, player->ActorId(), 1U);
        REQUIRE(landed.Succeeded());
        CHECK(landed.postReactionDamage == 1U);
        CHECK_FALSE(mob.statusEffects.Has(ToEffectId(28001U)));
    }
    SECTION("expiry releases the hold at the frozen deadline")
    {
        REQUIRE(runtime.TickMobAt(actor, 10999U).Succeeded());
        CHECK(mob.statusEffects.HasActiveStatus(228001U, 10999U));
        REQUIRE(runtime.TickMobAt(actor, 11000U).Succeeded());
        CHECK_FALSE(mob.statusEffects.HasActiveStatus(228001U, 11000U));
    }
}

TEST_CASE("Poison pulse owns actor cadence without normal combat reactions", "[map][mob][Poison][medicine][map-runtime-mob]")
{
    using namespace bahamut::map;
    // The fake serves the production Stoneskin hook that the pulse runs.
    PrimedMapRuntime<FakeMapLuaRuntime> primed(MakeCharacter());
    bahamut::map::MapRuntime&           runtime = primed.runtime;
    auto*                               player  = runtime.Sessions().GetSession(0x100U);
    REQUIRE(player);
    constexpr std::uint32_t actor = 0x400B0011U;
    auto&                   mob   = runtime.Mobs().GetOrCreate(actor);
    mob.zoneId                    = player->zoneId;
    mob.hp = mob.hpMax = 500U;
    mob.tp             = 2000U;
    mob.isHostile = mob.isAttackable = true;
    mob.position = mob.homePosition = player->character->position;
    mob.position.x += 100.0;
    REQUIRE(mob.statusEffects.Add(StatusEffect::FromCharacterRow(
                { 223011U, 20U, 1U, 0U, 1U, 0U }, 1000U)) == AddResult::Applied);
    REQUIRE(mob.statusEffects.Add(StatusEffect::FromCharacterRow(
                { 228001U, 60U, 0U, 0U, 1U, 0U }, 1000U)) == AddResult::Applied);
    mob.mobModifiers[128U] = 1;
    mob.mobModifiers[126U] = 100; // Actual DamageTakenDown does not shield DOT.
    const auto first       = runtime.TickMobAt(actor, 1000U);
    REQUIRE(first.Succeeded());
    CHECK(mob.hp == 499U);
    CHECK(mob.tp == 2000U);
    CHECK(mob.enmity.Size() == 0U);
    CHECK(mob.currentAIState == MobAIState::Idle);
    CHECK(mob.statusEffects.Has(ToEffectId(28001U)));
    REQUIRE(runtime.TickMobAt(actor, 3999U).Succeeded());
    CHECK(mob.hp == 499U);
    REQUIRE(runtime.TickMobAt(actor, 4000U).Succeeded());
    CHECK(mob.hp == 498U);
    // Missed intervals yield one pulse, and a backward clock yields one pulse.
    REQUIRE(runtime.TickMobAt(actor, 16000U).Succeeded());
    CHECK(mob.hp == 497U);
    REQUIRE(runtime.TickMobAt(actor, 15000U).Succeeded());
    CHECK(mob.hp == 496U);
    REQUIRE(mob.statusEffects.Add(StatusEffect::FromCharacterRow(
                { static_cast<std::uint32_t>(bahamut::StatusEffect::Stoneskin), 60U, 1U, 0U, 1U, 0U }, 15000U)) == AddResult::Applied);
    mob.mobModifiers[129U] = 1;
    REQUIRE(runtime.TickMobAt(actor, 18000U).Succeeded());
    CHECK(mob.hp == 496U);
    CHECK_FALSE(mob.mobModifiers.contains(129U));
    mob.minimumHpLock = true;
    mob.hp            = 1U;
    REQUIRE(runtime.TickMobAt(actor, 21000U).Succeeded());
    CHECK(mob.hp == 1U);
    CHECK_FALSE(mob.statusEffects.Has(ToEffectId(23011U)));
    CHECK_FALSE(mob.mobModifiers.contains(128U));
}

TEST_CASE("Poison death retains normal credit and failed damage cannot replace it", "[map][mob][Poison][experience][database][map-runtime-mob]")
{
    using namespace bahamut::map;
    auto character                = MakeCharacter();
    character.classLevels.thm     = 17U;
    character.classExperience.thm = 0U;
    character.restBonus           = 0U;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
    auto                                                      zones = MakeZoneRegistry();
    SeededMapRuntime                                          runtime(zones);
    runtime.SetLevelGrowth(MakeTestLevelGrowth());
    PrimeLoggedInRuntime(runtime);
    auto* player = runtime.Sessions().GetSession(0x100U);
    REQUIRE(player);
    constexpr std::uint32_t actor  = 0x400B0012U;
    constexpr std::uint32_t allyId = 0x400B0013U;
    auto&                   ally   = runtime.Mobs().GetOrCreate(allyId);
    ally.zoneId                    = player->zoneId;
    ally.hp = ally.hpMax = 100U;
    ally.allegiance      = kPlayerTargetingAllegiance;
    auto& mob            = runtime.Mobs().GetOrCreate(actor);
    mob.zoneId           = player->zoneId;
    mob.classId          = 2100509U;
    mob.level            = 17U;
    mob.hp = mob.hpMax = 50U;
    mob.isHostile = mob.isAttackable = true;
    mob.position = mob.homePosition = player->character->position;
    mob.position.x += 40.0;
    SECTION("failed normal lethal save keeps the previous credit")
    {
        REQUIRE(runtime.DamageMob(actor, allyId, 1U).Succeeded());
        REQUIRE(mob.lastNormalAttacker);
        const auto prior      = *mob.lastNormalAttacker;
        const auto priorWorld = mob.lastNormalAttackerWorldGeneration;
        dbInterface.db.onFailureOnce(std::string(kSaveCharacterClassExperienceSql), 1);
        const auto failed = runtime.DamageMob(actor, player->ActorId(), mob.hp);
        CHECK(failed.error == MapMobDamageError::CharacterSaveFailed);
        CHECK(mob.hp == 49U);
        CHECK(mob.lastNormalAttacker == prior);
        CHECK(mob.lastNormalAttackerWorldGeneration == priorWorld);
        CHECK(dbInterface.db.callsMatching("ROLLBACK").size() == 1U);
    }
    SECTION("status applier does not take the retained player's EXP credit")
    {
        REQUIRE(runtime.DamageMob(actor, player->ActorId(), 1U).Succeeded());
        auto poison          = StatusEffect::FromCharacterRow({ 223011U, 20U, 1U, 0U, 1U, 0U }, 1000U);
        poison.sourceActorId = allyId;
        REQUIRE(mob.statusEffects.Add(poison) == AddResult::Applied);
        mob.mobModifiers[128U] = 1;
        mob.hp                 = 1U;
        REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
        CHECK(mob.currentAIState == MobAIState::Dead);
        CHECK(mob.hp == 0U);
        CHECK(player->character->classExperience.GetExperienceForClassId(bahamut::ClassId::Thm).value_or(0U) > 0U);
        CHECK(dbInterface.db.callsMatching(kSaveCharacterClassExperienceSql).size() == 1U);
        REQUIRE(runtime.TickMobAt(actor, 4000U).Succeeded());
        CHECK(dbInterface.db.callsMatching(kSaveCharacterClassExperienceSql).size() == 1U);
    }
}

// The tick's own clock decides whether a Transfixion bearer is a valid credit
// target for a poison pulse; the real clock is far past this expiry, so a
// wall-clock read would credit the player on every tick.
TEST_CASE("Mob tick target validity follows the injected clock", "[map][mob][Poison][experience][database][map-runtime-mob]")
{
    using namespace bahamut::map;
    constexpr std::uint64_t kExpiry       = 5'000'000U;
    const auto              pulseCreditAt = [&](const std::uint64_t nowMillis)
    {
        auto character                = MakeCharacter();
        character.classLevels.thm     = 17U;
        character.classExperience.thm = 0U;
        character.restBonus           = 0U;
        bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
        auto                                                      zones = MakeZoneRegistry();
        SeededMapRuntime                                          runtime(zones);
        runtime.SetLevelGrowth(MakeTestLevelGrowth());
        PrimeLoggedInRuntime(runtime);
        auto* player = runtime.Sessions().GetSession(0x100U);
        REQUIRE(player);
        constexpr std::uint32_t actor = 0x400B0012U;
        auto&                   mob   = runtime.Mobs().GetOrCreate(actor);
        mob.zoneId                    = player->zoneId;
        mob.classId                   = 2100509U;
        mob.level                     = 17U;
        mob.hp = mob.hpMax = 50U;
        mob.isHostile = mob.isAttackable = true;
        mob.deathDelayMs                 = 5000U;
        mob.position = mob.homePosition = player->character->position;
        mob.position.x += 40.0;
        REQUIRE(runtime.DamageMob(actor, player->ActorId(), 1U).Succeeded());

        StatusEffect transfixion;
        transfixion.id         = ToEffectId(223012U);
        transfixion.appliedAt  = kExpiry - 1000U;
        transfixion.durationMs = 1000U;
        REQUIRE(player->statusEffects.Add(transfixion) == AddResult::Applied);
        auto poison = StatusEffect::FromCharacterRow({ 223011U, 20U, 1U, 0U, 1U, 0U }, nowMillis);
        REQUIRE(mob.statusEffects.Add(poison) == AddResult::Applied);
        mob.mobModifiers[128U] = 1;
        mob.hp                 = 1U;
        REQUIRE(runtime.TickMobAt(actor, nowMillis).Succeeded());
        REQUIRE(mob.hp == 0U);
        REQUIRE(player->ActorId() != 0U);
        return mob.pendingDeathKillerId == player->ActorId();
    };

    CHECK_FALSE(pulseCreditAt(kExpiry - 1U));
    CHECK(pulseCreditAt(kExpiry));
    CHECK(pulseCreditAt(kExpiry + 1U));
}

namespace
{

bool IsMobChantPacket(const bahamut::protocol::SubPacket& packet, std::uint32_t actorId, std::uint8_t chantId, std::uint8_t mode)
{
    return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorSubStat) && packet.header.sourceId == actorId &&
           ReadUInt8At(packet.payload, 0x01) == chantId && ReadUInt8At(packet.payload, 0x04) == mode;
}

bool IsMobReadiesLine(const bahamut::protocol::SubPacket& packet, std::uint16_t commandId, std::uint8_t castType)
{
    return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
           ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultCommandIdOffset) == commandId &&
           ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultAnimationOffset) == (0x6F000000U | castType);
}

} // namespace

// The normal controller readies like the sequential one while its 15 s clock
// still starts at admission. Stun and Sleep clear the chant, keeping the stored
// mode, before they drop the request, and the next skill readies cleanly.
TEST_CASE("Normal readies publish and control clears them", "[map][mob][readies][map-runtime-mob]")
{
    using namespace bahamut::map;
    const std::uint32_t control    = GENERATE(static_cast<std::uint32_t>(bahamut::StatusEffect::Stun), 228001U);
    auto                seed       = MakeCharacter(152U);
    seed.parameters.mainSkillLevel = seed.classLevels.thm = 47U;
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(seed, { 152U });
    auto& [character, zones, lua, runtime] = primed;
    auto* player                           = runtime.Sessions().GetSession(0x100);
    REQUIRE(player != nullptr);
    REQUIRE(player->character);
    player->character->parameters.hp = player->character->parameters.hpMax = 1000;
    player->character->position                                            = { 0, 0, 0, 0 };
    auto       skillRows                                                   = LoadMobSkillsList();
    const auto selected                                                    = std::find_if(skillRows.begin(), skillRows.end(), [](const MobSkill& row)
                                                                                          {
                                           return row.id == 23001U;
                                                                                          });
    REQUIRE(selected != skillRows.end());
    // A readies motion turns on the chant and the begin-cast line.
    BattleCommandSpec spec = selected->battle;
    spec.castType          = 13U;
    REQUIRE(runtime.BattleCommands().Register(23001U, spec));
    MobSkillListCatalog lists;
    lists.Add(93U, 23001U);
    runtime.SetMobSkillLists(std::move(lists));
    constexpr std::uint32_t actor = 0x400B0093;
    constexpr std::uint8_t  kMode = 0x40U;
    auto&                   mob   = runtime.Mobs().GetOrCreate(actor);
    mob.actorId                   = actor;
    mob.classId                   = 2105313U;
    mob.poolId                    = 101119U;
    mob.battleNpcId               = 152457U;
    mob.currentJob                = 2U;
    mob.level                     = 47U;
    mob.zoneId                    = player->character->currentZoneId;
    mob.hp = mob.hpMax = 500;
    mob.position = mob.homePosition = { 2, 0, 0, 0 };
    mob.isHostile                   = true;
    mob.skillListId                 = 93;
    mob.combatDecisionDraw          = []
    {
        return 0.0;
    };
    mob.tp             = 1000U;
    mob.combatDelayMs  = 100000U;
    mob.currentAIState = MobAIState::Engaged;
    mob.subStatMode    = kMode;
    mob.enmity.AddEnmity(player->character->id, 100.0);
    mob.activeBattleCommand.MarkAttacked(1000);

    const auto readiesAfterChant = [](const MapMobTickResult& tick)
    {
        const auto line = std::find_if(tick.clientSends.begin(), tick.clientSends.end(), [](const auto& packet)
                                       {
                                           return IsMobReadiesLine(packet, 23001U, 13U);
                                       });
        return line != tick.clientSends.end() && line != tick.clientSends.begin() &&
               IsMobChantPacket(*(line - 1), actor, 0xD0U, kMode);
    };
    const auto clearsChant = [](const MapMobTickResult& tick)
    {
        return std::any_of(tick.clientSends.begin(), tick.clientSends.end(), [](const auto& packet)
                           {
                               return IsMobChantPacket(packet, actor, 0U, kMode);
                           });
    };

    const MapMobTickResult admitted = runtime.TickMobAt(actor, 1000);
    REQUIRE(admitted.Succeeded());
    REQUIRE(mob.activeSkillRequest);
    CHECK(mob.readyingSkill);
    CHECK(readiesAfterChant(admitted));
    CHECK(mob.skillResolveMillis == 4000U);
    CHECK(mob.nextSkillMillis == 2000U);

    const MapMobTickResult resolved = runtime.TickMobAt(actor, 4000);
    REQUIRE(resolved.Succeeded());
    REQUIRE(lua.requests.size() == 1U);
    CHECK_FALSE(mob.readyingSkill);
    CHECK(clearsChant(resolved));
    CHECK(mob.nextSkillMillis == 2000U);

    const MapMobTickResult next = runtime.TickMobAt(actor, 16000);
    REQUIRE(next.Succeeded());
    REQUIRE(mob.activeSkillRequest);
    REQUIRE(mob.readyingSkill);
    CHECK(readiesAfterChant(next));
    REQUIRE(mob.statusEffects.Add(StatusEffect::FromCharacterRow({ control, 5U, 0U, 0U, 0U, 0U }, 16000U)) == AddResult::Applied);
    const MapMobTickResult controlled = runtime.TickMobAt(actor, 16001);
    REQUIRE(controlled.Succeeded());
    CHECK_FALSE(mob.activeSkillRequest);
    CHECK_FALSE(mob.readyingSkill);
    CHECK(mob.subStatMode == kMode);
    CHECK(clearsChant(controlled));
    CHECK(lua.requests.size() == 1U);

    mob.statusEffects.RemoveAll();
    const MapMobTickResult reused = runtime.TickMobAt(actor, 31000);
    REQUIRE(reused.Succeeded());
    REQUIRE(mob.activeSkillRequest);
    CHECK(mob.readyingSkill);
    CHECK(readiesAfterChant(reused));
}

// A Lua-applied Stun clears the readies chant, keeping the stored mode, before it
// drops the readied skill.
TEST_CASE("Lua Stun clears a readies chant before dropping the skill", "[map][mob][readies][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<FakeMapLuaRuntime> primed(MakeCharacter());
    auto& [character, zones, lua, runtime] = primed;
    auto* session                          = runtime.Sessions().GetSession(0x100);
    REQUIRE(session != nullptr);

    constexpr std::uint32_t actor = 0x906;
    constexpr std::uint8_t  kMode = 0x40U;
    auto&                   mob   = runtime.Mobs().GetOrCreate(actor);
    mob.actorId                   = actor;
    mob.zoneId                    = session->zoneId;
    mob.hp = mob.hpMax = 500U;
    mob.isHostile      = true;
    mob.subStatMode    = kMode;
    BattleCommandRequest eruption;
    eruption.sourceActorId = actor;
    eruption.commandType   = BattleCommandType::WeaponSkill;
    eruption.commandId     = 23364U;
    mob.activeSkillRequest = eruption;
    mob.skillResolveMillis = 3000U;
    mob.readyingSkill      = true;

    MapLuaRuntimeAction stun;
    stun.kind               = MapLuaRuntimeActionKind::StatusEffectAdd;
    stun.actorId            = actor;
    stun.statusEffectId     = static_cast<std::uint32_t>(bahamut::StatusEffect::Stun);
    stun.statusDuration     = 5U;
    lua.eventRuntimeActions = { stun };
    const std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x200, kEventOwnerActorId, 0x400, 0x500, 2, "talkDefault", { 0x0F });
    REQUIRE(eventStart);
    MapRuntimeResult result = ProcessClientPacket(runtime, *eventStart);
    for (bahamut::protocol::SubPacket& packet : runtime.DrainPendingSessionSends(0x100))
    {
        result.clientSends.push_back(std::move(packet));
    }

    CHECK(mob.statusEffects.Get(ToEffectId(static_cast<std::uint32_t>(bahamut::StatusEffect::Stun) - 200000U)) != nullptr);
    CHECK_FALSE(mob.activeSkillRequest);
    CHECK_FALSE(mob.readyingSkill);
    CHECK(mob.subStatMode == kMode);
    CHECK(std::any_of(result.clientSends.begin(), result.clientSends.end(), [](const auto& packet)
                      {
                          return IsMobChantPacket(packet, actor, 0U, kMode);
                      }));
    CHECK(ChantClearIsCommitted(result.clientSends, actor));
}

// A mob weapon skill that applies a control status takes the same diminishing
// returns ladder as a player spell: 30 s, 15 s, 7 s, then immunity.
TEST_CASE("a mob skill applying Sleep to a player diminishes on repeated hits", "[map][mob][status][control][map-runtime-mob]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t                            kSkillId = 23224U;
    constexpr std::uint32_t                            kActorId = 0x904U;
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
    auto& [fixture, zones, lua, runtime] = primed;
    auto* player                         = runtime.Sessions().GetSession(0x100U);
    REQUIRE(player);
    player->character->parameters.hp = player->character->parameters.hpMax = 500U;
    lua.mobBattleActionProducesResult                                      = false;
    MapLuaRuntimeAction sleep;
    sleep.kind           = MapLuaRuntimeActionKind::StatusEffectAdd;
    sleep.actorId        = player->ActorId();
    sleep.statusEffectId = 228001U;
    sleep.statusDuration = 30U;
    lua.mobBattleExtraActions.push_back(sleep);
    RegisterGroundBlastSkill(runtime, kSkillId, bahamut::map::AoeRelation::AllCombatants);
    auto&      mob   = SeedGroundBlastCaster(runtime, kActorId, 0x100U);
    const auto point = player->character->position;

    constexpr std::array<std::uint32_t, 4> expectedMs{ 30000U, 15000U, 7000U, 7000U };
    std::uint64_t                          now = 10000U;
    for (const std::uint32_t expected : expectedMs)
    {
        CAPTURE(expected);
        mob.activeSkillRequest = MakeGroundBlastRequest(kActorId, 0x100U, kSkillId, point);
        mob.skillResolveMillis = now;
        REQUIRE(runtime.TickMobAt(kActorId, now).Succeeded());
        const StatusEffect* held = player->statusEffects.Get(ToEffectId(28001U));
        REQUIRE(held != nullptr);
        CHECK(held->durationMs == expected);
        now += 5000U;
    }
    CHECK(lua.requests.size() == 4U);
}

TEST_CASE("new mob enmity on a player ends the player's lose-on-aggro Stealth", "[map][mob][status][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime primed(MakeCharacter());
    MapRuntime&      runtime = primed.runtime;
    // Seed words from sql/status_effects.sql: Stealth carries LOSE_ON_AGGRO (0x80). Haste does not.
    StatusEffectCatalog catalog;
    catalog.Add(223201U, { false, 30331 }, AddPolicy::Replace, 536871323U);
    catalog.Add(223002U, { false, 30331 }, AddPolicy::Replace, 9U);
    runtime.SetStatusEffectCatalog(std::move(catalog));

    MapSession* player = runtime.Sessions().GetSession(0x100U);
    REQUIRE(player);
    REQUIRE(player->character);
    player->character->statusEffects.clear();
    player->statusEffects.RemoveAll();
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223201U, 1U, 0U, UINT32_MAX, 0U).Succeeded());
    REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), 223002U, 1U, 0U, UINT32_MAX, 0U).Succeeded());
    const auto holds = [player](const std::uint32_t id)
    {
        return std::any_of(player->character->statusEffects.begin(), player->character->statusEffects.end(), [id](const CharacterStatusEffect& row)
                           {
                               return row.statusId == id;
                           });
    };

    constexpr std::uint32_t actor = 0x400B0013U;
    auto&                   mob   = runtime.Mobs().GetOrCreate(actor);
    mob.actorId                   = actor;
    mob.zoneId                    = player->zoneId;
    mob.hp = mob.hpMax = 2000U;
    mob.isHostile      = true;
    // Far beyond the mob's broadcast radius, so only a direct send reaches the holder.
    mob.position = mob.homePosition = player->character->position;
    mob.position.x += 500.0;
    mob.homePosition.x += 500.0;
    static_cast<void>(runtime.ProcessDrainPendingSends(player->sessionId));
    const auto lossSent = [&]
    {
        const auto drained = runtime.ProcessDrainPendingSends(player->sessionId);
        return std::any_of(drained.clientSends.begin(), drained.clientSends.end(), [](const bahamut::protocol::SubPacket& packet)
                           {
                               return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) &&
                                      ReadUInt32At(packet.payload, 0x30) == (0x28000000U | 223201U);
                           });
    };

    SECTION("a hit that starts enmity ends it and tells the distant holder")
    {
        static_cast<void>(runtime.DamageMob(actor, player->ActorId(), 1U));
        CHECK_FALSE(holds(223201U));
        CHECK_FALSE(player->statusEffects.Has(ToEffectId(23201U)));
        CHECK(holds(223002U));
        CHECK(lossSent());
    }
    SECTION("enmity already held, as content seeding leaves it, ends nothing")
    {
        mob.enmity.AddEnmity(player->ActorId(), 1.0);
        REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
        static_cast<void>(runtime.DamageMob(actor, player->ActorId(), 1U));
        CHECK(holds(223201U));
        CHECK_FALSE(lossSent());
    }
    SECTION("a mob in another zone ends nothing")
    {
        mob.zoneId = player->zoneId + 1U;
        static_cast<void>(runtime.DamageMob(actor, player->ActorId(), 1U));
        CHECK(holds(223201U));
    }
}

// Overwrite policies compare duration as well as magnitude on a mob holder. The
// comparison reads the diminished duration, and only an accepted replacement takes
// its diminishing-returns step.
TEST_CASE("a mob status overwrite compares duration before diminishing", "[map][mob][status][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<FakeMapLuaRuntime> primed(MakeCharacter());
    auto& [character, zones, lua, runtime] = primed;
    StatusEffectCatalog catalog;
    catalog.Add(223007U, StatusEffectLossText{}, AddPolicy::ReplaceIfNotWeaker);
    runtime.SetStatusEffectCatalog(std::move(catalog));

    constexpr std::uint32_t actor = 0x907;
    auto&                   mob   = runtime.Mobs().GetOrCreate(actor);
    mob.actorId                   = actor;
    mob.zoneId                    = runtime.Sessions().GetSession(0x100)->zoneId;
    mob.hp = mob.hpMax = 500U;
    mob.isHostile      = true;

    const auto apply = [&](const std::uint32_t magnitude, const std::uint32_t seconds)
    {
        MapLuaRuntimeAction blind;
        blind.kind              = MapLuaRuntimeActionKind::StatusEffectAdd;
        blind.actorId           = actor;
        blind.statusEffectId    = 223007U;
        blind.statusMagnitude   = magnitude;
        blind.statusDuration    = seconds;
        lua.eventRuntimeActions = { blind };
        const std::optional<bahamut::protocol::SubPacket> eventStart =
            BuildEventStartPacket(0x100, 0x200, kEventOwnerActorId, 0x400, 0x500, 2, "talkDefault", { 0x0F });
        REQUIRE(eventStart);
        REQUIRE(ProcessClientPacket(runtime, *eventStart).Succeeded());
        static_cast<void>(runtime.DrainPendingSessionSends(0x100));
    };
    const auto held = [&]() -> const StatusEffect&
    {
        const StatusEffect* effect = mob.statusEffects.Get(ToEffectId(23007U));
        REQUIRE(effect != nullptr);
        return *effect;
    };

    apply(10U, 30U);
    CHECK(held().magnitude == 10U);
    CHECK(held().durationMs == 30000U);
    // Weaker and shorter loses, and the rejected hit spends no resistance step.
    apply(5U, 20U);
    CHECK(held().magnitude == 10U);
    CHECK(held().durationMs == 30000U);
    // Weaker but longer wins: 100 s halves to 50 s, which still passes the check.
    // Had the rejected hit spent a step, this would be 25 s and lose.
    apply(5U, 100U);
    CHECK(held().magnitude == 5U);
    CHECK(held().durationMs == 50000U);
    // A weaker hit whose request only passes unreduced is refused: 60 s quarters to
    // 15 s, which is neither longer nor stronger.
    apply(1U, 60U);
    CHECK(held().magnitude == 5U);
    CHECK(held().durationMs == 50000U);
}

// The overwrite rule reads the diminished duration, and a refused reapplication
// spends no resistance step. This test seeds Sleep with overwrite 3 (strictly greater duration
// or magnitude), so an equal-magnitude hit must outlast the held status after scaling.
TEST_CASE("a refused control reapplication spends no resistance step", "[map][mob][status][control][map-runtime-mob]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kSleep = 228001U;
    constexpr std::uint32_t kMob   = 0x909;
    for (const bool onPlayer : { false, true })
    {
        CAPTURE(onPlayer);
        for (const bool replaceByDuration : { false, true })
        {
            CAPTURE(replaceByDuration);
            PrimedMapRuntime<FakeMapLuaRuntime> primed(MakeCharacter());
            auto& [character, zones, lua, runtime] = primed;
            StatusEffectCatalog catalog;
            catalog.Add(kSleep, StatusEffectLossText{}, AddPolicy::ReplaceIfStronger);
            runtime.SetStatusEffectCatalog(std::move(catalog));

            auto* player = runtime.Sessions().GetSession(0x100);
            REQUIRE(player != nullptr);
            auto& mob   = runtime.Mobs().GetOrCreate(kMob);
            mob.actorId = kMob;
            mob.zoneId  = player->zoneId;
            mob.hp = mob.hpMax = 500U;
            mob.isHostile      = true;

            const auto apply = [&](const std::uint32_t magnitude, const std::uint32_t seconds)
            {
                MapLuaRuntimeAction sleep;
                sleep.kind              = MapLuaRuntimeActionKind::StatusEffectAdd;
                sleep.actorId           = onPlayer ? 0U : kMob; // 0 targets the event's player.
                sleep.statusEffectId    = kSleep;
                sleep.statusMagnitude   = magnitude;
                sleep.statusDuration    = seconds;
                lua.eventRuntimeActions = { sleep };
                const std::optional<bahamut::protocol::SubPacket> eventStart =
                    BuildEventStartPacket(0x100, 0x200, kEventOwnerActorId, 0x400, 0x500, 2, "talkDefault", { 0x0F });
                REQUIRE(eventStart);
                REQUIRE(ProcessClientPacket(runtime, *eventStart).Succeeded());
                static_cast<void>(runtime.DrainPendingSessionSends(0x100));
            };
            const auto held = [&]() -> const StatusEffect&
            {
                const StatusEffectContainer& container = onPlayer ? player->statusEffects : mob.statusEffects;
                const StatusEffect*          effect    = container.Get(ToEffectId(28001U));
                REQUIRE(effect != nullptr);
                return *effect;
            };

            // The first application takes the full 25 s and the first step.
            apply(0U, 25U);
            CHECK(held().durationMs == 25000U);
            if (replaceByDuration)
            {
                // 60 s halves to 30 s, which outlasts 25 s: the hit replaces and spends step two.
                apply(0U, 60U);
                CHECK(held().durationMs == 30000U);
                // Step three quarters 40 s to 10 s; the stronger magnitude replaces.
                apply(1U, 40U);
                CHECK(held().magnitude == 1U);
                CHECK(held().durationMs == 10000U);
            }
            else
            {
                // 30 s halves to 15 s: shorter than 25 s with equal magnitude, so it is refused.
                apply(0U, 30U);
                CHECK(held().magnitude == 0U);
                CHECK(held().durationMs == 25000U);
                // The refused hit spent no step: this one still halves 30 s to 15 s
                // (a spent step would quarter it to 7 s).
                apply(1U, 30U);
                CHECK(held().magnitude == 1U);
                CHECK(held().durationMs == 15000U);
            }
        }
    }
}

namespace
{

// A level 30 player holding Vengeance (and optionally a Stoneskin shield)
// takes one 688 point swing from an engaged level 30 mob 2 yalms away.
struct VengeanceSwing
{
    bahamut::map::MapSession*      player = nullptr;
    bahamut::map::MobState*        mob    = nullptr;
    bahamut::map::MapMobTickResult tick;
};

constexpr std::uint32_t kVengeanceMobId = 0x902;

[[nodiscard]] VengeanceSwing RunVengeanceSwing(
    bahamut::map::MapRuntime&         runtime,
    RecordingMobBattleCommandRuntime& luaRuntime,
    const std::int32_t                shield)
{
    bahamut::map::MapSession* player = runtime.Sessions().GetSession(0x100);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    player->character->parameters.hp             = 2000;
    player->character->parameters.hpMax          = 2000;
    player->character->parameters.mainSkillLevel = 30;
    bahamut::map::StatusEffect vengeance;
    vengeance.id = bahamut::map::ToEffectId(223250U);
    player->statusEffects.Add(vengeance);
    if (shield > 0)
    {
        bahamut::map::StatusEffect stoneskin;
        stoneskin.id        = bahamut::map::ToEffectId(static_cast<std::uint32_t>(bahamut::StatusEffect::Stoneskin));
        stoneskin.magnitude = static_cast<std::uint32_t>(shield);
        player->statusEffects.Add(stoneskin);
        player->actorModifiers.push_back({ player->character->id, 129U, shield });
    }

    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(kVengeanceMobId);
    mob.actorId                 = kVengeanceMobId;
    mob.classId                 = 2201407;
    mob.zoneId                  = 23001;
    mob.level                   = 30;
    mob.hpMax                   = 5000;
    mob.hp                      = 5000;
    mob.position                = { 2.000, 0.000, 0.000, 0.000 };
    mob.homePosition            = mob.position;
    mob.combatDelayMs           = 4200U;
    mob.currentAIState          = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100, 100.0);
    mob.lastTickMillis               = 2900;
    luaRuntime.mobBattleActionAmount = 688U;

    VengeanceSwing swing;
    swing.player = player;
    swing.mob    = &mob;
    swing.tick   = runtime.TickMobAt(kVengeanceMobId, 4200U);
    REQUIRE(swing.tick.Succeeded());
    return swing;
}

[[nodiscard]] std::optional<bahamut::protocol::SubPacket> FindResultFrom(
    const std::vector<bahamut::protocol::SubPacket>& sends,
    const std::uint32_t                              sourceActorId,
    std::size_t&                                     count)
{
    std::optional<bahamut::protocol::SubPacket> found;
    count = 0U;
    for (const bahamut::protocol::SubPacket& packet : sends)
    {
        if ((HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) ||
             HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX10)) &&
            ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultSourceActorOffset) == sourceActorId)
        {
            ++count;
            found = packet;
        }
    }
    return found;
}

} // namespace

TEST_CASE("Vengeance counter joins the mob auto-attack result", "[map][mob][vengeance][map-runtime-mob]")
{
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
    auto& [characterFixture, zoneRegistry, luaRuntime, runtime] = primed;
    const VengeanceSwing swing                                  = RunVengeanceSwing(runtime, luaRuntime, 0);

    // The counter is a row of the mob's own result; no result from the holder
    // carries it.
    std::size_t mobResults    = 0U;
    std::size_t holderResults = 0U;
    const auto  merged        = FindResultFrom(swing.tick.clientSends, kVengeanceMobId, mobResults);
    static_cast<void>(FindResultFrom(swing.tick.clientSends, 0x100U, holderResults));
    CHECK(holderResults == 0U);
    REQUIRE(mobResults == 1U);
    REQUIRE(merged.has_value());
    REQUIRE(HasOpcode(*merged, bahamut::protocol::MapServerOpcode::CommandResultX10));
    CHECK(ReadUInt32At(merged->payload, bahamut::protocol::map::kCommandResultCountOffset) == 2U);
    CHECK(ReadUInt16At(merged->payload, bahamut::protocol::map::kCommandResultX10AmountsOffset) == 344U);
    CHECK(ReadUInt16At(merged->payload, bahamut::protocol::map::kCommandResultX10AmountsOffset + 2U) == 345U);
    CHECK(ReadUInt32At(merged->payload, bahamut::protocol::map::kCommandResultX10TargetIdsOffset + 4U) == 0x100U);
    CHECK(ReadUInt16At(merged->payload, bahamut::protocol::map::kCommandResultX10TextIdsOffset + 2U) == 30379U);
    CHECK(ReadUInt32At(merged->payload, bahamut::protocol::map::kCommandResultX10EffectIdsOffset + 4U) == 0x48000200U);
    CHECK(merged->payload[bahamut::protocol::map::kCommandResultX10ParamsOffset + 1U] == 1U);
    CHECK(swing.player->character->parameters.hp == 2000U - 344U);
    CHECK(swing.mob->hp == 5000U - 345U);
}

TEST_CASE("Vengeance still counters a hit that Stoneskin absorbs", "[map][mob][vengeance][map-runtime-mob]")
{
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
    auto& [characterFixture, zoneRegistry, luaRuntime, runtime] = primed;
    const VengeanceSwing swing                                  = RunVengeanceSwing(runtime, luaRuntime, 1000);

    std::size_t mobResults = 0U;
    const auto  merged     = FindResultFrom(swing.tick.clientSends, kVengeanceMobId, mobResults);
    REQUIRE(mobResults == 1U);
    REQUIRE(merged.has_value());
    REQUIRE(HasOpcode(*merged, bahamut::protocol::MapServerOpcode::CommandResultX10));
    // Stoneskin soaks the halved 344, so the hit row reads 0 and the counter
    // keeps the halved value plus one.
    CHECK(ReadUInt16At(merged->payload, bahamut::protocol::map::kCommandResultX10AmountsOffset) == 0U);
    CHECK(ReadUInt16At(merged->payload, bahamut::protocol::map::kCommandResultX10AmountsOffset + 2U) == 345U);
    CHECK(swing.player->character->parameters.hp == 2000U);
    CHECK(swing.mob->hp == 5000U - 345U);
}

namespace
{

// Stoneskin soaks part of a 688 point hit from a level 30 mob. The result row
// must carry the damage the player actually took, with no Vengeance involved.
struct StoneskinHit
{
    std::uint32_t                hpLost    = 0U;
    std::optional<std::uint16_t> rowAmount = std::nullopt;
};

[[nodiscard]] StoneskinHit RunStoneskinHit(const std::int32_t shield, const bool mobSkill)
{
    constexpr std::uint32_t                            kMobId   = 0x902;
    constexpr std::uint32_t                            kSkillId = 23144U;
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
    auto& [characterFixture, zoneRegistry, luaRuntime, runtime] = primed;
    bahamut::map::MapSession* player                            = runtime.Sessions().GetSession(0x100);
    REQUIRE(player != nullptr);
    REQUIRE(player->character.has_value());
    player->character->parameters.hp             = 2000;
    player->character->parameters.hpMax          = 2000;
    player->character->parameters.mainSkillLevel = 30;
    bahamut::map::StatusEffect stoneskin;
    stoneskin.id        = bahamut::map::ToEffectId(static_cast<std::uint32_t>(bahamut::StatusEffect::Stoneskin));
    stoneskin.magnitude = static_cast<std::uint32_t>(shield);
    player->statusEffects.Add(stoneskin);
    player->actorModifiers.push_back({ player->character->id, 129U, shield });

    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(kMobId);
    mob.actorId                 = kMobId;
    mob.classId                 = 2201407;
    mob.zoneId                  = 23001;
    mob.level                   = 30;
    mob.hpMax                   = 5000;
    mob.hp                      = 5000;
    mob.position                = { 2.000, 0.000, 0.000, 0.000 };
    mob.homePosition            = mob.position;
    mob.isHostile               = true;
    mob.currentAIState          = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100, 100.0);
    luaRuntime.mobBattleActionAmount = 688U;

    const std::uint32_t                       hpBefore = player->character->parameters.hp;
    std::vector<bahamut::protocol::SubPacket> sends;
    if (mobSkill)
    {
        bahamut::map::MobSkillListCatalog skillLists;
        skillLists.Add(2U, kSkillId);
        runtime.SetMobSkillLists(std::move(skillLists));
        bahamut::map::BattleCommandSpec spec;
        spec.commandType   = bahamut::map::BattleCommandType::WeaponSkill;
        spec.scriptName    = "actions/mobskills/default";
        spec.animationId   = 0x13004000U;
        spec.recastSeconds = 3U;
        spec.castTimeMs    = 1000U;
        spec.range         = 6U;
        spec.rangeHeight   = 10U;
        runtime.BattleCommands().Register(kSkillId, spec);
        mob.skillListId   = 2U;
        mob.combatDelayMs = 3000U;
        mob.activeBattleCommand.MarkAttacked(3000U);
        for (const std::uint64_t at : { 4000ULL, 4999ULL, 5000ULL })
        {
            const auto tick = runtime.TickMobAt(kMobId, at);
            REQUIRE(tick.Succeeded());
            sends.insert(sends.end(), tick.clientSends.begin(), tick.clientSends.end());
        }
    }
    else
    {
        mob.combatDelayMs  = 4200U;
        mob.lastTickMillis = 2900;
        const auto tick    = runtime.TickMobAt(kMobId, 4200U);
        REQUIRE(tick.Succeeded());
        sends = tick.clientSends;
    }

    StoneskinHit hit;
    hit.hpLost = hpBefore - player->character->parameters.hp;
    for (const bahamut::protocol::SubPacket& packet : sends)
    {
        using namespace bahamut::protocol::map;
        const bool x01 = HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01);
        const bool x10 = HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX10);
        if ((!x01 && !x10) || ReadUInt32At(packet.payload, kCommandResultSourceActorOffset) != kMobId)
        {
            continue;
        }
        if (mobSkill && ReadUInt16At(packet.payload, kCommandResultCommandIdOffset) != kSkillId)
        {
            continue;
        }
        const auto target = ReadUInt32At(packet.payload, x10 ? kCommandResultX10TargetIdsOffset : kCommandResultX01TargetIdOffset);
        if (target == 0x100U)
        {
            hit.rowAmount = ReadUInt16At(packet.payload, x10 ? kCommandResultX10AmountsOffset : kCommandResultX01AmountOffset);
        }
    }
    return hit;
}

} // namespace

TEST_CASE("Stoneskin without Vengeance shows the damage taken on mob auto-attacks and skills", "[map][mob][stoneskin][map-runtime-mob]")
{
    const bool mobSkill = GENERATE(false, true);
    CAPTURE(mobSkill);
    // A partial soak leaves 588; a larger shield absorbs the whole hit.
    const StoneskinHit partial = RunStoneskinHit(100, mobSkill);
    REQUIRE(partial.rowAmount.has_value());
    CHECK(partial.hpLost == 588U);
    CHECK(*partial.rowAmount == partial.hpLost);
    const StoneskinHit full = RunStoneskinHit(1000, mobSkill);
    REQUIRE(full.rowAmount.has_value());
    CHECK(full.hpLost == 0U);
    CHECK(*full.rowAmount == 0U);
}

TEST_CASE("A Vengeance counter generates no enmity and no TP on the attacker", "[map][mob][vengeance][map-runtime-mob]")
{
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
    auto& [characterFixture, zoneRegistry, luaRuntime, runtime] = primed;
    const VengeanceSwing swing                                  = RunVengeanceSwing(runtime, luaRuntime, 0);

    REQUIRE(swing.mob->hp == 5000U - 345U);
    const std::optional<double> enmity = swing.mob->enmity.EnmityForEntity(0x100);
    REQUIRE(enmity.has_value());
    CHECK(*enmity == 100.0);
    // The swing's own 300 TP is all the mob holds.
    CHECK(swing.mob->tp == 300U);
}

TEST_CASE("Vengeance on a mob halves the hit and counters the player", "[map][mob][vengeance][map-runtime-mob]")
{
    PrimedMapRuntime<FakeMapLuaRuntime> primed(MakeCharacter());
    bahamut::map::MapRuntime&           runtime = primed.runtime;
    bahamut::map::MapSession*           player  = runtime.Sessions().GetSession(0x100);
    REQUIRE(player != nullptr);
    player->character->parameters.hp             = 2000;
    player->character->parameters.hpMax          = 2000;
    player->character->parameters.mainSkillLevel = 30;

    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(kVengeanceMobId);
    mob.actorId                 = kVengeanceMobId;
    mob.classId                 = 2201407;
    mob.zoneId                  = 23001;
    mob.level                   = 30;
    mob.hpMax                   = 5000;
    mob.hp                      = 5000;
    mob.position                = { 2.000, 0.000, 0.000, 0.000 };
    mob.isHostile               = true;
    bahamut::map::StatusEffect vengeance;
    vengeance.id = bahamut::map::ToEffectId(223250U);
    mob.statusEffects.Add(vengeance);

    const bahamut::map::MapMobDamageResult hit =
        runtime.DamageMob(kVengeanceMobId, 0x100, 100U, bahamut::map::DamageActionType::AutoAttack, false, 1U);
    REQUIRE(hit.Succeeded());
    CHECK(mob.hp == 5000U - 50U);
    CHECK(player->character->parameters.hp == 2000U - 51U);
    CHECK(player->character->parameters.tp == 0U);
}

TEST_CASE("Spikes retaliation ships the counter row shape without animation 30350", "[map][mob][retaliation][map-runtime-mob]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;
    bahamut::map::MapSession* player  = runtime.Sessions().GetSession(0x100);
    REQUIRE(player != nullptr);
    player->character->parameters.hp             = 2000;
    player->character->parameters.hpMax          = 2000;
    player->character->parameters.mainSkillLevel = 30;

    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(kVengeanceMobId);
    mob.actorId                 = kVengeanceMobId;
    mob.classId                 = 2201407;
    mob.zoneId                  = 23001;
    mob.level                   = 30;
    mob.hpMax                   = 5000;
    mob.hp                      = 5000;
    mob.position                = { 2.000, 0.000, 0.000, 0.000 };
    mob.isHostile               = true;
    mob.mobModifiers[52U]       = 40;

    const bahamut::map::MapMobDamageResult hit =
        runtime.DamageMob(kVengeanceMobId, 0x100, 100U, bahamut::map::DamageActionType::AutoAttack, false, 1U);
    REQUIRE(hit.Succeeded());
    std::size_t rows = 0U;
    const auto  row  = FindResultFrom(hit.clientSends, 0x100U, rows);
    REQUIRE(rows == 1U);
    REQUIRE(row.has_value());
    // The row rides the attacker's result and targets the holder.
    CHECK(ReadUInt32At(row->payload, bahamut::protocol::map::kCommandResultAnimationOffset) == 0U);
    CHECK(ReadUInt32At(row->payload, bahamut::protocol::map::kCommandResultX01TargetIdOffset) == kVengeanceMobId);
    CHECK(ReadUInt16At(row->payload, bahamut::protocol::map::kCommandResultX01AmountOffset) == 40U);
    CHECK(ReadUInt16At(row->payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == 30379U);
    CHECK(ReadUInt32At(row->payload, bahamut::protocol::map::kCommandResultX01EffectIdOffset) == 0x48000200U);
    CHECK(player->character->parameters.hp == 2000U - 40U);
}

TEST_CASE("Ifrit readies debit their catalog TP cost", "[map][mob][tp][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter(152U), { 152U });
    auto& [character, zones, lua, runtime] = primed;
    auto* player                           = runtime.Sessions().GetSession(0x100);
    REQUIRE(player != nullptr);
    REQUIRE(player->character);
    player->character->parameters.hp = player->character->parameters.hpMax = 1000;
    player->character->position                                            = { 0, 0, 0, 0 };

    auto skillRows = LoadMobSkillsList();
    for (const std::uint32_t id : { 23362U, 23363U, 23364U, 23367U, 23368U, 23408U, 23409U })
    {
        CAPTURE(id);
        const auto row = std::find_if(skillRows.begin(), skillRows.end(), [id](const MobSkill& entry)
                                      {
                                          return entry.id == id;
                                      });
        REQUIRE(row != skillRows.end());
        CHECK(row->battle.tpCost == 500U);
    }
    const auto vulcanBurst = std::find_if(skillRows.begin(), skillRows.end(), [](const MobSkill& entry)
                                          {
                                              return entry.id == 23362U;
                                          });
    REQUIRE(vulcanBurst != skillRows.end());
    REQUIRE(runtime.BattleCommands().Register(23362U, vulcanBurst->battle));
    MobSkillListCatalog lists;
    lists.Add(93U, 23362U);
    runtime.SetMobSkillLists(std::move(lists));

    constexpr std::uint32_t actor = 0x400B0094;
    auto&                   mob   = runtime.Mobs().GetOrCreate(actor);
    mob.actorId                   = actor;
    mob.classId                   = 2105313U;
    mob.poolId                    = 101119U;
    mob.battleNpcId               = 152457U;
    mob.currentJob                = 2U;
    mob.level                     = 47U;
    mob.zoneId                    = player->character->currentZoneId;
    mob.hp = mob.hpMax = 500U;
    mob.position = mob.homePosition = { 2, 0, 0, 0 };
    mob.isHostile                   = true;
    mob.skillListId                 = 93;
    mob.combatDecisionDraw          = []
    {
        return 0.0;
    };
    mob.combatDelayMs  = 100000U;
    mob.currentAIState = MobAIState::Engaged;
    mob.enmity.AddEnmity(player->character->id, 100.0);
    mob.activeBattleCommand.MarkAttacked(1000);

    SECTION("Vulcan Burst at 1000 TP leaves 500")
    {
        mob.tp = 1000U;
        REQUIRE(runtime.TickMobAt(actor, 1000).Succeeded());
        REQUIRE(mob.activeSkillRequest);
        CHECK(mob.activeSkillRequest->nominalTpQuote == 500U);
        REQUIRE(runtime.TickMobAt(actor, 1000U + vulcanBurst->battle.castTimeMs).Succeeded());
        REQUIRE(lua.requests.size() == 1U);
        CHECK(lua.requests.front().commandId == 23362U);
        CHECK(mob.tp == 500U);
    }
    SECTION("Vulcan Burst below 500 TP is not readied")
    {
        mob.tp = 499U;
        REQUIRE(runtime.TickMobAt(actor, 1000).Succeeded());
        CHECK_FALSE(mob.activeSkillRequest);
        CHECK(mob.tp == 499U);
    }
}

TEST_CASE("ambient mob HP medians follow the level curve", "[map][mob][data][map-runtime-mob]")
{
    using namespace bahamut::map;
    const data::Population& population = bahamut::test::ProductionMapStaticData()->population;
    const auto              loaded     = QueryAmbientMobs{ population }.GetAmbientMobRows();
    REQUIRE(loaded.Succeeded());
    const auto spawns = BuildAmbientMobSpawns(loaded.rows, {}, bahamut::test::ProductionZoneRegistry());
    REQUIRE(spawns.size() == loaded.rows.size());

    // Race ids that carry a family HP multiplier; the curve is exact only for
    // the remaining pools.
    constexpr std::array<std::uint32_t, 12> familyRaces = { 1057, 1040, 1059, 1027, 1025, 1065, 1014, 1041, 1103, 1058, 1036, 1037 };
    const auto                              meaningful  = [](const std::optional<std::uint32_t> value)
    {
        return value.has_value() && *value > 1U;
    };

    std::map<std::uint16_t, std::vector<std::uint16_t>> hpByLevel;
    for (const AmbientMobSpawn& spawn : spawns)
    {
        if (spawn.isNotorious || meaningful(spawn.poolOverrides.hp) ||
            spawn.placementHpOverride > 1U || spawn.groupHpOverride > 1U ||
            std::find(familyRaces.begin(), familyRaces.end(), spawn.mobRaceId) != familyRaces.end())
        {
            continue;
        }
        hpByLevel[spawn.level].push_back(spawn.parameters.hpMax);
    }
    const auto median = [&hpByLevel](const std::uint16_t level)
    {
        auto it = hpByLevel.find(level);
        REQUIRE(it != hpByLevel.end());
        std::vector<std::uint16_t>& values = it->second;
        std::sort(values.begin(), values.end());
        return static_cast<double>(values[values.size() / 2U]);
    };

    struct Anchor
    {
        std::uint16_t level;
        double        expected;
    };

    constexpr std::array<Anchor, 6> anchors = { {
        { 8, 141.0 },
        { 11, 193.0 },
        { 17, 338.0 },
        { 25, 565.0 },
        { 30, 785.0 },
        { 31, 839.0 },
    } };
    for (const Anchor& anchor : anchors)
    {
        INFO("level " << anchor.level);
        CHECK(std::abs(median(anchor.level) - anchor.expected) <= anchor.expected * 0.01);
    }
}

TEST_CASE("pools keyed to a race by name spawn with the family HP multiplier", "[map][mob][data][map-runtime-mob]")
{
    using namespace bahamut::map;
    const data::Population& population = bahamut::test::ProductionMapStaticData()->population;
    const auto              loaded     = QueryAmbientMobs{ population }.GetAmbientMobRows();
    REQUIRE(loaded.Succeeded());
    const auto spawns = BuildAmbientMobSpawns(loaded.rows, {}, bahamut::test::ProductionZoneRegistry());

    const auto& hare = population.pools.at("dew_hare_1134");
    REQUIRE(hare.mobRaceId.value_or(0U) == 1040U);
    std::size_t checked = 0;
    for (const AmbientMobSpawn& spawn : spawns)
    {
        if (spawn.poolId == hare.id)
        {
            CHECK(spawn.level == 41U);
            // floor(1622 * 1.2) at the Lv41 anchor.
            CHECK(spawn.parameters.hpMax == 1946U);
            ++checked;
        }
    }
    CHECK(checked > 0U);
}

TEST_CASE("dodo and diremite pools spawn with their family HP multiplier", "[map][mob][data][map-runtime-mob]")
{
    using namespace bahamut::map;
    const data::Population& population = bahamut::test::ProductionMapStaticData()->population;
    const auto              loaded     = QueryAmbientMobs{ population }.GetAmbientMobRows();
    REQUIRE(loaded.Succeeded());
    const auto spawns = BuildAmbientMobSpawns(loaded.rows, {}, bahamut::test::ProductionZoneRegistry());

    struct Family
    {
        std::string_view pool;
        std::uint32_t    raceId;
        double           multiplier;
    };

    for (const Family& family : { Family{ "dodo_1063", 1036U, 1.2 },
                                  Family{ "fat_dodo_1020", 1036U, 1.2 },
                                  Family{ "cockatrice_1318", 1036U, 1.2 },
                                  Family{ "diremite_1307", 1037U, 0.92 },
                                  Family{ "dwarf_diremite_1121", 1037U, 0.92 } })
    {
        CAPTURE(family.pool);
        const auto& pool = population.pools.at(std::string(family.pool));
        REQUIRE(pool.mobRaceId.value_or(0U) == family.raceId);
        std::size_t checked = 0;
        for (const AmbientMobSpawn& spawn : spawns)
        {
            if (spawn.poolId != pool.id || spawn.isNotorious || spawn.placementHpOverride > 1U ||
                spawn.groupHpOverride > 1U || (spawn.poolOverrides.hp.has_value() && *spawn.poolOverrides.hp > 1U))
            {
                continue;
            }
            const auto base = ResolveMobSpawnParameters(spawn.level, {}, 0, 0, 0, 0, false, false, 0U, 0U, 0U);
            REQUIRE(base.has_value());
            CHECK(spawn.mobRaceId == family.raceId);
            // The family multiplier applies to the unrounded curve, so the
            // product of the rounded base can sit one point low.
            const auto floorHp = static_cast<std::uint16_t>(std::floor(base->hpMax * family.multiplier));
            CHECK(spawn.parameters.hpMax >= floorHp);
            CHECK(spawn.parameters.hpMax <= floorHp + 1U);
            ++checked;
        }
        CHECK(checked > 0U);
    }
}

TEST_CASE("a runtime ambient spawn keeps the pool race family HP", "[map][mob][data][map-runtime-mob]")
{
    using namespace bahamut::map;
    const data::Population& population = bahamut::test::ProductionMapStaticData()->population;
    const auto              loaded     = QueryAmbientMobs{ population }.GetAmbientMobRows();
    REQUIRE(loaded.Succeeded());
    const ZoneRegistry& zones    = bahamut::test::ProductionZoneRegistry();
    auto                spawns   = BuildAmbientMobSpawns(loaded.rows, {}, zones);
    const std::uint32_t harePool = population.pools.at("dew_hare_1134").id;
    const auto          found    = std::find_if(spawns.begin(), spawns.end(), [harePool](const AmbientMobSpawn& spawn)
                                                {
                                        return spawn.poolId == harePool;
                                                });
    REQUIRE(found != spawns.end());
    AmbientMobSpawn hare = *found;
    REQUIRE(hare.mobRaceId == 1040U);

    SeededMapRuntime runtime(zones);
    runtime.SetAmbientMobSpawns({ hare });
    const MobState* mob = runtime.Mobs().Get(hare.spawn.actorId);
    REQUIRE(mob != nullptr);
    // Rat family 1.2 over the base curve at the rolled level: floor(1622 * 1.2)
    // at Lv41 and floor(1726.12 * 1.2) at Lv42.
    CHECK(mob->mobRaceId == 1040U);
    REQUIRE((mob->level == 41U || mob->level == 42U));
    CHECK(mob->hpMax == (mob->level == 41U ? 1946U : 2071U));
    CHECK(mob->hp == mob->hpMax);
}

TEST_CASE("a runtime ambient spawn carries its authored modifier rows", "[map][mob][data][map-runtime-mob]")
{
    using namespace bahamut::map;
    const data::Population& population = bahamut::test::ProductionMapStaticData()->population;
    const auto              loaded     = QueryAmbientMobs{ population }.GetAmbientMobRows();
    REQUIRE(loaded.Succeeded());
    const ZoneRegistry& zones    = bahamut::test::ProductionZoneRegistry();
    auto                spawns   = BuildAmbientMobSpawns(loaded.rows, {}, zones);
    const std::uint32_t harePool = population.pools.at("dew_hare_1134").id;
    const auto          found    = std::find_if(spawns.begin(), spawns.end(), [harePool](const AmbientMobSpawn& candidate)
                                                {
                                        return candidate.poolId == harePool;
                                                });
    REQUIRE(found != spawns.end());
    AmbientMobSpawn spawn = *found;
    CHECK(spawn.modifiers.empty());

    // Normal rows enter the mob's modifier store, mob-modifier rows their
    // native field. A mob-modifier id without a native home is not applied.
    const auto pools = data::pools::Dataset::Decode(R"yaml(
pools:
  authored:
    id: 1
    actor_class_id: 1
    combat_delay: 4200
    modifiers:
      - {id: 49, value: 1}
      - {id: 15, value: 1, is_mob_mod: true}
      - {id: 25, value: 30, is_mob_mod: true}
      - {id: 24, value: 0, is_mob_mod: true}
)yaml");
    spawn.modifiers  = data::EffectiveModifiers(pools.at("authored"), data::mobs::Spawn{});
    REQUIRE(spawn.modifiers.size() == 4U);

    SeededMapRuntime runtime(zones);
    runtime.SetAmbientMobSpawns({ spawn });
    const MobState* mob = runtime.Mobs().Get(spawn.spawn.actorId);
    REQUIRE(mob != nullptr);
    CHECK(mob->mobModifiers == std::unordered_map<std::uint32_t, std::int32_t>{ { 49U, 1 } });
    CHECK(mob->noMove);
    CHECK_FALSE(mob->noLink);
    CHECK(mob->linkRadiusYalms == kDefaultMobLinkRadiusYalms);
}

TEST_CASE("a mob with the refresh modifier regains MP each 3 s pulse", "[map][mob][refresh][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;
    const auto*               player  = runtime.Sessions().GetSession(0x100U);
    const auto                setup   = [&](const std::uint32_t actorId, const bool refresh) -> MobState&
    {
        auto& mob   = runtime.Mobs().GetOrCreate(actorId);
        mob.actorId = actorId;
        mob.zoneId  = player->zoneId;
        mob.hp = mob.hpMax = 500U;
        mob.mp             = 8U;
        mob.mpMax          = 10U;
        mob.isHostile = mob.isAttackable = true;
        mob.noAutoAttack                 = true;
        mob.position                     = player->character->position;
        if (refresh)
        {
            mob.mobModifiers[49U] = 1;
        }
        return mob;
    };
    auto& refreshed = setup(0x400B0021U, true);
    auto& plain     = setup(0x400B0022U, false);

    runtime.TickMobMaintenance(1000U);
    CHECK(refreshed.mp == 9U);
    runtime.TickMobMaintenance(2000U);
    CHECK(refreshed.mp == 9U);
    runtime.TickMobMaintenance(4000U);
    CHECK(refreshed.mp == 10U);
    runtime.TickMobMaintenance(7000U);
    CHECK(refreshed.mp == 10U);
    CHECK(plain.mp == 8U);
}

namespace
{

constexpr std::uint32_t kClaimHolderSession = 0x100U;
constexpr std::uint32_t kClaimOtherSession  = 0x200U;
constexpr std::uint32_t kClaimMobId         = 0x7C0U;
constexpr std::uint64_t kClaimHolderGroupId = bahamut::protocol::game::support::kPlayerWorkGroupFlag | kClaimHolderSession;

std::vector<std::uint8_t> ClaimHexBytes(const std::string_view hex)
{
    std::vector<std::uint8_t> bytes;
    for (std::size_t index = 0U; index + 1U < hex.size(); index += 2U)
    {
        bytes.push_back(static_cast<std::uint8_t>(std::stoul(std::string(hex.substr(index, 2U)), nullptr, 16)));
    }
    return bytes;
}

bool IsClaimOccupancy(
    const bahamut::protocol::SubPacket& packet,
    const std::uint32_t                 sessionId,
    const std::uint64_t                 occupyingGroupId)
{
    return packet.header.targetId == sessionId &&
           HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetOccupancyGroup) &&
           packet.payload.size() == 0x40U &&
           (ReadUInt64At(packet.payload, 0x00) >> 32U) == (bahamut::map::kMonsterGroupIdBase >> 32U) &&
           ReadUInt32At(packet.payload, 0x08) == 10002U &&
           ReadUInt64At(packet.payload, 0x10) == occupyingGroupId;
}

bool IsClaimHateType(
    const bahamut::protocol::SubPacket& packet,
    const std::uint32_t                 sessionId,
    const std::uint8_t                  hateType)
{
    return packet.header.targetId == sessionId && IsNpcHateTypeUpdate(packet, kClaimMobId, hateType);
}

bool IsClaimOpcode(
    const bahamut::protocol::SubPacket&      packet,
    const std::uint32_t                      sessionId,
    const bahamut::protocol::MapServerOpcode opcode)
{
    return packet.header.targetId == sessionId && HasOpcode(packet, opcode);
}

bool HasAnyOpcode(
    const std::vector<bahamut::protocol::SubPacket>& sends,
    const bahamut::protocol::MapServerOpcode         opcode)
{
    return std::any_of(sends.begin(), sends.end(), [opcode](const auto& packet)
                       {
                           return HasOpcode(packet, opcode);
                       });
}

template <typename Predicate>
std::ptrdiff_t ClaimIndexOf(const std::vector<bahamut::protocol::SubPacket>& sends, Predicate predicate)
{
    const auto found = std::find_if(sends.begin(), sends.end(), predicate);
    return found == sends.end() ? -1 : found - sends.begin();
}

template <typename Predicate>
std::size_t ClaimCountOf(const std::vector<bahamut::protocol::SubPacket>& sends, Predicate predicate)
{
    return static_cast<std::size_t>(std::count_if(sends.begin(), sends.end(), predicate));
}

struct ClaimFixture
{
    std::vector<bahamut::test::TestChar> characters;
    bahamut::map::ZoneRegistry           zones = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime       runtime{ zones };
    bahamut::map::MapSession*            holder = nullptr;
    bahamut::map::MapSession*            other  = nullptr;

    explicit ClaimFixture(const bool otherSeesMob = true)
    {
        characters.push_back(bahamut::test::TestChar::Create(MakeCharacter()));
        PrimeLoggedInRuntime(runtime);
        PrimeSecondSession(characters, runtime, kClaimOtherSession);
        holder = runtime.Sessions().GetSession(kClaimHolderSession);
        other  = runtime.Sessions().GetSession(kClaimOtherSession);
        REQUIRE((holder != nullptr && holder->character.has_value()));
        REQUIRE((other != nullptr && other->character.has_value()));
        for (bahamut::map::MapSession* session : { holder, other })
        {
            session->character->parameters.hpMax = 2000U;
            session->character->parameters.hp    = 2000U;
            session->zoneInComplete              = true;
            // The claim audience is the zone's registered players.
            const bahamut::map::ZoneInPlan plan = bahamut::map::PlanLoginZoneIn(*session, zones);
            REQUIRE(plan.Succeeded());
            REQUIRE(runtime.Players().AddOrMovePlayer(*session, plan).Succeeded());
        }

        bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(kClaimMobId);
        mob.actorId                 = kClaimMobId;
        mob.classId                 = 2201407;
        mob.zoneId                  = holder->zoneId;
        mob.isHostile               = true;
        mob.hpMax                   = 500;
        mob.hp                      = 500;
        mob.position                = holder->character->position;
        mob.position.x += 1.0;
        mob.homePosition   = mob.position;
        mob.currentAIState = bahamut::map::MobAIState::Idle;
        holder->streamedActorIds.push_back(kClaimMobId);
        if (otherSeesMob)
        {
            other->streamedActorIds.push_back(kClaimMobId);
        }
    }

    bahamut::map::MobState& Mob()
    {
        return runtime.Mobs().GetOrCreate(kClaimMobId);
    }

    bahamut::map::MapMobDamageResult HolderHits(const std::uint32_t amount = 10U)
    {
        return runtime.DamageMob(kClaimMobId, holder->character->id, amount);
    }
};

} // namespace

// Capture evidence: xivl-captures:derived/payload_samples.json#s2c.0x0187,
// combat_autoattack.pcapng samples 0 (clear) and 1 (set); layout rows at
// derived/payload_layouts.json#s2c.0x0187 offsets 0x00, 0x08, 0x10, 0x18.
TEST_CASE("SetOccupancyGroup bytes match the retail engage capture", "[map][mob][claim][protocol][map-runtime-mob]")
{
    const std::vector<std::uint8_t> retailClear = ClaimHexBytes(
        "f625000000008026"
        "12270000"
        "00000000"
        "0000000000000000"
        "ffffffff"
        "000000000000000000000000000000000000000000000000000000000000000000000000");
    const std::vector<std::uint8_t> retailSet = ClaimHexBytes(
        "f625000000008026"
        "12270000"
        "00000000"
        "ace9770000000080"
        "ffffffff"
        "000000000000000000000000000000000000000000000000000000000000000000000000");

    const auto clear = bahamut::protocol::map::BuildSetOccupancyGroupPacket(
        0x100U, 0x26800000000025F6ULL, 10002U, 0U);
    const auto set = bahamut::protocol::map::BuildSetOccupancyGroupPacket(
        0x100U, 0x26800000000025F6ULL, 10002U, 0x800000000077E9ACULL);
    REQUIRE(clear.has_value());
    REQUIRE(set.has_value());
    CHECK(HasOpcode(*clear, bahamut::protocol::MapServerOpcode::SetOccupancyGroup));
    CHECK(clear->payload == retailClear);
    CHECK(set->payload == retailSet);
}

TEST_CASE("engaging an unclaimed mob sends the occupancy before hateType 3", "[map][mob][claim][map-runtime-mob]")
{
    ClaimFixture fixture;
    const auto   hit = fixture.HolderHits();
    REQUIRE(hit.Succeeded());
    const auto& sends = hit.clientSends;

    const std::ptrdiff_t header  = ClaimIndexOf(sends, [](const auto& packet)
                                                {
                                                   return IsClaimOpcode(packet, kClaimHolderSession, bahamut::protocol::MapServerOpcode::GroupHeader);
                                                });
    const std::ptrdiff_t clear   = ClaimIndexOf(sends, [](const auto& packet)
                                                {
                                                  return IsClaimOccupancy(packet, kClaimHolderSession, 0U);
                                                });
    const std::ptrdiff_t set     = ClaimIndexOf(sends, [](const auto& packet)
                                                {
                                                return IsClaimOccupancy(packet, kClaimHolderSession, kClaimHolderGroupId);
                                                });
    const std::ptrdiff_t claimed = ClaimIndexOf(sends, [](const auto& packet)
                                                {
                                                    return IsClaimHateType(packet, kClaimHolderSession, 3U);
                                                });
    CHECK(header >= 0);
    CHECK(header < clear);
    CHECK(clear < set);
    CHECK(set < claimed);
    CHECK(ClaimCountOf(sends, [](const auto& packet)
                       {
                           return IsClaimOccupancy(packet, kClaimHolderSession, 0U) ||
                                  IsClaimOccupancy(packet, kClaimHolderSession, kClaimHolderGroupId);
                       }) == 2U);
    CHECK(ClaimCountOf(sends, [](const auto& packet)
                       {
                           return IsClaimHateType(packet, kClaimHolderSession, 3U);
                       }) == 1U);
    // Once a player claims the mob, the unclaimed engaged plate never shows.
    CHECK(ClaimCountOf(sends, [](const auto& packet)
                       {
                           return IsNpcHateTypeUpdate(packet, kClaimMobId, 2U);
                       }) == 0U);
    // The inline result belongs to the attacker alone.
    CHECK(ClaimCountOf(sends, [](const auto& packet)
                       {
                           return packet.header.targetId == kClaimOtherSession;
                       }) == 0U);

    const bahamut::map::MobState* mob = fixture.runtime.Mobs().Get(kClaimMobId);
    REQUIRE((mob != nullptr && mob->claim.has_value()));
    CHECK(mob->claim->holderActorId == fixture.holder->character->id);
    CHECK(mob->claim->occupyingGroupId == kClaimHolderGroupId);
}

TEST_CASE("the tick shows the claim to other viewers once", "[map][mob][claim][map-runtime-mob]")
{
    ClaimFixture fixture;
    REQUIRE(fixture.HolderHits().Succeeded());

    const auto tick = fixture.runtime.TickMobAt(kClaimMobId, 1000U);
    CHECK(tick.Succeeded());
    const auto& sends   = tick.clientSends;
    const auto  clear   = ClaimIndexOf(sends, [](const auto& packet)
                                       {
                                        return IsClaimOccupancy(packet, kClaimOtherSession, 0U);
                                       });
    const auto  set     = ClaimIndexOf(sends, [](const auto& packet)
                                       {
                                      return IsClaimOccupancy(packet, kClaimOtherSession, kClaimHolderGroupId);
                                       });
    const auto  claimed = ClaimIndexOf(sends, [](const auto& packet)
                                       {
                                          return IsClaimHateType(packet, kClaimOtherSession, 3U);
                                       });
    CHECK(clear >= 0);
    CHECK(clear < set);
    CHECK(set < claimed);
    // The attacker already has the claim; nothing repeats for them.
    CHECK(ClaimCountOf(sends, [](const auto& packet)
                       {
                           return packet.header.targetId == kClaimHolderSession &&
                                  (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetOccupancyGroup) ||
                                   HasOpcode(packet, bahamut::protocol::MapServerOpcode::GroupHeader));
                       }) == 0U);

    const auto again = fixture.runtime.TickMobAt(kClaimMobId, 2000U);
    CHECK(ClaimCountOf(again.clientSends, [](const auto& packet)
                       {
                           return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetOccupancyGroup);
                       }) == 0U);
}

TEST_CASE("a player who streams the mob after the engage receives the current claim", "[map][mob][claim][map-runtime-mob]")
{
    ClaimFixture fixture(false);
    REQUIRE(fixture.HolderHits().Succeeded());
    const auto unseen = fixture.runtime.TickMobAt(kClaimMobId, 1000U);
    CHECK(ClaimCountOf(unseen.clientSends, [](const auto& packet)
                       {
                           return packet.header.targetId == kClaimOtherSession;
                       }) == 0U);

    fixture.other->streamedActorIds.push_back(kClaimMobId);
    const auto resync = fixture.runtime.TickMobAt(kClaimMobId, 2000U);
    CHECK(ClaimIndexOf(resync.clientSends, [](const auto& packet)
                       {
                           return IsClaimOccupancy(packet, kClaimOtherSession, kClaimHolderGroupId);
                       }) >= 0);
    CHECK(ClaimIndexOf(resync.clientSends, [](const auto& packet)
                       {
                           return IsClaimHateType(packet, kClaimOtherSession, 3U);
                       }) >= 0);
}

TEST_CASE("seamless resync resends a visible mob claim once in packet order", "[map][mob][claim][seamless][map-runtime-mob]")
{
    const bool   claimed = GENERATE(false, true);
    ClaimFixture fixture;
    static_cast<void>(fixture.zones.AddZone(MakeZone(24002U)));

    bahamut::map::SeamlessBoundary boundary;
    boundary.id           = 17U;
    boundary.regionId     = 101U;
    boundary.zoneId1      = 23001U;
    boundary.zoneId2      = 24002U;
    boundary.zone1Box     = { 0.0, 0.0, 10.0, 10.0 };
    boundary.zone2Box     = { 20.0, 20.0, 30.0, 30.0 };
    boundary.mergeBox     = { 10.0, 10.0, 20.0, 20.0 };
    const auto boundaries = MakeSeamlessBoundaryRegistry({ boundary });
    fixture.runtime.Movement().SetSeamlessBoundaryRegistry(boundaries);

    const auto sendPosition = [&fixture](const float coordinate)
    {
        const auto position = BuildPositionUpdatePacket(
            kClaimOtherSession, coordinate, 0.0F, coordinate, 0.0F, 2U);
        REQUIRE(position.has_value());
        const auto bytes = MakeStream({ *position });
        REQUIRE(bytes.has_value());
        return fixture.runtime.ProcessClientPacketStream(*bytes);
    };
    REQUIRE(sendPosition(5.0F).Succeeded());
    if (claimed)
    {
        REQUIRE(fixture.HolderHits().Succeeded());
        REQUIRE(fixture.runtime.TickMobAt(kClaimMobId, 1000U).Succeeded());
        REQUIRE(fixture.Mob().claim.has_value());
        REQUIRE(fixture.Mob().claim->viewers.size() == 2U);
    }

    for (const float destination : { 25.0F, 5.0F })
    {
        const auto changesBefore = fixture.other->seamlessZoneChangeCount;
        const auto crossing      = sendPosition(destination);
        REQUIRE(crossing.Succeeded());
        REQUIRE(fixture.other->seamlessZoneChangeCount == changesBefore + 1U);
        const auto& sends = crossing.clientSends;
        const auto  clear = [](const auto& packet)
        {
            return IsClaimOccupancy(packet, kClaimOtherSession, 0U);
        };
        const auto set = [](const auto& packet)
        {
            return IsClaimOccupancy(packet, kClaimOtherSession, kClaimHolderGroupId);
        };
        const auto enmity = [](const auto& packet)
        {
            return IsClaimHateType(packet, kClaimOtherSession, 3U);
        };
        CHECK(ClaimCountOf(sends, clear) == (claimed ? 1U : 0U));
        CHECK(ClaimCountOf(sends, set) == (claimed ? 1U : 0U));
        CHECK(ClaimCountOf(sends, enmity) == (claimed ? 1U : 0U));
        if (claimed)
        {
            CHECK(ClaimIndexOf(sends, clear) < ClaimIndexOf(sends, set));
            CHECK(ClaimIndexOf(sends, set) < ClaimIndexOf(sends, enmity));
            CHECK(fixture.Mob().claim->viewers.size() == 2U);
        }
        CHECK_FALSE(HasActorOpcode(sends, bahamut::protocol::MapServerOpcode::AddActor, kClaimMobId));
        CHECK(ClaimCountOf(sends, [](const auto& packet)
                           {
                               return IsClaimOccupancy(packet, kClaimHolderSession, 0U) ||
                                      IsClaimOccupancy(packet, kClaimHolderSession, kClaimHolderGroupId) ||
                                      IsClaimHateType(packet, kClaimHolderSession, 3U);
                           }) == 0U);
    }

    if (claimed)
    {
        const auto tick = fixture.runtime.TickMobAt(kClaimMobId, 2000U);
        REQUIRE(tick.Succeeded());
        CHECK(ClaimCountOf(tick.clientSends, [](const auto& packet)
                           {
                               return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetOccupancyGroup);
                           }) == 0U);
    }
}

TEST_CASE("the monster group init reply names the mob as owner", "[map][mob][claim][map-runtime-mob]")
{
    ClaimFixture fixture;
    REQUIRE(fixture.HolderHits().Succeeded());

    // The client echoes the full 64-bit group id.
    const std::uint64_t groupId = fixture.Mob().monsterGroupId;
    REQUIRE((groupId >> 32U) == (bahamut::map::kMonsterGroupIdBase >> 32U));
    const auto request = BuildGroupWorkUpdatePacket(kClaimHolderSession, groupId, "/_init");
    REQUIRE(request.has_value());
    const auto bytes = MakeStream({ *request });
    REQUIRE(bytes.has_value());
    const bahamut::map::MapRuntimeResult reply = fixture.runtime.ProcessClientPacketStream(*bytes);
    REQUIRE(reply.Succeeded());
    REQUIRE(reply.clientSends.size() == 1U);
    const bahamut::protocol::SubPacket& init = reply.clientSends.front();
    CHECK(HasOpcode(init, bahamut::protocol::MapServerOpcode::SynchGroupWorkValues));
    CHECK(ReadUInt64At(init.payload, 0x00) == groupId);
    const std::uint32_t ownerPropertyId = bahamut::hash::MurmurHash2("partyGroupWork._globalTemp.owner");
    CHECK(ReadUInt8At(init.payload, 0x09) == 8);
    CHECK(ReadUInt32At(init.payload, 0x0A) == ownerPropertyId);
    CHECK(ReadUInt64At(init.payload, 0x0E) == static_cast<std::uint64_t>(kClaimMobId) << 32U);

    // A viewer that never saw the claim gets no reply.
    const auto otherRequest = BuildGroupWorkUpdatePacket(kClaimOtherSession, groupId, "/_init");
    REQUIRE(otherRequest.has_value());
    const auto otherBytes = MakeStream({ *otherRequest });
    REQUIRE(otherBytes.has_value());
    const bahamut::map::MapRuntimeResult none = fixture.runtime.ProcessClientPacketStream(*otherBytes);
    REQUIRE(none.Succeeded());
    CHECK(none.clientSends.empty());

    // An id that differs only in the top byte names no group.
    const auto maskedRequest = BuildGroupWorkUpdatePacket(kClaimHolderSession, groupId ^ (0xFFULL << 56U), "/_init");
    REQUIRE(maskedRequest.has_value());
    const auto maskedBytes = MakeStream({ *maskedRequest });
    REQUIRE(maskedBytes.has_value());
    const bahamut::map::MapRuntimeResult masked = fixture.runtime.ProcessClientPacketStream(*maskedBytes);
    REQUIRE(masked.Succeeded());
    CHECK(masked.clientSends.empty());
}

TEST_CASE("the claim covers the holder party", "[map][mob][claim][map-runtime-mob]")
{
    ClaimFixture                     fixture;
    constexpr std::uint64_t          kPartyGroupId = 0x4000000000001234ULL;
    const std::vector<std::uint32_t> members{ fixture.holder->character->id, fixture.other->character->id };
    fixture.holder->currentParty = bahamut::map::MapPartyState{ kPartyGroupId, fixture.holder->character->id, members };
    fixture.other->currentParty  = bahamut::map::MapPartyState{ kPartyGroupId, fixture.holder->character->id, members };

    const auto hit = fixture.HolderHits();
    REQUIRE(hit.Succeeded());
    CHECK(ClaimIndexOf(hit.clientSends, [](const auto& packet)
                       {
                           return IsClaimOccupancy(packet, kClaimHolderSession, kPartyGroupId);
                       }) >= 0);
    const bahamut::map::MobState* mob = fixture.runtime.Mobs().Get(kClaimMobId);
    REQUIRE((mob != nullptr && mob->claim.has_value()));
    CHECK(bahamut::map::MobClaimIncludes(*mob->claim, fixture.other->character->id));
}

TEST_CASE("a reset mob clears the occupancy and keeps its group", "[map][mob][claim][map-runtime-mob]")
{
    ClaimFixture fixture;
    REQUIRE(fixture.HolderHits().Succeeded());
    static_cast<void>(fixture.runtime.TickMobAt(kClaimMobId, 1000U));
    const std::uint64_t groupId = fixture.Mob().monsterGroupId;
    REQUIRE(groupId != 0U);

    fixture.Mob().enmity.Reset();
    const auto  tick  = fixture.runtime.TickMobAt(kClaimMobId, 2000U);
    const auto& sends = tick.clientSends;
    for (const std::uint32_t sessionId : { kClaimHolderSession, kClaimOtherSession })
    {
        // hateType leaves 3 before the occupancy goes, so no purple frame.
        const auto unclaimed = ClaimIndexOf(sends, [sessionId](const auto& packet)
                                            {
                                                return IsClaimHateType(packet, sessionId, 1U);
                                            });
        const auto clear     = ClaimIndexOf(sends, [sessionId](const auto& packet)
                                            {
                                            return IsClaimOccupancy(packet, sessionId, 0U);
                                            });
        CHECK(unclaimed >= 0);
        CHECK(unclaimed < clear);
    }
    CHECK_FALSE(HasAnyOpcode(sends, bahamut::protocol::MapServerOpcode::DeleteGroup));
    const bahamut::map::MobState* mob = fixture.runtime.Mobs().Get(kClaimMobId);
    REQUIRE(mob != nullptr);
    CHECK_FALSE(mob->claim.has_value());
    CHECK(mob->monsterGroupId == groupId);

    // A re-engage sets the occupancy on the group it kept.
    fixture.Mob().currentAIState = bahamut::map::MobAIState::Idle;
    const auto again             = fixture.HolderHits();
    REQUIRE(again.Succeeded());
    CHECK(fixture.Mob().monsterGroupId == groupId);
    CHECK_FALSE(HasAnyOpcode(again.clientSends, bahamut::protocol::MapServerOpcode::GroupHeader));
    const auto set     = ClaimIndexOf(again.clientSends, [](const auto& packet)
                                      {
                                      return IsClaimOccupancy(packet, kClaimHolderSession, kClaimHolderGroupId);
                                      });
    const auto claimed = ClaimIndexOf(again.clientSends, [](const auto& packet)
                                      {
                                          return IsClaimHateType(packet, kClaimHolderSession, 3U);
                                      });
    CHECK(ClaimCountOf(again.clientSends, [](const auto& packet)
                       {
                           return IsClaimOccupancy(packet, kClaimHolderSession, 0U);
                       }) == 0U);
    CHECK(set >= 0);
    CHECK(set < claimed);
}

TEST_CASE("the claim clears when the holder party is gone", "[map][mob][claim][map-runtime-mob]")
{
    ClaimFixture fixture;
    REQUIRE(fixture.HolderHits().Succeeded());
    static_cast<void>(fixture.runtime.TickMobAt(kClaimMobId, 1000U));

    fixture.holder->character->parameters.hp = 0U;
    const auto tick                          = fixture.runtime.TickMobAt(kClaimMobId, 2000U);
    CHECK(ClaimIndexOf(tick.clientSends, [](const auto& packet)
                       {
                           return IsClaimOccupancy(packet, kClaimOtherSession, 0U);
                       }) >= 0);
    const bahamut::map::MobState* mob = fixture.runtime.Mobs().Get(kClaimMobId);
    REQUIRE(mob != nullptr);
    CHECK_FALSE(mob->claim.has_value());
}

TEST_CASE("a kill keeps the occupancy until the corpse despawns", "[map][mob][claim][map-runtime-mob]")
{
    ClaimFixture fixture;
    REQUIRE(fixture.HolderHits().Succeeded());
    static_cast<void>(fixture.runtime.TickMobAt(kClaimMobId, 1000U));
    const std::uint64_t groupId = fixture.Mob().monsterGroupId;
    REQUIRE(groupId != 0U);

    const auto kill = fixture.runtime.DamageMob(kClaimMobId, fixture.other->character->id, 100000U);
    REQUIRE(kill.Succeeded());
    const auto tick = fixture.runtime.TickMobAt(kClaimMobId, 2000U);
    for (const auto* sends : { &kill.clientSends, &tick.clientSends })
    {
        // Clearing or deleting the group before the dead state applies paints purple.
        CHECK_FALSE(HasAnyOpcode(*sends, bahamut::protocol::MapServerOpcode::SetOccupancyGroup));
        CHECK_FALSE(HasAnyOpcode(*sends, bahamut::protocol::MapServerOpcode::DeleteGroup));
    }
    for (const std::uint32_t sessionId : { kClaimHolderSession, kClaimOtherSession })
    {
        CHECK(ClaimIndexOf(tick.clientSends, [sessionId](const auto& packet)
                           {
                               return IsClaimHateType(packet, sessionId, 4U);
                           }) >= 0);
    }
    const bahamut::map::MobState* mob = fixture.runtime.Mobs().Get(kClaimMobId);
    REQUIRE(mob != nullptr);
    CHECK_FALSE(mob->claim.has_value());
    CHECK(mob->monsterGroupId == groupId);

    // The group goes right after the corpse's 0x00CB.
    const std::uint64_t deathMillis = mob->deathMillis;
    REQUIRE(deathMillis != 0U);
    const auto despawn = fixture.runtime.TickMobAt(kClaimMobId, deathMillis + 60000U);
    const auto removed = ClaimIndexOf(despawn.clientSends, [](const auto& packet)
                                      {
                                          return HasOpcode(packet, bahamut::protocol::MapServerOpcode::RemoveActor) &&
                                                 packet.header.sourceId == kClaimMobId;
                                      });
    REQUIRE(removed >= 0);
    for (const std::uint32_t sessionId : { kClaimHolderSession, kClaimOtherSession })
    {
        const auto drop = ClaimIndexOf(despawn.clientSends, [sessionId, groupId](const auto& packet)
                                       {
                                           return IsClaimOpcode(packet, sessionId, bahamut::protocol::MapServerOpcode::DeleteGroup) &&
                                                  ReadUInt64At(packet.payload, 0x18) == groupId;
                                       });
        CHECK(drop > removed);
    }
    CHECK(fixture.runtime.Mobs().Get(kClaimMobId) == nullptr);
}

TEST_CASE("a helper linking to a claimed mob joins its group", "[map][mob][claim][link][map-runtime-mob]")
{
    AmbientCallForHelpFixture fixture(36U);
    fixture.Spawn({ 0.0, 1.0, 2.0 });
    for (const std::uint32_t actorId : fixture.actorIds)
    {
        if (std::find(fixture.session->streamedActorIds.begin(),
                      fixture.session->streamedActorIds.end(),
                      actorId) == fixture.session->streamedActorIds.end())
        {
            fixture.session->streamedActorIds.push_back(actorId);
        }
    }
    const auto engage = fixture.Engage();
    REQUIRE(engage.Succeeded());
    REQUIRE(fixture.Mob(0U).linkCount == 2U);
    REQUIRE(fixture.Mob(0U).claim.has_value());

    const std::uint64_t groupId = fixture.Mob(0U).monsterGroupId;
    REQUIRE(groupId != 0U);
    CHECK(fixture.Mob(1U).monsterGroupId == groupId);
    CHECK(fixture.Mob(2U).monsterGroupId == groupId);

    const std::uint32_t        sessionId = fixture.session->sessionId;
    std::vector<std::uint32_t> headerCounts;
    for (const auto& packet : engage.clientSends)
    {
        if (packet.header.targetId != sessionId)
        {
            continue;
        }
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::GroupHeader))
        {
            CHECK(ReadUInt64At(packet.payload, bahamut::protocol::game::support::kGroupHeaderGroupIdOffset) == groupId);
            headerCounts.push_back(
                ReadUInt32At(packet.payload, bahamut::protocol::game::support::kGroupHeaderMemberCountOffset));
        }
    }
    // Retail re-sends the header with the new member count as the pack grows.
    CHECK(headerCounts == std::vector<std::uint32_t>{ 1U, 2U, 3U });
    // One claim covers the whole pack: a single clear, and every set names the
    // holder on the shared group.
    const bahamut::map::MobClaim& claim  = *fixture.Mob(0U).claim;
    std::size_t                   clears = 0U;
    for (const auto& packet : engage.clientSends)
    {
        if (packet.header.targetId != sessionId ||
            !HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetOccupancyGroup))
        {
            continue;
        }
        CHECK(ReadUInt64At(packet.payload, 0x00) == groupId);
        const std::uint64_t occupying = ReadUInt64At(packet.payload, 0x10);
        clears += occupying == 0U ? 1U : 0U;
        CHECK((occupying == 0U || occupying == claim.occupyingGroupId));
    }
    CHECK(clears == 1U);
    for (std::size_t index = 0U; index < fixture.actorIds.size(); ++index)
    {
        const std::uint32_t actorId = fixture.actorIds[index];
        CHECK(fixture.Mob(index).claim.has_value());
        CHECK(std::any_of(engage.clientSends.begin(), engage.clientSends.end(), [sessionId, actorId](const auto& packet)
                          {
                              return packet.header.targetId == sessionId && IsNpcHateTypeUpdate(packet, actorId, 3U);
                          }));
    }
}

TEST_CASE("a kill clears the corpse's enmity icon", "[map][mob][claim][map-runtime-mob]")
{
    ClaimFixture fixture;
    REQUIRE(fixture.HolderHits().Succeeded());
    static_cast<void>(fixture.runtime.TickMobAt(kClaimMobId, 1000U));

    const auto kill = fixture.runtime.DamageMob(kClaimMobId, fixture.holder->character->id, 100000U);
    REQUIRE(kill.Succeeded());
    std::ptrdiff_t clear = -1;
    std::ptrdiff_t reset = -1;
    for (std::size_t index = 0; index < kill.clientSends.size(); ++index)
    {
        const auto& packet = kill.clientSends[index];
        if (packet.header.sourceId != kClaimMobId)
        {
            continue;
        }
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetEnmityIndicator) &&
            ReadUInt32At(packet.payload, 0x00) == bahamut::protocol::map::kSetEnmityIndicatorNoTarget)
        {
            clear = static_cast<std::ptrdiff_t>(index);
        }
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::ResetHead))
        {
            reset = static_cast<std::ptrdiff_t>(index);
        }
    }
    CHECK(clear >= 0);
    CHECK(reset > clear);
}

// Retail nail KO and removal [RCAP ifrit_fight 7750-7761, 8955-9050], packet for packet.
TEST_CASE("A retail KO sends the KO burst and fade and a double remove", "[map][mob][claim][death][map-runtime-mob]")
{
    using bahamut::protocol::MapServerOpcode;
    ClaimFixture fixture;
    REQUIRE(fixture.HolderHits().Succeeded());
    static_cast<void>(fixture.runtime.TickMobAt(kClaimMobId, 1000U));
    bahamut::map::MobState& mob = fixture.Mob();
    REQUIRE(mob.claim.has_value());
    mob.retailKo               = true;
    mob.deathStatusLossId      = 221023U;
    mob.deathTextId            = 34245U;
    mob.deathMainState         = 3U;
    mob.deathFadeAnimation     = 0x04000BB9U;
    mob.deathFadeDelayMs       = 5000U;
    mob.corpseMs               = 8000U;
    mob.subStatGuard           = 0x40U;
    mob.subStatMode            = 0x10U;
    mob.deathDelayMs           = 500U;
    const std::uint32_t killer = fixture.holder->character->id;

    const auto kill = fixture.runtime.DamageMob(kClaimMobId, killer, 100000U);
    REQUIRE(kill.Succeeded());
    REQUIRE(kill.retailKo);
    REQUIRE(kill.deathStateIndex.has_value());
    REQUIRE(kill.deathStateCount == 9U);
    const std::size_t first = *kill.deathStateIndex;
    REQUIRE(first + 9U <= kill.clientSends.size());
    const auto at = [&](const std::size_t offset) -> const bahamut::protocol::SubPacket&
    {
        return kill.clientSends[first + offset];
    };
    for (std::size_t copy = 0U; copy < 4U; ++copy)
    {
        CHECK(HasOpcode(at(copy), MapServerOpcode::SetActorSubStat));
        CHECK(at(copy).header.sourceId == kClaimMobId);
        CHECK(ReadUInt64At(at(copy).payload, 0x00) == 0x0000001000400000ULL);
    }
    CHECK(HasOpcode(at(4), MapServerOpcode::CommandResultX01));
    CHECK(at(4).header.sourceId == killer);
    CHECK(ReadUInt32At(at(4).payload, bahamut::protocol::map::kCommandResultAnimationOffset) == 0x7C000062U);
    CHECK(ReadUInt32At(at(4).payload, bahamut::protocol::map::kCommandResultX01TargetIdOffset) == kClaimMobId);
    CHECK(ReadUInt16At(at(4).payload, bahamut::protocol::map::kCommandResultX01AmountOffset) == 0U);
    CHECK(ReadUInt16At(at(4).payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == 0U);
    CHECK(ReadUInt32At(at(4).payload, bahamut::protocol::map::kCommandResultX01EffectIdOffset) == 0x28035F5FU);
    CHECK(HasOpcode(at(5), MapServerOpcode::SetActorState));
    CHECK(at(5).header.sourceId == kClaimMobId);
    CHECK(ReadUInt64At(at(5).payload, 0x00) == 0x0303U);
    CHECK(HasOpcode(at(6), MapServerOpcode::GameMessageWithoutActor1));
    CHECK(at(6).header.sourceId == kClaimMobId);
    CHECK(ReadUInt32At(at(6).payload, 0x00) == 0x5FF80001U);
    CHECK(ReadUInt16At(at(6).payload, 0x04) == 34245U);
    CHECK(ReadUInt16At(at(6).payload, 0x06) == 0x20U);
    for (std::size_t copy = 7U; copy < 9U; ++copy)
    {
        CHECK(HasOpcode(at(copy), MapServerOpcode::SetActorSpeed));
        CHECK(at(copy).header.sourceId == kClaimMobId);
        CHECK(ReadUInt32At(at(copy).payload, 0x14) == 2U);
        CHECK(ReadUInt64At(at(copy).payload, 0x18) == 0U);
        CHECK(ReadUInt32At(at(copy).payload, 0x80) == 3U);
    }
    for (std::size_t index = 0U; index < kill.clientSends.size(); ++index)
    {
        if (index >= first && index < first + 9U)
        {
            continue;
        }
        const auto& packet = kill.clientSends[index];
        if (packet.header.sourceId != kClaimMobId)
        {
            continue;
        }
        // No weapon-state companions, enmity icon clear or head reset at the kill.
        CHECK_FALSE(HasOpcode(packet, MapServerOpcode::SetActorState));
        CHECK_FALSE(HasOpcode(packet, MapServerOpcode::SetActorSubStat));
        CHECK_FALSE(HasOpcode(packet, MapServerOpcode::SetEnmityIndicator));
        CHECK_FALSE(HasOpcode(packet, MapServerOpcode::ResetHead));
    }
    CHECK(mob.pendingDeathAtMillis == 0U);

    // The claim and the enmity icon hold until the fade.
    const std::uint64_t fadeAt   = mob.deathFadeAtMillis;
    const std::uint64_t removeAt = mob.corpseRemoveAtMillis;
    REQUIRE(fadeAt != 0U);
    REQUIRE(removeAt == fadeAt + 3000U);
    const auto early = fixture.runtime.TickMobAt(kClaimMobId, fadeAt - 1U);
    CHECK_FALSE(HasAnyOpcode(early.clientSends, MapServerOpcode::ResetHead));
    CHECK_FALSE(HasAnyOpcode(early.clientSends, MapServerOpcode::Unknown0xDA));
    CHECK(ClaimIndexOf(early.clientSends, [](const auto& packet)
                       {
                           return IsNpcHateTypeUpdate(packet, kClaimMobId, 4U);
                       }) < 0);
    CHECK(fixture.Mob().claim.has_value());

    const auto                                       fade = fixture.runtime.TickMobAt(kClaimMobId, fadeAt);
    std::vector<const bahamut::protocol::SubPacket*> own;
    for (const auto& packet : fade.clientSends)
    {
        if (packet.header.sourceId == kClaimMobId)
        {
            own.push_back(&packet);
        }
    }
    REQUIRE(own.size() >= 5U);
    CHECK(HasOpcode(*own[0], MapServerOpcode::ResetHead));
    CHECK(ReadUInt64At(own[0]->payload, 0x00) == 0U);
    CHECK(HasOpcode(*own[1], MapServerOpcode::Unknown0xDA));
    CHECK(ReadUInt64At(own[1]->payload, 0x00) == 0x04000BB9U);
    CHECK(HasOpcode(*own[2], MapServerOpcode::SetEnmityIndicator));
    CHECK(own[2]->header.targetId == kClaimHolderSession);
    CHECK(ReadUInt32At(own[2]->payload, 0x00) == killer);
    CHECK(ReadUInt16At(own[2]->payload, 0x04) == 0xFFFFU);
    CHECK(HasOpcode(*own[3], MapServerOpcode::SetEnmityIndicator));
    CHECK(ReadUInt32At(own[3]->payload, 0x00) == bahamut::protocol::map::kSetEnmityIndicatorNoTarget);
    CHECK(ReadUInt16At(own[3]->payload, 0x04) == 0xFFFFU);
    for (std::size_t index = 4U; index < own.size(); ++index)
    {
        CHECK(IsNpcHateTypeUpdate(*own[index], kClaimMobId, 4U));
    }
    CHECK_FALSE(fixture.Mob().claim.has_value());

    const auto               removal = fixture.runtime.TickMobAt(kClaimMobId, removeAt);
    std::vector<std::size_t> removes;
    for (std::size_t index = 0U; index < removal.clientSends.size(); ++index)
    {
        const auto& packet = removal.clientSends[index];
        if (packet.header.sourceId == kClaimMobId)
        {
            REQUIRE(HasOpcode(packet, MapServerOpcode::RemoveActor));
            CHECK(ReadUInt64At(packet.payload, 0x00) == 0U);
            removes.push_back(index);
        }
    }
    CHECK(removes.size() == 2U);
    CHECK(fixture.runtime.Mobs().Get(kClaimMobId) == nullptr);
}

TEST_CASE("loot and experience follow the claim when another player lands the kill", "[map][mob][claim][party-loot][lua][database][map-runtime-mob]")
{
    PartyLootMobFixture fixture;
    auto&               runtime  = fixture.app.Runtime();
    const auto          selected = fixture.SelectedMobs();
    const auto          actor    = selected.front();
    runtime.SetNormalLootDraw([]
                              {
                                  return 0.0;
                              });

    std::vector<bahamut::test::TestChar> killerFixtures;
    auto                                 killerSeed = MakeCharacter(135U);
    killerSeed.id                                   = 0;
    killerSeed.name                                 = "Claim Killer";
    killerFixtures.push_back(bahamut::test::TestChar::Create(std::move(killerSeed)));
    PrimeSecondSession(killerFixtures, runtime, kClaimOtherSession);
    auto* killer = runtime.Sessions().GetSession(kClaimOtherSession);
    auto* holder = runtime.Sessions().GetSession(fixture.character.CharacterId());
    REQUIRE((killer != nullptr && killer->character.has_value()));
    REQUIRE((holder != nullptr && holder->character.has_value()));
    holder->zoneInComplete      = true;
    holder->character->position = runtime.Mobs().Get(actor)->position;
    // Experience pays nothing at level 50, so the holder sits at the mob's level.
    holder->character->classLevels.arc           = static_cast<std::uint16_t>(runtime.Mobs().Get(actor)->level);
    holder->character->parameters.mainSkillLevel = holder->character->classLevels.arc;
    holder->character->classExperience.arc       = 0;
    const auto holderExperience                  = [&]
    {
        return holder->character->classExperience.GetExperienceForClassId(bahamut::ClassId::Arc);
    };
    const auto killerExperience = [&]
    {
        return killer->character->classExperience.GetExperienceForClassId(bahamut::ClassId::Thm);
    };
    const auto holderBefore = holderExperience();
    const auto killerBefore = killerExperience();

    // The holder opens the fight; the other player lands the lethal hit.
    const auto opening = runtime.DamageMob(actor, fixture.character.CharacterId(), 1U);
    REQUIRE(opening.Succeeded());
    REQUIRE((runtime.Mobs().Get(actor) != nullptr && runtime.Mobs().Get(actor)->claim.has_value()));
    CHECK(runtime.Mobs().Get(actor)->claim->holderActorId == fixture.character.CharacterId());
    const auto kill = runtime.DamageMob(actor, killer->character->id, 100000U);
    REQUIRE(kill.Succeeded());

    CHECK(fixture.Quantity() == 6U);
    CHECK(runtime.PendingNormalLootCount() == 0U);
    CHECK(holderExperience() > holderBefore);
    CHECK(killerExperience() == killerBefore);
}

TEST_CASE("Claim experience pays the recorded roster and not the killer's current party", "[map][mob][claim][experience][map-runtime-mob]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kHolderId = 0x100U;
    constexpr std::uint32_t kMemberId = 0x200U;
    constexpr std::uint32_t kPeerId   = 0x300U;
    constexpr std::uint32_t kOtherId  = 0x400U;

    auto character                = MakeCharacter();
    character.classLevels.thm     = 17U;
    character.classExperience.thm = 0U;
    character.restBonus           = 0U;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
    auto                                                      zones = MakeZoneRegistry();
    SeededMapRuntime                                          runtime(zones);
    runtime.SetLevelGrowth(MakeTestLevelGrowth());
    PrimeLoggedInRuntime(runtime);
    for (const std::uint32_t sessionId : { kMemberId, kPeerId, kOtherId })
    {
        PrimeSecondSession(dbInterface.db, runtime, sessionId);
    }
    const auto session = [&](const std::uint32_t sessionId)
    {
        MapSession* found = runtime.Sessions().GetSession(sessionId);
        REQUIRE((found != nullptr && found->character.has_value()));
        found->character->parameters.hpMax = found->character->parameters.hp = 2000U;
        return found;
    };
    const auto experience = [&](const std::uint32_t sessionId)
    {
        return session(sessionId)->character->classExperience.GetExperienceForClassId(bahamut::ClassId::Thm).value_or(0U);
    };
    const auto join = [&](const std::uint64_t groupId, const std::vector<std::uint32_t>& members)
    {
        for (const std::uint32_t memberId : members)
        {
            session(memberId)->currentParty = MapPartyState{ groupId, members.front(), members };
        }
    };

    constexpr std::uint32_t kMobId = 0x7C0U;
    MobState&               mob    = runtime.Mobs().GetOrCreate(kMobId);
    mob.actorId                    = kMobId;
    mob.classId                    = 2201407;
    mob.zoneId                     = session(kHolderId)->zoneId;
    mob.level                      = 17U;
    mob.isHostile                  = true;
    mob.hpMax = mob.hp = 500U;
    mob.position       = session(kHolderId)->character->position;
    mob.position.x += 1.0;
    mob.homePosition   = mob.position;
    mob.currentAIState = MobAIState::Idle;

    // The claim is taken by a two-member party.
    join(0x4000000000001000ULL, { kHolderId, kMemberId });
    REQUIRE(runtime.DamageMob(kMobId, kHolderId, 1U).Succeeded());
    REQUIRE(mob.claim.has_value());
    REQUIRE(MobClaimIncludes(*mob.claim, kHolderId));
    REQUIRE(MobClaimIncludes(*mob.claim, kMemberId));

    SECTION("a member who joined another party after the holder left pays only the claim roster")
    {
        join(0x4000000000002000ULL, { kMemberId, kPeerId, kOtherId });
        REQUIRE(runtime.ProcessSessionEnd({ kHolderId }).Succeeded());
        REQUIRE(mob.claim.has_value());

        REQUIRE(runtime.DamageMob(kMobId, kMemberId, 100000U).Succeeded());
        CHECK(experience(kMemberId) > 0U);
        CHECK(experience(kPeerId) == 0U);
        CHECK(experience(kOtherId) == 0U);
    }

    SECTION("an outside killer pays the whole claim roster once")
    {
        REQUIRE(runtime.DamageMob(kMobId, kPeerId, 100000U).Succeeded());
        CHECK(experience(kHolderId) > 0U);
        CHECK(experience(kMemberId) == experience(kHolderId));
        CHECK(experience(kPeerId) == 0U);
        CHECK(experience(kOtherId) == 0U);
    }
}

TEST_CASE("Ambient kill quest hooks follow the claim roster and not the final attacker", "[map][mob][claim][quest][map-runtime-mob]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kHolderId = 0x100U;
    constexpr std::uint32_t kMemberId = 0x200U;
    constexpr std::uint32_t kOutsider = 0x300U;
    constexpr std::uint32_t kFarId    = 0x400U;
    constexpr std::uint32_t kQuestId  = 110706U;
    constexpr std::uint32_t kMobId    = 0x7C0U;
    constexpr std::uint32_t kMobClass = 2201407U;

    auto character = MakeCharacter();
    character.scenarioQuests.push_back({ 0, kQuestId, "{}", 1, 0 });
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
    auto                                                      zones = MakeZoneRegistry();
    FakeMapLuaRuntime                                         luaRuntime;
    SeededMapRuntime                                          runtime(zones, luaRuntime);
    PrimeLoggedInRuntime(runtime);
    for (const std::uint32_t sessionId : { kMemberId, kOutsider, kFarId })
    {
        PrimeSecondSession(dbInterface.db, runtime, sessionId);
    }
    const auto session = [&](const std::uint32_t sessionId)
    {
        MapSession* found = runtime.Sessions().GetSession(sessionId);
        REQUIRE((found != nullptr && found->character.has_value()));
        found->character->parameters.hpMax = found->character->parameters.hp = 2000U;
        return found;
    };
    const auto hookCount = [&](const std::uint32_t sessionId)
    {
        return std::count_if(luaRuntime.questKillHookCalls.begin(),
                             luaRuntime.questKillHookCalls.end(),
                             [&](const auto& call)
                             {
                                 return call.sessionId == sessionId && call.questId == kQuestId &&
                                        call.bnpcClassId == kMobClass;
                             });
    };

    MobState& mob = runtime.Mobs().GetOrCreate(kMobId);
    mob.actorId   = kMobId;
    mob.classId   = kMobClass;
    mob.zoneId    = session(kHolderId)->zoneId;
    mob.level     = 17U;
    mob.isHostile = true;
    mob.hpMax = mob.hp = 500U;
    mob.position       = session(kHolderId)->character->position;
    mob.position.x += 1.0;
    mob.homePosition   = mob.position;
    mob.currentAIState = MobAIState::Idle;

    const std::vector<std::uint32_t> roster{ kHolderId, kMemberId, kFarId };
    for (const std::uint32_t memberId : roster)
    {
        session(memberId)->currentParty = MapPartyState{ 0x4000000000001000ULL, kHolderId, roster };
    }
    session(kFarId)->character->position.x += 75.0;
    REQUIRE(runtime.DamageMob(kMobId, kHolderId, 1U).Succeeded());
    REQUIRE(mob.claim.has_value());
    REQUIRE(MobClaimIncludes(*mob.claim, kMemberId));
    REQUIRE_FALSE(MobClaimIncludes(*mob.claim, kOutsider));
    luaRuntime.questKillHookCalls.clear();

    std::uint32_t  finalAttacker       = kOutsider;
    std::ptrdiff_t expectedHooks       = 1;
    std::ptrdiff_t expectedMemberHooks = 1;
    SECTION("an outsider's final blow hooks each nearby claimant once and not the outsider")
    {
    }
    SECTION("a claimant's final blow hooks each nearby claimant once")
    {
        finalAttacker = kMemberId;
    }
    SECTION("a KO claimant earns no hook while the other nearby claimant does")
    {
        session(kMemberId)->playerState = PlayerLifeState::KO;
        expectedMemberHooks             = 0;
    }
    SECTION("an outsider's final blow after every claimant left the zone hooks nobody")
    {
        for (const std::uint32_t memberId : roster)
        {
            session(memberId)->zoneId += 1U;
        }
        expectedHooks       = 0;
        expectedMemberHooks = 0;
    }
    REQUIRE(runtime.DamageMob(kMobId, finalAttacker, 100000U).Succeeded());

    CHECK(hookCount(kHolderId) == expectedHooks);
    CHECK(hookCount(kMemberId) == expectedMemberHooks);
    CHECK(hookCount(kOutsider) == 0);
    CHECK(hookCount(kFarId) == 0);
    CHECK(static_cast<std::ptrdiff_t>(luaRuntime.questKillHookCalls.size()) == expectedHooks + expectedMemberHooks);
}

TEST_CASE("party experience filters range and level before party size", "[map][mob][experience][map-runtime-mob]")
{
    using namespace bahamut::map;
    auto character                = MakeCharacter();
    character.classLevels.thm     = 30U;
    character.classExperience.thm = 0U;
    character.restBonus           = 0U;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
    auto                                                      zones = MakeZoneRegistry();
    SeededMapRuntime                                          runtime(zones);
    runtime.SetLevelGrowth(MakeTestLevelGrowth());
    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(dbInterface.db, runtime, 0x200U);
    auto* killer = runtime.Sessions().GetSession(0x100U);
    auto* member = runtime.Sessions().GetSession(0x200U);
    REQUIRE((killer != nullptr && killer->character.has_value()));
    REQUIRE((member != nullptr && member->character.has_value()));
    for (auto* player : { killer, member })
    {
        player->character->parameters.hp = player->character->parameters.hpMax = 2000U;
        player->character->parameters.mainSkill                                = bahamut::ClassId::Thm;
        player->character->classLevels.thm                                     = 30U;
        player->character->classExperience.thm                                 = 0U;
        player->character->restBonus                                           = 0U;
        player->character->position                                            = killer->character->position;
        player->currentParty                                                   = MapPartyState{ 0x4000000000001000ULL, killer->ActorId(), { killer->ActorId(), member->ActorId() } };
    }
    constexpr std::uint32_t mobId = 0x7C0U;
    auto&                   mob   = runtime.Mobs().GetOrCreate(mobId);
    mob.actorId                   = mobId;
    mob.classId                   = 2201407U;
    mob.zoneId                    = killer->zoneId;
    mob.level                     = 30U;
    mob.isHostile                 = true;
    mob.hp = mob.hpMax = 500U;
    mob.position = mob.homePosition = killer->character->position;
    std::uint32_t killerExpected    = 260U;
    std::uint32_t memberExpected    = 0U;

    SECTION("a Lv30 member 75 yalms away gets no EXP")
    {
        member->character->position.x += 75.0;
    }
    SECTION("a member exactly 50 yalms away shares EXP")
    {
        member->character->position.x += 50.0;
        killerExpected = memberExpected = 195U;
    }
    SECTION("a nearby Lv50 excludes a Lv30 even when capped")
    {
        member->character->classLevels.thm = 50U;
        killerExpected                     = 0U;
    }
    SECTION("a member exactly ten levels below the highest shares EXP")
    {
        member->character->classLevels.thm = 20U;
        killerExpected                     = 195U;
        memberExpected                     = 318U; // floor(BASEEXP[20] 170 * capped level modifier 2.5 * party modifier 0.75).
    }
    SECTION("an excluded low member does not reduce the eligible member's EXP")
    {
        member->character->classLevels.thm = 19U;
    }
    SECTION("a KO Lv50 does not exclude a living Lv30")
    {
        member->character->classLevels.thm = 50U;
        member->character->parameters.hp   = 0U;
        member->playerState                = PlayerLifeState::KO;
    }
    killer->character->parameters.mainSkillLevel = killer->character->classLevels.thm;
    member->character->parameters.mainSkillLevel = member->character->classLevels.thm;
    REQUIRE(runtime.DamageMob(mobId, killer->ActorId(), 100000U).Succeeded());
    CHECK(killer->character->classExperience.thm == killerExpected);
    CHECK(member->character->classExperience.thm == memberExpected);
}

TEST_CASE("party members log each other's chain and EXP lines", "[map][mob][experience][map-runtime-mob]")
{
    using namespace bahamut::map;
    auto character                = MakeCharacter();
    character.classLevels.thm     = 30U;
    character.classExperience.thm = 0U;
    character.restBonus           = 0U;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
    auto                                                      zones = MakeZoneRegistry();
    SeededMapRuntime                                          runtime(zones);
    runtime.SetLevelGrowth(MakeTestLevelGrowth());
    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(dbInterface.db, runtime, 0x200U);
    auto* killer = runtime.Sessions().GetSession(0x100U);
    auto* member = runtime.Sessions().GetSession(0x200U);
    REQUIRE((killer != nullptr && killer->character.has_value()));
    REQUIRE((member != nullptr && member->character.has_value()));

    const bool cappedMember = GENERATE(false, true);
    CAPTURE(cappedMember);
    for (auto* player : { killer, member })
    {
        player->character->parameters.hp = player->character->parameters.hpMax = 2000U;
        player->character->parameters.mainSkill                                = bahamut::ClassId::Thm;
        player->character->classLevels.thm                                     = cappedMember ? 45U : 30U;
        player->character->classExperience.thm                                 = 0U;
        player->character->restBonus                                           = 0U;
        player->character->position                                            = killer->character->position;
        player->currentParty                                                   = MapPartyState{ 0x4000000000001000ULL, killer->ActorId(), { killer->ActorId(), member->ActorId() } };
    }
    if (cappedMember)
    {
        // A level 50 member earns nothing but still reads the others' lines.
        member->character->classLevels.thm = 50U;
    }
    else
    {
        member->character->restBonus = 1000U;
    }
    for (auto* player : { killer, member })
    {
        player->character->parameters.mainSkillLevel = player->character->classLevels.thm;
    }
    static_cast<void>(runtime.ProcessDrainPendingSends(0x200U));

    using Line       = std::tuple<std::uint16_t, std::uint32_t, std::uint16_t, std::uint8_t>;
    const auto lines = [](const std::vector<bahamut::protocol::SubPacket>& packets)
    {
        std::vector<Line> found;
        for (const auto& packet : packets)
        {
            if (!HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01))
            {
                continue;
            }
            const std::uint16_t textId = ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01TextIdOffset);
            if (textId == 33919U || (textId >= 33934U && textId <= 33955U))
            {
                found.emplace_back(textId,
                                   ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultX01TargetIdOffset),
                                   ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01AmountOffset),
                                   packet.payload[bahamut::protocol::map::kCommandResultX01ParamOffset]);
            }
        }
        std::ranges::sort(found);
        return found;
    };
    const auto kill = [&](std::uint32_t mobId)
    {
        auto& mob     = runtime.Mobs().GetOrCreate(mobId);
        mob.actorId   = mobId;
        mob.classId   = 2201407U;
        mob.zoneId    = killer->zoneId;
        mob.level     = cappedMember ? 45U : 30U;
        mob.isHostile = true;
        mob.hp = mob.hpMax = 500U;
        mob.position = mob.homePosition = killer->character->position;
        const auto result               = runtime.DamageMob(mobId, killer->ActorId(), 100000U);
        REQUIRE(result.Succeeded());
        return std::pair{ lines(result.clientSends), lines(runtime.ProcessDrainPendingSends(0x200U).clientSends) };
    };
    const auto countFor = [](const std::vector<Line>& rows, std::uint32_t actorId)
    {
        return std::ranges::count_if(rows, [actorId](const Line& row)
                                     {
                                         return std::get<1>(row) == actorId;
                                     });
    };

    const auto [killerFirst, memberFirst] = kill(0x7C0U);
    CHECK(countFor(killerFirst, killer->ActorId()) == 1);
    CHECK(countFor(killerFirst, member->ActorId()) == (cappedMember ? 0 : 1));
    CHECK(killerFirst == memberFirst);
    for (const Line& row : killerFirst)
    {
        // The rested half shows as "(+50%)" for the member who spent it.
        CHECK(std::get<3>(row) == (std::get<1>(row) == member->ActorId() ? 50U : 0U));
    }

    const auto [killerChained, memberChained] = kill(0x7C1U);
    CHECK(countFor(killerChained, killer->ActorId()) == 2);
    CHECK(countFor(killerChained, member->ActorId()) == (cappedMember ? 0 : 2));
    CHECK(killerChained == memberChained);
}

TEST_CASE("Combat cadence preserves mob periodic phase", "[map][mob][Poison][cadence][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;
    const auto*               player  = runtime.Sessions().GetSession(0x100U);
    auto&                     mob     = runtime.Mobs().GetOrCreate(0x400B0011U);
    mob.actorId                       = 0x400B0011U;
    mob.zoneId                        = player->zoneId;
    mob.hp = mob.hpMax = 500U;
    mob.isHostile = mob.isAttackable = true;
    mob.noAutoAttack                 = true;
    mob.position                     = player->character->position;
    mob.mobModifiers[128U]           = 1;

    runtime.TickCombat(333U);
    CHECK_FALSE(mob.lastRegenerationMillis.has_value());
    runtime.TickMobMaintenance(1000U);
    REQUIRE(mob.lastRegenerationMillis == 1000U);
    CHECK(mob.hp == 499U);
    for (std::uint64_t second = 1U; second <= 3U; ++second)
    {
        for (std::uint64_t offset = 333U; offset < 1000U; offset += 333U)
        {
            runtime.TickCombat(second * 1000U + offset);
            CHECK(mob.hp == 499U);
            CHECK(mob.lastRegenerationMillis == 1000U);
        }
        runtime.TickMobMaintenance((second + 1U) * 1000U);
    }
    CHECK(mob.hp == 498U);
    CHECK(mob.lastRegenerationMillis == 4000U);
}

TEST_CASE("Combat cadence preserves mob swing deadlines", "[map][mob][autoattack][cadence][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;
    auto*                     player  = runtime.Sessions().GetSession(0x100U);
    // Mobs drop a target at 0 HP.
    player->character->parameters.hp = player->character->parameters.hpMax = 100U;
    auto& mob                                                              = runtime.Mobs().GetOrCreate(0x702U);
    mob.actorId                                                            = 0x702U;
    mob.classId                                                            = 2201407U;
    mob.zoneId                                                             = player->zoneId;
    mob.hp = mob.hpMax = 500U;
    mob.isHostile      = true;
    mob.position = mob.homePosition = player->character->position;
    mob.currentAIState              = MobAIState::Engaged;
    mob.enmity.AddEnmity(player->character->id, 100.0);
    mob.combatDelayMs = 2500U;
    mob.activeBattleCommand.MarkAttacked(10000U);
    std::uint64_t swings = 0U;
    for (std::uint64_t now = 10333U; now <= 61000U; now += 333U)
    {
        const auto before = mob.activeBattleCommand.LastAttackAt();
        runtime.TickCombat(now);
        if (mob.activeBattleCommand.LastAttackAt() != before)
        {
            ++swings;
            const auto due = 10000U + swings * 2500U;
            CHECK(mob.activeBattleCommand.LastAttackAt() == due);
            CHECK(now >= due);
            CHECK(now - due < 333U);
        }
    }
    CHECK(swings == 20U);
}

TEST_CASE("Combat cadence restarts mob delay after held swing", "[map][mob][autoattack][cadence][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;
    auto*                     player  = runtime.Sessions().GetSession(0x100U);
    player->character->parameters.hp = player->character->parameters.hpMax = 100U;
    auto& mob                                                              = runtime.Mobs().GetOrCreate(0x703U);
    mob.actorId                                                            = 0x703U;
    mob.classId                                                            = 2201407U;
    mob.zoneId                                                             = player->zoneId;
    mob.hp = mob.hpMax = 500U;
    mob.isHostile      = true;
    mob.position = mob.homePosition = player->character->position;
    mob.currentAIState              = MobAIState::Engaged;
    mob.enmity.AddEnmity(player->character->id, 100.0);
    mob.combatDelayMs = 2500U;
    mob.activeBattleCommand.MarkAttacked(10000U);

    // No tick ran for 1.7 delays, so the late swing restarts the delay.
    constexpr std::uint64_t heldSwing = 10000U + 13U * 333U;
    runtime.TickCombat(heldSwing);
    REQUIRE(mob.activeBattleCommand.LastAttackAt() == heldSwing);
    std::uint64_t nextSwing = 0U;
    for (std::uint64_t now = heldSwing + 333U; now <= heldSwing + 10000U && nextSwing == 0U; now += 333U)
    {
        runtime.TickCombat(now);
        if (mob.activeBattleCommand.LastAttackAt() != heldSwing)
        {
            nextSwing = now;
        }
    }
    REQUIRE(nextSwing != 0U);
    CHECK(nextSwing - heldSwing >= 2500U);
}

TEST_CASE("Auto attack carry never exceeds a short delay", "[map][autoattack][cadence][map-runtime-mob]")
{
    bahamut::map::BattleCommandStateMachine machine;
    machine.MarkAttacked(10000U);
    // A 250 ms delay polled 550 ms later restarts instead of leaving a swing overdue.
    machine.MarkAutoAttacked(10550U, 250U);
    CHECK(machine.LastAttackAt() == 10550U);
    machine.MarkAutoAttacked(10750U, 250U);
    CHECK(machine.LastAttackAt() == 10750U);
    machine.MarkAutoAttacked(11100U, 250U);
    CHECK(machine.LastAttackAt() == 11000U);
}

namespace
{

struct TauntFixture
{
    std::vector<bahamut::test::TestChar> characters;
    bahamut::map::ZoneRegistry           zones = MakeZoneRegistry();
    bahamut::lua::LuaHost                host{ std::filesystem::current_path() / "scripts" };
    bahamut::map::LuaHostMapRuntime      lua{ host };
    bahamut::map::SeededMapRuntime       runtime{ zones, lua };
    bahamut::map::MapSession*            leader  = nullptr;
    bahamut::map::MapSession*            taunter = nullptr;

    TauntFixture()
    {
        using namespace bahamut::map;
        REQUIRE(host.StartupSucceeded());
        auto seed = MakeCharacter();
        // The combat fixture has no item catalog for first-login starter equipment.
        seed.playTime = 1U;
        characters.push_back(bahamut::test::TestChar::Create(std::move(seed)));
        PrimeLoggedInRuntime(runtime);
        PrimeSecondSession(characters, runtime, kClaimOtherSession);
        leader  = runtime.Sessions().GetSession(kClaimHolderSession);
        taunter = runtime.Sessions().GetSession(kClaimOtherSession);
        REQUIRE((leader && leader->character));
        REQUIRE((taunter && taunter->character));
        for (auto* player : { leader, taunter })
        {
            auto& character         = *player->character;
            character.parameters.hp = character.parameters.hpMax = 2000U;
            character.parameters.mainSkill                       = bahamut::ClassId::Pug;
            character.parameters.mainSkillLevel = character.classLevels.pug = 50U;
            character.currentJob                                            = bahamut::kNoClassId;
            character.actorState                                            = bahamut::protocol::map::kSetActorStateActive;
            character.position                                              = leader->character->position;
            player->zoneInComplete                                          = true;
            player->streamedActorIds.push_back(kClaimMobId);
            const auto plan = PlanLoginZoneIn(*player, zones);
            REQUIRE(plan.Succeeded());
            REQUIRE(runtime.Players().AddOrMovePlayer(*player, plan).Succeeded());
        }
        const auto abilities = bahamut::map::LoadAbilitiesList();
        const auto taunt     = std::ranges::find(abilities, 27102U, &bahamut::map::Ability::id);
        REQUIRE(taunt != abilities.end());
        CHECK(taunt->battle.statusId == 223073U);
        CHECK(taunt->battle.statusDuration == 5U);
        REQUIRE(runtime.BattleCommands().Register(27102U, taunt->battle));
        StatusEffectCatalog statuses;
        statuses.Add(223073U, { false, 30338U }, AddPolicy::ReplaceIfNotWeaker);
        runtime.SetStatusEffectCatalog(std::move(statuses));
        auto& mob   = Mob();
        mob.classId = 2201407U;
        mob.zoneId  = leader->zoneId;
        mob.hp = mob.hpMax = 500U;
        mob.isHostile      = true;
        mob.noAutoAttack   = true;
        mob.position = mob.homePosition = leader->character->position;
        mob.currentAIState              = MobAIState::Engaged;
        mob.enmity.AddEnmity(leader->ActorId(), 300.0);
        mob.enmity.AddEnmity(taunter->ActorId(), 10.0);
    }

    bahamut::map::MobState& Mob()
    {
        return runtime.Mobs().GetOrCreate(kClaimMobId);
    }

    bahamut::map::StatusEffect Effect()
    {
        const auto* effect = Mob().statusEffects.Get(bahamut::map::ToEffectId(23073U));
        REQUIRE(effect);
        return *effect;
    }

    void Cast(bahamut::map::MapSession& player)
    {
        player.battleCommandReadyAt.clear();
        player.activeBattleCommand = bahamut::map::BattleCommandStateMachine{};
        REQUIRE(runtime.CastBattleCommand(player.sessionId, 27102U, kClaimMobId, 1000U).Succeeded());
        REQUIRE(runtime.TickBattleCommandsAt(player.sessionId, 10000U).Succeeded());
        REQUIRE(Effect().sourceActorId == player.ActorId());
    }
};

} // namespace

TEST_CASE("Taunt dispatch pins top plus one on gain and each 500 ms tick until expiry", "[map][mob][taunt][lua][map-runtime-mob]")
{
    using namespace bahamut::map;
    TauntFixture fixture;
    fixture.Cast(*fixture.taunter);
    auto&      mob    = fixture.Mob();
    const auto effect = fixture.Effect();
    CHECK(effect.durationMs == 5000U);
    CHECK(effect.tickIntervalMs == 500U);
    CHECK(mob.enmity.TopTarget() == fixture.taunter->ActorId());
    CHECK(mob.enmity.EnmityForEntity(fixture.taunter->ActorId()).value() == 301.0);
    const auto gain = fixture.runtime.TickMobAt(kClaimMobId, effect.appliedAt);
    REQUIRE(gain.Succeeded());
    bool leaderRatio  = false;
    bool taunterRatio = false;
    for (const auto& packet : gain.clientSends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetEnmityIndicator))
        {
            CHECK(ReadUInt32At(packet.payload, 0U) == fixture.taunter->ActorId());
            const bool isTaunter = packet.header.targetId == fixture.taunter->sessionId;
            CHECK(ReadUInt16At(packet.payload, 4U) == (isTaunter ? 100U : 99U));
            taunterRatio = taunterRatio || isTaunter;
            leaderRatio  = leaderRatio || !isTaunter;
        }
    }
    CHECK(leaderRatio);
    CHECK(taunterRatio);
    mob.enmity.AddEnmity(fixture.taunter->ActorId(), 20.0);
    mob.enmity.AddEnmity(fixture.leader->ActorId(), 500.0);
    fixture.runtime.TickCombat(effect.appliedAt + 499U);
    CHECK(mob.enmity.TopTarget() == fixture.leader->ActorId());
    fixture.runtime.TickCombat(effect.appliedAt + 500U);
    CHECK(mob.enmity.TopTarget() == fixture.taunter->ActorId());
    CHECK(mob.enmity.EnmityForEntity(fixture.taunter->ActorId()).value() == 801.0);
    fixture.runtime.TickCombat(effect.appliedAt + 4999U);
    CHECK(mob.enmity.TopTarget() == fixture.taunter->ActorId());
    fixture.runtime.TickCombat(effect.appliedAt + 5000U);
    CHECK_FALSE(mob.statusEffects.Has(ToEffectId(23073U)));
    CHECK_FALSE(mob.enmity.EnmityLockTarget());
    CHECK(mob.enmity.EnmityForEntity(fixture.taunter->ActorId()).value() == 30.0);
    CHECK(mob.enmity.TopTarget() == fixture.leader->ActorId());
}

TEST_CASE("Taunt expiry floors unearned and fractional enmity at one", "[map][mob][taunt][lua][map-runtime-mob]")
{
    using namespace bahamut::map;
    TauntFixture fixture;
    auto&        mob = fixture.Mob();
    mob.enmity.RemoveEntity(fixture.taunter->ActorId());
    const double earned = GENERATE(0.0, 0.5);
    mob.enmity.AddEnmity(fixture.taunter->ActorId(), earned);
    fixture.Cast(*fixture.taunter);
    const auto effect = fixture.Effect();
    CHECK(mob.enmity.EnmityForEntity(fixture.taunter->ActorId()).value() == 301.0);
    REQUIRE(fixture.runtime.TickMobAt(kClaimMobId, effect.appliedAt + 5000U).Succeeded());
    CHECK_FALSE(mob.statusEffects.Has(ToEffectId(23073U)));
    CHECK_FALSE(mob.enmity.EnmityLockTarget());
    CHECK(mob.enmity.EnmityForEntity(fixture.taunter->ActorId()).value() == 1.0);
    CHECK(mob.enmity.TopTarget() == fixture.leader->ActorId());
}

TEST_CASE("Taunt overwrite replaces the source and removes the previous padding", "[map][mob][taunt][lua][map-runtime-mob]")
{
    TauntFixture fixture;
    fixture.Cast(*fixture.taunter);
    const auto first = fixture.Effect();
    fixture.Mob().enmity.AddEnmity(fixture.taunter->ActorId(), 20.0);
    SECTION("the same source refreshes the row")
    {
        fixture.Cast(*fixture.taunter);
        CHECK(fixture.Mob().enmity.EnmityForEntity(fixture.taunter->ActorId()).value() == 301.0);
    }
    SECTION("a second source owns the refreshed row")
    {
        fixture.Cast(*fixture.leader);
        CHECK(fixture.Mob().enmity.EnmityForEntity(fixture.taunter->ActorId()).value() == 30.0);
        CHECK(fixture.Mob().enmity.TopTarget() == fixture.leader->ActorId());
    }
    CHECK(fixture.Effect().instanceGeneration != first.instanceGeneration);
    CHECK(fixture.Effect().durationMs == 5000U);
}

TEST_CASE("Taunt ends when its source departs or the mob enmity is reset", "[map][mob][taunt][lua][map-runtime-mob]")
{
    using namespace bahamut::map;
    TauntFixture fixture;
    fixture.Cast(*fixture.taunter);
    const auto effect   = fixture.Effect();
    const auto sourceId = fixture.taunter->ActorId();
    SECTION("source death")
    {
        fixture.taunter->character->parameters.hp = 0U;
        fixture.taunter->playerState              = PlayerLifeState::KO;
    }
    SECTION("source logout")
    {
        REQUIRE(fixture.runtime.ProcessSessionEnd({ fixture.taunter->sessionId }).Succeeded());
    }
    SECTION("source zone departure")
    {
        fixture.taunter->zoneId                   = 23002U;
        fixture.taunter->character->currentZoneId = 23002U;
    }
    SECTION("mob death")
    {
        REQUIRE(fixture.runtime.DamageMob(kClaimMobId, fixture.leader->ActorId(), 1000U).Succeeded());
        CHECK_FALSE(fixture.Mob().enmity.EnmityLockTarget());
    }
    SECTION("mob reset")
    {
        fixture.Mob().enmity.Reset();
    }
    REQUIRE(fixture.runtime.TickMobAt(kClaimMobId, effect.appliedAt + 1U).Succeeded());
    CHECK_FALSE(fixture.Mob().statusEffects.Has(ToEffectId(23073U)));
    CHECK_FALSE(fixture.Mob().enmity.EnmityLockTarget());
    if (const auto enmity = fixture.Mob().enmity.EnmityForEntity(sourceId))
    {
        CHECK(*enmity == 10.0);
    }
    fixture.runtime.TickCombat(effect.appliedAt + 500U);
    CHECK_FALSE(fixture.Mob().enmity.EnmityLockTarget());
}

TEST_CASE("Taunt ends on the next pass when its source leaves the mob instance", "[map][mob][taunt][lua][map-runtime-mob]")
{
    using namespace bahamut::map;
    TauntFixture fixture;
    fixture.Cast(*fixture.taunter);
    const auto          effect = fixture.Effect();
    auto&               mob    = fixture.Mob();
    MapContentAreaState area;
    area.contentAreaId   = 1U;
    area.ownerSessionId  = fixture.leader->sessionId;
    area.parentZoneId    = mob.zoneId;
    area.areaName        = "TauntInstance";
    area.privateAreaType = 1U;
    fixture.leader->contentAreas.push_back(area);
    mob.owningSessionId     = area.ownerSessionId;
    mob.owningContentAreaId = area.contentAreaId;
    for (auto* player : { fixture.leader, fixture.taunter })
    {
        player->character->currentContentInstanceId = ContentInstanceIdOf(area);
        player->character->currentPrivateArea       = area.areaName;
        player->character->currentPrivateAreaType   = area.privateAreaType;
    }
    REQUIRE(fixture.runtime.TickMobAt(kClaimMobId, effect.appliedAt + 1U).Succeeded());
    REQUIRE(mob.enmity.EnmityLockTarget() == fixture.taunter->ActorId());
    REQUIRE(mob.statusEffects.Has(ToEffectId(23073U)));

    SECTION("another instance of the same private area")
    {
        area.ownerSessionId = fixture.taunter->sessionId;
        fixture.taunter->contentAreas.push_back(area);
        fixture.taunter->character->currentContentInstanceId = ContentInstanceIdOf(area);
    }
    SECTION("another private area in the same instance")
    {
        fixture.taunter->character->currentPrivateArea = "OtherTauntArea";
    }
    SECTION("another private area type in the same instance")
    {
        fixture.taunter->character->currentPrivateAreaType = 2U;
    }
    CHECK(fixture.taunter->zoneId == mob.zoneId);
    REQUIRE(fixture.runtime.TickMobAt(kClaimMobId, effect.appliedAt + 2U).Succeeded());
    CHECK_FALSE(mob.statusEffects.Has(ToEffectId(23073U)));
    CHECK_FALSE(mob.enmity.EnmityLockTarget());
    CHECK(mob.enmity.EnmityForEntity(fixture.taunter->ActorId()).value() == 10.0);
}

TEST_CASE("Lua Taunted loss removes padding before the next mob tick", "[map][mob][taunt][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<FakeMapLuaRuntime> primed(MakeCharacter());
    auto& [character, zones, lua, runtime] = primed;
    auto* player                           = runtime.Sessions().GetSession(0x100U);
    REQUIRE(player);
    player->character->parameters.hp = player->character->parameters.hpMax = 2000U;
    auto& mob                                                              = runtime.Mobs().GetOrCreate(kClaimMobId);
    mob.zoneId                                                             = player->zoneId;
    mob.hp = mob.hpMax = 500U;
    mob.enmity.AddEnmity(0x300U, 100.0);
    mob.enmity.AddEnmity(player->ActorId(), 0.5);
    MapLuaRuntimeAction gain;
    gain.kind               = MapLuaRuntimeActionKind::StatusEffectAdd;
    gain.actorId            = mob.actorId;
    gain.statusEffectId     = 223073U;
    gain.statusDuration     = 5U;
    auto loss               = gain;
    loss.kind               = MapLuaRuntimeActionKind::StatusEffectRemove;
    lua.eventRuntimeActions = { gain, loss };
    const auto eventStart   = BuildEventStartPacket(0x100U, 0x200U, kEventOwnerActorId, 0x400U, 0x500U, 2U, "talkDefault", { 0x0F });
    REQUIRE(eventStart);
    REQUIRE(ProcessClientPacket(runtime, *eventStart).Succeeded());
    CHECK_FALSE(mob.statusEffects.Has(ToEffectId(23073U)));
    CHECK_FALSE(mob.enmity.EnmityLockTarget());
    CHECK(mob.enmity.EnmityForEntity(player->ActorId()).value() == 1.0);
    CHECK(mob.enmity.TopTarget() == 0x300U);
}

TEST_CASE("Mob enmity indicators refresh changed viewer ratios once per second", "[map][mob][claim][map-runtime-mob]")
{
    ClaimFixture fixture;
    REQUIRE(fixture.HolderHits().Succeeded());
    auto& mob          = fixture.Mob();
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.combatDelayMs  = 100000U;
    mob.activeBattleCommand.MarkAttacked(1000U);
    mob.enmity.Reset();
    mob.enmity.AddEnmity(fixture.holder->ActorId(), 300.0);
    REQUIRE(fixture.runtime.TickMobAt(kClaimMobId, 1000U).Succeeded());
    const auto indicators = [](const bahamut::map::MapMobTickResult& tick)
    {
        std::vector<bahamut::protocol::SubPacket> packets;
        for (const auto& packet : tick.clientSends)
        {
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetEnmityIndicator))
            {
                packets.push_back(packet);
            }
        }
        return packets;
    };
    mob.enmity.AddEnmity(fixture.other->ActorId(), 100.0);
    CHECK(indicators(fixture.runtime.TickMobAt(kClaimMobId, 1999U)).empty());
    auto packets = indicators(fixture.runtime.TickMobAt(kClaimMobId, 2000U));
    REQUIRE(packets.size() == 1U);
    CHECK(packets.front().header.targetId == kClaimOtherSession);
    CHECK(ReadUInt32At(packets.front().payload, 0U) == fixture.holder->ActorId());
    CHECK(ReadUInt16At(packets.front().payload, 4U) == 33U);
    CHECK(indicators(fixture.runtime.TickMobAt(kClaimMobId, 3000U)).empty());
    mob.enmity.ReduceEnmity(fixture.other->ActorId(), 13U);
    packets = indicators(fixture.runtime.TickMobAt(kClaimMobId, 4000U));
    REQUIRE(packets.size() == 1U);
    CHECK(ReadUInt16At(packets.front().payload, 4U) == 29U);
    mob.enmity.AddEnmity(fixture.other->ActorId(), 13.0);
    mob.enmity.ReduceEnmity(fixture.other->ActorId(), 99U);
    packets = indicators(fixture.runtime.TickMobAt(kClaimMobId, 5000U));
    REQUIRE(packets.size() == 1U);
    CHECK(ReadUInt16At(packets.front().payload, 4U) == 1U);
    mob.enmity.RemoveEntity(fixture.other->ActorId());
    packets = indicators(fixture.runtime.TickMobAt(kClaimMobId, 6000U));
    REQUIRE(packets.size() == 2U);
    CHECK(packets.front().header.targetId == kClaimOtherSession);
    CHECK(ReadUInt32At(packets.front().payload, 0U) == fixture.holder->ActorId());
    CHECK(ReadUInt16At(packets.front().payload, 4U) == bahamut::protocol::map::kSetEnmityIndicatorAmountLocked);
    CHECK(packets.back().header.targetId == kClaimOtherSession);
    CHECK(ReadUInt32At(packets.back().payload, 0U) == bahamut::protocol::map::kSetEnmityIndicatorNoTarget);
    CHECK(ReadUInt16At(packets.back().payload, 4U) == bahamut::protocol::map::kSetEnmityIndicatorAmountLocked);
    CHECK_FALSE(mob.enmityIndicators.contains(fixture.other->ActorId()));
    CHECK(indicators(fixture.runtime.TickMobAt(kClaimMobId, 6999U)).empty());
    mob.enmity.AddEnmity(fixture.other->ActorId(), 600.0);
    packets = indicators(fixture.runtime.TickMobAt(kClaimMobId, 7000U));
    REQUIRE(packets.size() == 2U);
    for (const auto& packet : packets)
    {
        CHECK(ReadUInt32At(packet.payload, 0U) == fixture.other->ActorId());
        CHECK(ReadUInt16At(packet.payload, 4U) == (packet.header.targetId == kClaimOtherSession ? 100U : 50U));
    }
    fixture.other->streamedActorIds.clear();
    CHECK(indicators(fixture.runtime.TickMobAt(kClaimMobId, 7001U)).empty());
    CHECK_FALSE(mob.enmityIndicators.contains(fixture.other->ActorId()));
    fixture.other->streamedActorIds.push_back(kClaimMobId);
    CHECK(indicators(fixture.runtime.TickMobAt(kClaimMobId, 7999U)).empty());
    packets = indicators(fixture.runtime.TickMobAt(kClaimMobId, 8000U));
    REQUIRE(packets.size() == 1U);
    CHECK(packets.front().header.targetId == kClaimOtherSession);
    CHECK(ReadUInt16At(packets.front().payload, 4U) == 100U);
    CHECK(indicators(fixture.runtime.TickMobAt(kClaimMobId, 9000U)).empty());
}

TEST_CASE("Mob enmity indicators reach a viewer on the first tick after unlocking", "[map][mob][claim][map-runtime-mob]")
{
    ClaimFixture fixture;
    REQUIRE(fixture.HolderHits().Succeeded());
    auto& mob          = fixture.Mob();
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.combatDelayMs  = 100000U;
    mob.activeBattleCommand.MarkAttacked(1000U);
    mob.enmity.Reset();
    mob.enmity.AddEnmity(fixture.holder->ActorId(), 300.0);
    mob.enmity.AddEnmity(fixture.other->ActorId(), 100.0);
    REQUIRE(fixture.runtime.TickMobAt(kClaimMobId, 1000U).Succeeded());
    const auto indicators = [](const bahamut::map::MapMobTickResult& tick)
    {
        std::vector<bahamut::protocol::SubPacket> packets;
        for (const auto& packet : tick.clientSends)
        {
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetEnmityIndicator))
            {
                packets.push_back(packet);
            }
        }
        return packets;
    };
    CHECK(fixture.other->updatesLocked == false);
    fixture.other->updatesLocked = true;
    mob.enmity.AddEnmity(fixture.other->ActorId(), 100.0);
    // The viewer is filtered out of the audience at the refresh tick.
    CHECK(indicators(fixture.runtime.TickMobAt(kClaimMobId, 2000U)).empty());
    fixture.other->updatesLocked = false;
    const auto packets           = indicators(fixture.runtime.TickMobAt(kClaimMobId, 2100U));
    REQUIRE(packets.size() == 1U);
    CHECK(packets.front().header.targetId == kClaimOtherSession);
    CHECK(ReadUInt32At(packets.front().payload, 0U) == fixture.holder->ActorId());
    CHECK(ReadUInt16At(packets.front().payload, 4U) == 66U);
    CHECK(indicators(fixture.runtime.TickMobAt(kClaimMobId, 2200U)).empty());
}

TEST_CASE("Mob enmity indicators send a returning viewer only its own pending update", "[map][mob][claim][map-runtime-mob]")
{
    ClaimFixture fixture;
    REQUIRE(fixture.HolderHits().Succeeded());
    auto& mob          = fixture.Mob();
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.combatDelayMs  = 100000U;
    mob.activeBattleCommand.MarkAttacked(1000U);
    mob.enmity.Reset();
    mob.enmity.AddEnmity(fixture.holder->ActorId(), 300.0);
    mob.enmity.AddEnmity(fixture.other->ActorId(), 100.0);
    REQUIRE(fixture.runtime.TickMobAt(kClaimMobId, 1000U).Succeeded());
    const auto indicators = [](const bahamut::map::MapMobTickResult& tick)
    {
        std::vector<bahamut::protocol::SubPacket> packets;
        for (const auto& packet : tick.clientSends)
        {
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetEnmityIndicator))
            {
                packets.push_back(packet);
            }
        }
        return packets;
    };
    // Viewer B (holder) is filtered out at the 2000 ms refresh. Viewer A
    // (other) then has a changed ratio pending until the 3000 ms refresh.
    fixture.holder->updatesLocked = true;
    CHECK(indicators(fixture.runtime.TickMobAt(kClaimMobId, 2000U)).empty());
    mob.enmity.AddEnmity(fixture.other->ActorId(), 100.0);
    fixture.holder->updatesLocked = false;
    const auto returned           = indicators(fixture.runtime.TickMobAt(kClaimMobId, 2100U));
    REQUIRE(returned.size() == 1U);
    CHECK(returned.front().header.targetId == kClaimHolderSession);
    CHECK(ReadUInt32At(returned.front().payload, 0U) == fixture.holder->ActorId());
    CHECK(ReadUInt16At(returned.front().payload, 4U) == 100U);
    CHECK(indicators(fixture.runtime.TickMobAt(kClaimMobId, 2999U)).empty());
    const auto refreshed = indicators(fixture.runtime.TickMobAt(kClaimMobId, 3000U));
    REQUIRE(refreshed.size() == 1U);
    CHECK(refreshed.front().header.targetId == kClaimOtherSession);
    CHECK(ReadUInt16At(refreshed.front().payload, 4U) == 66U);
}

TEST_CASE("Mob combat entry limits indicators and admits an empty enmity target", "[map][mob][claim][map-runtime-mob]")
{
    using namespace bahamut::map;
    ClaimFixture fixture;
    const bool   party          = GENERATE(false, true);
    const bool   suppressEnmity = GENERATE(false, true);
    if (party)
    {
        const std::vector<std::uint32_t> members{ fixture.holder->ActorId(), fixture.other->ActorId() };
        fixture.holder->currentParty = MapPartyState{ 0x4000000000001234ULL, fixture.holder->ActorId(), members };
        fixture.other->currentParty  = fixture.holder->currentParty;
    }
    const auto hit = fixture.runtime.DamageMob(
        kClaimMobId, fixture.holder->ActorId(), 10U, DamageActionType::AutoAttack, false, 1U, true, false, 0U, suppressEnmity);
    REQUIRE(hit.Succeeded());
    CHECK(fixture.Mob().enmity.Size() == (suppressEnmity ? 0U : 1U));
    for (const auto sessionId : { kClaimHolderSession, kClaimOtherSession })
    {
        const auto expected = sessionId == kClaimHolderSession || party ? 1U : 0U;
        CHECK(ClaimCountOf(hit.clientSends, [sessionId](const auto& packet)
                           {
                               return IsClaimOpcode(packet, sessionId, bahamut::protocol::MapServerOpcode::SetEnmityIndicator);
                           }) == expected);
        for (const auto& packet : hit.clientSends)
        {
            if (!IsClaimOpcode(packet, sessionId, bahamut::protocol::MapServerOpcode::SetEnmityIndicator))
            {
                continue;
            }
            CHECK(ReadUInt32At(packet.payload, 0U) == fixture.holder->ActorId());
            CHECK(ReadUInt16At(packet.payload, 4U) ==
                  (sessionId == kClaimHolderSession ? 100U : bahamut::protocol::map::kSetEnmityIndicatorAmountLocked));
        }
    }
}

TEST_CASE("Mob retarget resends locked amounts and combat exit clears the icon", "[map][mob][claim][map-runtime-mob]")
{
    using namespace bahamut::map;
    ClaimFixture                     fixture;
    const std::vector<std::uint32_t> members{ fixture.holder->ActorId(), fixture.other->ActorId() };
    fixture.holder->currentParty = MapPartyState{ 0x4000000000001234ULL, fixture.holder->ActorId(), members };
    fixture.other->currentParty  = fixture.holder->currentParty;
    REQUIRE(fixture.HolderHits().Succeeded());
    auto& mob          = fixture.Mob();
    mob.currentAIState = MobAIState::Engaged;
    mob.noAutoAttack   = true;
    REQUIRE(fixture.runtime.TickMobAt(kClaimMobId, 1000U).Succeeded());
    constexpr std::uint32_t foeId = 0x7C1U;
    auto&                   foe   = fixture.runtime.Mobs().GetOrCreate(foeId);
    foe.actorId                   = foeId;
    foe.zoneId                    = mob.zoneId;
    foe.isHostile                 = false;
    foe.allegiance                = kPlayerTargetingAllegiance;
    foe.hp = foe.hpMax = 1000U;
    foe.position = foe.homePosition = fixture.holder->character->position;
    mob.enmity.AddEnmity(foeId, 600.0);
    const auto retarget = fixture.runtime.TickMobAt(kClaimMobId, 1001U);
    REQUIRE(retarget.Succeeded());
    CHECK(ClaimCountOf(retarget.clientSends, [](const auto& packet)
                       {
                           return IsClaimOpcode(packet, kClaimOtherSession, bahamut::protocol::MapServerOpcode::SetEnmityIndicator) &&
                                  ReadUInt32At(packet.payload, 0U) == foeId &&
                                  ReadUInt16At(packet.payload, 4U) == bahamut::protocol::map::kSetEnmityIndicatorAmountLocked;
                       }) == 1U);
    fixture.holder->currentParty.reset();
    fixture.other->currentParty.reset();
    mob.enmity.Reset();
    const auto clear = fixture.runtime.TickMobAt(kClaimMobId, 1002U);
    REQUIRE(clear.Succeeded());
    std::vector<bahamut::protocol::SubPacket> indicators;
    std::copy_if(clear.clientSends.begin(), clear.clientSends.end(), std::back_inserter(indicators), [](const auto& packet)
                 {
                     return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetEnmityIndicator);
                 });
    REQUIRE(indicators.size() == 1U);
    CHECK(ReadUInt32At(indicators.front().payload, 0U) == bahamut::protocol::map::kSetEnmityIndicatorNoTarget);
    CHECK(ReadUInt16At(indicators.front().payload, 4U) == 0U);
    const auto repeated = fixture.runtime.TickMobAt(kClaimMobId, 1003U);
    CHECK(std::none_of(repeated.clientSends.begin(), repeated.clientSends.end(), [](const auto& packet)
                       {
                           return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetEnmityIndicator);
                       }));
}

TEST_CASE("Mob spells pin forty percent checks and independent cast recast readiness", "[map][mob][spell][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
    bahamut::map::MapRuntime&                          runtime = primed.runtime;
    auto*                                              player  = runtime.Sessions().GetSession(0x100U);
    REQUIRE(player);
    REQUIRE(player->character);
    player->character->parameters.hp = player->character->parameters.hpMax = 2000U;
    BattleCommandSpec thunder;
    thunder.commandType = BattleCommandType::Magic;
    thunder.scriptName  = "actions/spells/thunder";
    thunder.range       = 20U;
    thunder.actionType  = 2U;
    REQUIRE(runtime.BattleCommands().Register(27313U, thunder));
    constexpr std::uint32_t actor = 0x400B00F0U;
    auto&                   mob   = runtime.Mobs().GetOrCreate(actor);
    mob.actorId                   = actor;
    mob.classId                   = 2201407U;
    mob.zoneId                    = player->zoneId;
    mob.hp = mob.hpMax = 500U;
    // Thunder is usable by allied and enemy mobs alike.
    mob.isCaster = true;
    CHECK(IsMobBattleAction(27313U, true));
    REQUIRE(IsMobBattleAction(27313U, IsMobEnemyToPlayer(mob)));
    mob.position = mob.homePosition = player->character->position;
    mob.position.x += 15.0;
    mob.currentAIState = MobAIState::Engaged;
    mob.enmity.AddEnmity(player->ActorId(), 100.0);
    mob.spellId            = 27313U;
    mob.spellRange         = 20.0;
    mob.castMs             = 2000U;
    mob.recastMs           = 10000U;
    mob.castType           = 2U;
    double      roll       = 0.40;
    std::size_t draws      = 0U;
    mob.combatDecisionDraw = [&]
    {
        ++draws;
        return roll;
    };
    REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
    CHECK_FALSE(mob.casting);
    CHECK(mob.nextCastMs == 9000U);
    CHECK(draws == 1U);
    roll = 0.399999;
    REQUIRE(runtime.TickMobAt(actor, 8999U).Succeeded());
    CHECK_FALSE(mob.casting);
    CHECK(draws == 1U);
    REQUIRE(runtime.TickMobAt(actor, 9000U).Succeeded());
    REQUIRE(mob.casting);
    CHECK(mob.nextCastMs == 17000U);
    CHECK(mob.spellReadyAt.at(27313U) == 21000U);
    REQUIRE(runtime.TickMobAt(actor, 12000U).Succeeded());
    CHECK_FALSE(mob.casting);
    CHECK(mob.spellReadyAt.at(27313U) == 21000U);
    REQUIRE(runtime.TickMobAt(actor, 17000U).Succeeded());
    CHECK_FALSE(mob.casting);
    CHECK(mob.nextCastMs == 25000U);
    REQUIRE(runtime.TickMobAt(actor, 21000U).Succeeded());
    CHECK_FALSE(mob.casting);
    REQUIRE(runtime.TickMobAt(actor, 25000U).Succeeded());
    REQUIRE(mob.casting);
    CHECK(mob.spellReadyAt.at(27313U) == 37000U);
}

namespace
{

// Part 5 is the head; its breakage bit is 1 << (8 - 5).
constexpr std::uint8_t  kHeadBreakageBit       = 0x08U;
constexpr std::uint16_t kSkullSunderId         = 27191U;
constexpr std::uint16_t kUnlistedSkillId       = 27190U;
constexpr std::uint32_t kPartMobId             = 0x40001001U;
constexpr std::uint32_t kHeadStatusId          = 223025U;
constexpr std::uint32_t kFlytrapRaceId         = 1027U;
constexpr std::uint32_t kUnlistedRaceId        = 1038U;
constexpr std::uint8_t  kFlytrapMawRow         = 45U;
constexpr std::uint16_t kPartBreakDamageTextId = 30303U;
constexpr std::uint16_t kPartBreakTextId       = 30112U;
constexpr std::uint16_t kDefeatTextId          = 30116U;
constexpr std::size_t   kHeadCounterIndex      = 4U;

std::vector<std::uint8_t> MobBreakageBytes(
    const std::vector<bahamut::protocol::SubPacket>& sends,
    const std::uint32_t                              actorId)
{
    std::vector<std::uint8_t> bytes;
    for (const bahamut::protocol::SubPacket& packet : sends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorSubStat) &&
            packet.header.sourceId == actorId)
        {
            bytes.push_back(ReadUInt8At(packet.payload, 0x00));
        }
    }
    return bytes;
}

struct ResultRowView
{
    std::uint32_t target   = 0U;
    std::uint16_t amount   = 0U;
    std::uint16_t textId   = 0U;
    std::uint32_t effectId = 0U;
    std::uint8_t  param    = 0U;
    std::uint8_t  hitNum   = 0U;
};

struct ResultPacketView
{
    std::size_t                index = 0U;
    std::vector<ResultRowView> rows;
};

// The first multi-row (X10) command result in the sends.
std::optional<ResultPacketView> FindResultPacket(const std::vector<bahamut::protocol::SubPacket>& sends)
{
    namespace map = bahamut::protocol::map;
    for (std::size_t index = 0U; index < sends.size(); ++index)
    {
        if (!HasOpcode(sends[index], bahamut::protocol::MapServerOpcode::CommandResultX10))
        {
            continue;
        }
        const auto&      payload = sends[index].payload;
        ResultPacketView view;
        view.index = index;
        for (std::size_t row = 0U; row < ReadUInt32At(payload, map::kCommandResultCountOffset); ++row)
        {
            view.rows.push_back({ ReadUInt32At(payload, map::kCommandResultX10TargetIdsOffset + row * 4U),
                                  ReadUInt16At(payload, map::kCommandResultX10AmountsOffset + row * 2U),
                                  ReadUInt16At(payload, map::kCommandResultX10TextIdsOffset + row * 2U),
                                  ReadUInt32At(payload, map::kCommandResultX10EffectIdsOffset + row * 4U),
                                  ReadUInt8At(payload, map::kCommandResultX10ParamsOffset + row),
                                  ReadUInt8At(payload, map::kCommandResultX10HitNumsOffset + row) });
        }
        return view;
    }
    return std::nullopt;
}

// Index of the first 0x0144 the mob sent, or the sends' size when there is none.
std::size_t FirstBreakageIndex(const std::vector<bahamut::protocol::SubPacket>& sends, const std::uint32_t actorId)
{
    for (std::size_t index = 0U; index < sends.size(); ++index)
    {
        if (HasOpcode(sends[index], bahamut::protocol::MapServerOpcode::SetActorSubStat) &&
            sends[index].header.sourceId == actorId)
        {
            return index;
        }
    }
    return sends.size();
}

std::size_t StatusPacketCount(const std::vector<bahamut::protocol::SubPacket>& sends)
{
    return static_cast<std::size_t>(std::count_if(sends.begin(), sends.end(), [](const bahamut::protocol::SubPacket& packet)
                                                  {
                                                      return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorStatusAll) ||
                                                             HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorStatus);
                                                  }));
}

bahamut::map::StatusEffect MakeHeadIncapacitation()
{
    bahamut::map::StatusEffect incapacitation;
    incapacitation.id         = bahamut::map::ToEffectId(kHeadStatusId - bahamut::map::kCharacterStatusEffectIdBase);
    incapacitation.magnitude  = 5U;
    incapacitation.durationMs = 30000U;
    incapacitation.tier       = 1U;
    incapacitation.appliedAt  = 1000U;
    return incapacitation;
}

struct PartBreakFixture
{
    bahamut::test::TestChar          character = bahamut::test::TestChar::Create(MakeCharacter(129U));
    bahamut::map::ZoneRegistry       zones     = MakeZoneRegistry({ 129U });
    RecordingMobBattleCommandRuntime lua;
    bahamut::map::SeededMapRuntime   runtime{ zones, lua };
    bahamut::map::MapSession*        player = nullptr;
    bahamut::map::MobState*          mob    = nullptr;
    std::uint64_t                    now    = 1000U;

    PartBreakFixture()
    {
        bahamut::test::LoadShippedMobPartRules();
        using namespace bahamut::map;
        PrimeLoggedInRuntime(runtime);
        player = runtime.Sessions().GetSession(0x100U);
        REQUIRE(player != nullptr);
        REQUIRE(player->character);
        player->character->parameters.hp = player->character->parameters.hpMax = 1000U;
        player->character->actorState                                          = bahamut::protocol::map::kSetActorStateActive;
        for (const std::uint16_t id : { kSkullSunderId, kUnlistedSkillId })
        {
            BattleCommandSpec weaponSkill;
            weaponSkill.commandType = BattleCommandType::WeaponSkill;
            weaponSkill.scriptName  = "actions/weaponskills/skull_sunder";
            weaponSkill.range       = 15U;
            weaponSkill.rangeHeight = 10U;
            weaponSkill.mainTarget  = 768U;
            weaponSkill.tpCost      = 1000U;
            REQUIRE(runtime.BattleCommands().Register(id, weaponSkill));
        }
        mob            = &runtime.Mobs().GetOrCreate(kPartMobId);
        mob->actorId   = kPartMobId;
        mob->classId   = 2201407U;
        mob->zoneId    = player->zoneId;
        mob->isHostile = true;
        mob->hpMax     = 4000U;
        mob->hp        = 4000U;
        mob->position  = player->character->position;
        // Flytrap: head 5 breaks, name row 45 (maw).
        mob->mobRaceId = kFlytrapRaceId;
        SetRacePartMasks(DecodeRacePartMasks(data::ReadFile("data/mob_race_parts.yaml")));
    }

    ~PartBreakFixture()
    {
        bahamut::map::SetRacePartMasks({});
    }

    // One weaponskill hit of the given computed amount; returns the client sends.
    std::vector<bahamut::protocol::SubPacket> Hit(const std::uint16_t commandId, const std::uint16_t amount)
    {
        lua.playerBattleActionAmount     = amount;
        player->character->parameters.tp = 3000U;
        // Recasts run on the wall clock, which these injected times do not follow.
        player->battleCommandReadyAt.clear();
        const auto cast = runtime.CastBattleCommand(0x100U, commandId, kPartMobId, now);
        INFO("cast error " << static_cast<int>(cast.error));
        REQUIRE(cast.Succeeded());
        const bahamut::map::MapBattleCommandTickResult tick = runtime.TickBattleCommandsAt(0x100U, now + 2100U);
        REQUIRE(tick.Succeeded());
        // A later pass settles the command slot before the next press.
        REQUIRE(runtime.TickBattleCommandsAt(0x100U, now + 4500U).Succeeded());
        now += 10000U;
        return tick.clientSends;
    }

    [[nodiscard]] bool HeadIncapacitated() const
    {
        return mob->statusEffects.Has(bahamut::map::ToEffectId(kHeadStatusId - bahamut::map::kCharacterStatusEffectIdBase));
    }
};

} // namespace

TEST_CASE("Skull Sunder hits break the head at a quarter of max HP", "[map][mob][parts][map-runtime-mob]")
{
    using namespace bahamut::map;
    PartBreakFixture fixture;
    MobState&        mob = *fixture.mob;

    // A miss and a weaponskill outside the part table add nothing.
    CHECK(MobBreakageBytes(fixture.Hit(kSkullSunderId, 0U), kPartMobId).empty());
    CHECK(MobBreakageBytes(fixture.Hit(kUnlistedSkillId, 900U), kPartMobId).empty());
    CHECK(mob.parts.damage == std::array<std::uint32_t, 8>{});

    // 400 + 400 is one hit under the 1000 threshold: counted, nothing breaks.
    CHECK(MobBreakageBytes(fixture.Hit(kSkullSunderId, 400U), kPartMobId).empty());
    CHECK(MobBreakageBytes(fixture.Hit(kSkullSunderId, 400U), kPartMobId).empty());
    CHECK(mob.parts.damage[kHeadCounterIndex] == 800U);
    CHECK_FALSE(fixture.HeadIncapacitated());
    CHECK(mob.parts.brokenMask == 0U);

    // The crossing hit discards the surplus and incapacitates the head.
    const auto crossing = fixture.Hit(kSkullSunderId, 400U);
    CHECK(MobBreakageBytes(crossing, kPartMobId) == std::vector<std::uint8_t>{ kHeadBreakageBit });
    // No incapacitation status reaches clients; the bit and the result rows carry the break.
    CHECK(StatusPacketCount(crossing) == 0U);
    const auto result = FindResultPacket(crossing);
    REQUIRE(result.has_value());
    CHECK(FirstBreakageIndex(crossing, kPartMobId) < result->index);
    REQUIRE(result->rows.size() == 2U);
    CHECK(result->rows[0].target == kPartMobId);
    CHECK(result->rows[0].amount == 400U);
    CHECK(result->rows[0].textId == kPartBreakDamageTextId);
    CHECK(result->rows[0].param == kFlytrapMawRow);
    CHECK(result->rows[1].target == kPartMobId);
    CHECK(result->rows[1].amount == 0U);
    CHECK(result->rows[1].textId == kPartBreakTextId);
    CHECK(result->rows[1].effectId == 0U);
    CHECK(result->rows[1].param == kFlytrapMawRow);
    CHECK(result->rows[1].hitNum == 1U);
    CHECK(mob.parts.damage[kHeadCounterIndex] == 0U);
    CHECK(mob.parts.brokenMask == PartMaskBit(MobPart::Head));
    REQUIRE(fixture.HeadIncapacitated());
    CHECK(BreakageByte(mob.statusEffects) == kHeadBreakageBit);
    const StatusEffect* incapacitation = mob.statusEffects.Get(ToEffectId(kHeadStatusId - kCharacterStatusEffectIdBase));
    REQUIRE(incapacitation != nullptr);
    CHECK(incapacitation->durationMs == 30000U);
    CHECK(incapacitation->tickIntervalMs == 0U);
    CHECK(incapacitation->tier == 1U);
    CHECK(incapacitation->magnitude == 5U);

    // Hits during incapacitation neither accumulate nor resend.
    CHECK(MobBreakageBytes(fixture.Hit(kSkullSunderId, 900U), kPartMobId).empty());
    CHECK(mob.parts.damage[kHeadCounterIndex] == 0U);

    // Expiry at 30 s clears the bit with one update. The broken-once bit stays.
    const std::uint64_t expiresAt = incapacitation->ExpiresAt();
    const auto          early     = fixture.runtime.TickMobAt(kPartMobId, expiresAt - 1U);
    REQUIRE(early.Succeeded());
    CHECK(MobBreakageBytes(early.clientSends, kPartMobId).empty());
    CHECK(fixture.HeadIncapacitated());
    const auto expired = fixture.runtime.TickMobAt(kPartMobId, expiresAt);
    REQUIRE(expired.Succeeded());
    CHECK(MobBreakageBytes(expired.clientSends, kPartMobId) == std::vector<std::uint8_t>{ 0U });
    CHECK(StatusPacketCount(expired.clientSends) == 0U);
    // The client applies the cleared byte at a later result, so one with no text follows.
    const auto isCommit = [](const bahamut::protocol::SubPacket& packet)
    {
        return HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01) && packet.header.sourceId == kPartMobId &&
               ReadUInt32At(packet.payload, bahamut::protocol::map::kCommandResultAnimationOffset) == 0x7C000062U;
    };
    const auto commit = std::find_if(expired.clientSends.begin(), expired.clientSends.end(), isCommit);
    REQUIRE(commit != expired.clientSends.end());
    CHECK(std::count_if(expired.clientSends.begin(), expired.clientSends.end(), isCommit) == 1);
    CHECK(FirstBreakageIndex(expired.clientSends, kPartMobId) < static_cast<std::size_t>(commit - expired.clientSends.begin()));
    CHECK(ReadUInt16At(commit->payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) == 0U);
    CHECK_FALSE(FindResultPacket(expired.clientSends).has_value());
    CHECK_FALSE(fixture.HeadIncapacitated());
    CHECK(BreakageByte(mob.statusEffects) == 0U);
    CHECK(mob.parts.brokenMask == PartMaskBit(MobPart::Head));

    // The part accumulates again after recovery.
    static_cast<void>(fixture.Hit(kSkullSunderId, 400U));
    CHECK(mob.parts.damage[kHeadCounterIndex] == 400U);
}

TEST_CASE("A part the race lacks never counts", "[map][mob][parts][map-runtime-mob]")
{
    using namespace bahamut::map;
    PartBreakFixture fixture;
    // Skull Sunder aims at the head (part 5); a race the table omits has the body only.
    fixture.mob->mobRaceId = kUnlistedRaceId;
    CHECK(PartsForRace(kUnlistedRaceId) == PartMaskBit(MobPart::Body));
    const auto sends = fixture.Hit(kSkullSunderId, 3000U);
    CHECK(fixture.mob->parts.damage == std::array<std::uint32_t, 8>{});
    CHECK(fixture.mob->parts.brokenMask == 0U);
    CHECK_FALSE(fixture.HeadIncapacitated());
    CHECK(MobBreakageBytes(sends, kPartMobId).empty());
    for (const auto& packet : sends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::CommandResultX01))
        {
            CHECK(ReadUInt16At(packet.payload, bahamut::protocol::map::kCommandResultX01TextIdOffset) != kPartBreakDamageTextId);
        }
    }
}

TEST_CASE("A chant start during incapacitation keeps the breakage bit", "[map][mob][parts][readies][map-runtime-mob]")
{
    using namespace bahamut::map;
    auto seed                      = MakeCharacter(152U);
    seed.parameters.mainSkillLevel = seed.classLevels.thm = 47U;
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(seed, { 152U });
    bahamut::map::MapRuntime&                          runtime = primed.runtime;
    auto*                                              player  = runtime.Sessions().GetSession(0x100);
    REQUIRE(player != nullptr);
    REQUIRE(player->character);
    player->character->parameters.hp = player->character->parameters.hpMax = 1000;
    player->character->position                                            = { 0, 0, 0, 0 };
    auto       skillRows                                                   = LoadMobSkillsList();
    const auto selected                                                    = std::find_if(skillRows.begin(), skillRows.end(), [](const MobSkill& row)
                                                                                          {
                                           return row.id == 23001U;
                                                                                          });
    REQUIRE(selected != skillRows.end());
    BattleCommandSpec spec = selected->battle;
    spec.castType          = 13U;
    REQUIRE(runtime.BattleCommands().Register(23001U, spec));
    MobSkillListCatalog lists;
    lists.Add(93U, 23001U);
    runtime.SetMobSkillLists(std::move(lists));
    constexpr std::uint32_t actor = 0x400B0093;
    auto&                   mob   = runtime.Mobs().GetOrCreate(actor);
    mob.actorId                   = actor;
    mob.classId                   = 2105313U;
    mob.poolId                    = 101119U;
    mob.battleNpcId               = 152457U;
    mob.currentJob                = 2U;
    mob.level                     = 47U;
    mob.zoneId                    = player->character->currentZoneId;
    mob.hp = mob.hpMax = 500;
    mob.position = mob.homePosition = { 2, 0, 0, 0 };
    mob.isHostile                   = true;
    mob.skillListId                 = 93;
    mob.combatDecisionDraw          = []
    {
        return 0.0;
    };
    mob.tp             = 1000U;
    mob.combatDelayMs  = 100000U;
    mob.currentAIState = MobAIState::Engaged;
    mob.enmity.AddEnmity(player->character->id, 100.0);
    mob.activeBattleCommand.MarkAttacked(1000);
    REQUIRE(mob.statusEffects.Add(MakeHeadIncapacitation()) == AddResult::Applied);

    const MapMobTickResult readies = runtime.TickMobAt(actor, 1000);
    REQUIRE(readies.Succeeded());
    REQUIRE(mob.readyingSkill);
    const auto chant = std::find_if(readies.clientSends.begin(), readies.clientSends.end(), [](const auto& packet)
                                    {
                                        return IsMobChantPacket(packet, actor, 0xD0U, 0U);
                                    });
    REQUIRE(chant != readies.clientSends.end());
    CHECK(ReadUInt8At(chant->payload, 0x00) == kHeadBreakageBit);

    // The clear that follows the skill keeps the bit as well.
    const MapMobTickResult resolved = runtime.TickMobAt(actor, 4000);
    REQUIRE(resolved.Succeeded());
    const auto cleared = std::find_if(resolved.clientSends.begin(), resolved.clientSends.end(), [](const auto& packet)
                                      {
                                          return IsMobChantPacket(packet, actor, 0U, 0U);
                                      });
    REQUIRE(cleared != resolved.clientSends.end());
    CHECK(ReadUInt8At(cleared->payload, 0x00) == kHeadBreakageBit);
}

TEST_CASE("Part damage and breaks reset on respawn and persist through a leash", "[map][mob][parts][map-runtime-mob]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kZoneId    = 23001U;
    constexpr std::uint32_t kAmbientId = 0x23001176U;
    constexpr std::uint32_t kTargetId  = 0x23001177U;
    for (const bool pathAvailable : { true, false })
    {
        INFO("path available " << pathAvailable);
        ZoneDefinition zone = MakeZone(kZoneId);
        zone.loadNavMesh    = true;
        ZoneRegistry zoneRegistry;
        static_cast<void>(zoneRegistry.AddZone(zone));
        auto             calls = std::make_shared<PursuitNavmeshCalls>();
        SeededMapRuntime runtime(zoneRegistry, std::make_unique<RecordingPursuitNavmeshLoader>(calls, pathAvailable));
        runtime.SetAmbientMobSpawns({ MakeLeashTestSpawn(973U, kAmbientId, kZoneId, { 0.0, 0.0, 0.0, 0.0 }, 1U) });
        MobState& target = runtime.Mobs().GetOrCreate(kTargetId);
        target.actorId   = kTargetId;
        target.zoneId    = kZoneId;
        target.hp        = 100U;
        target.hpMax     = 100U;

        MobState& ambient = runtime.Mobs().GetOrCreate(kAmbientId);
        REQUIRE(ambient.statusEffects.Add(MakeHeadIncapacitation()) == AddResult::Applied);
        ambient.parts.damage[2]  = 123U;
        ambient.parts.brokenMask = PartMaskBit(MobPart::Head);
        ambient.position.x       = 60.0;
        ambient.currentAIState   = MobAIState::Engaged;
        ambient.enmity.AddEnmity(kTargetId, 100.0);
        REQUIRE(runtime.TickMobAt(kAmbientId, 1000U).Succeeded());

        if (pathAvailable)
        {
            // The leash walks the mob home and keeps its part state.
            const MobState* returning = runtime.Mobs().Get(kAmbientId);
            REQUIRE(returning != nullptr);
            CHECK(returning->currentAIState == MobAIState::Returning);
            CHECK(returning->parts.damage[2] == 123U);
            CHECK(returning->parts.brokenMask == PartMaskBit(MobPart::Head));
            CHECK(BreakageByte(returning->statusEffects) == kHeadBreakageBit);
            continue;
        }
        REQUIRE(runtime.Mobs().Get(kAmbientId) == nullptr);
        runtime.TickMobs(2000U);
        const MobState* respawned = runtime.Mobs().Get(kAmbientId);
        REQUIRE(respawned != nullptr);
        CHECK(respawned->parts.damage == std::array<std::uint32_t, 8>{});
        CHECK(respawned->parts.brokenMask == 0U);
        CHECK(BreakageByte(respawned->statusEffects) == 0U);
    }
}

TEST_CASE("Part break accounting compares against a quarter of max HP", "[map][mob][parts][map-runtime-mob]")
{
    bahamut::test::LoadShippedMobPartRules();
    using namespace bahamut::map;
    MobPartState state;
    CHECK_FALSE(AccumulatePartDamage(state, MobPart::Head, 249U, 1000U));
    CHECK(state.damage[kHeadCounterIndex] == 249U);
    CHECK(AccumulatePartDamage(state, MobPart::Head, 1U, 1000U));
    CHECK(state.damage[kHeadCounterIndex] == 0U);
    CHECK(state.brokenMask == PartMaskBit(MobPart::Head));
    // The surplus is discarded.
    CHECK(AccumulatePartDamage(state, MobPart::Legs, 900U, 1000U));
    CHECK(state.damage[3] == 0U);
    CHECK(state.brokenMask == (PartMaskBit(MobPart::Head) | PartMaskBit(MobPart::Legs)));
}

TEST_CASE("A player streaming in a broken mob receives the current breakage byte", "[map][mob][parts][stream][map-runtime-mob]")
{
    using namespace bahamut::map;
    auto                    character = bahamut::test::TestChar::Create(MakeCharacter());
    constexpr std::uint32_t kZoneId   = 23001U;
    const std::uint32_t     kMob      = MakeNpcActorId(kZoneId, kAmbientMobActorNumberBase + 42U);
    ZoneRegistry            zones     = MakeZoneRegistry({ kZoneId });
    SeededMapRuntime        runtime(zones);
    runtime.SetAmbientMobSpawns({ MakeLeashTestSpawn(992U, kMob, kZoneId, { 30.0, 0.0, 0.0, 0.0 }) });
    PrimeLoggedInRuntime(runtime);
    REQUIRE(IsStreamedFor(runtime, 0x100, kMob));
    MobState& mob = runtime.Mobs().GetOrCreate(kMob);

    const auto streamIn = [&]
    {
        // Out of range by live pose, then back in.
        mob.position = { -70.0, 0.0, 0.0, 0.0 };
        REQUIRE(MovePlayerTo(runtime, 0.0F).has_value());
        REQUIRE_FALSE(IsStreamedFor(runtime, 0x100, kMob));
        mob.position      = { 20.0, 0.0, 0.0, 0.0 };
        const auto result = MovePlayerTo(runtime, 0.0F);
        REQUIRE(result.has_value());
        REQUIRE(IsStreamedFor(runtime, 0x100, kMob));
        return MobBreakageBytes(result->clientSends, kMob);
    };

    CHECK(streamIn() == std::vector<std::uint8_t>{ 0U });

    auto incapacitation      = MakeHeadIncapacitation();
    incapacitation.appliedAt = 1000U;
    REQUIRE(mob.statusEffects.Add(incapacitation) == AddResult::Applied);
    CHECK(streamIn() == std::vector<std::uint8_t>{ kHeadBreakageBit });

    REQUIRE(runtime.TickMobAt(kMob, incapacitation.ExpiresAt()).Succeeded());
    REQUIRE_FALSE(mob.statusEffects.Has(incapacitation.id));
    CHECK(streamIn() == std::vector<std::uint8_t>{ 0U });
}

TEST_CASE("A player streaming in a mob receives its live statuses in the first status snapshot", "[map][mob][stream][lua][map-runtime-mob]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t kZoneId        = 23001U;
    constexpr std::uint32_t kObserver      = 0x200U;
    constexpr std::uint16_t kSleepSpell    = 27306U;
    constexpr std::uint16_t kSleepClientId = 28001U;
    const std::uint32_t     kMob           = MakeNpcActorId(kZoneId, kAmbientMobActorNumberBase + 43U);

    std::vector<bahamut::test::TestChar> characters;
    auto                                 seed = MakeCharacter(kZoneId);
    // The combat fixture has no item catalog for first-login starter equipment.
    seed.playTime = 1U;
    characters.push_back(bahamut::test::TestChar::Create(std::move(seed)));
    ZoneRegistry                    zones = MakeZoneRegistry({ kZoneId });
    bahamut::lua::LuaHost           host{ std::filesystem::current_path() / "scripts" };
    bahamut::map::LuaHostMapRuntime lua{ host };
    SeededMapRuntime                runtime{ zones, lua };
    REQUIRE(host.StartupSucceeded());
    runtime.SetAmbientMobSpawns({ MakeLeashTestSpawn(993U, kMob, kZoneId, { 15.0, 0.0, 0.0, 0.0 }) });
    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characters, runtime, kObserver);
    auto* caster   = runtime.Sessions().GetSession(0x100U);
    auto* observer = runtime.Sessions().GetSession(kObserver);
    REQUIRE((caster && caster->character));
    REQUIRE((observer && observer->character));
    REQUIRE(IsStreamedFor(runtime, 0x100U, kMob));

    // A Thaumaturge with enough MP and skill for the loaded Sleep spell.
    auto& character         = *caster->character;
    character.parameters.hp = character.parameters.hpMax = 1000U;
    character.parameters.mp = character.parameters.mpMax = 1000U;
    character.parameters.mainSkill                       = bahamut::ClassId::Cnj;
    character.parameters.mainSkillLevel                  = 50U;
    REQUIRE(character.classLevels.SetLevelForClassId(bahamut::ClassId::Cnj, 50U));
    character.currentJob = bahamut::ClassId::Whm;
    character.actorState = bahamut::protocol::map::kSetActorStateActive;
    caster->actorModifiers.clear();
    caster->magicAccuracy = 302U;
    for (const auto& spell : LoadSpellList())
    {
        REQUIRE(runtime.BattleCommands().Register(spell.id, spell.battle));
    }
    // Chance 0.4995 against a roll of 0.4 lands the status without resistance.
    auto spec = runtime.BattleCommands().Lookup(kSleepSpell);
    REQUIRE(spec);
    spec->statusChance = 0.5F;
    REQUIRE(runtime.BattleCommands().Register(kSleepSpell, *spec));
    sol::state_view(host.RawState()).script("math.random = function() return 0.4 end");

    MobState& mob = runtime.Mobs().GetOrCreate(kMob);
    mob.level     = 50U;
    mob.hp = mob.hpMax    = 10000U;
    mob.magicEvasion      = 0U;
    mob.isHostile         = true;
    mob.mobModifiers[80U] = 0;
    REQUIRE_FALSE(mob.statusEffects.Has(ToEffectId(kSleepClientId)));

    const auto statusIdsOf = [&](const std::vector<bahamut::protocol::SubPacket>& sends)
    {
        std::vector<std::uint16_t> ids;
        for (const bahamut::protocol::SubPacket& packet : sends)
        {
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorStatusAll) &&
                packet.header.sourceId == kMob && packet.header.targetId == kObserver)
            {
                ids.push_back(ReadUInt16At(packet.payload, 0));
            }
        }
        return ids;
    };
    const auto observerTo = [&](const float x)
    {
        auto result = MovePlayerTo(runtime, x, kObserver);
        REQUIRE(result.has_value());
        return std::move(*result);
    };
    const auto leave = [&]
    {
        static_cast<void>(observerTo(-70.0F));
        REQUIRE_FALSE(IsStreamedFor(runtime, kObserver, kMob));
    };
    const auto enter = [&]
    {
        const auto result = observerTo(0.0F);
        REQUIRE(IsStreamedFor(runtime, kObserver, kMob));
        return statusIdsOf(result.clientSends);
    };

    // Control: with no live status the first snapshot is empty.
    leave();
    CHECK(enter() == std::vector<std::uint16_t>{ 0U });

    // The observer is out of range while the spell lands, so only the first
    // publication on re-entry can carry the status.
    leave();
    caster->activeBattleCommand.Cancel(10000U);
    caster->battleCommandReadyAt.erase(kSleepSpell);
    REQUIRE(runtime.CastBattleCommand(caster->sessionId, kSleepSpell, kMob, 10000U).Succeeded());
    const auto cast = runtime.TickBattleCommandsAt(caster->sessionId, 10000U + spec->castTimeMs + 1000U);
    REQUIRE(cast.Succeeded());
    REQUIRE(cast.finalized);
    REQUIRE(mob.statusEffects.Has(ToEffectId(kSleepClientId)));
    CHECK(enter() == std::vector<std::uint16_t>{ kSleepClientId });
}

TEST_CASE("A reused content mob row resets its part state", "[map][mob][parts][content][map-runtime-mob]")
{
    using namespace bahamut::map;
    // The first content area takes slot 0 and finds a row an earlier run left there.
    constexpr std::uint32_t kContentZoneId = 193U;
    constexpr std::uint32_t kContentMobId  = 193000U;
    constexpr std::uint32_t kSlot          = 0U;
    const MapSettings       priorSettings  = ActiveMapSettings();
    SetActiveMapSettings(MapSettings{});

    struct RestoreSettings
    {
        MapSettings prior;

        ~RestoreSettings()
        {
            SetActiveMapSettings(prior);
        }
    } restore{ priorSettings };

    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(bahamut::test::TestChar::Create(MakeCharacter()));
    ZoneRegistry      zones = MakeZoneRegistry({ 23001U, kContentZoneId });
    FakeMapLuaRuntime lua;

    const std::uint32_t directorActorId = MakeDirectorActorId(23001, 0);
    MapLuaRuntimeAction createContentArea;
    createContentArea.kind                     = MapLuaRuntimeActionKind::ZoneCreateContentArea;
    createContentArea.actorId                  = directorActorId;
    createContentArea.memberActorId            = 0x100;
    createContentArea.contentAreaClassPath     = "/Area/PrivateArea/Content/PrivateAreaMasterSimpleContent";
    createContentArea.contentAreaContentScript = "man0l01";
    createContentArea.contentAreaName          = "SimpleContent30002";
    createContentArea.directorPath             = "Quest/QuestDirectorMan0l001";
    MapLuaRuntimeAction addDirector;
    addDirector.kind    = MapLuaRuntimeActionKind::AddDirector;
    addDirector.actorId = directorActorId;
    MapLuaRuntimeAction addDirectorMember;
    addDirectorMember.kind          = MapLuaRuntimeActionKind::DirectorAddMember;
    addDirectorMember.actorId       = directorActorId;
    addDirectorMember.memberActorId = directorActorId;
    MapLuaRuntimeAction startDirector;
    startDirector.kind                   = MapLuaRuntimeActionKind::DirectorStartDirector;
    startDirector.actorId                = directorActorId;
    startDirector.directorSpawnImmediate = false;
    MapLuaRuntimeAction startContentGroup;
    startContentGroup.kind    = MapLuaRuntimeActionKind::DirectorStartContentGroup;
    startContentGroup.actorId = directorActorId;
    MapLuaRuntimeAction contentZoneChange;
    contentZoneChange.kind                  = MapLuaRuntimeActionKind::WorldManagerDoZoneChangeContent;
    contentZoneChange.actorId               = 0x100;
    contentZoneChange.contentAreaId         = 0;
    contentZoneChange.hasContentAreaId      = true;
    contentZoneChange.spawnType             = 16;
    contentZoneChange.destinationPosition   = CharacterPosition{ -5.0, 16.35, 6.0, 0.5 };
    lua.runtimeActionHook                   = MapLuaHookKind::OnLogin;
    lua.runtimeActions                      = { createContentArea, addDirector, addDirectorMember, startDirector, startContentGroup, contentZoneChange };
    lua.contentHookExecuted                 = true;
    lua.runtimeActions[0].destinationZoneId = kContentZoneId;
    lua.contentHookScriptPath               = "instances/quests/Rhotano_Sea/Shapeless_Melody";
    lua.contentRuntimeActionsFactory        = [](const MapSession& session, std::uint32_t contentAreaId, std::string_view functionName)
    {
        std::vector<MapLuaRuntimeAction> actions;
        const auto                       area = std::find_if(session.contentAreas.begin(), session.contentAreas.end(), [contentAreaId](const MapContentAreaState& candidate)
                                                             {
                                           return candidate.contentAreaId == contentAreaId;
                                                             });
        if (functionName != "onCreate" || area == session.contentAreas.end())
        {
            return actions;
        }
        for (const std::uint32_t battleNpcId : { 193003U, kContentMobId, 193001U })
        {
            const MapContentBattleSpawnPoint* spawnPoint = ProductionMobSpawnPoints().FindByBattleNpcId(battleNpcId);
            if (spawnPoint == nullptr)
            {
                return actions;
            }
            MapLuaRuntimeAction spawn;
            spawn.kind                 = MapLuaRuntimeActionKind::ContentAreaSpawnBattleNpc;
            spawn.contentAreaId        = area->contentAreaId;
            spawn.hasContentAreaId     = true;
            spawn.battleNpcId          = spawnPoint->battleNpcId;
            spawn.battleNpcPoolId      = spawnPoint->battleNpcPoolId;
            spawn.actorId              = MakeContentBattleNpcActorId(spawnPoint->zoneId, kSlot, spawnPoint->battleNpcId);
            spawn.contentActorClassId  = spawnPoint->actorClassId;
            spawn.contentActorUniqueId = std::string(spawnPoint->uniqueId);
            spawn.contentActorPosition = spawnPoint->position;
            actions.push_back(spawn);
        }
        return actions;
    };
    SeededMapRuntime runtime(zones, lua);
    runtime.SetMobSpawnPoints(ProductionMobSpawnPoints());

    const std::uint32_t actorId = MakeContentBattleNpcActorId(kContentZoneId, kSlot, kContentMobId);

    MobState& stale = runtime.Mobs().GetOrCreate(actorId);
    stale.actorId   = actorId;
    REQUIRE(stale.statusEffects.Add(MakeHeadIncapacitation()) == AddResult::Applied);
    stale.parts.damage[kHeadCounterIndex] = 321U;
    stale.parts.brokenMask                = PartMaskBit(MobPart::Head);

    const auto login = BuildLanguageCodePacket(0x100, 1);
    REQUIRE(login.has_value());
    const auto bytes = MakeStream({ *login });
    REQUIRE(bytes.has_value());
    const MapRuntimeResult loginResult = RunControlThenClientStream(runtime, runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }), *bytes);
    INFO("login failure: " << loginResult.luaRuntimeStatus.message);
    REQUIRE(loginResult.Succeeded());

    const MobState* mob = runtime.Mobs().Get(actorId);
    REQUIRE(mob != nullptr);
    CHECK(mob->owningSessionId == 0x100U);
    CHECK(mob->parts.damage == std::array<std::uint32_t, 8>{});
    CHECK(mob->parts.brokenMask == 0U);
    CHECK(BreakageByte(mob->statusEffects) == 0U);
}

TEST_CASE("An incapacitated part skips only the random TP moves that need it", "[map][mob][parts][map-runtime-mob]")
{
    bahamut::test::LoadShippedMobPartRules();
    using namespace bahamut::map;
    constexpr std::uint32_t                            kClawId   = 23102U; // frenzied_claw: needs both arms
    constexpr std::uint32_t                            kAttackId = 23001U; // attack: needs no part
    auto                                               seed      = MakeCharacter(152U);
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(seed, { 152U });
    bahamut::map::MapRuntime&                          runtime = primed.runtime;
    auto*                                              player  = runtime.Sessions().GetSession(0x100);
    REQUIRE(player != nullptr);
    REQUIRE(player->character);
    player->character->parameters.hp = player->character->parameters.hpMax = 1000;
    player->character->position                                            = { 0, 0, 0, 0 };
    const auto skillRows                                                   = LoadMobSkillsList();
    for (const std::uint32_t id : { kClawId, kAttackId })
    {
        const auto row = std::find_if(skillRows.begin(), skillRows.end(), [id](const MobSkill& entry)
                                      {
                                          return entry.id == id;
                                      });
        REQUIRE(row != skillRows.end());
        REQUIRE(runtime.BattleCommands().Register(id, row->battle));
    }
    MobSkillListCatalog lists;
    lists.Add(93U, kClawId);
    lists.Add(93U, kAttackId);
    runtime.SetMobSkillLists(std::move(lists));
    constexpr std::uint32_t actor = 0x400B0093;
    auto&                   mob   = runtime.Mobs().GetOrCreate(actor);
    mob.actorId                   = actor;
    mob.classId                   = 2105313U;
    mob.poolId                    = 101119U;
    mob.battleNpcId               = 152457U;
    mob.currentJob                = 2U;
    mob.level                     = 47U;
    mob.zoneId                    = player->character->currentZoneId;
    mob.hp = mob.hpMax = 500;
    mob.position = mob.homePosition = { 2, 0, 0, 0 };
    mob.isHostile                   = true;
    mob.skillListId                 = 93;
    mob.combatDecisionDraw          = []
    {
        return 0.0;
    };
    mob.tp             = 1000U;
    mob.combatDelayMs  = 100000U;
    mob.currentAIState = MobAIState::Engaged;
    mob.enmity.AddEnmity(player->character->id, 100.0);
    mob.activeBattleCommand.MarkAttacked(1000);

    const auto effectIdOf = [](const MobPart part)
    {
        return ToEffectId(PartIncapacitationStatusId(part) - kCharacterStatusEffectIdBase);
    };
    const auto incapacitate = [&](const MobPart part)
    {
        StatusEffect effect;
        effect.id         = effectIdOf(part);
        effect.magnitude  = static_cast<std::uint32_t>(part);
        effect.durationMs = 30000U;
        effect.tier       = 1U;
        effect.appliedAt  = 1000U;
        REQUIRE(mob.statusEffects.Add(effect) == AddResult::Applied);
    };

    SECTION("with every part intact the arm move is the first pick")
    {
        REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
        REQUIRE(mob.activeSkillRequest);
        CHECK(mob.activeSkillRequest->commandId == kClawId);
    }
    SECTION("either incapacitated arm skips the arm move")
    {
        incapacitate(GENERATE(MobPart::RightArm, MobPart::LeftArm));
        REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
        REQUIRE(mob.activeSkillRequest);
        CHECK(mob.activeSkillRequest->commandId == kAttackId);
    }
    SECTION("an unrelated part leaves the arm move in the pick")
    {
        incapacitate(MobPart::Head);
        REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
        REQUIRE(mob.activeSkillRequest);
        CHECK(mob.activeSkillRequest->commandId == kClawId);
    }
    SECTION("the arm move returns once the incapacitation ends")
    {
        incapacitate(MobPart::RightArm);
        REQUIRE(mob.statusEffects.Remove(effectIdOf(MobPart::RightArm)));
        REQUIRE(runtime.TickMobAt(actor, 1000U).Succeeded());
        REQUIRE(mob.activeSkillRequest);
        CHECK(mob.activeSkillRequest->commandId == kClawId);
    }
}

namespace
{

// A confirmed solo player on the Gigantoad zone with a recording command runtime,
// so a weaponskill row of a chosen amount can land on a mob that carries loot.
struct PartLootFixture
{
    bahamut::test::TestChar          character = MakePartyLootMobCharacter();
    PartyLootWorldPublication        publication{ MakePartyLootWorldPublication(character) };
    bahamut::map::ZoneRegistry       zones = MakeZoneRegistry({ 135U });
    RecordingMobBattleCommandRuntime lua;
    bahamut::map::SeededMapRuntime   runtime{ zones, lua };
    bahamut::map::MapSession*        player = nullptr;
    bahamut::map::MobState*          mob    = nullptr;
    unsigned                         draws  = 0U;
    std::uint64_t                    now    = 1000U;

    explicit PartLootFixture(std::vector<bahamut::map::data::mobs::LootDrop> drops)
    {
        bahamut::test::LoadShippedMobPartRules();
        using namespace bahamut::map;
        REQUIRE(character.Error().empty());
        REQUIRE(runtime.ProcessSessionBegin(publication.begin).Succeeded());
        REQUIRE(runtime.Social().ProcessPartySync(publication.party).Succeeded());
        player = runtime.Sessions().GetSession(character.CharacterId());
        REQUIRE((player != nullptr && player->character));
        player->zoneInComplete           = true;
        player->character->actorState    = bahamut::protocol::map::kSetActorStateActive;
        player->character->parameters.hp = player->character->parameters.hpMax = 10000U;
        BattleCommandSpec weaponSkill;
        weaponSkill.commandType = BattleCommandType::WeaponSkill;
        weaponSkill.scriptName  = "actions/weaponskills/skull_sunder";
        weaponSkill.range       = 15U;
        weaponSkill.rangeHeight = 10U;
        weaponSkill.mainTarget  = 768U;
        weaponSkill.tpCost      = 1000U;
        for (const std::uint16_t id : { kSkullSunderId, kUnlistedSkillId })
        {
            REQUIRE(runtime.BattleCommands().Register(id, weaponSkill));
        }
        auto loot      = std::make_shared<data::mobs::LootDefinition>();
        loot->drops    = std::move(drops);
        mob            = &runtime.Mobs().GetOrCreate(kPartMobId);
        mob->actorId   = kPartMobId;
        mob->classId   = 2103103U;
        mob->zoneId    = 135U;
        mob->isHostile = true;
        mob->hpMax     = 4000U;
        mob->hp        = 4000U;
        mob->position  = player->character->position;
        mob->loot      = loot;
        // Flytrap: its head breaks.
        mob->mobRaceId = kFlytrapRaceId;
        SetRacePartMasks(DecodeRacePartMasks(data::ReadFile("data/mob_race_parts.yaml")));
        // The terminal skin draw loses, so no grant reaches the database.
        runtime.SetNormalLootDraw([this]
                                  {
                                      ++draws;
                                      return 99.0;
                                  });
    }

    ~PartLootFixture()
    {
        bahamut::map::SetRacePartMasks({});
    }

    std::vector<bahamut::protocol::SubPacket> Hit(const std::uint16_t commandId, const std::uint16_t amount)
    {
        lua.playerBattleActionAmount     = amount;
        player->character->parameters.tp = 3000U;
        player->battleCommandReadyAt.clear();
        const auto cast = runtime.CastBattleCommand(player->sessionId, commandId, kPartMobId, now);
        INFO("cast error " << static_cast<int>(cast.error));
        REQUIRE(cast.Succeeded());
        const bahamut::map::MapBattleCommandTickResult tick = runtime.TickBattleCommandsAt(player->sessionId, now + 2100U);
        REQUIRE(tick.Succeeded());
        now += 10000U;
        return tick.clientSends;
    }
};

bahamut::map::data::mobs::LootDrop SkinRow(const std::uint8_t requiredPart)
{
    return { 10007005U, 1U, 5.0, requiredPart };
}

} // namespace

TEST_CASE("A killing blow that crosses the threshold breaks its part for loot", "[map][mob][parts][loot][map-runtime-mob]")
{
    using namespace bahamut::map;
    SECTION("the killing weaponskill breaks the head and releases the head-gated skin")
    {
        PartLootFixture fixture({ SkinRow(5U) });
        fixture.mob->hp = 100U;
        static_cast<void>(fixture.Hit(kSkullSunderId, 1200U));
        CHECK(fixture.mob->hp == 0U);
        CHECK(fixture.mob->parts.brokenMask == PartMaskBit(MobPart::Head));
        CHECK(fixture.draws == 1U);
    }
    SECTION("a killing blow outside the part table leaves the gated skin held")
    {
        PartLootFixture fixture({ SkinRow(5U) });
        fixture.mob->hp = 100U;
        static_cast<void>(fixture.Hit(kUnlistedSkillId, 1200U));
        CHECK(fixture.mob->hp == 0U);
        CHECK(fixture.mob->parts.brokenMask == 0U);
        CHECK(fixture.draws == 0U);
    }
}

TEST_CASE("A multirow loot table rolls only rows whose parts broke", "[map][mob][parts][loot][map-runtime-mob]")
{
    using namespace bahamut::map;
    PartLootFixture fixture({ SkinRow(5U), SkinRow(4U) });
    fixture.mob->hp = 100U;
    static_cast<void>(fixture.Hit(kSkullSunderId, 1200U));
    CHECK(fixture.mob->hp == 0U);
    CHECK(fixture.mob->parts.brokenMask == PartMaskBit(MobPart::Head));
    CHECK(fixture.draws == 1U);
}

TEST_CASE("A killing break orders the incapacitated row before the defeat row", "[map][mob][parts][map-runtime-mob]")
{
    PartLootFixture fixture({});
    fixture.mob->hp   = 100U;
    const auto sends  = fixture.Hit(kSkullSunderId, 1200U);
    const auto result = FindResultPacket(sends);
    CHECK(fixture.mob->hp == 0U);
    REQUIRE(result.has_value());
    // The bit still goes out once, ahead of the kill shot's result.
    CHECK(MobBreakageBytes(sends, kPartMobId) == std::vector<std::uint8_t>{ kHeadBreakageBit });
    CHECK(FirstBreakageIndex(sends, kPartMobId) < result->index);
    REQUIRE(result->rows.size() == 3U);
    CHECK(result->rows[0].textId == kPartBreakDamageTextId);
    CHECK(result->rows[0].param == kFlytrapMawRow);
    CHECK(result->rows[1].textId == kPartBreakTextId);
    CHECK(result->rows[1].param == kFlytrapMawRow);
    CHECK(result->rows[1].effectId == 0U);
    CHECK(result->rows[2].textId == kDefeatTextId);
    CHECK(result->rows[2].target == kPartMobId);
}

TEST_CASE("A hit that interrupts a cast and breaks a part leaves the break byte last", "[map][mob][parts][map-runtime-mob]")
{
    using namespace bahamut::map;
    // The interrupt roll hashes the wall clock and is capped at 95 percent, so a single
    // attempt can legitimately miss. Retry on fresh fixtures until an attempt interrupts;
    // the miss probability across all attempts is negligible.
    constexpr int kMaxAttempts = 64;
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt)
    {
        PartLootFixture fixture({});
        MobState&       mob = *fixture.mob;
        mob.spellId         = 27300U;
        mob.castMs          = 3000U;
        mob.castType        = 2U;
        mob.casting         = true;
        mob.castStartMs     = 0U;
        mob.level           = 1U;
        const auto sends    = fixture.Hit(kSkullSunderId, 3900U);
        if (mob.casting)
        {
            continue;
        }
        CHECK(fixture.mob->statusEffects.Has(ToEffectId(kHeadStatusId - kCharacterStatusEffectIdBase)));
        const auto bytes = MobBreakageBytes(sends, kPartMobId);
        REQUIRE_FALSE(bytes.empty());
        CHECK(bytes.back() == kHeadBreakageBit);
        return;
    }
    FAIL("no attempt interrupted the cast");
}

TEST_CASE("An incomplete mob auto-attack callback applies no hit and no counter", "[map][mob][combat-completion][map-runtime-mob]")
{
    for (const bool waiting : { false, true })
    {
        CAPTURE(waiting);
        PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
        auto& [characterFixture, zoneRegistry, luaRuntime, runtime] = primed;
        luaRuntime.mobBattleCallbackFails                           = !waiting;
        luaRuntime.mobBattleParkedCoroutineId                       = waiting ? 91U : 0U;
        const VengeanceSwing swing                                  = RunVengeanceSwing(runtime, luaRuntime, 0);

        REQUIRE(luaRuntime.requests.size() == 1U);
        std::size_t mobResults = 0U;
        static_cast<void>(FindResultFrom(swing.tick.clientSends, kVengeanceMobId, mobResults));
        CHECK(mobResults == 0U);
        CHECK(swing.player->character->parameters.hp == 2000U);
        CHECK(swing.mob->hp == 5000U);
        CHECK(luaRuntime.releasedCoroutines == (waiting ? std::vector<std::uint64_t>{ 91U } : std::vector<std::uint64_t>{}));
    }
}

namespace
{

struct IncompleteMobCallback
{
    bahamut::map::MapLuaRuntimeError error;
    bool                             executed;
    std::uint64_t                    coroutineId;
};

// Failed with and without execution and no coroutine, succeeded but retaining
// a coroutine with and without execution, and failed while retaining one.
constexpr std::array<IncompleteMobCallback, 5> kIncompleteMobCallbacks{ {
    { bahamut::map::MapLuaRuntimeError::HookFailed, false, 0U },
    { bahamut::map::MapLuaRuntimeError::HookFailed, true, 0U },
    { bahamut::map::MapLuaRuntimeError::None, true, 701U },
    { bahamut::map::MapLuaRuntimeError::None, false, 701U },
    { bahamut::map::MapLuaRuntimeError::HookFailed, true, 702U },
} };

constexpr std::uint32_t kCompletionPlayerId = 0x100U;
constexpr std::uint32_t kCompletionCasterId = 0x400B0089U;
constexpr std::uint32_t kCompletionMateBase = 0x400C8900U;
constexpr std::uint32_t kCompletionMateId   = kCompletionMateBase + 1U;
constexpr std::uint16_t kFireId             = 27310U;
constexpr std::uint16_t kStoneId            = 27355U;
constexpr std::uint16_t kOverpowerId        = 27199U;
constexpr std::uint32_t kDarkSealId         = 223229U;
constexpr std::uint32_t kResonanceId        = 223230U;
constexpr std::uint32_t kFireCost           = 363U;
constexpr std::uint32_t kStoneCost          = 97U;

[[nodiscard]] MobBattleOutcome CompletedMobOutcome(
    const std::uint16_t                row,
    const std::optional<std::uint32_t> sourceMp = std::nullopt)
{
    MobBattleOutcome outcome;
    outcome.rowAmount = row;
    outcome.sourceMp  = sourceMp;
    return outcome;
}

[[nodiscard]] MobBattleOutcome IncompleteMobOutcome(
    const IncompleteMobCallback&       variant,
    const std::uint16_t                row,
    const std::optional<std::uint32_t> sourceMp)
{
    MobBattleOutcome outcome = CompletedMobOutcome(row, sourceMp);
    outcome.error            = variant.error;
    outcome.executed         = variant.executed;
    outcome.eventCoroutineId = variant.coroutineId;
    return outcome;
}

// Completed without a hook result: no row and no resource write.
[[nodiscard]] MobBattleOutcome NotExecutedMobOutcome()
{
    MobBattleOutcome outcome;
    outcome.executed = false;
    return outcome;
}

// A retained coroutine is released once; ID 0 is never released.
[[nodiscard]] std::vector<std::uint64_t> ExpectedReleases(const IncompleteMobCallback& variant)
{
    return variant.coroutineId != 0U ? std::vector<std::uint64_t>{ variant.coroutineId } : std::vector<std::uint64_t>{};
}

[[nodiscard]] std::uint32_t MateId(const std::uint32_t index)
{
    return kCompletionMateBase + index;
}

[[nodiscard]] std::uint64_t StatusGeneration(const bahamut::map::StatusEffectContainer& statuses, const std::uint32_t fullId)
{
    const bahamut::map::StatusEffect* effect = bahamut::map::FindCombatStatus(statuses, fullId);
    return effect != nullptr ? effect->instanceGeneration : 0U;
}

// Result packets (X00, X01, X10 and X18) one source sent.
[[nodiscard]] std::size_t CountCommandResultsFrom(
    const std::vector<bahamut::protocol::SubPacket>& sends,
    const std::uint32_t                              sourceActorId)
{
    return static_cast<std::size_t>(std::count_if(
        sends.begin(),
        sends.end(),
        [sourceActorId](const bahamut::protocol::SubPacket& packet)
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

// The pools one callback saw when it ran.
struct ObservedMobCall
{
    std::uint32_t              target   = 0U;
    std::uint32_t              sourceMp = 0U;
    std::uint16_t              sourceTp = 0U;
    std::uint32_t              playerHp = 0U;
    std::vector<std::uint32_t> mateHp;
};

// Owns a logged-in runtime, the harness player and the player-side mobs one
// native mob source targets. The source and every target start at full pools.
struct CombatCompletionFixture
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
        std::uint64_t                                    decoy           = 0U;
    };

    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed;
    bahamut::map::MapRuntime&                          runtime;
    RecordingMobBattleCommandRuntime&                  lua;
    std::uint32_t                                      zoneId;
    bahamut::map::MapSession*                          player = nullptr;
    bahamut::map::MobState*                            caster = nullptr;
    bahamut::map::BattleCommandSpec                    spec;
    std::vector<std::uint32_t>                         mates;
    std::vector<ObservedMobCall>                       observed;
    std::uint32_t                                      decoyId = 0U;
    Admission                                          admission;

    CombatCompletionFixture(bahamut::map::CharacterCore character, std::vector<std::uint32_t> zoneIds, const std::uint32_t mobZoneId)
    : primed(std::move(character), std::move(zoneIds))
    , runtime(primed.runtime)
    , lua(primed.luaRuntime)
    , zoneId(mobZoneId)
    {
        player = runtime.Sessions().GetSession(kCompletionPlayerId);
        REQUIRE(player != nullptr);
        REQUIRE(player->character);
        player->character->parameters.hp = player->character->parameters.hpMax = 10000U;
        lua.mobBattleObserver                                                  = [this](const bahamut::map::MobState& source, const bahamut::map::BattleCommandRequest& request)
        {
            ObservedMobCall call;
            call.target   = request.targetActorId;
            call.sourceMp = source.mp;
            call.sourceTp = source.tp;
            call.playerHp = player->Hp();
            for (const std::uint32_t mateId : mates)
            {
                call.mateHp.push_back(runtime.Mobs().Get(mateId)->Hp());
            }
            observed.push_back(std::move(call));
        };
    }

    CombatCompletionFixture(const CombatCompletionFixture&)            = delete;
    CombatCompletionFixture& operator=(const CombatCompletionFixture&) = delete;

    // Registers every catalog spell the fixtures resolve by ID.
    void RegisterCatalogSpells()
    {
        for (const bahamut::map::Spell& row : bahamut::map::LoadSpellList())
        {
            REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
        }
    }

    bahamut::map::MobState& AddCaster(const bahamut::map::CharacterPosition& position)
    {
        caster          = &runtime.Mobs().GetOrCreate(kCompletionCasterId);
        caster->actorId = kCompletionCasterId;
        caster->zoneId  = zoneId;
        caster->hp = caster->hpMax = 10000U;
        caster->mp = caster->mpMax = 1000U;
        caster->tp                 = 1000U;
        caster->isHostile          = true;
        caster->position = caster->homePosition = position;
        caster->currentAIState                  = bahamut::map::MobAIState::Engaged;
        caster->noAutoAttack                    = true;
        caster->combatDelayMs                   = 100000U;
        caster->combatDecisionDraw              = []
        {
            return 0.0;
        };
        caster->enmity.AddEnmity(player->ActorId(), 100.0);
        caster->activeBattleCommand.MarkAttacked(1000U);
        return *caster;
    }

    bahamut::map::MobState& AddMate(const std::uint32_t id, const bahamut::map::CharacterPosition& position)
    {
        bahamut::map::MobState& mate = runtime.Mobs().GetOrCreate(id);
        mate.actorId                 = id;
        mate.zoneId                  = zoneId;
        mate.level                   = 55U;
        mate.allegiance              = bahamut::map::kPlayerTargetingAllegiance;
        mate.hp = mate.hpMax = 10000U;
        mate.position = mate.homePosition = position;
        mate.bodyRadius                   = 0.0;
        mates.push_back(id);
        return mate;
    }

    void HoldDecoy(const std::uint32_t statusId)
    {
        auto catalog = bahamut::map::LoadStatusEffectCatalog();
        REQUIRE(catalog.Succeeded());
        runtime.SetStatusEffectCatalog(std::move(catalog.catalog));
        REQUIRE(runtime.AddActorStatusEffect(player->sessionId, player->ActorId(), statusId, 0U, 0U, 300U, 0U).Succeeded());
        decoyId = statusId;
    }

    [[nodiscard]] bool DecoyHeld() const
    {
        return decoyId != 0U && bahamut::map::FindCombatStatus(player->statusEffects, decoyId) != nullptr;
    }

    [[nodiscard]] std::uint64_t DecoyGeneration() const
    {
        return decoyId != 0U ? StatusGeneration(player->statusEffects, decoyId) : 0U;
    }

    // Records the state admission left, and forgets any earlier callback.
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
        admission.darkSeal                = StatusGeneration(caster->statusEffects, kDarkSealId);
        admission.resonance               = StatusGeneration(caster->statusEffects, kResonanceId);
        admission.decoy                   = DecoyGeneration();
        observed.clear();
    }

    // Result packets in the tick and in what the viewing player still has pending.
    [[nodiscard]] std::size_t CountResults(const bahamut::map::MapMobTickResult& tick, const std::uint32_t sourceActorId)
    {
        const bahamut::map::MapRuntimeResult pending = runtime.ProcessDrainPendingSends(kCompletionPlayerId);
        return CountCommandResultsFrom(tick.clientSends, sourceActorId) + CountCommandResultsFrom(pending.clientSends, sourceActorId);
    }

    // A rejected completion spends, applies and publishes nothing, and keeps
    // every clock, status instance and Decoy admission wrote.
    void ExpectNothingFinalized(const bahamut::map::MapMobTickResult& tick, const std::vector<std::uint64_t>& releases, const std::uint64_t now)
    {
        CHECK(lua.releasedCoroutines == releases);
        CHECK(caster->hp == admission.hp);
        CHECK(caster->mp == admission.mp);
        CHECK(caster->tp == admission.tp);
        CHECK(player->Hp() == 10000U);
        for (const std::uint32_t mateId : mates)
        {
            CHECK(runtime.Mobs().Get(mateId)->Hp() == 10000U);
        }
        CHECK(caster->nextCastMs == admission.nextCastMs);
        CHECK(caster->postSpellAbilityReadyAt == admission.postSpellAbilityReadyAt);
        CHECK(caster->nextSkillMillis == admission.nextSkillMillis);
        CHECK(caster->spellReadyAt == admission.spellReadyAt);
        CHECK(caster->skillReadyAt == admission.skillReadyAt);
        CHECK(caster->statusEffects.HasActiveStatus(kDarkSealId, now) == admission.darkSealActive);
        CHECK(caster->statusEffects.HasActiveStatus(kResonanceId, now) == admission.resonanceActive);
        CHECK(StatusGeneration(caster->statusEffects, kDarkSealId) == admission.darkSeal);
        CHECK(StatusGeneration(caster->statusEffects, kResonanceId) == admission.resonance);
        CHECK(DecoyHeld() == (decoyId != 0U));
        CHECK(DecoyGeneration() == admission.decoy);
        CHECK(CountResults(tick, caster->actorId) == 0U);
    }
};

// Every callback of the batch sees the original pools, however late it runs.
void ExpectPoolsBeforeApplication(const std::vector<ObservedMobCall>& observed, const std::size_t calls)
{
    REQUIRE(observed.size() == calls);
    for (const ObservedMobCall& call : observed)
    {
        CHECK(call.sourceMp == 1000U);
        CHECK(call.sourceTp == 1000U);
        CHECK(call.playerHp == 10000U);
        for (const std::uint32_t hp : call.mateHp)
        {
            CHECK(hp == 10000U);
        }
    }
}

// THM pool 139804 casting Fire, with Dark Seal and Resonance held. The primary
// is the harness player. Without a crowd, one mob stands inside its circle and
// one beyond it; a crowd replaces both with that many mobs in a row.
struct SelectedFireFixture : CombatCompletionFixture
{
    static constexpr std::uint64_t kNow = 4000U;

    explicit SelectedFireFixture(const std::size_t crowd = 0U)
    : CombatCompletionFixture(MakeCharacter(174U), { 174U }, 174U)
    {
        using namespace bahamut::map;
        RegisterCatalogSpells();
        const std::optional<BattleCommandSpec> found = runtime.BattleCommands().Lookup(kFireId);
        REQUIRE(found.has_value());
        spec = *found;
        REQUIRE(CalculateSpellCost(55U, spec.mpCost) == kFireCost);
        MobSpellListCatalog spells;
        spells.Add(2U, kFireId);
        runtime.SetMobSpellLists(std::move(spells));
        player->character->position = { 0.0, 0.0, 0.0, 0.0 };

        MobState& source   = AddCaster({ 15.0, 0.0, 0.0, 0.0 });
        source.poolId      = 139804U;
        source.classId     = 2162056U;
        source.currentJob  = 22U;
        source.level       = 55U;
        source.skillListId = 89U;
        source.spellListId = 2U;
        source.isCaster    = true;
        REQUIRE(InProductionMobBehavior(source, "thaumaturge"));
        REQUIRE(source.statusEffects.Add(StatusEffect::FromCharacterRow({ kDarkSealId, 30U, 0U, 0U, 0U, 0U }, 1000U)) == AddResult::Applied);
        REQUIRE(source.statusEffects.Add(StatusEffect::FromCharacterRow({ kResonanceId, 30U, 0U, 0U, 0U, 0U }, 1000U)) == AddResult::Applied);

        if (crowd == 0U)
        {
            AddMate(kCompletionMateId, { 1.0, 0.0, 0.0, 0.0 });
            AddMate(kCompletionMateId + 1U, { 9.0, 0.0, 0.0, 0.0 });
        }
        for (std::uint32_t index = 1U; index <= crowd; ++index)
        {
            AddMate(MateId(index), { 0.1 * index, 0.0, 0.0, 0.0 });
        }
    }

    void Admit()
    {
        REQUIRE(runtime.TickMobAt(kCompletionCasterId, 1000U).Succeeded());
        REQUIRE(caster->casting);
        REQUIRE(caster->activeSpellRequest.has_value());
        CHECK(caster->castMs == 3000U);
        CHECK(caster->spellReadyAt.at(kFireId) == 12000U);
        CHECK(caster->nextCastMs == 9000U);
        CHECK(caster->postSpellAbilityReadyAt == 9000U);
        Snapshot();
    }

    [[nodiscard]] bahamut::map::MapMobTickResult Finish()
    {
        bahamut::map::MapMobTickResult tick = runtime.TickMobAt(kCompletionCasterId, kNow);
        REQUIRE(tick.Succeeded());
        return tick;
    }
};

// A level 37 list 3 caster casting Stone at the player. The unowned variant is
// a list 0 caster whose spell has no script and a fixed potency of 55.
struct GenericStoneFixture : CombatCompletionFixture
{
    static constexpr std::uint64_t kNow = 3000U;

    explicit GenericStoneFixture(const bool unowned = false)
    : CombatCompletionFixture(MakeCharacter(), { 23001U }, 23001U)
    {
        using namespace bahamut::map;
        RegisterCatalogSpells();
        const std::optional<BattleCommandSpec> found = runtime.BattleCommands().Lookup(kStoneId);
        REQUIRE(found.has_value());
        spec = *found;
        REQUIRE(CalculateSpellCost(37U, spec.mpCost) == kStoneCost);
        REQUIRE(spec.castTimeMs == 2000U);
        REQUIRE(spec.recastSeconds == 6U);
        MobSpellListCatalog spells;
        if (unowned)
        {
            BattleCommandSpec bare = spec;
            bare.scriptName.clear();
            REQUIRE(runtime.BattleCommands().Register(kStoneId, bare));
        }
        else
        {
            spells.Add(3U, kStoneId);
        }
        runtime.SetMobSpellLists(std::move(spells));
        player->character->position = { 0.0, 0.0, 0.0, 0.0 };

        MobState& source   = AddCaster({ 15.0, 0.0, 0.0, 0.0 });
        source.classId     = 2201407U;
        source.level       = 37U;
        source.isCaster    = true;
        source.spellListId = unowned ? 0U : 3U;
        if (unowned)
        {
            source.spellId     = kStoneId;
            source.spellRange  = 20.0;
            source.castMs      = 2000U;
            source.recastMs    = 6000U;
            source.castType    = spec.castType;
            source.spellDamage = 55U;
        }
    }

    void Admit()
    {
        REQUIRE(runtime.TickMobAt(kCompletionCasterId, 1000U).Succeeded());
        REQUIRE(caster->casting);
        CHECK(caster->castMs == 2000U);
        CHECK(caster->spellReadyAt.at(kStoneId) == 9000U);
        // An enemy list caster holds 15 s between spells. A fixed-spell caster keeps the 8 s check.
        CHECK(caster->nextCastMs == (caster->spellListId != 0U ? 16000U : 9000U));
        Snapshot();
    }

    [[nodiscard]] bahamut::map::MapMobTickResult Finish()
    {
        bahamut::map::MapMobTickResult tick = runtime.TickMobAt(kCompletionCasterId, kNow);
        REQUIRE(tick.Succeeded());
        return tick;
    }
};

struct GenericHealerFixture : CombatCompletionFixture
{
    static constexpr std::uint16_t kCureId  = 29010U;
    static constexpr std::uint32_t kAllyId  = kCompletionMateBase + 2U;
    static constexpr std::uint64_t kGroupId = 0x77U;

    explicit GenericHealerFixture(const std::uint16_t commandId = kCureId)
    : CombatCompletionFixture(MakeCharacter(), { 23001U }, 23001U)
    {
        using namespace bahamut::map;
        RegisterCatalogSpells();
        const auto found = runtime.BattleCommands().Lookup(commandId);
        REQUIRE(found);
        spec = *found;
        if (commandId == kCureId)
        {
            // The fixture routes the existing mob Cure to the existing Cure handler.
            const auto cure = runtime.BattleCommands().Lookup(27346U);
            REQUIRE(cure);
            spec.scriptName = cure->scriptName;
            REQUIRE(runtime.BattleCommands().Register(commandId, spec));
        }
        REQUIRE(IsMobBattleAction(commandId, true));
        REQUIRE_FALSE(spec.scriptName.empty());
        MobSpellListCatalog spells;
        spells.Add(3U, commandId);
        runtime.SetMobSpellLists(std::move(spells));
        player->character->position = { 0.0, 0.0, 0.0, 0.0 };

        AddMate(kCompletionMateId, { 8.0, 0.0, 0.0, 0.0 }).hp = 1000U;
        MobState& ally                                        = AddMate(kAllyId, { 4.0, 0.0, 0.0, 0.0 });
        ally.allegiance                                       = kEnemyTargetingAllegiance;
        ally.hp                                               = 3000U;
        MobState& source                                      = AddCaster({ 2.0, 0.0, 0.0, 0.0 });
        source.level                                          = 37U;
        source.currentJob                                     = 23U;
        source.isCaster                                       = true;
        source.noMove                                         = true;
        source.spellListId                                    = 3U;
        // The caster and the ally share a claim group, as a claimed mob and its linked helper do.
        source.monsterGroupId = ally.monsterGroupId = kGroupId;
    }

    [[nodiscard]] bahamut::map::MobState& Ally()
    {
        return runtime.Mobs().GetOrCreate(kAllyId);
    }

    void Admit(const std::uint32_t targetActorId)
    {
        REQUIRE(runtime.TickMobAt(kCompletionCasterId, 1000U).Succeeded());
        REQUIRE(caster->casting);
        REQUIRE(caster->castTarget);
        CHECK(caster->castTarget->actorId == targetActorId);
        CHECK(caster->mp == 1000U);
    }

    [[nodiscard]] bahamut::map::MapMobTickResult Finish()
    {
        auto tick = runtime.TickMobAt(kCompletionCasterId, 1000U + spec.castTimeMs);
        REQUIRE(tick.Succeeded());
        return tick;
    }
};

// MRD pool 101066 using Overpower on the player at 3 yalms. Without a crowd,
// one mob stands inside its cone; a crowd replaces it with that many mobs in a row.
struct OverpowerFixture : CombatCompletionFixture
{
    static constexpr std::uint64_t kNow = 1000U;

    explicit OverpowerFixture(const std::size_t crowd = 0U, const std::uint16_t testMpCost = 0U)
    : CombatCompletionFixture(MakeCharacter(129U), { 129U }, 129U)
    {
        using namespace bahamut::map;
        for (const auto& row : LoadWeaponSkillsList())
        {
            REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
        }
        if (testMpCost != 0U)
        {
            std::optional<BattleCommandSpec> costed = runtime.BattleCommands().Lookup(kOverpowerId);
            REQUIRE(costed.has_value());
            costed->mpCost = testMpCost;
            REQUIRE(runtime.BattleCommands().Register(kOverpowerId, *costed));
        }
        const std::optional<BattleCommandSpec> found = runtime.BattleCommands().Lookup(kOverpowerId);
        REQUIRE(found.has_value());
        spec = *found;
        REQUIRE(spec.tpCost == 250U);
        MobSkillListCatalog lists;
        for (const std::uint32_t id : { 27190U, 27191U, 27193U, 27194U, 27196U, 27198U, 27199U })
        {
            lists.Add(90U, id);
        }
        runtime.SetMobSkillLists(std::move(lists));
        player->character->position = { 0.0, 0.0, 3.0, 0.0 };

        MobState& source   = AddCaster({ 0.0, 0.0, 0.0, 0.0 });
        source.poolId      = 101066U;
        source.battleNpcId = 129241U;
        source.classId     = 2180217U;
        source.currentJob  = 4U;
        source.level       = 43U;
        source.skillListId = 90U;
        // The first draw admits the skill; the second picks Overpower.
        const auto draws          = std::make_shared<std::size_t>(0U);
        source.combatDecisionDraw = [draws]
        {
            return ++*draws == 1U ? 0.0 : 0.999999;
        };

        if (crowd == 0U)
        {
            AddMate(kCompletionMateId, { 1.0, 0.0, 3.0, 0.0 });
        }
        for (std::uint32_t index = 1U; index <= crowd; ++index)
        {
            AddMate(MateId(index), { 0.1 * index, 0.0, 3.0, 0.0 });
        }
    }

    void Admit()
    {
        REQUIRE(runtime.TickMobAt(kCompletionCasterId, 1000U).Succeeded());
        REQUIRE(caster->activeSkillRequest.has_value());
        CHECK(caster->activeSkillRequest->commandId == kOverpowerId);
        CHECK(caster->nextSkillMillis == 2000U);
        CHECK_FALSE(caster->skillReadyAt.contains(kOverpowerId));
        Snapshot();
    }

    [[nodiscard]] bahamut::map::MapMobTickResult Finish()
    {
        bahamut::map::MapMobTickResult tick = runtime.TickMobAt(kCompletionCasterId, kNow);
        REQUIRE(tick.Succeeded());
        return tick;
    }
};

// The generic mob of the Vengeance fixtures, one swing at the player at 4200.
struct AutoAttackFixture : CombatCompletionFixture
{
    static constexpr std::uint64_t kNow = 4200U;

    AutoAttackFixture()
    : CombatCompletionFixture(MakeCharacter(), { 23001U }, 23001U)
    {
        player->character->parameters.mainSkillLevel = 30U;
        player->character->position                  = { 0.0, 0.0, 0.0, 0.0 };
        caster                                       = &runtime.Mobs().GetOrCreate(kVengeanceMobId);
        caster->actorId                              = kVengeanceMobId;
        caster->classId                              = 2201407U;
        caster->zoneId                               = zoneId;
        caster->level                                = 30U;
        caster->hp = caster->hpMax = 5000U;
        caster->mp = caster->mpMax = 1000U;
        caster->tp                 = 1000U;
        caster->isHostile          = true;
        caster->position = caster->homePosition = { 2.0, 0.0, 0.0, 0.0 };
        caster->combatDelayMs                   = 4200U;
        caster->currentAIState                  = bahamut::map::MobAIState::Engaged;
        caster->enmity.AddEnmity(kCompletionPlayerId, 100.0);
        caster->lastTickMillis = 2900U;
        Snapshot();
    }

    [[nodiscard]] bahamut::map::MapMobTickResult Finish()
    {
        bahamut::map::MapMobTickResult tick = runtime.TickMobAt(kVengeanceMobId, kNow);
        REQUIRE(tick.Succeeded());
        return tick;
    }
};

// A crowd past the eight-target cap: the player is first, the nearest seven
// mobs follow, and the farthest is never asked. The first seven callbacks
// complete, the eighth is incomplete, and nothing may land.
template <typename Fixture>
void ExpectCappedBatchRejected()
{
    constexpr std::uint32_t kInvocations = 8U;
    Fixture                 fixture(kInvocations);
    fixture.Admit();
    fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = CompletedMobOutcome(7U, 777U);
    for (std::uint32_t index = 1U; index + 1U < kInvocations; ++index)
    {
        fixture.lua.mobBattleOutcomes[MateId(index)] = CompletedMobOutcome(static_cast<std::uint16_t>(10U + index));
    }
    const IncompleteMobCallback& late                        = kIncompleteMobCallbacks.back();
    fixture.lua.mobBattleOutcomes[MateId(kInvocations - 1U)] = IncompleteMobOutcome(late, 17U, 779U);
    const bahamut::map::MapMobTickResult tick                = fixture.Finish();

    REQUIRE(fixture.lua.requests.size() == kInvocations);
    CHECK(fixture.lua.requests[0].targetActorId == kCompletionPlayerId);
    for (std::uint32_t index = 1U; index < kInvocations; ++index)
    {
        CHECK(fixture.lua.requests[index].targetActorId == MateId(index));
    }
    CHECK(std::none_of(
        fixture.lua.requests.begin(),
        fixture.lua.requests.end(),
        [](const bahamut::map::BattleCommandRequest& request)
        {
            return request.targetActorId == MateId(kInvocations);
        }));
    ExpectPoolsBeforeApplication(fixture.observed, kInvocations);
    fixture.ExpectNothingFinalized(tick, ExpectedReleases(late), Fixture::kNow);
}

} // namespace

TEST_CASE("mob selected spell rejects a late callback before finalization", "[map][mob][combat-completion][map-runtime-mob]")
{
    for (const std::uint32_t decoyId : { 0U, bahamut::map::kDecoyStatusId })
    {
        CAPTURE(decoyId);
        for (const IncompleteMobCallback& variant : kIncompleteMobCallbacks)
        {
            CAPTURE(static_cast<int>(variant.error), variant.executed, variant.coroutineId);
            SelectedFireFixture fixture;
            if (decoyId != 0U)
            {
                fixture.HoldDecoy(decoyId);
            }
            fixture.Admit();
            fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = CompletedMobOutcome(7U, 777U);
            fixture.lua.mobBattleOutcomes[kCompletionMateId]   = IncompleteMobOutcome(variant, 11U, 778U);
            const bahamut::map::MapMobTickResult tick          = fixture.Finish();

            REQUIRE(fixture.lua.requests.size() == 2U);
            CHECK(fixture.lua.requests[0].targetActorId == kCompletionPlayerId);
            CHECK(fixture.lua.requests[1].targetActorId == kCompletionMateId);
            ExpectPoolsBeforeApplication(fixture.observed, 2U);
            fixture.ExpectNothingFinalized(tick, ExpectedReleases(variant), SelectedFireFixture::kNow);
            CHECK_FALSE(fixture.caster->casting);
            CHECK_FALSE(fixture.caster->castTarget.has_value());
            CHECK_FALSE(fixture.caster->activeSpellRequest.has_value());
        }

        // Completed pair: one cost before the actions, then both resource writes land in order.
        {
            SelectedFireFixture fixture;
            if (decoyId != 0U)
            {
                fixture.HoldDecoy(decoyId);
            }
            fixture.Admit();
            fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = CompletedMobOutcome(7U, 777U);
            fixture.lua.mobBattleOutcomes[kCompletionMateId]   = CompletedMobOutcome(11U, 778U);
            const bahamut::map::MapMobTickResult tick          = fixture.Finish();

            REQUIRE(fixture.lua.requests.size() == 2U);
            ExpectPoolsBeforeApplication(fixture.observed, 2U);
            CHECK(fixture.lua.releasedCoroutines.empty());
            CHECK(fixture.caster->mp == 778U);
            CHECK(fixture.caster->tp == 1000U - fixture.spec.tpCost);
            // A mob spell on a player passes the native level-delta scaling, so row 7 lands larger.
            CHECK(fixture.player->Hp() < 10000U);
            CHECK(fixture.runtime.Mobs().Get(kCompletionMateId)->Hp() == 10000U - 11U);
            CHECK(fixture.runtime.Mobs().Get(kCompletionMateId + 1U)->Hp() == 10000U);
            CHECK_FALSE(fixture.caster->statusEffects.HasActiveStatus(kDarkSealId, SelectedFireFixture::kNow));
            CHECK_FALSE(fixture.caster->statusEffects.HasActiveStatus(kResonanceId, SelectedFireFixture::kNow));
            CHECK(fixture.caster->spellReadyAt.at(kFireId) == 12000U);
            CHECK_FALSE(fixture.caster->casting);
            CHECK_FALSE(fixture.DecoyHeld());
            CHECK(fixture.CountResults(tick, kCompletionCasterId) != 0U);
        }

        // Without resource output the single cost is all the spell charges.
        {
            SelectedFireFixture fixture;
            fixture.Admit();
            fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = CompletedMobOutcome(7U);
            fixture.lua.mobBattleOutcomes[kCompletionMateId]   = CompletedMobOutcome(11U);
            static_cast<void>(fixture.Finish());

            CHECK(fixture.caster->mp == 1000U - kFireCost);
            // A mob spell on a player passes the native level-delta scaling, so row 7 lands larger.
            CHECK(fixture.player->Hp() < 10000U);
            CHECK(fixture.runtime.Mobs().Get(kCompletionMateId)->Hp() == 10000U - 11U);
        }

        // Native apply failure: the second outcome cannot apply, so the spell ends
        // without a result. What the debit and first outcome landed is not rewound.
        {
            SelectedFireFixture fixture;
            if (decoyId != 0U)
            {
                fixture.HoldDecoy(decoyId);
            }
            fixture.Admit();
            MobBattleOutcome failing                           = CompletedMobOutcome(11U);
            failing.failsEffect                                = true;
            fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = CompletedMobOutcome(7U, 777U);
            fixture.lua.mobBattleOutcomes[kCompletionMateId]   = failing;
            const bahamut::map::MapMobTickResult tick          = fixture.Finish();

            REQUIRE(fixture.lua.requests.size() == 2U);
            ExpectPoolsBeforeApplication(fixture.observed, 2U);
            CHECK(fixture.lua.releasedCoroutines.empty());
            CHECK(fixture.caster->mp == 777U);
            CHECK(fixture.caster->tp == 1000U - fixture.spec.tpCost);
            // A mob spell on a player passes the native level-delta scaling, so row 7 lands larger.
            CHECK(fixture.player->Hp() < 10000U);
            CHECK(fixture.runtime.Mobs().Get(kCompletionMateId)->Hp() == 10000U);
            CHECK_FALSE(fixture.caster->statusEffects.HasActiveStatus(kDarkSealId, SelectedFireFixture::kNow));
            CHECK(fixture.caster->statusEffects.HasActiveStatus(kResonanceId, SelectedFireFixture::kNow));
            CHECK(fixture.caster->spellReadyAt == fixture.admission.spellReadyAt);
            CHECK_FALSE(fixture.caster->casting);
            CHECK_FALSE(fixture.caster->activeSpellRequest.has_value());
            CHECK(fixture.DecoyHeld() == (decoyId != 0U));
            CHECK(fixture.DecoyGeneration() == fixture.admission.decoy);
            CHECK(fixture.CountResults(tick, kCompletionCasterId) == 0U);
        }
    }
}

TEST_CASE("a mob list caster aims the self-centred Blizzara at its foe", "[map][mob][spell][map-runtime-mob]")
{
    static constexpr std::uint16_t kBlizzara = 27309U;
    GenericHealerFixture           fixture(kBlizzara);
    fixture.caster->enmity.AddEnmity(kCompletionPlayerId, 100.0);
    fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = CompletedMobOutcome(100U);
    fixture.lua.mobBattleOutcomes[kCompletionMateId]   = CompletedMobOutcome(100U);

    REQUIRE(fixture.runtime.TickMobAt(kCompletionCasterId, 1000U).Succeeded());
    REQUIRE(fixture.runtime.TickMobAt(kCompletionCasterId, 1000U + fixture.spec.castTimeMs).Succeeded());

    CHECK(std::any_of(fixture.lua.requests.begin(), fixture.lua.requests.end(), [](const auto& request)
                      {
                          return request.commandId == kBlizzara && request.targetActorId == kCompletionPlayerId;
                      }));
}

TEST_CASE("mob enemy list healer heals a wounded group member or itself", "[map][mob][friendly-spell][map-runtime-mob]")
{
    const bool           self = GENERATE(false, true);
    GenericHealerFixture fixture;
    const std::uint32_t  target = self ? kCompletionCasterId : GenericHealerFixture::kAllyId;
    if (self)
    {
        fixture.caster->hp = 3000U;
        fixture.Ally().hp  = 10000U;
    }
    fixture.lua.mobBattleOutcomes[target] = CompletedMobOutcome(100U);
    fixture.Admit(target);
    const auto tick = fixture.Finish();

    REQUIRE(fixture.lua.requests.size() == 1U);
    CHECK(fixture.lua.requests.front().targetActorId == target);
    CHECK(fixture.lua.requests.front().commandId == GenericHealerFixture::kCureId);
    CHECK(fixture.runtime.Mobs().Get(target)->hp == 3100U);
    CHECK(fixture.runtime.Mobs().Get(kCompletionMateId)->hp == 1000U);
    CHECK(fixture.player->Hp() == 10000U);
    CHECK(fixture.caster->mp == 1000U - bahamut::map::CalculateSpellCost(37U, fixture.spec.mpCost));
    CHECK(fixture.caster->spellReadyAt.at(GenericHealerFixture::kCureId) ==
          1000U + fixture.spec.castTimeMs + fixture.spec.recastSeconds * 1000U);
    CHECK_FALSE(fixture.caster->casting);
    CHECK_FALSE(fixture.caster->castTarget);
    CHECK(fixture.CountResults(tick, kCompletionCasterId) == 1U);
}

TEST_CASE("mob list healer picks the lowest HP fraction then the lower actor ID", "[map][mob][friendly-spell][map-runtime-mob]")
{
    struct Wounds
    {
        std::uint32_t casterHp;
        std::uint32_t allyHp;
        std::uint32_t allyHpMax;
        std::uint32_t expected;
    };

    // The ally has more absolute HP but a lower fraction in the second row; the third row ties at 30%.
    const auto           wounds = GENERATE(Wounds{ 2000U, 3000U, 10000U, kCompletionCasterId },
                                           Wounds{ 3000U, 5000U, 20000U, GenericHealerFixture::kAllyId },
                                           Wounds{ 3000U, 6000U, 20000U, kCompletionCasterId });
    GenericHealerFixture fixture;
    fixture.caster->hp   = wounds.casterHp;
    fixture.Ally().hpMax = wounds.allyHpMax;
    fixture.Ally().hp    = wounds.allyHp;
    fixture.Admit(wounds.expected);
}

TEST_CASE("mob list healer rejects ineligible friendly targets", "[map][mob][friendly-spell][map-runtime-mob]")
{
    using namespace bahamut::map;
    GenericHealerFixture fixture;
    auto&                ally = fixture.Ally();

    SECTION("the HP threshold is strict")
    {
        ally.hp = 5000U;
    }
    SECTION("a KO ally cannot receive a heal")
    {
        ally.hp = 0U;
    }
    SECTION("a wounded hostile cannot receive a heal")
    {
        ally.allegiance = kPlayerTargetingAllegiance;
    }
    SECTION("a wounded mob of another claim group cannot receive a heal")
    {
        ally.monsterGroupId = GenericHealerFixture::kGroupId + 1U;
    }
    SECTION("a healer outside any claim group heals no other mob")
    {
        fixture.caster->monsterGroupId = 0U;
        ally.monsterGroupId            = 0U;
    }
    SECTION("a linked mob of another group fighting another foe cannot receive a heal")
    {
        ally.monsterGroupId       = GenericHealerFixture::kGroupId + 1U;
        ally.linked               = true;
        fixture.caster->linkCount = 1U;
        ally.enmity.AddEnmity(fixture.player->ActorId() + 1U, 100.0);
    }
    SECTION("a distant ally cannot receive a heal")
    {
        ally.position.x = 100.0;
    }
    SECTION("a vertically separated ally cannot receive a heal")
    {
        ally.position.y = 100.0;
    }
    SECTION("an ally in another zone cannot receive a heal")
    {
        ally.zoneId = 129U;
    }
    SECTION("insufficient MP prevents selection")
    {
        fixture.caster->mp = 0U;
    }
    SECTION("a spell on recast cannot be selected")
    {
        fixture.caster->spellReadyAt[GenericHealerFixture::kCureId] = 9000U;
    }
    REQUIRE(fixture.runtime.TickMobAt(kCompletionCasterId, 1000U).Succeeded());
    CHECK_FALSE(fixture.caster->casting);
    CHECK(fixture.lua.requests.empty());
    CHECK(fixture.runtime.Mobs().Get(kCompletionMateId)->hp == 1000U);
}

// Streaming gives a helper its own claim group, which linking does not merge.
TEST_CASE("mob list healer cures a helper linked into its fight", "[map][mob][friendly-spell][map-runtime-mob]")
{
    GenericHealerFixture fixture;
    auto&                ally = fixture.Ally();
    ally.monsterGroupId       = GenericHealerFixture::kGroupId + 1U;
    ally.linked               = true;
    ally.enmity.AddEnmity(fixture.player->ActorId(), 100.0);
    fixture.caster->linkCount = 1U;
    fixture.Admit(GenericHealerFixture::kAllyId);
}

TEST_CASE("mob list healer revalidates its cast target", "[map][mob][friendly-spell][map-runtime-mob]")
{
    using namespace bahamut::map;
    GenericHealerFixture fixture;
    fixture.Admit(GenericHealerFixture::kAllyId);
    const auto ready = fixture.caster->spellReadyAt;
    auto&      ally  = fixture.Ally();

    SECTION("the ally leaves horizontal range")
    {
        ally.position.x = 100.0;
    }
    SECTION("the ally leaves vertical range")
    {
        ally.position.y = 100.0;
    }
    SECTION("the ally becomes hostile")
    {
        ally.allegiance = kPlayerTargetingAllegiance;
    }
    SECTION("the ally dies")
    {
        ally.hp = 0U;
    }
    SECTION("the ally registration is replaced")
    {
        ++ally.registrationGeneration;
    }
    SECTION("the healer is interrupted")
    {
        fixture.caster->noCast = true;
    }
    const auto hp = ally.hp;
    static_cast<void>(fixture.Finish());
    CHECK(fixture.lua.requests.empty());
    CHECK(ally.hp == hp);
    CHECK(fixture.caster->mp == 1000U);
    CHECK(fixture.caster->spellReadyAt == ready);
    CHECK_FALSE(fixture.caster->casting);
    CHECK_FALSE(fixture.caster->castTarget);
}

TEST_CASE("mob list damage spell keeps its hostile target", "[map][mob][friendly-spell][map-runtime-mob]")
{
    GenericHealerFixture fixture(kStoneId);
    fixture.caster->hp                                 = 2000U;
    fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = CompletedMobOutcome(7U);
    fixture.Admit(kCompletionPlayerId);
    static_cast<void>(fixture.Finish());

    REQUIRE(fixture.lua.requests.size() == 1U);
    CHECK(fixture.lua.requests.front().targetActorId == kCompletionPlayerId);
    CHECK(fixture.lua.requests.front().commandId == kStoneId);
    CHECK(fixture.player->Hp() < 10000U);
    CHECK(fixture.Ally().hp == 3000U);
    CHECK(fixture.caster->hp == 2000U);
    CHECK(fixture.runtime.Mobs().Get(kCompletionMateId)->hp == 1000U);
}

TEST_CASE("mob enemy list caster casts a player spell from any seeded list above level 50", "[map][mob][spell][map-runtime-mob]")
{
    using namespace bahamut::map;
    CombatCompletionFixture fixture(MakeCharacter(), { 23001U }, 23001U);
    fixture.RegisterCatalogSpells();
    REQUIRE(IsMobBattleAction(27313U, true));
    MobSpellListCatalog spells;
    spells.Add(1U, 27313U);
    fixture.runtime.SetMobSpellLists(std::move(spells));
    fixture.player->character->position = { 0.0, 0.0, 0.0, 0.0 };
    // A level 60 conjurer-job caster on list 1 casts the thaumaturge spell Thunder.
    MobState& source   = fixture.AddCaster({ 15.0, 0.0, 0.0, 0.0 });
    source.level       = 60U;
    source.currentJob  = 23U;
    source.isCaster    = true;
    source.spellListId = 1U;

    REQUIRE(fixture.runtime.TickMobAt(kCompletionCasterId, 1000U).Succeeded());
    REQUIRE(source.casting);
    CHECK(source.spellId == 27313U);
    REQUIRE(source.castTarget);
    CHECK(source.castTarget->actorId == kCompletionPlayerId);
}

TEST_CASE("mob enemy list caster cures itself only below half HP", "[map][mob][friendly-spell][map-runtime-mob]")
{
    const bool           atHalf = GENERATE(false, true);
    GenericHealerFixture fixture(27346U);
    fixture.Ally().hp  = 10000U;
    fixture.caster->hp = atHalf ? 5000U : 4999U;
    REQUIRE(fixture.runtime.TickMobAt(kCompletionCasterId, 1000U).Succeeded());
    if (atHalf)
    {
        CHECK_FALSE(fixture.caster->casting);
        return;
    }
    REQUIRE(fixture.caster->casting);
    CHECK(fixture.caster->spellId == 27346U);
    REQUIRE(fixture.caster->castTarget);
    CHECK(fixture.caster->castTarget->actorId == kCompletionCasterId);
}

TEST_CASE("mob enemy list caster puts Stoneskin on itself", "[map][mob][friendly-spell][map-runtime-mob]")
{
    // The caster is unhurt and a friendly mob is at 30%: support goes on the caster.
    GenericHealerFixture fixture(27350U);
    REQUIRE(fixture.spec.statusId != 0U);
    fixture.Admit(kCompletionCasterId);
    CHECK(fixture.caster->spellId == 27350U);
    static_cast<void>(fixture.Finish());

    REQUIRE(fixture.lua.requests.size() == 1U);
    CHECK(fixture.lua.requests.front().targetActorId == kCompletionCasterId);
    CHECK(fixture.lua.requests.front().commandId == 27350U);
}

TEST_CASE("mob enemy list caster skips Stoneskin while the status is up", "[map][mob][friendly-spell][map-runtime-mob]")
{
    using namespace bahamut::map;
    GenericHealerFixture fixture(27350U);
    REQUIRE(fixture.caster->statusEffects.Add(StatusEffect::FromCharacterRow({ fixture.spec.statusId, 300U, 0U, 0U, 0U, 0U }, 1000U)) == AddResult::Applied);
    REQUIRE(fixture.runtime.TickMobAt(kCompletionCasterId, 1000U).Succeeded());
    CHECK_FALSE(fixture.caster->casting);
    CHECK(fixture.lua.requests.empty());
}

// Real leaves: mobs carry no magic potency of their own, yet an enemy list
// caster's Cure restores HP and its Stoneskin raises a shield.
TEST_CASE("mob enemy list Cure and Stoneskin land nonzero amounts", "[map][mob][friendly-spell][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry      zoneRegistry = MakeZoneRegistry();
    bahamut::lua::LuaHost           host(std::filesystem::current_path() / "scripts");
    bahamut::map::LuaHostMapRuntime luaRuntime(host);
    bahamut::map::SeededMapRuntime  runtime(zoneRegistry, luaRuntime);
    constexpr std::uint32_t         kCure            = 27346U;
    constexpr std::uint32_t         kStoneskin       = 27350U;
    constexpr std::uint32_t         kStoneskinStatus = 223133U;
    for (const bahamut::map::Spell& row : bahamut::map::LoadSpellList())
    {
        REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
    }
    REQUIRE(runtime.BattleCommands().Lookup(kStoneskin)->statusId == kStoneskinStatus);
    bahamut::map::MobSpellListCatalog spellLists;
    spellLists.Add(4U, kCure);
    spellLists.Add(4U, kStoneskin);
    runtime.SetMobSpellLists(std::move(spellLists));

    const bahamut::map::MapRuntimeResult begin =
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100U, true });
    REQUIRE(begin.Succeeded());
    bahamut::map::MapSession* target = runtime.Sessions().GetSession(0x100U);
    REQUIRE((target != nullptr && target->character.has_value()));
    const bahamut::map::ZoneInPlan targetZonePlan =
        bahamut::map::PlanLoginZoneIn(*target, zoneRegistry);
    REQUIRE((targetZonePlan.Succeeded() && runtime.Players().AddOrMovePlayer(*target, targetZonePlan).Succeeded()));
    target->character->parameters.hp    = 50000U;
    target->character->parameters.hpMax = 50000U;

    const std::uint32_t mobActorId =
        bahamut::map::MakeContentNpcActorId(23001U, 14U);
    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(mobActorId);
    mob.actorId                 = mobActorId;
    mob.classId                 = 2201407U;
    mob.zoneId                  = 23001U;
    mob.hpMax                   = 4000U;
    mob.hp                      = 1000U;
    mob.mp = mob.mpMax     = 1000U;
    mob.level              = 30U;
    mob.currentJob         = 23U;
    mob.isCaster           = true;
    mob.spellListId        = 4U;
    mob.noAutoAttack       = true;
    mob.combatDecisionDraw = []
    {
        return 0.0;
    };
    mob.isHostile      = true;
    mob.position       = { 2.000, 0.000, 0.000, 0.000 };
    mob.homePosition   = mob.position;
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(target->ActorId(), 100.0);

    // At a quarter HP the first ready spell, Cure, goes on the caster.
    REQUIRE(runtime.TickMobAt(mobActorId, 100U).Succeeded());
    REQUIRE(mob.casting);
    REQUIRE(mob.spellId == kCure);
    REQUIRE(runtime.TickMobAt(mobActorId, 100U + mob.castMs).Succeeded());
    CHECK_FALSE(mob.casting);
    CHECK(mob.hp > 1000U);

    // Unhurt after the shared cooldown, it puts up Stoneskin.
    mob.hp = mob.hpMax;
    REQUIRE(runtime.TickMobAt(mobActorId, 15100U).Succeeded());
    REQUIRE(mob.casting);
    REQUIRE(mob.spellId == kStoneskin);
    REQUIRE(runtime.TickMobAt(mobActorId, 15100U + mob.castMs).Succeeded());
    const bahamut::map::StatusEffect* const shield = bahamut::map::FindCombatStatus(mob.statusEffects, kStoneskinStatus);
    REQUIRE(shield != nullptr);
    CHECK(shield->magnitude > 0U);
}

// A list Fire reaches the foes around its target and never the caster's friends.
TEST_CASE("mob enemy list area spell hits every foe around its target", "[map][mob][spell][map-runtime-mob]")
{
    GenericHealerFixture fixture(kFireId);
    REQUIRE(fixture.spec.aoeType == 1U);
    REQUIRE(fixture.spec.aoeRange > 0U);
    // The hostile mate stands beside the player, inside the circle.
    fixture.runtime.Mobs().GetOrCreate(kCompletionMateId).position.x = 3.0;
    fixture.lua.mobBattleOutcomes[kCompletionPlayerId]               = CompletedMobOutcome(7U);
    fixture.lua.mobBattleOutcomes[kCompletionMateId]                 = CompletedMobOutcome(11U);
    fixture.Admit(kCompletionPlayerId);
    const auto tick = fixture.Finish();

    REQUIRE(fixture.lua.requests.size() == 2U);
    CHECK(fixture.lua.requests[0].targetActorId == kCompletionPlayerId);
    CHECK(fixture.lua.requests[1].targetActorId == kCompletionMateId);
    CHECK(fixture.player->Hp() < 10000U);
    CHECK(fixture.runtime.Mobs().Get(kCompletionMateId)->Hp() == 1000U - 11U);
    CHECK(fixture.Ally().hp == 3000U);
    CHECK(fixture.caster->mp == 1000U - bahamut::map::CalculateSpellCost(37U, fixture.spec.mpCost));
    CHECK(fixture.CountResults(tick, kCompletionCasterId) == 1U);
}

TEST_CASE("mob enemy list spell rechecks vertical range at completion", "[map][mob][spell][map-runtime-mob]")
{
    GenericHealerFixture fixture(kStoneId);
    REQUIRE(fixture.spec.rangeHeight == 10U);
    fixture.Admit(kCompletionPlayerId);
    const auto ready = fixture.caster->spellReadyAt;
    // Stone reaches 5 yalms up or down. The player climbs to 8.
    fixture.player->character->position.y = 8.0;
    static_cast<void>(fixture.Finish());

    CHECK(fixture.lua.requests.empty());
    CHECK(fixture.player->Hp() == 10000U);
    CHECK(fixture.caster->mp == 1000U);
    CHECK(fixture.caster->spellReadyAt == ready);
    CHECK_FALSE(fixture.caster->casting);
}

// A spell that kills its target ends the tick: the caster, which otherwise
// closes to melee between spells, does not chase the body.
TEST_CASE("mob enemy list caster stops after its spell kills the target", "[map][mob][spell][map-runtime-mob]")
{
    GenericStoneFixture fixture;
    fixture.Admit();
    fixture.player->character->parameters.hp           = 1U;
    fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = CompletedMobOutcome(7U);
    static_cast<void>(fixture.Finish());

    REQUIRE(fixture.lua.requests.size() == 1U);
    CHECK(fixture.player->Hp() == 0U);
    CHECK(fixture.caster->position.x == 15.0);
    CHECK(fixture.caster->position.z == 0.0);
}

// A notorious caster with a second spell ready starts it on the next tick, not
// in the tick its first spell resolved.
TEST_CASE("mob notorious list caster starts no second spell in the resolving tick", "[map][mob][spell][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
    MapRuntime&                                        runtime = primed.runtime;
    RecordingMobBattleCommandRuntime&                  lua     = primed.luaRuntime;
    MapSession*                                        player  = runtime.Sessions().GetSession(0x100U);
    REQUIRE(player);
    REQUIRE(player->character);
    player->character->parameters.hp = player->character->parameters.hpMax = 60000U;

    constexpr std::uint32_t kMobActorId = 0x400B00F1U;
    constexpr std::uint32_t kThunderId  = 27313U;
    constexpr std::uint32_t kFireSpell  = 27310U;
    for (const std::uint32_t commandId : { kThunderId, kFireSpell })
    {
        BattleCommandSpec spell;
        spell.commandType   = BattleCommandType::Magic;
        spell.scriptName    = "actions/spells/thunder";
        spell.range         = 20U;
        spell.rangeHeight   = 10U;
        spell.castTimeMs    = 2000U;
        spell.recastSeconds = 30U;
        REQUIRE(runtime.BattleCommands().Register(commandId, spell));
    }
    MobSpellListCatalog spellLists;
    spellLists.Add(6001U, kThunderId);
    spellLists.Add(6001U, kFireSpell);
    runtime.SetMobSpellLists(std::move(spellLists));

    MobState& mob = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId   = kMobActorId;
    mob.classId   = 2201407U;
    mob.zoneId    = player->zoneId;
    mob.level     = 60U;
    mob.hp = mob.hpMax = 500U;
    mob.mp = mob.mpMax = 1000U;
    mob.isHostile      = true;
    mob.isNotorious    = true;
    mob.isCaster       = true;
    mob.spellListId    = 6001U;
    mob.position = mob.homePosition = player->character->position;
    mob.position.x += 1.0;
    mob.homePosition.x += 1.0;
    // A swing is due when the first spell resolves.
    mob.combatDelayMs      = 2000U;
    mob.combatDecisionDraw = []
    {
        return 0.0;
    };
    mob.currentAIState = MobAIState::Engaged;
    mob.enmity.AddEnmity(player->ActorId(), 100.0);
    mob.activeBattleCommand.MarkAttacked(1000U);
    const auto swings = [&lua]
    {
        return std::count_if(lua.requests.begin(), lua.requests.end(), [](const BattleCommandRequest& request)
                             {
                                 return request.commandType == BattleCommandType::AutoAttack;
                             });
    };

    REQUIRE(runtime.TickMobAt(kMobActorId, 1000U).Succeeded());
    REQUIRE(mob.casting);
    CHECK(mob.spellId == kThunderId);
    REQUIRE(runtime.TickMobAt(kMobActorId, 3000U).Succeeded());
    CHECK_FALSE(mob.casting);
    const auto swingsAfterResolve = swings();

    // Fire starts on the next tick, and no swing lands while it charges.
    REQUIRE(runtime.TickMobAt(kMobActorId, 3100U).Succeeded());
    REQUIRE(mob.casting);
    CHECK(mob.spellId == kFireSpell);
    REQUIRE(runtime.TickMobAt(kMobActorId, 5000U).Succeeded());
    CHECK(swings() == swingsAfterResolve);
}

// An enemy list caster casts at once on engage, then swings and uses its skill
// list between spells. Skills wait 8 s after a spell; the next spell waits 15 s.
TEST_CASE("mob enemy list caster fights in melee between spells", "[map][mob][spell][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
    MapRuntime&                                        runtime = primed.runtime;
    RecordingMobBattleCommandRuntime&                  lua     = primed.luaRuntime;
    MapSession*                                        player  = runtime.Sessions().GetSession(0x100U);
    REQUIRE(player);
    REQUIRE(player->character);
    player->character->parameters.hp = player->character->parameters.hpMax = 60000U;

    constexpr std::uint32_t kMobActorId = 0x400B00F1U;
    constexpr std::uint32_t kThunderId  = 27313U;
    constexpr std::uint32_t kWaveId     = 23151U;
    BattleCommandSpec       thunder;
    thunder.commandType = BattleCommandType::Magic;
    thunder.scriptName  = "actions/spells/thunder";
    thunder.range       = 20U;
    thunder.rangeHeight = 10U;
    thunder.castTimeMs  = 2000U;
    REQUIRE(runtime.BattleCommands().Register(kThunderId, thunder));
    BattleCommandSpec wave;
    wave.commandType   = BattleCommandType::WeaponSkill;
    wave.scriptName    = "actions/mobskills/default";
    wave.animationId   = 0x13004000U;
    wave.recastSeconds = 10U;
    wave.castTimeMs    = 3000U;
    wave.range         = 20U;
    wave.rangeHeight   = 10U;
    REQUIRE(runtime.BattleCommands().Register(kWaveId, wave));
    MobSpellListCatalog spellLists;
    spellLists.Add(1U, kThunderId);
    runtime.SetMobSpellLists(std::move(spellLists));
    MobSkillListCatalog skillLists;
    skillLists.Add(94U, kWaveId);
    runtime.SetMobSkillLists(std::move(skillLists));

    MobState& mob = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId   = kMobActorId;
    mob.classId   = 2201407U;
    mob.zoneId    = player->zoneId;
    mob.level     = 60U;
    mob.hp = mob.hpMax = 500U;
    mob.mp = mob.mpMax = 1000U;
    mob.isHostile      = true;
    mob.isCaster       = true;
    mob.spellListId    = 1U;
    mob.skillListId    = 94U;
    mob.position = mob.homePosition = player->character->position;
    mob.position.x += 1.0;
    mob.homePosition.x += 1.0;
    mob.combatDelayMs      = 3000U;
    mob.combatDecisionDraw = []
    {
        return 0.0;
    };
    mob.currentAIState = MobAIState::Engaged;
    mob.enmity.AddEnmity(player->ActorId(), 100.0);
    mob.activeBattleCommand.MarkAttacked(1000U);
    const auto countRequests = [&lua](const BattleCommandType type)
    {
        return std::count_if(lua.requests.begin(), lua.requests.end(), [type](const BattleCommandRequest& request)
                             {
                                 return request.commandType == type;
                             });
    };

    // First spell at once on engage.
    REQUIRE(runtime.TickMobAt(kMobActorId, 1000U).Succeeded());
    REQUIRE(mob.casting);
    CHECK(mob.spellId == kThunderId);
    CHECK(mob.nextCastMs == 16000U);
    CHECK(mob.postSpellAbilityReadyAt == 9000U);
    REQUIRE(runtime.TickMobAt(kMobActorId, 3000U).Succeeded());
    CHECK_FALSE(mob.casting);
    CHECK(countRequests(BattleCommandType::Magic) == 1);

    // A melee swing between spells. Skills stay locked out until 9000.
    REQUIRE(runtime.TickMobAt(kMobActorId, 4000U).Succeeded());
    CHECK(countRequests(BattleCommandType::AutoAttack) >= 1);
    CHECK_FALSE(mob.activeSkillRequest);
    REQUIRE(runtime.TickMobAt(kMobActorId, 8999U).Succeeded());
    CHECK_FALSE(mob.activeSkillRequest);
    REQUIRE(runtime.TickMobAt(kMobActorId, 9000U).Succeeded());
    REQUIRE(mob.activeSkillRequest);
    CHECK(mob.activeSkillRequest->commandId == kWaveId);

    // The next spell waits for the 15 s cooldown from the first cast.
    REQUIRE(runtime.TickMobAt(kMobActorId, 12000U).Succeeded());
    REQUIRE(runtime.TickMobAt(kMobActorId, 15999U).Succeeded());
    CHECK_FALSE(mob.casting);
    CHECK(countRequests(BattleCommandType::Magic) == 1);
    REQUIRE(runtime.TickMobAt(kMobActorId, 16000U).Succeeded());
    REQUIRE(mob.casting);
    CHECK(mob.spellId == kThunderId);
    CHECK(mob.nextCastMs == 31000U);
}

// A notorious list caster has no shared spell cooldown: the next ready spell
// follows at once, and only each spell's own recast holds it back.
TEST_CASE("mob notorious list caster waits only on each spell's recast", "[map][mob][spell][map-runtime-mob]")
{
    using namespace bahamut::map;
    PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
    MapRuntime&                                        runtime = primed.runtime;
    MapSession*                                        player  = runtime.Sessions().GetSession(0x100U);
    REQUIRE(player);
    REQUIRE(player->character);
    player->character->parameters.hp = player->character->parameters.hpMax = 60000U;

    constexpr std::uint32_t kMobActorId = 0x400B00F1U;
    constexpr std::uint32_t kThunderId  = 27313U;
    constexpr std::uint32_t kFireSpell  = 27310U;
    for (const auto& [commandId, scriptName, recastSeconds] : {
             std::tuple{ kThunderId, "actions/spells/thunder", 10U },
             std::tuple{ kFireSpell, "actions/spells/fire", 30U },
         })
    {
        BattleCommandSpec spell;
        spell.commandType   = BattleCommandType::Magic;
        spell.scriptName    = scriptName;
        spell.range         = 20U;
        spell.rangeHeight   = 10U;
        spell.castTimeMs    = 2000U;
        spell.recastSeconds = recastSeconds;
        REQUIRE(runtime.BattleCommands().Register(commandId, spell));
    }
    MobSpellListCatalog spellLists;
    spellLists.Add(6001U, kThunderId);
    spellLists.Add(6001U, kFireSpell);
    runtime.SetMobSpellLists(std::move(spellLists));

    MobState& mob = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId   = kMobActorId;
    mob.classId   = 2201407U;
    mob.zoneId    = player->zoneId;
    mob.level     = 60U;
    mob.hp = mob.hpMax = 500U;
    mob.mp = mob.mpMax = 1000U;
    mob.isHostile      = true;
    mob.isNotorious    = true;
    mob.isCaster       = true;
    mob.spellListId    = 6001U;
    mob.position = mob.homePosition = player->character->position;
    mob.position.x += 1.0;
    mob.homePosition.x += 1.0;
    mob.combatDelayMs      = 3000U;
    mob.combatDecisionDraw = []
    {
        return 0.0;
    };
    mob.currentAIState = MobAIState::Engaged;
    mob.enmity.AddEnmity(player->ActorId(), 100.0);
    mob.activeBattleCommand.MarkAttacked(1000U);

    REQUIRE(runtime.TickMobAt(kMobActorId, 1000U).Succeeded());
    REQUIRE(mob.casting);
    CHECK(mob.spellId == kThunderId);
    CHECK(mob.nextCastMs == 0U);
    CHECK(mob.postSpellAbilityReadyAt == 9000U);

    // Thunder completes. Fire, the only ready spell, starts without a wait.
    REQUIRE(runtime.TickMobAt(kMobActorId, 3000U).Succeeded());
    REQUIRE(runtime.TickMobAt(kMobActorId, 3100U).Succeeded());
    REQUIRE(mob.casting);
    CHECK(mob.spellId == kFireSpell);

    // Fire completes. Thunder's 10 s recast from its cast end holds the next
    // spell until 13000, and melee fills the gap.
    std::uint64_t restartMs = 0U;
    for (std::uint64_t now = 5200U; now <= 17000U && restartMs == 0U; now += 100U)
    {
        REQUIRE(runtime.TickMobAt(kMobActorId, now).Succeeded());
        if (mob.casting)
        {
            restartMs = now;
        }
    }
    CHECK(restartMs >= 13000U);
    CHECK(restartMs < 16000U);
    CHECK(mob.spellId == kThunderId);
}

// A notorious monster with a fixed spell and no list keeps the 8 s cast draw.
TEST_CASE("mob notorious fixed spell caster keeps its cast cadence", "[map][mob][spell][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    REQUIRE(LoginHarnessPlayer(runtime, 0x100));
    GiveHarnessPlayerHp(runtime);

    constexpr std::uint32_t kMobActorId = 0x708;
    bahamut::map::MobState& mob         = runtime.Mobs().GetOrCreate(kMobActorId);
    mob.actorId                         = kMobActorId;
    mob.classId                         = 2201407;
    mob.zoneId                          = 23001;
    mob.hpMax                           = 500;
    mob.hp                              = 500;
    mob.isCaster                        = true;
    mob.isNotorious                     = true;
    mob.combatDecisionDraw              = []
    {
        return 0.0;
    };
    mob.position       = { 18.000, 0.000, 0.000, 0.000 };
    mob.homePosition   = mob.position;
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(0x100, 100.0);
    mob.spellId    = 27313;
    mob.spellRange = 20.0;
    mob.castMs     = 2000;
    mob.recastMs   = 6000;
    mob.castType   = 2;
    mob.nextCastMs = 0;

    REQUIRE(runtime.TickMobAt(kMobActorId, 100).Succeeded());
    REQUIRE(mob.casting);
    CHECK(mob.spellId == 27313U);
    CHECK(mob.nextCastMs == 8100U);
    CHECK(mob.postSpellAbilityReadyAt == 0U);
}

// The pudding list draws uniformly over its five aspect spells.
TEST_CASE("mob pudding list casts each aspect spell by the draw", "[map][mob][spell][map-runtime-mob]")
{
    using namespace bahamut::map;
    constexpr std::array<std::uint32_t, 5> kAspects = { 27308U, 27310U, 27313U, 27353U, 27355U };
    for (const auto& [draw, expected] : {
             std::pair{ 0.0, 27308U },
             std::pair{ 0.5, 27313U },
             std::pair{ 0.99, 27355U },
         })
    {
        CAPTURE(draw);
        PrimedMapRuntime<RecordingMobBattleCommandRuntime> primed(MakeCharacter());
        MapRuntime&                                        runtime = primed.runtime;
        MapSession*                                        player  = runtime.Sessions().GetSession(0x100U);
        REQUIRE(player);
        REQUIRE(player->character);
        player->character->parameters.hp = player->character->parameters.hpMax = 60000U;

        MobSpellListCatalog spellLists;
        for (const std::uint32_t aspectId : kAspects)
        {
            BattleCommandSpec spell;
            spell.commandType = BattleCommandType::Magic;
            spell.scriptName  = "actions/spells/aspect";
            spell.range       = 20U;
            spell.rangeHeight = 10U;
            spell.castTimeMs  = 2000U;
            REQUIRE(runtime.BattleCommands().Register(aspectId, spell));
            spellLists.Add(6U, aspectId);
        }
        runtime.SetMobSpellLists(std::move(spellLists));

        constexpr std::uint32_t kMobActorId = 0x400B00F1U;
        MobState&               mob         = runtime.Mobs().GetOrCreate(kMobActorId);
        mob.actorId                         = kMobActorId;
        mob.classId                         = 2201407U;
        mob.zoneId                          = player->zoneId;
        mob.level                           = 20U;
        mob.hp = mob.hpMax = 500U;
        mob.mp = mob.mpMax = 1000U;
        mob.isHostile      = true;
        mob.isCaster       = true;
        mob.spellListId    = 6U;
        mob.position = mob.homePosition = player->character->position;
        mob.position.x += 1.0;
        mob.homePosition.x += 1.0;
        mob.combatDecisionDraw = [draw = draw]
        {
            return draw;
        };
        mob.currentAIState = MobAIState::Engaged;
        mob.enmity.AddEnmity(player->ActorId(), 100.0);
        mob.activeBattleCommand.MarkAttacked(1000U);

        REQUIRE(runtime.TickMobAt(kMobActorId, 1000U).Succeeded());
        REQUIRE(mob.casting);
        CHECK(mob.spellId == expected);
        CHECK(mob.nextCastMs == 16000U);
    }
}

// Two list spells from real leaves on a notorious caster: Paralyze lands its
// status, then Blizzard II, the only ready spell, follows and deals damage.
TEST_CASE("mob notorious list spells land their status and damage", "[map][mob][spell][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry      zoneRegistry = MakeZoneRegistry();
    bahamut::lua::LuaHost           host(std::filesystem::current_path() / "scripts");
    bahamut::map::LuaHostMapRuntime luaRuntime(host);
    bahamut::map::SeededMapRuntime  runtime(zoneRegistry, luaRuntime);
    constexpr std::uint32_t         kParalyzeId   = 28638U;
    constexpr std::uint32_t         kBlizzardIIId = 28938U;
    constexpr std::uint32_t         kParalysisId  = 223005U;
    // Shared row values from sql/actions.sql: no route, main target 31 and
    // potency 100. The hostile-mob leaves supply the route and the foe target.
    for (const auto& [commandId, statusId, recastSeconds] : {
             std::tuple{ kParalyzeId, kParalysisId, 60U },
             std::tuple{ kBlizzardIIId, 0U, 15U },
         })
    {
        bahamut::map::BattleCommandSpec spell;
        spell.commandType    = bahamut::map::BattleCommandType::Magic;
        spell.basePotency    = 100U;
        spell.range          = 20U;
        spell.rangeHeight    = 10U;
        spell.castTimeMs     = 100U;
        spell.recastSeconds  = recastSeconds;
        spell.mpCost         = 10U;
        spell.mainTarget     = 31U;
        spell.validTarget    = 17152U;
        spell.statusId       = statusId;
        spell.statusDuration = statusId != 0U ? 30U : 0U;
        spell.statusChance   = statusId != 0U ? 0.75F : 0.0F;
        spell.actionType     = static_cast<std::uint8_t>(commandId == kParalyzeId ? 4U : 2U);
        REQUIRE(runtime.BattleCommands().Register(commandId, std::move(spell)));
    }
    bahamut::map::MobSpellListCatalog spellLists;
    spellLists.Add(6001U, kParalyzeId);
    spellLists.Add(6001U, kBlizzardIIId);
    runtime.SetMobSpellLists(std::move(spellLists));

    const bahamut::map::MapRuntimeResult begin =
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100U, true });
    REQUIRE(begin.Succeeded());
    bahamut::map::MapSession* target = runtime.Sessions().GetSession(0x100U);
    REQUIRE((target != nullptr && target->character.has_value()));
    const bahamut::map::ZoneInPlan targetZonePlan =
        bahamut::map::PlanLoginZoneIn(*target, zoneRegistry);
    REQUIRE((targetZonePlan.Succeeded() && runtime.Players().AddOrMovePlayer(*target, targetZonePlan).Succeeded()));
    target->character->parameters.hp             = 50000U;
    target->character->parameters.hpMax          = 50000U;
    target->character->parameters.mainSkillLevel = 20U;

    const std::uint32_t mobActorId =
        bahamut::map::MakeContentNpcActorId(23001U, 14U);
    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(mobActorId);
    mob.actorId                 = mobActorId;
    mob.classId                 = 2201407U;
    mob.zoneId                  = 23001U;
    mob.hp = mob.hpMax = 500U;
    mob.mp = mob.mpMax     = 1000U;
    mob.level              = 20U;
    mob.magicAccuracy      = 1000U;
    mob.isCaster           = true;
    mob.isNotorious        = true;
    mob.spellListId        = 6001U;
    mob.combatDecisionDraw = []
    {
        return 0.0;
    };
    mob.isHostile      = true;
    mob.position       = { 15.000, 0.000, 0.000, 0.000 };
    mob.homePosition   = mob.position;
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(target->ActorId(), 100.0);

    // The hit roll passes at 0.99 and the status roll at 0.0.
    sol::state_view                      lua(host.RawState());
    const sol::protected_function_result installRandom = lua.safe_script(
        "bahamut_test_saved_random = math.random\n"
        "bahamut_test_reset_random = function()\n"
        "  local values = { 0.99, 0.0 }\n"
        "  local index = 0\n"
        "  math.random = function() index = index + 1; return values[index] or 0.99 end\n"
        "end",
        sol::script_pass_on_error);
    REQUIRE(installRandom.valid());

    REQUIRE(runtime.TickMobAt(mobActorId, 100U).Succeeded());
    REQUIRE(mob.casting);
    CHECK(mob.spellId == kParalyzeId);
    static_cast<void>(lua.safe_script("bahamut_test_reset_random()", sol::script_pass_on_error));
    REQUIRE(runtime.TickMobAt(mobActorId, 200U).Succeeded());
    const bool paralyzed = target->statusEffects.HasActiveStatus(kParalysisId, 200U);

    if (!mob.casting)
    {
        REQUIRE(runtime.TickMobAt(mobActorId, 300U).Succeeded());
    }
    const bool blizzardStarted = mob.casting && mob.spellId == kBlizzardIIId;
    static_cast<void>(lua.safe_script("bahamut_test_reset_random()", sol::script_pass_on_error));
    REQUIRE(runtime.TickMobAt(mobActorId, 500U).Succeeded());
    const std::uint32_t hpAfter = target->character->parameters.hp;
    static_cast<void>(lua.safe_script(
        "math.random = bahamut_test_saved_random\n"
        "bahamut_test_saved_random = nil\n"
        "bahamut_test_reset_random = nil",
        sol::script_pass_on_error));

    CHECK(paralyzed);
    CHECK(blizzardStarted);
    CHECK(hpAfter < 50000U);
    CHECK(mob.spellReadyAt.at(kParalyzeId) == 100U + 100U + 60000U);
}

// Dodore's list with the catalog rows: Shadowsear reads the target's HP from
// the mob target table and deals damage.
TEST_CASE("mob notorious Shadowsear from the catalog deals damage", "[map][mob][spell][map-runtime-mob]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry      zoneRegistry = MakeZoneRegistry();
    bahamut::lua::LuaHost           host(std::filesystem::current_path() / "scripts");
    bahamut::map::LuaHostMapRuntime luaRuntime(host);
    bahamut::map::SeededMapRuntime  runtime(zoneRegistry, luaRuntime);
    constexpr std::uint32_t         kShadowsearId = 28622U;
    constexpr std::uint32_t         kBlindId      = 28640U;
    for (const bahamut::map::Spell& row : bahamut::map::LoadSpellList())
    {
        REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
    }
    REQUIRE(runtime.BattleCommands().Lookup(kShadowsearId)->scriptName.empty());
    bahamut::map::MobSpellListCatalog spellLists;
    for (const std::uint32_t spellId : { 23526U, 28593U, kShadowsearId, kBlindId })
    {
        spellLists.Add(6009U, spellId);
    }
    runtime.SetMobSpellLists(std::move(spellLists));

    const bahamut::map::MapRuntimeResult begin =
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100U, true });
    REQUIRE(begin.Succeeded());
    bahamut::map::MapSession* target = runtime.Sessions().GetSession(0x100U);
    REQUIRE((target != nullptr && target->character.has_value()));
    const bahamut::map::ZoneInPlan targetZonePlan =
        bahamut::map::PlanLoginZoneIn(*target, zoneRegistry);
    REQUIRE((targetZonePlan.Succeeded() && runtime.Players().AddOrMovePlayer(*target, targetZonePlan).Succeeded()));
    target->character->parameters.hp             = 50000U;
    target->character->parameters.hpMax          = 50000U;
    target->character->parameters.mainSkillLevel = 20U;

    const std::uint32_t mobActorId =
        bahamut::map::MakeContentNpcActorId(23001U, 14U);
    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(mobActorId);
    mob.actorId                 = mobActorId;
    mob.classId                 = 2201407U;
    mob.zoneId                  = 23001U;
    mob.hp = mob.hpMax = 5000U;
    mob.mp = mob.mpMax         = 1000U;
    mob.level                  = 45U;
    mob.magicAccuracy          = 1000U;
    mob.isCaster               = true;
    mob.isNotorious            = true;
    mob.noAutoAttack           = true;
    mob.spellListId            = 6009U;
    mob.spellReadyAt[kBlindId] = 1000000U;
    mob.spellReadyAt[28593U]   = 1000000U; // Scourge II would draw first
    mob.combatDecisionDraw     = []
    {
        return 0.0;
    };
    mob.isHostile = true;
    mob.position = mob.homePosition = target->character->position;
    mob.position.x += 5.0;
    mob.homePosition.x += 5.0;
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(target->ActorId(), 100.0);

    REQUIRE(runtime.TickMobAt(mobActorId, 100U).Succeeded());
    const bool started = mob.casting && mob.spellId == kShadowsearId;

    // The resolving draws the Blizzard II case uses: the hit roll passes at 0.99.
    sol::state_view                      lua(host.RawState());
    const sol::protected_function_result installRandom = lua.safe_script(
        "bahamut_test_saved_random = math.random\n"
        "local values = { 0.99, 0.0 }\n"
        "local index = 0\n"
        "math.random = function() index = index + 1; return values[index] or 0.99 end",
        sol::script_pass_on_error);
    REQUIRE(installRandom.valid());
    REQUIRE(runtime.TickMobAt(mobActorId, 200U).Succeeded());
    const bool          resolved = !mob.casting;
    const std::uint32_t hpAfter  = target->character->parameters.hp;
    static_cast<void>(lua.safe_script(
        "math.random = bahamut_test_saved_random\n"
        "bahamut_test_saved_random = nil",
        sol::script_pass_on_error));

    CHECK(started);
    CHECK(resolved);
    CHECK(hpAfter < 50000U);
    CHECK(mob.spellReadyAt.at(kShadowsearId) == 100U + 180000U);
}

TEST_CASE("mob notorious damage-over-time and Scourge II spells land their status", "[map][mob][spell][map-runtime-mob]")
{
    // Burn II, Frost II and Shock II hit and add Burn, Frost or Shock. Scourge II deals no damage.
    const std::uint32_t spellId  = GENERATE(28963U, 28967U, 28979U, 28593U);
    const bool          damages  = spellId != 28593U;
    const std::uint32_t statusId = spellId == 28963U   ? 223148U
                                   : spellId == 28967U ? 223149U
                                   : spellId == 28979U ? 223150U
                                                       : 223134U;
    CAPTURE(spellId);
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry      zoneRegistry = MakeZoneRegistry();
    bahamut::lua::LuaHost           host(std::filesystem::current_path() / "scripts");
    bahamut::map::LuaHostMapRuntime luaRuntime(host);
    bahamut::map::SeededMapRuntime  runtime(zoneRegistry, luaRuntime);
    for (const bahamut::map::Spell& row : bahamut::map::LoadSpellList())
    {
        REQUIRE(runtime.BattleCommands().Register(row.id, row.battle));
    }
    bahamut::map::MobSpellListCatalog spellLists;
    spellLists.Add(6004U, spellId);
    runtime.SetMobSpellLists(std::move(spellLists));

    REQUIRE(runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100U, true }).Succeeded());
    bahamut::map::MapSession* target = runtime.Sessions().GetSession(0x100U);
    REQUIRE((target != nullptr && target->character.has_value()));
    const bahamut::map::ZoneInPlan targetZonePlan =
        bahamut::map::PlanLoginZoneIn(*target, zoneRegistry);
    REQUIRE((targetZonePlan.Succeeded() && runtime.Players().AddOrMovePlayer(*target, targetZonePlan).Succeeded()));
    target->character->parameters.hp             = 50000U;
    target->character->parameters.hpMax          = 50000U;
    target->character->parameters.mainSkillLevel = 20U;
    const auto modifier                          = [&](const std::uint32_t modifierId)
    {
        std::int32_t value = 0;
        for (const auto& row : target->actorModifiers)
        {
            if (row.actorId == target->ActorId() && row.modifierId == modifierId)
            {
                value += row.value;
            }
        }
        return value;
    };

    const std::uint32_t mobActorId =
        bahamut::map::MakeContentNpcActorId(23001U, 14U);
    bahamut::map::MobState& mob = runtime.Mobs().GetOrCreate(mobActorId);
    mob.actorId                 = mobActorId;
    mob.classId                 = 2201407U;
    mob.zoneId                  = 23001U;
    mob.hp = mob.hpMax = 5000U;
    mob.mp = mob.mpMax     = 1000U;
    mob.level              = 45U;
    mob.magicAccuracy      = 1000U;
    mob.isCaster           = true;
    mob.isNotorious        = true;
    mob.noAutoAttack       = true;
    mob.spellListId        = 6004U;
    mob.combatDecisionDraw = []
    {
        return 0.0;
    };
    mob.isHostile = true;
    mob.position = mob.homePosition = target->character->position;
    mob.position.x += 5.0;
    mob.homePosition.x += 5.0;
    mob.currentAIState = bahamut::map::MobAIState::Engaged;
    mob.enmity.AddEnmity(target->ActorId(), 100.0);

    REQUIRE(runtime.TickMobAt(mobActorId, 100U).Succeeded());
    REQUIRE(mob.casting);
    REQUIRE(mob.spellId == spellId);
    const std::uint64_t resolveAt = 100U + std::max<std::uint64_t>(mob.castMs, 100U);

    // The resist roll passes at 0.99. The crit and status rolls draw 0.0.
    sol::state_view                      lua(host.RawState());
    const sol::protected_function_result installRandom = lua.safe_script(
        "bahamut_test_saved_random = math.random\n"
        "local index = 0\n"
        "math.random = function() index = index + 1; return index == 1 and 0.99 or 0.0 end",
        sol::script_pass_on_error);
    REQUIRE(installRandom.valid());
    REQUIRE(runtime.TickMobAt(mobActorId, resolveAt).Succeeded());
    static_cast<void>(lua.safe_script(
        "math.random = bahamut_test_saved_random\n"
        "bahamut_test_saved_random = nil",
        sol::script_pass_on_error));

    CHECK_FALSE(mob.casting);
    const std::uint32_t hpAfterCast = target->character->parameters.hp;
    CHECK((hpAfterCast < 50000U) == damages);
    const auto* status = target->statusEffects.Get(
        bahamut::map::ToEffectId(statusId - bahamut::map::kCharacterStatusEffectIdBase));
    REQUIRE(status != nullptr);
    CHECK(status->magnitude == 10U);
    if (!damages)
    {
        // Magnitude: Scourge lowers magic resistance (modifier 72) by 10.
        CHECK(modifier(72U) == -10);
        CHECK(modifier(128U) == 0);
        return;
    }

    // Magnitude: the status pulses 10 damage on its first tick.
    CHECK(modifier(128U) == 10);
    REQUIRE(runtime.TickStatusEffectsAt(0x100U, status->appliedAt + 1U).Succeeded());
    CHECK(target->character->parameters.hp == hpAfterCast - 10U);
}

TEST_CASE("mob generic spell rejects callback before completion output", "[map][mob][combat-completion][map-runtime-mob]")
{
    for (const std::uint32_t decoyId : { 0U, bahamut::map::kDecoyStatusId })
    {
        CAPTURE(decoyId);
        for (const IncompleteMobCallback& variant : kIncompleteMobCallbacks)
        {
            CAPTURE(static_cast<int>(variant.error), variant.executed, variant.coroutineId);
            GenericStoneFixture fixture;
            if (decoyId != 0U)
            {
                fixture.HoldDecoy(decoyId);
            }
            fixture.Admit();
            fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = IncompleteMobOutcome(variant, 7U, 777U);
            const bahamut::map::MapMobTickResult tick          = fixture.Finish();

            REQUIRE(fixture.lua.requests.size() == 1U);
            ExpectPoolsBeforeApplication(fixture.observed, 1U);
            fixture.ExpectNothingFinalized(tick, ExpectedReleases(variant), GenericStoneFixture::kNow);
            CHECK_FALSE(fixture.caster->casting);
            CHECK_FALSE(fixture.caster->castTarget.has_value());
        }

        // Accepted effect: the catalog cost follows the resource write.
        {
            GenericStoneFixture fixture;
            if (decoyId != 0U)
            {
                fixture.HoldDecoy(decoyId);
            }
            fixture.Admit();
            fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = CompletedMobOutcome(7U, 777U);
            const bahamut::map::MapMobTickResult tick          = fixture.Finish();

            REQUIRE(fixture.lua.requests.size() == 1U);
            CHECK(fixture.lua.releasedCoroutines.empty());
            CHECK(fixture.caster->mp == 777U - kStoneCost);
            // A mob spell on a player passes the native level-delta scaling, so row 7 lands larger.
            CHECK(fixture.player->Hp() < 10000U);
            CHECK(fixture.caster->spellReadyAt.at(kStoneId) == 9000U);
            CHECK_FALSE(fixture.caster->casting);
            CHECK_FALSE(fixture.DecoyHeld());
            CHECK(fixture.CountResults(tick, kCompletionCasterId) != 0U);
        }

        // Without a resource write the cost comes off the original pool.
        {
            GenericStoneFixture fixture;
            fixture.Admit();
            fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = CompletedMobOutcome(7U);
            static_cast<void>(fixture.Finish());

            CHECK(fixture.caster->mp == 1000U - kStoneCost);
            // A mob spell on a player passes the native level-delta scaling, so row 7 lands larger.
            CHECK(fixture.player->Hp() < 10000U);
        }

        // A supported spell that completed without executing charges and hurts nothing.
        {
            GenericStoneFixture fixture;
            if (decoyId != 0U)
            {
                fixture.HoldDecoy(decoyId);
            }
            fixture.Admit();
            fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = NotExecutedMobOutcome();
            static_cast<void>(fixture.Finish());

            CHECK(fixture.lua.releasedCoroutines.empty());
            CHECK(fixture.caster->mp == 1000U);
            CHECK(fixture.caster->tp == 1000U);
            CHECK(fixture.player->Hp() == 10000U);
            CHECK_FALSE(fixture.caster->casting);
            CHECK(fixture.DecoyHeld() == (decoyId != 0U));
        }
    }

    // An unowned spell with no script keeps its native potency fallback and
    // charges no catalog cost, but a failed callback still applies nothing.
    {
        GenericStoneFixture fixture(true);
        fixture.Admit();
        fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = NotExecutedMobOutcome();
        static_cast<void>(fixture.Finish());

        REQUIRE(fixture.lua.requests.size() == 1U);
        // The fallback potency 55 also passes the native level-delta scaling on a player.
        CHECK(fixture.player->Hp() < 10000U);
        CHECK(fixture.caster->mp == 1000U);
        CHECK_FALSE(fixture.caster->casting);
    }
    {
        GenericStoneFixture fixture(true);
        fixture.Admit();
        fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = IncompleteMobOutcome(kIncompleteMobCallbacks[0], 7U, 777U);
        const bahamut::map::MapMobTickResult tick          = fixture.Finish();

        REQUIRE(fixture.lua.requests.size() == 1U);
        fixture.ExpectNothingFinalized(tick, {}, GenericStoneFixture::kNow);
        CHECK_FALSE(fixture.caster->casting);
    }
}

TEST_CASE("mob ability rejects a late callback before catalog debit", "[map][mob][combat-completion][map-runtime-mob]")
{
    for (const std::uint32_t decoyId : { 0U, bahamut::map::kDecoy2StatusId })
    {
        CAPTURE(decoyId);
        for (const IncompleteMobCallback& variant : kIncompleteMobCallbacks)
        {
            CAPTURE(static_cast<int>(variant.error), variant.executed, variant.coroutineId);
            OverpowerFixture fixture;
            if (decoyId != 0U)
            {
                fixture.HoldDecoy(decoyId);
            }
            fixture.Admit();
            fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = CompletedMobOutcome(7U, 777U);
            fixture.lua.mobBattleOutcomes[kCompletionMateId]   = IncompleteMobOutcome(variant, 11U, 778U);
            const bahamut::map::MapMobTickResult tick          = fixture.Finish();

            REQUIRE(fixture.lua.requests.size() == 2U);
            CHECK(fixture.lua.requests[0].targetActorId == kCompletionPlayerId);
            CHECK(fixture.lua.requests[1].targetActorId == kCompletionMateId);
            ExpectPoolsBeforeApplication(fixture.observed, 2U);
            fixture.ExpectNothingFinalized(tick, ExpectedReleases(variant), OverpowerFixture::kNow);
            CHECK_FALSE(fixture.caster->activeSkillRequest.has_value());
            CHECK_FALSE(fixture.caster->skillReadyAt.contains(kOverpowerId));
        }

        // Completed pair: one debit, then both resource writes land in order.
        {
            OverpowerFixture fixture;
            if (decoyId != 0U)
            {
                fixture.HoldDecoy(decoyId);
            }
            fixture.Admit();
            fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = CompletedMobOutcome(7U, 777U);
            fixture.lua.mobBattleOutcomes[kCompletionMateId]   = CompletedMobOutcome(11U, 778U);
            const bahamut::map::MapMobTickResult tick          = fixture.Finish();

            REQUIRE(fixture.lua.requests.size() == 2U);
            ExpectPoolsBeforeApplication(fixture.observed, 2U);
            CHECK(fixture.lua.releasedCoroutines.empty());
            CHECK(fixture.caster->tp == 1000U - fixture.spec.tpCost);
            CHECK(fixture.caster->mp == 778U);
            CHECK(fixture.player->Hp() == 10000U - 7U);
            CHECK(fixture.runtime.Mobs().Get(kCompletionMateId)->Hp() == 10000U - 11U);
            CHECK(fixture.caster->skillReadyAt.at(kOverpowerId) == 6000U);
            CHECK_FALSE(fixture.caster->activeSkillRequest.has_value());
            CHECK_FALSE(fixture.DecoyHeld());
            CHECK(fixture.CountResults(tick, kCompletionCasterId) != 0U);
        }

        // Without resource output the pool is the original; the debit is the catalog's alone.
        {
            OverpowerFixture fixture;
            fixture.Admit();
            fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = CompletedMobOutcome(7U);
            fixture.lua.mobBattleOutcomes[kCompletionMateId]   = CompletedMobOutcome(11U);
            static_cast<void>(fixture.Finish());

            CHECK(fixture.caster->tp == 1000U - fixture.spec.tpCost);
            CHECK(fixture.caster->mp == 1000U);
            CHECK(fixture.player->Hp() == 10000U - 7U);
            CHECK(fixture.runtime.Mobs().Get(kCompletionMateId)->Hp() == 10000U - 11U);
        }

        // A test-only catalog cost of 17 MP proves the MP debit; no resource output offsets it.
        {
            OverpowerFixture fixture(0U, 17U);
            fixture.Admit();
            fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = CompletedMobOutcome(7U);
            fixture.lua.mobBattleOutcomes[kCompletionMateId]   = CompletedMobOutcome(11U);
            static_cast<void>(fixture.Finish());

            CHECK(fixture.caster->mp == 1000U - 17U);
            CHECK(fixture.caster->tp == 1000U - fixture.spec.tpCost);
        }

        // Every callback completed without executing: one debit and one recast, nothing else.
        {
            OverpowerFixture fixture;
            if (decoyId != 0U)
            {
                fixture.HoldDecoy(decoyId);
            }
            fixture.Admit();
            fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = NotExecutedMobOutcome();
            fixture.lua.mobBattleOutcomes[kCompletionMateId]   = NotExecutedMobOutcome();
            static_cast<void>(fixture.Finish());

            REQUIRE(fixture.lua.requests.size() == 2U);
            CHECK(fixture.lua.releasedCoroutines.empty());
            CHECK(fixture.caster->tp == 1000U - fixture.spec.tpCost);
            CHECK(fixture.caster->mp == 1000U);
            CHECK(fixture.player->Hp() == 10000U);
            CHECK(fixture.runtime.Mobs().Get(kCompletionMateId)->Hp() == 10000U);
            CHECK(fixture.caster->skillReadyAt.at(kOverpowerId) == 6000U);
            CHECK(fixture.DecoyHeld() == (decoyId != 0U));
        }

        // Native apply failure: the debit and the first outcome already landed, damage
        // follows publication, so no hit lands and the skill ends without a recast.
        {
            OverpowerFixture fixture;
            if (decoyId != 0U)
            {
                fixture.HoldDecoy(decoyId);
            }
            fixture.Admit();
            MobBattleOutcome failing                           = CompletedMobOutcome(11U);
            failing.failsEffect                                = true;
            fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = CompletedMobOutcome(7U, 777U);
            fixture.lua.mobBattleOutcomes[kCompletionMateId]   = failing;
            const bahamut::map::MapMobTickResult tick          = fixture.Finish();

            REQUIRE(fixture.lua.requests.size() == 2U);
            ExpectPoolsBeforeApplication(fixture.observed, 2U);
            CHECK(fixture.lua.releasedCoroutines.empty());
            CHECK(fixture.caster->tp == 1000U - fixture.spec.tpCost);
            CHECK(fixture.caster->mp == 777U);
            CHECK(fixture.player->Hp() == 10000U);
            CHECK(fixture.runtime.Mobs().Get(kCompletionMateId)->Hp() == 10000U);
            CHECK_FALSE(fixture.caster->activeSkillRequest.has_value());
            CHECK_FALSE(fixture.caster->skillReadyAt.contains(kOverpowerId));
            CHECK(fixture.DecoyHeld() == (decoyId != 0U));
            CHECK(fixture.DecoyGeneration() == fixture.admission.decoy);
            CHECK(fixture.CountResults(tick, kCompletionCasterId) == 0U);
        }
    }
}

TEST_CASE("mob batches validate every capped target beyond wire rows", "[map][mob][combat-completion][map-runtime-mob]")
{
    SECTION("selected Fire")
    {
        ExpectCappedBatchRejected<SelectedFireFixture>();
    }
    SECTION("Overpower")
    {
        ExpectCappedBatchRejected<OverpowerFixture>();
    }
}

TEST_CASE("mob autoattack rejects callback before rows and timing", "[map][mob][combat-completion][map-runtime-mob]")
{
    for (const std::uint32_t decoyId : { 0U, bahamut::map::kDecoy2StatusId })
    {
        CAPTURE(decoyId);
        for (const IncompleteMobCallback& variant : kIncompleteMobCallbacks)
        {
            for (const std::uint16_t row : { std::uint16_t{ 7U }, std::uint16_t{ 0U } })
            {
                CAPTURE(static_cast<int>(variant.error), variant.executed, variant.coroutineId, row);
                AutoAttackFixture fixture;
                if (decoyId != 0U)
                {
                    fixture.HoldDecoy(decoyId);
                    fixture.Snapshot();
                }
                fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = IncompleteMobOutcome(variant, row, 777U);
                const bahamut::map::MapMobTickResult tick          = fixture.Finish();

                REQUIRE(fixture.lua.requests.size() == 1U);
                CHECK(fixture.lua.requests.front().commandType == bahamut::map::BattleCommandType::AutoAttack);
                ExpectPoolsBeforeApplication(fixture.observed, 1U);
                fixture.ExpectNothingFinalized(tick, ExpectedReleases(variant), AutoAttackFixture::kNow);
                CHECK(fixture.caster->activeBattleCommand.LastAttackAt() == 4200U);
                CHECK(fixture.player->timingCommandExpiresAtMs == std::array<std::uint64_t, 4>{});
            }
        }
    }

    // An accepted row lands and feeds the source TP; the resource write is not this owner's to apply.
    {
        AutoAttackFixture fixture;
        fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = CompletedMobOutcome(7U, 777U);
        const bahamut::map::MapMobTickResult tick          = fixture.Finish();

        CHECK(fixture.lua.releasedCoroutines.empty());
        CHECK(fixture.player->Hp() == 10000U - 7U);
        CHECK(fixture.caster->tp == 1300U);
        CHECK(fixture.caster->mp == 1000U);
        CHECK(fixture.caster->activeBattleCommand.LastAttackAt() == 4200U);
        CHECK(fixture.CountResults(tick, kVengeanceMobId) != 0U);
    }

    // A completed zero row is an evade, and a completed callback without a result adds nothing.
    {
        AutoAttackFixture fixture;
        fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = CompletedMobOutcome(0U);
        static_cast<void>(fixture.Finish());

        CHECK(fixture.player->Hp() == 10000U);
        CHECK(fixture.caster->tp == 1000U);
        CHECK(fixture.player->timingCommandExpiresAtMs[static_cast<std::size_t>(bahamut::map::TimingCommandFlag::Evade)] != 0U);
    }
    {
        AutoAttackFixture fixture;
        fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = NotExecutedMobOutcome();
        static_cast<void>(fixture.Finish());

        CHECK(fixture.player->Hp() == 10000U);
        CHECK(fixture.caster->tp == 1000U);
        CHECK(fixture.caster->activeBattleCommand.LastAttackAt() == 4200U);
    }

    // A completed block or parry opens its own window.
    struct DefenseCase
    {
        std::uint8_t                    defense;
        bahamut::map::TimingCommandFlag flag;
    };

    constexpr std::array<DefenseCase, 2> kDefenses{ {
        { 2U, bahamut::map::TimingCommandFlag::Block },
        { 3U, bahamut::map::TimingCommandFlag::Parry },
    } };
    for (const DefenseCase& defended : kDefenses)
    {
        CAPTURE(defended.defense);
        AutoAttackFixture fixture;
        MobBattleOutcome  outcome                          = CompletedMobOutcome(7U);
        outcome.rowDefense                                 = defended.defense;
        fixture.lua.mobBattleOutcomes[kCompletionPlayerId] = outcome;
        static_cast<void>(fixture.Finish());

        CHECK(fixture.player->timingCommandExpiresAtMs[static_cast<std::size_t>(defended.flag)] != 0U);
    }
}
