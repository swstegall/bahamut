#include "harness/require.h"
#include "harness/starter_actions.h"
#include "map/map_runtime_inventory.h"
#include "map_runtime_tests_common.h"

#include "actor/achievement_data.h"
#include "map/map_runtime_social.h"
#include "map_static_data.h"
#include "mob/mob_claim.h"
#include "protocol/game/s2c/0x01c8_current_recruitment_details.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>

// The helpers defined in this file are used by this domain only, so they
// carry internal linkage; anything a second domain needs lives in
// map_runtime_tests_common.h instead of being copied here.

static std::optional<bahamut::protocol::SubPacket> BuildAchievementRateRequestPacket(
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

[[nodiscard]] static bool WriteRecruitmentRequirement(
    bahamut::protocol::ByteWriter& writer,
    std::uint32_t                  discipleId,
    std::uint32_t                  classjobId,
    std::uint8_t                   minLvl,
    std::uint8_t                   maxLvl,
    std::uint8_t                   num)
{
    return writer.WriteUInt32(discipleId) && writer.WriteUInt32(classjobId) && writer.WriteUInt8(minLvl) && writer.WriteUInt8(maxLvl) && writer.WriteUInt8(num) && writer.WriteUInt8(0);
}

[[nodiscard]] static bool WriteRecruitmentComment(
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

static std::optional<bahamut::protocol::SubPacket> BuildStartRecruitingRequestPacket(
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

static std::optional<bahamut::protocol::SubPacket> BuildEmptyRecruitmentRequestPacket(
    std::uint32_t                      sessionId,
    bahamut::protocol::MapClientOpcode opcode)
{
    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(opcode),
        sessionId,
        {});
}

static std::optional<bahamut::protocol::SubPacket> BuildRecruitmentDetailsRequestPacket(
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

static std::optional<bahamut::protocol::SubPacket> BuildAddRemoveSocialPacket(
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

static std::optional<bahamut::protocol::SubPacket> BuildBlacklistRequestPacket(std::uint32_t sessionId)
{
    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::BlacklistRequest),
        sessionId,
        {});
}

static std::optional<bahamut::protocol::SubPacket> BuildFriendlistRequestPacket(std::uint32_t sessionId)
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

static std::optional<bahamut::protocol::SubPacket> BuildFriendStatusRequestPacket(std::uint32_t sessionId)
{
    return bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::FriendStatusRequest),
        sessionId,
        {});
}

static std::vector<bahamut::protocol::map::GroupMember> MakeGroupMembers(std::size_t count)
{
    std::vector<bahamut::protocol::map::GroupMember> members;
    members.reserve(count);
    for (std::size_t index = 0; index < count; ++index)
    {
        members.push_back(
            bahamut::protocol::map::GroupMember{
                static_cast<std::uint32_t>(0x300 + index),
                -1,
                static_cast<std::uint32_t>(index),
                index % 2 == 1,
                index % 3 != 0,
                "Member" });
    }

    return members;
}

static std::vector<bahamut::protocol::map::GroupHeader> MakeGroupHeaders(std::size_t count)
{
    std::vector<bahamut::protocol::map::GroupHeader> groups;
    groups.reserve(count);
    for (std::size_t index = 0; index < count; ++index)
    {
        bahamut::protocol::map::GroupHeader group;
        group.groupId       = 0x1122334455660000 + index;
        group.typeId        = bahamut::protocol::game::support::GROUP_TYPE_PARTY + static_cast<std::uint32_t>(index);
        group.localizedName = -1 + static_cast<std::int32_t>(index);
        group.groupName     = "Group";
        group.memberCount   = static_cast<std::uint32_t>(index);
        groups.push_back(group);
    }

    return groups;
}

TEST_CASE("Group runtime sends the group roster", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::protocol::map::GroupHeader partyGroup;
    partyGroup.groupId       = 0x1122334455667788;
    partyGroup.typeId        = bahamut::protocol::game::support::GROUP_TYPE_PARTY;
    partyGroup.localizedName = -1;
    partyGroup.groupName     = "Party Alpha";
    partyGroup.memberCount   = 2;

    std::vector<bahamut::protocol::map::GroupMember> partyMembers = {
        { 0x300, -1, 0, false, true, "Aldric" },
        { 0x400, 321, 7, true, false, "Second" }
    };

    bahamut::map::EventRuntimeResult party =
        runtime.Social().SendGroupRoster(
            0x100,
            0x300,
            23001,
            0xAABBCCDD,
            partyGroup,
            partyMembers);

    bahamut::protocol::map::GroupHeader contentGroup;
    contentGroup.groupId       = 0x8877665544332211;
    contentGroup.typeId        = bahamut::protocol::game::support::GROUP_TYPE_CONTENT_GROUP_SIMPLE_CONTENT_GROUP_24B;
    contentGroup.localizedName = -1;
    contentGroup.memberCount   = 1;

    std::vector<bahamut::protocol::map::GroupMember> contentMembers = {
        { 0x300, -1, 0, false, true, "" }
    };

    bahamut::map::EventRuntimeResult content =
        runtime.Social().SendGroupRoster(
            0x100,
            0x300,
            23001,
            0xBBCCDDEE,
            contentGroup,
            contentMembers,
            true);

    BAHAMUT_REQUIRE(party.Succeeded(), "runtime group roster should succeed");
    BAHAMUT_REQUIRE(party.clientSends.size() == 4, "runtime group roster should send header, body, and end");
    BAHAMUT_REQUIRE(HasOpcode(party.clientSends[0], bahamut::protocol::MapServerOpcode::GroupHeader), "runtime group roster should send GroupHeader first");
    BAHAMUT_REQUIRE(HasOpcode(party.clientSends[1], bahamut::protocol::MapServerOpcode::GroupMembersBegin), "runtime group roster should send GroupMembersBegin after header");
    BAHAMUT_REQUIRE(HasOpcode(party.clientSends[2], bahamut::protocol::MapServerOpcode::GroupMembersX08), "runtime group roster should send GroupMembersX08 body");
    BAHAMUT_REQUIRE(HasOpcode(party.clientSends[3], bahamut::protocol::MapServerOpcode::GroupMembersEnd), "runtime group roster should send GroupMembersEnd last");
    BAHAMUT_REQUIRE(party.clientSends[0].header.sourceId == 0x300, "runtime group roster should write source actor");
    BAHAMUT_REQUIRE(ReadUInt64At(party.clientSends[0].payload, 0x00) == 23001, "runtime group roster header should write location");
    BAHAMUT_REQUIRE(ReadUInt64At(party.clientSends[0].payload, 0x08) == 0xAABBCCDD, "runtime group roster header should write sequence");
    BAHAMUT_REQUIRE(ReadUInt64At(party.clientSends[0].payload, 0x28) == 0x1122334455667788, "runtime group roster header should write group id");
    BAHAMUT_REQUIRE((ReadUInt64At(party.clientSends[0].payload, 0x10) == 0 && ReadUInt64At(party.clientSends[0].payload, 0x18) == 0), "runtime multi-member party header should use the retail zeroed shape");
    BAHAMUT_REQUIRE(ReadUInt32At(party.clientSends[0].payload, 0x30) == bahamut::protocol::game::support::GROUP_TYPE_PARTY, "runtime group roster header should write party type");
    BAHAMUT_REQUIRE(PayloadMatchesString(party.clientSends[0], 0x44, "Party Alpha"), "runtime group roster header should write group name");
    BAHAMUT_REQUIRE(ReadUInt32At(party.clientSends[0].payload, 0x74) == 2, "runtime group roster header should write member count");
    BAHAMUT_REQUIRE(ReadUInt64At(party.clientSends[2].payload, 0x08) == 0xAABBCCDD, "runtime group roster body should reuse sequence");
    BAHAMUT_REQUIRE((ReadUInt32At(party.clientSends[2].payload, 0x10) == 0x300 && ReadUInt32At(party.clientSends[2].payload, 0x14) == 0xFFFFFFFF && ReadUInt8At(party.clientSends[2].payload, 0x1C) == 0 && ReadUInt8At(party.clientSends[2].payload, 0x1D) == 1 && PayloadMatchesString(party.clientSends[2], 0x1E, "Aldric")), "runtime group roster body should write first member row");
    BAHAMUT_REQUIRE((ReadUInt32At(party.clientSends[2].payload, 0x40) == 0x400 && ReadUInt32At(party.clientSends[2].payload, 0x44) == 321 && ReadUInt32At(party.clientSends[2].payload, 0x48) == 7 && ReadUInt8At(party.clientSends[2].payload, 0x4C) == 1 && ReadUInt8At(party.clientSends[2].payload, 0x4D) == 0 && PayloadMatchesString(party.clientSends[2], 0x4E, "Second")), "runtime group roster body should write second member row");
    BAHAMUT_REQUIRE(ReadUInt32At(party.clientSends[2].payload, 0x190) == 2, "runtime group roster body should write row count");
    BAHAMUT_REQUIRE(ReadUInt64At(party.clientSends[3].payload, 0x08) == 0xAABBCCDD, "runtime group roster end should reuse sequence");
    BAHAMUT_REQUIRE(ReadUInt64At(party.clientSends[3].payload, 0x10) == 0x1122334455667788, "runtime group roster end should write group id");
    BAHAMUT_REQUIRE(content.Succeeded(), "runtime content roster should succeed");
    BAHAMUT_REQUIRE(content.clientSends.size() == 4, "runtime content roster should send header, body, and end");
    BAHAMUT_REQUIRE(HasOpcode(content.clientSends[2], bahamut::protocol::MapServerOpcode::ContentMembersX08), "runtime content roster should send ContentMembersX08 body");
    BAHAMUT_REQUIRE(ReadUInt64At(content.clientSends[0].payload, 0x08) == 0xBBCCDDEE, "runtime content roster header should write sequence");
    BAHAMUT_REQUIRE(ReadUInt32At(content.clientSends[0].payload, 0x30) == bahamut::protocol::game::support::GROUP_TYPE_CONTENT_GROUP_SIMPLE_CONTENT_GROUP_24B, "runtime content roster header should write content type");
    BAHAMUT_REQUIRE((ReadUInt32At(content.clientSends[2].payload, 0x10) == 0x300 && ReadUInt32At(content.clientSends[2].payload, 0x14) == bahamut::protocol::game::support::kContentMemberLayoutId && ReadUInt32At(content.clientSends[2].payload, 0x18) == 1), "runtime content roster body should write content member row");
    BAHAMUT_REQUIRE(ReadUInt32At(content.clientSends[2].payload, 0x70) == 1, "runtime content roster body should write row count");
}

TEST_CASE("Group runtime sends the current content group from session state", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    const std::uint32_t directorActorId =
        bahamut::map::MakeDirectorActorId(23001, 0);
    const std::uint32_t contentActorId =
        bahamut::map::MakeNpcActorId(23001, 1);
    const std::uint64_t groupId = bahamut::map::kFirstContentGroupId;

    bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "runtime content group setup should keep session");

    bahamut::map::MapContentGroupState group;
    group.groupId         = groupId;
    group.ownerSessionId  = 0x100;
    group.directorActorId = directorActorId;
    group.memberActorIds  = { 0x100, directorActorId, contentActorId };
    group.isStarted       = true;
    session->contentGroups.push_back(std::move(group));
    session->currentContentGroupId = groupId;

    bahamut::map::EventRuntimeResult result =
        runtime.Social().SendCurrentContentGroup(0x100, 23001, 0xBBCCDDEE);

    BAHAMUT_REQUIRE(result.Succeeded(), "runtime current content group should succeed");
    BAHAMUT_REQUIRE(result.clientSends.size() == 5, "runtime current content group should send property, header, body, and end");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::SetActorProperty), "runtime current content group should lead with the content group property");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[0].payload, 0x02) == bahamut::hash::MurmurHash2("charaWork.currentContentGroup"), "runtime current content group property should hash the dotted path");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[0].payload, 0x06) == bahamut::protocol::game::support::GROUP_TYPE_CONTENT_GROUP_SIMPLE_CONTENT_GROUP_24B, "runtime current content group property should carry the group type id");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[1], bahamut::protocol::MapServerOpcode::GroupHeader), "runtime current content group should send GroupHeader");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[2], bahamut::protocol::MapServerOpcode::GroupMembersBegin), "runtime current content group should send GroupMembersBegin after header");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[3], bahamut::protocol::MapServerOpcode::ContentMembersX08), "runtime current content group should send content rows");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[4], bahamut::protocol::MapServerOpcode::GroupMembersEnd), "runtime current content group should end group rows");
    BAHAMUT_REQUIRE(result.clientSends[1].header.sourceId == 0x100, "runtime current content group should use session actor source");
    BAHAMUT_REQUIRE(ReadUInt64At(result.clientSends[1].payload, 0x00) == 23001, "runtime current content group header should write location");
    BAHAMUT_REQUIRE(ReadUInt64At(result.clientSends[1].payload, 0x08) == 0xBBCCDDEE, "runtime current content group header should write sequence");
    BAHAMUT_REQUIRE(ReadUInt64At(result.clientSends[1].payload, 0x18) == groupId, "runtime current content group header should write group id");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[1].payload, 0x30) == bahamut::protocol::game::support::GROUP_TYPE_CONTENT_GROUP_SIMPLE_CONTENT_GROUP_24B, "runtime current content group header should write content group type");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[1].payload, 0x74) == 3, "runtime current content group header should write member count");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[3].payload, 0x10) == 0x100, "runtime current content group body should write player row");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[3].payload, 0x1C) == directorActorId, "runtime current content group body should write director row");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[3].payload, 0x28) == contentActorId, "runtime current content group body should write content actor row");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[3].payload, 0x14) == bahamut::protocol::game::support::kContentMemberLayoutId, "runtime current content group body should write content member layout");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[3].payload, 0x18) == 1, "runtime current content group body should write content member flag");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[3].payload, 0x70) == 3, "runtime current content group body should write row count");
    BAHAMUT_REQUIRE(ReadUInt64At(result.clientSends[4].payload, 0x10) == groupId, "runtime current content group end should write group id");
}

