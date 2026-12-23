#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "harness/packet_opcode.h"
#include "harness/require.h"
#include "protocol/byte_buffer.h"
#include "protocol/game/c2s/0x01d0_faq_list_request.h"
#include "protocol/game/c2s/0x01d1_faq_body_request.h"
#include "protocol/game/c2s/0x01d2_gm_ticket_issues_request.h"
#include "protocol/game/c2s/0x01d3_start_gm_ticket_request.h"
#include "protocol/game/c2s/0x01d4_gm_ticket_request.h"
#include "protocol/game/c2s/0x01d5_gm_support_ticket.h"
#include "protocol/game/c2s/0x01d6_end_gm_ticket_request.h"
#include "protocol/game/s2c/0x01d0_faq_list_response.h"
#include "protocol/game/s2c/0x01d1_faq_body_response.h"
#include "protocol/game/s2c/0x01d2_issue_list_response.h"
#include "protocol/game/s2c/0x01d3_start_gm_ticket.h"
#include "protocol/game/s2c/0x01d4_gm_ticket.h"
#include "protocol/game/s2c/0x01d5_gm_ticket_sent_response.h"
#include "protocol/game/s2c/0x01d6_end_gm_ticket.h"
#include "protocol/opcodes.h"
#include "protocol/sub_packet.h"

namespace
{

bool WritePaddedAscii(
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

std::optional<bahamut::protocol::SubPacket> BuildFaqListRequestPacket(
    std::uint32_t             sessionId,
    std::uint32_t             languageCode,
    std::uint32_t             unknown,
    std::vector<std::uint8_t> trailingBytes = {})
{
    bahamut::protocol::ByteWriter payload(
        bahamut::protocol::map::kFaqListRequestPayloadSize + trailingBytes.size());
    if (!payload.WriteUInt32(languageCode) || !payload.WriteUInt32(unknown) || !payload.WriteBytes(trailingBytes))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::FaqListRequest),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildFaqBodyRequestPacket(
    std::uint32_t             sessionId,
    std::uint32_t             faqIndex,
    std::uint32_t             languageCode,
    std::vector<std::uint8_t> trailingBytes = {})
{
    bahamut::protocol::ByteWriter payload(
        bahamut::protocol::map::kFaqBodyRequestPayloadSize + trailingBytes.size());
    if (!payload.WriteUInt32(faqIndex) || !payload.WriteUInt32(languageCode) || !payload.WriteBytes(trailingBytes))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::FaqBodyRequest),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildGMTicketIssuesRequestPacket(
    std::uint32_t             sessionId,
    std::uint32_t             languageCode,
    std::vector<std::uint8_t> trailingBytes = {})
{
    bahamut::protocol::ByteWriter payload(
        bahamut::protocol::map::kGmTicketIssuesRequestPayloadSize + trailingBytes.size());
    if (!payload.WriteUInt32(languageCode) || !payload.WriteBytes(trailingBytes))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::GMTicketIssuesRequest),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildStartGMTicketRequestPacket(
    std::uint32_t             sessionId,
    std::vector<std::uint8_t> payloadBytes = {})
{
    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::StartGMTicketRequest),
        sessionId,
        payloadBytes);
}

std::optional<bahamut::protocol::SubPacket> BuildGMTicketRequestPacket(
    std::uint32_t             sessionId,
    std::vector<std::uint8_t> payloadBytes = {})
{
    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::GMTicketRequest),
        sessionId,
        payloadBytes);
}

std::optional<bahamut::protocol::SubPacket> BuildGMSupportTicketPacket(
    std::uint32_t    sessionId,
    std::uint32_t    languageCode,
    std::uint32_t    issueIndex,
    std::string_view title,
    std::string_view body)
{
    bahamut::protocol::ByteWriter payload(
        bahamut::protocol::map::kGmSupportTicketFullPayloadSize);
    if (!payload.WriteUInt32(languageCode) || !payload.WriteUInt32(issueIndex) || !WritePaddedAscii(payload, title, bahamut::protocol::map::kGmSupportTicketTitleSize) || !WritePaddedAscii(payload, body, bahamut::protocol::map::kGmSupportTicketBodySize))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::GMSupportTicket),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildEndGMTicketRequestPacket(
    std::uint32_t             sessionId,
    std::vector<std::uint8_t> payloadBytes = {})
{
    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::EndGMTicketRequest),
        sessionId,
        payloadBytes);
}

