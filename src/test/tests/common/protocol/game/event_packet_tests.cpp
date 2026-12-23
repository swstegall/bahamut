#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "harness/packet_opcode.h"
#include "harness/require.h"
#include "protocol/byte_buffer.h"
#include "protocol/game/c2s/0x012d_event_start.h"
#include "protocol/game/c2s/0x012e_event_update.h"
#include "protocol/game/s2c/0x012f_kick_event.h"
#include "protocol/game/s2c/0x0130_run_event_function.h"
#include "protocol/game/s2c/0x0131_end_event.h"
#include "protocol/game/support/lua_params.h"
#include "protocol/opcodes.h"
#include "protocol/sub_packet.h"

namespace
{

[[nodiscard]] bool WriteString(
    bahamut::protocol::ByteWriter& writer,
    std::string_view               value)
{
    std::vector<std::uint8_t> bytes(value.begin(), value.end());
    return writer.WriteBytes(bytes);
}

[[nodiscard]] bool WritePaddedAscii(
    bahamut::protocol::ByteWriter& writer,
    std::string_view               value,
    std::size_t                    size)
{
    std::size_t index = 0;
    while (index < value.size() && index < size)
    {
        if (!writer.WriteUInt8(static_cast<std::uint8_t>(value[index])))
        {
            return false;
        }

        ++index;
    }

    while (index < size)
    {
        if (!writer.WriteUInt8(0))
        {
            return false;
        }

        ++index;
    }

    return true;
}

std::optional<bahamut::protocol::SubPacket> BuildEventStartPacket(
    std::uint32_t                    sessionId,
    std::uint32_t                    triggerActorId,
    std::uint32_t                    ownerActorId,
    std::uint32_t                    serverCodes,
    std::uint32_t                    unknown,
    std::uint8_t                     eventType,
    std::string_view                 eventName,
    const std::vector<std::uint8_t>& luaTail,
    const std::vector<std::uint8_t>& trailing = {})
{
    bahamut::protocol::ByteWriter payload(0x11 + 0x20 + luaTail.size() + trailing.size());
    if (!payload.WriteUInt32(triggerActorId) || !payload.WriteUInt32(ownerActorId) || !payload.WriteUInt32(serverCodes) || !payload.WriteUInt32(unknown) || !payload.WriteUInt8(eventType) || !WritePaddedAscii(payload, eventName, 0x20) || !payload.WriteBytes(luaTail) || !payload.WriteBytes(trailing))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::EventStart),
        sessionId,
        payload.Bytes());
}

[[nodiscard]] std::vector<std::uint8_t> MakeDiagnosticPayload(
    std::string_view                    text,
    std::initializer_list<std::uint8_t> trailing = {})
{
    std::vector<std::uint8_t> bytes(text.begin(), text.end());
    bytes.insert(bytes.end(), trailing.begin(), trailing.end());
    return bytes;
}

std::optional<bahamut::protocol::SubPacket> BuildEventUpdatePacket(
    std::uint32_t                    sessionId,
    std::uint32_t                    triggerActorId,
    std::uint32_t                    serverCodes,
    std::uint32_t                    unknown1,
    std::uint32_t                    unknown2,
    std::uint8_t                     eventType,
    const std::vector<std::uint8_t>& luaTail,
    const std::vector<std::uint8_t>& trailing = {})
{
    bahamut::protocol::ByteWriter payload(0x11 + luaTail.size() + trailing.size());
    if (!payload.WriteUInt32(triggerActorId) || !payload.WriteUInt32(serverCodes) || !payload.WriteUInt32(unknown1) || !payload.WriteUInt32(unknown2) || !payload.WriteUInt8(eventType) || !payload.WriteBytes(luaTail) || !payload.WriteBytes(trailing))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::EventUpdate),
        sessionId,
        payload.Bytes());
}

std::uint8_t ReadUInt8At(const std::vector<std::uint8_t>& payload, std::size_t offset)
{
    return payload[offset];
}

std::uint16_t ReadUInt16At(const std::vector<std::uint8_t>& payload, std::size_t offset)
{
    return static_cast<std::uint16_t>(payload[offset]) | (static_cast<std::uint16_t>(payload[offset + 1]) << 8);
}

std::uint32_t ReadUInt32At(const std::vector<std::uint8_t>& payload, std::size_t offset)
{
    return static_cast<std::uint32_t>(payload[offset]) | (static_cast<std::uint32_t>(payload[offset + 1]) << 8) | (static_cast<std::uint32_t>(payload[offset + 2]) << 16) | (static_cast<std::uint32_t>(payload[offset + 3]) << 24);
}

bool PayloadMatchesString(
    const bahamut::protocol::SubPacket& packet,
    std::size_t                         offset,
    std::string_view                    value)
{
    if (packet.payload.size() < offset + value.size() + 1)
    {
        return false;
    }

    for (std::size_t index = 0; index < value.size(); ++index)
    {
        if (packet.payload[offset + index] != static_cast<std::uint8_t>(value[index]))
        {
            return false;
        }
    }

    return packet.payload[offset + value.size()] == 0;
}

