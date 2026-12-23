#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/db/fake_database.h"
#include "db/database.h"
#include "harness/require.h"
#include "harness/test_char.h"
#include "map_session_container.h"
#include "protocol/game/s2c/0x01d4_gm_ticket.h"
#include "protocol/game/support/wire_util.h"
#include "protocol/opcodes.h"
#include "session_lifecycle.h"
#include "zone/zone_registry.h"

namespace
{

using bahamut::db::testing::ParamAs;
using bahamut::db::testing::ScopedFakeDatabase;

constexpr std::string_view kLoadOpenTicketSql =
    "SELECT title, body FROM supportdesk_tickets WHERE name = ? AND is_open = 1 ORDER BY id DESC LIMIT 1";
constexpr std::string_view kCloseTicketsSql =
    "UPDATE supportdesk_tickets SET is_open = 0 WHERE name = ? AND is_open = 1";

bahamut::map::CharacterCore MakeSupportDeskCharacter(std::string name)
{
    bahamut::map::CharacterCore character;
    character.name                      = std::move(name);
    character.currentZoneId             = 23001;
    character.tribe                     = 1;
    character.parameters.mainSkill      = bahamut::ClassId::Thm;
    character.parameters.mainSkillLevel = 17;
    character.classLevels.thm           = 17;
    character.currentJob                = bahamut::ClassId::Thm;
    return character;
}

void BeginSupportDeskSession(
    bahamut::map::MapSessionContainer& registry,
    std::uint32_t                      characterId)
{
    bahamut::map::ZoneDefinition zone;
    zone.id        = 23001;
    zone.zoneName  = "sea0Field01";
    zone.regionId  = 101;
    zone.classPath = "/Area/Zone/ZoneMasterSeaS0";
    bahamut::map::ZoneRegistry zones;
    REQUIRE(zones.AddZone(std::move(zone)) == bahamut::map::ZoneRegistryError::None);
    REQUIRE(registry.ApplySessionBegin({ characterId, true }, zones).Succeeded());
}

bahamut::protocol::SubPacket MakeSupportDeskRequest(
    bahamut::protocol::MapClientOpcode opcode,
    std::uint32_t                      characterId)
{
    auto packet = bahamut::protocol::MakeGameMessageSubPacket(
        static_cast<std::uint16_t>(opcode), characterId, {});
    REQUIRE(packet.has_value());
    return std::move(*packet);
}

void RequireTicketText(
    const bahamut::map::MapSessionPlan& plan,
    std::string_view                    title,
    std::string_view                    body)
{
    REQUIRE(plan.Succeeded());
    REQUIRE(plan.clientSends.size() == 1);
    const auto& packet = plan.clientSends.front();
    REQUIRE(packet.GameOpcode() == static_cast<std::uint16_t>(bahamut::protocol::MapServerOpcode::GMTicket));
    REQUIRE(packet.payload.size() == bahamut::protocol::map::kGmTicketPayloadSize);
    const std::span<const std::uint8_t> payload(packet.payload);
    CHECK(bahamut::protocol::game::support::ReadNulTerminatedText(
              payload.first(bahamut::protocol::map::kGmTicketTitleSize)) == title);
    CHECK(bahamut::protocol::game::support::ReadNulTerminatedText(
              payload.subspan(bahamut::protocol::map::kGmTicketBodyOffset)) == body);
}

class SavedSupportTickets
{
public:
    ~SavedSupportTickets()
    {
        for (const auto& ticket : tickets_)
        {
            const auto result = bahamut::db::PreparedStmt(
                "DELETE FROM supportdesk_tickets WHERE name = ? AND title = ?",
                ticket.playerName,
                ticket.title);
            CHECK(result != nullptr);
        }
    }