TEST_CASE("FAQ list request packet parses its fields", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> packet =
        BuildFaqListRequestPacket(0x100, 2, 0xAABBCCDD, { 0x55 });

    BAHAMUT_REQUIRE(packet.has_value(), "FAQ list request packet should build");

    bahamut::protocol::map::FaqListRequestPacketParseResult parsed =
        bahamut::protocol::map::ParseFaqListRequestPacket(*packet);

    BAHAMUT_REQUIRE(parsed.Succeeded(), "FAQ list request should parse");
    BAHAMUT_REQUIRE(parsed.packet->languageCode == 2, "FAQ list request should preserve language code");
    BAHAMUT_REQUIRE(parsed.packet->unknown == 0xAABBCCDD, "FAQ list request should preserve unknown field");
}

TEST_CASE("FAQ list request packet rejects an invalid shape", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> good =
        BuildFaqListRequestPacket(0x100, 2, 0);
    std::optional<bahamut::protocol::SubPacket> shortPayload =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::FaqListRequest),
            0x100,
            std::vector<std::uint8_t>(
                bahamut::protocol::map::kFaqListRequestPayloadSize - 1,
                0));

    BAHAMUT_REQUIRE((good.has_value() && shortPayload.has_value()), "invalid FAQ list request packets should build");

    std::optional<bahamut::protocol::SubPacket> wrongOpcode =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::FriendStatusRequest),
            0x100,
            good->payload);

    BAHAMUT_REQUIRE(wrongOpcode.has_value(), "wrong opcode FAQ list request should build");

    bahamut::protocol::map::FaqListRequestPacketParseResult wrongOpcodeResult =
        bahamut::protocol::map::ParseFaqListRequestPacket(*wrongOpcode);
    bahamut::protocol::map::FaqListRequestPacketParseResult shortPayloadResult =
        bahamut::protocol::map::ParseFaqListRequestPacket(*shortPayload);

    BAHAMUT_REQUIRE(!wrongOpcodeResult.Succeeded(), "FAQ list request should reject wrong opcode");
    BAHAMUT_REQUIRE(wrongOpcodeResult.error == bahamut::protocol::PacketParseError::InvalidOpcode, "FAQ list request should report wrong opcode");
    BAHAMUT_REQUIRE(!shortPayloadResult.Succeeded(), "FAQ list request should reject short payload");
    BAHAMUT_REQUIRE(shortPayloadResult.error == bahamut::protocol::PacketParseError::Incomplete, "FAQ list request should report short payload as incomplete");
}

TEST_CASE("FAQ list response packet builds its shape", "[common][support-desk-packet]")
{
    std::array<std::string_view, 3> titles = {
        "Testing FAQ1",
        "Coded style!",
        "third entry"
    };
    std::optional<bahamut::protocol::SubPacket> packet =
        bahamut::protocol::map::BuildFaqListResponsePacket(0x100, titles, 0x11223344);

    BAHAMUT_REQUIRE(packet.has_value(), "FAQ list response packet should build");

    const std::size_t firstOffset  = 0;
    const std::size_t secondOffset = bahamut::protocol::map::kFaqListResponseTitleSize;
    const std::size_t thirdOffset  = secondOffset + bahamut::protocol::map::kFaqListResponseTitleSize;
    const std::size_t fourthOffset = thirdOffset + bahamut::protocol::map::kFaqListResponseTitleSize;

    BAHAMUT_REQUIRE(HasOpcode(*packet, bahamut::protocol::MapServerOpcode::FaqListResponse), "FAQ list response should preserve opcode");
    BAHAMUT_REQUIRE((packet->gameMessage.has_value() && packet->gameMessage->timestamp == 0x11223344), "FAQ list response should preserve timestamp");
    BAHAMUT_REQUIRE(packet->header.subpacketSize == 0x2B8, "FAQ list response should preserve subpacket size");
    BAHAMUT_REQUIRE(packet->payload.size() == bahamut::protocol::map::kFaqListResponsePayloadSize, "FAQ list response should use payload size");
    BAHAMUT_REQUIRE(packet->payload[firstOffset] == 'T', "FAQ list response should write first title");
    BAHAMUT_REQUIRE(packet->payload[secondOffset] == 'C', "FAQ list response should write second title");
    BAHAMUT_REQUIRE(packet->payload[thirdOffset] == 't', "FAQ list response should write third title");
    BAHAMUT_REQUIRE(packet->payload[fourthOffset] == 0, "FAQ list response should zero unused title slots");
}

