#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "common/db/keyed_fake_database.h"
#include "db/database.h"
#include "fixtures/log_capture.h"
#include "gm_command_parser.h"
#include "harness/character_interface_database.h"
#include "harness/event_packet_harness.h"
#include "harness/packet_opcode.h"
#include "harness/payload_read.h"
#include "harness/require.h"
#include "harness/starter_actions.h"
#include "harness/zone_registry_fixture.h"
#include "hash/murmur2.h"
#include "inventory/item_persistence.h"
#include "log/log.h"
#include "log/logging_settings.h"
#include "map_lua_runtime_tests_common.h"
#include "map_runtime.h"
#include "map_runtime_inventory.h"
#include "map_session_container.h"
#include "map_settings.h"
#include "parameter_data.h"
#include "protocol/byte_buffer.h"
#include "protocol/game/c2s/0x0002_unknown_0x02.h"
#include "protocol/game/c2s/0x0003_chat.h"
#include "protocol/game/c2s/0x00cd_set_target.h"
#include "protocol/game/c2s/0x00ce_unknown_0xce.h"
#include "protocol/game/c2s/0x012f_actor_work_update.h"
#include "protocol/game/c2s/0x01c3_start_recruiting_request.h"
#include "protocol/game/c2s/0x01c7_recruitment_search_request.h"
#include "protocol/game/c2s/0x01c9_add_blacklist.h"
#include "protocol/game/c2s/0x01ce_friendlist_request.h"
#include "protocol/game/c2s/0x01d0_faq_list_request.h"
#include "protocol/game/c2s/0x01d1_faq_body_request.h"
#include "protocol/game/c2s/0x01d2_gm_ticket_issues_request.h"
#include "protocol/game/c2s/0x01d5_gm_support_ticket.h"
#include "protocol/game/s2c/0x0001_pong.h"
#include "protocol/game/s2c/0x0002_unknown_0x02.h"
#include "protocol/game/s2c/0x0003_send_message.h"
#include "protocol/game/s2c/0x00d0_set_actor_speed.h"
#include "protocol/game/s2c/0x0134_set_actor_state.h"
#include "protocol/game/s2c/0x0137_set_actor_property.h"
#include "protocol/game/s2c/0x01c8_current_recruitment_details.h"
#include "protocol/game/s2c/0x01cb_send_blacklist.h"
#include "protocol/game/s2c/0x01cc_friendlist_added.h"
#include "protocol/game/s2c/0x01ce_send_friendlist.h"
#include "protocol/game/s2c/0x01cf_friend_status.h"
#include "protocol/game/s2c/0x01d0_faq_list_response.h"
#include "protocol/game/s2c/0x01d1_faq_body_response.h"
#include "protocol/game/s2c/0x01d2_issue_list_response.h"
#include "protocol/game/s2c/0x01d3_start_gm_ticket.h"
#include "protocol/game/s2c/0x01d4_gm_ticket.h"
#include "protocol/game/s2c/0x01d5_gm_ticket_sent_response.h"
#include "protocol/game/s2c/0x01d6_end_gm_ticket.h"
#include "protocol/game/support/wire_util.h"
#include "protocol/opcodes.h"
#include "protocol/sub_packet.h"
#include "session_lifecycle.h"
#include "zone/zone_registry.h"
#include <stdexcept>

namespace
{

using bahamut::db::testing::ParamAs;
using bahamut::db::testing::ScopedKeyedFakeDatabase;

bahamut::ipc::ZoneTransferDestination MakeDestination(std::uint32_t zoneId)
{
    return bahamut::ipc::ZoneTransferDestination{
        zoneId,
        1,
        1.0F,
        2.0F,
        3.0F,
        4.0F
    };
}

bahamut::map::CharacterCore MakeCharacter(std::uint32_t zoneId = 23001)
{
    bahamut::map::CharacterCore character;
    character.id                        = 0x100;
    character.name                      = "Aldric";
    character.currentZoneId             = zoneId;
    character.tribe                     = 1;
    character.parameters.mainSkill      = bahamut::ClassId::Thm;
    character.parameters.mainSkillLevel = 17;
    character.classLevels.thm           = 17;
    character.currentJob                = bahamut::ClassId::Thm;
    character.gmLevel                   = 3;
    return character;
}

bahamut::map::CharacterInventoryItem MakeInventoryItem()
{
    bahamut::map::CharacterInventoryItem item;
    item.serverItemId = 5001;
    item.itemId       = 6001;
    item.quantity     = 1;
    item.quality      = 0;
    return item;
}

bahamut::map::CharacterCore MakeCharacterWithItemPackage(
    std::uint16_t packageId = bahamut::map::kCharacterItemPackageNormal)
{
    bahamut::map::CharacterCore        character = MakeCharacter();
    bahamut::map::CharacterItemPackage itemPackage;
    itemPackage.packageId = packageId;
    itemPackage.items.push_back(MakeInventoryItem());
    character.itemPackages.push_back(std::move(itemPackage));
    return character;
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

std::optional<bahamut::protocol::SubPacket> BuildZoneInCompletePacket(
    std::uint32_t sessionId,
    std::uint32_t timestamp,
    std::uint32_t unknown)
{
    bahamut::protocol::ByteWriter payload(8);
    if (!payload.WriteUInt32(timestamp) || !payload.WriteUInt32(unknown))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::ZoneInComplete),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildPingPacket(
    std::uint32_t sessionId,
    std::uint32_t pingTime,
    bool          includeTail = false)
{
    bahamut::protocol::ByteWriter payload(includeTail ? 8 : 4);
    if (!payload.WriteUInt32(pingTime))
    {
        return std::nullopt;
    }

    if (includeTail && !payload.WriteUInt32(0xAABBCCDD))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::Ping),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildUnknown0x02ReceivePacket(
    std::uint32_t sessionId,
    std::uint32_t unknown)
{
    std::vector<std::uint8_t> payload(
        bahamut::protocol::map::kUnknown0x02ReceivePayloadSize,
        0);
    payload[bahamut::protocol::map::kUnknown0x02ReceiveUnknownOffset] =
        static_cast<std::uint8_t>(unknown & 0xFF);
    payload[bahamut::protocol::map::kUnknown0x02ReceiveUnknownOffset + 1] =
        static_cast<std::uint8_t>((unknown >> 8) & 0xFF);
    payload[bahamut::protocol::map::kUnknown0x02ReceiveUnknownOffset + 2] =
        static_cast<std::uint8_t>((unknown >> 16) & 0xFF);
    payload[bahamut::protocol::map::kUnknown0x02ReceiveUnknownOffset + 3] =
        static_cast<std::uint8_t>((unknown >> 24) & 0xFF);

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::Unknown0x02),
        sessionId,
        payload);
}

std::optional<bahamut::protocol::SubPacket> BuildPositionUpdatePacket(
    std::uint32_t sessionId,
    float         x,
    float         y,
    float         z,
    float         rotation,
    std::uint16_t moveState)
{
    bahamut::protocol::ByteWriter payload(0x1A);
    if (!payload.WriteUInt64(0x1122334455667788) || !payload.WriteFloat32(x) || !payload.WriteFloat32(y) || !payload.WriteFloat32(z) || !payload.WriteFloat32(rotation) || !payload.WriteUInt16(moveState))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::PositionUpdate),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildSetTargetPacket(
    std::uint32_t sessionId,
    std::uint32_t actorId,
    std::uint32_t attackTarget)
{
    bahamut::protocol::ByteWriter payload(8);
    if (!payload.WriteUInt32(actorId) || !payload.WriteUInt32(attackTarget))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::SetTarget),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildLockTargetPacket(
    std::uint32_t sessionId,
    std::uint32_t actorId,
    std::uint32_t otherVal)
{
    bahamut::protocol::ByteWriter payload(8);
    if (!payload.WriteUInt32(actorId) || !payload.WriteUInt32(otherVal))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::LockTarget),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildUnknown0xCEPacket(std::uint32_t sessionId)
{
    const std::vector<std::uint8_t> payload = { 0xAA, 0xBB, 0xCC, 0xDD };
    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::Unknown0xCE),
        sessionId,
        payload);
}

std::optional<bahamut::protocol::SubPacket> BuildCountdownRequestPacket(
    std::uint32_t sessionId,
    std::uint8_t  countdownLength,
    std::uint64_t syncTime)
{
    bahamut::protocol::ByteWriter payload(0x10);
    if (!payload.WriteUInt8(countdownLength))
    {
        return std::nullopt;
    }

    while (payload.Size() < 0x08)
    {
        if (!payload.WriteUInt8(0))
        {
            return std::nullopt;
        }
    }

    if (!payload.WriteUInt64(syncTime))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::CountdownRequest),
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

std::optional<bahamut::protocol::SubPacket> BuildChatMessagePacket(
    std::uint32_t    sessionId,
    std::uint64_t    unknown,
    float            x,
    float            y,
    float            z,
    float            rotation,
    std::uint32_t    logType,
    std::string_view message)
{
    bahamut::protocol::ByteWriter payload(
        bahamut::protocol::map::kChatMessagePrefixSize + bahamut::protocol::map::kChatMessageTextSize);
    if (!payload.WriteUInt64(unknown) || !payload.WriteFloat32(x) || !payload.WriteFloat32(y) || !payload.WriteFloat32(z) || !payload.WriteFloat32(rotation) || !payload.WriteUInt32(logType) || !WriteString(payload, message) || !payload.WriteUInt8(0))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::Chat),
        sessionId,
        payload.Bytes());
}

using bahamut::tests::harness::BuildEventStartPacket;
using bahamut::tests::harness::BuildEventUpdatePacket;

std::optional<bahamut::protocol::SubPacket> BuildActorWorkUpdatePacket(
    std::uint32_t    sessionId,
    std::uint32_t    actorId,
    std::string_view paramName)
{
    bahamut::protocol::ByteWriter payload(4 + paramName.size() + 1);
    if (!payload.WriteUInt32(actorId) || !WriteString(payload, paramName) || !payload.WriteUInt8(0))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::ActorWorkUpdate),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildActorWorkUpdateBitfieldPacket(
    std::uint32_t    sessionId,
    std::uint32_t    actorId,
    std::uint16_t    bitFrom,
    std::uint16_t    bitTo,
    std::string_view paramName)
{
    bahamut::protocol::ByteWriter payload(9 + paramName.size() + 1);
    if (!payload.WriteUInt32(actorId) || !payload.WriteUInt8(bahamut::protocol::map::kActorWorkUpdateBitfieldMarker) || !payload.WriteUInt16(bitFrom) || !payload.WriteUInt16(bitTo) || !WriteString(payload, paramName) || !payload.WriteUInt8(0))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::ActorWorkUpdate),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildItemPackageRequestPacket(
    std::uint32_t sessionId,
    std::uint32_t actorId,
    std::uint32_t packageId)
{
    bahamut::protocol::ByteWriter payload(8);
    if (!payload.WriteUInt32(actorId) || !payload.WriteUInt32(packageId))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::ItemPackageRequest),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildGroupWorkUpdatePacket(
    std::uint32_t    sessionId,
    std::uint64_t    groupId,
    std::string_view workString)
{
    bahamut::protocol::ByteWriter payload(8 + workString.size() + 1);
    if (!payload.WriteUInt64(groupId) || !WriteString(payload, workString) || !payload.WriteUInt8(0))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::GroupWorkUpdate),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildAchievementRateRequestPacket(
    std::uint32_t sessionId,
    std::uint32_t achievementId)
{
    bahamut::protocol::ByteWriter payload(4);
    if (!payload.WriteUInt32(achievementId))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::AchievementRateRequest),
        sessionId,
        payload.Bytes());
}

[[nodiscard]] bool WriteRecruitmentRequirement(
    bahamut::protocol::ByteWriter& writer,
    std::uint32_t                  discipleId,
    std::uint32_t                  classjobId,
    std::uint8_t                   minLvl,
    std::uint8_t                   maxLvl,
    std::uint8_t                   num)
{
    return writer.WriteUInt32(discipleId) && writer.WriteUInt32(classjobId) && writer.WriteUInt8(minLvl) && writer.WriteUInt8(maxLvl) && writer.WriteUInt8(num) && writer.WriteUInt8(0);
}

[[nodiscard]] bool WriteRecruitmentComment(
    bahamut::protocol::ByteWriter& writer,
    std::string_view               comment)
{
    if (!WriteString(writer, comment))
    {
        return false;
    }

    while (writer.Size() < bahamut::protocol::map::kStartRecruitingRequestPayloadSize)
    {
        if (!writer.WriteUInt8(0))
        {
            return false;
        }
    }

    return true;
}

std::optional<bahamut::protocol::SubPacket> BuildStartRecruitingRequestPacket(
    std::uint32_t    sessionId,
    std::uint32_t    purposeId,
    std::uint32_t    locationId,
    std::uint32_t    subTaskId,
    std::string_view comment)
{
    bahamut::protocol::ByteWriter payload(
        bahamut::protocol::map::kStartRecruitingRequestPayloadSize);
    if (!payload.WriteUInt32(purposeId) || !payload.WriteUInt32(locationId) || !payload.WriteUInt32(subTaskId) || !WriteRecruitmentRequirement(payload, 1, 2, 10, 20, 3) || !WriteRecruitmentRequirement(payload, 4, 5, 11, 21, 2) || !WriteRecruitmentRequirement(payload, 6, 7, 12, 22, 1) || !WriteRecruitmentRequirement(payload, 8, 9, 13, 23, 4) || !WriteRecruitmentComment(payload, comment))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::StartRecruitingRequest),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildEmptyRecruitmentRequestPacket(
    std::uint32_t                      sessionId,
    bahamut::protocol::MapClientOpcode opcode)
{
    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(opcode),
        sessionId,
        std::vector<std::uint8_t>(opcode == bahamut::protocol::MapClientOpcode::RecruitingAccepted ? 24 : 0, 0));
}

std::optional<bahamut::protocol::SubPacket> BuildRecruitmentDetailsRequestPacket(
    std::uint32_t sessionId,
    std::uint64_t recruitmentId)
{
    bahamut::protocol::ByteWriter payload(8);
    if (!payload.WriteUInt64(recruitmentId))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::RecruitmentDetailsRequest),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildRecruitmentSearchRequestPacket(
    std::uint32_t    sessionId,
    std::uint32_t    purposeId,
    std::uint32_t    locationId,
    std::uint32_t    discipleId,
    std::uint32_t    classjobId,
    std::uint8_t     unknown1,
    std::uint8_t     unknown2,
    std::string_view text)
{
    bahamut::protocol::ByteWriter payload(
        bahamut::protocol::map::kRecruitmentSearchRequestPayloadSize);
    if (!payload.WriteUInt32(purposeId) || !payload.WriteUInt32(locationId) || !payload.WriteUInt32(discipleId) || !payload.WriteUInt32(classjobId) || !payload.WriteUInt8(unknown1) || !payload.WriteUInt8(unknown2) || !WriteString(payload, text) || !payload.WriteUInt8(0))
    {
        return std::nullopt;
    }

    while (payload.Size() < bahamut::protocol::map::kRecruitmentSearchRequestPayloadSize)
    {
        if (!payload.WriteUInt8(0))
        {
            return std::nullopt;
        }
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::RecruitmentSearchRequest),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildFaqListRequestPacket(
    std::uint32_t sessionId,
    std::uint32_t languageCode,
    std::uint32_t unknown)
{
    bahamut::protocol::ByteWriter payload(bahamut::protocol::map::kFaqListRequestPayloadSize);
    if (!payload.WriteUInt32(languageCode) || !payload.WriteUInt32(unknown))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::FaqListRequest),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildFaqBodyRequestPacket(
    std::uint32_t sessionId,
    std::uint32_t faqIndex,
    std::uint32_t languageCode)
{
    bahamut::protocol::ByteWriter payload(bahamut::protocol::map::kFaqBodyRequestPayloadSize);
    if (!payload.WriteUInt32(faqIndex) || !payload.WriteUInt32(languageCode))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::FaqBodyRequest),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildGMTicketIssuesRequestPacket(
    std::uint32_t sessionId,
    std::uint32_t languageCode)
{
    bahamut::protocol::ByteWriter payload(
        bahamut::protocol::map::kGmTicketIssuesRequestPayloadSize);
    if (!payload.WriteUInt32(languageCode))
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

std::optional<bahamut::protocol::SubPacket> BuildAddRemoveSocialPacket(
    std::uint32_t                      sessionId,
    bahamut::protocol::MapClientOpcode opcode,
    std::string_view                   name)
{
    bahamut::protocol::ByteWriter payload(bahamut::protocol::map::kSocialNameSize);
    if (!WriteString(payload, name))
    {
        return std::nullopt;
    }

    while (payload.Size() < bahamut::protocol::map::kSocialNameSize)
    {
        if (!payload.WriteUInt8(0))
        {
            return std::nullopt;
        }
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(opcode),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildBlacklistRequestPacket(std::uint32_t sessionId)
{
    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::BlacklistRequest),
        sessionId,
        {});
}

std::optional<bahamut::protocol::SubPacket> BuildFriendlistRequestPacket(std::uint32_t sessionId)
{
    bahamut::protocol::ByteWriter payload(bahamut::protocol::map::kFriendlistRequestPayloadSize);
    if (!payload.WriteUInt32(0) || !payload.WriteUInt32(0))
    {
        return std::nullopt;
    }

    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::FriendlistRequest),
        sessionId,
        payload.Bytes());
}

std::optional<bahamut::protocol::SubPacket> BuildFriendStatusRequestPacket(std::uint32_t sessionId)
{
    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::FriendStatusRequest),
        sessionId,
        {});
}

std::uint64_t ReadUInt64At(const std::vector<std::uint8_t>& payload, std::size_t offset)
{
    return static_cast<std::uint64_t>(payload[offset]) | (static_cast<std::uint64_t>(payload[offset + 1]) << 8) | (static_cast<std::uint64_t>(payload[offset + 2]) << 16) | (static_cast<std::uint64_t>(payload[offset + 3]) << 24) | (static_cast<std::uint64_t>(payload[offset + 4]) << 32) | (static_cast<std::uint64_t>(payload[offset + 5]) << 40) | (static_cast<std::uint64_t>(payload[offset + 6]) << 48) | (static_cast<std::uint64_t>(payload[offset + 7]) << 56);
}

float ReadFloat32At(const std::vector<std::uint8_t>& payload, std::size_t offset)
{
    bahamut::protocol::ByteReader reader(
        std::span<const std::uint8_t>(payload).subspan(offset));
    return reader.ReadFloat32().value_or(0.0F);
}

std::string ReadPayloadAsciiAt(
    const std::vector<std::uint8_t>& payload,
    std::size_t                      offset,
    std::size_t                      size)
{
    if (offset + size > payload.size())
    {
        return {};
    }

    return bahamut::protocol::game::support::ReadNulTerminatedText(
        std::span<const std::uint8_t>(payload).subspan(offset, size));
}

std::uint8_t SetActorPropertyPage(const bahamut::protocol::SubPacket& packet)
{
    const std::size_t bufferLength = packet.payload[1] - 1;
    return packet.payload[6 + bufferLength];
}

// The target marker follows the page byte: 0xA4 + name length while the array
// is still open, 0x82 + name length on the chunk that closes the group.
std::uint8_t SetActorPropertyTargetMarker(const bahamut::protocol::SubPacket& packet)
{
    const std::size_t bufferLength = packet.payload[1] - 1;
    return packet.payload[7 + bufferLength];
}

// Bitfield replies lay the window block out behind the slice: page byte,
// target marker, 0x09, u16 from, u16 to, then the ASCII target.
std::size_t BitfieldSliceSize(const bahamut::protocol::SubPacket& packet)
{
    return static_cast<std::size_t>(packet.payload[1]) - 1U;
}

std::uint32_t BitfieldPropertyId(const bahamut::protocol::SubPacket& packet)
{
    return static_cast<std::uint32_t>(packet.payload[2]) | (static_cast<std::uint32_t>(packet.payload[3]) << 8) | (static_cast<std::uint32_t>(packet.payload[4]) << 16) | (static_cast<std::uint32_t>(packet.payload[5]) << 24);
}

std::uint16_t BitfieldWindowFrom(const bahamut::protocol::SubPacket& packet)
{
    const std::size_t offset = 6 + BitfieldSliceSize(packet) + 3;
    return static_cast<std::uint16_t>(packet.payload[offset] | (packet.payload[offset + 1] << 8));
}

std::uint16_t BitfieldWindowTo(const bahamut::protocol::SubPacket& packet)
{
    const std::size_t offset = 6 + BitfieldSliceSize(packet) + 5;
    return static_cast<std::uint16_t>(packet.payload[offset] | (packet.payload[offset + 1] << 8));
}

std::string BitfieldTarget(const bahamut::protocol::SubPacket& packet, std::size_t length)
{
    const std::size_t offset = 6 + BitfieldSliceSize(packet) + 7;
    return std::string(packet.payload.begin() + static_cast<std::ptrdiff_t>(offset), packet.payload.begin() + static_cast<std::ptrdiff_t>(offset + length));
}

TEST_CASE("Session begin creates map session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin begin{ 0x100, true };

    bahamut::map::MapSessionPlan    plan    = registry.ApplySessionBegin(begin, zoneRegistry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "session begin should succeed");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::SessionStarted, "session begin should report started action");
    BAHAMUT_REQUIRE(registry.Count() == 1, "session begin should add one map session");
    BAHAMUT_REQUIRE(session != nullptr, "created map session should be readable");
    BAHAMUT_REQUIRE(session->isLogin, "created map session should preserve login flag");
    BAHAMUT_REQUIRE(!session->needsZoneIn, "login begin should not need immediate non-login zone-in");
}

TEST_CASE("Repeated session begin refreshes map session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin loginBegin{ 0x100, true };
    bahamut::ipc::SessionBegin transferBegin{ 0x100, false };

    bahamut::map::MapSessionPlan loginPlan = registry.ApplySessionBegin(loginBegin, zoneRegistry);
    BAHAMUT_REQUIRE(loginPlan.Succeeded(), "initial repeated begin setup should succeed");

    bahamut::map::MapSessionPlan    plan    = registry.ApplySessionBegin(transferBegin, zoneRegistry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "repeated begin should refresh existing session");
    BAHAMUT_REQUIRE(registry.Count() == 1, "repeated begin should not duplicate session");
    BAHAMUT_REQUIRE((session != nullptr && !session->isLogin), "repeated begin should update login flag");
    BAHAMUT_REQUIRE(session->needsZoneIn, "non-login begin should need immediate zone-in");
}

TEST_CASE("Ping queues pong and refreshes session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> ping =
        BuildPingPacket(0x100, 0x11223344, true);

    BAHAMUT_REQUIRE(ping.has_value(), "ping setup packets should build");

    bahamut::map::MapSessionPlan setup = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(setup.Succeeded(), "ping setup should create session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyPing(*ping);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(plan.Succeeded(), "ping should process");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "ping should send one pong");

    const bahamut::protocol::SubPacket& pong = plan.clientSends[0];

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::PingReceived, "ping should report ping received");
    BAHAMUT_REQUIRE(HasOpcode(pong, bahamut::protocol::MapServerOpcode::Pong), "ping should queue PongPacket");
    BAHAMUT_REQUIRE(pong.header.subpacketSize == 0x40, "PongPacket should use packet size");
    BAHAMUT_REQUIRE(pong.payload.size() == bahamut::protocol::map::kPongPacketPayloadSize, "PongPacket should use payload size");
    BAHAMUT_REQUIRE(ReadUInt32At(pong.payload, 0) == 0x11223344, "PongPacket should echo ping time");
    BAHAMUT_REQUIRE(ReadUInt32At(pong.payload, 4) == bahamut::protocol::map::kPongPacketFixedValue, "PongPacket should include fixed value");
    BAHAMUT_REQUIRE((session != nullptr && session->lastClientPingTime == 0x11223344), "session should store last client ping time");
}

TEST_CASE("Ping rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> ping =
        BuildPingPacket(0x100, 0x11223344);

    BAHAMUT_REQUIRE(ping.has_value(), "missing-session ping packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyPing(*ping);
    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session ping should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session ping should report missing session");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-session ping should not send pong");
}

TEST_CASE("Ping rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::vector<std::uint8_t>                   payload = { 0x11, 0x22, 0x33 };
    std::optional<bahamut::protocol::SubPacket> ping =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::Ping),
            0x100,
            payload);

    BAHAMUT_REQUIRE(ping.has_value(), "invalid ping setup packets should build");

    bahamut::map::MapSessionPlan setup = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(setup.Succeeded(), "invalid ping setup should create session");

    bahamut::map::MapSessionPlan plan = registry.ApplyPing(*ping);
    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid ping should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid ping should report invalid packet");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "invalid ping should not send pong");
}

TEST_CASE("Unknown 0x02 queues bootstrap response", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildUnknown0x02ReceivePacket(0x100, 0x11223344);

    BAHAMUT_REQUIRE(request.has_value(), "unknown 0x02 setup packets should build");

    bahamut::map::MapSessionPlan setup = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(setup.Succeeded(), "unknown 0x02 setup should create session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyUnknown0x02(*request);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(plan.Succeeded(), "unknown 0x02 should process");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "unknown 0x02 should send one response");

    const bahamut::protocol::SubPacket& response = plan.clientSends[0];

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::Unknown0x02Received, "unknown 0x02 should report received action");
    BAHAMUT_REQUIRE(HasOpcode(response, bahamut::protocol::MapServerOpcode::Unknown0x02), "unknown 0x02 should queue _0x02Packet");
    BAHAMUT_REQUIRE(response.header.subpacketSize == 0x30, "_0x02Packet should use packet size");
    BAHAMUT_REQUIRE(response.payload.size() == bahamut::protocol::map::kUnknown0x02PacketPayloadSize, "_0x02Packet should use payload size");
    BAHAMUT_REQUIRE(ReadUInt32At(response.payload, bahamut::protocol::map::kUnknown0x02PlayerActorIdOffset) == 0x100, "_0x02Packet should write player actor id at offset 0x8");
    BAHAMUT_REQUIRE((session != nullptr && session->lastUnknown0x02Unknown == 0x11223344), "session should store unknown 0x02 unknown field");
}

TEST_CASE("Unknown 0x02 rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> request =
        BuildUnknown0x02ReceivePacket(0x100, 0x11223344);

    BAHAMUT_REQUIRE(request.has_value(), "missing-session unknown 0x02 packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyUnknown0x02(*request);
    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session unknown 0x02 should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session unknown 0x02 should report missing session");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-session unknown 0x02 should not send response");
}

