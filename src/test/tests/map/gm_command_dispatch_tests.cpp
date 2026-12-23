#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <sol/sol.hpp>

#include "common/db/database.h"
#include "common/db/fake_database.h"
#include "fixtures/map_engine_test_access.h"
#include "harness/character_interface_database.h"
#include "harness/require.h"
#include "harness/starter_actions.h"
#include "harness/temp_directory.h"
#include "harness/test_application.h"
#include "harness/test_player.h"
#include "hash/murmur2.h"
#include "lua/lua_host.h"
#include "lua/lua_host_runtime.h"
#include "map_runtime.h"
#include "map_runtime_movement.h"
#include "map_settings.h"
#include "parameter_data.h"
#include "protocol/byte_buffer.h"
#include "protocol/game/c2s/0x0003_chat.h"
#include "protocol/game/s2c/0x0003_send_message.h"
#include "protocol/game/s2c/0x0134_set_actor_state.h"
#include "protocol/opcodes.h"
#include "protocol/sub_packet.h"
#include "quest_journal.h"
#include "zone/zone_registry.h"

namespace
{

using bahamut::db::testing::ParamAs;

std::filesystem::path GmDispatchFixtureRoot()
{
    return std::filesystem::current_path() / "src" / "test" / "tests" / "fixtures" / "lua" / "gm_dispatch";
}

bahamut::map::ZoneRegistry MakeZoneRegistry(std::uint32_t zoneId = 23001)
{
    bahamut::map::ZoneDefinition zone;
    zone.id        = zoneId;
    zone.zoneName  = "sea0Field01";
    zone.regionId  = 101;
    zone.classPath = "/Area/Zone/ZoneMasterSeaS0";

    bahamut::map::ZoneRegistry registry;
    (void)registry.AddZone(zone);
    return registry;
}

bahamut::map::CharacterCore MakeCharacter(std::uint16_t gmLevel, std::uint32_t currentZoneId = 23001)
{
    bahamut::map::CharacterCore character;
    character.id                        = 0x100;
    character.name                      = "Aldric";
    character.currentZoneId             = currentZoneId;
    character.tribe                     = 1;
    character.parameters.mainSkill      = bahamut::ClassId::Thm;
    character.parameters.mainSkillLevel = 17;
    character.classLevels.thm           = 17;
    character.currentJob                = bahamut::ClassId::Thm;
    character.gmLevel                   = gmLevel;

    for (std::uint16_t packageId : bahamut::map::kCharacterLoadedItemPackages)
    {
        bahamut::map::CharacterItemPackage itemPackage;
        itemPackage.packageId = packageId;
        character.itemPackages.push_back(std::move(itemPackage));
    }

    return character;
}

std::optional<std::vector<std::uint8_t>> MakeStream(
    const std::vector<bahamut::protocol::SubPacket>& packets)
{
    std::vector<std::uint8_t> stream;
    for (const bahamut::protocol::SubPacket& packet : packets)
    {
        std::optional<std::vector<std::uint8_t>> bytes = bahamut::protocol::SerializeSubPacket(packet);
        if (!bytes.has_value())
        {
            return std::nullopt;
        }

        stream.insert(stream.end(), bytes->begin(), bytes->end());
    }

    return stream;
}

bahamut::map::MapRuntimeResult RunControlThenClientStream(
    bahamut::map::MapRuntime&      runtime,
    bahamut::map::MapRuntimeResult controlResult,
    std::span<const std::uint8_t>  clientBytes)
{
    if (controlResult.error != bahamut::map::MapRuntimeError::None || clientBytes.empty())
    {
        return controlResult;
    }

    return runtime.ProcessClientPacketStream(clientBytes);
}

std::optional<bahamut::protocol::SubPacket> BuildLanguageCodePacket(
    std::uint32_t sessionId,
    std::uint32_t languageCode)
{
    bahamut::protocol::ByteWriter payload(8);
    if (!payload.WriteUInt32(0) || !payload.WriteUInt32(languageCode))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::Login),
        sessionId,
        payload.Bytes());
}

[[nodiscard]] bool WriteString(
    bahamut::protocol::ByteWriter& writer,
    std::string_view               value)
{
    std::vector<std::uint8_t> bytes(value.begin(), value.end());
    return writer.WriteBytes(bytes);
}

std::optional<bahamut::protocol::SubPacket> BuildChatMessagePacket(
    std::uint32_t    sessionId,
    std::string_view message,
    std::uint32_t    logType = bahamut::protocol::map::kMessageTypeGeneralInfo)
{
    bahamut::protocol::ByteWriter payload(
        bahamut::protocol::map::kChatMessagePrefixSize + bahamut::protocol::map::kChatMessageTextSize);
    if (!payload.WriteUInt64(0) || !payload.WriteFloat32(0.0F) || !payload.WriteFloat32(0.0F) || !payload.WriteFloat32(0.0F) || !payload.WriteFloat32(0.0F) || !payload.WriteUInt32(logType) || !WriteString(payload, message) || !payload.WriteUInt8(0))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::Chat),
        sessionId,
        payload.Bytes());
}

// 0x0003 stores its sender at 0x00, type at 0x20, and NUL-terminated text at 0x24.
struct DecodedEcho
{
    std::uint32_t messageType = 0;
    std::string   text;
    std::string   sender;
};

std::optional<DecodedEcho> DecodeSendMessageEcho(const bahamut::protocol::SubPacket& packet)
{
    if (packet.GameOpcode() != static_cast<std::uint16_t>(bahamut::protocol::MapServerOpcode::SendMessage))
    {
        return std::nullopt;
    }
    if (packet.payload.size() < bahamut::protocol::map::kSendMessageTextOffset + 1)
    {
        return std::nullopt;
    }

    DecodedEcho decoded;
    decoded.messageType =
        static_cast<std::uint32_t>(packet.payload[bahamut::protocol::map::kSendMessageTypeOffset]) |
        (static_cast<std::uint32_t>(packet.payload[bahamut::protocol::map::kSendMessageTypeOffset + 1]) << 8) |
        (static_cast<std::uint32_t>(packet.payload[bahamut::protocol::map::kSendMessageTypeOffset + 2]) << 16) |
        (static_cast<std::uint32_t>(packet.payload[bahamut::protocol::map::kSendMessageTypeOffset + 3]) << 24);

    std::size_t end = bahamut::protocol::map::kSendMessageTextOffset;
    while (end < packet.payload.size() && packet.payload[end] != 0)
    {
        ++end;
    }
    decoded.text.assign(
        reinterpret_cast<const char*>(packet.payload.data() + bahamut::protocol::map::kSendMessageTextOffset),
        end - bahamut::protocol::map::kSendMessageTextOffset);

    return decoded;
}

std::vector<DecodedEcho> DecodeAllEchoes(const std::vector<bahamut::protocol::SubPacket>& packets)
{
    std::vector<DecodedEcho> echoes;
    for (const bahamut::protocol::SubPacket& packet : packets)
    {
        std::optional<DecodedEcho> decoded = DecodeSendMessageEcho(packet);
        if (decoded.has_value())
        {
            echoes.push_back(std::move(*decoded));
        }
    }
    return echoes;
}

// Rejects UTF-8 ending in an incomplete sequence.
bool IsWellFormedUtf8(std::string_view text)
{
    std::size_t index = 0;
    while (index < text.size())
    {
        const unsigned char lead = static_cast<unsigned char>(text[index]);
        std::size_t         sequenceLength;
        if ((lead & 0x80U) == 0x00U)
        {
            sequenceLength = 1;
        }
        else if ((lead & 0xE0U) == 0xC0U)
        {
            sequenceLength = 2;
        }
        else if ((lead & 0xF0U) == 0xE0U)
        {
            sequenceLength = 3;
        }
        else if ((lead & 0xF8U) == 0xF0U)
        {
            sequenceLength = 4;
        }
        else
        {
            return false;
        }

        if (index + sequenceLength > text.size())
        {
            return false;
        }
        for (std::size_t offset = 1; offset < sequenceLength; ++offset)
        {
            const unsigned char continuation = static_cast<unsigned char>(text[index + offset]);
            if ((continuation & 0xC0U) != 0x80U)
            {
                return false;
            }
        }

        index += sequenceLength;
    }

    return true;
}

bool ContainsEcho(
    const std::vector<DecodedEcho>& echoes,
    std::uint32_t                   messageType,
    std::string_view                substring)
{
    for (const DecodedEcho& echo : echoes)
    {
        if (echo.messageType == messageType && echo.text.find(substring) != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

struct GmDispatchFixture
{
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface;
    bahamut::map::ZoneRegistry                                zoneRegistry;
    bahamut::lua::LuaHost                                     host;
    bahamut::map::LuaHostMapRuntime                           luaRuntime;
    bahamut::map::SeededMapRuntime                            runtime;

    explicit GmDispatchFixture(std::uint16_t gmLevel, const std::filesystem::path& scriptsRoot = GmDispatchFixtureRoot())
    : characterInterface(MakeCharacter(gmLevel))
    , zoneRegistry(MakeZoneRegistry())
    , host(scriptsRoot)
    , luaRuntime(host)
    , runtime(zoneRegistry, luaRuntime)
    {
    }

    void LoadCommandsAndLogin(std::size_t commandCount = 6)
    {
        bahamut::map::GmCommandRegistryLoadResult load = runtime.LoadGmCommands(host);
        BAHAMUT_REQUIRE(load.succeeded, "gm dispatch fixture command load should succeed");
        BAHAMUT_REQUIRE(runtime.GmCommands().Size() == commandCount, "gm dispatch fixture should admit its commands");

        std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
        BAHAMUT_REQUIRE(login.has_value(), "gm dispatch fixture login packet should build");
        std::optional<std::vector<std::uint8_t>> loginBytes = MakeStream({ *login });
        BAHAMUT_REQUIRE(loginBytes.has_value(), "gm dispatch fixture login stream should build");

        bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
            runtime,
            runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
            *loginBytes);
        BAHAMUT_REQUIRE(result.Succeeded(), "gm dispatch fixture login should process");
    }

    [[nodiscard]] bahamut::map::MapRuntimeResult SendChat(std::string_view message)
    {
        std::optional<bahamut::protocol::SubPacket> chat = BuildChatMessagePacket(0x100, message);
        if (!chat.has_value())
        {
            bahamut::map::MapRuntimeResult failure;
            failure.error = bahamut::map::MapRuntimeError::PacketBuildFailed;
            return failure;
        }
        std::optional<std::vector<std::uint8_t>> chatBytes = MakeStream({ *chat });
        if (!chatBytes.has_value())
        {
            bahamut::map::MapRuntimeResult failure;
            failure.error = bahamut::map::MapRuntimeError::PacketBuildFailed;
            return failure;
        }
        return runtime.ProcessClientPacketStream(*chatBytes);
    }

    // One stream must preserve every embedded GM command.
    [[nodiscard]] bahamut::map::MapRuntimeResult SendChats(std::span<const std::string_view> messages)
    {
        std::vector<bahamut::protocol::SubPacket> packets;
        for (const std::string_view message : messages)
        {
            std::optional<bahamut::protocol::SubPacket> chat = BuildChatMessagePacket(0x100, message);
            if (!chat.has_value())
            {
                bahamut::map::MapRuntimeResult failure;
                failure.error = bahamut::map::MapRuntimeError::PacketBuildFailed;
                return failure;
            }
            packets.push_back(std::move(*chat));
        }

        std::optional<std::vector<std::uint8_t>> chatBytes = MakeStream(packets);
        if (!chatBytes.has_value())
        {
            bahamut::map::MapRuntimeResult failure;
            failure.error = bahamut::map::MapRuntimeError::PacketBuildFailed;
            return failure;
        }
        return runtime.ProcessClientPacketStream(*chatBytes);
    }
};

TEST_CASE("GM reloadGlobal reaches only files under globals", "[map][gm-command-dispatch]")
{
    // The shared fixture plus a command that passes its argument to reloadGlobal,
    // and one probe file in each of globals/ and quests/ that counts its runs.
    const bahamut::tests::harness::ProcessTempDirectory tempDirectory("gm_command_dispatch_tests", "TestReloadGlobalKeepsItsGlobalsReach");
    const std::filesystem::path&                        scriptsRoot = tempDirectory.Path();
    std::error_code                                     errorCode;
    std::filesystem::copy(GmDispatchFixtureRoot(), scriptsRoot, std::filesystem::copy_options::recursive, errorCode);
    REQUIRE(!errorCode);
    const auto writeScript = [&](const std::filesystem::path& relative, std::string_view text)
    {
        const std::filesystem::path path = scriptsRoot / relative;
        std::filesystem::create_directories(path.parent_path(), errorCode);
        REQUIRE(!errorCode);
        std::ofstream(path) << text;
    };
    writeScript(
        "commands/gm/reloadpath_cmd.lua",
        "local commandObject = {}\n"
        "commandObject.cmdprops = { permission = 0, parameters = 's' }\n"
        "function commandObject.onTrigger(player, path)\n"
        "    player:reloadGlobal(path)\n"
        "end\n"
        "return commandObject\n");
    writeScript("globals/reload_probe.lua", "reloadProbeRuns = (reloadProbeRuns or 0) + 1\n");
    writeScript("quests/reload_probe.lua", "reloadProbeRuns = (reloadProbeRuns or 0) + 1\n");

    GmDispatchFixture fixture(5, scriptsRoot);
    fixture.LoadCommandsAndLogin(7);

    // A file directly under globals/ reloads through the command.
    const double                         before   = fixture.host.GetGlobalNumber("reloadProbeRuns").value_or(0.0);
    const bahamut::map::MapRuntimeResult reloaded = fixture.SendChat("!reloadpath_cmd globals/reload_probe.lua");
    REQUIRE(reloaded.Succeeded());
    CHECK(fixture.host.GetGlobalNumber("reloadProbeRuns").value_or(0.0) == before + 1.0);

    // A quests file is outside reloadGlobal's reach: it must not run.
    static_cast<void>(fixture.SendChat("!reloadpath_cmd quests/reload_probe.lua"));
    CHECK(fixture.host.GetGlobalNumber("reloadProbeRuns").value_or(0.0) == before + 1.0);
}

TEST_CASE("GM dispatch denies a command below the permission tier without auditing", "[map][gm-command-dispatch]")
{
    GmDispatchFixture fixture(1);
    fixture.LoadCommandsAndLogin();

    std::optional<double> before = fixture.host.GetGlobalNumber("gmDispatchArgc");
    BAHAMUT_REQUIRE(!before.has_value(), "gm dispatch gate-denied setup should not have run good_cmd yet");

    bahamut::map::MapRuntimeResult result = fixture.SendChat("!good_cmd 42 hello");
    std::vector<DecodedEcho>       echoes = DecodeAllEchoes(result.clientSends);

    const std::optional<double> afterArgc = fixture.host.GetGlobalNumber("gmDispatchArgc");

    BAHAMUT_REQUIRE(result.Succeeded(), "gm dispatch gate-denied chat should process");
    BAHAMUT_REQUIRE(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystemError, "You do not have permission to use this command."), "gm dispatch below-tier should echo permission denial");
    BAHAMUT_REQUIRE(!afterArgc.has_value(), "gm dispatch below-tier should never call onTrigger");
    BAHAMUT_REQUIRE(fixture.characterInterface.db.callsMatching("INSERT INTO audit_gm").empty(), "gm dispatch below-tier should not audit a denied command");
}

TEST_CASE("GM dispatch allows a command at the exact permission tier", "[map][gm-command-dispatch]")
{
    GmDispatchFixture fixture(2);
    fixture.LoadCommandsAndLogin();

    bahamut::map::MapRuntimeResult result = fixture.SendChat("!good_cmd 42 hello");

    const std::optional<double>      argc = fixture.host.GetGlobalNumber("gmDispatchArgc");
    const std::optional<std::string> size = fixture.host.GetGlobalString("gmDispatchSize");

    BAHAMUT_REQUIRE(result.Succeeded(), "gm dispatch boundary chat should process");
    BAHAMUT_REQUIRE((argc.has_value() && *argc == 42.0), "gm dispatch boundary should call onTrigger with the parsed integer");
    BAHAMUT_REQUIRE((size.has_value() && *size == "hello"), "gm dispatch boundary should call onTrigger with the parsed string");
}

TEST_CASE("GM dispatch echoes Unknown command for an unknown command", "[map][gm-command-dispatch]")
{
    GmDispatchFixture fixture(5);
    fixture.LoadCommandsAndLogin();

    bahamut::map::MapRuntimeResult result = fixture.SendChat("!not_a_real_command");
    std::vector<DecodedEcho>       echoes = DecodeAllEchoes(result.clientSends);

    BAHAMUT_REQUIRE(result.Succeeded(), "gm dispatch unknown-command chat should process");
    BAHAMUT_REQUIRE(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystemError, "Unknown command."), "gm dispatch unknown command should echo unknown-command message");
}

