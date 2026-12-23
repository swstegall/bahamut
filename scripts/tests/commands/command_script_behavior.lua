-----------------------------------
-- Spec: Command Script Behavior
-----------------------------------

dofile('scripts/enum/message_type.lua')
dofile('scripts/enum/music.lua')
dofile('scripts/enum/mount_state.lua')
dofile('scripts/enum/actor_state.lua')
dofile('scripts/tests/helpers/log_sandbox.lua')

describe('confirmation answer commands', function()
    for _, prompt in ipairs({ 'Raise', 'Warp' }) do
        it('routes Confirm' .. prompt .. ' answers without applying effects in Lua', function()
            local command = assert(loadfile('scripts/commands/client/Confirm' .. prompt .. 'Command.lua'))()
            for _, answer in ipairs({ 1, 2 }) do
                local calls = {}
                local player =
                {
                    endEvent = function()
                        table.insert(calls, 'end')
                    end,
                }
                local variation = prompt == 'Raise' and 40001 or 20001
                local method = prompt == 'Raise' and 'resolveRaiseOffer' or 'resolvePartyTeleportOffer'
                player[method] = function(_self, receivedVariation, receivedAnswer)
                    assert(receivedVariation == variation and receivedAnswer == answer)
                    table.insert(calls, 'answer')
                end
                command.onEventStarted(player, nil, 'commandRequest', variation, answer,
                    nil, nil, nil, nil, nil, nil, nil)
                assert(#calls == 2)
                assert(calls[1] == (prompt == 'Warp' and 'end' or 'answer'))
                assert(calls[2] == (prompt == 'Warp' and 'answer' or 'end'))
            end
        end)

        it('closes Confirm' .. prompt .. ' when the answer tuple is absent', function()
            local command = assert(loadfile('scripts/commands/client/Confirm' .. prompt .. 'Command.lua'))()
            local ended = false
            command.onEventStarted({ endEvent = function() ended = true end }, nil, 'commandRequest')
            assert(ended)
        end)
    end
end)

describe('command script content behavior (emote / chocobo / ability / party)', function()
    local function loadCommand(path)
        local chunk, err = loadfile(path)
        assert(chunk, 'failed to load ' .. path .. ': ' .. tostring(err))
        local env = {}
        for _, name in ipairs(
            {
                'pairs', 'ipairs', 'tostring', 'tonumber', 'type', 'next',
                'select', 'string', 'table', 'print', 'assert', 'pcall',
                'setmetatable', 'getmetatable', 'unpack', 'require',
            }) do
            env[name] = _G[name]
        end

        -- Real message-channel vocabulary; converted commands read it at run time.
        env.bahamut = { log = bahamut.test.log.new(), messageType = bahamut.messageType, gameMessage = bahamut.gameMessage, musicMode = bahamut.musicMode, musicSong = bahamut.musicSong, mountState = bahamut.mountState, actorState = bahamut.actorState }
        env._G = env

        local enumChunk, enumErr = loadfile('scripts/enum/emote.lua')
        assert(enumChunk, 'failed to load scripts/enum/emote.lua: ' .. tostring(enumErr))
        setfenv(enumChunk, env)
        enumChunk()

        local aetheryteChunk, aetheryteErr = loadfile('scripts/enum/aetheryte.lua')
        assert(aetheryteChunk, 'failed to load scripts/enum/aetheryte.lua: ' .. tostring(aetheryteErr))
        setfenv(aetheryteChunk, env)
        aetheryteChunk()

        local animationChunk, animationErr = loadfile('scripts/enum/animation.lua')
        assert(animationChunk, 'failed to load scripts/enum/animation.lua: ' .. tostring(animationErr))
        setfenv(animationChunk, env)
        animationChunk()

        local eventActorChunk = assert(loadfile('scripts/utils/event_actor.lua'))
        setfenv(eventActorChunk, env)
        eventActorChunk()

        local guildleveChunk = assert(loadfile('scripts/globals/guildleve.lua'))
        setfenv(guildleveChunk, env)
        guildleveChunk()
        setfenv(chunk, env)
        return chunk(), env
    end

    describe('RequestInformationCommand', function()
        local function request(dataName, journalIndex, detail)
            local log = {}
            local player =
            {
                getRegionalGuildleveJournalDetail = function(_self, slot)
                    table.insert(log, { 'lookup', slot })
                    return detail
                end,
                sendUserData = function(_self, ...)
                    table.insert(log, { 'reply', ... })
                end,
                endEvent = function()
                    table.insert(log, { 'endEvent' })
                end,
            }
            local command = loadCommand('scripts/commands/client/RequestInformationCommand.lua')
            command.onEventStarted(player, nil, 'commandRequest', dataName, journalIndex,
                nil, nil, nil, nil, nil, nil, nil)
            assert(log[#log][1] == 'endEvent', 'every detail request must end the event')
            local reply = log[#log - 1]
            assert(#reply == 12 and reply[2] == 'requestedData' and reply[3] == 'activegl',
                'detail reply must preserve the tag, index and eight values')
            for index = 5, 11 do
                assert(type(reply[index]) == 'number', 'A1 through A7 must be numeric')
            end

            assert(reply[12] == false, 'A8 must hide the stage icon')
            return log, reply
        end

        it('resolves the one-based regional position and sends all detail values', function()
            local log, reply = request('activegl', 1,
                { rewardItem1 = 1000001, rewardQuantity1 = 956, rewardItem2 = 8070301, rewardQuantity2 = 1 })
            assert(#log == 3 and log[1][1] == 'lookup' and log[1][2] == 0,
                'client position one must resolve server journal slot zero')
            assert(reply[4] == 1 and reply[7] == 1000001 and reply[8] == 956 and
                reply[9] == 8070301 and reply[10] == 1 and reply[11] == 0,
                'reply must echo the index and preserve rewards without an evaluation')
        end)

        it('sends the Retry allowance of a Failed entry as A1', function()
            local _, reply = request('activegl', 2, { retryAllowance = 5, rewardItem1 = 1000001, rewardQuantity1 = 956 })
            assert(reply[4] == 2 and reply[5] == 5 and reply[6] == 0 and reply[7] == 1000001,
                'A1 must carry the allowance with A2 still zero')
        end)

        it('replies safely for an empty final slot', function()
            local log, reply = request('activegl', 8)
            assert(log[1][2] == 7 and reply[4] == 8, 'position eight must resolve slot seven')
            for index = 5, 11 do
                assert(reply[index] == 0, 'empty slots must return zero detail values')
            end
        end)

        it('rejects invalid names and indices without a journal lookup', function()
            local cases =
            {
                { 'qtdata',   1 },
                { 'activegl', 0 },
                { 'activegl', 9 },
                { 'activegl', 1.5 },
                { 'activegl', '1' },
                { 'activegl' },
            }
            for _, entry in ipairs(cases) do
                local log, reply = request(entry[1], entry[2])
                assert(#log == 2, 'invalid requests must not resolve a journal slot')
                for index = 5, 11 do
                    assert(reply[index] == 0, 'invalid requests must return zero detail values')
                end
            end
        end)
    end)

    describe('linkshell invite command targets', function()
        it('unwraps the invited actor reference and preserves the linkshell name', function()
            local calls = {}
            local player = { endEvent = function() table.insert(calls, { 'end' }) end }
            local manager =
            {
                requestWorldLinkshellInviteMember = function(_self, ...)
                    table.insert(calls, { 'invite', ... })
                end,
            }
            local command, env = loadCommand('scripts/commands/client/LinkshellInviteCommand.lua')
            env.getWorldManager = function() return manager end

            command.onEventStarted(player, nil, 'commandRequest', 'Bahamut Shell',
                nil, nil, nil, { actorId = 0x203 })

            assert(#calls == 2 and calls[1][1] == 'invite' and calls[2][1] == 'end',
                'linkshell invite should request the invite then end the event')
            assert(calls[1][2] == player and calls[1][3] == 'Bahamut Shell' and calls[1][4] == 0x203,
                'linkshell invite should preserve the player, shell name and numeric actor target')
        end)

        it('passes an invitee character name through and prefers it over an actor', function()
            local calls = {}
            local player = { endEvent = function() table.insert(calls, { 'end' }) end }
            local manager =
            {
                requestWorldLinkshellInviteMember = function(_self, ...)
                    table.insert(calls, { 'invite', ... })
                end,
            }
            local command, env = loadCommand('scripts/commands/client/LinkshellInviteCommand.lua')
            env.getWorldManager = function() return manager end

            command.onEventStarted(player, nil, 'commandRequest', 'Bahamut Shell',
                'Bahamut Guest', nil, nil, nil)
            assert(#calls == 2 and calls[1][1] == 'invite' and calls[2][1] == 'end',
                'linkshell invite by name should request the invite then end the event')
            assert(calls[1][3] == 'Bahamut Shell' and calls[1][4] == 'Bahamut Guest',
                'linkshell invite by name should forward the shell and invitee names')

            calls = {}
            command.onEventStarted(player, nil, 'commandRequest', 'Bahamut Shell',
                'Bahamut Guest', nil, nil, { actorId = 0x203 })
            assert(calls[1][4] == 'Bahamut Guest', 'a supplied name should win over an actor')
        end)

        it('sends no invite when neither a name nor an actor is supplied', function()
            for _, name in ipairs({ '', 42 }) do
                local calls = {}
                local player = { endEvent = function() table.insert(calls, { 'end' }) end }
                local manager =
                {
                    requestWorldLinkshellInviteMember = function(_self, ...)
                        table.insert(calls, { 'invite', ... })
                    end,
                }
                local command, env = loadCommand('scripts/commands/client/LinkshellInviteCommand.lua')
                env.getWorldManager = function() return manager end

                command.onEventStarted(player, nil, 'commandRequest', 'Bahamut Shell',
                    name, nil, nil, nil)
                assert(#calls == 1 and calls[1][1] == 'end',
                    'linkshell invite without a usable target should only end the event')
            end
        end)

        it('cancels the requesting player invite regardless of a supplied actor reference', function()
            local calls = {}
            local player = { endEvent = function() table.insert(calls, { 'end' }) end }
            local manager =
            {
                requestWorldLinkshellCancelInvite = function(_self, ...)
                    table.insert(calls, { 'cancel', ... })
                end,
            }
            local command, env = loadCommand('scripts/commands/client/LinkshellInviteCancelCommand.lua')
            env.getWorldManager = function() return manager end

            command.onEventStarted(player, nil, 'commandRequest', nil,
                nil, nil, nil, { actorId = 0x203 })

            assert(#calls == 2 and calls[1][1] == 'cancel' and calls[2][1] == 'end',
                'linkshell cancel should request cancellation then end the event')
            assert(#calls[1] == 2 and calls[1][2] == player,
                'linkshell cancel should forward only the requesting player')
        end)
    end)

    describe('EmoteStandardCommand', function()
        local function makePlayer(state)
            local calls = {}
            local player =
            {
                getState = function() return state end,
                doEmote = function(_self, targetId, animId, descId)
                    table.insert(calls, { 'doEmote', targetId, animId, descId })
                end,
                sendMessage = function(_self, msgType, sender, message)
                    table.insert(calls, { 'sendMessage', msgType, sender, message })
                end,
                endEvent = function(_self)
                    table.insert(calls, { 'endEvent' })
                end,
            }
            return player, calls
        end

        it('emits doEmote with the exact target/animation/description then endEvent', function()
            local command = loadCommand('scripts/commands/client/EmoteStandardCommand.lua')
            local player, calls = makePlayer(0)

            command.onEventStarted(player, nil, 'commandContent', 101, 1, nil, nil, 0x200)

            assert(#calls == 2,
                'expected doEmote then endEvent, got ' .. tostring(#calls) .. ' calls')
            assert(calls[1][1] == 'doEmote', 'first call should be doEmote')
            assert(calls[1][2] == 0x200, 'expected target actor 0x200, got ' .. tostring(calls[1][2]))
            assert(calls[1][3] == 1, 'expected animation id 1, got ' .. tostring(calls[1][3]))
            assert(calls[1][4] == 21001, 'expected description id 21001, got ' .. tostring(calls[1][4]))
            assert(calls[2][1] == 'endEvent', 'second call should be endEvent')
        end)

        it('falls back to the blank description when showText is not 1', function()
            local command = loadCommand('scripts/commands/client/EmoteStandardCommand.lua')
            local player, calls = makePlayer(0)

            command.onEventStarted(player, nil, 'commandContent', 101, 0, nil, nil, 0x200)

            assert(calls[1][1] == 'doEmote', 'first call should be doEmote')
            assert(calls[1][4] == 10105,
                'expected blank description 10105 when showText ~= 1, got ' .. tostring(calls[1][4]))
        end)

        it('refuses an emote without data and names no id to the player', function()
            local command = loadCommand('scripts/commands/client/EmoteStandardCommand.lua')
            local player, calls = makePlayer(0)

            command.onEventStarted(player, nil, 'commandContent', 999999, 1, nil, nil, 0x200)

            assert(calls[1][1] == 'sendMessage' and calls[1][2] == bahamut.messageType.SYSTEM_ERROR,
                'unknown emote should refuse on the error channel')
            assert(calls[1][4] == 'That emote is not available.',
                'unknown emote should get a plain refusal, got ' .. tostring(calls[1][4]))
            assert(calls[2][1] == 'endEvent', 'unknown emote should still end the event')
        end)

        it('plays an emote aimed at an actor-typed target on that target', function()
            local command = loadCommand('scripts/commands/client/EmoteStandardCommand.lua')
            local player, calls = makePlayer(0)

            command.onEventStarted(player, nil, 'commandRequest', 101, 1, nil, nil, { actorId = 0xB8 })

            assert(calls[1][1] == 'doEmote', 'first call should be doEmote')
            assert(calls[1][2] == 0xB8, 'expected target actor 0xB8, got ' .. tostring(calls[1][2]))
            assert(calls[2][1] == 'endEvent', 'second call should be endEvent')
        end)
    end)

    describe('CheckCommand', function()
        local function makePlayer(found)
            local calls = {}
            local player =
            {
                getActorInInstance = function(_self, actorId)
                    table.insert(calls, { 'getActorInInstance', actorId })
                    return found and { actorId = actorId } or nil
                end,
                examinePlayer = function(_self, actor)
                    table.insert(calls, { 'examinePlayer', actor.actorId })
                end,
                endEvent = function(_self)
                    table.insert(calls, { 'endEvent' })
                end,
            }
            return player, calls
        end

        it('examines the actor-typed target the client names', function()
            local command = loadCommand('scripts/commands/client/CheckCommand.lua')
            local player, calls = makePlayer(true)

            command.onEventStarted(player, nil, 'commandRequest', true, nil, nil, nil, { actorId = 0xB8 })

            assert(calls[1][1] == 'getActorInInstance' and calls[1][2] == 0xB8,
                'expected the numeric actor id 0xB8 lookup, got ' .. tostring(calls[1][2]))
            assert(calls[2][1] == 'examinePlayer' and calls[2][2] == 0xB8, 'expected the target to be examined')
            assert(calls[3][1] == 'endEvent', 'the event should end last')
        end)

        it('still accepts a numeric target and ends without one', function()
            local command = loadCommand('scripts/commands/client/CheckCommand.lua')
            local player, calls = makePlayer(true)
            command.onEventStarted(player, nil, 'commandRequest', true, nil, nil, nil, 0x200)
            assert(calls[1][2] == 0x200 and calls[2][1] == 'examinePlayer')

            local missingPlayer, missingCalls = makePlayer(false)
            command.onEventStarted(missingPlayer, nil, 'commandRequest', true, nil, nil, nil, 0x200)
            assert(#missingCalls == 2 and missingCalls[2][1] == 'endEvent', 'a missing target only ends the event')
        end)
    end)

    describe('ActivateCommand', function()
        local function makePlayer()
            local calls = {}
            local player =
            {
                setBattleMode = function(_self, commandId)
                    table.insert(calls, { 'setBattleMode', commandId })
                end,
                endEvent = function(_self)
                    table.insert(calls, { 'endEvent' })
                end,
            }
            return player, calls
        end

        it('sheathes by forwarding the Passive Mode static actor id and firing playerActive', function()
            local command, env = loadCommand('scripts/commands/client/ActivateCommand.lua')
            local player, calls = makePlayer()
            local signals = {}
            env.sendSignal = function(signal)
                table.insert(signals, signal)
            end

            command.onEventStarted(player, { actorId = 0xA0F0520A }, 'commandForced')

            assert(#calls == 2,
                'expected setBattleMode then endEvent, got ' .. tostring(#calls) .. ' calls')
            assert(calls[1][1] == 'setBattleMode' and calls[1][2] == 0xA0F0520A,
                'expected setBattleMode(0xA0F0520A), got ' .. tostring(calls[1][1]) .. '/' .. tostring(calls[1][2]))
            assert(calls[2][1] == 'endEvent', 'second call should be endEvent')
            assert(#signals == 1 and signals[1] == 'playerActive',
                'expected the playerActive signal, got ' .. tostring(#signals) .. ' signals')
        end)
    end)

    describe('BonusPointCommand', function()
        local function makePlayer(allocation, activeClassId)
            local calls = {}
            local player =
            {
                getBonusPointAllocation = function(_self)
                    return allocation
                end,
                getClass = function(_self)
                    return activeClassId
                end,
                setBonusPointAllocation = function(_self, ...)
                    table.insert(calls, { 'setBonusPointAllocation', ... })
                end,
                endEvent = function(_self)
                    table.insert(calls, { 'endEvent' })
                end,
            }
            return player, calls
        end

        local function runCommand(allocation, activeClassId, clientResult)
            local command, env = loadCommand('scripts/commands/client/BonusPointCommand.lua')
            local player, calls = makePlayer(allocation, activeClassId)
            env.callClientFunction = function(_player, mode, actor, functionName, ...)
                table.insert(calls, { 'callClientFunction', mode, actor, functionName, ... })
                return unpack(clientResult)
            end

            command.onEventStarted(player, 'bonusPointActor', 'commandContent')
            return calls
        end

        it('passes the exact operateUI budget, cap, and six current allocations', function()
            local calls = runCommand(
                {
                    budget = 14,
                    cap = 3,
                    strength = 1,
                    vitality = 2,
                    dexterity = 3,
                    intelligence = 4,
                    mind = 5,
                    piety = 6,
                },
                22,
                { false })

            assert(#calls == 2, 'operateUI should be followed only by endEvent')
            assert(calls[1][1] == 'callClientFunction',
                'bonus point command should call callClientFunction first')
            assert(calls[1][2] == 'delegateCommand',
                'operateUI should use the delegateCommand mode')
            assert(calls[1][3] == 'bonusPointActor',
                'operateUI should preserve the command actor')
            assert(calls[1][4] == 'operateUI',
                'bonus point command should invoke operateUI')
            assert(calls[1][5] == 14 and calls[1][6] == 3,
                'operateUI should receive budget 14 and cap 3')
            assert(calls[1][7] == 1 and calls[1][8] == 2 and calls[1][9] == 3,
                'operateUI should receive strength, vitality, and dexterity')
            assert(calls[1][10] == 4 and calls[1][11] == 5 and calls[1][12] == 6,
                'operateUI should receive intelligence, mind, and piety')
            assert(calls[2][1] == 'endEvent',
                'bonus point command should close the event')
        end)

        it('persists exactly six allocations after a confirmed seven-result response', function()
            local calls = runCommand(
                {
                    budget = 20,
                    cap = 10,
                    strength = 0,
                    vitality = 0,
                    dexterity = 0,
                    intelligence = 0,
                    mind = 0,
                    piety = 0,
                },
                7,
                { true, 1, 2, 3, 4, 5, 6 })

            assert(#calls == 3,
                'confirmed allocation should call UI, persist, and endEvent')
            assert(calls[2][1] == 'setBonusPointAllocation',
                'confirmed response should persist through the player')
            assert(#calls[2] == 8,
                'persistence call should contain class id plus exactly six allocations')
            assert(calls[2][2] == 7,
                'persistence should use the active class id')
            assert(calls[2][3] == 1 and calls[2][4] == 2 and calls[2][5] == 3,
                'persistence should preserve strength, vitality, and dexterity')
            assert(calls[2][6] == 4 and calls[2][7] == 5 and calls[2][8] == 6,
                'persistence should preserve intelligence, mind, and piety')
            assert(calls[3][1] == 'endEvent',
                'confirmed response should end the command event')
        end)

        it('does not persist a declined response', function()
            local calls = runCommand(
                {
                    budget = 20,
                    cap = 10,
                    strength = 0,
                    vitality = 0,
                    dexterity = 0,
                    intelligence = 0,
                    mind = 0,
                    piety = 0,
                },
                22,
                { false, 1, 2, 3, 4, 5, 6 })

            assert(#calls == 2,
                'declined response should only call UI and endEvent')
            assert(calls[1][1] == 'callClientFunction',
                'declined response should still complete the UI call')
            assert(calls[2][1] == 'endEvent',
                'declined response should end the command event')
        end)

        it('does not persist a malformed response tuple', function()
            local calls = runCommand(
                {
                    budget = 20,
                    cap = 10,
                    strength = 0,
                    vitality = 0,
                    dexterity = 0,
                    intelligence = 0,
                    mind = 0,
                    piety = 0,
                },
                22,
                { true, 1, 2, 3, 4, 5 })

            assert(#calls == 2,
                'malformed response should only call UI and endEvent')
            assert(calls[1][1] == 'callClientFunction',
                'malformed response should still complete the UI call')
            assert(calls[2][1] == 'endEvent',
                'malformed response should end the command event')
        end)

        it('still opens the UI when the player has no bonus point policy', function()
            local calls = runCommand(
                {
                    budget = 0,
                    cap = 0,
                    strength = 0,
                    vitality = 0,
                    dexterity = 0,
                    intelligence = 0,
                    mind = 0,
                    piety = 0,
                },
                36,
                { false })

            assert(#calls == 2,
                'zero-policy command should still open the UI before ending the event')
            assert(calls[1][1] == 'callClientFunction',
                'zero-policy command should call operateUI with a zero budget and cap')
            assert(calls[1][5] == 0 and calls[1][6] == 0,
                'operateUI should receive budget 0 and cap 0')
            assert(calls[2][1] == 'endEvent',
                'zero-policy command should still end the event')
        end)

        it('never persists a confirmed response under a zero bonus point policy', function()
            local calls = runCommand(
                {
                    budget = 0,
                    cap = 0,
                    strength = 0,
                    vitality = 0,
                    dexterity = 0,
                    intelligence = 0,
                    mind = 0,
                    piety = 0,
                },
                36,
                { true, 0, 0, 0, 0, 0, 0 })

            assert(#calls == 2,
                'zero-policy confirm should only call UI and endEvent')
            assert(calls[1][1] == 'callClientFunction',
                'zero-policy confirm should still complete the UI call')
            assert(calls[2][1] == 'endEvent',
                'zero-policy confirm should end the event without a persistence call')
        end)
    end)

    describe('ChangeJobCommand', function()
        local function runCommand(mode)
            local command = loadCommand('scripts/commands/client/ChangeJobCommand.lua')
            local calls = {}
            local player =
            {
                changeJob = function(_self, value)
                    table.insert(calls, { 'changeJob', value })
                end,
                endEvent = function(_self)
                    table.insert(calls, { 'endEvent' })
                end,
            }

            command.onEventStarted(player, nil, 'commandContent', mode)
            return calls
        end

        it('forwards activate and deactivate modes then ends the event', function()
            local activate = runCommand(1)
            local deactivate = runCommand(2)

            assert(#activate == 2 and activate[1][1] == 'changeJob' and
                activate[1][2] == 1 and activate[2][1] == 'endEvent',
                'activation should forward mode 1 then end the event')
            assert(#deactivate == 2 and deactivate[1][1] == 'changeJob' and
                deactivate[1][2] == 2 and deactivate[2][1] == 'endEvent',
                'deactivation should forward mode 2 then end the event')
        end)
    end)

    describe('ChocoboRideCommand', function()
        local function makePlayer(state)
            local calls = {}
            local zone = {}
            local player =
            {
                getState = function() return state end,
                getZone = function() return zone end,
                getMountState = function() return 0 end,
                rentalExpireTime = 0,
                changeMusic = function(_self, mode, musicId)
                    table.insert(calls, { 'changeMusic', musicId, mode })
                end,
                resetMusic = function(_self)
                    table.insert(calls, { 'resetMusic' })
                end,
                sendGameMessage = function(_self, _target, _worldMaster, textId, msgType)
                    table.insert(calls, { 'sendGameMessage', textId, msgType })
                end,
                setMountState = function(_self, mountState)
                    table.insert(calls, { 'setMountState', mountState })
                end,
                changeSpeed = function(_self, a, b, c, d)
                    table.insert(calls, { 'changeSpeed', a, b, c, d })
                end,
                changeState = function(_self, actorState)
                    table.insert(calls, { 'changeState', actorState })
                end,
                endEvent = function(_self)
                    table.insert(calls, { 'endEvent' })
                end,
            }
            return player, calls
        end

        it('mounts the chocobo: music 83, then mount state, then mounted state, then endEvent', function()
            local command, env = loadCommand('scripts/commands/client/ChocoboRideCommand.lua')
            env.getWorldMaster = function() return {} end
            local player, calls = makePlayer(0)

            command.onEventStarted(player, nil, 'commandContent', false)

            assert(calls[1][1] == 'changeMusic', 'first call should be changeMusic')
            assert(calls[1][2] == 83, 'expected chocobo music 83, got ' .. tostring(calls[1][2]))
            assert(calls[1][3] == bahamut.musicMode.FADE_IN, 'mounting should fade the music in')

            assert(calls[3][1] == 'setMountState', 'third call should be setMountState')
            assert(calls[3][2] == 1, 'expected chocobo mount state 1, got ' .. tostring(calls[3][2]))

            assert(calls[4][1] == 'changeState', 'fourth call should be changeState')
            assert(calls[4][2] == 15, 'expected mounted actor state 15, got ' .. tostring(calls[4][2]))

            assert(calls[#calls][1] == 'endEvent', 'last call should be endEvent')
            assert(#calls == 5, 'expected 5 recorded calls, got ' .. tostring(#calls))
        end)

        it('dismounts back to state 0 when already mounted', function()
            local command, env = loadCommand('scripts/commands/client/ChocoboRideCommand.lua')
            env.getWorldMaster = function() return {} end
            local player, calls = makePlayer(15)

            command.onEventStarted(player, nil, 'commandContent', false)

            local sawSetMountStateZero = false
            local sawChangeStateZero = false
            for _, call in ipairs(calls) do
                if call[1] == 'setMountState' and call[2] == 0 then
                    sawSetMountStateZero = true
                end

                if call[1] == 'changeState' and call[2] == 0 then
                    sawChangeStateZero = true
                end
            end

            assert(sawSetMountStateZero, 'dismount should setMountState(0)')
            assert(sawChangeStateZero, 'dismount should changeState(0)')
            assert(calls[1][1] == 'resetMusic', 'dismount should reset to the composed field music')
            assert(calls[#calls][1] == 'endEvent', 'last call should be endEvent')
        end)
    end)

    describe('EquipAbilityCommand', function()
        local function makePlayer()
            local calls = {}
            local player =
            {
                equipAbility = function(_self, slot, commandId)
                    table.insert(calls, { 'equipAbility', slot, commandId })
                end,
                sendGameMessage = function() end,
                endEvent = function()
                    table.insert(calls, { 'endEvent' })
                end,
            }
            return player, calls
        end

        local function loadAbilityCommand()
            local command, env = loadCommand(
                'scripts/commands/client/EquipAbilityCommand.lua')
            return command
        end

        it('passes the raw widget slot and command id to one operation', function()
            local command = loadAbilityCommand()
            local player, calls = makePlayer()

            command.onEventStarted(player, nil, 'commandContent', 2, 27100)

            assert(calls[1][1] == 'equipAbility',
                'first call should be equipAbility')
            assert(calls[1][2] == 2,
                'equipAbility should receive widget slot 2')
            assert(calls[1][3] == 27100,
                'equipAbility should receive command id 27100')
            assert(calls[2][1] == 'endEvent', 'equip should end the event')
            assert(#calls == 2, 'equip should make only two recorded calls')
        end)

        it('passes removal as a zero command id', function()
            local command = loadAbilityCommand()
            local player, calls = makePlayer()

            command.onEventStarted(player, nil, 'commandContent', 2, 0)

            assert(calls[1][1] == 'equipAbility',
                'first call should be equipAbility')
            assert(calls[1][2] == 2, 'equipAbility should receive slot 2')
            assert(calls[1][3] == 0,
                'equipAbility should receive zero for removal')
            assert(calls[2][1] == 'endEvent', 'unequip should end the event')
            assert(#calls == 2, 'unequip should make only two recorded calls')
        end)

        it('passes zero for first-open-slot placement', function()
            local command = loadAbilityCommand()
            local player, calls = makePlayer()

            command.onEventStarted(player, nil, 'commandContent', 0, 27100)

            assert(calls[1][1] == 'equipAbility',
                'first-open-slot should use the shared equipAbility operation')
            assert(calls[1][2] == 0,
                'first-open-slot should receive widget slot zero')
            assert(calls[1][3] == 27100,
                'first-open-slot should receive command id 27100')
            assert(calls[2][1] == 'endEvent',
                'first-open-slot equip should end the event')
        end)

        it('forwards malformed slots to the binding and still ends the event', function()
            local command = loadAbilityCommand()
            local player, calls = makePlayer()

            command.onEventStarted(player, nil, 'commandContent', -1, 27100)

            assert(calls[1][1] == 'equipAbility' and calls[1][2] == -1 and calls[1][3] == 27100,
                'malformed-slot equip should forward its raw arguments')
            assert(calls[2][1] == 'endEvent',
                'malformed-slot equip should still end the event')
            assert(#calls == 2,
                'malformed-slot equip should make one binding call and close the event')
        end)
    end)

    describe('party command boundary handlers', function()
        local function makeWorldManager()
            local calls = {}
            local manager =
            {
                requestWorldGroupInviteResult = function(_self, player, groupType, result)
                    table.insert(calls,
                        {
                            'requestWorldGroupInviteResult', player, groupType, result,
                        })
                end,
                requestWorldPartyInvite = function(_self, player, target)
                    table.insert(calls, { 'requestWorldPartyInvite', player, target })
                end,
                requestWorldPartyKick = function(_self, player, target)
                    table.insert(calls, { 'requestWorldPartyKick', player, target })
                end,
                requestWorldPartyPromote = function(_self, player, target)
                    table.insert(calls, { 'requestWorldPartyPromote', player, target })
                end,
                requestWorldPartyLeave = function(_self, player)
                    table.insert(calls, { 'requestWorldPartyLeave', player })
                end,
                requestWorldPartyDisband = function(_self, player)
                    table.insert(calls, { 'requestWorldPartyDisband', player })
                end,
            }
            return manager, calls
        end

        local function makePartyPlayer(leader)
            local calls = {}
            local player =
            {
                isPartyLeader = function()
                    return leader ~= false
                end,
                sendGameMessage = function(
                    _self,
                    target,
                    worldMaster,
                    messageId,
                    messageType,
                    sender,
                    iconId)
                    table.insert(calls,
                        {
                            'sendGameMessage',
                            target,
                            worldMaster,
                            messageId,
                            messageType,
                            sender,
                            iconId,
                        })
                end,
                setPartySign = function(_self, signId, targetActorId)
                    table.insert(calls, { 'setPartySign', signId, targetActorId })
                end,
                endEvent = function(_self)
                    table.insert(calls, { 'endEvent' })
                end,
            }
            return player, calls
        end

        local function loadPartyCommand(path, manager, worldMaster)
            local command, env = loadCommand(path)
            env.getWorldManager = function() return manager end
            env.getWorldMaster = function() return worldMaster end
            return command
        end

        local function assertOnlyEndEvent(calls, context)
            assert(#calls == 1, context .. ' should make only one player call')
            assert(calls[1][1] == 'endEvent', context .. ' should end the event')
        end

        it('unwraps party actor targets while preserving name precedence', function()
            local commands =
            {
                { 'PartyInviteCommand', 'requestWorldPartyInvite' },
                { 'PartyKickCommand',   'requestWorldPartyKick' },
                { 'PartyLeaderCommand', 'requestWorldPartyPromote' },
            }
            for _, entry in ipairs(commands) do
                for _, byName in ipairs({ false, true }) do
                    local manager, managerCalls = makeWorldManager()
                    local player, playerCalls = makePartyPlayer()
                    local command = loadPartyCommand(
                        'scripts/commands/client/' .. entry[1] .. '.lua', manager, {})

                    command.onEventStarted(player, nil, 'commandRequest', byName and 'Alpha' or nil,
                        nil, nil, nil, { actorId = 0x203 })

                    assert(#managerCalls == 1, entry[1] .. ' should make one world request')
                    assert(managerCalls[1][1] == entry[2] and managerCalls[1][2] == player,
                        entry[1] .. ' should preserve the request and player')
                    assert(managerCalls[1][3] == (byName and 'Alpha' or 0x203),
                        entry[1] .. ' should prefer a name and otherwise unwrap the actor target')
                    assertOnlyEndEvent(playerCalls, entry[1])
                end
            end
        end)

        describe('ConfirmGroupCommand', function()
            it('dispatches accept and refuse in either argument order', function()
                for _, groupType in ipairs({ 10001, 10002 }) do
                    for _, result in ipairs({ 1, 2 }) do
                        for _, reversed in ipairs({ false, true }) do
                            local manager, managerCalls = makeWorldManager()
                            local player, playerCalls = makePartyPlayer()
                            local command = loadPartyCommand(
                                'scripts/commands/client/ConfirmGroupCommand.lua', manager, {})

                            command.onEventStarted(player, nil, 'commandRequest',
                                reversed and result or groupType, reversed and groupType or result)

                            assert(#managerCalls == 1, 'confirm should make one world request')
                            assert(managerCalls[1][1] == 'requestWorldGroupInviteResult' and
                                managerCalls[1][2] == player and managerCalls[1][3] == groupType and
                                managerCalls[1][4] == result,
                                'confirm should dispatch the normalized group type and result')
                            assertOnlyEndEvent(playerCalls, 'confirm')
                        end
                    end
                end
            end)

            it('dispatches the result request with its group type then ends the event', function()
                local manager, managerCalls = makeWorldManager()
                local player, playerCalls = makePartyPlayer()
                local command = loadPartyCommand(
                    'scripts/commands/client/ConfirmGroupCommand.lua', manager, {})

                command.onEventStarted(player, nil, 'commandContent', 7, 2)

                assert(#managerCalls == 1, 'confirm should make one world request')
                assert(managerCalls[1][1] == 'requestWorldGroupInviteResult',
                    'confirm should dispatch requestWorldGroupInviteResult')
                assert(managerCalls[1][2] == player,
                    'confirm should pass the requesting player')
                assert(managerCalls[1][3] == 7,
                    'confirm should pass group type 7')
                assert(managerCalls[1][4] == 2,
                    'confirm should pass result 2')
                assertOnlyEndEvent(playerCalls, 'confirm')
            end)

            it('dispatches a decline result the same way', function()
                local manager, managerCalls = makeWorldManager()
                local player, playerCalls = makePartyPlayer()
                local command = loadPartyCommand(
                    'scripts/commands/client/ConfirmGroupCommand.lua', manager, {})

                command.onEventStarted(player, nil, 'commandContent', 7, 1)

                assert(#managerCalls == 1, 'decline should make one world request')
                assert(managerCalls[1][1] == 'requestWorldGroupInviteResult',
                    'decline should dispatch requestWorldGroupInviteResult')
                assert(managerCalls[1][4] == 1,
                    'decline should pass result 1')
                assertOnlyEndEvent(playerCalls, 'decline')
            end)

            it('ignores an unsupported result but still ends the event', function()
                local manager, managerCalls = makeWorldManager()
                local player, playerCalls = makePartyPlayer()
                local command = loadPartyCommand(
                    'scripts/commands/client/ConfirmGroupCommand.lua', manager, {})

                command.onEventStarted(player, nil, 'commandContent', 7, 0)

                assert(#managerCalls == 0,
                    'unsupported confirm result should not dispatch a request')
                assertOnlyEndEvent(playerCalls, 'unsupported confirm result')
            end)
        end)

        describe('PartyInviteCommand', function()
            it('prefers a supplied name over actor id and ends the event', function()
                local manager, managerCalls = makeWorldManager()
                local player, playerCalls = makePartyPlayer()
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyInviteCommand.lua', manager, {})

                command.onEventStarted(player, nil, 'commandContent', 'Alpha',
                    nil, nil, nil, 0x201)

                assert(#managerCalls == 1, 'invite should make one world request')
                assert(managerCalls[1][1] == 'requestWorldPartyInvite',
                    'invite should dispatch requestWorldPartyInvite')
                assert(managerCalls[1][2] == player,
                    'invite should pass the requesting player')
                assert(managerCalls[1][3] == 'Alpha',
                    'invite should preserve the supplied name target')
                assertOnlyEndEvent(playerCalls, 'name invite')
            end)

            it('uses a numeric actor id when no name is supplied', function()
                local manager, managerCalls = makeWorldManager()
                local player, playerCalls = makePartyPlayer()
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyInviteCommand.lua', manager, {})

                command.onEventStarted(player, nil, 'commandContent', nil,
                    nil, nil, nil, 0x202)

                assert(#managerCalls == 1, 'actor-id invite should make one request')
                assert(managerCalls[1][3] == 0x202,
                    'invite should preserve the numeric actor id target')
                assertOnlyEndEvent(playerCalls, 'actor-id invite')
            end)

            it('ignores a numeric or empty name slot and invites the actor id', function()
                for _, nameSlot in ipairs({ 0, '' }) do
                    local manager, managerCalls = makeWorldManager()
                    local player, playerCalls = makePartyPlayer()
                    local command = loadPartyCommand(
                        'scripts/commands/client/PartyInviteCommand.lua', manager, {})

                    command.onEventStarted(player, nil, 'commandContent', nameSlot,
                        nil, nil, nil, { actorId = 0x203 })

                    assert(#managerCalls == 1,
                        'context-menu invite should make one world request')
                    assert(managerCalls[1][3] == 0x203,
                        'context-menu invite should target the actor id, got '
                        .. tostring(managerCalls[1][3]))
                    assertOnlyEndEvent(playerCalls, 'context-menu invite')
                end
            end)

            it('keeps invite available without a leader-only gate', function()
                local manager, managerCalls = makeWorldManager()
                local player, playerCalls = makePartyPlayer(false)
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyInviteCommand.lua', manager, {})

                command.onEventStarted(player, nil, 'commandContent', 'Delta',
                    nil, nil, nil, nil)

                assert(#managerCalls == 1,
                    'invite should dispatch even when the requester is not leader')
                assert(managerCalls[1][3] == 'Delta',
                    'ungated invite should preserve its name target')
                assertOnlyEndEvent(playerCalls, 'ungated invite')
            end)

            it('does not dispatch without a name or actor id', function()
                local manager, managerCalls = makeWorldManager()
                local player, playerCalls = makePartyPlayer()
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyInviteCommand.lua', manager, {})

                command.onEventStarted(player, nil, 'commandContent', nil,
                    nil, nil, nil, nil)

                assert(#managerCalls == 0,
                    'invite without a target should not dispatch a request')
                assertOnlyEndEvent(playerCalls, 'targetless invite')
            end)
        end)

        describe('PartyKickCommand', function()
            it('dispatches a leader name target and ends the event', function()
                local manager, managerCalls = makeWorldManager()
                local worldMaster = {}
                local player, playerCalls = makePartyPlayer(true)
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyKickCommand.lua', manager, worldMaster)

                command.onEventStarted(player, nil, 'commandContent', 'Bravo',
                    nil, nil, nil, 0x301)

                assert(#managerCalls == 1, 'leader kick should make one world request')
                assert(managerCalls[1][1] == 'requestWorldPartyKick',
                    'leader kick should dispatch requestWorldPartyKick')
                assert(managerCalls[1][2] == player,
                    'kick should pass the requesting player')
                assert(managerCalls[1][3] == 'Bravo',
                    'kick should preserve the supplied name target')
                assertOnlyEndEvent(playerCalls, 'leader name kick')
            end)

            it('dispatches a leader numeric actor-id target', function()
                local manager, managerCalls = makeWorldManager()
                local player, playerCalls = makePartyPlayer()
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyKickCommand.lua', manager, {})

                command.onEventStarted(player, nil, 'commandContent', nil,
                    nil, nil, nil, 0x302)

                assert(#managerCalls == 1, 'actor-id kick should make one request')
                assert(managerCalls[1][3] == 0x302,
                    'kick should preserve the numeric actor id target')
                assertOnlyEndEvent(playerCalls, 'leader actor-id kick')
            end)

            it('denies a non-leader without dispatching and ends the event', function()
                local manager, managerCalls = makeWorldManager()
                local worldMaster = {}
                local player, playerCalls = makePartyPlayer(false)
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyKickCommand.lua', manager, worldMaster)

                command.onEventStarted(player, nil, 'commandContent', 'Bravo',
                    nil, nil, nil, 0x301)

                assert(#managerCalls == 0,
                    'non-leader kick should not dispatch a world request')
                assert(playerCalls[1][1] == 'sendGameMessage',
                    'non-leader kick should send the leader-only message')
                assert(playerCalls[1][2] == player,
                    'leader-only kick message should target the requester')
                assert(playerCalls[1][3] == worldMaster,
                    'leader-only kick message should use the world master')
                assert(playerCalls[1][4] == bahamut.gameMessage.LEADER_ONLY,
                    'non-leader kick should use LEADER_ONLY')
                assert(playerCalls[1][5] == bahamut.messageType.SYSTEM,
                    'leader-only kick message should use SYSTEM')
                assert(playerCalls[2][1] == 'endEvent',
                    'non-leader kick should end the event after denial')
                assert(#playerCalls == 2,
                    'non-leader kick should make only a message and endEvent')
            end)

            it('does not dispatch a leader kick without a target', function()
                local manager, managerCalls = makeWorldManager()
                local player, playerCalls = makePartyPlayer()
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyKickCommand.lua', manager, {})

                command.onEventStarted(player, nil, 'commandContent', nil,
                    nil, nil, nil, nil)

                assert(#managerCalls == 0,
                    'targetless leader kick should not dispatch a request')
                assertOnlyEndEvent(playerCalls, 'targetless leader kick')
            end)
        end)

        describe('PartyLeaderCommand', function()
            it('dispatches a leader name target and ends the event', function()
                local manager, managerCalls = makeWorldManager()
                local player, playerCalls = makePartyPlayer()
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyLeaderCommand.lua', manager, {})

                command.onEventStarted(player, nil, 'commandContent', 'Charlie',
                    nil, nil, nil, 0x401)

                assert(#managerCalls == 1, 'leader promote should make one request')
                assert(managerCalls[1][1] == 'requestWorldPartyPromote',
                    'leader promote should dispatch requestWorldPartyPromote')
                assert(managerCalls[1][2] == player,
                    'promote should pass the requesting player')
                assert(managerCalls[1][3] == 'Charlie',
                    'promote should preserve the supplied name target')
                assertOnlyEndEvent(playerCalls, 'leader name promote')
            end)

            it('dispatches a leader numeric actor-id target', function()
                local manager, managerCalls = makeWorldManager()
                local player, playerCalls = makePartyPlayer()
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyLeaderCommand.lua', manager, {})

                command.onEventStarted(player, nil, 'commandContent', nil,
                    nil, nil, nil, 0x402)

                assert(#managerCalls == 1, 'actor-id promote should make one request')
                assert(managerCalls[1][3] == 0x402,
                    'promote should preserve the numeric actor id target')
                assertOnlyEndEvent(playerCalls, 'leader actor-id promote')
            end)

            it('denies a non-leader without dispatching and ends the event', function()
                local manager, managerCalls = makeWorldManager()
                local worldMaster = {}
                local player, playerCalls = makePartyPlayer(false)
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyLeaderCommand.lua', manager, worldMaster)

                command.onEventStarted(player, nil, 'commandContent', 'Charlie',
                    nil, nil, nil, 0x401)

                assert(#managerCalls == 0,
                    'non-leader promote should not dispatch a world request')
                assert(playerCalls[1][1] == 'sendGameMessage',
                    'non-leader promote should send the leader-only message')
                assert(playerCalls[1][2] == player,
                    'leader-only promote message should target the requester')
                assert(playerCalls[1][3] == worldMaster,
                    'leader-only promote message should use the world master')
                assert(playerCalls[1][4] == bahamut.gameMessage.LEADER_ONLY,
                    'non-leader promote should use LEADER_ONLY')
                assert(playerCalls[1][5] == bahamut.messageType.SYSTEM,
                    'leader-only promote message should use SYSTEM')
                assert(playerCalls[2][1] == 'endEvent',
                    'non-leader promote should end the event after denial')
                assert(#playerCalls == 2,
                    'non-leader promote should make only a message and endEvent')
            end)

            it('does not dispatch a leader promotion without a target', function()
                local manager, managerCalls = makeWorldManager()
                local player, playerCalls = makePartyPlayer()
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyLeaderCommand.lua', manager, {})

                command.onEventStarted(player, nil, 'commandContent', nil,
                    nil, nil, nil, nil)

                assert(#managerCalls == 0,
                    'targetless leader promotion should not dispatch a request')
                assertOnlyEndEvent(playerCalls, 'targetless leader promotion')
            end)
        end)

        describe('PartyResignCommand', function()
            it('dispatches the leave request with the player then ends the event', function()
                local manager, managerCalls = makeWorldManager()
                local player, playerCalls = makePartyPlayer()
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyResignCommand.lua', manager, {})

                command.onEventStarted(player, nil, 'commandContent')

                assert(#managerCalls == 1, 'resign should make one world request')
                assert(managerCalls[1][1] == 'requestWorldPartyLeave',
                    'resign should dispatch requestWorldPartyLeave')
                assert(managerCalls[1][2] == player,
                    'resign should pass the requesting player')
                assertOnlyEndEvent(playerCalls, 'resign')
            end)
        end)

        describe('PartyBreakupCommand', function()
            it('dispatches the leader disband request then ends the event', function()
                local manager, managerCalls = makeWorldManager()
                local player, playerCalls = makePartyPlayer()
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyBreakupCommand.lua', manager, {})

                command.onEventStarted(player, nil, 'commandContent')

                assert(#managerCalls == 1, 'leader breakup should make one request')
                assert(managerCalls[1][1] == 'requestWorldPartyDisband',
                    'leader breakup should dispatch requestWorldPartyDisband')
                assert(managerCalls[1][2] == player,
                    'breakup should pass the requesting player')
                assertOnlyEndEvent(playerCalls, 'leader breakup')
            end)

            it('denies a non-leader without dispatching and ends the event', function()
                local manager, managerCalls = makeWorldManager()
                local worldMaster = {}
                local player, playerCalls = makePartyPlayer(false)
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyBreakupCommand.lua', manager, worldMaster)

                command.onEventStarted(player, nil, 'commandContent')

                assert(#managerCalls == 0,
                    'non-leader breakup should not dispatch a world request')
                assert(playerCalls[1][1] == 'sendGameMessage',
                    'non-leader breakup should send the leader-only message')
                assert(playerCalls[1][2] == player,
                    'leader-only breakup message should target the requester')
                assert(playerCalls[1][3] == worldMaster,
                    'leader-only breakup message should use the world master')
                assert(playerCalls[1][4] == bahamut.gameMessage.LEADER_ONLY,
                    'non-leader breakup should use LEADER_ONLY')
                assert(playerCalls[1][5] == bahamut.messageType.SYSTEM,
                    'leader-only breakup message should use SYSTEM')
                assert(playerCalls[2][1] == 'endEvent',
                    'non-leader breakup should end the event after denial')
                assert(#playerCalls == 2,
                    'non-leader breakup should make only a message and endEvent')
            end)
        end)

        describe('PartyTargetCommand', function()
            it('sets an ally mark and sends its message only to the requester', function()
                local manager, managerCalls = makeWorldManager()
                local worldMaster = {}
                local player, playerCalls = makePartyPlayer()
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyTargetCommand.lua', manager, worldMaster)

                command.onEventStarted(player, nil, 'commandContent', 1, '1',
                    nil, nil, 0x501)

                assert(#managerCalls == 0,
                    'party target should not dispatch a world-manager request')
                assert(playerCalls[1][1] == 'setPartySign' and playerCalls[1][2] == 1
                    and playerCalls[1][3] == nil,
                    'ally mark 1 should set the self sign and ignore the target')
                assert(playerCalls[2][1] == 'sendGameMessage',
                    'ally mark should send a game message')
                assert(playerCalls[2][2] == player,
                    'ally mark message should target only the requester')
                assert(playerCalls[2][3] == worldMaster,
                    'ally mark message should use the world master')
                assert(playerCalls[2][4] == bahamut.gameMessage.ALLY_SIGN_SET,
                    'ally mark should use ALLY_SIGN_SET')
                assert(playerCalls[2][5] == bahamut.messageType.SYSTEM,
                    'ally mark should use SYSTEM')
                assert(playerCalls[2][6] == player,
                    'ally mark message sender should be the requester')
                assert(playerCalls[2][7] == 304,
                    'ally mark 1 should use icon 304')
                assert(playerCalls[3][1] == 'endEvent',
                    'party target should end the event after messaging')
                assert(#playerCalls == 3,
                    'valid ally mark should set the sign, message, and end the event')
            end)

            it('sends target-mark messages only to the requester', function()
                local manager, managerCalls = makeWorldManager()
                local worldMaster = {}
                local player, playerCalls = makePartyPlayer()
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyTargetCommand.lua', manager, worldMaster)

                command.onEventStarted(player, nil, 'commandContent', 100, 2,
                    0, nil, { actorId = 0x502 })

                assert(#managerCalls == 0,
                    'target mark should not dispatch a world-manager request')
                assert(playerCalls[1][1] == 'setPartySign' and playerCalls[1][2] == 100
                    and playerCalls[1][3] == 0x502,
                    'target mark 100 should mark the target actor')
                assert(playerCalls[2][1] == 'sendGameMessage',
                    'target mark should send a game message')
                assert(playerCalls[2][2] == player,
                    'target mark message should target only the requester')
                assert(playerCalls[2][4] == bahamut.gameMessage.TARGET_MARKED,
                    'target mark should use TARGET_MARKED')
                assert(playerCalls[2][5] == bahamut.messageType.SYSTEM,
                    'target mark should use SYSTEM')
                assert(playerCalls[2][6] == player,
                    'target mark message sender should be the requester')
                assert(playerCalls[2][7] == 296,
                    'target mark 100 should use icon 296')
                assert(playerCalls[3][1] == 'endEvent',
                    'target mark completion should end the event')
                assert(#playerCalls == 3,
                    'valid target mark should set the mark, message, and end the event')
            end)

            it('removes a mark with the requester-only message path', function()
                local manager, managerCalls = makeWorldManager()
                local worldMaster = {}
                local player, playerCalls = makePartyPlayer()
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyTargetCommand.lua', manager, worldMaster)

                command.onEventStarted(player, nil, 'commandContent', 0, 1)

                assert(#managerCalls == 0,
                    'mark removal should not dispatch a world-manager request')
                assert(playerCalls[1][1] == 'setPartySign' and playerCalls[1][2] == 0,
                    'mark removal should clear the self sign')
                assert(playerCalls[2][1] == 'sendGameMessage',
                    'mark removal should send a game message')
                assert(playerCalls[2][2] == player,
                    'mark removal message should target only the requester')
                assert(playerCalls[2][4] == bahamut.gameMessage.MARK_REMOVED,
                    'mark removal should use MARK_REMOVED')
                assert(playerCalls[2][7] == 0,
                    'mark removal should send icon 0')
                assert(playerCalls[3][1] == 'endEvent',
                    'mark removal completion should end the event')
                assert(#playerCalls == 3,
                    'mark removal should clear, message, and end the event')
            end)

            it('rejects an unknown marker or missing category and ends the event', function()
                local manager, managerCalls = makeWorldManager()
                local player, playerCalls = makePartyPlayer()
                local command = loadPartyCommand(
                    'scripts/commands/client/PartyTargetCommand.lua', manager, {})

                command.onEventStarted(player, nil, 'commandContent', 4, 1)
                assert(#managerCalls == 0,
                    'unknown marker should not dispatch a world-manager request')
                assertOnlyEndEvent(playerCalls, 'unknown marker')

                local secondPlayer, secondPlayerCalls = makePartyPlayer()
                command.onEventStarted(secondPlayer, nil, 'commandContent', 1, nil)
                assert(#managerCalls == 0,
                    'missing category should not dispatch a world-manager request')
                assertOnlyEndEvent(secondPlayerCalls, 'missing category')
            end)

            it('writes nothing for a mark without a target or an id of the other mode', function()
                local manager = makeWorldManager()
                for _, operands in ipairs({ { 100, 2 }, { 100, 1 }, { 1, 2 } }) do
                    local player, playerCalls = makePartyPlayer()
                    local command = loadPartyCommand(
                        'scripts/commands/client/PartyTargetCommand.lua', manager, {})

                    command.onEventStarted(player, nil, 'commandContent', operands[1], operands[2])

                    assertOnlyEndEvent(playerCalls, 'unusable mark')
                end
            end)
        end)

        describe('NetStatUserSwitchCommand', function()
            it('sets or clears away only for the away flag', function()
                for _, case in ipairs({ { 1, 1, true }, { 1, 0, false }, { 2, 1 }, { 1 } }) do
                    local calls = {}
                    local player =
                    {
                        setAway = function(_self, away) table.insert(calls, { 'setAway', away }) end,
                        endEvent = function() table.insert(calls, { 'endEvent' }) end,
                    }
                    local command = loadCommand('scripts/commands/client/NetStatUserSwitchCommand.lua')

                    command.onEventStarted(player, nil, 'commandContent', case[1], case[2])

                    if case[3] == nil then
                        assertOnlyEndEvent(calls, 'ignored away operands')
                    else
                        assert(#calls == 2 and calls[1][1] == 'setAway' and calls[1][2] == case[3],
                            'away operand should drive the away state')
                        assert(calls[2][1] == 'endEvent', 'away should end the event')
                    end
                end
            end)
        end)
    end)

    describe('aetheryte teleport command', function()
        local function makePlayer(attuned, homepoint, anima, homepointInn)
            local calls = {}
            local player =
            {
                hasAetheryteNodeUnlocked = function(_self, aetheryteId)
                    return attuned[aetheryteId] == true
                end,
                getHomePoint = function()
                    return homepoint
                end,
                getHomePointInn = function()
                    return homepointInn or 0
                end,
                getHP = function()
                    return 1
                end,
                getAnima = function()
                    return anima or 100
                end,
                playAnimation = function(_self, animationId)
                    table.insert(calls, { 'playAnimation', animationId })
                end,
                sendGameMessage = function(_self, ...)
                    table.insert(calls, { 'sendGameMessage', ... })
                end,
                sendMessage = function(_self, ...)
                    table.insert(calls, { 'sendMessage', ... })
                end,
                endEvent = function()
                    table.insert(calls, { 'endEvent' })
                end,
            }
            return player, calls
        end

        local function makeWorldManager()
            local warpCalls = {}
            local manager =
            {
                warpToAetheryte = function(_self, actor, aetheryteId, request)
                    table.insert(warpCalls, { actor, aetheryteId, request })
                end,
            }
            return manager, warpCalls
        end

        local function runReturn(attuned, homepoint, homepointInn, selectedInn)
            local player, playerCalls = makePlayer(attuned, homepoint, nil, homepointInn)
            local manager, warpCalls = makeWorldManager()
            local command, env = loadCommand('scripts/commands/client/TeleportCommand.lua')
            env.bahamut.messageType = { SYSTEM = 2 }
            env.bahamut.gameMessage = { RETURNING = 1 }
            env.getWorldMaster = function()
                return 'worldMaster'
            end
            env.getWorldManager = function()
                return manager
            end
            env.callClientFunction = function(_player, _mode, _actor, functionName)
                assert(functionName == 'eventConfirm',
                    'return teleport should ask the client to confirm')
                return 1, selectedInn
            end

            command.onEventStarted(player, 'teleportCommand', 'commandContent', 1)
            return playerCalls, warpCalls, env
        end

        it('executes a return through the server aetheryte operation when attuned', function()
            local aetheryteId = 1280001
            local playerCalls, warpCalls = runReturn(
                { [aetheryteId] = true },
                aetheryteId)

            assert(#warpCalls == 1,
                'an attuned return should dispatch exactly one aetheryte warp')
            assert(warpCalls[1][2] == aetheryteId,
                'the return should pass the attuned homepoint id')
            assert(warpCalls[1][3] == false,
                'normal Return should mark the request as a non-inn Return')
            assert(playerCalls[#playerCalls][1] == 'endEvent',
                'a return should close the command event')
        end)

        it('keeps normal Return on the aetheryte homepoint when an inn is stored', function()
            local aetheryteId = 1280001
            local _, warpCalls = runReturn(
                { [aetheryteId] = true },
                aetheryteId,
                2,
                false)

            assert(#warpCalls == 1 and warpCalls[1][2] == aetheryteId,
                'normal Return should use the aetheryte homepoint even with an inn stored')
            assert(warpCalls[1][3] == false,
                'normal Return should not select the inn homepoint')
        end)

        it('marks selected Inn Return separately from normal Return', function()
            local aetheryteId = 1280001
            local _, warpCalls = runReturn(
                {},
                aetheryteId,
                2,
                true)

            assert(#warpCalls == 1 and warpCalls[1][2] == aetheryteId,
                'Inn Return should preserve the command homepoint argument')
            assert(warpCalls[1][3] == true,
                'Inn Return should select the stored inn homepoint')
        end)

        it('returns to a stored home point without consulting the attunement record', function()
            local playerCalls, warpCalls = runReturn({}, 1280001)

            assert(#warpCalls == 1 and warpCalls[1][2] == 1280001,
                'a stored home point should dispatch its aetheryte warp on its own')
            assert(playerCalls[#playerCalls][1] == 'endEvent',
                'a return should close the command event')
        end)

        it('dispatches a direct teleport with the projected zero cost', function()
            local destination = 1280002
            local player, playerCalls = makePlayer({ [destination] = true }, destination, 7)
            player.aetheryteTravelCosts = { [destination] = 0 }
            local manager, warpCalls = makeWorldManager()
            local command, env = loadCommand('scripts/commands/client/TeleportCommand.lua')
            env.bahamut.messageType = { SYSTEM = 2 }
            env.bahamut.gameMessage = { TELEPORT_CONFIRM = 1, TELEPORTING = 2 }
            env.getWorldMaster = function() return 'worldMaster' end
            env.getWorldManager = function() return manager end
            local responses = { 1, 2, 1 }
            env.callClientFunction = function()
                return table.remove(responses, 1)
            end

            command.onEventStarted(player, 'teleportCommand', 'commandContent', 0)

            assert(#warpCalls == 1 and warpCalls[1][2] == destination,
                'direct teleport should dispatch the selected attuned destination')
            local confirmMessage = playerCalls[2]
            assert(confirmMessage[1] == 'sendGameMessage',
                'direct teleport should send its confirmation message')
            -- The client renders the pair as "Anima cost: <cost> of <anima>".
            assert(confirmMessage[7] == 0,
                'direct teleport confirmation should carry the projected zero anima cost first')
            assert(confirmMessage[8] == 7,
                'direct teleport confirmation should carry the current anima second')
        end)

        it('refuses an unattuned direct teleport destination and offers the list again', function()
            -- Only Camp Bearded Rock is attuned; the run picks the Limsa node.
            local otherAttunedDestination = 1280002
            local player, playerCalls = makePlayer({ [otherAttunedDestination] = true }, otherAttunedDestination, 7)
            local manager, warpCalls = makeWorldManager()
            local command, env = loadCommand('scripts/commands/client/TeleportCommand.lua')
            env.bahamut.messageType = { SYSTEM = 2 }
            env.bahamut.gameMessage = { TELEPORT_CONFIRM = 1, TELEPORTING = 2 }
            env.getWorldMaster = function() return 'worldMaster' end
            env.getWorldManager = function() return manager end
            -- Region 1, then the unattuned city aetheryte, then the client
            -- closes the re-offered list and the region menu.
            local responses = { 1, 1 }
            local clientCalls = {}
            env.callClientFunction = function(_player, _delegate, _actor, functionName)
                table.insert(clientCalls, functionName)
                return table.remove(responses, 1)
            end

            command.onEventStarted(player, 'teleportCommand', 'commandContent', 0)

            assert(#warpCalls == 0,
                'an unattuned destination should never dispatch a teleport')
            local refusal = nil
            for _, call in ipairs(playerCalls) do
                if call[1] == 'sendMessage' then
                    refusal = call
                elseif call[1] == 'sendGameMessage' then
                    error('an unattuned destination should not reach the confirmation message')
                end
            end

            assert(refusal ~= nil and refusal[4] == 'You are not attuned to that aetheryte.',
                'an unattuned destination should be refused with the attunement message')
            assert(clientCalls[3] == 'eventAetheryte',
                'the refusal should offer the aetheryte list again')
            assert(playerCalls[#playerCalls][1] == 'endEvent',
                'closing both menus should end the command event')
        end)

        it('rejects invalid direct teleport region and destination choices', function()
            local function runWithResponses(responses)
                local player = makePlayer({}, 1280001, 100)
                local manager, warpCalls = makeWorldManager()
                local command, env = loadCommand('scripts/commands/client/TeleportCommand.lua')
                env.getWorldMaster = function() return 'worldMaster' end
                env.getWorldManager = function() return manager end
                env.callClientFunction = function()
                    return table.remove(responses, 1)
                end
                command.onEventStarted(player, 'teleportCommand', 'commandContent', 0)
                return warpCalls
            end

            assert(#runWithResponses({ 99 }) == 0,
                'unknown region should never dispatch a teleport')
            assert(#runWithResponses({ 1, 99 }) == 0,
                'unknown aetheryte choice should never dispatch a teleport')
            assert(#runWithResponses({ '1' }) == 0,
                'non-numeric region should never index the destination table')
        end)

        it('shows the current anima and the projected destination costs', function()
            local attuned = {}
            for id = 1280061, 1280066 do
                attuned[id] = true
            end

            local player = makePlayer(attuned, 1280031, 89)
            player.aetheryteTravelCosts =
            {
                [1280061] = 3,
                [1280062] = 6,
                [1280063] = 6,
                [1280064] = 6,
                [1280065] = 6,
                [1280066] = 6,
            }
            local manager, warpCalls = makeWorldManager()
            local command, env = loadCommand('scripts/commands/client/TeleportCommand.lua')
            env.getWorldMaster = function() return 'worldMaster' end
            env.getWorldManager = function() return manager end
            -- Region 3, then the client closes the destination list and the region menu.
            local responses = { 3 }
            local clientCalls = {}
            env.callClientFunction = function(_player, _delegate, _actor, functionName, ...)
                table.insert(clientCalls, { functionName, ... })
                return table.remove(responses, 1)
            end

            command.onEventStarted(player, 'teleportCommand', 'commandContent', 0)

            assert(clientCalls[1][1] == 'eventRegion' and clientCalls[1][2] == 89,
                'the region menu should show the player anima')
            local list = clientCalls[2]
            assert(list[1] == 'eventAetheryte' and list[2] == 3,
                'the destination list should open for the chosen region')
            assert(list[3] == 3 and list[4] == 6 and list[8] == 6,
                'the destination list should carry the projected per-destination costs')
            assert(#warpCalls == 0, 'closing the menus should not teleport')
        end)

        local function destinationList(attuned, travelCosts, region)
            local player = makePlayer(attuned, 1280001, 40)
            player.aetheryteTravelCosts = travelCosts
            local manager = makeWorldManager()
            local command, env = loadCommand('scripts/commands/client/TeleportCommand.lua')
            env.getWorldMaster = function() return 'worldMaster' end
            env.getWorldManager = function() return manager end
            local responses = { region }
            local clientCalls = {}
            env.callClientFunction = function(_player, _delegate, _actor, functionName, ...)
                table.insert(clientCalls, { functionName, ... })
                return table.remove(responses, 1)
            end

            command.onEventStarted(player, 'teleportCommand', 'commandContent', 0)
            assert(clientCalls[2][1] == 'eventAetheryte', 'the region should open its destination list')
            return clientCalls[2]
        end

        it('never sends a zero cost for an attuned destination', function()
            local attuned = {}
            for id = 1280001, 1280006 do
                attuned[id] = true
            end

            local list = destinationList(attuned, { [1280001] = 0, [1280002] = 7 }, 1)
            for slot = 3, 8 do
                assert(type(list[slot]) == 'number' and list[slot] > 0,
                    'destination slot ' .. (slot - 2) .. ' should carry a nonzero cost')
            end

            assert(list[3] == 2 and list[4] == 7,
                'a zero host cost falls back to the slot cost while a priced one passes through')
        end)

        it('hides unattuned and unused destination slots with a zero cost', function()
            -- Region 1: only Camp Bearded Rock (slot 2) is attuned.
            local list = destinationList({ [1280002] = true }, { [1280001] = 5, [1280002] = 7 }, 1)
            assert(list[3] == 0 and list[4] == 7,
                'an unattuned destination is hidden even when the host prices it')
            for slot = 5, 8 do
                assert(list[slot] == 0, 'unattuned slot ' .. (slot - 2) .. ' should be hidden')
            end

            -- Region 5 has two destinations; slots 3-6 have none.
            list = destinationList({ [1280121] = true, [1280122] = true }, nil, 5)
            assert(list[3] == 2 and list[4] == 2,
                'both attuned Mor Dhona camps keep their slot costs')
            for slot = 5, 8 do
                assert(list[slot] == 0, 'unused slot ' .. (slot - 2) .. ' should be hidden')
            end
        end)

        it('dispatches both parent-to-child and child-to-parent gate travel', function()
            local parentId = 1280002
            local childId = 1280007
            local manager, warpCalls = makeWorldManager()
            local parent, parentEnv = loadCommand(
                'scripts/actor_templates/object/aetheryte/AetheryteParent.lua')
            parentEnv.bahamut.aetheryte.parentLinks =
            {
                [parentId] = { childId },
            }
            parentEnv.getWorldManager = function() return manager end
            parentEnv.callClientFunction = function(_player, functionName)
                assert(functionName == 'eventAetheryteParentSelect')
                return 1
            end
            local parentPlayer = makePlayer({ [childId] = true }, parentId, 5)
            local parentActor = { getActorClassId = function() return parentId end }
            parent.doNormalMenu(parentPlayer, parentActor)

            local child, childEnv = loadCommand(
                'scripts/actor_templates/object/aetheryte/AetheryteChild.lua')
            childEnv.bahamut.aetheryte.childLinks = { [childId] = parentId }
            childEnv.getWorldManager = function() return manager end
            local childMenuArgs
            childEnv.callClientFunction = function(_player, functionName, ...)
                assert(functionName == 'eventAetheryteChildSelect')
                childMenuArgs = { ... }
                return 2
            end
            local childPlayer = makePlayer({ [parentId] = true }, childId, 5)
            childPlayer.aetheryteGateCosts = { [childId] = 0 }
            local childActor = { getActorClassId = function() return childId end }
            child.doNormalMenu(childPlayer, childActor)

            assert(#warpCalls == 2,
                'both gate directions should dispatch exactly one warp')
            assert(warpCalls[1][2] == childId and warpCalls[1][3] == parentId,
                'parent menu should pass the parent source to its child')
            assert(warpCalls[2][2] == parentId and warpCalls[2][3] == childId,
                'child menu should pass the child source to its parent')
            assert(childMenuArgs[4] == 0,
                'child gate menu should display the projected zero anima cost')
        end)

        it('packs guildleve plate and border ids into the boosted start animation', function()
            local function runLeveStart(path, uiDifficulty)
                local entity, env = loadCommand(path)
                env.bit = bit
                env.bahamut.guildleve =
                {
                    selectAtCamp = env.bahamut.guildleve.selectAtCamp,
                    getById = function(guildleveId)
                        assert(guildleveId == 12487)
                        return { directorClassPath = '/Director/Guildleve/PrivateGLBattleOrbNormal', contentScript = 'content/Battlecraft' }
                    end,
                }
                env.getGuildleveData = function()
                    return { plateId = 20021, borderId = 20002, favorCount = 10 }
                end
                env.getWorldMaster = function() return 'worldMaster' end
                env.callClientFunction = function(_player, functionName, ...)
                    if functionName == 'eventGLSelect' then return 0, 12487 end

                    if functionName == 'eventGLSelectDetail' then return true, true end

                    if functionName == 'eventGLDifficulty' then return uiDifficulty end

                    if functionName == 'eventGLStart' then
                        assert(select(2, ...) == uiDifficulty, 'start confirmation should keep the UI difficulty')
                        return uiDifficulty
                    end
                end

                local director = { startDirector = function() end }
                local createArgs
                local zone =
                {
                    createGuildleveDirector = function(_, ...)
                        createArgs = { ... }
                        return director
                    end,
                }
                local playedAnimation
                local player =
                {
                    sendGameMessage = function() end,
                    playAnimation = function(_self, value) playedAnimation = value end,
                    getZone = function() return zone end,
                    addDirector = function() end,
                }

                entity.doLevequestInit(player, {})
                assert(playedAnimation == 0x0B008082,
                    path .. ' should play the boosted animation for plate 20021 and border 20002')
                assert(createArgs ~= nil
                    and createArgs[1] == 12487
                    and createArgs[2] == uiDifficulty - 1
                    and createArgs[3] == player
                    and createArgs[4] == 'Guildleve/PrivateGLBattleOrbNormal',
                    path .. ' should create the authored Guildleve Director')
            end

            for uiDifficulty = 1, 5 do
                runLeveStart('scripts/actor_templates/object/aetheryte/AetheryteParent.lua', uiDifficulty)
                runLeveStart('scripts/actor_templates/object/aetheryte/AetheryteChild.lua', uiDifficulty)
            end
        end)

        it('preserves camp backtracking and rejects false confirmation', function()
            for _, path in ipairs(
                {
                    'scripts/actor_templates/object/aetheryte/AetheryteParent.lua',
                    'scripts/actor_templates/object/aetheryte/AetheryteChild.lua',
                }) do
                local entity, env = loadCommand(path)
                env.bahamut.guildleve.getById = function()
                    return { directorClassPath = '/Director/Guildleve/PrivateGLBattleOrbNormal', contentScript = 'content/Battlecraft' }
                end
                env.getGuildleveData = function()
                    return { favorCount = 10, levequestGil = 611, rewardItem1 = 3020001, rewardQuantity1 = 5 }
                end
                env.getWorldMaster = function() return 'world' end
                local detail, difficulty, starts = 0, 0, 0
                env.callClientFunction = function(_, method, ...)
                    if method == 'eventGLSelect' then return 0, 12487 end

                    if method == 'eventGLSelectDetail' then
                        detail = detail + 1
                        local args = { ... }
                        assert(args[2] == 0xa and args[3] == 0xf4241 and args[4] == 611)
                        assert(args[5] == 3020001 and args[6] == 5 and args[7] == 0 and args[9] == false)
                        return true, true
                    end

                    if method == 'eventGLDifficulty' then
                        difficulty = difficulty + 1
                        if difficulty == 1 then return nil end

                        return 2
                    end

                    if method == 'eventGLStart' then
                        starts = starts + 1
                        local args = { ... }
                        -- No faction, so the block is empty.
                        assert(args[1] == 12487 and args[2] == 2 and args[3] == 0
                            and args[4] == 0 and args[5] == 0)
                        if starts == 1 then return nil end

                        return false
                    end
                end
                entity.doLevequestInit(
                    {
                        sendGameMessage = function() end,
                        getZone = function() error('cancelled entry must not create a Director') end,
                    }, {})
                assert(detail == 2 and difficulty == 3 and starts == 2)
                env.bahamut.guildleve.getById = function()
                    return { directorClassPath = '/Director/Guildleve/../PrivateGLBattleOrbNormal' }
                end
                local refused = 0
                entity.doLevequestInit({ sendMessage = function() refused = refused + 1 end }, {})
                assert(refused == 1, 'bad route should stop before detail or native creation')
            end
        end)

        it('keeps unregistered guildleve selections inert', function()
            local function runDataOnlySelection(path)
                local entity, env = loadCommand(path)
                local clientCalls = {}
                local errorMessages = 0

                env.bahamut.guildleve =
                {
                    selectAtCamp = env.bahamut.guildleve.selectAtCamp,
                    getById = function(guildleveId)
                        assert(guildleveId == 10802)
                        return nil
                    end,
                }
                env.bahamut.messageType = { SYSTEM = 0 }
                env.getGuildleveData = function(guildleveId)
                    assert(guildleveId == 10802)
                    return { guildleveId = guildleveId }
                end
                env.getWorldMaster = function() return 'worldMaster' end
                env.callClientFunction = function(_player, functionName)
                    table.insert(clientCalls, functionName)
                    if functionName == 'eventGLSelect' then return 0, 10802 end

                    error('data-only Guildleve reached ' .. functionName)
                end

                local function failOperation()
                    error('data-only Guildleve mutated player state')
                end
                local player =
                {
                    sendMessage = function()
                        errorMessages = errorMessages + 1
                    end,
                    sendGameMessage = failOperation,
                    playAnimation = failOperation,
                    getZone = failOperation,
                    addDirector = failOperation,
                }

                entity.doLevequestInit(player, {})
                assert(#clientCalls == 1 and clientCalls[1] == 'eventGLSelect',
                    path .. ' should stop before detail, difficulty, start, or reward calls')
                assert(errorMessages == 1,
                    path .. ' should report the unsupported starter Guildleve once')
            end

            runDataOnlySelection('scripts/actor_templates/object/aetheryte/AetheryteParent.lua')
            runDataOnlySelection('scripts/actor_templates/object/aetheryte/AetheryteChild.lua')
        end)
    end)

    describe('trade command boundary handlers', function()
        local function makeWorldManager()
            local calls = {}
            local manager =
            {
                requestWorldTradeOffer = function(_self, player, target)
                    table.insert(calls, { 'requestWorldTradeOffer', player, target })
                end,
                requestWorldTradeCancel = function(_self, player)
                    table.insert(calls, { 'requestWorldTradeCancel', player })
                end,
                requestWorldTradeAccept = function(_self, player)
                    table.insert(calls, { 'requestWorldTradeAccept', player })
                end,
            }
            return manager, calls
        end

        local function makeTradePlayer()
            local calls = {}
            local partner =
            {
                isTrading = function() return true end,
                isTradeAccepted = function() return false end,
            }
            local player =
            {
                acceptTrade = function(_self, accepted)
                    table.insert(calls, { 'acceptTrade', accepted })
                end,
                closeTradeTransaction = function()
                    table.insert(calls, { 'closeTradeTransaction' })
                end,
                endEvent = function()
                    table.insert(calls, { 'endEvent' })
                end,
                getTradeOfferings = function()
                    table.insert(calls, { 'getTradeOfferings' })
                    return {}
                end,
                getTradePartner = function()
                    return partner
                end,
                isTrading = function()
                    return true
                end,
                isTradeAccepted = function()
                    return false
                end,
            }
            return player, calls
        end

        local function loadTradeCommand(path, manager)
            local command, env = loadCommand(path)
            env.getWorldManager = function() return manager end
            return command, env
        end

        local function assertOnlyEndEvent(calls, context)
            assert(#calls == 1, context .. ' should make only one player call')
            assert(calls[1][1] == 'endEvent', context .. ' should end the event')
        end

        it('dispatches a name offer and closes the event', function()
            local manager, managerCalls = makeWorldManager()
            local player, playerCalls = makeTradePlayer()
            local command = loadTradeCommand(
                'scripts/commands/client/TradeOfferCommand.lua', manager)

            command.onEventStarted(player, nil, 'commandContent', 'Bahamut Guest')

            assert(#managerCalls == 1, 'name offer should make one world request')
            assert(managerCalls[1][1] == 'requestWorldTradeOffer',
                'name offer should dispatch requestWorldTradeOffer')
            assert(managerCalls[1][2] == player,
                'name offer should pass the requesting player')
            assert(managerCalls[1][3] == 'Bahamut Guest',
                'name offer should preserve the target name')
            assertOnlyEndEvent(playerCalls, 'name offer')
        end)

        it('dispatches a numeric actor-id offer', function()
            local manager, managerCalls = makeWorldManager()
            local player, playerCalls = makeTradePlayer()
            local command = loadTradeCommand(
                'scripts/commands/client/TradeOfferCommand.lua', manager)

            command.onEventStarted(player, nil, 'commandContent', nil,
                nil, nil, nil, 0x202)

            assert(#managerCalls == 1, 'actor-id offer should make one world request')
            assert(managerCalls[1][3] == 0x202,
                'actor-id offer should preserve the numeric target')
            assertOnlyEndEvent(playerCalls, 'actor-id offer')
        end)

        it('unwraps an actor reference ahead of a supplied trade name', function()
            for _, byName in ipairs({ false, true }) do
                local manager, managerCalls = makeWorldManager()
                local player, playerCalls = makeTradePlayer()
                local command = loadTradeCommand(
                    'scripts/commands/client/TradeOfferCommand.lua', manager)

                command.onEventStarted(player, nil, 'commandRequest', byName and 'Bahamut Guest' or 0,
                    nil, nil, nil, { actorId = 0x203 })

                assert(#managerCalls == 1 and managerCalls[1][1] == 'requestWorldTradeOffer' and
                    managerCalls[1][2] == player and managerCalls[1][3] == 0x203,
                    'trade offer should unwrap the actor target and preserve actor-id precedence')
                assertOnlyEndEvent(playerCalls, 'actor-reference offer')
            end
        end)

        it('ends without dispatching when an offer has no target', function()
            local manager, managerCalls = makeWorldManager()
            local player, playerCalls = makeTradePlayer()
            local command = loadTradeCommand(
                'scripts/commands/client/TradeOfferCommand.lua', manager)

            command.onEventStarted(player, nil, 'commandContent')

            assert(#managerCalls == 0,
                'targetless offer should not dispatch a world request')
            assertOnlyEndEvent(playerCalls, 'targetless offer')
        end)

        it('dispatches cancellation and closes the event', function()
            local manager, managerCalls = makeWorldManager()
            local player, playerCalls = makeTradePlayer()
            local command = loadTradeCommand(
                'scripts/commands/client/TradeOfferCancelCommand.lua', manager)

            command.onEventStarted(player, nil, 'commandContent', 7, 1)

            assert(#managerCalls == 1, 'cancel should make one world request')
            assert(managerCalls[1][1] == 'requestWorldTradeCancel',
                'cancel should dispatch requestWorldTradeCancel')
            assert(managerCalls[1][2] == player,
                'cancel should pass the requesting player')
            assertOnlyEndEvent(playerCalls, 'cancel')
        end)

        -- Records player, world manager and wait calls in one ordered log.
        local function loadOrderedConfirm()
            local log = {}
            local partner = {}
            local manager =
            {
                requestWorldTradeAccept = function(_self, player, retainedPartner)
                    table.insert(log, { 'requestWorldTradeAccept', player, retainedPartner })
                end,
                requestWorldTradeCancel = function(_self, player)
                    table.insert(log, { 'requestWorldTradeCancel', player })
                end,
            }
            local player =
            {
                getTradePartner = function() return partner end,
                acceptTrade = function(_self, accepted)
                    table.insert(log, { 'acceptTrade', accepted })
                end,
                endEvent = function()
                    table.insert(log, { 'endEvent' })
                end,
            }

            local command, env = loadTradeCommand(
                'scripts/commands/client/ConfirmTradeCommand.lua', manager)
            env.wait = function(seconds)
                table.insert(log, { 'wait', seconds })
            end
            return command, player, log, partner
        end

        it('opens the trade on accept in either argument order without fixing the offer', function()
            for _, reversed in ipairs({ false, true }) do
                local command, player, log, partner = loadOrderedConfirm()

                command.onEventStarted(player, nil, 'commandRequest',
                    reversed and 1 or 30001, reversed and 30001 or 1)

                assert(#log == 3, 'accept should end, wait, then request the accept')
                assert(log[1][1] == 'endEvent',
                    'accept should close the ask dialog before the widget opens')
                assert(log[2][1] == 'wait' and log[2][2] == 1,
                    'accept should wait one second for the dialog to close')
                assert(log[3][1] == 'requestWorldTradeAccept' and log[3][2] == player,
                    'accept should request the world accept for the invitee')
                assert(log[3][3] == partner,
                    'accept should retain the original partner across the wait')
            end
        end)

        it('tears down the relation on refuse in either argument order', function()
            for _, reversed in ipairs({ false, true }) do
                local command, player, log = loadOrderedConfirm()

                command.onEventStarted(player, nil, 'commandRequest',
                    reversed and 2 or 30001, reversed and 30001 or 2)

                assert(#log == 2, 'refuse should cancel and end only')
                assert(log[1][1] == 'requestWorldTradeCancel' and log[1][2] == player,
                    'refuse should cancel the pending relation')
                assert(log[2][1] == 'endEvent', 'refuse should end the event')
            end
        end)

        local function runTradeExecute(updateResult)
            local player, playerCalls = makeTradePlayer()
            local manager, managerCalls = makeWorldManager()
            local command, env = loadTradeCommand(
                'scripts/commands/client/TradeExecuteCommand.lua', manager)
            local clientCalls = {}
            env.getStaticActor = function(name)
                return name
            end
            env.callClientFunction = function(_player, _mode, actor, functionName)
                table.insert(clientCalls, { actor, functionName })
                if functionName == 'processUpdateTradeCommandTrayData' then
                    return unpack(updateResult)
                end
            end
            env.wait = function(seconds)
                table.insert(clientCalls, { 'wait', seconds })
            end

            command.onEventStarted(player, nil, 'commandContent')
            return playerCalls, clientCalls, managerCalls
        end

        it('closes the transaction when the trade widget fails', function()
            local playerCalls, clientCalls, managerCalls = runTradeExecute({ false })

            assert(clientCalls[1][2] == 'processTradeCommandOpenTray',
                'failed trade should open the client tray first')
            assert(clientCalls[2][2] == 'processUpdateTradeCommandTrayData',
                'failed trade should request tray data')
            assert(#managerCalls == 0, 'native terminal close owns the relation release')
            assert(playerCalls[2][1] == 'acceptTrade' and playerCalls[2][2] == false,
                'widget abort should clear acceptance before closing')
            assert(playerCalls[3][1] == 'closeTradeTransaction',
                'failed trade should close the transaction')
            assert(playerCalls[4][1] == 'endEvent',
                'failed trade should end the event')
        end)

        it('closes the transaction on the client cancel operation', function()
            local playerCalls, clientCalls, managerCalls = runTradeExecute({ true, 11 })

            assert(clientCalls[2][2] == 'processUpdateTradeCommandTrayData',
                'cancelled trade should request tray data')
            assert(#managerCalls == 0, 'native terminal close owns the relation release')
            assert(playerCalls[2][1] == 'acceptTrade' and playerCalls[2][2] == false,
                'explicit cancel should clear acceptance before closing')
            assert(playerCalls[3][1] == 'closeTradeTransaction',
                'cancelled trade should close the transaction')
            assert(playerCalls[4][1] == 'endEvent',
                'cancelled trade should end the event')
        end)

        -- Drives one poll per entry: update is the tray data the client returns,
        -- and the flags set both traders' state for that poll.
        local function runScriptedTradeExecute(polls)
            local log = {}
            local player, playerCalls = makeTradePlayer()
            local partner = player:getTradePartner()
            local current = {}
            local accepted = false
            local pollIndex = 0
            local manager =
            {
                requestWorldTradeCancel = function(_self, _player)
                    table.insert(log, { 'requestWorldTradeCancel' })
                end,
            }

            player.isTrading = function() return current.selfTrading ~= false end
            player.isTradeAccepted = function() return accepted end
            player.acceptTrade = function(_self, value)
                accepted = value
                table.insert(log, { 'acceptTrade', value })
            end
            player.closeTradeTransaction = function()
                table.insert(log, { 'closeTradeTransaction' })
            end
            player.endEvent = function()
                table.insert(log, { 'endEvent' })
            end
            partner.isTrading = function() return current.partnerTrading ~= false end
            partner.isTradeAccepted = function() return current.partnerAccepted == true end

            local command, env = loadTradeCommand(
                'scripts/commands/client/TradeExecuteCommand.lua', manager)
            env.getStaticActor = function(name)
                return name
            end
            env.callClientFunction = function(_player, _mode, _actor, functionName, argument)
                table.insert(log, { functionName, argument })
                if functionName == 'processUpdateTradeCommandTrayData' then
                    pollIndex = pollIndex + 1
                    current = polls[pollIndex] or { update = { false } }
                    return unpack(current.update)
                end
            end
            env.wait = function(seconds)
                table.insert(log, { 'wait', seconds })
            end

            command.onEventStarted(player, nil, 'commandContent')
            return log, playerCalls
        end

        local function namesOf(log)
            local names = {}
            for _, entry in ipairs(log) do
                table.insert(names, entry[1])
            end

            return table.concat(names, ',')
        end

        local function repliesOf(log)
            local replies = {}
            for _, entry in ipairs(log) do
                if entry[1] == 'processTradeCommandReply' then
                    table.insert(replies, entry[2])
                end
            end

            return table.concat(replies, ',')
        end

        it('replies only when the partner acceptance changes', function()
            local log = runScriptedTradeExecute(
                {
                    { update = { true, 0 }, partnerAccepted = false },
                    { update = { true, 0 }, partnerAccepted = true },
                    { update = { true, 0 }, partnerAccepted = true },
                    { update = { true, 0 }, partnerAccepted = false },
                })

            assert(repliesOf(log) == 'targetfix,reedit',
                'idle polls should send targetfix and reedit only on change, got ' .. repliesOf(log))
            local waits = 0
            for _, entry in ipairs(log) do
                if entry[1] == 'wait' then
                    waits = waits + 1
                    assert(entry[2] < 1, 'the poll wait should be sub-second')
                end
            end

            assert(waits == 4, 'each completed poll should wait once')
        end)

        it('closes the tray before cancelling on the client cancel operation', function()
            local log = runScriptedTradeExecute({ { update = { true, 11 } } })

            assert(namesOf(log) ==
                'processTradeCommandOpenTray,processUpdateTradeCommandTrayData,acceptTrade,processTradeCommandCloseTray,' ..
                'closeTradeTransaction,endEvent',
                'cancel should clear acceptance, close the tray and close, got ' .. namesOf(log))
        end)

        it('closes the tray when the partner leaves the trade', function()
            local log = runScriptedTradeExecute({ { update = { true, 0 }, partnerTrading = false } })

            assert(namesOf(log) ==
                'processTradeCommandOpenTray,processUpdateTradeCommandTrayData,processTradeCommandCloseTray,' ..
                'closeTradeTransaction,endEvent',
                'partner loss should close the tray before closing, got ' .. namesOf(log))
        end)

        it('completes after both traders fix their offers', function()
            local log = runScriptedTradeExecute(
                {
                    { update = { true, 12 }, partnerAccepted = false },
                    { update = { true, 0 },  partnerAccepted = true },
                })

            assert(namesOf(log) ==
                'processTradeCommandOpenTray,processUpdateTradeCommandTrayData,processTradeCommandReply,' ..
                'acceptTrade,wait,processUpdateTradeCommandTrayData,processTradeCommandCloseTray,' ..
                'closeTradeTransaction,endEvent',
                'mutual fix should close and complete, got ' .. namesOf(log))
            assert(repliesOf(log) == 'fix', 'the fix operation should echo fix only')
        end)
    end)
    describe('ItemCommand', function()
        -- The item reference leads and the fifth value names the item target.
        local function loadItemCommand()
            local command, env = loadCommand('scripts/commands/client/ItemCommand.lua')
            local registryChunk, registryErr = loadfile('scripts/globals/item.lua')
            assert(registryChunk,
                'failed to load scripts/globals/item.lua: ' .. tostring(registryErr))
            setfenv(registryChunk, env)
            registryChunk()
            return command, env
        end

        -- getCursorTarget is built only for the GM and battle command hooks, so
        -- options model an event hook: no cursor table, a numeric target field.
        local function makePlayer(itemId, options)
            options = options or {}
            local calls = {}
            local target = nil
            if not options.noCursorTarget then
                target = { actorId = 777 }
            end

            local player =
            {
                target = options.targetField,
                getItemPackage = function(_self, packageId)
                    calls[#calls + 1] = { 'getItemPackage', packageId }
                    return
                    {
                        getItemAtSlot = function(_package, slot)
                            calls[#calls + 1] = { 'getItemAtSlot', slot }
                            if itemId == nil then
                                return nil
                            end

                            return { itemId = itemId, quantity = 1, quality = 1 }
                        end,
                    }
                end,
                getCursorTarget = function() return target end,
                endEvent = function() calls[#calls + 1] = { 'endEvent' } end,
            }
            return player, calls, target
        end

        it('resolves the item at the request package and slot and runs its handler', function()
            local command, env = loadItemCommand()
            local player, calls, target = makePlayer(11000081)
            local seen = {}
            env.bahamut.itemUse.register(11000081, function(handlerPlayer, reference, handlerTarget)
                seen[#seen + 1] = { handlerPlayer, reference, handlerTarget }
            end)

            local reference = { itemPackage = 2, slot = 3 }
            command.onEventStarted(player, nil, 'commandContent', reference, 0, 0)

            assert(calls[1][1] == 'getItemPackage' and calls[1][2] == 2,
                'the item is read out of the request package, got ' .. tostring(calls[1][2]))
            assert(calls[2][1] == 'getItemAtSlot' and calls[2][2] == 3,
                'the item is read at the request slot, got ' .. tostring(calls[2][2]))
            assert(#seen == 1 and seen[1][1] == player and seen[1][2] == reference
                and seen[1][3] == target,
                'the handler receives the player, the request and the cursor target')
            assert(calls[#calls][1] == 'endEvent', 'the command owns the endEvent')
        end)

        it('prefers the fifth request value over the cursor target', function()
            local command, env = loadItemCommand()
            local player = makePlayer(11000081)
            local seen = {}
            env.bahamut.itemUse.register(11000081, function(_player, _reference, target)
                seen[#seen + 1] = target
            end)

            command.onEventStarted(player, nil, 'commandContent',
                { itemPackage = 2, slot = 3 }, nil, 1, nil, { actorId = 4321 }, nil, nil, nil, nil)

            assert(#seen == 1 and seen[1].actorId == 4321,
                'the named item target wins, got ' .. tostring(seen[1] and seen[1].actorId))
        end)

        it('ends the event for an item no handler claims', function()
            local command = loadItemCommand()
            local player, calls = makePlayer(11000082)

            command.onEventStarted(
                player, nil, 'commandContent', { itemPackage = 2, slot = 0 }, 0, 0)

            assert(calls[#calls][1] == 'endEvent',
                'an unregistered item still ends the event')
        end)

        it('ends the event when the request carries no item reference', function()
            local command = loadItemCommand()
            local player, calls = makePlayer(11000081)

            command.onEventStarted(player, nil, 'commandContent', nil, 0, 0)

            assert(#calls == 1 and calls[1][1] == 'endEvent',
                'a request without an item reference reads no package and ends the event')
        end)

        it('reads the session target field when the hook builds no cursor target', function()
            local command, env = loadItemCommand()
            local player = makePlayer(11000081,
                { noCursorTarget = true, targetField = 4321 })
            local seen = {}
            env.bahamut.itemUse.register(11000081, function(_player, _reference, target)
                seen[#seen + 1] = target
            end)

            command.onEventStarted(
                player, nil, 'commandContent', { itemPackage = 2, slot = 3 }, 0, 0)

            assert(#seen == 1 and type(seen[1]) == 'table' and seen[1].actorId == 4321,
                'the handler reads the session target the descriptor carries, got '
                .. tostring(seen[1] and seen[1].actorId))
        end)

        it('hands the handler no target when the session holds none', function()
            local command, env = loadItemCommand()
            local player = makePlayer(11000081,
                { noCursorTarget = true, targetField = 0 })
            local seen = 0
            local lastTarget = 'unset'
            env.bahamut.itemUse.register(11000081, function(_player, _reference, target)
                seen = seen + 1
                lastTarget = target
            end)

            command.onEventStarted(
                player, nil, 'commandContent', { itemPackage = 2, slot = 3 }, 0, 0)

            assert(seen == 1 and lastTarget == nil,
                'a zero target field is no target, got ' .. tostring(lastTarget))
        end)

        it('ends the event when a handler fails', function()
            local command, env = loadItemCommand()
            local player, calls = makePlayer(11000081)
            env.bahamut.itemUse.register(11000081, function()
                error('the handler refuses this item')
            end)

            command.onEventStarted(
                player, nil, 'commandContent', { itemPackage = 2, slot = 3 }, 0, 0)

            assert(calls[#calls][1] == 'endEvent',
                'a failed handler must not leave the client on an open Use event')
        end)
    end)

    describe('PopulaceGuildlevePublisher', function()
        it('publishes the saved first-visit balance and boundary before the normal menu', function()
            local entity, env = loadCommand(
                'scripts/actor_templates/populace/PopulaceGuildlevePublisher.lua')
            env.math = math
            local calls = {}
            local player =
            {
                visitGuildlevePublisher = function()
                    table.insert(calls, 'visit')
                    return { allowance = 8, nextBoundaryUtc = 140400 }
                end,
                getServerTime = function() return 100000 end,
                getLevel = function() return 20 end,
                sendMessage = function(_self, channel, sender, message)
                    assert(channel == bahamut.messageType.SYSTEM and sender == '')
                    assert(message == 'Guildleve allowances: 8. Next reset in 40400 seconds.')
                    table.insert(calls, 'message')
                end,
                endEvent = function() table.insert(calls, 'end') end,
            }
            env.callClientFunction = function(owner, functionName)
                assert(owner == player and functionName == 'eventTalkType')
                table.insert(calls, 'menu')
                return 0
            end

            entity.onEventStarted(player, nil)

            assert(table.concat(calls, ',') == 'visit,message,menu,end',
                'the saved allowance response precedes the normal menu and cancellation closes it')
        end)

        describe('accept and history evaluation', function()
            local function makeVisit()
                return
                {
                    allowance = 8,
                    nextBoundaryUtc = 140400,
                    firstPack = 204,
                    lastPack = 204,
                    packs =
                    {
                        [204] =
                        {
                            [1] =
                            {
                                guildleveId = 12481,
                                generation = '5',
                                attemptState = 0,
                                previouslyCompleted = false,
                                faction = 1,
                                rewardItem1 = 1000001,
                                rewardQuantity1 = 100,
                                rewardItem2 = 0,
                                rewardQuantity2 = 0,
                            },
                        },
                    },
                }
            end

            -- replies lists { functionName, ...results } in the exact order the client is asked.
            local function run(replies, playerFields, visitFactory)
                local entity, env = loadCommand('scripts/actor_templates/populace/PopulaceGuildlevePublisher.lua')
                env.math = math
                env.getWorldMaster = function() return 'world' end
                local log = {}
                local player =
                {
                    visitGuildlevePublisher = function()
                        log[#log + 1] = { 'visit' }
                        return (visitFactory or makeVisit)()
                    end,
                    getServerTime = function() return 100000 end,
                    getLevel = function() return 20 end,
                    getGuildleveHistoryBonus = function() return nil end,
                    sendMessage = function(_self, channel, sender, message)
                        log[#log + 1] = { 'message', message }
                    end,
                    sendGameMessage = function(_self, sender, id, channel, ...)
                        assert(sender == 'world' and channel == bahamut.messageType.SYSTEM)
                        log[#log + 1] = { 'game', id, ... }
                    end,
                    endEvent = function() log[#log + 1] = { 'end' } end,
                }
                for name, value in pairs(playerFields or {}) do player[name] = value end

                local step = 0
                env.callClientFunction = function(owner, functionName, ...)
                    assert(owner == player)
                    step = step + 1
                    local reply = replies[step]
                    assert(reply ~= nil and reply[1] == functionName,
                        'unexpected client call ' .. functionName .. ' at step ' .. step)
                    log[#log + 1] = { 'client', functionName, ... }
                    return unpack(reply, 2)
                end
                entity.onEventStarted(player, nil)
                assert(step == #replies, 'the client script was not fully consumed')
                return log
            end

            local function index(log, kind, detail)
                for position, entry in ipairs(log) do
                    if entry[1] == kind and (detail == nil or entry[2] == detail) then return position end
                end

                return nil
            end

            local function acceptFlow(outcomeFlow)
                local replies =
                {
                    { 'eventTalkType',   1 },
                    { 'eventTalkPack',   204 },
                    { 'eventTalkCard',   1 },
                    { 'eventTalkDetail', true },
                }
                for _, reply in ipairs(outcomeFlow) do replies[#replies + 1] = reply end

                replies[#replies + 1] = { 'eventTalkCard', nil }
                replies[#replies + 1] = { 'eventTalkPack', nil }
                replies[#replies + 1] = { 'eventTalkType', 8 }
                return replies
            end

            it('reports the remaining allowance after the accepted card is answered', function()
                local log = run(acceptFlow({ { 'eventTalkAfterOffer' } }),
                    {
                        acceptGuildlevePublisherOffer = function()
                            return { allowance = 7, charged = true }
                        end,
                    })
                local answered = index(log, 'client', 'eventTalkAfterOffer')
                local announced = index(log, 'game', 50141)
                assert(answered ~= nil and announced ~= nil and answered < announced,
                    'the allowance message follows the AfterOffer answer')
                assert(log[announced][3] == 7, 'the message carries the saved balance')
            end)

            it('does not announce an allowance when the held card was not charged', function()
                local log = run(acceptFlow({ { 'eventHistoryleveExist' } }),
                    {
                        acceptGuildlevePublisherOffer = function()
                            return { allowance = 8, charged = false }
                        end,
                    })
                assert(index(log, 'game') == nil)
            end)

            it('refuses an exhausted allowance and a full journal with their own responses', function()
                local exhausted = run(acceptFlow({}),
                    {
                        acceptGuildlevePublisherOffer = function() return { refusal = 'noAllowance' } end,
                    })
                assert(index(exhausted, 'game', 50142) ~= nil)
                assert(index(exhausted, 'client', 'eventTalkAfterOffer') == nil)

                local full = run(acceptFlow({ { 'talkOfferMaxOver' } }),
                    {
                        acceptGuildlevePublisherOffer = function() return { refusal = 'journalFull' } end,
                    })
                assert(index(full, 'client', 'talkOfferMaxOver') ~= nil)
                assert(index(full, 'game') == nil)
            end)

            it('evaluates the history from both evaluation results and refreshes the offers', function()
                for _, choice in ipairs({ 4, 5 }) do
                    local evaluated = 0
                    local log = run(
                        {
                            { 'eventTalkType', choice },
                            { 'eventTalkType', 7 },
                        },
                        {
                            evaluateGuildleveHistory = function()
                                evaluated = evaluated + 1
                                return { cleared = 2 }
                            end,
                        })
                    assert(evaluated == 1)
                    local visits = 0
                    for _, entry in ipairs(log) do
                        if entry[1] == 'visit' then visits = visits + 1 end
                    end

                    assert(visits == 2, 'cleared plates invalidate the first visit')
                    assert(index(log, 'client', 'eventHistoryleveCannot') == nil)
                end
            end)

            local function historyBonus()
                return
                {
                    guildleveId = 10829,
                    bonus = 25,
                    rewardItem1 = 1000001,
                    rewardQuantity1 = 300,
                    rewardItem2 = 3010001,
                    rewardQuantity2 = 2,
                    faction = 1,
                    previouslyCompleted = true,
                }
            end

            it('trades the history for the bonus leve shown by the change detail', function()
                local accepted = nil
                local log = run(
                    {
                        { 'eventTalkType',       4 },
                        { 'eventGLChangeDetail', true },
                        { 'eventTalkAfterOffer' },
                        { 'eventTalkType',       8 },
                    },
                    {
                        getGuildleveHistoryBonus = historyBonus,
                        acceptGuildleveHistoryBonus = function(_self, id)
                            accepted = id
                            return { allowance = 6 }
                        end,
                        evaluateGuildleveHistory = function() error('the bonus accept clears the history itself') end,
                    })
                assert(accepted == 10829)
                local detail = log[index(log, 'client', 'eventGLChangeDetail')]
                local expected = { 0, 10829, 25, 1000001, 300, 3010001, 2, 1, true }
                for position, value in ipairs(expected) do
                    assert(detail[position + 2] == value, 'change detail argument ' .. position)
                end

                local answered = index(log, 'client', 'eventTalkAfterOffer')
                local announced = index(log, 'game', 50141)
                assert(answered ~= nil and announced ~= nil and answered < announced)
                assert(log[announced][3] == 6, 'the message carries the saved balance')
                local visits = 0
                for _, entry in ipairs(log) do
                    if entry[1] == 'visit' then visits = visits + 1 end
                end

                assert(visits == 2, 'the cleared history invalidates the first visit')
            end)

            it('keeps the history when the bonus leve is declined or refused', function()
                local accepts = 0
                local declined = run(
                    {
                        { 'eventTalkType',       5 },
                        { 'eventGLChangeDetail', false },
                        { 'eventTalkType',       8 },
                    },
                    {
                        getGuildleveHistoryBonus = historyBonus,
                        acceptGuildleveHistoryBonus = function() accepts = accepts + 1 end,
                        evaluateGuildleveHistory = function() error('a declined bonus keeps the history') end,
                    })
                assert(accepts == 0 and index(declined, 'game') == nil)

                local exhausted = run(
                    {
                        { 'eventTalkType',       4 },
                        { 'eventGLChangeDetail', true },
                        { 'eventTalkType',       8 },
                    },
                    {
                        getGuildleveHistoryBonus = historyBonus,
                        acceptGuildleveHistoryBonus = function() return { refusal = 'noAllowance' } end,
                        evaluateGuildleveHistory = function() error('a refused bonus keeps the history') end,
                    })
                assert(index(exhausted, 'game', 50142) ~= nil)
                assert(index(exhausted, 'client', 'eventTalkAfterOffer') == nil)
            end)

            it('tells the client when no plate can be evaluated', function()
                local log = run(
                    {
                        { 'eventTalkType',         5 },
                        { 'eventHistoryleveCannot' },
                        { 'eventTalkType',         8 },
                    },
                    { evaluateGuildleveHistory = function() return { cleared = 0 } end })
                assert(index(log, 'client', 'eventHistoryleveCannot') ~= nil)
            end)

            it('ends the event on the information result without further client calls', function()
                local log = run({ { 'eventTalkType', 7 } })
                assert(index(log, 'end') ~= nil, 'the information result must end the event')
            end)

            it('returns to the menu on the tutorial result', function()
                run({ { 'eventTalkType', 6 }, { 'eventTalkType', 8 } })
            end)

            local function offer(id)
                return
                {
                    guildleveId = id,
                    generation = '5',
                    attemptState = 0,
                    previouslyCompleted = false,
                    faction = 1,
                    rewardItem1 = 1000001,
                    rewardQuantity1 = 100,
                    rewardItem2 = 0,
                    rewardQuantity2 = 0,
                }
            end

            local function fieldVisit()
                local visit = makeVisit()
                visit.fieldcraft =
                {
                    [1] = { firstPack = 31, lastPack = 32 },
                    [2] = { firstPack = 41, lastPack = 0 },
                    [3] = { firstPack = 0, lastPack = 0 },
                }
                visit.packs[31] = { [1] = offer(3200) }
                visit.packs[32] = { [1] = offer(3216) }
                return visit
            end

            it('offers a field class its own pack range and accepts from that pack', function()
                local accepted
                local log = run(
                    {
                        { 'eventTalkType',      0x15 },
                        { 'eventTalkPack',      32 },
                        { 'eventTalkCard',      1 },
                        { 'eventTalkDetail',    true },
                        { 'eventTalkAfterOffer' },
                        { 'eventTalkCard',      nil },
                        { 'eventTalkPack',      nil },
                        { 'eventTalkType',      8 },
                    },
                    {
                        acceptGuildlevePublisherOffer = function(_self, packId, position, id)
                            accepted = { packId, position, id }
                            return { allowance = 7, charged = true }
                        end,
                    },
                    fieldVisit)
                assert(accepted ~= nil and accepted[1] == 32 and accepted[2] == 1 and accepted[3] == 3216,
                    'the accept names the chosen field pack and original position')
                local asked = log[index(log, 'client', 'eventTalkPack')]
                assert(asked[3] == 31 and asked[4] == 32, 'the pack choice spans the Miner range only')
            end)

            it('skips the pack choice for a field class with nothing to offer', function()
                run({ { 'eventTalkType', 0x16 }, { 'eventTalkType', 0x17 }, { 'eventTalkType', 8 } }, nil, fieldVisit)
            end)

            local function factionVisit()
                local visit = makeVisit()
                visit.credits = { [1] = 120, [2] = 0, [3] = 7 }
                visit.faction =
                {
                    [1] = { firstPack = 61, lastPack = 61 },
                    [2] = { firstPack = 71, lastPack = 0 },
                    [3] = { firstPack = 0, lastPack = 0 },
                }
                visit.packs[61] = { [1] = offer(1001) }
                visit.packs[61][1].level = 20
                return visit
            end

            it('shows the faction credits on the menu and offers a faction its own cards', function()
                local accepted
                local log = run(
                    {
                        { 'eventTalkType',      0x29, 20 },
                        { 'eventTalkCard',      1 },
                        { 'eventTalkDetail',    true },
                        { 'eventTalkAfterOffer' },
                        { 'eventTalkCard',      nil },
                        { 'eventTalkType',      0x2A, 20 },
                        { 'eventTalkType',      8 },
                    },
                    {
                        acceptGuildlevePublisherOffer = function(_self, packId, position, id)
                            accepted = { packId, position, id }
                            return { allowance = 7, charged = true, creditsSpent = 30 }
                        end,
                    },
                    factionVisit)
                assert(accepted ~= nil and accepted[1] == 61 and accepted[2] == 1 and accepted[3] == 1001)
                local menu = log[index(log, 'client', 'eventTalkType')]
                assert(menu[3] == 20, 'the menu opens with the player level')
                assert(menu[5] == 120 and menu[6] == 0 and menu[7] == 7, 'the menu carries the three faction balances')
                assert(index(log, 'message', "Faction credits: Broken Blade 120, Azeyma's Shields 0, Horn and Hand 7.") ~= nil)
                assert(index(log, 'message', 'Faction credits spent: 30.') ~= nil)
                assert(index(log, 'client', 'eventTalkPack') == nil, 'faction cards skip the pack choice')
            end)

            it('refuses a faction accept the credits cannot pay for', function()
                local log = run(acceptFlow({}),
                    {
                        acceptGuildlevePublisherOffer = function()
                            return { refusal = 'noCredits' }
                        end,
                    })
                assert(index(log, 'message', 'You do not have enough faction credits to accept this guildleve.') ~= nil)
                assert(index(log, 'client', 'eventTalkAfterOffer') == nil)
            end)

            it('shows the tutorial entry and its card only with a tutorial pack', function()
                local accepted
                local function tutorialVisit()
                    local visit = makeVisit()
                    visit.tutorialPack = 8
                    visit.packs[8] = { [1] = offer(10801) }
                    return visit
                end
                local log = run(
                    {
                        { 'eventTalkType',      6 },
                        { 'eventTalkCard',      1 },
                        { 'eventTalkDetail',    true },
                        { 'eventTalkAfterOffer' },
                        { 'eventTalkCard',      nil },
                        { 'eventTalkType',      8 },
                    },
                    {
                        acceptGuildlevePublisherOffer = function(_self, packId, position, id)
                            accepted = { packId, position, id }
                            return { allowance = 7, charged = true }
                        end,
                    },
                    tutorialVisit)
                assert(accepted ~= nil and accepted[1] == 8 and accepted[2] == 1 and accepted[3] == 10801)
                assert(index(log, 'client', 'eventTalkPack') == nil, 'the tutorial card skips the pack choice')
                assert(log[index(log, 'client', 'eventTalkType')][8] == true, 'the tutorial entry is shown')
            end)

            it('hides the tutorial entry and shows the real allowance in the menu', function()
                local shown
                local entity, env = loadCommand('scripts/actor_templates/populace/PopulaceGuildlevePublisher.lua')
                env.math = math
                local player =
                {
                    visitGuildlevePublisher = makeVisit,
                    getServerTime = function() return 100000 end,
                    getLevel = function() return 20 end,
                    sendMessage = function() end,
                    endEvent = function() end,
                }
                env.callClientFunction = function(_owner, functionName, ...)
                    shown = { ... }
                    return 8
                end
                entity.onEventStarted(player, nil)
                assert(shown[6] == false, 'the tutorial entry has no handler and stays hidden')
                assert(shown[9] == 8, 'the allowance slot carries the saved balance')
            end)
        end)

        it('closes without a balance or menu when the native visit refuses its save', function()
            local entity, env = loadCommand(
                'scripts/actor_templates/populace/PopulaceGuildlevePublisher.lua')
            local calls = {}
            local player =
            {
                visitGuildlevePublisher = function()
                    table.insert(calls, 'visit')
                    return nil
                end,
                getServerTime = function() error('a failed visit has no boundary to display') end,
                sendMessage = function(_self, channel, sender, message)
                    assert(channel == bahamut.messageType.SYSTEM and sender == '')
                    assert(message == 'The guildleve allowance service is unavailable.')
                    table.insert(calls, 'message')
                end,
                endEvent = function() table.insert(calls, 'end') end,
            }
            env.callClientFunction = function() error('a failed visit must not open the menu') end

            entity.onEventStarted(player, nil)

            assert(table.concat(calls, ',') == 'visit,message,end',
                'a refused save must close the publisher event without an allowance response')
        end)
    end)

    describe('regional pending reward presentation', function()
        it('consumes the native sorted quote list without rebuilding identities', function()
            local _, env = loadCommand('scripts/actor_templates/object/GuildleveWarpPoint.lua')
            local ids, displayed = {}, {}
            local rewards =
            {
                { guildleveId = 10801, attemptCount = 2, completionTime = 3, difficulty = 1, gil = 7, completionGil = 7 },
                {
                    guildleveId = 10823,
                    attemptCount = 4,
                    completionTime = 5,
                    difficulty = 2,
                    gil = 59,
                    completionGil = 9,
                    rewardItem1 = 1000001,
                    rewardQuantity1 = 50,
                },
            }
            env.callClientFunction = function(_, method, ...)
                assert(method == 'eventGuildleveReward')
                local args = { ... }
                assert(args[3] == 9 and args[4] == 0 and args[5] == 0 and args[6] == 0)
                assert(args[8] == 1000001 and args[9] == 50 and args[10] == 0 and args[11] == 0)
                displayed[#displayed + 1] = args[1]
                assert(args[12] == 3, 'the last slot is the 1-based star count')
            end
            local player =
            {
                getGuildleveDirector = function() return nil end,
                getPendingGuildleveRewards = function() return rewards end,
                claimGuildleveReward = function(_, id, count)
                    ids[#ids + 1] = { id, count }
                    return id == 10823
                end,
            }
            assert(env.bahamut.guildleve.claimPendingRegionalReward(player))
            assert(ids[1][1] == 10801 and ids[1][2] == 2 and ids[2][1] == 10823 and ids[2][2] == 4)
            assert(#displayed == 1 and displayed[1] == 10823)
        end)
    end)

    describe('GuildleveWarpPoint', function()
        it('claims the exact stored attempt before showing its quote', function()
            for _, outcome in ipairs({ 'saved', 'refused', 'alreadyClaimed' }) do
                local entity, env = loadCommand('scripts/actor_templates/object/GuildleveWarpPoint.lua')
                local claimed, dialogs, returns = 0, 0, 0
                local director = { guildleveId = 12487, attemptCount = 7, endDirector = function() end }
                local quote =
                {
                    guildleveId = 12487,
                    attemptCount = 7,
                    completionTime = 1700000025,
                    elapsedSeconds = 14,
                    difficulty = 3,
                    gil = 2387,
                    completionGil = 500,
                    difficultyBonusGil = 600,
                    factionId = 1,
                    factionBonusGil = 277,
                    factionCredit = 10,
                    rewardItem1 = 1000001,
                    rewardQuantity1 = 1010,
                    rewardItem2 = 3020001,
                    rewardQuantity2 = 5,
                    experience = 888,
                    claimed = outcome == 'alreadyClaimed',
                }
                local player =
                {
                    getGuildleveDirector = function() return director end,
                    getGuildleveReward = function(_self, id, count)
                        assert(id == 12487 and count == 7)
                        return quote
                    end,
                    claimGuildleveReward = function(_self, id, count)
                        assert(id == 12487 and count == 7)
                        claimed = claimed + 1
                        return outcome == 'saved'
                    end,
                    getZone = function() return { contentFinished = function() end } end,
                    endEvent = function() end,
                }
                env.getGuildleveData = function() return { aetheryte = 1280022, campOverride = 1280032 } end
                env.callClientFunction = function(_player, method, ...)
                    if method == 'eventGuildleveReward' then
                        assert(claimed == 1 and outcome == 'saved')
                        local args = { ... }
                        assert(args[1] == 12487 and args[2] == 14, 'argument 2 must be elapsed seconds')
                        assert(args[3] == 500 and args[4] == 600 and args[5] == 1 and args[6] == 277 and args[7] == 10)
                        assert(args[8] == 1000001 and args[9] == 1010 and args[10] == 3020001 and args[11] == 5)
                        assert(args[12] == 4, 'the stars are the native difficulty plus one')
                        dialogs = dialogs + 1
                    elseif method == 'eventTalkGuildleveWarp' then
                        returns = returns + 1
                        return 4
                    end
                end
                entity.onEventStarted(player, nil, 'talkDefault')
                assert(claimed == (outcome == 'alreadyClaimed' and 0 or 1))
                assert(dialogs == (outcome == 'saved' and 1 or 0))
                assert(returns == (outcome == 'refused' and 0 or 1))
            end
        end)
        it('finishes the area only for the owner and ends the Director for every remaining member', function()
            for _, participant in ipairs({ false, true }) do
                local entity, env = loadCommand('scripts/actor_templates/object/GuildleveWarpPoint.lua')
                local directorEnded, contentFinished, changedZone = false, false, false
                local director =
                {
                    guildleveId = 12487,
                    attemptCount = 7,
                    isPartyParticipant = participant,
                    endDirector = function() directorEnded = true end,
                }
                local player =
                {
                    getGuildleveDirector = function() return director end,
                    getGuildleveReward = function() return { guildleveId = 12487, attemptCount = 7, claimed = true } end,
                    getZone = function() return { contentFinished = function() contentFinished = true end } end,
                    endEvent = function() end,
                }
                env.getGuildleveData = function() return { aetheryte = 1280022, campOverride = 1280032 } end
                env.callClientFunction = function(_player, method)
                    if method == 'eventTalkGuildleveWarp' then
                        return 4
                    end
                end
                env.getWorldManager = function()
                    return { changeZone = function() changedZone = true end }
                end
                entity.onEventStarted(player, nil, 'talkDefault')
                assert(directorEnded, 'remaining should end the Director, which detaches a participant')
                assert(contentFinished == (not participant), 'only the owner finishes the area')
                assert(not changedZone, 'remaining should not change zone')
            end
        end)
        it('reads landing data as x, y, z, rotation, then zone id', function()
            local entity, env = loadCommand(
                'scripts/actor_templates/object/GuildleveWarpPoint.lua')
            env.bahamut.aetheryte.teleportPositions =
            {
                [1280032] = { 33.000, 200.100, -482.000, 0.000, 170 },
            }

            local directorEnded = false
            local playerEnded = false
            local contentFinished = false
            local changeZoneArgs
            local director =
            {
                guildleveId = 11601,
                campId = 1280032,
                completionTime = 25,
                selectedDifficulty = 3,
                endDirector = function()
                    directorEnded = true
                end,
            }
            local player =
            {
                getGuildleveDirector = function()
                    return director
                end,
                getGuildleveReward = function() return nil end,
                getZoneId = function() return 171 end,
                getZone = function()
                    return { contentFinished = function() contentFinished = true end }
                end,
                endEvent = function()
                    playerEnded = true
                end,
            }

            env.getGuildleveData = function(guildleveId)
                assert(guildleveId == 11601, 'expected the active Guildleve id')
                return { aetheryte = 1280022, campOverride = 1280032 }
            end
            env.callClientFunction = function(_player, functionName, ...)
                if functionName == 'eventTalkGuildleveWarp' then
                    assert(select(1, ...) == 1280032, 'return should use the validated override camp')
                    return 3
                end
            end
            env.bahamut.utils = env.bahamut.utils or {}
            env.bahamut.utils.getRandomPointInBand = function(x, z, innerRadius, outerRadius)
                assert(x == 33 and z == -482,
                    'landing x/z should be the first and third tuple fields')
                assert(innerRadius == 3 and outerRadius == 5,
                    'Guildleve landing randomization band should be preserved')
                return { x = 35.000, y = -484.000 }
            end
            env.bahamut.utils.getAngleFacing = function(x, z, targetX, targetZ)
                assert(x == 35 and z == -484 and targetX == 33 and targetZ == -482,
                    'landing rotation should face the aetheryte coordinates')
                return 1.5
            end
            env.getWorldManager = function()
                return
                {
                    changeZone = function(_self, ...)
                        changeZoneArgs = { ... }
                    end,
                }
            end

            entity.onEventStarted(player, nil, 'talkDefault')

            assert(changeZoneArgs and changeZoneArgs[1] == player,
                'Guildleve landing should change zone for the player')
            assert(changeZoneArgs[9] == 170,
                'zone id should come from the fifth tuple field')
            assert(changeZoneArgs[4] == 2 and changeZoneArgs[5] == 35,
                'Guildleve landing should preserve spawn code and randomized x')
            assert(changeZoneArgs[6] == 200.1 and changeZoneArgs[7] == -484,
                'Guildleve landing should preserve y and randomized z')
            assert(changeZoneArgs[8] == 1.5,
                'Guildleve landing should preserve the computed rotation')
            assert(directorEnded and playerEnded and contentFinished,
                'Guildleve landing should finish the area, close the director and the event')
        end)
        it('moves without a zone change when the camp is in the current zone', function()
            for _, participant in ipairs({ false, true }) do
                local entity, env = loadCommand('scripts/actor_templates/object/GuildleveWarpPoint.lua')
                env.bahamut.aetheryte.teleportPositions =
                {
                    [1280032] = { 33.000, 200.100, -482.000, 0.000, 170 },
                }

                local order = {}
                local director =
                {
                    guildleveId = 11601,
                    campId = 1280032,
                    isPartyParticipant = participant,
                    endDirector = function() order[#order + 1] = 'endDirector' end,
                }
                local player =
                {
                    getGuildleveDirector = function() return director end,
                    getGuildleveReward = function() return nil end,
                    getZoneId = function() return 170 end,
                    getZone = function() return { contentFinished = function() end } end,
                    endEvent = function() order[#order + 1] = 'endEvent' end,
                }
                env.getGuildleveData = function() return { aetheryte = 1280022, campOverride = 1280032 } end
                env.callClientFunction = function(_player, method)
                    if method == 'eventTalkGuildleveWarp' then
                        return 3
                    end
                end
                env.bahamut.utils = env.bahamut.utils or {}
                env.bahamut.utils.getRandomPointInBand = function() return { x = 35.000, y = -484.000 } end
                env.bahamut.utils.getAngleFacing = function() return 1.5 end
                env.getWorldManager = function()
                    return
                    {
                        warpToPosition = function(_self, _player, x, y, z, rot)
                            assert(x == 35 and y == 200.1 and z == -484 and rot == 1.5)
                            order[#order + 1] = 'move'
                        end,
                    }
                end

                entity.onEventStarted(player, nil, 'talkDefault')

                assert(table.concat(order, ' ') == 'endDirector endEvent move',
                    'the director ends once, then the event, then the move')
            end
        end)
    end)
end)

describe('unsupported battle client commands', function()
    it('closes each class fallback without executing a battle operation', function()
        dofile('scripts/enum/actor_state.lua')
        local families =
        {
            'Ability',
            'AttackAbility',
            'AttackMagic',
            'AttackWeaponSkill',
            'CmnAttackWeaponSkill',
            'CuregaMagic',
            'CureMagic',
            'DevideAttackWeaponSkill',
            'EffectMagic',
            'EsunaMagic',
            'PointSearchAbility',
            'RaiseMagic',
            'SongMagic',
            'ShotCommand',
        }
        for _, family in ipairs(families) do
            local closed = 0
            local message
            local player =
            {
                getState = function() return bahamut.actorState.ACTIVE end,
                sendMessage = function(_self, _channel, _sender, text) message = text end,
                endEvent = function() closed = closed + 1 end,
            }
            local command = dofile('scripts/commands/client/' .. family .. '.lua')
            command.onEventStarted(player)
            assert(closed == 1 and message ~= nil,
                family .. ' must explain the unsupported action and close the event')
        end
    end)
end)

describe('ordered Guildleve interaction adapters', function()
    local function loadAdapter(path, env)
        -- Content adapters extend the class the Guildleve globals declare, and
        -- a module they require loads in the global environment.
        if GuildleveContent == nil then
            dofile('scripts/globals/guildleve.lua')
        end

        _G.GuildleveContent = GuildleveContent
        setmetatable(env, { __index = _G })
        local chunk = assert(loadfile(path))
        setfenv(chunk, env)
        return chunk()
    end

    it('preserves normal default talk even for an evidence-shaped name', function()
        local ended, delegated = 0, 0
        local actor = {}
        local env =
        {
            bahamut =
            {
                npc =
                {
                    lookup = function()
                        return { defaultTalk = { actor = 'source_actor', eventName = 'talkDefault' } }
                    end,
                },
            },
            getStaticActor = function(name)
                assert(name == 'source_actor')
                return actor
            end,
            callClientFunction = function(player, method, target, delegate)
                assert(method == 'delegateEvent' and delegate == actor)
                delegated = delegated + 1
            end,
        }
        local entity = loadAdapter('scripts/actor_templates/populace/PopulaceStandard.lua', env)
        local player = { endEvent = function() ended = ended + 1 end }
        entity.onEventStarted(player, { actorName = 'guildleve_10889_evidence_00', getZoneId = function() return 129 end })
        assert(ended == 1 and delegated == 1, 'normal talk must follow its existing default')
    end)

    it('closes an owned interaction once without default-talk routing', function()
        local ended, recorded = 0, 0
        local entity = loadAdapter('scripts/actor_templates/populace/PopulaceStandard.lua',
            {
                bahamut = { npc = { lookup = function() error('owned interaction entered default talk') end } },
            })
        entity.onEventStarted({ endEvent = function() ended = ended + 1 end },
            {
                actorName = 'guildleve_10889_evidence_00',
                recordGuildleveInteraction = function()
                    recorded = recorded + 1
                    return 'held'
                end,
            })
        assert(ended == 1 and recorded == 1)
    end)

    it('holds timeout and result signals until the native interaction owner resolves', function()
        local calls = {}
        local state = 'held'
        local guildleve =
        {
            guildleveId = 10889,
            startTime = 100,
            syncGuildleveInteraction = function() return state end,
            abandonGuildleve = function() table.insert(calls, 'abandon') end,
        }
        local player =
        {
            getGuildleveDirector = function() return guildleve end,
            getServerTime = function() return 1300 end,
        }
        -- The shared timeout helper reads these as globals.
        local originalData = rawget(_G, 'getGuildleveData')
        local originalSignal = rawget(_G, 'sendSignal')
        _G.getGuildleveData = function() return { timeLimit = 20 } end
        _G.sendSignal = function(signal) table.insert(calls, signal) end
        local content = loadAdapter('scripts/guildleves/content/Stages.lua', {})
        local ok, err = pcall(function()
            content.onUpdate(player, {}, {})
            assert(#calls == 0, 'held interaction cannot publish a result or time out')
            state = 'active'
            content.onUpdate(player, {}, {})
            assert(calls[1] == 'abandon' and calls[2] == 'guildleveTimeout')
            calls = {}
            state = 'completed'
            content.onUpdate(player, {}, {})
            assert(#calls == 1 and calls[1] == 'battleComplete')
        end)
        _G.getGuildleveData = originalData
        _G.sendSignal = originalSignal
        assert(ok, err)
    end)

    it('creates all three calibrated tutorial sources before the content group starts', function()
        local spawned, anchors, started = {}, {}, false
        local marker =
        {
            { x = 27.970, y = 45.830, z = -35.470, anchorBattleNpcId = 50005000 },
            { x = 31.970, y = 45.830, z = -35.470, anchorBattleNpcId = 50005001 },
            { x = 29.970, y = 45.830, z = -39.470, anchorBattleNpcId = 50005002 },
        }
        local sources = {}
        for stage = 0, 2 do
            sources[#sources + 1] =
            {
                stageIndex = stage,
                actorClassId = 1000001,
                uniqueId = 'guildleve_5_evidence_0' .. stage,
                markerIndex = stage,
                itemId = 0,
                quantity = 0,
            }
        end

        local player =
        {
            getGuildleveDirector = function() return { guildleveId = 5 } end,
            addDirector = function() end,
        }
        local director =
        {
            addMember = function() end,
            startContentGroup = function()
                assert(#spawned == 3 and #anchors == 3)
                started = true
            end,
        }
        local area =
        {
            getGuildleveInteractionSources = function()
                return { interactionSources = sources, markers = marker }
            end,
            spawnActor = function(_self, class, unique, x, y, z, rotation)
                local index = #spawned + 1
                assert(class == sources[index].actorClassId)
                assert(unique == sources[index].uniqueId and rotation == 0)
                assert(x == marker[index].x and y == marker[index].y and z == marker[index].z)
                spawned[index] = unique
                return { actorId = index }
            end,
        }
        local content = loadAdapter('scripts/guildleves/content/Stages.lua',
            {
                getWorldManager = function()
                    return
                    {
                        spawnBattleNpcById = function(_self, identity, owner)
                            assert(owner == area and identity == marker[#anchors + 1].anchorBattleNpcId)
                            anchors[#anchors + 1] = identity
                            return { actorId = identity }
                        end,
                    }
                end,
            })
        content.onCreate(player, area, director)
        assert(started)
    end)

    it('creates ordered item sources without granting from Lua', function()
        local spawned, anchors = {}, {}
        local markers =
        {
            { x = 1118.290, y = 45.700, z = -928.690, anchorBattleNpcId = 60863000 },
            { x = 1128.290, y = 45.700, z = -928.690, anchorBattleNpcId = 60863001 },
            { x = 1123.290, y = 45.700, z = -923.690, anchorBattleNpcId = 60863002 },
        }
        local sources = {}
        for stage = 0, 2 do
            sources[#sources + 1] =
            {
                stageIndex = stage,
                actorClassId = 1000001,
                uniqueId = 'guildleve_10863_evidence_0' .. stage,
                markerIndex = stage,
                itemId = 12000058,
                quantity = 1,
            }
        end

        local player =
        {
            getGuildleveDirector = function() return { guildleveId = 10863 } end,
            addDirector = function() end,
        }
        local director =
        {
            addMember = function() end,
            startContentGroup = function() assert(#spawned == 3 and #anchors == 3) end,
        }
        local area =
        {
            getGuildleveInteractionSources = function() return { interactionSources = sources, markers = markers } end,
            spawnActor = function(_self, class, unique, x, y, z, rotation)
                local index = #spawned + 1
                assert(class == sources[index].actorClassId and unique == sources[index].uniqueId)
                assert(x == markers[index].x and y == markers[index].y and z == markers[index].z and rotation == 0)
                spawned[index] = unique
                return { actorId = index }
            end,
        }
        local content = loadAdapter('scripts/guildleves/content/Stages.lua',
            {
                getWorldManager = function()
                    return
                    {
                        spawnBattleNpcById = function(_self, identity, owner)
                            assert(owner == area and identity == markers[#anchors + 1].anchorBattleNpcId)
                            anchors[#anchors + 1] = identity
                            return { actorId = identity }
                        end,
                    }
                end,
            })
        content.onCreate(player, area, director)
        assert(#spawned == 3 and #anchors == 3)
    end)
end)