TEST_CASE("Unknown 0x02 rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin begin{ 0x100, true };
    std::vector<std::uint8_t>  payload(
        bahamut::protocol::map::kUnknown0x02ReceivePayloadSize - 1,
        0);
    std::optional<bahamut::protocol::SubPacket> request =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::Unknown0x02),
            0x100,
            payload);

    BAHAMUT_REQUIRE(request.has_value(), "invalid unknown 0x02 setup packets should build");

    bahamut::map::MapSessionPlan setup = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(setup.Succeeded(), "invalid unknown 0x02 setup should create session");

    bahamut::map::MapSessionPlan plan = registry.ApplyUnknown0x02(*request);
    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid unknown 0x02 should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid unknown 0x02 should report invalid packet");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "invalid unknown 0x02 should not send response");
}

TEST_CASE("Chat stores message and broadcast candidate", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> chat =
        BuildChatMessagePacket(
            0x100,
            0x1122334455667788,
            1.0F,
            2.0F,
            3.0F,
            4.0F,
            bahamut::protocol::map::kMessageTypeSay,
            "hello");

    BAHAMUT_REQUIRE(chat.has_value(), "chat setup packets should build");

    bahamut::map::MapSessionPlan setup = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(setup.Succeeded(), "chat setup should create session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyChat(*chat);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "chat should process");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::ChatReceived, "chat should report received action");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "chat should not send client packets yet");
    BAHAMUT_REQUIRE((session != nullptr && session->lastChatUnknown == 0x1122334455667788), "session should preserve chat unknown prefix");
    BAHAMUT_REQUIRE((session != nullptr && session->lastChatX == 1.0F && session->lastChatY == 2.0F && session->lastChatZ == 3.0F && session->lastChatRotation == 4.0F), "session should preserve chat position");
    BAHAMUT_REQUIRE((session != nullptr && session->lastChatLogType == bahamut::protocol::map::kMessageTypeSay), "session should store chat log type");
    BAHAMUT_REQUIRE((session != nullptr && session->lastChatMessage == "hello"), "session should store chat message");
    BAHAMUT_REQUIRE((session != nullptr && !session->lastChatWasCommand), "session should not mark regular chat as command");
    BAHAMUT_REQUIRE((session != nullptr && session->lastChatNeedsBroadcast), "session should mark say chat as broadcast candidate");
    BAHAMUT_REQUIRE((session != nullptr && session->chatCount == 1), "session should count chat packets");
}

TEST_CASE("Chat marks a command message", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> chat =
        BuildChatMessagePacket(
            0x100,
            0,
            0.0F,
            0.0F,
            0.0F,
            0.0F,
            bahamut::protocol::map::kMessageTypeGeneralInfo,
            std::string(bahamut::map::kGmCommandPrefix) + "reload");

    BAHAMUT_REQUIRE(chat.has_value(), "command chat setup packets should build");

    bahamut::map::MapSessionPlan setup = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(setup.Succeeded(), "command chat setup should create session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyChat(*chat);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "command chat should process");
    BAHAMUT_REQUIRE((session != nullptr && session->lastChatWasCommand), "session should mark GM-prefixed chat as command");
    BAHAMUT_REQUIRE((session != nullptr && !session->lastChatNeedsBroadcast), "session should not mark non-say command as broadcast candidate");
    BAHAMUT_REQUIRE((session != nullptr && session->lastChatMessage == std::string(bahamut::map::kGmCommandPrefix) + "reload"), "session should store command chat text");
}

std::optional<bahamut::protocol::SubPacket> BuildSpeedCommandPacket(std::string_view message)
{
    return BuildChatMessagePacket(
        0x100,
        0,
        0.0F,
        0.0F,
        0.0F,
        0.0F,
        bahamut::protocol::map::kMessageTypeGeneralInfo,
        message);
}

TEST_CASE("Unknown command produces no client sends", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> chat = BuildSpeedCommandPacket("!wave");

    BAHAMUT_REQUIRE(chat.has_value(), "unknown command setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "unknown command setup should start loaded session");

    bahamut::map::MapSession* mutableSession = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(mutableSession != nullptr, "unknown command setup should have a session");
    mutableSession->speedMultiplier = 4.0F;

    bahamut::map::MapSessionPlan    plan    = registry.ApplyChat(*chat);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "unknown command should process");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::ChatReceived, "unknown command should keep the chat-received action");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "unknown command should not send client packets");
    BAHAMUT_REQUIRE((session != nullptr && session->speedMultiplier == 4.0F), "unknown command should leave the multiplier unchanged");
    BAHAMUT_REQUIRE((session != nullptr && session->lastChatWasCommand), "unknown command should still be marked a command");
}

TEST_CASE("Command tokenizer splits on whitespace comma and keeps at prefix", "[map][map-session]")
{
    const std::vector<std::string_view> tokens =
        bahamut::map::SplitCommandTokens(" !zone ,100,\t @5 , @-3.5 ,,junk\t");

    BAHAMUT_REQUIRE(tokens.size() == 5, "tokenizer should drop empty tokens between delimiter runs");
    BAHAMUT_REQUIRE((tokens.size() == 5 && tokens[0] == "!zone"), "tokenizer should keep the command token");
    BAHAMUT_REQUIRE((tokens.size() == 5 && tokens[1] == "100"), "tokenizer should split on comma");
    BAHAMUT_REQUIRE((tokens.size() == 5 && tokens[2] == "@5"), "tokenizer should keep an at-prefixed token intact");
    BAHAMUT_REQUIRE((tokens.size() == 5 && tokens[3] == "@-3.5"), "tokenizer should keep an at-prefixed decimal token intact");
    BAHAMUT_REQUIRE((tokens.size() == 5 && tokens[4] == "junk"), "tokenizer should collapse a run of comma delimiters to one boundary");
}

TEST_CASE("Command tokenizer returns empty for blank input", "[map][map-session]")
{
    const std::vector<std::string_view> spaceOnly = bahamut::map::SplitCommandTokens("   ,\t, ");
    const std::vector<std::string_view> empty     = bahamut::map::SplitCommandTokens("");

    BAHAMUT_REQUIRE(spaceOnly.empty(), "tokenizer should produce no tokens for delimiter-only input");
    BAHAMUT_REQUIRE(empty.empty(), "tokenizer should produce no tokens for empty input");
}

TEST_CASE("Chat rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> chat =
        BuildChatMessagePacket(
            0x100,
            0,
            0.0F,
            0.0F,
            0.0F,
            0.0F,
            bahamut::protocol::map::kMessageTypeSay,
            "hello");

    BAHAMUT_REQUIRE(chat.has_value(), "missing-session chat packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyChat(*chat);
    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session chat should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session chat should report missing session");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-session chat should not send packets");
}

TEST_CASE("Chat rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin begin{ 0x100, true };
    std::vector<std::uint8_t>  payload(
        bahamut::protocol::map::kChatMessagePrefixSize - 1,
        0);
    std::optional<bahamut::protocol::SubPacket> chat =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::Chat),
            0x100,
            payload);

    BAHAMUT_REQUIRE(chat.has_value(), "invalid chat setup packets should build");

    bahamut::map::MapSessionPlan setup = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(setup.Succeeded(), "invalid chat setup should create session");

    bahamut::map::MapSessionPlan plan = registry.ApplyChat(*chat);
    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid chat should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid chat should report invalid packet");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "invalid chat should not send packets");
}

TEST_CASE("Session begin loads character core", "[map][map-session]")
{
    bahamut::map::MapSessionContainer                         registry;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                                begin{ 0x100, true };

    bahamut::map::MapSessionPlan plan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    const std::vector<bahamut::tests::harness::CharacterInterfaceDatabase::RecordedCall> coreCalls =
        characterInterface.db.callsMatching(bahamut::map::kGetCharacterCoreSql);

    BAHAMUT_REQUIRE(plan.Succeeded(), "loaded session begin should succeed");
    BAHAMUT_REQUIRE(plan.zoneId == 23001, "loaded session begin should report effective zone");
    BAHAMUT_REQUIRE(coreCalls.size() == 1, "loaded session begin should query character once");
    BAHAMUT_REQUIRE(ParamAs<std::uint32_t>(coreCalls[0].params.at(0)) == 0x100, "loaded session begin should use session id as character id");
    BAHAMUT_REQUIRE(session != nullptr, "loaded session should be stored");
    BAHAMUT_REQUIRE(session->zoneId == 23001, "loaded session should keep effective zone");
    BAHAMUT_REQUIRE(session->character.has_value(), "loaded session should keep character core");
    BAHAMUT_REQUIRE(session->character->name == "Aldric", "loaded session should preserve character name");
    BAHAMUT_REQUIRE(session->character->parameters.mainSkill == bahamut::ClassId::Thm, "loaded session should preserve character parameters");
    BAHAMUT_REQUIRE(session->character->gmLevel == 3, "loaded session should preserve character gm level");
}

TEST_CASE("Transfer session begin queues zone in intent", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin begin{ 0x100, false };

    bahamut::map::MapSessionPlan plan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "transfer begin should succeed");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::SessionStarted, "transfer begin should still report session started");
    BAHAMUT_REQUIRE(plan.runtimeIntents.size() == 1, "transfer begin should queue one runtime intent");
    BAHAMUT_REQUIRE(plan.runtimeIntents[0] == bahamut::map::MapRuntimeIntent::DoTransferZoneIn, "transfer begin should queue transfer zone-in intent");
    BAHAMUT_REQUIRE((session != nullptr && session->needsZoneIn), "transfer begin should mark session as needing zone-in");
}

TEST_CASE("Login ready queues login zone in intents", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "login ready setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "login ready setup should start session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyLogin(*login);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "login ready should succeed");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::LoginReady, "login ready should report login-ready action");
    BAHAMUT_REQUIRE(plan.languageCode == 1, "login ready should preserve language code");
    BAHAMUT_REQUIRE(plan.runtimeIntents.size() == 3, "login ready should queue login runtime intents");
    BAHAMUT_REQUIRE(plan.runtimeIntents[0] == bahamut::map::MapRuntimeIntent::OnBeginLogin, "login ready should queue onBeginLogin first");
    BAHAMUT_REQUIRE(plan.runtimeIntents[1] == bahamut::map::MapRuntimeIntent::DoLoginZoneIn, "login ready should queue login zone-in second");
    BAHAMUT_REQUIRE(plan.runtimeIntents[2] == bahamut::map::MapRuntimeIntent::OnLogin, "login ready should queue onLogin third");
    BAHAMUT_REQUIRE((session != nullptr && session->loginReady), "login ready should mark session ready");
    BAHAMUT_REQUIRE((session != nullptr && session->languageCode == 1), "login ready should store language code");
}

TEST_CASE("Login ready rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "missing session login packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyLogin(*login);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing session login should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing session login should report missing session");
}

TEST_CASE("Login ready rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> login =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::Login),
            0x100,
            {});

    BAHAMUT_REQUIRE(login.has_value(), "invalid login setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid login setup should start lightweight session");

    bahamut::map::MapSessionPlan plan = registry.ApplyLogin(*login);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid login should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid login should report invalid packet");
}

TEST_CASE("Zone in complete marks the session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> zoneInComplete =
        BuildZoneInCompletePacket(0x100, 0x11223344, 0xFFFFFFFE);

    BAHAMUT_REQUIRE(zoneInComplete.has_value(), "zone-in complete setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "zone-in complete setup should start loaded session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyZoneInComplete(*zoneInComplete);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "zone-in complete should succeed");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::ZoneInComplete, "zone-in complete should report zone-in-complete action");
    BAHAMUT_REQUIRE(plan.zoneId == 23001, "zone-in complete should preserve session zone");
    BAHAMUT_REQUIRE((session != nullptr && session->zoneInComplete), "zone-in complete should mark session complete");
    BAHAMUT_REQUIRE((session != nullptr && session->zoneInCompleteTimestamp == 0x11223344), "zone-in complete should preserve timestamp");
    BAHAMUT_REQUIRE((session != nullptr && session->zoneInCompleteUnknown == -2), "zone-in complete should preserve signed unknown field");
}

TEST_CASE("Zone in complete rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> zoneInComplete =
        BuildZoneInCompletePacket(0x100, 1, 0);

    BAHAMUT_REQUIRE(zoneInComplete.has_value(), "missing-session zone-in complete packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyZoneInComplete(*zoneInComplete);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session zone-in complete should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session zone-in complete should report missing session");
}

TEST_CASE("Zone in complete rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> zoneInComplete =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::ZoneInComplete),
            0x100,
            {});

    BAHAMUT_REQUIRE(zoneInComplete.has_value(), "invalid zone-in complete setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid zone-in complete setup should start lightweight session");

    bahamut::map::MapSessionPlan plan = registry.ApplyZoneInComplete(*zoneInComplete);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid zone-in complete should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid zone-in complete should report invalid packet");
}

TEST_CASE("Position update stores unlocked pose", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> position =
        BuildPositionUpdatePacket(0x100, 10.0F, 20.0F, 30.0F, 1.5F, 2);

    BAHAMUT_REQUIRE(position.has_value(), "position update setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE((beginPlan.Succeeded() && session != nullptr), "position update setup should start loaded session");

    session->updatesLocked = false;

    bahamut::map::MapSessionPlan plan = registry.ApplyPositionUpdate(*position);

    BAHAMUT_REQUIRE(plan.Succeeded(), "position update should succeed");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::PositionUpdated, "position update should report position-updated action");
    BAHAMUT_REQUIRE(session->positionUpdateTimestamp == 0x1122334455667788, "position update should preserve packet timestamp");
    BAHAMUT_REQUIRE(session->moveState == 2, "position update should preserve move state");
    BAHAMUT_REQUIRE(session->character->position.x == 10.0, "position update should store x");
    BAHAMUT_REQUIRE(session->character->position.y == 20.0, "position update should store y");
    BAHAMUT_REQUIRE(session->character->position.z == 30.0, "position update should store z");
    BAHAMUT_REQUIRE(session->character->position.rotation == 1.5, "position update should store rotation");
}

TEST_CASE("Position update drops non finite sample", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> position =
        BuildPositionUpdatePacket(0x100, 10.0F, std::numeric_limits<float>::quiet_NaN(), 30.0F, 1.5F, 2);

    BAHAMUT_REQUIRE(position.has_value(), "non-finite position update setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE((beginPlan.Succeeded() && session != nullptr), "non-finite position update setup should start loaded session");

    session->updatesLocked           = false;
    session->positionUpdateTimestamp = 0x55;
    session->moveState               = 1;
    session->character->position     = { 4.0, 5.0, 6.0, 0.5 };

    bahamut::map::MapSessionPlan plan = registry.ApplyPositionUpdate(*position);

    BAHAMUT_REQUIRE((!plan.Succeeded() && plan.error == bahamut::map::MapSessionError::InvalidPacket), "non-finite position update should be dropped as an invalid packet");
    BAHAMUT_REQUIRE(session->positionUpdateTimestamp == 0x55, "non-finite position update should keep the previous timestamp");
    BAHAMUT_REQUIRE(session->moveState == 1, "non-finite position update should keep the previous move state");
    BAHAMUT_REQUIRE((session->character->position.x == 4.0 && session->character->position.y == 5.0 && session->character->position.z == 6.0 && session->character->position.rotation == 0.5), "non-finite position update should keep the previous position");
}

TEST_CASE("Position update respects update lock", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> position =
        BuildPositionUpdatePacket(0x100, 10.0F, 20.0F, 30.0F, 1.5F, 2);

    BAHAMUT_REQUIRE(position.has_value(), "locked position update setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE((beginPlan.Succeeded() && session != nullptr), "locked position update setup should start loaded session");

    const double                 originalX = session->character->position.x;
    bahamut::map::MapSessionPlan plan      = registry.ApplyPositionUpdate(*position);

    BAHAMUT_REQUIRE(plan.Succeeded(), "locked position update should still be accepted");
    BAHAMUT_REQUIRE(session->updatesLocked, "loaded map session should start with updates locked");
    BAHAMUT_REQUIRE(session->moveState == 0, "locked position update should not change move state");
    BAHAMUT_REQUIRE(session->positionUpdateTimestamp == 0, "locked position update should not change timestamp");
    BAHAMUT_REQUIRE(session->character->position.x == originalX, "locked position update should not change position");
}

TEST_CASE("Position update rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> position =
        BuildPositionUpdatePacket(0x100, 1.0F, 2.0F, 3.0F, 4.0F, 1);

    BAHAMUT_REQUIRE(position.has_value(), "missing-session position update should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyPositionUpdate(*position);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session position update should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session position update should report missing session");
}

TEST_CASE("Position update rejects missing character", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> position =
        BuildPositionUpdatePacket(0x100, 1.0F, 2.0F, 3.0F, 4.0F, 1);

    BAHAMUT_REQUIRE(position.has_value(), "missing-character position update setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "missing-character position update setup should start session");

    bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "missing-character setup should keep session");
    session->character.reset();

    bahamut::map::MapSessionPlan plan = registry.ApplyPositionUpdate(*position);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-character position update should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingCharacter, "missing-character position update should report missing character");
}

TEST_CASE("Set target stores session state", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> setTarget =
        BuildSetTargetPacket(0x100, 0x200, 0x300);

    BAHAMUT_REQUIRE(setTarget.has_value(), "set target setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "set target setup should start loaded session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplySetTarget(*setTarget);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "set target should succeed");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::TargetSet, "set target should report target-set action");
    BAHAMUT_REQUIRE((session != nullptr && session->currentTarget == 0x200), "set target should store current target");
    BAHAMUT_REQUIRE((session != nullptr && session->attackTarget == bahamut::protocol::map::kSetTargetNoAttackTarget), "set target should leave the attack target to the weapon draw");
    BAHAMUT_REQUIRE((session != nullptr && !session->isAutoAttackEnabled), "set target should leave auto attack to the weapon draw");
}

TEST_CASE("Set target disables auto attack for sentinel", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> setTarget =
        BuildSetTargetPacket(
            0x100,
            0x200,
            bahamut::protocol::map::kSetTargetNoAttackTarget);

    BAHAMUT_REQUIRE(setTarget.has_value(), "set target sentinel setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "set target sentinel setup should start loaded session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplySetTarget(*setTarget);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "set target sentinel should succeed");
    BAHAMUT_REQUIRE((session != nullptr && session->currentTarget == 0x200), "set target sentinel should still store current target");
    BAHAMUT_REQUIRE((session != nullptr && !session->isAutoAttackEnabled), "set target sentinel should disable auto attack");
}

TEST_CASE("Set target rejects self attack target", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> setTarget =
        BuildSetTargetPacket(0x100, 0x100, 0x100);

    BAHAMUT_REQUIRE(setTarget.has_value(), "self-attack set target setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "self-attack set target setup should start loaded session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplySetTarget(*setTarget);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "self-attack set target should still succeed");
    BAHAMUT_REQUIRE((session != nullptr && session->currentTarget == 0x100), "self-attack set target should keep the soft target");
    BAHAMUT_REQUIRE((session != nullptr && session->attackTarget == bahamut::protocol::map::kSetTargetNoAttackTarget), "self-attack set target should clear the attack target to the sentinel");
    BAHAMUT_REQUIRE((session != nullptr && !session->isAutoAttackEnabled), "self-attack set target should disable auto attack");
    BAHAMUT_REQUIRE((plan.clientSends.size() == 1 && HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::SetActorTargetAnimated)), "self-attack set target should still echo the 0x00D3 target confirm");
}

TEST_CASE("Set target echoes target confirm", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> setTarget =
        BuildSetTargetPacket(0x100, 0x200, 0x300);

    BAHAMUT_REQUIRE(setTarget.has_value(), "set target echo setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "set target echo setup should start loaded session");

    bahamut::map::MapSessionPlan plan = registry.ApplySetTarget(*setTarget);

    BAHAMUT_REQUIRE(plan.Succeeded(), "set target echo should succeed");
    BAHAMUT_REQUIRE((plan.clientSends.size() == 1 && HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::SetActorTargetAnimated)), "set target should echo one 0x00D3 target confirm to the acting client");
    BAHAMUT_REQUIRE((plan.clientSends.size() == 1 && plan.clientSends[0].header.sourceId == 0x100), "set target echo should be sourced from the player actor");
    BAHAMUT_REQUIRE((plan.clientSends.size() == 1 && plan.clientSends[0].payload.size() == 8 && ReadUInt64At(plan.clientSends[0].payload, 0) == 0x200), "set target echo payload should carry the selected target as u64");
}

TEST_CASE("Set target clear echoes zero target", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> clearTarget =
        BuildSetTargetPacket(0x100, 0, bahamut::protocol::map::kSetTargetNoAttackTarget);

    BAHAMUT_REQUIRE(clearTarget.has_value(), "set target clear echo setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "set target clear echo setup should start loaded session");

    bahamut::map::MapSessionPlan plan = registry.ApplySetTarget(*clearTarget);

    BAHAMUT_REQUIRE(plan.Succeeded(), "set target clear echo should succeed");
    BAHAMUT_REQUIRE((plan.clientSends.size() == 1 && HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::SetActorTargetAnimated)), "set target clear should echo one 0x00D3 confirm to the acting client");
    BAHAMUT_REQUIRE((plan.clientSends.size() == 1 && plan.clientSends[0].header.sourceId == 0x100), "set target clear echo should be sourced from the player actor");
    BAHAMUT_REQUIRE((plan.clientSends.size() == 1 && plan.clientSends[0].payload.size() == 8 && ReadUInt64At(plan.clientSends[0].payload, 0) == 0), "set target clear echo payload should carry target 0");
}

TEST_CASE("Lock target stores session state", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> lockTarget =
        BuildLockTargetPacket(0x100, 0x200, 0x300);

    BAHAMUT_REQUIRE(lockTarget.has_value(), "lock target setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "lock target setup should start loaded session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyLockTarget(*lockTarget);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "lock target should succeed");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::TargetLocked, "lock target should report target-locked action");
    BAHAMUT_REQUIRE((session != nullptr && session->currentLockedTarget == 0x200), "lock target should store locked target");
    BAHAMUT_REQUIRE((session != nullptr && session->lockTargetOtherVal == 0x300), "lock target should preserve other value");
}

TEST_CASE("Target packets reject missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> setTarget =
        BuildSetTargetPacket(0x100, 0x200, 0x300);
    std::optional<bahamut::protocol::SubPacket> lockTarget =
        BuildLockTargetPacket(0x100, 0x200, 0x300);

    BAHAMUT_REQUIRE((setTarget.has_value() && lockTarget.has_value()), "missing-session target packets should build");

    bahamut::map::MapSessionPlan setPlan  = registry.ApplySetTarget(*setTarget);
    bahamut::map::MapSessionPlan lockPlan = registry.ApplyLockTarget(*lockTarget);

    BAHAMUT_REQUIRE(!setPlan.Succeeded(), "missing-session set target should fail");
    BAHAMUT_REQUIRE(setPlan.error == bahamut::map::MapSessionError::MissingSession, "missing-session set target should report missing session");
    BAHAMUT_REQUIRE(!lockPlan.Succeeded(), "missing-session lock target should fail");
    BAHAMUT_REQUIRE(lockPlan.error == bahamut::map::MapSessionError::MissingSession, "missing-session lock target should report missing session");
}

TEST_CASE("Target packets reject invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> setTarget =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::SetTarget),
            0x100,
            {});
    std::optional<bahamut::protocol::SubPacket> lockTarget =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::LockTarget),
            0x100,
            {});

    BAHAMUT_REQUIRE((setTarget.has_value() && lockTarget.has_value()), "invalid target setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid target setup should start lightweight session");

    bahamut::map::MapSessionPlan setPlan  = registry.ApplySetTarget(*setTarget);
    bahamut::map::MapSessionPlan lockPlan = registry.ApplyLockTarget(*lockTarget);

    BAHAMUT_REQUIRE(!setPlan.Succeeded(), "invalid set target should fail");
    BAHAMUT_REQUIRE(setPlan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid set target should report invalid packet");
    BAHAMUT_REQUIRE(!lockPlan.Succeeded(), "invalid lock target should fail");
    BAHAMUT_REQUIRE(lockPlan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid lock target should report invalid packet");
}

TEST_CASE("Unknown 0xCE stores no op session state", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> unknown0xCE = BuildUnknown0xCEPacket(0x100);

    BAHAMUT_REQUIRE(unknown0xCE.has_value(), "unknown 0xCE setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "unknown 0xCE setup should start loaded session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyUnknown0xCE(*unknown0xCE);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "unknown 0xCE should succeed");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::Unknown0xCEReceived, "unknown 0xCE should report placeholder action");
    BAHAMUT_REQUIRE(plan.zoneId == 23001, "unknown 0xCE should preserve session zone");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "unknown 0xCE should not send client packets");
    BAHAMUT_REQUIRE(!plan.send.has_value(), "unknown 0xCE should not send backend packets");
    BAHAMUT_REQUIRE((session != nullptr && session->unknown0xCECount == 1), "unknown 0xCE should count the placeholder packet");
}

TEST_CASE("Unknown 0xCE decodes scene name", "[map][map-session]")
{
    std::vector<std::uint8_t> payload = { 0x01, 0x00, 0x00, 0x00 };
    const std::string         scene   = "man0l110";
    payload.insert(payload.end(), scene.begin(), scene.end());
    payload.push_back(0x00);
    payload.insert(payload.end(), { 0xDE, 0xAD, 0xBE, 0xEF });

    std::optional<bahamut::protocol::SubPacket> unknown0xCE =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::Unknown0xCE),
            0x100,
            payload);
    BAHAMUT_REQUIRE(unknown0xCE.has_value(), "scene unknown 0xCE packet should build");

    bahamut::protocol::map::Unknown0xCECommandPacketParseResult sceneParsed =
        bahamut::protocol::map::ParseUnknown0xCECommandPacket(*unknown0xCE);
    BAHAMUT_REQUIRE((sceneParsed.Succeeded() && sceneParsed.packet->sceneName == "man0l110"), "unknown 0xCE parser should extract the scene name up to the first NUL");

    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin begin{ 0x100, true };

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "scene unknown 0xCE setup should start loaded session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyUnknown0xCE(*unknown0xCE);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "scene unknown 0xCE should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "scene unknown 0xCE should reply nothing");
    BAHAMUT_REQUIRE(!plan.send.has_value(), "scene unknown 0xCE should not send backend packets");
    BAHAMUT_REQUIRE((session != nullptr && session->lastUnknown0xCEScene == "man0l110"), "unknown 0xCE should store the decoded scene name for observability");
}