TEST_CASE("FAQ body request packet parses its fields", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> packet =
        BuildFaqBodyRequestPacket(0x100, 4, 2, { 0xAA });

    BAHAMUT_REQUIRE(packet.has_value(), "FAQ body request packet should build");

    bahamut::protocol::map::FaqBodyRequestPacketParseResult parsed =
        bahamut::protocol::map::ParseFaqBodyRequestPacket(*packet);

    BAHAMUT_REQUIRE(parsed.Succeeded(), "FAQ body request should parse");
    BAHAMUT_REQUIRE(parsed.packet->faqIndex == 4, "FAQ body request should preserve FAQ index");
    BAHAMUT_REQUIRE(parsed.packet->languageCode == 2, "FAQ body request should preserve language code");
}

TEST_CASE("FAQ body request packet rejects an invalid shape", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> good =
        BuildFaqBodyRequestPacket(0x100, 4, 2);
    std::optional<bahamut::protocol::SubPacket> shortPayload =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::FaqBodyRequest),
            0x100,
            std::vector<std::uint8_t>(
                bahamut::protocol::map::kFaqBodyRequestPayloadSize - 1,
                0));

    BAHAMUT_REQUIRE((good.has_value() && shortPayload.has_value()), "invalid FAQ body request packets should build");

    std::optional<bahamut::protocol::SubPacket> wrongOpcode =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::FaqListRequest),
            0x100,
            good->payload);

    BAHAMUT_REQUIRE(wrongOpcode.has_value(), "wrong opcode FAQ body request should build");

    bahamut::protocol::map::FaqBodyRequestPacketParseResult wrongOpcodeResult =
        bahamut::protocol::map::ParseFaqBodyRequestPacket(*wrongOpcode);
    bahamut::protocol::map::FaqBodyRequestPacketParseResult shortPayloadResult =
        bahamut::protocol::map::ParseFaqBodyRequestPacket(*shortPayload);

    BAHAMUT_REQUIRE(!wrongOpcodeResult.Succeeded(), "FAQ body request should reject wrong opcode");
    BAHAMUT_REQUIRE(wrongOpcodeResult.error == bahamut::protocol::PacketParseError::InvalidOpcode, "FAQ body request should report wrong opcode");
    BAHAMUT_REQUIRE(!shortPayloadResult.Succeeded(), "FAQ body request should reject short payload");
    BAHAMUT_REQUIRE(shortPayloadResult.error == bahamut::protocol::PacketParseError::Incomplete, "FAQ body request should report short payload as incomplete");
}

TEST_CASE("FAQ body response packet builds its shape", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> packet =
        bahamut::protocol::map::BuildFaqBodyResponsePacket(
            0x100,
            "HERE IS A GIANT BODY. Nothing else to say!",
            0x55667788);

    BAHAMUT_REQUIRE(packet.has_value(), "FAQ body response packet should build");

    const std::size_t textOffset = bahamut::protocol::map::kFaqBodyResponseTextOffset;

    BAHAMUT_REQUIRE(HasOpcode(*packet, bahamut::protocol::MapServerOpcode::FaqBodyResponse), "FAQ body response should preserve opcode");
    BAHAMUT_REQUIRE((packet->gameMessage.has_value() && packet->gameMessage->timestamp == 0x55667788), "FAQ body response should preserve timestamp");
    BAHAMUT_REQUIRE(packet->header.subpacketSize == 0x587, "FAQ body response should preserve subpacket size");
    BAHAMUT_REQUIRE(packet->payload.size() == bahamut::protocol::map::kFaqBodyResponsePayloadSize, "FAQ body response should use payload size");
    BAHAMUT_REQUIRE((packet->payload[0] == 0 && packet->payload[3] == 0), "FAQ body response should zero the leading field");
    BAHAMUT_REQUIRE(packet->payload[textOffset] == 'H', "FAQ body response should write body text at offset");
    BAHAMUT_REQUIRE(packet->payload[textOffset + 1] == 'E', "FAQ body response should write body text bytes");
    BAHAMUT_REQUIRE(packet->payload.back() == 0, "FAQ body response should zero-fill trailing bytes");
}

