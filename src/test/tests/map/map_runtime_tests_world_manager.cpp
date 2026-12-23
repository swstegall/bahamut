#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "harness/require.h"
#include "harness/starter_actions.h"
#include "harness/temp_directory.h"
#include "harness/test_player.h"
#include "map/map_runtime_movement.h"
#include "map_runtime_tests_common.h"
#include "settings.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>

// The helpers defined in this file are used by this domain only, so they
// carry internal linkage; anything a second domain needs lives in
// map_runtime_tests_common.h instead of being copied here.

static void ConsumeLoginAcknowledgement(bahamut::map::MapRuntimeResult& result)
{
    REQUIRE_FALSE(result.backendSends.empty());
    const auto* confirm = std::get_if<bahamut::ipc::SessionBeginConfirm>(&result.backendSends.front());
    REQUIRE(confirm != nullptr);
    REQUIRE(confirm->sessionId == 0x100);
    REQUIRE(confirm->errorCode == 0);
    REQUIRE_FALSE(confirm->requestId.Valid());
    REQUIRE_FALSE(bahamut::ipc::HasAirshipTransferContext(confirm->airshipTransfer));
    result.backendSends.erase(result.backendSends.begin());
}

static bahamut::map::ZoneEntrance MakeZoneEntrance(
    std::uint32_t                   id,
    std::uint32_t                   zoneId,
    bahamut::map::CharacterPosition position,
    std::uint8_t                    spawnType       = 15,
    std::optional<std::string>      privateAreaName = std::nullopt)
{
    bahamut::map::ZoneEntrance entrance;
    entrance.id              = id;
    entrance.zoneId          = zoneId;
    entrance.privateAreaName = std::move(privateAreaName);
    entrance.privateAreaType = 1;
    entrance.spawnType       = spawnType;
    entrance.position        = position;
    return entrance;
}

static bahamut::map::ZoneEntranceRegistry MakeZoneEntranceRegistry(
    std::vector<bahamut::map::ZoneEntrance> entrances)
{
    bahamut::map::ZoneEntranceRegistry registry;
    for (bahamut::map::ZoneEntrance& entrance : entrances)
    {
        (void)registry.AddEntrance(std::move(entrance));
    }

    return registry;
}

class ScopedTeleportAnimaSetting
{
public:
    explicit ScopedTeleportAnimaSetting(bool required)
    : prior_(bahamut::map::ActiveMapSettings())
    {
        bahamut::map::MapSettings settings = prior_;
        settings.teleportAnimaRequired     = required;
        bahamut::map::SetActiveMapSettings(settings);
    }

    ~ScopedTeleportAnimaSetting()
    {
        bahamut::map::SetActiveMapSettings(prior_);
    }

private:
    bahamut::map::MapSettings prior_;
};

struct AetheryteActionOutcome
{
    bahamut::map::MapRuntimeResult          result;
    bahamut::map::MapPositionFlushResult    postActionFlush;
    std::size_t                             postActionPositionSaveCount = 0;
    std::optional<bahamut::map::MapSession> session;
};

static AetheryteActionOutcome RunAetheryteAction(
    bahamut::map::MapLuaRuntimeAction                    action,
    std::vector<std::uint32_t>                           zoneIds,
    std::optional<bahamut::map::AetheryteSpawn>          spawn,
    bahamut::tests::harness::CharacterInterfaceDatabase* database                         = nullptr,
    bool                                                 failTeleportCommitAfterAdmission = false,
    std::function<void(bahamut::map::MapSession&)>       ageLoadedSession                 = {})
{
    FakeMapLuaRuntime luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;
    luaRuntime.runtimeActions    = { action };
    if (ageLoadedSession)
    {
        // Character load has already run, so this ages the connected session.
        luaRuntime.onPlayerHook = [&](bahamut::map::MapSession& session, bahamut::map::MapLuaHookKind hook)
        {
            if (hook == bahamut::map::MapLuaHookKind::OnLogin)
            {
                ageLoadedSession(session);
            }
        };
    }

    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry(std::move(zoneIds));
    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);
    if (spawn.has_value())
    {
        bahamut::map::AetheryteSpawnRegistry spawns;
        spawns.Install(*spawn);
        runtime.SetAetheryteSpawns(std::move(spawns));
    }

    const std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    if (!login.has_value())
    {
        return {};
    }
    const std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    if (!bytes.has_value())
    {
        return {};
    }

    AetheryteActionOutcome outcome;
    auto                   begin = runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true });
    if (failTeleportCommitAfterAdmission)
    {
        if (!begin.Succeeded() || database == nullptr)
        {
            return {};
        }
        database->onFailure("COMMIT", 1213U);
    }
    outcome.result = RunControlThenClientStream(
        runtime,
        std::move(begin),
        *bytes);
    const std::size_t positionSaveCountBeforeFlush =
        database == nullptr ? 0 : SavedPositionCalls(*database).size();
    outcome.postActionFlush = runtime.Movement().FlushDirtyPositions();
    if (database != nullptr)
    {
        outcome.postActionPositionSaveCount =
            SavedPositionCalls(*database).size() - positionSaveCountBeforeFlush;
    }
    if (const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
        session != nullptr)
    {
        outcome.session = *session;
    }
    return outcome;
}

static bahamut::map::MapLuaRuntimeAction MakeAetheryteWarp(
    std::uint32_t destination,
    bool          returnRequest = false,
    std::uint32_t source        = 0U,
    bool          innReturn     = false)
{
    bahamut::map::MapLuaRuntimeAction action;
    action.kind              = bahamut::map::MapLuaRuntimeActionKind::WorldManagerWarpToAetheryte;
    action.actorId           = 0x100;
    action.aetheryteId       = destination;
    action.sourceAetheryteId = source;
    action.returnRequest     = returnRequest;
    action.innReturn         = innReturn;
    return action;
}

static bahamut::map::AetheryteSpawn MakeAetheryteSpawn(
    std::uint32_t aetheryteId,
    std::uint32_t zoneId)
{
    return {
        aetheryteId,
        zoneId,
        bahamut::map::CharacterPosition{ 9.000, 8.000, 7.000, 1.500 },
    };
}

// 0x0193 subop 0x12 is the client's Return recast.
static std::vector<bahamut::protocol::SubPacket> ReturnRecastSends(
    const std::vector<bahamut::protocol::SubPacket>& sends)
{
    std::vector<bahamut::protocol::SubPacket> matches;
    std::copy_if(sends.begin(), sends.end(), std::back_inserter(matches), [](const bahamut::protocol::SubPacket& send)
                 {
                     return send.GameOpcode() == std::uint16_t{ 0x0193 } && send.payload.size() >= 8 && send.payload[0] == 0x12;
                 });
    return matches;
}

static void RequireFullReturnRecast(const bahamut::map::MapRuntimeResult& result, std::uint32_t deadline)
{
    const auto sends = ReturnRecastSends(result.clientSends);
    REQUIRE(sends.size() == 1);
    CHECK(ReadUInt32At(sends[0].payload, 0x04) == 900U);
    REQUIRE(sends[0].gameMessage.has_value());
    CHECK(sends[0].gameMessage->timestamp == deadline - 900U);
    CHECK(sends[0].header.targetId == 0x100U);
}

TEST_CASE("Login runtime routes Lua world manager linkshell command actions", "[map][map-runtime-world-manager]")
{
    bahamut::test::TestChar    characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry     = MakeZoneRegistry();
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction change;
    change.kind =
        bahamut::map::MapLuaRuntimeActionKind::WorldManagerRequestLinkshellChangeActive;
    change.linkshellName = "Bahamut Shell";

    bahamut::map::MapLuaRuntimeAction invite;
    invite.kind =
        bahamut::map::MapLuaRuntimeActionKind::WorldManagerRequestLinkshellInviteMember;
    invite.linkshellName       = "Bahamut Shell";
    invite.memberActorId       = 0x200;
    invite.linkshellMemberName = "Bahamut Guest";

    bahamut::map::MapLuaRuntimeAction cancel;
    cancel.kind =
        bahamut::map::MapLuaRuntimeActionKind::WorldManagerRequestLinkshellCancelInvite;

    bahamut::map::MapLuaRuntimeAction leave;
    leave.kind =
        bahamut::map::MapLuaRuntimeActionKind::WorldManagerRequestLinkshellLeave;
    leave.linkshellName = "Bahamut Shell";

    bahamut::map::MapLuaRuntimeAction kick;
    kick.kind                = bahamut::map::MapLuaRuntimeActionKind::WorldManagerRequestLinkshellKick;
    kick.linkshellName       = "Bahamut Shell";
    kick.linkshellMemberName = "Bahamut Guest";

    bahamut::map::MapLuaRuntimeAction rank;
    rank.kind =
        bahamut::map::MapLuaRuntimeActionKind::WorldManagerRequestLinkshellRankChange;
    rank.linkshellName       = "Bahamut Shell";
    rank.linkshellMemberName = "Bahamut Guest";
    rank.linkshellRank       = 7;

    luaRuntime.runtimeActions = { change, invite, cancel, leave, kick, rank };

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    std::optional<bahamut::protocol::SubPacket> login =
        BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "login Lua linkshell command setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua linkshell command stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    BAHAMUT_REQUIRE(result.Succeeded(), "login Lua linkshell command stream should process");
    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE(result.backendSends.size() == 6, "login Lua linkshell command actions should send world backend packets");

    BAHAMUT_REQUIRE((std::holds_alternative<bahamut::ipc::LinkshellChange>(result.backendSends[0]) && std::holds_alternative<bahamut::ipc::LinkshellInvite>(result.backendSends[1]) && std::holds_alternative<bahamut::ipc::LinkshellInviteCancel>(result.backendSends[2]) && std::holds_alternative<bahamut::ipc::LinkshellLeave>(result.backendSends[3]) && std::holds_alternative<bahamut::ipc::LinkshellLeave>(result.backendSends[4]) && std::holds_alternative<bahamut::ipc::LinkshellRankChange>(result.backendSends[5])), "login Lua linkshell command actions should route their typed backend messages");

    const bahamut::ipc::LinkshellChange&     parsedChange = std::get<bahamut::ipc::LinkshellChange>(result.backendSends[0]);
    const bahamut::ipc::LinkshellInvite&     parsedInvite = std::get<bahamut::ipc::LinkshellInvite>(result.backendSends[1]);
    const bahamut::ipc::LinkshellLeave&      parsedLeave  = std::get<bahamut::ipc::LinkshellLeave>(result.backendSends[3]);
    const bahamut::ipc::LinkshellLeave&      parsedKick   = std::get<bahamut::ipc::LinkshellLeave>(result.backendSends[4]);
    const bahamut::ipc::LinkshellRankChange& parsedRank   = std::get<bahamut::ipc::LinkshellRankChange>(result.backendSends[5]);

    BAHAMUT_REQUIRE(parsedChange.lsName == "Bahamut Shell", "login Lua linkshell change should route active shell packet");
    BAHAMUT_REQUIRE((parsedInvite.actorId == 0x200 && parsedInvite.lsName == "Bahamut Shell" && parsedInvite.inviteeName == "Bahamut Guest"), "login Lua linkshell invite should route invite packet");
    BAHAMUT_REQUIRE(true, "login Lua linkshell cancel should route cancel packet");
    BAHAMUT_REQUIRE((!parsedLeave.isKicked && parsedLeave.lsName == "Bahamut Shell"), "login Lua linkshell leave should route leave packet");
    BAHAMUT_REQUIRE((parsedKick.isKicked && parsedKick.lsName == "Bahamut Shell" && parsedKick.kickedName == "Bahamut Guest"), "login Lua linkshell kick should route kick packet");
    BAHAMUT_REQUIRE((parsedRank.lsName == "Bahamut Shell" && parsedRank.name == "Bahamut Guest" && parsedRank.rank == 7), "login Lua linkshell rank should route rank packet");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "login Lua linkshell command bridge should not invent client sends");
}

TEST_CASE("Login runtime routes Lua world manager move in zone action", "[map][map-runtime-world-manager]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction move;
    move.kind                = bahamut::map::MapLuaRuntimeActionKind::WorldManagerDoPlayerMoveInZone;
    move.actorId             = 0x100;
    move.destinationPosition = bahamut::map::CharacterPosition{ 101.500, 202.250, -303.750, 1.750 };
    move.spawnType           = 0;

    luaRuntime.runtimeActions = { move };

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "login Lua WorldManager move setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua WorldManager move stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    const bahamut::map::MapPlayer*  player  = runtime.Players().GetPlayer(0x100);
    BAHAMUT_REQUIRE(result.Succeeded(), "login Lua WorldManager move stream should process");
    BAHAMUT_REQUIRE(result.clientSends.size() == 2, "login Lua WorldManager move should send same-zone move packets");

    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::Unknown0xE2), "login Lua WorldManager move should send _0xE2 control packet");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[1], bahamut::protocol::MapServerOpcode::SetActorPosition), "login Lua WorldManager move should send SetActorPosition teleport");
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "login Lua WorldManager move should keep loaded character");
    BAHAMUT_REQUIRE((session != nullptr && session->character->position.x == 101.5), "login Lua WorldManager move should update session x");
    BAHAMUT_REQUIRE((session != nullptr && session->character->position.y == 202.25), "login Lua WorldManager move should update session y");
    BAHAMUT_REQUIRE((session != nullptr && session->character->position.z == -303.75), "login Lua WorldManager move should update session z");
    BAHAMUT_REQUIRE((session != nullptr && session->character->position.rotation == 1.75), "login Lua WorldManager move should update session rotation");
    BAHAMUT_REQUIRE((player != nullptr && player->position.x == 101.5), "login Lua WorldManager move should update live player x");
    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE(result.backendSends.empty(), "login Lua WorldManager move should stay in map client sends");
}

TEST_CASE("Login runtime routes Lua world manager move in zone entrance action", "[map][map-runtime-world-manager]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction move;
    move.kind           = bahamut::map::MapLuaRuntimeActionKind::WorldManagerDoPlayerMoveInZone;
    move.actorId        = 0x100;
    move.zoneEntranceId = 18;

    luaRuntime.runtimeActions = { move };

    bahamut::map::ZoneEntranceRegistry zoneEntranceRegistry =
        MakeZoneEntranceRegistry({ MakeZoneEntrance(
            18,
            23001,
            bahamut::map::CharacterPosition{ -24.340, 192.000, 34.220, 0.780 },
            15) });
    bahamut::map::SeededMapRuntime runtime(
        zoneRegistry,
        luaRuntime,
        zoneEntranceRegistry);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "login Lua WorldManager move entrance setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua WorldManager move entrance stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    const bahamut::map::MapPlayer*  player  = runtime.Players().GetPlayer(0x100);
    BAHAMUT_REQUIRE(result.Succeeded(), "login Lua WorldManager move entrance stream should process");
    BAHAMUT_REQUIRE(result.clientSends.size() == 2, "login Lua WorldManager move entrance should send same-zone move packets");

    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::Unknown0xE2), "login Lua WorldManager move entrance should send _0xE2 control packet");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[1], bahamut::protocol::MapServerOpcode::SetActorPosition), "login Lua WorldManager move entrance should send SetActorPosition teleport");
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "login Lua WorldManager move entrance should keep loaded character");
    BAHAMUT_REQUIRE((session != nullptr && session->character->position.x == -24.34), "login Lua WorldManager move entrance should update session x");
    BAHAMUT_REQUIRE((session != nullptr && session->character->position.y == 192.0), "login Lua WorldManager move entrance should update session y");
    BAHAMUT_REQUIRE((session != nullptr && session->character->position.z == 34.22), "login Lua WorldManager move entrance should update session z");
    BAHAMUT_REQUIRE((session != nullptr && session->character->position.rotation == 0.78), "login Lua WorldManager move entrance should update session rotation");
    BAHAMUT_REQUIRE((player != nullptr && player->position.x == -24.34), "login Lua WorldManager move entrance should update live player x");
    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE(result.backendSends.empty(), "login Lua WorldManager move entrance should stay in map client sends");
}

TEST_CASE("Login runtime skips Lua world manager move in zone entrance for other zone", "[map][map-runtime-world-manager]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry({ 23001, 24002 });
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction move;
    move.kind           = bahamut::map::MapLuaRuntimeActionKind::WorldManagerDoPlayerMoveInZone;
    move.actorId        = 0x100;
    move.zoneEntranceId = 18;

    luaRuntime.runtimeActions = { move };

    bahamut::map::ZoneEntranceRegistry zoneEntranceRegistry =
        MakeZoneEntranceRegistry({ MakeZoneEntrance(
            18,
            24002,
            bahamut::map::CharacterPosition{ -24.340, 192.000, 34.220, 0.780 }) });
    bahamut::map::SeededMapRuntime runtime(
        zoneRegistry,
        luaRuntime,
        zoneEntranceRegistry);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "login Lua other-zone entrance setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua other-zone entrance stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "login Lua other-zone entrance should process as no-op");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "login Lua other-zone entrance should not emit move packets");
    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE(result.backendSends.empty(), "login Lua other-zone entrance should not emit backend packets");
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "login Lua other-zone entrance should keep loaded character");
    BAHAMUT_REQUIRE((session != nullptr && session->character->currentZoneId == 23001), "login Lua other-zone entrance should keep current zone");
}