TEST_CASE("GM help lists only the commands at or below the caller GM level", "[map][gm-command-dispatch]")
{
    {
        GmDispatchFixture fixture(2);
        fixture.LoadCommandsAndLogin();

        bahamut::map::MapRuntimeResult result = fixture.SendChat("!help");
        std::vector<DecodedEcho>       echoes = DecodeAllEchoes(result.clientSends);

        BAHAMUT_REQUIRE(result.Succeeded(), "gm dispatch help at level 2 should process");
        BAHAMUT_REQUIRE(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "!good_cmd is"), "gm dispatch help at level 2 should list good_cmd with its parameters");
        BAHAMUT_REQUIRE(!ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "!second_cmd"), "gm dispatch help at level 2 should not list second_cmd");
    }

    {
        GmDispatchFixture fixture(5);
        fixture.LoadCommandsAndLogin();

        bahamut::map::MapRuntimeResult result = fixture.SendChat("!help");
        std::vector<DecodedEcho>       echoes = DecodeAllEchoes(result.clientSends);

        BAHAMUT_REQUIRE(result.Succeeded(), "gm dispatch help at level 5 should process");
        BAHAMUT_REQUIRE(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "!good_cmd is"), "gm dispatch help at level 5 should list good_cmd");
        BAHAMUT_REQUIRE(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "!second_cmd"), "gm dispatch help at level 5 should list second_cmd");
    }
}

TEST_CASE("GM audit records a command only at or above the audit threshold", "[map][gm-command-dispatch]")
{
    const bahamut::map::MapSettings priorSettings = bahamut::map::ActiveMapSettings();

    bahamut::map::MapSettings threshold2 = priorSettings;
    threshold2.auditGmCmd                = 2;
    bahamut::map::SetActiveMapSettings(threshold2);

    {
        GmDispatchFixture fixture(2);
        fixture.LoadCommandsAndLogin();
        {
            fixture.characterInterface.db.onUpdate(
                "INSERT INTO audit_gm (date_time, gm_name, command, full_string) "
                "VALUES (NOW(3), ?, ?, ?) "
                "ON DUPLICATE KEY UPDATE command = VALUES(command), full_string = VALUES(full_string)",
                1);

            bahamut::map::MapRuntimeResult                                                       result = fixture.SendChat("!good_cmd 42 hello");
            const std::vector<bahamut::tests::harness::CharacterInterfaceDatabase::RecordedCall> auditCalls =
                fixture.characterInterface.db.callsMatching(
                    "INSERT INTO audit_gm (date_time, gm_name, command, full_string) "
                    "VALUES (NOW(3), ?, ?, ?) "
                    "ON DUPLICATE KEY UPDATE command = VALUES(command), full_string = VALUES(full_string)");

            BAHAMUT_REQUIRE(result.Succeeded(), "gm dispatch audit-threshold chat should process");
            BAHAMUT_REQUIRE(auditCalls.size() == 1, "gm dispatch audit threshold 2 should insert exactly once");
            BAHAMUT_REQUIRE((auditCalls.size() == 1 && ParamAs<std::string>(auditCalls[0].params[0]) == "Aldric"), "gm dispatch audit insert should bind the gm's character name");
            BAHAMUT_REQUIRE((auditCalls.size() == 1 && ParamAs<std::string>(auditCalls[0].params[1]) == "good_cmd"), "gm dispatch audit insert should bind the command name");
            BAHAMUT_REQUIRE((auditCalls.size() == 1 && ParamAs<std::string>(auditCalls[0].params[2]) == "!good_cmd 42 hello"), "gm dispatch audit insert should bind the raw command line");
        }
    }

    bahamut::map::MapSettings threshold3 = priorSettings;
    threshold3.auditGmCmd                = 3;
    bahamut::map::SetActiveMapSettings(threshold3);

    {
        GmDispatchFixture fixture(2);
        fixture.LoadCommandsAndLogin();
        {
            bahamut::map::MapRuntimeResult                                                       result = fixture.SendChat("!good_cmd 42 hello");
            const std::vector<bahamut::tests::harness::CharacterInterfaceDatabase::RecordedCall> auditCalls =
                fixture.characterInterface.db.callsMatching(
                    "INSERT INTO audit_gm (date_time, gm_name, command, full_string) "
                    "VALUES (NOW(3), ?, ?, ?) "
                    "ON DUPLICATE KEY UPDATE command = VALUES(command), full_string = VALUES(full_string)");
            BAHAMUT_REQUIRE(result.Succeeded(), "gm dispatch below-threshold chat should process");
            BAHAMUT_REQUIRE(auditCalls.empty(), "gm dispatch below-threshold command should not audit");
        }
    }

    bahamut::map::SetActiveMapSettings(priorSettings);
}

const bahamut::protocol::SubPacket* FindSetActorSpeed(
    const std::vector<bahamut::protocol::SubPacket>& packets)
{
    for (const bahamut::protocol::SubPacket& packet : packets)
    {
        if (packet.GameOpcode() == static_cast<std::uint16_t>(bahamut::protocol::MapServerOpcode::SetActorSpeed))
        {
            return &packet;
        }
    }
    return nullptr;
}

std::optional<float> ReadFloat32At(
    const bahamut::protocol::SubPacket& packet,
    std::size_t                         offset)
{
    if (offset > packet.payload.size())
    {
        return std::nullopt;
    }

    bahamut::protocol::ByteReader reader(
        std::span<const std::uint8_t>(packet.payload).subspan(offset));
    return reader.ReadFloat32();
}

TEST_CASE("GM speed command dispatches an absolute speed and a reset", "[map][gm-command-dispatch]")
{
    GmDispatchFixture fixture(5);
    fixture.LoadCommandsAndLogin();

    bahamut::map::MapRuntimeResult      setResult       = fixture.SendChat("!speed 50");
    const bahamut::map::MapSession*     sessionAfterSet = fixture.runtime.Sessions().GetSession(0x100);
    const bahamut::protocol::SubPacket* setSpeedPacket =
        FindSetActorSpeed(setResult.clientSends);

    BAHAMUT_REQUIRE(setResult.Succeeded(), "gm dispatch !speed 50 chat should process");
    BAHAMUT_REQUIRE((sessionAfterSet != nullptr && sessionAfterSet->speedMultiplier == 1.0F && sessionAfterSet->speedProfile.absoluteSpeed == 5.0F), "gm dispatch !speed 50 should retain an absolute wire speed of 5");
    BAHAMUT_REQUIRE(setSpeedPacket != nullptr, "gm dispatch !speed 50 should send SetActorSpeed");
    BAHAMUT_REQUIRE(ReadFloat32At(*setSpeedPacket, 0x00) == 0.0F, "gm dispatch !speed 50 should keep stop at 0");
    BAHAMUT_REQUIRE(ReadFloat32At(*setSpeedPacket, 0x08) == 5.0F, "gm dispatch !speed 50 should send walk 5");
    BAHAMUT_REQUIRE(ReadFloat32At(*setSpeedPacket, 0x10) == 5.0F, "gm dispatch !speed 50 should send run 5");
    BAHAMUT_REQUIRE(ReadFloat32At(*setSpeedPacket, 0x18) == 5.0F, "gm dispatch !speed 50 should send active 5");

    const auto  stopped       = fixture.SendChat("!speed 0");
    const auto* stoppedPacket = FindSetActorSpeed(stopped.clientSends);
    BAHAMUT_REQUIRE((stopped.Succeeded() && stoppedPacket != nullptr), "absolute zero must publish a stopped profile");
    BAHAMUT_REQUIRE((ReadFloat32At(*stoppedPacket, 0x08) == 0.0F && ReadFloat32At(*stoppedPacket, 0x10) == 0.0F && ReadFloat32At(*stoppedPacket, 0x18) == 0.0F), "zero stops every movement band");

    bahamut::map::MapRuntimeResult      resetResult       = fixture.SendChat("!speed reset");
    const bahamut::map::MapSession*     sessionAfterReset = fixture.runtime.Sessions().GetSession(0x100);
    const bahamut::protocol::SubPacket* resetSpeedPacket =
        FindSetActorSpeed(resetResult.clientSends);

    BAHAMUT_REQUIRE(resetResult.Succeeded(), "gm dispatch !speed reset chat should process");
    BAHAMUT_REQUIRE((sessionAfterReset != nullptr && sessionAfterReset->speedMultiplier == 1.0F && !sessionAfterReset->speedProfile.absoluteSpeed.has_value()), "gm dispatch !speed reset should reset the session multiplier to 1x");
    BAHAMUT_REQUIRE(resetSpeedPacket != nullptr, "gm dispatch !speed reset should send SetActorSpeed");
    BAHAMUT_REQUIRE(ReadFloat32At(*resetSpeedPacket, 0x00) == 0.0F, "gm dispatch !speed reset should restore stop 0");
    BAHAMUT_REQUIRE(ReadFloat32At(*resetSpeedPacket, 0x08) == 2.0F, "gm dispatch !speed reset should restore walk 2");
    BAHAMUT_REQUIRE(ReadFloat32At(*resetSpeedPacket, 0x10) == 5.0F, "gm dispatch !speed reset should restore run 5");
    BAHAMUT_REQUIRE(ReadFloat32At(*resetSpeedPacket, 0x18) == 5.0F, "gm dispatch !speed reset should restore active 5");
}

TEST_CASE("GM dispatch runs every queued command from one chat stream", "[map][gm-command-dispatch]")
{
    const bahamut::map::MapSettings priorSettings = bahamut::map::ActiveMapSettings();
    bahamut::map::MapSettings       threshold2    = priorSettings;
    threshold2.auditGmCmd                         = 2;
    bahamut::map::SetActiveMapSettings(threshold2);

    GmDispatchFixture fixture(5);
    fixture.LoadCommandsAndLogin();
    {
        fixture.characterInterface.db.onUpdate(
            "INSERT INTO audit_gm (date_time, gm_name, command, full_string) "
            "VALUES (NOW(3), ?, ?, ?) "
            "ON DUPLICATE KEY UPDATE command = VALUES(command), full_string = VALUES(full_string)",
            1);

        const std::vector<std::string_view> messages = { "!good_cmd 1 a", "!good_cmd 2 b" };
        bahamut::map::MapRuntimeResult      result   = fixture.SendChats(messages);

        const std::optional<double>      callCount = fixture.host.GetGlobalNumber("gmDispatchCallCount");
        const std::optional<double>      argc      = fixture.host.GetGlobalNumber("gmDispatchArgc");
        const std::optional<std::string> size      = fixture.host.GetGlobalString("gmDispatchSize");

        const std::vector<bahamut::tests::harness::CharacterInterfaceDatabase::RecordedCall> auditCalls =
            fixture.characterInterface.db.callsMatching(
                "INSERT INTO audit_gm (date_time, gm_name, command, full_string) "
                "VALUES (NOW(3), ?, ?, ?) "
                "ON DUPLICATE KEY UPDATE command = VALUES(command), full_string = VALUES(full_string)");

        BAHAMUT_REQUIRE(result.Succeeded(), "gm dispatch queued chat stream should process");
        BAHAMUT_REQUIRE((callCount.has_value() && *callCount == 2.0), "gm dispatch should run onTrigger for every queued command line, not just the last");
        BAHAMUT_REQUIRE((argc.has_value() && *argc == 2.0), "gm dispatch should end with the second command's args");
        BAHAMUT_REQUIRE((size.has_value() && *size == "b"), "gm dispatch should end with the second command's string arg");
        BAHAMUT_REQUIRE(auditCalls.size() == 2, "gm dispatch queued threshold audit should insert once per command");
    }

    bahamut::map::SetActiveMapSettings(priorSettings);
}