TEST_CASE("Group runtime resends party map markers on the interval and on roster change", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "marker setup should keep session");

    const std::uint32_t allyActorId = bahamut::map::MakeNpcActorId(23001, 1);

    bahamut::map::MapContentActorState ally;
    ally.actorId = allyActorId;
    bahamut::map::MapContentAreaState area;
    area.ownerSessionId = 0x100;
    area.parentZoneId   = 23001;
    area.spawnedActors  = { ally };
    session->contentAreas.push_back(area);
    session->currentParty   = bahamut::map::MapPartyState{ 0x8000000100000001ULL, 0x100, { 0x100 }, false, false };
    session->zoneInComplete = false;
    session->updatesLocked  = false;
    session->needsZoneIn    = false;
    session->pendingZoneIn.reset();
    static_cast<void>(runtime.DrainPendingSessionSends(0x100));

    // Returns the record count of each marker packet queued by one tick.
    const auto tick = [&runtime](std::uint64_t nowMillis)
    {
        runtime.Social().TickPartyMapMarkers(nowMillis);
        std::vector<std::uint32_t> counts;
        for (const auto& packet : runtime.DrainPendingSessionSends(0x100))
        {
            if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::PartyMapMarkerUpdate))
            {
                counts.push_back(ReadUInt32At(packet.payload, 0x290));
            }
        }
        return counts;
    };

    BAHAMUT_REQUIRE(tick(100'000).empty(), "a loading client should receive no markers");
    session->zoneInComplete = true;
    BAHAMUT_REQUIRE((tick(100'000) == std::vector<std::uint32_t>{ 1 }), "a loaded client should receive its marker");
    BAHAMUT_REQUIRE(tick(109'999).empty(), "markers should wait for the interval");
    BAHAMUT_REQUIRE((tick(110'000) == std::vector<std::uint32_t>{ 1 }), "markers should resend after ten seconds");

    session->currentParty->memberActorIds.push_back(allyActorId);
    BAHAMUT_REQUIRE((tick(111'000) == std::vector<std::uint32_t>{ 2 }), "a roster change should resend at once");
    BAHAMUT_REQUIRE(tick(112'000).empty(), "an unchanged roster should wait again");

    session->currentParty->memberActorIds.pop_back();
    BAHAMUT_REQUIRE((tick(113'000) == std::vector<std::uint32_t>{ 1 }), "a member leaving should resend at once");
}

TEST_CASE("Group runtime zeroes party map markers outside the viewer region", "[map][map-runtime-group-social]")
{
    std::vector<bahamut::test::TestChar> characters;
    characters.push_back(bahamut::test::TestChar::Create(MakeCharacter()));

    bahamut::map::ZoneRegistry   zoneRegistry = MakeZoneRegistry({ 23001, 23002 });
    bahamut::map::ZoneDefinition away         = MakeZone(23003);
    away.regionId                             = 102;
    BAHAMUT_REQUIRE(zoneRegistry.AddZone(away) == bahamut::map::ZoneRegistryError::None, "away zone should register");

    bahamut::map::SeededMapRuntime runtime(zoneRegistry);
    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characters, runtime, 0x101);
    PrimeSecondSession(characters, runtime, 0x102);

    const auto place = [&runtime](std::uint32_t sessionId, std::uint32_t zoneId, double x)
    {
        bahamut::map::MapSession* member = runtime.Sessions().GetSession(sessionId);
        BAHAMUT_REQUIRE((member != nullptr && member->character.has_value()), "marker member should log in");
        member->zoneId                = zoneId;
        member->character->position.x = x;
        member->character->position.z = x + 1.0;
    };
    place(0x100, 23001, 10.0);
    place(0x101, 23002, 20.0);
    place(0x102, 23003, 30.0);

    bahamut::map::MapSession* viewer = runtime.Sessions().GetSession(0x100);
    viewer->currentParty             = bahamut::map::MapPartyState{ 0x8000000100000001ULL, 0x100, { 0x100, 0x101, 0x102 }, false, false };

    const bahamut::map::EventRuntimeResult result = runtime.Social().SendCurrentParty(0x100, 23001);
    BAHAMUT_REQUIRE(result.Succeeded(), "party send should succeed");

    const auto marker = std::find_if(
        result.clientSends.begin(),
        result.clientSends.end(),
        [](const auto& packet)
        {
            return HasOpcode(packet, bahamut::protocol::MapServerOpcode::PartyMapMarkerUpdate);
        });
    BAHAMUT_REQUIRE(marker != result.clientSends.end(), "party send should carry markers");
    BAHAMUT_REQUIRE(ReadUInt32At(marker->payload, 0x290) == 3, "off-region members should stay counted");
    BAHAMUT_REQUIRE(ReadUInt32At(marker->payload, 0x38) == 0x101, "same-region member should keep its id");
    BAHAMUT_REQUIRE(ReadFloat32At(marker->payload, 0x38 + 0x14) == 20.0F, "same-region member should carry x");
    BAHAMUT_REQUIRE(ReadFloat32At(marker->payload, 0x38 + 0x1C) == 21.0F, "same-region member should carry z");
    BAHAMUT_REQUIRE(
        std::all_of(
            marker->payload.begin() + 0x60,
            marker->payload.begin() + 0x88,
            [](std::uint8_t byte)
            {
                return byte == 0;
            }),
        "off-region member record should be all zero");
}

TEST_CASE("Group runtime sends an empty current content group", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    const std::uint64_t       groupId = bahamut::map::kFirstContentGroupId;
    bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "runtime empty content group setup should keep session");

    bahamut::map::MapContentGroupState group;
    group.groupId         = groupId;
    group.ownerSessionId  = 0x100;
    group.directorActorId = bahamut::map::MakeDirectorActorId(23001, 0);
    group.isStarted       = true;
    session->contentGroups.push_back(std::move(group));
    session->currentContentGroupId = groupId;

    bahamut::map::EventRuntimeResult result =
        runtime.Social().SendCurrentContentGroup(0x100, 23001, 0xCCDD0011);

    BAHAMUT_REQUIRE(result.Succeeded(), "runtime empty current content group should succeed");
    BAHAMUT_REQUIRE(result.clientSends.size() == 4, "runtime empty current content group should send property, header, and end");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::SetActorProperty), "runtime empty content group should lead with the content group property");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[1], bahamut::protocol::MapServerOpcode::GroupHeader), "runtime empty content group should send GroupHeader");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[2], bahamut::protocol::MapServerOpcode::GroupMembersBegin), "runtime empty content group should send GroupMembersBegin after header");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[3], bahamut::protocol::MapServerOpcode::GroupMembersEnd), "runtime empty content group should send GroupMembersEnd");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[1].payload, 0x74) == 0, "runtime empty content group header should write zero members");
    BAHAMUT_REQUIRE(ReadUInt64At(result.clientSends[3].payload, 0x10) == groupId, "runtime empty content group end should write group id");
}

TEST_CASE("Group roster send is rejected without an actor", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::protocol::map::GroupHeader group;
    group.groupId       = 0x1122334455667788;
    group.typeId        = bahamut::protocol::game::support::GROUP_TYPE_PARTY;
    group.localizedName = -1;
    group.memberCount   = 1;

    std::vector<bahamut::protocol::map::GroupMember> members = {
        { 0x300, -1, 0, false, true, "Aldric" }
    };

    bahamut::map::EventRuntimeResult result =
        runtime.Social().SendGroupRoster(0x100, 0, 23001, 0xAABBCCDD, group, members);

    BAHAMUT_REQUIRE(!result.Succeeded(), "runtime group roster should reject missing actor");
    BAHAMUT_REQUIRE(result.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime group roster should report missing target");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "runtime group roster should not send without actor");
}

TEST_CASE("Group runtime streams a large group roster", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::protocol::map::GroupHeader partyGroup;
    partyGroup.groupId       = 0x1122334455667788;
    partyGroup.typeId        = bahamut::protocol::game::support::GROUP_TYPE_PARTY;
    partyGroup.localizedName = -1;
    partyGroup.memberCount   = 70;

    std::vector<bahamut::protocol::map::GroupMember> partyMembers = MakeGroupMembers(70);
    bahamut::map::EventRuntimeResult                 party =
        runtime.Social().SendGroupRoster(
            0x100,
            0x300,
            23001,
            0xAABBCCDD,
            partyGroup,
            partyMembers);

    bahamut::protocol::map::GroupHeader contentGroup;
    contentGroup.groupId       = 0x8877665544332211;
    contentGroup.typeId        = bahamut::protocol::game::support::GROUP_TYPE_CONTENT_GROUP_SIMPLE_CONTENT_GROUP_24B;
    contentGroup.localizedName = -1;
    contentGroup.memberCount   = 40;

    std::vector<bahamut::protocol::map::GroupMember> contentMembers = MakeGroupMembers(40);
    bahamut::map::EventRuntimeResult                 content =
        runtime.Social().SendGroupRoster(
            0x100,
            0x300,
            23001,
            0xBBCCDDEE,
            contentGroup,
            contentMembers,
            true);

    BAHAMUT_REQUIRE(party.Succeeded(), "runtime large party roster should succeed");
    BAHAMUT_REQUIRE(party.clientSends.size() == 5, "runtime large party roster should send header, two bodies, and end");
    BAHAMUT_REQUIRE(HasOpcode(party.clientSends[1], bahamut::protocol::MapServerOpcode::GroupMembersBegin), "runtime large party roster should send GroupMembersBegin after header");
    BAHAMUT_REQUIRE(HasOpcode(party.clientSends[2], bahamut::protocol::MapServerOpcode::GroupMembersX64), "runtime large party roster should send X64 first");
    BAHAMUT_REQUIRE(HasOpcode(party.clientSends[3], bahamut::protocol::MapServerOpcode::GroupMembersX08), "runtime large party roster should send X08 remainder");
    BAHAMUT_REQUIRE(HasOpcode(party.clientSends[4], bahamut::protocol::MapServerOpcode::GroupMembersEnd), "runtime large party roster should end after body chunks");
    BAHAMUT_REQUIRE(party.clientSends[2].payload.size() == 0xC10, "runtime large party roster should use X64 payload size");
    BAHAMUT_REQUIRE(ReadUInt32At(party.clientSends[2].payload, 0x10) == 0x300, "runtime large party roster X64 should start at first member");
    BAHAMUT_REQUIRE(ReadUInt32At(party.clientSends[2].payload, 0x10 + (63 * 0x30)) == 0x33F, "runtime large party roster X64 should carry member sixty-four");
    BAHAMUT_REQUIRE(ReadUInt32At(party.clientSends[3].payload, 0x10) == 0x340, "runtime large party roster X08 should continue at member sixty-five");
    BAHAMUT_REQUIRE(ReadUInt32At(party.clientSends[3].payload, 0x190) == 6, "runtime large party roster X08 should write remainder count");
    BAHAMUT_REQUIRE(content.Succeeded(), "runtime large content roster should succeed");
    BAHAMUT_REQUIRE(content.clientSends.size() == 5, "runtime large content roster should send header, two bodies, and end");
    BAHAMUT_REQUIRE(HasOpcode(content.clientSends[1], bahamut::protocol::MapServerOpcode::GroupMembersBegin), "runtime large content roster should send GroupMembersBegin after header");
    BAHAMUT_REQUIRE(HasOpcode(content.clientSends[2], bahamut::protocol::MapServerOpcode::ContentMembersX32), "runtime large content roster should send ContentMembersX32 first");
    BAHAMUT_REQUIRE(HasOpcode(content.clientSends[3], bahamut::protocol::MapServerOpcode::ContentMembersX08), "runtime large content roster should send ContentMembersX08 remainder");
    BAHAMUT_REQUIRE(content.clientSends[2].payload.size() == 0x190, "runtime large content roster should use X32 payload size");
    BAHAMUT_REQUIRE(ReadUInt32At(content.clientSends[2].payload, 0x10 + (31 * 0x0C)) == 0x31F, "runtime large content roster X32 should carry member thirty-two");
    BAHAMUT_REQUIRE(ReadUInt32At(content.clientSends[3].payload, 0x10) == 0x320, "runtime large content roster X08 should continue at member thirty-three");
    BAHAMUT_REQUIRE(ReadUInt32At(content.clientSends[3].payload, 0x70) == 8, "runtime large content roster X08 should write remainder count");
}

TEST_CASE("Group runtime creates named groups", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::protocol::map::GroupHeader singleGroup;
    singleGroup.groupId       = 0x1122334455667788;
    singleGroup.typeId        = bahamut::protocol::game::support::GROUP_TYPE_LINKSHELL;
    singleGroup.localizedName = 73;
    singleGroup.groupName     = "Named Linkshell";

    std::vector<bahamut::protocol::map::GroupHeader> groups = MakeGroupHeaders(10);
    groups[1].groupName                                     = "Second";
    groups[8].groupName                                     = "Ninth";

    bahamut::map::EventRuntimeResult single =
        runtime.Social().CreateNamedGroup(0x100, 0x300, singleGroup);
    bahamut::map::EventRuntimeResult multiple =
        runtime.Social().CreateNamedGroups(0x100, 0x300, groups);

    BAHAMUT_REQUIRE(single.Succeeded(), "runtime create named group should succeed");
    BAHAMUT_REQUIRE(single.clientSends.size() == 1, "runtime create named group should send one packet");
    BAHAMUT_REQUIRE(HasOpcode(single.clientSends[0], bahamut::protocol::MapServerOpcode::CreateNamedGroup), "runtime create named group should send CreateNamedGroup");
    BAHAMUT_REQUIRE(single.clientSends[0].header.sourceId == 0x300, "runtime create named group should write source actor");
    BAHAMUT_REQUIRE(single.clientSends[0].payload.size() == 0x40, "runtime create named group should use payload size");
    BAHAMUT_REQUIRE(ReadUInt64At(single.clientSends[0].payload, 0x00) == singleGroup.groupId, "runtime create named group should write group id");
    BAHAMUT_REQUIRE(ReadUInt32At(single.clientSends[0].payload, 0x08) == bahamut::protocol::game::support::GROUP_TYPE_LINKSHELL, "runtime create named group should write type id");
    BAHAMUT_REQUIRE(PayloadMatchesString(single.clientSends[0], 0x20, "Named Linkshell"), "runtime create named group should write name");
    BAHAMUT_REQUIRE(multiple.Succeeded(), "runtime create named groups should succeed");
    BAHAMUT_REQUIRE(multiple.clientSends.size() == 2, "runtime create named groups should chunk over capacity");
    BAHAMUT_REQUIRE(HasOpcode(multiple.clientSends[0], bahamut::protocol::MapServerOpcode::CreateNamedGroupMultiple), "runtime create named groups should send multiple packet");
    BAHAMUT_REQUIRE(ReadUInt8At(multiple.clientSends[0].payload, 0x200) == 8, "runtime create named groups should write first chunk count");
    BAHAMUT_REQUIRE(ReadUInt64At(multiple.clientSends[0].payload, 0x40) == groups[1].groupId, "runtime create named groups should write second row");
    BAHAMUT_REQUIRE(PayloadMatchesString(multiple.clientSends[0], 0x60, "Second"), "runtime create named groups should write second row name");
    BAHAMUT_REQUIRE(ReadUInt8At(multiple.clientSends[1].payload, 0x200) == 2, "runtime create named groups should write second chunk count");
    BAHAMUT_REQUIRE(ReadUInt64At(multiple.clientSends[1].payload, 0x00) == groups[8].groupId, "runtime create named groups should continue at ninth group");
    BAHAMUT_REQUIRE(PayloadMatchesString(multiple.clientSends[1], 0x20, "Ninth"), "runtime create named groups should write ninth group name");
}

TEST_CASE("Named group creation is rejected without an actor", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    std::vector<bahamut::protocol::map::GroupHeader> groups = MakeGroupHeaders(1);
    bahamut::map::EventRuntimeResult                 single =
        runtime.Social().CreateNamedGroup(0x100, 0, groups[0]);
    bahamut::map::EventRuntimeResult multiple =
        runtime.Social().CreateNamedGroups(0x100, 0, groups);

    BAHAMUT_REQUIRE(!single.Succeeded(), "runtime create named group should reject missing actor");
    BAHAMUT_REQUIRE(single.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime create named group should report missing target");
    BAHAMUT_REQUIRE(single.clientSends.empty(), "runtime create named group should not send without actor");
    BAHAMUT_REQUIRE(!multiple.Succeeded(), "runtime create named groups should reject missing actor");
    BAHAMUT_REQUIRE(multiple.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime create named groups should report missing target");
    BAHAMUT_REQUIRE(multiple.clientSends.empty(), "runtime create named groups should not send without actor");
}

TEST_CASE("Group runtime sends group work packets", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    const std::uint32_t hostPropertyId =
        bahamut::hash::MurmurHash2("work._globalTemp.host");
    const std::uint32_t commandPropertyId =
        bahamut::hash::MurmurHash2("work._globalTemp.variableCommand");
    std::vector<bahamut::protocol::map::GroupWorkValue> values = {
        bahamut::protocol::map::MakeGroupWorkUInt64(hostPropertyId, 0x1111222233334444),
        bahamut::protocol::map::MakeGroupWorkUInt32(commandPropertyId, 30001)
    };

    bahamut::map::EventRuntimeResult sync =
        runtime.Social().SynchGroupWorkValues(
            0x100,
            0x300,
            0xAABBCCDDEEFF0011,
            "/_init",
            values);
    bahamut::map::EventRuntimeResult deleteGroup =
        runtime.Social().DeleteGroup(0x100, 0x300, 0xAABBCCDDEEFF0011);

    BAHAMUT_REQUIRE(sync.Succeeded(), "runtime group work sync should succeed");
    BAHAMUT_REQUIRE(sync.clientSends.size() == 1, "runtime group work sync should send one packet");
    BAHAMUT_REQUIRE(HasOpcode(sync.clientSends[0], bahamut::protocol::MapServerOpcode::SynchGroupWorkValues), "runtime group work sync should send SynchGroupWorkValues");
    BAHAMUT_REQUIRE(sync.clientSends[0].header.sourceId == 0x300, "runtime group work sync should write source actor");
    BAHAMUT_REQUIRE(sync.clientSends[0].payload.size() == 0x90, "runtime group work sync should use payload size");
    BAHAMUT_REQUIRE(ReadUInt64At(sync.clientSends[0].payload, 0x00) == 0xAABBCCDDEEFF0011, "runtime group work sync should write group id");
    BAHAMUT_REQUIRE(ReadUInt8At(sync.clientSends[0].payload, 0x08) == 0x1D, "runtime group work sync should write running byte total");
    BAHAMUT_REQUIRE((ReadUInt8At(sync.clientSends[0].payload, 0x09) == 8 && ReadUInt32At(sync.clientSends[0].payload, 0x0A) == hostPropertyId && ReadUInt64At(sync.clientSends[0].payload, 0x0E) == 0x1111222233334444), "runtime group work sync should write UInt64 property");
    BAHAMUT_REQUIRE((ReadUInt8At(sync.clientSends[0].payload, 0x16) == 4 && ReadUInt32At(sync.clientSends[0].payload, 0x17) == commandPropertyId && ReadUInt32At(sync.clientSends[0].payload, 0x1B) == 30001), "runtime group work sync should write UInt32 property");
    BAHAMUT_REQUIRE(ReadUInt8At(sync.clientSends[0].payload, 0x1F) == 0x88, "runtime group work sync should write target marker");
    BAHAMUT_REQUIRE(PayloadMatchesString(sync.clientSends[0], 0x20, "/_init"), "runtime group work sync should write target");
    BAHAMUT_REQUIRE(deleteGroup.Succeeded(), "runtime delete group should succeed");
    BAHAMUT_REQUIRE(deleteGroup.clientSends.size() == 1, "runtime delete group should send one packet");
    BAHAMUT_REQUIRE(HasOpcode(deleteGroup.clientSends[0], bahamut::protocol::MapServerOpcode::DeleteGroup), "runtime delete group should send DeleteGroup");
    BAHAMUT_REQUIRE(deleteGroup.clientSends[0].header.sourceId == 0x300, "runtime delete group should write source actor");
    BAHAMUT_REQUIRE(deleteGroup.clientSends[0].payload.size() == 0x20, "runtime delete group should use payload size");
    BAHAMUT_REQUIRE(ReadUInt64At(deleteGroup.clientSends[0].payload, 0x00) == 3, "runtime delete group should write control value");
    BAHAMUT_REQUIRE(ReadUInt64At(deleteGroup.clientSends[0].payload, 0x08) == 0xAABBCCDDEEFF0011, "runtime delete group should write first group id");
    BAHAMUT_REQUIRE(ReadUInt64At(deleteGroup.clientSends[0].payload, 0x10) == 0, "runtime delete group should write zero list slot");
    BAHAMUT_REQUIRE(ReadUInt64At(deleteGroup.clientSends[0].payload, 0x18) == 0xAABBCCDDEEFF0011, "runtime delete group should write final group id");
}

TEST_CASE("Group work is rejected without an actor", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    std::vector<bahamut::protocol::map::GroupWorkValue> values = {
        bahamut::protocol::map::MakeGroupWorkByte(
            bahamut::hash::MurmurHash2("contentGroupWork.property[0]"),
            1)
    };

    bahamut::map::EventRuntimeResult sync =
        runtime.Social().SynchGroupWorkValues(0x100, 0, 0xAABBCCDDEEFF0011, "/_init", values);
    bahamut::map::EventRuntimeResult deleteGroup =
        runtime.Social().DeleteGroup(0x100, 0, 0xAABBCCDDEEFF0011);

    BAHAMUT_REQUIRE(!sync.Succeeded(), "runtime group work sync should reject missing actor");
    BAHAMUT_REQUIRE(sync.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime group work sync should report missing target");
    BAHAMUT_REQUIRE(sync.clientSends.empty(), "runtime group work sync should not send without actor");
    BAHAMUT_REQUIRE(!deleteGroup.Succeeded(), "runtime delete group should reject missing actor");
    BAHAMUT_REQUIRE(deleteGroup.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime delete group should report missing target");
    BAHAMUT_REQUIRE(deleteGroup.clientSends.empty(), "runtime delete group should not send without actor");
}

TEST_CASE("Group runtime sends recruitment runtime packets", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::protocol::map::CurrentRecruitmentDetailsPacket details;
    details.recruiterName    = "Aldric";
    details.comment          = "Looking for party";
    details.purposeId        = 2;
    details.locationId       = 1;
    details.subTaskId        = 9;
    details.remainingSeconds = 7;
    details.requirements[0]  = { 1, 2, 10, 20, 3, 0 };
    details.requirements[1]  = { 4, 5, 11, 21, 2, 0 };
    details.requirements[2]  = { 6, 7, 12, 22, 1, 0 };
    details.requirements[3]  = { 8, 9, 13, 23, 4, 0 };

    bahamut::map::EventRuntimeResult start =
        runtime.Social().StartRecruitingResponse(0x100, 0x300, true);
    bahamut::map::EventRuntimeResult startFailed =
        runtime.Social().StartRecruitingResponse(0x100, 0x300, false);
    bahamut::map::EventRuntimeResult end =
        runtime.Social().EndRecruitment(0x100, 0x300);
    bahamut::map::EventRuntimeResult state =
        runtime.Social().RecruiterState(0x100, 0x300, true, false, 0x1122334455667788);
    bahamut::map::EventRuntimeResult current =
        runtime.Social().CurrentRecruitmentDetails(0x100, 0x300, details);
    bahamut::map::EventRuntimeResult empty =
        runtime.Social().EmptyCurrentRecruitmentDetails(0x100, 0x300);

    BAHAMUT_REQUIRE(start.Succeeded(), "runtime recruitment start response should succeed");
    BAHAMUT_REQUIRE(startFailed.Succeeded(), "runtime recruitment failed start response should succeed");
    BAHAMUT_REQUIRE(end.Succeeded(), "runtime recruitment end should succeed");
    BAHAMUT_REQUIRE(state.Succeeded(), "runtime recruiter state should succeed");
    BAHAMUT_REQUIRE(current.Succeeded(), "runtime current recruitment details should succeed");
    BAHAMUT_REQUIRE(empty.Succeeded(), "runtime empty recruitment details should succeed");
    BAHAMUT_REQUIRE((start.clientSends.size() == 1 && startFailed.clientSends.size() == 1 && end.clientSends.size() == 1 && state.clientSends.size() == 1 && current.clientSends.size() == 1 && empty.clientSends.size() == 1), "runtime recruitment helpers should send one packet each");
    BAHAMUT_REQUIRE(HasOpcode(start.clientSends[0], bahamut::protocol::MapServerOpcode::StartRecruitingResponse), "runtime recruitment start response should send StartRecruitingResponse");
    BAHAMUT_REQUIRE(start.clientSends[0].header.sourceId == 0x300, "runtime recruitment start response should write source actor");
    BAHAMUT_REQUIRE(start.clientSends[0].payload.size() == bahamut::protocol::map::kStartRecruitingResponsePayloadSize, "runtime recruitment start response should use payload size");
    BAHAMUT_REQUIRE((ReadUInt8At(start.clientSends[0].payload, 0x00) == 1 && ReadUInt8At(startFailed.clientSends[0].payload, 0x00) == 0), "runtime recruitment start response should write success flag");
    BAHAMUT_REQUIRE(HasOpcode(end.clientSends[0], bahamut::protocol::MapServerOpcode::EndRecruitment), "runtime recruitment end should send EndRecruitment");
    BAHAMUT_REQUIRE(end.clientSends[0].payload.size() == bahamut::protocol::map::kEndRecruitmentPayloadSize, "runtime recruitment end should use payload size");
    BAHAMUT_REQUIRE(ReadUInt8At(end.clientSends[0].payload, 0x00) == 1, "runtime recruitment end should write end flag");
    BAHAMUT_REQUIRE(HasOpcode(state.clientSends[0], bahamut::protocol::MapServerOpcode::RecruiterState), "runtime recruiter state should send RecruiterState");
    BAHAMUT_REQUIRE(state.clientSends[0].payload.size() == bahamut::protocol::map::kRecruiterStatePayloadSize, "runtime recruiter state should use payload size");
    BAHAMUT_REQUIRE(ReadUInt64At(state.clientSends[0].payload, 0x00) == 0x1122334455667788, "runtime recruiter state should write recruitment id");
    BAHAMUT_REQUIRE((ReadUInt8At(state.clientSends[0].payload, 0x0C) == 0 && ReadUInt8At(state.clientSends[0].payload, 0x0D) == 1), "runtime recruiter state should write recruiter and recruiting flags");
    BAHAMUT_REQUIRE(HasOpcode(current.clientSends[0], bahamut::protocol::MapServerOpcode::CurrentRecruitmentDetails), "runtime current recruitment details should send CurrentRecruitmentDetails");
    BAHAMUT_REQUIRE(current.clientSends[0].payload.size() == bahamut::protocol::map::kCurrentRecruitmentDetailsPayloadSize, "runtime current recruitment details should use payload size");
    BAHAMUT_REQUIRE((ReadUInt32At(current.clientSends[0].payload, 0x00) == 2 && ReadUInt32At(current.clientSends[0].payload, 0x04) == 1 && ReadUInt32At(current.clientSends[0].payload, 0x08) == 9 && ReadUInt32At(current.clientSends[0].payload, 0x0C) == 7), "runtime current recruitment details should write header fields");
    BAHAMUT_REQUIRE((ReadUInt32At(current.clientSends[0].payload, 0x10) == 1 && ReadUInt32At(current.clientSends[0].payload, 0x14) == 2 && ReadUInt8At(current.clientSends[0].payload, 0x18) == 10 && ReadUInt8At(current.clientSends[0].payload, 0x19) == 20 && ReadUInt8At(current.clientSends[0].payload, 0x1A) == 3), "runtime current recruitment details should write requirement rows");
    BAHAMUT_REQUIRE(PayloadMatchesString(current.clientSends[0], bahamut::protocol::map::kCurrentRecruitmentDetailsCommentOffset, "Looking for party"), "runtime current recruitment details should write comment");
    BAHAMUT_REQUIRE(PayloadMatchesString(current.clientSends[0], bahamut::protocol::map::kCurrentRecruitmentDetailsRecruiterNameOffset, "Aldric"), "runtime current recruitment details should write recruiter name");
    BAHAMUT_REQUIRE(ReadUInt8At(current.clientSends[0].payload, bahamut::protocol::map::kCurrentRecruitmentDetailsStateFlagOffset) == 1, "runtime current recruitment details should write active state flag");
    BAHAMUT_REQUIRE(HasOpcode(empty.clientSends[0], bahamut::protocol::MapServerOpcode::CurrentRecruitmentDetails), "runtime empty recruitment details should send CurrentRecruitmentDetails");
    BAHAMUT_REQUIRE(empty.clientSends[0].payload.size() == bahamut::protocol::map::kCurrentRecruitmentDetailsPayloadSize, "runtime empty recruitment details should use payload size");
    BAHAMUT_REQUIRE((ReadUInt32At(empty.clientSends[0].payload, 0x00) == 0 && ReadUInt8At(empty.clientSends[0].payload, bahamut::protocol::map::kCurrentRecruitmentDetailsStateFlagOffset) == 0), "runtime empty recruitment details should keep payload cleared");
}

TEST_CASE("Recruitment runtime is rejected without an actor", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::map::EventRuntimeResult result =
        runtime.Social().StartRecruitingResponse(0x100, 0, true);

    BAHAMUT_REQUIRE(!result.Succeeded(), "runtime recruitment should reject missing actor");
    BAHAMUT_REQUIRE(result.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime recruitment should report missing target");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "runtime recruitment should not send without actor");
}

TEST_CASE("Group runtime sends social runtime packets", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    std::vector<std::string> blacklistNames = {
        "First Target",
        "Second Target"
    };

    std::vector<bahamut::protocol::map::FriendlistEntry> friends = {
        { 0x1122334455667788, "Friend One" },
        { 0x8877665544332211, "Friend Two" }
    };

    std::vector<bahamut::protocol::map::FriendStatusEntry> statuses = {
        { 0x1122334455667788, true },
        { 0x8877665544332211, false }
    };

    bahamut::map::EventRuntimeResult blacklistAdded =
        runtime.Social().BlacklistAdded(0x100, 0x300, true, "First Target");
    bahamut::map::EventRuntimeResult blacklistRemoved =
        runtime.Social().BlacklistRemoved(0x100, 0x300, false, "First Target");
    bahamut::map::EventRuntimeResult blacklist =
        runtime.Social().SendBlacklist(0x100, 0x300, blacklistNames);
    bahamut::map::EventRuntimeResult friendlistAdded =
        runtime.Social().FriendlistAdded(0x100, 0x300, true, 0x1122334455667788, true, "Friend One");
    bahamut::map::EventRuntimeResult friendlistRemoved =
        runtime.Social().FriendlistRemoved(0x100, 0x300, false, "Friend One");
    bahamut::map::EventRuntimeResult friendlist =
        runtime.Social().SendFriendlist(0x100, 0x300, friends);
    bahamut::map::EventRuntimeResult friendStatus =
        runtime.Social().FriendStatus(0x100, 0x300, statuses);

    const std::size_t friendlistFirstIdOffset =
        bahamut::protocol::map::kSendFriendlistEntriesOffset + bahamut::protocol::map::kSocialNameSize;
    const std::size_t friendlistSecondNameOffset =
        friendlistFirstIdOffset + bahamut::protocol::map::kFriendlistIdSize;
    const std::size_t friendlistSecondIdOffset =
        friendlistSecondNameOffset + bahamut::protocol::map::kSocialNameSize;

    BAHAMUT_REQUIRE(blacklistAdded.Succeeded(), "runtime blacklist added should succeed");
    BAHAMUT_REQUIRE(blacklistRemoved.Succeeded(), "runtime blacklist removed should succeed");
    BAHAMUT_REQUIRE(blacklist.Succeeded(), "runtime send blacklist should succeed");
    BAHAMUT_REQUIRE(friendlistAdded.Succeeded(), "runtime friendlist added should succeed");
    BAHAMUT_REQUIRE(friendlistRemoved.Succeeded(), "runtime friendlist removed should succeed");
    BAHAMUT_REQUIRE(friendlist.Succeeded(), "runtime send friendlist should succeed");
    BAHAMUT_REQUIRE(friendStatus.Succeeded(), "runtime friend status should succeed");
    BAHAMUT_REQUIRE((blacklistAdded.clientSends.size() == 1 && blacklistRemoved.clientSends.size() == 1 && blacklist.clientSends.size() == 1 && friendlistAdded.clientSends.size() == 1 && friendlistRemoved.clientSends.size() == 1 && friendlist.clientSends.size() == 1 && friendStatus.clientSends.size() == 1), "runtime social helpers should send one packet each");
    BAHAMUT_REQUIRE(HasOpcode(blacklistAdded.clientSends[0], bahamut::protocol::MapServerOpcode::BlacklistAdded), "runtime blacklist added should send BlacklistAdded");
    BAHAMUT_REQUIRE(blacklistAdded.clientSends[0].header.sourceId == 0x300, "runtime blacklist added should write source actor");
    BAHAMUT_REQUIRE(blacklistAdded.clientSends[0].payload.size() == bahamut::protocol::map::kBlacklistResultPayloadSize, "runtime blacklist added should use payload size");
    BAHAMUT_REQUIRE(ReadUInt8At(blacklistAdded.clientSends[0].payload, 0x00) == 1, "runtime blacklist added should write success flag");
    BAHAMUT_REQUIRE(PayloadMatchesString(blacklistAdded.clientSends[0], 0x01, "First Target"), "runtime blacklist added should write name");
    BAHAMUT_REQUIRE(HasOpcode(blacklistRemoved.clientSends[0], bahamut::protocol::MapServerOpcode::BlacklistRemoved), "runtime blacklist removed should send BlacklistRemoved");
    BAHAMUT_REQUIRE(ReadUInt8At(blacklistRemoved.clientSends[0].payload, 0x00) == 0, "runtime blacklist removed should write failure flag");
    BAHAMUT_REQUIRE(PayloadMatchesString(blacklistRemoved.clientSends[0], 0x01, "First Target"), "runtime blacklist removed should write name");
    BAHAMUT_REQUIRE(HasOpcode(blacklist.clientSends[0], bahamut::protocol::MapServerOpcode::SendBlacklist), "runtime send blacklist should send SendBlacklist");
    BAHAMUT_REQUIRE(blacklist.clientSends[0].payload.size() == bahamut::protocol::map::kSendBlacklistPayloadSize, "runtime send blacklist should use payload size");
    BAHAMUT_REQUIRE(ReadUInt32At(blacklist.clientSends[0].payload, bahamut::protocol::map::kSendBlacklistCountOffset) == 2, "runtime send blacklist should write count");
    BAHAMUT_REQUIRE(PayloadMatchesString(blacklist.clientSends[0], bahamut::protocol::map::kSendBlacklistNamesOffset, "First Target"), "runtime send blacklist should write first name");
    BAHAMUT_REQUIRE(PayloadMatchesString(blacklist.clientSends[0], bahamut::protocol::map::kSendBlacklistNamesOffset + bahamut::protocol::map::kSocialNameSize, "Second Target"), "runtime send blacklist should write second name");
    BAHAMUT_REQUIRE(HasOpcode(friendlistAdded.clientSends[0], bahamut::protocol::MapServerOpcode::FriendlistAdded), "runtime friendlist added should send FriendlistAdded");
    BAHAMUT_REQUIRE(friendlistAdded.clientSends[0].payload.size() == bahamut::protocol::map::kFriendlistAddedPayloadSize, "runtime friendlist added should use payload size");
    BAHAMUT_REQUIRE(ReadUInt64At(friendlistAdded.clientSends[0].payload, 0x00) == 0x1122334455667788, "runtime friendlist added should write friend id");
    BAHAMUT_REQUIRE((ReadUInt8At(friendlistAdded.clientSends[0].payload, 0x08) == 1 && ReadUInt8At(friendlistAdded.clientSends[0].payload, 0x09) == 1), "runtime friendlist added should write online and success flags");
    BAHAMUT_REQUIRE(PayloadMatchesString(friendlistAdded.clientSends[0], 0x0A, "Friend One"), "runtime friendlist added should write name");
    BAHAMUT_REQUIRE(HasOpcode(friendlistRemoved.clientSends[0], bahamut::protocol::MapServerOpcode::FriendlistRemoved), "runtime friendlist removed should send FriendlistRemoved");
    BAHAMUT_REQUIRE(friendlistRemoved.clientSends[0].payload.size() == bahamut::protocol::map::kFriendlistRemovedPayloadSize, "runtime friendlist removed should use payload size");
    BAHAMUT_REQUIRE(ReadUInt8At(friendlistRemoved.clientSends[0].payload, 0x00) == 0, "runtime friendlist removed should write failure flag");
    BAHAMUT_REQUIRE(PayloadMatchesString(friendlistRemoved.clientSends[0], 0x01, "Friend One"), "runtime friendlist removed should write name");
    BAHAMUT_REQUIRE(HasOpcode(friendlist.clientSends[0], bahamut::protocol::MapServerOpcode::SendFriendlist), "runtime send friendlist should send SendFriendlist");
    BAHAMUT_REQUIRE(friendlist.clientSends[0].payload.size() == bahamut::protocol::map::kSendFriendlistPayloadSize, "runtime send friendlist should use payload size");
    BAHAMUT_REQUIRE(ReadUInt32At(friendlist.clientSends[0].payload, bahamut::protocol::map::kSendFriendlistCountOffset) == 2, "runtime send friendlist should write count");
    BAHAMUT_REQUIRE(PayloadMatchesString(friendlist.clientSends[0], bahamut::protocol::map::kSendFriendlistEntriesOffset, "Friend One"), "runtime send friendlist should write first name");
    BAHAMUT_REQUIRE(ReadUInt64At(friendlist.clientSends[0].payload, friendlistFirstIdOffset) == 0x1122334455667788, "runtime send friendlist should write first id");
    BAHAMUT_REQUIRE(PayloadMatchesString(friendlist.clientSends[0], friendlistSecondNameOffset, "Friend Two"), "runtime send friendlist should write second name");
    BAHAMUT_REQUIRE(ReadUInt64At(friendlist.clientSends[0].payload, friendlistSecondIdOffset) == 0x8877665544332211, "runtime send friendlist should write second id");
    BAHAMUT_REQUIRE(HasOpcode(friendStatus.clientSends[0], bahamut::protocol::MapServerOpcode::FriendStatus), "runtime friend status should send FriendStatus");
    BAHAMUT_REQUIRE(friendStatus.clientSends[0].payload.size() == bahamut::protocol::map::kFriendStatusPayloadSize, "runtime friend status should use payload size");
    BAHAMUT_REQUIRE(ReadUInt32At(friendStatus.clientSends[0].payload, bahamut::protocol::map::kFriendStatusCountOffset) == 2, "runtime friend status should write count");
    BAHAMUT_REQUIRE(ReadUInt64At(friendStatus.clientSends[0].payload, bahamut::protocol::map::kFriendStatusEntriesOffset) == 0x1122334455667788, "runtime friend status should write first id");
    BAHAMUT_REQUIRE(ReadUInt64At(friendStatus.clientSends[0].payload, bahamut::protocol::map::kFriendStatusEntriesOffset + sizeof(std::uint64_t)) == 1, "runtime friend status should write first online flag");
    BAHAMUT_REQUIRE(ReadUInt64At(friendStatus.clientSends[0].payload, bahamut::protocol::map::kFriendStatusEntriesOffset + bahamut::protocol::map::kFriendStatusEntrySize) == 0x8877665544332211, "runtime friend status should write second id");
    BAHAMUT_REQUIRE(ReadUInt64At(friendStatus.clientSends[0].payload, bahamut::protocol::map::kFriendStatusEntriesOffset + bahamut::protocol::map::kFriendStatusEntrySize + sizeof(std::uint64_t)) == 0, "runtime friend status should write second online flag");
}

TEST_CASE("Social runtime is rejected without an actor", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    std::vector<std::string> blacklistNames = {
        "First Target"
    };

    bahamut::map::EventRuntimeResult result =
        runtime.Social().SendBlacklist(0x100, 0, blacklistNames);

    BAHAMUT_REQUIRE(!result.Succeeded(), "runtime social should reject missing actor");
    BAHAMUT_REQUIRE(result.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime social should report missing target");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "runtime social should not send without actor");
}

TEST_CASE("Group runtime sends support desk runtime packets", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    std::vector<std::string_view> faqTitles = {
        "Controls",
        "Account"
    };

    std::vector<std::string_view> issueStrings = {
        "Stuck",
        "Report"
    };

    bahamut::map::EventRuntimeResult faqList =
        runtime.Social().FaqListResponse(0x100, 0x300, faqTitles);
    bahamut::map::EventRuntimeResult faqBody =
        runtime.Social().FaqBodyResponse(0x100, 0x300, "Use support desk options.");
    bahamut::map::EventRuntimeResult issueList =
        runtime.Social().IssueListResponse(0x100, 0x300, issueStrings);
    bahamut::map::EventRuntimeResult startTicket =
        runtime.Social().StartGMTicket(0x100, 0x300, false);
    bahamut::map::EventRuntimeResult ticket =
        runtime.Social().GMTicket(0x100, 0x300, "Need help", "Please review this ticket.");
    bahamut::map::EventRuntimeResult sent =
        runtime.Social().GMTicketSentResponse(0x100, 0x300, true);
    bahamut::map::EventRuntimeResult endTicket =
        runtime.Social().EndGMTicket(0x100, 0x300);

    BAHAMUT_REQUIRE(faqList.Succeeded(), "runtime FAQ list should succeed");
    BAHAMUT_REQUIRE(faqBody.Succeeded(), "runtime FAQ body should succeed");
    BAHAMUT_REQUIRE(issueList.Succeeded(), "runtime issue list should succeed");
    BAHAMUT_REQUIRE(startTicket.Succeeded(), "runtime start GM ticket should succeed");
    BAHAMUT_REQUIRE(ticket.Succeeded(), "runtime GM ticket should succeed");
    BAHAMUT_REQUIRE(sent.Succeeded(), "runtime GM ticket sent response should succeed");
    BAHAMUT_REQUIRE(endTicket.Succeeded(), "runtime end GM ticket should succeed");
    BAHAMUT_REQUIRE((faqList.clientSends.size() == 1 && faqBody.clientSends.size() == 1 && issueList.clientSends.size() == 1 && startTicket.clientSends.size() == 1 && ticket.clientSends.size() == 1 && sent.clientSends.size() == 1 && endTicket.clientSends.size() == 1), "runtime support desk helpers should send one packet each");
    BAHAMUT_REQUIRE(HasOpcode(faqList.clientSends[0], bahamut::protocol::MapServerOpcode::FaqListResponse), "runtime FAQ list should send FaqListResponse");
    BAHAMUT_REQUIRE(faqList.clientSends[0].header.sourceId == 0x300, "runtime FAQ list should write source actor");
    BAHAMUT_REQUIRE(faqList.clientSends[0].payload.size() == bahamut::protocol::map::kFaqListResponsePayloadSize, "runtime FAQ list should use payload size");
    BAHAMUT_REQUIRE(PayloadMatchesString(faqList.clientSends[0], 0x00, "Controls"), "runtime FAQ list should write first title");
    BAHAMUT_REQUIRE(PayloadMatchesString(faqList.clientSends[0], bahamut::protocol::map::kFaqListResponseTitleSize, "Account"), "runtime FAQ list should write second title");
    BAHAMUT_REQUIRE(HasOpcode(faqBody.clientSends[0], bahamut::protocol::MapServerOpcode::FaqBodyResponse), "runtime FAQ body should send FaqBodyResponse");
    BAHAMUT_REQUIRE(faqBody.clientSends[0].payload.size() == bahamut::protocol::map::kFaqBodyResponsePayloadSize, "runtime FAQ body should use payload size");
    BAHAMUT_REQUIRE(ReadUInt32At(faqBody.clientSends[0].payload, 0x00) == 0, "runtime FAQ body should write zero header");
    BAHAMUT_REQUIRE(PayloadMatchesString(faqBody.clientSends[0], bahamut::protocol::map::kFaqBodyResponseTextOffset, "Use support desk options."), "runtime FAQ body should write body text");
    BAHAMUT_REQUIRE(HasOpcode(issueList.clientSends[0], bahamut::protocol::MapServerOpcode::IssueListResponse), "runtime issue list should send IssueListResponse");
    BAHAMUT_REQUIRE(issueList.clientSends[0].payload.size() == bahamut::protocol::map::kIssueListResponsePayloadSize, "runtime issue list should use payload size");
    BAHAMUT_REQUIRE(PayloadMatchesString(issueList.clientSends[0], 0x00, "Stuck"), "runtime issue list should write first issue");
    BAHAMUT_REQUIRE(PayloadMatchesString(issueList.clientSends[0], bahamut::protocol::map::kIssueListResponseIssueSize, "Report"), "runtime issue list should write second issue");
    BAHAMUT_REQUIRE(HasOpcode(startTicket.clientSends[0], bahamut::protocol::MapServerOpcode::StartGMTicket), "runtime start GM ticket should send StartGMTicket");
    BAHAMUT_REQUIRE(startTicket.clientSends[0].payload.size() == bahamut::protocol::map::kStartGmTicketPayloadSize, "runtime start GM ticket should use payload size");
    BAHAMUT_REQUIRE(ReadUInt8At(startTicket.clientSends[0].payload, 0x00) == 0, "runtime start GM ticket should write start flag");
    BAHAMUT_REQUIRE(HasOpcode(ticket.clientSends[0], bahamut::protocol::MapServerOpcode::GMTicket), "runtime GM ticket should send GMTicket");
    BAHAMUT_REQUIRE(ticket.clientSends[0].payload.size() == bahamut::protocol::map::kGmTicketPayloadSize, "runtime GM ticket should use payload size");
    BAHAMUT_REQUIRE(PayloadMatchesString(ticket.clientSends[0], 0x00, "Need help"), "runtime GM ticket should write title");
    BAHAMUT_REQUIRE(PayloadMatchesString(ticket.clientSends[0], bahamut::protocol::map::kGmTicketBodyOffset, "Please review this ticket."), "runtime GM ticket should write body");
    BAHAMUT_REQUIRE(HasOpcode(sent.clientSends[0], bahamut::protocol::MapServerOpcode::GMTicketSentResponse), "runtime GM ticket sent response should send GMTicketSentResponse");
    BAHAMUT_REQUIRE(sent.clientSends[0].payload.size() == bahamut::protocol::map::kGmTicketSentResponsePayloadSize, "runtime GM ticket sent response should use payload size");
    BAHAMUT_REQUIRE(ReadUInt8At(sent.clientSends[0].payload, 0x00) == 1, "runtime GM ticket sent response should write sent flag");
    BAHAMUT_REQUIRE(HasOpcode(endTicket.clientSends[0], bahamut::protocol::MapServerOpcode::EndGMTicket), "runtime end GM ticket should send EndGMTicket");
    BAHAMUT_REQUIRE(endTicket.clientSends[0].payload.size() == bahamut::protocol::map::kEndGmTicketPayloadSize, "runtime end GM ticket should use payload size");
    BAHAMUT_REQUIRE(ReadUInt8At(endTicket.clientSends[0].payload, 0x00) == 1, "runtime end GM ticket should write end flag");
}

TEST_CASE("Group runtime delivers a support desk failure reply with its error", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(session != nullptr, "support desk failure setup should have session");
    session->character.reset();

    const auto request = bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(bahamut::protocol::MapClientOpcode::EndGMTicketRequest), 0x100, {});
    BAHAMUT_REQUIRE(request.has_value(), "support desk failure request should build");

    const auto bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "support desk failure stream should build");

    const bahamut::map::MapRuntimeResult result = runtime.ProcessClientPacketStream(*bytes);

    BAHAMUT_REQUIRE(result.packetError == bahamut::map::MapPacketProcessorError::MissingCharacter, "runtime should still report the failure");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "runtime should deliver the failure reply");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::EndGMTicket), "runtime failure reply should be EndGMTicket");
    BAHAMUT_REQUIRE(ReadUInt8At(result.clientSends[0].payload, 0x00) == 0, "runtime failure reply should write false flag");
}

TEST_CASE("Support desk runtime is rejected without an actor", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    std::vector<std::string_view> faqTitles = {
        "Controls"
    };

    bahamut::map::EventRuntimeResult result =
        runtime.Social().FaqListResponse(0x100, 0, faqTitles);

    BAHAMUT_REQUIRE(!result.Succeeded(), "runtime support desk should reject missing actor");
    BAHAMUT_REQUIRE(result.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime support desk should report missing target");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "runtime support desk should not send without actor");
}

TEST_CASE("Group runtime sends inventory change packets", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::map::EventRuntimeResult begin =
        runtime.Inventory().InventoryBeginChange(0x100, 0x300, true);
    bahamut::map::EventRuntimeResult end =
        runtime.Inventory().InventoryEndChange(0x100, 0x300);

    BAHAMUT_REQUIRE(begin.Succeeded(), "runtime inventory begin change should succeed");
    BAHAMUT_REQUIRE(end.Succeeded(), "runtime inventory end change should succeed");
    BAHAMUT_REQUIRE((begin.clientSends.size() == 1 && end.clientSends.size() == 1), "runtime inventory change helpers should send one packet each");
    BAHAMUT_REQUIRE(HasOpcode(begin.clientSends[0], bahamut::protocol::MapServerOpcode::InventoryBeginChange), "runtime inventory begin change should send InventoryBeginChange");
    BAHAMUT_REQUIRE(begin.clientSends[0].header.sourceId == 0x300, "runtime inventory begin change should write source actor");
    BAHAMUT_REQUIRE(begin.clientSends[0].payload.size() == 0x08, "runtime inventory begin change should use payload size");
    BAHAMUT_REQUIRE(ReadUInt8At(begin.clientSends[0].payload, 0x00) == 2, "runtime inventory begin change should write clear item package flag");
    BAHAMUT_REQUIRE(HasOpcode(end.clientSends[0], bahamut::protocol::MapServerOpcode::InventoryEndChange), "runtime inventory end change should send InventoryEndChange");
    BAHAMUT_REQUIRE(end.clientSends[0].header.sourceId == 0x300, "runtime inventory end change should write source actor");
    BAHAMUT_REQUIRE(end.clientSends[0].payload.size() == 0x08, "runtime inventory end change should use payload size");
    BAHAMUT_REQUIRE(ReadUInt8At(end.clientSends[0].payload, 0x00) == 0, "runtime inventory end change should zero payload");
}

TEST_CASE("Inventory runtime is rejected without an actor", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::map::EventRuntimeResult begin =
        runtime.Inventory().InventoryBeginChange(0x100, 0);
    bahamut::map::EventRuntimeResult end =
        runtime.Inventory().InventoryEndChange(0x100, 0);

    BAHAMUT_REQUIRE(!begin.Succeeded(), "runtime inventory begin change should reject missing actor");
    BAHAMUT_REQUIRE(begin.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime inventory begin change should report missing target");
    BAHAMUT_REQUIRE(begin.clientSends.empty(), "runtime inventory begin change should not send without actor");
    BAHAMUT_REQUIRE(!end.Succeeded(), "runtime inventory end change should reject missing actor");
    BAHAMUT_REQUIRE(end.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime inventory end change should report missing target");
    BAHAMUT_REQUIRE(end.clientSends.empty(), "runtime inventory end change should not send without actor");
}

TEST_CASE("Group runtime sends search shell runtime packets", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::map::EventRuntimeResult begin =
        runtime.Social().ItemSearchResultsBegin(0x100, 0x300);
    bahamut::map::EventRuntimeResult end =
        runtime.Social().ItemSearchResultsEnd(0x100, 0x300);
    bahamut::map::EventRuntimeResult close =
        runtime.Social().ItemSearchClose(0x100, 0x300);
    bahamut::map::EventRuntimeResult retainerBody =
        runtime.Social().RetainerResultBody(0x100, 0x300);
    bahamut::map::EventRuntimeResult retainerUpdate =
        runtime.Social().RetainerResultUpdate(0x100, 0x300);
    bahamut::map::EventRuntimeResult retainerEndSuccess =
        runtime.Social().RetainerResultEnd(0x100, 0x300, true);
    bahamut::map::EventRuntimeResult retainerEndFailure =
        runtime.Social().RetainerResultEnd(0x100, 0x300, false);
    bahamut::map::EventRuntimeResult retainerHistory =
        runtime.Social().RetainerSearchHistory(0x100, 0x300, true);

    BAHAMUT_REQUIRE(begin.Succeeded(), "runtime item search begin should succeed");
    BAHAMUT_REQUIRE(end.Succeeded(), "runtime item search end should succeed");
    BAHAMUT_REQUIRE(close.Succeeded(), "runtime item search close should succeed");
    BAHAMUT_REQUIRE(retainerBody.Succeeded(), "runtime retainer result body should succeed");
    BAHAMUT_REQUIRE(retainerUpdate.Succeeded(), "runtime retainer result update should succeed");
    BAHAMUT_REQUIRE(retainerEndSuccess.Succeeded(), "runtime retainer result end success should succeed");
    BAHAMUT_REQUIRE(retainerEndFailure.Succeeded(), "runtime retainer result end failure should succeed");
    BAHAMUT_REQUIRE(retainerHistory.Succeeded(), "runtime retainer search history should succeed");
    BAHAMUT_REQUIRE((begin.clientSends.size() == 1 && end.clientSends.size() == 1 && close.clientSends.size() == 1 && retainerBody.clientSends.size() == 1 && retainerUpdate.clientSends.size() == 1 && retainerEndSuccess.clientSends.size() == 1 && retainerEndFailure.clientSends.size() == 1 && retainerHistory.clientSends.size() == 1), "runtime search helpers should send one packet each");
    BAHAMUT_REQUIRE(HasOpcode(begin.clientSends[0], bahamut::protocol::MapServerOpcode::ItemSearchResultsBegin), "runtime item search begin should send ItemSearchResultsBegin");
    BAHAMUT_REQUIRE(begin.clientSends[0].header.sourceId == 0x300, "runtime item search begin should write source actor");
    BAHAMUT_REQUIRE(begin.clientSends[0].payload.size() == bahamut::protocol::map::kItemSearchResultsBeginPayloadSize, "runtime item search begin should use payload size");
    BAHAMUT_REQUIRE(ReadUInt8At(begin.clientSends[0].payload, 0x00) == 0, "runtime item search begin should zero payload");
    BAHAMUT_REQUIRE(HasOpcode(end.clientSends[0], bahamut::protocol::MapServerOpcode::ItemSearchResultsEnd), "runtime item search end should send ItemSearchResultsEnd");
    BAHAMUT_REQUIRE(end.clientSends[0].payload.size() == bahamut::protocol::map::kItemSearchResultsEndPayloadSize, "runtime item search end should use payload size");
    BAHAMUT_REQUIRE(ReadUInt8At(end.clientSends[0].payload, 0x00) == 0, "runtime item search end should zero payload");
    BAHAMUT_REQUIRE(HasOpcode(close.clientSends[0], bahamut::protocol::MapServerOpcode::ItemSearchClose), "runtime item search close should send ItemSearchClose");
    BAHAMUT_REQUIRE(close.clientSends[0].payload.size() == bahamut::protocol::map::kItemSearchClosePayloadSize, "runtime item search close should use payload size");
    BAHAMUT_REQUIRE(ReadUInt8At(close.clientSends[0].payload, 0x00) == 0, "runtime item search close should zero payload");
    BAHAMUT_REQUIRE(HasOpcode(retainerBody.clientSends[0], bahamut::protocol::MapServerOpcode::RetainerResultBody), "runtime retainer result body should send RetainerResultBody");
    BAHAMUT_REQUIRE(retainerBody.clientSends[0].payload.size() == bahamut::protocol::map::kRetainerResultBodyPayloadSize, "runtime retainer result body should use payload size");
    BAHAMUT_REQUIRE(ReadUInt8At(retainerBody.clientSends[0].payload, 0x00) == 0, "runtime retainer result body should zero payload");
    BAHAMUT_REQUIRE(HasOpcode(retainerUpdate.clientSends[0], bahamut::protocol::MapServerOpcode::RetainerResultUpdate), "runtime retainer result update should send RetainerResultUpdate");
    BAHAMUT_REQUIRE(retainerUpdate.clientSends[0].payload.size() == bahamut::protocol::map::kRetainerResultUpdatePayloadSize, "runtime retainer result update should use payload size");
    BAHAMUT_REQUIRE(ReadUInt8At(retainerUpdate.clientSends[0].payload, 0x00) == 0, "runtime retainer result update should zero payload");
    BAHAMUT_REQUIRE(HasOpcode(retainerEndSuccess.clientSends[0], bahamut::protocol::MapServerOpcode::RetainerResultEnd), "runtime retainer result end should send RetainerResultEnd");
    BAHAMUT_REQUIRE(retainerEndSuccess.clientSends[0].payload.size() == bahamut::protocol::map::kRetainerResultEndPayloadSize, "runtime retainer result end should use payload size");
    BAHAMUT_REQUIRE(ReadUInt8At(retainerEndSuccess.clientSends[0].payload, bahamut::protocol::map::kRetainerResultEndSuccessOffset) == 1, "runtime retainer result end should write success flag");
    BAHAMUT_REQUIRE(ReadUInt8At(retainerEndFailure.clientSends[0].payload, bahamut::protocol::map::kRetainerResultEndSuccessOffset) == 0, "runtime retainer result end should write failure flag");
    BAHAMUT_REQUIRE(HasOpcode(retainerHistory.clientSends[0], bahamut::protocol::MapServerOpcode::RetainerSearchHistory), "runtime retainer search history should send RetainerSearchHistory");
    BAHAMUT_REQUIRE(retainerHistory.clientSends[0].payload.size() == bahamut::protocol::map::kRetainerSearchHistoryPayloadSize, "runtime retainer search history should use payload size");
    BAHAMUT_REQUIRE(ReadUInt8At(retainerHistory.clientSends[0].payload, bahamut::protocol::map::kRetainerSearchHistoryCountOffset) == 0, "runtime retainer search history should send no rows");
    BAHAMUT_REQUIRE(ReadUInt8At(retainerHistory.clientSends[0].payload, bahamut::protocol::map::kRetainerSearchHistoryEndedOffset) == bahamut::protocol::map::kRetainerSearchHistoryEndedValue, "runtime retainer search history should write ended marker");
}

TEST_CASE("Group runtime sends the item search results body", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    std::vector<bahamut::protocol::map::ItemSearchResult> results = {
        { 101, 2 },
        { 202, 4 },
        { 303, 8 }
    };

    bahamut::map::EventRuntimeResult result =
        runtime.Social().ItemSearchResultsBody(0x100, 0x300, results, 1);

    BAHAMUT_REQUIRE(result.Succeeded(), "runtime item search body should succeed");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "runtime item search body should send one packet");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::ItemSearchResultsBody), "runtime item search body should send ItemSearchResultsBody");
    BAHAMUT_REQUIRE(result.clientSends[0].header.sourceId == 0x300, "runtime item search body should write source actor");
    BAHAMUT_REQUIRE(result.clientSends[0].payload.size() == bahamut::protocol::map::kItemSearchResultsBodyPayloadSize, "runtime item search body should use payload size");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[0].payload, bahamut::protocol::map::kItemSearchResultsBodyCountOffset) == 2, "runtime item search body should write chunk count");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[0].payload, bahamut::protocol::map::kItemSearchResultsBodyItemIdsOffset) == 202, "runtime item search body should write first item id from offset");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[0].payload, bahamut::protocol::map::kItemSearchResultsBodyItemCountsOffset) == 4, "runtime item search body should write first item count");
}

TEST_CASE("Group runtime sends the item search results sequence", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    std::vector<bahamut::protocol::map::ItemSearchResult> results;
    for (std::uint32_t index = 0; index < 130; ++index)
    {
        results.push_back({ 1000 + index, 2000 + index });
    }

    bahamut::map::EventRuntimeResult result =
        runtime.Social().ItemSearchResults(0x100, 0x300, results);

    BAHAMUT_REQUIRE(result.Succeeded(), "runtime item search sequence should succeed");
    BAHAMUT_REQUIRE(result.clientSends.size() == 5, "runtime item search sequence should send begin, three bodies, end");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::ItemSearchResultsBegin), "runtime item search sequence should begin");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[1], bahamut::protocol::MapServerOpcode::ItemSearchResultsBody), "runtime item search sequence should send first body");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[1].payload, bahamut::protocol::map::kItemSearchResultsBodyCountOffset) == bahamut::protocol::map::kItemSearchResultsBodyCapacity, "runtime item search sequence should fill first body");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[1].payload, bahamut::protocol::map::kItemSearchResultsBodyItemIdsOffset) == 1000, "runtime item search sequence should start first chunk at zero");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[2].payload, bahamut::protocol::map::kItemSearchResultsBodyItemIdsOffset) == 1064, "runtime item search sequence should start second chunk at capacity");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[3].payload, bahamut::protocol::map::kItemSearchResultsBodyCountOffset) == 2, "runtime item search sequence should size final chunk");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[3].payload, bahamut::protocol::map::kItemSearchResultsBodyItemIdsOffset) == 1128, "runtime item search sequence should start final chunk at final offset");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[4], bahamut::protocol::MapServerOpcode::ItemSearchResultsEnd), "runtime item search sequence should end");
}

