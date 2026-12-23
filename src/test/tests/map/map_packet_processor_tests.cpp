#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "common/db/fake_database.h"
#include "common/db/keyed_fake_database.h"
#include "db/database.h"
#include "harness/character_interface_database.h"
#include "harness/event_packet_harness.h"
#include "harness/packet_opcode.h"
#include "harness/payload_read.h"
#include "harness/require.h"
#include "harness/zone_registry_fixture.h"
#include "inventory/item_persistence.h"
#include "map_packet_processor.h"
#include "map_session_container.h"
#include "protocol/byte_buffer.h"
#include "protocol/game/c2s/0x0002_unknown_0x02.h"
#include "protocol/game/c2s/0x0003_chat.h"
#include "protocol/game/c2s/0x00cd_set_target.h"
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
#include "protocol/game/s2c/0x01c8_current_recruitment_details.h"
#include "protocol/game/s2c/0x01cb_send_blacklist.h"
#include "protocol/game/s2c/0x01ce_send_friendlist.h"
#include "protocol/game/s2c/0x01cf_friend_status.h"
#include "protocol/game/s2c/0x01d0_faq_list_response.h"
#include "protocol/game/s2c/0x01d1_faq_body_response.h"
#include "protocol/game/s2c/0x01d2_issue_list_response.h"
#include "protocol/game/s2c/0x01d4_gm_ticket.h"
#include "protocol/game/s2c/0x01d5_gm_ticket_sent_response.h"
#include "protocol/game/s2c/0x01d6_end_gm_ticket.h"
#include "protocol/opcodes.h"
#include "protocol/sub_packet.h"
#include "session_lifecycle.h"
#include "transports/airship_persistence.h"
#include "zone/zone_registry.h"
#include <stdexcept>

TEST_CASE("Map packet processor preserves terminal response scope", "[map][ipc][map-packet-processor]")
{
    using namespace bahamut::map;
    bahamut::ipc::PeerNonce nonce{};
    nonce[0] = 1;
    const bahamut::ipc::IpcScope scope{ bahamut::ipc::MessageScope::Session, 0x100, 77, 2, nonce };
    MapSessionPlan               plan;
    plan.scope        = scope;
    plan.action       = MapSessionAction::SendSessionEndConfirm;
    plan.send         = bahamut::ipc::SessionEndConfirm{ 0x100, 0, 0, 77 };
    const auto result = WrapSessionPlan(0x100, std::move(plan));
    CHECK(result.scope == scope);
    REQUIRE(result.scopedBackendSends.size() == 1);
    CHECK(result.scopedBackendSends[0].scope == scope);
    CHECK(std::get<bahamut::ipc::SessionEndConfirm>(result.scopedBackendSends[0].message).worldRegistrationGeneration == 77);

    MapSessionPlan failure;
    failure.scope     = scope;
    failure.error     = MapSessionError::CharacterLoadFailed;
    const auto failed = WrapSessionPlan(0x100, std::move(failure));
    CHECK_FALSE(failed.Succeeded());
    CHECK(failed.scope == scope);
}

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
    return character;
}

bahamut::map::CharacterInventoryItem MakeInventoryItem()
{
    bahamut::map::CharacterInventoryItem item;
    item.serverItemId = 5001;
    item.itemId       = 6001;
    item.quantity     = 1;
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

const std::vector<std::string> kHydratedCharacterCoreColumns = {
    "id", "name", "position_x", "position_y", "position_z", "rotation", "actor_state", "current_zone_id", "destination_zone_id", "destination_spawn_type", "current_private_area", "current_private_area_type", "guardian", "birth_day", "birth_month", "initial_town", "tribe", "gc_current", "gc_limsa_rank", "gc_gridania_rank", "gc_uldah_rank", "current_title", "current_job", "rest_bonus", "rest_bonus_checkpoint", "achievement_points", "play_time", "homepoint", "homepoint_inn", "hp", "mp", "main_skill", "gm_level", "anima", "anima_recovery_time", "content_return_zone_id", "content_return_x", "content_return_y", "content_return_z", "content_return_rotation", "gm_badge"
};

const std::vector<std::string> kHydratedClassLevelColumns = {
    "pug", "gla", "mrd", "arc", "lnc", "thm", "cnj", "crp", "bsm", "arm", "gsm", "ltw", "wvr", "alc", "cul", "min", "btn", "fsh"
};

const std::vector<std::string> kHydratedScenarioQuestColumns = {
    "slot", "quest_id", "quest_data", "quest_flags", "current_phase", "current_counter_0", "current_counter_1", "current_counter_2"
};

const std::vector<std::string> kHydratedItemPackageColumns = {
    "item_instance_id", "item_id", "modifierId", "quantity", "quality", "dealing_value", "dealing_mode", "dealing_attached1", "dealing_attached2", "dealing_attached3", "dealing_tag", "bazaar_mode", "durability", "main_quality", "sub_quality1", "sub_quality2", "sub_quality3", "param1", "param2", "param3", "spiritbind", "materia1", "materia2", "materia3", "materia4", "materia5", "catalog_durability", "catalog_exclusive"
};

bahamut::db::testing::Row MakeHydratedCharacterRow()
{
    return bahamut::db::testing::Row{
        static_cast<std::int64_t>(0x100),
        std::string("Aldric"),
        10.5,
        20.25,
        30.75,
        1.5,
        static_cast<std::int64_t>(3),
        static_cast<std::int64_t>(23001),
        static_cast<std::int64_t>(24002),
        static_cast<std::int64_t>(2),
        std::string("innRoom"),
        static_cast<std::int64_t>(7),
        static_cast<std::int64_t>(4),
        static_cast<std::int64_t>(8),
        static_cast<std::int64_t>(5),
        static_cast<std::int64_t>(2),
        static_cast<std::int64_t>(11),
        static_cast<std::int64_t>(1),
        static_cast<std::int64_t>(2),
        static_cast<std::int64_t>(3),
        static_cast<std::int64_t>(4),
        static_cast<std::int64_t>(0), // current_title: nonzero titles are revalidated at login
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(1200),
        static_cast<std::int64_t>(1000),
        static_cast<std::int64_t>(44),
        static_cast<std::int64_t>(900),
        static_cast<std::int64_t>(23001),
        static_cast<std::int64_t>(1),
        static_cast<std::int64_t>(321),
        static_cast<std::int64_t>(123),
        static_cast<std::int64_t>(22),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(100),
        static_cast<std::int64_t>(0),
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        static_cast<std::int64_t>(0)
    };
}

bahamut::db::testing::Row MakeHydratedClassLevelRow()
{
    return bahamut::db::testing::Row{
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(17),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(0)
    };
}

bahamut::db::testing::Row MakeHydratedScenarioQuestRow()
{
    return bahamut::db::testing::Row{
        static_cast<std::int64_t>(2),
        static_cast<std::int64_t>(90001),
        std::string("{\"phase\":1}"),
        static_cast<std::int64_t>(77),
        static_cast<std::int64_t>(4),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(0)
    };
}

bahamut::db::testing::Row MakeHydratedInventoryItemRow()
{
    return bahamut::db::testing::Row{
        static_cast<std::int64_t>(5001),
        static_cast<std::int64_t>(6001),
        bahamut::db::testing::Cell{},
        static_cast<std::int64_t>(2),
        static_cast<std::int64_t>(3),
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{},
        bahamut::db::testing::Cell{}
    };
}

void EnqueueHydratedCharacterRepositoryRows(bahamut::db::testing::FakeDatabase& db)
{
    db.enqueueUpdate(0);                                                                            // admission START
    db.enqueueSelect({ "id" }, { bahamut::db::testing::Row{ std::uint64_t(0x100) } });              // chara fence
    db.enqueueSelect({}, {});                                                                       // absent booking, without a fabricated native bypass
    db.enqueueSelect(kHydratedCharacterCoreColumns, { MakeHydratedCharacterRow() });                // core
    db.enqueueSelect({ "MAX(id)" }, { bahamut::db::testing::Row{ bahamut::db::testing::Cell{} } }); // max server item id
    db.enqueueSelect(kHydratedClassLevelColumns, { MakeHydratedClassLevelRow() });                  // class levels
    db.enqueueSelect({}, {});                                                                       // class experience
    db.enqueueSelect({}, {});                                                                       // attribute allocation
    db.enqueueSelect({}, {});                                                                       // appearance
    db.enqueueSelect({}, {});                                                                       // status effects
    db.enqueueSelect({}, {});                                                                       // chocobo
    db.enqueueSelect({}, {});                                                                       // timers
    db.enqueueSelect({}, {});                                                                       // hotbar
    db.enqueueSelect(kHydratedScenarioQuestColumns, { MakeHydratedScenarioQuestRow() });            // scenario quests
    db.enqueueSelect({}, {});                                                                       // completed quests
    db.enqueueSelect({}, {});                                                                       // aetherytes
    db.enqueueSelect({}, {});                                                                       // acquired commands
    db.enqueueSelect({}, {});                                                                       // local guildleves
    db.enqueueSelect({}, {});                                                                       // regional guildleves
    db.enqueueSelect({}, {});                                                                       // npc linkshells
    db.enqueueSelect(kHydratedItemPackageColumns, { MakeHydratedInventoryItemRow() });              // item package: normal
    db.enqueueSelect({}, {});                                                                       // item package: key items
    db.enqueueSelect({}, {});                                                                       // item package: currency crystals
    db.enqueueSelect({}, {});                                                                       // item package: bazaar
    db.enqueueSelect({}, {});                                                                       // item package: meld request
    db.enqueueSelect({}, {});                                                                       // item package: loot
    db.enqueueSelect({}, {});                                                                       // equipment
    db.enqueueSelect({}, {});                                                                       // companion
    db.enqueueUpdate(0);                                                                            // delete expired vars
    db.enqueueSelect({}, {});                                                                       // vars
    db.enqueueUpdate(0);                                                                            // definite admission COMMIT before publication/jail load
    db.enqueueSelect({}, {});                                                                       // jail origin
    db.enqueueSelect({}, {});                                                                       // saved hotbar recasts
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
    std::uint32_t pingTime)
{
    bahamut::protocol::ByteWriter payload(4);
    if (!payload.WriteUInt32(pingTime))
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
    std::uint32_t    sessionId,
    std::uint8_t     countdownLength,
    std::uint64_t    syncTime,
    std::string_view text = {})
{
    bahamut::protocol::ByteWriter payload(0x30);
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

    while (payload.Size() < 0x10)
    {
        if (!payload.WriteUInt8(0))
        {
            return std::nullopt;
        }
    }

    for (const char ch : text)
    {
        if (!payload.WriteUInt8(static_cast<std::uint8_t>(ch)))
        {
            return std::nullopt;
        }
    }

    while (payload.Size() < 0x30)
    {
        if (!payload.WriteUInt8(0))
        {
            return std::nullopt;
        }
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
    std::uint32_t    logType,
    std::string_view message)
{
    bahamut::protocol::ByteWriter payload(
        bahamut::protocol::map::kChatMessagePrefixSize + bahamut::protocol::map::kChatMessageTextSize);
    if (!payload.WriteUInt64(0x1122334455667788) || !payload.WriteFloat32(1.0F) || !payload.WriteFloat32(2.0F) || !payload.WriteFloat32(3.0F) || !payload.WriteFloat32(4.0F) || !payload.WriteUInt32(logType) || !WriteString(payload, message) || !payload.WriteUInt8(0))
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

TEST_CASE("Map packet processor session begin creates a map session", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry        zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::PeerNonce           nonce{};
    nonce[0] = 3;
    const bahamut::ipc::IpcScope scope{ bahamut::ipc::MessageScope::Session, 0x100, 77, 1, nonce };
    bahamut::ipc::SessionBegin   begin{ 0x100, true, 0, 77 };

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::WrapSessionPlan(0x100, registry.ApplySessionBegin(begin, zoneRegistry, {}, scope));
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor begin stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor begin should emit one event");
    BAHAMUT_REQUIRE(result.events[0].sessionId == 0x100, "map processor begin should preserve source session id");
    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::SessionStarted, "map processor begin should report session started");
    CHECK(result.scope == scope);
    BAHAMUT_REQUIRE((session != nullptr && session->isLogin), "map processor begin should create login session");
    CHECK(session->ipcScope == scope);
    BAHAMUT_REQUIRE(!session->needsZoneIn, "map processor login begin should not mark transfer zone-in");
}

TEST_CASE("Map packet processor queues a pong for a forwarded ping", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> ping =
        BuildPingPacket(0x100, 0x11223344);

    BAHAMUT_REQUIRE(ping.has_value(), "map processor ping packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *ping });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor ping stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor ping stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor ping stream should emit one event");
    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::PingReceived, "map processor ping should report ping received");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "map processor ping should send one client packet");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::Pong), "map processor ping should queue PongPacket");
    BAHAMUT_REQUIRE(result.clientSends[0].header.targetId == 0x100, "map processor ping should target the session id");
    BAHAMUT_REQUIRE(result.clientSends[0].payload.size() == bahamut::protocol::map::kPongPacketPayloadSize, "map processor ping should send PongPacket payload");
    BAHAMUT_REQUIRE((session != nullptr && session->lastClientPingTime == 0x11223344), "map processor ping should refresh session ping time");
}