TEST_CASE("Event start packet parses its fields and bounded Lua params", "[common][event-packet]")
{
    std::optional<bahamut::protocol::SubPacket> packet =
        BuildEventStartPacket(0x100, 0x200, 0x300, 0x400, 0x500, 2, "warpInn", { 0x00, 0x00, 0x0F, 0x42, 0x3F, 0x0F }, { 0xAA, 0xBB });

    BAHAMUT_REQUIRE(packet.has_value(), "event start packet should build");

    bahamut::protocol::map::EventStartPacketParseResult parsed =
        bahamut::protocol::map::ParseEventStartPacket(*packet);

    BAHAMUT_REQUIRE(parsed.Succeeded(), "event start packet should parse");
    BAHAMUT_REQUIRE(parsed.packet->triggerActorId == 0x200, "event start should preserve trigger actor");
    BAHAMUT_REQUIRE(parsed.packet->ownerActorId == 0x300, "event start should preserve owner actor");
    BAHAMUT_REQUIRE(parsed.packet->serverCodes == 0x400, "event start should preserve server codes");
    BAHAMUT_REQUIRE(parsed.packet->unknown == 0x500, "event start should preserve unknown");
    BAHAMUT_REQUIRE(parsed.packet->eventType == 2, "event start should preserve event type");
    BAHAMUT_REQUIRE(parsed.packet->eventName == "warpInn", "event start should preserve event name");
    BAHAMUT_REQUIRE(parsed.packet->encodedLuaParams == std::vector<std::uint8_t>({ 0x00, 0x00, 0x0F, 0x42, 0x3F, 0x0F }), "event start should keep an embedded 0x0F value byte and stop at the "
                                                                                                                          "real terminator");
}

// Unverified live-observed form: an 8-byte field after the u32 header words puts eventType at
// 0x18 and the name at 0x19. The sampled captures never use it.
TEST_CASE("Event start packet recovers a hashed form name", "[common][event-packet]")
{
    bahamut::protocol::ByteWriter   payload(0x19 + 0x20 + 2);
    const std::vector<std::uint8_t> hashedField = { 0x00, 0x00, 0x80, 0x25, 0x94, 0x64, 0xC8, 0x71 };
    bool                            wrote       = payload.WriteUInt32(0x50E10128) &&
                                                  payload.WriteUInt32(0) &&
                                                  payload.WriteUInt32(0x029B2941) &&
                                                  payload.WriteUInt32(0xA0F05EED) &&
                                                  payload.WriteBytes(hashedField) &&
                                                  payload.WriteUInt8(0);
    wrote                                       = wrote && WritePaddedAscii(payload, "commandRequest", 0x20) &&
                                                  payload.WriteUInt8(bahamut::protocol::game::support::LUA_PARAM_END) &&
                                                  payload.WriteUInt8(0x00);
    BAHAMUT_REQUIRE(wrote, "hashed-form event start payload should build");

    std::optional<bahamut::protocol::SubPacket> packet =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::EventStart),
            0x100,
            payload.Bytes());
    BAHAMUT_REQUIRE(packet.has_value(), "hashed-form event start packet should build");

    bahamut::protocol::map::EventStartPacketParseResult parsed =
        bahamut::protocol::map::ParseEventStartPacket(*packet);

    BAHAMUT_REQUIRE(parsed.Succeeded(), "hashed-form event start should parse");
    BAHAMUT_REQUIRE(parsed.packet->eventName == "commandRequest", "hashed-form event start should recover the name at 0x19");
    BAHAMUT_REQUIRE(parsed.packet->triggerActorId == 0x50E10128, "hashed-form event start should preserve trigger actor");
}

// The hashed form stores 0x33 at byte 0x10. Reading eventType there echoes
// garbage into EndEvent and leaves the talk open; the type comes from 0x18.
TEST_CASE("Event start packet recovers a hashed form type", "[common][event-packet]")
{
    bahamut::protocol::ByteWriter   payload(0x19 + 0x20 + 2);
    const std::vector<std::uint8_t> hashedField = { 0x33, 0x00, 0x80, 0x25, 0x94, 0x64, 0xC8, 0x71 };
    bool                            wrote       = payload.WriteUInt32(0x46080005) &&
                                                  payload.WriteUInt32(0) &&
                                                  payload.WriteUInt32(0x029B2941) &&
                                                  payload.WriteUInt32(0xA0F05EED) &&
                                                  payload.WriteBytes(hashedField) &&
                                                  payload.WriteUInt8(0x01);
    wrote                                       = wrote && WritePaddedAscii(payload, "talkDefault", 0x20) &&
                                                  payload.WriteUInt8(bahamut::protocol::game::support::LUA_PARAM_END) &&
                                                  payload.WriteUInt8(0x00);
    BAHAMUT_REQUIRE(wrote, "hashed-form talk event start payload should build");

    std::optional<bahamut::protocol::SubPacket> packet =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::EventStart),
            0x100,
            payload.Bytes());
    BAHAMUT_REQUIRE(packet.has_value(), "hashed-form talk event start packet should build");

    bahamut::protocol::map::EventStartPacketParseResult parsed =
        bahamut::protocol::map::ParseEventStartPacket(*packet);

    BAHAMUT_REQUIRE(parsed.Succeeded(), "hashed-form talk event start should parse");
    BAHAMUT_REQUIRE(parsed.packet->eventName == "talkDefault", "hashed-form talk event start should recover the name");
    BAHAMUT_REQUIRE(parsed.packet->eventType == 0x01, "hashed-form talk event start should read the type at 0x18");
}