TEST_CASE("Login runtime routes Lua world manager zone change action", "[map][map-runtime-world-manager]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction zoneChange;
    zoneChange.kind                       = bahamut::map::MapLuaRuntimeActionKind::WorldManagerDoZoneChange;
    zoneChange.actorId                    = 0x100;
    zoneChange.destinationZoneId          = 24002;
    zoneChange.destinationPrivateArea     = "PrivateAreaMasterPast";
    zoneChange.destinationPrivateAreaType = 3;
    zoneChange.spawnType                  = 2;
    zoneChange.destinationPosition        = bahamut::map::CharacterPosition{ 9.000, 8.000, 7.000, 1.500 };

    luaRuntime.runtimeActions = { zoneChange };

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "login Lua WorldManager zone-change setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua WorldManager zone-change stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    BAHAMUT_REQUIRE(result.Succeeded(), "login Lua WorldManager zone-change stream should process");
    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE(result.backendSends.size() == 1, "login Lua WorldManager zone-change should send one backend request");

    BAHAMUT_REQUIRE(std::holds_alternative<bahamut::ipc::WorldRequestZoneChange>(result.backendSends[0]), "login Lua WorldManager zone-change should build a world request packet");

    const bahamut::ipc::WorldRequestZoneChange& worldRequest =
        std::get<bahamut::ipc::WorldRequestZoneChange>(result.backendSends[0]);

    BAHAMUT_REQUIRE(result.clientSends.empty(), "login Lua WorldManager zone-change should not invent client sends");
    BAHAMUT_REQUIRE(worldRequest.sessionId == 0x100, "login Lua WorldManager zone-change should preserve session id");
    BAHAMUT_REQUIRE(worldRequest.destination.destinationZoneId == 24002, "login Lua WorldManager zone-change should preserve destination zone");
    BAHAMUT_REQUIRE(worldRequest.destination.destinationSpawnType == 2, "login Lua WorldManager zone-change should preserve spawn type");
    BAHAMUT_REQUIRE(worldRequest.destination.destinationX == 9.000F, "login Lua WorldManager zone-change should preserve destination x");
    BAHAMUT_REQUIRE(worldRequest.destination.destinationY == 8.000F, "login Lua WorldManager zone-change should preserve destination y");
    BAHAMUT_REQUIRE(worldRequest.destination.destinationZ == 7.000F, "login Lua WorldManager zone-change should preserve destination z");
    BAHAMUT_REQUIRE(worldRequest.destination.destinationRot == 1.500F, "login Lua WorldManager zone-change should preserve destination rotation");
}

TEST_CASE("Login runtime routes Lua world manager zone change entrance action", "[map][map-runtime-world-manager]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction zoneChange;
    zoneChange.kind           = bahamut::map::MapLuaRuntimeActionKind::WorldManagerDoZoneChange;
    zoneChange.actorId        = 0x100;
    zoneChange.zoneEntranceId = 8;

    luaRuntime.runtimeActions = { zoneChange };

    bahamut::map::ZoneEntranceRegistry zoneEntranceRegistry =
        MakeZoneEntranceRegistry({ MakeZoneEntrance(
            8,
            24002,
            bahamut::map::CharacterPosition{ -838.100, 6.000, 231.940, 1.100 },
            15,
            std::string("PrivateAreaMasterPast")) });
    bahamut::map::SeededMapRuntime runtime(
        zoneRegistry,
        luaRuntime,
        zoneEntranceRegistry);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "login Lua WorldManager zone-change entrance setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua WorldManager zone-change entrance stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    BAHAMUT_REQUIRE(result.Succeeded(), "login Lua WorldManager zone-change entrance stream should process");
    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE(result.backendSends.size() == 1, "login Lua WorldManager zone-change entrance should send one backend request");

    BAHAMUT_REQUIRE(std::holds_alternative<bahamut::ipc::WorldRequestZoneChange>(result.backendSends[0]), "login Lua WorldManager zone-change entrance should build world request packet");

    const bahamut::ipc::WorldRequestZoneChange& worldRequest =
        std::get<bahamut::ipc::WorldRequestZoneChange>(result.backendSends[0]);

    BAHAMUT_REQUIRE(result.clientSends.empty(), "login Lua WorldManager zone-change entrance should not invent client sends");
    BAHAMUT_REQUIRE(worldRequest.sessionId == 0x100, "login Lua WorldManager zone-change entrance should preserve session id");
    BAHAMUT_REQUIRE(worldRequest.destination.destinationZoneId == 24002, "login Lua WorldManager zone-change entrance should use entrance destination zone");
    BAHAMUT_REQUIRE(worldRequest.destination.destinationSpawnType == 15, "login Lua WorldManager zone-change entrance should use entrance spawn type");
    BAHAMUT_REQUIRE(worldRequest.destination.destinationX == -838.100F, "login Lua WorldManager zone-change entrance should use entrance x");
    BAHAMUT_REQUIRE(worldRequest.destination.destinationY == 6.000F, "login Lua WorldManager zone-change entrance should use entrance y");
    BAHAMUT_REQUIRE(worldRequest.destination.destinationZ == 231.940F, "login Lua WorldManager zone-change entrance should use entrance z");
    BAHAMUT_REQUIRE(worldRequest.destination.destinationRot == 1.100F, "login Lua WorldManager zone-change entrance should use entrance rotation");
}

TEST_CASE("Login runtime routes Lua world manager local zone change action", "[map][map-runtime-world-manager]")
{
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry({ 23001, 24002 });
    FakeMapLuaRuntime                                         luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction zoneChange;
    zoneChange.kind                = bahamut::map::MapLuaRuntimeActionKind::WorldManagerDoZoneChange;
    zoneChange.actorId             = 0x100;
    zoneChange.destinationZoneId   = 24002;
    zoneChange.spawnType           = 2;
    zoneChange.destinationPosition = bahamut::map::CharacterPosition{ 9.000, 8.000, 7.000, 1.500 };

    luaRuntime.runtimeActions = { zoneChange };

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "login Lua local WorldManager zone-change setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua local WorldManager zone-change stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(result.Succeeded(), "login Lua local WorldManager zone-change stream should process");
    BAHAMUT_REQUIRE(result.zoneInPlans.size() == 2, "login Lua local WorldManager zone-change should add a transfer plan");

    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE(result.backendSends.empty(), "login Lua local WorldManager zone-change should stay on map");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].kind == bahamut::map::ZoneInKind::Transfer, "login Lua local WorldManager zone-change should plan transfer zone-in");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].zoneId == 24002, "login Lua local WorldManager zone-change should plan destination zone");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].spawnType == 2, "login Lua local WorldManager zone-change should preserve spawn type");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].areaKind == bahamut::map::ZoneAreaKind::PublicZone, "login Lua local WorldManager zone-change should clear private-area state");
    BAHAMUT_REQUIRE(result.zoneInDispatchIntents.size() == 52, "login Lua local WorldManager zone-change should emit login and transfer intents");
    BAHAMUT_REQUIRE(result.zoneInDispatchIntents[25].kind == bahamut::map::ZoneInDispatchIntentKind::Unknown0xE2Packet, "login Lua local WorldManager zone-change should start transfer cleanup after login with no upfront wipe");
    BAHAMUT_REQUIRE(result.zoneInDispatchIntents[25].argument == 0x2, "login Lua local WorldManager zone-change should preserve transfer control value");
    BAHAMUT_REQUIRE(result.zoneInRuntimeActions.size() == 13, "login Lua local WorldManager zone-change should apply login and transfer actions");
    BAHAMUT_REQUIRE(result.zoneInRuntimeActions[7].kind == bahamut::map::ZoneInDispatchRuntimeActionKind::SavePlayerPosition, "login Lua local WorldManager zone-change should save transfer position");
    BAHAMUT_REQUIRE(result.zoneInClientSends.size() == 168, "login Lua local WorldManager zone-change should send login and transfer packets");
    BAHAMUT_REQUIRE(HasOpcode(result.zoneInClientSends[82], bahamut::protocol::MapServerOpcode::Unknown0xE2), "login Lua local WorldManager zone-change should send transfer _0xE2, no upfront wipe");
    BAHAMUT_REQUIRE((session != nullptr && session->zoneId == 24002), "login Lua local WorldManager zone-change should update session zone");
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "login Lua local WorldManager zone-change should keep loaded character");
    BAHAMUT_REQUIRE((session != nullptr && session->character->currentZoneId == 24002), "login Lua local WorldManager zone-change should promote current zone");
    BAHAMUT_REQUIRE((session != nullptr && session->character->destinationZoneId == 0), "login Lua local WorldManager zone-change should clear destination zone");
    BAHAMUT_REQUIRE((session != nullptr && session->character->destinationSpawnType == 0), "login Lua local WorldManager zone-change should clear destination spawn type");
    BAHAMUT_REQUIRE((session != nullptr && session->character->position.x == 9.0), "login Lua local WorldManager zone-change should update position x");
    BAHAMUT_REQUIRE((session != nullptr && !session->character->currentPrivateArea.has_value()), "login Lua local WorldManager zone-change should keep public zone area");
    BAHAMUT_REQUIRE(SavedPositionCalls(characterInterface.db).size() == 2, "login Lua local WorldManager zone-change should save login and transfer positions");
    BAHAMUT_REQUIRE(SavedPositionCalls(characterInterface.db)[1].currentZoneId == 24002, "login Lua local WorldManager zone-change save should persist destination zone");
    BAHAMUT_REQUIRE(SavedPositionCalls(characterInterface.db)[1].destinationZoneId == 0, "login Lua local WorldManager zone-change save should persist cleared destination");
    BAHAMUT_REQUIRE(SavedPositionCalls(characterInterface.db)[1].rotation == 1.5, "login Lua local WorldManager zone-change save should persist destination rotation");
    BAHAMUT_REQUIRE(runtime.Players().ZonePlayerCount(24002) == 1, "login Lua local WorldManager zone-change should index player by destination zone");
}

TEST_CASE("Login runtime routes Lua world manager aetheryte warp action", "[map][map-runtime-world-manager]")
{
    bahamut::map::CharacterCore character = MakeCharacter();
    character.unlockedAetherytes          = { 1280002U };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(std::move(character));
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry({ 23001, 24002 });
    FakeMapLuaRuntime                                         luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction warp;
    warp.kind                 = bahamut::map::MapLuaRuntimeActionKind::WorldManagerWarpToAetheryte;
    warp.actorId              = 0x100;
    warp.aetheryteId          = 1280002U;
    luaRuntime.runtimeActions = { warp };

    bahamut::map::SeededMapRuntime       runtime(zoneRegistry, luaRuntime);
    bahamut::map::AetheryteSpawnRegistry aetheryteSpawns;
    aetheryteSpawns.Install({
        1280002U,
        24002U,
        bahamut::map::CharacterPosition{ 9.000, 8.000, 7.000, 1.500 },
    });
    runtime.SetAetheryteSpawns(std::move(aetheryteSpawns));

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "login Lua aetheryte warp setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua aetheryte warp stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(result.Succeeded(), "login Lua aetheryte warp stream should process");
    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE(result.backendSends.empty(), "login Lua aetheryte warp should stay on map");

    BAHAMUT_REQUIRE(result.zoneInPlans.size() == 2, "login Lua aetheryte warp should add a transfer plan");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].kind == bahamut::map::ZoneInKind::Transfer, "login Lua aetheryte warp should plan transfer zone-in");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].zoneId == 24002U, "login Lua aetheryte warp should use seeded destination zone");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].spawnType == 2, "login Lua aetheryte warp should use aetheryte spawn type");
    BAHAMUT_REQUIRE((session != nullptr && session->zoneId == 24002U && session->character.has_value() && session->character->currentZoneId == 24002U), "login Lua aetheryte warp should update the session zone");
    BAHAMUT_REQUIRE((session != nullptr && session->character->position.x == 9.0 && session->character->position.y == 8.0 && session->character->position.z == 7.0 && session->character->position.rotation == 1.5), "login Lua aetheryte warp should update the exact session center");
    BAHAMUT_REQUIRE((SavedPositionCalls(characterInterface.db).size() == 2 && SavedPositionCalls(characterInterface.db)[1].currentZoneId == 24002U && SavedPositionCalls(characterInterface.db)[1].destinationSpawnType == 0 && SavedPositionCalls(characterInterface.db)[1].rotation == 1.5), "login Lua aetheryte warp should persist the transfer destination");
}

TEST_CASE("Login runtime rejects Lua world manager aetheryte warp when not attuned", "[map][map-runtime-world-manager]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry({ 23001, 24002 });
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction warp;
    warp.kind                 = bahamut::map::MapLuaRuntimeActionKind::WorldManagerWarpToAetheryte;
    warp.actorId              = 0x100;
    warp.aetheryteId          = 1280002U;
    luaRuntime.runtimeActions = { warp };

    bahamut::map::SeededMapRuntime       runtime(zoneRegistry, luaRuntime);
    bahamut::map::AetheryteSpawnRegistry aetheryteSpawns;
    aetheryteSpawns.Install({
        1280002U,
        24002U,
        bahamut::map::CharacterPosition{ 9.000, 8.000, 7.000, 1.500 },
    });
    runtime.SetAetheryteSpawns(std::move(aetheryteSpawns));

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    BAHAMUT_REQUIRE(login.has_value(), "login Lua unbound aetheryte warp setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua unbound aetheryte warp stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);

    BAHAMUT_REQUIRE(!result.Succeeded(), "login Lua unbound aetheryte warp should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapRuntimeError::LuaRuntimeFailed, "login Lua unbound aetheryte warp should report Lua failure");
    BAHAMUT_REQUIRE(result.luaRuntimeStatus.error == bahamut::map::MapLuaRuntimeError::ActionFailed, "login Lua unbound aetheryte warp should report action failure");
    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE((result.backendSends.empty() && result.zoneInPlans.size() == 1), "login Lua unbound aetheryte warp should not transfer");
    BAHAMUT_REQUIRE((session != nullptr && session->zoneId == 23001U && session->character.has_value() && session->character->currentZoneId == 23001U), "login Lua unbound aetheryte warp should keep the current zone");
}

TEST_CASE("Login runtime aetheryte warp deducts anima", "[map][map-runtime-world-manager]")
{
    ScopedTeleportAnimaSetting  setting(true);
    bahamut::map::CharacterCore character = MakeCharacter(230U);
    character.anima                       = 10U;
    character.unlockedAetherytes          = { 1280002U };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));

    const AetheryteActionOutcome outcome = RunAetheryteAction(
        MakeAetheryteWarp(1280002U),
        { 230U, 128U },
        MakeAetheryteSpawn(1280002U, 128U));
    const auto saves = dbInterface.db.callsMatching(bahamut::map::kSaveCharacterAnimaSql);

    BAHAMUT_REQUIRE(outcome.result.Succeeded(), "an attuned teleport with enough anima should succeed");
    BAHAMUT_REQUIRE((outcome.session.has_value() && outcome.session->character.has_value() && outcome.session->character->anima == 6U), "same-region teleport should deduct four anima");
    BAHAMUT_REQUIRE((saves.size() == 1 && bahamut::tests::harness::CharacterInterfaceDatabase::ParamAt<std::uint8_t>(saves[0], 0) == 6U), "successful teleport should persist the deducted anima once");
    CHECK(ReturnRecastSends(outcome.result.clientSends).empty());
}

TEST_CASE("Login runtime aetheryte warp rejects insufficient anima", "[map][map-runtime-world-manager]")
{
    ScopedTeleportAnimaSetting  setting(true);
    bahamut::map::CharacterCore character = MakeCharacter(230U);
    character.anima                       = 3U;
    character.unlockedAetherytes          = { 1280002U };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));

    const AetheryteActionOutcome outcome = RunAetheryteAction(
        MakeAetheryteWarp(1280002U),
        { 230U, 128U },
        MakeAetheryteSpawn(1280002U, 128U));

    BAHAMUT_REQUIRE(!outcome.result.Succeeded(), "teleport should refuse insufficient anima");
    BAHAMUT_REQUIRE((outcome.session.has_value() && outcome.session->character.has_value() && outcome.session->character->anima == 3U && outcome.session->character->currentZoneId == 230U), "insufficient-anima refusal should preserve character state");
    BAHAMUT_REQUIRE(dbInterface.db.callsMatching(bahamut::map::kSaveCharacterAnimaSql).empty(), "insufficient-anima refusal should not persist anima");
}

