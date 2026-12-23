#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "actor/player_spawn.h"
#include "harness/packet_opcode.h"
#include "harness/require.h"
#include "protocol/byte_buffer.h"
#include "protocol/game/s2c/0x00ca_add_actor.h"
#include "protocol/game/s2c/0x00ce_set_actor_position.h"
#include "protocol/game/s2c/0x00d6_set_actor_appearance.h"
#include "protocol/game/s2c/0x0134_set_actor_state.h"
#include "protocol/game/s2c/0x013d_set_display_name.h"
#include "protocol/game/s2c/0x0145_set_actor_icon.h"
#include "protocol/game/s2c/0x0196_set_special_event_work.h"
#include "protocol/game/s2c/0x01a3_set_cutscene_book.h"
#include "protocol/game/support/lua_params.h"
#include "protocol/opcodes.h"

namespace
{

bahamut::map::CharacterCore MakeCharacter()
{
    bahamut::map::CharacterCore character;
    character.id                           = 0x100;
    character.name                         = "Aldric";
    character.position.x                   = 1.000;
    character.position.y                   = 2.000;
    character.position.z                   = 3.000;
    character.position.rotation            = 4.000;
    character.actorState                   = bahamut::protocol::map::kSetActorStateActive;
    character.appearance.modelId           = 0x2000;
    character.appearance.appearanceIds[0]  = 0x10;
    character.appearance.appearanceIds[13] = 0x20;
    character.appearance.appearanceIds[27] = 0x30;
    return character;
}

std::size_t PacketEntryCount(const bahamut::map::PlayerSpawnPlan& plan)
{
    std::size_t count = 0;
    for (const bahamut::map::PlayerSpawnEntry& entry : plan.entries)
    {
        if (entry.HasPacket())
        {
            ++count;
        }
    }

    return count;
}

std::size_t DeferredEntryCount(const bahamut::map::PlayerSpawnPlan& plan)
{
    return plan.entries.size() - PacketEntryCount(plan);
}

bool HasEntryKind(
    const bahamut::map::PlayerSpawnPlan& plan,
    bahamut::map::PlayerSpawnEntryKind   kind)
{
    for (const bahamut::map::PlayerSpawnEntry& entry : plan.entries)
    {
        if (entry.kind == kind)
        {
            return true;
        }
    }

    return false;
}

std::optional<std::uint32_t> ReadUInt32At(
    const bahamut::protocol::SubPacket& packet,
    std::size_t                         offset)
{
    if (offset > packet.payload.size())
    {
        return std::nullopt;
    }

    bahamut::protocol::ByteReader reader(std::span<const std::uint8_t>(packet.payload).subspan(offset));
    return reader.ReadUInt32();
}

std::optional<std::uint16_t> ReadUInt16At(
    const bahamut::protocol::SubPacket& packet,
    std::size_t                         offset)
{
    if (offset > packet.payload.size())
    {
        return std::nullopt;
    }

    bahamut::protocol::ByteReader reader(std::span<const std::uint8_t>(packet.payload).subspan(offset));
    return reader.ReadUInt16();
}

bool PayloadMatchesString(
    const bahamut::protocol::SubPacket& packet,
    std::size_t                         offset,
    std::string_view                    value)
{
    if (offset + value.size() > packet.payload.size())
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

    return true;
}

bool PayloadMatchesBytes(
    const bahamut::protocol::SubPacket& packet,
    std::size_t                         offset,
    std::span<const std::uint8_t>       value)
{
    if (offset + value.size() > packet.payload.size())
    {
        return false;
    }

    for (std::size_t index = 0; index < value.size(); ++index)
    {
        if (packet.payload[offset + index] != value[index])
        {
            return false;
        }
    }

    return true;
}

TEST_CASE("Player actor name matches the decimal padded format", "[map][player-spawn]")
{
    BAHAMUT_REQUIRE(bahamut::map::BuildPlayerActorName(0x100) == "_pc00000256", "player actor name should match decimal padded format");
}

TEST_CASE("Player spawn projects tribe and sex", "[map][player-spawn]")
{
    struct TribeSex
    {
        std::uint8_t tribe;
        bool         isMale;
    };

    constexpr std::array<TribeSex, 15> kSupportedTribes = { {
        { 1, true },
        { 2, false },
        { 3, true },
        { 4, true },
        { 5, false },
        { 6, true },
        { 7, false },
        { 8, true },
        { 9, false },
        { 10, true },
        { 11, false },
        { 12, false },
        { 13, false },
        { 14, true },
        { 15, true },
    } };

    for (const TribeSex& tribeSex : kSupportedTribes)
    {
        bahamut::map::CharacterCore character = MakeCharacter();
        character.tribe                       = tribeSex.tribe;

        const bahamut::map::PlayerSpawnPlan selfPlan =
            bahamut::map::BuildInitialSelfPlayerSpawnPlan(character);
        const bahamut::map::PlayerSpawnPlan peerPlan =
            bahamut::map::BuildPeerPlayerSpawnPlan(character, bahamut::map::PeerPlayerSpawnContext{});
        BAHAMUT_REQUIRE(selfPlan.Succeeded(), "self player spawn should project supported tribe sex");
        BAHAMUT_REQUIRE(peerPlan.Succeeded(), "peer player spawn should project supported tribe sex");

        const auto readSex = [](const bahamut::map::PlayerSpawnPlan& plan) -> std::optional<std::uint32_t>
        {
            for (const bahamut::map::PlayerSpawnEntry& entry : plan.entries)
            {
                if (entry.kind == bahamut::map::PlayerSpawnEntryKind::SetDisplayNamePacket && entry.packet.has_value())
                {
                    return ReadUInt32At(*entry.packet, 0x24);
                }
            }
            return std::nullopt;
        };

        const std::optional<std::uint32_t> selfSex     = readSex(selfPlan);
        const std::optional<std::uint32_t> peerSex     = readSex(peerPlan);
        const std::uint32_t                expectedSex = tribeSex.isMale ? 0U : 1U;
        BAHAMUT_REQUIRE((selfSex.has_value() && *selfSex == expectedSex), "self player spawn should encode the canonical tribe sex");
        BAHAMUT_REQUIRE((peerSex.has_value() && *peerSex == expectedSex), "peer player spawn should encode the canonical tribe sex");
    }
}

TEST_CASE("Initial self spawn preserves order", "[map][player-spawn]")
{
    bahamut::map::AchievementSummary achievementSummary;
    achievementSummary.latestAchievementIds = { 101 };
    bahamut::map::PlayerSpawnPlan plan =
        bahamut::map::BuildInitialSelfPlayerSpawnPlan(MakeCharacter(), &achievementSummary);
    const std::vector<bahamut::map::PlayerSpawnEntryKind> expectedOrder = {
        bahamut::map::PlayerSpawnEntryKind::AddActorPacket,
        bahamut::map::PlayerSpawnEntryKind::CommandPalettePackets,
        bahamut::map::PlayerSpawnEntryKind::CommandPalettePackets,
        bahamut::map::PlayerSpawnEntryKind::CommandPalettePackets,
        bahamut::map::PlayerSpawnEntryKind::CommandPalettePackets,
        bahamut::map::PlayerSpawnEntryKind::CommandPalettePackets,
        bahamut::map::PlayerSpawnEntryKind::CommandPalettePackets,
        bahamut::map::PlayerSpawnEntryKind::CommandPalettePackets,
        bahamut::map::PlayerSpawnEntryKind::CommandPalettePackets,
        bahamut::map::PlayerSpawnEntryKind::SetActorSpeedPacket,
        bahamut::map::PlayerSpawnEntryKind::SetActorPositionPacket,
        bahamut::map::PlayerSpawnEntryKind::AppearancePacket,
        bahamut::map::PlayerSpawnEntryKind::SetDisplayNamePacket,
        bahamut::map::PlayerSpawnEntryKind::Unknown0xFPacket,
        bahamut::map::PlayerSpawnEntryKind::SetActorStatePacket,
        bahamut::map::PlayerSpawnEntryKind::SubStatPacket,
        bahamut::map::PlayerSpawnEntryKind::InitStatusPacket,
        bahamut::map::PlayerSpawnEntryKind::ChangeActorExtraStatPacket,
        bahamut::map::PlayerSpawnEntryKind::SetActorIsZoningPacket,
        bahamut::map::PlayerSpawnEntryKind::SetSpecialEventWorkPacket,
        bahamut::map::PlayerSpawnEntryKind::SetAchievementPointsPacket,
        bahamut::map::PlayerSpawnEntryKind::SetLatestAchievementsPacket,
        bahamut::map::PlayerSpawnEntryKind::SetCompletedAchievementsPacket,
        bahamut::map::PlayerSpawnEntryKind::ActorInstantiatePacket
    };

    BAHAMUT_REQUIRE(plan.Succeeded(), "initial self player spawn plan should succeed");
    BAHAMUT_REQUIRE(plan.entries.size() == expectedOrder.size(), "initial self player spawn plan should preserve entry count");

    for (std::size_t index = 0; index < expectedOrder.size(); ++index)
    {
        BAHAMUT_REQUIRE(plan.entries[index].kind == expectedOrder[index], "initial self player spawn plan should preserve order");
    }

    BAHAMUT_REQUIRE(PacketEntryCount(plan) == 24, "initial self player spawn should materialize known packets");
    BAHAMUT_REQUIRE(DeferredEntryCount(plan) == 0, "initial self player spawn should have no player-related deferred tail");
    BAHAMUT_REQUIRE(plan.entries[1].packet.has_value(), "initial self player spawn should materialize command palette packets");
    BAHAMUT_REQUIRE(plan.entries[11].packet.has_value(), "initial self player spawn should materialize appearance packet");
    BAHAMUT_REQUIRE(plan.entries[13].packet.has_value(), "initial self player spawn should materialize 0xF packet");
    BAHAMUT_REQUIRE(plan.entries[15].packet.has_value(), "initial self player spawn should materialize substat packet");
    BAHAMUT_REQUIRE(plan.entries[16].packet.has_value(), "initial self player spawn should materialize init status packet");
    BAHAMUT_REQUIRE(plan.entries[17].packet.has_value(), "initial self player spawn should materialize actor icon packet");
    BAHAMUT_REQUIRE((plan.entries[23].packet.has_value() && HasOpcode(*plan.entries[23].packet, bahamut::protocol::MapServerOpcode::ActorInstantiate)), "initial self player spawn should materialize script bind packet");
}

TEST_CASE("Initial self spawn builds known packets", "[map][player-spawn]")
{
    bahamut::map::AchievementSummary achievementSummary;
    achievementSummary.latestAchievementIds = { 101 };
    bahamut::map::PlayerSpawnPlan plan =
        bahamut::map::BuildInitialSelfPlayerSpawnPlan(MakeCharacter(), &achievementSummary);
    BAHAMUT_REQUIRE(plan.Succeeded(), "initial self player spawn known packet setup should succeed");
    BAHAMUT_REQUIRE(plan.entries.size() == 24, "initial self player spawn known packet setup should keep entries");

    const bahamut::protocol::SubPacket& addActor              = *plan.entries[0].packet;
    const bahamut::protocol::SubPacket& commandForced         = *plan.entries[1].packet;
    const bahamut::protocol::SubPacket& macroRequest          = *plan.entries[8].packet;
    const bahamut::protocol::SubPacket& speed                 = *plan.entries[9].packet;
    const bahamut::protocol::SubPacket& position              = *plan.entries[10].packet;
    const bahamut::protocol::SubPacket& appearance            = *plan.entries[11].packet;
    const bahamut::protocol::SubPacket& name                  = *plan.entries[12].packet;
    const bahamut::protocol::SubPacket& unknown0xF            = *plan.entries[13].packet;
    const bahamut::protocol::SubPacket& state                 = *plan.entries[14].packet;
    const bahamut::protocol::SubPacket& subStat               = *plan.entries[15].packet;
    const bahamut::protocol::SubPacket& initStatus            = *plan.entries[16].packet;
    const bahamut::protocol::SubPacket& actorIcon             = *plan.entries[17].packet;
    const bahamut::protocol::SubPacket& zoning                = *plan.entries[18].packet;
    const bahamut::protocol::SubPacket& specialEventWork      = *plan.entries[19].packet;
    const bahamut::protocol::SubPacket& achievementPoints     = *plan.entries[20].packet;
    const bahamut::protocol::SubPacket& latestAchievements    = *plan.entries[21].packet;
    const bahamut::protocol::SubPacket& completedAchievements = *plan.entries[22].packet;
    std::optional<std::uint16_t>        commandForcedNumber   = ReadUInt16At(commandForced, 0);
    std::optional<std::uint16_t>        macroRequestNumber    = ReadUInt16At(macroRequest, 0);
    std::optional<std::uint32_t>        positionActorId       = ReadUInt32At(position, 4);
    std::optional<std::uint16_t>        positionSpawnType     = ReadUInt16At(position, 0x24);
    std::optional<std::uint16_t>        positionZoningFlag    = ReadUInt16At(position, 0x26);
    std::optional<std::uint32_t>        appearanceModelId     = ReadUInt32At(appearance, 0);
    std::optional<std::uint32_t>        appearanceFirstIndex  = ReadUInt32At(appearance, 4);
    std::optional<std::uint32_t>        appearanceFirstValue  = ReadUInt32At(appearance, 8);
    std::optional<std::uint32_t>        appearanceBodyIndex   = ReadUInt32At(appearance, 4 + (13 * 8));
    std::optional<std::uint32_t>        appearanceBodyValue   = ReadUInt32At(appearance, 8 + (13 * 8));
    std::optional<std::uint32_t>        appearanceCount       = ReadUInt32At(appearance, 0x100);
    std::optional<std::uint32_t>        displayNameId         = ReadUInt32At(name, 0);
    bahamut::protocol::ByteReader       stateReader(state.payload);
    std::optional<std::uint64_t>        combinedState    = stateReader.ReadUInt64();
    std::optional<std::uint16_t>        motionPack       = ReadUInt16At(subStat, 6);
    std::optional<std::uint32_t>        actorIconCode    = ReadUInt32At(actorIcon, 0);
    std::optional<std::uint16_t>        festivalId       = ReadUInt16At(specialEventWork, 2);
    std::optional<std::uint32_t>        achievementValue = ReadUInt32At(achievementPoints, 0);

    BAHAMUT_REQUIRE(HasOpcode(addActor, bahamut::protocol::MapServerOpcode::AddActor), "initial self player spawn should build AddActor");
    BAHAMUT_REQUIRE(addActor.payload[0] == bahamut::protocol::map::kAddActorSpawnValue, "initial self player spawn should use AddActor value");
    BAHAMUT_REQUIRE(HasOpcode(commandForced, bahamut::protocol::MapServerOpcode::Unknown0x132), "initial self player spawn should build first command palette packet");
    BAHAMUT_REQUIRE((commandForcedNumber.has_value() && *commandForcedNumber == 0x000B), "initial self player spawn should write first command palette number");
    BAHAMUT_REQUIRE(PayloadMatchesString(commandForced, 2, "commandForced"), "initial self player spawn should write first command palette function");
    BAHAMUT_REQUIRE(HasOpcode(macroRequest, bahamut::protocol::MapServerOpcode::Unknown0x132), "initial self player spawn should build final command palette packet");
    BAHAMUT_REQUIRE((macroRequestNumber.has_value() && *macroRequestNumber == 0x0100), "initial self player spawn should write final command palette number");
    BAHAMUT_REQUIRE(PayloadMatchesString(macroRequest, 2, "macroRequest"), "initial self player spawn should write final command palette function");
    BAHAMUT_REQUIRE(HasOpcode(speed, bahamut::protocol::MapServerOpcode::SetActorSpeed), "initial self player spawn should build SetActorSpeed");
    BAHAMUT_REQUIRE(HasOpcode(position, bahamut::protocol::MapServerOpcode::SetActorPosition), "initial self player spawn should build SetActorPosition");
    BAHAMUT_REQUIRE((positionActorId.has_value() && *positionActorId == 0xFFFFFFFF), "initial self player first spawn should use the self actor-id sentinel");
    BAHAMUT_REQUIRE((positionSpawnType.has_value() && *positionSpawnType == bahamut::protocol::map::kSetActorPositionSpawnTypePlayerWake), "initial self player first spawn should use player-wake spawn type");
    BAHAMUT_REQUIRE((positionZoningFlag.has_value() && *positionZoningFlag == 1), "initial self player first spawn should set zoning-player flag");
    BAHAMUT_REQUIRE(HasOpcode(appearance, bahamut::protocol::MapServerOpcode::SetActorAppearance), "initial self player spawn should build SetActorAppearance");
    BAHAMUT_REQUIRE((appearanceModelId.has_value() && *appearanceModelId == 0x2000), "initial self player spawn should write appearance model id");
    BAHAMUT_REQUIRE((appearanceFirstIndex.has_value() && *appearanceFirstIndex == 0 && appearanceFirstValue.has_value() && *appearanceFirstValue == 0x10), "initial self player spawn should write first appearance id");
    BAHAMUT_REQUIRE((appearanceBodyIndex.has_value() && *appearanceBodyIndex == 13 && appearanceBodyValue.has_value() && *appearanceBodyValue == 0x20), "initial self player spawn should write body appearance id");
    BAHAMUT_REQUIRE((appearanceCount.has_value() && *appearanceCount == bahamut::protocol::map::kSetActorAppearanceIdCount), "initial self player spawn should write appearance id count");
    BAHAMUT_REQUIRE(HasOpcode(name, bahamut::protocol::MapServerOpcode::SetDisplayName), "initial self player spawn should build SetDisplayName");
    BAHAMUT_REQUIRE((displayNameId.has_value() && *displayNameId == bahamut::protocol::map::kSetDisplayNameCustomNameId), "initial self player spawn should use custom display name id");
    BAHAMUT_REQUIRE(PayloadMatchesString(name, 4, "Aldric"), "initial self player spawn should use character name as custom display name");
    BAHAMUT_REQUIRE(HasOpcode(unknown0xF, bahamut::protocol::MapServerOpcode::Unknown0xF), "initial self player spawn should build 0xF packet");
    BAHAMUT_REQUIRE((unknown0xF.payload.size() == 0x18 && unknown0xF.payload[0] == 0), "initial self player spawn should send empty 0xF payload");
    BAHAMUT_REQUIRE(HasOpcode(state, bahamut::protocol::MapServerOpcode::SetActorState), "initial self player spawn should build SetActorState");
    BAHAMUT_REQUIRE((combinedState.has_value() && *combinedState == bahamut::protocol::map::kSetActorStateActive), "initial self player spawn should pack actor main state with zero substate");
    BAHAMUT_REQUIRE(HasOpcode(subStat, bahamut::protocol::MapServerOpcode::SetActorSubStat), "initial self player spawn should build SetActorSubStat");
    BAHAMUT_REQUIRE((subStat.payload[0] == 0 && subStat.payload[1] == 0 && subStat.payload[2] == 0 && subStat.payload[3] == 0 && subStat.payload[4] == 0 && subStat.payload[5] == 0 && motionPack.has_value() && *motionPack == 0), "initial self player spawn should send default substat");
    BAHAMUT_REQUIRE(HasOpcode(initStatus, bahamut::protocol::MapServerOpcode::SetActorStatusAll), "initial self player spawn should build SetActorStatusAll");
    BAHAMUT_REQUIRE((initStatus.payload.size() == 0x28 && initStatus.payload[0] == 0), "initial self player spawn should send empty initial status slots");
    BAHAMUT_REQUIRE(HasOpcode(actorIcon, bahamut::protocol::MapServerOpcode::SetActorIcon), "initial self player spawn should build ChangeActorExtraStat");
    BAHAMUT_REQUIRE((actorIconCode.has_value() && *actorIconCode == bahamut::protocol::map::kSetActorIconNone), "initial self player spawn should send default actor icon");
    BAHAMUT_REQUIRE(HasOpcode(zoning, bahamut::protocol::MapServerOpcode::ChangeShadowActorFlag), "initial self player spawn should build SetActorIsZoning");
    BAHAMUT_REQUIRE(zoning.payload[0] == 0, "initial self player spawn should clear zoning flag");
    BAHAMUT_REQUIRE(HasOpcode(specialEventWork, bahamut::protocol::MapServerOpcode::SetSpecialEventWork), "initial self player spawn should build SetSpecialEventWork");
    BAHAMUT_REQUIRE((festivalId.has_value() && *festivalId == bahamut::protocol::map::kSetSpecialEventWorkBombFestival), "initial self player spawn should preserve special event work value");
    BAHAMUT_REQUIRE(HasOpcode(achievementPoints, bahamut::protocol::MapServerOpcode::SetAchievementPoints), "initial self player spawn should build SetAchievementPoints");
    BAHAMUT_REQUIRE((achievementValue.has_value() && *achievementValue == 0), "initial self player spawn should send current achievement points");
    BAHAMUT_REQUIRE(HasOpcode(latestAchievements, bahamut::protocol::MapServerOpcode::SetLatestAchievements), "initial self player spawn should build SetLatestAchievements");
    BAHAMUT_REQUIRE(ReadUInt32At(latestAchievements, 0) == 101, "initial self player spawn should write supplied latest achievement id");
    BAHAMUT_REQUIRE(HasOpcode(completedAchievements, bahamut::protocol::MapServerOpcode::SetCompletedAchievements), "initial self player spawn should build SetCompletedAchievements");
    BAHAMUT_REQUIRE(completedAchievements.payload[0] == 0, "initial self player spawn should send empty completed achievements without summary");
}

TEST_CASE("Initial self spawn builds the script bind packet", "[map][player-spawn]")
{
    constexpr std::size_t  kObjectNameOffset  = 0x04;
    constexpr std::size_t  kClassNameOffset   = 0x24;
    constexpr std::size_t  kInitParamsOffset  = 0x44;
    constexpr std::size_t  kLuaTimerParamSize = 5;
    const std::string_view scriptPath         = "/Chara/Player/Player_work";
    const std::string_view className          = "Player";

    bahamut::map::CharacterCore character = MakeCharacter();
    character.timers.values[0]            = 0x11223344;
    const std::uint32_t nowSeconds        = static_cast<std::uint32_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    character.timers.values[18] = nowSeconds + 900;

    bahamut::map::PlayerSpawnPlan plan =
        bahamut::map::BuildInitialSelfPlayerSpawnPlan(character);
    BAHAMUT_REQUIRE(plan.Succeeded(), "initial self player script bind should build");
    BAHAMUT_REQUIRE(plan.entries.size() == 23, "initial self player script bind should keep entry order");
    BAHAMUT_REQUIRE(plan.entries[22].packet.has_value(), "initial self player script bind should materialize ActorInstantiate");

    const bahamut::protocol::SubPacket& actorInstantiate  = *plan.entries[22].packet;
    std::size_t                         cursor            = kInitParamsOffset;
    const std::vector<std::uint8_t>     expectedSelfFlags = {
        0x04,
        0x04,
        0x04,
        0x03,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x04
    };
    const std::vector<std::uint8_t> expectedFirstTimer = {
        0x00,
        0x11,
        0x22,
        0x33,
        0x44
    };
    BAHAMUT_REQUIRE(HasOpcode(actorInstantiate, bahamut::protocol::MapServerOpcode::ActorInstantiate), "initial self player script bind should use ActorInstantiate opcode");
    BAHAMUT_REQUIRE(PayloadMatchesString(actorInstantiate, kObjectNameOffset, "_pc00000256"), "initial self player script bind should use actor name");
    BAHAMUT_REQUIRE(PayloadMatchesString(actorInstantiate, kClassNameOffset, className), "initial self player script bind should use Player class");
    BAHAMUT_REQUIRE(actorInstantiate.payload[cursor] == 0x02, "initial self player script bind should start Lua params with script path string");
    BAHAMUT_REQUIRE(PayloadMatchesString(actorInstantiate, cursor + 1, scriptPath), "initial self player script bind should write Player_work path");
    BAHAMUT_REQUIRE(actorInstantiate.payload[cursor + 1 + scriptPath.size()] == 0, "initial self player script bind should null terminate Player_work path");

    cursor += 1 + scriptPath.size() + 1;
    const std::size_t timerStart        = cursor + expectedSelfFlags.size();
    const std::size_t returnTimerOffset = timerStart + (18 * kLuaTimerParamSize);
    const std::size_t luaEndOffset      = timerStart + (bahamut::map::kCharacterTimerCount * kLuaTimerParamSize) + 1;

    const std::optional<std::uint32_t> projectedReturnTimer =
        (returnTimerOffset + 5 <= actorInstantiate.payload.size())
            ? std::optional<std::uint32_t>(
                  (static_cast<std::uint32_t>(actorInstantiate.payload[returnTimerOffset + 1]) << 24) |
                  (static_cast<std::uint32_t>(actorInstantiate.payload[returnTimerOffset + 2]) << 16) |
                  (static_cast<std::uint32_t>(actorInstantiate.payload[returnTimerOffset + 3]) << 8) |
                  static_cast<std::uint32_t>(actorInstantiate.payload[returnTimerOffset + 4]))
            : std::nullopt;
    BAHAMUT_REQUIRE(PayloadMatchesBytes(actorInstantiate, cursor, expectedSelfFlags), "initial self player script bind should encode self-player flags");
    BAHAMUT_REQUIRE(PayloadMatchesBytes(actorInstantiate, timerStart, expectedFirstTimer), "initial self player script bind should encode timer values big endian");
    BAHAMUT_REQUIRE(actorInstantiate.payload[returnTimerOffset] == 0x00, "initial self player script bind should encode return timer type");
    BAHAMUT_REQUIRE((projectedReturnTimer.has_value() && *projectedReturnTimer == nowSeconds + 900), "initial self player script bind should send the return timer as a server time");
    BAHAMUT_REQUIRE(actorInstantiate.payload[luaEndOffset - 1] == 0x03, "initial self player script bind should write final true flag");
    BAHAMUT_REQUIRE(actorInstantiate.payload[luaEndOffset] == bahamut::protocol::game::support::LUA_PARAM_END, "initial self player script bind should terminate Lua params");
    BAHAMUT_REQUIRE(actorInstantiate.payload[luaEndOffset + 1] == 0, "initial self player script bind should zero payload after params");
}

TEST_CASE("Initial self spawn builds the login director script bind packet", "[map][player-spawn]")
{
    constexpr std::size_t   kInitParamsOffset     = 0x44;
    constexpr std::size_t   kLuaTimerParamSize    = 5;
    constexpr std::uint32_t kLoginDirectorActorId = 0x65C00000;
    const std::string_view  scriptPath            = "/Chara/Player/Player_work";

    bahamut::map::CharacterCore character = MakeCharacter();
    character.timers.values[0]            = 0x11223344;

    bahamut::map::PlayerSpawnContext context;
    context.loginDirectorActorId = kLoginDirectorActorId;

    bahamut::map::PlayerSpawnPlan plan =
        bahamut::map::BuildInitialSelfPlayerSpawnPlan(character, context);
    BAHAMUT_REQUIRE(plan.Succeeded(), "login director self player script bind should build");
    BAHAMUT_REQUIRE(plan.entries.size() == 23, "login director self player script bind should keep entry order");
    BAHAMUT_REQUIRE(plan.entries[22].packet.has_value(), "login director self player script bind should materialize ActorInstantiate");

    const bahamut::protocol::SubPacket& actorInstantiate           = *plan.entries[22].packet;
    std::size_t                         cursor                     = kInitParamsOffset;
    const std::vector<std::uint8_t>     expectedLoginDirectorFlags = {
        0x04,
        0x04,
        0x03,
        0x06,
        0x65,
        0xC0,
        0x00,
        0x00,
        0x03,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x04
    };
    const std::vector<std::uint8_t> expectedFirstTimer = {
        0x00,
        0x11,
        0x22,
        0x33,
        0x44
    };

    BAHAMUT_REQUIRE(HasOpcode(actorInstantiate, bahamut::protocol::MapServerOpcode::ActorInstantiate), "login director self player script bind should use ActorInstantiate opcode");
    BAHAMUT_REQUIRE(actorInstantiate.payload[cursor] == 0x02, "login director self player script bind should start Lua params with script path string");
    BAHAMUT_REQUIRE(PayloadMatchesString(actorInstantiate, cursor + 1, scriptPath), "login director self player script bind should write Player_work path");
    BAHAMUT_REQUIRE(actorInstantiate.payload[cursor + 1 + scriptPath.size()] == 0, "login director self player script bind should null terminate Player_work path");

    cursor += 1 + scriptPath.size() + 1;
    const std::size_t timerStart   = cursor + expectedLoginDirectorFlags.size();
    const std::size_t luaEndOffset = timerStart + (bahamut::map::kCharacterTimerCount * kLuaTimerParamSize) + 1;

    BAHAMUT_REQUIRE(PayloadMatchesBytes(actorInstantiate, cursor, expectedLoginDirectorFlags), "login director self player script bind should encode login director flags");
    BAHAMUT_REQUIRE(PayloadMatchesBytes(actorInstantiate, timerStart, expectedFirstTimer), "login director self player script bind should encode timer values after director");
    BAHAMUT_REQUIRE(actorInstantiate.payload[luaEndOffset - 1] == 0x03, "login director self player script bind should write final true flag");
    BAHAMUT_REQUIRE(actorInstantiate.payload[luaEndOffset] == bahamut::protocol::game::support::LUA_PARAM_END, "login director self player script bind should terminate Lua params");
    BAHAMUT_REQUIRE(actorInstantiate.payload[luaEndOffset + 1] == 0, "login director self player script bind should zero payload after params");
}

TEST_CASE("First self spawn uses the wake position", "[map][player-spawn]")
{
    bahamut::map::PlayerSpawnContext context;
    context.spawnType = bahamut::protocol::map::kSetActorPositionSpawnTypeWarp2;

    bahamut::map::PlayerSpawnPlan plan =
        bahamut::map::BuildInitialSelfPlayerSpawnPlan(MakeCharacter(), context);
    BAHAMUT_REQUIRE(plan.Succeeded(), "first self spawn position should build");
    BAHAMUT_REQUIRE(plan.entries.size() == 23, "first self spawn position should keep entry order");
    BAHAMUT_REQUIRE(plan.entries[10].kind == bahamut::map::PlayerSpawnEntryKind::SetActorPositionPacket, "first self spawn position should keep position packet slot");
    BAHAMUT_REQUIRE(plan.entries[10].packet.has_value(), "first self spawn position should materialize SetActorPosition");

    const bahamut::protocol::SubPacket& position = *plan.entries[10].packet;
    BAHAMUT_REQUIRE(ReadUInt32At(position, 4) == 0xFFFFFFFF, "first self spawn should use the self actor-id sentinel");
    BAHAMUT_REQUIRE(ReadUInt16At(position, 0x24) == bahamut::protocol::map::kSetActorPositionSpawnTypePlayerWake, "first self spawn should force player-wake spawn type");
    BAHAMUT_REQUIRE(ReadUInt16At(position, 0x26) == 1, "first self spawn should set zoning-player flag");
}

TEST_CASE("Later self spawn uses the transfer position", "[map][player-spawn]")
{
    bahamut::map::PlayerSpawnContext context;
    context.spawnType        = bahamut::protocol::map::kSetActorPositionSpawnTypeWarp2;
    context.isFirstSelfSpawn = false;

    bahamut::map::PlayerSpawnPlan plan =
        bahamut::map::BuildInitialSelfPlayerSpawnPlan(MakeCharacter(), context);
    BAHAMUT_REQUIRE(plan.Succeeded(), "later self spawn position should build");
    BAHAMUT_REQUIRE(plan.entries.size() == 23, "later self spawn position should keep entry order");
    BAHAMUT_REQUIRE(plan.entries[10].kind == bahamut::map::PlayerSpawnEntryKind::SetActorPositionPacket, "later self spawn position should keep position packet slot");
    BAHAMUT_REQUIRE(plan.entries[10].packet.has_value(), "later self spawn position should materialize SetActorPosition");

    const bahamut::protocol::SubPacket& position = *plan.entries[10].packet;
    BAHAMUT_REQUIRE(ReadUInt32At(position, 4) == 0xFFFFFFFF, "later self spawn should use actor-id field 0xFFFFFFFF");
    BAHAMUT_REQUIRE(ReadUInt16At(position, 0x24) == context.spawnType, "later self spawn should write requested spawn type");
    BAHAMUT_REQUIRE(ReadUInt16At(position, 0x26) == 1, "later self spawn should set zoning-player flag");
}

TEST_CASE("Initial self spawn builds conditional player-related packets", "[map][player-spawn]")
{
    bahamut::map::CharacterCore character = MakeCharacter();
    character.gcCurrent                   = 1;
    character.gcRankLimsa                 = 2;
    character.gcRankGridania              = 3;
    character.gcRankUldah                 = 4;
    character.currentTitle                = 99;
    character.parameters.mainSkill        = bahamut::ClassId::Thm;
    character.currentJob                  = bahamut::ClassId::Thm;
    character.achievementPoints           = 1234;
    character.chocobo.hasChocobo          = true;
    character.chocobo.chocoboName         = "Boko";
    character.chocobo.hasGoobbue          = true;
    bahamut::map::CharacterStatusEffect statusEffect;
    statusEffect.statusId = 223129;
    character.statusEffects.push_back(statusEffect);
    bahamut::map::AchievementSummary summary;
    summary.latestAchievementIds   = { 101, 202 };
    summary.completedPacketOffsets = { 0, 7 };

    bahamut::map::PlayerSpawnPlan plan =
        bahamut::map::BuildInitialSelfPlayerSpawnPlan(character, &summary);
    BAHAMUT_REQUIRE(plan.Succeeded(), "conditional player related spawn packets should build");
    BAHAMUT_REQUIRE(plan.entries.size() == 30, "conditional player related spawn should keep entry order");

    const bahamut::protocol::SubPacket& initStatus            = *plan.entries[16].packet;
    const bahamut::protocol::SubPacket& currentJob            = *plan.entries[19].packet;
    const bahamut::protocol::SubPacket& grandCompany          = *plan.entries[20].packet;
    const bahamut::protocol::SubPacket& playerTitle           = *plan.entries[21].packet;
    const bahamut::protocol::SubPacket& specialEventWork      = *plan.entries[22].packet;
    const bahamut::protocol::SubPacket& chocoboName           = *plan.entries[23].packet;
    const bahamut::protocol::SubPacket& hasChocobo            = *plan.entries[24].packet;
    const bahamut::protocol::SubPacket& hasGoobbue            = *plan.entries[25].packet;
    const bahamut::protocol::SubPacket& achievementPoints     = *plan.entries[26].packet;
    const bahamut::protocol::SubPacket& latestAchievements    = *plan.entries[27].packet;
    const bahamut::protocol::SubPacket& completedAchievements = *plan.entries[28].packet;

    BAHAMUT_REQUIRE(plan.entries[19].kind == bahamut::map::PlayerSpawnEntryKind::SetCurrentJobPacket, "conditional player related spawn should add Grand Company first");
    BAHAMUT_REQUIRE(plan.entries[20].kind == bahamut::map::PlayerSpawnEntryKind::SetGrandCompanyPacket, "conditional player related spawn should add Grand Company after current job");
    BAHAMUT_REQUIRE(plan.entries[21].kind == bahamut::map::PlayerSpawnEntryKind::SetPlayerTitlePacket, "conditional player related spawn should add title after Grand Company");
    BAHAMUT_REQUIRE(plan.entries[22].kind == bahamut::map::PlayerSpawnEntryKind::SetSpecialEventWorkPacket, "conditional player related spawn should keep special event work after title");
    BAHAMUT_REQUIRE(plan.entries[23].kind == bahamut::map::PlayerSpawnEntryKind::SetChocoboNamePacket, "conditional player related spawn should add chocobo name before ownership flag");
    BAHAMUT_REQUIRE(plan.entries[24].kind == bahamut::map::PlayerSpawnEntryKind::SetHasChocoboPacket, "conditional player related spawn should add chocobo ownership flag");
    BAHAMUT_REQUIRE(plan.entries[25].kind == bahamut::map::PlayerSpawnEntryKind::SetHasGoobbuePacket, "conditional player related spawn should add goobbue ownership flag");
    BAHAMUT_REQUIRE(plan.entries[26].kind == bahamut::map::PlayerSpawnEntryKind::SetAchievementPointsPacket, "conditional player related spawn should add achievement points");
    BAHAMUT_REQUIRE(plan.entries[27].kind == bahamut::map::PlayerSpawnEntryKind::SetLatestAchievementsPacket, "conditional player related spawn should add latest achievements");
    BAHAMUT_REQUIRE(plan.entries[28].kind == bahamut::map::PlayerSpawnEntryKind::SetCompletedAchievementsPacket, "conditional player related spawn should add completed achievements");
    BAHAMUT_REQUIRE((plan.entries[29].kind == bahamut::map::PlayerSpawnEntryKind::ActorInstantiatePacket && plan.entries[29].packet.has_value()), "conditional player related spawn should materialize script bind packet");
    BAHAMUT_REQUIRE(HasOpcode(initStatus, bahamut::protocol::MapServerOpcode::SetActorStatusAll), "conditional player related spawn should build SetActorStatusAll");
    BAHAMUT_REQUIRE(ReadUInt16At(initStatus, 0) == 23129, "conditional player related spawn should write client status id");
    BAHAMUT_REQUIRE(HasOpcode(grandCompany, bahamut::protocol::MapServerOpcode::SetGrandCompany), "conditional player related spawn should build SetGrandCompany");
    BAHAMUT_REQUIRE((grandCompany.payload[0] == 1 && grandCompany.payload[1] == 2 && grandCompany.payload[2] == 3 && grandCompany.payload[3] == 4), "conditional player related spawn should write Grand Company fields");
    BAHAMUT_REQUIRE(HasOpcode(playerTitle, bahamut::protocol::MapServerOpcode::SetPlayerTitle), "conditional player related spawn should build SetPlayerTitle");
    BAHAMUT_REQUIRE(ReadUInt32At(playerTitle, 0) == 99, "conditional player related spawn should write title id");
    BAHAMUT_REQUIRE(HasOpcode(currentJob, bahamut::protocol::MapServerOpcode::SetCurrentJob), "conditional player related spawn should build SetCurrentJob");
    BAHAMUT_REQUIRE(ReadUInt32At(currentJob, 0) == 22, "conditional player related spawn should write current job");
    BAHAMUT_REQUIRE(HasOpcode(specialEventWork, bahamut::protocol::MapServerOpcode::SetSpecialEventWork), "conditional player related spawn should build SetSpecialEventWork");
    BAHAMUT_REQUIRE(HasOpcode(chocoboName, bahamut::protocol::MapServerOpcode::SetChocoboName), "conditional player related spawn should build SetChocoboName");
    BAHAMUT_REQUIRE(PayloadMatchesString(chocoboName, 0, "Boko"), "conditional player related spawn should write chocobo name");
    BAHAMUT_REQUIRE(HasOpcode(hasChocobo, bahamut::protocol::MapServerOpcode::SetHasChocobo), "conditional player related spawn should build SetHasChocobo");
    BAHAMUT_REQUIRE(hasChocobo.payload[0] == 1, "conditional player related spawn should write chocobo flag");
    BAHAMUT_REQUIRE(HasOpcode(hasGoobbue, bahamut::protocol::MapServerOpcode::VehicleGrade), "conditional player related spawn should build SetHasGoobbue");
    BAHAMUT_REQUIRE(hasGoobbue.payload[0] == 1, "conditional player related spawn should write goobbue flag");
    BAHAMUT_REQUIRE(HasOpcode(achievementPoints, bahamut::protocol::MapServerOpcode::SetAchievementPoints), "conditional player related spawn should build SetAchievementPoints");
    BAHAMUT_REQUIRE(ReadUInt32At(achievementPoints, 0) == 1234, "conditional player related spawn should write achievement points");
    BAHAMUT_REQUIRE(HasOpcode(latestAchievements, bahamut::protocol::MapServerOpcode::SetLatestAchievements), "conditional player related spawn should build SetLatestAchievements");
    BAHAMUT_REQUIRE((ReadUInt32At(latestAchievements, 0) == 101 && ReadUInt32At(latestAchievements, 4) == 202), "conditional player related spawn should write latest achievements");
    BAHAMUT_REQUIRE(HasOpcode(completedAchievements, bahamut::protocol::MapServerOpcode::SetCompletedAchievements), "conditional player related spawn should build SetCompletedAchievements");
    BAHAMUT_REQUIRE(completedAchievements.payload[0] == 0x81, "conditional player related spawn should write completed achievement flags");
}

TEST_CASE("Initial self spawn does not treat the main skill as the current job", "[map][player-spawn]")
{
    bahamut::map::CharacterCore character = MakeCharacter();
    character.parameters.mainSkill        = bahamut::ClassId::Thm;
    character.parameters.mainSkillLevel   = 17;

    bahamut::map::PlayerSpawnPlan plan =
        bahamut::map::BuildInitialSelfPlayerSpawnPlan(character);

    BAHAMUT_REQUIRE(plan.Succeeded(), "class-only player related spawn packets should build");
    BAHAMUT_REQUIRE(plan.entries.size() == 23, "class-only player related spawn should keep base entry count");
    BAHAMUT_REQUIRE(!HasEntryKind(plan, bahamut::map::PlayerSpawnEntryKind::SetCurrentJobPacket), "class-only player related spawn should not emit SetCurrentJob");
}

TEST_CASE("Initial self spawn rejects an invalid status effect id", "[map][player-spawn]")
{
    bahamut::map::CharacterCore         character = MakeCharacter();
    bahamut::map::CharacterStatusEffect statusEffect;
    statusEffect.statusId = 55;
    character.statusEffects.push_back(statusEffect);

    bahamut::map::PlayerSpawnPlan plan = bahamut::map::BuildInitialSelfPlayerSpawnPlan(character);

    BAHAMUT_REQUIRE(!plan.Succeeded(), "initial self player spawn should reject raw status ids");
    BAHAMUT_REQUIRE(plan.error == bahamut::map::SpawnPlanError::PacketBuildFailed, "invalid status ids should fail packet planning");
}

TEST_CASE("Initial self spawn builds the current chocobo mount packet", "[map][player-spawn]")
{
    bahamut::map::CharacterCore character = MakeCharacter();
    character.chocobo.mountState          = bahamut::map::kCharacterMountStateChocobo;
    character.chocobo.chocoboAppearance   = 7;
    character.chocobo.rentalExpireTime    = 0x12345678;
    character.chocobo.rentalMinLeft       = 9;

    bahamut::map::PlayerSpawnPlan plan =
        bahamut::map::BuildInitialSelfPlayerSpawnPlan(character);
    BAHAMUT_REQUIRE(plan.Succeeded(), "current chocobo mount spawn should build");
    BAHAMUT_REQUIRE(plan.entries.size() == 24, "current chocobo mount spawn should add one packet");
    BAHAMUT_REQUIRE(plan.entries[22].kind == bahamut::map::PlayerSpawnEntryKind::SetCurrentMountChocoboPacket, "current chocobo mount spawn should come after achievements");
    BAHAMUT_REQUIRE(plan.entries[23].kind == bahamut::map::PlayerSpawnEntryKind::ActorInstantiatePacket, "current chocobo mount spawn should keep script bind last");

    const bahamut::protocol::SubPacket& mount = *plan.entries[22].packet;
    BAHAMUT_REQUIRE(HasOpcode(mount, bahamut::protocol::MapServerOpcode::ChocoboGrade), "current chocobo mount spawn should build SetCurrentMountChocobo");
    BAHAMUT_REQUIRE(ReadUInt32At(mount, 0) == 0x12345678, "current chocobo mount spawn should write rental expiry");
    BAHAMUT_REQUIRE(mount.payload[4] == 9, "current chocobo mount spawn should write rental minutes left");
    BAHAMUT_REQUIRE(mount.payload[5] == 7, "current chocobo mount spawn should write chocobo appearance");
}

TEST_CASE("Initial self spawn counts down a running chocobo rental", "[map][player-spawn]")
{
    const auto now = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                                    std::chrono::system_clock::now().time_since_epoch())
                                                    .count());

    bahamut::map::CharacterCore character = MakeCharacter();
    character.chocobo.mountState          = bahamut::map::kCharacterMountStateChocobo;
    character.chocobo.rentalExpireTime    = now + 90U;
    character.chocobo.rentalMinLeft       = 10;

    bahamut::map::PlayerSpawnPlan plan =
        bahamut::map::BuildInitialSelfPlayerSpawnPlan(character);
    BAHAMUT_REQUIRE(plan.Succeeded(), "rented chocobo spawn should build");
    BAHAMUT_REQUIRE(plan.entries[22].kind == bahamut::map::PlayerSpawnEntryKind::SetCurrentMountChocoboPacket, "rented chocobo spawn should carry the mount packet");

    const bahamut::protocol::SubPacket& mount = *plan.entries[22].packet;
    BAHAMUT_REQUIRE(ReadUInt32At(mount, 0) == now + 90U, "rented chocobo spawn should keep the rental expiry");
    BAHAMUT_REQUIRE(mount.payload[4] == 2, "rented chocobo spawn should write the minutes left at zone-in");
}