TEST_CASE("Event start packet stops the name at the first NUL terminator", "[common][event-packet]")
{
    // Live wine capture (Rhotano Sea proximity push at Rostnsthal).
    const std::vector<std::uint8_t> liveNameFieldJunk = {
        0xCC, 0x22, 0xA0, 0xF0, 0x79, 0x18, 0x20, 0x00, 0x00, 0x00, 0x80, 0x0F, 0xE6, 0x02, 0xF0, 0x74, 0x5D, 0x28, 0xA0, 0x7C
    };

    bahamut::protocol::ByteWriter payload(0x11 + 0x20 + 1);
    const std::string_view        name  = "pushDefault";
    bool                          wrote = payload.WriteUInt32(0x01) && payload.WriteUInt32(0x4608000F) && payload.WriteUInt32(0x30400000) && payload.WriteUInt32(0x1DD99EDD) && payload.WriteUInt8(2) && WriteString(payload, name) && payload.WriteUInt8(0) && payload.WriteBytes(liveNameFieldJunk) && payload.WriteUInt8(0x0F);
    BAHAMUT_REQUIRE(wrote, "junk-padded event start payload should build");
    BAHAMUT_REQUIRE(payload.Bytes().size() == 0x11 + 0x20 + 1, "junk-padded name field should fill the fixed 0x20 width");

    std::optional<bahamut::protocol::SubPacket> packet =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::EventStart),
            0x100,
            payload.Bytes());
    BAHAMUT_REQUIRE(packet.has_value(), "junk-padded event start packet should build");

    bahamut::protocol::map::EventStartPacketParseResult parsed =
        bahamut::protocol::map::ParseEventStartPacket(*packet);

    BAHAMUT_REQUIRE(parsed.Succeeded(), "junk-padded event start should parse");
    BAHAMUT_REQUIRE(parsed.packet->eventName == "pushDefault", "event name should stop at the first NUL terminator");
    BAHAMUT_REQUIRE(parsed.packet->encodedLuaParams == std::vector<std::uint8_t>({ 0x0F }), "junk-padded event start carries only the Lua param terminator");
}

TEST_CASE("Event start packet keeps a leading float Lua param", "[common][event-packet]")
{
    // 1.5f as tag 01 then the terminator.
    const std::vector<std::uint8_t>             params = { 0x01, 0x3F, 0xC0, 0x00, 0x00, 0x0F };
    std::optional<bahamut::protocol::SubPacket> packet =
        BuildEventStartPacket(0x100, 0x200, 0x300, 0x400, 0x500, 1, "talk", params);

    BAHAMUT_REQUIRE(packet.has_value(), "float-first event start packet should build");

    bahamut::protocol::map::EventStartPacketParseResult parsed =
        bahamut::protocol::map::ParseEventStartPacket(*packet);

    BAHAMUT_REQUIRE(parsed.Succeeded(), "float-first event start should parse");
    BAHAMUT_REQUIRE(parsed.packet->encodedLuaParams == params, "a leading float should not discard the params");
}

TEST_CASE("Event start packet accepts the client's empty param marker", "[common][event-packet]")
{
    // The shape the client answers a noticeEvent kick with: the marker, zeros, then stack bytes.
    std::vector<std::uint8_t> padded(135, 0x00);
    padded.front()                             = 0x01;
    const std::vector<std::uint8_t> stackBytes = { 0xCF, 0xEC, 0xF2, 0xBC, 0x8A, 0x7F, 0x05 };
    std::copy(stackBytes.begin(), stackBytes.end(), padded.end() - static_cast<std::ptrdiff_t>(stackBytes.size()));

    // A terminator among the stack bytes must not turn the padding into params.
    std::vector<std::uint8_t> strayEnd = padded;
    strayEnd[5]                        = 0x0F;

    const std::vector<std::vector<std::uint8_t>> tails = { { 0x01 }, padded, strayEnd };
    for (const std::vector<std::uint8_t>& tail : tails)
    {
        std::optional<bahamut::protocol::SubPacket> packet =
            BuildEventStartPacket(0x100, 0x200, 0x300, 0x400, 0x500, 5, "noticeEvent", tail);

        BAHAMUT_REQUIRE(packet.has_value(), "empty marker event start packet should build");

        bahamut::protocol::map::EventStartPacketParseResult parsed =
            bahamut::protocol::map::ParseEventStartPacket(*packet);

        BAHAMUT_REQUIRE(parsed.Succeeded(), "empty marker event start should parse");
        BAHAMUT_REQUIRE(parsed.packet->eventName == "noticeEvent", "empty marker event start should keep its name");
        BAHAMUT_REQUIRE(parsed.packet->encodedLuaParams.empty(), "empty marker event start should store no params");
    }
}