TEST_CASE("Map packet processor queues a bootstrap response for a forwarded unknown 0x02 packet", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildUnknown0x02ReceivePacket(0x100, 0x11223344);

    BAHAMUT_REQUIRE(request.has_value(), "map processor unknown 0x02 packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor unknown 0x02 stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor unknown 0x02 stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor unknown 0x02 stream should emit one event");
    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::Unknown0x02Received, "map processor unknown 0x02 should report received action");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "map processor unknown 0x02 should send one client packet");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::Unknown0x02), "map processor unknown 0x02 should queue _0x02Packet");
    BAHAMUT_REQUIRE(result.clientSends[0].payload.size() == bahamut::protocol::map::kUnknown0x02PacketPayloadSize, "map processor unknown 0x02 should send _0x02Packet payload");
    BAHAMUT_REQUIRE((session != nullptr && session->lastUnknown0x02Unknown == 0x11223344), "map processor unknown 0x02 should store unknown field");
}

TEST_CASE("Map packet processor keeps session state across separate backend streams", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildUnknown0x02ReceivePacket(0x100, 0x11223344);

    BAHAMUT_REQUIRE(request.has_value(), "map processor separate-stream packets should build");

    std::optional<std::vector<std::uint8_t>> requestBytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(requestBytes.has_value(), "map processor separate-stream bytes should build");

    bahamut::map::MapPacketProcessorResult beginResult =
        bahamut::map::WrapSessionPlan(0x100, registry.ApplySessionBegin(begin, zoneRegistry));
    bahamut::map::MapPacketProcessorResult requestResult =
        bahamut::map::ProcessMapBackendSubPacketStream(*requestBytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(beginResult.Succeeded(), "map processor should accept standalone session begin stream");
    BAHAMUT_REQUIRE(requestResult.Succeeded(), "map processor should accept follow-up stream on existing session");
    BAHAMUT_REQUIRE(beginResult.events.size() == 1, "standalone session begin should emit one event");
    BAHAMUT_REQUIRE(requestResult.events.size() == 1, "follow-up stream should emit one event");
    BAHAMUT_REQUIRE(requestResult.events[0].action == bahamut::map::MapSessionAction::Unknown0x02Received, "follow-up stream should process unknown 0x02");
    BAHAMUT_REQUIRE(requestResult.clientSends.size() == 1, "follow-up stream should queue one client packet");
    BAHAMUT_REQUIRE(HasOpcode(requestResult.clientSends[0], bahamut::protocol::MapServerOpcode::Unknown0x02), "follow-up stream should queue _0x02Packet");
    BAHAMUT_REQUIRE((session != nullptr && session->lastUnknown0x02Unknown == 0x11223344), "follow-up stream should update the existing session");
}

TEST_CASE("Map packet processor stores forwarded chat in the session state", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> chat =
        BuildChatMessagePacket(
            0x100,
            bahamut::protocol::map::kMessageTypeShout,
            "hello");

    BAHAMUT_REQUIRE(chat.has_value(), "map processor chat packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *chat });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor chat stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor chat stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor chat stream should emit one event");
    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::ChatReceived, "map processor chat should report received action");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "map processor chat should not send client packets yet");
    BAHAMUT_REQUIRE((session != nullptr && session->lastChatMessage == "hello"), "map processor chat should store message text");
    BAHAMUT_REQUIRE((session != nullptr && session->lastChatLogType == bahamut::protocol::map::kMessageTypeShout), "map processor chat should store log type");
    BAHAMUT_REQUIRE((session != nullptr && session->lastChatNeedsBroadcast), "map processor chat should mark shout as broadcast candidate");
    BAHAMUT_REQUIRE((session != nullptr && session->chatCount == 1), "map processor chat should count chat packets");
}

TEST_CASE("Map packet processor session end creates a confirm", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry        zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin        begin{ 0x100, true };
    bahamut::ipc::SessionEnd          end{ 0x100, MakeDestination(184) };

    bahamut::map::MapPacketProcessorResult setupResult =
        bahamut::map::WrapSessionPlan(0x100, registry.ApplySessionBegin(begin, zoneRegistry));
    BAHAMUT_REQUIRE(setupResult.Succeeded(), "map processor end setup should process");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::WrapSessionPlan(0x100, registry.ApplySessionEnd(end));

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor end stream should process");
    BAHAMUT_REQUIRE(result.backendSends.size() == 1, "map processor end should produce one backend send");

    BAHAMUT_REQUIRE(std::holds_alternative<bahamut::ipc::SessionEndConfirm>(result.backendSends[0]), "map processor end confirm should carry a SessionEndConfirm");

    const bahamut::ipc::SessionEndConfirm& confirm =
        std::get<bahamut::ipc::SessionEndConfirm>(result.backendSends[0]);

    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor end should emit one event");
    BAHAMUT_REQUIRE(result.events[0].sessionId == 0x100, "map processor end should preserve source session id");
    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::SendSessionEndConfirm, "map processor end should report confirm action");
    BAHAMUT_REQUIRE(result.events[0].persistenceBoundary == bahamut::map::MapPersistenceBoundary::ZoneTransfer, "map processor end should mark zone transfer boundary");
    BAHAMUT_REQUIRE(!registry.Contains(0x100), "map processor end should remove map session");
    BAHAMUT_REQUIRE(confirm.sessionId == 0x100, "map processor confirm should preserve session id");
    BAHAMUT_REQUIRE(confirm.destinationZone == 184, "map processor confirm should preserve destination zone");
}

TEST_CASE("Map packet processor session begin loads the character in the runtime path", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer                         registry;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                                begin{ 0x100, true };

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::WrapSessionPlan(0x100, registry.ApplySessionBegin(begin, zoneRegistry));
    const bahamut::map::MapSession* session = registry.GetSession(0x100);
    const std::size_t               coreCallCount =
        characterInterface.db.callsMatching(bahamut::map::kGetCharacterCoreSql).size();

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor loaded begin should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor loaded begin should emit one event");
    BAHAMUT_REQUIRE(result.events[0].zoneId == 23001, "map processor loaded begin should report zone id");
    BAHAMUT_REQUIRE(coreCallCount == 1, "map processor loaded begin should query character once");
    BAHAMUT_REQUIRE(session != nullptr, "map processor loaded begin should store session");
    BAHAMUT_REQUIRE(session->character.has_value(), "map processor loaded begin should keep character");
    BAHAMUT_REQUIRE(session->zoneId == 23001, "map processor loaded begin should keep zone id");
}

TEST_CASE("Map packet processor session begin hydrates repository rows", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer        registry;
    bahamut::db::testing::ScopedFakeDatabase fake;
    EnqueueHydratedCharacterRepositoryRows(fake.db);
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry({ 23001, 24002 });
    bahamut::ipc::SessionBegin begin{ 0x100, true };

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::WrapSessionPlan(0x100, registry.ApplySessionBegin(begin, zoneRegistry));
    const bahamut::map::MapSession* session = registry.GetSession(0x100);
    BAHAMUT_REQUIRE(result.Succeeded(), "map processor hydrated begin should process");
    BAHAMUT_REQUIRE(session != nullptr, "map processor hydrated begin should store session");
    BAHAMUT_REQUIRE(session->character.has_value(), "map processor hydrated begin should keep character");

    const bahamut::map::CharacterCore& character       = *session->character;
    const auto&                        coreCall        = fake.db.calls[3];
    const auto&                        scenarioCall    = fake.db.calls[13];
    const auto&                        itemPackageCall = fake.db.calls[20];

    BAHAMUT_REQUIRE(fake.db.calls.size() == 33, "map processor hydrated begin should execute the character load query set");
    BAHAMUT_REQUIRE((fake.db.calls[0].query == "START TRANSACTION" && fake.db.calls[1].query == bahamut::map::kLockCharacterRowSql && ParamAs<std::uint32_t>(fake.db.calls[1].params[0]) == 0x100 && fake.db.calls[2].query == bahamut::map::kLockAirshipBookingSql && ParamAs<std::uint32_t>(fake.db.calls[2].params[0]) == 0x100 && fake.db.calls[30].query == "COMMIT"), "map processor admission should fence before core and commit before jail/publication");
    BAHAMUT_REQUIRE(coreCall.query == bahamut::map::kGetCharacterCoreSql, "map processor hydrated begin should use character core SQL");
    BAHAMUT_REQUIRE((coreCall.params.size() == 1 && ParamAs<std::uint32_t>(coreCall.params[0]) == 0x100), "map processor hydrated begin should bind session id as character id");
    BAHAMUT_REQUIRE(scenarioCall.query == bahamut::map::kGetCharacterScenarioQuestsSql, "map processor hydrated begin should query scenario quest rows");
    BAHAMUT_REQUIRE(itemPackageCall.query == bahamut::map::kGetCharacterItemPackageSql, "map processor hydrated begin should query item package rows");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor hydrated begin should emit one event");
    BAHAMUT_REQUIRE(result.events[0].zoneId == 24002, "map processor hydrated begin should report destination zone");
    BAHAMUT_REQUIRE(session->zoneId == 24002, "map processor hydrated begin should prefer destination zone");
    BAHAMUT_REQUIRE(character.currentZoneId == 23001, "map processor hydrated begin should preserve current zone");
    BAHAMUT_REQUIRE(character.destinationZoneId == 24002, "map processor hydrated begin should preserve destination zone");
    BAHAMUT_REQUIRE(character.position.x == 10.5, "map processor hydrated begin should hydrate position x");
    BAHAMUT_REQUIRE(character.position.y == 20.25, "map processor hydrated begin should hydrate position y");
    BAHAMUT_REQUIRE(character.position.z == 30.75, "map processor hydrated begin should hydrate position z");
    BAHAMUT_REQUIRE(character.itemPackages.size() == bahamut::map::kCharacterLoadedItemPackages.size(), "map processor hydrated begin should hydrate all loaded item packages");
    BAHAMUT_REQUIRE((!character.itemPackages.empty() && character.itemPackages.front().packageId == bahamut::map::kCharacterItemPackageNormal), "map processor hydrated begin should preserve normal package id");
    BAHAMUT_REQUIRE((!character.itemPackages.empty() && character.itemPackages.front().items.size() == 1), "map processor hydrated begin should hydrate normal package items");
    BAHAMUT_REQUIRE(character.scenarioQuests.size() == 1, "map processor hydrated begin should hydrate active scenario quests");
    BAHAMUT_REQUIRE(character.scenarioQuests[0].slot == 2, "map processor hydrated begin should preserve quest slot");
    BAHAMUT_REQUIRE(character.scenarioQuests[0].questId == 90001, "map processor hydrated begin should preserve quest id");
}

