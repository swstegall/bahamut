-----------------------------------
-- Command: Craft
-- Request decoding, CraftJudge presentation and native synthesis calls.
-- Pure calculations and state transitions belong to globals/crafting/synthesis.
-- Native synthesis owns attempt tokens and inventory save;
-- this command keeps random draws, packets and normal EXP/history.
-----------------------------------

local commandObject = {}

local SELF_REPAIR_COMMAND_ID = bahamut.command.CRAFT_22013

local MENU_CANCEL, MENU_MAINHAND, MENU_OFFHAND, MENU_REQUEST = 0, 1, 2, 3
local MENU_RECENT, MENU_AWARDED, MENU_RECENT_DETAILED, MENU_AWARDED_DETAILED = 7, 8, 9, 10

local CRAFT_FINISH_COMMAND = 22503
local CRAFT_DOUBLE_DOWN_COMMAND = 22504
local CRAFT_WAIT_COMMAND = 22506

local craftCommandStartByClass =
{
    [29] = 22550,
    [30] = 22556,
    [31] = 22562,
    [32] = 22568,
    [33] = 22574,
    [34] = 22580,
    [35] = 22586,
    [36] = 22592,
}

-- Catalog job letter to crafting class. Matches the C++ RecipeCraftersForJob.
local classByJobLetter =
{
    A = 29,
    B = 30,
    C = 31,
    D = 32,
    E = 33,
    F = 34,
    G = 35,
    H = 36,
    CRP = 29,
    BSM = 30,
    ARM = 31,
    GSM = 32,
    LTW = 33,
    WVR = 34,
    ALC = 35,
    CUL = 36,
}

local function jobAllowsClass(job, classId)
    if job == nil or job == '' then return true end

    local allowed = classByJobLetter[string.upper(tostring(job))]
    if allowed == nil then return true end

    return allowed == classId
end