TEST_CASE("Group runtime sends an empty item search results sequence", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    std::vector<bahamut::protocol::map::ItemSearchResult> results;
    bahamut::map::EventRuntimeResult                      result =
        runtime.Social().ItemSearchResults(0x100, 0x300, results);

    BAHAMUT_REQUIRE(result.Succeeded(), "runtime empty item search sequence should succeed");
    BAHAMUT_REQUIRE(result.clientSends.size() == 3, "runtime empty item search sequence should send begin, empty body, end");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::ItemSearchResultsBegin), "runtime empty item search sequence should begin");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[1], bahamut::protocol::MapServerOpcode::ItemSearchResultsBody), "runtime empty item search sequence should send body");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[1].payload, bahamut::protocol::map::kItemSearchResultsBodyCountOffset) == 0, "runtime empty item search sequence should write zero body count");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[2], bahamut::protocol::MapServerOpcode::ItemSearchResultsEnd), "runtime empty item search sequence should end");
}

TEST_CASE("Group runtime sends a player search info result", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    std::vector<bahamut::protocol::game::support::PlayerSearchResult> results = {
        { "First Player", "", 1, 2, 3, 4, 5, 23001 },
        { "Second Player", "", 6, 7, 8, 9, 10, 23002 }
    };

    bahamut::map::EventRuntimeResult result =
        runtime.Social().PlayerSearchInfoResult(0x100, 0x300, 0x88776655, static_cast<bahamut::protocol::game::support::PlayerSearchCompletion>(0xAA), results, 1);

    BAHAMUT_REQUIRE(result.Succeeded(), "runtime player search info result should succeed");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "runtime player search info result should send one packet");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::PlayerSearchInfoResult), "runtime player search info result should send PlayerSearchInfoResult");
    BAHAMUT_REQUIRE(result.clientSends[0].header.sourceId == 0x300, "runtime player search info result should write source actor");
    BAHAMUT_REQUIRE(result.clientSends[0].payload.size() == bahamut::protocol::map::kPlayerSearchInfoResultPayloadSize, "runtime player search info result should use payload size");
    BAHAMUT_REQUIRE(ReadUInt8At(result.clientSends[0].payload, bahamut::protocol::map::kPlayerSearchInfoResultHeaderSize + bahamut::protocol::map::kPlayerSearchInfoResultPreferredClassOffset) == 6, "runtime player search info result should write preferred class");
    BAHAMUT_REQUIRE(ReadUInt16At(result.clientSends[0].payload, bahamut::protocol::map::kPlayerSearchInfoResultHeaderSize + bahamut::protocol::map::kPlayerSearchInfoResultCurrentZoneOffset) == 23002, "runtime player search info result should write zone");
    BAHAMUT_REQUIRE(PayloadMatchesString(result.clientSends[0], bahamut::protocol::map::kPlayerSearchInfoResultHeaderSize + bahamut::protocol::map::kPlayerSearchInfoResultNameOffset, "Second Player"), "runtime player search info result should write name");
}