TEST_CASE("Initial self spawn leaves a rental to mount through its grade packet", "[map][player-spawn]")
{
    const auto now = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                                    std::chrono::system_clock::now().time_since_epoch())
                                                    .count());

    for (const bool rental : { true, false })
    {
        bahamut::map::CharacterCore character = MakeCharacter();
        character.actorState                  = bahamut::protocol::map::kSetActorStateMounted;
        character.chocobo.mountState          = bahamut::map::kCharacterMountStateChocobo;
        character.chocobo.rentalExpireTime    = rental ? now + 90U : 0U;

        bahamut::map::PlayerSpawnPlan plan =
            bahamut::map::BuildInitialSelfPlayerSpawnPlan(character);
        BAHAMUT_REQUIRE(plan.Succeeded(), "mounted spawn should build");
        const auto state = std::find_if(plan.entries.begin(), plan.entries.end(), [](const auto& entry)
                                        {
                                            return entry.kind == bahamut::map::PlayerSpawnEntryKind::SetActorStatePacket;
                                        });
        BAHAMUT_REQUIRE(state != plan.entries.end(), "mounted spawn should publish a main state");
        CHECK(ReadUInt32At(*state->packet, 0) ==
              (rental ? bahamut::protocol::map::kSetActorStatePassive : bahamut::protocol::map::kSetActorStateMounted));
    }
}

