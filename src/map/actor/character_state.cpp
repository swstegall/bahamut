#include "character_state.h"
#include "attribute_medicine.h"

#include "character_persistence.h"
#include "character_session_owner.h"

#include "db/database.h"

#include <algorithm>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace bahamut::map
{
namespace
{

[[nodiscard]] constexpr std::size_t appearanceIndex(CharacterAppearanceSlot slot)
{
    return static_cast<std::size_t>(slot);
}

[[nodiscard]] constexpr std::size_t timerIndex(CharacterTimerSlot slot)
{
    return static_cast<std::size_t>(slot);
}

} // namespace

std::optional<std::uint16_t> CharacterClassLevels::GetLevelForClassId(ClassId classId) const
{
    switch (classId)
    {
        case ClassId::Pug:
            return pug;
        case ClassId::Gla:
            return gla;
        case ClassId::Mrd:
            return mrd;
        case ClassId::Arc:
            return arc;
        case ClassId::Lnc:
            return lnc;
        case ClassId::Thm:
            return thm;
        case ClassId::Cnj:
            return cnj;
        case ClassId::Crp:
            return crp;
        case ClassId::Bsm:
            return bsm;
        case ClassId::Arm:
            return arm;
        case ClassId::Gsm:
            return gsm;
        case ClassId::Ltw:
            return ltw;
        case ClassId::Wvr:
            return wvr;
        case ClassId::Alc:
            return alc;
        case ClassId::Cul:
            return cul;
        case ClassId::Min:
            return min;
        case ClassId::Btn:
            return btn;
        case ClassId::Fsh:
            return fsh;
    }

    return std::nullopt;
}

bool CharacterClassLevels::SetLevelForClassId(ClassId classId, std::uint16_t value)
{
    switch (classId)
    {
        case ClassId::Pug:
            pug = value;
            return true;
        case ClassId::Gla:
            gla = value;
            return true;
        case ClassId::Mrd:
            mrd = value;
            return true;
        case ClassId::Arc:
            arc = value;
            return true;
        case ClassId::Lnc:
            lnc = value;
            return true;
        case ClassId::Thm:
            thm = value;
            return true;
        case ClassId::Cnj:
            cnj = value;
            return true;
        case ClassId::Crp:
            crp = value;
            return true;
        case ClassId::Bsm:
            bsm = value;
            return true;
        case ClassId::Arm:
            arm = value;
            return true;
        case ClassId::Gsm:
            gsm = value;
            return true;
        case ClassId::Ltw:
            ltw = value;
            return true;
        case ClassId::Wvr:
            wvr = value;
            return true;
        case ClassId::Alc:
            alc = value;
            return true;
        case ClassId::Cul:
            cul = value;
            return true;
        case ClassId::Min:
            min = value;
            return true;
        case ClassId::Btn:
            btn = value;
            return true;
        case ClassId::Fsh:
            fsh = value;
            return true;
    }

    return false;
}

bool CharacterAttributeAllocation::AllZero() const noexcept
{
    return strength == 0 && vitality == 0 && dexterity == 0 &&
           intelligence == 0 && mind == 0 && piety == 0;
}

std::optional<std::uint32_t> CharacterClassExperience::GetExperienceForClassId(ClassId classId) const
{
    switch (classId)
    {
        case ClassId::Pug:
            return pug;
        case ClassId::Gla:
            return gla;
        case ClassId::Mrd:
            return mrd;
        case ClassId::Arc:
            return arc;
        case ClassId::Lnc:
            return lnc;
        case ClassId::Thm:
            return thm;
        case ClassId::Cnj:
            return cnj;
        case ClassId::Crp:
            return crp;
        case ClassId::Bsm:
            return bsm;
        case ClassId::Arm:
            return arm;
        case ClassId::Gsm:
            return gsm;
        case ClassId::Ltw:
            return ltw;
        case ClassId::Wvr:
            return wvr;
        case ClassId::Alc:
            return alc;
        case ClassId::Cul:
            return cul;
        case ClassId::Min:
            return min;
        case ClassId::Btn:
            return btn;
        case ClassId::Fsh:
            return fsh;
    }

    return std::nullopt;
}

bool CharacterClassExperience::SetExperienceForClassId(ClassId classId, std::uint32_t value)
{
    switch (classId)
    {
        case ClassId::Pug:
            pug = value;
            return true;
        case ClassId::Gla:
            gla = value;
            return true;
        case ClassId::Mrd:
            mrd = value;
            return true;
        case ClassId::Arc:
            arc = value;
            return true;
        case ClassId::Lnc:
            lnc = value;
            return true;
        case ClassId::Thm:
            thm = value;
            return true;
        case ClassId::Cnj:
            cnj = value;
            return true;
        case ClassId::Crp:
            crp = value;
            return true;
        case ClassId::Bsm:
            bsm = value;
            return true;
        case ClassId::Arm:
            arm = value;
            return true;
        case ClassId::Gsm:
            gsm = value;
            return true;
        case ClassId::Ltw:
            ltw = value;
            return true;
        case ClassId::Wvr:
            wvr = value;
            return true;
        case ClassId::Alc:
            alc = value;
            return true;
        case ClassId::Cul:
            cul = value;
            return true;
        case ClassId::Min:
            min = value;
            return true;
        case ClassId::Btn:
            btn = value;
            return true;
        case ClassId::Fsh:
            fsh = value;
            return true;
    }

    return false;
}

std::uint32_t CharacterAppearance::GetId(CharacterAppearanceSlot slot) const
{
    return appearanceIds[appearanceIndex(slot)];
}

std::optional<std::uint16_t> CharacterStatusEffect::ClientStatusId() const
{
    if (statusId < kCharacterStatusEffectIdBase)
    {
        return std::nullopt;
    }

    const std::uint32_t clientStatusId = statusId - kCharacterStatusEffectIdBase;
    if (clientStatusId > std::numeric_limits<std::uint16_t>::max())
    {
        return std::nullopt;
    }

    return static_cast<std::uint16_t>(clientStatusId);
}

std::optional<std::uint16_t> CharacterStatusEffect::PresentedStatusId() const
{
    // Withheld gathering statuses and attribute medicines are server state the client table lacks.
    if (DecodeAttributeMedicineRow(*this).has_value() || IsWithheldClientStatusId(statusId))
    {
        return std::nullopt;
    }
    // Client key = 200000 + wire, plus 0x4350 for a wire id above 0x8000
    // (xivl-decomp:docs/actor/status-wire-translation.md).
    constexpr std::uint32_t kHighRowFirst = 250001U;
    constexpr std::uint32_t kHighRowBase  = kCharacterStatusEffectIdBase + 0x4350U;
    if (statusId > kCharacterStatusEffectIdBase && statusId <= kCharacterStatusEffectIdBase + 0x8000U)
    {
        return static_cast<std::uint16_t>(statusId - kCharacterStatusEffectIdBase);
    }
    if (statusId >= kHighRowFirst && statusId <= kHighRowBase + 0xFFFFU)
    {
        return static_cast<std::uint16_t>(statusId - kHighRowBase);
    }
    return std::nullopt;
}

std::uint32_t CharacterTimers::GetValue(CharacterTimerSlot slot) const
{
    return values[timerIndex(slot)];
}

CharacterAnimaRecovery RecoverCharacterAnima(
    const std::uint8_t  anima,
    const std::uint32_t recoveryTime,
    const std::uint32_t nowSeconds) noexcept
{
    if (recoveryTime == 0U || nowSeconds <= recoveryTime)
    {
        return { std::min(anima, kCharacterAnimaCap), recoveryTime };
    }

    const std::uint32_t elapsed = nowSeconds - recoveryTime;
    const std::uint32_t periods = elapsed / kCharacterAnimaRecoveryInterval;
    if (periods == 0U)
    {
        return { std::min(anima, kCharacterAnimaCap), recoveryTime };
    }

    const std::uint32_t recovered =
        std::min<std::uint32_t>(periods, kCharacterAnimaCap - std::min(anima, kCharacterAnimaCap));
    const std::uint8_t nextAnima = static_cast<std::uint8_t>(
        std::min<std::uint32_t>(kCharacterAnimaCap, anima) + recovered);
    const std::uint32_t nextTime =
        recoveryTime + periods * kCharacterAnimaRecoveryInterval;
    return { nextAnima, nextTime };
}

std::uint32_t CharacterHotbarEntry::PackedCommand() const
{
    return kCharacterHotbarCommandPrefix | commandId;
}

std::uint32_t CharacterScenarioQuest::PackedQuestId() const
{
    return kCharacterScenarioQuestPrefix | questId;
}

std::uint32_t CharacterLocalGuildleve::PackedQuestId() const
{
    return kCharacterGuildleveQuestPrefix | questId;
}

std::uint32_t CharacterCore::EffectiveZoneId() const
{
    return destinationZoneId != 0 ? destinationZoneId : currentZoneId;
}

bool CharacterCore::IsSexMale() const
{
    // Male identities are explicit in data/enums/tribe.yaml; tribe IDs are not parity-based.
    switch (tribe)
    {
        case 1:
        case 3:
        case 4:
        case 6:
        case 8:
        case 10:
        case 14:
        case 15:
            return true;
        default:
            return false;
    }
}

CharacterSaveResult GrantChocobo(
    std::uint32_t    characterId,
    std::uint8_t     appearanceId,
    std::string_view name)
{
    return MakeSaveResult(
        db::PreparedStmt(
            std::string(kGrantChocoboSql),
            characterId,
            static_cast<std::uint32_t>(1),
            appearanceId,
            std::string(name),
            static_cast<std::uint32_t>(1),
            appearanceId,
            std::string(name)),
        "issue player chocobo failed");
}

CharacterSaveResult SetChocoboAppearance(
    std::uint32_t characterId,
    std::uint8_t  appearanceId)
{
    return MakeSaveResult(
        db::PreparedStmt(std::string(kSetChocoboAppearanceSql), appearanceId, characterId),
        "change player chocobo appearance failed");
}

CharacterSaveResult SetCompanion(
    std::uint32_t    characterId,
    std::uint8_t     skin,
    std::uint8_t     personality,
    std::int16_t     coordinate,
    std::string_view nickname)
{
    return MakeSaveResult(
        db::PreparedStmt(
            std::string(kSaveCharacterCompanionSql),
            characterId,
            skin,
            personality,
            coordinate,
            std::string(nickname),
            skin,
            personality,
            coordinate,
            std::string(nickname)),
        "set player companion failed");
}

CharacterSaveResult SetCharacterVar(
    std::uint32_t      characterId,
    const std::string& name,
    std::int32_t       value,
    std::uint32_t      expiry)
{
    if (value == 0)
    {
        return MakeSaveResult(
            db::PreparedStmt(std::string(kDeleteCharacterVarSql), characterId, name),
            "delete character var failed");
    }

    return MakeSaveResult(
        db::PreparedStmt(std::string(kSaveCharacterVarSql), characterId, name, value, expiry, value, expiry),
        "set character var failed");
}

CharacterSaveResult IncrementCharacterVar(
    std::uint32_t      characterId,
    const std::string& name,
    std::int32_t       delta)
{
    return MakeSaveResult(
        db::PreparedStmt(std::string(kIncrementCharacterVarSql), characterId, name, delta, delta),
        "increment character var failed");
}

CharacterSaveResult DeleteCharacterVar(
    std::uint32_t      characterId,
    const std::string& name)
{
    return MakeSaveResult(
        db::PreparedStmt(std::string(kDeleteCharacterVarSql), characterId, name),
        "delete character var failed");
}

CharacterSaveResult DeleteCharacterVarsByPrefix(
    std::uint32_t      characterId,
    const std::string& prefix)
{
    return MakeSaveResult(
        db::PreparedStmt(std::string(kDeleteCharacterVarsByPrefixSql), characterId, prefix + "%"),
        "delete character vars by prefix failed");
}

namespace
{

GenericVarResult genericVarFailure(GenericVarResultCode resultCode, CharacterRepositoryError error)
{
    return { resultCode, error, 0 };
}

bool validVariableSelect(const std::unique_ptr<db::ResultSet>& rows)
{
    return rows && rows->Type() == db::ResultSetType::Select;
}

GenericVarResult classifyGenericTarget(std::uint32_t id, const std::string& name)
{
    auto rows = db::PreparedStmt(std::string(kLockGenericCharacterVarSql), id, name);
    if (!validVariableSelect(rows))
    {
        return genericVarFailure(GenericVarResultCode::Unavailable, CharacterRepositoryError::QueryFailed);
    }
    if (!rows->Next())
    {
        return { GenericVarResultCode::Pending, CharacterRepositoryError::None, 0 };
    }
    if (rows->IsNull("stored_name") || rows->IsNull("value") || rows->IsNull("expiry"))
    {
        return genericVarFailure(GenericVarResultCode::Unavailable, CharacterRepositoryError::InvalidRow);
    }
    const auto stored = rows->GetBlobBytes("stored_name");
    if (stored.empty() || rows->Next())
    {
        return genericVarFailure(GenericVarResultCode::Unavailable, CharacterRepositoryError::InvalidRow);
    }
    if (IsNativeInventoryReceiptName(stored))
    {
        return genericVarFailure(GenericVarResultCode::Reserved, CharacterRepositoryError::InvalidRow);
    }
    return { GenericVarResultCode::Pending, CharacterRepositoryError::None, 0 };
}

GenericVarResult finishGenericVar(GenericVarResult result, GenericVarTransactionContext* joined)
{
    if (joined)
    {
        if (!result.Pending())
        {
            joined->failed = true;
        }
        return result;
    }
    if (!result.Pending())
    {
        const auto error      = db::LastErrorNumber();
        bool       rolledBack = false;
        try
        {
            rolledBack = db::TransactionRollback();
        }
        catch (...)
        {
            rolledBack = false;
        }
        if (!rolledBack || error == db::kServerGoneErrorNumber || error == db::kServerLostErrorNumber)
        {
            return genericVarFailure(GenericVarResultCode::Unknown, CharacterRepositoryError::TransactionFailed);
        }
        return result;
    }
    bool acknowledged = false;
    try
    {
        acknowledged = db::TransactionCommit();
    }
    catch (...)
    {
        acknowledged = false;
    }
    if (!acknowledged)
    {
        // Even an acknowledged later rollback cannot disprove this COMMIT.
        try
        {
            static_cast<void>(db::TransactionRollback());
        }
        catch (...)
        {
        }
        return genericVarFailure(GenericVarResultCode::Unknown, CharacterRepositoryError::TransactionFailed);
    }
    result.resultCode = GenericVarResultCode::Accepted;
    return result;
}

} // namespace

GenericVarResult LockGenericCharacterVarOwner(std::uint32_t id, GenericVarTransactionContext& context)
{
    if (!context.active || context.failed)
    {
        return genericVarFailure(GenericVarResultCode::Unavailable, CharacterRepositoryError::TransactionFailed);
    }
    auto rows = db::PreparedStmt(std::string(kLockCharacterVarOwnerSql), id);
    if (!validVariableSelect(rows))
    {
        context.failed = true;
        return genericVarFailure(GenericVarResultCode::Unavailable, CharacterRepositoryError::QueryFailed);
    }
    if (!rows->Next())
    {
        context.failed = true;
        return genericVarFailure(GenericVarResultCode::Unavailable, CharacterRepositoryError::NotFound);
    }
    if (rows->IsNull("id") || rows->Get<std::uint32_t>("id") != id || rows->Next())
    {
        context.failed = true;
        return genericVarFailure(GenericVarResultCode::Unavailable, CharacterRepositoryError::InvalidRow);
    }
    const CharacterSessionOwnership ownership = LockCharacterSessionOwnership(id);
    if (ownership != CharacterSessionOwnership::Owned)
    {
        context.failed = true;
        return genericVarFailure(
            GenericVarResultCode::Unavailable,
            ownership == CharacterSessionOwnership::Superseded ? CharacterRepositoryError::TransactionFailed : CharacterRepositoryError::QueryFailed);
    }
    return { GenericVarResultCode::Pending, CharacterRepositoryError::None, 0 };
}

GenericVarResult ApplyGenericCharacterVar(
    std::uint32_t id, const std::string& name, GenericVarOperation operation, std::int32_t value, std::uint32_t expiry, GenericVarTransactionContext* joined)
{
    if (operation != GenericVarOperation::ClearPrefix && IsNativeInventoryReceiptName(name))
    {
        return genericVarFailure(GenericVarResultCode::Reserved, CharacterRepositoryError::InvalidRow);
    }
    if (joined && (!joined->active || joined->failed))
    {
        return genericVarFailure(GenericVarResultCode::Unavailable, CharacterRepositoryError::TransactionFailed);
    }
    if (!joined && !db::TransactionStart())
    {
        return genericVarFailure(GenericVarResultCode::Unavailable, CharacterRepositoryError::TransactionFailed);
    }
    GenericVarTransactionContext local{ true, false };
    auto&                        context = joined ? *joined : local;
    try
    {
        auto result = LockGenericCharacterVarOwner(id, context);
        if (result.Pending() && operation != GenericVarOperation::ClearPrefix)
        {
            result = classifyGenericTarget(id, name);
        }
        if (result.Pending() && operation != GenericVarOperation::Validate)
        {
            std::unique_ptr<db::ResultSet> rows;
            if (operation == GenericVarOperation::ClearPrefix)
            {
                rows = db::PreparedStmt(std::string(kDeleteCharacterVarsByPrefixSql), id, name + "%");
            }
            else if (operation == GenericVarOperation::Increment)
            {
                rows = db::PreparedStmt(std::string(kIncrementGenericCharacterVarSql), id, name, value, value);
            }
            else if (value == 0)
            {
                rows = db::PreparedStmt(std::string(kDeleteGenericCharacterVarSql), id, name);
            }
            else
            {
                rows = db::PreparedStmt(std::string(kSetGenericCharacterVarSql), id, name, value, expiry, value, expiry);
            }
            if (!rows || rows->Type() != db::ResultSetType::Update)
            {
                result = genericVarFailure(GenericVarResultCode::Unavailable, CharacterRepositoryError::QueryFailed);
            }
            else
            {
                result.rowsAffected = rows->RowsAffected();
                if (operation != GenericVarOperation::ClearPrefix)
                {
                    auto classified = classifyGenericTarget(id, name);
                    if (!classified.Pending())
                    {
                        result = classified;
                    }
                }
            }
        }
        return finishGenericVar(result, joined);
    }
    catch (...)
    {
        return finishGenericVar(genericVarFailure(GenericVarResultCode::Unavailable, CharacterRepositoryError::QueryFailed), joined);
    }
}

NormalCharacterVarsReadResult ReadNormalCharacterVarsFenced(
    std::uint32_t id, std::span<const std::string> literalNames)
{
    NormalCharacterVarsReadResult output;
    if (!db::TransactionStart())
    {
        output.result = genericVarFailure(GenericVarResultCode::Unavailable, CharacterRepositoryError::TransactionFailed);
        return output;
    }
    GenericVarTransactionContext context{ true, false };
    try
    {
        output.result = LockGenericCharacterVarOwner(id, context);
        if (output.result.Pending())
        {
            for (const auto& name : literalNames)
            {
                if (IsNativeInventoryReceiptName(name))
                {
                    output.result = genericVarFailure(GenericVarResultCode::Reserved, CharacterRepositoryError::InvalidRow);
                    break;
                }
                auto rows = db::PreparedStmt(std::string(kLockGenericCharacterVarSql), id, name);
                if (!validVariableSelect(rows))
                {
                    output.result = genericVarFailure(GenericVarResultCode::Unavailable, CharacterRepositoryError::QueryFailed);
                    break;
                }
                if (!rows->Next())
                {
                    continue;
                }
                const auto stored = rows->GetBlobBytes("stored_name");
                if (rows->IsNull("stored_name") || rows->IsNull("value") || rows->IsNull("expiry") || stored.empty())
                {
                    output.result = genericVarFailure(GenericVarResultCode::Unavailable, CharacterRepositoryError::InvalidRow);
                    break;
                }
                if (IsNativeInventoryReceiptName(stored))
                {
                    output.result = genericVarFailure(GenericVarResultCode::Reserved, CharacterRepositoryError::InvalidRow);
                    break;
                }
                // Reload preserves the caller's literal RAM key. SQL alone
                // determines the collated target; no Unicode normalization.
                CharacterVar var{ name, rows->Get<std::int32_t>("value"), rows->Get<std::uint32_t>("expiry") };
                if (rows->Next())
                {
                    output.result = genericVarFailure(GenericVarResultCode::Unavailable, CharacterRepositoryError::InvalidRow);
                    break;
                }
                output.vars.push_back(std::move(var));
            }
        }
        output.result = finishGenericVar(output.result, nullptr);
    }
    catch (...)
    {
        output.result = finishGenericVar(genericVarFailure(GenericVarResultCode::Unavailable, CharacterRepositoryError::QueryFailed), nullptr);
    }
    if (!output.result.Succeeded())
    {
        output.vars.clear();
    }
    return output;
}

CharacterJailLoadResult LoadCharacterJail(std::uint32_t characterId)
{
    std::unique_ptr<db::ResultSet> rset =
        db::PreparedStmt(std::string(kGetCharacterJailSql), characterId);
    if (rset == nullptr)
    {
        return { CharacterRepositoryError::QueryFailed,
                 { db::DbError::QueryFailed, "character jail query failed" },
                 std::nullopt };
    }
    if (!rset->Next())
    {
        return { CharacterRepositoryError::None, {}, std::nullopt };
    }

    if (rset->IsNull("zone_id") || rset->IsNull("position_x") ||
        rset->IsNull("position_y") || rset->IsNull("position_z") ||
        rset->IsNull("rotation") || rset->IsNull("spawn_type") ||
        rset->IsNull("private_area_type"))
    {
        return { CharacterRepositoryError::InvalidRow,
                 { db::DbError::QueryFailed, "character jail row invalid" },
                 std::nullopt };
    }

    CharacterJailOrigin origin;
    origin.zoneId            = rset->Get<std::uint32_t>("zone_id");
    origin.position.x        = rset->Get<double>("position_x");
    origin.position.y        = rset->Get<double>("position_y");
    origin.position.z        = rset->Get<double>("position_z");
    origin.position.rotation = rset->Get<double>("rotation");
    origin.spawnType         = rset->Get<std::uint16_t>("spawn_type");
    origin.privateAreaType   = rset->Get<std::uint32_t>("private_area_type");
    if (!rset->IsNull("private_area"))
    {
        const std::string privateArea = rset->Get<std::string>("private_area");
        if (!privateArea.empty())
        {
            origin.privateArea = privateArea;
        }
    }
    return { CharacterRepositoryError::None, {}, origin };
}

CharacterSaveResult SaveCharacterJail(
    std::uint32_t              characterId,
    const CharacterJailOrigin& origin)
{
    const std::string privateArea = origin.privateArea.value_or("");
    return MakeSaveResult(
        db::PreparedStmt(
            std::string(kSaveCharacterJailSql),
            characterId,
            origin.zoneId,
            origin.position.x,
            origin.position.y,
            origin.position.z,
            origin.position.rotation,
            origin.spawnType,
            privateArea,
            origin.privateAreaType,
            origin.zoneId,
            origin.position.x,
            origin.position.y,
            origin.position.z,
            origin.position.rotation,
            origin.spawnType,
            privateArea,
            origin.privateAreaType),
        "save character jail failed");
}

CharacterSaveResult DeleteCharacterJail(std::uint32_t characterId)
{
    return MakeSaveResult(
        db::PreparedStmt(std::string(kDeleteCharacterJailSql), characterId),
        "delete character jail failed");
}

CharacterSaveResult SaveNpcLinkshellChat(
    std::uint32_t characterId,
    std::uint16_t npcLinkshellId,
    bool          isCalling,
    bool          isExtra)
{
    return MakeSaveResult(
        db::PreparedStmt(
            std::string(kSaveCharacterNpcLinkshellSql),
            characterId,
            npcLinkshellId,
            isCalling,
            isExtra,
            characterId,
            npcLinkshellId,
            isCalling,
            isExtra),
        "save npc linkshell chat failed");
}

} // namespace bahamut::map