TEST_CASE("GM dispatch continues with later commands after a Lua error", "[map][gm-command-dispatch]")
{
    GmDispatchFixture fixture(5);
    fixture.LoadCommandsAndLogin();

    const std::vector<std::string_view> messages = { "!error_cmd", "!good_cmd 9 z" };
    bahamut::map::MapRuntimeResult      result   = fixture.SendChats(messages);
    std::vector<DecodedEcho>            echoes   = DecodeAllEchoes(result.clientSends);

    const std::optional<double>      argc = fixture.host.GetGlobalNumber("gmDispatchArgc");
    const std::optional<std::string> size = fixture.host.GetGlobalString("gmDispatchSize");

    BAHAMUT_REQUIRE(result.Succeeded(), "gm dispatch should survive a Lua error without killing the loop");
    BAHAMUT_REQUIRE(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystemError, "Command failed: "), "gm dispatch should echo the Lua error");
    BAHAMUT_REQUIRE((argc.has_value() && *argc == 9.0), "gm dispatch should still run the command after the error");
    BAHAMUT_REQUIRE((size.has_value() && *size == "z"), "gm dispatch should still pass args to the command after the error");
}

TEST_CASE("GM audit truncation backs off a UTF-8 sequence boundary", "[map][gm-command-dispatch]")
{
    const bahamut::map::MapSettings priorSettings = bahamut::map::ActiveMapSettings();
    bahamut::map::MapSettings       threshold2    = priorSettings;
    threshold2.auditGmCmd                         = 2;
    bahamut::map::SetActiveMapSettings(threshold2);

    GmDispatchFixture fixture(5);
    fixture.LoadCommandsAndLogin();
    {
        fixture.characterInterface.db.onUpdate(
            "INSERT INTO audit_gm (date_time, gm_name, command, full_string) "
            "VALUES (NOW(3), ?, ?, ?) "
            "ON DUPLICATE KEY UPDATE command = VALUES(command), full_string = VALUES(full_string)",
            1);

        // Byte 200 falls inside a two-byte U+00E9 sequence.
        std::string message = "!good_cmd  1 ";
        for (int i = 0; i < 100; ++i)
        {
            message += "\xC3\xA9";
        }

        bahamut::map::MapRuntimeResult result = fixture.SendChat(message);

        const std::vector<bahamut::tests::harness::CharacterInterfaceDatabase::RecordedCall> auditCalls =
            fixture.characterInterface.db.callsMatching(
                "INSERT INTO audit_gm (date_time, gm_name, command, full_string) "
                "VALUES (NOW(3), ?, ?, ?) "
                "ON DUPLICATE KEY UPDATE command = VALUES(command), full_string = VALUES(full_string)");

        BAHAMUT_REQUIRE(result.Succeeded(), "gm dispatch utf8-truncation chat should process");
        BAHAMUT_REQUIRE(auditCalls.size() == 1, "gm dispatch utf8-truncation should insert exactly once");
        {
            const std::string bound = ParamAs<std::string>(auditCalls[0].params[2]);
            BAHAMUT_REQUIRE(bound.size() <= 200U, "gm dispatch audit full_string bind must not exceed 200 bytes");
            BAHAMUT_REQUIRE(bound.size() < message.size(), "gm dispatch audit full_string bind should be truncated");
            BAHAMUT_REQUIRE(IsWellFormedUtf8(bound), "gm dispatch audit full_string bind must not split a UTF-8 sequence at the truncation boundary");
        }
    }

    bahamut::map::SetActiveMapSettings(priorSettings);
}

TEST_CASE("GM raw specifier receives the full command line", "[map][gm-command-dispatch]")
{
    GmDispatchFixture fixture(5);
    fixture.LoadCommandsAndLogin();

    bahamut::map::MapRuntimeResult result = fixture.SendChat("!raw_cmd somePlayer reason text");

    const std::optional<std::string> rawLine = fixture.host.GetGlobalString("gmDispatchRawLine");

    BAHAMUT_REQUIRE(result.Succeeded(), "gm dispatch raw-specifier chat should process");
    BAHAMUT_REQUIRE((rawLine.has_value() && *rawLine == "!raw_cmd somePlayer reason text"), "gm dispatch 'b' specifier should receive the raw line including the command name");
}

// Exercise roster dispatch through ProcessSessionBegin.
TEST_CASE("GM getPCInWorld resolves a player who logged in after the registry loaded", "[map][gm-command-dispatch]")
{
    GmDispatchFixture fixture(5);
    fixture.LoadCommandsAndLogin();

    bahamut::map::CharacterCore target = MakeCharacter(0);
    target.id                          = 0x200;
    target.name                        = "Limsatwo Test";
    fixture.characterInterface.db.AddCharacter(target);

    bahamut::map::MapRuntimeResult targetBegin =
        fixture.runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x200, true });
    const bahamut::map::MapSession* targetSession = fixture.runtime.Sessions().GetSession(0x200);
    BAHAMUT_REQUIRE(targetBegin.Succeeded(), "gm dispatch getpc target session should process");
    BAHAMUT_REQUIRE(targetSession != nullptr, "gm dispatch getpc target session should exist");
    const std::uint32_t targetActorId = targetSession->ActorId();

    bahamut::map::MapRuntimeResult result = fixture.SendChat("!getpc_cmd Limsatwo Test");

    const std::optional<double> wasNil =
        fixture.host.GetGlobalNumber("gmDispatchGetPcWasNil");
    const std::optional<double> actorId =
        fixture.host.GetGlobalNumber("gmDispatchGetPcActorId");

    BAHAMUT_REQUIRE(result.Succeeded(), "gm dispatch getpc chat should process");
    BAHAMUT_REQUIRE((wasNil.has_value() && *wasNil == 0.0), "gm dispatch getPCInWorld should resolve a player who logged in after the registry loaded");
    BAHAMUT_REQUIRE((actorId.has_value() && static_cast<std::uint32_t>(*actorId) == targetActorId), "gm dispatch getPCInWorld should return the live session's actor id");
}

TEST_CASE("GM getPCInWorld resolves the caller by name", "[map][gm-command-dispatch]")
{
    GmDispatchFixture           fixture(5);
    bahamut::map::CharacterCore self = MakeCharacter(5);
    self.name                        = "Limsatwo Test";
    fixture.characterInterface.db.AddCharacter(self);
    fixture.LoadCommandsAndLogin();

    const bahamut::map::MapSession* session = fixture.runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "gm dispatch getpc self session should exist");
    const std::uint32_t selfActorId = session->ActorId();

    bahamut::map::MapRuntimeResult result = fixture.SendChat("!getpc_cmd Limsatwo Test");

    const std::optional<double> wasNil =
        fixture.host.GetGlobalNumber("gmDispatchGetPcWasNil");
    const std::optional<double> actorId =
        fixture.host.GetGlobalNumber("gmDispatchGetPcActorId");

    BAHAMUT_REQUIRE(result.Succeeded(), "gm dispatch getpc self chat should process");
    BAHAMUT_REQUIRE((wasNil.has_value() && *wasNil == 0.0), "gm dispatch getPCInWorld should resolve the caller's own name");
    BAHAMUT_REQUIRE((actorId.has_value() && static_cast<std::uint32_t>(*actorId) == selfActorId), "gm dispatch getPCInWorld should return the caller's own actor id");
}

} // namespace

TEST_CASE("GM speed cap and Heavy precedence publish actual wire bands", "[map][player-speed][gm-command-dispatch]")
{
    using namespace bahamut::map;

    struct RestoreSettings
    {
        MapSettings previous = ActiveMapSettings();

        ~RestoreSettings()
        {
            SetActiveMapSettings(previous);
        }
    } restore;

    auto settings       = restore.previous;
    settings.baseSpeed  = 200.0;
    settings.mountSpeed = 90.0;
    SetActiveMapSettings(settings);
    GmDispatchFixture fixture(2);
    fixture.LoadCommandsAndLogin();
    auto* session = fixture.runtime.Sessions().GetSession(0x100U);
    REQUIRE(session != nullptr);
    REQUIRE(session->character.has_value());
    CHECK(session->speedProfile.run == 20.0F);
    const auto assertBands = [](const auto& result, const std::array<float, 4>& expected)
    {
        REQUIRE(result.Succeeded());
        const auto* packet = FindSetActorSpeed(result.clientSends);
        REQUIRE(packet != nullptr);
        for (std::size_t index = 0; index < expected.size(); ++index)
        {
            CHECK(ReadFloat32At(*packet, index * 8U) == expected[index]);
        }
    };
    assertBands(fixture.runtime.Movement().SetPlayerSpeedMultiplier(0x100U, 0x100U, 2.0F), { 0.0F, 10.2F, 25.5F, 25.5F });
    CHECK(session->speedProfile.run == 20.0F);
    CHECK(session->speedMultiplier == 2.0F);
    assertBands(fixture.runtime.Movement().SetPlayerSpeedMultiplier(0x100U, 0x100U, 1.0F), { 0.0F, 8.0F, 20.0F, 20.0F });
    assertBands(fixture.runtime.AddActorStatusEffect(0x100U, 0x100U, 228021U, 0U, 0U, 30U, 0U), { 0.0F, 6.4F, 16.0F, 16.0F });
    CHECK(session->speedProfile.run == 20.0F);
    assertBands(fixture.SendChat("!speed 255"), { 0.0F, 25.5F, 25.5F, 25.5F });
    CHECK(session->speedProfile.absoluteSpeed == 25.5F);
    CHECK(session->speedMultiplier == 1.0F);
}

TEST_CASE("GM reset selects configured mode and mount preserves its override", "[map][player-speed][gm-command-dispatch]")
{
    using namespace bahamut::map;

    struct RestoreSettings
    {
        MapSettings previous = ActiveMapSettings();

        ~RestoreSettings()
        {
            SetActiveMapSettings(previous);
        }
    } restore;

    auto settings       = restore.previous;
    settings.baseSpeed  = 100.0;
    settings.mountSpeed = 120.0;
    SetActiveMapSettings(settings);
    GmDispatchFixture fixture(2);
    fixture.LoadCommandsAndLogin();
    auto* session = fixture.runtime.Sessions().GetSession(0x100U);
    REQUIRE(session != nullptr);
    CHECK(session->speedProfile.run == 10.0F);
    const auto assertBands = [](const auto& result, const std::array<float, 4>& expected)
    {
        REQUIRE(result.Succeeded());
        const auto* packet = FindSetActorSpeed(result.clientSends);
        REQUIRE(packet != nullptr);
        for (std::size_t index = 0; index < expected.size(); ++index)
        {
            CHECK(ReadFloat32At(*packet, index * 8U) == expected[index]);
        }
    };
    assertBands(fixture.SendChat("!speed 50"), { 0.0F, 5.0F, 5.0F, 5.0F });
    assertBands(fixture.runtime.SetPlayerMountState(0x100U, kCharacterMountStateChocobo), { 0.0F, 5.0F, 5.0F, 5.0F });
    CHECK(session->speedProfile.absoluteSpeed == 5.0F);
    CHECK(session->speedProfile.run == 12.0F);
    assertBands(fixture.SendChat("!speed reset"), { 0.0F, 4.8F, 12.0F, 12.0F });
    CHECK_FALSE(session->speedProfile.absoluteSpeed.has_value());
    assertBands(fixture.runtime.SetPlayerMountState(0x100U, kCharacterMountStateNone), { 0.0F, 4.0F, 10.0F, 10.0F });
    assertBands(fixture.SendChat("!speed reset"), { 0.0F, 4.0F, 10.0F, 10.0F });
    CHECK(session->speedProfile.run == 10.0F);
}

namespace
{

// Production GM scripts and zones through the real Lua host.
struct GmSelectionApp
{
    bahamut::test::TestApplication           app{ bahamut::test::ProductionMapStaticData() };
    bahamut::test::PlayerSpec                spec;
    std::optional<bahamut::test::TestPlayer> player;

    explicit GmSelectionApp(std::uint16_t gmLevel)
    {
        spec.gmLevel = gmLevel;
        app.RegisterPlayer(spec);
        player.emplace(app, spec.sessionId);
    }

    [[nodiscard]] std::size_t ItemCount()
    {
        const auto* session = app.Runtime().Sessions().GetSession(spec.sessionId);
        std::size_t count   = 0;
        if (session != nullptr && session->character.has_value())
        {
            for (const auto& itemPackage : session->character->itemPackages)
            {
                count += itemPackage.items.size();
            }
        }
        return count;
    }
};

std::vector<DecodedEcho> DecodeViewEchoes(const std::vector<bahamut::test::ClientSendView>& sends)
{
    std::vector<DecodedEcho> echoes;
    for (const bahamut::test::ClientSendView& send : sends)
    {
        if (send.opcode != static_cast<std::uint16_t>(bahamut::protocol::MapServerOpcode::SendMessage) ||
            send.payload.size() < bahamut::protocol::map::kSendMessageTextOffset + 1)
        {
            continue;
        }
        DecodedEcho decoded;
        decoded.sender.assign(reinterpret_cast<const char*>(send.payload.data()));
        for (std::size_t index = 0; index < 4; ++index)
        {
            decoded.messageType |= static_cast<std::uint32_t>(
                                       send.payload[bahamut::protocol::map::kSendMessageTypeOffset + index])
                                   << (8 * index);
        }
        std::size_t end = bahamut::protocol::map::kSendMessageTextOffset;
        while (end < send.payload.size() && send.payload[end] != 0)
        {
            ++end;
        }
        decoded.text.assign(
            reinterpret_cast<const char*>(send.payload.data() + bahamut::protocol::map::kSendMessageTextOffset),
            end - bahamut::protocol::map::kSendMessageTextOffset);
        echoes.push_back(std::move(decoded));
    }
    return echoes;
}

bool EchoesCarryNoControlStart(const std::vector<DecodedEcho>& echoes)
{
    return std::none_of(echoes.begin(), echoes.end(), [](const DecodedEcho& echo)
                        {
                            return echo.text.find('\x02') != std::string::npos;
                        });
}

// [20,1051] and [8,974]: xivl-tools:docs/formats/fixed-control.md, Conditional
// initial registry lookup.
const std::string kLimsaPlaceSelection = std::string("\x02\x2E\x05\x15\xF2\x04\x1B\x03", 8);
const std::string kFixedPhraseMap      = std::string("\x02\x2E\x05\x09\xF2\x03\xCE\x03", 8);

} // namespace