TEST_CASE("Initial self spawn builds the current Goobbue mount packet", "[map][player-spawn]")
{
    bahamut::map::CharacterCore character = MakeCharacter();
    character.chocobo.mountState          = bahamut::map::kCharacterMountStateGoobbue;

    bahamut::map::PlayerSpawnPlan plan =
        bahamut::map::BuildInitialSelfPlayerSpawnPlan(character);
    BAHAMUT_REQUIRE(plan.Succeeded(), "current goobbue mount spawn should build");
    BAHAMUT_REQUIRE(plan.entries.size() == 24, "current goobbue mount spawn should add one packet");
    BAHAMUT_REQUIRE(plan.entries[22].kind == bahamut::map::PlayerSpawnEntryKind::SetCurrentMountGoobbuePacket, "current goobbue mount spawn should come after achievements");
    BAHAMUT_REQUIRE(plan.entries[23].kind == bahamut::map::PlayerSpawnEntryKind::ActorInstantiatePacket, "current goobbue mount spawn should keep script bind last");

    const bahamut::protocol::SubPacket& mount = *plan.entries[22].packet;
    BAHAMUT_REQUIRE(HasOpcode(mount, bahamut::protocol::MapServerOpcode::SetCurrentMountGoobbue), "current goobbue mount spawn should build SetCurrentMountGoobbue");
    BAHAMUT_REQUIRE(mount.payload[0] == 1, "current goobbue mount spawn should write goobbue appearance id");
}