TEST_CASE("Login runtime aetheryte warp bypasses anima when disabled", "[map][map-runtime-world-manager]")
{
    ScopedTeleportAnimaSetting  setting(false);
    bahamut::map::CharacterCore character = MakeCharacter(230U);
    character.anima                       = 0U;
    character.unlockedAetherytes          = { 1280002U };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));

    const AetheryteActionOutcome outcome = RunAetheryteAction(
        MakeAetheryteWarp(1280002U),
        { 230U, 128U },
        MakeAetheryteSpawn(1280002U, 128U));

    BAHAMUT_REQUIRE(outcome.result.Succeeded(), "disabled anima requirement should bypass insufficient anima");
    BAHAMUT_REQUIRE((outcome.session.has_value() && outcome.session->character.has_value() && outcome.session->character->anima == 0U), "disabled anima requirement should deduct nothing");
    BAHAMUT_REQUIRE(dbInterface.db.callsMatching(bahamut::map::kSaveCharacterAnimaSql).empty(), "disabled anima requirement should not persist a deduction");
}

namespace
{

std::uint32_t AnimaTestNowSeconds()
{
    return static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                          std::chrono::system_clock::now().time_since_epoch())
                                          .count());
}

} // namespace

TEST_CASE("Login runtime aetheryte warp recovers elapsed anima before debit", "[map][map-runtime-world-manager]")
{
    ScopedTeleportAnimaSetting  setting(true);
    const std::uint32_t         base      = AnimaTestNowSeconds() - bahamut::map::kCharacterAnimaRecoveryInterval - 100U;
    bahamut::map::CharacterCore character = MakeCharacter(230U);
    character.anima                       = 3U;
    character.animaRecoveryTime           = AnimaTestNowSeconds() - 60U;
    character.unlockedAetherytes          = { 1280002U };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));

    const AetheryteActionOutcome outcome = RunAetheryteAction(
        MakeAetheryteWarp(1280002U),
        { 230U, 128U },
        MakeAetheryteSpawn(1280002U, 128U),
        nullptr,
        false,
        [base](bahamut::map::MapSession& session)
        {
            session.character->animaRecoveryTime = base;
        });
    const auto saves = dbInterface.db.callsMatching(bahamut::map::kSaveCharacterAnimaSql);

    BAHAMUT_REQUIRE(outcome.result.Succeeded(), "a completed interval should fund the four anima teleport");
    BAHAMUT_REQUIRE((outcome.session.has_value() && outcome.session->character.has_value() && outcome.session->character->anima == 0U && outcome.session->character->animaRecoveryTime == base + bahamut::map::kCharacterAnimaRecoveryInterval), "live anima should be recovered then debited with the advanced boundary");
    BAHAMUT_REQUIRE((saves.size() == 1 && bahamut::tests::harness::CharacterInterfaceDatabase::ParamAt<std::uint8_t>(saves[0], 0) == 0U && bahamut::tests::harness::CharacterInterfaceDatabase::ParamAt<std::uint32_t>(saves[0], 1) == base + bahamut::map::kCharacterAnimaRecoveryInterval), "recover-then-debit should persist zero anima and the advanced boundary once");
}

TEST_CASE("Login runtime aetheryte warp refuses before interval completes", "[map][map-runtime-world-manager]")
{
    ScopedTeleportAnimaSetting  setting(true);
    const std::uint32_t         base      = AnimaTestNowSeconds() - bahamut::map::kCharacterAnimaRecoveryInterval + 600U;
    bahamut::map::CharacterCore character = MakeCharacter(230U);
    character.anima                       = 3U;
    character.animaRecoveryTime           = AnimaTestNowSeconds() - 60U;
    character.unlockedAetherytes          = { 1280002U };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));

    const AetheryteActionOutcome outcome = RunAetheryteAction(
        MakeAetheryteWarp(1280002U),
        { 230U, 128U },
        MakeAetheryteSpawn(1280002U, 128U),
        nullptr,
        false,
        [base](bahamut::map::MapSession& session)
        {
            session.character->animaRecoveryTime = base;
        });

    BAHAMUT_REQUIRE(!outcome.result.Succeeded(), "an incomplete interval should not fund the teleport");
    BAHAMUT_REQUIRE((outcome.session.has_value() && outcome.session->character.has_value() && outcome.session->character->anima == 3U && outcome.session->character->animaRecoveryTime == base), "an incomplete interval should leave anima and boundary unchanged");
    BAHAMUT_REQUIRE(dbInterface.db.callsMatching(bahamut::map::kSaveCharacterAnimaSql).empty(), "an incomplete interval should not persist anima");
}

TEST_CASE("Login runtime zero cost aetheryte warp recovers elapsed anima", "[map][map-runtime-world-manager]")
{
    ScopedTeleportAnimaSetting  setting(false);
    const std::uint32_t         base      = AnimaTestNowSeconds() - bahamut::map::kCharacterAnimaRecoveryInterval - 100U;
    bahamut::map::CharacterCore character = MakeCharacter(230U);
    character.anima                       = 3U;
    character.animaRecoveryTime           = AnimaTestNowSeconds() - 60U;
    character.unlockedAetherytes          = { 1280002U };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));

    const AetheryteActionOutcome outcome = RunAetheryteAction(
        MakeAetheryteWarp(1280002U),
        { 230U, 128U },
        MakeAetheryteSpawn(1280002U, 128U),
        nullptr,
        false,
        [base](bahamut::map::MapSession& session)
        {
            session.character->animaRecoveryTime = base;
        });
    const auto saves = dbInterface.db.callsMatching(bahamut::map::kSaveCharacterAnimaSql);

    BAHAMUT_REQUIRE(outcome.result.Succeeded(), "a zero-cost teleport should succeed");
    BAHAMUT_REQUIRE((outcome.session.has_value() && outcome.session->character.has_value() && outcome.session->character->anima == 4U && outcome.session->character->animaRecoveryTime == base + bahamut::map::kCharacterAnimaRecoveryInterval), "a zero-cost teleport should recover without charging");
    BAHAMUT_REQUIRE((saves.size() == 1 && bahamut::tests::harness::CharacterInterfaceDatabase::ParamAt<std::uint8_t>(saves[0], 0) == 4U && bahamut::tests::harness::CharacterInterfaceDatabase::ParamAt<std::uint32_t>(saves[0], 1) == base + bahamut::map::kCharacterAnimaRecoveryInterval), "a zero-cost teleport should persist the recovered anima once");
}

TEST_CASE("Login runtime zero cost aetheryte commit failure restores stored anima", "[map][map-runtime-world-manager]")
{
    ScopedTeleportAnimaSetting  setting(false);
    const std::uint32_t         base      = AnimaTestNowSeconds() - bahamut::map::kCharacterAnimaRecoveryInterval - 100U;
    bahamut::map::CharacterCore character = MakeCharacter(230U);
    character.anima                       = 3U;
    character.animaRecoveryTime           = AnimaTestNowSeconds() - 60U;
    character.unlockedAetherytes          = { 1280002U };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));

    const AetheryteActionOutcome outcome = RunAetheryteAction(
        MakeAetheryteWarp(1280002U),
        { 230U, 128U },
        MakeAetheryteSpawn(1280002U, 128U),
        &dbInterface.db,
        true,
        [base](bahamut::map::MapSession& session)
        {
            session.character->animaRecoveryTime = base;
        });

    BAHAMUT_REQUIRE(!outcome.result.Succeeded(), "transaction commit failure should fail the zero-cost teleport");
    BAHAMUT_REQUIRE(!dbInterface.db.callsMatching("ROLLBACK").empty(), "commit failure should roll back the recovered anima save");
    BAHAMUT_REQUIRE((outcome.session.has_value() && outcome.session->character.has_value() && outcome.session->character->anima == 3U && outcome.session->character->animaRecoveryTime == base), "the rolled-back recovery should leave memory on the stored anima so a retry saves it again");
}

TEST_CASE("Login runtime normal return starts recast", "[map][map-runtime-world-manager]")
{
    ScopedTeleportAnimaSetting  setting(true);
    bahamut::map::CharacterCore character = MakeCharacter(230U);
    character.parameters.hp               = 50U;
    character.parameters.hpMax            = 50U;
    character.homepoint                   = 1280002U;
    character.homepointInn                = 2U;
    character.unlockedAetherytes          = { 1280002U };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
    const std::uint32_t                                       before = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                                                                                      std::chrono::system_clock::now().time_since_epoch())
                                                                                                      .count());

    const AetheryteActionOutcome outcome = RunAetheryteAction(
        MakeAetheryteWarp(1280002U, true),
        { 230U, 128U },
        MakeAetheryteSpawn(1280002U, 128U));
    const std::uint32_t after    = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                                                  std::chrono::system_clock::now().time_since_epoch())
                                                                  .count());
    const auto          saves    = dbInterface.db.callsMatching(bahamut::map::kSaveCharacterReturnTimerSql);
    const std::uint32_t deadline = outcome.session.has_value() && outcome.session->character.has_value()
                                       ? outcome.session->character->timers.GetValue(bahamut::map::CharacterTimerSlot::ReturnTimer)
                                       : 0U;

    BAHAMUT_REQUIRE(outcome.result.Succeeded(), "normal Return should succeed");
    BAHAMUT_REQUIRE((deadline >= before + 900U && deadline <= after + 900U), "normal Return should start a 900-second deadline");
    BAHAMUT_REQUIRE((saves.size() == 1 && bahamut::tests::harness::CharacterInterfaceDatabase::ParamAt<std::uint32_t>(saves[0], 1) == deadline), "normal Return should persist its recast deadline");
    RequireFullReturnRecast(outcome.result, deadline);
}

TEST_CASE("Login runtime cross map return sends the recast with the request", "[map][map-runtime-world-manager]")
{
    bahamut::map::CharacterCore character = MakeCharacter(230U);
    character.parameters.hp               = 50U;
    character.parameters.hpMax            = 50U;
    character.homepoint                   = 1280002U;
    character.unlockedAetherytes          = { 1280002U };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));

    const AetheryteActionOutcome outcome = RunAetheryteAction(
        MakeAetheryteWarp(1280002U, true),
        { 230U },
        MakeAetheryteSpawn(1280002U, 128U));

    REQUIRE(outcome.result.Succeeded());
    CHECK(std::count_if(outcome.result.backendSends.begin(), outcome.result.backendSends.end(), [](const auto& message)
                        {
                            return std::holds_alternative<bahamut::ipc::WorldRequestZoneChange>(message);
                        }) == 1);
    REQUIRE(outcome.session.has_value());
    RequireFullReturnRecast(outcome.result, outcome.session->character->timers.GetValue(bahamut::map::CharacterTimerSlot::ReturnTimer));
}

TEST_CASE("Login runtime zone in resends a running return recast", "[map][map-runtime-world-manager]")
{
    const bool          inContent = GENERATE(false, true);
    const std::int64_t  offset    = GENERATE(std::int64_t{ 600 }, std::int64_t{ -1 }, std::int64_t{ 0 });
    const std::uint32_t now       = AnimaTestNowSeconds();
    // A zero offset stands for a character that never used Return.
    const std::uint32_t         deadline                                                             = offset == 0 ? 0U : static_cast<std::uint32_t>(now + offset);
    bahamut::map::CharacterCore character                                                            = MakeCharacter(230U);
    character.timers.values[static_cast<std::size_t>(bahamut::map::CharacterTimerSlot::ReturnTimer)] = deadline;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));

    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry({ 230U });
    FakeMapLuaRuntime              luaRuntime;
    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);
    const auto                     login = BuildLanguageCodePacket(0x100, 1);
    REQUIRE(login.has_value());
    const auto loginBytes = MakeStream({ *login });
    REQUIRE(loginBytes.has_value());
    REQUIRE(RunControlThenClientStream(runtime, runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }), *loginBytes).Succeeded());
    static_cast<void>(runtime.DrainPendingSessionSends(0x100));
    auto* session = runtime.Sessions().GetSession(0x100);
    REQUIRE(session != nullptr);
    if (inContent)
    {
        session->currentContentGroupId = 1U;
    }

    const auto complete = BuildZoneInCompletePacket(0x100, 1, 0);
    REQUIRE(complete.has_value());
    const auto completeBytes = MakeStream({ *complete });
    REQUIRE(completeBytes.has_value());
    // A repeated ZoneInComplete takes the early return and must still resend.
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        const auto result = runtime.ProcessClientPacketStream(*completeBytes);
        REQUIRE(result.Succeeded());
        auto       sends   = ReturnRecastSends(result.clientSends);
        const auto pending = ReturnRecastSends(runtime.DrainPendingSessionSends(0x100));
        sends.insert(sends.end(), pending.begin(), pending.end());
        if (offset <= 0)
        {
            CHECK(sends.empty());
            continue;
        }
        REQUIRE(sends.size() == 1);
        REQUIRE(sends[0].gameMessage.has_value());
        const std::uint32_t remaining = ReadUInt32At(sends[0].payload, 0x04);
        CHECK(remaining > 0U);
        CHECK(remaining <= 600U);
        CHECK(sends[0].gameMessage->timestamp + remaining == deadline);
    }
}

TEST_CASE("Login runtime zone in publishes the live status expiry", "[map][map-runtime-world-manager]")
{
    ScopedTeleportAnimaSetting  setting(false);
    bahamut::map::CharacterCore character = MakeCharacter(230U);
    character.unlockedAetherytes          = { 1280002U };
    character.statusEffects.clear();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));

    std::uint32_t                expiry  = 0U;
    const AetheryteActionOutcome outcome = RunAetheryteAction(
        MakeAetheryteWarp(1280002U),
        { 230U, 128U },
        MakeAetheryteSpawn(1280002U, 128U),
        nullptr,
        false,
        [&](bahamut::map::MapSession& session)
        {
            const bahamut::map::CharacterStatusEffect row{ 223129U, 600U, 0U, 0U, 0U, 0U };
            const auto                                effect = bahamut::map::StatusEffect::FromCharacterRow(
                row, (static_cast<std::uint64_t>(AnimaTestNowSeconds()) - 300U) * 1000U);
            session.character->statusEffects = { row };
            static_cast<void>(session.statusEffects.Add(effect));
            expiry = static_cast<std::uint32_t>(effect.ExpiresAt() / 1000U);
        });

    REQUIRE(outcome.result.Succeeded());
    REQUIRE(outcome.result.zoneInPlans.size() == 2);
    CHECK(LastStatusShownTime(outcome.result.zoneInClientSends, 0x100, 0).value_or(0U) == expiry);
}

TEST_CASE("Login runtime selected inn return uses stored inn", "[map][map-runtime-world-manager]")
{
    {
        bahamut::map::CharacterCore character = MakeCharacter(230U);
        character.parameters.hp               = 50U;
        character.parameters.hpMax            = 50U;
        character.homepoint                   = 1280002U;
        character.homepointInn                = 2U;
        bahamut::test::TestChar characterFixture =
            bahamut::test::TestChar::Create(std::move(character));

        const AetheryteActionOutcome outcome = RunAetheryteAction(
            MakeAetheryteWarp(1280002U, true, 0U, true),
            { 230U, 244U },
            std::nullopt);

        BAHAMUT_REQUIRE(outcome.result.Succeeded(), "selected Inn Return should succeed");
        BAHAMUT_REQUIRE((outcome.result.zoneInPlans.size() == 2 && outcome.result.zoneInPlans[1].zoneId == 244U && outcome.result.zoneInPlans[1].spawnType == 2U), "selected Inn Return should use the inn zone and spawn type");
        BAHAMUT_REQUIRE((outcome.session.has_value() && outcome.session->character.has_value() && outcome.session->character->currentZoneId == 244U && outcome.session->character->position.x == 160.048 && outcome.session->character->position.z == 154.263), "selected Inn Return should use the stored inn position");
        RequireFullReturnRecast(outcome.result, outcome.session->character->timers.GetValue(bahamut::map::CharacterTimerSlot::ReturnTimer));
    }
    {
        bahamut::map::CharacterCore character = MakeCharacter(230U);
        character.parameters.hp               = 50U;
        character.parameters.hpMax            = 50U;
        character.homepoint                   = 1280002U;
        character.homepointInn                = 0U;
        bahamut::test::TestChar characterFixture =
            bahamut::test::TestChar::Create(std::move(character));

        const AetheryteActionOutcome outcome = RunAetheryteAction(
            MakeAetheryteWarp(1280002U, true, 0U, true),
            { 230U, 244U },
            std::nullopt);

        BAHAMUT_REQUIRE(!outcome.result.Succeeded(), "selected Inn Return should reject an unset inn");
        BAHAMUT_REQUIRE((outcome.session.has_value() && outcome.session->character.has_value() && outcome.session->character->currentZoneId == 230U), "rejected Inn Return should preserve the current zone");
    }
}