TEST_CASE("GM zone accepts an auto-translate place selection", "[map][lua][gm][gm-command-dispatch]")
{
    GmSelectionApp fixture(2U);
    REQUIRE(fixture.player->Login().succeeded);
    REQUIRE(fixture.player->CurrentZoneId() == 131U);
    REQUIRE(fixture.player->CompleteZoneIn().succeeded);

    const auto result = fixture.player->SendChat("!zone " + kLimsaPlaceSelection);
    INFO(result.errorName);
    REQUIRE(result.succeeded);
    const auto echoes = DecodeViewEchoes(result.clientSends);
    CHECK(std::none_of(echoes.begin(), echoes.end(), [](const DecodedEcho& echo)
                       {
                           return echo.messageType == bahamut::protocol::map::kMessageTypeSystemError;
                       }));
    CHECK(fixture.player->CurrentZoneId() == 133U);
}

TEST_CASE("GM zone refuses a selection that is not a place", "[map][lua][gm][gm-command-dispatch]")
{
    GmSelectionApp fixture(2U);
    REQUIRE(fixture.player->Login().succeeded);

    const auto result = fixture.player->SendChat("!zone " + kFixedPhraseMap);
    REQUIRE(result.succeeded);
    const auto echoes = DecodeViewEchoes(result.clientSends);
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystemError, "Auto-translate selection [8,974] is not a place."));
    CHECK(EchoesCarryNoControlStart(echoes));
    CHECK(fixture.player->CurrentZoneId() == 131U);
}

TEST_CASE("GM zone takes a name with spaces and an optional position tail", "[map][lua][gm][gm-command-dispatch]")
{
    for (const char* line : { "!zone Limsa Lominsa", "!zone limsa_lominsa", "!zone \"Limsa Lominsa\"", "!zone Limsa Lominsa 10 20 30", "!zone \"Limsa Lominsa\" 10 20 30", "!zone 133 10 20 30" })
    {
        INFO(line);
        GmSelectionApp fixture(2U);
        REQUIRE(fixture.player->Login().succeeded);
        REQUIRE(fixture.player->CompleteZoneIn().succeeded);

        const auto result = fixture.player->SendChat(line);
        REQUIRE(result.succeeded);
        const auto echoes = DecodeViewEchoes(result.clientSends);
        CHECK(std::none_of(echoes.begin(), echoes.end(), [](const DecodedEcho& echo)
                           {
                               return echo.messageType == bahamut::protocol::map::kMessageTypeSystemError;
                           }));
        CHECK(fixture.player->CurrentZoneId() == 133U);
    }
}

TEST_CASE("GM zone names the candidate zones of a shared name", "[map][lua][gm][gm-command-dispatch]")
{
    GmSelectionApp fixture(2U);
    REQUIRE(fixture.player->Login().succeeded);
    REQUIRE(fixture.player->CompleteZoneIn().succeeded);

    for (const char* line : { "!zone Central Shroud", "!zone Central Shroud 1 2 3", "!zone \"Central Shroud\" 1 2 3" })
    {
        INFO(line);
        const auto result = fixture.player->SendChat(line);
        REQUIRE(result.succeeded);
        const auto echoes = DecodeViewEchoes(result.clientSends);
        REQUIRE(echoes.size() == 1U);
        CHECK(echoes[0].messageType == bahamut::protocol::map::kMessageTypeSystemError);
        CHECK(echoes[0].sender == "[zone] ");
        CHECK(echoes[0].text == "Zone \"Central Shroud\" matches IDs 150, 162, 164, 165, 166, 167, 168. Use an ID.");
        CHECK(fixture.player->CurrentZoneId() == 131U);
    }
}

TEST_CASE("GM zone refuses an incomplete position tail", "[map][lua][gm][gm-command-dispatch]")
{
    GmSelectionApp fixture(2U);
    REQUIRE(fixture.player->Login().succeeded);
    REQUIRE(fixture.player->CompleteZoneIn().succeeded);

    for (const char* line : { "!zone Central Shroud 1 2", "!zone 133 1 2", "!zone Limsa Lominsa 1", "!zone \"Limsa Lominsa\" 1 2" })
    {
        INFO(line);
        const auto result = fixture.player->SendChat(line);
        REQUIRE(result.succeeded);
        const auto echoes = DecodeViewEchoes(result.clientSends);
        REQUIRE(echoes.size() == 2U);
        CHECK(echoes[0].messageType == bahamut::protocol::map::kMessageTypeSystemError);
        CHECK(echoes[0].text == "Coordinates must be three finite numbers: x y z.");
        CHECK(echoes[1].text == "Usage: !zone <zone id or name> [x y z] | to:<shortcut> | locations");
        CHECK(fixture.player->CurrentZoneId() == 131U);
    }
}

TEST_CASE("GM controls are refused before Lua outside an a argument", "[map][lua][gm][gm-command-dispatch]")
{
    GmSelectionApp fixture(3U);
    REQUIRE(fixture.player->Login().succeeded);
    const std::size_t itemsBefore = fixture.ItemCount();

    const auto additem = fixture.player->SendChat("!additem " + kFixedPhraseMap);
    REQUIRE(additem.succeeded);
    const auto additemEchoes = DecodeViewEchoes(additem.clientSends);
    REQUIRE(additemEchoes.size() == 1U);
    CHECK(additemEchoes[0].messageType == bahamut::protocol::map::kMessageTypeSystemError);
    CHECK(additemEchoes[0].sender == "[additem] ");
    CHECK(additemEchoes[0].text == "This command does not accept auto-translate selections; type a name or ID.");
    CHECK(fixture.ItemCount() == itemsBefore);

    const auto malformed = fixture.player->SendChat("!zone " + std::string("\x02\x2E\x05\x15\xF2\x04\x1B\x04", 8));
    REQUIRE(malformed.succeeded);
    const auto malformedEchoes = DecodeViewEchoes(malformed.clientSends);
    REQUIRE(malformedEchoes.size() == 1U);
    CHECK(malformedEchoes[0].sender == "[zone] ");
    CHECK(malformedEchoes[0].text == "Unsupported auto-translate control.");
    CHECK(EchoesCarryNoControlStart(malformedEchoes));
    CHECK(fixture.player->CurrentZoneId() == 131U);
}

TEST_CASE("GM permission denial precedes control handling", "[map][lua][gm][gm-command-dispatch]")
{
    GmSelectionApp fixture(1U);
    REQUIRE(fixture.player->Login().succeeded);

    const auto result = fixture.player->SendChat("!zone " + kLimsaPlaceSelection);
    REQUIRE(result.succeeded);
    const auto echoes = DecodeViewEchoes(result.clientSends);
    REQUIRE(echoes.size() == 1U);
    CHECK(echoes[0].text == "You do not have permission to use this command.");
    CHECK(echoes[0].sender == "[zone] ");
    CHECK(fixture.player->CurrentZoneId() == 131U);
}

TEST_CASE("GM skiptutorial hands the opener off and a relog does not replay it", "[map][lua][gm][gm-command-dispatch]")
{
    constexpr std::uint32_t kSunderedSkies         = 110005U;
    constexpr std::uint32_t kSoulsGoneWild         = 110006U;
    constexpr std::uint32_t kCentralShroud         = 166U;
    constexpr std::uint32_t kGridaniaPublic        = 155U;
    constexpr std::uint32_t kPrivateAreaMasterPast = 2U;
    constexpr const char*   kOpeningDirector       = "OpeningDirector";

    bahamut::test::TestApplication app{ bahamut::test::ProductionMapStaticData() };
    bahamut::test::PlayerSpec      spec;
    spec.gmLevel = 3U;
    spec.zoneId  = kCentralShroud;
    bahamut::test::TestQuestSpec opener;
    opener.questId = kSunderedSkies;
    spec.quests.push_back(opener);
    app.RegisterPlayer(spec);
    bahamut::test::TestPlayer player(app, spec.sessionId);
    REQUIRE(player.Login().succeeded);
    REQUIRE(player.CompleteZoneIn().succeeded);
    CHECK(player.HasQuest(kSunderedSkies));
    CHECK(player.FindDirector(kOpeningDirector) != 0U);

    const auto result = player.SendChat("!skiptutorial");
    INFO(result.errorName);
    REQUIRE(result.succeeded);
    // A refusal or script error arrives as a chat echo; show it with a failure.
    for (const auto& echo : DecodeViewEchoes(result.clientSends))
    {
        UNSCOPED_INFO("reply: " << echo.text);
    }
    CHECK_FALSE(player.HasQuest(kSunderedSkies));
    CHECK(player.HasQuest(kSoulsGoneWild));
    CHECK(player.CurrentZoneId() == kGridaniaPublic);
    CHECK(player.CurrentPrivateAreaType() == kPrivateAreaMasterPast);

    // The opening zone's director record stays with that zone, as after the
    // opener's own onLeave. The saved character comes back in the opening zone,
    // where the login hook replays an opener it still finds in the journal.
    const auto* session = app.Runtime().Sessions().GetSession(spec.sessionId);
    REQUIRE(session != nullptr);
    REQUIRE(session->character.has_value());
    bahamut::map::CharacterCore saved = *session->character;
    saved.id                          = spec.sessionId + 0x100U;
    saved.name                        = "SkipTutorialRelog";
    saved.currentZoneId               = kCentralShroud;
    saved.currentPrivateArea.reset();
    saved.currentPrivateAreaType = 0U;
    app.RegisterCharacter(std::move(saved));

    bahamut::test::TestPlayer relogged(app, spec.sessionId + 0x100U);
    REQUIRE(relogged.Login().succeeded);
    CHECK_FALSE(relogged.HasQuest(kSunderedSkies));
    CHECK(relogged.HasQuest(kSoulsGoneWild));
    CHECK(relogged.FindDirector(kOpeningDirector) == 0U);
}

TEST_CASE("GM quest reset to a phase replaces the progress of an active quest", "[map][lua][gm][gm-command-dispatch]")
{
    constexpr std::uint32_t kSoulsGoneWild = 110006U;

    bahamut::test::TestApplication app{ bahamut::test::ProductionMapStaticData() };
    bahamut::test::PlayerSpec      spec;
    spec.gmLevel = 3U;
    app.RegisterPlayer(spec);
    bahamut::test::TestPlayer player(app, spec.sessionId);
    REQUIRE(player.Login().succeeded);
    REQUIRE(player.CompleteZoneIn().succeeded);

    const auto reset = [&player](const char* line)
    {
        const auto result = player.SendChat(line);
        REQUIRE(result.succeeded);
        const auto echoes = DecodeViewEchoes(result.clientSends);
        REQUIRE_FALSE(echoes.empty());
        return echoes.back().text;
    };

    const std::string progVar    = bahamut::map::BuildQuestProgVarName(kSoulsGoneWild);
    const std::string counterVar = bahamut::map::BuildQuestCounterVarName(kSoulsGoneWild, 0U);
    const auto        markerVar  = bahamut::map::BuildQuestTransitionMarkerName(kSoulsGoneWild, "gm:questreset");
    REQUIRE(markerVar.has_value());

    INFO(reset("!quest reset Souls_Gone_Wild 5"));
    REQUIRE(player.HasQuest(kSoulsGoneWild));
    REQUIRE(player.QuestPhase(kSoulsGoneWild) == 5U);
    REQUIRE(player.GetCharVar(progVar) == 5);
    // Every reset names the same milestone, so the marker the first one left
    // is saved when the next one clears and transitions in a single call.
    REQUIRE(player.GetCharVar(*markerVar) == 1);

    // Progress made on the way: a later step and a counter.
    player.SeedCharVar(progVar, 30);
    player.SeedCharVar(counterVar, 3);

    const std::string text = reset("!quest reset Souls_Gone_Wild 10");
    INFO(text);
    CHECK(player.HasQuest(kSoulsGoneWild));
    CHECK(player.QuestPhase(kSoulsGoneWild) == 10U);
    CHECK(player.GetCharVar(progVar) == 10);
    CHECK(player.GetCharVar(counterVar) == 0);
    CHECK(text.find("requested it at phase 10") != std::string::npos);
    CHECK(player.GetCharVar(*markerVar) == 1);

    // The same phase again: Prog and the marker are both set, and the reset
    // still grants it.
    const std::string again = reset("!quest reset Souls_Gone_Wild 10");
    INFO(again);
    CHECK(player.QuestPhase(kSoulsGoneWild) == 10U);
    CHECK(player.GetCharVar(progVar) == 10);
    CHECK(again.find("requested it at phase 10") != std::string::npos);
}

namespace
{

// Two logged-in players on one map process, the second holding Souls Gone
// Wild at phase 10, driven through the production GM scripts.
struct GmTargetApp
{
    static constexpr std::uint32_t kSoulsGoneWild = 110006U;
    static constexpr std::uint32_t kTargetId      = 0x200U;

    bahamut::test::TestApplication           app{ bahamut::test::ProductionMapStaticData() };
    bahamut::test::PlayerSpec                callerSpec;
    bahamut::test::PlayerSpec                targetSpec;
    std::optional<bahamut::test::TestPlayer> caller;
    std::optional<bahamut::test::TestPlayer> target;

    GmTargetApp()
    {
        callerSpec.gmLevel   = 3U;
        targetSpec.sessionId = kTargetId;
        targetSpec.name      = "Targetee";
        bahamut::test::TestQuestSpec held;
        held.questId      = kSoulsGoneWild;
        held.currentPhase = 10U;
        targetSpec.quests.push_back(held);
        app.RegisterPlayer(callerSpec);
        app.RegisterPlayer(targetSpec);
        caller.emplace(app, callerSpec.sessionId);
        target.emplace(app, targetSpec.sessionId);
        REQUIRE(caller->Login().succeeded);
        REQUIRE(caller->CompleteZoneIn().succeeded);
        REQUIRE(target->Login().succeeded);
        REQUIRE(target->CompleteZoneIn().succeeded);
    }