TEST_CASE("Initial self spawn builds inn packets when requested", "[map][player-spawn]")
{
    bahamut::map::CharacterCore character = MakeCharacter();
    // A row without the companion defaults can still carry an empty nickname,
    // and that is the only case the placeholder name covers.
    character.companion.nickname.clear();
    bahamut::map::PlayerSpawnContext context;
    context.isInn = true;

    bahamut::map::PlayerSpawnPlan plan =
        bahamut::map::BuildInitialSelfPlayerSpawnPlan(character, context);
    BAHAMUT_REQUIRE(plan.Succeeded(), "inn player spawn should build");
    BAHAMUT_REQUIRE(plan.entries.size() == 25, "inn player spawn should add cutscene and dream packets");
    BAHAMUT_REQUIRE(PacketEntryCount(plan) == 25, "inn player spawn should materialize known packets");
    BAHAMUT_REQUIRE(DeferredEntryCount(plan) == 0, "inn player spawn should have no player-related deferred tail");
    BAHAMUT_REQUIRE(plan.entries[22].kind == bahamut::map::PlayerSpawnEntryKind::SetCutsceneBookPacket, "inn player spawn should add cutscene book before dream");
    BAHAMUT_REQUIRE(plan.entries[23].kind == bahamut::map::PlayerSpawnEntryKind::SetPlayerDreamPacket, "inn player spawn should add player dream before script bind");
    BAHAMUT_REQUIRE(plan.entries[24].kind == bahamut::map::PlayerSpawnEntryKind::ActorInstantiatePacket, "inn player spawn should keep script bind last");

    const bahamut::protocol::SubPacket& cutsceneBook = *plan.entries[22].packet;
    const bahamut::protocol::SubPacket& playerDream  = *plan.entries[23].packet;
    BAHAMUT_REQUIRE(HasOpcode(cutsceneBook, bahamut::protocol::MapServerOpcode::SetCutsceneBook), "inn player spawn should build SetCutsceneBook");
    BAHAMUT_REQUIRE(std::all_of(cutsceneBook.payload.begin(), cutsceneBook.payload.begin() + 4, [](std::uint8_t byte)
                                {
                                    return byte == 0;
                                }),
                    "inn player spawn should leave special completions disabled");
    BAHAMUT_REQUIRE(std::all_of(cutsceneBook.payload.begin() + 8, cutsceneBook.payload.begin() + 265, [](std::uint8_t byte)
                                {
                                    return byte == 0;
                                }),
                    "inn player spawn without completed quests should leave all replay flags disabled");
    BAHAMUT_REQUIRE(PayloadMatchesString(cutsceneBook, bahamut::protocol::map::kSetCutsceneBookNpcNameOffset, "<Path Companion>"), "inn player spawn should fall back to the path companion name");
    BAHAMUT_REQUIRE((cutsceneBook.payload[4] == 1 && cutsceneBook.payload[6] == 1 && cutsceneBook.payload[7] == 1), "inn player spawn without a companion should ship the companion defaults");
    BAHAMUT_REQUIRE(HasOpcode(playerDream, bahamut::protocol::MapServerOpcode::SetPlayerDream), "inn player spawn should build SetPlayerDream");
    BAHAMUT_REQUIRE((playerDream.payload[0] == 0x16 && playerDream.payload[1] == 3), "inn player spawn should write dream id and Limsa inn code");
}