TEST_CASE("Login runtime active return recast rejects inn return", "[map][map-runtime-world-manager]")
{
    const std::uint32_t activeDeadline = static_cast<std::uint32_t>(
                                             std::chrono::duration_cast<std::chrono::seconds>(
                                                 std::chrono::system_clock::now().time_since_epoch())
                                                 .count()) +
                                         900U;

    {
        bahamut::map::CharacterCore character = MakeCharacter(230U);
        character.parameters.hp               = 50U;
        character.parameters.hpMax            = 50U;
        character.homepoint                   = 1280002U;
        character.unlockedAetherytes          = { 1280002U };
        character.timers.values[static_cast<std::size_t>(bahamut::map::CharacterTimerSlot::ReturnTimer)] =
            activeDeadline;
        bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
        const AetheryteActionOutcome                              outcome = RunAetheryteAction(
            MakeAetheryteWarp(1280002U, true),
            { 230U, 128U },
            MakeAetheryteSpawn(1280002U, 128U));
        BAHAMUT_REQUIRE(!outcome.result.Succeeded(), "active Return recast should reject normal Return");
        BAHAMUT_REQUIRE(dbInterface.db.callsMatching(bahamut::map::kSaveCharacterReturnTimerSql).empty(), "recast-refused normal Return should not persist a new deadline");
        CHECK(ReturnRecastSends(outcome.result.clientSends).empty());
    }
    {
        bahamut::map::CharacterCore character = MakeCharacter(230U);
        character.parameters.hp               = 50U;
        character.parameters.hpMax            = 50U;
        character.homepointInn                = 1U;
        character.timers.values[static_cast<std::size_t>(bahamut::map::CharacterTimerSlot::ReturnTimer)] =
            activeDeadline;
        bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
        const AetheryteActionOutcome                              outcome = RunAetheryteAction(
            MakeAetheryteWarp(0U, true, 0U, true),
            { 230U, 244U },
            std::nullopt);
        BAHAMUT_REQUIRE(!outcome.result.Succeeded(), "active Return recast should reject inn Return");
        BAHAMUT_REQUIRE((outcome.session.has_value() && outcome.session->character.has_value() && outcome.session->character->currentZoneId == 230U), "recast-refused inn Return should preserve the current zone");
        BAHAMUT_REQUIRE(dbInterface.db.callsMatching(bahamut::map::kSaveCharacterReturnTimerSql).empty(), "recast-refused inn Return should not persist a new deadline");
        CHECK(ReturnRecastSends(outcome.result.clientSends).empty());
    }
}

TEST_CASE("Login runtime KO return defers revive without starting recast", "[map][map-runtime-world-manager]")
{
    bahamut::map::CharacterCore character                                                            = MakeCharacter(230U);
    character.parameters.hp                                                                          = 0U;
    character.actorState                                                                             = 5U;
    character.homepoint                                                                              = 1280002U;
    character.unlockedAetherytes                                                                     = { 1280002U };
    character.timers.values[static_cast<std::size_t>(bahamut::map::CharacterTimerSlot::ReturnTimer)] = 77U;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));

    const AetheryteActionOutcome outcome = RunAetheryteAction(
        MakeAetheryteWarp(1280002U, true),
        { 230U, 128U },
        MakeAetheryteSpawn(1280002U, 128U));

    BAHAMUT_REQUIRE(outcome.result.Succeeded(), "KO Return should transfer to the homepoint");
    BAHAMUT_REQUIRE((outcome.session.has_value() && outcome.session->character.has_value() && outcome.session->character->parameters.hp == 0U && outcome.session->returnRevivePending && outcome.session->returnReviveAtMs == 0U), "KO Return should arrive dead with the revive pending");
    BAHAMUT_REQUIRE((outcome.session.has_value() && outcome.session->character->timers.GetValue(bahamut::map::CharacterTimerSlot::ReturnTimer) == 77U), "KO Return should not start a recast");
    BAHAMUT_REQUIRE(dbInterface.db.callsMatching(bahamut::map::kSaveCharacterReturnTimerSql).empty(), "KO Return should not persist a recast");
    CHECK(ReturnRecastSends(outcome.result.clientSends).empty());
}

TEST_CASE("Login runtime aetheryte save failure restores state", "[map][map-runtime-world-manager]")
{
    ScopedTeleportAnimaSetting setting(true);

    {
        bahamut::map::CharacterCore character = MakeCharacter(230U);
        character.anima                       = 10U;
        character.unlockedAetherytes          = { 1280002U };
        bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
        dbInterface.db.onFailure(std::string(bahamut::map::kSaveCharacterAnimaSql), 1205U);

        const AetheryteActionOutcome outcome = RunAetheryteAction(
            MakeAetheryteWarp(1280002U),
            { 230U, 128U },
            MakeAetheryteSpawn(1280002U, 128U),
            &dbInterface.db);

        BAHAMUT_REQUIRE(!outcome.result.Succeeded(), "anima save failure should fail the teleport");
        BAHAMUT_REQUIRE((outcome.session.has_value() && outcome.session->character.has_value() && outcome.session->character->anima == 10U && outcome.session->character->currentZoneId == 230U), "anima save failure should restore session anima and zone");
        BAHAMUT_REQUIRE(outcome.result.zoneInPlans.size() == 1, "anima save failure should remove the attempted transfer plan");
        BAHAMUT_REQUIRE((outcome.postActionFlush.Succeeded() && outcome.postActionPositionSaveCount == 0), "anima rollback should not retain a rejected dirty position");
    }
    {
        bahamut::map::CharacterCore character                                                            = MakeCharacter(230U);
        character.parameters.hp                                                                          = 50U;
        character.parameters.hpMax                                                                       = 50U;
        character.homepoint                                                                              = 1280002U;
        character.unlockedAetherytes                                                                     = { 1280002U };
        character.timers.values[static_cast<std::size_t>(bahamut::map::CharacterTimerSlot::ReturnTimer)] = 42U;
        bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
        dbInterface.db.onFailure(std::string(bahamut::map::kSaveCharacterReturnTimerSql), 1205U);

        const AetheryteActionOutcome outcome = RunAetheryteAction(
            MakeAetheryteWarp(1280002U, true),
            { 230U, 128U },
            MakeAetheryteSpawn(1280002U, 128U),
            &dbInterface.db);

        BAHAMUT_REQUIRE(!outcome.result.Succeeded(), "Return timer save failure should fail Return");
        BAHAMUT_REQUIRE((outcome.session.has_value() && outcome.session->character.has_value() && outcome.session->character->timers.GetValue(bahamut::map::CharacterTimerSlot::ReturnTimer) == 42U && outcome.session->character->currentZoneId == 230U), "Return timer save failure should restore the timer and zone");
        CHECK(ReturnRecastSends(outcome.result.clientSends).empty());
        BAHAMUT_REQUIRE((outcome.postActionFlush.Succeeded() && outcome.postActionPositionSaveCount == 0), "Return rollback should not retain a rejected dirty position");
    }
}

TEST_CASE("Login runtime aetheryte transfer failure restores state", "[map][map-runtime-world-manager]")
{
    ScopedTeleportAnimaSetting  setting(true);
    bahamut::map::CharacterCore character = MakeCharacter(230U);
    character.anima                       = 10U;
    character.unlockedAetherytes          = { 1280002U };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
    dbInterface.db.onUpdateOnce(std::string(bahamut::map::kSavePlayerPositionSql), 1U);
    dbInterface.db.onFailureOnce(std::string(bahamut::map::kSavePlayerPositionSql), 1205U);

    const AetheryteActionOutcome outcome = RunAetheryteAction(
        MakeAetheryteWarp(1280002U),
        { 230U, 128U },
        MakeAetheryteSpawn(1280002U, 128U),
        &dbInterface.db);

    BAHAMUT_REQUIRE(!outcome.result.Succeeded(), "transfer persistence failure should fail the teleport");
    BAHAMUT_REQUIRE((outcome.session.has_value() && outcome.session->character.has_value() && outcome.session->character->anima == 10U && outcome.session->character->currentZoneId == 230U), "transfer failure should restore session anima and zone");
    BAHAMUT_REQUIRE(outcome.result.zoneInPlans.size() == 1, "transfer failure should remove the attempted transfer plan");
    BAHAMUT_REQUIRE((outcome.postActionFlush.Succeeded() && outcome.postActionPositionSaveCount == 0), "transfer rollback should discard its rejected dirty position");
}

TEST_CASE("Login runtime aetheryte commit failure restores state", "[map][map-runtime-world-manager]")
{
    ScopedTeleportAnimaSetting  setting(true);
    bahamut::map::CharacterCore character = MakeCharacter(230U);
    character.anima                       = 10U;
    character.unlockedAetherytes          = { 1280002U };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));

    const AetheryteActionOutcome outcome = RunAetheryteAction(
        MakeAetheryteWarp(1280002U),
        { 230U, 128U },
        MakeAetheryteSpawn(1280002U, 128U),
        &dbInterface.db,
        true);

    BAHAMUT_REQUIRE(!outcome.result.Succeeded(), "transaction commit failure should fail the teleport");
    BAHAMUT_REQUIRE((outcome.session.has_value() && outcome.session->character.has_value() && outcome.session->character->anima == 10U && outcome.session->character->currentZoneId == 230U), "commit failure should restore session anima and zone");
    BAHAMUT_REQUIRE(outcome.result.zoneInPlans.size() == 1, "commit failure should remove the attempted transfer plan");
    BAHAMUT_REQUIRE(!dbInterface.db.callsMatching("ROLLBACK").empty(), "commit failure should roll back the database transaction");
    BAHAMUT_REQUIRE((outcome.postActionFlush.Succeeded() && outcome.postActionPositionSaveCount == 0), "commit rollback should not retain a rejected dirty position");
}

TEST_CASE("Login runtime routes Lua world manager private area zone change action", "[map][map-runtime-world-manager]")
{
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry({ 23001, 24002 });
    FakeMapLuaRuntime                                         luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction zoneChange;
    zoneChange.kind                       = bahamut::map::MapLuaRuntimeActionKind::WorldManagerDoZoneChange;
    zoneChange.actorId                    = 0x100;
    zoneChange.destinationZoneId          = 24002;
    zoneChange.destinationPrivateArea     = "PrivateAreaMasterPast";
    zoneChange.destinationPrivateAreaType = 3;
    zoneChange.spawnType                  = 15;
    zoneChange.destinationPosition        = bahamut::map::CharacterPosition{ -22.810, 196.000, 87.820, 2.980 };

    luaRuntime.runtimeActions = { zoneChange };

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "login Lua private WorldManager zone-change setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua private WorldManager zone-change stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(result.Succeeded(), "login Lua private WorldManager zone-change stream should process");
    BAHAMUT_REQUIRE(result.zoneInPlans.size() == 2, "login Lua private WorldManager zone-change should add a transfer plan");

    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE(result.backendSends.empty(), "login Lua private WorldManager zone-change should stay on map");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].kind == bahamut::map::ZoneInKind::Transfer, "login Lua private WorldManager zone-change should plan transfer zone-in");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].areaKind == bahamut::map::ZoneAreaKind::PrivateArea, "login Lua private WorldManager zone-change should plan private area");
    BAHAMUT_REQUIRE((result.zoneInPlans[1].privateArea.has_value() && *result.zoneInPlans[1].privateArea == "PrivateAreaMasterPast"), "login Lua private WorldManager zone-change should preserve private area name");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].privateAreaType == 3, "login Lua private WorldManager zone-change should preserve private area type");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].spawnType == 15, "login Lua private WorldManager zone-change should preserve private spawn type");
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "login Lua private WorldManager zone-change should keep loaded character");
    BAHAMUT_REQUIRE((session != nullptr && session->character->currentZoneId == 24002), "login Lua private WorldManager zone-change should promote current zone");
    BAHAMUT_REQUIRE((session != nullptr && session->character->currentPrivateArea.has_value() && *session->character->currentPrivateArea == "PrivateAreaMasterPast"), "login Lua private WorldManager zone-change should retain private area");
    BAHAMUT_REQUIRE((session != nullptr && session->character->currentPrivateAreaType == 3), "login Lua private WorldManager zone-change should retain private area type");
    BAHAMUT_REQUIRE(SavedPositionCalls(characterInterface.db).size() == 2, "login Lua private WorldManager zone-change should save login and transfer positions");
    BAHAMUT_REQUIRE((SavedPositionCalls(characterInterface.db)[1].currentPrivateArea.has_value() && *SavedPositionCalls(characterInterface.db)[1].currentPrivateArea == "PrivateAreaMasterPast"), "login Lua private WorldManager zone-change save should persist private area");
    BAHAMUT_REQUIRE(SavedPositionCalls(characterInterface.db)[1].currentPrivateAreaType == 3, "login Lua private WorldManager zone-change save should persist private area type");
    BAHAMUT_REQUIRE(SavedPositionCalls(characterInterface.db)[1].positionX == -22.810, "login Lua private WorldManager zone-change save should persist position");
}

TEST_CASE("Login runtime routes Lua world manager public area warp action", "[map][map-runtime-world-manager]")
{
    bahamut::map::CharacterCore character = MakeCharacter();
    character.position                    = bahamut::map::CharacterPosition{ 9.000, 8.000, 7.000, 1.500 };
    character.currentPrivateArea          = "PrivateAreaMasterPast";
    character.currentPrivateAreaType      = 3;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(std::move(character));
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry({ 23001 });
    FakeMapLuaRuntime                                         luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction publicWarp;
    publicWarp.kind           = bahamut::map::MapLuaRuntimeActionKind::WorldManagerWarpToPublicArea;
    publicWarp.actorId        = 0x100;
    publicWarp.spawnType      = 15;
    luaRuntime.runtimeActions = { publicWarp };

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    BAHAMUT_REQUIRE(login.has_value(), "login Lua public warp setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua public warp stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(result.Succeeded(), "login Lua public warp should process");
    BAHAMUT_REQUIRE(result.zoneInPlans.size() == 2, "login Lua public warp should add a transfer plan");

    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE(result.backendSends.empty(), "login Lua public warp should stay on map");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].kind == bahamut::map::ZoneInKind::Transfer, "login Lua public warp should plan transfer zone-in");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].areaKind == bahamut::map::ZoneAreaKind::PublicZone, "login Lua public warp should plan the public area");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].zoneId == 23001, "login Lua public warp should preserve the parent zone");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].spawnType == 15, "login Lua public warp should match private warp spawn shape");
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "login Lua public warp should keep the character");
    BAHAMUT_REQUIRE((session != nullptr && !session->character->currentPrivateArea.has_value()), "login Lua public warp should clear private area");
    BAHAMUT_REQUIRE((session != nullptr && session->character->currentPrivateAreaType == 0), "login Lua public warp should clear private area type");
    BAHAMUT_REQUIRE((session != nullptr && session->character->position.x == 9.0), "login Lua bare public warp should retain current position");
    BAHAMUT_REQUIRE(SavedPositionCalls(characterInterface.db).size() == 2, "login Lua public warp should persist login and transfer positions");
    BAHAMUT_REQUIRE(!SavedPositionCalls(characterInterface.db)[1].currentPrivateArea.has_value(), "login Lua public warp save should clear private area");
}

TEST_CASE("Login runtime routes Lua world manager private area warp fallback action", "[map][map-runtime-world-manager]")
{
    bahamut::map::CharacterCore character = MakeCharacter();
    character.position                    = bahamut::map::CharacterPosition{ 9.000, 8.000, 7.000, 1.500 };
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(std::move(character));
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry({ 23001 });
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction privateWarp;
    privateWarp.kind                       = bahamut::map::MapLuaRuntimeActionKind::WorldManagerWarpToPrivateArea;
    privateWarp.actorId                    = 0x100;
    privateWarp.destinationPrivateArea     = "PrivateAreaMasterPast";
    privateWarp.destinationPrivateAreaType = 3;
    privateWarp.spawnType                  = 15;
    luaRuntime.runtimeActions              = { privateWarp };

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    BAHAMUT_REQUIRE(login.has_value(), "login Lua bare private warp setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua bare private warp stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(result.Succeeded(), "login Lua bare private warp should process");
    BAHAMUT_REQUIRE(result.zoneInPlans.size() == 2, "login Lua bare private warp should add a transfer plan");

    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE(result.backendSends.empty(), "login Lua bare private warp should stay on map");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].kind == bahamut::map::ZoneInKind::Transfer, "login Lua bare private warp should plan transfer zone-in");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].areaKind == bahamut::map::ZoneAreaKind::PrivateArea, "login Lua bare private warp should plan private area");
    BAHAMUT_REQUIRE((result.zoneInPlans[1].privateArea.has_value() && *result.zoneInPlans[1].privateArea == "PrivateAreaMasterPast"), "login Lua bare private warp should preserve private area name");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].privateAreaType == 3, "login Lua bare private warp should preserve private area type");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].spawnType == 15, "login Lua bare private warp should preserve spawn type");
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "login Lua bare private warp should keep the character");
    BAHAMUT_REQUIRE((session != nullptr && session->character->currentPrivateArea.has_value() && *session->character->currentPrivateArea == "PrivateAreaMasterPast"), "login Lua bare private warp should retain private area");
    BAHAMUT_REQUIRE((session != nullptr && session->character->currentPrivateAreaType == 3), "login Lua bare private warp should retain private area type");
    BAHAMUT_REQUIRE((session != nullptr && session->character->position.x == 9.0), "login Lua bare private warp should retain current position");
}