TEST_CASE("Unknown 0xCE rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> unknown0xCE = BuildUnknown0xCEPacket(0x100);

    BAHAMUT_REQUIRE(unknown0xCE.has_value(), "missing-session unknown 0xCE packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyUnknown0xCE(*unknown0xCE);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session unknown 0xCE should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session unknown 0xCE should report missing session");
}

TEST_CASE("Countdown request stores session state and sends packet", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> countdown =
        BuildCountdownRequestPacket(0x100, 10, 0x1122334455667788);

    BAHAMUT_REQUIRE(countdown.has_value(), "countdown request setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "countdown request setup should start loaded session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyCountdownRequest(*countdown);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "countdown request should succeed");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::CountdownRequested, "countdown request should report countdown action");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "countdown request should produce one local client send");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::StartCountdown), "countdown request should send start countdown packet");
    BAHAMUT_REQUIRE(plan.clientSends[0].header.sourceId == 0x100, "countdown response should use character actor id as source");
    BAHAMUT_REQUIRE((session != nullptr && session->countdownLength == 10), "countdown request should store countdown length");
    BAHAMUT_REQUIRE((session != nullptr && session->countdownSyncTime == 0x1122334455667788), "countdown request should store sync time");
}

TEST_CASE("Countdown request rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> countdown =
        BuildCountdownRequestPacket(0x100, 10, 0x1122334455667788);

    BAHAMUT_REQUIRE(countdown.has_value(), "missing-session countdown request should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyCountdownRequest(*countdown);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session countdown request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session countdown request should report missing session");
}

TEST_CASE("Countdown request rejects missing character", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> countdown =
        BuildCountdownRequestPacket(0x100, 10, 0x1122334455667788);

    BAHAMUT_REQUIRE(countdown.has_value(), "missing-character countdown request setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "missing-character countdown request setup should start session");

    bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "missing-character setup should keep session");
    session->character.reset();

    bahamut::map::MapSessionPlan plan = registry.ApplyCountdownRequest(*countdown);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-character countdown request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingCharacter, "missing-character countdown request should report missing character");
}

TEST_CASE("Countdown request rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> countdown =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::CountdownRequest),
            0x100,
            {});

    BAHAMUT_REQUIRE(countdown.has_value(), "invalid countdown request setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid countdown request setup should start lightweight session");

    bahamut::map::MapSessionPlan plan = registry.ApplyCountdownRequest(*countdown);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid countdown request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid countdown request should report invalid packet");
}

TEST_CASE("Event start stores session state and queues Lua intent", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x200, 0x300, 0x400, 0x500, 2, "warpInn", { 0x00, 0x00, 0x0F, 0x42, 0x3F, 0x0F });

    BAHAMUT_REQUIRE(eventStart.has_value(), "event start setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "event start setup should start loaded session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyEventStart(*eventStart);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "event start should succeed");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::EventStarted, "event start should report event-started action");
    BAHAMUT_REQUIRE(plan.runtimeIntents.size() == 1, "event start should queue one Lua runtime intent");
    BAHAMUT_REQUIRE(plan.runtimeIntents[0] == bahamut::map::MapRuntimeIntent::OnEventStarted, "event start should queue on-event-started intent");
    BAHAMUT_REQUIRE((session != nullptr && session->currentEventTriggerActor == 0x200), "event start should store trigger actor");
    BAHAMUT_REQUIRE((session != nullptr && session->currentEventOwner == 0x300), "event start should store owner actor");
    BAHAMUT_REQUIRE((session != nullptr && session->currentEventServerCodes == 0x400), "event start should store server codes");
    BAHAMUT_REQUIRE((session != nullptr && session->currentEventUnknown == 0x500), "event start should store unknown value");
    BAHAMUT_REQUIRE((session != nullptr && session->currentEventType == 2), "event start should store event type");
    BAHAMUT_REQUIRE((session != nullptr && session->currentEventName == "warpInn"), "event start should store event name");
    BAHAMUT_REQUIRE((session != nullptr && session->currentEventLuaParams == std::vector<std::uint8_t>({ 0x00, 0x00, 0x0F, 0x42, 0x3F, 0x0F })), "event start should store encoded Lua params");
}

TEST_CASE("Event update stores session state and queues Lua intent", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> eventUpdate =
        BuildEventUpdatePacket(0x100, 0x200, 0x400, 0x500, 0x600, 3, { 0x01, 0x00, 0x0F, 0x42, 0x3F, 0x0F });

    BAHAMUT_REQUIRE(eventUpdate.has_value(), "event update setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "event update setup should start loaded session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyEventUpdate(*eventUpdate);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "event update should succeed");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::EventUpdated, "event update should report event-updated action");
    BAHAMUT_REQUIRE(plan.runtimeIntents.size() == 1, "event update should queue one Lua runtime intent");
    BAHAMUT_REQUIRE(plan.runtimeIntents[0] == bahamut::map::MapRuntimeIntent::OnEventUpdate, "event update should queue on-event-update intent");
    BAHAMUT_REQUIRE((session != nullptr && session->lastEventUpdateTriggerActor == 0x200), "event update should store trigger actor");
    BAHAMUT_REQUIRE((session != nullptr && session->lastEventUpdateServerCodes == 0x400), "event update should store server codes");
    BAHAMUT_REQUIRE((session != nullptr && session->lastEventUpdateUnknown1 == 0x500), "event update should store first unknown");
    BAHAMUT_REQUIRE((session != nullptr && session->lastEventUpdateUnknown2 == 0x600), "event update should store second unknown");
    BAHAMUT_REQUIRE((session != nullptr && session->lastEventUpdateType == 3), "event update should store event type");
    BAHAMUT_REQUIRE((session != nullptr && session->lastEventUpdateLuaParams == std::vector<std::uint8_t>({ 0x01, 0x00, 0x0F, 0x42, 0x3F, 0x0F })), "event update should store encoded Lua params");
}

TEST_CASE("Empty event start diagnostic chunk is ignored", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0, 3, 0x30400000, 0, 0x7F, "", { 0x23, 0x31, 0x30, 0x30, 0x20, 0x2A, 0x2A });

    BAHAMUT_REQUIRE(eventStart.has_value(), "empty diagnostic event start setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "empty diagnostic event start setup should start session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyEventStart(*eventStart);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "empty diagnostic event start should be accepted");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::EventStartIgnored, "empty diagnostic event start should report ignored action");
    BAHAMUT_REQUIRE(plan.runtimeIntents.empty(), "empty diagnostic event start should not queue Lua runtime intent");
    BAHAMUT_REQUIRE((session != nullptr && session->currentEventOwner == 0), "empty diagnostic event start should not store current event owner");
    BAHAMUT_REQUIRE((session != nullptr && session->currentEventName.empty()), "empty diagnostic event start should not store current event name");
}

TEST_CASE("Client script error chunks are logged up to a limit per session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin begin{ 0x100, true };
    REQUIRE(registry.ApplySessionBegin(begin, zoneRegistry).Succeeded());

    const auto report = [&registry](const std::uint32_t chunk)
    {
        const auto packet = BuildEventStartPacket(0x100, chunk, 3, 0x30400000, 0, 0x7F, "", { '#', '1', '\n', 'b', 'o', 'o', 'm', 0xFF });
        REQUIRE(packet.has_value());
        CHECK(registry.ApplyEventStart(*packet).action == bahamut::map::MapSessionAction::EventStartIgnored);
    };

    bahamut::common::SetActiveLogSettings(bahamut::common::LogSettings{});
    const auto logPath = std::filesystem::temp_directory_path() / "bahamut_client_script_error.log";
    bahamut::common::InitializeLog("mapsessiontests", logPath.string());
    std::string text;
    {
        const bahamut::test::LogCapture capture;
        for (std::uint32_t chunk = 0; chunk < 70; ++chunk)
        {
            report(chunk);
        }
        bahamut::common::ShutdownLog();
        text = capture.Text();
    }

    CHECK(text.find("client script error: session=256 chunk=0 text=#1\\nboom") != std::string::npos);
    CHECK(text.find("session=256 chunk=63 ") != std::string::npos);
    CHECK(text.find("session=256 chunk=64 ") == std::string::npos);
    const auto suppressed = text.find("further chunks suppressed");
    REQUIRE(suppressed != std::string::npos);
    CHECK(text.find("further chunks suppressed", suppressed + 1) == std::string::npos);
}

TEST_CASE("A push admission request keeps the current event", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin begin{ 0x100, true };
    REQUIRE(registry.ApplySessionBegin(begin, zoneRegistry).Succeeded());

    const auto open = BuildEventStartPacket(0x100, 0x100, 0x47000001, 0x30400000, 0, 1, "talkDefault", { 0x0F });
    const auto push = BuildEventStartPacket(0x100, 0x100, 0x47000002, 0x30400000, 0, 52, "exit", { 0x0F });
    REQUIRE((open.has_value() && push.has_value()));
    REQUIRE(registry.ApplyEventStart(*open).action == bahamut::map::MapSessionAction::EventStarted);

    const auto plan = registry.ApplyEventStart(*push);
    CHECK(plan.action == bahamut::map::MapSessionAction::PushAdmissionRequested);
    REQUIRE(plan.runtimeIntents.size() == 1);
    CHECK(plan.runtimeIntents.front() == bahamut::map::MapRuntimeIntent::OnPushAdmission);

    const auto* session = registry.GetSession(0x100);
    REQUIRE(session != nullptr);
    CHECK(session->currentEventOwner == 0x47000001);
    CHECK(session->currentEventName == "talkDefault");
    CHECK(session->pushAdmissionOwner == 0x47000002);
    CHECK(session->pushAdmissionName == "exit");
}

TEST_CASE("Event packets reject missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x200, 0x300, 0x400, 0x500, 2, "warpInn", { 0x0F });
    std::optional<bahamut::protocol::SubPacket> eventUpdate =
        BuildEventUpdatePacket(0x100, 0x200, 0x400, 0x500, 0x600, 3, { 0x0F });

    BAHAMUT_REQUIRE((eventStart.has_value() && eventUpdate.has_value()), "missing-session event packets should build");

    bahamut::map::MapSessionPlan startPlan  = registry.ApplyEventStart(*eventStart);
    bahamut::map::MapSessionPlan updatePlan = registry.ApplyEventUpdate(*eventUpdate);

    BAHAMUT_REQUIRE(!startPlan.Succeeded(), "missing-session event start should fail");
    BAHAMUT_REQUIRE(startPlan.error == bahamut::map::MapSessionError::MissingSession, "missing-session event start should report missing session");
    BAHAMUT_REQUIRE(!updatePlan.Succeeded(), "missing-session event update should fail");
    BAHAMUT_REQUIRE(updatePlan.error == bahamut::map::MapSessionError::MissingSession, "missing-session event update should report missing session");
}

TEST_CASE("Event packets reject missing character", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x200, 0x300, 0x400, 0x500, 2, "warpInn", { 0x0F });
    std::optional<bahamut::protocol::SubPacket> eventUpdate =
        BuildEventUpdatePacket(0x100, 0x200, 0x400, 0x500, 0x600, 3, { 0x0F });

    BAHAMUT_REQUIRE((eventStart.has_value() && eventUpdate.has_value()), "missing-character event setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "missing-character event setup should start session");

    bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "missing-character setup should keep session");
    session->character.reset();

    bahamut::map::MapSessionPlan startPlan  = registry.ApplyEventStart(*eventStart);
    bahamut::map::MapSessionPlan updatePlan = registry.ApplyEventUpdate(*eventUpdate);

    BAHAMUT_REQUIRE(!startPlan.Succeeded(), "missing-character event start should fail");
    BAHAMUT_REQUIRE(startPlan.error == bahamut::map::MapSessionError::MissingCharacter, "missing-character event start should report missing character");
    BAHAMUT_REQUIRE(!updatePlan.Succeeded(), "missing-character event update should fail");
    BAHAMUT_REQUIRE(updatePlan.error == bahamut::map::MapSessionError::MissingCharacter, "missing-character event update should report missing character");
}

TEST_CASE("Event packets reject invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> eventStart =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::EventStart),
            0x100,
            {});
    std::optional<bahamut::protocol::SubPacket> eventUpdate =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::EventUpdate),
            0x100,
            {});

    BAHAMUT_REQUIRE((eventStart.has_value() && eventUpdate.has_value()), "invalid event setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid event setup should start lightweight session");

    bahamut::map::MapSessionPlan startPlan  = registry.ApplyEventStart(*eventStart);
    bahamut::map::MapSessionPlan updatePlan = registry.ApplyEventUpdate(*eventUpdate);

    BAHAMUT_REQUIRE(!startPlan.Succeeded(), "invalid event start should fail");
    BAHAMUT_REQUIRE(startPlan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid event start should report invalid packet");
    BAHAMUT_REQUIRE(!updatePlan.Succeeded(), "invalid event update should fail");
    BAHAMUT_REQUIRE(updatePlan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid event update should report invalid packet");
}

TEST_CASE("Actor work update sends chara experience chunk", "[map][map-session]")
{
    bahamut::map::CharacterCore character = MakeCharacter();
    character.classLevels.pug             = 7;
    character.classLevels.thm             = 44;
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(std::move(character));
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildActorWorkUpdatePacket(0x100, 0x100, "charaWork/exp");

    BAHAMUT_REQUIRE(request.has_value(), "parameter data request setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "parameter data request setup should start loaded session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyActorWorkUpdate(*request);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "parameter data request should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "parameter data request should send one client packet");

    const bahamut::protocol::SubPacket& packet = plan.clientSends[0];

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::ActorWorkUpdated, "parameter data request should report action");
    BAHAMUT_REQUIRE(HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty), "parameter data request should send SetActorProperty packet");
    BAHAMUT_REQUIRE((session != nullptr && session->lastActorWorkUpdateActor == 0x100), "parameter data request should store requested actor");
    BAHAMUT_REQUIRE((session != nullptr && session->lastActorWorkUpdateName == "charaWork/exp"), "parameter data request should store requested parameter name");
    BAHAMUT_REQUIRE((session != nullptr && session->charaExperienceStep == 0), "first chara experience chunk should keep skill-level step");
    BAHAMUT_REQUIRE((session != nullptr && session->charaExperiencePosition == bahamut::map::kCharaExperienceChunkSize), "first chara experience chunk should advance position");
    BAHAMUT_REQUIRE(packet.payload[1] == bahamut::map::kCharaExperienceChunkSize + 1, "first chara experience chunk should carry chunk size");
    BAHAMUT_REQUIRE(SetActorPropertyPage(packet) == bahamut::protocol::map::kSetActorPropertyPageArrayMore, "first chara experience chunk should use the continuation page");
    BAHAMUT_REQUIRE(SetActorPropertyTargetMarker(packet) == 0xB1, "first chara experience chunk should stay in array mode");
    BAHAMUT_REQUIRE((packet.payload[8] == 7 && packet.payload[9] == 0), "first chara experience chunk should include PUG level");
    BAHAMUT_REQUIRE((packet.payload[48] == 44 && packet.payload[49] == 0), "first chara experience chunk should include THM level");
}

TEST_CASE("Chara experience skill cap layout carries the level cap and a sentinel", "[map][map-session]")
{
    // Byte-pin against retail 1.23b (s2c
    // charaWork.battleSave.skillLevelCap, 11/11 captures).
    static constexpr std::array<std::uint8_t, 21> kExpectedCappedIds = {
        2, 3, 4, 5, 6, 7, 8, 10, 22, 23, 29, 30, 31, 32, 33, 34, 35, 36, 39, 40, 41
    };

    bahamut::map::CharacterCore     character = MakeCharacter();
    bahamut::map::ParameterDataPlan plan =
        bahamut::map::BuildCharaExperienceParameterData(character, 1, 0);

    BAHAMUT_REQUIRE((plan.Succeeded() && plan.clientSends.size() == 1), "skill-cap parameter data should build one packet");

    const bahamut::protocol::SubPacket& packet = plan.clientSends[0];
    BAHAMUT_REQUIRE(SetActorPropertyPage(packet) == bahamut::protocol::map::kSetActorPropertyPageArrayMore, "skill-cap chunk should use the continuation page");
    BAHAMUT_REQUIRE(packet.payload[1] == bahamut::map::kCharaExperienceChunkSize + 1, "skill-cap chunk should carry the full first-chunk length");

    const auto capAt = [&packet](std::size_t slot) -> std::uint16_t
    {
        const std::size_t offset = 6 + slot * sizeof(std::uint16_t);
        return static_cast<std::uint16_t>(
            packet.payload[offset] | (packet.payload[offset + 1] << 8));
    };

    std::array<bool, 52> isCappedSlot = {};
    for (std::uint8_t skillId : kExpectedCappedIds)
    {
        const std::size_t slot = skillId - 1U;
        isCappedSlot[slot]     = true;
        BAHAMUT_REQUIRE(capAt(slot) == 50, "capped skill slot should carry the level cap 50");
    }

    for (std::size_t slot = 0; slot < 47; ++slot)
    {
        if (isCappedSlot[slot])
        {
            continue;
        }
        BAHAMUT_REQUIRE(capAt(slot) == 0x00FF, "uncapped skill slot should carry the 0x00FF sentinel");
    }
}

TEST_CASE("Chara experience skill level tail is sequential", "[map][map-session]")
{
    // Retail's second skillLevel chunk carries the sequential tail, not a repeat
    // of the head (retail skillLevel chunk 2).
    constexpr std::size_t       kSkillArrayBytes = 52 * sizeof(std::uint16_t);
    bahamut::map::CharacterCore character        = MakeCharacter();
    character.classLevels.pug                    = 30;
    character.classLevels.gla                    = 31;
    character.classLevels.mrd                    = 26;

    bahamut::map::ParameterDataPlan plan = bahamut::map::BuildCharaExperienceParameterData(
        character, 0, bahamut::map::kCharaExperienceChunkSize);

    BAHAMUT_REQUIRE((plan.Succeeded() && plan.clientSends.size() == 1), "skill-level tail chunk should build one packet");

    const bahamut::protocol::SubPacket& packet       = plan.clientSends[0];
    const std::size_t                   bufferLength = static_cast<std::size_t>(packet.payload[1]) - 1U;

    BAHAMUT_REQUIRE(SetActorPropertyPage(packet) == bahamut::protocol::map::kSetActorPropertyPageFinal, "skill-level tail chunk should be the final page");
    BAHAMUT_REQUIRE(bufferLength == kSkillArrayBytes - bahamut::map::kCharaExperienceChunkSize, "skill-level tail chunk should carry the remaining bytes");

    for (std::size_t i = 0; i < bufferLength; ++i)
    {
        BAHAMUT_REQUIRE(packet.payload[6 + i] == 0, "skill-level tail chunk should be the zero sequential tail");
    }
}