TEST_CASE("Event start packet accepts an empty diagnostic chunk", "[common][event-packet]")
{
    std::optional<bahamut::protocol::SubPacket> packet =
        BuildEventStartPacket(0x100, 0, 3, 0x30400000, 0, 0x7F, "", { 0x23, 0x31, 0x30, 0x30, 0x20, 0x2A, 0x2A, 0x2A, 0x2A, 0x2A });

    BAHAMUT_REQUIRE(packet.has_value(), "empty diagnostic event start packet should build");

    bahamut::protocol::map::EventStartPacketParseResult parsed =
        bahamut::protocol::map::ParseEventStartPacket(*packet);

    BAHAMUT_REQUIRE(parsed.Succeeded(), "empty diagnostic event start should parse");
    BAHAMUT_REQUIRE(parsed.packet->ownerActorId == 3, "empty diagnostic event start should preserve owner actor");
    BAHAMUT_REQUIRE(parsed.packet->serverCodes == 0x30400000, "empty diagnostic event start should preserve server codes");
    BAHAMUT_REQUIRE(parsed.packet->eventType == 0x7F, "empty diagnostic event start should preserve event type");
    BAHAMUT_REQUIRE(parsed.packet->eventName.empty(), "empty diagnostic event start should keep empty event name");
    BAHAMUT_REQUIRE(parsed.packet->encodedLuaParams.empty(), "empty diagnostic event start should not fabricate Lua params");
    BAHAMUT_REQUIRE(parsed.packet->diagnosticPayload == std::vector<std::uint8_t>({ 0x23, 0x31, 0x30, 0x30, 0x20, 0x2A, 0x2A, 0x2A, 0x2A, 0x2A }), "empty diagnostic event start should preserve diagnostic payload");
}

TEST_CASE("Event start packet extracts client script diagnostics", "[common][event-packet]")
{
    const std::string chunk0 =
        "#100 ***** Client Script ERROR ***** lpb version: 50463\n"
        "?:0: attempt to index a nil value\n"
        "stack trace:\n"
        " ?:??? => <#2685403137>P";
    const std::string chunk1 =
        "layerPartyGroup:initAsPartyGroup() [?:120]\n"
        " ?:??? => <#2685403137>PartyGroupBaseClass:init() [?:138]\n"
        " program => <#2685403137>";
    const std::string chunk2 = "GroupBaseClass:_onInit() [?:383]\n";

    std::optional<bahamut::protocol::SubPacket> packet0 =
        BuildEventStartPacket(
            0x100,
            0,
            3,
            0x30400000,
            0,
            bahamut::protocol::map::kEventStartDiagnosticEventType,
            "",
            MakeDiagnosticPayload(chunk0, { 0xFF, 0xFF, 0xFF, 0x1D }));
    std::optional<bahamut::protocol::SubPacket> packet1 =
        BuildEventStartPacket(
            0x100,
            1,
            3,
            0x30400000,
            0,
            bahamut::protocol::map::kEventStartDiagnosticEventType,
            "",
            MakeDiagnosticPayload(chunk1, { 0xFF, 0xFF, 0xFF, 0x1D }));
    std::optional<bahamut::protocol::SubPacket> packet2 =
        BuildEventStartPacket(
            0x100,
            2,
            3,
            0x30400000,
            0,
            bahamut::protocol::map::kEventStartDiagnosticEventType,
            "",
            MakeDiagnosticPayload(chunk2, { 0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0x1D }));

    BAHAMUT_REQUIRE((packet0.has_value() && packet1.has_value() && packet2.has_value()), "client diagnostic packets should build");

    bahamut::protocol::map::EventStartPacketParseResult parsed0 =
        bahamut::protocol::map::ParseEventStartPacket(*packet0);
    bahamut::protocol::map::EventStartPacketParseResult parsed1 =
        bahamut::protocol::map::ParseEventStartPacket(*packet1);
    bahamut::protocol::map::EventStartPacketParseResult parsed2 =
        bahamut::protocol::map::ParseEventStartPacket(*packet2);

    std::optional<std::string> text0 =
        parsed0.Succeeded()
            ? bahamut::protocol::map::ExtractEventStartDiagnosticText(*parsed0.packet)
            : std::nullopt;
    std::optional<std::string> text1 =
        parsed1.Succeeded()
            ? bahamut::protocol::map::ExtractEventStartDiagnosticText(*parsed1.packet)
            : std::nullopt;
    std::optional<std::string> text2 =
        parsed2.Succeeded()
            ? bahamut::protocol::map::ExtractEventStartDiagnosticText(*parsed2.packet)
            : std::nullopt;

    BAHAMUT_REQUIRE((parsed0.Succeeded() && parsed1.Succeeded() && parsed2.Succeeded()), "client diagnostic packets should parse");
    BAHAMUT_REQUIRE((parsed0.packet->triggerActorId == 0 && parsed1.packet->triggerActorId == 1 && parsed2.packet->triggerActorId == 2), "client diagnostic packets should preserve chunk indexes");
    BAHAMUT_REQUIRE((parsed0.packet->unknown == 0 && parsed1.packet->unknown == 0 && parsed2.packet->unknown == 0), "client diagnostic packets should preserve zero unknown field");
    BAHAMUT_REQUIRE((text0.has_value() && *text0 == chunk0), "client diagnostic chunk 0 should decode text");
    BAHAMUT_REQUIRE((text1.has_value() && *text1 == chunk1), "client diagnostic chunk 1 should decode text");
    BAHAMUT_REQUIRE((text2.has_value() && *text2 == "GroupBaseClass:_onInit() [?:383]"), "client diagnostic chunk 2 should trim padding and trailer bytes");
}