TEST_CASE("Map packet processor queues runtime intents for a forwarded login", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);

    BAHAMUT_REQUIRE(login.has_value(), "map processor login packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *login });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor login stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor login stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor login stream should emit one event");

    const bahamut::map::MapPacketProcessorEvent& loginEvent = result.events[0];

    BAHAMUT_REQUIRE(result.bytesRead == bytes->size(), "map processor login should report consumed stream size");
    BAHAMUT_REQUIRE(loginEvent.sessionId == 0x100, "map processor login should preserve session id");
    BAHAMUT_REQUIRE(loginEvent.action == bahamut::map::MapSessionAction::LoginReady, "map processor login should report login-ready action");
    BAHAMUT_REQUIRE(loginEvent.languageCode == 1, "map processor login should preserve language code");
    BAHAMUT_REQUIRE(loginEvent.runtimeIntents.size() == 3, "map processor login should queue runtime intents");
    BAHAMUT_REQUIRE(loginEvent.runtimeIntents[0] == bahamut::map::MapRuntimeIntent::OnBeginLogin, "map processor login should queue onBeginLogin first");
    BAHAMUT_REQUIRE(loginEvent.runtimeIntents[1] == bahamut::map::MapRuntimeIntent::DoLoginZoneIn, "map processor login should queue login zone-in second");
    BAHAMUT_REQUIRE(loginEvent.runtimeIntents[2] == bahamut::map::MapRuntimeIntent::OnLogin, "map processor login should queue onLogin third");
    BAHAMUT_REQUIRE((session != nullptr && session->loginReady), "map processor login should mark stored session ready");
}

TEST_CASE("Map packet processor marks the session for a forwarded zone-in complete", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> zoneInComplete =
        BuildZoneInCompletePacket(0x100, 0x11223344, 0xFFFFFFFE);

    BAHAMUT_REQUIRE(zoneInComplete.has_value(), "map processor zone-in complete packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *zoneInComplete });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor zone-in complete stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor zone-in complete stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor zone-in complete stream should emit one event");

    const bahamut::map::MapPacketProcessorEvent& zoneInCompleteEvent = result.events[0];

    BAHAMUT_REQUIRE(result.bytesRead == bytes->size(), "map processor zone-in complete should report consumed stream size");
    BAHAMUT_REQUIRE(zoneInCompleteEvent.sessionId == 0x100, "map processor zone-in complete should preserve session id");
    BAHAMUT_REQUIRE(zoneInCompleteEvent.action == bahamut::map::MapSessionAction::ZoneInComplete, "map processor zone-in complete should report zone-in-complete action");
    BAHAMUT_REQUIRE(result.backendSends.empty(), "map processor zone-in complete should not send backend packets");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "map processor zone-in complete should not send client packets");
    BAHAMUT_REQUIRE((session != nullptr && session->zoneInComplete), "map processor zone-in complete should mark stored session");
    BAHAMUT_REQUIRE((session != nullptr && session->zoneInCompleteTimestamp == 0x11223344), "map processor zone-in complete should preserve timestamp");
}

TEST_CASE("Map packet processor stays silent on a repeated zone-in complete after login ready", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> login = BuildLanguageCodePacket(0x100, 1);
    std::optional<bahamut::protocol::SubPacket> firstZoneInComplete =
        BuildZoneInCompletePacket(0x100, 0x11223344, 0xFFFFFFFE);
    std::optional<bahamut::protocol::SubPacket> secondZoneInComplete =
        BuildZoneInCompletePacket(0x100, 0x55667788, 0x0000010A);

    BAHAMUT_REQUIRE((login.has_value() && firstZoneInComplete.has_value() && secondZoneInComplete.has_value()), "map processor repeated zone-in complete packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes =
        MakeStream({ *login, *firstZoneInComplete, *secondZoneInComplete });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor repeated zone-in complete stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor repeated zone-in complete stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 3, "map processor repeated zone-in complete stream should emit all events");

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::LoginReady, "map processor repeated zone-in complete setup should reach login ready");
    BAHAMUT_REQUIRE(result.events[1].action == bahamut::map::MapSessionAction::ZoneInComplete, "map processor first repeated zone-in complete should report zone-in-complete");
    BAHAMUT_REQUIRE(result.events[2].action == bahamut::map::MapSessionAction::ZoneInComplete, "map processor second repeated zone-in complete should report zone-in-complete");
    BAHAMUT_REQUIRE(result.backendSends.empty(), "map processor repeated zone-in complete should not send backend packets");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "map processor repeated zone-in complete should not send client packets");
    BAHAMUT_REQUIRE((session != nullptr && session->loginReady), "map processor repeated zone-in complete should preserve login-ready state");
    BAHAMUT_REQUIRE((session != nullptr && session->zoneInComplete), "map processor repeated zone-in complete should keep completion state");
    BAHAMUT_REQUIRE((session != nullptr && session->zoneInCompleteTimestamp == 0x55667788), "map processor repeated zone-in complete should keep latest timestamp");
}

TEST_CASE("Map packet processor marks the session for a forwarded position update", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> position =
        BuildPositionUpdatePacket(0x100, 10.0F, 20.0F, 30.0F, 1.5F, 2);

    BAHAMUT_REQUIRE(position.has_value(), "map processor position update packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *position });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor position update stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor position update stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor position update should emit one event");

    const bahamut::map::MapPacketProcessorEvent& positionEvent = result.events[0];

    BAHAMUT_REQUIRE(positionEvent.action == bahamut::map::MapSessionAction::PositionUpdated, "map processor position update should report position-updated action");
    BAHAMUT_REQUIRE(result.backendSends.empty(), "map processor position update should not send backend packets");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "map processor position update should not send client packets");
    BAHAMUT_REQUIRE((session != nullptr && session->updatesLocked), "map processor position update should leave session locked");
    BAHAMUT_REQUIRE((session != nullptr && session->moveState == 0), "map processor locked position update should not change move state");
    BAHAMUT_REQUIRE((session != nullptr && session->positionUpdateTimestamp == 0), "map processor locked position update should not change timestamp");
}

TEST_CASE("Map packet processor marks the session for forwarded target packets", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> setTarget =
        BuildSetTargetPacket(0x100, 0x200, 0x300);
    std::optional<bahamut::protocol::SubPacket> lockTarget =
        BuildLockTargetPacket(0x100, 0x400, 0x500);

    BAHAMUT_REQUIRE((setTarget.has_value() && lockTarget.has_value()), "map processor target packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *setTarget, *lockTarget });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor target stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor target stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 2, "map processor target stream should emit two events");

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::TargetSet, "map processor set target should report target-set action");
    BAHAMUT_REQUIRE(result.events[1].action == bahamut::map::MapSessionAction::TargetLocked, "map processor lock target should report target-locked action");
    BAHAMUT_REQUIRE(result.backendSends.empty(), "map processor target packets should not send backend packets");
    BAHAMUT_REQUIRE((result.clientSends.size() == 1 && HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::SetActorTargetAnimated) && result.clientSends[0].header.sourceId == 0x100 && ReadUInt64At(result.clientSends[0].payload, 0) == 0x200), "map processor set target should echo one 0x00D3 confirm; lock target none");
    BAHAMUT_REQUIRE((session != nullptr && session->currentTarget == 0x200), "map processor set target should update session target");
    BAHAMUT_REQUIRE((session != nullptr && session->attackTarget == bahamut::protocol::map::kSetTargetNoAttackTarget), "map processor set target should leave the attack target to the weapon draw");
    BAHAMUT_REQUIRE((session != nullptr && !session->isAutoAttackEnabled), "map processor set target should leave auto attack to the weapon draw");
    BAHAMUT_REQUIRE((session != nullptr && session->currentLockedTarget == 0x400), "map processor lock target should update locked target");
    BAHAMUT_REQUIRE((session != nullptr && session->lockTargetOtherVal == 0x500), "map processor lock target should preserve other value");
}

TEST_CASE("Map packet processor rejects a target packet for a missing session", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> setTarget =
        BuildSetTargetPacket(0x100, 0x200, 0x300);

    BAHAMUT_REQUIRE(setTarget.has_value(), "map processor missing-session target packet should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *setTarget });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor missing-session target stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);

    BAHAMUT_REQUIRE(!result.Succeeded(), "map processor missing-session target should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapPacketProcessorError::MissingSession, "map processor missing-session target should report missing session");
}

TEST_CASE("Map packet processor marks the session for a forwarded unknown 0xCE packet", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> unknown0xCE = BuildUnknown0xCEPacket(0x100);

    BAHAMUT_REQUIRE(unknown0xCE.has_value(), "map processor unknown 0xCE packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *unknown0xCE });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor unknown 0xCE stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor unknown 0xCE stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor unknown 0xCE should emit one event");

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::Unknown0xCEReceived, "map processor unknown 0xCE should report placeholder action");
    BAHAMUT_REQUIRE(result.backendSends.empty(), "map processor unknown 0xCE should not send backend packets");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "map processor unknown 0xCE should not send client packets");
    BAHAMUT_REQUIRE((session != nullptr && session->unknown0xCECount == 1), "map processor unknown 0xCE should count the placeholder packet");
}

TEST_CASE("Map packet processor rejects an unknown 0xCE packet for a missing session", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> unknown0xCE = BuildUnknown0xCEPacket(0x100);

    BAHAMUT_REQUIRE(unknown0xCE.has_value(), "map processor missing-session unknown 0xCE packet should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *unknown0xCE });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor missing-session unknown 0xCE stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);

    BAHAMUT_REQUIRE(!result.Succeeded(), "map processor missing-session unknown 0xCE should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapPacketProcessorError::MissingSession, "map processor missing-session unknown 0xCE should report missing session");
}

TEST_CASE("Map packet processor marks the session and sends a packet for a forwarded countdown request", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> countdown =
        BuildCountdownRequestPacket(0x100, 10, 0x1122334455667788);

    BAHAMUT_REQUIRE(countdown.has_value(), "map processor countdown packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *countdown });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor countdown stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor countdown stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor countdown should emit one event");

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::CountdownRequested, "map processor countdown should report countdown action");
    BAHAMUT_REQUIRE(result.backendSends.empty(), "map processor countdown should not send backend packets");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "map processor countdown should forward one client packet");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::StartCountdown), "map processor countdown should send start countdown");
    BAHAMUT_REQUIRE((session != nullptr && session->countdownLength == 10), "map processor countdown should store countdown length");
    BAHAMUT_REQUIRE((session != nullptr && session->countdownSyncTime == 0x1122334455667788), "map processor countdown should store sync time");
}

TEST_CASE("Map packet processor rejects a countdown request for a missing session", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> countdown =
        BuildCountdownRequestPacket(0x100, 10, 0x1122334455667788);

    BAHAMUT_REQUIRE(countdown.has_value(), "map processor missing-session countdown packet should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *countdown });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor missing-session countdown stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);

    BAHAMUT_REQUIRE(!result.Succeeded(), "map processor missing-session countdown should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapPacketProcessorError::MissingSession, "map processor missing-session countdown should report missing session");
}

TEST_CASE("Map packet processor marks the session and queues Lua intents for forwarded event packets", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x200, 0x300, 0x400, 0x500, 2, "warpInn", { 0x00, 0x00, 0x0F, 0x42, 0x3F, 0x0F });
    std::optional<bahamut::protocol::SubPacket> eventUpdate =
        BuildEventUpdatePacket(0x100, 0x200, 0x410, 0x510, 0x610, 3, { 0x01, 0x00, 0x0F, 0x42, 0x3F, 0x0F });

    BAHAMUT_REQUIRE((eventStart.has_value() && eventUpdate.has_value()), "map processor event packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *eventStart, *eventUpdate });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor event stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor event stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 2, "map processor event stream should emit two events");

    const bahamut::map::MapPacketProcessorEvent& startEvent  = result.events[0];
    const bahamut::map::MapPacketProcessorEvent& updateEvent = result.events[1];

    BAHAMUT_REQUIRE(startEvent.action == bahamut::map::MapSessionAction::EventStarted, "map processor event start should report event-started action");
    BAHAMUT_REQUIRE(startEvent.runtimeIntents.size() == 1, "map processor event start should expose one runtime intent");
    BAHAMUT_REQUIRE(startEvent.runtimeIntents[0] == bahamut::map::MapRuntimeIntent::OnEventStarted, "map processor event start should expose Lua start intent");
    BAHAMUT_REQUIRE(updateEvent.action == bahamut::map::MapSessionAction::EventUpdated, "map processor event update should report event-updated action");
    BAHAMUT_REQUIRE(updateEvent.runtimeIntents.size() == 1, "map processor event update should expose one runtime intent");
    BAHAMUT_REQUIRE(updateEvent.runtimeIntents[0] == bahamut::map::MapRuntimeIntent::OnEventUpdate, "map processor event update should expose Lua update intent");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "map processor event packets should not send client packets yet");
    BAHAMUT_REQUIRE((session != nullptr && session->currentEventName == "warpInn"), "map processor event start should store event name");
    BAHAMUT_REQUIRE((session != nullptr && session->currentEventOwner == 0x300), "map processor event start should store owner actor");
    BAHAMUT_REQUIRE((session != nullptr && session->lastEventUpdateServerCodes == 0x410), "map processor event update should store server codes");
}

TEST_CASE("Map packet processor ignores a forwarded empty event start diagnostic chunk", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0, 3, 0x30400000, 0, 0x7F, "", { 0x23, 0x31, 0x30, 0x30, 0x20, 0x2A, 0x2A });

    BAHAMUT_REQUIRE(eventStart.has_value(), "map processor empty diagnostic event packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *eventStart });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor empty diagnostic event stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor empty diagnostic event stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor empty diagnostic event stream should emit one event");

    const bahamut::map::MapPacketProcessorEvent& event = result.events[0];

    BAHAMUT_REQUIRE(event.action == bahamut::map::MapSessionAction::EventStartIgnored, "map processor empty diagnostic event should report ignored action");
    BAHAMUT_REQUIRE(event.runtimeIntents.empty(), "map processor empty diagnostic event should not expose runtime intents");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "map processor empty diagnostic event should not send client packets");
    BAHAMUT_REQUIRE((session != nullptr && session->currentEventOwner == 0), "map processor empty diagnostic event should not store current event owner");
    BAHAMUT_REQUIRE((session != nullptr && session->currentEventName.empty()), "map processor empty diagnostic event should not store current event name");
}