TEST_CASE("Inn replay flags include only completed quests", "[map][player-spawn]")
{
    bahamut::map::CharacterCore character = MakeCharacter();
    character.completedQuests             = { 110000, 110001, 110008, 110009, 110820, 110821, 112048, 112049, 11082005, 11082006, 11082007, 110001 };
    bahamut::map::CharacterScenarioQuest activeQuest;
    activeQuest.questId = 110002;
    character.scenarioQuests.push_back(activeQuest);
    bahamut::map::PlayerSpawnContext context;
    context.isInn = true;

    const bahamut::map::PlayerSpawnPlan plan =
        bahamut::map::BuildInitialSelfPlayerSpawnPlan(character, context);
    REQUIRE(plan.Succeeded());
    REQUIRE(plan.entries[22].kind == bahamut::map::PlayerSpawnEntryKind::SetCutsceneBookPacket);
    REQUIRE(plan.entries[22].packet.has_value());
    const auto& payload = plan.entries[22].packet->payload;
    for (std::size_t offset = 0; offset < 4; ++offset)
    {
        CHECK(payload[offset] == 0);
    }
    CHECK(payload[8] == 0);
    // Literal bytes decode to keys 110001, 110008, 110009, 110821, and 112048.
    for (std::size_t offset = 9; offset < 265; ++offset)
    {
        const std::uint8_t expected = offset == 9 ? 0x81 : offset == 10 ? 0x01
                                                       : offset == 111  ? 0x10
                                                       : offset == 264  ? 0x80
                                                                        : 0;
        CHECK(payload[offset] == expected);
    }
}