local function filterRecipesForCrafter(recipes, classId)
    if recipes == nil then return {} end

    local out = {}
    for _, recipe in ipairs(recipes) do
        if recipe ~= nil and jobAllowsClass(recipe.job, classId) then
            out[#out + 1] = recipe
        end
    end

    return out
end

-- Raw HarvestJudge/synthesis message ids with no curated enum name yet.
local MSG_INSTABILITY_GAIN = 40106
local MSG_INSTABILITY_CLEAR = 40107
local MSG_DOUBLE_DOWN_FAIL = 40110
local MSG_BUFF_EXPIRY = 40127
local MSG_ABILITY_NO_EFFECT = 40133
local MSG_QUALITY_EXP_BONUS = 40138
local MSG_DURABILITY_RESTORED = 40140

local function isConfirmed(value)
    return value == true or value == 1
end

local function isCrystalIngredient(itemId)
    return itemId ~= nil and itemId >= bahamut.item.CRYSTAL and itemId <= bahamut.item.WATER_CLUSTER
end

local function stackAt(player, itemRef)
    if type(itemRef) ~= 'table' or itemRef.itemPackage == nil or itemRef.slot == nil then
        return nil
    end

    local itemPackage = player:getItemPackage(itemRef.itemPackage)
    if itemPackage == nil then return nil end

    return itemPackage:getItemAtSlot(itemRef.slot)
end

local function safeGetItemData(itemId)
    if getItemData == nil then return nil end

    return getItemData(itemId)
end

local function resolveRepairItem(player, itemRef)
    local item = stackAt(player, itemRef)
    local itemData = item ~= nil and safeGetItemData(item.itemId) or nil
    if item == nil or itemData == nil or itemData.isRepairable ~= true or
        (item.durability or 0) >= (itemData.durability or 0) then
        return nil
    end

    return item
end

-- Decodes the material selection returned by the CraftJudge start widget
-- into recipe material ids plus the selected stack qualities (for the
-- HQ starting-quality mix) and the first two non-crystal stacks (dye).
local function decodeMaterials(player, operationResult)
    local itemIds = {}
    local qualities = {}
    local dyeStacks = {}
    local selectedStacks = {}
    local function push(ref)
        local stack = stackAt(player, ref)
        if stack == nil then return false end

        local itemId = stack.itemId
        if itemId == nil then return false end

        if isCrystalIngredient(itemId) then return true end

        itemIds[#itemIds + 1] = itemId
        qualities[#qualities + 1] = stack.quality or 1
        selectedStacks[#selectedStacks + 1] =
        {
            itemId = itemId,
            packageId = ref.itemPackage,
            slot = ref.slot,
            serverItemId = stack.serverItemId,
            quality = stack.quality or 1,
        }
        if #dyeStacks < 2 then
            dyeStacks[#dyeStacks + 1] = selectedStacks[#selectedStacks]
        end

        return true
    end

    local materialCount = #operationResult - 2
    if materialCount == 8 and not (type(operationResult[3]) == 'table' and
            type(operationResult[3].itemSlots) == 'table') then
        for index = 3, 10 do
            local ref = operationResult[index]
            if type(ref) == 'number' then
                if ref == nil or ref == 0 then
                    -- Empty slots contribute nothing.
                elseif isCrystalIngredient(ref) then
                    -- Crystals resolve through the currency package.
                else
                    itemIds[#itemIds + 1] = ref
                    qualities[#qualities + 1] = 1
                    selectedStacks[#selectedStacks + 1] = { itemId = ref, quality = 1 }
                end
            elseif not push(ref) then
                return nil
            end
        end
    elseif type(operationResult[3]) == 'table' and
        type(operationResult[3].itemSlots) == 'table' then
        local selection = operationResult[3]
        if selection.actorId ~= player.actorId then return nil end

        local length = tonumber(selection.itemSlots.length) or 0
        for index = 0, length - 1 do
            if not push({ itemPackage = selection.itemPackages[index], slot = selection.slots[index] }) then
                return nil
            end
        end

        for index = 4, #operationResult do
            local ref = operationResult[index]
            if ref == nil then
                -- The native item-list decoder retains a legacy nil result slot.
            elseif type(ref) == 'number' then
                if ref ~= 0 and not isCrystalIngredient(ref) then
                    itemIds[#itemIds + 1] = ref
                    qualities[#qualities + 1] = 1
                    selectedStacks[#selectedStacks + 1] = { itemId = ref, quality = 1 }
                end
            elseif not push(ref) then
                return nil
            end
        end
    else
        return nil
    end

    if #itemIds > 8 then return nil end

    while #itemIds < 8 do
        itemIds[#itemIds + 1] = 0
    end

    return itemIds, qualities, dyeStacks, selectedStacks
end

local function getRecipeListForMenu(player, recipeResolver, menuMode, classId)
    local recipeIds = nil
    if menuMode == MENU_RECENT then
        recipeIds = player:getRecentRecipes()
    elseif menuMode == MENU_AWARDED then
        recipeIds = player:getAwardedRecipes()
    end

    if recipeIds == nil then return nil end

    local recipes = {}
    for _, recipeId in ipairs(recipeIds) do
        local recipe = recipeResolver.getRecipeById ~= nil and
            recipeResolver.getRecipeById(recipeId) or nil
        if recipe ~= nil then recipes[#recipes + 1] = recipe end
    end

    return filterRecipesForCrafter(recipes, classId)
end

local craftGlowMessages =
{
    white = bahamut.gameMessage.M40_ITEM_AGLOW_PURE_WHITE_LIGHT,
    yellow = bahamut.gameMessage.M40_ITEM_AGLOW_RADIANT_YELLOW_LIGHT,
    red = bahamut.gameMessage.M40_ITEM_AGLOW_ARDENT_RED_LIGHT,
    prismatic = bahamut.gameMessage.M40_ITEM_AGLOW_COLORS_RAINBOW,
}

local function reportCraftGlow(player, worldMaster, state)
    local orb = bahamut.crafting.synthesis.getOrb(state)
    player:sendGameMessage(worldMaster, craftGlowMessages[orb.name], bahamut.messageType.SYSTEM)
    local elementIds = { fire = 7, ice = 8, wind = 9, earth = 10, lightning = 11, water = 12 }
    local glowIds = { white = 0, yellow = 1, red = 2, prismatic = 3 }
    local element = elementIds[state.instabilityElement]
    local glowId = glowIds[state.glow] or 0
    local elementId = element and element - 6 or 0
    -- Suppress repeated glow updates only within this synthesis.
    if state.reportedGlowId ~= glowId or state.reportedElementId ~= elementId then
        player:setCraftingOrb(glowId, elementId)

        state.reportedGlowId = glowId
        state.reportedElementId = elementId
    end

    if state.reportedInstabilityElement ~= state.instabilityElement then
        if state.reportedInstabilityElement ~= nil then
            player:sendGameMessage(worldMaster, MSG_INSTABILITY_CLEAR,
                bahamut.messageType.SYSTEM, elementIds[state.reportedInstabilityElement])
        end

        if state.instabilityElement ~= nil then
            player:sendGameMessage(worldMaster, MSG_INSTABILITY_GAIN,
                bahamut.messageType.SYSTEM, elementIds[state.instabilityElement])
        end

        state.reportedInstabilityElement = state.instabilityElement
    end
end

local function isRetailCraftAbility(commandId)
    return commandId ~= nil and commandId >= 29502 and commandId <= 29553
end

local function getBaseCraftAction(classId, commandId)
    local startId = craftCommandStartByClass[classId]
    if startId == nil or commandId == nil then return nil end

    local offset = commandId - startId
    if offset < 0 or offset > 5 then return nil end

    if offset % 3 == 0 then return 'standard' end

    if offset % 3 == 1 then return 'rapid' end

    return 'careful'
end

local function getCraftAbilityCommands(state, usedAbilities)
    local ready = {}
    for i = 1, 5 do
        local commandId = state.abilityCommands[i] or 0
        if commandId ~= 0 and not usedAbilities[commandId] then
            ready[#ready + 1] = commandId
        end
    end

    return ready
end

local function containsCommand(commands, commandId)
    for _, readyCommandId in ipairs(commands) do
        if readyCommandId == commandId then return true end
    end

    return false
end

local function pickRecipeElement(recipe)
    local candidates = bahamut.crafting.synthesis.recipeElementCandidates(recipe)
    return candidates[math.random(1, #candidates)]
end

local function rollCraftGlow(state, ignoreAbilityEffects)
    local roll = nil
    if ignoreAbilityEffects or not bahamut.crafting.synthesis.hasBuff(state.buffs.whiteGlow) then
        roll = math.random(1, 100)
    end

    bahamut.crafting.synthesis.rollCraftGlow(state, ignoreAbilityEffects, roll)
end

local function updateCraftInstability(state, failed)
    bahamut.crafting.synthesis.decayCraftInstability(state)
    if failed and not bahamut.crafting.synthesis.hasBuff(state.buffs.preventInstability) and
        math.random(1, 100) <= bahamut.crafting.synthesis.getInstabilityChance(state) then
        bahamut.crafting.synthesis.gainCraftInstability(state, pickRecipeElement(state.recipe))
    end
end

local function reportCraftBuffExpirations(player, worldMaster, expired)
    for _, commandId in ipairs(expired) do
        player:sendGameMessage(worldMaster, MSG_BUFF_EXPIRY, bahamut.messageType.SYSTEM, commandId)
    end
end

local function applyCraftWait(state)
    local loss = bahamut.crafting.synthesis.applyCraftWait(state)
    rollCraftGlow(state, true)
    updateCraftInstability(state, false)
    local expired = bahamut.crafting.synthesis.tickActionBuffs(state)
    return loss, expired
end

local function getCraftState(player, recipe, startQly, startHQ, hand)
    local recipeLevel = recipe ~= nil and player:getCraftingRecipeRank(recipe.id) or
        player:getClassLevel()
    if recipeLevel == nil or recipeLevel == 0 then
        recipeLevel = player:getClassLevel()
    end

    local classId = player:getClass()
    local hqGearChanceBonus = 0
    if recipe ~= nil then
        hqGearChanceBonus = player:getHqGearCraftChanceBonus(recipe.resultItemID) or 0
    end

    return bahamut.crafting.synthesis.getCraftState(
        {
            startQly = startQly,
            startHQ = startHQ,
            hqGearChanceBonus = hqGearChanceBonus,
            recipe = recipe,
            recipeLevel = recipeLevel,
            classId = classId,
            playerLevel = player:getClassLevel(),
            craftsmanship = player:getCraftsmanship(),
            magicCraftsmanship = player:getMagicCraftsmanship(),
            control = player:getCraftControl(),
            qualityAttribute = player:getCraftingQualityAttribute(
                (hand == 2 or hand == 6) and 2 or 1),
            abilityCommands = player:getCraftingSynthesisAbilityTable(),
        })
end

local function applySynthesisAction(player, worldMaster, state, commandId, actionType)
    local successChance = bahamut.crafting.synthesis.getSuccessChance(state, actionType)
    state.waitStreak = 0
    local forceGreat = bahamut.crafting.synthesis.actionBuffApplies(state.buffs.forceGreat, actionType)
    local forceSuccess = forceGreat or
        bahamut.crafting.synthesis.actionBuffApplies(state.buffs.forceSuccess, actionType)
    local success = forceSuccess or math.random(1, 100) <= successChance
    local greatSuccess = success and not bahamut.crafting.synthesis.hasBuff(state.buffs.preventGreatSuccess) and
        (forceGreat or math.random(1, 100) <= bahamut.crafting.synthesis.getGreatSuccessChance(state))
    local chaotic = not success and state.instabilityElement ~= nil and
        not bahamut.crafting.synthesis.hasBuff(state.buffs.preventInstability) and
        math.random(1, 100) <= bahamut.crafting.synthesis.getInstabilityChance(state,
            bahamut.crafting.synthesis.balance.chaoticChanceOnUnstableFailure)
    local durabilityRoll, progressRoll
    if actionType == 'standard' then
        durabilityRoll = math.random(bahamut.crafting.synthesis.balance.standardDurabilityMin,
            bahamut.crafting.synthesis.balance.standardDurabilityMax)
        progressRoll = math.random(-2, 0)
    elseif actionType ~= 'rapid' then
        durabilityRoll = math.random(bahamut.crafting.synthesis.balance.carefulDurabilityMin,
            bahamut.crafting.synthesis.balance.carefulDurabilityMax)
        progressRoll = math.random(3, 5)
    end

    local progressGain, durabilityLoss, qualityGain = bahamut.crafting.synthesis.applySynthesisAction(
        state, actionType, success, greatSuccess, chaotic, durabilityRoll, progressRoll)
    player:sendGameMessage(worldMaster, bahamut.gameMessage.CRAFT_COMMAND_USED,
        bahamut.messageType.SYSTEM, commandId, state.lastOutcome)
    if progressGain > 0 then
        player:sendGameMessage(worldMaster, bahamut.gameMessage.PROGRESS_INCREASE,
            bahamut.messageType.SYSTEM, progressGain)
    end

    if durabilityLoss > 0 then
        player:sendGameMessage(worldMaster, bahamut.gameMessage.DURABILITY_DECREASE,
            bahamut.messageType.SYSTEM, durabilityLoss)
    end

    if qualityGain > 0 then
        player:sendGameMessage(worldMaster, bahamut.gameMessage.QUALITY_INCREASE,
            bahamut.messageType.SYSTEM, qualityGain)
    end

    if not chaotic then updateCraftInstability(state, not success) end

    reportCraftBuffExpirations(player, worldMaster, bahamut.crafting.synthesis.tickActionBuffs(state))
    rollCraftGlow(state)
    return success
end

local function applyCraftAbility(player, worldMaster, state, commandId, usedAbilities)
    if usedAbilities[commandId] then return false end

    local hastyRoll = commandId == 29502 and math.random(1, 100) or nil
    local result = bahamut.crafting.synthesis.applyCraftAbility(state, commandId, usedAbilities, hastyRoll)
    if result.invalid then
        player:sendMessage(bahamut.messageType.SYSTEM, '',
            'That synthesis ability cannot be used.')
        return false
    end

    local hasEffect = result.hasEffect
    local outcome = result.outcome
    local progressGain = result.progressGain
    local qualityGain = result.qualityGain
    local durabilityRestored = result.durabilityRestored
    local beforeCommands = result.beforeCommands

    if hasEffect then
        player:sendGameMessage(worldMaster, bahamut.gameMessage.CRAFT_COMMAND_USED,
            bahamut.messageType.SYSTEM, commandId, outcome)
    else
        player:sendGameMessage(worldMaster, MSG_ABILITY_NO_EFFECT,
            bahamut.messageType.SYSTEM, commandId)
    end

    if progressGain > 0 then
        player:sendGameMessage(worldMaster, bahamut.gameMessage.PROGRESS_INCREASE,
            bahamut.messageType.SYSTEM, progressGain)
    end

    if qualityGain > 0 then
        player:sendGameMessage(worldMaster, bahamut.gameMessage.QUALITY_INCREASE,
            bahamut.messageType.SYSTEM, qualityGain)
    end

    if durabilityRestored > 0 then
        player:sendGameMessage(worldMaster, MSG_DURABILITY_RESTORED,
            bahamut.messageType.SYSTEM, durabilityRestored)
    end

    reportCraftBuffExpirations(player, worldMaster,
        bahamut.crafting.synthesis.expiredCraftBuffCommands(beforeCommands, state))

    return true
end

local function craftExperienceAward(player, recipeRank, state)
    local qualityGained = math.max(0, state.quality - state.initialQuality)
    local qualityBonusPercent = player:getCraftingQualityExperienceBonusPercent(qualityGained)
    local exp = player:getCraftingSynthesisExperience(recipeRank, qualityGained)
    return exp > 0 and bahamut.crafting.synthesis.clamp(exp, 1, 75000) or 0, qualityBonusPercent
end

local function presentCraftExperience(player, synthesisToken, qualityBonusPercent)
    if qualityBonusPercent > 0 then
        player:sendGameMessage(getWorldMaster(), MSG_QUALITY_EXP_BONUS,
            bahamut.messageType.SYSTEM, qualityBonusPercent)
    end

    player:publishSynthesisExperience(synthesisToken)
end

local function assessCraftQuality(player, commandactor, craftJudge, recipe, state)
    if math.random(1, 100) <= state.hqChance then
        return 2, false
    end

    local doubleDownBonus = player:getDoubleDownCraftChanceBonus() or 0

    local baseDoubleDownChance, doubleDownChance =
        bahamut.crafting.synthesis.getDoubleDownChances(state, doubleDownBonus)

    if baseDoubleDownChance <= 0 or doubleDownChance <= 0 then
        return 1, false
    end

    callClientFunction(player, 'delegateCommand', craftJudge, 'updateInfo', commandactor,
        state.progress, state.durability, state.quality,
        recipe.resultItemID, 1, recipe.resultQuantity, doubleDownChance)

    local choice = callClientFunction(player, 'delegateCommand', craftJudge, 'craftTuningUI',
        commandactor, CRAFT_FINISH_COMMAND, CRAFT_DOUBLE_DOWN_COMMAND)

    if choice ~= CRAFT_DOUBLE_DOWN_COMMAND then
        return 1, false
    end

    player:sendGameMessage(getWorldMaster(), bahamut.gameMessage.M40_USE_DOUBLE_DOWN,
        bahamut.messageType.SYSTEM)
    if math.random(1, 100) <= doubleDownChance then
        return 2, false
    end

    player:sendGameMessage(getWorldMaster(), MSG_DOUBLE_DOWN_FAIL,
        bahamut.messageType.SYSTEM, player)
    return 1, true
end

local function appendInventoryOperation(
    operations,
    kind,
    packageId,
    itemId,
    quantity,
    quality,
    slot,
    serverItemId)
    for _, operation in ipairs(operations) do
        if operation.kind == kind and operation.packageId == packageId and
            operation.itemId == itemId and operation.quality == quality and
            operation.slot == slot and operation.serverItemId == serverItemId then
            operation.quantity = operation.quantity + quantity
            return
        end
    end

    operations[#operations + 1] =
    {
        kind = kind,
        packageId = packageId,
        itemId = itemId,
        quantity = quantity,
        quality = quality,
        slot = slot,
        serverItemId = serverItemId,
    }
end

-- Keep inventory instance identity exact across the Lua number boundary.
local function exactServerItemId(value)
    if type(value) == 'string' and value:match('^[1-9]%d*$') then
        return value
    end

    if type(value) == 'number' and value >= 1 and
        value <= bahamut.utils.MAX_SAFE_INTEGER and value % 1 == 0 then
        return string.format('%.0f', value)
    end

    return nil
end

local function buildCraftOperations(recipe, resultItemId, resultQuality, selectedStacks, supplied)
    if recipe == nil or type(recipe.getMaterials) ~= 'function' then return nil end

    local operations = {}
    local materials = recipe:getMaterials()
    if type(materials) ~= 'table' then return nil end

    local consumedSelections = {}
    for _, rawItemId in ipairs(materials) do
        local itemId = tonumber(rawItemId)
        if itemId == nil or itemId < 0 or itemId % 1 ~= 0 then return nil end

        if itemId > 0 then
            local selected = nil
            if selectedStacks ~= nil then
                for index, stack in ipairs(selectedStacks) do
                    if not consumedSelections[index] and stack.itemId == itemId then
                        consumedSelections[index] = true
                        selected = stack
                        break
                    end
                end

                if selected == nil and not supplied then return nil end
            end

            if selected ~= nil and selected.slot ~= nil then
                local slot = tonumber(selected.slot)
                local serverItemId = exactServerItemId(selected.serverItemId)
                local quality = tonumber(selected.quality)
                if selected.packageId ~= bahamut.inventoryLocation.NORMAL or
                    slot == nil or slot < 0 or slot % 1 ~= 0 or
                    serverItemId == nil or quality == nil or quality < 0 or
                    quality % 1 ~= 0 then
                    return nil
                end

                -- A supplied craft debits every owned stack that raises starting quality.
                if not supplied or quality > 1 then
                    appendInventoryOperation(operations, 'removeItemAtSlot',
                        selected.packageId, itemId, 1, quality, slot, serverItemId)
                end
            elseif not supplied then
                appendInventoryOperation(operations, 'removeItem',
                    bahamut.inventoryLocation.NORMAL, itemId, 1)
            end
        end
    end

    if selectedStacks ~= nil then
        for index in ipairs(selectedStacks) do
            if not consumedSelections[index] then return nil end
        end
    end

    for _, crystal in ipairs(
        {
            { recipe.crystalId1, recipe.crystalQuantity1 },
            { recipe.crystalId2, recipe.crystalQuantity2 },
        }) do
        local itemId = tonumber(crystal[1]) or 0
        local quantity = tonumber(crystal[2]) or 0
        if itemId < 0 or quantity < 0 or itemId % 1 ~= 0 or quantity % 1 ~= 0 then
            return nil
        end

        if not supplied and itemId > 0 and quantity > 0 then
            appendInventoryOperation(operations, 'removeItem',
                bahamut.inventoryLocation.CURRENCY, itemId, quantity)
        end
    end

    local outputItemId = tonumber(resultItemId)
    local outputQuantity = tonumber(recipe.resultQuantity)
    if outputItemId == nil or outputItemId <= 0 or outputItemId % 1 ~= 0 or
        outputQuantity == nil or outputQuantity <= 0 or outputQuantity % 1 ~= 0 then
        return nil
    end

    appendInventoryOperation(operations, 'addItem',
        bahamut.inventoryLocation.NORMAL, outputItemId, outputQuantity, resultQuality)
    return operations
end

local function applyInventoryBatch(player, operations)
    if operations == nil then
        return false, 'unavailable'
    end

    local applied, errorCode = player:applyInventoryOperations(operations)
    if applied ~= true then return false, errorCode end

    return true
end

local function sendCraftOperationFailure(player, errorCode)
    local normalizedError = type(errorCode) == 'string' and
        string.lower(errorCode):gsub('[^%a]', '') or ''
    if normalizedError == 'full' or normalizedError == 'inventoryfull' then
        player:sendGameMessage(getWorldMaster(), bahamut.gameMessage.INVENTORY_FULL,
            bahamut.messageType.SYSTEM)
    elseif normalizedError == 'insufficientresource' then
        player:sendGameMessage(getWorldMaster(), bahamut.gameMessage.CANNOT_SYNTHESIZE,
            bahamut.messageType.SYSTEM)
    else
        player:sendMessage(bahamut.messageType.SYSTEM, '',
            'Synthesis could not be completed.')
    end
end

local function buildDyeOperations(recipe, dyeInfo, dyeStacks)
    if recipe == nil or type(dyeInfo) ~= 'table' then return nil end

    local equipmentItemId = tonumber(dyeInfo.equipmentItemId)
    local dyeItemId = tonumber(dyeInfo.dyeItemId)
    local resultItemId = tonumber(recipe.resultItemID)
    if equipmentItemId == nil or dyeItemId == nil or resultItemId == nil or
        equipmentItemId <= 0 or dyeItemId <= 0 or resultItemId <= 0 or
        equipmentItemId % 1 ~= 0 or dyeItemId % 1 ~= 0 or resultItemId % 1 ~= 0 then
        return nil
    end

    local equipmentStack
    for _, stack in ipairs(dyeStacks or {}) do
        if stack.itemId == equipmentItemId then equipmentStack = stack end
    end

    local serverItemId = equipmentStack and exactServerItemId(equipmentStack.serverItemId)
    local equipmentSlot = equipmentStack and tonumber(equipmentStack.slot)
    if equipmentStack == nil or
        equipmentStack.packageId ~= bahamut.inventoryLocation.NORMAL or
        equipmentSlot == nil or equipmentSlot < 0 or equipmentSlot % 1 ~= 0 or
        serverItemId == nil then
        return nil
    end

    local quality = tonumber(equipmentStack.quality) or 1
    local operations = {}
    appendInventoryOperation(operations, 'removeItem',
        bahamut.inventoryLocation.NORMAL, dyeItemId, 1)
    appendInventoryOperation(operations, 'removeItemAtSlot',
        bahamut.inventoryLocation.NORMAL, equipmentItemId, 1,
        nil, equipmentSlot, serverItemId)
    appendInventoryOperation(operations, 'addItem',
        bahamut.inventoryLocation.NORMAL, resultItemId, 1, quality)
    operations[#operations].sourceItem =
    {
        packageId = bahamut.inventoryLocation.NORMAL,
        slot = equipmentSlot,
        serverItemId = serverItemId,
        itemId = equipmentItemId,
    }
    return operations, quality
end

local function applyDyeResult(player, recipe, dyeInfo, dyeStacks)
    local operations, quality = buildDyeOperations(recipe, dyeInfo, dyeStacks)
    if operations == nil then return false, 'unavailable' end

    local applied, errorCode = applyInventoryBatch(player, operations)
    if not applied then return false, errorCode end

    return true, quality
end

local function completeCraft(
    player,
    commandactor,
    craftJudge,
    recipe,
    recipeRank,
    state,
    selectedStacks,
    synthesisToken,
    localAttempt)
    local resultQuality, resultLost = 1, false
    if localAttempt == nil then
        resultQuality, resultLost = assessCraftQuality(player, commandactor, craftJudge,
            recipe, state)
    end

    callClientFunction(player, 'delegateCommand', craftJudge, 'closeCraftProgressWidget',
        commandactor)

    if resultLost then
        player:playCraftingCompletion(false, false)

        wait(8)
        return false
    end

    local resultItemId = recipe.resultItemID
    if localAttempt == nil then
        resultItemId = player:getCraftingResultItemId(recipe.id, resultQuality) or resultItemId
    elseif resultQuality == 2 then
        local hqPairs =
        {
            [10011178] = 10011159,
            [10011179] = 10011160,
            [10011180] = 10011161,
            [10011181] = 10011162,
            [10011182] = 10011163,
            [10011183] = 10011164,
            [10011184] = 10011165,
            [10011185] = 10011166,
            [10011186] = 10011167,
            [10011187] = 10011168,
            [10011188] = 10011169,
            [10011189] = 10011170,
            [10011190] = 10011171,
            [10011191] = 10011172,
            [10011192] = 10011173,
            [10011193] = 10011174,
            [10011194] = 10011175,
            [10011195] = 10011176,
            [10011196] = 10011177,
        }
        resultItemId = hqPairs[resultItemId] or resultItemId
    end

    local grantedQuality = resultQuality
    if resultItemId ~= recipe.resultItemID then grantedQuality = 1 end

    local experience, qualityBonusPercent = 0, 0
    if localAttempt == nil then
        experience, qualityBonusPercent = craftExperienceAward(player, recipeRank, state)
    end

    local operations = buildCraftOperations(recipe, resultItemId, grantedQuality, selectedStacks, localAttempt ~= nil)
    local applied, errorCode = false, 'unavailable'
    if localAttempt ~= nil then
        if operations ~= nil then
            applied, errorCode = player:completeLocalGuildleveSynthesis(
                synthesisToken, operations, experience, state.quality)
        end
    elseif operations ~= nil then
        applied, errorCode = player:completeSynthesis(synthesisToken, operations, experience,
            qualityBonusPercent)
    end

    if not applied then
        if errorCode == 'synthesisReloadRequired' then
            return nil
        end

        sendCraftOperationFailure(player, errorCode)
        player:playCraftingCompletion(false, false)

        wait(8)
        return false
    end

    player:sendGameMessage(getWorldMaster(), bahamut.gameMessage.ITEM_CREATED,
        bahamut.messageType.SYSTEM, player, resultItemId, grantedQuality, recipe.resultQuantity)
    player:playCraftingCompletion(true, resultQuality == 2)

    if localAttempt ~= nil then
        local result = player:getLocalGuildleveCraftResults(localAttempt.guildleveId)
        if result ~= nil and result.guildleveId == localAttempt.guildleveId and
            result.variant == localAttempt.variant and result.generation == localAttempt.generation and
            result.objectiveCreditHeld == false and result.reservationPending == false and
            result.objectiveQuantity == localAttempt.objectiveQuantity then
            local produced = tonumber(result.producedQuantity)
            if produced ~= nil then
                local message = result.objectiveComplete and bahamut.gameMessage.CRAFT_QUEST_ITEMS_COMPLETE or
                    bahamut.gameMessage.CRAFT_QUEST_PROGRESS
                attentionMessage(player, message, localAttempt.guildleveId, produced, result.objectiveQuantity)
                if result.appraisalHeld == false then
                    player:sendMessage(bahamut.messageType.SYSTEM, '', string.format(
                        'Local leve performance rating: %d. Projected reward quantity: %d.',
                        result.appraisalRating, result.plannedRewardQuantity))
                end
            end
        end
    end

    if localAttempt == nil then
        player:addRecentRecipe(recipe.id)
        player:addAwardedRecipe(recipe.id)
    end

    presentCraftExperience(player, synthesisToken, qualityBonusPercent)
    wait(4.5)
    return true
end

local function failCraft(player, commandactor, craftJudge)
    callClientFunction(player, 'delegateCommand', craftJudge, 'closeCraftProgressWidget',
        commandactor)
    player:playCraftingCompletion(false, false)

    player:sendMessage(bahamut.messageType.SYSTEM, '', 'Synthesis fails.')
    wait(8)
end

-- Computes the 1.21 starting-quality mix from the selected stacks without
-- consuming anything: each material occurrence contributes one unit of its
-- (minimum 10) item level, HQ units to both sides of the ratio.
local function startingQualityForSelection(player, materials, qualities)
    local levels = {}
    for i = 1, #materials do
        local itemId = materials[i]
        if itemId ~= nil and itemId ~= 0 then
            local data = safeGetItemData(itemId)
            levels[i] = data ~= nil and data.level or 0
        end
    end

    return bahamut.crafting.synthesis.startingQualityForSelection(materials, qualities, levels)
end

function commandObject.startCrafting(
    player,
    commandactor,
    craftJudge,
    hand,
    recipe,
    quest,
    startDur,
    startQly,
    startHQ,
    selectedStacks)
    local mainHand = (hand == 2 or hand == 6) and 2 or 1
    local worldMaster = getWorldMaster()
    local usedAbilities = {}
    local synthesisSucceeded = false

    if recipe == nil then
        player:sendGameMessage(worldMaster, bahamut.gameMessage.CANNOT_SYNTHESIZE,
            bahamut.messageType.SYSTEM)
        return false
    end

    local recipeRank = player:getCraftingRecipeRank(recipe.id)
    if recipeRank == nil or recipeRank == 0 then
        recipeRank = recipe.level or player:getClassLevel()
    end

    local localAttempt = quest ~= nil and quest.guildleveId ~= nil and quest or nil
    if localAttempt ~= nil and not commandObject.isLocalLeve(localAttempt.guildleveId) then
        sendCraftOperationFailure(player, 'unavailable')
        return false
    end

    local synthesisToken = nil
    local operations = buildCraftOperations(recipe, recipe.resultItemID, 1, selectedStacks, localAttempt ~= nil)
    local errorCode = 'unavailable'
    if localAttempt ~= nil then
        if operations ~= nil then
            synthesisToken, errorCode = player:beginLocalGuildleveSynthesis(
                recipe.id, operations, mainHand - 1, localAttempt.guildleveId,
                localAttempt.variant, localAttempt.generation)
        end
    elseif operations ~= nil then
        synthesisToken, errorCode = player:beginSynthesis(recipe.id, operations, mainHand - 1)
    end

    if type(synthesisToken) ~= 'string' then
        sendCraftOperationFailure(player, errorCode)
        return false
    end

    player:changeState(30 + mainHand)
    player:changeMusic(bahamut.musicMode.FADE_IN, bahamut.musicSong.BY_DESIGN)

    local state = getCraftState(player, recipe, startQly or 0, startHQ or 0, hand)
    state.recipeLevel = recipeRank
    callClientFunction(player, 'delegateCommand', craftJudge, 'openCraftProgressWidget',
        commandactor, state.durability, state.quality, state.hqChance)
    reportCraftGlow(player, worldMaster, state)

    while true do
        if state.durability <= 0 then
            failCraft(player, commandactor, craftJudge)
            break
        elseif state.progress >= 100 then
            synthesisSucceeded = completeCraft(
                player, commandactor, craftJudge, recipe, recipeRank, state,
                selectedStacks, synthesisToken, localAttempt)
            if synthesisSucceeded == nil then return nil end

            break
        end

        local abilityCommands = getCraftAbilityCommands(state, usedAbilities)
        -- Order 1 or 2 makes the client list Wait itself, which keeps five abilities
        -- within the 0x40-byte argument stream.
        local choice = callClientFunction(player, 'delegateCommand', craftJudge, 'craftCommandUI',
            commandactor, player:getClass(), mainHand, unpack(abilityCommands))

        if choice == nil or choice == false or choice == 22507 then
            callClientFunction(player, 'delegateCommand', craftJudge, 'closeCraftProgressWidget',
                commandactor)
            break
        end

        if choice == 0 or choice == CRAFT_WAIT_COMMAND then
            local durabilityLoss, expired = applyCraftWait(state)
            player:sendGameMessage(worldMaster, bahamut.gameMessage.DURABILITY_DECREASE,
                bahamut.messageType.SYSTEM, durabilityLoss)
            reportCraftBuffExpirations(player, worldMaster, expired)
            reportCraftGlow(player, worldMaster, state)
            callClientFunction(player, 'delegateCommand', craftJudge, 'updateInfo', commandactor,
                state.progress, state.durability, state.quality, nil, nil, nil, state.hqChance)
        else
            local actionType = getBaseCraftAction(player:getClass(), choice)
            local allowedCraftAbility = not isRetailCraftAbility(choice) or
                containsCommand(abilityCommands, choice)
            if (actionType == nil and not isRetailCraftAbility(choice)) or
                not allowedCraftAbility then
                player:sendMessage(bahamut.messageType.SYSTEM, '',
                    'That synthesis command cannot be used.')
                callClientFunction(player, 'delegateCommand', craftJudge, 'updateInfo',
                    commandactor, state.progress, state.durability, state.quality,
                    nil, nil, nil, state.hqChance)
            else
                local animation, actionDelay
                if actionType ~= nil then
                    local offhand = mainHand == 2
                    local bank = actionType == 'standard' and 2 or
                        (actionType == 'rapid' and 1 or 3)
                    if offhand then bank = bank + 3 end

                    animation = 0x10000000 + bank * 0x1000
                    actionDelay = 3
                else
                    animation = mainHand == 2 and 0x1000A002 or bahamut.animation.CRAFT_COMMAND_29531
                    actionDelay = 80 / 30
                end

                player:playAnimation(animation)
                wait(actionDelay)
                if actionType ~= nil then
                    applySynthesisAction(player, worldMaster, state, choice, actionType)
                    player:playCraftingStepResult(choice, state.lastOutcome)
                else
                    applyCraftAbility(player, worldMaster, state, choice, usedAbilities)
                end

                callClientFunction(player, 'delegateCommand', craftJudge, 'updateInfo',
                    commandactor, state.progress, state.durability, state.quality,
                    nil, nil, nil, state.hqChance)
                reportCraftGlow(player, worldMaster, state)
            end
        end
    end

    if synthesisToken ~= nil then
        player:cancelSynthesis(synthesisToken)
    end

    player:changeState(30)
    player:setCraftingOrb(0, 0)

    -- The second value marks a synthesis that ran, unlike a refused start.
    return synthesisSucceeded, true
end

-- An owned high-quality replacement is debited by every synthesis that selects it.
local function hasHighQualityStack(selectedStacks)
    for _, stack in ipairs(selectedStacks or {}) do
        if (tonumber(stack.quality) or 1) > 1 then return true end
    end

    return false
end

-- Items produced by the given attempt generation, or nil when its results cannot be read.
local function producedQuantity(player, guildleveId, generation)
    local result = player:getLocalGuildleveCraftResults(guildleveId)
    return result ~= nil and result.generation == generation and
        tonumber(result.producedQuantity) or nil
end

-- Asks whether to craft again after a local synthesis, credited or not. True only for reply 1
-- while the commission is Active, short of its target and has attempts left. Call:
-- xivl-captures:studies/local-guildleve-dialogue/README.md, askContinueLocalleve rows.
local function askContinueLocalLeve(player, commandactor, craftJudge, quest)
    local attempt = player:getLocalGuildleveAttempt(quest.guildleveId)
    if attempt == nil or attempt.guildleveId ~= quest.guildleveId or
        attempt.generation ~= quest.generation then
        return false
    end

    local produced = producedQuantity(player, quest.guildleveId, quest.generation)
    if produced == nil then return false end

    local answer = callClientFunction(player, 'delegateCommand', craftJudge,
        'askContinueLocalleve', commandactor, quest.guildleveId, attempt.objectiveItemId,
        produced, attempt.objectiveQuantity, attempt.attemptsRemaining)
    return answer == 1 and attempt.state == 1 and attempt.attemptsRemaining > 0 and
        produced < attempt.objectiveQuantity
end

function commandObject.isCraftQuest(id)
    return id ~= nil and id >= 110300 and id <= 110505
end

function commandObject.isLocalLeve(id)
    local registry = bahamut.guildleve
    local definition = registry ~= nil and type(registry.getById) == 'function' and
        registry.getById(id) or nil
    return definition ~= nil and definition.category == 'local' and
        type(registry._localCatalog) == 'table' and definition.catalog ~= nil and
        definition.catalog == registry._localCatalog[id] and type(definition.filterRecipes) == 'function'
end

function commandObject.getCraftQuest(player, craftJudge, commandactor)
    while true do
        local questActor = callClientFunction(player, 'delegateCommand', craftJudge,
            'selectCraftQuest', commandactor)
        -- The pick answers with the quest actor; anything else is a cancel.
        if type(questActor) ~= 'table' or type(questActor.actorId) ~= 'number' then return nil end

        local questId = questActor.actorId - bahamut.actorId.QUEST_MASK
        if commandObject.isCraftQuest(questId) then
            local quest = player:getQuest(questId)
            if quest == nil then return nil end

            -- The detail widget reads the same phase and values as the journal.
            local definition = Quest.getByQuestId(questId)
            local info = {}
            if definition ~= nil and definition.getJournalInformation ~= nil then
                info = { definition.getJournalInformation(player, quest) }
            end

            local confirmed = callClientFunction(player, 'delegateCommand', craftJudge,
                'cfmQst', commandactor, quest:getQuestId(), quest:getPhase(), info[1] or 0,
                info[2] or 0, info[3] or 0, info[4] or 0, info[5] or 0)
            if confirmed == true then
                player:sendGameMessage(craftJudge, 21, bahamut.messageType.SYSTEM)
                return quest
            end
        elseif commandObject.isLocalLeve(questId) then
            local attempt = player:getLocalGuildleveAttempt(questId) or nil
            if attempt == nil or attempt.guildleveId ~= questId or attempt.reconciliationHold or
                attempt.recommendedClass ~= player:getClass() or
                (attempt.state ~= 0 and attempt.state ~= 1) then
                player:sendGameMessage(getWorldMaster(), bahamut.gameMessage.CANNOT_UNDERTAKE,
                    bahamut.messageType.SYSTEM)
                return nil
            end

            if attempt.attemptsRemaining == 0 then
                player:sendGameMessage(getWorldMaster(),
                    bahamut.gameMessage.LEVE_MATERIALS_USED_UP, bahamut.messageType.SYSTEM)
                return nil
            end

            -- xivl-captures:studies/local-guildleve-dialogue/README.md, confirmLeve row.
            -- The produced count shows as Items Complete, the 1 gates the Progress block and the
            -- trailing 0 shows nothing.
            local produced = producedQuantity(player, questId, attempt.generation) or 0
            local accepted = callClientFunction(player, 'delegateCommand', craftJudge,
                'confirmLeve', commandactor, questId, attempt.variant, attempt.objectiveItemId,
                produced, attempt.attemptsRemaining, 1, 0)
            -- Only true accepts.
            if accepted == true then return attempt end
        else
            player:sendGameMessage(getWorldMaster(), bahamut.gameMessage.CANNOT_UNDERTAKE,
                bahamut.messageType.SYSTEM)
            return nil
        end
    end
end

-- Returns widget state that must remain local to the current event coroutine.
function commandObject.closeCraftStartWidget(player, craftJudge, commandactor)
    callClientFunction(player, 'delegateCommand', craftJudge, 'closeCraftStartWidget',
        commandactor)
    return false
end

function commandObject.onEventStarted(
    player,
    commandactor,
    triggerName,
    arg1,
    arg2,
    arg3,
    arg4,
    checkedActorId)
    local commandActorId = commandactor ~= nil and tonumber(commandactor.actorId) or nil
    -- xivl-client-scripts:docs/repair-request-client-contract.md, ready command 22012.
    if commandActorId ~= nil and commandActorId % 0x10000 == 22012 then
        player:repairBazaarItem()
        player:endEvent()
        return
    end

    if commandActorId ~= nil and commandActorId % 0x10000 == SELF_REPAIR_COMMAND_ID then
        -- Self-repair: validate the client-supplied slot, then restore it
        -- server-side. resolveRepairItem rejects unknown, full-durability,
        -- and non-repairable targets; the package call re-validates in C++.
        -- The reference must name the caller; a peer actor is refused.
        if type(arg2) == 'table' and arg2.actorId == player.actorId and
            resolveRepairItem(player, arg2) ~= nil then
            local repairPackage = player:getItemPackage(arg2.itemPackage)
            if repairPackage ~= nil then
                repairPackage:repairItemAtSlot(arg2.slot)
            end
        end

        player:endEvent()
        return
    end

    -- These materia commands share the client CraftCommand class. Keep them
    -- inactive until their own item authority and transaction are available.
    if commandActorId ~= nil then
        local commandId = commandActorId % 0x10000
        if commandId == 22014 or commandId == bahamut.command.CRAFT_22015 or commandId == 22016 then
            player:endEvent()
            return
        end
    end

    local craftStartWidgetOpen = false
    local craftJudge = getStaticActor('CraftJudge')
    local recipeResolver = getRecipeResolver()
    local worldMaster = getWorldMaster()

    local operationResult
    local operationMode = -1
    local recipeMode = -1

    local isRequestedItemsMode = false
    local recentRecipes
    local awardedRecipes

    local classId = player:getClass()
    local currentCraftQuest = nil
    local currentCraftQuestGuildleve = nil
    local resumeRecipe = nil

    callClientFunction(player, 'delegateCommand', craftJudge, 'loadTextData', commandactor)

    while operationMode ~= 0 do
        if craftStartWidgetOpen == false then
            player:changeState(30)
            local facilityId = player:getCraftingFacilityId() or 0
            local startMaterials = { 0, 0, 0, 0, 0, 0, 0, 0 }
            local requestedQuest = currentCraftQuestGuildleve or currentCraftQuest
            if resumeRecipe ~= nil then
                startMaterials = recipeResolver.recipeToMatIdTable(resumeRecipe)
                resumeRecipe = nil
            elseif isRequestedItemsMode and currentCraftQuestGuildleve ~= nil then
                local registry = bahamut.guildleve
                local definition = registry ~= nil and type(registry.getById) == 'function' and
                    registry.getById(currentCraftQuestGuildleve.guildleveId) or nil
                local recipes = definition ~= nil and type(definition.filterRecipes) == 'function' and
                    definition:filterRecipes(player, currentCraftQuestGuildleve, nil) or {}
                recipes = filterRecipesForCrafter(recipes, classId)
                -- Prefill only a unique eligible recipe; the client's variant selector is unknown.
                if recipes ~= nil and #recipes == 1 then
                    startMaterials = recipeResolver.recipeToMatIdTable(recipes[1])
                end
            elseif isRequestedItemsMode and requestedQuest ~= nil and
                type(requestedQuest.getRecipe) == 'function' then
                startMaterials = recipeResolver.recipeToMatIdTable(requestedQuest:getRecipe())
            elseif isRequestedItemsMode and currentCraftQuestGuildleve == nil then
                isRequestedItemsMode = false
            end

            operationResult =
            {
                callClientFunction(player, 'delegateCommand', craftJudge, 'start',
                    commandactor, facilityId, isRequestedItemsMode,
                    unpack(startMaterials)),
            }
            craftStartWidgetOpen = true
        elseif (operationMode == MENU_RECENT or operationMode == MENU_AWARDED) and
            recipeMode ~= 0 then
            local sourceRecipes = operationMode == MENU_RECENT and recentRecipes or awardedRecipes
            local prepedMaterials = { 0, 0, 0, 0, 0, 0, 0, 0 }
            local picked = sourceRecipes ~= nil and sourceRecipes[recipeMode] or nil
            if picked ~= nil then
                prepedMaterials = recipeResolver.recipeToMatIdTable(picked)
            end

            operationResult =
            {
                callClientFunction(player, 'delegateCommand', craftJudge, 'start',
                    commandactor, -2, isRequestedItemsMode, unpack(prepedMaterials)),
            }
        else
            operationResult =
            {
                callClientFunction(player, 'delegateCommand', craftJudge, 'start',
                    commandactor, -1, isRequestedItemsMode, 0, 0, 0, 0, 0, 0, 0, 0),
            }
        end

        if type(operationResult[1]) ~= 'number' then break end

        operationMode = operationResult[1]
        recipeMode = type(operationResult[2]) == 'number' and operationResult[2] or -1

        if operationMode == MENU_CANCEL then
            craftStartWidgetOpen = commandObject.closeCraftStartWidget(
                player, craftJudge, commandactor)
        elseif operationMode == MENU_MAINHAND or operationMode == MENU_OFFHAND then
            while true do
                local materials, qualities, dyeStacks, selectedStacks =
                    decodeMaterials(player, operationResult)

                local recipes
                if currentCraftQuestGuildleve ~= nil then
                    local registry = bahamut.guildleve
                    local definition = registry ~= nil and type(registry.getById) == 'function' and
                        registry.getById(currentCraftQuestGuildleve.guildleveId) or nil
                    recipes = definition ~= nil and type(definition.filterRecipes) == 'function' and
                        materials ~= nil and definition:filterRecipes(player, currentCraftQuestGuildleve, nil) or {}
                else
                    recipes = materials ~= nil and recipeResolver.getRecipeFromMats(unpack(materials)) or nil
                end

                recipes = filterRecipesForCrafter(recipes, classId)

                if recipes == nil or #recipes == 0 then
                    player:sendGameMessage(worldMaster,
                        bahamut.gameMessage.CANNOT_SYNTHESIZE, bahamut.messageType.SYSTEM)
                    break
                end

                local itemIds = recipeResolver.recipesToItemIdTable(recipes)
                local chosenRecipeIndex = callClientFunction(player, 'delegateCommand',
                    craftJudge, 'selectRcp', commandactor, unpack(itemIds))

                if type(chosenRecipeIndex) ~= 'number' or chosenRecipeIndex <= 0 or
                    chosenRecipeIndex > #recipes then
                    break
                end

                local chosenRecipe = recipes[chosenRecipeIndex]

                if chosenRecipe ~= nil then
                    local recipeConfirmed = callClientFunction(player, 'delegateCommand',
                        craftJudge, 'confirmRcp', commandactor,
                        chosenRecipe.resultItemID, chosenRecipe.resultQuantity,
                        chosenRecipe.crystalId1, chosenRecipe.crystalQuantity1,
                        chosenRecipe.crystalId2, chosenRecipe.crystalQuantity2, 0, 0)

                    if isConfirmed(recipeConfirmed) then
                        craftStartWidgetOpen = commandObject.closeCraftStartWidget(
                            player, craftJudge, commandactor)

                        -- Dye recipes bypass the minigame: one equipment
                        -- piece plus one all-purpose dye always succeeds.
                        local quest = currentCraftQuestGuildleve or currentCraftQuest
                        local dyeInfo = nil
                        if quest == nil and chosenRecipe.id ~= nil and
                            player:isDyeRecipe(chosenRecipe.id) then
                            dyeInfo = player:getDyeIngredients(chosenRecipe.id)
                        end

                        if dyeInfo ~= nil then
                            local dyed, equipQuality = applyDyeResult(
                                player, chosenRecipe, dyeInfo, dyeStacks)
                            if dyed then
                                player:sendGameMessage(worldMaster,
                                    bahamut.gameMessage.ITEM_CREATED,
                                    bahamut.messageType.SYSTEM, player,
                                    chosenRecipe.resultItemID, equipQuality, 1)
                                player:addRecentRecipe(chosenRecipe.id)
                                player:addAwardedRecipe(chosenRecipe.id)
                            else
                                sendCraftOperationFailure(player, equipQuality)
                            end
                        else
                            local startQly = startingQualityForSelection(
                                player, materials, qualities or {})
                            local completed, synthesized = commandObject.startCrafting(player,
                                commandactor, craftJudge, operationMode, chosenRecipe, quest, 100,
                                startQly, 0, selectedStacks)
                            if completed == nil then return end

                            while synthesized and quest ~= nil and quest.guildleveId ~= nil and
                                askContinueLocalLeve(player, commandactor, craftJudge, quest) do
                                -- Continue reuses the materials without a confirm, so an owned
                                -- high-quality stack is picked again on a prefilled start widget.
                                if hasHighQualityStack(selectedStacks) then
                                    resumeRecipe = chosenRecipe
                                    break
                                end

                                craftStartWidgetOpen = commandObject.closeCraftStartWidget(
                                    player, craftJudge, commandactor)
                                completed, synthesized = commandObject.startCrafting(player,
                                    commandactor, craftJudge, operationMode, chosenRecipe, quest,
                                    100, startQly, 0, selectedStacks)
                                if completed == nil then return end
                            end
                        end

                        if resumeRecipe == nil then
                            isRequestedItemsMode = false
                            currentCraftQuestGuildleve = nil
                            currentCraftQuest = nil
                        end

                        break
                    end

                    -- Back on the confirm window leaves a shown list open and deaf until another
                    -- selectRcp, even for one recipe. With no list shown that call returns 0.
                end
            end
        elseif operationMode == MENU_REQUEST then
            craftStartWidgetOpen = commandObject.closeCraftStartWidget(
                player, craftJudge, commandactor)
            if isRequestedItemsMode == false then
                local quest = commandObject.getCraftQuest(player, craftJudge, commandactor)
                if quest ~= nil then
                    isRequestedItemsMode = true
                    if quest.guildleveId ~= nil then
                        currentCraftQuestGuildleve = quest
                    else
                        currentCraftQuest = quest
                    end
                end
            else
                isRequestedItemsMode = false
                currentCraftQuestGuildleve = nil
                currentCraftQuest = nil
            end
        elseif operationMode == MENU_RECENT then
            -- Index 0 requests the list and needs a selectRcp even when the list is empty, since a
            -- reopened start widget holds none. A pick must not resend it.
            if recipeMode == 0 then
                recentRecipes = getRecipeListForMenu(
                    player, recipeResolver, MENU_RECENT, classId)
                if recentRecipes == nil then break end

                local itemIds = recipeResolver.recipesToItemIdTable(recentRecipes)
                callClientFunction(player, 'delegateCommand', craftJudge, 'selectRcp',
                    commandactor, unpack(itemIds))
            end
        elseif operationMode == MENU_AWARDED then
            if recipeMode == 0 then
                awardedRecipes = getRecipeListForMenu(
                    player, recipeResolver, MENU_AWARDED, classId)
                if awardedRecipes == nil then break end

                local itemIds = recipeResolver.recipesToItemIdTable(awardedRecipes)
                callClientFunction(player, 'delegateCommand', craftJudge, 'selectRcp',
                    commandactor, unpack(itemIds))
            end
        elseif (operationMode == MENU_RECENT_DETAILED or
                operationMode == MENU_AWARDED_DETAILED) and recipeMode > 0 then
            local sourceRecipes = operationMode == MENU_RECENT_DETAILED and recentRecipes or
                awardedRecipes
            local chosenRecipe = sourceRecipes ~= nil and sourceRecipes[recipeMode] or nil
            if chosenRecipe == nil then break end

            local materials, qualities, _, selectedStacks = decodeMaterials(player, operationResult)
            if materials == nil then
                player:sendGameMessage(worldMaster,
                    bahamut.gameMessage.CANNOT_SYNTHESIZE, bahamut.messageType.SYSTEM)
                break
            end

            local recipeConfirmed = callClientFunction(player, 'delegateCommand', craftJudge,
                'confirmRcp', commandactor, chosenRecipe.resultItemID,
                chosenRecipe.resultQuantity, chosenRecipe.crystalId1,
                chosenRecipe.crystalQuantity1, chosenRecipe.crystalId2,
                chosenRecipe.crystalQuantity2, 0, 0)

            if isConfirmed(recipeConfirmed) then
                craftStartWidgetOpen = commandObject.closeCraftStartWidget(
                    player, craftJudge, commandactor)
                local startQly = startingQualityForSelection(
                    player, materials, qualities or {})
                local completed = commandObject.startCrafting(player, commandactor, craftJudge, operationMode,
                    chosenRecipe, nil, 100, startQly, 0, selectedStacks)
                if completed == nil then return end
            end
        else
            break
        end
    end

    player:resetMusic()
    player:changeState(bahamut.actorState.PASSIVE)
    player:endEvent()
end

return commandObject