    void Save(const bahamut::map::SupportDeskTicket& ticket)
    {
        const auto existing = bahamut::db::PreparedStmt(
            "SELECT id FROM supportdesk_tickets WHERE name = ? AND title = ?",
            ticket.playerName,
            ticket.title);
        REQUIRE(existing != nullptr);
        REQUIRE_FALSE(existing->Next());
        tickets_.push_back(ticket);
        REQUIRE(bahamut::map::SaveSupportTicket(ticket).Succeeded());
    }

private:
    std::vector<bahamut::map::SupportDeskTicket> tickets_;
};

void RequireSavedTicketOpen(const bahamut::map::SupportDeskTicket& ticket, bool isOpen)
{
    const auto result = bahamut::db::PreparedStmt(
        "SELECT title, body, is_open FROM supportdesk_tickets WHERE name = ? AND title = ?",
        ticket.playerName,
        ticket.title);
    REQUIRE(result != nullptr);
    REQUIRE(result->Next());
    CHECK(result->Get<std::string>("title") == ticket.title);
    CHECK(result->Get<std::string>("body") == ticket.body);
    CHECK(result->Get<bool>("is_open") == isOpen);
    CHECK_FALSE(result->Next());
}

TEST_CASE("Saving a support ticket binds the player name title body and language", "[map][support-ticket-save]")
{
    ScopedFakeDatabase fake;
    fake.db.enqueueUpdate(1);

    bahamut::map::SupportDeskTicket ticket;
    ticket.playerName   = "Aldric";
    ticket.title        = "Ticket title";
    ticket.body         = "Ticket body";
    ticket.languageCode = 2;

    bahamut::map::SupportDeskTicketSaveResult result = bahamut::map::SaveSupportTicket(ticket);

    BAHAMUT_REQUIRE(result.Succeeded(), "support ticket save should succeed");
    BAHAMUT_REQUIRE(fake.db.calls.size() == 1, "support ticket save should execute one query");

    const auto& params = fake.db.calls[0].params;

    BAHAMUT_REQUIRE(fake.db.calls[0].query == bahamut::map::kSaveSupportDeskTicketSql, "support ticket save should use supportdesk_tickets SQL");
    BAHAMUT_REQUIRE(params.size() == 4, "support ticket save should bind four parameters");
    BAHAMUT_REQUIRE(ParamAs<std::string>(params[0]) == "Aldric", "support ticket save should bind player name");
    BAHAMUT_REQUIRE(ParamAs<std::string>(params[1]) == "Ticket title", "support ticket save should bind title");
    BAHAMUT_REQUIRE(ParamAs<std::string>(params[2]) == "Ticket body", "support ticket save should bind body");
    BAHAMUT_REQUIRE(ParamAs<std::uint32_t>(params[3]) == 2, "support ticket save should bind language code");
}

TEST_CASE("Saving a support ticket rejects an execute failure", "[map][support-ticket-save]")
{
    ScopedFakeDatabase fake;
    fake.db.enqueueFailure(0);

    bahamut::map::SupportDeskTicket ticket;
    ticket.playerName   = "Aldric";
    ticket.title        = "Ticket title";
    ticket.body         = "Ticket body";
    ticket.languageCode = 2;

    bahamut::map::SupportDeskTicketSaveResult result = bahamut::map::SaveSupportTicket(ticket);

    BAHAMUT_REQUIRE(!result.Succeeded(), "support ticket execute failure should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::SupportDeskRepositoryError::QueryFailed, "support ticket execute failure should report query failed");
    BAHAMUT_REQUIRE(result.dbStatus.error == bahamut::db::DbError::QueryFailed, "support ticket execute failure should preserve db status");
    BAHAMUT_REQUIRE(fake.db.calls.size() == 1, "support ticket execute failure should still issue query");
}

TEST_CASE("A saved support ticket lifecycle survives session replacement", "[map][database][support-ticket-save]")
{
    auto                              character = bahamut::test::TestChar::Create(MakeSupportDeskCharacter("SupportDeskLifecycle"));
    const auto                        id        = character.CharacterId();
    bahamut::map::MapSessionContainer registry;
    BeginSupportDeskSession(registry, id);
    const auto statusRequest = MakeSupportDeskRequest(bahamut::protocol::MapClientOpcode::StartGMTicketRequest, id);
    const auto ticketRequest = MakeSupportDeskRequest(bahamut::protocol::MapClientOpcode::GMTicketRequest, id);
    const auto closeRequest  = MakeSupportDeskRequest(bahamut::protocol::MapClientOpcode::EndGMTicketRequest, id);

    SavedSupportTickets                   saved;
    const std::string                     suffix = std::to_string(id);
    const bahamut::map::SupportDeskTicket older{ character.Character().name, "Older " + suffix, "Older body", 2 };
    const bahamut::map::SupportDeskTicket newest{ character.Character().name, "Newest " + suffix, "Saved body", 2 };
    const bahamut::map::SupportDeskTicket closed{ character.Character().name, "Closed " + suffix, "Closed body", 2 };
    const bahamut::map::SupportDeskTicket other{ "SupportDeskOther" + suffix, "Other " + suffix, "Other body", 2 };
    saved.Save(older);
    saved.Save(newest);
    saved.Save(closed);
    saved.Save(other);
    REQUIRE(bahamut::db::PreparedStmt(
                "UPDATE supportdesk_tickets SET is_open = 0 WHERE name = ? AND title = ?",
                closed.playerName,
                closed.title) != nullptr);

    const auto status = registry.ApplyStartGMTicketRequest(statusRequest);
    REQUIRE(status.Succeeded());
    REQUIRE(status.clientSends.size() == 1);
    CHECK(status.clientSends.front().payload.front() == 1);
    CHECK(registry.GetSession(id)->lastStartGmTicketFlag);
    RequireTicketText(registry.ApplyGMTicketRequest(ticketRequest), newest.title, newest.body);

    bahamut::map::MapSessionContainer replacement;
    BeginSupportDeskSession(replacement, id);
    RequireTicketText(replacement.ApplyGMTicketRequest(ticketRequest), newest.title, newest.body);
    const auto close = replacement.ApplyEndGMTicketRequest(closeRequest);
    REQUIRE(close.Succeeded());
    REQUIRE(close.clientSends.size() == 1);
    CHECK(close.clientSends.front().GameOpcode() == static_cast<std::uint16_t>(bahamut::protocol::MapServerOpcode::EndGMTicket));
    CHECK(close.clientSends.front().payload.front() == 1);
    RequireSavedTicketOpen(older, false);
    RequireSavedTicketOpen(newest, false);
    RequireSavedTicketOpen(closed, false);
    RequireSavedTicketOpen(other, true);

    // Discard the first close response and retry from another loaded session.
    bahamut::map::MapSessionContainer retry;
    BeginSupportDeskSession(retry, id);
    const auto repeatedClose = retry.ApplyEndGMTicketRequest(closeRequest);
    REQUIRE(repeatedClose.Succeeded());
    REQUIRE(repeatedClose.clientSends.size() == 1);
    CHECK(repeatedClose.clientSends.front().payload == close.clientSends.front().payload);
    const auto closedStatus = retry.ApplyStartGMTicketRequest(statusRequest);
    REQUIRE(closedStatus.Succeeded());
    REQUIRE(closedStatus.clientSends.size() == 1);
    CHECK(closedStatus.clientSends.front().payload.front() == 0);
    CHECK_FALSE(retry.GetSession(id)->lastStartGmTicketFlag);
    RequireTicketText(retry.ApplyGMTicketRequest(ticketRequest), "", "");
    RequireSavedTicketOpen(newest, false);
    RequireSavedTicketOpen(other, true);
}

using SupportDeskHandler = bahamut::map::MapSessionPlan (bahamut::map::MapSessionContainer::*)(const bahamut::protocol::SubPacket&);

const std::array<std::pair<bahamut::protocol::MapClientOpcode, SupportDeskHandler>, 3> kTicketHandlers = { { { bahamut::protocol::MapClientOpcode::StartGMTicketRequest, &bahamut::map::MapSessionContainer::ApplyStartGMTicketRequest },
                                                                                                             { bahamut::protocol::MapClientOpcode::GMTicketRequest, &bahamut::map::MapSessionContainer::ApplyGMTicketRequest },
                                                                                                             { bahamut::protocol::MapClientOpcode::EndGMTicketRequest, &bahamut::map::MapSessionContainer::ApplyEndGMTicketRequest } } };

void RequireCloseFailureReply(
    const bahamut::map::MapSessionPlan& plan,
    bahamut::protocol::MapClientOpcode  opcode)
{
    CHECK(plan.clientSends.empty());
    if (opcode != bahamut::protocol::MapClientOpcode::EndGMTicketRequest)
    {
        CHECK(plan.failureSends.empty());
        return;
    }
    REQUIRE(plan.failureSends.size() == 1);
    CHECK(plan.failureSends.front().GameOpcode() == static_cast<std::uint16_t>(bahamut::protocol::MapServerOpcode::EndGMTicket));
    CHECK(plan.failureSends.front().payload.front() == 0);
}

TEST_CASE("Support ticket repository failures acknowledge only a failed close", "[map][support-ticket-save]")
{
    auto                              character = bahamut::test::TestChar::Create(MakeSupportDeskCharacter("SupportDeskFailure"));
    const auto                        id        = character.CharacterId();
    bahamut::map::MapSessionContainer registry;
    BeginSupportDeskSession(registry, id);
    ScopedFakeDatabase fake;
    for (const auto& [opcode, handler] : kTicketHandlers)
    {
        const auto callCount = fake.db.calls.size();
        fake.db.enqueueFailure(0);
        const auto request = MakeSupportDeskRequest(opcode, id);
        const auto failed  = (registry.*handler)(request);
        CHECK(failed.error == bahamut::map::MapSessionError::SupportDeskSaveFailed);
        CHECK(failed.dbStatus.error == bahamut::db::DbError::QueryFailed);
        RequireCloseFailureReply(failed, opcode);
        REQUIRE(fake.db.calls.size() == callCount + 1);
        const auto& call = fake.db.calls.back();
        CHECK(call.query == (opcode == bahamut::protocol::MapClientOpcode::EndGMTicketRequest ? kCloseTicketsSql : kLoadOpenTicketSql));
        REQUIRE(call.params.size() == 1);
        CHECK(ParamAs<std::string>(call.params.front()) == character.Character().name);
    }
    const auto* session = registry.GetSession(id);
    REQUIRE(session != nullptr);
    CHECK(session->startGmTicketRequestCount == 0);
    CHECK(session->gmTicketRequestCount == 0);
    CHECK(session->endGmTicketRequestCount == 0);
    CHECK_FALSE(session->lastEndGmTicketFlag);

    fake.db.enqueueUpdate(0);
    CHECK(registry.ApplyEndGMTicketRequest(MakeSupportDeskRequest(
                                               bahamut::protocol::MapClientOpcode::EndGMTicketRequest, id))
              .Succeeded());
    CHECK(session->endGmTicketRequestCount == 1);
}

TEST_CASE("Support ticket handlers reject a missing owner", "[map][support-ticket-save]")
{
    auto                              character = bahamut::test::TestChar::Create(MakeSupportDeskCharacter("SupportDeskNoOwner"));
    const auto                        id        = character.CharacterId();
    bahamut::map::MapSessionContainer registry;
    BeginSupportDeskSession(registry, id);
    registry.GetSession(id)->character.reset();
    ScopedFakeDatabase fake;
    for (const auto& [opcode, handler] : kTicketHandlers)
    {
        const auto plan = (registry.*handler)(MakeSupportDeskRequest(opcode, id));
        CHECK(plan.error == bahamut::map::MapSessionError::MissingCharacter);
        RequireCloseFailureReply(plan, opcode);
    }
    CHECK(fake.db.calls.empty());
}

} // namespace