TEST_CASE("Inn replay flags unlock all except special rows", "[map][player-spawn]")
{
    bahamut::map::CharacterCore      character = MakeCharacter();
    bahamut::map::PlayerSpawnContext context;
    context.isInn              = true;
    context.unlockAllCutscenes = true;

    const bahamut::map::PlayerSpawnPlan plan =
        bahamut::map::BuildInitialSelfPlayerSpawnPlan(character, context);
    REQUIRE(plan.Succeeded());
    REQUIRE(plan.entries[22].kind == bahamut::map::PlayerSpawnEntryKind::SetCutsceneBookPacket);
    REQUIRE(plan.entries[22].packet.has_value());
    const auto& payload = plan.entries[22].packet->payload;
    for (std::size_t offset = 0; offset < 4; ++offset)
    {
        CHECK(payload[offset] == 0);
    }
    CHECK(payload[8] == 0);
    // Every key 110001..112048 is set except 110820 (byte 111, bit 3), whose special rows keep their own unlocks.
    for (std::size_t offset = 9; offset < 265; ++offset)
    {
        CHECK(payload[offset] == (offset == 111 ? 0xF7 : 0xFF));
    }
}

// The cutscene book is where a named companion reaches the client, so the inn
// plan reads it from the character rather than from constants.
TEST_CASE("Initial self spawn writes the stored companion into the cutscene book", "[map][player-spawn]")
{
    bahamut::map::CharacterCore character = MakeCharacter();
    character.companion.skin              = 5;
    character.companion.personality       = 3;
    character.companion.coordinate        = 1;
    character.companion.nickname          = "Momo";
    bahamut::map::PlayerSpawnContext context;
    context.isInn = true;

    bahamut::map::PlayerSpawnPlan plan =
        bahamut::map::BuildInitialSelfPlayerSpawnPlan(character, context);
    BAHAMUT_REQUIRE(plan.Succeeded(), "inn player spawn with a companion should build");
    BAHAMUT_REQUIRE(plan.entries.size() == 25, "inn player spawn with a companion should add cutscene and dream packets");
    BAHAMUT_REQUIRE(plan.entries[22].kind == bahamut::map::PlayerSpawnEntryKind::SetCutsceneBookPacket, "inn player spawn with a companion should add the cutscene book");

    const bahamut::protocol::SubPacket& cutsceneBook = *plan.entries[22].packet;
    BAHAMUT_REQUIRE((ReadUInt16At(cutsceneBook, 4).has_value() && *ReadUInt16At(cutsceneBook, 4) == 5), "inn player spawn should write the stored companion skin");
    BAHAMUT_REQUIRE(cutsceneBook.payload[6] == 3, "inn player spawn should write the stored companion personality");
    BAHAMUT_REQUIRE(cutsceneBook.payload[7] == 1, "inn player spawn should write the stored companion coordinate");
    BAHAMUT_REQUIRE(PayloadMatchesString(cutsceneBook, bahamut::protocol::map::kSetCutsceneBookNpcNameOffset, "Momo"), "inn player spawn should write the stored companion nickname");
}