TEST_CASE("Actor work update advances chara experience chunks", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildActorWorkUpdatePacket(0x100, 0x100, "charaWork/exp");

    BAHAMUT_REQUIRE(request.has_value(), "parameter data chunk setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "parameter data chunk setup should start loaded session");

    bahamut::map::MapSessionPlan    first   = registry.ApplyActorWorkUpdate(*request);
    bahamut::map::MapSessionPlan    second  = registry.ApplyActorWorkUpdate(*request);
    bahamut::map::MapSessionPlan    third   = registry.ApplyActorWorkUpdate(*request);
    bahamut::map::MapSessionPlan    fourth  = registry.ApplyActorWorkUpdate(*request);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE((first.Succeeded() && second.Succeeded() && third.Succeeded() && fourth.Succeeded()), "parameter data chunk sequence should succeed");

    BAHAMUT_REQUIRE((first.clientSends.size() == 1 && second.clientSends.size() == 1 && third.clientSends.size() == 1 && fourth.clientSends.size() == 1), "parameter data chunk sequence should send one packet per request");
    BAHAMUT_REQUIRE(SetActorPropertyPage(first.clientSends[0]) == bahamut::protocol::map::kSetActorPropertyPageArrayMore, "first parameter data chunk should use the continuation page");
    BAHAMUT_REQUIRE(SetActorPropertyTargetMarker(first.clientSends[0]) == 0xB1, "first parameter data chunk should stay in array mode");
    BAHAMUT_REQUIRE(SetActorPropertyPage(second.clientSends[0]) == bahamut::protocol::map::kSetActorPropertyPageFinal, "second parameter data chunk should finish skill levels");
    BAHAMUT_REQUIRE(SetActorPropertyTargetMarker(second.clientSends[0]) == 0xB1, "second parameter data chunk should stay in array mode for the cap array");
    BAHAMUT_REQUIRE(SetActorPropertyPage(third.clientSends[0]) == bahamut::protocol::map::kSetActorPropertyPageArrayMore, "third parameter data chunk should use the continuation page");
    BAHAMUT_REQUIRE(SetActorPropertyTargetMarker(third.clientSends[0]) == 0xB1, "third parameter data chunk should stay in array mode");
    BAHAMUT_REQUIRE(SetActorPropertyPage(fourth.clientSends[0]) == bahamut::protocol::map::kSetActorPropertyPageFinal, "fourth parameter data chunk should finish skill caps");
    BAHAMUT_REQUIRE(SetActorPropertyTargetMarker(fourth.clientSends[0]) == 0x8F, "fourth parameter data chunk should leave array mode to end the group");
    BAHAMUT_REQUIRE((session != nullptr && session->charaExperienceStep == 0), "final parameter data chunk should reset step");
    BAHAMUT_REQUIRE((session != nullptr && session->charaExperiencePosition == 0), "final parameter data chunk should reset position");
}

// The skillLevelCap array is character-independent, so both of its chunks are
// byte-pinned against the retail corpus through the target marker; the corpus
// zeroes the ASCII target name that follows it. Chunk 1 is identical in the
// eight captures that carry it (action_and_traits.pcapng among them) and
// chunk 2 in the six that sampled it (attributes.pcapng among them):
// xivl-client-structs data/vendor/captures/payload_samples.json, s2c 0x0137.
TEST_CASE("Actor work update exp pages match retail corpus", "[map][map-session]")
{
    static constexpr std::array<std::uint8_t, 102> kRetailSkillCapChunk1 = {
        0x72, 0x5F, 0x80, 0xCE, 0xD1, 0x0A, 0xFF, 0x00, 0x32, 0x00, 0x32, 0x00, 0x32, 0x00, 0x32, 0x00, 0x32, 0x00, 0x32, 0x00, 0x32, 0x00, 0xFF, 0x00, 0x32, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0x32, 0x00, 0x32, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0x32, 0x00, 0x32, 0x00, 0x32, 0x00, 0x32, 0x00, 0x32, 0x00, 0x32, 0x00, 0x32, 0x00, 0x32, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0x32, 0x00, 0x32, 0x00, 0x32, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0x01, 0xB1
    };
    static constexpr std::array<std::uint8_t, 18> kRetailSkillCapChunk2 = {
        0x1E, 0x0B, 0x80, 0xCE, 0xD1, 0x0A, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0x03, 0x8F
    };

    struct CapChunkCase
    {
        std::size_t                   position;
        std::span<const std::uint8_t> expected;
        const char*                   label;
    };

    const std::array<CapChunkCase, 2> capChunks = {
        CapChunkCase{ 0, kRetailSkillCapChunk1, "skill-cap chunk 1 should match the retail corpus byte for byte" },
        CapChunkCase{ bahamut::map::kCharaExperienceChunkSize, kRetailSkillCapChunk2, "skill-cap chunk 2 should match the retail corpus byte for byte" }
    };

    bahamut::map::CharacterCore character = MakeCharacter();
    character.classLevels.pug             = 30;
    character.classLevels.gla             = 31;
    character.classLevels.thm             = 44;

    for (const CapChunkCase& capChunk : capChunks)
    {
        bahamut::map::ParameterDataPlan plan =
            bahamut::map::BuildCharaExperienceParameterData(character, 1, capChunk.position);
        BAHAMUT_REQUIRE((plan.Succeeded() && plan.clientSends.size() == 1), "skill-cap chunk should build one packet");

        const std::vector<std::uint8_t>& payload = plan.clientSends[0].payload;
        BAHAMUT_REQUIRE(payload.size() >= capChunk.expected.size(), "skill-cap chunk should be long enough to compare");

        BAHAMUT_REQUIRE(std::equal(capChunk.expected.begin(), capChunk.expected.end(), payload.begin()), capChunk.label);
    }

    struct SeededLevelCase
    {
        std::uint8_t  classId;
        std::uint16_t level;
        const char*   label;
    };

    const std::array<SeededLevelCase, 3> seededLevels = {
        SeededLevelCase{ static_cast<std::uint8_t>(bahamut::ClassId::Pug), 30, "PUG level should land at its class slot" },
        SeededLevelCase{ static_cast<std::uint8_t>(bahamut::ClassId::Gla), 31, "GLA level should land at its class slot" },
        SeededLevelCase{ static_cast<std::uint8_t>(bahamut::ClassId::Thm), 44, "THM level should land at its class slot" }
    };

    bahamut::map::ParameterDataPlan levelPlan =
        bahamut::map::BuildCharaExperienceParameterData(character, 0, 0);
    BAHAMUT_REQUIRE((levelPlan.Succeeded() && levelPlan.clientSends.size() == 1), "skill-level chunk should build one packet");

    const std::vector<std::uint8_t>& levelPayload = levelPlan.clientSends[0].payload;
    for (const SeededLevelCase& seeded : seededLevels)
    {
        const std::size_t offset = 6 + 2 * static_cast<std::size_t>(seeded.classId - 1);
        BAHAMUT_REQUIRE(static_cast<std::uint16_t>(levelPayload[offset] | (levelPayload[offset + 1] << 8)) == seeded.level, seeded.label);
    }
}

TEST_CASE("Actor work update sends completed quest bitfield", "[map][map-session]")
{
    const std::string_view      target    = bahamut::protocol::map::kCompletedQuestBitfieldTarget;
    bahamut::map::CharacterCore character = MakeCharacter();
    character.completedQuests             = { 110002, 110009 };

    bahamut::map::MapSessionContainer                         registry;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(std::move(character));
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                                begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket>               request =
        BuildActorWorkUpdateBitfieldPacket(0x100, 0x100, 0, 63, target);

    BAHAMUT_REQUIRE(request.has_value(), "completed-quest bitfield request should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "completed-quest bitfield setup should start loaded session");

    bahamut::map::MapSessionPlan plan = registry.ApplyActorWorkUpdate(*request);
    BAHAMUT_REQUIRE(plan.Succeeded(), "completed-quest bitfield request should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "completed-quest bitfield request should send one packet");

    const bahamut::protocol::SubPacket& packet = plan.clientSends[0];
    BAHAMUT_REQUIRE(HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetActorProperty), "completed-quest bitfield should reply with SetActorProperty");
    BAHAMUT_REQUIRE(BitfieldPropertyId(packet) == bahamut::hash::MurmurHash2(bahamut::protocol::map::kCompletedQuestBitfieldPropertyName), "completed-quest bitfield should carry the quest-completion property id");
    BAHAMUT_REQUIRE(BitfieldSliceSize(packet) == 8, "a 64-bit window should pack into eight slice bytes");
    BAHAMUT_REQUIRE(packet.payload[6] == 0x02, "quest 110002 should set the second bit of the first slice byte");
    BAHAMUT_REQUIRE(packet.payload[7] == 0x01, "quest 110009 should set the first bit of the second slice byte");
    BAHAMUT_REQUIRE(SetActorPropertyPage(packet) == bahamut::protocol::map::kSetActorPropertyPageFinal, "completed-quest bitfield should close with the final page byte");
    BAHAMUT_REQUIRE((BitfieldWindowFrom(packet) == 0 && BitfieldWindowTo(packet) == 63), "completed-quest bitfield should echo the requested window");
    BAHAMUT_REQUIRE(BitfieldTarget(packet, target.size()) == target, "completed-quest bitfield should carry the retail group target");

    for (std::size_t index = 2; index < 8; ++index)
    {
        BAHAMUT_REQUIRE(packet.payload[6 + index] == 0, "uncompleted quest bits should stay clear");
    }
}

TEST_CASE("Actor work update sends achieved aetheryte", "[map][map-session]")
{
    const std::string_view target = bahamut::protocol::map::kAchievedAetheryteBitfieldTarget;

    bahamut::map::CharacterCore character = MakeCharacter();
    character.unlockedAetherytes          = { 1280001, 1280009, 1280061 };
    bahamut::map::MapSessionContainer                         registry;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(std::move(character));
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                                begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket>               request =
        BuildActorWorkUpdateBitfieldPacket(0x100, 0x100, 0, 63, target);

    BAHAMUT_REQUIRE(request.has_value(), "aetheryte bitfield request should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "aetheryte bitfield setup should start loaded session");

    bahamut::map::MapSessionPlan plan = registry.ApplyActorWorkUpdate(*request);
    BAHAMUT_REQUIRE(plan.Succeeded(), "aetheryte bitfield request should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "aetheryte bitfield request should send one packet");

    const bahamut::protocol::SubPacket& packet = plan.clientSends[0];
    BAHAMUT_REQUIRE(BitfieldPropertyId(packet) == bahamut::hash::MurmurHash2(bahamut::protocol::map::kAchievedAetheryteBitfieldPropertyName), "aetheryte bitfield should carry the achieve-aetheryte property id");
    BAHAMUT_REQUIRE(BitfieldSliceSize(packet) == 8, "a 64-bit aetheryte window should pack into eight slice bytes");
    BAHAMUT_REQUIRE(SetActorPropertyPage(packet) == bahamut::protocol::map::kSetActorPropertyPageFinal, "aetheryte bitfield should close with the final page byte");
    BAHAMUT_REQUIRE((BitfieldWindowFrom(packet) == 0 && BitfieldWindowTo(packet) == 63), "aetheryte bitfield should echo the requested window");
    BAHAMUT_REQUIRE(BitfieldTarget(packet, target.size()) == target, "aetheryte bitfield should carry the achieve-aetheryte target");

    BAHAMUT_REQUIRE(packet.payload[6] == 0x01, "aetheryte 1280001 should set native bit zero");
    BAHAMUT_REQUIRE(packet.payload[7] == 0x01, "aetheryte 1280009 should set native bit eight");
    BAHAMUT_REQUIRE(packet.payload[13] == 0x10, "aetheryte 1280061 should set native bit sixty");
    for (std::size_t index = 2; index < 7; ++index)
    {
        BAHAMUT_REQUIRE(packet.payload[6 + index] == 0, "locked aetheryte bits should stay clear");
    }
}

TEST_CASE("Achieved aetheryte projection slices saved unlocks", "[map][map-session]")
{
    bahamut::map::CharacterCore character = MakeCharacter();
    const auto                  empty     = bahamut::map::BuildAchievedAetheryteBitfieldData(character, 0, 511);
    REQUIRE(empty.Succeeded());
    REQUIRE(empty.clientSends.size() == 1);
    REQUIRE(BitfieldSliceSize(empty.clientSends[0]) == 64);
    for (std::size_t index = 0; index < 64; ++index)
    {
        CHECK(empty.clientSends[0].payload[6 + index] == 0);
    }

    character.unlockedAetherytes = { 0, 1280000, 1280061, 1280061, 1280069, 1280512, 1280513, std::numeric_limits<std::uint32_t>::max() };
    const auto slice             = bahamut::map::BuildAchievedAetheryteBitfieldData(character, 60, 68);
    REQUIRE(slice.Succeeded());
    REQUIRE(slice.clientSends.size() == 1);
    const auto& packet = slice.clientSends[0];
    CHECK(BitfieldWindowFrom(packet) == 60);
    CHECK(BitfieldWindowTo(packet) == 68);
    REQUIRE(BitfieldSliceSize(packet) == 2);
    CHECK(packet.payload[6] == 0x01);
    CHECK(packet.payload[7] == 0x01);

    const auto full = bahamut::map::BuildAchievedAetheryteBitfieldData(character, 0, 511);
    REQUIRE(full.Succeeded());
    REQUIRE(full.clientSends.size() == 1);
    for (std::size_t index = 0; index < 64; ++index)
    {
        const std::uint8_t expected = index == 7 ? 0x10 : index == 8 ? 0x10
                                                      : index == 63  ? 0x80
                                                                     : 0;
        CHECK(full.clientSends[0].payload[6 + index] == expected);
    }
}

TEST_CASE("Aetheryte unlock publishes saved state", "[map][lua][map-session]")
{
    bool saveFails       = false;
    bool alreadyUnlocked = false;
    SECTION("new attunement refreshes saved flags")
    {
    }
    SECTION("failed persistence leaves flags unchanged")
    {
        saveFails = true;
    }
    SECTION("repeated attunement does not publish again")
    {
        alreadyUnlocked = true;
    }

    auto session                          = bahamut::test::map_lua_runtime::MakeSession();
    session.character->unlockedAetherytes = { 1280061 };
    if (alreadyUnlocked)
    {
        session.character->unlockedAetherytes.push_back(1280002);
    }
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(*session.character);
    if (saveFails)
    {
        dbInterface.db.onFailure(std::string(bahamut::map::kSaveCharacterAetheryteSql), 1064);
    }
    else
    {
        dbInterface.db.onUpdate(std::string(bahamut::map::kSaveCharacterAetheryteSql), 1);
    }

    const bahamut::map::MapLuaStaticActorEntry actor{
        bahamut::map::MakeNpcActorId(23001, 50), "aetheryte", 1280002, "chara/npc/object/aetheryte/AetheryteParent", "AetheryteParent"
    };
    bahamut::lua::LuaHost           host(bahamut::test::map_lua_runtime::ProjectScriptsRoot());
    bahamut::map::LuaHostMapRuntime runtime(host, bahamut::test::map_lua_runtime::ProjectStaticActors(), { actor });
    session.currentEventOwner = actor.actorId;
    session.currentEventType  = 0;
    session.currentEventName  = "touch";
    const auto status         = runtime.CallEventStartedHook(session, 23001, "sea0Field01");
    if (status.eventCoroutineId != 0)
    {
        static_cast<void>(host.ReleaseCoroutine(status.eventCoroutineId));
    }
    REQUIRE(status.Succeeded());
    REQUIRE(status.eventCoroutineId != 0);
    CHECK(dbInterface.db.callsMatching(bahamut::map::kSaveCharacterAetheryteSql).size() == (alreadyUnlocked ? 0U : 1U));
    const auto& unlocked = session.character->unlockedAetherytes;
    CHECK((std::find(unlocked.begin(), unlocked.end(), 1280002) != unlocked.end()) == !saveFails);
    if (saveFails || alreadyUnlocked)
    {
        CHECK(session.pendingClientSends.empty());
        return;
    }

    REQUIRE(session.pendingClientSends.size() == 1);
    const auto& packet = session.pendingClientSends[0];
    CHECK(BitfieldPropertyId(packet) == bahamut::hash::MurmurHash2(bahamut::protocol::map::kAchievedAetheryteBitfieldPropertyName));
    CHECK(BitfieldWindowFrom(packet) == 0);
    CHECK(BitfieldWindowTo(packet) == 511);
    REQUIRE(BitfieldSliceSize(packet) == 64);
    for (std::size_t index = 0; index < 64; ++index)
    {
        const std::uint8_t expected = index == 0 ? 0x02 : index == 7 ? 0x10
                                                                     : 0;
        CHECK(packet.payload[6 + index] == expected);
    }
}

TEST_CASE("Actor work update clamps the bitfield window", "[map][map-session]")
{
    bahamut::map::MapSessionContainer                         registry;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                                begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket>               questRequest =
        BuildActorWorkUpdateBitfieldPacket(
            0x100,
            0x100,
            0,
            2047,
            bahamut::protocol::map::kCompletedQuestBitfieldTarget);
    std::optional<bahamut::protocol::SubPacket> aetheryteRequest =
        BuildActorWorkUpdateBitfieldPacket(
            0x100,
            0x100,
            0,
            4095,
            bahamut::protocol::map::kAchievedAetheryteBitfieldTarget);

    BAHAMUT_REQUIRE((questRequest.has_value() && aetheryteRequest.has_value()), "oversized bitfield requests should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "clamped bitfield setup should start loaded session");

    bahamut::map::MapSessionPlan questPlan     = registry.ApplyActorWorkUpdate(*questRequest);
    bahamut::map::MapSessionPlan aetherytePlan = registry.ApplyActorWorkUpdate(*aetheryteRequest);

    BAHAMUT_REQUIRE((questPlan.Succeeded() && questPlan.clientSends.size() == 1), "clamped quest bitfield should send one packet");
    BAHAMUT_REQUIRE((aetherytePlan.Succeeded() && aetherytePlan.clientSends.size() == 1), "clamped aetheryte bitfield should send one packet");

    const bahamut::protocol::SubPacket& questPacket     = questPlan.clientSends[0];
    const bahamut::protocol::SubPacket& aetherytePacket = aetherytePlan.clientSends[0];

    // playerWork/questCompleteS is 25 bytes, so C# AddBitfield admits
    // 0x7D - 13 - 25 = 87 slice bytes; the reply then runs 12 + 87 + 25 bytes.
    // work/achieveAetheryte clamps on its 512-bit domain first, at 64 slice
    // bytes and 12 + 64 + 21 running bytes.
    BAHAMUT_REQUIRE((BitfieldWindowFrom(questPacket) == 0 && BitfieldWindowTo(questPacket) == 695), "a 2048-bit quest request should be clamped to the running-byte budget");
    BAHAMUT_REQUIRE(BitfieldSliceSize(questPacket) == 87, "the clamped quest window should pack into 87 slice bytes");
    BAHAMUT_REQUIRE(questPacket.payload[0] == 124, "the clamped quest reply should report its exact running-byte total");
    BAHAMUT_REQUIRE((BitfieldWindowFrom(aetherytePacket) == 0 && BitfieldWindowTo(aetherytePacket) == 511), "an aetheryte request past the 512-bit domain should be clamped to it");
    BAHAMUT_REQUIRE(BitfieldSliceSize(aetherytePacket) == 64, "the domain-clamped aetheryte window should pack into 64 slice bytes");
    BAHAMUT_REQUIRE(aetherytePacket.payload[0] == 97, "the clamped aetheryte reply should report its exact running-byte total");
}

TEST_CASE("Actor work update ignores unknown parameter", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildActorWorkUpdatePacket(0x100, 0x100, "charaWork/unknown");

    BAHAMUT_REQUIRE(request.has_value(), "unknown parameter data request setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "unknown parameter data setup should start loaded session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyActorWorkUpdate(*request);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "unknown parameter data request should be accepted");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::ActorWorkUpdated, "unknown parameter data request should still report action");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "unknown parameter data request should not send packets");
    BAHAMUT_REQUIRE((session != nullptr && session->lastActorWorkUpdateName == "charaWork/unknown"), "unknown parameter data request should store parameter name");
}

TEST_CASE("Actor work update rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> request =
        BuildActorWorkUpdatePacket(0x100, 0x100, "charaWork/exp");

    BAHAMUT_REQUIRE(request.has_value(), "missing-session parameter data request should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyActorWorkUpdate(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session parameter data request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session parameter data request should report missing session");
}

TEST_CASE("Actor work update rejects missing character", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildActorWorkUpdatePacket(0x100, 0x100, "charaWork/exp");

    BAHAMUT_REQUIRE(request.has_value(), "missing-character parameter data setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "missing-character parameter data setup should start session");

    bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "missing-character setup should keep session");
    session->character.reset();

    bahamut::map::MapSessionPlan plan = registry.ApplyActorWorkUpdate(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-character parameter data request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingCharacter, "missing-character parameter data request should report missing character");
}

TEST_CASE("Actor work update rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::ActorWorkUpdate),
            0x100,
            {});

    BAHAMUT_REQUIRE(request.has_value(), "invalid parameter data setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid parameter data setup should start lightweight session");

    bahamut::map::MapSessionPlan plan = registry.ApplyActorWorkUpdate(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid parameter data request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid parameter data request should report invalid packet");
}

TEST_CASE("Group work update stores session state and queues init intent", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> groupCreated =
        BuildGroupWorkUpdatePacket(0x100, 0x1122334455667788, "contentGroupWork");

    BAHAMUT_REQUIRE(groupCreated.has_value(), "group created setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "group created setup should start loaded session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyGroupWorkUpdate(*groupCreated);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "group created should succeed");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::GroupWorkUpdate, "group created should report action");
    BAHAMUT_REQUIRE(plan.runtimeIntents.size() == 1, "group created should queue one runtime intent");
    BAHAMUT_REQUIRE(plan.runtimeIntents[0] == bahamut::map::MapRuntimeIntent::SendGroupInit, "group created should queue group init intent");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "group created should not send packets before group runtime exists");
    BAHAMUT_REQUIRE((session != nullptr && session->lastCreatedGroupId == 0x1122334455667788), "group created should store group id");
    BAHAMUT_REQUIRE((session != nullptr && session->lastCreatedGroupWorkString == "contentGroupWork"), "group created should store work string");
}

TEST_CASE("Group work update rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> groupCreated =
        BuildGroupWorkUpdatePacket(0x100, 0x200, "contentGroupWork");

    BAHAMUT_REQUIRE(groupCreated.has_value(), "missing-session group created packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyGroupWorkUpdate(*groupCreated);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session group created should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session group created should report missing session");
}

TEST_CASE("Group work update rejects missing character", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> groupCreated =
        BuildGroupWorkUpdatePacket(0x100, 0x200, "contentGroupWork");

    BAHAMUT_REQUIRE(groupCreated.has_value(), "missing-character group created setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "missing-character group created setup should start session");

    bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "missing-character setup should keep session");
    session->character.reset();

    bahamut::map::MapSessionPlan plan = registry.ApplyGroupWorkUpdate(*groupCreated);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-character group created should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingCharacter, "missing-character group created should report missing character");
}

TEST_CASE("Group work update rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> groupCreated =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::GroupWorkUpdate),
            0x100,
            {});

    BAHAMUT_REQUIRE(groupCreated.has_value(), "invalid group created setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid group created setup should start lightweight session");

    bahamut::map::MapSessionPlan plan = registry.ApplyGroupWorkUpdate(*groupCreated);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid group created should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid group created should report invalid packet");
}

TEST_CASE("Achievement rate request replies with progress", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildAchievementRateRequestPacket(0x100, 0x3F2);

    BAHAMUT_REQUIRE(request.has_value(), "achievement rate setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "achievement rate setup should start loaded session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyAchievementRateRequest(*request);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "achievement rate request should succeed");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::AchievementRateRequested, "achievement rate request should report action");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "achievement rate request should send one response");
    BAHAMUT_REQUIRE((session != nullptr && session->lastAchievementRateId == 0x3F2), "achievement rate request should store achievement id");
}

TEST_CASE("Achievement rate request rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> request =
        BuildAchievementRateRequestPacket(0x100, 0x3F2);

    BAHAMUT_REQUIRE(request.has_value(), "missing-session achievement rate packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyAchievementRateRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session achievement rate should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session achievement rate should report missing session");
}

TEST_CASE("Achievement rate request rejects missing character", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildAchievementRateRequestPacket(0x100, 0x3F2);

    BAHAMUT_REQUIRE(request.has_value(), "missing-character achievement rate setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "missing-character achievement rate setup should start session");

    bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "missing-character setup should keep session");
    session->character.reset();

    bahamut::map::MapSessionPlan plan = registry.ApplyAchievementRateRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-character achievement rate should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingCharacter, "missing-character achievement rate should report missing character");
}

TEST_CASE("Achievement rate request rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::AchievementRateRequest),
            0x100,
            {});

    BAHAMUT_REQUIRE(request.has_value(), "invalid achievement rate setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid achievement rate setup should start lightweight session");

    bahamut::map::MapSessionPlan plan = registry.ApplyAchievementRateRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid achievement rate request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid achievement rate request should report invalid packet");
}

void CheckRecruitmentWorldQuery(
    const std::optional<bahamut::protocol::SubPacket>& request,
    bahamut::map::MapSessionPlan (bahamut::map::MapSessionContainer::*apply)(const bahamut::protocol::SubPacket&),
    bahamut::map::MapSessionAction action)
{
    bahamut::map::MapSessionContainer registry;
    auto                              fixture = bahamut::test::TestChar::Create(MakeCharacter());
    auto                              zones   = MakeZoneRegistry();
    REQUIRE((request && registry.ApplySessionBegin({ 0x100, true }, zones).Succeeded()));
    const auto plan = (registry.*apply)(*request);
    BAHAMUT_REQUIRE((plan.Succeeded() && plan.action == action && plan.clientSends.empty() && plan.backendSends.size() == 1), "recruitment should request its answer from world");
    BAHAMUT_REQUIRE(std::holds_alternative<bahamut::ipc::ClientPacketRelay>(plan.backendSends[0]), "recruitment should preserve its wire query in a relay");
    const auto& relay = std::get<bahamut::ipc::ClientPacketRelay>(plan.backendSends[0]);
    const auto  bytes = bahamut::protocol::SerializeSubPacket(*request);
    BAHAMUT_REQUIRE((bytes && relay.sessionId == 0x100 && relay.stream == *bytes && !relay.recruitmentContentRestricted), "world query should retain all input bytes and the session identity");
}

TEST_CASE("Recruitment relays live content restrictions", "[map][recruitment][map-session]")
{
    using namespace bahamut;
    map::MapSessionContainer registry;
    auto                     fixture = test::TestChar::Create(MakeCharacter());
    auto                     zones   = MakeZoneRegistry();
    REQUIRE(registry.ApplySessionBegin({ 0x100, true }, zones).Succeeded());
    auto* session = registry.GetSession(0x100);
    REQUIRE(session != nullptr);
    REQUIRE(session->character);
    auto& character  = *session->character;
    bool  restricted = false;

    SECTION("normal open world")
    {
        character.currentPrivateArea.reset();
        character.currentPrivateAreaType   = 0;
        character.currentContentInstanceId = 0;
    }
    SECTION("running guildleve director in the public area")
    {
        map::MapDirectorState director;
        director.isOwned   = true;
        director.isStarted = true;
        director.zoneId    = character.currentZoneId;
        director.guildleve.emplace();
        director.guildleve->phase = map::MapDirectorState::Guildleve::Phase::Started;
        session->directors.push_back(director);
        restricted = true;
    }
    SECTION("completed guildleve director")
    {
        map::MapDirectorState director;
        director.isOwned   = true;
        director.isStarted = true;
        director.zoneId    = character.currentZoneId;
        director.guildleve.emplace();
        director.guildleve->phase = map::MapDirectorState::Guildleve::Phase::Completed;
        session->directors.push_back(director);
    }
    SECTION("current content area")
    {
        map::MapContentAreaState area;
        area.ownerSessionId                = session->sessionId;
        area.contentAreaId                 = 7;
        area.parentZoneId                  = character.currentZoneId;
        area.areaName                      = "SimpleContentRecruitmentProbe";
        area.privateAreaType               = 1;
        character.currentPrivateArea       = area.areaName;
        character.currentPrivateAreaType   = area.privateAreaType;
        character.currentContentInstanceId = map::ContentInstanceIdOf(area);
        SECTION("solo content")
        {
            restricted = true;
        }
        SECTION("party content allows party changes")
        {
            area.maxPartySize = 8;
        }
        SECTION("guildleve content locks a party-sized area")
        {
            area.maxPartySize = 8;
            area.guildleveId  = 123;
            restricted        = true;
        }
        session->contentAreas.push_back(area);
    }
    SECTION("past scene with private area type zero")
    {
        character.currentPrivateArea     = "PrivateAreaMasterPast";
        character.currentPrivateAreaType = 0;
        restricted                       = true;
    }
    SECTION("market ward is not solo content")
    {
        character.currentPrivateArea     = "PrivateAreaMasterMarket";
        character.currentPrivateAreaType = 102;
    }
    SECTION("participant uses the owner's content area")
    {
        auto ownerCharacter = MakeCharacter();
        ownerCharacter.id   = 0x200;
        ownerCharacter.name = "Recruitment Owner";
        auto ownerFixture   = test::TestChar::Create(ownerCharacter);
        REQUIRE(registry.ApplySessionBegin({ 0x200, true }, zones).Succeeded());
        auto* owner = registry.GetSession(0x200);
        REQUIRE(owner != nullptr);
        map::MapContentAreaState area;
        area.contentAreaId            = 9;
        area.ownerSessionId           = owner->sessionId;
        area.maxPartySize             = 8;
        area.directorActorId          = 0x123;
        std::uint64_t ownerGeneration = owner->registrationGeneration;
        SECTION("guildleve area")
        {
            area.guildleveId = 123;
            restricted       = true;
        }
        SECTION("party-sized area allows party changes")
        {
        }
        SECTION("stale owner stays locked")
        {
            ++ownerGeneration;
            restricted = true;
        }
        owner->RegisterContentArea(area);
        owner->contentAreas.push_back(area);
        session->contentParticipation = map::MapContentParticipation{
            owner->sessionId, ownerGeneration, area.contentAreaId, area.registrationGeneration, area.directorActorId
        };
    }

    const auto post   = BuildStartRecruitingRequestPacket(0x100, 2, 1, 9, "Looking for party");
    const auto accept = BuildEmptyRecruitmentRequestPacket(0x100, protocol::MapClientOpcode::RecruitingAccepted);
    REQUIRE(post);
    REQUIRE(accept);
    for (const auto& plan : { registry.ApplyStartRecruitingRequest(*post), registry.ApplyRecruitingAccepted(*accept) })
    {
        REQUIRE(plan.Succeeded());
        REQUIRE(plan.backendSends.size() == 1);
        const auto* relay = std::get_if<ipc::ClientPacketRelay>(&plan.backendSends[0]);
        REQUIRE(relay != nullptr);
        CHECK(relay->recruitmentContentRestricted == restricted);
    }
}

TEST_CASE("Start recruiting request relays to world", "[map][map-session]")
{
    CheckRecruitmentWorldQuery(BuildStartRecruitingRequestPacket(0x100, 2, 1, 9, "Looking for party"), &bahamut::map::MapSessionContainer::ApplyStartRecruitingRequest, bahamut::map::MapSessionAction::StartRecruitingRequested);
}

TEST_CASE("End recruiting request relays to world", "[map][map-session]")
{
    CheckRecruitmentWorldQuery(BuildEmptyRecruitmentRequestPacket(0x100, bahamut::protocol::MapClientOpcode::EndRecruitingRequest), &bahamut::map::MapSessionContainer::ApplyEndRecruitingRequest, bahamut::map::MapSessionAction::EndRecruitingRequested);
}

TEST_CASE("Recruiter state request relays to world", "[map][map-session]")
{
    CheckRecruitmentWorldQuery(BuildEmptyRecruitmentRequestPacket(0x100, bahamut::protocol::MapClientOpcode::RecruiterStateRequest), &bahamut::map::MapSessionContainer::ApplyRecruiterStateRequest, bahamut::map::MapSessionAction::RecruiterStateRequested);
}

TEST_CASE("Recruiting accepted relays to world", "[map][map-session]")
{
    CheckRecruitmentWorldQuery(BuildEmptyRecruitmentRequestPacket(0x100, bahamut::protocol::MapClientOpcode::RecruitingAccepted), &bahamut::map::MapSessionContainer::ApplyRecruitingAccepted, bahamut::map::MapSessionAction::RecruitingAcceptedReceived);
}

TEST_CASE("Recruiting accepted rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> request =
        BuildEmptyRecruitmentRequestPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::RecruitingAccepted);

    BAHAMUT_REQUIRE(request.has_value(), "missing-session recruiting accepted packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyRecruitingAccepted(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session recruiting accepted should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session recruiting accepted should report missing session");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-session recruiting accepted should not send packets");
}

TEST_CASE("Recruitment search request relays to world", "[map][map-session]")
{
    CheckRecruitmentWorldQuery(BuildRecruitmentSearchRequestPacket(0x100, 2, 1, 22, 17, 0xAA, 0xBB, "healer"), &bahamut::map::MapSessionContainer::ApplyRecruitmentSearchRequest, bahamut::map::MapSessionAction::RecruitmentSearchRequested);
}

TEST_CASE("Recruitment details request relays to world", "[map][map-session]")
{
    CheckRecruitmentWorldQuery(BuildRecruitmentDetailsRequestPacket(0x100, 0x1122334455667788), &bahamut::map::MapSessionContainer::ApplyRecruitmentDetailsRequest, bahamut::map::MapSessionAction::RecruitmentDetailsRequested);
}

TEST_CASE("Recruitment details request relays to world by selected key", "[map][map-session]")
{
    CheckRecruitmentWorldQuery(BuildRecruitmentDetailsRequestPacket(0x100, 0x200), &bahamut::map::MapSessionContainer::ApplyRecruitmentDetailsRequest, bahamut::map::MapSessionAction::RecruitmentDetailsRequested);
}