TEST_CASE("Group runtime sends a player search comment result", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    std::vector<bahamut::protocol::game::support::PlayerSearchResult> results = {
        { "First Player", "first comment", 1, 2, 3, 4, 5, 23001 },
        { "Second Player", "Looking for party", 6, 7, 8, 9, 10, 23002 }
    };

    bahamut::map::EventRuntimeResult result =
        runtime.Social().PlayerSearchCommentResult(0x100, 0x300, 0x88776655, static_cast<bahamut::protocol::game::support::PlayerSearchCompletion>(0xAA), results, 1);

    BAHAMUT_REQUIRE(result.Succeeded(), "runtime player search comment result should succeed");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "runtime player search comment result should send one packet");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::PlayerSearchCommentResult), "runtime player search comment result should send PlayerSearchCommentResult");
    BAHAMUT_REQUIRE(result.clientSends[0].header.sourceId == 0x300, "runtime player search comment result should write source actor");
    BAHAMUT_REQUIRE(result.clientSends[0].payload.size() == bahamut::protocol::map::kPlayerSearchCommentResultPayloadSize, "runtime player search comment result should use payload size");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[0].payload, bahamut::protocol::map::kPlayerSearchCommentResultSessionIdOffset) == 0x88776655, "runtime player search comment result should write session id");
    BAHAMUT_REQUIRE(ReadUInt8At(result.clientSends[0].payload, bahamut::protocol::map::kPlayerSearchCommentResultCountOffset) == 1, "runtime player search comment result should write count");
    BAHAMUT_REQUIRE(ReadUInt8At(result.clientSends[0].payload, bahamut::protocol::map::kPlayerSearchCommentResultResultCodeOffset) == 0xAA, "runtime player search comment result should write result code");
    BAHAMUT_REQUIRE(ReadUInt8At(result.clientSends[0].payload, bahamut::protocol::map::kPlayerSearchCommentResultIndexOffset) == 1, "runtime player search comment result should write absolute result index");
    BAHAMUT_REQUIRE(PayloadMatchesString(result.clientSends[0], bahamut::protocol::map::kPlayerSearchCommentResultCommentOffset, "Looking for party"), "runtime player search comment result should write comment");
}