TEST_CASE("Peer spawn plan preserves order", "[map][player-spawn]")
{
    bahamut::map::PeerPlayerSpawnContext context;
    bahamut::map::PlayerSpawnPlan        plan =
        bahamut::map::BuildPeerPlayerSpawnPlan(MakeCharacter(), context);

    const std::vector<bahamut::map::PlayerSpawnEntryKind> expectedOrder = {
        bahamut::map::PlayerSpawnEntryKind::AddActorPacket,
        bahamut::map::PlayerSpawnEntryKind::SetActorSpeedPacket,
        bahamut::map::PlayerSpawnEntryKind::SetActorPositionPacket,
        bahamut::map::PlayerSpawnEntryKind::AppearancePacket,
        bahamut::map::PlayerSpawnEntryKind::SetDisplayNamePacket,
        bahamut::map::PlayerSpawnEntryKind::Unknown0xFPacket,
        bahamut::map::PlayerSpawnEntryKind::SetActorStatePacket,
        bahamut::map::PlayerSpawnEntryKind::SubStatPacket,
        bahamut::map::PlayerSpawnEntryKind::InitStatusPacket,
        bahamut::map::PlayerSpawnEntryKind::ChangeActorExtraStatPacket,
        bahamut::map::PlayerSpawnEntryKind::SetActorIsZoningPacket,
        bahamut::map::PlayerSpawnEntryKind::ActorInstantiatePacket
    };

    BAHAMUT_REQUIRE(plan.Succeeded(), "peer player spawn plan should succeed");
    BAHAMUT_REQUIRE(plan.entries.size() == expectedOrder.size(), "peer player spawn plan should preserve entry count");

    for (std::size_t index = 0; index < expectedOrder.size(); ++index)
    {
        BAHAMUT_REQUIRE(plan.entries[index].kind == expectedOrder[index], "peer player spawn plan should preserve order");
        BAHAMUT_REQUIRE(plan.entries[index].HasPacket(), "peer player spawn plan should materialize every entry");
    }
}

TEST_CASE("Peer spawn sends the current net status", "[map][player-spawn]")
{
    // A player who drops while observed keeps the ring for observers who arrive later.
    bahamut::map::PeerPlayerSpawnContext context;
    context.netStatus                   = bahamut::protocol::map::kSetActorIconDisconnecting;
    bahamut::map::PlayerSpawnPlan plan  = bahamut::map::BuildPeerPlayerSpawnPlan(MakeCharacter(), context);
    const auto                    entry = std::find_if(
        plan.entries.begin(),
        plan.entries.end(),
        [](const bahamut::map::PlayerSpawnEntry& candidate)
        {
            return candidate.kind == bahamut::map::PlayerSpawnEntryKind::ChangeActorExtraStatPacket;
        });

    BAHAMUT_REQUIRE(plan.Succeeded(), "peer spawn with a status word should build");
    BAHAMUT_REQUIRE((entry != plan.entries.end() && entry->packet.has_value()), "peer spawn should build ChangeActorExtraStat");
    BAHAMUT_REQUIRE(ReadUInt32At(*entry->packet, 0) == bahamut::protocol::map::kSetActorIconDisconnecting, "peer spawn should send the observed player's status word");
}

TEST_CASE("Self spawn sends the current net status", "[map][player-spawn]")
{
    // A zone change respawns the player, which must not clear their own status word.
    bahamut::map::PlayerSpawnContext context;
    context.netStatus                   = bahamut::protocol::map::kSetActorIconGm;
    bahamut::map::PlayerSpawnPlan plan  = bahamut::map::BuildInitialSelfPlayerSpawnPlan(MakeCharacter(), context);
    const auto                    entry = std::find_if(
        plan.entries.begin(),
        plan.entries.end(),
        [](const bahamut::map::PlayerSpawnEntry& candidate)
        {
            return candidate.kind == bahamut::map::PlayerSpawnEntryKind::ChangeActorExtraStatPacket;
        });

    BAHAMUT_REQUIRE(plan.Succeeded(), "self spawn with a status word should build");
    BAHAMUT_REQUIRE((entry != plan.entries.end() && entry->packet.has_value()), "self spawn should build ChangeActorExtraStat");
    BAHAMUT_REQUIRE(ReadUInt32At(*entry->packet, 0) == bahamut::protocol::map::kSetActorIconGm, "self spawn should send the player's status word");
}