TEST_CASE("Event start packet rejects an invalid shape", "[common][event-packet]")
{
    std::optional<bahamut::protocol::SubPacket> good =
        BuildEventStartPacket(0x100, 0x200, 0x300, 0x400, 0x500, 1, "talk", { 0x0F });

    BAHAMUT_REQUIRE(good.has_value(), "event start invalid-shape setup should build");

    std::optional<bahamut::protocol::SubPacket> wrongOpcode =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::EventUpdate),
            0x100,
            good->payload);

    bahamut::protocol::ByteWriter noNullPayload(0x15);
    (void)noNullPayload.WriteUInt32(0x200);
    (void)noNullPayload.WriteUInt32(0x300);
    (void)noNullPayload.WriteUInt32(0x400);
    (void)noNullPayload.WriteUInt32(0x500);
    (void)noNullPayload.WriteUInt8(1);
    (void)WriteString(noNullPayload, "bad");
    std::optional<bahamut::protocol::SubPacket> missingNull =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::EventStart),
            0x100,
            noNullPayload.Bytes());

    std::optional<bahamut::protocol::SubPacket> missingLuaEnd =
        BuildEventStartPacket(0x100, 0x200, 0x300, 0x400, 0x500, 1, "talk", { 0x02, 0xAA });

    BAHAMUT_REQUIRE((wrongOpcode.has_value() && missingNull.has_value() && missingLuaEnd.has_value()), "event start invalid packets should build");

    bahamut::protocol::map::EventStartPacketParseResult wrongOpcodeResult =
        bahamut::protocol::map::ParseEventStartPacket(*wrongOpcode);
    bahamut::protocol::map::EventStartPacketParseResult missingNullResult =
        bahamut::protocol::map::ParseEventStartPacket(*missingNull);
    bahamut::protocol::map::EventStartPacketParseResult missingLuaEndResult =
        bahamut::protocol::map::ParseEventStartPacket(*missingLuaEnd);

    BAHAMUT_REQUIRE(!wrongOpcodeResult.Succeeded(), "event start should reject wrong opcode");
    BAHAMUT_REQUIRE(wrongOpcodeResult.error == bahamut::protocol::PacketParseError::InvalidOpcode, "event start should report wrong opcode");
    BAHAMUT_REQUIRE(!missingNullResult.Succeeded(), "event start should reject missing name terminator");
    BAHAMUT_REQUIRE(missingNullResult.error == bahamut::protocol::PacketParseError::Incomplete, "event start should report missing name terminator as incomplete");
    BAHAMUT_REQUIRE(!missingLuaEndResult.Succeeded(), "event start should reject missing Lua terminator");
    BAHAMUT_REQUIRE(missingLuaEndResult.error == bahamut::protocol::PacketParseError::Incomplete, "event start should report missing Lua terminator as incomplete");
}

TEST_CASE("Event update packet parses its fields and bounded Lua params", "[common][event-packet]")
{
    std::optional<bahamut::protocol::SubPacket> packet =
        BuildEventUpdatePacket(0x100, 0x200, 0x400, 0x500, 0x600, 3, { 0x01, 0x00, 0x0F, 0x42, 0x3F, 0x0F }, { 0xAA });

    BAHAMUT_REQUIRE(packet.has_value(), "event update packet should build");

    bahamut::protocol::map::EventUpdatePacketParseResult parsed =
        bahamut::protocol::map::ParseEventUpdatePacket(*packet);

    BAHAMUT_REQUIRE(parsed.Succeeded(), "event update packet should parse");
    BAHAMUT_REQUIRE(parsed.packet->triggerActorId == 0x200, "event update should preserve trigger actor");
    BAHAMUT_REQUIRE(parsed.packet->serverCodes == 0x400, "event update should preserve server codes");
    BAHAMUT_REQUIRE(parsed.packet->unknown1 == 0x500, "event update should preserve first unknown");
    BAHAMUT_REQUIRE(parsed.packet->unknown2 == 0x600, "event update should preserve second unknown");
    BAHAMUT_REQUIRE(parsed.packet->eventType == 3, "event update should preserve event type");
    BAHAMUT_REQUIRE(parsed.packet->encodedLuaParams == std::vector<std::uint8_t>({ 0x01, 0x00, 0x0F, 0x42, 0x3F, 0x0F }), "event update should keep an embedded 0x0F value byte and stop at the "
                                                                                                                          "real terminator");
}

TEST_CASE("Event update packet rejects an invalid shape", "[common][event-packet]")
{
    std::optional<bahamut::protocol::SubPacket> good =
        BuildEventUpdatePacket(0x100, 0x200, 0x400, 0x500, 0x600, 3, { 0x0F });
    std::optional<bahamut::protocol::SubPacket> shortPayload =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::EventUpdate),
            0x100,
            std::vector<std::uint8_t>(0x11, 0));
    std::optional<bahamut::protocol::SubPacket> missingLuaEnd =
        BuildEventUpdatePacket(0x100, 0x200, 0x400, 0x500, 0x600, 3, { 0x01, 0x00, 0x00, 0x00, 0x01 });

    BAHAMUT_REQUIRE((good.has_value() && shortPayload.has_value() && missingLuaEnd.has_value()), "event update invalid packets should build");

    std::optional<bahamut::protocol::SubPacket> wrongOpcode =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::EventStart),
            0x100,
            good->payload);

    BAHAMUT_REQUIRE(wrongOpcode.has_value(), "event update wrong opcode packet should build");

    bahamut::protocol::map::EventUpdatePacketParseResult wrongOpcodeResult =
        bahamut::protocol::map::ParseEventUpdatePacket(*wrongOpcode);
    bahamut::protocol::map::EventUpdatePacketParseResult shortPayloadResult =
        bahamut::protocol::map::ParseEventUpdatePacket(*shortPayload);
    bahamut::protocol::map::EventUpdatePacketParseResult missingLuaEndResult =
        bahamut::protocol::map::ParseEventUpdatePacket(*missingLuaEnd);

    BAHAMUT_REQUIRE(!wrongOpcodeResult.Succeeded(), "event update should reject wrong opcode");
    BAHAMUT_REQUIRE(wrongOpcodeResult.error == bahamut::protocol::PacketParseError::InvalidOpcode, "event update should report wrong opcode");
    BAHAMUT_REQUIRE(!shortPayloadResult.Succeeded(), "event update should reject short payload");
    BAHAMUT_REQUIRE(shortPayloadResult.error == bahamut::protocol::PacketParseError::Incomplete, "event update should report short payload as incomplete");
    BAHAMUT_REQUIRE(!missingLuaEndResult.Succeeded(), "event update should reject missing Lua terminator");
    BAHAMUT_REQUIRE(missingLuaEndResult.error == bahamut::protocol::PacketParseError::Incomplete, "event update should report missing Lua terminator as incomplete");
}