    // The caller's chat replies, in order.
    [[nodiscard]] std::vector<DecodedEcho> Run(const std::string& line)
    {
        const auto result = caller->SendChat(line);
        INFO(line << " -> " << result.errorName);
        REQUIRE(result.succeeded);
        return DecodeViewEchoes(result.clientSends);
    }

    [[nodiscard]] std::optional<std::uint32_t> LocalVar(std::uint32_t sessionId, const std::string& name)
    {
        const auto* session = app.Runtime().Sessions().GetSession(sessionId);
        REQUIRE(session != nullptr);
        const auto found = session->localVars.find(name);
        return found == session->localVars.end() ? std::nullopt : std::optional<std::uint32_t>(found->second);
    }
};

// The stored value of a character variable, if the row exists.
std::optional<std::int32_t> StoredCharVar(std::uint32_t characterId, const std::string& name)
{
    auto row = bahamut::db::PreparedStmt("SELECT value FROM chara_vars WHERE character_id=? AND name=?", characterId, name);
    if (!row || !row->Next())
    {
        return std::nullopt;
    }
    return row->Get<std::int32_t>("value");
}

std::uint32_t StoredQuestFlags(std::uint32_t characterId, std::uint32_t questId)
{
    auto row = bahamut::db::PreparedStmt("SELECT quest_flags FROM chara_quest_scenario WHERE character_id=? AND quest_id=?", characterId, questId);
    REQUIRE(row);
    REQUIRE(row->Next());
    return row->Get<std::uint32_t>("quest_flags");
}

} // namespace

TEST_CASE("GM setvar writes the named player and leaves the caller alone", "[map][lua][gm][gm-command-dispatch]")
{
    GmTargetApp fixture;

    const auto echoes = fixture.Run("!setvar GmTargetVar 7 Targetee");
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "Requested character variable 'GmTargetVar' = 7 for Targetee."));
    CHECK(fixture.target->GetCharVar("GmTargetVar") == 7);
    CHECK(StoredCharVar(GmTargetApp::kTargetId, "GmTargetVar") == 7);
    CHECK(fixture.caller->GetCharVar("GmTargetVar") == 0);
    CHECK_FALSE(StoredCharVar(fixture.callerSpec.sessionId, "GmTargetVar").has_value());
}

TEST_CASE("GM setvar naming the caller or nobody keeps the caller's own write", "[map][lua][gm][gm-command-dispatch]")
{
    GmTargetApp fixture;

    CHECK(ContainsEcho(fixture.Run("!setvar GmOwnVar 3"), bahamut::protocol::map::kMessageTypeSystem, "for Aldric."));
    CHECK(fixture.caller->GetCharVar("GmOwnVar") == 3);

    CHECK(ContainsEcho(fixture.Run("!setvar GmNamedSelfVar 4 Aldric"), bahamut::protocol::map::kMessageTypeSystem, "for Aldric."));
    CHECK(fixture.caller->GetCharVar("GmNamedSelfVar") == 4);
    CHECK(fixture.target->GetCharVar("GmNamedSelfVar") == 0);

    const auto refused = fixture.Run("!setvar GmNobodyVar 5 Nobody");
    CHECK(ContainsEcho(refused, bahamut::protocol::map::kMessageTypeSystemError, "Nobody is not on this map process."));
    CHECK(fixture.caller->GetCharVar("GmNobodyVar") == 0);
    CHECK(fixture.target->GetCharVar("GmNobodyVar") == 0);
}

TEST_CASE("GM setlocalvar writes the named player's session", "[map][lua][gm][gm-command-dispatch]")
{
    GmTargetApp fixture;

    const auto echoes = fixture.Run("!setlocalvar GmLocal 9 Targetee");
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "Requested local variable 'GmLocal' = 9 for Targetee."));
    CHECK(fixture.LocalVar(GmTargetApp::kTargetId, "GmLocal") == 9U);
    CHECK_FALSE(fixture.LocalVar(fixture.callerSpec.sessionId, "GmLocal").has_value());
}

TEST_CASE("GM quest set writes another player's flag and counter", "[map][lua][gm][gm-command-dispatch]")
{
    GmTargetApp             fixture;
    constexpr std::uint32_t quest = GmTargetApp::kSoulsGoneWild;

    const auto flag = fixture.Run("!quest set Souls_Gone_Wild flag3 1 Targetee");
    CHECK(ContainsEcho(flag, bahamut::protocol::map::kMessageTypeSystem, "flag3 = 1 for Targetee."));
    CHECK(fixture.target->QuestFlag(quest, 3));
    CHECK((StoredQuestFlags(GmTargetApp::kTargetId, quest) & 0x8U) != 0U);

    const auto counter = fixture.Run("!quest set Souls_Gone_Wild counter1 4 Targetee");
    CHECK(ContainsEcho(counter, bahamut::protocol::map::kMessageTypeSystem, "counter1 = 4 for Targetee."));
    CHECK(fixture.target->QuestCounter(quest, 1) == 4U);
    CHECK(StoredCharVar(GmTargetApp::kTargetId, bahamut::map::BuildQuestCounterVarName(quest, 1U)) == 4);

    const auto cleared = fixture.Run("!quest set Souls_Gone_Wild flag3 0 Targetee");
    CHECK(ContainsEcho(cleared, bahamut::protocol::map::kMessageTypeSystem, "flag3 = 0 for Targetee."));
    CHECK_FALSE(fixture.target->QuestFlag(quest, 3));
    CHECK(fixture.target->QuestPhase(quest) == 10U);
    CHECK_FALSE(fixture.caller->HasQuest(quest));
}

TEST_CASE("GM quest commands refuse an unknown player and a non-holder", "[map][lua][gm][gm-command-dispatch]")
{
    GmTargetApp             fixture;
    constexpr std::uint32_t quest = GmTargetApp::kSoulsGoneWild;

    const auto unknown = fixture.Run("!quest set Souls_Gone_Wild flag1 1 Nobody");
    CHECK(ContainsEcho(unknown, bahamut::protocol::map::kMessageTypeSystemError, "Nobody is not on this map process."));

    // The caller holds nothing, so naming the caller is a non-holder refusal.
    const auto self = fixture.Run("!quest get Souls_Gone_Wild phase Aldric");
    CHECK(ContainsEcho(self, bahamut::protocol::map::kMessageTypeSystemError, "Aldric does not hold quest"));
    CHECK_FALSE(fixture.target->QuestFlag(quest, 1));
    CHECK_FALSE(fixture.caller->HasQuest(quest));
}

TEST_CASE("GM quest get reads another player's held quest", "[map][lua][gm][gm-command-dispatch]")
{
    GmTargetApp             fixture;
    constexpr std::uint32_t quest = GmTargetApp::kSoulsGoneWild;
    fixture.target->SeedCharVar(bahamut::map::BuildQuestCounterVarName(quest, 2U), 6);

    CHECK(ContainsEcho(fixture.Run("!quest get Souls_Gone_Wild phase Targetee"), bahamut::protocol::map::kMessageTypeSystem, "phase: 10"));
    CHECK(ContainsEcho(fixture.Run("!quest get Souls_Gone_Wild counter2 Targetee"), bahamut::protocol::map::kMessageTypeSystem, "counter2: 6"));
    CHECK(ContainsEcho(fixture.Run("!quest get Souls_Gone_Wild flag0 Targetee"), bahamut::protocol::map::kMessageTypeSystem, "flag0: 0"));
}

TEST_CASE("GM getlocalvars lists another player's local variables", "[map][lua][gm][gm-command-dispatch]")
{
    GmTargetApp fixture;
    fixture.target->SeedLocalVar("GmListed", 12U);

    const auto echoes = fixture.Run("!getlocalvars Targetee");
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "Targetee's local variables: "));
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "GmListed = 12"));
}

TEST_CASE("GM geteffects lists another player's status effects", "[map][lua][gm][gm-command-dispatch]")
{
    GmTargetApp             fixture;
    constexpr std::uint32_t kRegenStorageId = 223180U;
    REQUIRE(fixture.target->AddStatusEffect(kRegenStorageId, 100U, 30U, 3U, 1U).succeeded);

    const auto echoes = fixture.Run("!geteffects Targetee");
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "Targetee's status effects: 1"));
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "Effect 223180 (status "));
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "tier 1, magnitude 100"));

    CHECK(ContainsEcho(fixture.Run("!geteffects"), bahamut::protocol::map::kMessageTypeSystem, "Aldric has no status effects."));
}

TEST_CASE("GM writes reach a named player who is also the selected target", "[map][lua][gm][gm-command-dispatch]")
{
    GmTargetApp             fixture;
    constexpr std::uint32_t quest = GmTargetApp::kSoulsGoneWild;
    const auto*             held  = fixture.app.Runtime().Sessions().GetSession(GmTargetApp::kTargetId);
    REQUIRE((held != nullptr && held->character.has_value()));
    fixture.app.Runtime().Sessions().GetSession(fixture.callerSpec.sessionId)->currentTarget = held->character->id;

    const auto var = fixture.Run("!setvar GmCursorVar 7 Targetee");
    CHECK(ContainsEcho(var, bahamut::protocol::map::kMessageTypeSystem, "Requested character variable 'GmCursorVar' = 7 for Targetee."));
    CHECK(fixture.target->GetCharVar("GmCursorVar") == 7);
    CHECK(fixture.caller->GetCharVar("GmCursorVar") == 0);

    const auto flag = fixture.Run("!quest set Souls_Gone_Wild flag3 1 Targetee");
    CHECK(ContainsEcho(flag, bahamut::protocol::map::kMessageTypeSystem, "flag3 = 1 for Targetee."));
    CHECK(fixture.target->QuestFlag(quest, 3));
}

TEST_CASE("GM quest set completion packets go to the named player", "[map][lua][gm][gm-command-dispatch]")
{
    GmTargetApp             fixture;
    constexpr std::uint32_t quest = GmTargetApp::kSoulsGoneWild;
    // The quest's canCompleteQuest reads this step.
    fixture.target->SeedCharVar(bahamut::map::BuildQuestProgVarName(quest), 105);

    const auto result = fixture.caller->SendChat("!quest set Souls_Gone_Wild flag3 1 Targetee");
    REQUIRE(result.succeeded);
    std::size_t completions = 0;
    for (const bahamut::test::ClientSendView& send : result.clientSends)
    {
        if (send.opcode == static_cast<std::uint16_t>(bahamut::protocol::MapServerOpcode::UserData))
        {
            ++completions;
            CHECK(send.targetId == GmTargetApp::kTargetId);
        }
    }
    CHECK(completions > 0U);
}

TEST_CASE("GM geteffects lists the live effects of a selected mob", "[map][lua][gm][gm-command-dispatch]")
{
    constexpr std::uint32_t kMobId          = 0x40001001U;
    constexpr std::uint32_t kRegenStorageId = 223180U;

    GmTargetApp fixture;
    auto*       callerSession = fixture.app.Runtime().Sessions().GetSession(fixture.callerSpec.sessionId);
    REQUIRE(callerSession != nullptr);
    auto& mob      = fixture.app.Runtime().Mobs().GetOrCreate(kMobId);
    mob.zoneId     = callerSession->zoneId;
    const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                    std::chrono::system_clock::now().time_since_epoch())
                                                    .count());
    REQUIRE(mob.statusEffects.Add(bahamut::map::StatusEffect::FromCharacterRow({ kRegenStorageId, 60U, 100U, 0U, 1U, 0U }, now)) ==
            bahamut::map::AddResult::Applied);
    callerSession->currentTarget = kMobId;

    const auto echoes = fixture.Run("!geteffects");
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "'s status effects: 1"));
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "Effect 223180 (status "));
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "tier 1, magnitude 100"));
}

TEST_CASE("GM writes reach a named player who is the trade partner", "[map][lua][gm][gm-command-dispatch]")
{
    GmTargetApp fixture;
    auto*       callerSession = fixture.app.Runtime().Sessions().GetSession(fixture.callerSpec.sessionId);
    const auto* held          = fixture.app.Runtime().Sessions().GetSession(GmTargetApp::kTargetId);
    REQUIRE((callerSession != nullptr && held != nullptr));
    bahamut::map::MapTradeTransactionState trade;
    trade.relationGroupId                 = 1U;
    trade.hostActorId                     = callerSession->ActorId();
    trade.otherActorId                    = held->ActorId();
    trade.otherTraderActorId              = held->ActorId();
    callerSession->activeTradeTransaction = trade;

    const auto echoes = fixture.Run("!setvar GmTradeVar 7 Targetee");
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "Requested character variable 'GmTradeVar' = 7 for Targetee."));
    CHECK(fixture.target->GetCharVar("GmTradeVar") == 7);
    CHECK(fixture.caller->GetCharVar("GmTradeVar") == 0);
}

TEST_CASE("GM checkinstance reports another player's content state", "[map][lua][gm][gm-command-dispatch]")
{
    GmTargetApp fixture;
    auto*       held = fixture.app.Runtime().Sessions().GetSession(GmTargetApp::kTargetId);
    REQUIRE((held != nullptr && held->character.has_value()));
    held->currentContentGroupId             = 7U;
    held->character->currentPrivateArea     = "gmTestArea";
    held->character->currentPrivateAreaType = 2U;

    const auto echoes = fixture.Run("!checkinstance Targetee");
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "Targetee: content group 7, private area gmTestArea (type 2), zone "));
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "No director was found for this content."));
}

