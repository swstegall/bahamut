-----------------------------------
-- Spec: Craft Command Widget State
-----------------------------------

dofile('scripts/enum/message_type.lua')

dofile('scripts/enum/music.lua')
dofile('scripts/enum/item.lua')
dofile('scripts/enum/actor_state.lua')
dofile('scripts/enum/actor_id.lua')
dofile('scripts/enum/command.lua')
dofile('scripts/enum/game_message.lua')

describe('Craft command start-widget state isolation', function()
    local inventoryNormal = 0x0000
    local inventoryCurrency = 0x0063


    local function makeEnv(rec)
        local env = {}
        env._G = env
        for _, name in ipairs(
            {
                'pairs', 'ipairs', 'tostring', 'tonumber', 'type', 'next',
                'select', 'string', 'table', 'math', 'print', 'assert',
                'setmetatable', 'getmetatable', 'unpack', 'require',
            }) do
            env[name] = _G[name]
        end

        env.math = {}
        for name, value in pairs(math) do env.math[name] = value end

        env.math.random = function(first, last)
            if last == nil then return 1 end

            return first
        end
        env.bahamut =
        {
            messageType = bahamut.messageType or { SYSTEM = 0 },
            gameMessage = bahamut.gameMessage or {},
            musicMode = bahamut.musicMode,
            musicSong = bahamut.musicSong,
            item = bahamut.item,
            actorState = bahamut.actorState,
            actorId = bahamut.actorId,
            command = bahamut.command,
            inventoryLocation =
            {
                NORMAL = inventoryNormal,
                CURRENCY = inventoryCurrency,
            },
        }
        env.callClientFunction = function(_player, fname, _actor, sub)
            table.insert(rec.calls, tostring(fname) .. ':' .. tostring(sub))
            return 1
        end
        return env
    end

    local function loadCraftCommand(env)
        local animationChunk, animationErr = loadfile('scripts/enum/animation.lua')
        assert(animationChunk, 'failed to load scripts/enum/animation.lua: ' .. tostring(animationErr))
        setfenv(animationChunk, env)
        animationChunk()

        local synthesisChunk, synthesisErr = loadfile('scripts/globals/crafting/synthesis.lua')
        assert(synthesisChunk, 'failed to load synthesis.lua: ' .. tostring(synthesisErr))
        setfenv(synthesisChunk, env)
        synthesisChunk()

        local chunk, err = loadfile('scripts/commands/client/CraftCommand.lua')
        assert(chunk, 'failed to load CraftCommand.lua: ' .. tostring(err))
        setfenv(chunk, env)
        local command = chunk()
        return command
    end

    local function makeCraftPlayer(rec)
        rec.transactions = rec.transactions or {}
        rec.messages = rec.messages or {}
        rec.textMessages = rec.textMessages or {}
        rec.actionOrder = rec.actionOrder or {}
        rec.presentationOrder = rec.presentationOrder or {}
        local packages = {}
        packages[inventoryNormal] =
        {
            hasItem = function() return true end,
            getItemAtSlot = function(_self, slot)
                return { itemId = 4040000 + slot }
            end,
            removeItem = function(_self, itemId, quantity)
                table.insert(rec.removed,
                    {
                        location = inventoryNormal,
                        itemId = itemId,
                        quantity = quantity,
                    })
            end,
            addItem = function(_self, itemId, quantity, quality)
                table.insert(rec.added,
                    {
                        location = inventoryNormal,
                        itemId = itemId,
                        quantity = quantity,
                        quality = quality,
                    })
            end,
        }
        packages[inventoryCurrency] =
        {
            hasItem = function() return true end,
            removeItem = function(_self, itemId, quantity)
                table.insert(rec.removed,
                    {
                        location = inventoryCurrency,
                        itemId = itemId,
                        quantity = quantity,
                    })
            end,
        }

        return
        {
            changeState = function(_self, state)
                rec.states = rec.states or {}
                table.insert(rec.states, state)
                table.insert(rec.presentationOrder, 'state:' .. tostring(state))
            end,
            setCraftingOrb = function(_self, glow, element)
                rec.orbs = rec.orbs or {}
                table.insert(rec.orbs, { glow = glow, element = element })
                table.insert(rec.presentationOrder, 'orb:' .. tostring(glow) .. ':' .. tostring(element))
            end,
            changeMusic = function(_self, mode, song)
                rec.music = { mode = mode, song = song }
            end,
            resetMusic = function() rec.musicReset = true end,
            endEvent = function() rec.ended = true end,
            playAnimation = function(_self, animationId)
                rec.animations = rec.animations or {}
                table.insert(rec.animations, animationId)
            end,
            playCraftingStepResult = function(_self, commandId, outcome)
                rec.stepResults = rec.stepResults or {}
                table.insert(rec.stepResults, { commandId = commandId, outcome = outcome })
            end,
            playCraftingCompletion = function(_self, succeeded, highQuality)
                rec.completions = rec.completions or {}
                table.insert(rec.completions, { succeeded = succeeded, highQuality = highQuality })
            end,
            sendGameMessage = function() end,
            getItemPackage = function(_self, location)
                return packages[location]
            end,
            beginSynthesis = function() return 'presentation-attempt' end,
            completeSynthesis = function(self, token, operations, experience, qualityBonusPercent)
                local applied, err = self:applyInventoryOperations(operations)
                if applied then
                    rec.exp = (rec.exp or 0) + experience
                    rec.savedExp = experience
                    rec.savedQualityBonus = qualityBonusPercent
                    rec.experienceToken = token
                end

                return applied, err
            end,
            publishSynthesisExperience = function(_self, token)
                assert(token == rec.experienceToken, 'EXP presentation requires the saved attempt')
                rec.experienceToken = nil
                rec.expPresented = true
                table.insert(rec.actionOrder, 'exp')
            end,
            cancelSynthesis = function() return true end,
            applyInventoryOperations = function(_self, operations)
                table.insert(rec.transactions, operations)
                table.insert(rec.actionOrder, 'inventory')
                if rec.transactionResult ~= nil then
                    return rec.transactionResult, rec.transactionError
                end

                return true
            end,
            sendGameMessage = function(_self, _source, textId, _messageType, ...)
                table.insert(rec.messages, { textId = textId, arguments = { ... } })
                table.insert(rec.actionOrder, textId)
            end,
            sendMessage = function(_self, messageType, sender, message)
                rec.textCalls = rec.textCalls or {}
                table.insert(rec.textCalls, { messageType = messageType, sender = sender, message = message })
                table.insert(rec.textMessages, message)
                table.insert(rec.actionOrder, 'text')
            end,
            getClass = function() return 29 end,
            getClassLevel = function() return 1 end,
            getCraftingRecipeRank = function() return 1 end,
            getCraftsmanship = function() return 100 end,
            getMagicCraftsmanship = function() return 100 end,
            getCraftControl = function() return 100 end,
            getCraftingQualityAttribute = function() return 0 end,
            getCraftingSynthesisAbilityTable = function() return {} end,
            getCraftingQualityExperienceBonusPercent = function(_self, qualityGain)
                rec.qualityExpInput = qualityGain
                return rec.qualityExpBonus or 0
            end,
            getCraftingSynthesisExperience = function(_self, recipeRank, qualityGain)
                rec.expInput = { recipeRank = recipeRank, qualityGain = qualityGain }
                return rec.expReward or 0
            end,
            addExp = function()
                error('normal synthesis EXP must be part of its native save')
            end,
            addRecentRecipe = function(_self, recipeId)
                rec.recent = recipeId
                table.insert(rec.actionOrder, 'recent')
            end,
            addAwardedRecipe = function(_self, recipeId)
                rec.awarded = recipeId
                table.insert(rec.actionOrder, 'awarded')
            end,
            getRecentRecipes = function() return {} end,
            getAwardedRecipes = function() return {} end,
            getHqGearCraftChanceBonus = function() return 0 end,
            getDoubleDownCraftChanceBonus = function() return 0 end,
            getCraftingResultItemId = function() return nil end,
            getCraftingFacilityId = function() return 0 end,
            getQuest = function() return nil end,
            getLocalGuildleveAttempt = function() return nil end,
            beginLocalGuildleveSynthesis = function() return nil, 'unavailable' end,
            completeLocalGuildleveSynthesis = function() return false, 'unavailable' end,
            getLocalGuildleveCraftResults = function() return nil end,
            isDyeRecipe = function() return false end,
            getDyeIngredients = function() return nil end,
        }
    end

    local function makeRecipe()
        return
        {
            id = 90201,
            resultItemID = 9050001,
            resultQuantity = 1,
            crystalId1 = 1000101,
            crystalQuantity1 = 2,
            crystalId2 = 1000102,
            crystalQuantity2 = 1,
            getMaterials = function()
                return { 4040001, 4040001, 4040002, 0 }
            end,
        }
    end

    it('closeCraftStartWidget returns the reset flag and closes the client widget', function()
        local rec = { calls = {} }
        local env = makeEnv(rec)
        local command = loadCraftCommand(env)

        assert(type(command.closeCraftStartWidget) == 'function',
            'closeCraftStartWidget should be defined')

        local reset = command.closeCraftStartWidget('player', 'craftJudge', 'commandactor')

        assert(reset == false,
            'closeCraftStartWidget must return false so the caller resets its '
            .. 'per-coroutine flag, got ' .. tostring(reset))

        local sawClose = false
        for _, c in ipairs(rec.calls) do
            if c == 'delegateCommand:closeCraftStartWidget' then sawClose = true end
        end

        assert(sawClose,
            'closeCraftStartWidget should still delegate the client-side close')
    end)

    it('consumes the selected recipe and grants one output on completion', function()
        local rec = { added = {}, removed = {}, transactions = {}, messages = {}, textMessages = {}, actionOrder = {} }
        local env = makeEnv(rec)
        env.getWorldMaster = function() return 'worldMaster' end
        env.wait = function() end
        env.callClientFunction = function(_player, _fname, _actor, sub, ...)
            if sub == 'craftCommandUI' then return 22550 end
        end
        local command = loadCraftCommand(env)

        command.startCrafting(
            makeCraftPlayer(rec), 'commandactor', 'craftJudge', 1,
            makeRecipe(), nil, 80, 0, 0)

        assert(rec.music ~= nil and rec.music.mode == 4 and rec.music.song == 73,
            'synthesis should keep song 73 and fade mode 4')
        assert(#rec.transactions == 1,
            'completed synthesis should submit one inventory transaction')
        local operations = rec.transactions[1]
        assert(#operations == 5,
            'the transaction should combine duplicate materials and include both crystals and output')
        assert(operations[1].kind == 'removeItem'
            and operations[1].packageId == inventoryNormal
            and operations[1].itemId == 4040001
            and operations[1].quantity == 2,
            'duplicate material rows should become one normal-bag debit')
        assert(operations[2].kind == 'removeItem'
            and operations[2].packageId == inventoryNormal
            and operations[2].itemId == 4040002
            and operations[2].quantity == 1,
            'the second material should be debited from the normal bag')
        assert(operations[3].kind == 'removeItem'
            and operations[3].packageId == inventoryCurrency
            and operations[3].itemId == 1000101
            and operations[3].quantity == 2,
            'the first crystal should be debited at its recipe quantity')
        assert(operations[4].kind == 'removeItem'
            and operations[4].packageId == inventoryCurrency
            and operations[4].itemId == 1000102
            and operations[4].quantity == 1,
            'the second crystal should be debited from the currency bag')
        assert(operations[5].kind == 'addItem'
            and operations[5].packageId == inventoryNormal
            and operations[5].itemId == 9050001
            and operations[5].quantity == 1
            and operations[5].quality == 1,
            'the result should be granted in the same transaction')
        assert(#rec.removed == 0 and #rec.added == 0,
            'synthesis must not use separate package remove/add calls')
        assert(#rec.messages > 0
            and rec.messages[#rec.messages].textId == bahamut.gameMessage.ITEM_CREATED,
            'the result message should follow the accepted transaction')
        local inventoryIndex, resultIndex, recentIndex, awardedIndex, expIndex
        for index, action in ipairs(rec.actionOrder) do
            if action == 'inventory' then inventoryIndex = index end

            if action == bahamut.gameMessage.ITEM_CREATED then resultIndex = index end

            if action == 'recent' then recentIndex = index end

            if action == 'awarded' then awardedIndex = index end

            if action == 'exp' then expIndex = index end
        end

        assert(inventoryIndex ~= nil and resultIndex ~= nil and recentIndex ~= nil and
            awardedIndex ~= nil and inventoryIndex < resultIndex and
            resultIndex < recentIndex and recentIndex < awardedIndex and
            expIndex ~= nil and awardedIndex < expIndex and rec.expPresented == true,
            'the batch must precede result and history, with saved EXP presented last')
        assert(rec.recent == 90201 and rec.awarded == 90201,
            'successful synthesis should update both recipe lists after the batch')
    end)

    it('uses main and offhand modes for tool and detailed recipe choices', function()
        for _, hand in ipairs({ 1, 2, 5, 6, 9, 10 }) do
            local rec = { calls = {} }
            local env = makeEnv(rec)
            env.getWorldMaster = function() return 'worldMaster' end
            env.wait = function() end
            local choices = 0
            local mainHand = (hand == 2 or hand == 6) and 2 or 1
            env.callClientFunction = function(_player, _fname, _actor, sub, ...)
                if sub == 'craftCommandUI' then
                    local args = { ... }
                    assert(args[3] == mainHand,
                        'recipe modes must use the normalized tool menu')
                    choices = choices + 1
                    return choices == 1 and 22550 or 22507
                end
            end
            local command = loadCraftCommand(env)
            command.startCrafting(makeCraftPlayer(rec), 'commandactor', 'craftJudge', hand,
                makeRecipe(), nil, 100, 0, 0)
            assert(rec.states[1] == 30 + mainHand and rec.states[#rec.states] == 30,
                'tool choices should enter their stance and return to recipe selection')
            assert(rec.animations[1] == (mainHand == 2 and 0x10005000 or 0x10002000),
                'detailed recipes must retain the mainhand animation bank')
        end
    end)

    it('closes progress before the terminal stance and unconditional zero orb', function()
        for _, choice in ipairs({ 22550, 22506, 22507 }) do
            local rec = { calls = {} }
            local env = makeEnv(rec)
            env.getWorldMaster = function() return 'worldMaster' end
            env.wait = function(seconds) rec.lastWait = seconds end
            env.callClientFunction = function(_player, _fname, _actor, sub)
                if sub == 'closeCraftProgressWidget' then
                    table.insert(rec.presentationOrder, 'close')
                end

                if sub == 'craftCommandUI' then return choice end
            end
            local command = loadCraftCommand(env)
            local completed = command.startCrafting(makeCraftPlayer(rec), 'commandactor',
                'craftJudge', 1, makeRecipe(), nil, 100, 0, 0)
            local count = #rec.presentationOrder
            assert(rec.presentationOrder[count - 2] == 'close' and
                rec.presentationOrder[count - 1] == 'state:30' and
                rec.presentationOrder[count] == 'orb:0:0',
                'success, failure, and cancel must clear the orb after the terminal stance')
            assert(completed == (choice == 22550), 'terminal result should retain synthesis success')
            if choice == 22506 then
                assert(#rec.orbs == 2 and rec.lastWait == 8,
                    'unchanged Wait glow should deduplicate while failure retains its delay')
            elseif choice == 22550 then
                assert(rec.lastWait == 4.5, 'successful completion should retain its delay')
            else
                assert(rec.lastWait == nil, 'cancel should return without an animation delay')
            end
        end
    end)

    it('lists only learned recipes in the recipe tabs and keeps resume slots', function()
        for _, scenario in ipairs(
            {
                { menu = 8, history = {},        listed = 0 },
                { menu = 8, history = { 90202 }, listed = 0 },
                { menu = 7, history = {},        listed = 0 },
                { menu = 8, history = { 'own' }, listed = 1 },
            }) do
            local history = scenario.history
            local rec = { calls = {} }
            local env = makeEnv(rec)
            env.getStaticActor = function() return 'craftJudge' end
            env.getWorldMaster = function() return 'worldMaster' end
            local recipe = makeRecipe()
            local otherClass = { id = 90202, job = 'ALC', resultItemID = 9050002 }
            env.getRecipeResolver = function()
                return
                {
                    getRecipeIdsForCrafter = function()
                        error('the recipe tabs must not list unlearned catalog recipes')
                    end,
                    getRecipeById = function(id)
                        return id == recipe.id and recipe or otherClass
                    end,
                    recipesToItemIdTable = function(recipes)
                        rec.listed = recipes
                        local itemIds = {}
                        for index, listed in ipairs(recipes) do itemIds[index] = listed.resultItemID end

                        return itemIds
                    end,
                    recipeToMatIdTable = function() return { 4040001, 4040001, 4040002, 0, 0, 0, 0, 0 } end,
                }
            end
            local startCalls = 0
            env.callClientFunction = function(_player, _fname, _actor, sub, ...)
                if sub == 'start' then
                    startCalls = startCalls + 1
                    local args = { ... }
                    assert(#args == 11, 'all start and resume calls should include eight material slots')
                    if startCalls == 1 then return scenario.menu, 0 end

                    if startCalls == 2 then
                        assert(args[2] == -1, 'back navigation should use the empty resume mode')
                        for index = 4, 11 do assert(args[index] == 0) end

                        return scenario.listed > 0 and scenario.menu or 0, 1
                    end

                    assert(args[2] == -2 and args[4] == 4040001 and args[6] == 4040002,
                        'one-based recipe selection should prepare its material slots')
                    return 0, 0
                end
            end
            if history[1] == 'own' then history = { recipe.id } end

            local player = makeCraftPlayer(rec)
            player.getAwardedRecipes = function() return history end
            player.getRecentRecipes = function() return history end
            local command = loadCraftCommand(env)
            command.onEventStarted(player, 'commandactor')
            assert(#rec.listed == scenario.listed,
                'a tab lists the class-eligible history and nothing else')
        end
    end)

    it('sends an unpadded recipe list on every recent and awarded request', function()
        local rec = { calls = {} }
        local env = makeEnv(rec)
        env.getStaticActor = function() return 'craftJudge' end
        env.getWorldMaster = function() return 'worldMaster' end
        env.getRecipeResolver = function()
            return
            {
                recipesToItemIdTable = function(recipes)
                    assert(#recipes == 0)
                    return {}
                end,
                recipeToMatIdTable = function() error('an empty list holds no pick') end,
            }
        end
        -- Requests, then a pick, which keeps the client list.
        local replies = { { 7, 0 }, { 7, 0 }, { 8, 0 }, { 8, 0 }, { 8, 1 } }
        local starts, lists = 0, {}
        env.callClientFunction = function(_player, _fname, _actor, sub, ...)
            if sub == 'start' then
                starts = starts + 1
                local reply = replies[starts] or { 0, 0 }
                return reply[1], reply[2]
            end

            if sub == 'selectRcp' then
                lists[#lists + 1] = { starts = starts, arguments = select('#', ...) }
                return 0
            end
        end
        loadCraftCommand(env).onEventStarted(makeCraftPlayer(rec), 'commandactor')

        assert(starts == 6 and #lists == 4, 'every list request and no pick must send selectRcp')
        for index, list in ipairs(lists) do
            assert(list.starts == index and list.arguments == 1,
                'an empty list carries the command actor and no item id')
        end
    end)

    it('debits the exact selected HQ material stack once for repeated ingredients', function()
        local rec = { transactions = {}, messages = {}, textMessages = {}, actionOrder = {} }
        local env = makeEnv(rec)
        env.getStaticActor = function() return 'craftJudge' end
        env.getWorldMaster = function() return 'worldMaster' end
        env.wait = function() end
        local recipe = makeRecipe()
        env.getRecipeResolver = function()
            return
            {
                getRecipeFromMats = function() return { recipe } end,
                recipesToItemIdTable = function() return { recipe.resultItemID } end,
                recipeToMatIdTable = function() return { 0, 0, 0, 0, 0, 0, 0, 0 } end,
            }
        end
        local startCalls = 0
        env.callClientFunction = function(_player, _fname, _actor, sub)
            if sub == 'start' then
                startCalls = startCalls + 1
                if startCalls == 1 then
                    return 1, 0,
                        { itemPackage = inventoryNormal, slot = 1 },
                        { itemPackage = inventoryNormal, slot = 1 },
                        { itemPackage = inventoryNormal, slot = 2 },
                        0, 0, 0, 0, 0
                end

                return 0, 0
            end

            if sub == 'selectRcp' then return 1 end

            if sub == 'confirmRcp' then return true end

            if sub == 'craftCommandUI' then return 22550 end
        end
        local player = makeCraftPlayer(rec)
        player.getItemPackage = function(_self, packageId)
            if packageId ~= inventoryNormal then return nil end

            return
            {
                getItemAtSlot = function(_package, slot)
                    if slot == 1 then
                        return
                        {
                            itemId = 4040001,
                            quality = 2,
                            serverItemId = '9007199254740993',
                        }
                    end

                    if slot == 2 then
                        return
                        {
                            itemId = 4040002,
                            quality = 1,
                            serverItemId = '9007199254740995',
                        }
                    end
                end,
            }
        end
        local command = loadCraftCommand(env)
        command.onEventStarted(player, 'commandactor')

        assert(#rec.transactions == 1, 'synthesis should submit one inventory batch')
        local operations = rec.transactions[1]
        assert(#operations == 5 and operations[1].kind == 'removeItemAtSlot' and
            operations[1].itemId == 4040001 and operations[1].slot == 1 and
            operations[1].serverItemId == '9007199254740993' and
            operations[1].quality == 2 and operations[1].quantity == 2,
            'two HQ selections from one stack must become one exact debit')
        assert(operations[2].kind == 'removeItemAtSlot' and
            operations[2].itemId == 4040002 and operations[2].slot == 2 and
            operations[2].serverItemId == '9007199254740995' and
            operations[2].quantity == 1,
            'the other selected material must use its own inventory identity')
        assert(rec.ended == true, 'synthesis should clean up the event')
    end)

    it('uses a class-listed ability, awards quality EXP, and grants assessed HQ quality', function()
        local rec = { transactions = {}, messages = {}, textMessages = {}, actionOrder = {}, expReward = 25 }
        local env = makeEnv(rec)
        env.getWorldMaster = function() return 'worldMaster' end
        env.wait = function() end
        local choiceCount = 0
        env.callClientFunction = function(_player, _fname, _actor, sub)
            if sub == 'craftCommandUI' then
                choiceCount = choiceCount + 1
                return choiceCount == 1 and 29537 or 22550
            end
        end
        local player = makeCraftPlayer(rec)
        player.getCraftingSynthesisAbilityTable = function()
            return { 29537 }
        end
        local command = loadCraftCommand(env)
        rec.qualityExpBonus = 16

        local completed = command.startCrafting(player, 'commandactor', 'craftJudge', 1,
            makeRecipe(), nil, 100, 500, 0)

        assert(completed == true and #rec.transactions == 1,
            'a listed synthesis ability should complete through the state machine')
        assert(rec.savedQualityBonus == 16,
            'the save should receive the quality bonus the rested rounding needs')
        assert(rec.transactions[1][#rec.transactions[1]].quality == 2,
            'the HQ assessment should grant the output at quality two')
        assert(rec.expInput ~= nil and rec.expInput.recipeRank == 1 and
            rec.expInput.qualityGain > 0 and rec.exp == 25 and rec.savedExp == 25 and rec.expPresented == true,
            'completion should save the calculated quality EXP and present that same award')
        rec.expReward = 80000
        rec.exp = 0
        choiceCount = 0
        assert(command.startCrafting(player, 'commandactor', 'craftJudge', 1,
                makeRecipe(), nil, 100, 500, 0) == true and rec.savedExp == 75000 and rec.exp == 75000,
            'the consumed save must retain the existing 75000 EXP clamp')
    end)

    it('fails on exhausted durability without consuming or granting inventory', function()
        local rec = { transactions = {}, messages = {}, textMessages = {}, actionOrder = {} }
        local env = makeEnv(rec)
        env.getWorldMaster = function() return 'worldMaster' end
        env.wait = function() end
        env.callClientFunction = function(_player, _fname, _actor, sub)
            if sub == 'craftCommandUI' then return 22506 end
        end
        local command = loadCraftCommand(env)

        local completed = command.startCrafting(makeCraftPlayer(rec), 'commandactor',
            'craftJudge', 1, makeRecipe(), nil, 100, 0, 0)

        assert(completed == false, 'zero durability should fail synthesis')
        assert(#rec.transactions == 0,
            'failed synthesis should not debit materials or grant the recipe output')
        assert(rec.textMessages[#rec.textMessages] == 'Synthesis fails.',
            'durability failure should project the synthesis failure message')
        assert(rec.completions ~= nil and rec.completions[#rec.completions].succeeded == false,
            'durability failure should play the failed completion result')
    end)

    it('presents owned native quantity credit for the selected local recipe', function()
        local rec = { transactions = {}, messages = {}, textMessages = {}, actionOrder = {} }
        local env = makeEnv(rec)
        env.getWorldMaster = function() return 'worldMaster' end
        env.wait = function() end
        local catalog = { guildleveId = 120007, category = 'local', recommendedClass = 29, variants = {} }
        for index = 1, 4 do
            catalog.variants[index] =
            {
                variant = index,
                objectiveItemId = 10008203,
                objectiveQuantity = index + 1,
                numberOfAttempts = index + 3,
            }
        end

        env.bahamut.guildleve =
        {
            _localCatalog = { [120007] = catalog },
        }
        local globalChunk = assert(loadfile('scripts/globals/guildleve.lua'))
        setfenv(globalChunk, env)
        globalChunk()
        env.bahamut._currentLoadingFile = 'scripts/guildleves/local.lua'
        local definition = env.Guildleve:new(120007)
        definition.filterRecipes = env.bahamut.guildleve.filterLocalRecipes
        env.bahamut._currentLoadingFile = nil
        local attempt =
        {
            guildleveId = 120007,
            slot = 0,
            variant = 1,
            generation = '9007199254740993',
            state = 1,
            attemptsRemaining = 1,
            recommendedClass = 29,
            objectiveItemId = 10008203,
            objectiveQuantity = 2,
            numberOfAttempts = 4,
            reconciliationHold = false,
        }
        local selectedId, craftChoice = 120007, 22550
        rec.expectFraction = true
        local player = makeCraftPlayer(rec)
        player.getQuestGuildleve = function() error('local selection requires the owned native snapshot') end
        player.getLocalGuildleveAttempt = function(_self, id)
            assert(id == 120007, 'dummy or absent definitions must not reach the native getter')
            return attempt
        end
        player.beginSynthesis = function() error('local synthesis must reserve its owned attempt') end
        player.completeSynthesis = function() error('local results must use the same owned reservation') end
        player.getCraftingResultItemId = function() error('local output must retain the selected recipe item') end
        player.getCraftingSynthesisExperience = function() error('local EXP has no source grant in this sub-stop') end
        rec.creditMessages = {}
        env.attentionMessage = function(_player, message, id, produced, goal)
            assert(id == 120007 and goal == 2, 'progress must retain the exact selected variant goal')
            table.insert(rec.creditMessages, { message = message, produced = produced, goal = goal })
        end
        player.getLocalGuildleveCraftResults = function(_self, id)
            assert(id == 120007)
            local quantity = rec.producedQuantity or (rec.output and rec.output.quantity) or 0
            return
            {
                guildleveId = id,
                variant = attempt.variant,
                generation = rec.staleResult and '9007199254740992' or attempt.generation,
                objectiveCreditHeld = false,
                reservationPending = false,
                producedQuantity = tostring(quantity),
                objectiveQuantity = attempt.objectiveQuantity,
                objectiveComplete = quantity >= attempt.objectiveQuantity,
                appraisalHeld = rec.appraisal and rec.appraisal.held,
                appraisalRating = rec.appraisal and rec.appraisal.rating,
                plannedRewardQuantity = rec.appraisal and rec.appraisal.planned,
            }
        end
        local sequence, saved, closed = 0, 0, 0
        player.beginLocalGuildleveSynthesis = function(_self, recipeId, operations, toolSlot, id, variant, generation)
            assert(id == 120007 and variant == 1 and generation == '9007199254740993' and toolSlot == 0,
                'reservation must retain the exact owned identity and opaque generation')
            assert(recipeId == 17 or recipeId == 18, 'reservation must use the actual selected recipe')
            assert(operations[#operations].itemId == 10008203 and operations[#operations].quality == 1,
                'reservation must keep the exact NQ objective output')
            assert(#operations == (rec.hqSubstitute and 3 or 1),
                'supplied inputs and crystals must not become inventory debits')
            if rec.hqSubstitute then
                local debit = operations[1]
                assert(debit.kind == 'removeItemAtSlot' and debit.packageId == inventoryNormal and
                    debit.itemId == 10008003 and debit.quantity == 1 and debit.quality == 2 and
                    debit.slot == 1 and debit.serverItemId == '9007199254740995',
                    'only the exact owned HQ replacement may be debited')
                local gathered = operations[2]
                assert(gathered.kind == 'removeItemAtSlot' and gathered.packageId == inventoryNormal and
                    gathered.itemId == 10008003 and gathered.quantity == 1 and gathered.quality == 4 and
                    gathered.slot == 3 and gathered.serverItemId == '9007199254740997',
                    'an owned replacement above quality 2 must be debited as well')
            end

            rec.localOperations = operations
            if rec.rejectBegin then return false, 'persistenceFailed' end

            sequence = sequence + 1
            rec.token = 'local-reservation-' .. sequence
            rec.recipeId = recipeId
            return rec.token
        end
        player.completeLocalGuildleveSynthesis = function(_self, token, operations, experience, finalQuality)
            assert(token == rec.token and experience == 0,
                'result must consume the reserved token without invented local EXP')
            assert(#operations == #rec.localOperations,
                'save must retain only the owned replacements from begin')
            for index, operation in ipairs(rec.localOperations) do
                for key, value in pairs(operation) do
                    assert(operations[index][key] == value,
                        'save must retain the exact reserved replacement identity and quantity')
                end
            end

            assert(finalQuality == rec.finalWidgetQuality and finalQuality >= 0 and finalQuality <= 1000,
                'result must retain the actual final widget quality, not stack quality')
            if rec.expectFraction then
                assert(finalQuality % 1 == 0.5, 'fractional final quality must not be rounded')
            end

            if rec.uncertainSave then return false, 'synthesisReloadRequired' end

            saved = saved + 1
            rec.output = operations[#operations]
            rec.experienceToken = token
            return true
        end
        player.cancelSynthesis = function(_self, token)
            assert(token == rec.token, 'terminal cleanup must close the same native reservation')
            closed = closed + 1
            return true
        end
        env.callClientFunction = function(_player, _fname, _actor, sub, ...)
            if sub == 'updateInfo' then rec.finalWidgetQuality = ({ ... })[4] end

            assert(sub ~= 'craftTuningUI',
                'local quantity credit must not use normal HQ')
            if sub == 'confirmLeve' then
                rec.confirmLeve = { ... }
                return not rec.declineLeve
            end

            if sub == 'selectCraftQuest' then return { actorId = 0xA0F00000 + selectedId } end

            if sub == 'craftCommandUI' then return craftChoice end
        end
        local command = loadCraftCommand(env)
        assert(command.isLocalLeve(120007) and not command.isLocalLeve(120001),
            'canonical definitions must exclude the source inert row')
        assert(command.getCraftQuest(player, 'craftJudge', 'commandactor') == attempt,
            'request selection must return only the native owned attempt')
        local confirm = rec.confirmLeve
        assert(confirm ~= nil and #confirm == 8 and confirm[1] == 'commandactor' and confirm[2] == 120007 and
            confirm[3] == 1 and confirm[4] == 10008203 and confirm[5] == 0 and confirm[6] == 1 and
            confirm[7] == 1 and confirm[8] == 0,
            'the pick must be confirmed with the observed confirmLeve argument shape before it is returned')
        rec.producedQuantity = 1
        command.getCraftQuest(player, 'craftJudge', 'commandactor')
        assert(rec.confirmLeve[5] == 1, 'a partly produced leve must show its produced count')
        rec.staleResult = true
        command.getCraftQuest(player, 'craftJudge', 'commandactor')
        assert(rec.confirmLeve[5] == 0, 'another generation must not show its produced count')
        rec.staleResult = false
        rec.producedQuantity = nil
        rec.confirmLeve = nil
        rec.declineLeve = true
        local picks = 0
        local pickClient = env.callClientFunction
        env.callClientFunction = function(...)
            local sub = select(4, ...)
            if sub == 'selectCraftQuest' then
                picks = picks + 1
                if picks == 2 then rec.declineLeve = false end
            end

            return pickClient(...)
        end
        assert(command.getCraftQuest(player, 'craftJudge', 'commandactor') == attempt and picks == 2,
            'a declined confirmLeve must return to the pick instead of accepting the request')
        env.callClientFunction = pickClient
        rec.declineLeve = false
        selectedId = 120001
        assert(command.getCraftQuest(player, 'craftJudge', 'commandactor') == nil,
            'an inert source id must not enter a numerical-range local path')
        selectedId = 120007

        local recipe
        for _, quantity in ipairs({ 1, 3 }) do
            -- Held: native appraisal is not ready, so no rating text is sent.
            -- Ready: the native owner supplies the typed rating; this spec checks
            -- only its presentation. The journal formula vectors own the
            -- quality-184.99 derivation of rating 36.
            rec.appraisal = quantity == 1 and { held = true, rating = 0, planned = 0 } or
                { held = false, rating = 36, planned = 2 }
            local textsBefore = #rec.textMessages
            recipe =
            {
                id = quantity == 1 and 17 or 18,
                job = 'A',
                level = 1,
                resultItemID = 10008203,
                resultQuantity = quantity,
                crystalId1 = 1000005,
                crystalQuantity1 = quantity,
                crystalId2 = 0,
                crystalQuantity2 = 0,
                getMaterials = function()
                    return quantity == 1 and { 10008003 } or { 10008003, 10008003, 10008003 }
                end,
            }
            local selections = quantity == 1 and
                {
                    {
                        itemId = 10008003,
                        packageId = inventoryNormal,
                        slot = 2,
                        serverItemId = '9007199254740996',
                        quality = 1,
                    },
                } or nil
            assert(command.startCrafting(player, 'commandactor', 'craftJudge', 1,
                    recipe, attempt, 100, 123.5, 0, selections) == true,
                'a successful last supply must still save its selected recipe result')
            assert(#rec.localOperations == 1,
                'an owned NQ placement must count as supplied at begin and save without a debit')
            assert(rec.recipeId == recipe.id and rec.output.itemId == recipe.resultItemID and
                rec.output.quantity == quantity and rec.output.quality == 1,
                'one versus three actual recipe outputs must remain distinct from successful craft count')
            local credit = rec.creditMessages[#rec.creditMessages]
            assert(credit.produced == quantity and credit.goal == 2 and
                credit.message == (quantity == 1 and bahamut.gameMessage.CRAFT_QUEST_PROGRESS or
                    bahamut.gameMessage.CRAFT_QUEST_ITEMS_COMPLETE),
                'native one-unit progress and three-unit completion must reach the actual caller')
            if quantity == 1 then
                assert(#rec.textMessages == textsBefore,
                    'a held appraisal must not send a rating message')
            else
                assert(#rec.textMessages == textsBefore + 1,
                    'a ready appraisal must send exactly one rating message')
                local sent = rec.textCalls[#rec.textCalls]
                assert(sent.messageType == env.bahamut.messageType.SYSTEM and sent.sender == '' and
                    sent.message == 'Local leve performance rating: 36. Projected reward quantity: 2.',
                    'the rating-36 message must carry the typed native rating and planned quantity verbatim')
            end
        end

        rec.appraisal = nil

        assert(saved == 2 and closed == 2 and sequence == 2 and #rec.transactions == 0,
            'each selected craft must consume its own local reservation, never a normal save')

        rec.hqSubstitute = true
        local textsBeforeAbsent = #rec.textMessages
        assert(command.startCrafting(player, 'commandactor', 'craftJudge', 1,
                recipe, attempt, 100, 123.5, 0,
                {
                    {
                        itemId = 10008003,
                        packageId = inventoryNormal,
                        slot = 2,
                        serverItemId = '9007199254740996',
                        quality = 1,
                    },
                    {
                        itemId = 10008003,
                        packageId = inventoryNormal,
                        slot = 1,
                        serverItemId = '9007199254740995',
                        quality = 2,
                    },
                    {
                        itemId = 10008003,
                        packageId = inventoryNormal,
                        slot = 3,
                        serverItemId = '9007199254740997',
                        quality = 4,
                    },
                }) == true,
            'both HQ replacements must be debited alongside an NQ placement')
        rec.hqSubstitute = false
        assert(#rec.textMessages == textsBeforeAbsent,
            'absent appraisal fields must not send a rating message')

        rec.expectFraction = false
        env.getStaticActor = function() return 'craftJudge' end
        env.getRecipeResolver = function()
            return
            {
                getRecipeFromMats = function() error('supplied recipes do not require material matches') end,
                getRecipeIdsForCrafter = function(classId)
                    assert(classId == 29)
                    return { 1, recipe.id }
                end,
                getRecipeById = function(id) return id == recipe.id and recipe or makeRecipe() end,
                recipeToMatIdTable = function(picked)
                    assert(picked == recipe, 'prefill must use the eligible objective recipe')
                    return { 10008003, 10008003, 10008003, 0, 0, 0, 0, 0 }
                end,
                recipesToItemIdTable = function(recipes)
                    assert(#recipes == 1 and recipes[1] == recipe,
                        'the consumed leaf filter must remove a different objective before the client menu')
                    return { recipes[1].resultItemID }
                end,
            }
        end
        player.getItemPackage = function() error('supplied inputs require no inventory stacks') end
        local directClient = env.callClientFunction
        local startCalls = 0
        env.callClientFunction = function(playerArg, fname, actor, sub, ...)
            if sub == 'start' then
                startCalls = startCalls + 1
                if startCalls == 1 then return 3, 0 end

                if startCalls == 2 then
                    local args = { ... }
                    assert(args[3] == true and #args == 11,
                        'the owned local request must survive the normal material widget')
                    assert(args[4] == 10008003 and args[5] == 10008003 and args[6] == 10008003,
                        'the local widget must prefill all repeated materials of the eligible recipe')
                    for index = 7, 11 do assert(args[index] == 0) end

                    return 1, 0, 0, 0, 0, 0, 0, 0, 0, 0
                end

                return 0, 0
            end

            if sub == 'selectRcp' then return 1 end

            if sub == 'confirmRcp' then return true end

            return directClient(playerArg, fname, actor, sub, ...)
        end
        rec.staleResult = true
        command.onEventStarted(player, 'commandactor')
        assert(#rec.creditMessages == 3, 'an old attempt generation must not publish progress')
        rec.staleResult = false
        assert(rec.recipeId == 18 and rec.output.quantity == 3 and saved == 4 and closed == 4 and
            #rec.transactions == 0 and rec.ended == true,
            'the actual requested-material-recipe route must consume the local native reservation')
        local actualMenuClient = env.callClientFunction
        local recipeMenus = 0
        env.callClientFunction = function(playerArg, fname, actor, sub, ...)
            if sub == 'selectRcp' then
                recipeMenus = recipeMenus + 1
                return 0
            end

            return actualMenuClient(playerArg, fname, actor, sub, ...)
        end
        local currentGetter = player.getLocalGuildleveAttempt
        player.getLocalGuildleveAttempt = function(self, id)
            local owned = currentGetter(self, id)
            if startCalls >= 2 then
                local changed = {}
                for key, value in pairs(owned) do changed[key] = value end

                changed.generation = '9007199254740994'
                return changed
            end

            return owned
        end
        startCalls = 0
        command.onEventStarted(player, 'commandactor')
        assert(recipeMenus == 0 and saved == 4 and sequence == 4,
            'a generation replaced while the material widget is open must not reach the recipe menu')
        player.getLocalGuildleveAttempt = currentGetter
        startCalls = 0
        command.onEventStarted(player, 'commandactor')
        assert(recipeMenus == 1 and saved == 4 and sequence == 4,
            'a valid owned variant must offer supplied recipes with no inventory materials')
        definition.filterRecipes = nil
        assert(command.getCraftQuest(player, 'craftJudge', 'commandactor') == nil,
            'a registered local definition without executable content must fail the requested flow')
        definition.filterRecipes = env.bahamut.guildleve.filterLocalRecipes
        env.callClientFunction = directClient
        rec.expectFraction = true
        assert(attempt.attemptsRemaining == 1 and attempt.state == 1 and rec.recent == nil and rec.awarded == nil,
            'Lua must not spend/refund supplies, finish objectives or invent recipe history')
        assert(#rec.creditMessages == 3,
            'only known saved results in the owned generation may present credit')

        rec.rejectBegin = true
        local beforeStates = #rec.states
        assert(command.startCrafting(player, 'commandactor', 'craftJudge', 1,
                recipe, attempt, 100, 123.5, 0) == false and #rec.states == beforeStates and sequence == 4,
            'a rejected generation must not open synthesis or issue a token')
        rec.rejectBegin = false
        for _, choice in ipairs({ 22507, 22506 }) do
            craftChoice = choice
            assert(command.startCrafting(player, 'commandactor', 'craftJudge', 1,
                    recipe, attempt, 100, 123.5, 0) == false,
                'cancel and durability failure must close their issued reservation')
        end

        assert(saved == 4 and closed == 6 and sequence == 6 and attempt.attemptsRemaining == 1,
            'failure cleanup must not save output or grant a Lua refund')
        craftChoice = 22550
        rec.uncertainSave = true
        assert(command.startCrafting(player, 'commandactor', 'craftJudge', 1,
                recipe, attempt, 100, 123.5, 0) == nil and closed == 6,
            'uncertain save must retain the native reload fence without local cleanup')
        assert(#rec.creditMessages == 3, 'unknown save must not publish speculative credit')
    end)

    local function localRequestedPrefill(candidateCount)
        local rec = { calls = {} }
        local env = makeEnv(rec)
        local catalog = {}
        local attempt =
        {
            guildleveId = 120202,
            recommendedClass = 34,
            attemptsRemaining = 4,
            state = 1,
            reconciliationHold = false,
        }
        local recipe =
        {
            resultItemID = 8030420,
            materials = { 10005001, 10005001, 10007507, 10005301, 0, 0, 0, 0 },
        }
        local player = makeCraftPlayer(rec)
        player.getClass = function() return 34 end
        player.getLocalGuildleveAttempt = function(_self, id)
            assert(id == 120202)
            return attempt
        end
        player.getItemPackage = function() error('requested prefill must not read or grant owned stacks') end
        local definition =
        {
            category = 'local',
            catalog = catalog,
            filterRecipes = function(_self, owner, selected, candidates)
                assert(owner == player and selected == attempt and candidates == nil,
                    'prefill must use the accepted attempt and current eligible catalog')
                rec.filtered = true
                local recipes = {}
                for index = 1, candidateCount do recipes[index] = recipe end

                return recipes
            end,
        }
        env.bahamut.guildleve =
        {
            _localCatalog = { [120202] = catalog },
            getById = function(id) return id == 120202 and definition or nil end,
        }
        env.getStaticActor = function() return 'craftJudge' end
        env.getWorldMaster = function() return 'worldMaster' end
        env.getRecipeResolver = function()
            return
            {
                recipeToMatIdTable = function(selected)
                    assert(selected == recipe)
                    rec.prefilled = true
                    return selected.materials
                end,
            }
        end
        local starts = 0
        env.callClientFunction = function(_player, _name, _actor, sub, ...)
            if sub == 'selectCraftQuest' then return { actorId = 0xA0F00000 + 120202 } end

            if sub == 'confirmLeve' then return true end

            if sub == 'start' then
                starts = starts + 1
                local args = { ... }
                assert(#args == 11 and args[2] == 0,
                    'each opening must send facility zero, requested mode and eight integer material slots')
                if starts == 1 then
                    assert(args[3] == false)
                    for index = 4, 11 do assert(args[index] == 0) end

                    return 3, 0
                end

                assert(starts == 2 and args[3] == true)
                rec.materials = { unpack(args, 4, 11) }
                return 0, 0
            end
        end
        loadCraftCommand(env).onEventStarted(player, 'commandactor')
        assert(starts == 2 and rec.filtered and rec.ended)
        return rec
    end

    it('prefills the captured local requested-item tuple from one eligible recipe', function()
        -- xivl-client-scripts:docs/local-guildleve-supplies-contract.md, frame 63/0.
        local rec = localRequestedPrefill(1)
        local expected = { 10005001, 10005001, 10007507, 10005301, 0, 0, 0, 0 }
        assert(rec.prefilled and #rec.materials == 8)
        for index, itemId in ipairs(expected) do assert(rec.materials[index] == itemId) end
    end)

    it('leaves local materials unknown without a unique eligible recipe', function()
        for _, count in ipairs({ 0, 2 }) do
            local rec = localRequestedPrefill(count)
            assert(not rec.prefilled and #rec.materials == 8,
                'missing or ambiguous recipe mappings must not pick an arbitrary material bundle')
            for _, itemId in ipairs(rec.materials) do assert(itemId == 0) end
        end
    end)

    -- One requested-item synthesis through onEventStarted, ending in the given way.
    local function localSynthesisOutcome(options)
        local rec = { calls = {}, added = {}, removed = {}, asks = {}, starts = 0, synthesized = 0 }
        local env = makeEnv(rec)
        env.getWorldMaster = function() return 'worldMaster' end
        env.getStaticActor = function() return 'craftJudge' end
        env.wait = function() end
        env.attentionMessage = function() end
        local catalog = {}
        local recipe = makeRecipe()
        recipe.job = 'A'
        local attempt =
        {
            guildleveId = 120007,
            variant = 1,
            generation = '2',
            state = 1,
            attemptsRemaining = 2,
            recommendedClass = 29,
            objectiveItemId = recipe.resultItemID,
            objectiveQuantity = 3,
            reconciliationHold = false,
        }
        -- With two eligible recipes only the chosen one can prefill the start widget.
        local other = makeRecipe()
        other.job = 'A'
        local definition =
        {
            category = 'local',
            catalog = catalog,
            filterRecipes = function() return options.hq and { other, recipe } or { recipe } end,
        }
        env.bahamut.guildleve =
        {
            _localCatalog = { [120007] = catalog },
            getById = function(id) return id == 120007 and definition or nil end,
        }
        env.getRecipeResolver = function()
            return
            {
                recipeToMatIdTable = function(picked)
                    if picked == recipe then return { 4040001, 4040001, 4040002, 0, 0, 0, 0, 0 } end

                    return { 0, 0, 0, 0, 0, 0, 0, 0 }
                end,
                recipesToItemIdTable = function() return { recipe.resultItemID } end,
            }
        end
        local player = makeCraftPlayer(rec)
        if options.hq then
            player.getItemPackage = function()
                return
                {
                    getItemAtSlot = function()
                        return { itemId = 4040001, quality = 2, serverItemId = '9007199254740993' }
                    end,
                }
            end
        end

        player.getLocalGuildleveAttempt = function() return attempt end
        player.getLocalGuildleveCraftResults = function()
            return { guildleveId = 120007, variant = 1, generation = '2', producedQuantity = '1' }
        end
        player.beginLocalGuildleveSynthesis = function()
            if options.refuseBegin then return false, 'persistenceFailed' end

            rec.synthesized = rec.synthesized + 1
            attempt.attemptsRemaining = options.remaining
            attempt.state = options.remaining == 0 and 3 or 1
            return 'token-' .. rec.synthesized
        end
        player.completeLocalGuildleveSynthesis = function(_self, token)
            if not options.credited then return false, 'persistenceFailed' end

            rec.experienceToken = token
            return true
        end
        env.callClientFunction = function(_player, _name, _actor, sub, ...)
            if sub == 'selectCraftQuest' then return { actorId = 0xA0F00000 + 120007 } end

            if sub == 'confirmLeve' or sub == 'confirmRcp' then return true end

            if sub == 'selectRcp' then return options.hq and 2 or 1 end

            if sub == 'craftCommandUI' then return options.choice end

            if sub == 'askContinueLocalleve' then
                table.insert(rec.asks, { ... })
                return #rec.asks == 1 and (options.answer or 1) or 2
            end

            if sub == 'start' then
                rec.starts = rec.starts + 1
                rec.lastRequested = ({ ... })[3]
                rec.lastMaterials = { select(4, ...) }
                if rec.starts == 1 then return 3, 0 end

                if rec.starts == 2 then
                    local first = options.hq and { itemPackage = inventoryNormal, slot = 1 } or 0
                    return 1, 0, first, 0, 0, 0, 0, 0, 0, 0
                end

                return 0, 0
            end
        end
        loadCraftCommand(env).onEventStarted(player, 'commandactor')
        assert(rec.ended)
        return rec
    end

    it('asks to continue a local leve after a failed or uncredited synthesis', function()
        -- Quit, durability failure and a refused result save.
        for _, choice in ipairs({ 22507, 22506, 22550 }) do
            local rec = localSynthesisOutcome({ choice = choice, remaining = 1 })
            assert(#rec.asks == 2 and rec.synthesized == 2,
                'yes must reserve the next attempt and its failure must ask again: ' .. choice)
            local ask = rec.asks[1]
            assert(ask[2] == 120007 and ask[4] == 1 and ask[5] == 3 and ask[6] == 1,
                'the prompt must carry the live produced count, target and attempts')
        end
    end)

    it('returns to the start widget on yes with no local leve attempts left', function()
        for _, options in ipairs(
            {
                { choice = 22506, remaining = 0 },
                { choice = 22550, remaining = 0, credited = true },
            }) do
            local rec = localSynthesisOutcome(options)
            assert(#rec.asks == 1 and rec.asks[1][6] == 0, 'the last attempt must still ask')
            assert(rec.synthesized == 1 and rec.starts == 3 and rec.lastRequested == false,
                'yes without attempts must open the normal start widget')
        end
    end)

    it('prefills the chosen recipe on yes after a high-quality local leve craft', function()
        for _, answer in ipairs({ 1, 2 }) do
            local rec = localSynthesisOutcome(
                { choice = 22550, remaining = 1, credited = true, hq = true, answer = answer })
            assert(#rec.asks == 1 and rec.synthesized == 1 and rec.starts == 3,
                'an owned high-quality craft must ask and must not reserve again by itself')
            assert(rec.lastRequested == (answer == 1), 'only yes keeps the requested mode')
            local expected = answer == 1 and { 4040001, 4040001, 4040002, 0, 0, 0, 0, 0 } or
                { 0, 0, 0, 0, 0, 0, 0, 0 }
            assert(#rec.lastMaterials == 8)
            for index, itemId in ipairs(expected) do assert(rec.lastMaterials[index] == itemId) end
        end
    end)

    it('does not ask to continue after a refused local synthesis start', function()
        local rec = localSynthesisOutcome({ choice = 22506, remaining = 1, refuseBegin = true })
        assert(#rec.asks == 0 and rec.synthesized == 0 and rec.starts == 3)
    end)

    it('keeps a normal craft quest on the inventory result path', function()
        local rec = { transactions = {}, messages = {}, textMessages = {}, actionOrder = {} }
        local env = makeEnv(rec)
        env.getWorldMaster = function() return 'worldMaster' end
        env.wait = function() end
        env.callClientFunction = function(_player, _fname, _actor, sub)
            if sub == 'craftCommandUI' then return 22550 end
        end
        local quest =
        {
            getQuestId = function() return 110300 end,
            craftSuccess = function() error('normal quests do not use local-leve completion') end,
        }
        local player = makeCraftPlayer(rec)
        player.getQuestGuildleve = function() return nil end
        local command = loadCraftCommand(env)

        local completed = command.startCrafting(player, 'commandactor', 'craftJudge', 1,
            makeRecipe(), quest, 80, 0, 0)

        assert(completed == true and #rec.transactions == 1,
            'normal quest crafting should grant through the inventory batch')
    end)

    it('consumes and grants nothing when synthesis fails before completion', function()
        local rec = { added = {}, removed = {}, transactions = {}, messages = {}, textMessages = {} }
        local env = makeEnv(rec)
        env.getWorldMaster = function() return 'worldMaster' end
        env.wait = function() error('cancelled synthesis') end
        env.callClientFunction = function(_player, _fname, _actor, sub)
            if sub == 'craftCommandUI' then return 22550 end
        end
        local command = loadCraftCommand(env)

        local ok = pcall(
            command.startCrafting,
            makeCraftPlayer(rec), 'commandactor', 'craftJudge', 1,
            makeRecipe(), nil, 80, 0, 0)

        assert(ok == false, 'the harness should stop synthesis before completion')
        assert(#rec.transactions == 0,
            'cancelled synthesis should not submit an inventory transaction')
        assert(#rec.removed == 0,
            'failed synthesis should not consume materials or crystals')
        assert(#rec.added == 0,
            'failed synthesis should not grant an output row')
    end)

    it('projects the standard synthesis animation', function()
        local rec = { added = {}, removed = {}, transactions = {}, messages = {}, textMessages = {}, animations = {} }
        local env = makeEnv(rec)
        env.getWorldMaster = function() return 'worldMaster' end
        env.wait = function() error('stop after animation') end
        env.callClientFunction = function(_player, _fname, _actor, sub)
            if sub == 'craftCommandUI' then return 22550 end
        end
        local command = loadCraftCommand(env)

        local ok = pcall(
            command.startCrafting,
            makeCraftPlayer(rec), 'commandactor', 'craftJudge', 1,
            makeRecipe(), nil, 80, 0, 0)

        assert(ok == false, 'the harness should stop after the first crafting choice')
        assert(#rec.animations == 1 and rec.animations[1] == 0x10002000,
            'standard synthesis should select the class main-hand animation bank')
    end)

    it('closes the progress widget when the client cancels or returns no choice', function()
        for _, choice in ipairs({ 22507, false }) do
            local rec = { added = {}, removed = {}, transactions = {}, messages = {}, textMessages = {}, calls = {} }
            local env = makeEnv(rec)
            env.getWorldMaster = function() return 'worldMaster' end
            env.wait = function() error('cancel must not yield') end
            env.callClientFunction = function(_player, fname, _actor, sub)
                table.insert(rec.calls, tostring(fname) .. ':' .. tostring(sub))
                if sub == 'craftCommandUI' then
                    return choice
                end
            end
            local command = loadCraftCommand(env)

            local completed = command.startCrafting(
                makeCraftPlayer(rec), 'commandactor', 'craftJudge', 1,
                makeRecipe(), nil, 80, 0, 0)

            assert(completed == false, 'cancelled synthesis should report failure')
            assert(#rec.transactions == 0 and #rec.removed == 0 and #rec.added == 0,
                'cancelled synthesis should not mutate inventory')
            assert(rec.calls[#rec.calls] == 'delegateCommand:closeCraftProgressWidget',
                'cancelled synthesis should close the progress widget')
        end
    end)

    it('rejects obsolete synthesis IDs without advancing or mutating inventory', function()
        for _, staleId in ipairs({ 29902, 29910, 29917, 29918 }) do
            local rec = { added = {}, removed = {}, transactions = {}, messages = {}, textMessages = {}, calls = {} }
            local env = makeEnv(rec)
            env.getWorldMaster = function() return 'worldMaster' end
            env.wait = function() error('invalid command must not advance synthesis') end
            local commandCalls = 0
            env.callClientFunction = function(_player, fname, _actor, sub, ...)
                table.insert(rec.calls, tostring(fname) .. ':' .. tostring(sub))
                if sub == 'craftCommandUI' then
                    commandCalls = commandCalls + 1
                    return commandCalls == 1 and staleId or 22507
                end
            end
            local command = loadCraftCommand(env)

            local completed = command.startCrafting(
                makeCraftPlayer(rec), 'commandactor', 'craftJudge', 1,
                makeRecipe(), nil, 80, 0, 0)

            assert(completed == false, 'obsolete synthesis ID should be rejected: ' .. staleId)
            assert(#rec.transactions == 0 and #rec.removed == 0 and #rec.added == 0,
                'rejecting an obsolete command must not change inventory')
            assert(rec.calls[#rec.calls] == 'delegateCommand:closeCraftProgressWidget',
                'the rejected command should close the progress widget')
        end
    end)

    it('closes an uncertain terminal save without failure animation or reopening', function()
        local rec =
        {
            added = {},
            removed = {},
            completions = {},
            transactionResult = false,
            transactionError = 'synthesisReloadRequired',
            expReward = 25,
        }
        local env = makeEnv(rec)
        env.getWorldMaster = function() return 'worldMaster' end
        env.wait = function(seconds)
            assert(seconds == 3 and #rec.transactions == 0,
                'reload must not enter the failure/retry delay')
        end
        env.callClientFunction = function(_player, _fname, _actor, sub)
            if sub == 'craftCommandUI' then return 22550 end
        end
        local command = loadCraftCommand(env)
        local completed = command.startCrafting(makeCraftPlayer(rec),
            'commandactor', 'craftJudge', 1, makeRecipe(), nil, 80, 0, 0)
        assert(completed == nil and #rec.transactions == 1,
            'reload must leave the real terminal caller after its one save request')
        assert(#rec.completions == 0 and rec.recent == nil and rec.awarded == nil and rec.expPresented == nil,
            'reload must not announce failure, replay presentation or change volatile recipe history')
    end)

    it('does not present a result when the inventory transaction is rejected', function()
        local rec =
        {
            added = {},
            removed = {},
            transactions = {},
            messages = {},
            textMessages = {},
            actionOrder = {},
            transactionResult = false,
            transactionError = 'full',
            expReward = 25,
        }
        local env = makeEnv(rec)
        env.getWorldMaster = function() return 'worldMaster' end
        env.wait = function(seconds) rec.lastWait = seconds end
        env.callClientFunction = function(_player, _fname, _actor, sub)
            if sub == 'craftCommandUI' then return 22550 end
        end
        local command = loadCraftCommand(env)

        local completed = command.startCrafting(
            makeCraftPlayer(rec), 'commandactor', 'craftJudge', 1,
            makeRecipe(), nil, 80, 0, 0)

        assert(completed == false, 'a rejected inventory transaction should fail crafting')
        assert(#rec.completions == 1 and rec.completions[1].succeeded == false and rec.lastWait == 8,
            'a rejected transaction should play failed completion and finish its animation delay')
        assert(#rec.transactions == 1, 'completion should submit one atomic transaction')
        assert(rec.exp == nil and rec.expPresented == nil,
            'rejected inventory must neither save nor present synthesis EXP')
        assert(rec.messages[#rec.messages].textId == bahamut.gameMessage.INVENTORY_FULL,
            'a full inventory should report the transaction failure')
        for _, message in ipairs(rec.messages) do
            assert(message.textId ~= bahamut.gameMessage.ITEM_CREATED,
                'a rejected transaction must not report a created item')
        end
    end)

    it('dyes the selected equipment through one atomic ingredient and output batch', function()
        local rec =
        {
            added = {},
            removed = {},
            transactions = {},
            messages = {},
            textMessages = {},
            actionOrder = {},
        }
        local env = makeEnv(rec)
        env.getStaticActor = function() return 'craftJudge' end
        env.getWorldMaster = function() return 'worldMaster' end
        env.wait = function() error('dye recipes should bypass the synthesis steps') end
        local recipe =
        {
            id = 9001,
            resultItemID = 9050001,
            resultQuantity = 1,
            getMaterials = function() return { 4040000, 4040001 } end,
        }
        env.getRecipeResolver = function()
            return
            {
                getRecipeFromMats = function() return { recipe } end,
                recipesToItemIdTable = function() return { recipe.resultItemID } end,
                recipeToMatIdTable = function() return { 0, 0, 0, 0, 0, 0, 0, 0 } end,
            }
        end
        local startCalls = 0
        env.callClientFunction = function(_player, _fname, _actor, sub)
            if sub == 'closeCraftStartWidget' then
                table.insert(rec.actionOrder, 'close_widget')
            end

            if sub == 'start' then
                startCalls = startCalls + 1
                if startCalls == 1 then
                    local refs = {}
                    for slot = 0, 7 do
                        refs[#refs + 1] = { itemPackage = inventoryNormal, slot = slot }
                    end

                    return 1, 0, unpack(refs)
                end

                return 0, 0
            end

            if sub == 'selectRcp' then return 1 end

            if sub == 'confirmRcp' then return true end
        end

        local player = makeCraftPlayer(rec)
        player.getItemPackage = function(_self, packageId)
            assert(packageId == inventoryNormal)
            return
            {
                getItemAtSlot = function(_package, slot)
                    if slot == 0 then
                        return { itemId = 4040000, quality = 3, slot = 0, serverItemId = 77 }
                    end

                    if slot == 1 then
                        return
                        {
                            itemId = 4040000,
                            quality = 2,
                            slot = 1,
                            serverItemId = '9007199254740993',
                        }
                    end

                    if slot == 2 then
                        return { itemId = 4040001, quality = 1, slot = 2, serverItemId = 88 }
                    end

                    return { itemId = 4040010 + slot, quality = 1, slot = slot, serverItemId = 90 + slot }
                end,
            }
        end
        player.isDyeRecipe = function(_self, recipeId)
            assert(recipeId == recipe.id)
            return true
        end
        player.getDyeIngredients = function(_self, recipeId)
            assert(recipeId == recipe.id)
            return { equipmentItemId = 4040000, dyeItemId = 4040001 }
        end

        local command = loadCraftCommand(env)
        command.onEventStarted(player, 'commandactor')

        assert(#rec.transactions == 1,
            'dye completion should submit a single inventory transaction')
        local operations = rec.transactions[1]
        assert(#operations == 3 and operations[1].kind == 'removeItem' and
            operations[1].itemId == 4040001 and operations[2].kind == 'removeItemAtSlot' and
            operations[2].itemId == 4040000 and operations[2].slot == 1 and
            operations[2].serverItemId == '9007199254740993',
            'the dye batch should retain the exact selected equipment instance id')
        assert(operations[3].kind == 'addItem' and operations[3].itemId == recipe.resultItemID and
            operations[3].quantity == 1 and operations[3].quality == 2,
            'the dye result should preserve the last matching selected equipment quality')
        local sourceItem = operations[3].sourceItem
        assert(sourceItem ~= nil and sourceItem.packageId == inventoryNormal and
            sourceItem.slot == 1 and sourceItem.itemId == 4040000 and
            sourceItem.serverItemId == '9007199254740993',
            'the dye output should name the exact selected equipment instance')
        assert(#rec.removed == 0 and #rec.added == 0,
            'dye completion must not use separate package remove/add calls')
        local closeIndex, inventoryIndex, resultIndex
        for index, action in ipairs(rec.actionOrder) do
            if action == 'close_widget' and closeIndex == nil then closeIndex = index end

            if action == 'inventory' and inventoryIndex == nil then inventoryIndex = index end

            if action == bahamut.gameMessage.ITEM_CREATED then resultIndex = index end
        end

        assert(closeIndex ~= nil and inventoryIndex ~= nil and resultIndex ~= nil and
            closeIndex < inventoryIndex and inventoryIndex < resultIndex,
            'the start widget should close before dye operation and result presentation')
        assert(rec.actionOrder[1] == 'close_widget' and rec.ended == true and
            rec.states[#rec.states] == 0 and rec.musicReset == true,
            'dye success should close the start widget and restore the event state')

        rec.transactions = {}
        rec.messages = {}
        rec.textMessages = {}
        rec.actionOrder = {}
        rec.states = {}
        rec.ended = false
        rec.musicReset = false
        rec.transactionResult = false
        rec.transactionError = 'insufficientresource'
        startCalls = 0
        command.onEventStarted(player, 'commandactor')

        assert(#rec.transactions == 1 and rec.actionOrder[1] == 'close_widget' and
            rec.actionOrder[2] == 'inventory',
            'dye failure should close the widget before submitting its rejected batch')
        for _, message in ipairs(rec.messages) do
            assert(message.textId ~= bahamut.gameMessage.ITEM_CREATED,
                'a rejected dye transaction must not present a result')
        end

        assert(rec.messages[#rec.messages].textId == bahamut.gameMessage.CANNOT_SYNTHESIZE,
            'an insufficient-resource rejection should produce the failure message')
        assert(rec.actionOrder[#rec.actionOrder] == 'close_widget',
            'the rejected dye flow should close the start widget after reporting failure')
        assert(rec.ended == true and rec.states[#rec.states] == 0 and rec.musicReset == true,
            'dye failure should still restore music, state, and event cleanup')
    end)

    it('normalizes eight item references and selects recipes with Lua indices', function()
        local rec = { added = {}, removed = {}, calls = {} }
        local env = makeEnv(rec)
        env.getStaticActor = function() return 'craftJudge' end
        env.getWorldMaster = function() return 'worldMaster' end
        local recipe = makeRecipe()
        local startCalls, listCalls = 0, 0
        env.getRecipeResolver = function()
            return
            {
                getRecipeFromMats = function(...)
                    rec.materials = { ... }
                    return { recipe }
                end,
                recipesToItemIdTable = function() return { recipe.resultItemID } end,
                recipeToMatIdTable = function() return { 0, 0, 0, 0, 0, 0, 0, 0 } end,
            }
        end
        env.callClientFunction = function(_player, _fname, _actor, sub, ...)
            if sub == 'loadTextData' then return nil end

            if sub == 'start' then
                startCalls = startCalls + 1
                if startCalls > 1 then return 0, 0 end

                local refs = {}
                for slot = 0, 7 do
                    refs[#refs + 1] = { itemPackage = inventoryNormal, slot = slot }
                end

                return 1, 0, unpack(refs)
            end

            if sub == 'selectRcp' then
                listCalls = listCalls + 1
                -- The client chose without a list, so the resend after the decline answers none.
                return listCalls == 1 and 1 or 0
            end

            if sub == 'confirmRcp' then
                local args = { ... }
                rec.confirmedItemId = args[2]
                return false
            end
        end
        local command = loadCraftCommand(env)
        local player = makeCraftPlayer(rec)

        command.onEventStarted(player, 'commandactor')

        assert(#rec.materials == 8, 'item-reference selection should remain eight-wide')
        for index = 1, 8 do
            assert(rec.materials[index] == 4039999 + index,
                'item-reference material order should be preserved')
        end

        assert(rec.confirmedItemId == recipe.resultItemID,
            'recipe index 1 should select the first Lua recipe row')
        assert(rec.musicReset == true and rec.ended == true,
            'menu completion should restore music and end the event')
        assert(rec.states[#rec.states] == 0,
            'menu completion should restore the active actor state')
    end)

    it('reopens the recipe list after a declined confirm', function()
        for _, scenario in ipairs(
            {
                -- Back on the reopened list.
                { picks = { 1, 0 }, confirms = { false }, calls = 'start select confirm select start' },
                -- Another pick, accepted.
                {
                    picks = { 1, 2 },
                    confirms = { false, true },
                    calls = 'start select confirm select confirm start',
                    crafted = 2,
                },
                -- One recipe chosen without a list, so the client answers none.
                {
                    count = 1,
                    picks = { 1, 0 },
                    confirms = { false },
                    calls = 'start select confirm select start',
                },
                -- One recipe the client still listed, picked again.
                {
                    count = 1,
                    picks = { 1, 1 },
                    confirms = { false, true },
                    calls = 'start select confirm select confirm start',
                    crafted = 1,
                },
            }) do
            local rec = { calls = {}, transactions = {}, messages = {}, textMessages = {}, actionOrder = {} }
            local env = makeEnv(rec)
            env.getStaticActor = function() return 'craftJudge' end
            env.getWorldMaster = function() return 'worldMaster' end
            env.wait = function() end
            local recipes = { makeRecipe() }
            if scenario.count ~= 1 then
                recipes[2] = makeRecipe()
                recipes[2].id = 90202
            end

            env.getRecipeResolver = function()
                return
                {
                    getRecipeFromMats = function() return recipes end,
                    recipesToItemIdTable = function() return { 9050001, 9050001 } end,
                    recipeToMatIdTable = function() return { 0, 0, 0, 0, 0, 0, 0, 0 } end,
                }
            end
            local seen = {}
            local starts, selects, confirms = 0, 0, 0
            env.callClientFunction = function(_player, _fname, _actor, sub, ...)
                if sub == 'start' then
                    starts = starts + 1
                    seen[#seen + 1] = 'start'
                    if starts > 1 then
                        -- A declined pick resumes the open widget. An accepted one opens a new one.
                        assert(({ ... })[2] == (scenario.crafted and 0 or -1), 'unexpected start mode')
                        return 0, 0
                    end

                    return 1, 0, 4040001, 4040001, 4040002, 0, 0, 0, 0, 0
                end

                if sub == 'selectRcp' then
                    selects = selects + 1
                    seen[#seen + 1] = 'select'
                    return scenario.picks[selects] or 0
                end

                if sub == 'confirmRcp' then
                    confirms = confirms + 1
                    seen[#seen + 1] = 'confirm'
                    return scenario.confirms[confirms]
                end

                if sub == 'craftCommandUI' then return 22507 end
            end
            local player = makeCraftPlayer(rec)
            local crafted
            player.beginSynthesis = function(_self, recipeId)
                crafted = recipeId
                return nil, 'unavailable'
            end
            loadCraftCommand(env).onEventStarted(player, 'commandactor')

            assert(table.concat(seen, ' ') == scenario.calls, table.concat(seen, ' '))
            assert(crafted == (scenario.crafted and recipes[scenario.crafted].id),
                'only the accepted pick may start a synthesis')
        end
    end)

    it('filters recipe candidates to the active crafting class when job metadata exists', function()
        local rec = { calls = {} }
        local env = makeEnv(rec)
        env.getStaticActor = function() return 'craftJudge' end
        env.getWorldMaster = function() return 'worldMaster' end
        local carpentry = { id = 1, job = 'CRP', resultItemID = 9050001 }
        local alchemy = { id = 2, job = 'ALC', resultItemID = 9050002 }
        env.getRecipeResolver = function()
            return
            {
                getRecipeFromMats = function() return { carpentry, alchemy } end,
                recipesToItemIdTable = function(recipes)
                    rec.listedRecipeIds = {}
                    for _, recipe in ipairs(recipes) do
                        rec.listedRecipeIds[#rec.listedRecipeIds + 1] = recipe.id
                    end

                    return { recipes[1].resultItemID }
                end,
                recipeToMatIdTable = function() return { 0, 0, 0, 0, 0, 0, 0, 0 } end,
            }
        end
        local startCalls = 0
        env.callClientFunction = function(_player, fname, _actor, sub)
            table.insert(rec.calls, tostring(fname) .. ':' .. tostring(sub))
            if sub == 'start' then
                startCalls = startCalls + 1
                if startCalls == 1 then
                    local refs = {}
                    for slot = 0, 7 do
                        refs[#refs + 1] = { itemPackage = inventoryNormal, slot = slot }
                    end

                    return 1, 0, unpack(refs)
                end

                return 0, 0
            end

            if sub == 'selectRcp' then return 0 end
        end
        local player = makeCraftPlayer(rec)
        player.getClass = function() return 29 end
        local command = loadCraftCommand(env)

        command.onEventStarted(player, 'commandactor')

        assert(#rec.listedRecipeIds == 1 and rec.listedRecipeIds[1] == carpentry.id,
            'the selection widget should receive only the active class recipe')
    end)

    it('resolves self-repair package and slot before generic cleanup', function()
        local rec = { ended = false, lookedUpPackage = nil, lookedUpSlot = nil, repairedSlot = nil }
        local env = makeEnv(rec)
        env.getItemData = function(itemId)
            assert(itemId == 8031120, 'self-repair should use the selected catalog id')
            return { isRepairable = true, durability = 1000 }
        end
        env.getStaticActor = function()
            error('self-repair must not enter the synthesis widget path')
        end
        local player =
        {
            actorId = 0x100,
            getItemPackage = function(_self, packageId)
                rec.lookedUpPackage = packageId
                return
                {
                    getItemAtSlot = function(_package, slot)
                        rec.lookedUpSlot = slot
                        return { itemId = 8031120, durability = 500 }
                    end,
                    repairItemAtSlot = function(_package, slot)
                        rec.repairedSlot = slot
                    end,
                }
            end,
            endEvent = function()
                rec.ended = true
            end,
        }
        local command = loadCraftCommand(env)

        command.onEventStarted(
            player,
            { actorId = 0xA0F00000 + 22013 },
            'commandForced',
            nil,
            { actorId = 0x100, itemPackage = inventoryNormal, slot = 3 })

        assert(rec.lookedUpPackage == inventoryNormal and rec.lookedUpSlot == 3,
            'self-repair should resolve the package and slot supplied by the client')
        assert(rec.repairedSlot == 3,
            'self-repair should restore the validated package slot')
        assert(rec.ended == true,
            'gated self-repair should complete the generic event cleanly')
    end)

    -- Encoded width of one delegateCommand argument. The judge, command and
    -- quest stand-ins here are actors on the wire.
    local function argumentStreamBytes(name, ...)
        local bytes = 5 + (#name + 2) + 5
        for i = 2, select('#', ...) do
            local value = select(i, ...)
            bytes = bytes + (type(value) == 'boolean' and 1 or
                type(value) == 'string' and #value + 2 or 5)
        end

        return bytes
    end

    it('offers five abilities within the client argument stream', function()
        local rec = { transactions = {}, messages = {}, textMessages = {}, actionOrder = {} }
        local env = makeEnv(rec)
        env.getWorldMaster = function() return 'worldMaster' end
        env.wait = function() end
        local offered, bytes
        env.callClientFunction = function(_player, _fname, _actor, sub, ...)
            if sub == 'craftCommandUI' then
                offered = { select(4, ...) }
                bytes = argumentStreamBytes(sub, ...)
                return 22507
            end
        end
        local player = makeCraftPlayer(rec)
        player.getCraftingSynthesisAbilityTable = function()
            return { 29531, 29532, 29533, 29534, 29537 }
        end
        local command = loadCraftCommand(env)

        command.startCrafting(player, 'commandactor', 'craftJudge', 1,
            makeRecipe(), nil, 100, 0, 0)

        assert(offered ~= nil and #offered == 5 and offered[1] == 29531,
            'every ready ability should be offered and Wait left to the client')
        assert(bytes <= 0x40, 'craftCommandUI arguments must fit, got ' .. tostring(bytes))
    end)

    it('confirms a craft quest with its journal phase and values', function()
        local rec = { calls = {}, messages = {} }
        local env = makeEnv(rec)
        env.Quest =
        {
            getByQuestId = function()
                return { getJournalInformation = function() return 1, 0, 3 end }
            end,
        }
        local sent, bytes
        env.callClientFunction = function(_player, _fname, _actor, sub, ...)
            if sub == 'selectCraftQuest' then return { actorId = bahamut.actorId.QUEST_MASK + 110300 } end

            sent = { select(2, ...) }
            bytes = argumentStreamBytes(sub, ...)
            return true
        end
        local quest =
        {
            getQuestId = function() return 110300 end,
            getPhase = function() return 10 end,
        }
        local player =
        {
            getQuest = function() return quest end,
            sendGameMessage = function() end,
        }
        local command = loadCraftCommand(env)

        assert(command.getCraftQuest(player, 'craftJudge', 'commandactor') == quest)
        assert(sent ~= nil and table.concat(sent, ',') == '110300,10,1,0,3,0,0',
            'cfmQst should carry the quest phase and its journal values')
        assert(bytes <= 0x40, 'cfmQst arguments must fit, got ' .. tostring(bytes))
    end)
end)