TEST_CASE("GM ticket issues request packet parses its fields", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> packet =
        BuildGMTicketIssuesRequestPacket(0x100, 2, { 0xAA });

    BAHAMUT_REQUIRE(packet.has_value(), "GM ticket issues request packet should build");

    bahamut::protocol::map::GMTicketIssuesRequestPacketParseResult parsed =
        bahamut::protocol::map::ParseGMTicketIssuesRequestPacket(*packet);

    BAHAMUT_REQUIRE(parsed.Succeeded(), "GM ticket issues request should parse");
    BAHAMUT_REQUIRE(parsed.packet->languageCode == 2, "GM ticket issues request should preserve language code");
}

TEST_CASE("GM ticket issues request packet rejects an invalid shape", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> good =
        BuildGMTicketIssuesRequestPacket(0x100, 2);
    std::optional<bahamut::protocol::SubPacket> shortPayload =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::GMTicketIssuesRequest),
            0x100,
            std::vector<std::uint8_t>(
                bahamut::protocol::map::kGmTicketIssuesRequestPayloadSize - 1,
                0));

    BAHAMUT_REQUIRE((good.has_value() && shortPayload.has_value()), "invalid GM ticket issues request packets should build");

    std::optional<bahamut::protocol::SubPacket> wrongOpcode =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::FaqBodyRequest),
            0x100,
            good->payload);

    BAHAMUT_REQUIRE(wrongOpcode.has_value(), "wrong opcode GM ticket issues request should build");

    bahamut::protocol::map::GMTicketIssuesRequestPacketParseResult wrongOpcodeResult =
        bahamut::protocol::map::ParseGMTicketIssuesRequestPacket(*wrongOpcode);
    bahamut::protocol::map::GMTicketIssuesRequestPacketParseResult shortPayloadResult =
        bahamut::protocol::map::ParseGMTicketIssuesRequestPacket(*shortPayload);

    BAHAMUT_REQUIRE(!wrongOpcodeResult.Succeeded(), "GM ticket issues request should reject wrong opcode");
    BAHAMUT_REQUIRE(wrongOpcodeResult.error == bahamut::protocol::PacketParseError::InvalidOpcode, "GM ticket issues request should report wrong opcode");
    BAHAMUT_REQUIRE(!shortPayloadResult.Succeeded(), "GM ticket issues request should reject short payload");
    BAHAMUT_REQUIRE(shortPayloadResult.error == bahamut::protocol::PacketParseError::Incomplete, "GM ticket issues request should report short payload as incomplete");
}

TEST_CASE("Issue list response packet builds its shape", "[common][support-desk-packet]")
{
    std::array<std::string_view, 6> issues = {
        "Test1",
        "Test2",
        "Test3",
        "Test4",
        "Test5",
        "Ignored"
    };
    std::optional<bahamut::protocol::SubPacket> packet =
        bahamut::protocol::map::BuildIssueListResponsePacket(0x100, issues, 0x66778899);

    BAHAMUT_REQUIRE(packet.has_value(), "issue list response packet should build");

    const std::size_t secondOffset = bahamut::protocol::map::kIssueListResponseIssueSize;
    const std::size_t fifthOffset  = bahamut::protocol::map::kIssueListResponseIssueSize * 4;

    BAHAMUT_REQUIRE(HasOpcode(*packet, bahamut::protocol::MapServerOpcode::IssueListResponse), "issue list response should preserve opcode");
    BAHAMUT_REQUIRE((packet->gameMessage.has_value() && packet->gameMessage->timestamp == 0x66778899), "issue list response should preserve timestamp");
    BAHAMUT_REQUIRE(packet->header.subpacketSize == 0x160, "issue list response should preserve subpacket size");
    BAHAMUT_REQUIRE(packet->payload.size() == bahamut::protocol::map::kIssueListResponsePayloadSize, "issue list response should use payload size");
    BAHAMUT_REQUIRE(packet->payload[0] == 'T', "issue list response should write first issue");
    BAHAMUT_REQUIRE(packet->payload[secondOffset] == 'T', "issue list response should write second issue");
    BAHAMUT_REQUIRE(packet->payload[fifthOffset] == 'T', "issue list response should write fifth issue");
    BAHAMUT_REQUIRE(packet->payload.back() == 0, "issue list response should zero trailing bytes");
}