TEST_CASE("Map packet processor rejects an event packet for a missing session", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> eventStart =
        BuildEventStartPacket(0x100, 0x200, 0x300, 0x400, 0x500, 2, "warpInn", { 0x0F });

    BAHAMUT_REQUIRE(eventStart.has_value(), "map processor missing-session event packet should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *eventStart });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor missing-session event stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);

    BAHAMUT_REQUIRE(!result.Succeeded(), "map processor missing-session event should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapPacketProcessorError::MissingSession, "map processor missing-session event should report missing session");
}

TEST_CASE("Map packet processor sends a client packet for a forwarded actor work update", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildActorWorkUpdatePacket(0x100, 0x100, "charaWork/exp");

    BAHAMUT_REQUIRE(request.has_value(), "map processor parameter data packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor parameter data stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor parameter data stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor parameter data should emit one event");

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::ActorWorkUpdated, "map processor parameter data should report action");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "map processor parameter data should send one client packet");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::SetActorProperty), "map processor parameter data should send SetActorProperty");
    BAHAMUT_REQUIRE((session != nullptr && session->lastActorWorkUpdateName == "charaWork/exp"), "map processor parameter data should store parameter name");
}

TEST_CASE("Map packet processor keeps only the contract for a forwarded requested data request", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildActorWorkUpdatePacket(0x100, 0x100, "requestedData");

    BAHAMUT_REQUIRE(request.has_value(), "map processor requested-data packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor requested-data stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor requested-data stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor requested-data should emit one event");

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::ActorWorkUpdated, "map processor requested-data should report action");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "map processor requested-data should not fabricate user data");
    BAHAMUT_REQUIRE((session != nullptr && session->lastActorWorkUpdateName == "requestedData"), "map processor requested-data should store parameter name");
}

TEST_CASE("Map packet processor rejects a parameter data request for a missing session", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> request =
        BuildActorWorkUpdatePacket(0x100, 0x100, "charaWork/exp");

    BAHAMUT_REQUIRE(request.has_value(), "map processor missing-session parameter data packet should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor missing-session parameter data stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);

    BAHAMUT_REQUIRE(!result.Succeeded(), "map processor missing-session parameter data should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapPacketProcessorError::MissingSession, "map processor missing-session parameter data should report missing session");
}

TEST_CASE("Map packet processor queues an init intent for a forwarded group work update", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> groupCreated =
        BuildGroupWorkUpdatePacket(0x100, 0x1122334455667788, "contentGroupWork");

    BAHAMUT_REQUIRE(groupCreated.has_value(), "map processor group created packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *groupCreated });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor group created stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor group created stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor group created should emit one event");

    const bahamut::map::MapPacketProcessorEvent& groupEvent = result.events[0];

    BAHAMUT_REQUIRE(groupEvent.action == bahamut::map::MapSessionAction::GroupWorkUpdate, "map processor group created should report action");
    BAHAMUT_REQUIRE(groupEvent.runtimeIntents.size() == 1, "map processor group created should expose one runtime intent");
    BAHAMUT_REQUIRE(groupEvent.runtimeIntents[0] == bahamut::map::MapRuntimeIntent::SendGroupInit, "map processor group created should expose group init intent");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "map processor group created should not send client packets yet");
    BAHAMUT_REQUIRE((session != nullptr && session->lastCreatedGroupId == 0x1122334455667788), "map processor group created should store group id");
    BAHAMUT_REQUIRE((session != nullptr && session->lastCreatedGroupWorkString == "contentGroupWork"), "map processor group created should store work string");
}

TEST_CASE("Map packet processor rejects a group work update for a missing session", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    std::optional<bahamut::protocol::SubPacket> groupCreated =
        BuildGroupWorkUpdatePacket(0x100, 0x200, "contentGroupWork");

    BAHAMUT_REQUIRE(groupCreated.has_value(), "map processor missing-session group created packet should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *groupCreated });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor missing-session group created stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);

    BAHAMUT_REQUIRE(!result.Succeeded(), "map processor missing-session group created should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapPacketProcessorError::MissingSession, "map processor missing-session group created should report missing session");
}

TEST_CASE("Map packet processor stores the current party on a backend party sync", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer    registry;
    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(
        bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::CharacterCore secondCharacter = MakeCharacter();
    secondCharacter.id                          = 0x200;
    characterFixtures.push_back(
        bahamut::test::TestChar::Create(std::move(secondCharacter)));
    bahamut::map::ZoneRegistry       zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin       firstBegin{ 0x100, true };
    bahamut::ipc::SessionBegin       secondBegin{ 0x200, true };
    const std::vector<std::uint32_t> initialMembers = { 0x100, 0x200, 0x300 };
    bahamut::ipc::PartySync          initialSync{ 0x100, 0xABCDEF0011223344ULL, 0x200, initialMembers };

    bahamut::map::MapSessionPlan firstBeginPlan =
        registry.ApplySessionBegin(firstBegin, zoneRegistry);
    bahamut::map::MapSessionPlan secondBeginPlan =
        registry.ApplySessionBegin(secondBegin, zoneRegistry);
    BAHAMUT_REQUIRE((firstBeginPlan.Succeeded() && secondBeginPlan.Succeeded()), "map processor party sync setup should succeed");

    bahamut::map::MapSessionPlan    syncPlan      = registry.ApplyPartySync(initialSync);
    const bahamut::map::MapSession* firstSession  = registry.GetSession(0x100);
    const bahamut::map::MapSession* secondSession = registry.GetSession(0x200);

    BAHAMUT_REQUIRE(syncPlan.Succeeded(), "map processor party sync should process");

    BAHAMUT_REQUIRE(syncPlan.action == bahamut::map::MapSessionAction::PartySynced, "map processor party sync should report party synced action");
    BAHAMUT_REQUIRE((firstSession != nullptr && firstSession->currentParty.has_value() && firstSession->currentParty->groupId == 0xABCDEF0011223344ULL), "map processor party sync should store party on first local member");
    BAHAMUT_REQUIRE((firstSession != nullptr && firstSession->currentParty->ownerActorId == 0x200), "map processor party sync should store party owner");
    BAHAMUT_REQUIRE((firstSession != nullptr && firstSession->currentParty->memberActorIds == initialMembers), "map processor party sync should preserve full member list");
    BAHAMUT_REQUIRE((secondSession != nullptr && secondSession->currentParty.has_value()), "map processor party sync should store party on second local member");

    const std::vector<std::uint32_t> updatedMembers = { 0x200 };
    bahamut::ipc::PartySync          updatedSync{ 0x200, 0xABCDEF0011223344ULL, 0x200, updatedMembers };

    bahamut::map::MapSessionPlan updatedPlan = registry.ApplyPartySync(updatedSync);
    firstSession                             = registry.GetSession(0x100);
    secondSession                            = registry.GetSession(0x200);

    BAHAMUT_REQUIRE(updatedPlan.Succeeded(), "map processor party update should process");
    BAHAMUT_REQUIRE((firstSession != nullptr && !firstSession->currentParty.has_value()), "map processor party update should clear removed local member");
    BAHAMUT_REQUIRE((secondSession != nullptr && secondSession->currentParty.has_value() && secondSession->currentParty->memberActorIds == updatedMembers), "map processor party update should keep remaining local member");
}

TEST_CASE("Map packet processor replies with progress to a forwarded achievement rate request", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildAchievementRateRequestPacket(0x100, 0x3F2);

    BAHAMUT_REQUIRE(request.has_value(), "map processor achievement rate packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor achievement rate stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(
            *bytes,
            registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor achievement rate stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor achievement rate should emit one event");

    const bahamut::map::MapPacketProcessorEvent& event = result.events[0];

    BAHAMUT_REQUIRE(event.action == bahamut::map::MapSessionAction::AchievementRateRequested, "map processor achievement rate should report action");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "map processor achievement rate should send one response");
    BAHAMUT_REQUIRE((session != nullptr && session->lastAchievementRateId == 0x3F2), "map processor achievement rate should store achievement id");
}

TEST_CASE("Map packet processor rejects an achievement rate request for a missing session", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    std::optional<bahamut::protocol::SubPacket> request =
        BuildAchievementRateRequestPacket(0x100, 0x3F2);

    BAHAMUT_REQUIRE(request.has_value(), "map processor missing-session achievement rate packet should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor missing-session achievement rate stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(
            *bytes,
            registry);

    BAHAMUT_REQUIRE(!result.Succeeded(), "map processor missing-session achievement rate should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapPacketProcessorError::MissingSession, "map processor missing-session achievement rate should report missing session");
}

void CheckForwardedRecruitmentQuery(const std::optional<bahamut::protocol::SubPacket>& request,
                                    bahamut::map::MapSessionAction                     action)
{
    bahamut::map::MapSessionContainer registry;
    auto                              fixture = bahamut::test::TestChar::Create(MakeCharacter());
    auto                              zones   = MakeZoneRegistry();
    REQUIRE(request);
    REQUIRE(registry.ApplySessionBegin({ 0x100, true }, zones).Succeeded());
    const auto stream = MakeStream({ *request });
    REQUIRE(stream);
    const auto result = bahamut::map::ProcessMapBackendSubPacketStream(*stream, registry);
    BAHAMUT_REQUIRE((result.Succeeded() && result.events.size() == 1 && result.events[0].action == action && result.clientSends.empty() && result.backendSends.size() == 1), "map processor should relay recruitment queries to world");
    BAHAMUT_REQUIRE(std::holds_alternative<bahamut::ipc::ClientPacketRelay>(result.backendSends[0]), "world query should use the client relay");
    const auto& relay = std::get<bahamut::ipc::ClientPacketRelay>(result.backendSends[0]);
    BAHAMUT_REQUIRE((relay.sessionId == 0x100 && relay.stream == *stream), "map processor should preserve the complete recruitment query");
}

TEST_CASE("Map packet processor relays a forwarded start recruiting request to World", "[map][map-packet-processor]")
{
    CheckForwardedRecruitmentQuery(BuildStartRecruitingRequestPacket(0x100, 2, 1, 9, "Looking for party"), bahamut::map::MapSessionAction::StartRecruitingRequested);
}

TEST_CASE("Map packet processor relays forwarded recruitment state packets to World", "[map][map-packet-processor]")
{
    CheckForwardedRecruitmentQuery(BuildEmptyRecruitmentRequestPacket(0x100, bahamut::protocol::MapClientOpcode::EndRecruitingRequest), bahamut::map::MapSessionAction::EndRecruitingRequested);
    CheckForwardedRecruitmentQuery(BuildEmptyRecruitmentRequestPacket(0x100, bahamut::protocol::MapClientOpcode::RecruiterStateRequest), bahamut::map::MapSessionAction::RecruiterStateRequested);
}

TEST_CASE("Map packet processor relays a forwarded recruiting accepted packet to World", "[map][map-packet-processor]")
{
    CheckForwardedRecruitmentQuery(BuildEmptyRecruitmentRequestPacket(0x100, bahamut::protocol::MapClientOpcode::RecruitingAccepted), bahamut::map::MapSessionAction::RecruitingAcceptedReceived);
}

TEST_CASE("Map packet processor relays a forwarded recruitment details request to World", "[map][map-packet-processor]")
{
    CheckForwardedRecruitmentQuery(BuildRecruitmentDetailsRequestPacket(0x100, 0x1122334455667788), bahamut::map::MapSessionAction::RecruitmentDetailsRequested);
}

TEST_CASE("Map packet processor rejects a recruitment request for a missing session", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    std::optional<bahamut::protocol::SubPacket> request =
        BuildStartRecruitingRequestPacket(0x100, 2, 1, 9, "Looking for party");

    BAHAMUT_REQUIRE(request.has_value(), "map processor missing-session start recruiting packet should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor missing-session start recruiting stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);

    BAHAMUT_REQUIRE(!result.Succeeded(), "map processor missing-session start recruiting should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapPacketProcessorError::MissingSession, "map processor missing-session start recruiting should report missing session");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "map processor missing-session start recruiting should not send packets");
}

TEST_CASE("Map packet processor rejects a recruitment details request for a missing session", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    std::optional<bahamut::protocol::SubPacket> details =
        BuildRecruitmentDetailsRequestPacket(0x100, 0x200);

    BAHAMUT_REQUIRE(details.has_value(), "map processor missing-session recruitment details packet should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *details });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor missing-session recruitment details stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);

    BAHAMUT_REQUIRE(!result.Succeeded(), "map processor missing-session recruitment details should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapPacketProcessorError::MissingSession, "map processor missing-session recruitment details should report missing session");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "map processor missing-session recruitment details should not send packets");
}

bahamut::test::TestChar MakeSocialTarget(const bahamut::test::TestChar& owner, std::string name)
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

TEST_CASE("Map packet processor sends responses for forwarded blacklist packets", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    auto                                        socialTarget     = MakeSocialTarget(characterFixture, "First Target");
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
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

    BAHAMUT_REQUIRE((add.has_value() && request.has_value() && remove.has_value()), "map processor blacklist packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes =
        MakeStream({ *add, *request, *remove });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor blacklist stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor blacklist stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 3, "map processor blacklist should emit three events");
    BAHAMUT_REQUIRE(result.clientSends.size() == 3, "map processor blacklist should send three packets");

    const std::size_t countOffset = bahamut::protocol::map::kSendBlacklistCountOffset;
    const std::size_t namesOffset = bahamut::protocol::map::kSendBlacklistNamesOffset;

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::AddBlacklistRequested, "map processor add blacklist should report action");
    BAHAMUT_REQUIRE(result.events[1].action == bahamut::map::MapSessionAction::BlacklistRequested, "map processor blacklist request should report action");
    BAHAMUT_REQUIRE(result.events[2].action == bahamut::map::MapSessionAction::RemoveBlacklistRequested, "map processor remove blacklist should report action");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::BlacklistAdded), "map processor add blacklist should send BlacklistAdded");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[1], bahamut::protocol::MapServerOpcode::SendBlacklist), "map processor blacklist request should send SendBlacklist");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[2], bahamut::protocol::MapServerOpcode::BlacklistRemoved), "map processor remove blacklist should send BlacklistRemoved");
    BAHAMUT_REQUIRE(result.clientSends[1].payload[countOffset] == 1, "map processor blacklist request should include entry count");
    BAHAMUT_REQUIRE(result.clientSends[1].payload[namesOffset] == 'F', "map processor blacklist request should include stored name");
    BAHAMUT_REQUIRE((session != nullptr && session->blacklistNames.empty()), "map processor remove blacklist should clear session entry");
    BAHAMUT_REQUIRE((session != nullptr && session->lastBlacklistName == "First Target"), "map processor blacklist should store last name");
}

TEST_CASE("Map packet processor rejects a blacklist request for a missing session", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    std::optional<bahamut::protocol::SubPacket> add =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::AddBlacklist,
            "First Target");

    BAHAMUT_REQUIRE(add.has_value(), "map processor missing-session blacklist packet should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *add });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor missing-session blacklist stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);

    BAHAMUT_REQUIRE(!result.Succeeded(), "map processor missing-session blacklist should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapPacketProcessorError::MissingSession, "map processor missing-session blacklist should report missing session");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "map processor missing-session blacklist should not send packets");
}

TEST_CASE("Map packet processor sends responses for forwarded friendlist packets", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    auto                                        socialTarget     = MakeSocialTarget(characterFixture, "First");
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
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

    BAHAMUT_REQUIRE((add.has_value() && request.has_value() && remove.has_value()), "map processor friendlist packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes =
        MakeStream({ *add });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor friendlist stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const auto presence = std::get<bahamut::ipc::SocialPresenceRequest>(result.backendSends.at(0));
    const auto savedId  = registry.GetSession(0x100)->friendlistEntries.at(0).id;
    const auto response = registry.ApplySocialPresenceResult({ 0x100,
                                                               presence.sessionGeneration,
                                                               presence.requestId,
                                                               { 0 } });
    result.clientSends.insert(result.clientSends.end(), response.clientSends.begin(), response.clientSends.end());
    const auto tailBytes = MakeStream({ *request, *remove });
    BAHAMUT_REQUIRE(tailBytes.has_value(), "remaining social packets should build");
    const auto tail = bahamut::map::ProcessMapBackendSubPacketStream(*tailBytes, registry);
    result.events.insert(result.events.end(), tail.events.begin(), tail.events.end());
    result.clientSends.insert(result.clientSends.end(), tail.clientSends.begin(), tail.clientSends.end());
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor friendlist stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 3, "map processor friendlist should emit three events");
    BAHAMUT_REQUIRE(result.clientSends.size() == 4, "map processor friendlist should send four packets");

    const std::size_t countOffset   = bahamut::protocol::map::kSendFriendlistCountOffset;
    const std::size_t entriesOffset = bahamut::protocol::map::kSendFriendlistEntriesOffset;
    const std::size_t firstIdOffset = entriesOffset + bahamut::protocol::map::kSocialNameSize;

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::AddFriendlistRequested, "map processor add friendlist should report action");
    BAHAMUT_REQUIRE(result.events[1].action == bahamut::map::MapSessionAction::FriendlistRequested, "map processor friendlist request should report action");
    BAHAMUT_REQUIRE(result.events[2].action == bahamut::map::MapSessionAction::RemoveFriendlistRequested, "map processor remove friendlist should report action");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::FriendlistAdded), "map processor add friendlist should send FriendlistAdded");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[1], bahamut::protocol::MapServerOpcode::FriendStatus), "map processor add friendlist should follow with FriendStatus");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[2], bahamut::protocol::MapServerOpcode::SendFriendlist), "map processor friendlist request should send SendFriendlist");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[3], bahamut::protocol::MapServerOpcode::FriendlistRemoved), "map processor remove friendlist should send FriendlistRemoved");
    BAHAMUT_REQUIRE(result.clientSends[2].payload[countOffset] == 1, "map processor friendlist request should include entry count");
    BAHAMUT_REQUIRE(result.clientSends[2].payload[entriesOffset] == 'F', "map processor friendlist request should include stored name");
    BAHAMUT_REQUIRE((ReadUInt64At(result.clientSends[2].payload, firstIdOffset) == savedId && savedId != socialTarget.CharacterId()), "map processor friendlist request should include stored id");
    BAHAMUT_REQUIRE((session != nullptr && session->friendlistEntries.empty()), "map processor remove friendlist should clear session entry");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFriendlistName == "First"), "map processor friendlist should store last name");
}