TEST_CASE("Recruitment details request rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> details =
        BuildRecruitmentDetailsRequestPacket(0x100, 0x200);

    BAHAMUT_REQUIRE(details.has_value(), "missing-session recruitment details packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyRecruitmentDetailsRequest(*details);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session recruitment details should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session recruitment details should report missing session");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-session recruitment details should not send packets");
}

TEST_CASE("Recruitment details request rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> details =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::RecruitmentDetailsRequest),
            0x100,
            {});

    BAHAMUT_REQUIRE(details.has_value(), "invalid recruitment details setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid recruitment details setup should start session");

    bahamut::map::MapSessionPlan plan = registry.ApplyRecruitmentDetailsRequest(*details);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid recruitment details request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid recruitment details request should report invalid packet");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "invalid recruitment details request should not send packets");
}

TEST_CASE("Recruitment search request rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> request =
        BuildRecruitmentSearchRequestPacket(0x100, 2, 1, 22, 17, 0, 0, "healer");

    BAHAMUT_REQUIRE(request.has_value(), "missing-session recruitment search packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyRecruitmentSearchRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session recruitment search should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session recruitment search should report missing session");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-session recruitment search should not send packets");
}

TEST_CASE("Recruitment search request rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::RecruitmentSearchRequest),
            0x100,
            {});

    BAHAMUT_REQUIRE(request.has_value(), "invalid recruitment search setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid recruitment search setup should start session");

    bahamut::map::MapSessionPlan plan = registry.ApplyRecruitmentSearchRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid recruitment search request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid recruitment search request should report invalid packet");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "invalid recruitment search request should not send packets");
}

TEST_CASE("Faq list request sends placeholder response", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildFaqListRequestPacket(0x100, 2, 0xAABBCCDD);

    BAHAMUT_REQUIRE(request.has_value(), "FAQ list setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "FAQ list setup should start session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyFaqListRequest(*request);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "FAQ list request should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "FAQ list request should send one response packet");

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::FaqListRequested, "FAQ list request should report action");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::FaqListResponse), "FAQ list request should send FAQ list response");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload.size() == bahamut::protocol::map::kFaqListResponsePayloadSize, "FAQ list response should use payload size");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[0] == 'T', "FAQ list response should write first placeholder");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[bahamut::protocol::map::kFaqListResponseTitleSize] == 'C', "FAQ list response should write second placeholder");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFaqListLanguageCode == 2), "FAQ list request should store language code");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFaqListUnknown == 0xAABBCCDD), "FAQ list request should store unknown field");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFaqListResponseCount == 2), "FAQ list request should record response count");
}

TEST_CASE("Faq list request rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> request =
        BuildFaqListRequestPacket(0x100, 2, 0);

    BAHAMUT_REQUIRE(request.has_value(), "missing-session FAQ list packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyFaqListRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session FAQ list should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session FAQ list should report missing session");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-session FAQ list should not send packets");
}

TEST_CASE("Faq list request rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::FaqListRequest),
            0x100,
            {});

    BAHAMUT_REQUIRE(request.has_value(), "invalid FAQ list setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid FAQ list setup should start session");

    bahamut::map::MapSessionPlan plan = registry.ApplyFaqListRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid FAQ list request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid FAQ list request should report invalid packet");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "invalid FAQ list request should not send packets");
}

TEST_CASE("Faq body request sends placeholder response", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildFaqBodyRequestPacket(0x100, 4, 2);

    BAHAMUT_REQUIRE(request.has_value(), "FAQ body setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "FAQ body setup should start session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyFaqBodyRequest(*request);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "FAQ body request should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "FAQ body request should send one response packet");

    const std::size_t textOffset = bahamut::protocol::map::kFaqBodyResponseTextOffset;

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::FaqBodyRequested, "FAQ body request should report action");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::FaqBodyResponse), "FAQ body request should send FAQ body response");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload.size() == bahamut::protocol::map::kFaqBodyResponsePayloadSize, "FAQ body response should use payload size");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[textOffset] == 'H', "FAQ body response should write placeholder");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFaqBodyIndex == 4), "FAQ body request should store FAQ index");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFaqBodyLanguageCode == 2), "FAQ body request should store language code");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFaqBodyResponseLength == 42), "FAQ body request should record response body length");
}

TEST_CASE("Faq body request rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> request =
        BuildFaqBodyRequestPacket(0x100, 4, 2);

    BAHAMUT_REQUIRE(request.has_value(), "missing-session FAQ body packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyFaqBodyRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session FAQ body should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session FAQ body should report missing session");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-session FAQ body should not send packets");
}

TEST_CASE("Faq body request rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::FaqBodyRequest),
            0x100,
            {});

    BAHAMUT_REQUIRE(request.has_value(), "invalid FAQ body setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid FAQ body setup should start session");

    bahamut::map::MapSessionPlan plan = registry.ApplyFaqBodyRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid FAQ body request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid FAQ body request should report invalid packet");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "invalid FAQ body request should not send packets");
}

TEST_CASE("GM ticket issues request sends placeholder response", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildGMTicketIssuesRequestPacket(0x100, 2);

    BAHAMUT_REQUIRE(request.has_value(), "GM ticket issues setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "GM ticket issues setup should start session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyGMTicketIssuesRequest(*request);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "GM ticket issues request should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "GM ticket issues request should send one response packet");

    const std::size_t secondOffset = bahamut::protocol::map::kIssueListResponseIssueSize;

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::GMTicketIssuesRequested, "GM ticket issues request should report action");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::IssueListResponse), "GM ticket issues request should send issue list response");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload.size() == bahamut::protocol::map::kIssueListResponsePayloadSize, "issue list response should use payload size");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[0] == 'T', "issue list response should write first placeholder");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[secondOffset] == 'T', "issue list response should write second placeholder");
    BAHAMUT_REQUIRE((session != nullptr && session->lastGmTicketIssuesLanguageCode == 2), "GM ticket issues request should store language code");
    BAHAMUT_REQUIRE((session != nullptr && session->lastIssueListResponseCount == 5), "GM ticket issues request should record response count");
}

TEST_CASE("GM ticket issues request rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> request =
        BuildGMTicketIssuesRequestPacket(0x100, 2);

    BAHAMUT_REQUIRE(request.has_value(), "missing-session GM ticket issues packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyGMTicketIssuesRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session GM ticket issues should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session GM ticket issues should report missing session");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-session GM ticket issues should not send packets");
}

TEST_CASE("GM ticket issues request rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::GMTicketIssuesRequest),
            0x100,
            {});

    BAHAMUT_REQUIRE(request.has_value(), "invalid GM ticket issues setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid GM ticket issues setup should start session");

    bahamut::map::MapSessionPlan plan = registry.ApplyGMTicketIssuesRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid GM ticket issues request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid GM ticket issues request should report invalid packet");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "invalid GM ticket issues request should not send packets");
}

TEST_CASE("Start GM ticket request sends placeholder response", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildStartGMTicketRequestPacket(0x100, { 0xAA });

    BAHAMUT_REQUIRE(request.has_value(), "start GM ticket setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "start GM ticket setup should start session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyStartGMTicketRequest(*request);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "start GM ticket request should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "start GM ticket request should send one response packet");

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::StartGMTicketRequested, "start GM ticket request should report action");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::StartGMTicket), "start GM ticket request should send StartGMTicket packet");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload.size() == bahamut::protocol::map::kStartGmTicketPayloadSize, "start GM ticket response should use payload size");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[0] == 0, "start GM ticket response should use false flag");
    BAHAMUT_REQUIRE((session != nullptr && !session->lastStartGmTicketFlag), "start GM ticket request should store false response flag");
    BAHAMUT_REQUIRE((session != nullptr && session->startGmTicketRequestCount == 1), "start GM ticket request should count requests");
}

TEST_CASE("Start GM ticket request rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> request =
        BuildStartGMTicketRequestPacket(0x100);

    BAHAMUT_REQUIRE(request.has_value(), "missing-session start GM ticket packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyStartGMTicketRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session start GM ticket should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session start GM ticket should report missing session");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-session start GM ticket should not send packets");
}

TEST_CASE("Start GM ticket request rejects wrong opcode", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::GMTicketIssuesRequest),
            0x100,
            {});

    BAHAMUT_REQUIRE(request.has_value(), "wrong opcode start GM ticket setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "wrong opcode start GM ticket setup should start session");

    bahamut::map::MapSessionPlan plan = registry.ApplyStartGMTicketRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "wrong opcode start GM ticket request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "wrong opcode start GM ticket request should report invalid packet");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "wrong opcode start GM ticket request should not send packets");
}

TEST_CASE("GM ticket request without saved ticket sends empty response", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildGMTicketRequestPacket(0x100, { 0xAA });

    BAHAMUT_REQUIRE(request.has_value(), "GM ticket setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "GM ticket setup should start session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyGMTicketRequest(*request);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "GM ticket request should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "GM ticket request should send one response packet");

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::GMTicketRequested, "GM ticket request should report action");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::GMTicket), "GM ticket request should send GMTicket packet");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload.size() == bahamut::protocol::map::kGmTicketPayloadSize, "GM ticket response should use payload size");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[0] == 0, "GM ticket response should leave the title empty without a saved ticket");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[bahamut::protocol::map::kGmTicketBodyOffset] == 0, "GM ticket response should leave the body empty without a saved ticket");
    BAHAMUT_REQUIRE((session != nullptr && session->gmTicketRequestCount == 1), "GM ticket request should count requests");
    BAHAMUT_REQUIRE((session != nullptr && session->lastGmTicketTitleLength == 0), "GM ticket request should store title length");
    BAHAMUT_REQUIRE((session != nullptr && session->lastGmTicketBodyLength == 0), "GM ticket request should store body length");
}

TEST_CASE("GM ticket request rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> request =
        BuildGMTicketRequestPacket(0x100);

    BAHAMUT_REQUIRE(request.has_value(), "missing-session GM ticket packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyGMTicketRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session GM ticket should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session GM ticket should report missing session");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-session GM ticket should not send packets");
}

TEST_CASE("GM ticket request rejects wrong opcode", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildStartGMTicketRequestPacket(0x100);

    BAHAMUT_REQUIRE(request.has_value(), "wrong opcode GM ticket setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "wrong opcode GM ticket setup should start session");

    bahamut::map::MapSessionPlan plan = registry.ApplyGMTicketRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "wrong opcode GM ticket request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "wrong opcode GM ticket request should report invalid packet");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "wrong opcode GM ticket request should not send packets");
}

TEST_CASE("GM support ticket sends sent response", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildGMSupportTicketPacket(0x100, 2, 4, "Ticket title", "Ticket body");

    BAHAMUT_REQUIRE(request.has_value(), "GM support ticket setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "GM support ticket setup should start session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyGMSupportTicket(*request);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "GM support ticket should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "GM support ticket should send one response packet");

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::GMSupportTicketReceived, "GM support ticket should report action");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::GMTicketSentResponse), "GM support ticket should send sent response packet");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload.size() == bahamut::protocol::map::kGmTicketSentResponsePayloadSize, "GM support ticket response should use payload size");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[0] == 1, "GM support ticket response should use true flag");
    BAHAMUT_REQUIRE((session != nullptr && session->lastGmSupportTicketLanguageCode == 2), "GM support ticket should store language code");
    BAHAMUT_REQUIRE((session != nullptr && session->lastGmSupportTicketIssueIndex == 4), "GM support ticket should store issue index");
    BAHAMUT_REQUIRE((session != nullptr && session->lastGmSupportTicketTitle == "Ticket title"), "GM support ticket should store title");
    BAHAMUT_REQUIRE((session != nullptr && session->lastGmSupportTicketBody == "Ticket body"), "GM support ticket should store body");
    BAHAMUT_REQUIRE((session != nullptr && session->lastGmTicketSentResponseFlag), "GM support ticket should store sent response flag");
    BAHAMUT_REQUIRE((session != nullptr && session->gmSupportTicketCount == 1), "GM support ticket should count requests");
}

TEST_CASE("GM support ticket persists when repository provided", "[map][map-session]")
{
    bahamut::map::MapSessionContainer                         registry;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                                begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket>               request =
        BuildGMSupportTicketPacket(0x100, 2, 4, "Ticket title", "Ticket body");

    characterInterface.db.onUpdate(std::string(bahamut::map::kSaveSupportDeskTicketSql), 1);

    BAHAMUT_REQUIRE(request.has_value(), "repository GM support ticket setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "repository GM support ticket setup should load session");

    bahamut::map::MapSessionPlan plan =
        registry.ApplyGMSupportTicket(*request, /*persistTicket=*/true);
    const bahamut::map::MapSession*                                                      session = registry.GetSession(0x100);
    const std::vector<bahamut::tests::harness::CharacterInterfaceDatabase::RecordedCall> ticketCalls =
        characterInterface.db.callsMatching(bahamut::map::kSaveSupportDeskTicketSql);

    BAHAMUT_REQUIRE(plan.Succeeded(), "repository GM support ticket should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "repository GM support ticket should send one response");
    BAHAMUT_REQUIRE(ticketCalls.size() == 1, "repository GM support ticket should save one ticket");

    const auto& params = ticketCalls[0].params;

    BAHAMUT_REQUIRE(ticketCalls[0].query == bahamut::map::kSaveSupportDeskTicketSql, "repository GM support ticket should use supportdesk_tickets SQL");
    BAHAMUT_REQUIRE(params.size() == 4, "repository GM support ticket should bind four parameters");
    BAHAMUT_REQUIRE(ParamAs<std::string>(params[0]) == "Aldric", "repository GM support ticket should save player name");
    BAHAMUT_REQUIRE(ParamAs<std::string>(params[1]) == "Ticket title", "repository GM support ticket should save title");
    BAHAMUT_REQUIRE(ParamAs<std::string>(params[2]) == "Ticket body", "repository GM support ticket should save body");
    BAHAMUT_REQUIRE(ParamAs<std::uint32_t>(params[3]) == 2, "repository GM support ticket should save language code");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::GMTicketSentResponse), "repository GM support ticket should send sent response");
    BAHAMUT_REQUIRE((session != nullptr && session->gmSupportTicketCount == 1), "repository GM support ticket should count request");
}

TEST_CASE("GM support ticket replaces invalid UTF-8 before saving", "[map][map-session]")
{
    bahamut::map::MapSessionContainer                         registry;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                                begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket>               request =
        BuildGMSupportTicketPacket(0x100, 2, 4, "Title \xE3\xC3\xC3", "Body \xED\xA0\x80 caf\xC3\xA9");

    characterInterface.db.onUpdate(std::string(bahamut::map::kSaveSupportDeskTicketSql), 1);

    BAHAMUT_REQUIRE(request.has_value(), "invalid UTF-8 GM support ticket should build");
    BAHAMUT_REQUIRE(registry.ApplySessionBegin(begin, zoneRegistry).Succeeded(), "invalid UTF-8 GM support ticket should load session");

    bahamut::map::MapSessionPlan plan =
        registry.ApplyGMSupportTicket(*request, /*persistTicket=*/true);
    const auto ticketCalls = characterInterface.db.callsMatching(bahamut::map::kSaveSupportDeskTicketSql);

    BAHAMUT_REQUIRE((plan.Succeeded() && ticketCalls.size() == 1), "invalid UTF-8 GM support ticket should save");
    BAHAMUT_REQUIRE(ParamAs<std::string>(ticketCalls[0].params[1]) == "Title ???", "the saved title should be valid UTF-8");
    BAHAMUT_REQUIRE(ParamAs<std::string>(ticketCalls[0].params[2]) == "Body ??? caf\xC3\xA9", "the saved body should be valid UTF-8");
    BAHAMUT_REQUIRE((plan.clientSends.size() == 1 &&
                     HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::GMTicketSentResponse)),
                    "invalid UTF-8 GM support ticket should be answered");
}

TEST_CASE("GM support ticket rejects repository failure", "[map][map-session]")
{
    bahamut::map::MapSessionContainer                         registry;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                                begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket>               request =
        BuildGMSupportTicketPacket(0x100, 2, 4, "Ticket title", "Ticket body");

    characterInterface.db.onFailure(std::string(bahamut::map::kSaveSupportDeskTicketSql), 0);

    BAHAMUT_REQUIRE(request.has_value(), "failing repository GM support ticket setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "failing repository GM support ticket setup should load session");

    bahamut::map::MapSessionPlan plan =
        registry.ApplyGMSupportTicket(*request, /*persistTicket=*/true);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);
    const std::size_t               ticketCallCount =
        characterInterface.db.callsMatching(bahamut::map::kSaveSupportDeskTicketSql).size();

    BAHAMUT_REQUIRE(!plan.Succeeded(), "failing repository GM support ticket should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::SupportDeskSaveFailed, "failing repository GM support ticket should report save failure");
    BAHAMUT_REQUIRE(plan.dbStatus.error == bahamut::db::DbError::QueryFailed, "failing repository GM support ticket should preserve db status");
    BAHAMUT_REQUIRE((plan.clientSends.empty() && plan.failureSends.size() == 1), "failing repository GM support ticket should send one failure response");
    BAHAMUT_REQUIRE(HasOpcode(plan.failureSends[0], bahamut::protocol::MapServerOpcode::GMTicketSentResponse), "failing repository GM support ticket should answer with GMTicketSentResponse");
    BAHAMUT_REQUIRE(plan.failureSends[0].payload[0] == 0, "failing repository GM support ticket should write false flag");
    BAHAMUT_REQUIRE(ticketCallCount == 1, "failing repository GM support ticket should try to save once");
    BAHAMUT_REQUIRE((session != nullptr && session->gmSupportTicketCount == 0), "failing repository GM support ticket should not count request");
}

TEST_CASE("GM support ticket rejects missing character for persistence", "[map][map-session]")
{
    bahamut::map::MapSessionContainer                         registry;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                                begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket>               request =
        BuildGMSupportTicketPacket(0x100, 2, 4, "Ticket title", "Ticket body");

    BAHAMUT_REQUIRE(request.has_value(), "missing-character GM support ticket setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "missing-character GM support ticket setup should start session");

    bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "missing-character setup should keep session");
    session->character.reset();

    bahamut::map::MapSessionPlan plan =
        registry.ApplyGMSupportTicket(*request, /*persistTicket=*/true);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-character persistent GM support ticket should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingCharacter, "missing-character persistent GM support ticket should report missing character");
    BAHAMUT_REQUIRE((plan.clientSends.empty() && plan.failureSends.size() == 1), "missing-character persistent GM support ticket should send one failure response");
    BAHAMUT_REQUIRE(HasOpcode(plan.failureSends[0], bahamut::protocol::MapServerOpcode::GMTicketSentResponse), "missing-character persistent GM support ticket should answer with GMTicketSentResponse");
    BAHAMUT_REQUIRE(plan.failureSends[0].payload[0] == 0, "missing-character persistent GM support ticket should write false flag");
    BAHAMUT_REQUIRE(characterInterface.db.callsMatching(bahamut::map::kSaveSupportDeskTicketSql).empty(), "missing-character persistent GM support ticket should not save");
}

TEST_CASE("GM support ticket rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> request =
        BuildGMSupportTicketPacket(0x100, 2, 4, "Ticket title", "Ticket body");

    BAHAMUT_REQUIRE(request.has_value(), "missing-session GM support ticket packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyGMSupportTicket(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session GM support ticket should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session GM support ticket should report missing session");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-session GM support ticket should not send packets");
}

TEST_CASE("GM support ticket rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::GMSupportTicket),
            0x100,
            std::vector<std::uint8_t>(
                bahamut::protocol::map::kGmSupportTicketHeaderSize - 1,
                0));

    BAHAMUT_REQUIRE(request.has_value(), "invalid GM support ticket setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid GM support ticket setup should start session");

    bahamut::map::MapSessionPlan plan = registry.ApplyGMSupportTicket(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid GM support ticket should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid GM support ticket should report invalid packet");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "invalid GM support ticket should not send packets");
}

TEST_CASE("End GM ticket request sends end response", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildEndGMTicketRequestPacket(0x100, { 0xAA });

    BAHAMUT_REQUIRE(request.has_value(), "end GM ticket setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "end GM ticket setup should start session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyEndGMTicketRequest(*request);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "end GM ticket request should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "end GM ticket request should send one response packet");

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::EndGMTicketRequested, "end GM ticket request should report action");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::EndGMTicket), "end GM ticket request should send EndGMTicket packet");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload.size() == bahamut::protocol::map::kEndGmTicketPayloadSize, "end GM ticket response should use payload size");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[0] == 1, "end GM ticket response should use true flag");
    BAHAMUT_REQUIRE((session != nullptr && session->lastEndGmTicketFlag), "end GM ticket request should store response flag");
    BAHAMUT_REQUIRE((session != nullptr && session->endGmTicketRequestCount == 1), "end GM ticket request should count requests");
}

TEST_CASE("End GM ticket request rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> request =
        BuildEndGMTicketRequestPacket(0x100);

    BAHAMUT_REQUIRE(request.has_value(), "missing-session end GM ticket packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyEndGMTicketRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session end GM ticket should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session end GM ticket should report missing session");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-session end GM ticket should not send packets");
}

TEST_CASE("End GM ticket request rejects wrong opcode", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildGMTicketRequestPacket(0x100);

    BAHAMUT_REQUIRE(request.has_value(), "wrong opcode end GM ticket setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "wrong opcode end GM ticket setup should start session");

    bahamut::map::MapSessionPlan plan = registry.ApplyEndGMTicketRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "wrong opcode end GM ticket request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "wrong opcode end GM ticket request should report invalid packet");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "wrong opcode end GM ticket request should not send packets");
}

TEST_CASE("Recruitment request rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> request =
        BuildStartRecruitingRequestPacket(0x100, 2, 1, 9, "Looking for party");

    BAHAMUT_REQUIRE(request.has_value(), "missing-session start recruiting packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyStartRecruitingRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session start recruiting should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session start recruiting should report missing session");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-session start recruiting should not send packets");
}

TEST_CASE("Recruitment request rejects missing character", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildStartRecruitingRequestPacket(0x100, 2, 1, 9, "Looking for party");

    BAHAMUT_REQUIRE(request.has_value(), "missing-character start recruiting setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "missing-character start recruiting setup should start session");

    bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "missing-character setup should keep session");
    session->character.reset();

    bahamut::map::MapSessionPlan plan = registry.ApplyStartRecruitingRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-character start recruiting should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingCharacter, "missing-character start recruiting should report missing character");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-character start recruiting should not send packets");
}

TEST_CASE("Recruitment request rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::StartRecruitingRequest),
            0x100,
            {});

    BAHAMUT_REQUIRE(request.has_value(), "invalid start recruiting setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid start recruiting setup should start lightweight session");

    bahamut::map::MapSessionPlan plan = registry.ApplyStartRecruitingRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid start recruiting request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid start recruiting request should report invalid packet");
}

bahamut::test::TestChar MakeSocialTarget(const bahamut::test::TestChar& owner,
                                         std::string                    name,
                                         std::uint32_t                  id = 0x41001)
{
    auto character = MakeCharacter();
    character.id   = id;
    character.name = std::move(name);
    auto fixture   = bahamut::test::TestChar::Create(std::move(character));
    auto saved     = bahamut::db::PreparedStmt(std::string(
                                                   "UPDATE chara target JOIN chara owner ON owner.id = ? SET target.server_id = owner.server_id WHERE target.id = ?"),
                                               owner.CharacterId(),
                                               fixture.CharacterId());
    if (saved == nullptr)
    {
        throw std::runtime_error("social target server setup failed");
    }
    return fixture;
}

bahamut::map::MapSessionPlan CompleteFriendPresence(
    bahamut::map::MapSessionContainer& registry, bahamut::map::MapSessionPlan plan, bool online = false)
{
    for (const auto& message : plan.backendSends)
    {
        if (const auto* request = std::get_if<bahamut::ipc::SocialPresenceRequest>(&message))
        {
            const bahamut::ipc::SocialPresenceResult reply{
                request->sessionId, request->sessionGeneration, request->requestId, std::vector<std::uint8_t>(request->targetCharacterIds.size(), online ? 1 : 0)
            };
            auto response = registry.ApplySocialPresenceResult(reply);
            plan.clientSends.insert(plan.clientSends.end(), response.clientSends.begin(), response.clientSends.end());
        }
    }
    return plan;
}

TEST_CASE("Add blacklist stores name and sends response", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    auto                                        socialTarget0 = MakeSocialTarget(characterFixture, "Aldric Target", 266241);
    bahamut::map::ZoneRegistry                  zoneRegistry  = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> add =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::AddBlacklist,
            "Aldric Target");

    BAHAMUT_REQUIRE(add.has_value(), "add blacklist setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "add blacklist setup should start loaded session");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyAddBlacklist(*add);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "add blacklist should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "add blacklist should send one response packet");

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::AddBlacklistRequested, "add blacklist should report action");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::BlacklistAdded), "add blacklist should send BlacklistAdded packet");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[0] == 1, "add blacklist response should report success");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[1] == 'A', "add blacklist response should echo name");
    BAHAMUT_REQUIRE((session != nullptr && session->lastBlacklistName == "Aldric Target"), "add blacklist should store last blacklist name");
    BAHAMUT_REQUIRE((session != nullptr && session->blacklistNames.size() == 1), "add blacklist should store one blacklist entry");
    BAHAMUT_REQUIRE((session != nullptr && session->blacklistNames[0] == "Aldric Target"), "add blacklist should store blacklist entry name");
}

TEST_CASE("Add blacklist skips duplicate name", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    auto                                        socialTarget0 = MakeSocialTarget(characterFixture, "Aldric Target", 266241);
    bahamut::map::ZoneRegistry                  zoneRegistry  = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> add =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::AddBlacklist,
            "Aldric Target");

    BAHAMUT_REQUIRE(add.has_value(), "duplicate blacklist setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    bahamut::map::MapSessionPlan    firstPlan  = registry.ApplyAddBlacklist(*add);
    bahamut::map::MapSessionPlan    secondPlan = registry.ApplyAddBlacklist(*add);
    const bahamut::map::MapSession* session    = registry.GetSession(0x100);

    BAHAMUT_REQUIRE((beginPlan.Succeeded() && firstPlan.Succeeded() && secondPlan.Succeeded()), "duplicate blacklist adds should succeed");
    BAHAMUT_REQUIRE((session != nullptr && session->blacklistNames.size() == 1), "duplicate blacklist adds should keep one entry");
}