TEST_CASE("Login runtime routes Lua world manager move player to actor", "[map][map-runtime-world-manager]")
{
    bahamut::map::CharacterCore caller = MakeCharacter(23001);
    caller.name                        = "Caller";
    caller.position                    = { 1.000, 2.000, 3.000, 0.500 };

    bahamut::map::CharacterCore target = MakeCharacter(23001);
    target.id                          = 0x200;
    target.name                        = "Target";
    target.position                    = { 10.000, 20.000, 30.000, 1.000 };

    bahamut::map::CharacterCore destination = MakeCharacter(23001);
    destination.id                          = 0x300;
    destination.name                        = "Destination";
    destination.position                    = { 40.000, 50.000, 60.000, 1.500 };

    bahamut::map::CharacterCore missingTargetCaller = MakeCharacter(23001);
    missingTargetCaller.id                          = 0x400;
    missingTargetCaller.name                        = "Second Caller";
    missingTargetCaller.position                    = { 70.000, 80.000, 90.000, 2.000 };

    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(bahamut::test::TestChar::Create(std::move(caller)));
    characterFixtures.push_back(bahamut::test::TestChar::Create(std::move(target)));
    characterFixtures.push_back(bahamut::test::TestChar::Create(std::move(destination)));
    characterFixtures.push_back(bahamut::test::TestChar::Create(std::move(missingTargetCaller)));

    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry({ 23001 });
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;
    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    const auto login = [&runtime](std::uint32_t sessionId)
    {
        const auto packet = BuildLanguageCodePacket(sessionId, 1);
        if (!packet.has_value())
        {
            return bahamut::map::MapRuntimeResult{};
        }
        const auto bytes = MakeStream({ *packet });
        if (!bytes.has_value())
        {
            return bahamut::map::MapRuntimeResult{};
        }
        return RunControlThenClientStream(
            runtime,
            runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ sessionId, true }),
            *bytes);
    };

    luaRuntime.runtimeActions.clear();
    BAHAMUT_REQUIRE(login(0x200).Succeeded(), "target setup login should succeed");
    BAHAMUT_REQUIRE(login(0x300).Succeeded(), "destination setup login should succeed");

    bahamut::map::MapLuaRuntimeAction move;
    move.kind                 = bahamut::map::MapLuaRuntimeActionKind::WorldManagerMovePlayerToActor;
    move.actorId              = 0x200;
    move.targetActorId        = 0x300;
    luaRuntime.runtimeActions = { move };

    const bahamut::map::MapRuntimeResult callerResult               = login(0x100);
    const bahamut::map::MapSession*      movedTarget                = runtime.Sessions().GetSession(0x200);
    const bahamut::map::MapSession*      callerSession              = runtime.Sessions().GetSession(0x100);
    const bool                           targetPacketLeakedToCaller = std::any_of(
        callerResult.clientSends.begin(),
        callerResult.clientSends.end(),
        [](const bahamut::protocol::SubPacket& packet)
        {
            return packet.header.targetId == 0x200;
        });
    BAHAMUT_REQUIRE(callerResult.Succeeded(), "target move action should succeed");
    BAHAMUT_REQUIRE(!targetPacketLeakedToCaller, "target move packets should not remain in caller sends");
    BAHAMUT_REQUIRE((movedTarget != nullptr && movedTarget->character.has_value() && movedTarget->character->position.x == 40.0 && movedTarget->character->position.y == 50.0 && movedTarget->character->position.z == 60.0), "target move should copy destination position");
    BAHAMUT_REQUIRE((callerSession != nullptr && callerSession->character.has_value() && callerSession->character->position.x == 1.0), "target move should not move the GM caller");

    const bahamut::map::MapRuntimeResult targetSends =
        runtime.ProcessDrainPendingSends(0x200);
    const bool hasTargetPositionPacket = std::any_of(
        targetSends.clientSends.begin(),
        targetSends.clientSends.end(),
        [](const bahamut::protocol::SubPacket& packet)
        {
            return packet.header.targetId == 0x200 &&
                   HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorPosition);
        });
    BAHAMUT_REQUIRE(hasTargetPositionPacket, "target move should queue SetActorPosition for the target session");

    move.actorId                                       = 0xDEAD;
    luaRuntime.runtimeActions                          = { move };
    const bahamut::map::MapRuntimeResult missingResult = login(0x400);
    const bahamut::map::MapSession*      secondCaller  = runtime.Sessions().GetSession(0x400);
    BAHAMUT_REQUIRE((!missingResult.Succeeded() && missingResult.error == bahamut::map::MapRuntimeError::LuaRuntimeFailed), "missing target move should fail");
    BAHAMUT_REQUIRE((secondCaller != nullptr && secondCaller->character.has_value() && secondCaller->character->position.x == 70.0 && secondCaller->character->currentZoneId == 23001), "missing target move should not fall back to the GM caller");
    BAHAMUT_REQUIRE(!runtime.HasPendingSessionSends(0x400), "missing target move should not queue caller packets");
}

TEST_CASE("Login runtime world manager release player miss echoes instead of aborting", "[map][map-runtime-world-manager]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry({ 23001 });
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction release;
    release.kind    = bahamut::map::MapLuaRuntimeActionKind::WorldManagerReleasePlayer;
    release.actorId = 0xDEAD;

    bahamut::map::MapLuaRuntimeAction secondRelease;
    secondRelease.kind    = bahamut::map::MapLuaRuntimeActionKind::WorldManagerReleasePlayer;
    secondRelease.actorId = 0xBEEF;

    luaRuntime.runtimeActions = { release, secondRelease };

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    BAHAMUT_REQUIRE(login.has_value(), "login Lua release-player-miss setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua release-player-miss stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    BAHAMUT_REQUIRE(result.Succeeded(), "login Lua release-player-miss should not hard-fail the action stream");

    std::optional<std::size_t> firstEchoIndex = FindOpcodeIndex(
        result.clientSends, bahamut::protocol::MapServerOpcode::SendMessage);
    BAHAMUT_REQUIRE(firstEchoIndex.has_value(), "login Lua release-player-miss should echo a SendMessage to the caller");

    std::optional<std::size_t> secondEchoIndex = FindOpcodeIndex(
        result.clientSends,
        bahamut::protocol::MapServerOpcode::SendMessage,
        *firstEchoIndex + 1);

    BAHAMUT_REQUIRE(PayloadMatchesString(result.clientSends[*firstEchoIndex], bahamut::protocol::map::kSendMessageTextOffset, "unable to find player"), "login Lua release-player-miss should echo unable to find player");
    BAHAMUT_REQUIRE(secondEchoIndex.has_value(), "login Lua release-player-miss should still run the second queued action");
    BAHAMUT_REQUIRE(PayloadMatchesString(result.clientSends[*secondEchoIndex], bahamut::protocol::map::kSendMessageTextOffset, "unable to find player"), "login Lua release-player-miss should echo unable to find player for the second miss too");
}

TEST_CASE("Login runtime routes Lua world manager local zone change entrance action", "[map][map-runtime-world-manager]")
{
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry({ 23001, 24002 });
    FakeMapLuaRuntime                                         luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction zoneChange;
    zoneChange.kind           = bahamut::map::MapLuaRuntimeActionKind::WorldManagerDoZoneChange;
    zoneChange.actorId        = 0x100;
    zoneChange.zoneEntranceId = 8;

    luaRuntime.runtimeActions = { zoneChange };

    bahamut::map::ZoneEntranceRegistry zoneEntranceRegistry =
        MakeZoneEntranceRegistry({ MakeZoneEntrance(
            8,
            24002,
            bahamut::map::CharacterPosition{ -838.100, 6.000, 231.940, 1.100 },
            15,
            std::string("PrivateAreaMasterPast")) });
    bahamut::map::SeededMapRuntime runtime(
        zoneRegistry,
        luaRuntime,
        zoneEntranceRegistry);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "login Lua local WorldManager entrance setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua local WorldManager entrance stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(result.Succeeded(), "login Lua local WorldManager entrance stream should process");
    BAHAMUT_REQUIRE(result.zoneInPlans.size() == 2, "login Lua local WorldManager entrance should add a transfer plan");

    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE(result.backendSends.empty(), "login Lua local WorldManager entrance should stay on map");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].kind == bahamut::map::ZoneInKind::Transfer, "login Lua local WorldManager entrance should plan transfer zone-in");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].zoneId == 24002, "login Lua local WorldManager entrance should plan destination zone");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].areaKind == bahamut::map::ZoneAreaKind::PrivateArea, "login Lua local WorldManager entrance should plan private area");
    BAHAMUT_REQUIRE((result.zoneInPlans[1].privateArea.has_value() && *result.zoneInPlans[1].privateArea == "PrivateAreaMasterPast"), "login Lua local WorldManager entrance should preserve private area");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].privateAreaType == 1, "login Lua local WorldManager entrance should use private area type");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].spawnType == 15, "login Lua local WorldManager entrance should preserve spawn type");
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "login Lua local WorldManager entrance should keep loaded character");
    BAHAMUT_REQUIRE((session != nullptr && session->character->currentZoneId == 24002), "login Lua local WorldManager entrance should promote current zone");
    BAHAMUT_REQUIRE((session != nullptr && session->character->currentPrivateArea.has_value() && *session->character->currentPrivateArea == "PrivateAreaMasterPast"), "login Lua local WorldManager entrance should retain private area");
    BAHAMUT_REQUIRE((session != nullptr && session->character->currentPrivateAreaType == 1), "login Lua local WorldManager entrance should retain private area type");
    BAHAMUT_REQUIRE(SavedPositionCalls(characterInterface.db).size() == 2, "login Lua local WorldManager entrance should save login and transfer positions");
    BAHAMUT_REQUIRE(SavedPositionCalls(characterInterface.db)[1].positionX == -838.100, "login Lua local WorldManager entrance save should persist x");
    BAHAMUT_REQUIRE(SavedPositionCalls(characterInterface.db)[1].rotation == 1.1, "login Lua local WorldManager entrance save should persist rotation");
}

TEST_CASE("Login runtime skips missing Lua world manager zone entrance", "[map][map-runtime-world-manager]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry({ 23001, 24002 });
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction zoneChange;
    zoneChange.kind           = bahamut::map::MapLuaRuntimeActionKind::WorldManagerDoZoneChange;
    zoneChange.actorId        = 0x100;
    zoneChange.zoneEntranceId = 999;

    luaRuntime.runtimeActions = { zoneChange };

    bahamut::map::ZoneEntranceRegistry zoneEntranceRegistry =
        MakeZoneEntranceRegistry({});
    bahamut::map::SeededMapRuntime runtime(
        zoneRegistry,
        luaRuntime,
        zoneEntranceRegistry);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "login Lua missing WorldManager entrance setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua missing WorldManager entrance stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "login Lua missing WorldManager entrance should process as no-op");
    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE(result.backendSends.empty(), "login Lua missing WorldManager entrance should not send backend packets");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "login Lua missing WorldManager entrance should not send client packets");
    BAHAMUT_REQUIRE(result.zoneInPlans.size() == 1, "login Lua missing WorldManager entrance should keep only login zone-in");
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "login Lua missing WorldManager entrance should keep loaded character");
    BAHAMUT_REQUIRE((session != nullptr && session->character->currentZoneId == 23001), "login Lua missing WorldManager entrance should keep current zone");
}

TEST_CASE("Login runtime rejects Lua world manager zone change invalid private area type", "[map][map-runtime-world-manager]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry({ 23001, 24002 });
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction zoneChange;
    zoneChange.kind                       = bahamut::map::MapLuaRuntimeActionKind::WorldManagerDoZoneChange;
    zoneChange.actorId                    = 0x100;
    zoneChange.destinationZoneId          = 24002;
    zoneChange.destinationPrivateArea     = "PrivateAreaMasterPast";
    zoneChange.destinationPrivateAreaType = -1;
    zoneChange.spawnType                  = 15;
    zoneChange.destinationPosition        = bahamut::map::CharacterPosition{ 1.000, 2.000, 3.000, 4.000 };

    luaRuntime.runtimeActions = { zoneChange };

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "login Lua invalid WorldManager zone-change setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua invalid WorldManager zone-change stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);

    BAHAMUT_REQUIRE(!result.Succeeded(), "login Lua invalid WorldManager zone-change should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapRuntimeError::LuaRuntimeFailed, "login Lua invalid WorldManager zone-change should report Lua runtime failure");
    BAHAMUT_REQUIRE(result.luaRuntimeStatus.error == bahamut::map::MapLuaRuntimeError::ActionFailed, "login Lua invalid WorldManager zone-change should report action failure");
    BAHAMUT_REQUIRE(result.luaRuntimeStatus.message.rfind("failed to apply Lua runtime action WorldManagerDoZoneChange", 0) == 0, "login Lua invalid WorldManager zone-change should name failed action");
    BAHAMUT_REQUIRE(result.zoneInPlans.size() == 1, "login Lua invalid WorldManager zone-change should keep only login zone-in");
    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE(result.backendSends.empty(), "login Lua invalid WorldManager zone-change should not send backend packets");
}

static void TestLoginRuntimeRejectsFinishedLuaWorldManagerContentZoneChangeAction()
{
    const bahamut::map::CharacterCore                         original = MakeCharacter();
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(original);
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime                                         luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction createContentArea;
    createContentArea.kind          = bahamut::map::MapLuaRuntimeActionKind::ZoneCreateContentArea;
    createContentArea.actorId       = bahamut::map::MakeDirectorActorId(23001, 0);
    createContentArea.memberActorId = 0x100;
    createContentArea.contentAreaClassPath =
        "/Area/PrivateArea/Content/PrivateAreaMasterSimpleContent";
    createContentArea.contentAreaContentScript = "man0l01";
    createContentArea.contentAreaName          = "SimpleContent30002";
    createContentArea.directorPath             = "Quest/QuestDirectorMan0l001";

    bahamut::map::MapLuaRuntimeAction finish;
    finish.kind          = bahamut::map::MapLuaRuntimeActionKind::ContentAreaContentFinished;
    finish.contentAreaId = 0;

    bahamut::map::MapLuaRuntimeAction transfer;
    transfer.kind                = bahamut::map::MapLuaRuntimeActionKind::WorldManagerDoZoneChangeContent;
    transfer.actorId             = 0x100;
    transfer.contentAreaId       = 0;
    transfer.hasContentAreaId    = true;
    transfer.spawnType           = 16;
    transfer.destinationPosition = bahamut::map::CharacterPosition{ -5.000, 16.350, 6.000, 0.500 };
    luaRuntime.runtimeActions    = { createContentArea, finish, transfer };
    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);
    const auto                     login = BuildLanguageCodePacket(0x100, 1);
    BAHAMUT_REQUIRE(login.has_value(), "finished destination login packet should build");
    const auto bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "finished destination login stream should build");
    auto result = RunControlThenClientStream(
        runtime, runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }), *bytes);
    const auto* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "finished destination refusal should retain the loaded character");
    const auto& character = *session->character;
    const auto  flush     = runtime.Movement().FlushDirtyPositions();
    BAHAMUT_REQUIRE((!result.Succeeded() && result.error == bahamut::map::MapRuntimeError::LuaRuntimeFailed && result.luaRuntimeStatus.error == bahamut::map::MapLuaRuntimeError::ActionFailed), "finished destination should reject the typed content transfer");
    BAHAMUT_REQUIRE(result.luaRuntimeStatus.message.rfind("failed to apply Lua runtime action WorldManagerDoZoneChangeContent", 0) == 0, "finished destination refusal should name the transfer action");
    BAHAMUT_REQUIRE((session->contentAreas.size() == 1 && session->contentAreas[0].isFinished), "finished destination fixture should retain its completed area");
    BAHAMUT_REQUIRE((result.zoneInPlans.size() == 1 && result.zoneInPlans[0].kind == bahamut::map::ZoneInKind::Login), "finished destination refusal should keep only the original login plan");
    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE(result.backendSends.empty(), "finished destination refusal should keep the player on map");
    BAHAMUT_REQUIRE((session->zoneId == original.currentZoneId && character.currentZoneId == original.currentZoneId && character.currentPrivateArea == original.currentPrivateArea && character.currentPrivateAreaType == original.currentPrivateAreaType && character.currentContentInstanceId == 0), "finished destination refusal should retain the public character location");
    BAHAMUT_REQUIRE((character.position.x == original.position.x && character.position.y == original.position.y && character.position.z == original.position.z && character.position.rotation == original.position.rotation), "finished destination refusal should preserve the original position");
    BAHAMUT_REQUIRE(runtime.Players().ZonePlayerCount(original.currentZoneId) == 1, "finished destination refusal should retain the public player index");
    BAHAMUT_REQUIRE((flush.Succeeded() && SavedPositionCalls(characterInterface.db).size() == 1), "finished destination refusal should leave only the original login position save");
}

