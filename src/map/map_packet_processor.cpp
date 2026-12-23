#include "map_packet_processor.h"

#include "client_packet_targets.h"
#include "map_session_container.h"
#include "protocol/opcodes.h"
#include "protocol/packet_route.h"
#include "session_lifecycle.h"

#include <iterator>
#include <utility>

namespace bahamut::map
{
namespace
{

MapPacketProcessorError toProcessorError(MapSessionError error)
{
    switch (error)
    {
        case MapSessionError::None:
            return MapPacketProcessorError::None;
        case MapSessionError::InvalidPacket:
        case MapSessionError::InvalidAirshipContext:
            return MapPacketProcessorError::InvalidPacket;
        case MapSessionError::MissingSession:
            return MapPacketProcessorError::MissingSession;
        case MapSessionError::CharacterLoadFailed:
            return MapPacketProcessorError::CharacterLoadFailed;
        case MapSessionError::MissingZone:
            return MapPacketProcessorError::MissingZone;
        case MapSessionError::MissingCharacter:
            return MapPacketProcessorError::MissingCharacter;
        case MapSessionError::MissingActor:
            return MapPacketProcessorError::MissingActor;
        case MapSessionError::MissingItemPackage:
            return MapPacketProcessorError::MissingItemPackage;
        case MapSessionError::AchievementProgressLoadFailed:
            return MapPacketProcessorError::AchievementProgressLoadFailed;
        case MapSessionError::SupportDeskSaveFailed:
            return MapPacketProcessorError::SupportDeskSaveFailed;
        case MapSessionError::PacketBuildFailed:
            return MapPacketProcessorError::PacketBuildFailed;
    }

    return MapPacketProcessorError::InvalidPacket;
}

[[nodiscard]] bool isDefaultIgnorableClientPacket(const protocol::SubPacket& subPacket)
{
    std::optional<std::uint16_t> opcode = subPacket.GameOpcode();
    if (!opcode.has_value())
    {
        return false;
    }

    return *opcode < protocol::kReservedBackendOpcodeFloor;
}

[[nodiscard]] MapSessionPlan makeUnknownClientPacketIgnoredPlan(
    const protocol::SubPacket& subPacket,
    MapSessionContainer&       registry)
{
    MapSessionPlan plan;
    plan.action = MapSessionAction::UnknownClientPacketIgnored;

    const MapSession* session = registry.GetSession(subPacket.header.sourceId);
    if (session != nullptr)
    {
        plan.zoneId = session->zoneId;
    }

    return plan;
}

MapPacketProcessorResult processMapBackendSubPacketInternal(
    const protocol::SubPacket& subPacket,
    MapSessionContainer&       registry,
    bool                       persistSupportTicket)
{
    MapSessionPlan plan;
    const auto     scope = CaptureMapSessionScope(registry, subPacket.header.sourceId);

    protocol::MapClientPacketKind clientKind = protocol::ClassifyMapClientPacket(subPacket);
    if (clientKind == protocol::MapClientPacketKind::Ping)
    {
        plan = registry.ApplyPing(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::Unknown0x02)
    {
        plan = registry.ApplyUnknown0x02(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::Chat)
    {
        plan = registry.ApplyChat(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::Login)
    {
        plan = registry.ApplyLogin(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::ZoneInComplete)
    {
        plan = registry.ApplyZoneInComplete(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::PositionUpdate)
    {
        plan = registry.ApplyPositionUpdate(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::SetTarget)
    {
        plan = registry.ApplySetTarget(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::LockTarget)
    {
        plan = registry.ApplyLockTarget(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::Unknown0xCE)
    {
        plan        = registry.ApplyUnknown0xCE(subPacket);
        auto result = WrapSessionPlan(subPacket.header.sourceId, std::move(plan));
        if (const auto* session = registry.GetSession(subPacket.header.sourceId);
            session && result.Succeeded() && !result.events.empty())
        {
            result.events.back().sceneNotice = session->lastSceneNotice;
        }
        return result;
    }
    else if (clientKind == protocol::MapClientPacketKind::CountdownRequest)
    {
        plan = registry.ApplyCountdownRequest(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::EventStart)
    {
        plan = registry.ApplyEventStart(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::EventUpdate)
    {
        plan = registry.ApplyEventUpdate(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::ActorWorkUpdate)
    {
        plan = registry.ApplyActorWorkUpdate(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::ItemPackageRequest)
    {
        plan = registry.ApplyItemPackageRequest(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::GroupWorkUpdate)
    {
        plan = registry.ApplyGroupWorkUpdate(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::AchievementRateRequest)
    {
        plan = registry.ApplyAchievementRateRequest(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::SetPlayerTitle)
    {
        plan = ApplySetPlayerTitleRequest(registry, subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::StartRecruitingRequest)
    {
        plan = registry.ApplyStartRecruitingRequest(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::EndRecruitingRequest)
    {
        plan = registry.ApplyEndRecruitingRequest(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::RecruiterStateRequest)
    {
        plan = registry.ApplyRecruiterStateRequest(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::RecruitingAccepted)
    {
        plan = registry.ApplyRecruitingAccepted(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::RecruitmentSearchRequest)
    {
        plan = registry.ApplyRecruitmentSearchRequest(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::PlayerSearchProfile)
    {
        plan = registry.ApplyPlayerSearchProfile(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::PlayerSearchRequest)
    {
        plan = registry.ApplyPlayerSearchRequest(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::RecruitmentDetailsRequest)
    {
        plan = registry.ApplyRecruitmentDetailsRequest(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::AddBlacklist)
    {
        plan = registry.ApplyAddBlacklist(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::RemoveBlacklist)
    {
        plan = registry.ApplyRemoveBlacklist(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::BlacklistRequest)
    {
        plan = registry.ApplyBlacklistRequest(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::AddFriendlist)
    {
        plan = registry.ApplyAddFriendlist(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::RemoveFriendlist)
    {
        plan = registry.ApplyRemoveFriendlist(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::FriendlistRequest)
    {
        plan = registry.ApplyFriendlistRequest(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::FriendStatusRequest)
    {
        plan = registry.ApplyFriendStatusRequest(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::FaqListRequest)
    {
        plan = registry.ApplyFaqListRequest(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::FaqBodyRequest)
    {
        plan = registry.ApplyFaqBodyRequest(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::GMTicketIssuesRequest)
    {
        plan = registry.ApplyGMTicketIssuesRequest(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::StartGMTicketRequest)
    {
        plan = registry.ApplyStartGMTicketRequest(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::GMTicketRequest)
    {
        plan = registry.ApplyGMTicketRequest(subPacket);
    }
    else if (clientKind == protocol::MapClientPacketKind::GMSupportTicket)
    {
        plan = registry.ApplyGMSupportTicket(subPacket, persistSupportTicket);
    }
    else if (clientKind == protocol::MapClientPacketKind::EndGMTicketRequest)
    {
        plan = registry.ApplyEndGMTicketRequest(subPacket);
    }
    else if (isDefaultIgnorableClientPacket(subPacket))
    {
        plan = makeUnknownClientPacketIgnoredPlan(subPacket, registry);
    }
    else
    {
        MapPacketProcessorResult result;
        result.error = MapPacketProcessorError::UnsupportedPacket;
        return result;
    }

    plan.scope = scope;
    return WrapSessionPlan(subPacket.header.sourceId, std::move(plan));
}

MapPacketProcessorResult processMapBackendSubPacketStreamInternal(
    std::span<const std::uint8_t> bytes,
    MapSessionContainer&          registry,
    bool                          persistSupportTicket)
{
    protocol::SubPacketStreamParseResult parsed = protocol::ParseSubPacketStream(bytes);
    if (!parsed.Succeeded())
    {
        MapPacketProcessorResult result;
        result.error      = MapPacketProcessorError::InvalidStream;
        result.parseError = parsed.error;
        result.bytesRead  = parsed.bytesRead;
        return result;
    }

    MapPacketProcessorResult result;
    result.bytesRead = parsed.bytesRead;

    for (const protocol::SubPacket& subPacket : parsed.packets)
    {
        MapPacketProcessorResult packetResult =
            processMapBackendSubPacketInternal(
                subPacket,
                registry,
                persistSupportTicket);

        if (!packetResult.Succeeded())
        {
            result.error      = packetResult.error;
            result.parseError = packetResult.parseError;
            result.clientSends.insert(
                result.clientSends.end(),
                std::make_move_iterator(packetResult.clientSends.begin()),
                std::make_move_iterator(packetResult.clientSends.end()));
            return result;
        }

        result.events.insert(
            result.events.end(),
            std::make_move_iterator(packetResult.events.begin()),
            std::make_move_iterator(packetResult.events.end()));
        if (result.scope.kind == bahamut::ipc::MessageScope::Invalid)
        {
            result.scope = packetResult.scope;
        }
        AppendMapScopedBackendSends(result, packetResult);
        result.backendSends.insert(
            result.backendSends.end(),
            std::make_move_iterator(packetResult.backendSends.begin()),
            std::make_move_iterator(packetResult.backendSends.end()));
        result.clientSends.insert(
            result.clientSends.end(),
            std::make_move_iterator(packetResult.clientSends.begin()),
            std::make_move_iterator(packetResult.clientSends.end()));
    }

    return result;
}

} // namespace

bool MapPacketProcessorResult::Succeeded() const
{
    return error == MapPacketProcessorError::None && !events.empty();
}

MapPacketProcessorResult WrapSessionPlan(std::uint32_t sessionId, MapSessionPlan plan)
{
    if (!plan.Succeeded())
    {
        MapPacketProcessorResult result;
        result.scope = plan.scope;
        result.error = toProcessorError(plan.error);
        StampPacketTargets(plan.failureSends, sessionId);
        result.clientSends = std::move(plan.failureSends);
        return result;
    }

    MapPacketProcessorResult result;
    result.scope = plan.scope;

    result.events.push_back({ sessionId,
                              plan.zoneId,
                              plan.languageCode,
                              plan.action,
                              plan.persistenceBoundary,
                              plan.runtimeIntents,
                              plan.persistenceCharacter,
                              plan.playTimeLastUpdateSeconds,
                              plan.positionPersistenceRegistrationGeneration,
                              plan.persistenceWorldRegistrationGeneration,
                              std::move(plan.tonicStatusValidationSnapshot),
                              plan.preserveCraftingFacilitySupport,
                              plan.preserveWellFed });
    AppendMapScopedBackendSends(result, plan);
    result.backendSends.insert(result.backendSends.end(),
                               std::make_move_iterator(plan.backendSends.begin()),
                               std::make_move_iterator(plan.backendSends.end()));
    if (plan.send.has_value())
    {
        AppendMapBackendSend(result, plan.scope, std::move(*plan.send));
    }

    StampPacketTargets(plan.clientSends, sessionId);
    result.clientSends.insert(
        result.clientSends.end(),
        std::make_move_iterator(plan.clientSends.begin()),
        std::make_move_iterator(plan.clientSends.end()));

    return result;
}

MapPacketProcessorResult ProcessMapBackendSubPacketStream(
    std::span<const std::uint8_t> bytes,
    MapSessionContainer&          registry,
    bool                          persistSupportTicket)
{
    return processMapBackendSubPacketStreamInternal(
        bytes,
        registry,
        persistSupportTicket);
}

MapPacketProcessorResult ProcessMapBackendSubPacket(
    const protocol::SubPacket& subPacket,
    MapSessionContainer&       registry,
    bool                       persistSupportTicket)
{
    return processMapBackendSubPacketInternal(
        subPacket,
        registry,
        persistSupportTicket);
}

} // namespace bahamut::map
