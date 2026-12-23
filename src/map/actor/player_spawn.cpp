#include "player_spawn.h"

#include "actor_status_update.h"
#include "protocol/game/s2c/0x000f_unknown_0xf.h"
#include "protocol/game/s2c/0x00ca_add_actor.h"
#include "protocol/game/s2c/0x00cc_actor_instantiate.h"
#include "protocol/game/s2c/0x00ce_set_actor_position.h"
#include "protocol/game/s2c/0x00d0_set_actor_speed.h"
#include "protocol/game/s2c/0x00d6_set_actor_appearance.h"
#include "protocol/game/s2c/0x0132_unknown_0x132.h"
#include "protocol/game/s2c/0x0134_set_actor_state.h"
#include "protocol/game/s2c/0x013d_set_display_name.h"
#include "protocol/game/s2c/0x0144_set_actor_sub_stat.h"
#include "protocol/game/s2c/0x0145_set_actor_icon.h"
#include "protocol/game/s2c/0x017b_change_shadow_actor_flag.h"
#include "protocol/game/s2c/0x0194_set_grand_company.h"
#include "protocol/game/s2c/0x0196_set_special_event_work.h"
#include "protocol/game/s2c/0x0197_chocobo_grade.h"
#include "protocol/game/s2c/0x0198_set_chocobo_name.h"
#include "protocol/game/s2c/0x0199_set_has_chocobo.h"
#include "protocol/game/s2c/0x019a_set_completed_achievements.h"
#include "protocol/game/s2c/0x019b_set_latest_achievements.h"
#include "protocol/game/s2c/0x019c_set_achievement_points.h"
#include "protocol/game/s2c/0x019d_set_player_title.h"
#include "protocol/game/s2c/0x01a0_set_current_mount_goobbue.h"
#include "protocol/game/s2c/0x01a1_vehicle_grade.h"
#include "protocol/game/s2c/0x01a3_set_cutscene_book.h"
#include "protocol/game/s2c/0x01a4_set_current_job.h"
#include "protocol/game/s2c/0x01a7_set_player_dream.h"
#include "protocol/game/support/lua_params.h"

