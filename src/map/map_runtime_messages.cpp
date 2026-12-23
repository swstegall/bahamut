#include "map_runtime.h"
#include "map_runtime_internal.h"

#include "hash/murmur2.h"
#include "map_runtime_social.h"
#include "protocol/game/s2c/0x0001_pong.h"
#include "protocol/game/s2c/0x0002_unknown_0x02.h"
#include "protocol/game/s2c/0x0003_send_message.h"
#include "protocol/game/s2c/0x000e_logout.h"
#include "protocol/game/s2c/0x0011_quit.h"
#include "protocol/game/s2c/0x00e2_unknown_0xe2.h"
#include "protocol/game/s2c/0x0133_user_data.h"
#include "protocol/game/s2c/0x01d0_faq_list_response.h"
#include "protocol/game/s2c/0x01d1_faq_body_response.h"
#include "protocol/game/s2c/0x01d2_issue_list_response.h"
#include "protocol/game/s2c/0x01d3_start_gm_ticket.h"
#include "protocol/game/s2c/0x01d4_gm_ticket.h"
#include "protocol/game/s2c/0x01d5_gm_ticket_sent_response.h"
#include "protocol/game/s2c/0x01d6_end_gm_ticket.h"
#include "protocol/game/s2c/game_message_variants.h"
#include "protocol/sub_packet.h"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace bahamut::map
{

EventRuntimeResult MapRuntime::SendMessage(
    std::uint32_t    sessionId,
    std::uint32_t    actorId,
    std::uint32_t    messageType,
    std::string_view sender,
    std::string_view message)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveEventTargetSession(sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildSendMessagePacket(actorId, messageType, sender, message);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

EventRuntimeResult MapRuntime::SendUserData(
    std::uint32_t                 sessionId,
    std::span<const std::uint8_t> encodedLuaParams)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveSessionCharacter(sessions_, sessionId, result);
    if (session == nullptr)
    {
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildUserDataPacket(session->character->id, encodedLuaParams);
    if (!packet.has_value())
    {
        result.error = EventRuntimeError::PacketBuildFailed;
        return result;
    }

    packet->header.targetId = session->character->id;

    result.clientSends.push_back(std::move(*packet));
    return result;
}

EventRuntimeResult MapRuntime::SendGameMessage(
    std::uint32_t                 sessionId,
    std::uint32_t                 sourceActorId,
    std::uint32_t                 textOwnerActorId,
    std::uint16_t                 textId,
    std::uint8_t                  log,
    std::span<const std::uint8_t> encodedLuaParams)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveSessionCharacter(sessions_, sessionId, result);
    if (session == nullptr)
    {
        return result;
    }

    if (sourceActorId == 0 || textOwnerActorId == 0)
    {
        result.error = EventRuntimeError::MissingEventTarget;
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildGameMessageWithoutActorPacket(
            sourceActorId,
            textOwnerActorId,
            textId,
            log,
            encodedLuaParams);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

EventRuntimeResult MapRuntime::SendGameMessageWithActor(
    std::uint32_t                 sessionId,
    std::uint32_t                 sourceActorId,
    std::uint32_t                 actorId,
    std::uint32_t                 textOwnerActorId,
    std::uint16_t                 textId,
    std::uint8_t                  log,
    std::span<const std::uint8_t> encodedLuaParams)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveSessionCharacter(sessions_, sessionId, result);
    if (session == nullptr)
    {
        return result;
    }

    if (sourceActorId == 0 || actorId == 0 || textOwnerActorId == 0)
    {
        result.error = EventRuntimeError::MissingEventTarget;
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildGameMessageWithActorPacket(
            sourceActorId,
            actorId,
            textOwnerActorId,
            textId,
            log,
            encodedLuaParams);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

EventRuntimeResult MapRuntime::SendGameMessageCustomSender(
    std::uint32_t                 sessionId,
    std::uint32_t                 sourceActorId,
    std::uint32_t                 textOwnerActorId,
    std::uint16_t                 textId,
    std::string_view              customSender,
    std::uint8_t                  log,
    std::span<const std::uint8_t> encodedLuaParams)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveSessionCharacter(sessions_, sessionId, result);
    if (session == nullptr)
    {
        return result;
    }

    if (sourceActorId == 0 || textOwnerActorId == 0)
    {
        result.error = EventRuntimeError::MissingEventTarget;
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildGameMessageCustomSenderPacket(
            sourceActorId,
            textOwnerActorId,
            textId,
            customSender,
            log,
            encodedLuaParams);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

EventRuntimeResult MapRuntime::SendGameMessageDisplayIdSender(
    std::uint32_t                 sessionId,
    std::uint32_t                 sourceActorId,
    std::uint32_t                 textOwnerActorId,
    std::uint16_t                 textId,
    std::uint32_t                 displayId,
    std::uint8_t                  log,
    std::span<const std::uint8_t> encodedLuaParams)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveSessionCharacter(sessions_, sessionId, result);
    if (session == nullptr)
    {
        return result;
    }

    if (sourceActorId == 0 || textOwnerActorId == 0)
    {
        result.error = EventRuntimeError::MissingEventTarget;
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildGameMessageDisplayIdSenderPacket(
            sourceActorId,
            textOwnerActorId,
            textId,
            displayId,
            log,
            encodedLuaParams);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

EventRuntimeResult MapRuntime::Pong(
    std::uint32_t sessionId,
    std::uint32_t actorId,
    std::uint32_t pingTime)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveEventTargetSession(sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildPongPacket(actorId, pingTime);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

EventRuntimeResult MapRuntime::Unknown0x02(
    std::uint32_t sessionId,
    std::uint32_t actorId)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveEventTargetSession(sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildUnknown0x02Packet(actorId);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

EventRuntimeResult MapRuntime::Logout(
    std::uint32_t sessionId,
    std::uint32_t actorId)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveEventTargetSession(sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildLogoutPacket(actorId);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

EventRuntimeResult MapRuntime::Quit(
    std::uint32_t sessionId,
    std::uint32_t actorId)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveEventTargetSession(sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildQuitPacket(actorId);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

EventRuntimeResult MapRuntime::Unknown0xE2(
    std::uint32_t sessionId,
    std::uint32_t actorId,
    std::uint8_t  value)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveEventTargetSession(sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildUnknown0xE2Packet(actorId, value);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

EventRuntimeResult MapRuntime::BlockInformationRequests(
    std::uint32_t sessionId,
    std::uint32_t actorId,
    std::uint32_t seconds)
{
    EventRuntimeResult result;
    MapSession*        session = ResolveEventTargetSession(sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    const std::array<protocol::map::SetActorPropertyValue, 1> values = {
        protocol::map::MakeSetActorPropertyUInt32(
            hash::MurmurHash2("playerWork.requestBurstBlocker"),
            CurrentSecondsUtc() + seconds)
    };
    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildSetActorPropertyValuesPacket(
            actorId, "playerWork/requestBurstBlocker", values);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

EventRuntimeResult MapRuntimeSocial::FaqListResponse(
    std::uint32_t                     sessionId,
    std::uint32_t                     actorId,
    std::span<const std::string_view> faqTitles)
{
    EventRuntimeResult result;
    MapSession*        session = runtime_.ResolveEventTargetSession(runtime_.sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildFaqListResponsePacket(actorId, faqTitles);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

EventRuntimeResult MapRuntimeSocial::FaqBodyResponse(
    std::uint32_t    sessionId,
    std::uint32_t    actorId,
    std::string_view bodyText)
{
    EventRuntimeResult result;
    MapSession*        session = runtime_.ResolveEventTargetSession(runtime_.sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildFaqBodyResponsePacket(actorId, bodyText);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

EventRuntimeResult MapRuntimeSocial::IssueListResponse(
    std::uint32_t                     sessionId,
    std::uint32_t                     actorId,
    std::span<const std::string_view> issueStrings)
{
    EventRuntimeResult result;
    MapSession*        session = runtime_.ResolveEventTargetSession(runtime_.sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildIssueListResponsePacket(actorId, issueStrings);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

EventRuntimeResult MapRuntimeSocial::StartGMTicket(
    std::uint32_t sessionId,
    std::uint32_t actorId,
    bool          startGm)
{
    EventRuntimeResult result;
    MapSession*        session = runtime_.ResolveEventTargetSession(runtime_.sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildStartGMTicketPacket(actorId, startGm);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

EventRuntimeResult MapRuntimeSocial::GMTicket(
    std::uint32_t    sessionId,
    std::uint32_t    actorId,
    std::string_view titleText,
    std::string_view bodyText)
{
    EventRuntimeResult result;
    MapSession*        session = runtime_.ResolveEventTargetSession(runtime_.sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildGMTicketPacket(actorId, titleText, bodyText);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

EventRuntimeResult MapRuntimeSocial::GMTicketSentResponse(
    std::uint32_t sessionId,
    std::uint32_t actorId,
    bool          wasSent)
{
    EventRuntimeResult result;
    MapSession*        session = runtime_.ResolveEventTargetSession(runtime_.sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildGMTicketSentResponsePacket(actorId, wasSent);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

EventRuntimeResult MapRuntimeSocial::EndGMTicket(
    std::uint32_t sessionId,
    std::uint32_t actorId)
{
    EventRuntimeResult result;
    MapSession*        session = runtime_.ResolveEventTargetSession(runtime_.sessions_, sessionId, actorId, result);
    if (session == nullptr)
    {
        return result;
    }

    std::optional<protocol::SubPacket> packet =
        protocol::map::BuildEndGMTicketPacket(actorId, true);
    runtime_detail::AppendEventPacket(result, std::move(packet));
    return result;
}

bool MapRuntime::ApplyLuaSendGameMessage(
    MapRuntimeResult&                result,
    const MapLuaRuntimeStatus&       status,
    const MapLuaRuntimeAction&       action,
    const std::vector<std::uint8_t>& encodedLuaParams)
{
    if (action.actorId != 0)
    {
        return AppendLuaActionResult(
            result,
            status,
            SendGameMessageWithActor(
                status.sessionId,
                kWorldMasterActorId,
                action.actorId,
                action.textOwnerActorId,
                action.textId,
                action.log,
                encodedLuaParams),
            "SendGameMessage");
    }

    return AppendLuaActionResult(
        result,
        status,
        SendGameMessage(
            status.sessionId,
            kWorldMasterActorId,
            action.textOwnerActorId,
            action.textId,
            action.log,
            encodedLuaParams),
        "SendGameMessage");
}

bool MapRuntime::ApplyLuaSendGameMessageCustomSender(
    MapRuntimeResult&                result,
    const MapLuaRuntimeStatus&       status,
    const MapLuaRuntimeAction&       action,
    const std::vector<std::uint8_t>& encodedLuaParams)
{
    return AppendLuaActionResult(
        result,
        status,
        SendGameMessageCustomSender(
            status.sessionId,
            kWorldMasterActorId,
            action.textOwnerActorId,
            action.textId,
            action.customSender,
            action.log,
            encodedLuaParams),
        "SendGameMessageCustomSender");
}

bool MapRuntime::ApplyLuaSendGameMessageDisplayIdSender(
    MapRuntimeResult&                result,
    const MapLuaRuntimeStatus&       status,
    const MapLuaRuntimeAction&       action,
    const std::vector<std::uint8_t>& encodedLuaParams)
{
    return AppendLuaActionResult(
        result,
        status,
        SendGameMessageDisplayIdSender(
            status.sessionId,
            kWorldMasterActorId,
            action.textOwnerActorId,
            action.textId,
            action.senderDisplayNameId,
            action.log,
            encodedLuaParams),
        "SendGameMessageDisplayIDSender");
}

bool MapRuntime::ApplyLuaSendMessage(
    MapRuntimeResult&          result,
    const MapLuaRuntimeStatus& status,
    const MapLuaRuntimeAction& action)
{
    return AppendLuaActionResult(
        result,
        status,
        SendMessage(
            status.sessionId,
            action.actorId != 0 ? action.actorId : status.characterId,
            action.messageType,
            action.messageSender,
            action.message),
        "SendMessage");
}

} // namespace bahamut::map