static void TestLoginRuntimeRejectsMissingLuaWorldManagerContentZoneChangeScenario()
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    bahamut::map::MapLuaRuntimeAction contentZoneChange;
    contentZoneChange.kind                = bahamut::map::MapLuaRuntimeActionKind::WorldManagerDoZoneChangeContent;
    contentZoneChange.actorId             = 0x100;
    contentZoneChange.spawnType           = 16;
    contentZoneChange.destinationPosition = bahamut::map::CharacterPosition{ 1.000, 2.000, 3.000, 0.500 };

    luaRuntime.runtimeActions = { contentZoneChange };

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "login Lua WorldManager content zone-change setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua WorldManager content zone-change stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);

    BAHAMUT_REQUIRE(!result.Succeeded(), "login Lua WorldManager content zone-change should reject missing content area");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapRuntimeError::LuaRuntimeFailed, "login Lua WorldManager content zone-change should report Lua failure");
    BAHAMUT_REQUIRE(result.luaRuntimeStatus.error == bahamut::map::MapLuaRuntimeError::ActionFailed, "login Lua WorldManager content zone-change should report action failure");
    BAHAMUT_REQUIRE(result.luaRuntimeStatus.message.rfind("failed to apply Lua runtime action WorldManagerDoZoneChangeContent", 0) == 0, "login Lua WorldManager content zone-change should name failed action");
    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE(result.backendSends.empty(), "login Lua WorldManager content zone-change should not send backend packets");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "login Lua WorldManager content zone-change should not send client packets");
}

TEST_CASE("Login runtime rejects missing Lua world manager content zone change action", "[map][map-runtime-world-manager]")
{
    // Each scenario owns character 0x100; destroy the first fixture before
    // creating the finished-content fixture with the same explicit identity.
    TestLoginRuntimeRejectsMissingLuaWorldManagerContentZoneChangeScenario();
    TestLoginRuntimeRejectsFinishedLuaWorldManagerContentZoneChangeAction();
}

// A content area registered before onCreate must not outlive a failing hook:
// the leftover area and director would answer lookups and block the retry.
TEST_CASE("Login runtime unwinds content area when on create fails", "[map][map-runtime-world-manager]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;
    luaRuntime.contentHookFails  = true;

    const std::uint32_t directorActorId =
        bahamut::map::MakeDirectorActorId(23001, 0);

    bahamut::map::MapLuaRuntimeAction createContentArea;
    createContentArea.kind          = bahamut::map::MapLuaRuntimeActionKind::ZoneCreateContentArea;
    createContentArea.actorId       = directorActorId;
    createContentArea.memberActorId = 0x100;
    createContentArea.contentAreaClassPath =
        "/Area/PrivateArea/Content/PrivateAreaMasterSimpleContent";
    createContentArea.contentAreaContentScript = "man0l01";
    createContentArea.contentAreaName          = "SimpleContent30002";
    createContentArea.directorPath             = "Quest/QuestDirectorMan0l001";

    luaRuntime.runtimeActions = { createContentArea };

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    BAHAMUT_REQUIRE(login.has_value(), "content create unwind setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "content create unwind stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);

    BAHAMUT_REQUIRE(!result.Succeeded(), "content create should fail when onCreate fails");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapRuntimeError::LuaRuntimeFailed, "content create should report Lua runtime failure");
    // The unwind runs onDestroy for the area the failing onCreate left behind.
    BAHAMUT_REQUIRE((luaRuntime.contentHookCalls.size() == 2 && luaRuntime.contentHookCalls[0].functionName == "onCreate" && luaRuntime.contentHookCalls[1].functionName == "onDestroy" && luaRuntime.contentHookCalls[1].contentAreaId == luaRuntime.contentHookCalls[0].contentAreaId), "content create should call the failing onCreate, then onDestroy for the same area");
    BAHAMUT_REQUIRE((session != nullptr && session->contentAreas.empty()), "failed onCreate should unregister the content area");
    BAHAMUT_REQUIRE((session != nullptr && std::none_of(session->directors.begin(), session->directors.end(), [directorActorId](const bahamut::map::MapDirectorState& state)
                                                        {
                                                            return state.actorId == directorActorId;
                                                        })),
                    "failed onCreate should unregister the director it created");
    BAHAMUT_REQUIRE((session != nullptr && session->contentGroups.empty()), "failed onCreate should unregister the content group");
    BAHAMUT_REQUIRE((session != nullptr && session->currentContentGroupId == 0), "failed onCreate should restore the current content group");

    // Same failure driven from a resumed event coroutine: the client is parked
    // in the talk that asked for the duty, and ApplyLuaEventUpdate's own
    // resume-failure path does not unlock, so the unwind's EndCurrentEvent is
    // the only thing that frees the client. A failed MapRuntimeResult still
    // ships its clientSends (ipc_client.cpp), so the packet survives the error.
    FakeMapLuaRuntime eventLuaRuntime;
    eventLuaRuntime.contentHookFails      = true;
    eventLuaRuntime.eventCoroutineId      = 0xAC1;
    eventLuaRuntime.eventCoroutineActorId = 0x100;

    bahamut::map::MapLuaRuntimeStatus resumeStatus;
    resumeStatus.executed       = true;
    resumeStatus.runtimeActions = { createContentArea };
    eventLuaRuntime.eventResumeStatuses.push_back(std::move(resumeStatus));

    bahamut::map::SeededMapRuntime eventRuntime(zoneRegistry, eventLuaRuntime);

    PrimeLoggedInRuntime(eventRuntime);

    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x200, kEventOwnerActorId, 0x410, 0x510, 3, "noticeEvent", { 0x0F });
    std::optional<bahamut::protocol::SubPacket> eventUpdate =
        BuildEventUpdatePacket(0x100, 0x200, 0x411, 0x511, 0x611, 3, LuaNumberTail(6));
    BAHAMUT_REQUIRE((eventStart.has_value() && eventUpdate.has_value()), "content create unwind event packets should build");

    bahamut::map::MapRuntimeResult startResult =
        ProcessClientPacket(eventRuntime, *eventStart);
    const bahamut::map::MapSession* waitingSession =
        eventRuntime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE((startResult.Succeeded() && waitingSession != nullptr && waitingSession->eventCoroutineWait.has_value()), "content create unwind EventStart should park the coroutine");

    bahamut::map::MapRuntimeResult eventResult =
        ProcessClientPacket(eventRuntime, *eventUpdate);
    const bahamut::map::MapSession* eventSession =
        eventRuntime.Sessions().GetSession(0x100);

    BAHAMUT_REQUIRE(!eventResult.Succeeded(), "event-driven content create should fail when onCreate fails");
    BAHAMUT_REQUIRE(eventLuaRuntime.eventResumeCalls.size() == 1, "event-driven content create should have resumed the parked coroutine");
    BAHAMUT_REQUIRE((eventSession != nullptr && eventSession->contentAreas.empty()), "failed onCreate in an event should unregister the content area");
    BAHAMUT_REQUIRE(ContainsOpcode(eventResult, bahamut::protocol::MapServerOpcode::EndEvent), "failed onCreate should keep the EndEvent unlock in clientSends");
}

TEST_CASE("Login runtime routes Lua world manager content zone change action", "[map][map-runtime-world-manager]")
{
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime                                         luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    const std::uint32_t directorActorId =
        bahamut::map::MakeDirectorActorId(23001, 0);

    bahamut::map::MapLuaRuntimeAction createContentArea;
    createContentArea.kind          = bahamut::map::MapLuaRuntimeActionKind::ZoneCreateContentArea;
    createContentArea.actorId       = directorActorId;
    createContentArea.memberActorId = 0x100;
    createContentArea.contentAreaClassPath =
        "/Area/PrivateArea/Content/PrivateAreaMasterSimpleContent";
    createContentArea.contentAreaContentScript = "man0l01";
    createContentArea.contentAreaName          = "SimpleContent30002";
    createContentArea.directorPath             = "Quest/QuestDirectorMan0l001";

    bahamut::map::MapLuaRuntimeAction contentZoneChange;
    contentZoneChange.kind =
        bahamut::map::MapLuaRuntimeActionKind::WorldManagerDoZoneChangeContent;
    contentZoneChange.actorId          = 0x100;
    contentZoneChange.contentAreaId    = 0;
    contentZoneChange.hasContentAreaId = true;
    contentZoneChange.spawnType        = 16;
    contentZoneChange.destinationPosition =
        bahamut::map::CharacterPosition{ -5.000, 16.350, 6.000, 0.500 };

    luaRuntime.runtimeActions = {
        createContentArea,
        contentZoneChange
    };

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "login Lua local WorldManager content zone-change setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "login Lua local WorldManager content zone-change stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(result.Succeeded(), "login Lua local WorldManager content zone-change stream should process");
    BAHAMUT_REQUIRE(result.zoneInPlans.size() == 2, "login Lua local WorldManager content zone-change should add a transfer plan");

    ConsumeLoginAcknowledgement(result);
    BAHAMUT_REQUIRE(result.backendSends.empty(), "login Lua local WorldManager content zone-change should stay on map");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].kind == bahamut::map::ZoneInKind::ContentTransfer, "login Lua local WorldManager content zone-change should plan content transfer");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].zoneId == 23001, "login Lua local WorldManager content zone-change should keep parent zone");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].spawnType == 16, "login Lua local WorldManager content zone-change should preserve spawn type");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].areaKind == bahamut::map::ZoneAreaKind::PrivateArea, "login Lua local WorldManager content zone-change should use private area");
    BAHAMUT_REQUIRE((result.zoneInPlans[1].privateArea.has_value() && *result.zoneInPlans[1].privateArea == "SimpleContent30002"), "login Lua local WorldManager content zone-change should preserve content area");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].privateAreaType == 1, "login Lua local WorldManager content zone-change should preserve content area type");
    BAHAMUT_REQUIRE(result.zoneInDispatchIntents.size() == 53, "login Lua local WorldManager content zone-change should emit login and transfer intents");
    BAHAMUT_REQUIRE(result.zoneInDispatchIntents[25].kind == bahamut::map::ZoneInDispatchIntentKind::WorldMasterInstanceEntryTextPacket, "content zone-change should lead the transfer with the 34108 instance-entry text");
    BAHAMUT_REQUIRE(result.zoneInDispatchIntents[26].kind == bahamut::map::ZoneInDispatchIntentKind::DeleteAllActorsPacket, "login Lua local WorldManager content zone-change should start transfer cleanup after login");
    BAHAMUT_REQUIRE(result.zoneInDispatchIntents[27].kind == bahamut::map::ZoneInDispatchIntentKind::Unknown0xE2Packet, "login Lua local WorldManager content zone-change should include transfer control packet");
    BAHAMUT_REQUIRE(result.zoneInDispatchIntents[27].argument == 0x10, "login Lua local WorldManager content zone-change should preserve content control value");
    BAHAMUT_REQUIRE((session != nullptr && session->zoneId == 23001), "login Lua local WorldManager content zone-change should keep session parent zone");
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "login Lua local WorldManager content zone-change should keep loaded character");
    BAHAMUT_REQUIRE((session != nullptr && session->character->currentZoneId == 23001), "login Lua local WorldManager content zone-change should preserve parent current zone");
    BAHAMUT_REQUIRE((session != nullptr && session->character->currentPrivateArea.has_value() && *session->character->currentPrivateArea == "SimpleContent30002"), "login Lua local WorldManager content zone-change should set content private area");
    BAHAMUT_REQUIRE((session != nullptr && session->character->currentPrivateAreaType == 1), "login Lua local WorldManager content zone-change should set content private area type");
    BAHAMUT_REQUIRE((session != nullptr && session->character->position.x == -5.0), "login Lua local WorldManager content zone-change should update position x");
    BAHAMUT_REQUIRE(SavedPositionCalls(characterInterface.db).size() == 2, "login Lua local WorldManager content zone-change should save login and content positions");
    BAHAMUT_REQUIRE(SavedPositionCalls(characterInterface.db)[1].currentZoneId == 23001, "login Lua local WorldManager content zone-change save should persist parent zone");
    BAHAMUT_REQUIRE((!SavedPositionCalls(characterInterface.db)[1].currentPrivateArea.has_value() || SavedPositionCalls(characterInterface.db)[1].currentPrivateArea->empty()), "login Lua local WorldManager content zone-change save must not persist a content area");
    BAHAMUT_REQUIRE(SavedPositionCalls(characterInterface.db)[1].rotation == 0.5, "login Lua local WorldManager content zone-change save should persist rotation");
    BAHAMUT_REQUIRE(runtime.Players().ZonePlayerCount(23001) == 1, "login Lua local WorldManager content zone-change should index parent zone");
}

TEST_CASE("Login runtime content area create honors destination zone", "[map][map-runtime-world-manager]")
{
    // Director ids encode the zone in a 9-bit field.
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(
        MakeCharacter(133));
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry({ 133, 128 });
    FakeMapLuaRuntime          luaRuntime;
    luaRuntime.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;

    // The recorded director id uses zone 133 and must be rezoned to 128.
    const std::uint32_t recordedDirectorActorId =
        bahamut::map::MakeDirectorActorId(133, 0);
    const std::uint32_t canonicalDirectorActorId =
        bahamut::map::MakeDirectorActorId(128, 0);

    bahamut::map::MapLuaRuntimeAction createContentArea;
    createContentArea.kind          = bahamut::map::MapLuaRuntimeActionKind::ZoneCreateContentArea;
    createContentArea.actorId       = recordedDirectorActorId;
    createContentArea.memberActorId = 0x100;
    createContentArea.contentAreaClassPath =
        "/Area/PrivateArea/Content/PrivateAreaMasterSimpleContent";
    createContentArea.contentAreaContentScript = "Man0l101";
    createContentArea.contentAreaName          = "SimpleContentMan0l101";
    createContentArea.directorPath             = "Quest/QuestDirectorMan0l101";
    createContentArea.destinationZoneId        = 128;

    bahamut::map::MapLuaRuntimeAction contentZoneChange;
    contentZoneChange.kind =
        bahamut::map::MapLuaRuntimeActionKind::WorldManagerDoZoneChangeContent;
    contentZoneChange.actorId          = 0x100;
    contentZoneChange.contentAreaId    = 0;
    contentZoneChange.hasContentAreaId = true;
    contentZoneChange.spawnType        = 16;
    contentZoneChange.destinationPosition =
        bahamut::map::CharacterPosition{ -63.250, 33.150, 164.510, 0.800 };

    bahamut::map::MapLuaRuntimeAction addDirector;
    addDirector.kind    = bahamut::map::MapLuaRuntimeActionKind::AddDirector;
    addDirector.actorId = recordedDirectorActorId;

    bahamut::map::MapLuaRuntimeAction startDirector;
    startDirector.kind                   = bahamut::map::MapLuaRuntimeActionKind::DirectorStartDirector;
    startDirector.actorId                = recordedDirectorActorId;
    startDirector.directorSpawnImmediate = false;

    // The recorded id must resolve to the canonical content-zone owner.
    bahamut::map::MapLuaRuntimeAction kickEvent;
    kickEvent.kind      = bahamut::map::MapLuaRuntimeActionKind::KickEvent;
    kickEvent.actorId   = recordedDirectorActorId;
    kickEvent.eventName = "noticeEvent";
    kickEvent.eventType = 5;

    luaRuntime.runtimeActions = {
        createContentArea,
        addDirector,
        startDirector,
        contentZoneChange,
        kickEvent
    };

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "content-area destination-zone setup packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "content-area destination-zone stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(result.Succeeded(), "content-area destination-zone stream should process");
    BAHAMUT_REQUIRE(result.zoneInPlans.size() == 2, "content-area destination-zone should add a transfer plan");
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "content-area destination-zone should keep loaded character");

    BAHAMUT_REQUIRE(result.zoneInPlans[1].kind == bahamut::map::ZoneInKind::ContentTransfer, "content-area destination-zone should plan content transfer");
    BAHAMUT_REQUIRE(result.zoneInPlans[1].zoneId == 128, "content-area destination-zone should target the explicit content zone");
    BAHAMUT_REQUIRE((session->contentAreas.size() == 1 && session->contentAreas[0].parentZoneId == 128), "content-area destination-zone should root the content area on the explicit zone");
    BAHAMUT_REQUIRE((!session->directors.empty() && session->directors.back().zoneId == 128), "content-area destination-zone should move the director onto the content zone");
    BAHAMUT_REQUIRE(session->directors.back().actorId == canonicalDirectorActorId, "content-area destination-zone should re-encode the director actor id onto the content zone");
    BAHAMUT_REQUIRE(session->contentAreas[0].directorActorId == canonicalDirectorActorId, "content-area destination-zone should store the canonical director id on the content area");
    BAHAMUT_REQUIRE(session->character->currentZoneId == 128, "content-area destination-zone should set the character zone to the content zone");
    BAHAMUT_REQUIRE(runtime.Players().ZonePlayerCount(128) == 1, "content-area destination-zone should index the player on the content zone");
    BAHAMUT_REQUIRE((SavedPositionCalls(characterInterface.db).size() == 2 && SavedPositionCalls(characterInterface.db)[1].currentZoneId == 128), "content-area destination-zone save should persist the content zone");

    std::optional<std::uint32_t> kickOwnerActorId;
    for (const bahamut::protocol::SubPacket& packet : result.clientSends)
    {
        if (packet.GameOpcode().value_or(0) == 0x012F && packet.payload.size() >= 8)
        {
            kickOwnerActorId = ReadUInt32At(packet.payload, 0x04);
        }
    }
    for (const bahamut::protocol::SubPacket& packet : result.zoneInClientSends)
    {
        if (packet.GameOpcode().value_or(0) == 0x012F && packet.payload.size() >= 8)
        {
            kickOwnerActorId = ReadUInt32At(packet.payload, 0x04);
        }
    }
    BAHAMUT_REQUIRE((kickOwnerActorId.has_value() && *kickOwnerActorId == canonicalDirectorActorId), "a kick recorded under the session-zone director id must ship the canonical content-zone owner");

    // Content directors use the public zone token, PA suffix 00, and conditions.
    std::string directorObjectName;
    std::size_t eventStatusCount    = 0;
    std::size_t eventConditionCount = 0;
    for (const bahamut::protocol::SubPacket& packet : result.zoneInClientSends)
    {
        const std::uint16_t opcode = packet.GameOpcode().value_or(0);
        if (opcode == 0x00CC && packet.payload.size() > 0x24)
        {
            std::string name;
            for (std::size_t offset = 0x04; offset < 0x24 && packet.payload[offset] != 0; ++offset)
            {
                name.push_back(static_cast<char>(packet.payload[offset]));
            }
            if (name.rfind("questDirect_", 0) == 0)
            {
                directorObjectName = name;
            }
        }
        else if (opcode == 0x0136)
        {
            ++eventStatusCount;
        }
        else if (opcode == 0x016B)
        {
            ++eventConditionCount;
        }
    }

    BAHAMUT_REQUIRE(directorObjectName.find("_sea0Fld01_") != std::string::npos, "the content director object name must keep the plain zone token, got '" + directorObjectName + "'");
    BAHAMUT_REQUIRE((directorObjectName.size() >= 5 && directorObjectName.compare(directorObjectName.size() - 5, 5, "08000") == 0), "the content director object name must carry the content zone + PA suffix 00, got '" + directorObjectName + "'");
    BAHAMUT_REQUIRE(eventConditionCount >= 3, "the content director bundle must ship the notice condition set");
    BAHAMUT_REQUIRE(eventStatusCount == 0, "the content director bundle must ship no type-5 SetEventStatus enables");

    // ZoneInComplete releases the content update gate.
    const auto onUpdateCalls = [&luaRuntime]()
    {
        std::size_t count = 0;
        for (const LuaContentHookCall& call : luaRuntime.contentHookCalls)
        {
            if (call.functionName == "onUpdate")
            {
                ++count;
            }
        }
        return count;
    };

    luaRuntime.contentHookExecuted = true;
    runtime.TickContentUpdate(1);
    BAHAMUT_REQUIRE(!session->contentAreas[0].warpComplete, "content-area create should arm the onUpdate warp gate");
    BAHAMUT_REQUIRE(onUpdateCalls() == 0, "content onUpdate must not run before the content transfer completes");

    std::optional<bahamut::protocol::SubPacket> zoneInComplete =
        BuildZoneInCompletePacket(0x100, 1, 0);
    BAHAMUT_REQUIRE(zoneInComplete.has_value(), "content-area destination-zone zone-in-complete packet should build");
    bahamut::map::MapRuntimeResult zoneInResult =
        ProcessClientPacket(runtime, *zoneInComplete);
    runtime.TickContentUpdate(2);
    session = runtime.Sessions().GetSession(0x100);

    BAHAMUT_REQUIRE(zoneInResult.Succeeded(), "content-area destination-zone zone-in-complete should process");
    BAHAMUT_REQUIRE((session != nullptr && !session->contentAreas.empty() && session->contentAreas[0].warpComplete), "zone-in complete should release the content onUpdate warp gate");
    BAHAMUT_REQUIRE(onUpdateCalls() == 1, "content onUpdate should run once the content transfer completed");
}