TEST_CASE("Event update packet walks mixed params past an embedded terminator", "[common][event-packet]")
{
    const std::vector<std::uint8_t>             luaParams = { 0x02, 0x68, 0x69, 0x00, 0x00, 0x00, 0x0F, 0x42, 0x3F, 0x05, 0x0F };
    std::optional<bahamut::protocol::SubPacket> packet =
        BuildEventUpdatePacket(0x100, 0x200, 0x400, 0x500, 0x600, 3, luaParams, { 0xAA });
    BAHAMUT_REQUIRE(packet.has_value(), "mixed-param event update should build");

    bahamut::protocol::map::EventUpdatePacketParseResult parsed =
        bahamut::protocol::map::ParseEventUpdatePacket(*packet);

    BAHAMUT_REQUIRE(parsed.Succeeded(), "mixed-param event update should parse");
    BAHAMUT_REQUIRE(parsed.packet->encodedLuaParams == luaParams, "mixed-param walk should keep the whole blob to the real terminator "
                                                                  "and drop trailing bytes");
}

TEST_CASE("Run event function packet builds its shape", "[common][event-packet]")
{
    const std::vector<std::uint8_t>             luaParams = { 0x02, 'O', 'K', 0 };
    std::optional<bahamut::protocol::SubPacket> packet =
        bahamut::protocol::map::BuildRunEventFunctionPacket(
            0x200,
            0x300,
            "warpInn",
            2,
            "playScene",
            luaParams,
            44);

    BAHAMUT_REQUIRE(packet.has_value(), "run event function packet should build");

    BAHAMUT_REQUIRE(HasOpcode(*packet, bahamut::protocol::MapServerOpcode::RunEventFunction), "run event function should preserve opcode");
    BAHAMUT_REQUIRE((packet->gameMessage.has_value() && packet->gameMessage->timestamp == 44), "run event function should preserve timestamp");
    BAHAMUT_REQUIRE(packet->payload.size() == bahamut::protocol::map::kRunEventFunctionPayloadSize, "run event function should use payload size");
    BAHAMUT_REQUIRE(ReadUInt32At(packet->payload, 0x00) == 0x200, "run event function should write trigger actor");
    BAHAMUT_REQUIRE(ReadUInt32At(packet->payload, 0x04) == 0x300, "run event function should write owner actor");
    BAHAMUT_REQUIRE(ReadUInt8At(packet->payload, 0x08) == 2, "run event function should write event type");
    BAHAMUT_REQUIRE(PayloadMatchesString(*packet, 0x09, "warpInn"), "run event function should write event name");
    BAHAMUT_REQUIRE(PayloadMatchesString(*packet, 0x29, "playScene"), "run event function should write function name");
    BAHAMUT_REQUIRE((packet->payload[0x49] == 0x02 && packet->payload[0x4A] == 'O' && packet->payload[0x4B] == 'K' && packet->payload[0x4C] == 0 && packet->payload[0x4D] == bahamut::protocol::game::support::LUA_PARAM_END), "run event function should append Lua param terminator");
}

TEST_CASE("Kick event packet builds its shape", "[common][event-packet]")
{
    const std::vector<std::uint8_t>             luaParams = { 0x03, bahamut::protocol::game::support::LUA_PARAM_END };
    std::optional<bahamut::protocol::SubPacket> packet =
        bahamut::protocol::map::BuildKickEventPacket(
            0x200,
            0x300,
            "noticeEvent",
            5,
            luaParams,
            55);

    BAHAMUT_REQUIRE(packet.has_value(), "kick event packet should build");

    BAHAMUT_REQUIRE(HasOpcode(*packet, bahamut::protocol::MapServerOpcode::KickEvent), "kick event should preserve opcode");
    BAHAMUT_REQUIRE((packet->gameMessage.has_value() && packet->gameMessage->timestamp == 55), "kick event should preserve timestamp");
    BAHAMUT_REQUIRE(packet->payload.size() == bahamut::protocol::map::kKickEventPayloadSize, "kick event should use payload size");
    BAHAMUT_REQUIRE(ReadUInt32At(packet->payload, 0x00) == 0x200, "kick event should write trigger actor");
    BAHAMUT_REQUIRE(ReadUInt32At(packet->payload, 0x04) == 0x300, "kick event should write owner actor");
    BAHAMUT_REQUIRE(ReadUInt8At(packet->payload, 0x08) == 5, "kick event should write event type");
    BAHAMUT_REQUIRE(ReadUInt8At(packet->payload, 0x09) == 0x17, "kick event should write unknown byte");
    BAHAMUT_REQUIRE(ReadUInt16At(packet->payload, 0x0A) == 0x75DC, "kick event should write unknown short");
    BAHAMUT_REQUIRE(ReadUInt32At(packet->payload, 0x0C) == 0x30400000, "kick event should write server codes");
    BAHAMUT_REQUIRE(PayloadMatchesString(*packet, 0x10, "noticeEvent"), "kick event should write event name");
    BAHAMUT_REQUIRE((packet->payload[0x30] == 0x03 && packet->payload[0x31] == bahamut::protocol::game::support::LUA_PARAM_END && packet->payload[0x32] == 0), "kick event should preserve a terminated Lua param tail");
}