TEST_CASE("Search shell runtime is rejected without an actor", "[map][map-runtime-group-social]")
{
    PrimedMapRuntime          primed(MakeCharacter());
    bahamut::map::MapRuntime& runtime = primed.runtime;

    bahamut::map::EventRuntimeResult begin =
        runtime.Social().ItemSearchResultsBegin(0x100, 0);
    std::vector<bahamut::protocol::map::ItemSearchResult> results = {
        { 101, 2 }
    };
    bahamut::map::EventRuntimeResult body =
        runtime.Social().ItemSearchResultsBody(0x100, 0, results);
    bahamut::map::EventRuntimeResult sequence =
        runtime.Social().ItemSearchResults(0x100, 0, results);
    bahamut::map::EventRuntimeResult retainerBody =
        runtime.Social().RetainerResultBody(0x100, 0);
    bahamut::map::EventRuntimeResult retainerEnd =
        runtime.Social().RetainerResultEnd(0x100, 0, true);
    bahamut::map::EventRuntimeResult retainerHistory =
        runtime.Social().RetainerSearchHistory(0x100, 0, false);
    std::vector<bahamut::protocol::game::support::PlayerSearchResult> players = {
        { "First Player", "", 1, 2, 3, 4, 5, 23001 }
    };
    bahamut::map::EventRuntimeResult playerInfo =
        runtime.Social().PlayerSearchInfoResult(0x100, 0, 0, bahamut::protocol::game::support::PlayerSearchCompletion::None, players);
    bahamut::map::EventRuntimeResult playerComment =
        runtime.Social().PlayerSearchCommentResult(0x100, 0, 0, bahamut::protocol::game::support::PlayerSearchCompletion::None, players);

    BAHAMUT_REQUIRE(!begin.Succeeded(), "runtime item search begin should reject missing actor");
    BAHAMUT_REQUIRE(begin.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime item search begin should report missing target");
    BAHAMUT_REQUIRE(begin.clientSends.empty(), "runtime item search begin should not send without actor");
    BAHAMUT_REQUIRE(!body.Succeeded(), "runtime item search body should reject missing actor");
    BAHAMUT_REQUIRE(body.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime item search body should report missing target");
    BAHAMUT_REQUIRE(body.clientSends.empty(), "runtime item search body should not send without actor");
    BAHAMUT_REQUIRE(!sequence.Succeeded(), "runtime item search sequence should reject missing actor");
    BAHAMUT_REQUIRE(sequence.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime item search sequence should report missing target");
    BAHAMUT_REQUIRE(sequence.clientSends.empty(), "runtime item search sequence should not send without actor");
    BAHAMUT_REQUIRE(!retainerBody.Succeeded(), "runtime retainer result body should reject missing actor");
    BAHAMUT_REQUIRE(retainerBody.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime retainer result body should report missing target");
    BAHAMUT_REQUIRE(retainerBody.clientSends.empty(), "runtime retainer result body should not send without actor");
    BAHAMUT_REQUIRE(!retainerEnd.Succeeded(), "runtime retainer result end should reject missing actor");
    BAHAMUT_REQUIRE(retainerEnd.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime retainer result end should report missing target");
    BAHAMUT_REQUIRE(retainerEnd.clientSends.empty(), "runtime retainer result end should not send without actor");
    BAHAMUT_REQUIRE(!retainerHistory.Succeeded(), "runtime retainer search history should reject missing actor");
    BAHAMUT_REQUIRE(retainerHistory.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime retainer search history should report missing target");
    BAHAMUT_REQUIRE(retainerHistory.clientSends.empty(), "runtime retainer search history should not send without actor");
    BAHAMUT_REQUIRE(!playerInfo.Succeeded(), "runtime player search info result should reject missing actor");
    BAHAMUT_REQUIRE(playerInfo.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime player search info result should report missing target");
    BAHAMUT_REQUIRE(playerInfo.clientSends.empty(), "runtime player search info result should not send without actor");
    BAHAMUT_REQUIRE(!playerComment.Succeeded(), "runtime player search comment result should reject missing actor");
    BAHAMUT_REQUIRE(playerComment.error == bahamut::map::EventRuntimeError::MissingEventTarget, "runtime player search comment result should report missing target");
    BAHAMUT_REQUIRE(playerComment.clientSends.empty(), "runtime player search comment result should not send without actor");
}

TEST_CASE("Group runtime forwards an actor work update", "[map][map-runtime-group-social]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    std::optional<bahamut::protocol::SubPacket> request =
        BuildActorWorkUpdatePacket(0x100, 0x100, "charaWork/exp");

    BAHAMUT_REQUIRE((login.has_value() && request.has_value()), "runtime parameter data packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login, *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "runtime parameter data stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "runtime parameter data stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 3, "runtime parameter data stream should keep packet events");
    BAHAMUT_REQUIRE(result.events[2].action == bahamut::map::MapSessionAction::ActorWorkUpdated, "runtime parameter data should preserve action");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "runtime parameter data should forward one client send");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::SetActorProperty), "runtime parameter data should send SetActorProperty");
    BAHAMUT_REQUIRE((session != nullptr && session->lastActorWorkUpdateName == "charaWork/exp"), "runtime parameter data should store parameter name");
    BAHAMUT_REQUIRE((session != nullptr && session->charaExperiencePosition == bahamut::map::kCharaExperienceChunkSize), "runtime parameter data should advance character experience chunk position");
}

TEST_CASE("The requested data contract preserves shapes", "[map][map-runtime-group-social]")
{
    constexpr std::uint32_t                   requestedIndex = 1;
    const bahamut::map::RequestedDataContract activeGuildleve =
        bahamut::map::BuildRequestInformationRequestedDataContract(requestedIndex);
    const bahamut::map::RequestedDataContract questData =
        bahamut::map::BuildRequestQuestJournalDataContract(120005, 3);
    const bahamut::map::RequestedDataContract questMap =
        bahamut::map::BuildRequestQuestJournalMapContract(120005);

    BAHAMUT_REQUIRE(activeGuildleve.kind == bahamut::map::RequestedDataContractKind::ActiveGuildleve, "requested-data contract should classify activegl");
    BAHAMUT_REQUIRE(activeGuildleve.dataName == "activegl", "requested-data contract should preserve activegl data name");
    BAHAMUT_REQUIRE(activeGuildleve.arguments.size() == 11, "requested-data activegl contract should preserve argument count");
    BAHAMUT_REQUIRE((activeGuildleve.arguments[0].type == bahamut::map::RequestedDataArgumentType::String && activeGuildleve.arguments[0].stringValue == "requestedData"), "requested-data activegl contract should preserve packet name");
    BAHAMUT_REQUIRE((activeGuildleve.arguments[1].type == bahamut::map::RequestedDataArgumentType::String && activeGuildleve.arguments[1].stringValue == "activegl"), "requested-data activegl contract should preserve data name argument");
    BAHAMUT_REQUIRE((activeGuildleve.arguments[2].type == bahamut::map::RequestedDataArgumentType::Number && activeGuildleve.arguments[2].numberValue == requestedIndex), "requested-data activegl contract should preserve sourced numeric argument");
    BAHAMUT_REQUIRE(std::all_of(activeGuildleve.arguments.begin() + 3, activeGuildleve.arguments.end(), [](const auto& argument)
                                {
                                    return argument.type == bahamut::map::RequestedDataArgumentType::Number && argument.numberValue == 0;
                                }),
                    "requested-data activegl contract should provide numeric A1 through A8 defaults");
    BAHAMUT_REQUIRE(questData.kind == bahamut::map::RequestedDataContractKind::QuestData, "requested-data contract should classify qtdata");
    BAHAMUT_REQUIRE((questData.dataName == "qtdata" && questData.arguments.size() == 4), "requested-data qtdata contract should preserve argument shape");
    BAHAMUT_REQUIRE((questData.arguments[2].type == bahamut::map::RequestedDataArgumentType::Number && questData.arguments[2].numberValue == 120005), "requested-data qtdata contract should preserve quest id");
    BAHAMUT_REQUIRE((questData.arguments[3].type == bahamut::map::RequestedDataArgumentType::Number && questData.arguments[3].numberValue == 3), "requested-data qtdata contract should preserve quest phase");
    BAHAMUT_REQUIRE(questMap.kind == bahamut::map::RequestedDataContractKind::QuestMap, "requested-data contract should classify qtmap");
    BAHAMUT_REQUIRE((questMap.dataName == "qtmap" && questMap.arguments.size() == 3), "requested-data qtmap contract should preserve argument shape");
    BAHAMUT_REQUIRE((questMap.arguments[2].type == bahamut::map::RequestedDataArgumentType::Number && questMap.arguments[2].numberValue == 120005), "requested-data qtmap contract should preserve quest id");
    BAHAMUT_REQUIRE(!questMap.hasSourceBackedQuestMapPayload, "requested-data qtmap contract should keep map payload blocked");
}

TEST_CASE("Group runtime captures a requested data parameter request", "[map][map-runtime-group-social]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    std::optional<bahamut::protocol::SubPacket> request =
        BuildActorWorkUpdatePacket(0x100, 0x100, "requestedData");

    BAHAMUT_REQUIRE(request.has_value(), "runtime requested-data packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "runtime requested-data stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "runtime requested-data stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 2, "runtime requested-data stream should keep packet events");
    BAHAMUT_REQUIRE(result.events[1].action == bahamut::map::MapSessionAction::ActorWorkUpdated, "runtime requested-data should preserve parameter action");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "runtime requested-data contract should not fabricate user data");
    BAHAMUT_REQUIRE((session != nullptr && session->lastActorWorkUpdateName == "requestedData"), "runtime requested-data should store parameter name");
    BAHAMUT_REQUIRE((session != nullptr && session->charaExperiencePosition == 0), "runtime requested-data should not advance character experience chunks");
}

TEST_CASE("Group runtime routes the Lua requested data action", "[map][map-runtime-group-social]")
{
    constexpr std::uint32_t requestedIndex = 15;
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime          luaRuntime;

    bahamut::map::MapLuaRuntimeAction action;
    action.kind = bahamut::map::MapLuaRuntimeActionKind::SendUserData;

    bahamut::map::MapLuaRuntimeActionArgument packetName;
    packetName.type        = bahamut::map::MapLuaRuntimeActionArgumentType::String;
    packetName.stringValue = "requestedData";
    bahamut::map::MapLuaRuntimeActionArgument dataName;
    dataName.type        = bahamut::map::MapLuaRuntimeActionArgumentType::String;
    dataName.stringValue = "activegl";
    bahamut::map::MapLuaRuntimeActionArgument activeGuildleveId;
    activeGuildleveId.type        = bahamut::map::MapLuaRuntimeActionArgumentType::Number;
    activeGuildleveId.numberValue = requestedIndex;

    action.luaParams.push_back(packetName);
    action.luaParams.push_back(dataName);
    action.luaParams.push_back(activeGuildleveId);
    for (std::size_t index = 0; index < 7; ++index)
    {
        action.luaParams.push_back({});
    }
    luaRuntime.eventRuntimeActions.push_back(std::move(action));

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x100, kEventOwnerActorId, 0x410, 0x510, 2, "commandRequest", { 0x0F });

    BAHAMUT_REQUIRE(eventStart.has_value(), "runtime requested-data Lua action packets should build");

    bahamut::map::MapRuntimeResult beginResult =
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true });
    bahamut::map::MapRuntimeResult  startResult = ProcessClientPacket(runtime, *eventStart);
    const bahamut::map::MapSession* session     = runtime.Sessions().GetSession(0x100);

    BAHAMUT_REQUIRE(beginResult.Succeeded(), "runtime requested-data Lua action should prime session");
    BAHAMUT_REQUIRE(startResult.Succeeded(), "runtime requested-data Lua action should process event");
    BAHAMUT_REQUIRE(startResult.clientSends.size() == 1, "runtime requested-data Lua action should send one packet");

    const bahamut::protocol::SubPacket& packet       = startResult.clientSends[0];
    const std::vector<std::uint8_t>     expectedTail = {
        0x00, 0x00, 0x00, 0x00, 0x0F, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x0F
    };
    BAHAMUT_REQUIRE((packet.payload.size() >= 25 + expectedTail.size() && std::equal(expectedTail.begin(), expectedTail.end(), packet.payload.begin() + 25)), "runtime typed-Lua tail must distinguish integer 15 from the terminator");
    BAHAMUT_REQUIRE(HasOpcode(packet, bahamut::protocol::MapServerOpcode::UserData), "runtime requested-data Lua action should send UserData");
    BAHAMUT_REQUIRE(PayloadMatchesString(packet, 1, "requestedData"), "runtime requested-data Lua action should preserve packet name");
    BAHAMUT_REQUIRE(PayloadMatchesString(packet, 16, "activegl"), "runtime requested-data Lua action should preserve data name");
    BAHAMUT_REQUIRE(ReadBigEndianUInt32At(packet.payload, 26) == requestedIndex, "runtime requested-data Lua action should preserve activegl argument");
    BAHAMUT_REQUIRE((packet.payload[30] == 0x05 && packet.payload[36] == 0x05 && packet.payload[37] == 0x0F), "runtime requested-data Lua action should preserve nil padding");
    BAHAMUT_REQUIRE((session != nullptr && session->currentEventOwner == kEventOwnerActorId), "runtime requested-data Lua action should preserve event owner");
    BAHAMUT_REQUIRE((session != nullptr && session->currentEventType == 2), "runtime requested-data Lua action should preserve event type");
    BAHAMUT_REQUIRE((session != nullptr && session->currentEventName == "commandRequest"), "runtime requested-data Lua action should preserve event name");
}

TEST_CASE("Group runtime routes the Lua play animation action", "[map][map-runtime-group-social]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    FakeMapLuaRuntime          luaRuntime;

    bahamut::map::MapLuaRuntimeAction action;
    action.kind        = bahamut::map::MapLuaRuntimeActionKind::PlayerPlayAnimation;
    action.animationId = 0x4000FFAU;
    luaRuntime.eventRuntimeActions.push_back(std::move(action));

    bahamut::map::SeededMapRuntime runtime(zoneRegistry, luaRuntime);

    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x100, kEventOwnerActorId, 0x410, 0x510, 2, "commandRequest", { 0x0F });

    BAHAMUT_REQUIRE(eventStart.has_value(), "runtime play-animation Lua action packets should build");

    bahamut::map::MapRuntimeResult beginResult =
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true });
    bahamut::map::MapRuntimeResult startResult = ProcessClientPacket(runtime, *eventStart);

    BAHAMUT_REQUIRE(beginResult.Succeeded(), "runtime play-animation Lua action should prime session");
    BAHAMUT_REQUIRE(startResult.Succeeded(), "runtime play-animation Lua action should process event");
    BAHAMUT_REQUIRE(startResult.clientSends.size() == 1, "runtime play-animation Lua action should send one packet");
    BAHAMUT_REQUIRE(HasOpcode(startResult.clientSends[0], bahamut::protocol::MapServerOpcode::Unknown0xDA), "runtime play-animation Lua action should emit the 0x00DA projection");
}

TEST_CASE("Group runtime sends content group init packets", "[map][map-runtime-group-social]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "runtime content group init setup packets should build");

    std::optional<std::vector<std::uint8_t>> setupBytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(setupBytes.has_value(), "runtime content group init setup stream should build");

    bahamut::map::MapRuntimeResult setup = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *setupBytes);
    bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    const std::uint32_t       directorActorId =
        bahamut::map::MakeDirectorActorId(23001, 0);
    bahamut::map::MapContentGroupState group;
    group.groupId         = bahamut::map::kFirstContentGroupId;
    group.ownerSessionId  = 0x100;
    group.directorActorId = directorActorId;
    group.memberActorIds  = { 0x100, directorActorId };
    group.isStarted       = true;

    BAHAMUT_REQUIRE(setup.Succeeded(), "runtime content group init setup should process");
    BAHAMUT_REQUIRE(session != nullptr, "runtime content group init should keep session");

    session->contentGroups.push_back(std::move(group));
    session->currentContentGroupId = bahamut::map::kFirstContentGroupId;

    std::optional<bahamut::protocol::SubPacket> groupCreated =
        BuildGroupWorkUpdatePacket(0x100, bahamut::map::kFirstContentGroupId, "/_init");
    BAHAMUT_REQUIRE(groupCreated.has_value(), "runtime group created packet should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *groupCreated });
    BAHAMUT_REQUIRE(bytes.has_value(), "runtime group created stream should build");

    bahamut::map::MapRuntimeResult result = runtime.ProcessClientPacketStream(*bytes);
    session                               = runtime.Sessions().GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "runtime group created stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "runtime group created stream should keep packet event");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "runtime content group should send init work values");

    const bahamut::map::MapPacketProcessorEvent& groupEvent = result.events[0];
    const bahamut::protocol::SubPacket&          initWork   = result.clientSends[0];
    const std::uint32_t                          directorPropertyId =
        bahamut::hash::MurmurHash2("contentGroupWork._globalTemp.director");
    const std::uint32_t readyPropertyId =
        bahamut::hash::MurmurHash2("contentGroupWork.property[0]");
    const std::uint64_t directorValue =
        static_cast<std::uint64_t>(directorActorId) << 32;

    BAHAMUT_REQUIRE(groupEvent.action == bahamut::map::MapSessionAction::GroupWorkUpdate, "runtime group created should preserve action");
    BAHAMUT_REQUIRE(groupEvent.runtimeIntents.size() == 1, "runtime group created should expose one runtime intent");
    BAHAMUT_REQUIRE(groupEvent.runtimeIntents[0] == bahamut::map::MapRuntimeIntent::SendGroupInit, "runtime group created should expose group init intent");
    BAHAMUT_REQUIRE((session != nullptr && session->lastCreatedGroupId == bahamut::map::kFirstContentGroupId), "runtime group created should update session group id");
    BAHAMUT_REQUIRE((session != nullptr && session->lastCreatedGroupWorkString == "/_init"), "runtime group created should update session work string");
    BAHAMUT_REQUIRE(HasOpcode(initWork, bahamut::protocol::MapServerOpcode::SynchGroupWorkValues), "runtime content group should send SynchGroupWorkValues");
    BAHAMUT_REQUIRE(initWork.header.sourceId == 0x100, "runtime content group init should use session actor source");
    BAHAMUT_REQUIRE(ReadUInt64At(initWork.payload, 0x00) == bahamut::map::kFirstContentGroupId, "runtime content group init should write content group id");
    BAHAMUT_REQUIRE(ReadUInt8At(initWork.payload, 0x08) == 0x1A, "runtime content group init should write running byte total");
    BAHAMUT_REQUIRE((ReadUInt8At(initWork.payload, 0x09) == 8 && ReadUInt32At(initWork.payload, 0x0A) == directorPropertyId && ReadUInt64At(initWork.payload, 0x0E) == directorValue), "runtime content group init should write director as Long");
    BAHAMUT_REQUIRE((ReadUInt8At(initWork.payload, 0x16) == 1 && ReadUInt32At(initWork.payload, 0x17) == readyPropertyId && ReadUInt8At(initWork.payload, 0x1B) == 1), "runtime content group init should write ready property");
    BAHAMUT_REQUIRE(ReadUInt8At(initWork.payload, 0x1C) == 0x88, "runtime content group init should write target marker");
    BAHAMUT_REQUIRE(PayloadMatchesString(initWork, 0x1D, "/_init"), "runtime content group init should write target");
}