TEST_CASE("Remove blacklist removes name and sends response", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    auto                                        socialTarget0 = MakeSocialTarget(characterFixture, "Aldric Target", 266241);
    bahamut::map::ZoneRegistry                  zoneRegistry  = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> add =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::AddBlacklist,
            "Aldric Target");
    std::optional<bahamut::protocol::SubPacket> remove =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::RemoveBlacklist,
            "Aldric Target");

    BAHAMUT_REQUIRE((add.has_value() && remove.has_value()), "remove blacklist setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    bahamut::map::MapSessionPlan addPlan = registry.ApplyAddBlacklist(*add);
    BAHAMUT_REQUIRE((beginPlan.Succeeded() && addPlan.Succeeded()), "remove blacklist setup should add blacklist entry");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyRemoveBlacklist(*remove);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "remove blacklist should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "remove blacklist should send one response packet");

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::RemoveBlacklistRequested, "remove blacklist should report action");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::BlacklistRemoved), "remove blacklist should send BlacklistRemoved packet");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[0] == 1, "remove blacklist response should report success");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[1] == 'A', "remove blacklist response should echo name");
    BAHAMUT_REQUIRE((session != nullptr && session->lastBlacklistName == "Aldric Target"), "remove blacklist should store last blacklist name");
    BAHAMUT_REQUIRE((session != nullptr && session->blacklistNames.empty()), "remove blacklist should remove blacklist entry");
}

TEST_CASE("Blacklist request sends session list", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    auto                                        socialTarget0 = MakeSocialTarget(characterFixture, "First Target", 266241);
    auto                                        socialTarget1 = MakeSocialTarget(characterFixture, "Second Target", 266242);
    bahamut::map::ZoneRegistry                  zoneRegistry  = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> addFirst =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::AddBlacklist,
            "First Target");
    std::optional<bahamut::protocol::SubPacket> addSecond =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::AddBlacklist,
            "Second Target");
    std::optional<bahamut::protocol::SubPacket> request = BuildBlacklistRequestPacket(0x100);

    BAHAMUT_REQUIRE((addFirst.has_value() && addSecond.has_value() && request.has_value()), "blacklist request setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    bahamut::map::MapSessionPlan firstPlan  = registry.ApplyAddBlacklist(*addFirst);
    bahamut::map::MapSessionPlan secondPlan = registry.ApplyAddBlacklist(*addSecond);
    BAHAMUT_REQUIRE((beginPlan.Succeeded() && firstPlan.Succeeded() && secondPlan.Succeeded()), "blacklist request setup should add entries");

    bahamut::map::MapSessionPlan    plan        = registry.ApplyBlacklistRequest(*request);
    const bahamut::map::MapSession* session     = registry.GetSession(0x100);
    const std::size_t               countOffset = bahamut::protocol::map::kSendBlacklistCountOffset;
    const std::size_t               namesOffset = bahamut::protocol::map::kSendBlacklistNamesOffset;

    BAHAMUT_REQUIRE(plan.Succeeded(), "blacklist request should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "blacklist request should send one response packet");

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::BlacklistRequested, "blacklist request should report action");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::SendBlacklist), "blacklist request should send SendBlacklist packet");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[countOffset] == 2, "blacklist request should include entry count");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[namesOffset] == 'F', "blacklist request should include first entry");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[namesOffset + bahamut::protocol::map::kSocialNameSize] == 'S', "blacklist request should include second entry");
    BAHAMUT_REQUIRE((session != nullptr && session->lastBlacklistResponseCount == 2), "blacklist request should store response count");
}

TEST_CASE("Blacklist request uses placeholder when empty", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request = BuildBlacklistRequestPacket(0x100);

    BAHAMUT_REQUIRE(request.has_value(), "empty blacklist request setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "empty blacklist setup should start loaded session");

    bahamut::map::MapSessionPlan    plan        = registry.ApplyBlacklistRequest(*request);
    const bahamut::map::MapSession* session     = registry.GetSession(0x100);
    const std::size_t               countOffset = bahamut::protocol::map::kSendBlacklistCountOffset;
    const std::size_t               namesOffset = bahamut::protocol::map::kSendBlacklistNamesOffset;

    BAHAMUT_REQUIRE(plan.Succeeded(), "empty blacklist request should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "empty blacklist request should send one response packet");

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::BlacklistRequested, "empty blacklist request should report action");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::SendBlacklist), "empty blacklist request should send SendBlacklist packet");
    BAHAMUT_REQUIRE(ReadUInt32At(plan.clientSends[0].payload, countOffset) == 0, "empty blacklist request should include zero count");
    BAHAMUT_REQUIRE((plan.clientSends[0].payload[namesOffset] == 0 && plan.clientSends[0].payload[namesOffset + 3] == 0), "empty blacklist request should include zero-filled unused names");
    BAHAMUT_REQUIRE((session != nullptr && session->blacklistNames.empty()), "empty blacklist placeholder should not mutate session list");
    BAHAMUT_REQUIRE((session != nullptr && session->lastBlacklistResponseCount == 0), "empty blacklist request should store zero response count");
}

TEST_CASE("Blacklist rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> add =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::AddBlacklist,
            "Aldric Target");

    BAHAMUT_REQUIRE(add.has_value(), "missing-session blacklist packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyAddBlacklist(*add);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session blacklist should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session blacklist should report missing session");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-session blacklist should not send packets");
}

TEST_CASE("Blacklist rejects missing character", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request = BuildBlacklistRequestPacket(0x100);

    BAHAMUT_REQUIRE(request.has_value(), "missing-character blacklist setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "missing-character blacklist setup should start session");

    bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "missing-character setup should keep session");
    session->character.reset();

    bahamut::map::MapSessionPlan plan = registry.ApplyBlacklistRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-character blacklist should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingCharacter, "missing-character blacklist should report missing character");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-character blacklist should not send packets");
}

TEST_CASE("Blacklist rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> add =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::AddBlacklist),
            0x100,
            {});

    BAHAMUT_REQUIRE(add.has_value(), "invalid blacklist setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid blacklist setup should start session");

    bahamut::map::MapSessionPlan plan = registry.ApplyAddBlacklist(*add);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid blacklist should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid blacklist should report invalid packet");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "invalid blacklist should not send packets");
}

TEST_CASE("Add friendlist stores name and sends response", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    auto                                        socialTarget0 = MakeSocialTarget(characterFixture, "Friend Target", 266241);
    bahamut::map::ZoneRegistry                  zoneRegistry  = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> add =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::AddFriendlist,
            "Friend Target");

    BAHAMUT_REQUIRE(add.has_value(), "add friendlist setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "add friendlist setup should start loaded session");

    bahamut::map::MapSessionPlan    plan    = CompleteFriendPresence(registry, registry.ApplyAddFriendlist(*add));
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "add friendlist should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 2, "add friendlist should send the response then a friend status");

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::AddFriendlistRequested, "add friendlist should report action");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::FriendlistAdded), "add friendlist should send FriendlistAdded packet");
    BAHAMUT_REQUIRE(ReadUInt64At(plan.clientSends[0].payload, 0) == session->friendlistEntries[0].id, "add friendlist response should include generated friend id");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[bahamut::protocol::map::kFriendlistIdSize] == 0, "add friendlist response should mark an absent friend offline");
    BAHAMUT_REQUIRE((HasOpcode(plan.clientSends[1], bahamut::protocol::MapServerOpcode::FriendStatus) && ReadUInt32At(plan.clientSends[1].payload, bahamut::protocol::map::kFriendStatusCountOffset) == 1 && ReadUInt64At(plan.clientSends[1].payload, bahamut::protocol::map::kFriendStatusEntriesOffset) == session->friendlistEntries[0].id && ReadUInt64At(plan.clientSends[1].payload, bahamut::protocol::map::kFriendStatusEntriesOffset + 8) == 0), "add friendlist should follow with the friend's id and offline flag");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[bahamut::protocol::map::kFriendlistIdSize + 1] == 1, "add friendlist response should report success");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[bahamut::protocol::map::kFriendlistIdSize + 2] == 'F', "add friendlist response should echo name");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFriendlistName == "Friend Target"), "add friendlist should store last friendlist name");
    BAHAMUT_REQUIRE((session != nullptr && session->friendlistEntries.size() == 1), "add friendlist should store one friendlist entry");
    BAHAMUT_REQUIRE((session != nullptr && session->friendlistEntries[0].name == "Friend Target"), "add friendlist should store friendlist entry name");
    BAHAMUT_REQUIRE((session != nullptr && session->friendlistEntries[0].id != 0 && session->friendlistEntries[0].id != socialTarget0.CharacterId()), "add friendlist should store friendlist entry id");
}

TEST_CASE("Add friendlist skips duplicate name", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    auto                                        socialTarget0 = MakeSocialTarget(characterFixture, "Friend Target", 266241);
    bahamut::map::ZoneRegistry                  zoneRegistry  = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> add =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::AddFriendlist,
            "Friend Target");

    BAHAMUT_REQUIRE(add.has_value(), "duplicate friendlist setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    bahamut::map::MapSessionPlan    firstPlan  = CompleteFriendPresence(registry, registry.ApplyAddFriendlist(*add));
    bahamut::map::MapSessionPlan    secondPlan = CompleteFriendPresence(registry, registry.ApplyAddFriendlist(*add));
    const bahamut::map::MapSession* session    = registry.GetSession(0x100);

    BAHAMUT_REQUIRE((beginPlan.Succeeded() && firstPlan.Succeeded() && secondPlan.Succeeded()), "duplicate friendlist adds should succeed");
    BAHAMUT_REQUIRE((session != nullptr && session->friendlistEntries.size() == 1), "duplicate friendlist adds should keep one entry");
    BAHAMUT_REQUIRE((session != nullptr && session->friendlistEntries[0].targetCharacterId == socialTarget0.CharacterId()), "duplicate friendlist adds should not consume another id");
    BAHAMUT_REQUIRE((secondPlan.clientSends.size() == 2 && ReadUInt64At(secondPlan.clientSends[0].payload, 0) == session->friendlistEntries[0].id), "duplicate friendlist add should reuse existing id");
}

TEST_CASE("Friend status reports live presence", "[map][map-session]")
{
    bahamut::map::MapSessionContainer    registry;
    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.emplace_back(
        bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::CharacterCore friendCharacter = MakeCharacter();
    friendCharacter.id                          = 0x200;
    friendCharacter.name                        = "Friend Target";
    characterFixtures.emplace_back(
        bahamut::test::TestChar::Create(std::move(friendCharacter)));
    auto saved = bahamut::db::PreparedStmt(std::string(
                                               "UPDATE chara target JOIN chara owner ON owner.id = ? SET target.server_id = owner.server_id WHERE target.id = ?"),
                                           characterFixtures[0].CharacterId(),
                                           characterFixtures[1].CharacterId());
    BAHAMUT_REQUIRE(saved != nullptr, "friend target should share the owner's server");
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();

    // Lowercase proves the presence lookup ignores case.
    std::optional<bahamut::protocol::SubPacket> add =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::AddFriendlist,
            "friend target");
    std::optional<bahamut::protocol::SubPacket> request = BuildFriendStatusRequestPacket(0x100);
    BAHAMUT_REQUIRE((add.has_value() && request.has_value()), "friend presence setup packets should build");

    const bahamut::map::MapSessionPlan beginOwner =
        registry.ApplySessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }, zoneRegistry);
    const bahamut::map::MapSessionPlan beginFriend =
        registry.ApplySessionBegin(bahamut::ipc::SessionBegin{ 0x200, true }, zoneRegistry);
    BAHAMUT_REQUIRE((beginOwner.Succeeded() && beginFriend.Succeeded()), "friend presence setup should start both sessions");

    const bahamut::map::MapSessionPlan added  = CompleteFriendPresence(registry, registry.ApplyAddFriendlist(*add), true);
    const bahamut::map::MapSessionPlan online = CompleteFriendPresence(registry, registry.ApplyFriendStatusRequest(*request), true);
    const bahamut::map::MapSessionPlan ended =
        registry.ApplySessionEnd(bahamut::ipc::SessionEnd{ 0x200, MakeDestination(0) });
    const bahamut::map::MapSessionPlan offline = CompleteFriendPresence(registry, registry.ApplyFriendStatusRequest(*request));

    const std::size_t entryOffset = bahamut::protocol::map::kFriendStatusEntriesOffset;
    BAHAMUT_REQUIRE((added.Succeeded() && added.clientSends.size() == 2), "adding an online friend should send the response then a friend status");
    BAHAMUT_REQUIRE((added.clientSends.size() == 2 && added.clientSends[0].payload[bahamut::protocol::map::kFriendlistIdSize] == 1), "FriendlistAdded should mark an online friend online");
    BAHAMUT_REQUIRE((added.clientSends.size() == 2 && ReadUInt64At(added.clientSends[1].payload, entryOffset) == registry.GetSession(0x100)->friendlistEntries[0].id && ReadUInt64At(added.clientSends[1].payload, entryOffset + 8) == 1), "the follow-up FriendStatus should carry the friend id and online flag");
    BAHAMUT_REQUIRE((online.Succeeded() && online.clientSends.size() == 1 && ReadUInt32At(online.clientSends[0].payload, bahamut::protocol::map::kFriendStatusCountOffset) == 1 && ReadUInt64At(online.clientSends[0].payload, entryOffset + 8) == 1), "a status request should report the online friend");
    BAHAMUT_REQUIRE(ended.Succeeded(), "the friend's session should end");
    BAHAMUT_REQUIRE((offline.Succeeded() && offline.clientSends.size() == 1 && ReadUInt64At(offline.clientSends[0].payload, entryOffset) == registry.GetSession(0x100)->friendlistEntries[0].id && ReadUInt64At(offline.clientSends[0].payload, entryOffset + 8) == 0), "a status request after logout should report the friend offline");
}

TEST_CASE("Remove friendlist removes name and sends response", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    auto                                        socialTarget0 = MakeSocialTarget(characterFixture, "Friend Target", 266241);
    bahamut::map::ZoneRegistry                  zoneRegistry  = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> add =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::AddFriendlist,
            "Friend Target");
    std::optional<bahamut::protocol::SubPacket> remove =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::RemoveFriendlist,
            "Friend Target");

    BAHAMUT_REQUIRE((add.has_value() && remove.has_value()), "remove friendlist setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    bahamut::map::MapSessionPlan addPlan = CompleteFriendPresence(registry, registry.ApplyAddFriendlist(*add));
    BAHAMUT_REQUIRE((beginPlan.Succeeded() && addPlan.Succeeded()), "remove friendlist setup should add entry");

    bahamut::map::MapSessionPlan    plan    = registry.ApplyRemoveFriendlist(*remove);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "remove friendlist should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "remove friendlist should send one response packet");

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::RemoveFriendlistRequested, "remove friendlist should report action");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::FriendlistRemoved), "remove friendlist should send FriendlistRemoved packet");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[0] == 1, "remove friendlist response should report success");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[1] == 'F', "remove friendlist response should echo name");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFriendlistName == "Friend Target"), "remove friendlist should store last friendlist name");
    BAHAMUT_REQUIRE((session != nullptr && session->friendlistEntries.empty()), "remove friendlist should remove friendlist entry");
}

TEST_CASE("Friendlist request sends session list", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    auto                                        socialTarget0 = MakeSocialTarget(characterFixture, "First", 266241);
    auto                                        socialTarget1 = MakeSocialTarget(characterFixture, "Second", 266242);
    bahamut::map::ZoneRegistry                  zoneRegistry  = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> addFirst =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::AddFriendlist,
            "First");
    std::optional<bahamut::protocol::SubPacket> addSecond =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::AddFriendlist,
            "Second");
    std::optional<bahamut::protocol::SubPacket> request = BuildFriendlistRequestPacket(0x100);

    BAHAMUT_REQUIRE((addFirst.has_value() && addSecond.has_value() && request.has_value()), "friendlist request setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    bahamut::map::MapSessionPlan firstPlan  = CompleteFriendPresence(registry, registry.ApplyAddFriendlist(*addFirst));
    bahamut::map::MapSessionPlan secondPlan = CompleteFriendPresence(registry, registry.ApplyAddFriendlist(*addSecond));
    BAHAMUT_REQUIRE((beginPlan.Succeeded() && firstPlan.Succeeded() && secondPlan.Succeeded()), "friendlist request setup should add entries");

    bahamut::map::MapSessionPlan    plan             = registry.ApplyFriendlistRequest(*request);
    const bahamut::map::MapSession* session          = registry.GetSession(0x100);
    const std::size_t               countOffset      = bahamut::protocol::map::kSendFriendlistCountOffset;
    const std::size_t               entriesOffset    = bahamut::protocol::map::kSendFriendlistEntriesOffset;
    const std::size_t               firstIdOffset    = entriesOffset + bahamut::protocol::map::kSocialNameSize;
    const std::size_t               secondNameOffset = firstIdOffset + bahamut::protocol::map::kFriendlistIdSize;
    const std::size_t               secondIdOffset   = secondNameOffset + bahamut::protocol::map::kSocialNameSize;

    BAHAMUT_REQUIRE(plan.Succeeded(), "friendlist request should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "friendlist request should send one response packet");

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::FriendlistRequested, "friendlist request should report action");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::SendFriendlist), "friendlist request should send SendFriendlist packet");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[countOffset] == 2, "friendlist request should include entry count");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[entriesOffset] == 'F', "friendlist request should include first entry");
    BAHAMUT_REQUIRE(ReadUInt64At(plan.clientSends[0].payload, firstIdOffset) == session->friendlistEntries[0].id, "friendlist request should include first entry id");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[secondNameOffset] == 'S', "friendlist request should include second entry");
    BAHAMUT_REQUIRE(ReadUInt64At(plan.clientSends[0].payload, secondIdOffset) == session->friendlistEntries[1].id, "friendlist request should include second entry id");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFriendlistResponseCount == 2), "friendlist request should store response count");
}

TEST_CASE("Friendlist request uses placeholder when empty", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request = BuildFriendlistRequestPacket(0x100);

    BAHAMUT_REQUIRE(request.has_value(), "empty friendlist request setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "empty friendlist setup should start loaded session");

    bahamut::map::MapSessionPlan    plan          = registry.ApplyFriendlistRequest(*request);
    const bahamut::map::MapSession* session       = registry.GetSession(0x100);
    const std::size_t               countOffset   = bahamut::protocol::map::kSendFriendlistCountOffset;
    const std::size_t               entriesOffset = bahamut::protocol::map::kSendFriendlistEntriesOffset;
    const std::size_t               idOffset      = entriesOffset + std::string_view("Test2").size();

    BAHAMUT_REQUIRE(plan.Succeeded(), "empty friendlist request should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "empty friendlist request should send one response packet");

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::FriendlistRequested, "empty friendlist request should report action");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::SendFriendlist), "empty friendlist request should send SendFriendlist packet");
    BAHAMUT_REQUIRE(ReadUInt32At(plan.clientSends[0].payload, countOffset) == 0, "empty friendlist request should include zero count");
    BAHAMUT_REQUIRE((plan.clientSends[0].payload[entriesOffset] == 0 && plan.clientSends[0].payload[entriesOffset + 4] == 0), "empty friendlist request should include zero-filled unused entries");
    BAHAMUT_REQUIRE(ReadUInt64At(plan.clientSends[0].payload, idOffset) == 0, "empty friendlist request should include zero-filled unused id");
    BAHAMUT_REQUIRE((session != nullptr && session->friendlistEntries.empty()), "empty friendlist placeholder should not mutate session list");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFriendlistResponseCount == 0), "empty friendlist request should store zero response count");
}

TEST_CASE("Friendlist rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> add =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::AddFriendlist,
            "Friend Target");

    BAHAMUT_REQUIRE(add.has_value(), "missing-session friendlist packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyAddFriendlist(*add);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session friendlist should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session friendlist should report missing session");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-session friendlist should not send packets");
}

TEST_CASE("Friendlist rejects missing character", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request = BuildFriendlistRequestPacket(0x100);

    BAHAMUT_REQUIRE(request.has_value(), "missing-character friendlist setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "missing-character friendlist setup should start session");

    bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "missing-character setup should keep session");
    session->character.reset();

    bahamut::map::MapSessionPlan plan = registry.ApplyFriendlistRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-character friendlist should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingCharacter, "missing-character friendlist should report missing character");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-character friendlist should not send packets");
}

TEST_CASE("Friendlist rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> add =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::AddFriendlist),
            0x100,
            {});

    BAHAMUT_REQUIRE(add.has_value(), "invalid friendlist setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid friendlist setup should start session");

    bahamut::map::MapSessionPlan plan = registry.ApplyAddFriendlist(*add);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid friendlist should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid friendlist should report invalid packet");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "invalid friendlist should not send packets");
}

TEST_CASE("Friend status request sends empty status", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request = BuildFriendStatusRequestPacket(0x100);

    BAHAMUT_REQUIRE(request.has_value(), "friend status setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "friend status setup should start loaded session");

    bahamut::map::MapSessionPlan    plan    = CompleteFriendPresence(registry, registry.ApplyFriendStatusRequest(*request));
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "friend status request should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 1, "friend status request should send one response packet");

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::FriendStatusRequested, "friend status request should report action");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::FriendStatus), "friend status request should send FriendStatus packet");
    BAHAMUT_REQUIRE(plan.clientSends[0].payload[bahamut::protocol::map::kFriendStatusCountOffset] == 0, "friend status request should preserve empty status response");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFriendStatusResponseCount == 0), "friend status request should store empty response count");
}

TEST_CASE("Friend status rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> request = BuildFriendStatusRequestPacket(0x100);

    BAHAMUT_REQUIRE(request.has_value(), "missing-session friend status packet should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyFriendStatusRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session friend status should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session friend status should report missing session");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-session friend status should not send packets");
}

TEST_CASE("Friend status rejects missing character", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request = BuildFriendStatusRequestPacket(0x100);

    BAHAMUT_REQUIRE(request.has_value(), "missing-character friend status setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "missing-character friend status setup should start session");

    bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "missing-character setup should keep session");
    session->character.reset();

    bahamut::map::MapSessionPlan plan = registry.ApplyFriendStatusRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-character friend status should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingCharacter, "missing-character friend status should report missing character");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-character friend status should not send packets");
}

TEST_CASE("Item package request sends self package", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacterWithItemPackage());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildItemPackageRequestPacket(0x100, 0x100, bahamut::map::kCharacterItemPackageNormal);

    BAHAMUT_REQUIRE(request.has_value(), "item package request setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "item package request setup should start loaded session");

    bahamut::map::MapSessionPlan plan = registry.ApplyItemPackageRequest(*request);

    BAHAMUT_REQUIRE(plan.Succeeded(), "item package request should succeed");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::SendItemPackage, "item package request should report send-package action");
    BAHAMUT_REQUIRE(plan.zoneId == 23001, "item package request should preserve session zone");
    BAHAMUT_REQUIRE(plan.clientSends.size() == 5, "item package request should send begin, package, and end packets");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[0], bahamut::protocol::MapServerOpcode::InventoryBeginChange), "item package request should start inventory change");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[1], bahamut::protocol::MapServerOpcode::InventorySetBegin), "item package request should start requested package");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[2], bahamut::protocol::MapServerOpcode::InventoryListX01), "item package request should send package item list");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[3], bahamut::protocol::MapServerOpcode::InventorySetEnd), "item package request should end requested package");
    BAHAMUT_REQUIRE(HasOpcode(plan.clientSends[4], bahamut::protocol::MapServerOpcode::InventoryEndChange), "item package request should end inventory change");
}

TEST_CASE("Item package request rejects missing session", "[map][map-session]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> request =
        BuildItemPackageRequestPacket(0x100, 0x100, bahamut::map::kCharacterItemPackageNormal);

    BAHAMUT_REQUIRE(request.has_value(), "missing-session item package request should build");

    bahamut::map::MapSessionPlan plan = registry.ApplyItemPackageRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-session item package request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingSession, "missing-session item package request should report missing session");
}

TEST_CASE("Item package request rejects missing character", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildItemPackageRequestPacket(0x100, 0x100, bahamut::map::kCharacterItemPackageNormal);

    BAHAMUT_REQUIRE(request.has_value(), "missing-character item package request setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "missing-character item package setup should start lightweight session");

    bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "missing-character setup should keep session");
    session->character.reset();

    bahamut::map::MapSessionPlan plan = registry.ApplyItemPackageRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-character item package request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingCharacter, "missing-character item package request should report missing character");
}

TEST_CASE("Item package request rejects other actor", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacterWithItemPackage());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildItemPackageRequestPacket(0x100, 0x200, bahamut::map::kCharacterItemPackageNormal);

    BAHAMUT_REQUIRE(request.has_value(), "other-actor item package request setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "other-actor item package setup should start loaded session");

    bahamut::map::MapSessionPlan plan = registry.ApplyItemPackageRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "other-actor item package request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingActor, "other-actor item package request should report missing actor");
}

TEST_CASE("Item package request rejects missing package", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacterWithItemPackage());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildItemPackageRequestPacket(0x100, 0x100, bahamut::map::kCharacterItemPackageEquipment);

    BAHAMUT_REQUIRE(request.has_value(), "missing-package item package request setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "missing-package item package setup should start loaded session");

    bahamut::map::MapSessionPlan plan = registry.ApplyItemPackageRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing-package item package request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingItemPackage, "missing-package item package request should report missing item package");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "missing-package item package request should not send client packets");
}

TEST_CASE("Item package request rejects invalid payload", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        bahamut::protocol::MakeGameMessageSubPacket(
            static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::ItemPackageRequest),
            0x100,
            {});

    BAHAMUT_REQUIRE(request.has_value(), "invalid item package request setup packets should build");

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "invalid item package setup should start lightweight session");

    bahamut::map::MapSessionPlan plan = registry.ApplyItemPackageRequest(*request);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "invalid item package request should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::InvalidPacket, "invalid item package request should report invalid packet");
}

TEST_CASE("Item package request ignores bytes after package", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacterWithItemPackage());
    bahamut::map::ZoneRegistry                  zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildItemPackageRequestPacket(0x100, 0x100, 0xAABBCC00U | bahamut::map::kCharacterItemPackageNormal);

    BAHAMUT_REQUIRE(request.has_value(), "junk-tail item package request setup packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "junk-tail item package setup should start loaded session");

    bahamut::map::MapSessionPlan plan = registry.ApplyItemPackageRequest(*request);

    BAHAMUT_REQUIRE(plan.Succeeded(), "item package request should ignore bytes after the package byte");
    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::SendItemPackage, "junk-tail item package request should send the Normal package");
}