TEST_CASE("Start GM ticket request packet accepts its opcode", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> packet =
        BuildStartGMTicketRequestPacket(0x100, { 0xAA });

    BAHAMUT_REQUIRE(packet.has_value(), "start GM ticket request packet should build");

    bahamut::protocol::map::StartGMTicketRequestPacketParseResult parsed =
        bahamut::protocol::map::ParseStartGMTicketRequestPacket(*packet);

    BAHAMUT_REQUIRE(parsed.Succeeded(), "start GM ticket request should parse by opcode");
}

TEST_CASE("Start GM ticket request packet rejects the wrong opcode", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> packet =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::GMTicketIssuesRequest),
            0x100,
            {});

    BAHAMUT_REQUIRE(packet.has_value(), "wrong opcode start GM ticket request should build");

    bahamut::protocol::map::StartGMTicketRequestPacketParseResult parsed =
        bahamut::protocol::map::ParseStartGMTicketRequestPacket(*packet);

    BAHAMUT_REQUIRE(!parsed.Succeeded(), "start GM ticket request should reject wrong opcode");
    BAHAMUT_REQUIRE(parsed.error == bahamut::protocol::PacketParseError::InvalidOpcode, "start GM ticket request should report wrong opcode");
}

TEST_CASE("Start GM ticket packet builds its shape", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> unavailable =
        bahamut::protocol::map::BuildStartGMTicketPacket(0x100, false, 0xAABBCCDD);
    std::optional<bahamut::protocol::SubPacket> available =
        bahamut::protocol::map::BuildStartGMTicketPacket(0x100, true);

    BAHAMUT_REQUIRE((unavailable.has_value() && available.has_value()), "start GM ticket packets should build");

    BAHAMUT_REQUIRE(HasOpcode(*unavailable, bahamut::protocol::MapServerOpcode::StartGMTicket), "start GM ticket packet should preserve opcode");
    BAHAMUT_REQUIRE((unavailable->gameMessage.has_value() && unavailable->gameMessage->timestamp == 0xAABBCCDD), "start GM ticket packet should preserve timestamp");
    BAHAMUT_REQUIRE(unavailable->header.subpacketSize == 0x28, "start GM ticket packet should preserve subpacket size");
    BAHAMUT_REQUIRE(unavailable->payload.size() == bahamut::protocol::map::kStartGmTicketPayloadSize, "start GM ticket packet should use payload size");
    BAHAMUT_REQUIRE(unavailable->payload[0] == 0, "start GM ticket packet should write false flag");
    BAHAMUT_REQUIRE(available->payload[0] == 1, "start GM ticket packet should write true flag");
    BAHAMUT_REQUIRE(unavailable->payload[7] == 0, "start GM ticket packet should zero trailing bytes");
}

TEST_CASE("GM ticket request packet accepts its opcode", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> packet =
        BuildGMTicketRequestPacket(0x100, { 0xAA });

    BAHAMUT_REQUIRE(packet.has_value(), "GM ticket request packet should build");

    bahamut::protocol::map::GMTicketRequestPacketParseResult parsed =
        bahamut::protocol::map::ParseGMTicketRequestPacket(*packet);

    BAHAMUT_REQUIRE(parsed.Succeeded(), "GM ticket request should parse by opcode");
}

TEST_CASE("GM ticket request packet rejects the wrong opcode", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> packet =
        BuildStartGMTicketRequestPacket(0x100);

    BAHAMUT_REQUIRE(packet.has_value(), "wrong opcode GM ticket request should build");

    bahamut::protocol::map::GMTicketRequestPacketParseResult parsed =
        bahamut::protocol::map::ParseGMTicketRequestPacket(*packet);

    BAHAMUT_REQUIRE(!parsed.Succeeded(), "GM ticket request should reject wrong opcode");
    BAHAMUT_REQUIRE(parsed.error == bahamut::protocol::PacketParseError::InvalidOpcode, "GM ticket request should report wrong opcode");
}