TEST_CASE("GM quest set on a player holding a quest outcome settles it first", "[map][lua][gm][gm-command-dispatch]")
{
    GmTargetApp             fixture;
    constexpr std::uint32_t quest = GmTargetApp::kSoulsGoneWild;
    auto*                   held  = fixture.app.Runtime().Sessions().GetSession(GmTargetApp::kTargetId);
    REQUIRE((held != nullptr && held->character.has_value()));
    const auto row = std::find_if(held->character->scenarioQuests.begin(), held->character->scenarioQuests.end(), [](const auto& entry)
                                  {
                                      return (entry.questId & bahamut::map::kCharacterScenarioQuestIdMask) == quest;
                                  });
    REQUIRE(row != held->character->scenarioQuests.end());
    const std::uint32_t packedQuestId = row->PackedQuestId();
    held->questOutcomeReload          = bahamut::map::QuestOutcomeReload{ quest, true, *row };

    const auto result = fixture.caller->SendChat("!quest set Souls_Gone_Wild flag3 1 Targetee");
    REQUIRE(result.succeeded);
    CHECK_FALSE(fixture.app.Runtime().Sessions().GetSession(GmTargetApp::kTargetId)->questOutcomeReload.has_value());
    CHECK(fixture.target->QuestFlag(quest, 3));

    // The acceptance application republishes the journal slot; it goes to the target.
    std::size_t journalUpdates = 0;
    for (const bahamut::test::ClientSendView& send : result.clientSends)
    {
        const bool journal = send.opcode == static_cast<std::uint16_t>(bahamut::protocol::MapServerOpcode::SetActorProperty) &&
                             send.sourceId == GmTargetApp::kTargetId && send.payload.size() > 0x09U && send.payload[1] == 0x04U &&
                             (static_cast<std::uint32_t>(send.payload[0x06]) | (static_cast<std::uint32_t>(send.payload[0x07]) << 8U) |
                              (static_cast<std::uint32_t>(send.payload[0x08]) << 16U) | (static_cast<std::uint32_t>(send.payload[0x09]) << 24U)) == packedQuestId;
        if (journal)
        {
            ++journalUpdates;
            CHECK(send.targetId == GmTargetApp::kTargetId);
        }
    }
    CHECK(journalUpdates > 0U);
}

namespace
{

constexpr std::uint32_t kOffProcessMemberId = 0x777U;

void SetParty(bahamut::map::MapSession& session, std::uint32_t ownerActorId, std::vector<std::uint32_t> members)
{
    bahamut::map::MapPartyState party;
    party.groupId        = 0x8000000012345678ULL;
    party.ownerActorId   = ownerActorId;
    party.memberActorIds = std::move(members);
    session.currentParty = std::move(party);
}

// The caller leads a party of itself, the second player and an actor id no
// session on this process holds. Both players hold the roster.
struct GmPartyApp : GmTargetApp
{
    GmPartyApp()
    {
        auto& callerSession               = Session(callerSpec.sessionId);
        auto& targetSession               = Session(kTargetId);
        callerSession.character->gmLevel  = 4U;
        callerSession.character->position = { 1.000, 2.000, 3.000, 0.500 };
        targetSession.character->position = { 50.000, 60.000, 70.000, 1.000 };
        const std::vector<std::uint32_t> members{ callerSession.character->id, kTargetId, kOffProcessMemberId };
        SetParty(callerSession, callerSession.character->id, members);
        SetParty(targetSession, callerSession.character->id, members);
    }

    [[nodiscard]] bahamut::map::MapSession& Session(std::uint32_t sessionId)
    {
        auto* session = app.Runtime().Sessions().GetSession(sessionId);
        REQUIRE((session != nullptr && session->character.has_value()));
        return *session;
    }

    // The whole runtime result, which carries the requests sent to the world.
    [[nodiscard]] bahamut::map::MapRuntimeResult RunRaw(const std::string& line)
    {
        const auto chat = BuildChatMessagePacket(callerSpec.sessionId, line);
        REQUIRE(chat.has_value());
        const auto bytes = MakeStream({ *chat });
        REQUIRE(bytes.has_value());
        return app.Runtime().ProcessClientPacketStream(*bytes);
    }
};

} // namespace

TEST_CASE("GM bringparty moves a local member and reports an off-process actor id", "[map][lua][gm][gm-command-dispatch]")
{
    GmPartyApp fixture;

    const auto echoes = fixture.Run("!bringparty");
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "Requested moving Targetee to Aldric."));
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystemError, "0x777 is not on this map process."));
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "Requested 1 moves, refused 1."));
    const auto& moved = fixture.Session(GmTargetApp::kTargetId).character->position;
    CHECK((moved.x == 1.0 && moved.y == 2.0 && moved.z == 3.0));
}

TEST_CASE("GM getPartyRoster reads another player's party and none for a content-only party", "[map][lua][gm][gm-command-dispatch]")
{
    GmPartyApp fixture;
    SetParty(fixture.Session(GmTargetApp::kTargetId), GmTargetApp::kTargetId, { GmTargetApp::kTargetId, 0x888U });

    const auto other = fixture.Run("!bringparty Targetee");
    CHECK(ContainsEcho(other, bahamut::protocol::map::kMessageTypeSystem, "Requested moving Targetee to Aldric."));
    CHECK(ContainsEcho(other, bahamut::protocol::map::kMessageTypeSystemError, "0x888 is not on this map process."));
    CHECK_FALSE(ContainsEcho(other, bahamut::protocol::map::kMessageTypeSystemError, "0x777"));

    fixture.Session(fixture.callerSpec.sessionId).currentParty->isLocalContentBoundary = true;
    CHECK(ContainsEcho(fixture.Run("!bringparty"), bahamut::protocol::map::kMessageTypeSystemError, "Aldric is not in a party."));
}

TEST_CASE("GM partystate hp applies to a local member and reports the rest", "[map][lua][gm][gm-command-dispatch]")
{
    GmPartyApp fixture;
    REQUIRE(fixture.target->HpMax() > 7U);

    const auto echoes = fixture.Run("!partystate hp 7");
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "Requested Targetee's HP set to 7."));
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "Requested Aldric's HP set to 7."));
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystemError, "0x777 is not on this map process."));
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "Requested 2, refused 1."));
    CHECK(fixture.target->Hp() == 7U);
    CHECK(fixture.caller->Hp() == 7U);

    const auto refused = fixture.Run("!partystate hp -3");
    CHECK(ContainsEcho(refused, bahamut::protocol::map::kMessageTypeSystemError, "HP must be a whole number of at least 0"));
    CHECK(fixture.target->Hp() == 7U);
}

TEST_CASE("GM party form records the invite requests", "[map][lua][gm][gm-command-dispatch]")
{
    GmPartyApp fixture;

    const auto result = fixture.RunRaw("!party form Aldric | Targetee | Third Person");
    REQUIRE(result.Succeeded());
    std::vector<std::string> invited;
    for (const auto& send : result.backendSends)
    {
        if (const auto* invite = std::get_if<bahamut::ipc::PartyInvite>(&send))
        {
            CHECK(invite->sessionId == fixture.callerSpec.sessionId);
            CHECK(invite->command == bahamut::ipc::kPartyInviteByNameCommand);
            invited.push_back(invite->name);
        }
    }
    CHECK(invited == std::vector<std::string>{ "Targetee", "Third Person" });

    const auto echoes = DecodeAllEchoes(result.clientSends);
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "Requested a party invite to Third Person."));
    CHECK(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "Requested 2 invites. Each member must still accept."));
    CHECK_FALSE(ContainsEcho(echoes, bahamut::protocol::map::kMessageTypeSystem, "formed"));

    const auto other = fixture.RunRaw("!party form Targetee | Third Person");
    CHECK(ContainsEcho(DecodeAllEchoes(other.clientSends), bahamut::protocol::map::kMessageTypeSystemError, "the leader must be Aldric."));
    CHECK(other.backendSends.empty());
}

TEST_CASE("GM party form refuses a GM below level 4", "[map][lua][gm][gm-command-dispatch]")
{
    GmPartyApp fixture;
    fixture.Session(fixture.callerSpec.sessionId).character->gmLevel = 3U;

    const auto result = fixture.RunRaw("!party form Aldric | Targetee");
    CHECK(ContainsEcho(DecodeAllEchoes(result.clientSends), bahamut::protocol::map::kMessageTypeSystemError, "form needs GM level 4."));
    CHECK(result.backendSends.empty());
}

TEST_CASE("GM party commands reach a roster member who is also the selected target", "[map][lua][gm][gm-command-dispatch]")
{
    GmPartyApp fixture;
    fixture.Session(fixture.callerSpec.sessionId).currentTarget = GmTargetApp::kTargetId;
    REQUIRE(fixture.target->HpMax() > 9U);

    const auto brought = fixture.Run("!bringparty");
    CHECK(ContainsEcho(brought, bahamut::protocol::map::kMessageTypeSystem, "Requested moving Targetee to Aldric."));
    CHECK(fixture.Session(GmTargetApp::kTargetId).character->position.x == 1.0);

    CHECK(ContainsEcho(fixture.Run("!partystate hp 9"), bahamut::protocol::map::kMessageTypeSystem, "Requested Targetee's HP set to 9."));
    CHECK(fixture.target->Hp() == 9U);
    CHECK(ContainsEcho(fixture.Run("!partystate raise"), bahamut::protocol::map::kMessageTypeSystemError, "Targetee is not dead."));
    CHECK(ContainsEcho(fixture.Run("!partystate effect 223180 100 30 1 3"), bahamut::protocol::map::kMessageTypeSystem, "Requested effect 223180 on Targetee."));
    CHECK(ContainsEcho(fixture.Run("!geteffects Targetee"), bahamut::protocol::map::kMessageTypeSystem, "Effect 223180 (status "));
    CHECK(ContainsEcho(fixture.Run("!partystate deleffect 223180"), bahamut::protocol::map::kMessageTypeSystem, "Requested removing effect 223180 from Targetee."));
}

// A knocked out player on this process reads dead, not alive.
TEST_CASE("GM partystate raises a knocked out member and refuses to set its pools", "[map][lua][gm][gm-command-dispatch]")
{
    GmPartyApp fixture;
    auto&      knockedOut               = fixture.Session(GmTargetApp::kTargetId);
    knockedOut.playerState              = bahamut::map::PlayerLifeState::KO;
    knockedOut.character->parameters.hp = 0;
    REQUIRE(fixture.target->HpMax() > 0U);

    const auto refused = fixture.Run("!partystate hp 5");
    CHECK(ContainsEcho(refused, bahamut::protocol::map::kMessageTypeSystemError, "Targetee is currently dead."));
    CHECK(ContainsEcho(refused, bahamut::protocol::map::kMessageTypeSystem, "Requested Aldric's HP set to 5."));
    CHECK(fixture.target->Hp() == 0U);

    const auto raised = fixture.Run("!partystate raise");
    CHECK(ContainsEcho(raised, bahamut::protocol::map::kMessageTypeSystem, "Requested a raise for Targetee."));
    CHECK(ContainsEcho(raised, bahamut::protocol::map::kMessageTypeSystemError, "Aldric is not dead."));
    CHECK(knockedOut.playerState == bahamut::map::PlayerLifeState::Normal);
    CHECK(fixture.target->Hp() > 0U);
}

// The world refuses a move for a member with a medicine save pending, and one
// refused action fails the whole dispatch, so the Lua read must refuse first.
TEST_CASE("GM bringparty refuses a member with a medicine save pending", "[map][lua][gm][gm-command-dispatch]")
{
    GmPartyApp fixture;
    auto&      member             = fixture.Session(GmTargetApp::kTargetId);
    member.cleanseMedicinePending = true;

    const auto refused = fixture.Run("!bringparty");
    CHECK(ContainsEcho(refused, bahamut::protocol::map::kMessageTypeSystemError, "Targetee is not ready to move."));
    CHECK(ContainsEcho(refused, bahamut::protocol::map::kMessageTypeSystem, "Requested 0 moves, refused 2."));
    CHECK(member.character->position.x == 50.0);

    member.cleanseMedicinePending = false;
    CHECK(ContainsEcho(fixture.Run("!bringparty"), bahamut::protocol::map::kMessageTypeSystem, "Requested moving Targetee to Aldric."));
    CHECK(member.character->position.x == 1.0);
}

namespace
{

// A Pugilist ability with a catalog recast, pressed through the production command path.
constexpr std::uint16_t kResetRecastCommandId = 27182U;
constexpr std::uint32_t kResetRecastClassId   = 4U;
constexpr std::uint32_t kOtherRecastClassId   = 5U;
constexpr std::uint32_t kCasterSessionId      = 0x100U;
constexpr std::uint32_t kTargetSessionId      = 0x200U;
constexpr const char*   kRecastEndSlotZero    = "charaWork.parameterSave.commandSlot_recastTime[0]";
constexpr const char*   kRecastMaxSlotZero    = "charaWork.parameterTemp.maxCommandRecastTime[0]";

std::uint64_t UtcMillis()
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::system_clock::now().time_since_epoch())
                                          .count());
}

// Walks the property entries that precede the target marker of a 0x0137 payload.
std::optional<std::uint64_t> FindPropertyValue(const std::vector<std::uint8_t>& payload, std::string_view name)
{
    const std::uint32_t propertyId = bahamut::hash::MurmurHash2(name);
    std::size_t         offset     = 1;
    while (!payload.empty() && offset < payload.size() && offset <= payload[0])
    {
        const std::uint8_t size = payload[offset];
        if (size >= 0x60)
        {
            break;
        }
        ++offset;
        if (offset + sizeof(std::uint32_t) + size > payload.size())
        {
            return std::nullopt;
        }
        std::uint32_t actualId = 0;
        for (std::size_t index = 0; index < sizeof(std::uint32_t); ++index)
        {
            actualId |= static_cast<std::uint32_t>(payload[offset + index]) << (8U * index);
        }
        offset += sizeof(std::uint32_t);
        if (actualId == propertyId)
        {
            std::uint64_t value = 0;
            for (std::size_t index = 0; index < size && index < sizeof(std::uint64_t); ++index)
            {
                value |= static_cast<std::uint64_t>(payload[offset + index]) << (8U * index);
            }
            return value;
        }
        offset += size;
    }
    return std::nullopt;
}

std::optional<std::uint64_t> SentRecastProperty(
    const std::vector<bahamut::test::ClientSendView>& sends,
    std::string_view                                  property)
{
    for (const bahamut::test::ClientSendView& send : sends)
    {
        if (send.opcode != static_cast<std::uint16_t>(bahamut::protocol::MapServerOpcode::SetActorProperty))
        {
            continue;
        }
        if (const std::optional<std::uint64_t> value = FindPropertyValue(send.payload, property); value.has_value())
        {
            return value;
        }
    }
    return std::nullopt;
}