#include <array>
#include <chrono>
#include <iomanip>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace bahamut::map
{
namespace
{

using protocol::game::support::AppendLuaActor;
using protocol::game::support::AppendLuaBoolean;
using protocol::game::support::AppendLuaEnd;
using protocol::game::support::AppendLuaInt32;
using protocol::game::support::AppendLuaString;

inline constexpr std::uint32_t    kSelfSpawnActorIdField   = 0xFFFFFFFF;
inline constexpr double           kInnDistanceLimitSquared = 20.0 * 20.0;
inline constexpr double           kLimsaInnCoordinate      = 0.0;
inline constexpr double           kGridaniaInnCoordinate   = 160.0;
inline constexpr double           kUldahInnCoordinate      = -160.0;
inline constexpr std::string_view kPathCompanionName       = "<Path Companion>";
inline constexpr std::string_view kPlayerScriptClassName   = "Player";
inline constexpr std::string_view kPlayerScriptBindPath    = "/Chara/Player/Player_work";
inline constexpr std::uint8_t     kInnDreamId              = 0x16;

[[nodiscard]] std::uint32_t spawnClockSeconds()
{
    return static_cast<std::uint32_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

struct CommandPalettePacketDefinition
{
    std::uint16_t    number = 0;
    std::string_view function;
};

inline constexpr CommandPalettePacketDefinition kCommandPalettePackets[] = {
    { 0x000B, "commandForced" },
    { 0x000A, "commandDefault" },
    { 0x0006, "commandWeak" },
    { 0x0004, "commandContent" },
    { 0x0006, "commandJudgeMode" },
    { 0x0100, "commandRequest" },
    { 0x0100, "widgetCreate" },
    { 0x0100, "macroRequest" }
};

[[nodiscard]] bool addCommandPaletteEntries(PlayerSpawnPlan& plan, const CharacterCore& character)
{
    for (const CommandPalettePacketDefinition& definition : kCommandPalettePackets)
    {
        if (!AddSpawnPacketEntry(
                plan,
                PlayerSpawnEntryKind::CommandPalettePackets,
                protocol::map::BuildUnknown0x132Packet(
                    character.id,
                    definition.number,
                    definition.function)))
        {
            return false;
        }
    }

    return true;
}

[[nodiscard]] bool addInitStatusEntry(PlayerSpawnPlan& plan, const CharacterCore& character)
{
    return AddSpawnPacketEntry(
        plan,
        PlayerSpawnEntryKind::InitStatusPacket,
        BuildActorStatusSnapshotPacket(character.id, character.statusEffects));
}

[[nodiscard]] std::vector<std::uint8_t> buildSelfPlayerScriptBindInitParams(
    const CharacterCore& character,
    PlayerSpawnContext   context)
{
    std::vector<std::uint8_t> params;
    AppendLuaString(params, kPlayerScriptBindPath);

    if (context.loginDirectorActorId != 0)
    {
        AppendLuaBoolean(params, false);
        AppendLuaBoolean(params, false);
        AppendLuaBoolean(params, true);
        AppendLuaActor(params, context.loginDirectorActorId);
    }
    else
    {
        // Control A is false in all 12 retail self records
        // (xivl-decomp:docs/actor/actor-instantiation-and-self-player.md, Retail records).
        AppendLuaBoolean(params, false);
        AppendLuaBoolean(params, false);
        AppendLuaBoolean(params, false);
    }

    AppendLuaBoolean(params, true);
    AppendLuaInt32(params, 0);
    AppendLuaBoolean(params, false);
    // The words are absolute server times: the client stores them as they are and
    // subtracts its server clock.
    // xivl-decomp:docs/actor/actor-instantiation-and-self-player.md, Stream reads
    // xivl-client-scripts:docs/myplayer-timer-consumers.md
    for (const std::uint32_t timer : character.timers.values)
    {
        AppendLuaInt32(params, static_cast<std::int32_t>(timer));
    }
    AppendLuaBoolean(params, true);
    AppendLuaEnd(params);
    return params;
}

// Non-self viewer parameter list: bind path, five falses, then true. The
// self list's director flags and timer block never ship to a peer.
[[nodiscard]] std::vector<std::uint8_t> buildPeerPlayerScriptBindInitParams()
{
    std::vector<std::uint8_t> params;
    AppendLuaString(params, kPlayerScriptBindPath);
    AppendLuaBoolean(params, false);
    AppendLuaBoolean(params, false);
    AppendLuaBoolean(params, false);
    AppendLuaBoolean(params, false);
    AppendLuaBoolean(params, false);
    AppendLuaBoolean(params, true);
    AppendLuaEnd(params);
    return params;
}

[[nodiscard]] bool addPeerActorInstantiateEntry(
    PlayerSpawnPlan&     plan,
    const CharacterCore& character)
{
    const std::vector<std::uint8_t> initParams = buildPeerPlayerScriptBindInitParams();
    return AddSpawnPacketEntry(
        plan,
        PlayerSpawnEntryKind::ActorInstantiatePacket,
        protocol::map::BuildActorInstantiatePacket(
            character.id,
            BuildPlayerActorName(character.id),
            kPlayerScriptClassName,
            std::span<const std::uint8_t>(initParams)));
}

[[nodiscard]] bool addActorInstantiateEntry(
    PlayerSpawnPlan&     plan,
    const CharacterCore& character,
    PlayerSpawnContext   context)
{
    const std::vector<std::uint8_t> initParams =
        buildSelfPlayerScriptBindInitParams(character, context);
    return AddSpawnPacketEntry(
        plan,
        PlayerSpawnEntryKind::ActorInstantiatePacket,
        protocol::map::BuildActorInstantiatePacket(
            character.id,
            BuildPlayerActorName(character.id),
            kPlayerScriptClassName,
            std::span<const std::uint8_t>(initParams)));
}

[[nodiscard]] bool addCurrentMountEntries(PlayerSpawnPlan& plan, const CharacterCore& character)
{
    if (character.chocobo.mountState == kCharacterMountStateChocobo)
    {
        CharacterChocobo    chocobo    = character.chocobo;
        const std::uint32_t nowSeconds = spawnClockSeconds();
        // An expired rental keeps its stored fields: ExpirePlayerRental owns the dismount.
        if (chocobo.rentalExpireTime > nowSeconds)
        {
            chocobo.RefreshRental(nowSeconds);
        }
        return AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::SetCurrentMountChocoboPacket,
            protocol::map::BuildChocoboGradePacket(
                character.id,
                chocobo.chocoboAppearance.value_or(0),
                chocobo.rentalExpireTime,
                chocobo.rentalMinLeft));
    }

    if (character.chocobo.mountState == kCharacterMountStateGoobbue)
    {
        return AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::SetCurrentMountGoobbuePacket,
            protocol::map::BuildSetCurrentMountGoobbuePacket(character.id, 1));
    }

    return true;
}

[[nodiscard]] bool isWithinInnPoint(
    const CharacterCore& character,
    double               x,
    double               z)
{
    const double deltaX = character.position.x - x;
    const double deltaZ = character.position.z - z;
    return (deltaX * deltaX) + (deltaZ * deltaZ) <= kInnDistanceLimitSquared;
}

[[nodiscard]] std::uint8_t innCode(const CharacterCore& character)
{
    if (isWithinInnPoint(character, kLimsaInnCoordinate, kLimsaInnCoordinate))
    {
        return 3;
    }

    if (isWithinInnPoint(character, kGridaniaInnCoordinate, kGridaniaInnCoordinate))
    {
        return 2;
    }

    if (isWithinInnPoint(character, kUldahInnCoordinate, kUldahInnCoordinate))
    {
        return 1;
    }

    return 0;
}

[[nodiscard]] std::array<bool, protocol::map::kSetCutsceneBookFlagCount> buildInnCutsceneFlags(
    std::span<const std::uint32_t> completedQuests,
    bool                           unlockAll)
{
    std::array<bool, protocol::map::kSetCutsceneBookFlagCount> flags{};
    // xivl-decomp:docs/event/cutscene-replay-state.md, Packed keys: 110001 + 8*b + k.
    constexpr std::uint32_t firstQuestId = 110001;
    if (unlockAll)
    {
        flags.fill(true);
        // 110820's special rows still need their individual unlocks.
        flags[110820 - firstQuestId] = false;
        return flags;
    }
    for (const std::uint32_t questId : completedQuests)
    {
        // The normal selector would expose 110820's special rows without their
        // individual unlocks. xivl-client-scripts:docs/cutscene-replay-skip-contract.md, Inn replay selection.
        if (questId == 110820)
        {
            continue;
        }

        if (questId >= firstQuestId && questId - firstQuestId < flags.size())
        {
            flags[questId - firstQuestId] = true;
        }
    }
    return flags;
}

[[nodiscard]] std::uint16_t selfSpawnType(PlayerSpawnContext context)
{
    return context.isFirstSelfSpawn
               ? protocol::map::kSetActorPositionSpawnTypePlayerWake
               : context.spawnType;
}

[[nodiscard]] bool addInnEntries(
    PlayerSpawnPlan&     plan,
    const CharacterCore& character,
    bool                 isInn,
    bool                 unlockAllCutscenes)
{
    if (!isInn)
    {
        return true;
    }

    const std::array<bool, protocol::map::kSetCutsceneBookFlagCount> cutsceneFlags =
        buildInnCutsceneFlags(character.completedQuests, unlockAllCutscenes);
    const CharacterCompanion& companion = character.companion;
    return AddSpawnPacketEntry(
               plan,
               PlayerSpawnEntryKind::SetCutsceneBookPacket,
               protocol::map::BuildSetCutsceneBookPacket(
                   character.id,
                   cutsceneFlags,
                   companion.nickname.empty() ? kPathCompanionName
                                              : std::string_view(companion.nickname),
                   static_cast<std::int16_t>(companion.skin),
                   companion.personality,
                   static_cast<std::uint8_t>(companion.coordinate))) &&
           AddSpawnPacketEntry(
               plan,
               PlayerSpawnEntryKind::SetPlayerDreamPacket,
               protocol::map::BuildSetPlayerDreamPacket(character.id, kInnDreamId, innCode(character)));
}

[[nodiscard]] bool addJobGrandCompanyTitleEntries(
    PlayerSpawnPlan&     plan,
    const CharacterCore& character)
{
    if (character.currentJob != kNoClassId && !AddSpawnPacketEntry(
                                                  plan,
                                                  PlayerSpawnEntryKind::SetCurrentJobPacket,
                                                  protocol::map::BuildSetCurrentJobPacket(character.id, ClassIdValue(character.currentJob))))
    {
        return false;
    }

    const bool hasGrandCompanyState = character.gcCurrent != 0 || character.gcRankLimsa != 0 || character.gcRankGridania != 0 || character.gcRankUldah != 0;
    if (hasGrandCompanyState && !AddSpawnPacketEntry(
                                    plan,
                                    PlayerSpawnEntryKind::SetGrandCompanyPacket,
                                    protocol::map::BuildSetGrandCompanyPacket(
                                        character.id,
                                        character.gcCurrent,
                                        character.gcRankLimsa,
                                        character.gcRankGridania,
                                        character.gcRankUldah)))
    {
        return false;
    }

    if (character.currentTitle != 0 && !AddSpawnPacketEntry(
                                           plan,
                                           PlayerSpawnEntryKind::SetPlayerTitlePacket,
                                           protocol::map::BuildSetPlayerTitlePacket(character.id, character.currentTitle)))
    {
        return false;
    }

    return true;
}

[[nodiscard]] bool addKnownPlayerRelatedEntries(
    PlayerSpawnPlan&     plan,
    const CharacterCore& character,
    PlayerSpawnContext   context)
{
    if (!addJobGrandCompanyTitleEntries(plan, character))
    {
        return false;
    }

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::SetSpecialEventWorkPacket,
            protocol::map::BuildSetSpecialEventWorkPacket(character.id)))
    {
        return false;
    }

    if (character.chocobo.hasChocobo)
    {
        if (!AddSpawnPacketEntry(
                plan,
                PlayerSpawnEntryKind::SetChocoboNamePacket,
                protocol::map::BuildSetChocoboNamePacket(character.id, character.chocobo.chocoboName)))
        {
            return false;
        }

        if (!AddSpawnPacketEntry(
                plan,
                PlayerSpawnEntryKind::SetHasChocoboPacket,
                protocol::map::BuildSetHasChocoboPacket(character.id, character.chocobo.hasChocobo)))
        {
            return false;
        }
    }

    if (character.chocobo.hasGoobbue)
    {
        if (!AddSpawnPacketEntry(
                plan,
                PlayerSpawnEntryKind::SetHasGoobbuePacket,
                protocol::map::BuildVehicleGradePacket(character.id, character.chocobo.hasGoobbue)))
        {
            return false;
        }
    }

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::SetAchievementPointsPacket,
            protocol::map::BuildSetAchievementPointsPacket(character.id, character.achievementPoints)))
    {
        return false;
    }

    const bool hasLatestAchievements =
        context.achievementSummary != nullptr && !context.achievementSummary->latestAchievementIds.empty();
    if (hasLatestAchievements && !AddSpawnPacketEntry(
                                     plan,
                                     PlayerSpawnEntryKind::SetLatestAchievementsPacket,
                                     protocol::map::BuildSetLatestAchievementsPacket(
                                         character.id,
                                         std::span<const std::uint32_t>(
                                             context.achievementSummary->latestAchievementIds))))
    {
        return false;
    }

    return AddSpawnPacketEntry(
               plan,
               PlayerSpawnEntryKind::SetCompletedAchievementsPacket,
               protocol::map::BuildSetCompletedAchievementsPacket(
                   character.id,
                   context.achievementSummary == nullptr
                       ? std::span<const std::uint32_t>{}
                       : std::span<const std::uint32_t>(
                             context.achievementSummary->completedPacketOffsets))) &&
           addCurrentMountEntries(plan, character) && addInnEntries(plan, character, context.isInn, context.unlockAllCutscenes);
}

} // namespace