// Retail opening capture: each NPC party member's stateAtQuicklyForAll
// follows the content group /_init, once the party widget has bound it.
TEST_CASE("Content group init refreshes NPC party members", "[map][map-runtime-group-social]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    std::optional<std::vector<std::uint8_t>>    setupBytes =
        login.has_value() ? MakeStream({ *login }) : std::nullopt;
    BAHAMUT_REQUIRE(setupBytes.has_value(), "npc party refresh setup stream should build");

    bahamut::map::MapRuntimeResult setup = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *setupBytes);
    bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(setup.Succeeded(), "npc party refresh setup should process");
    BAHAMUT_REQUIRE(session != nullptr, "npc party refresh should keep session");

    constexpr std::uint32_t            kAllyActorId    = 0x45340004;
    const std::uint32_t                directorActorId = bahamut::map::MakeDirectorActorId(23001, 0);
    bahamut::map::MapContentGroupState group;
    group.groupId         = bahamut::map::kFirstContentGroupId;
    group.ownerSessionId  = 0x100;
    group.directorActorId = directorActorId;
    group.memberActorIds  = { 0x100, directorActorId, kAllyActorId };
    group.isStarted       = true;
    session->contentGroups.push_back(std::move(group));
    session->currentContentGroupId = bahamut::map::kFirstContentGroupId;
    session->currentParty          = bahamut::map::MapPartyState{ 1U, 0x100, { 0x100, kAllyActorId } };

    auto& ally  = runtime.Mobs().GetOrCreate(kAllyActorId);
    ally.zoneId = session->zoneId;
    ally.hp     = 500;
    ally.hpMax  = 500;
    ally.mp     = 400;
    ally.mpMax  = 400;

    std::optional<bahamut::protocol::SubPacket> groupCreated =
        BuildGroupWorkUpdatePacket(0x100, bahamut::map::kFirstContentGroupId, "/_init");
    std::optional<std::vector<std::uint8_t>> bytes =
        groupCreated.has_value() ? MakeStream({ *groupCreated }) : std::nullopt;
    BAHAMUT_REQUIRE(bytes.has_value(), "npc party refresh group created stream should build");

    bahamut::map::MapRuntimeResult result = runtime.ProcessClientPacketStream(*bytes);
    BAHAMUT_REQUIRE(result.Succeeded(), "npc party refresh group created should process");
    BAHAMUT_REQUIRE(result.clientSends.size() == 2, "content group init should be followed by one npc member refresh");

    const bahamut::protocol::SubPacket& refresh = result.clientSends[1];
    constexpr std::string_view          kTarget = "charaWork/stateAtQuicklyForAll";
    const bool                          targetsState =
        std::search(refresh.payload.begin(), refresh.payload.end(), kTarget.begin(), kTarget.end()) !=
        refresh.payload.end();
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::SynchGroupWorkValues), "the content group /_init should go first");
    BAHAMUT_REQUIRE(HasOpcode(refresh, bahamut::protocol::MapServerOpcode::SetActorProperty), "the npc member refresh should be a SetActorProperty");
    BAHAMUT_REQUIRE(refresh.header.sourceId == kAllyActorId, "the npc member refresh should come from the ally actor");
    BAHAMUT_REQUIRE(targetsState, "the npc member refresh should target stateAtQuicklyForAll");
}

TEST_CASE("Group runtime ignores a world-owned party group init", "[map][map-runtime-group-social]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    std::optional<bahamut::protocol::SubPacket> groupCreated =
        BuildGroupWorkUpdatePacket(0x100, 0x1122334455667788, "partyGroupWork");

    BAHAMUT_REQUIRE((login.has_value() && groupCreated.has_value()), "runtime party group packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login, *groupCreated });
    BAHAMUT_REQUIRE(bytes.has_value(), "runtime party group stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "runtime party group stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 3, "runtime party group stream should keep packet events");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "runtime party group should stay packet-silent because world owns init");

    const bahamut::map::MapPacketProcessorEvent& groupEvent = result.events[2];

    BAHAMUT_REQUIRE(groupEvent.action == bahamut::map::MapSessionAction::GroupWorkUpdate, "runtime party group should preserve action");
    BAHAMUT_REQUIRE(groupEvent.runtimeIntents.size() == 1, "runtime party group should expose one runtime intent");
    BAHAMUT_REQUIRE(groupEvent.runtimeIntents[0] == bahamut::map::MapRuntimeIntent::SendGroupInit, "runtime party group should expose group init intent");
    BAHAMUT_REQUIRE((session != nullptr && session->lastCreatedGroupId == 0x1122334455667788), "runtime party group should store forwarded group id");
    BAHAMUT_REQUIRE((session != nullptr && session->lastCreatedGroupWorkString == "partyGroupWork"), "runtime party group should update session work string");
}

TEST_CASE("A solo party init names the owner", "[map][map-runtime-group-social]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    std::optional<std::vector<std::uint8_t>>    setupBytes =
        login.has_value() ? MakeStream({ *login }) : std::nullopt;
    BAHAMUT_REQUIRE(setupBytes.has_value(), "solo party init setup stream should build");

    bahamut::map::MapRuntimeResult setup = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *setupBytes);
    bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);
    BAHAMUT_REQUIRE(setup.Succeeded(), "solo party init setup should process");
    BAHAMUT_REQUIRE(session != nullptr, "solo party init should keep session");

    // A party of one projects as the player work group, not its world id.
    session->currentParty                     = bahamut::map::MapPartyState{ 0x8000000000000007ULL, 0x100, { 0x100 } };
    constexpr std::uint64_t kSoloPartyGroupId = bahamut::protocol::game::support::kPlayerWorkGroupFlag | 0x100ULL;

    std::optional<bahamut::protocol::SubPacket> groupInit =
        BuildGroupWorkUpdatePacket(0x100, kSoloPartyGroupId, "/_init");
    std::optional<std::vector<std::uint8_t>> bytes =
        groupInit.has_value() ? MakeStream({ *groupInit }) : std::nullopt;
    BAHAMUT_REQUIRE(bytes.has_value(), "solo party init stream should build");

    bahamut::map::MapRuntimeResult result = runtime.ProcessClientPacketStream(*bytes);
    BAHAMUT_REQUIRE(result.Succeeded(), "solo party init should process");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "solo party init should send one work sync");

    const bahamut::protocol::SubPacket& ownerInit = result.clientSends[0];
    const std::uint32_t                 ownerPropertyId =
        bahamut::hash::MurmurHash2("partyGroupWork._globalTemp.owner");
    const std::uint64_t ownerValue = (0x100ULL << 32) | 0xB36F92ULL;

    BAHAMUT_REQUIRE(HasOpcode(ownerInit, bahamut::protocol::MapServerOpcode::SynchGroupWorkValues), "solo party init should answer with SynchGroupWorkValues");
    BAHAMUT_REQUIRE(ReadUInt64At(ownerInit.payload, 0x00) == kSoloPartyGroupId, "solo party init should name the solo party group");
    BAHAMUT_REQUIRE((ReadUInt8At(ownerInit.payload, 0x09) == 8 && ReadUInt32At(ownerInit.payload, 0x0A) == ownerPropertyId && ReadUInt64At(ownerInit.payload, 0x0E) == ownerValue), "solo party init should write the owner as Long");
    BAHAMUT_REQUIRE((ReadUInt8At(ownerInit.payload, 0x16) == 0x88 && PayloadMatchesString(ownerInit, 0x17, "/_init")), "solo party init should target /_init");
}

TEST_CASE("Group runtime forwards the achievement rate request", "[map][map-runtime-group-social]")
{
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    RegisterAchievementSummaryFixture(characterInterface.db);
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    std::optional<bahamut::protocol::SubPacket> request =
        BuildAchievementRateRequestPacket(0x100, 0x3F2);

    runtime.EnableAchievementLookup();

    BAHAMUT_REQUIRE((login.has_value() && request.has_value()), "runtime achievement rate packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login, *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "runtime achievement rate stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "runtime achievement rate stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 3, "runtime achievement rate stream should keep packet events");
    BAHAMUT_REQUIRE(result.events[2].action == bahamut::map::MapSessionAction::AchievementRateRequested, "runtime achievement rate should preserve action");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "runtime achievement rate should send one response");
    BAHAMUT_REQUIRE((characterInterface.db.callsMatching(bahamut::map::kGetLatestAchievementsSql).size() == 1 && characterInterface.db.callsMatching(bahamut::map::kGetCompletedAchievementOffsetsSql).size() == 1), "runtime achievement rate should not query achievements beyond the login summary fetch");
    BAHAMUT_REQUIRE((session != nullptr && session->lastAchievementRateId == 0x3F2), "runtime achievement rate should store achievement id");
}

TEST_CASE("Group runtime forwards recruitment packets", "[map][map-runtime-group-social]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    std::optional<bahamut::protocol::SubPacket> start =
        BuildStartRecruitingRequestPacket(0x100, 2, 1, 9, "Looking for party");
    std::optional<bahamut::protocol::SubPacket> details =
        BuildRecruitmentDetailsRequestPacket(0x100, 0x1122334455667788);
    std::optional<bahamut::protocol::SubPacket> end =
        BuildEmptyRecruitmentRequestPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::EndRecruitingRequest);
    std::optional<bahamut::protocol::SubPacket> state =
        BuildEmptyRecruitmentRequestPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::RecruiterStateRequest);

    BAHAMUT_REQUIRE((login.has_value() && start.has_value() && details.has_value() && end.has_value() && state.has_value()), "runtime recruitment packets should build");

    std::optional<std::vector<std::uint8_t>> bytes =
        MakeStream({ *login, *start, *details, *end, *state });
    BAHAMUT_REQUIRE(bytes.has_value(), "runtime recruitment stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    BAHAMUT_REQUIRE((result.Succeeded() && result.events.size() == 6 && result.clientSends.empty() && result.backendSends.size() == 5), "runtime should acknowledge login and relay all four recruitment queries to world");
    const auto* loginConfirm = std::get_if<bahamut::ipc::SessionBeginConfirm>(&result.backendSends[0]);
    REQUIRE(loginConfirm != nullptr);
    CHECK(loginConfirm->sessionId == 0x100);
    CHECK(loginConfirm->errorCode == 0);
    CHECK_FALSE(loginConfirm->requestId.Valid());
    CHECK_FALSE(bahamut::ipc::HasAirshipTransferContext(loginConfirm->airshipTransfer));
    const std::array queries = { *start, *details, *end, *state };
    for (std::size_t index = 0; index < queries.size(); ++index)
    {
        BAHAMUT_REQUIRE(std::holds_alternative<bahamut::ipc::ClientPacketRelay>(result.backendSends[index + 1]), "runtime should emit recruitment relay envelopes");
        const auto& relay    = std::get<bahamut::ipc::ClientPacketRelay>(result.backendSends[index + 1]);
        const auto  expected = bahamut::protocol::SerializeSubPacket(queries[index]);
        BAHAMUT_REQUIRE((expected && relay.sessionId == 0x100 && relay.stream == *expected), "runtime should preserve recruitment query ordering and bytes");
    }
}

static bahamut::test::TestChar MakeSocialTarget(const bahamut::test::TestChar& owner, std::string name)
{
    auto target  = MakeCharacter();
    target.id    = 0x41001;
    target.name  = std::move(name);
    auto fixture = bahamut::test::TestChar::Create(std::move(target));
    auto saved   = bahamut::db::PreparedStmt(std::string(
                                                 "UPDATE chara target JOIN chara owner ON owner.id = ? SET target.server_id = owner.server_id WHERE target.id = ?"),
                                             owner.CharacterId(),
                                             fixture.CharacterId());
    if (saved == nullptr)
    {
        throw std::runtime_error("social target server setup failed");
    }
    return fixture;
}

static bahamut::map::MapRuntimeResult DeliverFriendPresence(
    bahamut::map::MapRuntime& runtime, bahamut::map::MapRuntimeResult result)
{
    for (const auto& message : result.backendSends)
    {
        if (const auto* request = std::get_if<bahamut::ipc::SocialPresenceRequest>(&message))
        {
            bahamut::ipc::SocialPresenceResult reply;
            reply.sessionId         = request->sessionId;
            reply.sessionGeneration = request->sessionGeneration;
            reply.requestId         = request->requestId;
            reply.online.resize(request->targetCharacterIds.size(), 0);
            return MergeRuntimeResults(std::move(result), runtime.Social().ProcessSocialPresenceResult(reply));
        }
    }
    return result;
}

TEST_CASE("Group runtime forwards blacklist packets", "[map][map-runtime-group-social]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    auto                           targetFixture = MakeSocialTarget(characterFixture, "First Target");
    bahamut::map::ZoneRegistry     zoneRegistry  = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    std::optional<bahamut::protocol::SubPacket> add =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::AddBlacklist,
            "First Target");
    std::optional<bahamut::protocol::SubPacket> request = BuildBlacklistRequestPacket(0x100);
    std::optional<bahamut::protocol::SubPacket> remove =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::RemoveBlacklist,
            "First Target");

    BAHAMUT_REQUIRE((login.has_value() && add.has_value() && request.has_value() && remove.has_value()), "runtime blacklist packets should build");

    std::optional<std::vector<std::uint8_t>> bytes =
        MakeStream({ *login, *add, *request, *remove });
    BAHAMUT_REQUIRE(bytes.has_value(), "runtime blacklist stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    const bahamut::map::MapSession* session     = runtime.Sessions().GetSession(0x100);
    const std::size_t               countOffset = bahamut::protocol::map::kSendBlacklistCountOffset;

    BAHAMUT_REQUIRE(result.Succeeded(), "runtime blacklist stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 5, "runtime blacklist stream should keep packet events");
    BAHAMUT_REQUIRE(result.clientSends.size() == 3, "runtime blacklist stream should forward three client sends");

    BAHAMUT_REQUIRE(result.events[2].action == bahamut::map::MapSessionAction::AddBlacklistRequested, "runtime add blacklist should preserve action");
    BAHAMUT_REQUIRE(result.events[3].action == bahamut::map::MapSessionAction::BlacklistRequested, "runtime blacklist request should preserve action");
    BAHAMUT_REQUIRE(result.events[4].action == bahamut::map::MapSessionAction::RemoveBlacklistRequested, "runtime remove blacklist should preserve action");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::BlacklistAdded), "runtime blacklist should forward added packet");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[1], bahamut::protocol::MapServerOpcode::SendBlacklist), "runtime blacklist should forward list packet");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[2], bahamut::protocol::MapServerOpcode::BlacklistRemoved), "runtime blacklist should forward removed packet");
    BAHAMUT_REQUIRE(result.clientSends[1].payload[countOffset] == 1, "runtime blacklist request should include one entry before remove");
    BAHAMUT_REQUIRE((session != nullptr && session->blacklistNames.empty()), "runtime remove blacklist should clear session list");
    BAHAMUT_REQUIRE((session != nullptr && session->lastBlacklistName == "First Target"), "runtime blacklist should store last name");
}

TEST_CASE("Group runtime forwards friendlist packets", "[map][map-runtime-group-social]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    auto                           targetFixture = MakeSocialTarget(characterFixture, "First");
    bahamut::map::ZoneRegistry     zoneRegistry  = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    std::optional<bahamut::protocol::SubPacket> add =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::AddFriendlist,
            "First");
    std::optional<bahamut::protocol::SubPacket> request = BuildFriendlistRequestPacket(0x100);
    std::optional<bahamut::protocol::SubPacket> remove =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::RemoveFriendlist,
            "First");

    BAHAMUT_REQUIRE((login.has_value() && add.has_value() && request.has_value() && remove.has_value()), "runtime friendlist packets should build");

    std::optional<std::vector<std::uint8_t>> bytes =
        MakeStream({ *login, *add, *request, *remove });
    BAHAMUT_REQUIRE(bytes.has_value(), "runtime friendlist stream should build");

    const auto firstBytes     = MakeStream({ *login, *add });
    const auto remainingBytes = MakeStream({ *request, *remove });
    BAHAMUT_REQUIRE((firstBytes.has_value() && remainingBytes.has_value()), "friend phases should build");
    bahamut::map::MapRuntimeResult result = DeliverFriendPresence(runtime, RunControlThenClientStream(runtime, runtime.ProcessSessionBegin({ 0x100, true }), *firstBytes));
    const auto                     saved  = bahamut::social::Load(characterFixture.CharacterId(), true);
    BAHAMUT_REQUIRE((saved.succeeded && saved.entries.size() == 1 && saved.entries[0].id != targetFixture.CharacterId()), "saved friend row id must differ from its target character identity");
    const auto friendId                           = saved.entries[0].id;
    result                                        = MergeRuntimeResults(std::move(result), runtime.ProcessClientPacketStream(*remainingBytes));
    const bahamut::map::MapSession* session       = runtime.Sessions().GetSession(0x100);
    const std::size_t               countOffset   = bahamut::protocol::map::kSendFriendlistCountOffset;
    const std::size_t               entriesOffset = bahamut::protocol::map::kSendFriendlistEntriesOffset;
    const std::size_t               firstIdOffset = entriesOffset + bahamut::protocol::map::kSocialNameSize;

    BAHAMUT_REQUIRE(result.Succeeded(), "runtime friendlist stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 6, "runtime friendlist stream should keep packet events");
    BAHAMUT_REQUIRE(result.clientSends.size() == 4, "runtime friendlist stream should forward four client sends");

    BAHAMUT_REQUIRE(result.events[2].action == bahamut::map::MapSessionAction::AddFriendlistRequested, "runtime add friendlist should preserve action");
    BAHAMUT_REQUIRE(result.events[4].action == bahamut::map::MapSessionAction::FriendlistRequested, "runtime friendlist request should preserve action");
    BAHAMUT_REQUIRE(result.events[5].action == bahamut::map::MapSessionAction::RemoveFriendlistRequested, "runtime remove friendlist should preserve action");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::FriendlistAdded), "runtime friendlist should forward added packet");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[1], bahamut::protocol::MapServerOpcode::FriendStatus), "runtime friendlist should forward the follow-up status packet");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[2], bahamut::protocol::MapServerOpcode::SendFriendlist), "runtime friendlist should forward list packet");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[3], bahamut::protocol::MapServerOpcode::FriendlistRemoved), "runtime friendlist should forward removed packet");
    BAHAMUT_REQUIRE(result.clientSends[2].payload[countOffset] == 1, "runtime friendlist request should include one entry before remove");
    BAHAMUT_REQUIRE(ReadUInt64At(result.clientSends[2].payload, firstIdOffset) == friendId, "runtime friendlist request should include generated id");
    BAHAMUT_REQUIRE((session != nullptr && session->friendlistEntries.empty()), "runtime remove friendlist should clear session list");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFriendlistName == "First"), "runtime friendlist should store last name");
}