TEST_CASE("Session begin rejects character load failure", "[map][map-session]")
{
    bahamut::map::MapSessionContainer                         registry;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    characterInterface.db.onFailure(std::string(bahamut::map::kGetCharacterCoreSql), 1);
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin begin{ 0x100, true };

    bahamut::map::MapSessionPlan plan =
        registry.ApplySessionBegin(begin, zoneRegistry);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "missing character begin should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::CharacterLoadFailed, "missing character begin should report character load failure");
    BAHAMUT_REQUIRE(plan.characterError == bahamut::map::CharacterRepositoryError::QueryFailed, "missing character begin should report load query failure");
    BAHAMUT_REQUIRE(plan.dbStatus.error == bahamut::db::DbError::QueryFailed, "missing character begin should preserve db status");
    BAHAMUT_REQUIRE(!registry.Contains(0x100), "missing character begin should not create session");
}

TEST_CASE("Session begin rejects unowned zone", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter(24002));
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry({ 23001 });
    bahamut::ipc::SessionBegin begin{ 0x100, true };

    bahamut::map::MapSessionPlan plan =
        registry.ApplySessionBegin(begin, zoneRegistry);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "unowned zone begin should fail");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::MapSessionError::MissingZone, "unowned zone begin should report missing zone");
    BAHAMUT_REQUIRE(plan.zoneId == 24002, "unowned zone begin should report missing zone id");
    BAHAMUT_REQUIRE(!registry.Contains(0x100), "unowned zone begin should not create session");
}

TEST_CASE("Session end creates zone transfer confirm", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin begin{ 0x100, true };
    bahamut::ipc::SessionEnd   end{ 0x100, MakeDestination(184) };

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "zone transfer begin setup should succeed");

    bahamut::map::MapSessionPlan plan = registry.ApplySessionEnd(end);

    BAHAMUT_REQUIRE((plan.Succeeded() && plan.send.has_value()), "session end should produce confirm packet");

    BAHAMUT_REQUIRE(plan.action == bahamut::map::MapSessionAction::SendSessionEndConfirm, "session end should send confirm");
    BAHAMUT_REQUIRE(plan.persistenceBoundary == bahamut::map::MapPersistenceBoundary::ZoneTransfer, "destination zone should mark transfer persistence");
    BAHAMUT_REQUIRE(!registry.Contains(0x100), "session end should remove map session");
    BAHAMUT_REQUIRE(plan.send->sessionId == 0x100, "confirm should preserve session id");
    BAHAMUT_REQUIRE(plan.send->destinationZone == 184, "confirm should preserve destination zone");
}

TEST_CASE("Session end creates logout confirm", "[map][map-session]")
{
    bahamut::map::MapSessionContainer    registry;
    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.emplace_back(
        bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::CharacterCore secondCharacter = MakeCharacter();
    secondCharacter.id                          = 0x200;
    characterFixtures.emplace_back(
        bahamut::test::TestChar::Create(std::move(secondCharacter)));
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin begin{ 0x200, true };
    bahamut::ipc::SessionEnd   end{ 0x200, MakeDestination(0) };

    bahamut::map::MapSessionPlan beginPlan = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "logout begin setup should succeed");

    bahamut::map::MapSessionPlan plan = registry.ApplySessionEnd(end);

    BAHAMUT_REQUIRE((plan.Succeeded() && plan.send.has_value()), "logout end should produce confirm packet");

    BAHAMUT_REQUIRE(plan.persistenceBoundary == bahamut::map::MapPersistenceBoundary::Logout, "zero destination should mark logout persistence");
    BAHAMUT_REQUIRE(!registry.Contains(0x200), "logout end should remove map session");
    BAHAMUT_REQUIRE((plan.send.has_value() && plan.send->destinationZone == 0), "logout confirm should preserve zero destination");
}

TEST_CASE("Session end preserves other session owned content state", "[map][map-session]")
{
    bahamut::map::MapSessionContainer    registry;
    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.emplace_back(
        bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::CharacterCore survivorCharacter = MakeCharacter();
    survivorCharacter.id                          = 0x200;
    characterFixtures.emplace_back(
        bahamut::test::TestChar::Create(std::move(survivorCharacter)));
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin beginEnding{ 0x100, true };
    bahamut::ipc::SessionBegin beginSurvivor{ 0x200, true };
    bahamut::ipc::SessionEnd   end{ 0x100, MakeDestination(0) };

    bahamut::map::MapSessionPlan beginEndingPlan   = registry.ApplySessionBegin(beginEnding, zoneRegistry);
    bahamut::map::MapSessionPlan beginSurvivorPlan = registry.ApplySessionBegin(beginSurvivor, zoneRegistry);
    bahamut::map::MapSession*    ending            = registry.GetSession(0x100);
    bahamut::map::MapSession*    survivor          = registry.GetSession(0x200);
    BAHAMUT_REQUIRE((beginEndingPlan.Succeeded() && beginSurvivorPlan.Succeeded()), "content-owner setup should start both sessions");
    BAHAMUT_REQUIRE((ending != nullptr && survivor != nullptr), "content-owner setup should keep both sessions");

    ending->currentContentGroupId = 0x3000000000000100ULL;
    bahamut::map::MapDirectorState endingDirector;
    endingDirector.directorId = 1;
    endingDirector.actorId    = 0x400;
    endingDirector.zoneId     = 23001;
    endingDirector.scriptPath = "director/ending";
    endingDirector.isOwned    = true;
    ending->directors.push_back(std::move(endingDirector));

    survivor->currentContentGroupId = 0x3000000000000200ULL;
    survivor->eventCoroutineWait    = bahamut::map::MapEventCoroutineWait{
        0x123,
        0x200,
        0x500,
        2,
        "survivorEvent"
    };

    bahamut::map::MapDirectorState survivorDirector;
    survivorDirector.directorId = 2;
    survivorDirector.actorId    = 0x501;
    survivorDirector.zoneId     = 23001;
    survivorDirector.scriptPath = "director/survivor";
    survivorDirector.isOwned    = true;
    survivorDirector.isStarted  = true;
    survivor->directors.push_back(std::move(survivorDirector));

    bahamut::map::MapContentGroupState survivorGroup;
    survivorGroup.groupId         = survivor->currentContentGroupId;
    survivorGroup.ownerSessionId  = 0x200;
    survivorGroup.directorActorId = 0x501;
    survivorGroup.memberActorIds  = { 0x200 };
    survivorGroup.isStarted       = true;
    survivor->contentGroups.push_back(std::move(survivorGroup));

    bahamut::map::MapContentAreaState survivorArea;
    survivorArea.contentAreaId   = 2;
    survivorArea.ownerSessionId  = 0x200;
    survivorArea.starterActorId  = 0x200;
    survivorArea.parentZoneId    = 23001;
    survivorArea.directorActorId = 0x501;
    survivorArea.areaClassPath   = "PrivateAreaContent";
    survivorArea.contentScript   = "content/survivor";
    survivorArea.areaName        = "survivorArea";
    survivorArea.directorPath    = "director/survivor";
    survivor->contentAreas.push_back(std::move(survivorArea));

    bahamut::map::MapSessionPlan    plan      = registry.ApplySessionEnd(end);
    const bahamut::map::MapSession* preserved = registry.GetSession(0x200);

    BAHAMUT_REQUIRE(plan.Succeeded(), "content-owner session end should succeed");
    BAHAMUT_REQUIRE(plan.clientSends.empty(), "content-owner session end should not emit cleanup client packets");
    BAHAMUT_REQUIRE(!registry.Contains(0x100), "content-owner session end should remove selected session");
    BAHAMUT_REQUIRE(preserved != nullptr, "content-owner session end should keep other active session");
    BAHAMUT_REQUIRE(preserved->currentContentGroupId == 0x3000000000000200ULL, "content-owner session end should preserve other content group id");
    BAHAMUT_REQUIRE((preserved->eventCoroutineWait.has_value() && preserved->eventCoroutineWait->eventName == "survivorEvent"), "content-owner session end should preserve other event wait");
    BAHAMUT_REQUIRE((preserved->directors.size() == 1 && preserved->directors[0].scriptPath == "director/survivor"), "content-owner session end should preserve other director");
    BAHAMUT_REQUIRE((preserved->contentGroups.size() == 1 && preserved->contentGroups[0].ownerSessionId == 0x200), "content-owner session end should preserve other content group");
    BAHAMUT_REQUIRE((preserved->contentAreas.size() == 1 && preserved->contentAreas[0].ownerSessionId == 0x200), "content-owner session end should preserve other content area");
}

TEST_CASE("Session end carries play time timestamp", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin begin{ 0x100, true };
    bahamut::ipc::SessionEnd   end{ 0x100, MakeDestination(0) };

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "playtime timestamp begin should succeed");
    BAHAMUT_REQUIRE(session != nullptr, "playtime timestamp begin should keep session");

    session->playTimeLastUpdateSeconds = 500;

    bahamut::map::MapSessionPlan plan = registry.ApplySessionEnd(end);

    BAHAMUT_REQUIRE(plan.Succeeded(), "playtime timestamp end should succeed");
    BAHAMUT_REQUIRE(plan.persistenceCharacter.has_value(), "playtime timestamp end should carry persistence character");
    BAHAMUT_REQUIRE((plan.playTimeLastUpdateSeconds.has_value() && *plan.playTimeLastUpdateSeconds == 500), "playtime timestamp end should carry last update seconds");
}

TEST_CASE("Session end leaves play time unavailable when unset", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin begin{ 0x100, true };
    bahamut::ipc::SessionEnd   end{ 0x100, MakeDestination(0) };

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "playtime unavailable begin should succeed");

    bahamut::map::MapSessionPlan plan = registry.ApplySessionEnd(end);

    BAHAMUT_REQUIRE(plan.Succeeded(), "playtime unavailable end should succeed");
    BAHAMUT_REQUIRE(plan.persistenceCharacter.has_value(), "playtime unavailable end should carry persistence character");
    BAHAMUT_REQUIRE(!plan.playTimeLastUpdateSeconds.has_value(), "playtime unavailable end should not invent last update seconds");
}

TEST_CASE("Unknown session end confirms the session is not held", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::ipc::SessionEnd          end{ 0x100, MakeDestination(184), 77 };

    bahamut::map::MapSessionPlan plan = registry.ApplySessionEnd(end);
    BAHAMUT_REQUIRE((plan.Succeeded() && plan.send.has_value()), "unknown session end should confirm no writer is held");
    const bahamut::ipc::SessionEndConfirm* confirm = &*plan.send;
    BAHAMUT_REQUIRE((confirm != nullptr && confirm->sessionId == end.sessionId && confirm->errorCode == 0 && confirm->destinationZone == 184 && confirm->worldRegistrationGeneration == 77), "not-held confirmation should echo the character, destination and generation");
}

TEST_CASE("Hydrate active quests from character populates entries", "[map][map-session]")
{
    bahamut::map::MapSession             session;
    bahamut::map::CharacterCore          character = MakeCharacter();
    bahamut::map::CharacterScenarioQuest q1;
    q1.questId      = 110001;
    q1.currentPhase = 5;
    bahamut::map::CharacterScenarioQuest q2;
    q2.questId      = 110011;
    q2.currentPhase = 0;
    character.scenarioQuests.push_back(q1);
    character.scenarioQuests.push_back(q2);
    session.character = character;

    bahamut::map::HydrateActiveQuestsFromCharacter(session);

    BAHAMUT_REQUIRE(session.activeQuests.size() == 2, "hydrate should add one Quest per non-zero scenarioQuest row");
    BAHAMUT_REQUIRE(session.activeQuests.contains(110001), "hydrate should key by questId");
    BAHAMUT_REQUIRE(session.activeQuests.at(110001).sequence == 5, "hydrate should carry currentPhase as sequence");
    BAHAMUT_REQUIRE(session.activeQuests.at(110001).actorId == (bahamut::map::kQuestActorIdPrefix | 110001U), "hydrate should derive actorId via QuestActorIdFromId");
    BAHAMUT_REQUIRE(session.activeQuests.contains(110011), "second row should also hydrate");
}

TEST_CASE("Hydrate active quests clears previous state", "[map][map-session]")
{
    bahamut::map::MapSession session;
    bahamut::map::Quest      stale;
    stale.questId = 999;
    stale.actorId = bahamut::map::QuestActorIdFromId(999);
    session.activeQuests.emplace(999U, std::move(stale));

    bahamut::map::CharacterCore          character = MakeCharacter();
    bahamut::map::CharacterScenarioQuest q1;
    q1.questId      = 110002;
    q1.currentPhase = 1;
    character.scenarioQuests.push_back(q1);
    session.character = character;

    bahamut::map::HydrateActiveQuestsFromCharacter(session);

    BAHAMUT_REQUIRE(!session.activeQuests.contains(999), "hydrate should wipe previously stored quests");
    BAHAMUT_REQUIRE(session.activeQuests.contains(110002), "hydrate should insert the new quest");
    BAHAMUT_REQUIRE(session.activeQuests.size() == 1, "hydrate should not preserve stale entries");
}

TEST_CASE("Hydrate active quests skips zero quest ids", "[map][map-session]")
{
    bahamut::map::MapSession             session;
    bahamut::map::CharacterCore          character = MakeCharacter();
    bahamut::map::CharacterScenarioQuest empty;
    empty.questId      = 0;
    empty.currentPhase = 0;
    bahamut::map::CharacterScenarioQuest q1;
    q1.questId      = 110003;
    q1.currentPhase = 0;
    character.scenarioQuests.push_back(empty);
    character.scenarioQuests.push_back(q1);
    session.character = character;

    bahamut::map::HydrateActiveQuestsFromCharacter(session);

    BAHAMUT_REQUIRE(session.activeQuests.size() == 1, "hydrate should ignore zero-id rows");
    BAHAMUT_REQUIRE(session.activeQuests.contains(110003), "non-zero row should hydrate");
    BAHAMUT_REQUIRE(!session.activeQuests.contains(0), "zero-id row should be skipped");
}

TEST_CASE("Hydrate active quests with no character clears the map", "[map][map-session]")
{
    bahamut::map::MapSession session;
    bahamut::map::Quest      stale;
    stale.questId = 42;
    session.activeQuests.emplace(42U, std::move(stale));

    bahamut::map::HydrateActiveQuestsFromCharacter(session);

    BAHAMUT_REQUIRE(session.activeQuests.empty(), "hydrate without character should clear the map");
}

TEST_CASE("Find quest by id returns entry", "[map][map-session]")
{
    bahamut::map::MapSession session;
    bahamut::map::Quest      quest;
    quest.questId  = 110004;
    quest.actorId  = bahamut::map::QuestActorIdFromId(110004);
    quest.sequence = 3;
    session.activeQuests.emplace(110004U, std::move(quest));

    bahamut::map::Quest*       found = bahamut::map::FindQuestById(session, 110004);
    const bahamut::map::Quest* foundConst =
        bahamut::map::FindQuestById(static_cast<const bahamut::map::MapSession&>(session), 110004);

    BAHAMUT_REQUIRE(found != nullptr, "FindQuestById should find an existing quest");
    BAHAMUT_REQUIRE(found->sequence == 3, "FindQuestById should return the same entry");
    BAHAMUT_REQUIRE(foundConst != nullptr, "const overload should find the same entry");
    BAHAMUT_REQUIRE(bahamut::map::FindQuestById(session, 110099) == nullptr, "FindQuestById should return nullptr for missing quests");
}

TEST_CASE("Party sync disband arm stays live during content boundary", "[map][map-session]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin begin{ 0x100, true };

    bahamut::map::MapSessionPlan setup = registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(setup.Succeeded(), "partysync disband setup should succeed");

    bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "partysync disband setup should create a session");

    constexpr std::uint64_t kGroupId              = 0x9000000000000042ULL;
    session->currentParty                         = bahamut::map::MapPartyState{};
    session->currentParty->groupId                = kGroupId;
    session->currentParty->ownerActorId           = 0x100;
    session->currentParty->memberActorIds         = { 0x100, 0x4608000B };
    session->currentParty->isLocalContentBoundary = true;
    session->currentParty->hasBeenProjected       = true;

    bahamut::ipc::PartySync disband;
    disband.sessionId    = 0x100;
    disband.partyGroupId = kGroupId;
    disband.ownerActorId = 0x100;

    bahamut::map::MapSessionPlan plan = registry.ApplyPartySync(disband);
    session                           = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(plan.Succeeded(), "party disband sync should process");
    BAHAMUT_REQUIRE((session != nullptr && !session->currentParty.has_value()), "the disband arm must clear currentParty even while isLocalContentBoundary was set (regression: wholesale content-boundary skip)");
}

} // namespace

TEST_CASE("Fresh player sessions select the configured foot or mount base", "[map][session][player-speed][map-session]")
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

    for (const bool zeroFoot : { false, true })
    {
        auto settings       = restore.previous;
        settings.baseSpeed  = zeroFoot ? 0.0 : 100.0;
        settings.mountSpeed = 120.0;
        SetActiveMapSettings(settings);
        auto zone           = MakeZoneRegistry().Zones().front();
        zone.canRideChocobo = true;
        ZoneRegistry zones;
        static_cast<void>(zones.AddZone(std::move(zone)));
        for (const bool rental : { false, true })
        {
            for (const bool isLogin : { true, false })
            {
                CAPTURE(zeroFoot, rental, isLogin);
                auto seed       = MakeCharacter();
                seed.actorState = 0U;
                bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(seed);
                if (rental)
                {
                    REQUIRE(StartChocoboRental(seed, 10U, static_cast<std::uint32_t>(std::time(nullptr))).Succeeded());
                }
                MapSessionContainer registry;
                REQUIRE(registry.ApplySessionBegin({ 0x100U, isLogin }, zones).Succeeded());
                const auto* session = registry.GetSession(0x100U);
                REQUIRE(session != nullptr);
                const bool mounted = rental && !isLogin;
                CHECK(session->speedProfile.stop == 0.0F);
                CHECK(session->speedProfile.walk == (mounted ? 4.8F : (zeroFoot ? 0.0F : 4.0F)));
                CHECK(session->speedProfile.run == (mounted ? 12.0F : (zeroFoot ? 0.0F : 10.0F)));
                CHECK(session->speedProfile.active == (mounted ? 12.0F : (zeroFoot ? 0.0F : 10.0F)));
                CHECK_FALSE(session->speedProfile.absoluteSpeed.has_value());
                CHECK(session->speedMultiplier == 1.0F);
            }
        }
    }
}

TEST_CASE("Pending repositions reject stale position samples before session writes", "[map][session][map-session]")
{
    using namespace bahamut::map;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    MapSessionContainer                                       registry;
    const ZoneRegistry                                        zones = MakeZoneRegistry();
    REQUIRE(registry.ApplySessionBegin({ 0x100U, true }, zones).Succeeded());
    MapSession* session = registry.GetSession(0x100U);
    REQUIRE(session != nullptr);
    REQUIRE(session->character.has_value());
    session->updatesLocked           = false;
    session->positionUpdateTimestamp = 0x55U;
    session->moveState               = 1U;
    session->character->position     = { 11.000, 12.000, 13.000, 0.500 };
    session->pendingReposition       = MapSessionPendingReposition{
        session->zoneId, 1.000, 2.000, 3.000, 11.000, 12.000, 13.000, std::numeric_limits<std::uint64_t>::max()
    };
    const MapSessionPendingReposition pending         = *session->pendingReposition;
    auto                              sample          = BuildPositionUpdatePacket(0x100U, 2.000F, 3.000F, 4.000F, 1.500F, 2U);
    bool                              rejected        = true;
    bool                              destinationSide = false;

    SECTION("a source-side sample changes no movement state or deadline")
    {
    }
    SECTION("an equidistant sample is rejected")
    {
        sample = BuildPositionUpdatePacket(0x100U, 6.000F, 7.000F, 8.000F, 1.500F, 2U);
    }
    SECTION("the first destination-side sample confirms the move")
    {
        sample          = BuildPositionUpdatePacket(0x100U, 10.000F, 11.000F, 12.000F, 1.500F, 2U);
        rejected        = false;
        destinationSide = true;
    }
    SECTION("an expired record is cleared")
    {
        session->pendingReposition->expiresAtMillis = 1U;
        rejected                                    = false;
    }
    SECTION("a different session zone clears the record")
    {
        session->zoneId = pending.zoneId + 1U;
        rejected        = false;
    }

    REQUIRE(sample.has_value());
    const MapSessionPlan result = registry.ApplyPositionUpdate(*sample);
    REQUIRE(result.Succeeded());
    CHECK(result.zoneId == session->zoneId);
    if (rejected)
    {
        CHECK(result.action == MapSessionAction::PositionRejected);
        CHECK(session->positionUpdateTimestamp == 0x55U);
        CHECK(session->moveState == 1U);
        CHECK(session->character->position.x == 11.000);
        CHECK(session->character->position.y == 12.000);
        CHECK(session->character->position.z == 13.000);
        CHECK(session->character->position.rotation == 0.500);
        REQUIRE(session->pendingReposition.has_value());
        CHECK(session->pendingReposition->zoneId == pending.zoneId);
        CHECK(session->pendingReposition->sourceX == pending.sourceX);
        CHECK(session->pendingReposition->sourceY == pending.sourceY);
        CHECK(session->pendingReposition->sourceZ == pending.sourceZ);
        CHECK(session->pendingReposition->destinationX == pending.destinationX);
        CHECK(session->pendingReposition->destinationY == pending.destinationY);
        CHECK(session->pendingReposition->destinationZ == pending.destinationZ);
        CHECK(session->pendingReposition->expiresAtMillis == pending.expiresAtMillis);
        CHECK(registry.ApplyPositionUpdate(*sample).action == MapSessionAction::PositionRejected);
        REQUIRE(session->pendingReposition.has_value());
        CHECK(session->pendingReposition->expiresAtMillis == pending.expiresAtMillis);
    }
    else
    {
        CHECK(result.action == MapSessionAction::PositionUpdated);
        CHECK(session->positionUpdateTimestamp == 0x1122334455667788ULL);
        CHECK(session->moveState == 2U);
        CHECK(session->character->position.rotation == 1.500);
        CHECK_FALSE(session->pendingReposition.has_value());
        if (destinationSide)
        {
            CHECK(session->character->position.x == 10.000);
            CHECK(session->character->position.y == 11.000);
            CHECK(session->character->position.z == 12.000);
        }
        else
        {
            CHECK(session->character->position.x == 2.000);
            CHECK(session->character->position.y == 3.000);
            CHECK(session->character->position.z == 4.000);
        }
        const auto sourceSample = BuildPositionUpdatePacket(0x100U, 1.000F, 2.000F, 3.000F, 0.250F, 3U);
        REQUIRE(sourceSample.has_value());
        CHECK(registry.ApplyPositionUpdate(*sourceSample).action == MapSessionAction::PositionUpdated);
        CHECK(session->character->position.x == 1.000);
        CHECK(session->character->position.y == 2.000);
        CHECK(session->character->position.z == 3.000);
        CHECK(session->character->position.rotation == 0.250);
        CHECK(session->moveState == 3U);
    }
}

TEST_CASE("Obsolete events do not mutate sessions", "[map][map-session]")
{
    using namespace bahamut::map;
    MapSessionContainer registry;
    auto                fixture = bahamut::test::TestChar::Create(MakeCharacter());
    auto                zones   = MakeZoneRegistry();
    REQUIRE(registry.ApplySessionBegin({ 0x100, true }, zones).Succeeded());
    auto* session = registry.GetSession(0x100);
    REQUIRE(session != nullptr);
    session->currentEventOwner     = 0x300;
    session->currentEventName      = "existingEvent";
    session->currentEventLuaParams = { 0x0F };
    for (const std::uint32_t id : { 29902U, 29910U, 29917U, 29918U })
    {
        for (const std::uint32_t prefix : { 0U, 0xA0F00000U })
        {
            CAPTURE(id, prefix);
            const auto packet = BuildEventStartPacket(
                0x100, 0x200, prefix | id, 0x400, 0x500, 2, "commandDefault", { 0x0F });
            REQUIRE(packet.has_value());
            const auto result = registry.ApplyEventStart(*packet);
            CHECK(result.error == MapSessionError::InvalidPacket);
            CHECK(result.runtimeIntents.empty());
            CHECK(result.clientSends.empty());
            CHECK(session->currentEventOwner == 0x300);
            CHECK(session->currentEventName == "existingEvent");
            CHECK(session->currentEventLuaParams == std::vector<std::uint8_t>{ 0x0F });
            CHECK(session->currentEventTriggerActor == 0);
            CHECK(session->currentEventServerCodes == 0);
        }
    }
}

namespace
{

void TestRestoreQuarantinesUnsafeHotbarRows()
{
    using namespace bahamut::map;
    using bahamut::db::testing::Row;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(MakeCharacter());
    const auto                                                row = [](std::int64_t slot, std::uint64_t commandId, std::uint32_t recast = 0U)
    {
        return Row{ slot, commandId, std::uint64_t(recast) };
    };
    dbInterface.db.onSelect(std::string(kGetCharacterHotbarSql),
                            { "hotbar_slot", "command_id", "recast_time" },
                            { row(0, 27150U, 123U),
                              row(-1, 27313U),
                              row(30, 27313U),
                              row(65536, 27313U),
                              row(1, 0U),
                              row(2, 0x12340000U | 27313U),
                              row(3, 0x100000000ULL | 27313U),
                              row(5, 29493U, 77U),
                              row(6, 29902U),
                              row(7, 29046U),
                              row(8, kCharacterHotbarCommandPrefix | 29047U),
                              row(10, 29910U),
                              row(11, 29917U),
                              row(12, 29918U),
                              Row{ std::int64_t(13), std::uint64_t(27313U), std::monostate{} },
                              Row{ std::int64_t(9), std::monostate{}, std::uint64_t(0) },
                              row(29, kCharacterHotbarCommandPrefix | 27348U, 456U) });

    const auto restored = LoadCharacterCore(0x100);
    REQUIRE(restored.Succeeded());
    REQUIRE(restored.character.has_value());
    const auto& hotbar = restored.character->hotbar;
    CHECK(hotbar.classId == bahamut::ClassId::Thm);
    // Client-only acquirable commands have no action owner but remain restorable.
    REQUIRE(hotbar.entries.size() == 3U);
    CHECK(hotbar.entries[0].hotbarSlot == 0U);
    CHECK(hotbar.entries[0].commandId == 27150U);
    CHECK(hotbar.entries[0].recastTime == 123U);
    CHECK(hotbar.entries[1].hotbarSlot == 5U);
    CHECK(hotbar.entries[1].commandId == 29493U);
    CHECK(hotbar.entries[1].recastTime == 77U);
    CHECK(hotbar.entries[2].hotbarSlot == 29U);
    CHECK(hotbar.entries[2].commandId == 27348U);
    CHECK(hotbar.entries[2].recastTime == 456U);
    CHECK(dbInterface.db.callsMatching(kEquipCharacterHotbarSql).empty());
}

} // namespace