TEST_CASE("GM ticket packet builds its shape", "[common][support-desk-packet]")
{
    constexpr std::string_view                  title = "This is a GM Ticket Title";
    constexpr std::string_view                  body  = "This is a GM Ticket Body.";
    std::optional<bahamut::protocol::SubPacket> packet =
        bahamut::protocol::map::BuildGMTicketPacket(0x100, title, body, 0x11223344);

    BAHAMUT_REQUIRE(packet.has_value(), "GM ticket packet should build");

    BAHAMUT_REQUIRE(HasOpcode(*packet, bahamut::protocol::MapServerOpcode::GMTicket), "GM ticket packet should preserve opcode");
    BAHAMUT_REQUIRE((packet->gameMessage.has_value() && packet->gameMessage->timestamp == 0x11223344), "GM ticket packet should preserve timestamp");
    BAHAMUT_REQUIRE(packet->header.subpacketSize == 0x8A0, "GM ticket packet should preserve subpacket size");
    BAHAMUT_REQUIRE(packet->payload.size() == bahamut::protocol::map::kGmTicketPayloadSize, "GM ticket packet should use payload size");
    BAHAMUT_REQUIRE(packet->payload[0] == 'T', "GM ticket packet should write title at offset 0");
    BAHAMUT_REQUIRE(packet->payload[title.size()] == 0, "GM ticket packet should zero-pad title slot");
    BAHAMUT_REQUIRE(packet->payload[bahamut::protocol::map::kGmTicketBodyOffset] == 'T', "GM ticket packet should write body at body offset");
    BAHAMUT_REQUIRE(packet->payload[bahamut::protocol::map::kGmTicketBodyOffset + body.size()] == 0, "GM ticket packet should zero-pad body slot");
    BAHAMUT_REQUIRE(packet->payload.back() == 0, "GM ticket packet should zero trailing bytes");
}

TEST_CASE("Support desk text rows stay terminated valid UTF-8", "[common][support-desk-packet]")
{
    // 126 ASCII bytes, then a two-byte character that cannot fit before the NUL.
    const std::string                     title = std::string(126, 't') + "\xC3\xA9";
    const std::array<std::string_view, 1> titles{ title };

    const auto ticket = bahamut::protocol::map::BuildGMTicketPacket(0x100, title, "body", 1);
    const auto list   = bahamut::protocol::map::BuildFaqListResponsePacket(0x100, titles, 1);
    BAHAMUT_REQUIRE((ticket.has_value() && list.has_value()), "long support desk titles should build");

    for (const auto* payload : { &ticket->payload, &list->payload })
    {
        BAHAMUT_REQUIRE(((*payload)[125] == 't' && (*payload)[126] == 0 && (*payload)[127] == 0),
                        "the row should drop the whole character and end in NUL");
    }
}

TEST_CASE("GM ticket body is cut on a UTF-8 boundary before its NUL", "[common][support-desk-packet]")
{
    constexpr std::size_t kBodyText = bahamut::protocol::map::kGmTicketBodySize - 1;
    // The two-byte character straddles the last byte before the NUL.
    const std::string body = std::string(kBodyText - 1, 'b') + "\xC3\xA9" + "tail";

    const auto ticket = bahamut::protocol::map::BuildGMTicketPacket(0x100, "title", body, 1);
    const auto full   = bahamut::protocol::map::BuildGMTicketPacket(0x100, "title", std::string(kBodyText + 1, 'b'), 1);
    BAHAMUT_REQUIRE((ticket.has_value() && full.has_value()), "long GM ticket bodies should build");
    BAHAMUT_REQUIRE((ticket->payload.size() == 0x880 && full->payload.size() == 0x880), "GM ticket payload should be 0x880 bytes");

    const std::size_t offset = bahamut::protocol::map::kGmTicketBodyOffset;
    BAHAMUT_REQUIRE(ticket->payload[offset + kBodyText - 2] == 'b', "the body should keep the text before the split character");
    BAHAMUT_REQUIRE((ticket->payload[offset + kBodyText - 1] == 0 && ticket->payload.back() == 0),
                    "the body should drop the whole character and zero the rest");
    BAHAMUT_REQUIRE((full->payload[offset + kBodyText - 1] == 'b' && full->payload.back() == 0),
                    "a full body should keep its last byte for the NUL");
}