bool HasResetRecastEcho(
    const std::vector<bahamut::test::ClientSendView>& sends,
    std::uint32_t                                     messageType,
    std::string_view                                  text)
{
    const std::vector<DecodedEcho> echoes = DecodeViewEchoes(sends);
    return std::any_of(echoes.begin(), echoes.end(), [&](const DecodedEcho& echo)
                       {
                           return echo.messageType == messageType && echo.sender == "[resetrecast] " && echo.text == text;
                       });
}

// Rows of every class that still carry a saved recast.
std::uint64_t CountSavedRecasts(std::uint32_t characterId)
{
    auto rows = bahamut::db::PreparedStmt(
        "SELECT COUNT(*) FROM chara_hotbar WHERE character_id = ? AND recast_time <> 0", characterId);
    REQUIRE(rows != nullptr);
    REQUIRE(rows->Next());
    return rows->Get<std::uint64_t>(0U);
}

std::uint64_t OtherClassRowRecast(std::uint32_t characterId)
{
    auto rows = bahamut::db::PreparedStmt(
        "SELECT recast_time FROM chara_hotbar WHERE character_id = ? AND class_id = ?", characterId, kOtherRecastClassId);
    REQUIRE(rows != nullptr);
    REQUIRE(rows->Next());
    return rows->Get<std::uint64_t>(0U);
}

// Production GM scripts, abilities and zones through the real Lua host. The interface
// owns the database installed for the whole test, so a save can be made to fail.
struct ResetRecastApp
{
    static bahamut::map::CharacterCore InterfaceCharacter()
    {
        bahamut::test::PlayerSpec spec;
        spec.sessionId = 0x900U;
        spec.name      = "Bystander";
        return bahamut::test::MakeTestCharacter(spec);
    }

    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface{ InterfaceCharacter() };
    bahamut::test::TestApplication                            app{ bahamut::test::ProductionMapStaticData() };
    std::optional<bahamut::test::TestPlayer>                  caster;
    std::optional<bahamut::test::TestPlayer>                  target;

    [[nodiscard]] bahamut::map::MapSession* Session(std::uint32_t sessionId)
    {
        bahamut::map::MapSession* session = app.Runtime().Sessions().GetSession(sessionId);
        REQUIRE(session != nullptr);
        REQUIRE(session->character.has_value());
        return session;
    }

    void Join(std::optional<bahamut::test::TestPlayer>& player, std::uint32_t sessionId, const char* name)
    {
        bahamut::test::PlayerSpec spec;
        spec.sessionId      = sessionId;
        spec.name           = name;
        spec.gmLevel        = 3U;
        spec.mainSkill      = static_cast<std::uint8_t>(kResetRecastClassId);
        spec.mainSkillLevel = 50U;
        app.RegisterPlayer(spec);
        player.emplace(app, sessionId);
        REQUIRE(player->Login().succeeded);
        REQUIRE(player->CompleteZoneIn().succeeded);

        bahamut::map::CharacterCore& character = *Session(sessionId)->character;
        character.parameters.hp                = character.parameters.hpMax;
        character.parameters.mp = character.parameters.mpMax = 1000U;
        character.actorState                                 = bahamut::protocol::map::kSetActorStateActive;
        character.acquiredCommands                           = { kResetRecastCommandId };
        character.hotbar.classId                             = bahamut::ClassIdFromValue(static_cast<std::uint8_t>(kResetRecastClassId));
        character.hotbar.entries                             = { { 0U, kResetRecastCommandId, 0U } };
    }

    // One real press: admission, then the tick that resolves it and arms the recast.
    void Press(std::uint32_t sessionId)
    {
        bahamut::map::MapSession* session = Session(sessionId);
        REQUIRE(app.Runtime().ProcessCommandRequest(sessionId, kResetRecastCommandId, session->ActorId(), 1000U).Succeeded());
        REQUIRE(app.Runtime().TickBattleCommandsAt(sessionId, 10000U).Succeeded());
        REQUIRE(session->battleCommandReadyAt.contains(kResetRecastCommandId));
        REQUIRE(session->character->hotbar.entries[0].recastTime != 0U);
    }

    // A recast saved on another class, which login would restore too.
    void SaveOtherClassRecast(std::uint32_t characterId)
    {
        REQUIRE(bahamut::db::PreparedStmt(
                    "INSERT INTO chara_hotbar (character_id, class_id, hotbar_slot, command_id, recast_time) VALUES (?, ?, ?, ?, ?)",
                    characterId,
                    kOtherRecastClassId,
                    3U,
                    27183U,
                    static_cast<std::uint32_t>(UtcMillis() / 1000U) + 600U) != nullptr);
    }

    [[nodiscard]] bahamut::map::MapCastBattleCommandError Repress(std::uint32_t sessionId)
    {
        bahamut::map::MapSession* session = Session(sessionId);
        return app.Runtime().ProcessCommandRequest(sessionId, kResetRecastCommandId, session->ActorId(), UtcMillis()).error;
    }
};

} // namespace

TEST_CASE("GM resetrecast clears the caller's recast in every layer through the real dispatch", "[map][lua][gm][recast][gm-command-dispatch]")
{
    using bahamut::map::MapCastBattleCommandError;

    ResetRecastApp fixture;
    fixture.Join(fixture.caster, kCasterSessionId, "Caster");
    bahamut::map::MapSession* session     = fixture.Session(kCasterSessionId);
    const std::uint32_t       characterId = session->character->id;
    fixture.Press(kCasterSessionId);
    fixture.SaveOtherClassRecast(characterId);
    const std::uint16_t maxSeconds = session->character->hotbar.entries[0].maxRecastSeconds;
    REQUIRE(CountSavedRecasts(characterId) == 2U);
    CHECK(fixture.Repress(kCasterSessionId) == MapCastBattleCommandError::RecastNotReady);

    const auto result = fixture.caster->SendChat("!resetrecast");
    INFO(result.errorName);
    REQUIRE(result.succeeded);

    CHECK(HasResetRecastEcho(result.clientSends, bahamut::protocol::map::kMessageTypeSystem, "Cleared recasts for Caster."));
    CHECK(SentRecastProperty(result.clientSends, kRecastEndSlotZero) == 0U);
    CHECK(SentRecastProperty(result.clientSends, kRecastMaxSlotZero) == maxSeconds);
    CHECK(session->battleCommandReadyAt.empty());
    CHECK(session->character->hotbar.entries[0].recastTime == 0U);
    CHECK(CountSavedRecasts(characterId) == 0U);
    // The other class keeps its row; only the recast is zeroed.
    CHECK(OtherClassRowRecast(characterId) == 0U);
    CHECK(fixture.Repress(kCasterSessionId) == MapCastBattleCommandError::None);
}

TEST_CASE("GM resetrecast names a second player and leaves the caller and statuses alone", "[map][lua][gm][recast][gm-command-dispatch]")
{
    ResetRecastApp fixture;
    fixture.Join(fixture.caster, kCasterSessionId, "Caster");
    fixture.Join(fixture.target, kTargetSessionId, "Tarutaru");
    bahamut::map::MapSession* caster      = fixture.Session(kCasterSessionId);
    bahamut::map::MapSession* target      = fixture.Session(kTargetSessionId);
    const std::uint32_t       casterId    = caster->character->id;
    const std::uint32_t       targetId    = target->character->id;
    const std::uint16_t       targetMaxes = target->character->hotbar.entries[0].maxRecastSeconds;
    REQUIRE(fixture.app.Runtime().AddActorStatusEffect(kTargetSessionId, targetId, 228021U, 0U, 0U, 30U, 0U).Succeeded());
    fixture.Press(kCasterSessionId);
    fixture.Press(kTargetSessionId);
    const std::size_t   statusCount    = target->statusEffects.Size();
    const std::uint32_t casterDeadline = caster->character->hotbar.entries[0].recastTime;
    REQUIRE(statusCount != 0U);
    REQUIRE(CountSavedRecasts(casterId) == 1U);
    REQUIRE(CountSavedRecasts(targetId) == 1U);

    const auto result = fixture.caster->SendChat("!resetrecast Tarutaru");
    INFO(result.errorName);
    REQUIRE(result.succeeded);

    CHECK(HasResetRecastEcho(result.clientSends, bahamut::protocol::map::kMessageTypeSystem, "Cleared recasts for Tarutaru."));
    // The clearing packets belong to the target's own session, not the caller's.
    CHECK_FALSE(SentRecastProperty(result.clientSends, kRecastEndSlotZero).has_value());
    const auto pending = fixture.target->DrainPendingSessionSends();
    REQUIRE(pending.succeeded);
    CHECK(SentRecastProperty(pending.clientSends, kRecastEndSlotZero) == 0U);
    CHECK(SentRecastProperty(pending.clientSends, kRecastMaxSlotZero) == targetMaxes);
    for (const auto& send : pending.clientSends)
    {
        if (FindPropertyValue(send.payload, kRecastEndSlotZero).has_value())
        {
            CHECK(send.targetId == kTargetSessionId);
        }
    }

    CHECK(target->battleCommandReadyAt.empty());
    CHECK(target->character->hotbar.entries[0].recastTime == 0U);
    CHECK(CountSavedRecasts(targetId) == 0U);
    CHECK(target->statusEffects.Size() == statusCount);
    CHECK(caster->battleCommandReadyAt.contains(kResetRecastCommandId));
    CHECK(caster->character->hotbar.entries[0].recastTime == casterDeadline);
    CHECK(CountSavedRecasts(casterId) == 1U);
}

TEST_CASE("GM resetrecast keeps memory and client when the save fails", "[map][lua][gm][recast][gm-command-dispatch]")
{
    ResetRecastApp fixture;
    fixture.Join(fixture.caster, kCasterSessionId, "Caster");
    bahamut::map::MapSession* session     = fixture.Session(kCasterSessionId);
    const std::uint32_t       characterId = session->character->id;
    fixture.Press(kCasterSessionId);
    const std::uint32_t deadline = session->character->hotbar.entries[0].recastTime;
    const std::string   sql{ bahamut::map::kClearCharacterHotbarRecastsSql };
    fixture.dbInterface.db.onFailureOnce(sql, 1U);

    const auto failed = fixture.caster->SendChat("!resetrecast");
    INFO(failed.errorName);
    REQUIRE(failed.succeeded);

    CHECK(HasResetRecastEcho(failed.clientSends, bahamut::protocol::map::kMessageTypeSystemError, "Caster's recasts could not be saved; nothing changed."));
    CHECK_FALSE(SentRecastProperty(failed.clientSends, kRecastEndSlotZero).has_value());
    CHECK_FALSE(HasResetRecastEcho(failed.clientSends, bahamut::protocol::map::kMessageTypeSystem, "Cleared recasts for Caster."));
    CHECK(fixture.dbInterface.db.callsMatching(sql).size() == 1U);
    CHECK(session->battleCommandReadyAt.contains(kResetRecastCommandId));
    CHECK(session->character->hotbar.entries[0].recastTime == deadline);
    CHECK(CountSavedRecasts(characterId) == 1U);

    // The failure was one-shot: the same command now saves and clears.
    const auto retried = fixture.caster->SendChat("!resetrecast");
    REQUIRE(retried.succeeded);
    CHECK(HasResetRecastEcho(retried.clientSends, bahamut::protocol::map::kMessageTypeSystem, "Cleared recasts for Caster."));
    CHECK(session->battleCommandReadyAt.empty());
    CHECK(CountSavedRecasts(characterId) == 0U);
}

TEST_CASE("GM resetrecast ends the recast phase but leaves a cast running", "[map][lua][gm][recast][gm-command-dispatch]")
{
    using bahamut::map::BattleCommandState;

    ResetRecastApp fixture;
    fixture.Join(fixture.caster, kCasterSessionId, "Caster");
    bahamut::map::MapSession*          session = fixture.Session(kCasterSessionId);
    auto&                              machine = session->activeBattleCommand;
    bahamut::map::BattleCommandRequest request;
    request.sourceActorId           = session->ActorId();
    request.targetActorId           = session->ActorId();
    request.commandType             = bahamut::map::BattleCommandType::Ability;
    request.commandId               = kResetRecastCommandId;
    constexpr std::uint64_t kLongMs = 600000U;

    // Recasting: the animation has ended and the phase has minutes left.
    const std::uint64_t now = UtcMillis();
    REQUIRE(machine.QueueWithTimings(request, now, 0U, 0U, kLongMs) == bahamut::map::BattleCommandQueueResult::Accepted);
    REQUIRE(machine.Update(now));
    REQUIRE(machine.CurrentState() == BattleCommandState::Recasting);
    // A press buffered during the phase survives the reset.
    bahamut::map::PendingPlayerBattleCommand buffered;
    buffered.commandId   = kResetRecastCommandId;
    buffered.commandType = bahamut::map::BattleCommandType::Ability;
    REQUIRE(machine.ReplacePendingPlayerCommand(buffered));

    REQUIRE(fixture.caster->SendChat("!resetrecast").succeeded);
    CHECK(machine.CurrentState() == BattleCommandState::Idle);
    CHECK(machine.HasPendingPlayerCommand());

    // Casting: the reset is not a cancel.
    machine.Cancel(now);
    REQUIRE(machine.QueueWithTimings(request, now, kLongMs, 2000U, 1250U) == bahamut::map::BattleCommandQueueResult::Accepted);
    REQUIRE(machine.CurrentState() == BattleCommandState::Casting);

    REQUIRE(fixture.caster->SendChat("!resetrecast").succeeded);
    CHECK(machine.CurrentState() == BattleCommandState::Casting);
    CHECK(machine.CurrentRequest().commandId == kResetRecastCommandId);
}

namespace
{

// Production GM scripts, quests and content through the real Lua host and its
// reloader. Both sessions are GM 4; the second owns a content area in one test.
struct ReloadApp
{
    bahamut::test::TestApplication           app{ bahamut::test::ProductionMapStaticData() };
    std::optional<bahamut::test::TestPlayer> gm;
    std::optional<bahamut::test::TestPlayer> runner;

    ReloadApp()
    {
        Join(gm, 0x100U, "Reloader");
    }

    void Join(std::optional<bahamut::test::TestPlayer>& player, std::uint32_t sessionId, const char* name)
    {
        bahamut::test::PlayerSpec spec;
        spec.sessionId = sessionId;
        spec.name      = name;
        spec.gmLevel   = 4U;
        app.RegisterPlayer(spec);
        player.emplace(app, sessionId);
        REQUIRE(player->Login().succeeded);
        REQUIRE(player->CompleteZoneIn().succeeded);
    }