TEST_CASE("Unsafe hotbar rows are quarantined", "[map][session][hotbar][map-session]")
{
    TestRestoreQuarantinesUnsafeHotbarRows();
}

TEST_CASE("Map stale World End is inert before callback trade and persistence", "[map][session][map-session]")
{
    using namespace bahamut::map;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(MakeCharacter());
    auto                                                      other = MakeCharacter();
    other.id                                                        = 0x200;
    dbInterface.db.AddCharacter(std::move(other));
    auto                    zones = MakeZoneRegistry();
    MapSessionContainer     registry;
    constexpr std::uint64_t oldWorld     = 0x100000001ULL;
    constexpr std::uint64_t currentWorld = 0x100000002ULL;
    bahamut::ipc::PeerNonce peerNonce{};
    peerNonce[0] = 1;
    const bahamut::ipc::IpcScope oldScope{ bahamut::ipc::MessageScope::Session, 0x100, oldWorld, 1, peerNonce };
    const bahamut::ipc::IpcScope currentScope{ bahamut::ipc::MessageScope::Session, 0x100, currentWorld, 2, peerNonce };
    REQUIRE(registry.ApplySessionBegin({ 0x100, true, 0, oldWorld }, zones, {}, oldScope).Succeeded());
    const auto  oldLocal = registry.GetSession(0x100)->registrationGeneration;
    std::size_t replaced = 0;
    REQUIRE(registry.ApplySessionBegin({ 0x100, true, 0, currentWorld }, zones, [&replaced](const MapSession&)
                                       {
                                           ++replaced;
                                       },
                                       currentScope)
                .Succeeded());
    CHECK(replaced == 1);
    REQUIRE(registry.ApplySessionBegin({ 0x200, true }, zones).Succeeded());
    auto* current = registry.GetSession(0x100);
    auto* peer    = registry.GetSession(0x200);
    REQUIRE(current != nullptr);
    REQUIRE(peer != nullptr);
    const auto currentLocal = current->registrationGeneration;
    CHECK(currentLocal > oldLocal);
    CHECK(currentLocal != currentWorld);
    CHECK(current->worldRegistrationGeneration == currentWorld);
    current->playTimeLastUpdateSeconds = 40;
    MapTradeTransactionState currentTrade;
    currentTrade.relationGroupId    = 77;
    currentTrade.otherTraderActorId = 0x200;
    current->activeTradeTransaction = currentTrade;
    MapTradeTransactionState peerTrade;
    peerTrade.relationGroupId      = 77;
    peerTrade.otherTraderActorId   = 0x100;
    peerTrade.otherTraderIsTrading = true;
    peerTrade.otherTraderAccepted  = true;
    peer->activeTradeTransaction   = peerTrade;
    const auto  positionBefore     = current->character->position;
    const auto  destinationBefore  = current->character->destinationZoneId;
    std::size_t callbacks          = 0;
    const auto  stale              = registry.ApplySessionEnd({ 0x100, MakeDestination(184), oldWorld }, [&callbacks](const MapSession&)
                                                              {
                                                    ++callbacks;
                                                              },
                                                              oldScope);
    CHECK(stale.Succeeded());
    CHECK(stale.action == MapSessionAction::None);
    CHECK(stale.persistenceBoundary == MapPersistenceBoundary::None);
    CHECK_FALSE(stale.persistenceCharacter.has_value());
    CHECK_FALSE(stale.send.has_value());
    CHECK((stale.clientSends.empty() && stale.backendSends.empty() && stale.runtimeIntents.empty()));
    CHECK(callbacks == 0);
    REQUIRE(registry.GetSession(0x100) != nullptr);
    CHECK(current->worldRegistrationGeneration == currentWorld);
    CHECK(current->registrationGeneration == currentLocal);
    CHECK(current->character->destinationZoneId == destinationBefore);
    CHECK(current->character->position.x == positionBefore.x);
    CHECK(current->playTimeLastUpdateSeconds == 40);
    REQUIRE(current->activeTradeTransaction.has_value());
    CHECK(current->activeTradeTransaction->relationGroupId == 77);
    REQUIRE(peer->activeTradeTransaction.has_value());
    CHECK(peer->activeTradeTransaction->otherTraderIsTrading);
    CHECK(peer->activeTradeTransaction->otherTraderAccepted);

    auto oldAttachment                 = currentScope;
    oldAttachment.attachmentGeneration = 1;
    const auto wrongAttachment         = registry.ApplySessionEnd({ 0x100, MakeDestination(184), currentWorld }, [&callbacks](const MapSession&)
                                                                  {
                                                              ++callbacks;
                                                                  },
                                                                  oldAttachment);
    CHECK(wrongAttachment.action == MapSessionAction::None);
    CHECK(callbacks == 0);
    CHECK(current->ipcScope == currentScope);
    CHECK(peer->activeTradeTransaction->otherTraderAccepted);
    const auto accepted = registry.ApplySessionEnd({ 0x100, MakeDestination(184), currentWorld }, [&callbacks](const MapSession&)
                                                   {
                                                       ++callbacks;
                                                   },
                                                   currentScope);
    CHECK(callbacks == 1);
    CHECK_FALSE(registry.Contains(0x100));
    CHECK(accepted.scope == currentScope);
    CHECK(accepted.action == MapSessionAction::SendSessionEndConfirm);
    CHECK(accepted.persistenceBoundary == MapPersistenceBoundary::ZoneTransfer);
    REQUIRE(accepted.persistenceCharacter.has_value());
    CHECK(accepted.persistenceCharacter->destinationZoneId == 184);
    CHECK(accepted.playTimeLastUpdateSeconds == 40);
    CHECK(accepted.positionPersistenceRegistrationGeneration == currentLocal);
    REQUIRE(accepted.send.has_value());
    CHECK(accepted.send->worldRegistrationGeneration == currentWorld);
    CHECK_FALSE(peer->activeTradeTransaction->otherTraderIsTrading);
    CHECK_FALSE(peer->activeTradeTransaction->otherTraderAccepted);
}

TEST_CASE("Failed replacement Begin preserves the current Map World identity", "[map][session][map-session]")
{
    using namespace bahamut::map;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(MakeCharacter());
    auto                                                      zones = MakeZoneRegistry();
    MapSessionContainer                                       registry;
    constexpr std::uint64_t                                   oldWorld = 0x100000001ULL;
    bahamut::ipc::PeerNonce                                   peerNonce{};
    peerNonce[0] = 1;
    const bahamut::ipc::IpcScope oldScope{ bahamut::ipc::MessageScope::Session, 0x100, oldWorld, 1, peerNonce };
    const bahamut::ipc::IpcScope failedScope{ bahamut::ipc::MessageScope::Session, 0x100, oldWorld + 1, 2, peerNonce };
    REQUIRE(registry.ApplySessionBegin({ 0x100, true, 0, oldWorld }, zones, {}, oldScope).Succeeded());
    const auto local = registry.GetSession(0x100)->registrationGeneration;
    SECTION("core query fails")
    {
        dbInterface.db.onFailure(std::string(kGetCharacterCoreSql), 1);
    }
    SECTION("jail query fails")
    {
        dbInterface.db.onFailure(std::string(kGetCharacterJailSql), 1);
    }
    SECTION("the loaded zone is not owned")
    {
        zones = MakeZoneRegistry({ 24002 });
    }
    std::size_t replaced = 0;
    const auto  failed   = registry.ApplySessionBegin({ 0x100, true, 0, oldWorld + 1 }, zones, [&replaced](const MapSession&)
                                                      {
                                                       ++replaced;
                                                      },
                                                      failedScope);
    CHECK_FALSE(failed.Succeeded());
    CHECK(failed.scope == failedScope);
    CHECK(registry.GetSession(0x100)->ipcScope == oldScope);
    CHECK(replaced == 0);
    REQUIRE(registry.GetSession(0x100) != nullptr);
    CHECK(registry.GetSession(0x100)->worldRegistrationGeneration == oldWorld);
    CHECK(registry.GetSession(0x100)->registrationGeneration == local);
    CHECK(registry.GetSession(0x100)->zoneId == 23001);
}

TEST_CASE("Map direct zero identities compare exactly without a mismatch bypass", "[map][session][map-session]")
{
    using namespace bahamut::map;
    auto                fixture = bahamut::test::TestChar::Create(MakeCharacter());
    auto                zones   = MakeZoneRegistry();
    MapSessionContainer registry;
    REQUIRE(registry.ApplySessionBegin({ 0x100, true }, zones).Succeeded());
    const auto nonzeroAgainstZero = registry.ApplySessionEnd({ 0x100, MakeDestination(0), 9 });
    CHECK(nonzeroAgainstZero.action == MapSessionAction::None);
    CHECK_FALSE(nonzeroAgainstZero.send.has_value());
    REQUIRE(registry.Contains(0x100));
    const auto zeroPair = registry.ApplySessionEnd({ 0x100, MakeDestination(0) });
    REQUIRE(zeroPair.send.has_value());
    CHECK(zeroPair.send->worldRegistrationGeneration == 0);
    CHECK_FALSE(registry.Contains(0x100));
    REQUIRE(registry.ApplySessionBegin({ 0x100, true, 0, 9 }, zones).Succeeded());
    const auto zeroAgainstNonzero = registry.ApplySessionEnd({ 0x100, MakeDestination(0) });
    CHECK(zeroAgainstNonzero.action == MapSessionAction::None);
    CHECK_FALSE(zeroAgainstNonzero.send.has_value());
    REQUIRE(registry.Contains(0x100));
    const auto nonzeroPair = registry.ApplySessionEnd({ 0x100, MakeDestination(0), 9 });
    REQUIRE(nonzeroPair.send.has_value());
    CHECK(nonzeroPair.send->worldRegistrationGeneration == 9);
    CHECK_FALSE(registry.Contains(0x100));
}

TEST_CASE("Map registry End refuses pending medicine before snapshot and teardown", "[map][session][Tonic][medicine][map-session]")
{
    using namespace bahamut::map;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(MakeCharacter());
    auto                                                      other = MakeCharacter();
    other.id                                                        = 0x200U;
    dbInterface.db.AddCharacter(std::move(other));
    auto                    zones = MakeZoneRegistry();
    MapSessionContainer     registry;
    constexpr std::uint64_t world = 0x100000002ULL;
    REQUIRE(registry.ApplySessionBegin({ 0x100U, true, 0U, world }, zones).Succeeded());
    REQUIRE(registry.ApplySessionBegin({ 0x200U, true }, zones).Succeeded());
    auto* current = registry.GetSession(0x100U);
    auto* peer    = registry.GetSession(0x200U);
    REQUIRE(current);
    REQUIRE(peer);
    SECTION("resource save")
    {
        current->resourceMedicineSaving = true;
    }
    SECTION("resource unknown")
    {
        current->resourceMedicineInventoryUnknown = true;
    }
    SECTION("Tonic save")
    {
        current->tonicMedicineSaving = true;
    }
    SECTION("Tonic Raise pending")
    {
        current->tonicMedicineRaisePending = true;
    }
    const auto local                   = current->registrationGeneration;
    const auto position                = current->character->position;
    const auto destination             = current->character->destinationZoneId;
    current->playTimeLastUpdateSeconds = 40U;
    MapTradeTransactionState trade;
    trade.relationGroupId           = 77U;
    trade.otherTraderActorId        = 0x200U;
    current->activeTradeTransaction = trade;
    trade.otherTraderActorId        = 0x100U;
    trade.otherTraderIsTrading      = true;
    trade.otherTraderAccepted       = true;
    peer->activeTradeTransaction    = trade;
    std::size_t callbacks           = 0U;
    const auto  beforeErase         = [&](const MapSession&)
    {
        ++callbacks;
    };
    const auto stale = registry.ApplySessionEnd({ 0x100U, MakeDestination(184U), world - 1U }, beforeErase);
    CHECK(stale.Succeeded());
    CHECK(stale.action == MapSessionAction::None);
    const auto held = registry.ApplySessionEnd({ 0x100U, MakeDestination(184U), world }, beforeErase);
    CHECK_FALSE(held.Succeeded());
    CHECK(held.error == MapSessionError::CharacterLoadFailed);
    CHECK(held.characterError == CharacterRepositoryError::TransactionFailed);
    CHECK(held.dbStatus.error == bahamut::db::DbError::TransactionFailed);
    CHECK(held.action == MapSessionAction::None);
    CHECK(held.persistenceBoundary == MapPersistenceBoundary::None);
    CHECK_FALSE(held.persistenceCharacter);
    CHECK_FALSE(held.tonicStatusValidationSnapshot);
    CHECK_FALSE(held.send);
    CHECK(held.clientSends.empty());
    CHECK(held.backendSends.empty());
    CHECK(held.runtimeIntents.empty());
    CHECK(callbacks == 0U);
    REQUIRE(registry.GetSession(0x100U) == current);
    CHECK(current->registrationGeneration == local);
    CHECK(current->worldRegistrationGeneration == world);
    CHECK(current->playTimeLastUpdateSeconds == 40U);
    CHECK(current->character->destinationZoneId == destination);
    CHECK(current->character->position.x == position.x);
    CHECK(current->character->position.y == position.y);
    CHECK(current->character->position.z == position.z);
    CHECK(current->character->position.rotation == position.rotation);
    REQUIRE(current->activeTradeTransaction);
    CHECK(current->activeTradeTransaction->relationGroupId == 77U);
    REQUIRE(peer->activeTradeTransaction);
    CHECK(peer->activeTradeTransaction->otherTraderIsTrading);
    CHECK(peer->activeTradeTransaction->otherTraderAccepted);
}

TEST_CASE("Normal unknown End hands inventory to authoritative admission", "[map][session][inventory][database][map-session]")
{
    using namespace bahamut::map;
    auto character                                  = MakeCharacterWithItemPackage();
    character.playTime                              = 1U;
    character.itemPackages[0].items[0].serverItemId = 0U;
    character.itemPackages[0].items[0].quantity     = 9U;
    character.itemPackages[0].items[0].quality      = 1U;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(std::move(character));
    auto                                                      zones = MakeZoneRegistry();
    SeededMapRuntime                                          runtime(zones);
    const auto                                                sessionId = dbInterface.db.character().id;
    constexpr std::uint64_t                                   oldWorld  = 0x100000001ULL;
    constexpr std::uint64_t                                   newWorld  = oldWorld + 1U;
    BAHAMUT_REQUIRE(runtime.ProcessSessionBegin({ sessionId, true, 0U, oldWorld }).Succeeded(), "normal owner must be admitted before the fault");
    const auto login = BuildLanguageCodePacket(sessionId, 1U);
    BAHAMUT_REQUIRE(login.has_value(), "login packet must build");
    const auto loginBytes = bahamut::protocol::SerializeSubPacket(*login);
    BAHAMUT_REQUIRE(loginBytes.has_value(), "login stream must serialize");
    BAHAMUT_REQUIRE(runtime.ProcessClientPacketStream(*loginBytes).Succeeded(), "normal owner must finish login before the fault");
    auto* session = runtime.Sessions().GetSession(sessionId);
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value() && runtime.Players().Contains(sessionId)), "logged-in owner must have a character and player projection");
    const auto  generation = session->registrationGeneration;
    const auto* normal     = FindNormalItemPackage(*session->character);
    BAHAMUT_REQUIRE((normal != nullptr && normal->items.size() == 1U), "fixture must contain one normal stack");
    const auto serverItemId = normal->items[0].serverItemId;
    const auto requireStack = [&](const CharacterCore& current, std::uint32_t quantity)
    {
        const auto* package = FindNormalItemPackage(current);
        BAHAMUT_REQUIRE((package != nullptr && package->items.size() == 1U), "normal stack must remain singly owned");
        BAHAMUT_REQUIRE((package->items[0].serverItemId == serverItemId && package->items[0].itemId == 6001U && package->items[0].quality == 1U && package->items[0].quantity == quantity), "normal stack must retain identity and the expected quantity");
    };
    const auto inventoryWrites = [&]
    {
        return std::count_if(dbInterface.db.calls().begin(), dbInterface.db.calls().end(), [](const auto& call)
                             {
                                 const auto& sql = call.query;
                                 return (sql.starts_with("INSERT ") || sql.starts_with("UPDATE ") || sql.starts_with("DELETE ") || sql.starts_with("REPLACE ")) &&
                                        (sql.find("item_instances") != std::string::npos || sql.find("chara_inventory") != std::string::npos || sql.find("item_instance_") != std::string::npos);
                             });
    };
    requireStack(*session->character, 9U);
    BAHAMUT_REQUIRE(session->airshipInventoryStatus == AirshipInventoryStatus::Current, "normal owner must start with current inventory status");
    static_cast<void>(runtime.ProcessDrainPendingSends(sessionId));
    const auto writesBefore          = inventoryWrites();
    const auto quantityUpdatesBefore = dbInterface.db.callsMatching(kUpdateServerItemQuantitySql).size();
    bool       committed             = false;
    dbInterface.db.onNextCommit([&]
                                {
                                    committed           = true;
                                    const auto* current = runtime.Sessions().GetSession(sessionId);
                                    BAHAMUT_REQUIRE((current != nullptr && current->character.has_value() && current->registrationGeneration == generation), "COMMIT must retain the original owner");
                                    requireStack(*current->character, 9U);
                                    BAHAMUT_REQUIRE(runtime.ProcessDrainPendingSends(sessionId).clientSends.empty(), "COMMIT must publish no copy inventory");
                                    const auto saved = LoadCharacterCore(sessionId);
                                    BAHAMUT_REQUIRE(saved.Succeeded(), "real COMMIT must be visible before its acknowledgement is lost");
                                    requireStack(*saved.character, 6U);
                                },
                                true);
    const auto removed = runtime.Inventory().ItemPackageRemoveItem(sessionId, sessionId, kCharacterItemPackageNormal, 6001U, 3U, 1U);
    BAHAMUT_REQUIRE((committed && !removed.Succeeded() && removed.clientSends.empty()), "lost save reply must refuse the removal result without publishing it");
    session = runtime.Sessions().GetSession(sessionId);
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value() && session->registrationGeneration == generation), "unknown removal must retain its owner");
    requireStack(*session->character, 9U);
    BAHAMUT_REQUIRE(session->airshipInventoryStatus == AirshipInventoryStatus::CacheResyncRequired, "unknown removal must hold inventory status");
    BAHAMUT_REQUIRE(!session->pendingAirshipTransaction.has_value(), "normal uncertainty must not create an airship transaction");
    BAHAMUT_REQUIRE(runtime.ProcessDrainPendingSends(sessionId).clientSends.empty(), "unknown removal must queue no success publication");
    BAHAMUT_REQUIRE(inventoryWrites() == writesBefore + 1, "normal removal must issue one inventory write");

    SECTION("same-generation reload publishes once")
    {
        runtime.TickInventoryReload();
        session = runtime.Sessions().GetSession(sessionId);
        BAHAMUT_REQUIRE((session != nullptr && session->character.has_value() && session->registrationGeneration == generation && session->airshipInventoryStatus == AirshipInventoryStatus::Current), "same-generation reload must release the original hold");
        requireStack(*session->character, 6U);
        const auto recovered   = runtime.ProcessDrainPendingSends(sessionId);
        const auto countOpcode = [&](bahamut::protocol::MapServerOpcode opcode)
        {
            return std::count_if(recovered.clientSends.begin(), recovered.clientSends.end(), [opcode](const auto& packet)
                                 {
                                     return HasOpcode(packet, opcode);
                                 });
        };
        BAHAMUT_REQUIRE((recovered.error == MapRuntimeError::None && countOpcode(bahamut::protocol::MapServerOpcode::InventoryBeginChange) == 1 && countOpcode(bahamut::protocol::MapServerOpcode::InventoryEndChange) == 1), "same-generation control must publish one complete inventory resync");
        runtime.TickInventoryReload();
        BAHAMUT_REQUIRE(runtime.ProcessDrainPendingSends(sessionId).clientSends.empty(), "same-generation reload must not publish twice");
    }

    SECTION("End ends the held owner before fresh admission")
    {
        session->character->position       = CharacterPosition{ 11.0F, 22.0F, 33.0F, 0.5F };
        const auto position                = session->character->position;
        session->character->statusEffects  = { CharacterStatusEffect{ 223129U, 60000U, 7U } };
        session->playTimeLastUpdateSeconds = CurrentSecondsUtc();
        const auto positionWrites          = dbInterface.db.callsMatching(kSavePlayerPositionSql).size();
        const auto statusWrites            = dbInterface.db.callsMatching(kSavePlayerStatusEffectSql).size();
        const auto playTimeWrites          = dbInterface.db.callsMatching(kSavePlayerPlayTimeSql).size();
        const auto restWrites              = dbInterface.db.callsMatching(kSaveRestedExperienceSql).size();
        const auto ended                   = runtime.ProcessSessionEnd({ sessionId, {}, oldWorld });
        BAHAMUT_REQUIRE(ended.Succeeded(), "normal inventory uncertainty must permit normal End persistence");
        BAHAMUT_REQUIRE((!runtime.Sessions().Contains(sessionId) && !runtime.Players().Contains(sessionId)), "End must erase the old registration and player projection");
        BAHAMUT_REQUIRE(ended.clientSends.empty(), "End must not publish the held inventory");
        BAHAMUT_REQUIRE(std::any_of(ended.backendSends.begin(), ended.backendSends.end(), [&](const auto& message)
                                    {
                                        const auto* confirm = std::get_if<bahamut::ipc::SessionEndConfirm>(&message);
                                        return confirm != nullptr && confirm->sessionId == sessionId && confirm->errorCode == 0U && confirm->destinationZone == 0U && confirm->worldRegistrationGeneration == oldWorld;
                                    }),
                        "successful End must confirm the retiring World generation");
        BAHAMUT_REQUIRE((dbInterface.db.callsMatching(kSavePlayerPositionSql).size() == positionWrites + 1U && dbInterface.db.callsMatching(kSavePlayerStatusEffectSql).size() == statusWrites + 1U && dbInterface.db.callsMatching(kSavePlayerPlayTimeSql).size() == playTimeWrites + 1U && dbInterface.db.callsMatching(kSaveRestedExperienceSql).size() == restWrites + 1U), "End must retain position, status, play-time and rested EXP saves");
        BAHAMUT_REQUIRE(inventoryWrites() == writesBefore + 1, "End must not save the stale held inventory");
        const auto saved = LoadCharacterCore(sessionId);
        BAHAMUT_REQUIRE(saved.Succeeded(), "ended character must remain loadable");
        requireStack(*saved.character, 6U);
        BAHAMUT_REQUIRE((saved.character->position.x == position.x && saved.character->position.y == position.y && saved.character->position.z == position.z && saved.character->position.rotation == position.rotation && saved.character->destinationZoneId == 0U), "End must save the normal logout position");
        BAHAMUT_REQUIRE((saved.character->statusEffects.size() == 1U && saved.character->statusEffects[0].statusId == 223129U && saved.character->statusEffects[0].duration == 60000U && saved.character->statusEffects[0].magnitude == 7U), "End must save the normal status snapshot");

        const auto admissionStart = dbInterface.db.calls().size();
        const auto admitted       = runtime.ProcessSessionBegin({ sessionId, true, 0U, newWorld });
        BAHAMUT_REQUIRE((admitted.Succeeded() && admitted.clientSends.empty()), "fresh Begin must admit authoritative inventory without an old publication");
        const auto findSql = [&](std::string_view sql, std::size_t first)
        {
            auto index = first;
            while (index < dbInterface.db.calls().size() && dbInterface.db.calls()[index].query != sql)
            {
                ++index;
            }
            return index;
        };
        const auto started            = findSql("START TRANSACTION", admissionStart);
        const auto locked             = findSql(kLockCharacterRowSql, started);
        const auto loaded             = findSql(kGetCharacterCoreSql, locked);
        const auto committedAdmission = findSql("COMMIT", loaded);
        BAHAMUT_REQUIRE((started < locked && locked < loaded && loaded < committedAdmission && committedAdmission < dbInterface.db.calls().size()), "fresh admission must lock then load inside an acknowledged transaction");
        session = runtime.Sessions().GetSession(sessionId);
        BAHAMUT_REQUIRE((session != nullptr && session->character.has_value() && session->registrationGeneration != generation && session->worldRegistrationGeneration == newWorld && session->airshipInventoryStatus == AirshipInventoryStatus::Current), "fresh admission must install a new current registration");
        requireStack(*session->character, 6U);
        const auto newGeneration     = session->registrationGeneration;
        const auto callsBeforeReload = dbInterface.db.calls().size();
        const auto pending           = runtime.ProcessDrainPendingSends(sessionId);
        BAHAMUT_REQUIRE((pending.clientSends.empty() && pending.backendSends.empty()), "fresh admission must inherit no old pending sends");
        runtime.TickInventoryReload();
        const auto recovered = runtime.ProcessDrainPendingSends(sessionId);
        BAHAMUT_REQUIRE((recovered.clientSends.empty() && recovered.backendSends.empty()), "old reload must publish nothing into fresh admission");
        runtime.TickInventoryReload();
        const auto terminal = runtime.ProcessDrainPendingSends(sessionId);
        BAHAMUT_REQUIRE((terminal.clientSends.empty() && terminal.backendSends.empty() && dbInterface.db.calls().size() == callsBeforeReload), "ended reload must issue neither publication nor another fenced read");
        session = runtime.Sessions().GetSession(sessionId);
        BAHAMUT_REQUIRE((session != nullptr && session->character.has_value() && session->registrationGeneration == newGeneration && session->airshipInventoryStatus == AirshipInventoryStatus::Current), "old reload must leave the fresh generation current");
        requireStack(*session->character, 6U);
    }

    BAHAMUT_REQUIRE((inventoryWrites() == writesBefore + 1 && dbInterface.db.callsMatching(kUpdateServerItemQuantitySql).size() == quantityUpdatesBefore + 1U), "lifecycle and reload must never replay the saved removal");
    const auto saved = LoadCharacterCore(sessionId);
    BAHAMUT_REQUIRE(saved.Succeeded(), "terminal saved inventory must load");
    requireStack(*saved.character, 6U);
}