TEST_CASE("Map packet processor uses placeholders for forwarded social list requests", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> blacklistRequest =
        BuildBlacklistRequestPacket(0x100);
    std::optional<bahamut::protocol::SubPacket> friendlistRequest =
        BuildFriendlistRequestPacket(0x100);

    BAHAMUT_REQUIRE((blacklistRequest.has_value() && friendlistRequest.has_value()), "map processor empty social list packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes =
        MakeStream({ *blacklistRequest, *friendlistRequest });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor empty social list stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor empty social list stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 2, "map processor empty social list should emit two events");
    BAHAMUT_REQUIRE(result.clientSends.size() == 2, "map processor empty social list should send two packets");

    const std::size_t blacklistCountOffset    = bahamut::protocol::map::kSendBlacklistCountOffset;
    const std::size_t blacklistNamesOffset    = bahamut::protocol::map::kSendBlacklistNamesOffset;
    const std::size_t friendlistCountOffset   = bahamut::protocol::map::kSendFriendlistCountOffset;
    const std::size_t friendlistEntriesOffset = bahamut::protocol::map::kSendFriendlistEntriesOffset;
    const std::size_t friendlistIdOffset =
        friendlistEntriesOffset + bahamut::protocol::map::kSocialNameSize;

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::BlacklistRequested, "map processor empty social list should report blacklist action");
    BAHAMUT_REQUIRE(result.events[1].action == bahamut::map::MapSessionAction::FriendlistRequested, "map processor empty social list should report friendlist action");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::SendBlacklist), "map processor empty social list should send SendBlacklist");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[1], bahamut::protocol::MapServerOpcode::SendFriendlist), "map processor empty social list should send SendFriendlist");
    BAHAMUT_REQUIRE(result.clientSends[0].payload[blacklistCountOffset] == 0, "map processor empty blacklist should include zero count");
    BAHAMUT_REQUIRE((result.clientSends[0].payload[blacklistNamesOffset] == 0 && result.clientSends[0].payload[blacklistNamesOffset + 3] == 0), "map processor empty blacklist should include zero-filled unused names");
    BAHAMUT_REQUIRE(result.clientSends[1].payload[friendlistCountOffset] == 0, "map processor empty friendlist should include zero count");
    BAHAMUT_REQUIRE((result.clientSends[1].payload[friendlistEntriesOffset] == 0 && result.clientSends[1].payload[friendlistEntriesOffset + 4] == 0), "map processor empty friendlist should include zero-filled unused entries");
    BAHAMUT_REQUIRE(ReadUInt64At(result.clientSends[1].payload, friendlistIdOffset) == 0, "map processor empty friendlist should include zero-filled unused id");
    BAHAMUT_REQUIRE((session != nullptr && session->blacklistNames.empty()), "map processor empty blacklist placeholder should not mutate session list");
    BAHAMUT_REQUIRE((session != nullptr && session->friendlistEntries.empty()), "map processor empty friendlist placeholder should not mutate session list");
}