namespace
{
namespace weather_tests
{

using WeatherValues = std::vector<std::pair<std::uint16_t, std::uint8_t>>;

struct SettingsScope
{
    bahamut::map::MapSettings      active  = bahamut::map::ActiveMapSettings();
    bahamut::settings::SettingsMap process = bahamut::settings::settingsMap;

    SettingsScope()
    {
        bahamut::map::SetActiveMapSettings(bahamut::map::MapSettings{});
        bahamut::settings::Set("main.ALL_SAINTS_WAKE", std::string("off"));
    }

    ~SettingsScope()
    {
        bahamut::map::SetActiveMapSettings(active);
        bahamut::settings::settingsMap = std::move(process);
        bahamut::settings::detail::generation.fetch_add(1, std::memory_order_release);
    }
};

WeatherValues Expected(const std::uint16_t id, const std::uint8_t seconds = 5)
{
    return { { id, seconds } };
}

template <typename Packet>
WeatherValues Weather(const std::vector<Packet>& packets)
{
    WeatherValues values;
    for (const auto& packet : packets)
    {
        const auto opcode = [&]()
        {
            if constexpr (requires { packet.opcode; })
            {
                return packet.opcode;
            }
            else
            {
                return packet.GameOpcode().value_or(0);
            }
        }();
        if (opcode == 0x000D)
        {
            REQUIRE(packet.payload.size() == 8);
            values.emplace_back(static_cast<std::uint16_t>(packet.payload[0] | (packet.payload[1] << 8)), packet.payload[2]);
            CHECK(std::all_of(packet.payload.begin() + 3, packet.payload.end(), [](const auto byte)
                              {
                                  return byte == 0;
                              }));
        }
    }
    return values;
}

void Tick(bahamut::test::TestApplication& app, const std::uint64_t millis, const int month = 10, const int day = 17)
{
    app.SetAllSaintsWakeClock({ millis, month, day });
    app.TickWorld(millis);
}

std::unique_ptr<bahamut::test::TestPlayer> Login(
    bahamut::test::TestApplication& app, const std::uint32_t sessionId, const std::uint32_t zoneId, const std::uint16_t expected, const bool privateArea = false, const std::uint16_t gmLevel = 0)
{
    bahamut::test::PlayerSpec seed;
    seed.sessionId = sessionId;
    seed.zoneId    = zoneId;
    seed.name      = "Weather" + std::to_string(sessionId);
    seed.gmLevel   = gmLevel;
    if (privateArea)
    {
        seed.currentPrivateArea     = "WeatherPrivate";
        seed.currentPrivateAreaType = 1;
    }
    app.RegisterPlayer(seed);
    auto       player = std::make_unique<bahamut::test::TestPlayer>(app, sessionId);
    const auto login  = player->Login();
    REQUIRE(login.succeeded);
    CHECK(Weather(login.zoneInClientSends) == Expected(expected, privateArea || !app.Runtime().IsNormalWeatherZone(zoneId) ? static_cast<std::uint8_t>(bahamut::map::ArrivalWeatherTransition()) : std::uint8_t{ 5 }));
    REQUIRE(player->CompleteZoneIn().succeeded);
    static_cast<void>(player->DrainPendingSessionSends());
    return player;
}

} // namespace weather_tests
} // namespace

TEST_CASE("Tick world rotates region 103 across block crossing", "[map][weather][map-runtime-world-manager]")
{
    using namespace weather_tests;
    SettingsScope                  settings;
    bahamut::test::TestApplication app;
    Tick(app, 7 * 1'400'000ULL);
    auto       first         = Login(app, 0x100, 150, 8002);
    auto       second        = Login(app, 0x200, 150, 8002);
    auto       privatePlayer = Login(app, 0x300, 150, 8001, true);
    auto       other         = Login(app, 0x400, 131, 8001);
    auto       city          = Login(app, 0x500, 155, 8002);
    auto       cityAnnex     = Login(app, 0x600, 206, 8002);
    auto       fieldAnnex    = Login(app, 0x700, 162, 8002);
    auto&      runtime       = app.Runtime();
    const auto content       = runtime.SetWeatherZoneWide(0x300, 8017, 1);
    REQUIRE(content.Succeeded());
    CHECK(Weather(content.clientSends) == Expected(8017, 1));
    REQUIRE(content.clientSends.size() == 1);
    CHECK(content.clientSends.front().header.targetId == 0x300);
    CHECK(runtime.PublicZoneWeather(150) == 8002);
    for (auto* player : { first.get(), second.get(), privatePlayer.get(), other.get(), city.get(), cityAnnex.get(), fieldAnnex.get() })
    {
        static_cast<void>(player->DrainPendingSessionSends());
    }
    Tick(app, 8 * 1'400'000ULL - 1);
    for (auto* player : { first.get(), second.get(), city.get(), cityAnnex.get(), fieldAnnex.get() })
    {
        CHECK(Weather(player->DrainPendingSessionSends().clientSends).empty());
    }
    Tick(app, 8 * 1'400'000ULL);
    for (auto* player : { first.get(), second.get(), fieldAnnex.get() })
    {
        const auto sends = player->DrainPendingSessionSends();
        CHECK(Weather(sends.clientSends) == Expected(8007));
        for (const auto& packet : sends.clientSends)
        {
            if (packet.opcode == 0x000D)
            {
                CHECK(packet.targetId == player->SessionId());
            }
        }
    }
    CHECK(Weather(city->DrainPendingSessionSends().clientSends) == Expected(8003));
    CHECK(Weather(cityAnnex->DrainPendingSessionSends().clientSends) == Expected(8003));
    CHECK(Weather(privatePlayer->DrainPendingSessionSends().clientSends).empty());
    CHECK(Weather(other->DrainPendingSessionSends().clientSends).empty());
    CHECK(runtime.Sessions().GetSession(0x300)->contentWeather == 8017);
    Tick(app, 10 * 1'400'000ULL);
    CHECK(Weather(first->DrainPendingSessionSends().clientSends) == Expected(8010));
    CHECK(Weather(city->DrainPendingSessionSends().clientSends).empty());
    CHECK(Weather(cityAnnex->DrainPendingSessionSends().clientSends).empty());
    Tick(app, 11 * 1'400'000ULL);
    CHECK(Weather(first->DrainPendingSessionSends().clientSends) == Expected(8007));
    CHECK(Weather(city->DrainPendingSessionSends().clientSends).empty());
}

