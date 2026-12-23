#include <catch2/catch_test_macros.hpp>

#include "ability.h"
#include "actor/character_state.h"
#include "actor/status_effect.h"
#include "battle/battle_command_registry.h"
#include "battle/battle_command_target_policy.h"
#include "data/enums/status_effect.h"
#include "lua/lua_status_effect.h"
#include "spell.h"
#include "weapon_skill.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>

namespace
{

using bahamut::map::BattleCommandSpec;
using bahamut::map::BattleCommandTargetPolicy;
using bahamut::map::BattleCommandType;

constexpr std::uint8_t PGL = 2U;
constexpr std::uint8_t GLA = 3U;
constexpr std::uint8_t MRD = 4U;
constexpr std::uint8_t ARC = 7U;
constexpr std::uint8_t LNC = 8U;
constexpr std::uint8_t MNK = 15U;
constexpr std::uint8_t PLD = 16U;
constexpr std::uint8_t WAR = 17U;
constexpr std::uint8_t BRD = 18U;
constexpr std::uint8_t DRG = 19U;
constexpr std::uint8_t THM = 22U;
constexpr std::uint8_t CNJ = 23U;
constexpr std::uint8_t BLM = 26U;
constexpr std::uint8_t WHM = 27U;

constexpr std::array<std::uint8_t, 14> kPlayerClasses = { PGL, GLA, MRD, ARC, LNC, MNK, PLD, WAR, BRD, DRG, THM, CNJ, BLM, WHM };

constexpr auto Ability     = BattleCommandType::Ability;
constexpr auto Magic       = BattleCommandType::Magic;
constexpr auto WeaponSkill = BattleCommandType::WeaponSkill;

constexpr auto Self          = BattleCommandTargetPolicy::Self;
constexpr auto FriendlyAlive = BattleCommandTargetPolicy::FriendlyAlive;
constexpr auto FriendlyKO    = BattleCommandTargetPolicy::FriendlyKO;
constexpr auto HostileAlive  = BattleCommandTargetPolicy::HostileAlive;

struct ExpectedAction
{
    std::uint32_t             id;
    std::string_view          name;
    std::uint8_t              classId;
    BattleCommandType         commandType;
    BattleCommandTargetPolicy policy;
    bool                      friendlyAoe;
    // valid_target PartyOnly (0x8): a friendly area keeps to the caster's party.
    bool             partyOnly;
    std::uint8_t     aoeType;
    std::uint32_t    aoeRange;
    std::uint8_t     aoeTarget;
    std::uint32_t    statusId;
    std::string_view scriptName;
};

// Every player class and job action in sql/actions.sql. Phantom Dart, Spirit
// Dart and the two later Curaga rows have no script yet.
constexpr std::array<ExpectedAction, 146> kExpectedActions = { {
    { 22302U, "phantom_dart", THM, Magic, HostileAlive, false, false, 0U, 0U, 0U, 0U, "" },
    { 22303U, "spirit_dart", CNJ, Magic, HostileAlive, false, false, 0U, 0U, 0U, 223243U, "" },
    { 27100U, "second_wind", PGL, Ability, Self, true, true, 0U, 0U, 1U, 0U, "actions/abilities/second_wind" },
    { 27101U, "blindside", PGL, Ability, Self, true, true, 0U, 0U, 1U, 223237U, "actions/abilities/blindside" },
    { 27102U, "taunt", PGL, Ability, HostileAlive, false, false, 0U, 0U, 0U, 223073U, "actions/abilities/taunt" },
    { 27103U, "featherfoot", PGL, Ability, Self, true, true, 0U, 0U, 1U, 223075U, "actions/abilities/featherfoot" },
    { 27104U, "fists_of_fire", PGL, Ability, Self, true, true, 0U, 0U, 1U, 223209U, "actions/abilities/fists_of_fire" },
    { 27105U, "fists_of_earth", PGL, Ability, Self, true, true, 0U, 0U, 1U, 223210U, "actions/abilities/fists_of_earth" },
    { 27106U, "hundred_fists", MNK, Ability, Self, true, true, 0U, 0U, 1U, 223244U, "actions/abilities/hundred_fists" },
    { 27107U, "spinning_heel", MNK, Ability, Self, true, true, 0U, 0U, 1U, 223245U, "actions/abilities/spinning_heel" },
    { 27108U, "shoulder_tackle", MNK, Ability, HostileAlive, false, false, 0U, 0U, 0U, 223015U, "actions/abilities/shoulder_tackle" },
    { 27109U, "fists_of_wind", MNK, Ability, Self, true, true, 0U, 0U, 1U, 223211U, "actions/abilities/fists_of_wind" },
    { 27110U, "pummel", PGL, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/pummel" },
    { 27111U, "concussive_blow", PGL, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 223007U, "actions/weaponskills/concussive_blow" },
    { 27112U, "simian_thrash", PGL, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/simian_thrash" },
    { 27113U, "aura_pulse", PGL, WeaponSkill, HostileAlive, false, false, 1U, 8U, 1U, 223003U, "actions/weaponskills/aura_pulse" },
    { 27114U, "pounce", PGL, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 223015U, "actions/weaponskills/pounce" },
    { 27115U, "demolish", PGL, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/demolish" },
    { 27116U, "howling_fist", PGL, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/howling_fist" },
    { 27117U, "sucker_punch", PGL, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/sucker_punch" },
    { 27118U, "dragon_kick", MNK, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 223013U, "actions/weaponskills/dragon_kick" },
    { 27119U, "haymaker", PGL, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 223015U, "actions/weaponskills/haymaker" },
    { 27140U, "sentinel", GLA, Ability, Self, true, true, 0U, 0U, 1U, 223062U, "actions/abilities/sentinel" },
    { 27141U, "aegis_boon", GLA, Ability, Self, true, true, 0U, 0U, 1U, 223058U, "actions/abilities/aegis_boon" },
    { 27142U, "rampart", GLA, Ability, Self, true, true, 0U, 8U, 1U, 223064U, "actions/abilities/rampart" },
    { 27143U, "tempered_will", GLA, Ability, Self, true, true, 0U, 0U, 1U, 223068U, "actions/abilities/tempered_will" },
    { 27144U, "outmaneuver", GLA, Ability, Self, true, true, 0U, 0U, 1U, 223236U, "actions/abilities/outmaneuver" },
    { 27145U, "flash", GLA, Ability, HostileAlive, false, false, 0U, 8U, 0U, 223007U, "actions/abilities/flash" },
    { 27146U, "cover", PLD, Ability, FriendlyAlive, true, true, 0U, 0U, 1U, 223173U, "actions/abilities/cover" },
    { 27147U, "divine_veil", PLD, Ability, Self, true, true, 0U, 0U, 1U, 223248U, "actions/abilities/divine_veil" },
    { 27148U, "hallowed_ground", PLD, Ability, Self, true, true, 0U, 0U, 1U, 223249U, "actions/abilities/hallowed_ground" },
    { 27149U, "holy_succor", PLD, Magic, FriendlyAlive, true, false, 0U, 0U, 1U, 0U, "actions/spells/holy_succor" },
    { 27150U, "fast_blade", GLA, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/fast_blade" },
    { 27151U, "flat_blade", GLA, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/flat_blade" },
    { 27152U, "savage_blade", GLA, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/savage_blade" },
    { 27153U, "goring_blade", GLA, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 223206U, "actions/weaponskills/goring_blade" },
    { 27154U, "riot_blade", GLA, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 223038U, "actions/weaponskills/riot_blade" },
    { 27155U, "rage_of_halone", GLA, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/rage_of_halone" },
    { 27156U, "shield_bash", GLA, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 223015U, "actions/weaponskills/shield_bash" },
    { 27157U, "war_drum", GLA, WeaponSkill, HostileAlive, false, false, 1U, 8U, 1U, 0U, "actions/weaponskills/war_drum" },
    { 27158U, "phalanx", GLA, WeaponSkill, HostileAlive, false, false, 0U, 0U, 1U, 0U, "actions/weaponskills/phalanx" },
    { 27159U, "spirits_within", PLD, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/spirits_within" },
    { 27180U, "provoke", MRD, Ability, HostileAlive, false, false, 0U, 0U, 0U, 223034U, "actions/abilities/provoke" },
    { 27181U, "foresight", MRD, Ability, Self, true, true, 0U, 0U, 1U, 223083U, "actions/abilities/foresight" },
    { 27182U, "bloodbath", MRD, Ability, Self, true, true, 0U, 0U, 1U, 223081U, "actions/abilities/bloodbath" },
    { 27183U, "berserk", MRD, Ability, Self, true, true, 0U, 0U, 1U, 223207U, "actions/abilities/berserk" },
    { 27184U, "rampage", MRD, Ability, Self, true, true, 0U, 0U, 0U, 223208U, "actions/abilities/rampage" },
    { 27185U, "enduring_march", MRD, Ability, Self, true, true, 0U, 0U, 0U, 223078U, "actions/abilities/enduring_march" },
    { 27186U, "vengeance", WAR, Ability, Self, true, true, 0U, 0U, 0U, 223250U, "actions/abilities/vengeance" },
    { 27187U, "antagonize", WAR, Ability, Self, true, true, 0U, 0U, 0U, 223251U, "actions/abilities/antagonize" },
    { 27188U, "collusion", WAR, Ability, FriendlyAlive, true, true, 0U, 0U, 0U, 223097U, "actions/abilities/collusion" },
    { 27189U, "mighty_strikes", WAR, Ability, Self, true, true, 0U, 0U, 0U, 223252U, "actions/abilities/mighty_strikes" },
    { 27190U, "heavy_swing", MRD, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/heavy_swing" },
    { 27191U, "skull_sunder", MRD, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/skull_sunder" },
    { 27192U, "steel_cyclone", WAR, WeaponSkill, HostileAlive, false, false, 1U, 10U, 1U, 223015U, "actions/weaponskills/steel_cyclone" },
    { 27193U, "brutal_swing", MRD, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/brutal_swing" },
    { 27194U, "maim", MRD, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/maim" },
    { 27195U, "godsbane", MRD, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/godsbane" },
    { 27196U, "path_of_the_storm", MRD, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 228021U, "actions/weaponskills/path_of_the_storm" },
    { 27197U, "whirlwind", MRD, WeaponSkill, HostileAlive, false, false, 1U, 10U, 1U, 0U, "actions/weaponskills/whirlwind" },
    { 27198U, "fracture", MRD, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 223013U, "actions/weaponskills/fracture" },
    { 27199U, "overpower", MRD, WeaponSkill, HostileAlive, false, false, 2U, 8U, 1U, 0U, "actions/weaponskills/overpower" },
    { 27220U, "hawks_eye", ARC, Ability, Self, true, true, 0U, 0U, 0U, 223106U, "actions/abilities/hawks_eye" },
    { 27221U, "quelling_strike", ARC, Ability, Self, true, true, 0U, 0U, 0U, 223104U, "actions/abilities/quelling_strike" },
    { 27222U, "decoy", ARC, Ability, Self, true, true, 0U, 0U, 0U, 223108U, "actions/abilities/decoy" },
    { 27223U, "chameleon", ARC, Ability, Self, true, true, 0U, 0U, 0U, 0U, "actions/abilities/chameleon" },
    { 27224U, "barrage", ARC, Ability, Self, true, true, 0U, 0U, 0U, 223220U, "actions/abilities/barrage" },
    { 27225U, "raging_strike", ARC, Ability, Self, true, true, 0U, 0U, 0U, 223221U, "actions/abilities/raging_strike" },
    { 27226U, "swiftsong", ARC, Magic, Self, true, true, 1U, 5U, 1U, 223224U, "actions/spells/swiftsong" },
    { 27227U, "battle_voice", BRD, Ability, Self, true, true, 1U, 8U, 1U, 223029U, "actions/abilities/battle_voice" },
    { 27228U, "heavy_shot", ARC, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/heavy_shot" },
    { 27229U, "leaden_arrow", ARC, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 228021U, "actions/weaponskills/leaden_arrow" },
    { 27230U, "wide_volley", ARC, WeaponSkill, HostileAlive, false, false, 1U, 5U, 0U, 0U, "actions/weaponskills/wide_volley" },
    { 27231U, "quick_nock", ARC, WeaponSkill, HostileAlive, false, false, 2U, 10U, 1U, 0U, "actions/weaponskills/quick_nock" },
    { 27232U, "rain_of_death", BRD, WeaponSkill, HostileAlive, false, false, 1U, 8U, 0U, 223015U, "actions/weaponskills/rain_of_death" },
    { 27233U, "piercing_arrow", ARC, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/piercing_arrow" },
    { 27234U, "gloom_arrow", ARC, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 223007U, "actions/weaponskills/gloom_arrow" },
    { 27235U, "bloodletter", ARC, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 223241U, "actions/weaponskills/bloodletter" },
    { 27236U, "shadowbind", ARC, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 228011U, "actions/weaponskills/shadowbind" },
    { 27237U, "ballad_of_magi", BRD, Magic, Self, true, true, 1U, 8U, 1U, 223254U, "actions/spells/ballad_of_magi" },
    { 27238U, "paeon_of_war", BRD, Magic, Self, true, true, 1U, 8U, 1U, 223255U, "actions/spells/paeon_of_war" },
    { 27239U, "minuet_of_rigor", BRD, Magic, Self, true, true, 1U, 8U, 1U, 223256U, "actions/spells/minuet_of_rigor" },
    { 27258U, "refill", ARC, Ability, Self, true, true, 0U, 0U, 0U, 0U, "actions/abilities/refill" },
    { 27259U, "light_shot", ARC, Ability, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/abilities/light_shot" },
    { 27260U, "invigorate", LNC, Ability, Self, true, true, 0U, 0U, 0U, 223094U, "actions/abilities/invigorate" },
    { 27261U, "power_surge", LNC, Ability, Self, true, true, 0U, 0U, 0U, 223212U, "actions/abilities/power_surge" },
    { 27262U, "life_surge", LNC, Ability, Self, true, true, 0U, 0U, 0U, 223215U, "actions/abilities/life_surge" },
    { 27263U, "dread_spike", LNC, Ability, Self, true, true, 0U, 0U, 0U, 223218U, "actions/abilities/dread_spike" },
    { 27264U, "blood_for_blood", LNC, Ability, Self, true, true, 0U, 0U, 0U, 223219U, "actions/abilities/blood_for_blood" },
    { 27265U, "keen_flurry", LNC, Ability, Self, true, true, 0U, 0U, 0U, 223091U, "actions/abilities/keen_flurry" },
    { 27266U, "jump", DRG, Ability, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/abilities/jump" },
    { 27267U, "elusive_jump", DRG, Ability, Self, true, true, 0U, 0U, 0U, 0U, "actions/abilities/elusive_jump" },
    { 27268U, "dragonfire_dive", DRG, Ability, HostileAlive, false, false, 1U, 4U, 0U, 0U, "actions/abilities/dragonfire_dive" },
    { 27269U, "true_thrust", LNC, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/true_thrust" },
    { 27270U, "leg_sweep", LNC, WeaponSkill, HostileAlive, false, false, 2U, 8U, 1U, 223015U, "actions/weaponskills/leg_sweep" },
    { 27271U, "doom_spike", LNC, WeaponSkill, HostileAlive, false, false, 3U, 5U, 1U, 0U, "actions/weaponskills/doom_spike" },
    { 27272U, "disembowel", DRG, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 223005U, "actions/weaponskills/disembowel" },
    { 27273U, "heavy_thrust", LNC, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 223015U, "actions/weaponskills/heavy_thrust" },
    { 27274U, "vorpal_thrust", LNC, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/vorpal_thrust" },
    { 27275U, "impulse_drive", LNC, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/impulse_drive" },
    { 27276U, "chaos_thrust", LNC, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/chaos_thrust" },
    { 27277U, "ring_of_talons", DRG, WeaponSkill, HostileAlive, false, false, 1U, 8U, 1U, 0U, "actions/weaponskills/ring_of_talons" },
    { 27278U, "feint", LNC, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/feint" },
    { 27279U, "full_thrust", LNC, WeaponSkill, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/weaponskills/full_thrust" },
    { 27300U, "dark_seal", THM, Ability, Self, true, true, 0U, 0U, 0U, 223229U, "actions/abilities/dark_seal" },
    { 27301U, "resonance", THM, Ability, Self, true, true, 0U, 0U, 0U, 223230U, "actions/abilities/resonance" },
    { 27302U, "excruciate", THM, Ability, Self, true, true, 0U, 0U, 0U, 223231U, "actions/abilities/excruciate" },
    { 27303U, "necrogenesis", THM, Ability, Self, true, true, 0U, 0U, 0U, 223232U, "actions/abilities/necrogenesis" },
    { 27304U, "parsimony", THM, Ability, Self, true, true, 0U, 0U, 0U, 223233U, "actions/abilities/parsimony" },
    { 27305U, "convert", BLM, Ability, Self, true, true, 0U, 0U, 0U, 0U, "actions/abilities/convert" },
    { 27306U, "sleep", THM, Magic, HostileAlive, false, false, 0U, 0U, 0U, 228001U, "actions/spells/sleep" },
    { 27307U, "sanguine_rite", THM, Magic, Self, true, true, 0U, 0U, 0U, 223234U, "actions/spells/sanguine_rite" },
    { 27308U, "blizzard", THM, Magic, HostileAlive, false, false, 0U, 0U, 0U, 228021U, "actions/spells/blizzard" },
    { 27309U, "blizzara", THM, Magic, Self, false, false, 1U, 8U, 1U, 228011U, "actions/spells/blizzara" },
    { 27310U, "fire", THM, Magic, HostileAlive, false, false, 1U, 5U, 0U, 0U, "actions/spells/fire" },
    { 27311U, "fira", THM, Magic, HostileAlive, false, false, 1U, 8U, 0U, 0U, "actions/spells/fira" },
    { 27312U, "firaga", THM, Magic, HostileAlive, false, false, 1U, 8U, 0U, 0U, "actions/spells/firaga" },
    { 27313U, "thunder", THM, Magic, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/spells/thunder" },
    { 27314U, "thundara", THM, Magic, HostileAlive, false, false, 0U, 0U, 0U, 223015U, "actions/spells/thundara" },
    { 27315U, "thundaga", THM, Magic, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/spells/thundaga" },
    { 27316U, "burst", BLM, Magic, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/spells/burst" },
    { 27317U, "sleepga", BLM, Magic, HostileAlive, false, false, 1U, 8U, 0U, 228001U, "actions/spells/sleepga" },
    { 27318U, "flare", BLM, Magic, Self, false, false, 1U, 5U, 1U, 223262U, "actions/spells/flare" },
    { 27319U, "freeze", BLM, Magic, HostileAlive, false, false, 0U, 0U, 0U, 0U, "actions/spells/freeze" },
    { 27340U, "sacred_prism", CNJ, Ability, Self, true, true, 0U, 0U, 0U, 223225U, "actions/abilities/sacred_prism" },
    { 27341U, "shroud_of_saints", CNJ, Ability, Self, true, true, 0U, 0U, 0U, 223226U, "actions/abilities/shroud_of_saints" },
    { 27342U, "cleric_stance", CNJ, Ability, Self, true, true, 0U, 0U, 0U, 223227U, "actions/abilities/cleric_stance" },
    { 27343U, "blissful_mind", CNJ, Ability, Self, true, true, 0U, 0U, 0U, 223228U, "actions/abilities/blissful_mind" },
    { 27344U, "presence_of_mind", WHM, Ability, Self, true, true, 0U, 0U, 0U, 223116U, "actions/abilities/presence_of_mind" },
    { 27345U, "benediction", WHM, Ability, FriendlyAlive, true, true, 1U, 20U, 1U, 0U, "actions/abilities/benediction" },
    { 27346U, "cure", CNJ, Magic, FriendlyAlive, true, true, 0U, 0U, 0U, 0U, "actions/spells/cure" },
    { 27347U, "cura", CNJ, Magic, FriendlyAlive, true, true, 0U, 0U, 0U, 0U, "actions/spells/cura" },
    { 27348U, "curaga", CNJ, Magic, FriendlyAlive, true, true, 1U, 20U, 0U, 0U, "actions/spells/curaga" },
    { 27349U, "raise", CNJ, Magic, FriendlyKO, false, false, 0U, 0U, 0U, 0U, "actions/spells/raise" },
    { 27350U, "stoneskin", CNJ, Magic, FriendlyAlive, true, true, 0U, 0U, 0U, 223133U, "actions/spells/stoneskin" },
    { 27351U, "protect", CNJ, Magic, FriendlyAlive, true, true, 1U, 20U, 0U, 223129U, "actions/spells/protect" },
    { 27352U, "repose", CNJ, Magic, HostileAlive, false, false, 0U, 0U, 0U, 228001U, "actions/spells/repose" },
    { 27353U, "aero", CNJ, Magic, HostileAlive, false, false, 0U, 0U, 0U, 223235U, "actions/spells/aero" },
    { 27354U, "aerora", CNJ, Magic, HostileAlive, false, false, 1U, 8U, 0U, 0U, "actions/spells/aerora" },
    { 27355U, "stone", CNJ, Magic, HostileAlive, false, false, 0U, 0U, 0U, 223243U, "actions/spells/stone" },
    { 27356U, "stonera", CNJ, Magic, HostileAlive, false, false, 1U, 8U, 0U, 228021U, "actions/spells/stonera" },
    { 27357U, "esuna", WHM, Magic, FriendlyAlive, true, false, 0U, 0U, 0U, 0U, "actions/spells/esuna" },
    { 27358U, "regen", WHM, Magic, FriendlyAlive, true, false, 0U, 0U, 0U, 223180U, "actions/spells/regen" },
    { 27359U, "holy", WHM, Magic, Self, false, false, 1U, 8U, 1U, 228011U, "actions/spells/holy" },
    { 29046U, "curaga", CNJ, Magic, FriendlyAlive, true, true, 1U, 20U, 0U, 0U, "" },
    { 29047U, "curaga_ii", CNJ, Magic, FriendlyAlive, true, true, 1U, 20U, 0U, 0U, "" },
} };

constexpr std::array<std::uint32_t, 4> kKnownMissingScripts = { 22302U, 22303U, 29046U, 29047U };

bool IsPlayerClass(const std::uint8_t classId)
{
    return std::find(kPlayerClasses.begin(), kPlayerClasses.end(), classId) != kPlayerClasses.end();
}

struct LoadedAction
{
    std::uint8_t      classId = 0U;
    BattleCommandSpec spec;
};

std::map<std::uint32_t, LoadedAction> LoadPlayerActions()
{
    std::map<std::uint32_t, LoadedAction> actions;
    const auto                            add = [&actions](const auto& rows)
    {
        for (const auto& row : rows)
        {
            if (IsPlayerClass(row.classId))
            {
                actions[row.id] = LoadedAction{ row.classId, row.battle };
            }
        }
    };
    add(bahamut::map::LoadAbilitiesList());
    add(bahamut::map::LoadSpellList());
    add(bahamut::map::LoadWeaponSkillsList());
    return actions;
}

// Statuses a C++ system reads by id: crowd control, damage and defense
// stages, enmity, speed, cast and area rules.
constexpr std::array<std::uint32_t, 39> kNativeStatusIds = {
    223003U, // Slow
    223005U, // Paralysis
    223007U, // Blind
    223013U, // Pacification
    223015U, // Stun
    223029U, // HP Boost
    223034U, // Attack Down
    223038U, // Defense Down
    223058U, // Aegis Boon
    223062U, // Sentinel
    223064U, // Rampart
    223073U, // Taunted
    223078U, // Enduring March
    223081U, // Bloodbath: hit recovery in map_runtime_battle.cpp
    223097U, // Collusion
    223108U, // Decoy
    223116U, // Presence of Mind
    223129U, // Protect
    223133U, // Stoneskin
    223173U, // Covered
    223207U, // Berserk: combat_status.h stack stats
    223209U, // Fists of Fire
    223210U, // Fists of Earth
    223211U, // Fists of Wind
    223215U, // Life Surge
    223218U, // Dread Spike
    223224U, // Swiftsong
    223225U, // Sacred Prism
    223226U, // Shroud of Saints
    223230U, // Resonance: next spell range in map_runtime_battle.cpp
    223232U, // Necrogenesis: hit recovery in map_runtime_battle.cpp
    223233U, // Parsimony
    223234U, // Sanguine Rite
    223237U, // Blindside
    223250U, // Vengeance
    223251U, // Antagonize
    228001U, // Sleep
    228011U, // Bind
    228021U, // Heavy
};

// Statuses the shared command flow in scripts/globals reads while held.
constexpr std::array<std::uint32_t, 11> kLuaGlobalStatusIds = {
    223091U, // Keen Flurry: class_utils/lancer.lua rule
    223104U, // Quelling Strike: class_utils/archer.lua rule
    223212U, // Power Surge: class_utils/lancer.lua
    223219U, // Blood for Blood: class_utils/lancer.lua rule
    223220U, // Barrage: class_utils/archer.lua rule
    223221U, // Raging Strike: class_utils/archer.lua stacks, attack and enmity
    223227U, // Cleric Stance: class_utils/conjurer.lua rules
    223228U, // Blissful Mind: abilities/blissful_mind.lua
    223229U, // Dark Seal: class_utils/thaumaturge.lua rule
    223231U, // Excruciate: class_utils/thaumaturge.lua rule
    223252U, // Mighty Strikes: job_utils/warrior.lua rule
};

template <std::size_t N>
bool Contains(const std::array<std::uint32_t, N>& ids, const std::uint32_t id)
{
    return std::find(ids.begin(), ids.end(), id) != ids.end();
}

bahamut::map::EffectId StatusEffectId(const std::uint32_t statusId)
{
    return bahamut::map::ToEffectId(statusId - bahamut::map::kCharacterStatusEffectIdBase);
}

std::string EffectScriptName(const std::uint32_t statusId)
{
    return bahamut::map::LookupEffectScriptName(StatusEffectId(statusId));
}

} // namespace

TEST_CASE("Player action catalog targets every player action as authored", "[map][battle][player-action-catalog]")
{
    const auto loaded = LoadPlayerActions();
    // A new player row needs its own expected entry.
    CHECK(loaded.size() == kExpectedActions.size());
    for (const auto& entry : loaded)
    {
        const std::uint32_t id = entry.first;
        CAPTURE(id);
        CHECK(std::any_of(kExpectedActions.begin(), kExpectedActions.end(), [id](const ExpectedAction& expected)
                          {
                              return expected.id == id;
                          }));
    }
    for (const ExpectedAction& expected : kExpectedActions)
    {
        CAPTURE(expected.id, expected.name);
        const auto found = loaded.find(expected.id);
        REQUIRE(found != loaded.end());
        const LoadedAction&      action = found->second;
        const BattleCommandSpec& spec   = action.spec;
        CHECK(action.classId == expected.classId);
        CHECK(spec.commandType == expected.commandType);
        CHECK(bahamut::map::ResolveBattleCommandTargetPolicy(spec) == expected.policy);
        CHECK(bahamut::map::IsFriendlyAoe(spec) == expected.friendlyAoe);
        CHECK(((spec.validTarget & bahamut::map::kValidTargetPartyOnly) != 0U) == expected.partyOnly);
        CHECK(spec.aoeType == expected.aoeType);
        CHECK(spec.aoeRange == expected.aoeRange);
        CHECK(spec.aoeTarget == expected.aoeTarget);
        CHECK(spec.statusId == expected.statusId);
        CHECK(spec.scriptName == expected.scriptName);
        CHECK(spec.scriptName.empty() == Contains(kKnownMissingScripts, expected.id));
    }
}

TEST_CASE("Songs and party heals keep to the party", "[map][battle][player-action-catalog]")
{
    const auto loaded = LoadPlayerActions();
    // Swiftsong, Battle Voice, the three songs, Benediction, Curaga and Protect: a
    // friendly circle that skips players outside the caster's party.
    for (const std::uint32_t id : { 27226U, 27227U, 27237U, 27238U, 27239U, 27345U, 27348U, 27351U })
    {
        CAPTURE(id);
        const auto found = loaded.find(id);
        REQUIRE(found != loaded.end());
        const BattleCommandSpec& spec = found->second.spec;
        CHECK(bahamut::map::IsFriendlyAoe(spec));
        CHECK(spec.aoeType == 1U);
        CHECK((spec.validTarget & bahamut::map::kValidTargetPartyOnly) != 0U);
    }
    // Blizzara, Flare and Holy center on the caster but strike enemies.
    for (const std::uint32_t id : { 27309U, 27318U, 27359U })
    {
        CAPTURE(id);
        const auto found = loaded.find(id);
        REQUIRE(found != loaded.end());
        CHECK_FALSE(bahamut::map::IsFriendlyAoe(found->second.spec));
    }
}

TEST_CASE("Every player status has a consumer", "[map][battle][player-action-catalog]")
{
    const auto              loaded = LoadPlayerActions();
    std::set<std::uint32_t> statuses;
    for (const auto& entry : loaded)
    {
        if (entry.second.spec.statusId != 0U)
        {
            statuses.insert(entry.second.spec.statusId);
        }
    }
    REQUIRE_FALSE(statuses.empty());
    for (const std::uint32_t statusId : statuses)
    {
        CAPTURE(statusId);
        const bool scripted = !EffectScriptName(statusId).empty();
        const bool native   = Contains(kNativeStatusIds, statusId);
        const bool modifier = bahamut::map::RunsModifierHooks(StatusEffectId(statusId));
        const bool lua      = Contains(kLuaGlobalStatusIds, statusId);
        CHECK((scripted || native || modifier || lua));
    }
}

TEST_CASE("Modifier-only statuses have a non-empty effect script name", "[map][battle][player-action-catalog]")
{
    // Pinned literally so dropping a script marker from the catalog fails here.
    constexpr std::array<std::uint32_t, 48> kModifierStatuses = {
        223007U,
        223010U,
        223011U,
        223038U,
        223039U,
        223064U,
        223068U,
        223075U,
        223083U,
        223094U,
        223106U,
        223129U,
        223130U,
        223133U,
        223134U,
        223139U,
        223140U,
        223141U,
        223142U,
        223143U,
        223144U,
        223145U,
        223146U,
        223148U,
        223149U,
        223150U,
        223181U,
        223182U,
        223183U,
        223206U,
        223212U,
        223213U,
        223214U,
        223227U,
        223235U,
        223236U,
        223239U,
        223240U,
        223241U,
        223243U,
        223244U,
        223245U,
        223248U,
        223249U,
        223254U,
        223255U,
        223256U,
        223262U,
    };
    for (const std::uint32_t statusId : kModifierStatuses)
    {
        CAPTURE(statusId);
        CHECK_FALSE(EffectScriptName(statusId).empty());
        CHECK(bahamut::map::RunsModifierHooks(StatusEffectId(statusId)));
    }
    std::size_t modifierScripts = 0U;
    for (const bahamut::StatusScript& script : bahamut::kStatusScripts)
    {
        modifierScripts += script.modifierHooks ? 1U : 0U;
    }
    CHECK(modifierScripts == kModifierStatuses.size());
}