TEST_CASE("Map packet processor post-zone smoke boundary matches the no-response rules", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> zoneInComplete =
        BuildZoneInCompletePacket(0x100, 0x6A0565BB, 0x0000010A);
    std::optional<bahamut::protocol::SubPacket> blacklistRequest =
        BuildBlacklistRequestPacket(0x100);
    std::optional<bahamut::protocol::SubPacket> ping1 =
        BuildPingPacket(0x100, 0x03AF955A);
    std::optional<bahamut::protocol::SubPacket> friendlistRequest =
        BuildFriendlistRequestPacket(0x100);
    std::optional<bahamut::protocol::SubPacket> startTicket =
        BuildStartGMTicketRequestPacket(0x100);
    std::optional<bahamut::protocol::SubPacket> ping2 =
        BuildPingPacket(0x100, 0x03AF992F);
    std::optional<bahamut::protocol::SubPacket> eventStart1 =
        BuildEventStartPacket(0x100, 0, 3, 0x30400000, 0, 0x7F, "", { 0x23, 0x31, 0x30, 0x30, 0x20 });
    std::optional<bahamut::protocol::SubPacket> eventStart2 =
        BuildEventStartPacket(0x100, 1, 3, 0x30400000, 0, 0x7F, "", { 0x70, 0x6C, 0x61, 0x79, 0x65, 0x72 });
    std::optional<bahamut::protocol::SubPacket> eventStart3 =
        BuildEventStartPacket(0x100, 2, 3, 0x30400000, 0, 0x7F, "", { 0x47, 0x72, 0x6F, 0x75, 0x70 });
    std::optional<bahamut::protocol::SubPacket> groupCreated =
        BuildGroupWorkUpdatePacket(0x100, 1, "/_init");
    std::optional<bahamut::protocol::SubPacket> ping3 =
        BuildPingPacket(0x100, 0x03AFBC59);
    std::optional<bahamut::protocol::SubPacket> lockTarget =
        BuildLockTargetPacket(0x100, 0xC0000000, 0xFFFFFFFF);
    std::optional<bahamut::protocol::SubPacket> ping4 =
        BuildPingPacket(0x100, 0x03AFC43E);

    BAHAMUT_REQUIRE((zoneInComplete.has_value() && blacklistRequest.has_value() && ping1.has_value() && friendlistRequest.has_value() && startTicket.has_value() && ping2.has_value() && eventStart1.has_value() && eventStart2.has_value() && eventStart3.has_value() && groupCreated.has_value() && ping3.has_value() && lockTarget.has_value() && ping4.has_value()), "map processor post-zone smoke boundary packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes =
        MakeStream({ *zoneInComplete,
                     *blacklistRequest,
                     *ping1,
                     *friendlistRequest,
                     *startTicket,
                     *ping2,
                     *eventStart1,
                     *eventStart2,
                     *eventStart3,
                     *groupCreated,
                     *ping3,
                     *lockTarget,
                     *ping4 });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor post-zone smoke boundary stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor post-zone smoke boundary should process");
    BAHAMUT_REQUIRE(result.events.size() == 13, "map processor post-zone smoke boundary should emit all events");
    BAHAMUT_REQUIRE(result.clientSends.size() == 7, "map processor post-zone smoke boundary should only send social, support, and pong packets");

    const std::size_t blacklistCountOffset    = bahamut::protocol::map::kSendBlacklistCountOffset;
    const std::size_t blacklistNamesOffset    = bahamut::protocol::map::kSendBlacklistNamesOffset;
    const std::size_t friendlistCountOffset   = bahamut::protocol::map::kSendFriendlistCountOffset;
    const std::size_t friendlistEntriesOffset = bahamut::protocol::map::kSendFriendlistEntriesOffset;
    const std::size_t friendlistIdOffset =
        friendlistEntriesOffset;

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::ZoneInComplete, "post-zone smoke should keep zone-in-complete silent");
    BAHAMUT_REQUIRE(result.events[1].action == bahamut::map::MapSessionAction::BlacklistRequested, "post-zone smoke should request blacklist");
    BAHAMUT_REQUIRE(result.events[3].action == bahamut::map::MapSessionAction::FriendlistRequested, "post-zone smoke should request friendlist");
    BAHAMUT_REQUIRE(result.events[4].action == bahamut::map::MapSessionAction::StartGMTicketRequested, "post-zone smoke should request start GM ticket");
    BAHAMUT_REQUIRE((result.events[6].action == bahamut::map::MapSessionAction::EventStartIgnored && result.events[7].action == bahamut::map::MapSessionAction::EventStartIgnored && result.events[8].action == bahamut::map::MapSessionAction::EventStartIgnored), "post-zone smoke should ignore empty diagnostic events");
    BAHAMUT_REQUIRE(result.events[9].action == bahamut::map::MapSessionAction::GroupWorkUpdate, "post-zone smoke should keep forwarded group-created event");
    BAHAMUT_REQUIRE(result.events[11].action == bahamut::map::MapSessionAction::TargetLocked, "post-zone smoke should keep target lock silent");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::SendBlacklist), "post-zone smoke should send saved empty blacklist first");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[0].payload, blacklistCountOffset) == 0, "post-zone smoke blacklist should preserve saved empty count");
    BAHAMUT_REQUIRE(result.clientSends[0].payload[blacklistNamesOffset] == 0, "post-zone smoke blacklist should preserve empty names");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[1], bahamut::protocol::MapServerOpcode::Pong), "post-zone smoke should send first pong");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[1].payload, 0) == 0x03AF955A, "post-zone smoke first pong should echo ping");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[2], bahamut::protocol::MapServerOpcode::SendFriendlist), "post-zone smoke should send saved empty friendlist");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[2].payload, friendlistCountOffset) == 0, "post-zone smoke friendlist should preserve saved empty count");
    BAHAMUT_REQUIRE(result.clientSends[2].payload[friendlistEntriesOffset] == 0, "post-zone smoke friendlist should preserve empty entries");
    BAHAMUT_REQUIRE(ReadUInt64At(result.clientSends[2].payload, friendlistIdOffset) == 0, "post-zone smoke friendlist should preserve empty opaque identity");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[3], bahamut::protocol::MapServerOpcode::StartGMTicket), "post-zone smoke should send start GM ticket response");
    BAHAMUT_REQUIRE(result.clientSends[3].payload[0] == 0, "post-zone smoke start GM ticket should keep false flag");
    BAHAMUT_REQUIRE((HasOpcode(result.clientSends[4], bahamut::protocol::MapServerOpcode::Pong) && HasOpcode(result.clientSends[5], bahamut::protocol::MapServerOpcode::Pong) && HasOpcode(result.clientSends[6], bahamut::protocol::MapServerOpcode::Pong)), "post-zone smoke should send remaining pongs only");
    BAHAMUT_REQUIRE(ReadUInt32At(result.clientSends[6].payload, 0) == 0x03AFC43E, "post-zone smoke final pong should echo final ping");
    BAHAMUT_REQUIRE((session != nullptr && session->lastClientPingTime == 0x03AFC43E), "post-zone smoke should store final ping time");
    BAHAMUT_REQUIRE((session != nullptr && session->lastCreatedGroupWorkString == "/_init"), "post-zone smoke should store forwarded group work");
    BAHAMUT_REQUIRE((session != nullptr && session->currentLockedTarget == 0xC0000000), "post-zone smoke should store target-lock sentinel");
    BAHAMUT_REQUIRE((session != nullptr && session->lockTargetOtherVal == 0xFFFFFFFF), "post-zone smoke should store target-lock camera value");
}

TEST_CASE("Map packet processor rejects a friendlist request for a missing session", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    std::optional<bahamut::protocol::SubPacket> add =
        BuildAddRemoveSocialPacket(
            0x100,
            bahamut::protocol::MapClientOpcode::AddFriendlist,
            "First");

    BAHAMUT_REQUIRE(add.has_value(), "map processor missing-session friendlist packet should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *add });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor missing-session friendlist stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);

    BAHAMUT_REQUIRE(!result.Succeeded(), "map processor missing-session friendlist should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapPacketProcessorError::MissingSession, "map processor missing-session friendlist should report missing session");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "map processor missing-session friendlist should not send packets");
}

TEST_CASE("Map packet processor sends an empty response for a forwarded friend status request", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildFriendStatusRequestPacket(0x100);

    BAHAMUT_REQUIRE(request.has_value(), "map processor friend status packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor friend status stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor friend status stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor friend status should emit one event");
    BAHAMUT_REQUIRE((result.clientSends.empty() && result.backendSends.size() == 1), "map processor friend status should await World presence");

    const auto* presence = std::get_if<bahamut::ipc::SocialPresenceRequest>(&result.backendSends[0]);
    BAHAMUT_REQUIRE((presence != nullptr && presence->targetCharacterIds.empty()), "empty saved list should request correlated empty presence");
    const auto reply = registry.ApplySocialPresenceResult({ presence->sessionId, presence->sessionGeneration, presence->requestId, {} });
    BAHAMUT_REQUIRE((reply.Succeeded() && reply.clientSends.size() == 1), "matching World presence should produce one response");

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::FriendStatusRequested, "map processor friend status should report action");
    BAHAMUT_REQUIRE(HasOpcode(reply.clientSends[0], bahamut::protocol::MapServerOpcode::FriendStatus), "map processor friend status should send FriendStatus");
    BAHAMUT_REQUIRE(reply.clientSends[0].payload[bahamut::protocol::map::kFriendStatusCountOffset] == 0, "map processor friend status should preserve empty response");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFriendStatusResponseCount == 0), "map processor friend status should store empty response count");
}

TEST_CASE("Map packet processor rejects a friend status request for a missing session", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    std::optional<bahamut::protocol::SubPacket> request =
        BuildFriendStatusRequestPacket(0x100);

    BAHAMUT_REQUIRE(request.has_value(), "map processor missing-session friend status packet should build");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor missing-session friend status stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);

    BAHAMUT_REQUIRE(!result.Succeeded(), "map processor missing-session friend status should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapPacketProcessorError::MissingSession, "map processor missing-session friend status should report missing session");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "map processor missing-session friend status should not send packets");
}

TEST_CASE("Map packet processor relays a forwarded recruitment search request to World", "[map][map-packet-processor]")
{
    CheckForwardedRecruitmentQuery(BuildRecruitmentSearchRequestPacket(0x100, 2, 1, 22, 17, 0xAA, 0xBB, "healer"), bahamut::map::MapSessionAction::RecruitmentSearchRequested);
}

TEST_CASE("Map packet processor sends a response for a forwarded FAQ list request", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildFaqListRequestPacket(0x100, 2, 0xAABBCCDD);

    BAHAMUT_REQUIRE(request.has_value(), "map processor FAQ list packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor FAQ list stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(
            *bytes,
            registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor FAQ list should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor FAQ list should emit one event");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "map processor FAQ list should send one client packet");

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::FaqListRequested, "map processor FAQ list should report action");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::FaqListResponse), "map processor FAQ list should send FAQ list response");
    BAHAMUT_REQUIRE(result.clientSends[0].payload[0] == 'T', "map processor FAQ list should include first placeholder");
    BAHAMUT_REQUIRE(result.clientSends[0].payload[bahamut::protocol::map::kFaqListResponseTitleSize] == 'C', "map processor FAQ list should include second placeholder");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFaqListLanguageCode == 2), "map processor FAQ list should store language code");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFaqListUnknown == 0xAABBCCDD), "map processor FAQ list should store unknown field");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFaqListResponseCount == 2), "map processor FAQ list should record response count");
}

TEST_CASE("Map packet processor sends a response for a forwarded FAQ body request", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildFaqBodyRequestPacket(0x100, 4, 2);

    BAHAMUT_REQUIRE(request.has_value(), "map processor FAQ body packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor FAQ body stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(
            *bytes,
            registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor FAQ body should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor FAQ body should emit one event");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "map processor FAQ body should send one client packet");

    const std::size_t textOffset = bahamut::protocol::map::kFaqBodyResponseTextOffset;

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::FaqBodyRequested, "map processor FAQ body should report action");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::FaqBodyResponse), "map processor FAQ body should send FAQ body response");
    BAHAMUT_REQUIRE(result.clientSends[0].payload[textOffset] == 'H', "map processor FAQ body should include placeholder body");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFaqBodyIndex == 4), "map processor FAQ body should store FAQ index");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFaqBodyLanguageCode == 2), "map processor FAQ body should store language code");
    BAHAMUT_REQUIRE((session != nullptr && session->lastFaqBodyResponseLength == 42), "map processor FAQ body should record response length");
}

TEST_CASE("Map packet processor sends a response for a forwarded GM ticket issues request", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildGMTicketIssuesRequestPacket(0x100, 2);

    BAHAMUT_REQUIRE(request.has_value(), "map processor GM ticket issues packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor GM ticket issues stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(
            *bytes,
            registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor GM ticket issues should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor GM ticket issues should emit one event");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "map processor GM ticket issues should send one client packet");

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::GMTicketIssuesRequested, "map processor GM ticket issues should report action");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::IssueListResponse), "map processor GM ticket issues should send issue list response");
    BAHAMUT_REQUIRE(result.clientSends[0].payload[0] == 'T', "map processor GM ticket issues should include first placeholder");
    BAHAMUT_REQUIRE(result.clientSends[0].payload[bahamut::protocol::map::kIssueListResponseIssueSize] == 'T', "map processor GM ticket issues should include second placeholder");
    BAHAMUT_REQUIRE((session != nullptr && session->lastGmTicketIssuesLanguageCode == 2), "map processor GM ticket issues should store language code");
    BAHAMUT_REQUIRE((session != nullptr && session->lastIssueListResponseCount == 5), "map processor GM ticket issues should record response count");
}