TEST_CASE("Weather sends nothing for repeated values across a restart and for an empty zone arrival", "[map][weather][map-runtime-world-manager]")
{
    using namespace weather_tests;
    SettingsScope                  settings;
    bahamut::test::TestApplication app;
    Tick(app, 13 * 1'400'000ULL + 700'000);
    CHECK(app.Runtime().NormalZoneWeather(150) == 8002);
    CHECK(app.Runtime().PublicZoneWeather(206) == 8002);
    auto player = Login(app, 0x100, 150, 8002);
    Tick(app, 13 * 1'400'000ULL + 700'001);
    CHECK(Weather(player->DrainPendingSessionSends().clientSends).empty());
    Tick(app, 14 * 1'400'000ULL);
    CHECK(Weather(player->DrainPendingSessionSends().clientSends).empty());
    app.Reset();
    Tick(app, 14 * 1'400'000ULL + 700'000);
    CHECK(app.Runtime().NormalZoneWeather(150) == 8002);
    CHECK(app.Runtime().PublicZoneWeather(206) == 8002);
    auto restarted = Login(app, 0x200, 150, 8002);
    Tick(app, 15 * 1'400'000ULL);
    CHECK(Weather(restarted->DrainPendingSessionSends().clientSends) == Expected(8010));
    CHECK(app.Runtime().NormalZoneWeather(162) == 8010);
    CHECK(app.Runtime().PublicZoneWeather(206) == 8003);
    auto emptyZoneArrival = Login(app, 0x300, 206, 8003);
    Tick(app, 16 * 1'400'000ULL);
    CHECK(Weather(emptyZoneArrival->DrainPendingSessionSends().clientSends).empty());
}

TEST_CASE("Weather seamless and hard transfer use current target", "[map][weather][map-runtime-world-manager]")
{
    using namespace weather_tests;
    SettingsScope                  settings;
    bahamut::test::TestApplication app;
    Tick(app, 8 * 1'400'000ULL + 700'000);
    auto                           player  = Login(app, 0x100, 150, 8007);
    auto&                          runtime = app.Runtime();
    bahamut::map::SeamlessBoundary boundary;
    boundary.id       = 17;
    boundary.regionId = 103;
    boundary.zoneId1  = 150;
    boundary.zoneId2  = 155;
    boundary.zone1Box = { 0.0, 0.0, 10.0, 10.0 };
    boundary.zone2Box = { 20.0, 20.0, 30.0, 30.0 };
    boundary.mergeBox = { 10.0, 10.0, 20.0, 20.0 };
    auto boundaries   = MakeSeamlessBoundaryRegistry({ boundary });
    runtime.Movement().SetSeamlessBoundaryRegistry(boundaries);
    REQUIRE(runtime.SetWeather(0x100, 0x100, 8004, 1).Succeeded());
    const auto movement = BuildPositionUpdatePacket(0x100, 25.0F, 0.0F, 25.0F, 0.0F, 2);
    REQUIRE(movement.has_value());
    const auto crossing = ProcessClientPacket(runtime, *movement);
    REQUIRE(crossing.Succeeded());
    REQUIRE(runtime.Sessions().GetSession(0x100)->zoneId == 155);
    CHECK(Weather(crossing.clientSends) == Expected(8003));
    CHECK_FALSE(runtime.Sessions().GetSession(0x100)->personalWeather.has_value());
    bahamut::map::MapRuntimeResult transfer;
    REQUIRE(runtime.Movement().ChangePlayerZone(transfer, 0x100, 206, {}, 2, std::nullopt, 0));
    REQUIRE(transfer.error == bahamut::map::MapRuntimeError::None);
    CHECK(Weather(transfer.zoneInClientSends) == Expected(8003));
    REQUIRE(player->CompleteZoneIn().succeeded);
    static_cast<void>(player->DrainPendingSessionSends());
    Tick(app, 8 * 1'400'000ULL + 700'001);
    CHECK(Weather(player->DrainPendingSessionSends().clientSends).empty());
}

TEST_CASE("Weather late arrival samples current block", "[map][weather][map-runtime-world-manager]")
{
    using namespace weather_tests;
    SettingsScope                  settings;
    bahamut::test::TestApplication app;
    Tick(app, 7 * 1'400'000ULL);
    auto resident = Login(app, 0x100, 150, 8002);
    app.SetAllSaintsWakeClock({ 8 * 1'400'000ULL + 700'000, 10, 17 });
    auto late = Login(app, 0x200, 150, 8007);
    auto city = Login(app, 0x300, 206, 8003);
    CHECK(Weather(resident->DrainPendingSessionSends().clientSends).empty());
}

TEST_CASE("Weather aetheryte teleport uses current target", "[map][weather][map-runtime-world-manager]")
{
    using namespace weather_tests;
    SettingsScope settings;
    auto          active         = bahamut::map::ActiveMapSettings();
    active.teleportAnimaRequired = false;
    bahamut::map::SetActiveMapSettings(active);
    auto character               = MakeCharacter(150);
    character.unlockedAetherytes = { 1550001 };
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
    bahamut::map::ZoneRegistry                                zones;
    for (const auto id : { 150U, 155U })
    {
        auto zone     = MakeZone(id);
        zone.regionId = 103;
        REQUIRE(zones.AddZone(std::move(zone)) == bahamut::map::ZoneRegistryError::None);
    }
    FakeMapLuaRuntime lua;
    lua.runtimeActionHook = bahamut::map::MapLuaHookKind::OnLogin;
    lua.runtimeActions    = { MakeAetheryteWarp(1550001) };
    bahamut::map::SeededMapRuntime          runtime(zones, lua);
    bahamut::map::RegionWeatherPoolRegistry pools;
    pools.Install(103, { 8001, 8002, 8003, 8004, 8007, 8010 });
    runtime.SetRegionWeatherPools(std::move(pools));
    bahamut::map::AetheryteSpawnRegistry spawns;
    spawns.Install(MakeAetheryteSpawn(1550001, 155));
    runtime.SetAetheryteSpawns(std::move(spawns));
    runtime.SetAllSaintsWakeClock([]()
                                  {
                                      return bahamut::map::AllSaintsWakeClockSample{ 8 * 1'400'000ULL + 700'000, 10, 17 };
                                  });
    runtime.TickWorld(8 * 1'400'000ULL + 700'000);
    const auto login = BuildLanguageCodePacket(0x100, 1);
    REQUIRE(login.has_value());
    const auto bytes = MakeStream({ *login });
    REQUIRE(bytes.has_value());
    const auto arrival = RunControlThenClientStream(runtime, runtime.ProcessSessionBegin({ 0x100, true }), *bytes);
    REQUIRE(arrival.Succeeded());
    REQUIRE(arrival.zoneInPlans.size() == 2);
    CHECK(arrival.zoneInPlans.back().zoneId == 155);
    const WeatherValues expected{ { 8007, 5 }, { 8003, 5 } };
    CHECK(Weather(arrival.zoneInClientSends) == expected);
}

TEST_CASE("Weather override advances and clears", "[map][weather][map-runtime-world-manager]")
{
    using namespace weather_tests;
    SettingsScope                  settings;
    bahamut::test::TestApplication app;
    Tick(app, 8 * 1'400'000ULL);
    auto       player   = Login(app, 0x100, 150, 8007);
    auto&      runtime  = app.Runtime();
    const auto override = runtime.SetWeatherZoneWide(0x100, 8001, 0);
    REQUIRE(override.Succeeded());
    CHECK(Weather(override.clientSends) == Expected(8001));
    const auto repeated = runtime.SetWeatherZoneWide(0x100, 8001, 5);
    REQUIRE(repeated.Succeeded());
    CHECK(Weather(repeated.clientSends).empty());
    CHECK(Weather(player->DrainPendingSessionSends().clientSends).empty());
    Tick(app, 9 * 1'400'000ULL);
    CHECK(runtime.NormalZoneWeather(150) == 8004);
    CHECK(runtime.PublicZoneWeather(150) == 8001);
    CHECK(Weather(player->DrainPendingSessionSends().clientSends).empty());
    auto late = Login(app, 0x200, 150, 8001);
    runtime.ClearZoneWeatherOverride(150);
    CHECK(Weather(player->DrainPendingSessionSends().clientSends) == Expected(8004));
    CHECK(Weather(late->DrainPendingSessionSends().clientSends) == Expected(8004));
    runtime.ClearZoneWeatherOverride(150);
    CHECK(Weather(player->DrainPendingSessionSends().clientSends).empty());
    REQUIRE(runtime.SetWeatherZoneWide(0x100, 8001, 256).error == bahamut::map::EventRuntimeError::PacketBuildFailed);
    CHECK(runtime.PublicZoneWeather(150) == 8004);
    REQUIRE(runtime.SetWeatherZoneWide(0x100, 8001).Succeeded());
    app.Reset();
    Tick(app, 9 * 1'400'000ULL + 700'000);
    CHECK(app.Runtime().PublicZoneWeather(150) == 8004);
}

TEST_CASE("Weather seasonal and Dalamud timeline sends the expected weather", "[map][weather][map-runtime-world-manager]")
{
    using namespace weather_tests;
    SettingsScope settings;
    bahamut::settings::Set("main.ALL_SAINTS_WAKE", std::string("auto"));
    auto active          = bahamut::map::ActiveMapSettings();
    active.allSaintsWake = bahamut::map::AllSaintsWakeMode::Auto;
    bahamut::map::SetActiveMapSettings(active);
    bahamut::test::TestApplication app;
    for (const bool dalamud : { false, true })
    {
        DYNAMIC_SECTION("Dalamud era layer: " << dalamud)
        {
            active.arrivalWeatherDalamud = dalamud;
            bahamut::map::SetActiveMapSettings(active);
            Tick(app, 8 * 1'400'000ULL, 10, 31);
            auto       field          = Login(app, 0x100, 150, dalamud ? 8030 : 8007);
            auto       city           = Login(app, 0x200, 206, 8027);
            auto       content        = Login(app, 0x400, 206, dalamud ? 8030 : 8001, true);
            auto&      runtime        = app.Runtime();
            const auto contentWeather = runtime.SetWeatherZoneWide(0x400, 8017, 1);
            REQUIRE(contentWeather.Succeeded());
            CHECK(Weather(contentWeather.clientSends) == Expected(8017, 1));
            CHECK(runtime.NormalZoneWeather(206) == 8003);
            Tick(app, 13 * 1'400'000ULL, 10, 31);
            CHECK(runtime.NormalZoneWeather(150) == 8002);
            CHECK(runtime.NormalZoneWeather(206) == 8002);
            CHECK(Weather(field->DrainPendingSessionSends().clientSends) == (dalamud ? WeatherValues{} : Expected(8002)));
            CHECK(Weather(city->DrainPendingSessionSends().clientSends).empty());
            const auto override = runtime.SetWeatherZoneWide(0x200, 8001);
            REQUIRE(override.Succeeded());
            CHECK(Weather(override.clientSends) == Expected(8001));
            Tick(app, 14 * 1'400'000ULL, 10, 31);
            CHECK(Weather(city->DrainPendingSessionSends().clientSends).empty());
            runtime.ClearZoneWeatherOverride(206);
            CHECK(Weather(city->DrainPendingSessionSends().clientSends) == Expected(8027));
            auto late = Login(app, 0x300, 206, 8027);
            Tick(app, 14 * 1'400'000ULL, 11, 16);
            CHECK(Weather(city->DrainPendingSessionSends().clientSends) == Expected(dalamud ? 8030 : 8002));
            CHECK(Weather(late->DrainPendingSessionSends().clientSends) == Expected(dalamud ? 8030 : 8002));
            CHECK(Weather(field->DrainPendingSessionSends().clientSends).empty());
            Tick(app, 14 * 1'400'000ULL + 1, 11, 16);
            CHECK(Weather(city->DrainPendingSessionSends().clientSends).empty());
            CHECK(Weather(content->DrainPendingSessionSends().clientSends).empty());
            CHECK(runtime.Sessions().GetSession(0x400)->contentWeather == 8017);
        }
    }
}

TEST_CASE("Invalid weather group falls back on production tick", "[map][weather][map-runtime-world-manager]")
{
    using namespace weather_tests;
    SettingsScope                  settings;
    bahamut::test::TestApplication app;
    Tick(app, 8 * 1'400'000ULL);
    auto                                    player = Login(app, 0x100, 150, 8007);
    bahamut::map::RegionWeatherPoolRegistry unsupported;
    unsupported.Install(103, { 8001, 8002 });
    app.Runtime().SetRegionWeatherPools(std::move(unsupported));
    Tick(app, 9 * 1'400'000ULL);
    CHECK(Weather(player->DrainPendingSessionSends().clientSends) == Expected(8001));
    CHECK(app.Runtime().NormalZoneWeather(150) == 8001);
    CHECK(app.Runtime().PublicZoneWeather(206) == 8001);
    auto late = Login(app, 0x200, 206, 8001);
    Tick(app, 10 * 1'400'000ULL);
    CHECK(Weather(player->DrainPendingSessionSends().clientSends).empty());
    CHECK(Weather(late->DrainPendingSessionSends().clientSends).empty());
}

TEST_CASE("Normal weather groups select by zone region", "[map][weather][map-runtime-world-manager]")
{
    using namespace weather_tests;
    SettingsScope                                       settings;
    const bahamut::tests::harness::ProcessTempDirectory temp("bahamut_normal_weather", "runtime");
    const auto&                                         directory = temp.Path();
    constexpr std::string_view                          text =
        "region: 101\nfield_zones: [128]\ncity_zones: [133]\n"
        "weather: [{id: 8002, weight: 1}, {id: 8006, weight: 1}, {id: 8007, weight: 1}]\n"
        "links: [{from: 8006, to: 8003}, {from: 8007, to: 8003}]\n";
    {
        std::filesystem::create_directories(directory / "regions" / "la_noscea");
        std::ofstream output(directory / "regions" / "la_noscea" / "weather_rotation.yaml", std::ios::binary);
        output << text;
    }
    bahamut::map::ZoneRegistry zones;
    for (const auto [id, region] : { std::pair{ 128U, 101 }, std::pair{ 133U, 101 }, std::pair{ 129U, 101 }, std::pair{ 150U, 103 } })
    {
        auto zone     = MakeZone(id);
        zone.regionId = static_cast<std::uint16_t>(region);
        REQUIRE(zones.AddZone(std::move(zone)) == bahamut::map::ZoneRegistryError::None);
    }
    FakeMapLuaRuntime                       lua;
    bahamut::map::SeededMapRuntime          runtime(zones, lua);
    bahamut::map::RegionWeatherPoolRegistry pools;
    constexpr std::array<std::uint16_t, 4>  membership{ 8002, 8003, 8006, 8007 };
    pools.Install(101, { membership.begin(), membership.end() });
    runtime.SetRegionWeatherPools(std::move(pools), directory);
    const auto expected = bahamut::map::WeatherRotation::Parse(text, membership);
    REQUIRE(expected.Valid());
    CHECK(runtime.IsNormalWeatherZone(128));
    CHECK(runtime.IsNormalWeatherZone(133));
    // Same region but undeclared, and a region without a data file, are not scheduled.
    CHECK_FALSE(runtime.IsNormalWeatherZone(129));
    CHECK_FALSE(runtime.IsNormalWeatherZone(150));
    std::array<bool, 3> seen{};
    for (std::uint64_t block = 0; block < 48; ++block)
    {
        const auto millis = block * bahamut::map::kWeatherRotationBlockMillis + 1;
        const auto field  = expected.Select(128, millis);
        CHECK(runtime.PublicZoneWeather(128, millis) == field);
        CHECK(runtime.PublicZoneWeather(133, millis) == expected.Select(133, millis));
        CHECK(expected.Select(133, millis) == (field == 8006 || field == 8007 ? 8003 : field));
        seen[field == 8002 ? 0 : field == 8006 ? 1
                                               : 2] = true;
    }
    CHECK(std::all_of(seen.begin(), seen.end(), [](const bool value)
                      {
                          return value;
                      }));
}

TEST_CASE("Ambient mob spawn weather follows public zone weather not a personal weather preview", "[map][weather][map-runtime-world-manager]")
{
    using namespace weather_tests;
    SettingsScope                  settings;
    bahamut::test::TestApplication app;
    Tick(app, 7 * 1'400'000ULL);
    auto       player    = Login(app, 0x100, 150, 8002, false, 3);
    auto       peer      = Login(app, 0x200, 150, 8002);
    auto&      runtime   = app.Runtime();
    const auto templates = bahamut::test::ProductionActorSpawnDefinitions(166);
    REQUIRE_FALSE(templates.empty());
    bahamut::map::AmbientMobSpawn spawn;
    spawn.bnpcId            = 902;
    spawn.spawn             = templates.front();
    spawn.spawn.zoneId      = 150;
    spawn.spawn.actorNumber = bahamut::map::kAmbientMobActorNumberBase + 32;
    spawn.spawn.actorId     = bahamut::map::MakeNpcActorId(150, spawn.spawn.actorNumber);
    spawn.spawn.position    = runtime.Sessions().GetSession(0x100)->character->position;
    spawn.spawn.battleKind  = bahamut::map::ScriptActorBattleKind::HostileBattleNpc;
    spawn.poolOverrides     = { 50, 4, 4, 4, 4, 4, 4, 4 };
    spawn.spawnWeather      = 8007;
    runtime.SetAmbientMobSpawns({ spawn });
    REQUIRE(runtime.Mobs().Get(spawn.spawn.actorId) == nullptr);
    const auto preview = player->SendChat("!weather RAINY");
    REQUIRE(preview.succeeded);
    CHECK(Weather(preview.clientSends) == Expected(8007, 1));
    CHECK(Weather(peer->DrainPendingSessionSends().clientSends).empty());
    Tick(app, 7 * 1'400'000ULL + 1);
    CHECK(runtime.Mobs().Get(spawn.spawn.actorId) == nullptr);
    CHECK(runtime.PublicZoneWeather(150) == 8002);
    CHECK(runtime.Sessions().GetSession(0x100)->personalWeather == 8007);
    Tick(app, 8 * 1'400'000ULL);
    CHECK(runtime.PublicZoneWeather(150) == 8007);
    REQUIRE(runtime.Mobs().Get(spawn.spawn.actorId) != nullptr);
    CHECK_FALSE(runtime.Sessions().GetSession(0x100)->personalWeather.has_value());
    CHECK(Weather(player->DrainPendingSessionSends().clientSends) == Expected(8007));
    Tick(app, 9 * 1'400'000ULL);
    CHECK(runtime.PublicZoneWeather(150) == 8004);
    CHECK(runtime.Mobs().Get(spawn.spawn.actorId) == nullptr);
    CHECK(Weather(player->DrainPendingSessionSends().clientSends) == Expected(8004));
}

namespace
{

struct RiderWarpOutcome
{
    bool          succeeded = false;
    std::uint32_t zoneId    = 0;
    std::uint8_t  mount     = 0;
    std::uint32_t actor     = 0;
    std::uint32_t rental    = 0;
};

// Mounts the rider after login, which always arrives on foot, then runs the action.
RiderWarpOutcome RunRiderAction(bahamut::map::MapLuaRuntimeAction action, const std::uint8_t mountState, const bool destinationRides, const bool attuned, const bool sourceRides = true)
{
    using namespace bahamut::map;
    CharacterCore character    = MakeCharacter();
    character.parameters.hp    = 50U;
    character.parameters.hpMax = 50U;
    character.homepoint        = 1280002U;
    if (attuned)
    {
        character.unlockedAetherytes = { 1280002U };
    }
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(std::move(character));
    ZoneRegistry                                              zones;
    for (const std::uint32_t zoneId : { 23001U, 24002U })
    {
        ZoneDefinition zone = MakeZoneRegistry({ zoneId }).Zones().front();
        zone.canRideChocobo = zoneId == 23001U ? sourceRides : destinationRides;
        static_cast<void>(zones.AddZone(std::move(zone)));
    }
    FakeMapLuaRuntime luaRuntime;
    luaRuntime.runtimeActionHook = MapLuaHookKind::OnLogin;
    luaRuntime.runtimeActions    = { action };
    SeededMapRuntime       runtime(zones, luaRuntime);
    AetheryteSpawnRegistry aetheryteSpawns;
    aetheryteSpawns.Install({ 1280002U, 24002U, CharacterPosition{ 9.000, 8.000, 7.000, 1.500 } });
    runtime.SetAetheryteSpawns(std::move(aetheryteSpawns));

    const auto login = BuildLanguageCodePacket(0x100, 1);
    REQUIRE(login.has_value());
    const auto bytes = MakeStream({ *login });
    REQUIRE(bytes.has_value());
    MapRuntimeResult begin = runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true });
    MapSession*      rider = runtime.Sessions().GetSession(0x100);
    REQUIRE(rider != nullptr);
    if (mountState == kCharacterMountStateChocobo)
    {
        const auto now = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
        REQUIRE(StartChocoboRental(*rider->character, 10U, now).Succeeded());
    }
    rider->character->chocobo.mountState = mountState;
    rider->character->actorState         = bahamut::protocol::map::kSetActorStateMounted;

    RiderWarpOutcome outcome;
    outcome.succeeded         = RunControlThenClientStream(runtime, std::move(begin), *bytes).Succeeded();
    const MapSession* session = runtime.Sessions().GetSession(0x100);
    REQUIRE((session != nullptr && session->character.has_value()));
    outcome.zoneId = session->zoneId;
    outcome.mount  = session->character->chocobo.mountState;
    outcome.actor  = session->character->actorState;
    outcome.rental = session->character->chocobo.rentalExpireTime;
    return outcome;
}

} // namespace

TEST_CASE("Teleport and Return dismount a rider unless the warp is refused", "[map][mount][map-runtime-world-manager]")
{
    using namespace bahamut::map;
    const auto mountState = GENERATE(kCharacterMountStateChocobo, kCharacterMountStateGoobbue);
    const bool isReturn   = GENERATE(false, true);
    CAPTURE(mountState, isReturn);
    const auto outcome = RunRiderAction(MakeAetheryteWarp(1280002U, isReturn), mountState, true, true);
    REQUIRE(outcome.succeeded);
    CHECK(outcome.zoneId == 24002U);
    CHECK(outcome.mount == kCharacterMountStateNone);
    CHECK(outcome.actor == bahamut::protocol::map::kSetActorStatePassive);
    CHECK(outcome.rental == 0U);

    // Not attuned, so the teleport is refused.
    const auto refused = RunRiderAction(MakeAetheryteWarp(1280002U), mountState, true, false);
    CHECK_FALSE(refused.succeeded);
    CHECK(refused.zoneId == 23001U);
    CHECK(refused.mount == mountState);
    CHECK((refused.rental != 0U) == (mountState == kCharacterMountStateChocobo));
}

TEST_CASE("A zone change dismounts only a ride into a no-ride zone", "[map][mount][map-runtime-world-manager]")
{
    using namespace bahamut::map;
    const auto mountState       = GENERATE(kCharacterMountStateChocobo, kCharacterMountStateGoobbue);
    const bool destinationRides = GENERATE(false, true);
    const bool sourceRides      = GENERATE(false, true);
    CAPTURE(mountState, destinationRides, sourceRides);
    MapLuaRuntimeAction change;
    change.kind                = MapLuaRuntimeActionKind::WorldManagerDoZoneChange;
    change.actorId             = 0x100;
    change.destinationZoneId   = 24002U;
    change.spawnType           = 2;
    change.destinationPosition = CharacterPosition{ 9.000, 8.000, 7.000, 1.500 };
    // Both sides forbidding is the Limsa lender, whose exit is in the city.
    const bool dismounts = sourceRides && !destinationRides;
    const auto outcome   = RunRiderAction(change, mountState, destinationRides, true, sourceRides);
    REQUIRE(outcome.succeeded);
    CHECK(outcome.zoneId == 24002U);
    CHECK(outcome.mount == (dismounts ? kCharacterMountStateNone : mountState));
    CHECK(outcome.actor == (dismounts ? bahamut::protocol::map::kSetActorStatePassive : bahamut::protocol::map::kSetActorStateMounted));
    // A forbidding zone does not end the paid rental.
    CHECK((outcome.rental != 0U) == (mountState == kCharacterMountStateChocobo));
}