TEST_CASE("GM support ticket packet parses its fields", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> packet =
        BuildGMSupportTicketPacket(0x100, 2, 4, "Ticket title", "Ticket body");

    BAHAMUT_REQUIRE(packet.has_value(), "GM support ticket packet should build");

    bahamut::protocol::map::GMSupportTicketPacketParseResult parsed =
        bahamut::protocol::map::ParseGMSupportTicketPacket(*packet);

    BAHAMUT_REQUIRE(parsed.Succeeded(), "GM support ticket should parse");
    BAHAMUT_REQUIRE(parsed.packet->languageCode == 2, "GM support ticket should preserve language code");
    BAHAMUT_REQUIRE(parsed.packet->ticketIssueIndex == 4, "GM support ticket should preserve issue index");
    BAHAMUT_REQUIRE(parsed.packet->ticketTitle == "Ticket title", "GM support ticket should preserve title");
    BAHAMUT_REQUIRE(parsed.packet->ticketBody == "Ticket body", "GM support ticket should preserve body");
}

TEST_CASE("GM support ticket packet stops fields at the first NUL", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> packet = BuildGMSupportTicketPacket(
        0x100, 2, 4, std::string_view("Title\0junk", 10), std::string_view("Body\0junk", 9));

    BAHAMUT_REQUIRE(packet.has_value(), "GM support ticket with post-NUL bytes should build");

    bahamut::protocol::map::GMSupportTicketPacketParseResult parsed =
        bahamut::protocol::map::ParseGMSupportTicketPacket(*packet);

    BAHAMUT_REQUIRE(parsed.Succeeded(), "GM support ticket with post-NUL bytes should parse");
    BAHAMUT_REQUIRE(parsed.packet->ticketTitle == "Title", "GM support title should end at the first NUL");
    BAHAMUT_REQUIRE(parsed.packet->ticketBody == "Body", "GM support body should end at the first NUL");
}

TEST_CASE("GM support ticket packet accepts a header-only payload", "[common][support-desk-packet]")
{
    bahamut::protocol::ByteWriter payload(bahamut::protocol::map::kGmSupportTicketHeaderSize);
    REQUIRE((payload.WriteUInt32(2) && payload.WriteUInt32(4)));

    std::optional<bahamut::protocol::SubPacket> packet =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::GMSupportTicket),
            0x100,
            payload.Bytes());

    BAHAMUT_REQUIRE(packet.has_value(), "header-only GM support ticket packet should build");

    bahamut::protocol::map::GMSupportTicketPacketParseResult parsed =
        bahamut::protocol::map::ParseGMSupportTicketPacket(*packet);

    BAHAMUT_REQUIRE(parsed.Succeeded(), "header-only GM support ticket should parse");
    BAHAMUT_REQUIRE(parsed.packet->ticketTitle.empty(), "header-only GM support ticket should use empty title");
    BAHAMUT_REQUIRE(parsed.packet->ticketBody.empty(), "header-only GM support ticket should use empty body");
}

TEST_CASE("GM support ticket packet rejects an invalid shape", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> good =
        BuildGMSupportTicketPacket(0x100, 2, 4, "Ticket title", "Ticket body");
    std::optional<bahamut::protocol::SubPacket> shortPayload =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::GMSupportTicket),
            0x100,
            std::vector<std::uint8_t>(
                bahamut::protocol::map::kGmSupportTicketHeaderSize - 1,
                0));

    BAHAMUT_REQUIRE((good.has_value() && shortPayload.has_value()), "invalid GM support ticket packets should build");

    std::optional<bahamut::protocol::SubPacket> wrongOpcode =
        BuildGMTicketRequestPacket(0x100, good->payload);

    BAHAMUT_REQUIRE(wrongOpcode.has_value(), "wrong opcode GM support ticket should build");

    bahamut::protocol::map::GMSupportTicketPacketParseResult wrongOpcodeResult =
        bahamut::protocol::map::ParseGMSupportTicketPacket(*wrongOpcode);
    bahamut::protocol::map::GMSupportTicketPacketParseResult shortPayloadResult =
        bahamut::protocol::map::ParseGMSupportTicketPacket(*shortPayload);

    BAHAMUT_REQUIRE(!wrongOpcodeResult.Succeeded(), "GM support ticket should reject wrong opcode");
    BAHAMUT_REQUIRE(wrongOpcodeResult.error == bahamut::protocol::PacketParseError::InvalidOpcode, "GM support ticket should report wrong opcode");
    BAHAMUT_REQUIRE(!shortPayloadResult.Succeeded(), "GM support ticket should reject short header");
    BAHAMUT_REQUIRE(shortPayloadResult.error == bahamut::protocol::PacketParseError::Incomplete, "GM support ticket should report short header as incomplete");
}