TEST_CASE("Group runtime forwards the friend status request", "[map][map-runtime-group-social]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    std::optional<bahamut::protocol::SubPacket> request =
        BuildFriendStatusRequestPacket(0x100);

    BAHAMUT_REQUIRE((login.has_value() && request.has_value()), "runtime friend status packets should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login, *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "runtime friend status stream should build");

    bahamut::map::MapRuntimeResult result = RunControlThenClientStream(
        runtime,
        runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
        *bytes);
    result                                  = DeliverFriendPresence(runtime, std::move(result));
    const bahamut::map::MapSession* session = runtime.Sessions().GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "runtime friend status stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 4, "runtime friend status stream should keep packet events");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "runtime friend status stream should forward one client send");

    BAHAMUT_REQUIRE(result.events[2].action == bahamut::map::MapSessionAction::FriendStatusRequested, "runtime friend status should preserve action");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::FriendStatus), "runtime friend status should forward status packet");
    BAHAMUT_REQUIRE(result.clientSends[0].payload[bahamut::protocol::map::kFriendStatusCountOffset] == 0, "runtime friend status should preserve empty response");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFriendStatusResponseCount == 0), "runtime friend status should store empty response count");
}

TEST_CASE("Group runtime maps a missing session packet failure", "[map][map-runtime-group-social]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "missing-session login packet should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "missing-session runtime stream should build");

    bahamut::map::MapRuntimeResult result = runtime.ProcessClientPacketStream(*bytes);

    BAHAMUT_REQUIRE(!result.Succeeded(), "missing-session runtime stream should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapRuntimeError::PacketProcessorFailed, "missing-session runtime should report packet processor failure");
    BAHAMUT_REQUIRE(result.packetError == bahamut::map::MapPacketProcessorError::MissingSession, "missing-session runtime should preserve packet error");
    BAHAMUT_REQUIRE(result.events.empty(), "missing-session runtime should not emit events");
    BAHAMUT_REQUIRE(result.zoneInPlans.empty(), "missing-session runtime should not plan zone-in");
}

TEST_CASE("Group runtime maps a malformed stream", "[map][map-runtime-group-social]")
{
    bahamut::test::TestChar characterFixture =
        bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry     zoneRegistry = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zoneRegistry);

    std::vector<std::uint8_t> bytes(1, 0);

    bahamut::map::MapRuntimeResult result = runtime.ProcessClientPacketStream(bytes);

    BAHAMUT_REQUIRE(!result.Succeeded(), "malformed runtime stream should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapRuntimeError::PacketProcessorFailed, "malformed runtime should report packet processor failure");
    BAHAMUT_REQUIRE(result.packetError == bahamut::map::MapPacketProcessorError::InvalidStream, "malformed runtime should preserve packet stream error");
    BAHAMUT_REQUIRE(result.parseError == bahamut::protocol::PacketParseError::Incomplete, "malformed runtime should preserve parse error");
}

TEST_CASE("Achievement request reads persisted state", "[map][map-runtime-group-social]")
{
    using namespace bahamut::map;
    auto fixture = bahamut::test::TestChar::Create(MakeCharacter());
    REQUIRE(fixture.Error().empty());
    const std::array<AchievementProgressChange, 1> change{ { { 101, 23, 5, 100, true } } };
    REQUIRE(SaveCharacterAchievementProgress(fixture.CharacterId(), change).save.Succeeded());
    auto             zones = MakeZoneRegistry();
    SeededMapRuntime runtime(zones);
    PrimeLoggedInRuntime(runtime);
    const auto request = BuildAchievementRateRequestPacket(0x100, 101);
    REQUIRE(request);
    REQUIRE(request->payload.size() == 4);
    const auto result = ProcessClientPacket(runtime, *request);
    REQUIRE(result.error == MapRuntimeError::None);
    REQUIRE(result.clientSends.size() == 1);
    CHECK(HasOpcode(result.clientSends.front(), bahamut::protocol::MapServerOpcode::AchievementAchievedCount));
    CHECK(result.clientSends.front().header.targetId == 0x100);
    bahamut::protocol::ByteReader reader(result.clientSends.front().payload);
    CHECK(reader.ReadUInt32() == 101);
    CHECK(reader.ReadUInt32() == 23);
    CHECK(reader.ReadUInt32() == 5);
}

TEST_CASE("Achievement request with an unknown key replies zero", "[map][map-runtime-group-social]")
{
    auto fixture = bahamut::test::TestChar::Create(MakeCharacter());
    REQUIRE(fixture.Error().empty());
    auto                           zones = MakeZoneRegistry();
    bahamut::map::SeededMapRuntime runtime(zones);
    PrimeLoggedInRuntime(runtime);
    const auto request = BuildAchievementRateRequestPacket(0x100, 0xFFFFFFFF);
    REQUIRE(request);
    const auto result = ProcessClientPacket(runtime, *request);
    REQUIRE(result.error == bahamut::map::MapRuntimeError::None);
    REQUIRE(result.clientSends.size() == 1);
    bahamut::protocol::ByteReader reader(result.clientSends.front().payload);
    CHECK(reader.ReadUInt32() == 0xFFFFFFFF);
    CHECK(reader.ReadUInt32() == 0);
    CHECK(reader.ReadUInt32() == 0);
    auto rows = bahamut::db::PreparedStmt(
        "SELECT COUNT(*) AS count FROM chara_achievements WHERE character_id = ? AND achievement_id = ?",
        fixture.CharacterId(),
        std::uint32_t{ 0xFFFFFFFF });
    REQUIRE(rows);
    REQUIRE(rows->Next());
    CHECK(rows->Get<std::uint32_t>("count") == 0);
}

TEST_CASE("Achievement progress and mask survive relog", "[map][map-runtime-group-social]")
{
    using namespace bahamut::map;
    auto fixture = bahamut::test::TestChar::Create(MakeCharacter());
    REQUIRE(fixture.Error().empty());
    auto zones = MakeZoneRegistry();
    {
        SeededMapRuntime runtime(zones);
        PrimeLoggedInRuntime(runtime);
        const std::array<AchievementProgressChange, 1> first{ { { 101, 12, 1, 100, true } } };
        REQUIRE(SaveCharacterAchievementProgress(fixture.CharacterId(), first).save.Succeeded());
    }
    const std::array<AchievementProgressChange, 1> second{ { { 101, 3, 4, 100, true } } };
    REQUIRE(SaveCharacterAchievementProgress(fixture.CharacterId(), second).save.Succeeded());
    SeededMapRuntime relog(zones);
    PrimeLoggedInRuntime(relog);
    const auto request = BuildAchievementRateRequestPacket(0x100, 101);
    REQUIRE(request);
    const auto result = ProcessClientPacket(relog, *request);
    REQUIRE(result.clientSends.size() == 1);
    bahamut::protocol::ByteReader reader(result.clientSends.front().payload);
    CHECK(reader.ReadUInt32() == 101);
    CHECK(reader.ReadUInt32() == 15);
    CHECK(reader.ReadUInt32() == 5);
}

TEST_CASE("Achievement threshold earns once and zone-in projects it", "[map][map-runtime-group-social]")
{
    using namespace bahamut::map;
    auto fixture = bahamut::test::TestChar::Create(MakeCharacter());
    REQUIRE(fixture.Error().empty());
    const std::array<AchievementProgressChange, 1> change{ { { 101, 100, 0, 100, true } } };
    const auto                                     earned = SaveCharacterAchievementProgress(fixture.CharacterId(), change);
    REQUIRE(earned.save.Succeeded());
    REQUIRE(earned.earnedIds == std::vector<std::uint32_t>{ 101 });
    CHECK(earned.points == fixture.Character().achievementPoints + 5);
    const auto repeated = SaveCharacterAchievementProgress(fixture.CharacterId(), change);
    REQUIRE(repeated.save.Succeeded());
    CHECK(repeated.earnedIds.empty());
    CHECK(repeated.points == earned.points);
    const auto progress = GetAchievementProgress(fixture.CharacterId(), 101);
    REQUIRE(progress.Succeeded());
    CHECK(progress.progress->progress == 100);
    auto rows = bahamut::db::PreparedStmt(
        "SELECT COUNT(*) AS count FROM chara_achievements WHERE character_id = ? AND achievement_id = ?",
        fixture.CharacterId(),
        std::uint32_t{ 101 });
    REQUIRE(rows);
    REQUIRE(rows->Next());
    CHECK(rows->Get<std::uint32_t>("count") == 1);
    auto             zones = MakeZoneRegistry();
    SeededMapRuntime runtime(zones);
    runtime.EnableAchievementLookup();
    const auto login = BuildLanguageCodePacket(0x100, 1);
    REQUIRE(login);
    const auto bytes = MakeStream({ *login });
    REQUIRE(bytes);
    const auto result = RunControlThenClientStream(runtime,
                                                   runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
                                                   *bytes);
    REQUIRE(result.error == MapRuntimeError::None);
    const auto completed = std::find_if(result.zoneInClientSends.begin(), result.zoneInClientSends.end(), [](const auto& packet)
                                        {
                                            return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetCompletedAchievements);
                                        });
    REQUIRE(completed != result.zoneInClientSends.end());
    REQUIRE(!completed->payload.empty());
    CHECK((completed->payload.front() & 0x40) != 0); // achievement 101 has packet offset 1.
    const auto latest = std::find_if(result.zoneInClientSends.begin(), result.zoneInClientSends.end(), [](const auto& packet)
                                     {
                                         return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetLatestAchievements);
                                     });
    REQUIRE(latest != result.zoneInClientSends.end());
    bahamut::protocol::ByteReader reader(latest->payload);
    CHECK(reader.ReadUInt32() == 101);
}

TEST_CASE("Achievement level event persists and publishes the earn", "[map][map-runtime-group-social]")
{
    using namespace bahamut::map;
    auto character                      = MakeCharacter();
    character.classLevels.thm           = 9;
    character.parameters.mainSkillLevel = 9;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(character);
    auto                                                      zones = MakeZoneRegistry();
    FakeMapLuaRuntime                                         lua;
    lua.runtimeActionHook = MapLuaHookKind::OnLogin;
    MapLuaRuntimeAction level;
    level.kind         = MapLuaRuntimeActionKind::WorldManagerSetPlayerLevel;
    level.actorId      = 0x100;
    level.playerLevel  = 10;
    lua.runtimeActions = { level };
    SeededMapRuntime runtime(zones, lua);
    runtime.EnableAchievementLookup();
    const auto login = BuildLanguageCodePacket(0x100, 1);
    REQUIRE(login);
    const auto bytes = MakeStream({ *login });
    REQUIRE(bytes);
    const auto result = RunControlThenClientStream(runtime,
                                                   runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
                                                   *bytes);
    REQUIRE(result.error == MapRuntimeError::None);
    CHECK(std::count_if(result.clientSends.begin(), result.clientSends.end(), [](const auto& packet)
                        {
                            return HasOpcode(packet, bahamut::protocol::MapServerOpcode::AchievementEarned);
                        }) == 1);
    CHECK(std::any_of(result.clientSends.begin(), result.clientSends.end(), [](const auto& packet)
                      {
                          return HasOpcode(packet, bahamut::protocol::MapServerOpcode::SetCompletedAchievements);
                      }));
    const auto progress = GetAchievementProgress(0x100, 232);
    REQUIRE(progress.Succeeded());
    CHECK(progress.progress->progress == 1);
    const auto summary = GetAchievementSummary(0x100);
    REQUIRE(summary.Succeeded());
    CHECK(summary.summary->latestAchievementIds == std::vector<std::uint32_t>{ 232 });
}

TEST_CASE("Achievement class group predicates require every class", "[map][map-runtime-group-social]")
{
    using namespace bahamut::map;

    struct ClassPredicate
    {
        std::uint8_t  classId;
        std::uint32_t firstId;
        std::uint32_t groupId;
    };

    constexpr std::array<ClassPredicate, 18> classes{ { { static_cast<std::uint8_t>(bahamut::ClassId::Gla), 201, 226 }, { static_cast<std::uint8_t>(bahamut::ClassId::Pug), 206, 226 }, { static_cast<std::uint8_t>(bahamut::ClassId::Mrd), 211, 226 }, { static_cast<std::uint8_t>(bahamut::ClassId::Lnc), 216, 226 }, { static_cast<std::uint8_t>(bahamut::ClassId::Arc), 221, 226 }, { static_cast<std::uint8_t>(bahamut::ClassId::Cnj), 227, 237 }, { static_cast<std::uint8_t>(bahamut::ClassId::Thm), 232, 237 }, { static_cast<std::uint8_t>(bahamut::ClassId::Crp), 239, 279 }, { static_cast<std::uint8_t>(bahamut::ClassId::Bsm), 244, 279 }, { static_cast<std::uint8_t>(bahamut::ClassId::Arm), 249, 279 }, { static_cast<std::uint8_t>(bahamut::ClassId::Gsm), 254, 279 }, { static_cast<std::uint8_t>(bahamut::ClassId::Ltw), 259, 279 }, { static_cast<std::uint8_t>(bahamut::ClassId::Wvr), 264, 279 }, { static_cast<std::uint8_t>(bahamut::ClassId::Alc), 269, 279 }, { static_cast<std::uint8_t>(bahamut::ClassId::Cul), 274, 279 }, { static_cast<std::uint8_t>(bahamut::ClassId::Min), 280, 295 }, { static_cast<std::uint8_t>(bahamut::ClassId::Btn), 285, 295 }, { static_cast<std::uint8_t>(bahamut::ClassId::Fsh), 290, 295 } } };
    constexpr std::array<std::uint32_t, 5>   groupIds{ 226, 237, 238, 279, 295 };
    CharacterClassLevels                     levels;
    for (const auto& entry : classes)
    {
        REQUIRE(levels.SetLevelForClassId(bahamut::ClassIdFromValue(entry.classId), 50));
    }
    for (const auto& entry : classes)
    {
        CAPTURE(entry.classId);
        const auto changes = ClassLevelAchievementChanges(bahamut::ClassIdFromValue(entry.classId), levels);
        REQUIRE(changes.size() == 10);
        for (std::size_t index = 0; index < changes.size(); ++index)
        {
            const auto& change = changes[index];
            CHECK(change.achievementId == (index < 5 ? entry.firstId + index : groupIds[index - 5]));
            CHECK(change.progress == 1);
            CHECK(change.requiredProgress == 1);
            CHECK(change.listStepMask == 0);
            CHECK_FALSE(change.increment);
        }
    }
    for (const auto& missing : classes)
    {
        for (const std::uint16_t level : std::array<std::uint16_t, 2>{ 0, 49 })
        {
            CAPTURE(missing.classId, level);
            auto incomplete = levels;
            REQUIRE(incomplete.SetLevelForClassId(bahamut::ClassIdFromValue(missing.classId), level));
            const auto changes = ClassLevelAchievementChanges(bahamut::ClassId::Thm, incomplete);
            REQUIRE(changes.size() == 10);
            for (std::size_t index = 0; index < groupIds.size(); ++index)
            {
                const bool blocked = groupIds[index] == missing.groupId ||
                                     (groupIds[index] == 238 && (missing.groupId == 226 || missing.groupId == 237));
                CHECK(changes[index + 5].achievementId == groupIds[index]);
                CHECK(changes[index + 5].progress == (blocked ? 0U : 1U));
            }
        }
    }
}

static std::vector<std::uint32_t> EarnedAchievementIds(const bahamut::map::MapRuntimeResult& result)
{
    std::vector<std::uint32_t> ids;
    for (const auto& packet : result.clientSends)
    {
        if (HasOpcode(packet, bahamut::protocol::MapServerOpcode::AchievementEarned))
        {
            ids.push_back(ReadUInt32At(packet.payload, 0));
        }
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

TEST_CASE("Achievement class groups earn once across level-up and relog", "[map][map-runtime-group-social]")
{
    using namespace bahamut::map;
    auto character                      = MakeCharacter();
    character.classLevels.gla           = 50;
    character.classLevels.pug           = 50;
    character.classLevels.mrd           = 50;
    character.classLevels.arc           = 50;
    character.classLevels.lnc           = 50;
    character.classLevels.cnj           = 50;
    character.classLevels.thm           = 49;
    character.classLevels.crp           = 50;
    character.classLevels.bsm           = 50;
    character.classLevels.arm           = 50;
    character.classLevels.gsm           = 50;
    character.classLevels.ltw           = 50;
    character.classLevels.wvr           = 50;
    character.classLevels.alc           = 50;
    character.classLevels.cul           = 50;
    character.classLevels.min           = 50;
    character.classLevels.btn           = 50;
    character.classLevels.fsh           = 50;
    character.parameters.mainSkillLevel = 49;
    bool missingSibling                 = false;
    SECTION("all War and Magic classes")
    {
    }
    SECTION("unplayed Magic sibling")
    {
        character.classLevels.cnj = 0;
        missingSibling            = true;
    }
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(character);
    auto                                                      zones = MakeZoneRegistry();
    const auto                                                login = BuildLanguageCodePacket(0x100, 1);
    REQUIRE(login);
    const auto bytes = MakeStream({ *login });
    REQUIRE(bytes);
    const auto run = [&](std::vector<MapLuaRuntimeAction> actions)
    {
        FakeMapLuaRuntime lua;
        lua.runtimeActionHook = MapLuaHookKind::OnLogin;
        lua.runtimeActions    = std::move(actions);
        SeededMapRuntime runtime(zones, lua);
        runtime.EnableAchievementLookup();
        runtime.SetLevelGrowth(MakeTestLevelGrowth());
        auto result = RunControlThenClientStream(runtime,
                                                 runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
                                                 *bytes);
        REQUIRE(result.Succeeded());
        return result;
    };
    MapLuaRuntimeAction level;
    level.kind        = MapLuaRuntimeActionKind::WorldManagerSetPlayerLevel;
    level.actorId     = 0x100;
    level.playerLevel = 49;
    const auto below  = run({ level });
    CHECK(EarnedAchievementIds(below) == std::vector<std::uint32_t>{ 226, 232, 233, 234, 235, 279, 295 });
    for (const auto id : { 236U, 237U, 238U })
    {
        const auto progress = GetAchievementProgress(0x100, id);
        REQUIRE(progress.Succeeded());
        CHECK(progress.progress->progress == 0);
    }

    MapLuaRuntimeAction experience;
    experience.kind                           = MapLuaRuntimeActionKind::PlayerAddExp;
    experience.expAmount                      = 100000;
    const auto                       leveled  = run({ experience });
    const std::vector<std::uint32_t> expected = missingSibling ? std::vector<std::uint32_t>{ 236 }
                                                               : std::vector<std::uint32_t>{ 236, 237, 238 };
    CHECK(EarnedAchievementIds(leveled) == expected);
    for (const auto id : { 226U, 236U, 237U, 238U, 279U, 295U })
    {
        const auto progress = GetAchievementProgress(0x100, id);
        REQUIRE(progress.Succeeded());
        const bool earned = id == 226 || id == 236 || id == 279 || id == 295 ||
                            (!missingSibling && (id == 237 || id == 238));
        CHECK(progress.progress->progress == (earned ? 1U : 0U));
    }

    level.playerLevel = 50;
    CHECK(EarnedAchievementIds(run({ level, level })).empty());
    auto rows = bahamut::db::PreparedStmt(
        "SELECT COUNT(*) AS count, COUNT(DISTINCT achievement_id) AS distinct_count "
        "FROM chara_achievements WHERE character_id = ? AND completed_at IS NOT NULL",
        std::uint32_t{ 0x100 });
    REQUIRE(rows);
    REQUIRE(rows->Next());
    CHECK(rows->Get<std::uint32_t>("count") == (missingSibling ? 8U : 10U));
    CHECK(rows->Get<std::uint32_t>("distinct_count") == (missingSibling ? 8U : 10U));
    auto stored = bahamut::db::PreparedStmt(
        "SELECT achievement_points FROM chara WHERE id = ?", std::uint32_t{ 0x100 });
    REQUIRE(stored);
    REQUIRE(stored->Next());
    CHECK(stored->Get<std::uint32_t>("achievement_points") == character.achievementPoints + (missingSibling ? 85U : 135U));
}

TEST_CASE("Achievement class group save failure retries without EXP replay", "[map][map-runtime-group-social]")
{
    using namespace bahamut::map;
    auto character                      = MakeCharacter();
    character.classLevels.cnj           = 50;
    character.classLevels.thm           = 49;
    character.parameters.mainSkillLevel = 49;
    character.classExperience.thm       = 99999;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(character);
    dbInterface.db.onFailureOnce("UPDATE chara SET achievement_points = ? WHERE id = ?", 0);
    auto       zones = MakeZoneRegistry();
    const auto login = BuildLanguageCodePacket(0x100, 1);
    REQUIRE(login);
    const auto bytes = MakeStream({ *login });
    REQUIRE(bytes);
    {
        FakeMapLuaRuntime lua;
        lua.runtimeActionHook = MapLuaHookKind::OnLogin;
        MapLuaRuntimeAction experience;
        experience.kind      = MapLuaRuntimeActionKind::PlayerAddExp;
        experience.expAmount = 1;
        lua.runtimeActions   = { experience };
        SeededMapRuntime runtime(zones, lua);
        runtime.EnableAchievementLookup();
        runtime.SetLevelGrowth(MakeTestLevelGrowth());
        const auto result = RunControlThenClientStream(runtime,
                                                       runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
                                                       *bytes);
        REQUIRE(result.Succeeded());
        CHECK(EarnedAchievementIds(result).empty());
        const auto* session = runtime.Sessions().GetSession(0x100);
        REQUIRE(session);
        REQUIRE(session->character);
        CHECK(session->character->classLevels.thm == 50);
        CHECK(session->character->classExperience.thm == 0);
        CHECK(session->character->achievementPoints == character.achievementPoints);
    }
    for (const auto id : { 232U, 233U, 234U, 235U, 236U, 237U })
    {
        const auto progress = GetAchievementProgress(0x100, id);
        REQUIRE(progress.Succeeded());
        CHECK(progress.progress->progress == 0);
    }
    FakeMapLuaRuntime lua;
    lua.runtimeActionHook = MapLuaHookKind::OnLogin;
    MapLuaRuntimeAction level;
    level.kind         = MapLuaRuntimeActionKind::WorldManagerSetPlayerLevel;
    level.actorId      = 0x100;
    level.playerLevel  = 50;
    lua.runtimeActions = { level, level };
    SeededMapRuntime runtime(zones, lua);
    runtime.EnableAchievementLookup();
    const auto retry = RunControlThenClientStream(runtime,
                                                  runtime.ProcessSessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }),
                                                  *bytes);
    REQUIRE(retry.Succeeded());
    CHECK(EarnedAchievementIds(retry) == std::vector<std::uint32_t>{ 232, 233, 234, 235, 236, 237 });
    const auto* session = runtime.Sessions().GetSession(0x100);
    REQUIRE(session);
    REQUIRE(session->character);
    CHECK(session->character->classLevels.thm == 50);
    CHECK(session->character->classExperience.thm == 0);
    CHECK(session->character->achievementPoints == character.achievementPoints + 45);
}