TEST_CASE("Map packet processor sends a response for a forwarded start GM ticket request", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildStartGMTicketRequestPacket(0x100, { 0xAA });

    BAHAMUT_REQUIRE(request.has_value(), "map processor start GM ticket packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor start GM ticket stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(
            *bytes,
            registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor start GM ticket should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor start GM ticket should emit one event");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "map processor start GM ticket should send one client packet");

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::StartGMTicketRequested, "map processor start GM ticket should report action");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::StartGMTicket), "map processor start GM ticket should send StartGMTicket");
    BAHAMUT_REQUIRE(result.clientSends[0].payload[0] == 0, "map processor start GM ticket should include false flag");
    BAHAMUT_REQUIRE((session != nullptr && !session->lastStartGmTicketFlag), "map processor start GM ticket should store false response flag");
    BAHAMUT_REQUIRE((session != nullptr && session->startGmTicketRequestCount == 1), "map processor start GM ticket should count requests");
}

TEST_CASE("Map packet processor sends a response for a forwarded GM ticket request", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildGMTicketRequestPacket(0x100, { 0xAA });

    BAHAMUT_REQUIRE(request.has_value(), "map processor GM ticket packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor GM ticket stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(
            *bytes,
            registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor GM ticket should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor GM ticket should emit one event");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "map processor GM ticket should send one client packet");

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::GMTicketRequested, "map processor GM ticket should report action");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::GMTicket), "map processor GM ticket should send GMTicket");
    BAHAMUT_REQUIRE(result.clientSends[0].payload.size() == bahamut::protocol::map::kGmTicketPayloadSize, "map processor GM ticket should use payload size");
    BAHAMUT_REQUIRE(result.clientSends[0].payload[0] == 0, "map processor GM ticket should leave the title empty without a saved ticket");
    BAHAMUT_REQUIRE(result.clientSends[0].payload[bahamut::protocol::map::kGmTicketBodyOffset] == 0, "map processor GM ticket should leave the body empty without a saved ticket");
    BAHAMUT_REQUIRE((session != nullptr && session->gmTicketRequestCount == 1), "map processor GM ticket should count requests");
    BAHAMUT_REQUIRE((session != nullptr && session->lastGmTicketTitleLength == 0), "map processor GM ticket should store title length");
    BAHAMUT_REQUIRE((session != nullptr && session->lastGmTicketBodyLength == 0), "map processor GM ticket should store body length");
}

TEST_CASE("Map packet processor sends a sent response for a forwarded GM support ticket", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildGMSupportTicketPacket(0x100, 2, 4, "Ticket title", "Ticket body");

    BAHAMUT_REQUIRE(request.has_value(), "map processor GM support ticket packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor GM support ticket stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(
            *bytes,
            registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor GM support ticket should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor GM support ticket should emit one event");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "map processor GM support ticket should send one client packet");

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::GMSupportTicketReceived, "map processor GM support ticket should report action");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::GMTicketSentResponse), "map processor GM support ticket should send sent response");
    BAHAMUT_REQUIRE(result.clientSends[0].payload.size() == bahamut::protocol::map::kGmTicketSentResponsePayloadSize, "map processor GM support ticket should use payload size");
    BAHAMUT_REQUIRE(result.clientSends[0].payload[0] == 1, "map processor GM support ticket should include true flag");
    BAHAMUT_REQUIRE((session != nullptr && session->lastGmSupportTicketLanguageCode == 2), "map processor GM support ticket should store language code");
    BAHAMUT_REQUIRE((session != nullptr && session->lastGmSupportTicketIssueIndex == 4), "map processor GM support ticket should store issue index");
    BAHAMUT_REQUIRE((session != nullptr && session->lastGmSupportTicketTitle == "Ticket title"), "map processor GM support ticket should store title");
    BAHAMUT_REQUIRE((session != nullptr && session->lastGmSupportTicketBody == "Ticket body"), "map processor GM support ticket should store body");
    BAHAMUT_REQUIRE((session != nullptr && session->lastGmTicketSentResponseFlag), "map processor GM support ticket should store sent response flag");
    BAHAMUT_REQUIRE((session != nullptr && session->gmSupportTicketCount == 1), "map processor GM support ticket should count requests");
}

TEST_CASE("Map packet processor persists a GM support ticket when a repository is provided", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer                         registry;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                                begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket>               request =
        BuildGMSupportTicketPacket(0x100, 2, 4, "Ticket title", "Ticket body");

    characterInterface.db.onUpdate(std::string(bahamut::map::kSaveSupportDeskTicketSql), 1);

    BAHAMUT_REQUIRE(request.has_value(), "map processor persistent GM support ticket packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor persistent GM support ticket stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(
            *bytes,
            registry,
            /*persistSupportTicket=*/true);
    const std::vector<bahamut::tests::harness::CharacterInterfaceDatabase::RecordedCall> ticketCalls =
        characterInterface.db.callsMatching(bahamut::map::kSaveSupportDeskTicketSql);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor persistent GM support ticket should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor persistent GM support ticket should emit one event");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "map processor persistent GM support ticket should send one response");
    BAHAMUT_REQUIRE(ticketCalls.size() == 1, "map processor persistent GM support ticket should save one ticket");

    const auto& params = ticketCalls[0].params;

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::GMSupportTicketReceived, "map processor persistent GM support ticket should report action");
    BAHAMUT_REQUIRE(ticketCalls[0].query == bahamut::map::kSaveSupportDeskTicketSql, "map processor persistent GM support ticket should use supportdesk_tickets SQL");
    BAHAMUT_REQUIRE(params.size() == 4, "map processor persistent GM support ticket should bind four parameters");
    BAHAMUT_REQUIRE(ParamAs<std::string>(params[0]) == "Aldric", "map processor persistent GM support ticket should save player name");
    BAHAMUT_REQUIRE(ParamAs<std::string>(params[1]) == "Ticket title", "map processor persistent GM support ticket should save title");
    BAHAMUT_REQUIRE(ParamAs<std::string>(params[2]) == "Ticket body", "map processor persistent GM support ticket should save body");
    BAHAMUT_REQUIRE(ParamAs<std::uint32_t>(params[3]) == 2, "map processor persistent GM support ticket should save language code");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::GMTicketSentResponse), "map processor persistent GM support ticket should send sent response");
}

TEST_CASE("Map packet processor reports a repository failure for a GM support ticket", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer                         registry;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                                begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket>               request =
        BuildGMSupportTicketPacket(0x100, 2, 4, "Ticket title", "Ticket body");

    characterInterface.db.onFailure(std::string(bahamut::map::kSaveSupportDeskTicketSql), 0);

    BAHAMUT_REQUIRE(request.has_value(), "map processor failing persistent GM support ticket packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor failing persistent GM support ticket stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(
            *bytes,
            registry,
            /*persistSupportTicket=*/true);
    const std::size_t ticketCallCount =
        characterInterface.db.callsMatching(bahamut::map::kSaveSupportDeskTicketSql).size();

    BAHAMUT_REQUIRE(!result.Succeeded(), "map processor failing persistent GM support ticket should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapPacketProcessorError::SupportDeskSaveFailed, "map processor failing persistent GM support ticket should report save failure");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "map processor failing persistent GM support ticket should send one failure response");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::GMTicketSentResponse), "map processor failing persistent GM support ticket should answer with GMTicketSentResponse");
    BAHAMUT_REQUIRE(result.clientSends[0].payload[0] == 0, "map processor failing persistent GM support ticket should write false flag");
    BAHAMUT_REQUIRE(ticketCallCount == 1, "map processor failing persistent GM support ticket should try to save once");
}

TEST_CASE("Map packet processor sends an end response for a forwarded end GM ticket request", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildEndGMTicketRequestPacket(0x100, { 0xAA });

    BAHAMUT_REQUIRE(request.has_value(), "map processor end GM ticket packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor end GM ticket stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(
            *bytes,
            registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor end GM ticket should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor end GM ticket should emit one event");
    BAHAMUT_REQUIRE(result.clientSends.size() == 1, "map processor end GM ticket should send one client packet");

    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::EndGMTicketRequested, "map processor end GM ticket should report action");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::EndGMTicket), "map processor end GM ticket should send EndGMTicket");
    BAHAMUT_REQUIRE(result.clientSends[0].payload.size() == bahamut::protocol::map::kEndGmTicketPayloadSize, "map processor end GM ticket should use payload size");
    BAHAMUT_REQUIRE(result.clientSends[0].payload[0] == 1, "map processor end GM ticket should include true flag");
    BAHAMUT_REQUIRE((session != nullptr && session->lastEndGmTicketFlag), "map processor end GM ticket should store response flag");
    BAHAMUT_REQUIRE((session != nullptr && session->endGmTicketRequestCount == 1), "map processor end GM ticket should count requests");
}

TEST_CASE("Map packet processor support desk placeholders do not use the ticket repository", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer                         registry;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    bahamut::map::ZoneRegistry                                zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                                begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket>               faqList =
        BuildFaqListRequestPacket(0x100, 2, 0xAABBCCDD);
    std::optional<bahamut::protocol::SubPacket> faqBody =
        BuildFaqBodyRequestPacket(0x100, 4, 2);
    std::optional<bahamut::protocol::SubPacket> issues =
        BuildGMTicketIssuesRequestPacket(0x100, 2);
    std::optional<bahamut::protocol::SubPacket> startTicket =
        BuildStartGMTicketRequestPacket(0x100);
    std::optional<bahamut::protocol::SubPacket> currentTicket =
        BuildGMTicketRequestPacket(0x100);
    std::optional<bahamut::protocol::SubPacket> endTicket =
        BuildEndGMTicketRequestPacket(0x100);

    BAHAMUT_REQUIRE((faqList.has_value() && faqBody.has_value() && issues.has_value() && startTicket.has_value() && currentTicket.has_value() && endTicket.has_value()), "map processor support desk placeholder packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream(
        { *faqList, *faqBody, *issues, *startTicket, *currentTicket, *endTicket });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor support desk placeholder stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(
            *bytes,
            registry,
            /*persistSupportTicket=*/true);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor support desk placeholders should process");
    BAHAMUT_REQUIRE(result.events.size() == 6, "map processor support desk placeholders should emit six request events");
    BAHAMUT_REQUIRE(result.clientSends.size() == 6, "map processor support desk placeholders should send six placeholder responses");

    BAHAMUT_REQUIRE(characterInterface.db.callsMatching(bahamut::map::kSaveSupportDeskTicketSql).empty(), "support desk placeholders should not save or close tickets");
    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::FaqListRequested, "support desk placeholder stream should include FAQ list action");
    BAHAMUT_REQUIRE(result.events[1].action == bahamut::map::MapSessionAction::FaqBodyRequested, "support desk placeholder stream should include FAQ body action");
    BAHAMUT_REQUIRE(result.events[2].action == bahamut::map::MapSessionAction::GMTicketIssuesRequested, "support desk placeholder stream should include issue list action");
    BAHAMUT_REQUIRE(result.events[3].action == bahamut::map::MapSessionAction::StartGMTicketRequested, "support desk placeholder stream should include start-ticket action");
    BAHAMUT_REQUIRE(result.events[4].action == bahamut::map::MapSessionAction::GMTicketRequested, "support desk placeholder stream should include current-ticket action");
    BAHAMUT_REQUIRE(result.events[5].action == bahamut::map::MapSessionAction::EndGMTicketRequested, "support desk placeholder stream should include end-ticket action");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[5], bahamut::protocol::MapServerOpcode::EndGMTicket), "support desk placeholder stream should end with EndGMTicket");
    BAHAMUT_REQUIRE(result.clientSends[5].payload[0] == 1, "support desk end-ticket placeholder should keep true flag");
}