    // One reload bumps the script generation by one, whatever it reloads.
    [[nodiscard]] std::uint64_t Generation()
    {
        bahamut::lua::LuaHost* host = bahamut::map::MapEngineTestAccess::LuaHost(app.EngineForTest());
        REQUIRE(host != nullptr);
        return host->ScriptGeneration();
    }

    // Runs Lua in the production host; the chunk returns a boolean.
    [[nodiscard]] bool LuaBool(const std::string& code)
    {
        bahamut::lua::LuaHost* host = bahamut::map::MapEngineTestAccess::LuaHost(app.EngineForTest());
        REQUIRE(host != nullptr);
        sol::state_view                state(host->RawState());
        sol::protected_function_result result = state.safe_script(code, sol::script_pass_on_error);
        REQUIRE(result.valid());
        return result.get<bool>();
    }

    // The quest section and offer rows that one source file registered.
    [[nodiscard]] int RegisteredRows(const std::string& source)
    {
        bahamut::lua::LuaHost* host = bahamut::map::MapEngineTestAccess::LuaHost(app.EngineForTest());
        REQUIRE(host != nullptr);
        sol::state_view   state(host->RawState());
        const std::string code =
            "local source = '" + source + "'\n"
                                          "local count = 0\n"
                                          "for _, registry in ipairs({ bahamut.questDispatch._sections, bahamut.questDispatch._offers }) do\n"
                                          "    for _, byNpc in pairs(registry) do\n"
                                          "        for _, bucket in pairs(byNpc) do\n"
                                          "            for _, entry in ipairs(bucket) do\n"
                                          "                if entry._source == source then count = count + 1 end\n"
                                          "            end\n"
                                          "        end\n"
                                          "    end\n"
                                          "end\n"
                                          "return count\n";
        sol::protected_function_result result = state.safe_script(code, sol::script_pass_on_error);
        REQUIRE(result.valid());
        return result.get<int>();
    }
};

std::string ReloadedText(std::string_view path)
{
    return "Reloaded " + std::string(path) + " on this map process only. Parked event scripts here were cancelled.";
}

// The echoes one command sent, in order.
std::vector<DecodedEcho> EchoesFrom(const std::vector<bahamut::test::ClientSendView>& sends, std::string_view command)
{
    std::vector<DecodedEcho> own;
    for (DecodedEcho& echo : DecodeViewEchoes(sends))
    {
        if (echo.sender == "[" + std::string(command) + "] ")
        {
            own.push_back(std::move(echo));
        }
    }
    return own;
}

bool IsEcho(const DecodedEcho& echo, std::uint32_t messageType, std::string_view text)
{
    return echo.messageType == messageType && echo.text == text;
}

} // namespace

TEST_CASE("GM reloadquest reloads the defining file by id and by name through the real dispatch", "[map][lua][gm][reload][gm-command-dispatch]")
{
    ReloadApp                        fixture;
    const std::optional<std::string> source = fixture.app.LuaGlobalString("bahamut.quest._byQuestId[110006]._source");
    REQUIRE(source.has_value());

    // The production tree: the source key names a file below quests/ under the repository root.
    REQUIRE(source->rfind("scripts/quests/", 0) == 0U);
    CHECK(std::filesystem::is_regular_file(std::filesystem::current_path() / *source));
    const std::string   path       = source->substr(std::string_view("scripts/").size());
    const std::uint64_t generation = fixture.Generation();
    const int           rowsBefore = fixture.RegisteredRows(*source);
    REQUIRE(rowsBefore > 0);

    const auto byId = fixture.gm->SendChat("!reloadquest 110006");
    INFO(byId.errorName);
    REQUIRE(byId.succeeded);
    const std::vector<DecodedEcho> idEchoes = EchoesFrom(byId.clientSends, "reloadquest");
    REQUIRE(idEchoes.size() == 1U);
    CHECK(IsEcho(idEchoes[0], bahamut::protocol::map::kMessageTypeSystem, ReloadedText(path)));
    CHECK(fixture.Generation() == generation + 1U);

    const auto byName = fixture.gm->SendChat("!reloadquest Souls_Gone_Wild");
    REQUIRE(byName.succeeded);
    const std::vector<DecodedEcho> nameEchoes = EchoesFrom(byName.clientSends, "reloadquest");
    REQUIRE(nameEchoes.size() == 1U);
    CHECK(IsEcho(nameEchoes[0], bahamut::protocol::map::kMessageTypeSystem, ReloadedText(path)));
    CHECK(fixture.Generation() == generation + 2U);

    // The registered quest is the reloaded one: still routed by id, same source, and
    // its rows replaced the old ones instead of stacking on them.
    CHECK(fixture.app.LuaGlobalNumber("bahamut.quest._byQuestId[110006].questId") == 110006.0);
    CHECK(fixture.app.LuaGlobalString("bahamut.quest._byQuestId[110006]._source") == source);
    CHECK(fixture.RegisteredRows(*source) == rowsBefore);

    // An unknown quest is refused before any reload.
    const auto unknown = fixture.gm->SendChat("!reloadquest definitely_not_a_quest");
    REQUIRE(unknown.succeeded);
    const std::vector<DecodedEcho> unknownEchoes = EchoesFrom(unknown.clientSends, "reloadquest");
    REQUIRE_FALSE(unknownEchoes.empty());
    CHECK(IsEcho(unknownEchoes[0], bahamut::protocol::map::kMessageTypeSystemError, "Unknown quest \"definitely_not_a_quest\"."));
    CHECK(fixture.Generation() == generation + 2U);
}

TEST_CASE("GM reloadcontent reloads content then director files and leaves a quest-served director to reloadquest", "[map][lua][gm][reload][gm-command-dispatch]")
{
    ReloadApp           fixture;
    const std::uint64_t generation = fixture.Generation();
    constexpr auto      kSystem    = bahamut::protocol::map::kMessageTypeSystem;

    // A tutorial entry reloads its content file only; its quest director is a quest file.
    const auto tutorial = fixture.gm->SendChat("!reloadcontent tutorial-gridania");
    INFO(tutorial.errorName);
    REQUIRE(tutorial.succeeded);
    const std::vector<DecodedEcho> tutorialEchoes = EchoesFrom(tutorial.clientSends, "reloadcontent");
    REQUIRE(tutorialEchoes.size() == 1U);
    CHECK(IsEcho(tutorialEchoes[0], kSystem, ReloadedText("instances/quests/Central_Shroud/Sundered_Skies.lua")));
    CHECK(fixture.Generation() == generation + 1U);

    // A raid reloads its content file, then its director file.
    const auto raid = fixture.gm->SendChat("!reloadcontent ifrit_hard");
    REQUIRE(raid.succeeded);
    const std::vector<DecodedEcho> raidEchoes = EchoesFrom(raid.clientSends, "reloadcontent");
    REQUIRE(raidEchoes.size() == 2U);
    CHECK(IsEcho(raidEchoes[0], kSystem, ReloadedText("instances/quests/The_Bowl_of_Embers/Ifrit_Bleeds_We_Can_Kill_It.lua")));
    CHECK(IsEcho(raidEchoes[1], kSystem, ReloadedText("directors/InstanceRaid/InstanceRaidNormalIfrit.lua")));
    CHECK(fixture.Generation() == generation + 3U);
    // The re-executed director file registered its entity under the class path a run looks up.
    CHECK(fixture.app.LuaGlobalString("bahamut.director._byClassPath.InstanceRaid/InstanceRaidNormalIfrit.classPath") ==
          std::optional<std::string>("InstanceRaid/InstanceRaidNormalIfrit"));

    // The fight helper beside the route is required by the route file and kept in package.loaded.
    // The first reload above loaded it; the next one must run it again.
    REQUIRE(fixture.LuaBool("probeNewContent = bahamut.ifrit.newContent; return probeNewContent ~= nil"));
    const auto again = fixture.gm->SendChat("!reloadcontent ifrit_hard");
    REQUIRE(again.succeeded);
    CHECK(EchoesFrom(again.clientSends, "reloadcontent").size() == 2U);
    CHECK(fixture.LuaBool("return bahamut.ifrit.newContent ~= probeNewContent"));

    // Lesser Garuda's director is registered by its quest files, so its director file is not reloaded.
    const std::uint64_t beforeLesser = fixture.Generation();
    const auto          lesser       = fixture.gm->SendChat("!reloadcontent garuda_normal");
    REQUIRE(lesser.succeeded);
    const std::vector<DecodedEcho> lesserEchoes = EchoesFrom(lesser.clientSends, "reloadcontent");
    REQUIRE(lesserEchoes.size() == 2U);
    CHECK(IsEcho(lesserEchoes[0], kSystem, ReloadedText("instances/quests/The_Howling_Eye/In_for_Garuda_Wakening.lua")));
    CHECK(lesserEchoes[1].messageType == kSystem);
    CHECK(lesserEchoes[1].text.rfind("Director InstanceRaid/InstanceRaidLesserGaruda is served by scripts/quests/", 0) == 0U);
    CHECK(fixture.Generation() == beforeLesser + 1U);

    // ifrit_normal is a quest raid: its content file reloads and its director is quest-served.
    const std::uint64_t beforeNormal = fixture.Generation();
    const auto          normal       = fixture.gm->SendChat("!reloadcontent ifrit_normal");
    REQUIRE(normal.succeeded);
    const std::vector<DecodedEcho> normalEchoes = EchoesFrom(normal.clientSends, "reloadcontent");
    REQUIRE(normalEchoes.size() == 2U);
    CHECK(IsEcho(normalEchoes[0], kSystem, ReloadedText("instances/quests/The_Bowl_of_Embers/It_Kills_with_Fire.lua")));
    CHECK(normalEchoes[1].text.rfind("Director InstanceRaid/InstanceRaidLesserIfrit is served by scripts/quests/", 0) == 0U);
    CHECK(fixture.Generation() == beforeNormal + 1U);

    // A director that no quest serves and that has no file reports the failure, in the reload's own words.
    REQUIRE(fixture.LuaBool(
        "savedDirector = bahamut.director._byClassPath['InstanceRaid/InstanceRaidLesserGaruda']; "
        "bahamut.director._byClassPath['InstanceRaid/InstanceRaidLesserGaruda'] = nil; "
        "return savedDirector ~= nil"));
    const auto missing = fixture.gm->SendChat("!reloadcontent garuda_normal");
    REQUIRE(fixture.LuaBool(
        "bahamut.director._byClassPath['InstanceRaid/InstanceRaidLesserGaruda'] = savedDirector; "
        "savedDirector = nil; "
        "return true"));
    REQUIRE(missing.succeeded);
    const std::vector<DecodedEcho> missingEchoes = EchoesFrom(missing.clientSends, "reloadcontent");
    REQUIRE(missingEchoes.size() == 2U);
    CHECK(IsEcho(
        missingEchoes[1],
        bahamut::protocol::map::kMessageTypeSystemError,
        "directors/InstanceRaid/InstanceRaidLesserGaruda.lua did not reload on this map process: explicit reload file not found"));

    // An unknown key is refused before any reload.
    const std::uint64_t beforeUnknown = fixture.Generation();
    const auto          unknown       = fixture.gm->SendChat("!reloadcontent not_a_key");
    REQUIRE(unknown.succeeded);
    const std::vector<DecodedEcho> unknownEchoes = EchoesFrom(unknown.clientSends, "reloadcontent");
    REQUIRE_FALSE(unknownEchoes.empty());
    CHECK(unknownEchoes[0].messageType == bahamut::protocol::map::kMessageTypeSystemError);
    CHECK(unknownEchoes[0].text.rfind("Unknown catalog key \"not_a_key\".", 0) == 0U);
    CHECK(fixture.Generation() == beforeUnknown);
}

TEST_CASE("GM reloads are refused while any content run is active and succeed once it is finished", "[map][lua][gm][reload][gm-command-dispatch]")
{
    ReloadApp fixture;
    fixture.Join(fixture.runner, 0x200U, "Runner");
    bahamut::map::MapSession* owner = fixture.app.Runtime().Sessions().GetSession(0x200U);
    REQUIRE(owner != nullptr);

    // A run that belongs to another session and to other content than either command names.
    bahamut::map::MapContentAreaState area;
    area.areaName   = "SimpleContentLnc30001";
    area.isFinished = false;
    owner->contentAreas.push_back(area);
    const std::uint64_t generation = fixture.Generation();
    const std::string   refusal =
        "Refused: a run of SimpleContentLnc30001 is active on this map process, and a reload would cancel its parked scripts.";

    const auto quest = fixture.gm->SendChat("!reloadquest 110006");
    REQUIRE(quest.succeeded);
    const std::vector<DecodedEcho> questEchoes = EchoesFrom(quest.clientSends, "reloadquest");
    REQUIRE(questEchoes.size() == 1U);
    CHECK(IsEcho(questEchoes[0], bahamut::protocol::map::kMessageTypeSystemError, refusal));

    const auto content = fixture.gm->SendChat("!reloadcontent tutorial-gridania");
    REQUIRE(content.succeeded);
    const std::vector<DecodedEcho> contentEchoes = EchoesFrom(content.clientSends, "reloadcontent");
    REQUIRE_FALSE(contentEchoes.empty());
    CHECK(IsEcho(contentEchoes[0], bahamut::protocol::map::kMessageTypeSystemError, refusal));
    CHECK(fixture.Generation() == generation);

    // Once the run is finished the same command reloads.
    owner->contentAreas.front().isFinished = true;
    const auto retried                     = fixture.gm->SendChat("!reloadcontent tutorial-gridania");
    REQUIRE(retried.succeeded);
    const std::vector<DecodedEcho> retriedEchoes = EchoesFrom(retried.clientSends, "reloadcontent");
    REQUIRE(retriedEchoes.size() == 1U);
    CHECK(IsEcho(
        retriedEchoes[0],
        bahamut::protocol::map::kMessageTypeSystem,
        ReloadedText("instances/quests/Central_Shroud/Sundered_Skies.lua")));
    CHECK(fixture.Generation() == generation + 1U);
}