std::string BuildPlayerActorName(std::uint32_t actorId)
{
    constexpr int      kPlayerActorNameHexWidth = 8;
    std::ostringstream stream;
    stream << "_pc" << std::setw(kPlayerActorNameHexWidth) << std::setfill('0') << actorId;
    return stream.str();
}

PlayerSpawnPlan BuildInitialSelfPlayerSpawnPlan(const CharacterCore& character)
{
    return BuildInitialSelfPlayerSpawnPlan(character, PlayerSpawnContext{});
}

PlayerSpawnPlan BuildInitialSelfPlayerSpawnPlan(
    const CharacterCore&      character,
    const AchievementSummary* achievementSummary)
{
    PlayerSpawnContext context;
    context.achievementSummary = achievementSummary;
    return BuildInitialSelfPlayerSpawnPlan(character, context);
}

PlayerSpawnPlan BuildInitialSelfPlayerSpawnPlan(
    const CharacterCore& character,
    PlayerSpawnContext   context)
{
    PlayerSpawnPlan plan;

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::AddActorPacket,
            protocol::map::BuildAddActorPacket(character.id, protocol::map::kAddActorSpawnValue)))
    {
        return plan;
    }

    if (!addCommandPaletteEntries(plan, character))
    {
        return plan;
    }

    const PlayerSpeedProfile speed =
        ProjectPlayerSpeedProfile(context.speedProfile, StatusPlayerSpeedMultiplier(character, context.speedMultiplier));
    std::optional<protocol::SubPacket> speedPacket =
        protocol::map::BuildSetActorSpeedPacket(
            character.id,
            speed.stop,
            speed.walk,
            speed.run,
            speed.active);
    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::SetActorSpeedPacket,
            std::move(speedPacket)))
    {
        return plan;
    }

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::SetActorPositionPacket,
            protocol::map::BuildSetActorPositionPacket(
                character.id,
                kSelfSpawnActorIdField,
                static_cast<float>(character.position.x),
                static_cast<float>(character.position.y),
                static_cast<float>(character.position.z),
                static_cast<float>(character.position.rotation),
                selfSpawnType(context),
                context.isZoningPlayer)))
    {
        return plan;
    }

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::AppearancePacket,
            protocol::map::BuildSetActorAppearancePacket(
                character.id,
                character.appearance.modelId,
                character.appearance.appearanceIds)))
    {
        return plan;
    }

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::SetDisplayNamePacket,
            protocol::map::BuildSetDisplayNamePacket(
                character.id,
                protocol::map::kSetDisplayNameCustomNameId,
                character.name,
                0,
                character.IsSexMale())))
    {
        return plan;
    }

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::Unknown0xFPacket,
            protocol::map::BuildUnknown0xFPacket(character.id)))
    {
        return plan;
    }

    // A running rental enters state 15 through its 0x0197 packet, because the client
    // drops the rental timer when it is already mounted
    // (xivl-decomp:docs/net/chocobo-rental-state.md, Rental packet ownership).
    const bool rentalEntry = !context.omitsRentalMountPacket &&
                             character.actorState == protocol::map::kSetActorStateMounted &&
                             character.chocobo.mountState == kCharacterMountStateChocobo &&
                             character.chocobo.rentalExpireTime > spawnClockSeconds();
    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::SetActorStatePacket,
            protocol::map::BuildSetActorStatePacket(
                character.id,
                rentalEntry ? static_cast<std::uint16_t>(protocol::map::kSetActorStatePassive) : character.actorState,
                protocol::map::kSetActorSubStateNone)))
    {
        return plan;
    }

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::SubStatPacket,
            protocol::map::BuildSetActorSubStatPacket(character.id)))
    {
        return plan;
    }

    if (!addInitStatusEntry(plan, character))
    {
        return plan;
    }

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::ChangeActorExtraStatPacket,
            protocol::map::BuildSetActorIconPacket(character.id, context.netStatus)))
    {
        return plan;
    }

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::SetActorIsZoningPacket,
            protocol::map::BuildChangeShadowActorFlagPacket(character.id, false)))
    {
        return plan;
    }

    if (!addKnownPlayerRelatedEntries(plan, character, context))
    {
        return plan;
    }

    if (!addActorInstantiateEntry(plan, character, context))
    {
        return plan;
    }

    return plan;
}