TEST_CASE("Enemy death increments an achievement once", "[map][map-runtime-group-social]")
{
    using namespace bahamut::map;
    auto fixture = bahamut::test::TestChar::Create(MakeCharacter());
    REQUIRE(fixture.Error().empty());
    const std::array<AchievementProgressChange, 1> initial{ { { 101, 99, 0, 100, false } } };
    REQUIRE(SaveCharacterAchievementProgress(fixture.CharacterId(), initial).save.Succeeded());
    auto             zones = MakeZoneRegistry();
    SeededMapRuntime runtime(zones);
    runtime.EnableAchievementLookup();
    PrimeLoggedInRuntime(runtime);
    constexpr std::uint32_t mobId = 0x40001001;
    auto&                   mob   = runtime.Mobs().GetOrCreate(mobId);
    mob.zoneId                    = 23001;
    mob.hp                        = 1;
    mob.hpMax                     = 1;
    mob.noExperience              = true;
    mob.allegiance                = kEnemyTargetingAllegiance;
    const auto death              = runtime.DamageMob(mobId, fixture.CharacterId(), 1);
    REQUIRE(death.error == MapMobDamageError::None);
    CHECK(std::count_if(death.clientSends.begin(), death.clientSends.end(), [](const auto& packet)
                        {
                            return HasOpcode(packet, bahamut::protocol::MapServerOpcode::AchievementEarned);
                        }) == 1);
    static_cast<void>(runtime.DamageMob(mobId, fixture.CharacterId(), 1));
    const auto first  = GetAchievementProgress(fixture.CharacterId(), 101);
    const auto second = GetAchievementProgress(fixture.CharacterId(), 102);
    REQUIRE(first.Succeeded());
    REQUIRE(second.Succeeded());
    CHECK(first.progress->progress == 100);
    CHECK(second.progress->progress == 1);
}

TEST_CASE("Achievement party kill credits in-range members once", "[map][map-runtime-group-social]")
{
    using namespace bahamut::map;
    using bahamut::protocol::MapServerOpcode;
    constexpr std::uint32_t              holderId   = 0x100;
    constexpr std::uint32_t              attackerId = 0x200;
    constexpr std::uint32_t              mobId      = 0x40001001;
    std::vector<bahamut::test::TestChar> characters;
    characters.push_back(bahamut::test::TestChar::Create(MakeCharacter()));
    REQUIRE(characters.front().Error().empty());
    const std::array<AchievementProgressChange, 1> initial{ { { 101, 99, 0, 100, false } } };
    REQUIRE(SaveCharacterAchievementProgress(holderId, initial).save.Succeeded());
    auto             zones = MakeZoneRegistry();
    SeededMapRuntime runtime(zones);
    runtime.EnableAchievementLookup();
    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characters, runtime, attackerId);
    REQUIRE(characters.back().Error().empty());
    REQUIRE(SaveCharacterAchievementProgress(attackerId, initial).save.Succeeded());
    auto* holder   = runtime.Sessions().GetSession(holderId);
    auto* attacker = runtime.Sessions().GetSession(attackerId);
    REQUIRE(holder != nullptr);
    REQUIRE(attacker != nullptr);
    REQUIRE(holder->character.has_value());
    REQUIRE(attacker->character.has_value());
    holder->currentParty          = MapPartyState{ 0x4000000000001000ULL, holderId, { holderId, attackerId } };
    attacker->currentParty        = holder->currentParty;
    attacker->character->position = holder->character->position;
    attacker->character->position.x += 50.0;
    const auto holderPoints   = holder->character->achievementPoints;
    const auto attackerPoints = attacker->character->achievementPoints;

    auto& mob    = runtime.Mobs().GetOrCreate(mobId);
    mob.zoneId   = holder->zoneId;
    mob.position = holder->character->position;
    mob.hpMax = mob.hp = 2;
    mob.noExperience   = true;
    mob.allegiance     = kEnemyTargetingAllegiance;
    REQUIRE(runtime.DamageMob(mobId, holderId, 1).Succeeded());
    REQUIRE(mob.claim.has_value());
    REQUIRE(mob.claim->holderActorId == holderId);
    REQUIRE(MobClaimIncludes(*mob.claim, attackerId));
    static_cast<void>(runtime.DrainPendingSessionSends(holderId));
    static_cast<void>(runtime.DrainPendingSessionSends(attackerId));

    const auto isAchievementPacket = [](const auto& packet)
    {
        return HasOpcode(packet, MapServerOpcode::SetAchievementPoints) ||
               HasOpcode(packet, MapServerOpcode::SetLatestAchievements) ||
               HasOpcode(packet, MapServerOpcode::SetCompletedAchievements) ||
               HasOpcode(packet, MapServerOpcode::AchievementEarned) ||
               HasOpcode(packet, MapServerOpcode::AchievementAchievedCount);
    };
    const auto death = runtime.DamageMob(mobId, attackerId, 1);
    REQUIRE(death.Succeeded());
    REQUIRE(mob.hp == 0);
    CHECK(mob.currentAIState == MobAIState::Dead);
    const auto pending = runtime.DrainPendingSessionSends(holderId);
    for (const auto* credited : { holder, attacker })
    {
        const auto& packets = credited == holder ? pending : death.clientSends;
        for (const auto opcode : { MapServerOpcode::SetAchievementPoints,
                                   MapServerOpcode::SetLatestAchievements,
                                   MapServerOpcode::SetCompletedAchievements,
                                   MapServerOpcode::AchievementEarned })
        {
            const auto packet = std::find_if(packets.begin(), packets.end(), [opcode](const auto& send)
                                             {
                                                 return HasOpcode(send, opcode);
                                             });
            REQUIRE(packet != packets.end());
            CHECK(std::count_if(packets.begin(), packets.end(), [opcode](const auto& send)
                                {
                                    return HasOpcode(send, opcode);
                                }) == 1);
            CHECK(packet->header.sourceId == credited->ActorId());
            CHECK(packet->header.targetId == credited->sessionId);
            if (opcode == MapServerOpcode::AchievementEarned || opcode == MapServerOpcode::SetLatestAchievements)
            {
                CHECK(ReadUInt32At(packet->payload, 0) == 101);
            }
            else if (opcode == MapServerOpcode::SetAchievementPoints)
            {
                CHECK(ReadUInt64At(packet->payload, 0) == (credited == holder ? holderPoints : attackerPoints) + 5);
            }
            else
            {
                REQUIRE_FALSE(packet->payload.empty());
                CHECK((packet->payload.front() & 0x40) != 0);
            }
        }
    }
    const auto attackerPending = runtime.DrainPendingSessionSends(attackerId);
    CHECK(std::none_of(attackerPending.begin(), attackerPending.end(), isAchievementPacket));
    const auto repeated = runtime.DamageMob(mobId, attackerId, 1);
    CHECK(repeated.error == MapMobDamageError::None);
    CHECK(std::none_of(repeated.clientSends.begin(), repeated.clientSends.end(), isAchievementPacket));
    CHECK(runtime.DrainPendingSessionSends(holderId).empty());
    CHECK(runtime.DrainPendingSessionSends(attackerId).empty());

    CHECK(holder->character->achievementPoints == holderPoints + 5);
    CHECK(attacker->character->achievementPoints == attackerPoints + 5);
    for (const auto characterId : { holderId, attackerId })
    {
        const auto first  = GetAchievementProgress(characterId, 101);
        const auto second = GetAchievementProgress(characterId, 102);
        REQUIRE(first.Succeeded());
        REQUIRE(second.Succeeded());
        CHECK(first.progress->progress == 100);
        CHECK(second.progress->progress == 1);
        const auto summary = GetAchievementSummary(characterId);
        REQUIRE(summary.Succeeded());
        CHECK(summary.summary->latestAchievementIds == std::vector<std::uint32_t>{ 101 });
        CHECK(summary.summary->completedPacketOffsets == std::vector<std::uint32_t>{ 1 });
        auto rows = bahamut::db::PreparedStmt(
            "SELECT COUNT(*) AS count FROM chara_achievements WHERE character_id = ? AND achievement_id = ?",
            characterId,
            std::uint32_t{ 101 });
        REQUIRE(rows);
        REQUIRE(rows->Next());
        CHECK(rows->Get<std::uint32_t>("count") == 1U);
    }
}

TEST_CASE("Achievement party kill excludes distant or other-area members", "[map][map-runtime-group-social]")
{
    using namespace bahamut::map;
    constexpr std::uint32_t              holderId = 0x100;
    constexpr std::uint32_t              memberId = 0x200;
    constexpr std::uint32_t              mobId    = 0x40001001;
    std::vector<bahamut::test::TestChar> characters;
    characters.push_back(bahamut::test::TestChar::Create(MakeCharacter()));
    REQUIRE(characters.front().Error().empty());
    auto             zones = MakeZoneRegistry();
    SeededMapRuntime runtime(zones);
    runtime.EnableAchievementLookup();
    PrimeLoggedInRuntime(runtime);
    PrimeSecondSession(characters, runtime, memberId);
    REQUIRE(characters.back().Error().empty());
    auto* holder = runtime.Sessions().GetSession(holderId);
    auto* member = runtime.Sessions().GetSession(memberId);
    REQUIRE(holder != nullptr);
    REQUIRE(member != nullptr);
    REQUIRE(holder->character.has_value());
    REQUIRE(member->character.has_value());
    holder->currentParty        = MapPartyState{ 0x4000000000001000ULL, holderId, { holderId, memberId } };
    member->currentParty        = holder->currentParty;
    member->character->position = holder->character->position;

    auto& mob    = runtime.Mobs().GetOrCreate(mobId);
    mob.zoneId   = holder->zoneId;
    mob.position = holder->character->position;
    mob.hpMax = mob.hp = 2;
    mob.noExperience   = true;
    mob.allegiance     = kEnemyTargetingAllegiance;
    REQUIRE(runtime.DamageMob(mobId, holderId, 1).Succeeded());
    REQUIRE(mob.claim.has_value());
    REQUIRE(MobClaimIncludes(*mob.claim, memberId));

    SECTION("outside 50 yalms")
    {
        member->character->position.x += 51.0;
    }
    SECTION("another zone at the same coordinates")
    {
        member->zoneId                       = 23002;
        member->character->currentZoneId     = 23002;
        member->character->destinationZoneId = 0;
    }
    SECTION("another private area at the same coordinates")
    {
        member->character->currentPrivateArea = "OtherAchievementArea";
    }
    SECTION("another private area type at the same coordinates")
    {
        member->character->currentPrivateAreaType = holder->character->currentPrivateAreaType + 1;
    }
    SECTION("another content instance at the same coordinates")
    {
        member->character->currentContentInstanceId = holder->character->currentContentInstanceId + 1;
    }

    REQUIRE(runtime.DamageMob(mobId, holderId, 1).Succeeded());
    for (const auto achievementId : { 101U, 102U })
    {
        const auto holderProgress = GetAchievementProgress(holderId, achievementId);
        const auto memberProgress = GetAchievementProgress(memberId, achievementId);
        REQUIRE(holderProgress.Succeeded());
        REQUIRE(memberProgress.Succeeded());
        CHECK(holderProgress.progress->progress == 1);
        CHECK(memberProgress.progress->progress == 0);
    }
}

TEST_CASE("Achievement party kill excludes a non-party bystander", "[map][map-runtime-group-social]")
{
    using namespace bahamut::map;
    using bahamut::protocol::MapServerOpcode;
    constexpr std::uint32_t              holderId    = 0x100;
    constexpr std::uint32_t              memberId    = 0x200;
    constexpr std::uint32_t              bystanderId = 0x300;
    constexpr std::uint32_t              mobId       = 0x40001001;
    std::vector<bahamut::test::TestChar> characters;
    characters.push_back(bahamut::test::TestChar::Create(MakeCharacter()));
    REQUIRE(characters.front().Error().empty());
    auto             zones = MakeZoneRegistry();
    SeededMapRuntime runtime(zones);
    runtime.EnableAchievementLookup();
    PrimeLoggedInRuntime(runtime);
    for (const auto sessionId : { memberId, bystanderId })
    {
        PrimeSecondSession(characters, runtime, sessionId);
        REQUIRE(characters.back().Error().empty());
    }
    auto* holder    = runtime.Sessions().GetSession(holderId);
    auto* member    = runtime.Sessions().GetSession(memberId);
    auto* bystander = runtime.Sessions().GetSession(bystanderId);
    REQUIRE(holder != nullptr);
    REQUIRE(member != nullptr);
    REQUIRE(bystander != nullptr);
    REQUIRE(holder->character.has_value());
    REQUIRE(member->character.has_value());
    REQUIRE(bystander->character.has_value());
    holder->currentParty = MapPartyState{ 0x4000000000001000ULL, holderId, { holderId, memberId } };
    member->currentParty = holder->currentParty;
    const std::array<AchievementProgressChange, 1> initial{ { { 101, 99, 0, 100, false } } };
    for (auto* player : { holder, member, bystander })
    {
        player->character->position = holder->character->position;
        REQUIRE(SaveCharacterAchievementProgress(player->ActorId(), initial).save.Succeeded());
    }
    REQUIRE_FALSE(bystander->currentParty.has_value());

    auto& mob    = runtime.Mobs().GetOrCreate(mobId);
    mob.zoneId   = holder->zoneId;
    mob.position = holder->character->position;
    mob.hpMax = mob.hp = 2;
    mob.noExperience   = true;
    mob.allegiance     = kEnemyTargetingAllegiance;
    REQUIRE(runtime.DamageMob(mobId, holderId, 1).Succeeded());
    REQUIRE(mob.claim.has_value());
    REQUIRE(MobClaimIncludes(*mob.claim, memberId));
    REQUIRE_FALSE(MobClaimIncludes(*mob.claim, bystanderId));
    for (const auto sessionId : { holderId, memberId, bystanderId })
    {
        static_cast<void>(runtime.DrainPendingSessionSends(sessionId));
    }

    const auto death = runtime.DamageMob(mobId, bystanderId, 1);
    REQUIRE(death.Succeeded());
    CHECK(std::none_of(death.clientSends.begin(), death.clientSends.end(), [](const auto& packet)
                       {
                           return HasOpcode(packet, MapServerOpcode::AchievementEarned);
                       }));
    for (const auto sessionId : { holderId, memberId, bystanderId })
    {
        const auto first  = GetAchievementProgress(sessionId, 101);
        const auto second = GetAchievementProgress(sessionId, 102);
        REQUIRE(first.Succeeded());
        REQUIRE(second.Succeeded());
        CHECK(first.progress->progress == (sessionId == bystanderId ? 99U : 100U));
        CHECK(second.progress->progress == (sessionId == bystanderId ? 0U : 1U));
        const auto pending = runtime.DrainPendingSessionSends(sessionId);
        CHECK(std::count_if(pending.begin(), pending.end(), [](const auto& packet)
                            {
                                return HasOpcode(packet, MapServerOpcode::AchievementEarned);
                            }) == (sessionId == bystanderId ? 0 : 1));
    }
}

TEST_CASE("Achievement point write failure rolls back the earn", "[map][map-runtime-group-social]")
{
    using namespace bahamut::map;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase dbInterface(MakeCharacter());
    dbInterface.db.onFailureOnce("UPDATE chara SET achievement_points = ? WHERE id = ?", 0);
    const std::array<AchievementProgressChange, 1> change{ { { 101, 100, 0, 100, true } } };
    const auto                                     result = SaveCharacterAchievementProgress(0x100, change);
    REQUIRE_FALSE(result.save.Succeeded());
    CHECK(result.earnedIds.empty());
    const auto progress = GetAchievementProgress(0x100, 101);
    REQUIRE(progress.Succeeded());
    CHECK(progress.progress->progress == 0);
    const auto summary = GetAchievementSummary(0x100);
    REQUIRE(summary.Succeeded());
    CHECK(summary.summary->latestAchievementIds.empty());
}