TEST_CASE("GM ticket sent response packet builds its shape", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> sent =
        bahamut::protocol::map::BuildGMTicketSentResponsePacket(0x100, true, 0xAABBCCDD);
    std::optional<bahamut::protocol::SubPacket> failed =
        bahamut::protocol::map::BuildGMTicketSentResponsePacket(0x100, false);

    BAHAMUT_REQUIRE((sent.has_value() && failed.has_value()), "GM ticket sent response packets should build");

    BAHAMUT_REQUIRE(HasOpcode(*sent, bahamut::protocol::MapServerOpcode::GMTicketSentResponse), "GM ticket sent response should preserve opcode");
    BAHAMUT_REQUIRE((sent->gameMessage.has_value() && sent->gameMessage->timestamp == 0xAABBCCDD), "GM ticket sent response should preserve timestamp");
    BAHAMUT_REQUIRE(sent->header.subpacketSize == 0x28, "GM ticket sent response should preserve subpacket size");
    BAHAMUT_REQUIRE(sent->payload.size() == bahamut::protocol::map::kGmTicketSentResponsePayloadSize, "GM ticket sent response should use payload size");
    BAHAMUT_REQUIRE(sent->payload[0] == 1, "GM ticket sent response should write true flag");
    BAHAMUT_REQUIRE(failed->payload[0] == 0, "GM ticket sent response should write false flag");
    BAHAMUT_REQUIRE(sent->payload.back() == 0, "GM ticket sent response should zero trailing bytes");
}

TEST_CASE("End GM ticket request packet accepts its opcode", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> packet =
        BuildEndGMTicketRequestPacket(0x100, { 0xAA });

    BAHAMUT_REQUIRE(packet.has_value(), "end GM ticket request packet should build");

    bahamut::protocol::map::EndGMTicketRequestPacketParseResult parsed =
        bahamut::protocol::map::ParseEndGMTicketRequestPacket(*packet);

    BAHAMUT_REQUIRE(parsed.Succeeded(), "end GM ticket request should parse by opcode");
}

TEST_CASE("End GM ticket request packet rejects the wrong opcode", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> packet =
        BuildGMTicketRequestPacket(0x100);

    BAHAMUT_REQUIRE(packet.has_value(), "wrong opcode end GM ticket request should build");

    bahamut::protocol::map::EndGMTicketRequestPacketParseResult parsed =
        bahamut::protocol::map::ParseEndGMTicketRequestPacket(*packet);

    BAHAMUT_REQUIRE(!parsed.Succeeded(), "end GM ticket request should reject wrong opcode");
    BAHAMUT_REQUIRE(parsed.error == bahamut::protocol::PacketParseError::InvalidOpcode, "end GM ticket request should report wrong opcode");
}

TEST_CASE("End GM ticket packet builds its shape", "[common][support-desk-packet]")
{
    std::optional<bahamut::protocol::SubPacket> packet =
        bahamut::protocol::map::BuildEndGMTicketPacket(0x100, true, 0x11223344);

    BAHAMUT_REQUIRE(packet.has_value(), "end GM ticket packet should build");

    BAHAMUT_REQUIRE(HasOpcode(*packet, bahamut::protocol::MapServerOpcode::EndGMTicket), "end GM ticket packet should preserve opcode");
    BAHAMUT_REQUIRE((packet->gameMessage.has_value() && packet->gameMessage->timestamp == 0x11223344), "end GM ticket packet should preserve timestamp");
    BAHAMUT_REQUIRE(packet->header.subpacketSize == 0x28, "end GM ticket packet should preserve subpacket size");
    BAHAMUT_REQUIRE(packet->payload.size() == bahamut::protocol::map::kEndGmTicketPayloadSize, "end GM ticket packet should use payload size");
    BAHAMUT_REQUIRE(packet->payload[0] == 1, "end GM ticket packet should write true flag");
    BAHAMUT_REQUIRE(packet->payload.back() == 0, "end GM ticket packet should zero trailing bytes");

    const auto failed = bahamut::protocol::map::BuildEndGMTicketPacket(0x100, false);
    BAHAMUT_REQUIRE((failed.has_value() && failed->payload[0] == 0), "end GM ticket packet should write false flag");
}

} // namespace