TEST_CASE("Peer spawn position targets the zero wake type and not zoning", "[map][player-spawn]")
{
    bahamut::map::PeerPlayerSpawnContext context;
    bahamut::map::PlayerSpawnPlan        plan =
        bahamut::map::BuildPeerPlayerSpawnPlan(MakeCharacter(), context);

    BAHAMUT_REQUIRE(plan.Succeeded(), "peer spawn position should build");
    BAHAMUT_REQUIRE(plan.entries.size() > 2, "peer spawn position should keep entry order");
    BAHAMUT_REQUIRE(plan.entries[2].kind == bahamut::map::PlayerSpawnEntryKind::SetActorPositionPacket, "peer spawn position should keep position packet slot");
    BAHAMUT_REQUIRE(plan.entries[2].packet.has_value(), "peer spawn position should materialize SetActorPosition");

    const bahamut::protocol::SubPacket& position = *plan.entries[2].packet;
    BAHAMUT_REQUIRE(ReadUInt32At(position, 4) == 0, "peer spawn position should use target field 0");
    BAHAMUT_REQUIRE(ReadUInt16At(position, 0x24) == bahamut::protocol::map::kSetActorPositionSpawnTypePlayerWake, "peer spawn position should use the context spawn type");
    BAHAMUT_REQUIRE(ReadUInt16At(position, 0x26) == 0, "peer spawn position should not set the zoning-player flag");
}

TEST_CASE("Peer spawn builds the peer script bind packet", "[map][player-spawn]")
{
    constexpr std::size_t  kObjectNameOffset = 0x04;
    constexpr std::size_t  kClassNameOffset  = 0x24;
    constexpr std::size_t  kInitParamsOffset = 0x44;
    const std::string_view scriptPath        = "/Chara/Player/Player_work";
    const std::string_view className         = "Player";

    bahamut::map::CharacterCore   character = MakeCharacter();
    bahamut::map::PlayerSpawnPlan plan =
        bahamut::map::BuildPeerPlayerSpawnPlan(character, bahamut::map::PeerPlayerSpawnContext{});
    BAHAMUT_REQUIRE(plan.Succeeded(), "peer script bind should build");
    BAHAMUT_REQUIRE(plan.entries.size() == 12, "peer script bind should keep entry order");
    BAHAMUT_REQUIRE(plan.entries[11].kind == bahamut::map::PlayerSpawnEntryKind::ActorInstantiatePacket, "peer script bind should keep script bind last");
    BAHAMUT_REQUIRE(plan.entries[11].packet.has_value(), "peer script bind should materialize ActorInstantiate");

    const bahamut::protocol::SubPacket& actorInstantiate  = *plan.entries[11].packet;
    const std::string                   expectedName      = bahamut::map::BuildPlayerActorName(character.id);
    std::size_t                         cursor            = kInitParamsOffset;
    const std::vector<std::uint8_t>     expectedPeerFlags = {
        0x04,
        0x04,
        0x04,
        0x04,
        0x04,
        0x03
    };

    BAHAMUT_REQUIRE(HasOpcode(actorInstantiate, bahamut::protocol::MapServerOpcode::ActorInstantiate), "peer script bind should use ActorInstantiate opcode");
    BAHAMUT_REQUIRE(PayloadMatchesString(actorInstantiate, kObjectNameOffset, expectedName), "peer script bind should use actor name");
    BAHAMUT_REQUIRE(PayloadMatchesString(actorInstantiate, kClassNameOffset, className), "peer script bind should use Player class");
    BAHAMUT_REQUIRE(actorInstantiate.payload[cursor] == 0x02, "peer script bind should start Lua params with script path string");
    BAHAMUT_REQUIRE(PayloadMatchesString(actorInstantiate, cursor + 1, scriptPath), "peer script bind should write Player_work path");
    BAHAMUT_REQUIRE(actorInstantiate.payload[cursor + 1 + scriptPath.size()] == 0, "peer script bind should null terminate Player_work path");

    cursor += 1 + scriptPath.size() + 1;
    const std::size_t endOffset = cursor + expectedPeerFlags.size();

    BAHAMUT_REQUIRE(PayloadMatchesBytes(actorInstantiate, cursor, expectedPeerFlags), "peer script bind should encode five false flags then true");
    BAHAMUT_REQUIRE(actorInstantiate.payload[endOffset] == bahamut::protocol::game::support::LUA_PARAM_END, "peer script bind should terminate Lua params");
    BAHAMUT_REQUIRE(actorInstantiate.payload[endOffset + 1] == 0, "peer script bind should zero payload after params");
}

TEST_CASE("Peer spawn builds conditional description packets", "[map][player-spawn]")
{
    bahamut::map::CharacterCore character = MakeCharacter();
    character.currentJob                  = bahamut::ClassId::Thm;
    character.gcCurrent                   = 1;
    character.gcRankLimsa                 = 2;
    character.gcRankGridania              = 3;
    character.gcRankUldah                 = 4;
    character.currentTitle                = 99;
    character.chocobo.mountState          = bahamut::map::kCharacterMountStateChocobo;

    bahamut::map::PlayerSpawnPlan plan =
        bahamut::map::BuildPeerPlayerSpawnPlan(character, bahamut::map::PeerPlayerSpawnContext{});

    BAHAMUT_REQUIRE(plan.Succeeded(), "peer conditional description packets should build");
    BAHAMUT_REQUIRE(HasEntryKind(plan, bahamut::map::PlayerSpawnEntryKind::SetCurrentJobPacket), "peer spawn should include SetCurrentJob when the job is known");
    BAHAMUT_REQUIRE(HasEntryKind(plan, bahamut::map::PlayerSpawnEntryKind::SetGrandCompanyPacket), "peer spawn should include SetGrandCompany when a company is joined");
    BAHAMUT_REQUIRE(HasEntryKind(plan, bahamut::map::PlayerSpawnEntryKind::SetPlayerTitlePacket), "peer spawn should include SetPlayerTitle when a title is set");
    BAHAMUT_REQUIRE(HasEntryKind(plan, bahamut::map::PlayerSpawnEntryKind::SetCurrentMountChocoboPacket), "peer spawn should include the current chocobo mount packet");
    BAHAMUT_REQUIRE(!HasEntryKind(plan, bahamut::map::PlayerSpawnEntryKind::SetSpecialEventWorkPacket), "peer spawn should never include SetSpecialEventWork");
    BAHAMUT_REQUIRE(!HasEntryKind(plan, bahamut::map::PlayerSpawnEntryKind::SetAchievementPointsPacket), "peer spawn should never include achievement point packets");
    BAHAMUT_REQUIRE(!HasEntryKind(plan, bahamut::map::PlayerSpawnEntryKind::SetLatestAchievementsPacket), "peer spawn should never include latest achievement packets");
    BAHAMUT_REQUIRE(!HasEntryKind(plan, bahamut::map::PlayerSpawnEntryKind::SetCompletedAchievementsPacket), "peer spawn should never include completed achievement packets");
    BAHAMUT_REQUIRE(!HasEntryKind(plan, bahamut::map::PlayerSpawnEntryKind::SetChocoboNamePacket), "peer spawn should never include SetChocoboName");
    BAHAMUT_REQUIRE(!HasEntryKind(plan, bahamut::map::PlayerSpawnEntryKind::SetCutsceneBookPacket), "peer spawn should never include SetCutsceneBook");
    BAHAMUT_REQUIRE(!HasEntryKind(plan, bahamut::map::PlayerSpawnEntryKind::SetPlayerDreamPacket), "peer spawn should never include SetPlayerDream");
}

} // namespace

TEST_CASE("Recruit spawn publishes all ranks without allegiance", "[map][grandcompany][player-spawn]")
{
    auto character           = MakeCharacter();
    character.gcRankLimsa    = 127U;
    character.gcRankGridania = 127U;
    character.gcRankUldah    = 127U;
    const auto self          = bahamut::map::BuildInitialSelfPlayerSpawnPlan(character);
    const auto peer          = bahamut::map::BuildPeerPlayerSpawnPlan(character, {});
    for (const auto* plan : { &self, &peer })
    {
        REQUIRE(plan->Succeeded());
        const auto entry = std::find_if(plan->entries.begin(), plan->entries.end(), [](const auto& value)
                                        {
                                            return value.kind == bahamut::map::PlayerSpawnEntryKind::SetGrandCompanyPacket;
                                        });
        REQUIRE(entry != plan->entries.end());
        REQUIRE(entry->packet);
        const auto& payload = entry->packet->payload;
        REQUIRE(payload.size() >= 4U);
        CHECK(payload[0] == 0U);
        CHECK(payload[1] == 127U);
        CHECK(payload[2] == 127U);
        CHECK(payload[3] == 127U);
    }
}