TEST_CASE("End event packet builds its shape", "[common][event-packet]")
{
    std::optional<bahamut::protocol::SubPacket> packet =
        bahamut::protocol::map::BuildEndEventPacket(
            0x200,
            0x300,
            "warpInn",
            2,
            66);

    BAHAMUT_REQUIRE(packet.has_value(), "end event packet should build");

    BAHAMUT_REQUIRE(HasOpcode(*packet, bahamut::protocol::MapServerOpcode::EndEvent), "end event should preserve opcode");
    BAHAMUT_REQUIRE((packet->gameMessage.has_value() && packet->gameMessage->timestamp == 66), "end event should preserve timestamp");
    BAHAMUT_REQUIRE(packet->payload.size() == bahamut::protocol::map::kEndEventPayloadSize, "end event should use payload size");
    BAHAMUT_REQUIRE(ReadUInt32At(packet->payload, 0x00) == 0x200, "end event should write source player actor");
    BAHAMUT_REQUIRE(ReadUInt32At(packet->payload, 0x04) == 0, "end event should preserve zero owner field");
    BAHAMUT_REQUIRE(ReadUInt8At(packet->payload, 0x08) == 2, "end event should write event type");
    BAHAMUT_REQUIRE(PayloadMatchesString(*packet, 0x09, "warpInn"), "end event should write event name");
}

TEST_CASE("Run event function packet refuses a stream the client would cut", "[common][event-packet]")
{
    // Booleans are one byte each, so the vector size is the record byte count.
    std::vector<std::uint8_t> fits(0x40, 0x04);
    std::vector<std::uint8_t> overflows(0x41, 0x04);

    const auto build = [](const std::vector<std::uint8_t>& luaParams)
    {
        return bahamut::protocol::map::BuildRunEventFunctionPacket(
            0x200, 0x300, "warpInn", 2, "playScene", luaParams);
    };

    BAHAMUT_REQUIRE(build(fits).has_value(), "0x40 record bytes should build with END past them");
    BAHAMUT_REQUIRE(!build(overflows).has_value(), "0x41 record bytes should be refused");

    fits.push_back(bahamut::protocol::game::support::LUA_PARAM_END);
    overflows.push_back(bahamut::protocol::game::support::LUA_PARAM_END);
    BAHAMUT_REQUIRE(build(fits).has_value(), "a terminated 0x40-byte record run should build");
    BAHAMUT_REQUIRE(!build(overflows).has_value(), "a terminated 0x41-byte record run should be refused");
}

TEST_CASE("Outbound event packets reject overflow", "[common][event-packet]")
{
    const std::string               longEventName(32, 'a');
    const std::string               longFunctionName(32, 'b');
    const std::vector<std::uint8_t> oversizedRunLua(
        bahamut::protocol::map::kRunEventFunctionPayloadSize,
        0x04);
    const std::vector<std::uint8_t> oversizedKickLua(
        bahamut::protocol::map::kKickEventPayloadSize,
        0x04);

    std::optional<bahamut::protocol::SubPacket> runLongEvent =
        bahamut::protocol::map::BuildRunEventFunctionPacket(
            0x200,
            0x300,
            longEventName,
            2,
            "playScene");
    std::optional<bahamut::protocol::SubPacket> runLongFunction =
        bahamut::protocol::map::BuildRunEventFunctionPacket(
            0x200,
            0x300,
            "warpInn",
            2,
            longFunctionName);
    std::optional<bahamut::protocol::SubPacket> runLongLua =
        bahamut::protocol::map::BuildRunEventFunctionPacket(
            0x200,
            0x300,
            "warpInn",
            2,
            "playScene",
            oversizedRunLua);
    std::optional<bahamut::protocol::SubPacket> kickLongLua =
        bahamut::protocol::map::BuildKickEventPacket(
            0x200,
            0x300,
            "noticeEvent",
            5,
            oversizedKickLua);
    std::optional<bahamut::protocol::SubPacket> endLongEvent =
        bahamut::protocol::map::BuildEndEventPacket(
            0x200,
            0x300,
            std::string(39, 'c'),
            2);

    BAHAMUT_REQUIRE(!runLongEvent.has_value(), "run event should reject overlong event name");
    BAHAMUT_REQUIRE(!runLongFunction.has_value(), "run event should reject overlong function name");
    BAHAMUT_REQUIRE(!runLongLua.has_value(), "run event should reject oversized Lua tail");
    BAHAMUT_REQUIRE(!kickLongLua.has_value(), "kick event should reject oversized Lua tail");
    BAHAMUT_REQUIRE(!endLongEvent.has_value(), "end event should reject overlong event name");
}

} // namespace