// Non-self spawn bundle: same rebuild bracket as the self spawn, but the
// position packet targets actor 0 with no zoning flag, and the self-only
// groups never ship.
PlayerSpawnPlan BuildPeerPlayerSpawnPlan(
    const CharacterCore&          character,
    const PeerPlayerSpawnContext& context)
{
    PlayerSpawnPlan plan;

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::AddActorPacket,
            protocol::map::BuildAddActorPacket(character.id, protocol::map::kAddActorSpawnValue)))
    {
        return plan;
    }

    const PlayerSpeedProfile speed =
        ProjectPlayerSpeedProfile(context.speedProfile, StatusPlayerSpeedMultiplier(character, context.speedMultiplier));
    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::SetActorSpeedPacket,
            protocol::map::BuildSetActorSpeedPacket(
                character.id,
                speed.stop,
                speed.walk,
                speed.run,
                speed.active)))
    {
        return plan;
    }

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::SetActorPositionPacket,
            protocol::map::BuildSetActorPositionPacket(
                character.id,
                0,
                static_cast<float>(character.position.x),
                static_cast<float>(character.position.y),
                static_cast<float>(character.position.z),
                static_cast<float>(character.position.rotation),
                context.spawnType,
                false)))
    {
        return plan;
    }

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::AppearancePacket,
            protocol::map::BuildSetActorAppearancePacket(
                character.id,
                character.appearance.modelId,
                character.appearance.appearanceIds)))
    {
        return plan;
    }

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::SetDisplayNamePacket,
            protocol::map::BuildSetDisplayNamePacket(
                character.id,
                protocol::map::kSetDisplayNameCustomNameId,
                character.name,
                0,
                character.IsSexMale())))
    {
        return plan;
    }

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::Unknown0xFPacket,
            protocol::map::BuildUnknown0xFPacket(character.id)))
    {
        return plan;
    }

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::SetActorStatePacket,
            protocol::map::BuildSetActorStatePacket(
                character.id,
                character.actorState,
                protocol::map::kSetActorSubStateNone)))
    {
        return plan;
    }

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::SubStatPacket,
            protocol::map::BuildSetActorSubStatPacket(character.id)))
    {
        return plan;
    }

    if (!addInitStatusEntry(plan, character))
    {
        return plan;
    }

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::ChangeActorExtraStatPacket,
            protocol::map::BuildSetActorIconPacket(character.id, context.netStatus)))
    {
        return plan;
    }

    if (!AddSpawnPacketEntry(
            plan,
            PlayerSpawnEntryKind::SetActorIsZoningPacket,
            protocol::map::BuildChangeShadowActorFlagPacket(character.id, false)))
    {
        return plan;
    }

    if (!addJobGrandCompanyTitleEntries(plan, character))
    {
        return plan;
    }

    if (!addCurrentMountEntries(plan, character))
    {
        return plan;
    }

    if (!addPeerActorInstantiateEntry(plan, character))
    {
        return plan;
    }

    return plan;
}

} // namespace bahamut::map
