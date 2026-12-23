#pragma once

#include "class_id.h"
#include "data/enums/class_name.h"
#include "data/enums/job_stone.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace bahamut::map
{

struct CharacterSaveResult;
enum class CharacterRepositoryError;

inline constexpr std::uint32_t kCharacterAppearanceDefaultBaseId     = 0xFFFFFFFFU;
inline constexpr std::uint32_t kCharacterHotbarCommandPrefix         = 0xA0F00000U;
inline constexpr std::uint32_t kCharacterScenarioQuestPrefix         = 0xA0F00000U;
inline constexpr std::uint32_t kCharacterGuildleveQuestPrefix        = 0xA0F00000U;
inline constexpr std::uint32_t kCharacterScenarioQuestIdMask         = 0x000FFFFFU;
inline constexpr std::uint16_t kNpcLinkshellChatCount                = 64;
inline constexpr std::uint32_t kNpcLinkshellGone                     = 0;
inline constexpr std::uint32_t kNpcLinkshellInactive                 = 1;
inline constexpr std::uint32_t kNpcLinkshellActive                   = 2;
inline constexpr std::uint32_t kNpcLinkshellAlert                    = 3;
inline constexpr std::uint16_t kCharacterItemPackageNormal           = 0;
inline constexpr std::uint16_t kCharacterItemPackageLoot             = 4;
inline constexpr std::uint16_t kCharacterItemPackageMeldRequest      = 5;
inline constexpr std::uint16_t kCharacterItemPackageBazaar           = 7;
inline constexpr std::uint16_t kCharacterItemPackageCurrencyCrystals = 99;
inline constexpr std::uint32_t kGilItemId                            = 1000001;
inline constexpr std::uint16_t kCharacterItemPackageKeyItems         = 100;
inline constexpr std::uint16_t kCharacterItemPackageEquipment        = 0x00FE;
inline constexpr std::uint16_t kCharacterHotbarCommandBorder         = 32;
inline constexpr std::uint8_t  kCharacterHotbarCommandCategory       = 1;
inline constexpr std::uint8_t  kCharacterMountStateNone              = 0;
inline constexpr std::uint8_t  kCharacterMountStateChocobo           = 1;
inline constexpr std::uint8_t  kCharacterMountStateGoobbue           = 2;
// Stored status ids sit above this base; PresentedStatusId gives the wire id.
inline constexpr std::uint32_t kCharacterStatusEffectIdBase = 200000;

// Gathering statuses 230100..230113 have no client status table rows and are never published.
[[nodiscard]] constexpr bool IsWithheldClientStatusId(const std::uint32_t id) noexcept
{
    return id >= 230100U && id <= 230113U;
}

inline constexpr std::size_t kCharacterAppearanceIdCount     = 28;
inline constexpr std::size_t kCharacterTimerCount            = 20;
inline constexpr std::size_t kCharacterEquipmentCapacity     = 35;
inline constexpr std::size_t kCharacterGeneralParameterCount = 35;

struct CharacterJobPolicy
{
    ClassId       classId;
    ClassId       jobId;
    std::uint32_t soulItemId;
    // Job unlock quest (the level-30 quest per job in data/quests.yaml). The
    // quest grants the soul stone; activation checks only the held stone.
    std::uint32_t unlockQuestId;
};

// Unlock policy is server-owned; retail stone metadata lives in kJobStoneRecords.
inline constexpr std::array<CharacterJobPolicy, 7> kCharacterJobPolicies = []
{
    const auto policy = [](JobStone stone, std::uint32_t unlockQuestId)
    {
        const JobStoneRecord& row = *FindJobStoneRecord(stone);
        return CharacterJobPolicy{ ClassIdFromValue(row.classId),
                                   ClassIdFromValue(row.jobId),
                                   static_cast<std::uint32_t>(row.id),
                                   unlockQuestId };
    };
    return std::array<CharacterJobPolicy, 7>{ {
        policy(JobStone::Monk, 111221),
        policy(JobStone::Paladin, 111281),
        policy(JobStone::Warrior, 111201),
        policy(JobStone::Bard, 111301),
        policy(JobStone::Dragoon, 111321),
        policy(JobStone::BlackMage, 111261),
        policy(JobStone::WhiteMage, 111241),
    } };
}();

[[nodiscard]] inline constexpr const CharacterJobPolicy* FindCharacterJobPolicy(ClassId classId)
{
    for (const CharacterJobPolicy& policy : kCharacterJobPolicies)
    {
        if (policy.classId == classId)
        {
            return &policy;
        }
    }
    return nullptr;
}

[[nodiscard]] inline constexpr bool CharacterJobMatchesClass(ClassId classId, ClassId jobId)
{
    const CharacterJobPolicy* policy = FindCharacterJobPolicy(classId);
    return policy != nullptr && policy->jobId == jobId;
}

static_assert(CharacterJobMatchesClass(ClassId::Pug, ClassId::Mnk));
static_assert(CharacterJobMatchesClass(ClassId::Gla, ClassId::Pld));
static_assert(CharacterJobMatchesClass(ClassId::Mrd, ClassId::War));
static_assert(CharacterJobMatchesClass(ClassId::Arc, ClassId::Brd));
static_assert(CharacterJobMatchesClass(ClassId::Lnc, ClassId::Drg));
static_assert(CharacterJobMatchesClass(ClassId::Thm, ClassId::Blm));
static_assert(CharacterJobMatchesClass(ClassId::Cnj, ClassId::Whm));

inline constexpr std::array<std::uint16_t, 6> kCharacterLoadedItemPackages = {
    kCharacterItemPackageNormal,
    kCharacterItemPackageKeyItems,
    kCharacterItemPackageCurrencyCrystals,
    kCharacterItemPackageBazaar,
    kCharacterItemPackageMeldRequest,
    kCharacterItemPackageLoot
};

enum class CharacterAppearanceSlot : std::size_t
{
    Size             = 0,
    ColorInfo        = 1,
    FaceInfo         = 2,
    HighlightHair    = 3,
    Voice            = 4,
    MainHand         = 5,
    OffHand          = 6,
    SpMainHand       = 7,
    SpOffHand        = 8,
    Throwing         = 9,
    Pack             = 10,
    Pouch            = 11,
    HeadGear         = 12,
    BodyGear         = 13,
    LegsGear         = 14,
    HandsGear        = 15,
    FeetGear         = 16,
    WaistGear        = 17,
    NeckGear         = 18,
    LeftEar          = 19,
    RightEar         = 20,
    RightWrist       = 21,
    LeftWrist        = 22,
    RightRingFinger  = 23,
    LeftRingFinger   = 24,
    RightIndexFinger = 25,
    LeftIndexFinger  = 26,
    Unknown          = 27
};

enum class CharacterTimerSlot : std::size_t
{
    ThousandMaws        = 0,
    DzemaelDarkhold     = 1,
    BowlOfEmbersHard    = 2,
    BowlOfEmbers        = 3,
    Thornmarch          = 4,
    AurumVale           = 5,
    CuttersCry          = 6,
    BattleAleport       = 7,
    BattleHyrstmill     = 8,
    BattleGoldenBazaar  = 9,
    HowlingEyeHard      = 10,
    HowlingEye          = 11,
    CastrumNovum        = 12,
    BowlOfEmbersExtreme = 13,
    Rivenroad           = 14,
    RivenroadHard       = 15,
    Behests             = 16,
    CompanyBehests      = 17,
    ReturnTimer         = 18,
    Skirmish            = 19
};

struct CharacterPosition
{
    double x        = 0.000;
    double y        = 0.000;
    double z        = 0.000;
    double rotation = 0.000;
};

struct CharacterParameters
{
    bool          operator==(const CharacterParameters&) const = default;
    std::uint16_t hp                                           = 0;
    std::uint16_t hpMax                                        = 0;
    std::uint16_t mp                                           = 0;
    std::uint16_t mpMax                                        = 0;
    std::uint16_t tp                                           = 0;
    ClassId       mainSkill                                    = kNoClassId;
    std::uint16_t mainSkillLevel                               = 0;
    std::uint16_t strength                                     = 0;
    std::uint16_t vitality                                     = 0;
    std::uint16_t dexterity                                    = 0;
    std::uint16_t intelligence                                 = 0;
    std::uint16_t mind                                         = 0;
    std::uint16_t piety                                        = 0;
    std::uint16_t fireResistance                               = 0;
    std::uint16_t iceResistance                                = 0;
    std::uint16_t windResistance                               = 0;
    std::uint16_t earthResistance                              = 0;
    std::uint16_t lightningResistance                          = 0;
    std::uint16_t waterResistance                              = 0;
    std::uint16_t accuracy                                     = 0;
    std::uint16_t evasion                                      = 0;
    std::uint16_t attack                                       = 0;
    std::uint16_t defense                                      = 0;
    std::uint16_t criticalHitRating                            = 0;
    std::uint16_t criticalHitEvasion                           = 0;
    std::uint16_t criticalHitAttackPower                       = 0;
    std::uint16_t criticalHitResilience                        = 0;
    std::uint16_t attackMagicPotency                           = 0;
    std::uint16_t attackMagicPotencyBonus                      = 0;
    std::uint16_t healingMagicPotency                          = 0;
    std::uint16_t enhancementMagicPotency                      = 0;
    std::uint16_t enfeeblingMagicPotency                       = 0;
    std::uint16_t magicAccuracy                                = 0;
    std::uint16_t magicEvasion                                 = 0;
    std::uint16_t craftsmanship                                = 0;
    std::uint16_t magicCraftsmanship                           = 0;
    std::uint16_t control                                      = 0;
    std::uint16_t gathering                                    = 0;
    std::uint16_t output                                       = 0;
    std::uint16_t perception                                   = 0;
    // Passive trait values with no displayed parameter. The crit rating bonus
    // counts on physical commands only, like criticalHitEvasion.
    std::uint16_t physicalCritRatingBonus = 0;
    std::uint16_t magicCritPotency        = 0;
    std::uint16_t parry                   = 0;
    std::uint16_t blockRate               = 0;
    std::uint16_t storeTp                 = 0;
};

struct CharacterClassLevels
{
    std::uint16_t pug = 0;
    std::uint16_t gla = 0;
    std::uint16_t mrd = 0;
    std::uint16_t arc = 0;
    std::uint16_t lnc = 0;
    std::uint16_t thm = 0;
    std::uint16_t cnj = 0;
    std::uint16_t crp = 0;
    std::uint16_t bsm = 0;
    std::uint16_t arm = 0;
    std::uint16_t gsm = 0;
    std::uint16_t ltw = 0;
    std::uint16_t wvr = 0;
    std::uint16_t alc = 0;
    std::uint16_t cul = 0;
    std::uint16_t min = 0;
    std::uint16_t btn = 0;
    std::uint16_t fsh = 0;

    [[nodiscard]] std::optional<std::uint16_t> GetLevelForClassId(ClassId classId) const;
    [[nodiscard]] bool                         SetLevelForClassId(ClassId classId, std::uint16_t value);
};

struct CharacterClassExperience
{
    std::uint32_t pug = 0;
    std::uint32_t gla = 0;
    std::uint32_t mrd = 0;
    std::uint32_t arc = 0;
    std::uint32_t lnc = 0;
    std::uint32_t thm = 0;
    std::uint32_t cnj = 0;
    std::uint32_t crp = 0;
    std::uint32_t bsm = 0;
    std::uint32_t arm = 0;
    std::uint32_t gsm = 0;
    std::uint32_t ltw = 0;
    std::uint32_t wvr = 0;
    std::uint32_t alc = 0;
    std::uint32_t cul = 0;
    std::uint32_t min = 0;
    std::uint32_t btn = 0;
    std::uint32_t fsh = 0;

    [[nodiscard]] std::optional<std::uint32_t> GetExperienceForClassId(ClassId classId) const;
    [[nodiscard]] bool                         SetExperienceForClassId(ClassId classId, std::uint32_t value);
};

struct CharacterAttributeAllocation
{
    std::uint32_t strength     = 0;
    std::uint32_t vitality     = 0;
    std::uint32_t dexterity    = 0;
    std::uint32_t intelligence = 0;
    std::uint32_t mind         = 0;
    std::uint32_t piety        = 0;

    [[nodiscard]] bool AllZero() const noexcept;
};

struct CharacterAppearance
{
    std::uint32_t                                          baseId  = 0;
    std::uint32_t                                          modelId = 0;
    std::array<std::uint32_t, kCharacterAppearanceIdCount> appearanceIds{};

    [[nodiscard]] std::uint32_t GetId(CharacterAppearanceSlot slot) const;
};

struct CharacterStatusEffect
{
    std::uint32_t statusId  = 0;
    std::uint32_t duration  = 0;
    std::uint64_t magnitude = 0;
    std::uint32_t tick      = 0;
    std::uint8_t  tier      = 0;
    std::uint64_t extra     = 0;

    [[nodiscard]] std::optional<std::uint16_t> ClientStatusId() const;
    [[nodiscard]] std::optional<std::uint16_t> PresentedStatusId() const;
};

struct CharacterChocobo
{
    bool                        hasChocobo = false;
    bool                        hasGoobbue = false;
    std::optional<std::uint8_t> chocoboAppearance;
    std::string                 chocoboName;
    std::uint8_t                mountState       = kCharacterMountStateNone;
    std::uint32_t               rentalExpireTime = 0;
    std::uint8_t                rentalMinLeft    = 0;
    // Set by the loader when a stored rental had already expired; login clears that row.
    bool rentalExpiredOnLoad = false;

    void RefreshRental(std::uint32_t nowSeconds)
    {
        if (rentalExpireTime <= nowSeconds)
        {
            rentalExpireTime = 0;
            rentalMinLeft    = 0;
            return;
        }
        const std::uint32_t minutes = (rentalExpireTime - nowSeconds - 1U) / 60U + 1U;
        rentalMinLeft               = static_cast<std::uint8_t>(minutes > 255U ? 255U : minutes);
    }
};

// The client picks the path companion from actor_class_graphic rows
// 1070001-1070116 and returns the class id; the server stores the offset.
inline constexpr std::uint32_t kSnpcCompanionClassBase  = 1070000U;
inline constexpr std::uint32_t kSnpcCompanionClassFirst = 1070001U;
inline constexpr std::uint32_t kSnpcCompanionClassLast  = 1070116U;
// Personality is actor_class_graphic.base, the 1..9 race and sex code the client
// feeds to getSnpcSexualityToSkin.
inline constexpr std::uint8_t kSnpcCompanionPersonalityFirst = 1U;
inline constexpr std::uint8_t kSnpcCompanionPersonalityLast  = 9U;
// The 0x01A3 nickname field is char[32], so a stored nickname leaves room for
// the terminator.
inline constexpr std::size_t kSnpcCompanionNicknameLimit = 31U;

// Zero is outside every valid range, so a companionless character carries the
// same one/one/one/'???' the chara_companion column defaults and the 0x01A3
// packet ship for them.
struct CharacterCompanion
{
    std::uint8_t skin        = 1;
    std::uint8_t personality = 1;
    std::int16_t coordinate  = 1;
    std::string  nickname    = "???";
};

struct CharacterTimers
{
    std::array<std::uint32_t, kCharacterTimerCount> values{};

    [[nodiscard]] std::uint32_t GetValue(CharacterTimerSlot slot) const;
};

inline constexpr std::uint8_t  kCharacterAnimaCap              = 100U;
inline constexpr std::uint32_t kCharacterAnimaRecoveryInterval = 4U * 60U * 60U;

struct CharacterAnimaRecovery
{
    std::uint8_t  anima        = kCharacterAnimaCap;
    std::uint32_t recoveryTime = 0;
};

// Applies only complete four-hour periods and carries the unused remainder
// forward in recoveryTime. The timestamp is Unix seconds, matching return_timer.
[[nodiscard]] CharacterAnimaRecovery RecoverCharacterAnima(
    std::uint8_t  anima,
    std::uint32_t recoveryTime,
    std::uint32_t nowSeconds) noexcept;

struct CharacterHotbarEntry
{
    std::uint16_t hotbarSlot = 0;
    std::uint32_t commandId  = 0;
    std::uint32_t recastTime = 0;
    // Command max recast in seconds. One is the unknown-command fallback.
    std::uint16_t maxRecastSeconds = 1;

    [[nodiscard]] std::uint32_t PackedCommand() const;
};

struct CharacterHotbar
{
    ClassId                           classId       = kNoClassId;
    std::uint16_t                     commandBorder = kCharacterHotbarCommandBorder;
    std::vector<CharacterHotbarEntry> entries;
};

struct CharacterScenarioQuest
{
    std::uint16_t slot         = 0;
    std::uint32_t questId      = 0;
    std::string   questData    = "{}";
    std::uint32_t questFlags   = 0;
    std::uint32_t currentPhase = 0;
    // Four saved counters: scripts address them 0..3 (man0u1 uses 3).
    std::array<std::uint16_t, 4> counters{};
    std::uint16_t                npcLsFrom    = 0;
    std::uint16_t                npcLsMsgStep = 0;
    // Identity owned by map for this registration. Never persisted or exposed to Lua.
    std::uint64_t registrationGeneration = 0;

    [[nodiscard]] std::uint32_t PackedQuestId() const;
};

struct CharacterVar
{
    std::string   name;
    std::int32_t  value  = 0;
    std::uint32_t expiry = 0;
};

struct CharacterJailOrigin
{
    std::uint32_t              zoneId = 0;
    CharacterPosition          position;
    std::uint16_t              spawnType = 0;
    std::optional<std::string> privateArea;
    std::uint32_t              privateAreaType = 0;
};

// Public position a character held before entering a content area. The
// chara.content_return_* columns persist it until the character leaves.
struct CharacterContentReturn
{
    std::uint32_t     zoneId = 0;
    CharacterPosition position;
};

struct CharacterLocalGuildleveAttempt
{
    enum class State : std::uint8_t
    {
        Accepted  = 0,
        Active    = 1,
        Completed = 2,
        Failed    = 3
    };

    std::uint8_t  variant           = 0;
    std::uint64_t generation        = 0;
    State         state             = State::Accepted;
    std::uint32_t attemptsRemaining = 0;
};

struct CharacterLocalGuildleve
{
    std::uint16_t slot      = 0;
    std::uint32_t questId   = 0;
    bool          abandoned = false;
    bool          completed = false;
    // A row without typed attempt ownership is held for reconciliation, never reset.
    std::optional<CharacterLocalGuildleveAttempt> attempt{};

    [[nodiscard]] std::uint32_t PackedQuestId() const;
};

struct CharacterRegionalGuildleve
{
    std::uint16_t slot        = 0;
    std::uint16_t guildleveId = 0;
    bool          abandoned   = false;
    bool          completed   = false;

    enum class AttemptState : std::uint8_t
    {
        Accepted  = 0,
        Active    = 1,
        Completed = 2,
        Failed    = 3
    };

    AttemptState                state          = AttemptState::Accepted;
    std::uint16_t               attemptCount   = 1;
    std::uint8_t                difficulty     = 0;
    std::uint32_t               startTime      = 0;
    std::uint32_t               completionTime = 0;
    std::array<std::uint8_t, 4> aimTargets{};
    std::array<std::uint8_t, 4> aimCurrent{};
    bool                        rewardClaimed = false;
    std::uint32_t               rewardGil     = 0;
    std::uint32_t               rewardExp     = 0;
    // Percent a history bonus leve adds to its completion reward, or 0 for an ordinary accept.
    std::uint8_t historyBonus = 0;

    void SetAttemptState(AttemptState value)
    {
        state     = value;
        abandoned = state == AttemptState::Completed || state == AttemptState::Failed;
        completed = state == AttemptState::Active || state == AttemptState::Completed;
    }
};

struct CharacterNpcLinkshell
{
    std::uint16_t npcLinkshellId = 0;
    bool          isCalling      = false;
    bool          isExtra        = false;
};

struct CharacterBazaarState
{
    // Session-only and cleared on logout.
    std::uint8_t repairType = 0;
};

struct CharacterBattleTemp
{
    std::array<std::uint16_t, kCharacterGeneralParameterCount> generalParameters{};
};

struct CharacterItemModifiers
{
    std::uint32_t                durability  = 0;
    std::uint8_t                 mainQuality = 0;
    std::array<std::uint8_t, 3>  subQuality{};
    std::uint32_t                param1     = 0;
    std::uint32_t                param2     = 0;
    std::uint32_t                param3     = 0;
    std::uint16_t                spiritbind = 0;
    std::array<std::uint16_t, 5> materia{};
};

struct CharacterItemDealing
{
    std::uint8_t  dealingValue     = 0;
    std::uint8_t  dealingMode      = 0;
    std::uint32_t dealingAttached1 = 0;
    std::uint32_t dealingAttached2 = 0;
    std::uint32_t dealingAttached3 = 0;
    std::uint8_t  dealingTag       = 0;
    std::uint8_t  bazaarMode       = 0;
};

struct CharacterInventoryItem
{
    std::uint64_t                         serverItemId = 0;
    std::uint32_t                         itemId       = 0;
    std::uint32_t                         quantity     = 0;
    std::uint8_t                          quality      = 0;
    std::optional<CharacterItemModifiers> modifiers;
    std::optional<CharacterItemDealing>   dealing;
    // Catalog is_exclusive, published as inventory record tag 3. Not persisted.
    bool exclusive = false;
};

enum class ItemChangeKind
{
    AddItem,
    AttachItem,
    RemoveItem,
    UpdateItemQuantity,
    UpdateItemSlot,
    UpdateItemDurability,
    EquipItem
};

struct ItemChange
{
    ItemChangeKind               kind      = ItemChangeKind::AddItem;
    std::uint16_t                packageId = 0;
    std::uint16_t                slot      = 0;
    std::optional<std::uint32_t> expectedQuantity;
    std::optional<std::uint32_t> expectedDurability;
    CharacterInventoryItem       item;
    bool                         unlinkEquipmentReferences = false;

    // Removals and debits only: also match item id, quality and package, and no dealing row.
    bool guardItemIdentity = false;
};

struct CharacterItemTradeQuantity
{
    std::uint16_t slot;
    std::uint64_t serverItemId;
    std::uint32_t count;
};

struct CharacterItemPackage
{
    std::uint16_t                       packageId = 0;
    std::vector<CharacterInventoryItem> items;
    // Transient wire projection for linked Trade offers.
    std::vector<CharacterItemTradeQuantity> tradeQuantities{};
};

struct CharacterEquipmentEntry
{
    std::uint16_t              equipSlot    = 0;
    std::uint64_t              serverItemId = 0;
    std::uint32_t              itemId       = 0;
    std::optional<std::size_t> normalItemIndex;
};

struct CharacterEquipment
{
    ClassId                              classId = kNoClassId;
    std::vector<CharacterEquipmentEntry> entries;
};

struct CharacterFoodBonus
{
    std::uint32_t modifierId                = 0;
    std::int32_t  amount                    = 0;
    std::uint16_t attackMagicPotencyApplied = 0;
};

struct CharacterAttributeMedicineBonus
{
    std::uint32_t statusId                                                 = 0U;
    std::uint32_t primaryRequested                                         = 0U;
    std::uint32_t secondaryRequested                                       = 0U;
    std::uint16_t primaryApplied                                           = 0U;
    std::uint16_t secondaryApplied                                         = 0U;
    std::uint16_t attackMagicPotencyApplied                                = 0U;
    bool          operator==(const CharacterAttributeMedicineBonus&) const = default;
};

struct CharacterCore
{
    std::uint32_t              id = 0;
    std::string                name;
    CharacterPosition          position;
    std::uint16_t              actorState           = 0;
    std::uint32_t              currentZoneId        = 0;
    std::uint32_t              destinationZoneId    = 0;
    std::uint8_t               destinationSpawnType = 0;
    std::optional<std::string> currentPrivateArea;
    std::uint32_t              currentPrivateAreaType = 0;
    // Content instance the character occupies. Zero outside content.
    // Map-server transient, never persisted.
    std::uint64_t                           currentContentInstanceId = 0;
    std::uint8_t                            guardian                 = 0;
    std::uint8_t                            birthDay                 = 0;
    std::uint8_t                            birthMonth               = 0;
    std::uint8_t                            initialTown              = 0;
    std::uint8_t                            tribe                    = 0;
    std::uint8_t                            gcCurrent                = 0;
    std::uint8_t                            gcRankLimsa              = 0;
    std::uint8_t                            gcRankGridania           = 0;
    std::uint8_t                            gcRankUldah              = 0;
    std::uint32_t                           currentTitle             = 0;
    ClassId                                 currentJob               = kNoClassId;
    std::uint32_t                           restBonus                = 0;
    std::uint32_t                           achievementPoints        = 0;
    std::uint32_t                           playTime                 = 0;
    std::uint32_t                           homepoint                = 0;
    std::uint8_t                            homepointInn             = 0;
    CharacterParameters                     parameters;
    CharacterClassLevels                    classLevels;
    CharacterClassExperience                classExperience;
    CharacterAttributeAllocation            attributeAllocation;
    CharacterAppearance                     appearance;
    std::vector<CharacterStatusEffect>      statusEffects;
    CharacterChocobo                        chocobo;
    CharacterCompanion                      companion;
    CharacterTimers                         timers;
    CharacterHotbar                         hotbar;
    std::vector<CharacterScenarioQuest>     scenarioQuests;
    std::vector<std::uint32_t>              completedQuests;
    std::vector<std::uint32_t>              unlockedAetherytes;
    std::vector<std::uint32_t>              acquiredCommands; // explicit saved grants, including every learned job action
    std::vector<CharacterVar>               vars;
    std::optional<CharacterJailOrigin>      jailOrigin;
    std::vector<CharacterLocalGuildleve>    localGuildleves;
    std::vector<CharacterRegionalGuildleve> regionalGuildleves;
    std::vector<CharacterNpcLinkshell>      npcLinkshells;
    std::vector<CharacterItemPackage>       itemPackages;
    std::uint64_t                           nextGeneratedServerItemIdFloor = 0;
    CharacterEquipment                      activeEquipment;
    CharacterBazaarState                    bazaar;
    CharacterBattleTemp                     battleTemp;
    std::uint16_t                           gmLevel                                 = 0U; // gates GM chat commands (chara.gm_level)
    std::uint8_t                            anima                                   = kCharacterAnimaCap;
    std::uint32_t                           animaRecoveryTime                       = 0U;
    std::uint64_t                           nextScenarioQuestRegistrationGeneration = 1;
    std::uint32_t                           restBonusCheckpoint                     = 0;
    float                                   restBonusExpRate                        = 0.0F;
    std::uint16_t                           activeLinkshellCrest                    = 0;
    // Reversed before derivation; the persisted Well Fed Extra owns the profile.
    std::vector<CharacterFoodBonus>                foodBonuses;
    std::array<CharacterAttributeMedicineBonus, 7> attributeMedicineBonuses{};
    // Set while inside a content area; trails the struct for positional initializers.
    std::optional<CharacterContentReturn> contentReturn;
    // Persistent GM nameplate badge (chara.gm_badge); trails the struct for the same reason.
    bool gmBadge = false;

    [[nodiscard]] bool IsSexMale() const;

    std::uint64_t RegisterScenarioQuest(CharacterScenarioQuest& quest) noexcept
    {
        quest.registrationGeneration = nextScenarioQuestRegistrationGeneration++;
        return quest.registrationGeneration;
    }

    [[nodiscard]] std::uint32_t EffectiveZoneId() const;
};

inline constexpr std::string_view kGetCharacterRentalChocoboSql =
    "SELECT has_chocobo, has_goobbue, chocobo_appearance, chocobo_name, rental_expire_time "
    "FROM chara_chocobo WHERE character_id = ?";

inline constexpr std::string_view kSaveChocoboRentalSql =
    "INSERT INTO chara_chocobo (character_id, rental_expire_time) VALUES (?, ?) "
    "ON DUPLICATE KEY UPDATE rental_expire_time = ?";

[[nodiscard]] CharacterSaveResult SaveChocoboRental(std::uint32_t characterId, std::uint32_t expiry);
[[nodiscard]] CharacterSaveResult StartChocoboRental(
    CharacterCore& character, std::uint8_t rentalMinutes, std::uint32_t nowSeconds);

inline constexpr std::string_view kGrantChocoboSql =
    "INSERT INTO chara_chocobo "
    "(character_id, has_chocobo, chocobo_appearance, chocobo_name) "
    "VALUES (?, ?, ?, ?) "
    "ON DUPLICATE KEY UPDATE "
    "has_chocobo = ?, chocobo_appearance = ?, chocobo_name = ?";

inline constexpr std::string_view kSetChocoboAppearanceSql =
    "UPDATE chara_chocobo SET "
    "chocobo_appearance = ? "
    "WHERE character_id = ?";

inline constexpr std::string_view kSaveCharacterCompanionSql =
    "INSERT INTO chara_companion "
    "(character_id, skin, personality, coordinate, nickname) "
    "VALUES (?, ?, ?, ?, ?) "
    "ON DUPLICATE KEY UPDATE "
    "skin = ?, personality = ?, coordinate = ?, nickname = ?";

inline constexpr std::string_view kSaveCharacterNpcLinkshellSql =
    "INSERT INTO chara_npc_linkshells "
    "(character_id, npc_linkshell_id, is_calling, is_extra) "
    "VALUES (?, ?, ?, ?) "
    "ON DUPLICATE KEY UPDATE "
    "character_id = ?, npc_linkshell_id = ?, is_calling = ?, is_extra = ?";

inline constexpr std::string_view kSaveCharacterVarSql =
    "INSERT INTO chara_vars "
    "(character_id, name, value, expiry) "
    "VALUES (?, ?, ?, ?) "
    "ON DUPLICATE KEY UPDATE "
    "value = ?, expiry = ?";

inline constexpr std::string_view kIncrementCharacterVarSql =
    // Incrementing a counter must not rewrite an independently set expiry.
    "INSERT INTO chara_vars (character_id, name, value, expiry) "
    "VALUES (?, ?, ?, 0) "
    "ON DUPLICATE KEY UPDATE value = value + ?";

inline constexpr std::string_view kDeleteCharacterVarSql =
    "DELETE FROM chara_vars WHERE character_id = ? AND name = ?";

inline constexpr std::string_view kDeleteCharacterVarsByPrefixSql =
    "DELETE FROM chara_vars WHERE character_id = ? AND name LIKE ? "
    "AND NOT (BINARY LEFT(name,3) IN ('ol:','oL:','Ol:','OL:','mc:','mC:','Mc:','MC:'))";

inline constexpr std::string_view kGetCharacterJailSql =
    "SELECT zone_id, position_x, position_y, position_z, rotation, spawn_type, "
    "private_area, private_area_type FROM chara_jail WHERE character_id = ?";
inline constexpr std::string_view kSaveCharacterJailSql =
    "INSERT INTO chara_jail (character_id, zone_id, position_x, position_y, position_z, "
    "rotation, spawn_type, private_area, private_area_type) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?) "
    "ON DUPLICATE KEY UPDATE zone_id = ?, position_x = ?, position_y = ?, position_z = ?, "
    "rotation = ?, spawn_type = ?, private_area = ?, private_area_type = ?";
inline constexpr std::string_view kDeleteCharacterJailSql =
    "DELETE FROM chara_jail WHERE character_id = ?";

[[nodiscard]] CharacterSaveResult SaveNpcLinkshellChat(
    std::uint32_t characterId,
    std::uint16_t npcLinkshellId,
    bool          isCalling,
    bool          isExtra);
[[nodiscard]] CharacterSaveResult GrantChocobo(
    std::uint32_t    characterId,
    std::uint8_t     appearanceId,
    std::string_view name);
[[nodiscard]] CharacterSaveResult SetChocoboAppearance(
    std::uint32_t characterId,
    std::uint8_t  appearanceId);
[[nodiscard]] CharacterSaveResult SetCompanion(
    std::uint32_t    characterId,
    std::uint8_t     skin,
    std::uint8_t     personality,
    std::int16_t     coordinate,
    std::string_view nickname);

[[nodiscard]] CharacterSaveResult SetCharacterVar(
    std::uint32_t      characterId,
    const std::string& name,
    std::int32_t       value,
    std::uint32_t      expiry);
[[nodiscard]] CharacterSaveResult IncrementCharacterVar(
    std::uint32_t      characterId,
    const std::string& name,
    std::int32_t       delta);
[[nodiscard]] CharacterSaveResult DeleteCharacterVar(
    std::uint32_t      characterId,
    const std::string& name);
[[nodiscard]] CharacterSaveResult DeleteCharacterVarsByPrefix(
    std::uint32_t      characterId,
    const std::string& prefix);

// The stored namespace is ASCII case-insensitive; SQL classifies the actual
// collated target as well, so an incoming Unicode alias cannot bypass it.
[[nodiscard]] constexpr bool IsNormalLootReceiptName(std::string_view name) noexcept
{
    return name.size() >= 3 && (name[0] == 'o' || name[0] == 'O') &&
           (name[1] == 'l' || name[1] == 'L') && name[2] == ':';
}

// Conversion receipts are native inventory authority, including collated aliases.
[[nodiscard]] constexpr bool IsMateriaConversionReceiptName(std::string_view name) noexcept
{
    return name.size() >= 3 && (name[0] == 'm' || name[0] == 'M') &&
           (name[1] == 'c' || name[1] == 'C') && name[2] == ':';
}

[[nodiscard]] constexpr bool IsNativeInventoryReceiptName(std::string_view name) noexcept
{
    return IsNormalLootReceiptName(name) || IsMateriaConversionReceiptName(name);
}

inline constexpr std::string_view kLockCharacterVarOwnerSql =
    "SELECT id FROM chara WHERE id = ? FOR UPDATE";
inline constexpr std::string_view kLockGenericCharacterVarSql =
    "SELECT CAST(name AS BINARY) AS stored_name, value, expiry FROM chara_vars "
    "WHERE character_id = ? AND name = ? FOR UPDATE";
inline constexpr std::string_view kSetGenericCharacterVarSql =
    "INSERT INTO chara_vars (character_id, name, value, expiry) VALUES (?, ?, ?, ?) "
    "ON DUPLICATE KEY UPDATE "
    "value = IF(BINARY LEFT(name,3) IN ('ol:','oL:','Ol:','OL:','mc:','mC:','Mc:','MC:'), value, ?), "
    "expiry = IF(BINARY LEFT(name,3) IN ('ol:','oL:','Ol:','OL:','mc:','mC:','Mc:','MC:'), expiry, ?)";
inline constexpr std::string_view kIncrementGenericCharacterVarSql =
    "INSERT INTO chara_vars (character_id, name, value, expiry) VALUES (?, ?, ?, 0) "
    "ON DUPLICATE KEY UPDATE "
    "value = IF(BINARY LEFT(name,3) IN ('ol:','oL:','Ol:','OL:','mc:','mC:','Mc:','MC:'), value, value + ?)";
inline constexpr std::string_view kDeleteGenericCharacterVarSql =
    "DELETE FROM chara_vars WHERE character_id = ? AND name = ? "
    "AND NOT (BINARY LEFT(name,3) IN ('ol:','oL:','Ol:','OL:','mc:','mC:','Mc:','MC:'))";

enum class GenericVarResultCode
{
    Pending,
    Accepted,
    Reserved,
    Unavailable,
    Unknown
};
enum class GenericVarOperation
{
    Validate,
    Set,
    Increment,
    ClearPrefix
};

// Only the real native outer owner activates/ends this context. Joined work
// never issues START/COMMIT and cannot authorize published projection.
struct GenericVarTransactionContext
{
    bool active = false;
    bool failed = false;
};

struct GenericVarResult
{
    GenericVarResultCode     resultCode   = GenericVarResultCode::Unavailable;
    CharacterRepositoryError error        = static_cast<CharacterRepositoryError>(0);
    std::uint64_t            rowsAffected = 0;

    [[nodiscard]] bool Succeeded() const noexcept
    {
        return resultCode == GenericVarResultCode::Accepted;
    }

    [[nodiscard]] bool Pending() const noexcept
    {
        return resultCode == GenericVarResultCode::Pending;
    }
};

[[nodiscard]] GenericVarResult LockGenericCharacterVarOwner(
    std::uint32_t characterId, GenericVarTransactionContext& context);
[[nodiscard]] GenericVarResult ApplyGenericCharacterVar(
    std::uint32_t characterId, const std::string& name, GenericVarOperation operation, std::int32_t value = 0, std::uint32_t expiry = 0, GenericVarTransactionContext* joined = nullptr);

struct NormalCharacterVarsReadResult
{
    GenericVarResult          result;
    std::vector<CharacterVar> vars;
};

// This is a quiescent read, never an increment replay or native receipt read.
[[nodiscard]] NormalCharacterVarsReadResult ReadNormalCharacterVarsFenced(
    std::uint32_t characterId, std::span<const std::string> literalNames);

[[nodiscard]] CharacterSaveResult SaveCharacterJail(
    std::uint32_t              characterId,
    const CharacterJailOrigin& origin);
[[nodiscard]] CharacterSaveResult DeleteCharacterJail(std::uint32_t characterId);

} // namespace bahamut::map