TEST_CASE("Map packet processor sends client packets for a forwarded item package request", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacterWithItemPackage());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> request =
        BuildItemPackageRequestPacket(0x100, 0x100, bahamut::map::kCharacterItemPackageNormal);

    BAHAMUT_REQUIRE(request.has_value(), "map processor item package packets should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *request });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor item package stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    const bahamut::map::MapSession* session = registry.GetSession(0x100);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor item package stream should process");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor item package stream should emit one event");

    const bahamut::map::MapPacketProcessorEvent& requestEvent = result.events[0];

    BAHAMUT_REQUIRE(result.bytesRead == bytes->size(), "map processor item package should report consumed stream size");
    BAHAMUT_REQUIRE(requestEvent.sessionId == 0x100, "map processor item package should preserve session id");
    BAHAMUT_REQUIRE(requestEvent.action == bahamut::map::MapSessionAction::SendItemPackage, "map processor item package should report send-package action");
    BAHAMUT_REQUIRE(result.clientSends.size() == 5, "map processor item package should forward client packets");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[0], bahamut::protocol::MapServerOpcode::InventoryBeginChange), "map processor item package should start inventory change");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[1], bahamut::protocol::MapServerOpcode::InventorySetBegin), "map processor item package should start requested package");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[2], bahamut::protocol::MapServerOpcode::InventoryListX01), "map processor item package should include requested package list");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[3], bahamut::protocol::MapServerOpcode::InventorySetEnd), "map processor item package should end requested package");
    BAHAMUT_REQUIRE(HasOpcode(result.clientSends[4], bahamut::protocol::MapServerOpcode::InventoryEndChange), "map processor item package should end inventory change");
    BAHAMUT_REQUIRE((session != nullptr && session->character.has_value()), "map processor item package should keep loaded session");
}

TEST_CASE("Map packet processor rejects a session begin when the character load fails", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer                         registry;
    bahamut::tests::harness::ScopedCharacterInterfaceDatabase characterInterface(MakeCharacter());
    characterInterface.db.onFailure(std::string(bahamut::map::kGetCharacterCoreSql), 1);
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin begin{ 0x100, true };

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::WrapSessionPlan(0x100, registry.ApplySessionBegin(begin, zoneRegistry));

    BAHAMUT_REQUIRE(!result.Succeeded(), "map processor character load failure should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapPacketProcessorError::CharacterLoadFailed, "map processor character load failure should report character load failed");
    BAHAMUT_REQUIRE(result.events.empty(), "map processor character load failure should not emit events");
    BAHAMUT_REQUIRE(!registry.Contains(0x100), "map processor character load failure should not create session");
}

TEST_CASE("Map packet processor rejects a session begin with a missing zone", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture = bahamut::test::TestChar::Create(MakeCharacter(24002));
    bahamut::map::ZoneRegistry        zoneRegistry     = MakeZoneRegistry({ 23001 });
    bahamut::ipc::SessionBegin        begin{ 0x100, true };

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::WrapSessionPlan(0x100, registry.ApplySessionBegin(begin, zoneRegistry));

    BAHAMUT_REQUIRE(!result.Succeeded(), "map processor missing-zone begin should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapPacketProcessorError::MissingZone, "map processor missing-zone begin should report missing zone");
    BAHAMUT_REQUIRE(result.events.empty(), "map processor missing-zone begin should not emit events");
    BAHAMUT_REQUIRE(!registry.Contains(0x100), "map processor missing-zone begin should not create session");
}

TEST_CASE("Map packet processor processes begin and end in order", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer    registry;
    std::vector<bahamut::test::TestChar> characterFixtures;
    characterFixtures.push_back(
        bahamut::test::TestChar::Create(MakeCharacter()));
    bahamut::map::CharacterCore secondCharacter = MakeCharacter();
    secondCharacter.id                          = 0x200;
    characterFixtures.push_back(
        bahamut::test::TestChar::Create(std::move(secondCharacter)));
    bahamut::map::ZoneRegistry zoneRegistry = MakeZoneRegistry();
    bahamut::ipc::SessionBegin begin{ 0x200, false };
    bahamut::ipc::SessionEnd   end{ 0x200, MakeDestination(0) };

    bahamut::map::MapPacketProcessorResult beginResult =
        bahamut::map::WrapSessionPlan(0x200, registry.ApplySessionBegin(begin, zoneRegistry));
    BAHAMUT_REQUIRE(beginResult.Succeeded(), "map processor ordered begin should process");

    bahamut::map::MapPacketProcessorResult endResult =
        bahamut::map::WrapSessionPlan(0x200, registry.ApplySessionEnd(end));

    BAHAMUT_REQUIRE(endResult.Succeeded(), "map processor ordered end should process");
    BAHAMUT_REQUIRE(beginResult.events.size() == 1, "map processor ordered stream should emit one begin event");
    BAHAMUT_REQUIRE(endResult.events.size() == 1, "map processor ordered stream should emit one end event");
    BAHAMUT_REQUIRE(beginResult.events[0].action == bahamut::map::MapSessionAction::SessionStarted, "map processor ordered stream should start session first");
    BAHAMUT_REQUIRE(endResult.events[0].action == bahamut::map::MapSessionAction::SendSessionEndConfirm, "map processor ordered stream should end session second");
    BAHAMUT_REQUIRE(endResult.events[0].persistenceBoundary == bahamut::map::MapPersistenceBoundary::Logout, "map processor ordered logout should mark logout boundary");
    BAHAMUT_REQUIRE(endResult.backendSends.size() == 1, "map processor ordered stream should send one confirm");
    BAHAMUT_REQUIRE(!registry.Contains(0x200), "map processor ordered stream should remove ended session");
}

TEST_CASE("Map packet processor confirms that no writer exists for a missing session end", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::ipc::SessionEnd          end{ 0x100, MakeDestination(184), 17U };

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::WrapSessionPlan(0x100, registry.ApplySessionEnd(end));

    BAHAMUT_REQUIRE(result.Succeeded(), "an absent session should confirm that Map holds no writer");
    BAHAMUT_REQUIRE(result.events.size() == 1U, "missing-session end should emit one confirmation event");
    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::SendSessionEndConfirm, "missing-session end should report confirmation");
    BAHAMUT_REQUIRE(result.backendSends.size() == 1U, "missing-session end should send one confirm");
    BAHAMUT_REQUIRE(std::holds_alternative<bahamut::ipc::SessionEndConfirm>(result.backendSends[0]), "missing-session reply should be a SessionEndConfirm");
    const auto& confirm = std::get<bahamut::ipc::SessionEndConfirm>(result.backendSends[0]);
    BAHAMUT_REQUIRE((confirm.sessionId == 0x100U && confirm.errorCode == 0U && confirm.destinationZone == 184U && confirm.worldRegistrationGeneration == 17U), "no-writer confirmation should preserve the World request identity");
    BAHAMUT_REQUIRE(!registry.Contains(0x100U), "confirming no writer must not create a session");
}

TEST_CASE("Map packet processor rejects a malformed stream", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer registry;
    std::vector<std::uint8_t>         bytes(1, 0);

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(bytes, registry);

    BAHAMUT_REQUIRE(!result.Succeeded(), "map processor malformed stream should fail");
    BAHAMUT_REQUIRE(result.error == bahamut::map::MapPacketProcessorError::InvalidStream, "map processor malformed stream should report invalid stream");
    BAHAMUT_REQUIRE(result.parseError == bahamut::protocol::PacketParseError::Incomplete, "map processor malformed stream should preserve parse error");
}

TEST_CASE("Map packet processor ignores an unknown client packet like the default", "[map][map-packet-processor]")
{
    bahamut::map::MapSessionContainer           registry;
    bahamut::test::TestChar                     characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry                  zoneRegistry     = MakeZoneRegistry();
    bahamut::ipc::SessionBegin                  begin{ 0x100, true };
    std::optional<bahamut::protocol::SubPacket> unknown =
        bahamut::protocol::MakeGameMessageSubPacket(
            0x0200,
            0x100,
            std::vector<std::uint8_t>{ 0x01, 0x02, 0x03, 0x04 });

    BAHAMUT_REQUIRE(unknown.has_value(), "map processor unknown client packet fixture should build");

    bahamut::map::MapSessionPlan beginPlan =
        registry.ApplySessionBegin(begin, zoneRegistry);
    BAHAMUT_REQUIRE(beginPlan.Succeeded(), "map processor begin setup should succeed");

    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *unknown });
    BAHAMUT_REQUIRE(bytes.has_value(), "map processor unknown client stream should build");

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(
            *bytes,
            registry);

    BAHAMUT_REQUIRE(result.Succeeded(), "map processor unknown client packet should be ignored");
    BAHAMUT_REQUIRE(result.events.size() == 1, "map processor unknown client packet should still report an event");
    BAHAMUT_REQUIRE(result.events[0].action == bahamut::map::MapSessionAction::UnknownClientPacketIgnored, "map processor unknown client packet should report ignored action");
    BAHAMUT_REQUIRE(result.clientSends.empty(), "map processor unknown client packet should not send client packets");
    BAHAMUT_REQUIRE(result.backendSends.empty(), "map processor unknown client packet should not send backend packets");
    BAHAMUT_REQUIRE(registry.Contains(0x100), "map processor unknown client packet should keep session alive");
}

} // namespace

TEST_CASE("Countdown request with empty text returns empty StartCountdown text", "[map][countdown][map-packet-processor]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry        zoneRegistry     = MakeZoneRegistry();
    REQUIRE(registry.ApplySessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }, zoneRegistry).Succeeded());

    std::optional<bahamut::protocol::SubPacket> countdown =
        BuildCountdownRequestPacket(0x100, 10, 0x1122334455667788);
    REQUIRE(countdown.has_value());
    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *countdown });
    REQUIRE(bytes.has_value());

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    REQUIRE(result.Succeeded());
    REQUIRE(result.events.size() == 1);
    REQUIRE(result.backendSends.empty());
    REQUIRE(result.clientSends.size() == 1);

    const bahamut::protocol::SubPacket& response = result.clientSends[0];
    INFO("source is the loaded character and target is the requesting session");
    REQUIRE(response.header.sourceId == characterFixture.Character().id);
    REQUIRE(response.header.targetId == 0x100);
    INFO("the processor leaves the game timestamp for the later IPC stamp");
    REQUIRE(response.gameMessage.has_value());
    REQUIRE(response.gameMessage->timestamp == 0);

    INFO("application payload is 0x38 and an empty request text stays empty");
    REQUIRE(response.payload.size() == 0x38);
    REQUIRE(response.payload[0x00] == 10);
    for (std::size_t offset = 0x18; offset < 0x38; ++offset)
    {
        INFO("offset " << offset);
        REQUIRE(response.payload[offset] == 0);
    }
}

TEST_CASE("Countdown request text is echoed in StartCountdown", "[map][countdown][map-packet-processor]")
{
    bahamut::map::MapSessionContainer registry;
    bahamut::test::TestChar           characterFixture = bahamut::test::TestChar::Create(MakeCharacter());
    bahamut::map::ZoneRegistry        zoneRegistry     = MakeZoneRegistry();
    REQUIRE(registry.ApplySessionBegin(bahamut::ipc::SessionBegin{ 0x100, true }, zoneRegistry).Succeeded());

    std::optional<bahamut::protocol::SubPacket> countdown =
        BuildCountdownRequestPacket(0x100, 10, 0x1122334455667788, "Pull in 10");
    REQUIRE(countdown.has_value());
    std::optional<std::vector<std::uint8_t>> bytes = MakeStream({ *countdown });
    REQUIRE(bytes.has_value());

    bahamut::map::MapPacketProcessorResult result =
        bahamut::map::ProcessMapBackendSubPacketStream(*bytes, registry);
    REQUIRE(result.Succeeded());
    REQUIRE(result.clientSends.size() == 1);

    const bahamut::protocol::SubPacket& response = result.clientSends[0];
    REQUIRE(response.payload.size() == 0x38);
    REQUIRE(response.payload[0x00] == 10);
    const std::string_view expected = "Pull in 10";
    for (std::size_t index = 0; index < expected.size(); ++index)
    {
        REQUIRE(response.payload[0x18 + index] == static_cast<std::uint8_t>(expected[index]));
    }
    for (std::size_t offset = 0x18 + expected.size(); offset < 0x38; ++offset)
    {
        REQUIRE(response.payload[offset] == 0);
    }
}