TEST_CASE("Typed Lua integers encode to the expected bytes", "[common][event-packet]")
{
    using namespace bahamut::protocol::game::support;
    // xivl-captures:sources/pcap-1.23b/objects/local_leve_complete.pcapng
    // SHA256 4f0793f354140478725bf2c30642a3458a854460f47fb11a7af635c8881d95cd
    // Reconstructed s2c frame 502, opcode 0x0167, text 40116:
    // body offset 0x08 contains integer 36, then end.
    const std::vector<std::pair<std::int32_t, std::vector<std::uint8_t>>> cases = {
        { 0, { 0x00, 0x00, 0x00, 0x00, 0x00, 0x0F } },
        { 36, { 0x00, 0x00, 0x00, 0x00, 0x24, 0x0F } },
        { -1, { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F } },
        { std::numeric_limits<std::int32_t>::min(), { 0x00, 0x80, 0x00, 0x00, 0x00, 0x0F } },
        { std::numeric_limits<std::int32_t>::max(), { 0x00, 0x7F, 0xFF, 0xFF, 0xFF, 0x0F } }
    };
    for (const auto& [value, expected] : cases)
    {
        std::vector<std::uint8_t> bytes;
        AppendLuaInt32(bytes, value);
        AppendLuaEnd(bytes);
        CHECK(bytes == expected);
        CHECK(FindLuaParamTerminator(bytes) == bytes.size() - 1);
    }
}

TEST_CASE("Typed Lua mixed values encode to the expected bytes", "[common][event-packet]")
{
    using namespace bahamut::protocol::game::support;
    std::vector<std::uint8_t> bytes;
    AppendLuaNil(bytes);
    AppendLuaBoolean(bytes, true);
    AppendLuaBoolean(bytes, false);
    AppendLuaActor(bytes, 0x12340F78);
    AppendLuaString(bytes, "");
    AppendLuaString(bytes, "A\x0F");
    AppendLuaByte(bytes, 0x0F);
    AppendLuaItemRef(bytes, 0x89ABCDEF, 0x01, 0x23, 0x45);
    AppendLuaEnd(bytes);
    const std::vector<std::uint8_t> expected = {
        0x05, 0x03, 0x04, 0x06, 0x12, 0x34, 0x0F, 0x78, 0x02, 0x00, 0x02, 0x41, 0x0F, 0x00, 0x0C, 0x0F, 0x07, 0x89, 0xAB, 0xCD, 0xEF, 0x01, 0x23, 0x45, 0x0F
    };
    CHECK(bytes == expected);
    CHECK(FindLuaParamTerminator(bytes) == bytes.size() - 1);
}

TEST_CASE("Typed Lua actor and item values encode to the expected bytes", "[common][event-packet]")
{
    using namespace bahamut::protocol::game::support;
    std::vector<std::uint8_t> bytes;
    AppendLuaActor(bytes, 0x0000A0F1);
    AppendLuaItem(bytes, 0x0098E5DD, 0x0000000F, 0x02);
    AppendLuaEnd(bytes);
    const std::vector<std::uint8_t> expected = {
        0x06, 0x00, 0x00, 0xA0, 0xF1, 0x0A, 0x00, 0x98, 0xE5, 0xDD, 0x00, 0x00, 0x00, 0x0F, 0x02, 0x0F
    };
    CHECK(bytes == expected);
    CHECK(FindLuaParamTerminator(bytes) == bytes.size() - 1);
}

TEST_CASE("Counted item references decode and reject malformed lists", "[common][event-packet]")
{
    using namespace bahamut::protocol::game::support;
    const std::vector<std::uint8_t> bytes = {
        0x08, 0x00, 0x00, 0x0F, 0x10, 0x00, 0x0F, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x11, 0x00, 0x10, 0x0F
    };
    const auto list = DecodeLuaItemReferenceList(std::span(bytes).subspan(1));
    REQUIRE(list.has_value());
    CHECK(list->actorId == 0x00000F10);
    REQUIRE(list->references.size() == 3);
    CHECK(list->references[0].slot == 15);
    CHECK(list->references[1].slot == 16);
    CHECK(list->references[2].slot == 17);
    CHECK(list->encodedSize == 16);
    CHECK(FindLuaParamTerminator(bytes) == bytes.size() - 1);

    auto badLength = bytes;
    badLength[15]  = 15;
    CHECK(!DecodeLuaItemReferenceList(std::span(badLength).subspan(1)).has_value());
    CHECK(!FindLuaParamTerminator(badLength).has_value());

    auto badCount = bytes;
    badCount[8]   = 4;
    CHECK(!DecodeLuaItemReferenceList(std::span(badCount).subspan(1)).has_value());
    CHECK(!FindLuaParamTerminator(badCount).has_value());

    auto truncated = bytes;
    truncated.erase(truncated.begin() + 15);
    CHECK(!DecodeLuaItemReferenceList(std::span(truncated).subspan(1)).has_value());
    CHECK(!FindLuaParamTerminator(truncated).has_value());
}
