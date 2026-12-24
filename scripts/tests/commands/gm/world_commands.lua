-----------------------------------
-- Spec: GM World Commands
-----------------------------------

dofile('scripts/enum/actor_id.lua')
dofile('scripts/enum/message_type.lua')
dofile('scripts/enum/spawn.lua')
dofile('scripts/enum/npc_linkshell.lua')
dofile('scripts/enum/weather.lua')

-- One sandbox builder serves all three suites: the name list is the union the
-- three used, and the commands only ever read the subset they need.
local function newSandboxEnv(worldManager)
    local env = { getWorldManager = function() return worldManager end }
    for _, name in ipairs(
        {
            'pairs', 'ipairs', 'tostring', 'tonumber', 'type', 'next',
            'select', 'string', 'table', 'math', 'print', 'assert',
            'setmetatable', 'getmetatable', 'unpack',
        }) do
        env[name] = _G[name]
    end

    -- Real message-channel vocabulary; converted commands read it at run time.
    env.bahamut                          = { actorId = bahamut.actorId, messageType = bahamut.messageType, gameMessage = bahamut.gameMessage, spawn = bahamut.spawn, npcLs = bahamut.npcLs, weather = bahamut.weather, nameKey = bahamut.nameKey }
    env._G                               = env
    -- A spec supplies the encounter table these commands require in production.
    env.require                          = function() end
    local gmCommandsChunk, gmCommandsErr = loadfile('scripts/globals/gm_commands.lua')
    assert(gmCommandsChunk, 'failed to load gm commands: ' .. tostring(gmCommandsErr))
    setfenv(gmCommandsChunk, env)
    gmCommandsChunk()
    return env
end

local function loadCommand(name, worldManager)
    local path = 'scripts/commands/gm/' .. name .. '.lua'
    local chunk, err = loadfile(path)
    assert(chunk, 'failed to load ' .. path .. ': ' .. tostring(err))
    local env = newSandboxEnv(worldManager or {})
    local utilsChunk, utilsErr = loadfile('scripts/utils/utils.lua')
    assert(utilsChunk, 'failed to load utils: ' .. tostring(utilsErr))
    setfenv(utilsChunk, env)
    utilsChunk()
    setfenv(chunk, env)
    return chunk(), env
end

local function record(calls, name)
    return function(_self, ...)
        calls[#calls + 1] = { name = name, args = { ... } }
    end
end

local function findCall(calls, name)
    for i = 1, #calls do
        if calls[i].name == name then
            return calls[i]
        end
    end

    return nil
end

local function findByOpcode(clientSends, opcode)
    for i = 1, #clientSends do
        if clientSends[i].opcode == opcode then
            return clientSends[i]
        end
    end

    return nil
end

describe('GM actor and world-state commands', function()
    it('routes valid actor and world-state requests', function()
        local calls = {}
        local target = { className = 'PopulaceStandard' }
        local worldManager =
        {
            spawnActor = record(calls, 'spawnActor'),
            despawnActor = record(calls, 'despawnActor'),
            setActorState = record(calls, 'setActorState'),
        }
        local player =
        {
            getPos = function() return { [0] = 1, [1] = 2, [2] = 3, [3] = 4 } end,
            getCursorTarget = function() return target end,
            setNpcLinkshellState = record(calls, 'setNpcLinkshellState'),
            simulateBattleNpcKill = record(calls, 'simulateBattleNpcKill'),
            sendMessage = record(calls, 'sendMessage'),
        }

        loadCommand('spawnactor', worldManager).onTrigger(player, 2290005)
        loadCommand('despawnactor', worldManager).onTrigger(player)
        loadCommand('setstate', worldManager).onTrigger(player, 2, 3)
        loadCommand('setnpcls', worldManager).onTrigger(player, 63, 'ALERT')
        loadCommand('simulatekill', worldManager).onTrigger(player, 2205603)

        local spawn = findCall(calls, 'spawnActor')
        assert(spawn ~= nil and spawn.args[1] == 2290005 and spawn.args[5] == 4,
            'spawnactor should use the caller position')
        assert(findCall(calls, 'despawnActor').args[1] == target,
            'despawnactor should use the selected actor')
        local state = findCall(calls, 'setActorState')
        assert(state.args[1] == target and state.args[2] == 2 and state.args[3] == 3,
            'setstate should preserve main and sub state')
        local npcLs = findCall(calls, 'setNpcLinkshellState')
        assert(npcLs.args[1] == 63 and npcLs.args[2] == 3,
            'setnpcls should map alert to its runtime state')
        assert(findCall(calls, 'simulateBattleNpcKill').args[1] == 2205603,
            'simulatekill should preserve the battle NPC class id')

        local reports = {}
        for _, call in ipairs(calls) do
            if call.name == 'sendMessage' then
                assert(call.args[1] == 32, 'acknowledgements should use SYSTEM')
                reports[#reports + 1] = call.args[2] .. call.args[3]
            end
        end

        local expected =
        {
            '[spawnactor] Requested spawn of actor class 2290005 at your position.',
            '[despawnactor] Requested despawn of the selected actor.',
            '[setstate] Requested main state 2, sub state 3 for the selected actor.',
            '[setnpcls] Requested NPC linkshell index 63 set to alert.',
            '[simulatekill] Requested a simulated kill of battle NPC actor class 2205603.',
        }
        assert(#reports == #expected, 'each accepted request should be acknowledged once')
        for index, text in ipairs(expected) do
            assert(reports[index] == text, tostring(reports[index]))
        end
    end)

    it('rejects invalid actor and world-state requests before operation', function()
        local calls = {}
        local worldManager =
        {
            spawnActor = record(calls, 'spawnActor'),
            despawnActor = record(calls, 'despawnActor'),
            setActorState = record(calls, 'setActorState'),
        }
        local player =
        {
            getPos = function() return { [0] = 1, [1] = 2, [2] = 3, [3] = 4 } end,
            getCursorTarget = function() return nil end,
            setNpcLinkshellState = record(calls, 'setNpcLinkshellState'),
            simulateBattleNpcKill = record(calls, 'simulateBattleNpcKill'),
            sendMessage = record(calls, 'sendMessage'),
        }

        loadCommand('spawnactor', worldManager).onTrigger(player, 0)
        loadCommand('despawnactor', worldManager).onTrigger(player)
        loadCommand('setstate', worldManager).onTrigger(player, 1, nil)
        loadCommand('setnpcls', worldManager).onTrigger(player, 64, 'active')
        loadCommand('setnpcls', worldManager).onTrigger(player, 1, 'gone')
        loadCommand('simulatekill', worldManager).onTrigger(player, 0)

        assert(findCall(calls, 'spawnActor') == nil, 'invalid spawnactor must not mutate')
        assert(findCall(calls, 'despawnActor') == nil, 'missing despawn target must not mutate')
        assert(findCall(calls, 'setActorState') == nil, 'invalid setstate must not mutate')
        assert(findCall(calls, 'setNpcLinkshellState') == nil, 'invalid setnpcls must not mutate')
        assert(findCall(calls, 'simulateBattleNpcKill') == nil,
            'invalid simulatekill must not dispatch')
    end)

    it('dispatches actor lifecycle and world-state calls through the real host', function()
        local app = bahamut.test.newApplication()
        local player = app:newPlayer(
            {
                sessionId = 0x100,
                gmLevel = 3,
                zoneId = 155,
                quests = { { id = 110006, phase = 65 } },
            })
        assert(player:login().succeeded, 'actor-world login should succeed')

        local spawnResult = player:sendChat('!spawnactor 2290005')
        assert(spawnResult.succeeded, 'spawnactor dispatch should succeed')
        assert(findByOpcode(spawnResult.clientSends, 0x00CA) ~= nil,
            'spawnactor should emit AddActor')

        local actorId = 0x40000000 + 155 * 0x80000 + 0x7F000
        player:seedCurrentTarget(actorId)
        local stateResult = player:sendChat('!setstate 2 3')
        assert(stateResult.succeeded, 'setstate dispatch should succeed')
        assert(findByOpcode(stateResult.clientSends, 0x0134) ~= nil,
            'setstate should emit SetActorState')

        local linkshellResult = player:sendChat('!setnpcls 63 alert')
        assert(linkshellResult.succeeded, 'setnpcls dispatch should succeed')
        assert(#linkshellResult.clientSends > 0, 'setnpcls should emit a persisted property update')

        local killResult = player:sendChat('!simulatekill 2205603')
        assert(killResult.succeeded, 'simulatekill should dispatch through active quest logic')

        local despawnResult = player:sendChat('!despawnactor')
        assert(despawnResult.succeeded, 'despawnactor dispatch should succeed')
        assert(findByOpcode(despawnResult.clientSends, 0x00CB) ~= nil,
            'despawnactor should emit RemoveActor')
    end)
end)

describe('gm weather dalamud send spawnmob despawnmob', function()
    local function makePlayer(zone, messages)
        return
        {
            getZone = function()
                return zone
            end,
            sendMessage = function(_self, messageType, sender, message)
                table.insert(messages, { messageType, sender, message })
            end,
        }
    end

    it('accepts canonical weather names and ids including seasonal weather', function()
        local calls = {}
        local zone =
        {
            setWeather = function(_self, weather, transition, actor, fade)
                table.insert(calls, { 'weather', weather, transition, actor, fade })
            end,
        }
        local messages = {}
        local player = makePlayer(zone, messages)
        local command = loadCommand('weather')

        command.onTrigger(player, 'seasonal_fireworks')
        command.onTrigger(player, '8001')
        command.onTrigger(player, 'dalamud')
        command.onTrigger(player, 'dalamud_thunder')
        command.onTrigger(player, '8032')
        command.onTrigger(player, 'all_saints_wake')
        command.onTrigger(player, '8027')
        command.onTrigger(player, 'starlight')
        command.onTrigger(player, '8033')

        assert(#calls == 9, 'valid weather inputs should each call one zone action')
        assert(calls[1][1] == 'weather' and calls[1][2] == 8029,
            'canonical weather name should map to 8029')
        assert(calls[1][3] == 1 and calls[1][4] == player and calls[1][5] == false,
            'weather should use the immediate transition call shape')
        assert(calls[2][1] == 'weather' and calls[2][2] == 8001,
            'canonical numeric weather id should be accepted')
        assert(calls[3][1] == 'weather' and calls[3][2] == 8030,
            'Dalamud weather name should map to 8030')
        assert(calls[4][1] == 'weather' and calls[4][2] == 8032,
            'Dalamud thunder weather name should map to 8032')
        assert(calls[5][1] == 'weather' and calls[5][2] == 8032,
            'numeric Dalamud thunder weather ID should map to 8032')
        assert(calls[6][1] == 'weather' and calls[6][2] == 8027,
            "All Saints' Wake weather name should map to stock 8027")
        assert(calls[7][1] == 'weather' and calls[7][2] == 8027,
            "numeric All Saints' Wake weather ID should map to stock 8027")
        assert(calls[8][1] == 'weather' and calls[8][2] == 8033,
            'Starlight weather name should map to authored 8033')
        assert(calls[9][1] == 'weather' and calls[9][2] == 8033,
            'numeric Starlight weather ID should map to authored 8033')
    end)

    it('reports the region fallback for ids the client has no resource for', function()
        local calls = {}
        local zone =
        {
            setWeather = function(_self, weather)
                table.insert(calls, weather)
            end,
        }
        local messages = {}
        local player = makePlayer(zone, messages)
        local command = loadCommand('weather')
        local cases =
        {
            { 'windy',     8005 },
            { '8008',      8008 },
            { 'thundery',  8009 },
            { '8011',      8011 },
            { 'hot',       8013 },
            { '8015',      8015 },
            { 'wintry',    8016 },
            { 'starlight', 8033 },
        }

        for i, case in ipairs(cases) do
            command.onTrigger(player, case[1])

            assert(calls[i] == case[2], case[1] .. ' should still set ' .. case[2])
            assert(#messages == i, case[1] .. ' should report once')
            assert(string.find(messages[i][3], 'region fallback', 1, true),
                case[1] .. ' should report the region fallback')
        end

        command.onTrigger(player, '8001')

        assert(messages[#messages][3] == 'Weather set to 8001.',
            'an id with a client resource should report no fallback')
    end)

    it('rejects noncanonical weather values and scene-state subforms', function()
        local calls = {}
        local zone =
        {
            setWeather = function(_self, weather)
                table.insert(calls, { 'weather', weather })
            end,
        }
        local messages = {}
        local player = makePlayer(zone, messages)
        local command = loadCommand('weather')

        command.onTrigger(player, '8000')
        command.onTrigger(player, '8001.5')
        command.onTrigger(player, '8070')
        command.onTrigger(player, '8071')
        command.onTrigger(player, 'dalamud 0')
        command.onTrigger(player, 'dalamud 1')
        command.onTrigger(player, 'halloween')

        assert(#calls == 0, 'invalid weather inputs must not mutate the zone')
        assert(#messages == 14, 'invalid weather inputs should report reason and usage')
    end)

    it('accepts only Dalamud scene states 0 and 1', function()
        local calls = {}
        local zone =
        {
            setDalamud = function(_self, state)
                table.insert(calls, state)
            end,
        }
        local messages = {}
        local player = makePlayer(zone, messages)
        local command = loadCommand('dalamud')

        command.onTrigger(player, 0)
        command.onTrigger(player, 1)

        assert(#calls == 2 and calls[1] == 0 and calls[2] == 1,
            'Dalamud should pass only scene states 0 and 1')
    end)

    it('rejects missing and out-of-range Dalamud scene states', function()
        local calls = {}
        local zone =
        {
            setDalamud = function(_self, state)
                table.insert(calls, state)
            end,
        }
        local messages = {}
        local player = makePlayer(zone, messages)
        local command = loadCommand('dalamud')

        command.onTrigger(player, nil)
        command.onTrigger(player, -1)
        command.onTrigger(player, 2)

        assert(#calls == 0, 'invalid Dalamud states must not mutate the zone')
        assert(#messages == 6, 'invalid Dalamud states should report reason and usage')
    end)

    it('parses one plain-text send delimiter and supports multiword names', function()
        local target = { name = 'Target Hero' }
        local destination = { name = 'Destination City' }
        local moves = {}
        local lookups = {}
        local worldManager =
        {
            getPCInWorld = function(_self, name)
                table.insert(lookups, name)
                if name == target.name then
                    return target
                end

                if name == destination.name then
                    return destination
                end

                return nil
            end,
            movePlayerToActor = function(_self, actor, destinationActor)
                table.insert(moves, { actor, destinationActor })
            end,
            getZoneIdByName = function()
                return nil
            end,
            getArea = function()
                return nil
            end,
        }
        local command, env = loadCommand('send')
        env.getWorldManager = function()
            return worldManager
        end
        local messages = {}
        local player = makePlayer({}, messages)

        command.onTrigger(player, '!SeNd Target Hero | Destination City')

        assert(#moves == 1, 'valid send should record one move action')
        assert(moves[1][1] == target and moves[1][2] == destination,
            'send should route the target to the multiword destination actor')
        assert(lookups[1] == target.name and lookups[2] == destination.name,
            'send should resolve target and destination by their plain-text names')
    end)

    it('rejects malformed delimiters, control bytes, and missing players', function()
        local target = { name = 'Target Hero' }
        local destination = { name = 'Destination City' }
        local moves = {}
        local worldManager =
        {
            getPCInWorld = function(_self, name)
                if name == target.name then
                    return target
                end

                if name == destination.name then
                    return destination
                end

                return nil
            end,
            movePlayerToActor = function(_self, actor, destinationActor)
                table.insert(moves, { actor, destinationActor })
            end,
            getZoneIdByName = function()
                return nil
            end,
            getArea = function()
                return nil
            end,
        }
        local command, env = loadCommand('send')
        env.getWorldManager = function()
            return worldManager
        end
        local messages = {}
        local player = makePlayer({}, messages)
        local controlByteName = 'Target' .. string.char(1) .. 'Hero'
        local autotranslateName = 'Target' .. string.char(253) .. 'Hero'

        command.onTrigger(player, '!send Target Hero Destination City')
        command.onTrigger(player, '!send Target Hero | Destination City | Extra')
        command.onTrigger(player, '!send ' .. controlByteName .. ' | Destination City')
        command.onTrigger(player, '!send ' .. autotranslateName .. ' | Destination City')
        command.onTrigger(player, '!send Missing Hero | Destination City')
        command.onTrigger(player, '!send Target Hero | Missing City')
        command.onTrigger(player, nil)

        assert(#moves == 0,
            'malformed, non-plain-text, and missing-player sends must not move an actor')
        assert(#messages >= 7, 'rejected sends should report an error for each input')
    end)

    it('records spawn and despawn actions only for positive ids', function()
        local calls = { spawn = {}, despawn = {} }
        local worldManager =
        {
            spawnAmbientMob = function(_self, bnpcId)
                table.insert(calls.spawn, bnpcId)
            end,
            despawnAmbientMob = function(_self, bnpcId)
                table.insert(calls.despawn, bnpcId)
            end,
        }
        local spawn, spawnEnv = loadCommand('spawnmob')
        local despawn, despawnEnv = loadCommand('despawnmob')
        spawnEnv.getWorldManager = function()
            return worldManager
        end
        despawnEnv.getWorldManager = function()
            return worldManager
        end
        local messages = {}
        local player = makePlayer({}, messages)

        spawn.onTrigger(player, 12)
        spawn.onTrigger(player, nil)
        spawn.onTrigger(player, 0)
        spawn.onTrigger(player, -1)
        despawn.onTrigger(player, 34)
        despawn.onTrigger(player, nil)
        despawn.onTrigger(player, 0)
        despawn.onTrigger(player, -1)

        assert(#calls.spawn == 1 and calls.spawn[1] == 12,
            'spawnmob should record only the valid positive bnpc id')
        assert(messages[1] ~= nil and messages[1][3] == 'Requested spawn of bnpc 12.',
            'spawnmob should acknowledge the accepted request')
        assert(#calls.despawn == 1 and calls.despawn[1] == 34,
            'despawnmob should record only the valid positive bnpc id')
        assert(#messages >= 6, 'invalid mob ids should report an error')
    end)
end)

describe('GM world and event command modules', function()
    local function makePlayer()
        local calls = {}
        local player =
        {
            sendMessage = function(_self, ...) calls[#calls + 1] = { name = 'sendMessage', args = { ... } } end,
            playAnimation = function(_self, ...) calls[#calls + 1] = { name = 'playAnimation', args = { ... } } end,
            changeMusic = function(_self, ...) calls[#calls + 1] = { name = 'changeMusic', args = { ... } } end,
            reloadGlobal = function(_self, ...) calls[#calls + 1] = { name = 'reloadGlobal', args = { ... } } end,
        }
        return player, calls
    end

    it('routes animation, music, and reload through their runtime surfaces', function()
        local player, calls = makePlayer()

        loadCommand('animation').onTrigger(player, '512')
        loadCommand('setmusic').onTrigger(player, 4, 83)
        loadCommand('reloadglobal').onTrigger(player, 'player', nil)

        local animation = findCall(calls, 'playAnimation')
        assert(animation ~= nil and animation.args[1] == 512,
            'animation should pass the numeric animation id')
        local music = findCall(calls, 'changeMusic')
        assert(music ~= nil and music.args[1] == 4 and music.args[2] == 83,
            'setmusic should pass type and song id')
        local acknowledged = {}
        for _, call in ipairs(calls) do
            if call.name == 'sendMessage' then
                acknowledged[#acknowledged + 1] = call.args[3]
            end
        end

        assert(acknowledged[1] == 'Requested animation 512.', tostring(acknowledged[1]))
        assert(acknowledged[2] == 'Requested music type 4, song 83.', tostring(acknowledged[2]))
        local reload = findCall(calls, 'reloadGlobal')
        assert(reload ~= nil and reload.args[1] == 'globals/player.lua',
            'reloadglobal should constrain the request to scripts/globals')
    end)

    it('constrains animation ids to the runtime uint32 field', function()
        local command = loadCommand('animation')
        local player, calls = makePlayer()

        command.onTrigger(player, '4294967295')
        command.onTrigger(player, '4294967296')
        command.onTrigger(player, '-1')
        command.onTrigger(player, '1.5')
        command.onTrigger(player, 'invalid')

        local animationCalls = 0
        for i = 1, #calls do
            if calls[i].name == 'playAnimation' then
                animationCalls = animationCalls + 1
                assert(calls[i].args[1] == 4294967295,
                    'animation should preserve the largest uint32 id')
            end
        end

        assert(animationCalls == 1,
            'animation should reject values outside the runtime uint32 field')
    end)

    it('uses the Bahamut uint16 music field bounds', function()
        local command = loadCommand('setmusic')
        local player, calls = makePlayer()

        command.onTrigger(player, 8, 65535)
        assert(findCall(calls, 'changeMusic') ~= nil,
            'setmusic should accept a track mode above the unrelated slot ceiling')

        local rejectedPlayer, rejectedCalls = makePlayer()
        command.onTrigger(rejectedPlayer, 65536, 1)
        command.onTrigger(rejectedPlayer, 1, 65536)
        assert(findCall(rejectedCalls, 'changeMusic') == nil,
            'setmusic should reject values wider than its packet fields')
    end)

    it('keeps the former global names of the moved quest builders reloadable', function()
        local command = loadCommand('reloadglobal')
        local player, calls = makePlayer()

        command.onTrigger(player, 'it_kills_with_fire', nil)
        command.onTrigger(player, 'in_for_garuda_wakening.lua', nil)

        local paths = {}
        for _, call in ipairs(calls) do
            if call.name == 'reloadGlobal' then
                paths[#paths + 1] = call.args[1]
            end
        end

        assert(#paths == 2
            and paths[1] == 'quests/grand_company/common/it_kills_with_fire.lua'
            and paths[2] == 'quests/grand_company/common/in_for_garuda_wakening.lua',
            'former builder names should reload the files under quests/grand_company/common')
    end)

    it('rejects reload paths outside scripts/globals', function()
        local command = loadCommand('reloadglobal')
        local player, calls = makePlayer()

        command.onTrigger(player, '../commands/gm/help', nil)

        assert(findCall(calls, 'reloadGlobal') == nil,
            'reloadglobal should reject path traversal')
    end)

    it('dispatches event, animation, music, and reload through the real Lua host', function()
        local app = bahamut.test.newApplication()
        local player = app:newPlayer({ sessionId = 0x100, gmLevel = 4 })
        local loginResult = player:login()
        assert(loginResult.succeeded,
            'world-event dispatch login should succeed (error=' .. loginResult.errorName .. ')')

        local animationResult = player:sendChat('!animation 512')
        assert(animationResult.succeeded, 'animation dispatch should succeed')
        local sawAnimation = false
        for i = 1, #animationResult.clientSends do
            if animationResult.clientSends[i].opcode == 0x00DA then
                sawAnimation = true
            end
        end

        assert(sawAnimation, 'animation dispatch should emit the 0x00DA projection')

        local musicResult = player:sendChat('!setmusic 4 83')
        assert(musicResult.succeeded, 'setmusic dispatch should succeed')
        local sawMusic = false
        for i = 1, #musicResult.clientSends do
            if musicResult.clientSends[i].opcode == 0x000C then
                sawMusic = true
                local payload = musicResult.clientSends[i].payload
                assert(payload[1] + payload[2] * 0x100 == 83,
                    'setmusic should write the song id')
                assert(payload[3] + payload[4] * 0x100 == 4,
                    'setmusic should write the track mode')
            end
        end

        assert(sawMusic, 'setmusic dispatch should emit SetMusic')

        assert(player:sendChat('!reloadglobal player').succeeded,
            'reloadglobal dispatch should use the real reloader')
        assert(not player:sendChat('!reloadglobal definitely_missing_global').succeeded,
            'reloadglobal should surface a real reloader failure')
    end)
end)

describe('GM resetrecast', function()
    local function makePlayer()
        local calls = {}
        return { resetRecasts = record(calls, 'resetRecasts'), sendMessage = record(calls, 'sendMessage') }, calls
    end

    it('resets the resolved named player and not the caller', function()
        local target, targetCalls = makePlayer()
        local command = loadCommand('resetrecast',
            {
                getPCInWorld = function(_self, name)
                    return name == 'Fallen' and target or nil
                end,
            })
        local player, calls = makePlayer()

        command.onTrigger(player, 'Fallen')

        assert(#targetCalls == 1 and targetCalls[1].name == 'resetRecasts',
            '!resetrecast should call resetRecasts on the named handle')
        assert(#calls == 0, '!resetrecast should not touch the caller for a named player')
    end)

    it('refuses an unknown name without resetting anyone', function()
        local command = loadCommand('resetrecast',
            {
                getPCInWorld = function(_self, _name)
                    return nil
                end,
            })
        local player, calls = makePlayer()

        command.onTrigger(player, 'Nobody')

        assert(#calls == 1 and calls[1].name == 'sendMessage', '!resetrecast should only refuse an unknown name')
        assert(calls[1].args[1] == bahamut.messageType.SYSTEM_ERROR, tostring(calls[1].args[1]))
        assert(calls[1].args[2] == '[resetrecast] ', tostring(calls[1].args[2]))
        assert(calls[1].args[3] == 'Nobody is not on this map process.', tostring(calls[1].args[3]))
    end)
end)

describe('GM reloadquest and reloadcontent', function()
    local questActorPrefix = 0xA0F00000

    local function makePlayer()
        local calls = {}
        local player =
        {
            sendMessage = record(calls, 'sendMessage'),
            reloadScript = record(calls, 'reloadScript'),
        }
        return player, calls
    end

    local function reloadCalls(calls)
        local reloads = {}
        for _, call in ipairs(calls) do
            if call.name == 'reloadScript' then
                reloads[#reloads + 1] = call.args
            end
        end

        return reloads
    end

    local function errorText(calls)
        for _, call in ipairs(calls) do
            if call.name == 'sendMessage' then
                return call.args[3]
            end
        end

        return nil
    end

    -- A quest registry whose one quest has the given definition source.
    local function loadQuestCommand(source)
        local command, env = loadCommand('reloadquest')
        env.getStaticActor = function() return nil end
        env.getStaticActorById = function(actorId)
            return actorId == questActorPrefix + 110005 and { actorId = actorId } or nil
        end
        env.Quest =
        {
            getByQuestId = function(questId)
                return questId == 110005 and { _source = source } or nil
            end,
        }
        return command
    end

    it('refuses an unknown quest and reloads nothing', function()
        local command = loadQuestCommand('scripts/quests/x/y.lua')
        local player, calls = makePlayer()

        command.onTrigger(player, 'definitely_not_a_quest')

        assert(#reloadCalls(calls) == 0, 'an unknown quest should not reload')
        assert(errorText(calls) == 'Unknown quest "definitely_not_a_quest".', tostring(errorText(calls)))
    end)

    it('reloads the quests file that defined the quest', function()
        local command = loadQuestCommand('scripts/quests/main_scenario/sundered_skies.lua')
        local player, calls = makePlayer()

        command.onTrigger(player, '110005')

        local reloads = reloadCalls(calls)
        assert(#reloads == 1 and reloads[1][1] == 'reloadquest' and
            reloads[1][2] == 'quests/main_scenario/sundered_skies.lua',
            'reloadquest should pass its name and the source below scripts/')
    end)

    it('reloads the same path after a failed reload unregistered the quest', function()
        local registered = true
        local command, env = loadCommand('reloadquest')
        env.getStaticActor = function() return nil end
        env.getStaticActorById = function(actorId)
            return actorId == questActorPrefix + 110005 and { actorId = actorId } or nil
        end
        env.Quest =
        {
            getByQuestId = function()
                return registered and { _source = 'scripts/quests/main_scenario/sundered_skies.lua' } or nil
            end,
        }

        local player, calls = makePlayer()
        command.onTrigger(player, '110005')
        assert(#reloadCalls(calls) == 1, 'the first attempt should reload once')

        -- The failed reload removed the definition; the fixed file reloads from the same path.
        registered = false
        local retryPlayer, retryCalls = makePlayer()
        command.onTrigger(retryPlayer, '110005')

        local retries = reloadCalls(retryCalls)
        assert(#retries == 1 and retries[1][1] == 'reloadquest' and
            retries[1][2] == 'quests/main_scenario/sundered_skies.lua',
            'a retry should reload the path of the earlier attempt')
        assert(errorText(retryCalls) == nil, tostring(errorText(retryCalls)))
    end)

    it('refuses a quest with no source or a source outside quests', function()
        for _, source in ipairs({ 'scripts/globals/other.lua', 'quests/x.lua' }) do
            local command = loadQuestCommand(source)
            local player, calls = makePlayer()
            command.onTrigger(player, '110005')
            assert(#reloadCalls(calls) == 0, 'source ' .. source .. ' should not reload')
            assert(errorText(calls) ~= nil, 'source ' .. source .. ' should be refused')
        end

        local command, env = loadCommand('reloadquest')
        env.getStaticActor = function() return nil end
        env.getStaticActorById = function(actorId) return { actorId = actorId } end
        env.Quest = { getByQuestId = function() return {} end }
        local player, calls = makePlayer()
        command.onTrigger(player, '110005')
        assert(#reloadCalls(calls) == 0, 'a quest without a source should not reload')
        assert(errorText(calls) == 'Quest 110005 has no script file to reload.', tostring(errorText(calls)))
    end)

    -- directors is the director registry the command reads; a key's entry names its source file.
    local function loadContentCommand(directors)
        local command, env = loadCommand('reloadcontent')
        env.bahamut.instance =
        {
            entries = { ['tutorial-gridania'] = { contentName = 'SimpleContent30010' } },
            lookup =
            {
                SimpleContent30010 = 'Central_Shroud/Sundered_Skies',
                instanceRaidNormalIfrit = 'The_Bowl_of_Embers/Ifrit_Bleeds_We_Can_Kill_It',
                SimpleContentGcLesserIfrit = 'The_Bowl_of_Embers/It_Kills_with_Fire',
                SimpleContentGcLesserGaruda = 'The_Howling_Eye/In_for_Garuda_Wakening',
            },
        }
        env.bahamut.instanceRaid =
        {
            defs =
            {
                ifrit_hard =
                {
                    areaName = 'instanceRaidNormalIfrit',
                    director = 'InstanceRaid/InstanceRaidNormalIfrit',
                },
                garuda_normal =
                {
                    areaName = 'SimpleContentGcLesserGaruda',
                    director = 'InstanceRaid/InstanceRaidLesserGaruda',
                },
            },
        }
        env.bahamut.itKillsWithFire = { setup = { questIds = { 110100 } } }
        env.bahamut.director = { _byClassPath = directors or {} }
        env.Quest =
        {
            getByQuestId = function(questId)
                if questId ~= 110100 then
                    return nil
                end

                return
                {
                    contentAreas =
                    {
                        ifrit =
                        {
                            content = 'SimpleContentGcLesserIfrit',
                            director = 'InstanceRaid/InstanceRaidLesserIfrit',
                        },
                    },
                }
            end,
        }
        env.package = { loaded = {} }
        return command, env
    end

    it('refuses an unknown catalog key and names where the keys are listed', function()
        local command = loadContentCommand()
        local player, calls = makePlayer()

        command.onTrigger(player, 'not_a_key')

        assert(#reloadCalls(calls) == 0, 'an unknown key should not reload')
        local text = errorText(calls)
        assert(text ~= nil and string.find(text, 'Unknown catalog key "not_a_key"', 1, true) ~= nil and
            string.find(text, '!instance status', 1, true) ~= nil and
            string.find(text, '!raid list', 1, true) ~= nil, tostring(text))
    end)

    it('reloads an instance entry content file alone, and a raid content then director file', function()
        local command = loadContentCommand()
        local player, calls = makePlayer()

        command.onTrigger(player, 'Tutorial-Gridania')
        local reloads = reloadCalls(calls)
        assert(#reloads == 1 and reloads[1][1] == 'reloadcontent' and
            reloads[1][2] == 'instances/quests/Central_Shroud/Sundered_Skies.lua',
            'an instance entry should reload only its content file')

        local raidPlayer, raidCalls = makePlayer()
        command.onTrigger(raidPlayer, 'ifrit_hard')
        local raidReloads = reloadCalls(raidCalls)
        assert(#raidReloads == 2 and
            raidReloads[1][2] == 'instances/quests/The_Bowl_of_Embers/Ifrit_Bleeds_We_Can_Kill_It.lua' and
            raidReloads[2][2] == 'directors/InstanceRaid/InstanceRaidNormalIfrit.lua',
            'a raid should reload its content file, then its director file')
    end)

    it('accepts ifrit_normal and reloads its content file, naming its quest-served director', function()
        local command = loadContentCommand(
            { ['InstanceRaid/InstanceRaidLesserIfrit'] = { _source = 'scripts/quests/grand_company/maelstrom/x.lua' } })
        local player, calls = makePlayer()

        command.onTrigger(player, 'ifrit_normal')

        local reloads = reloadCalls(calls)
        assert(#reloads == 1 and reloads[1][2] == 'instances/quests/The_Bowl_of_Embers/It_Kills_with_Fire.lua',
            'ifrit_normal should reload only its content file')
        local text = errorText(calls)
        assert(text ~= nil and
            string.find(text, 'is served by scripts/quests/grand_company/maelstrom/x.lua', 1, true) ~= nil,
            tostring(text))
    end)

    it('refuses ifrit_normal while its quest is not registered', function()
        local command, env = loadContentCommand()
        env.Quest.getByQuestId = function()
            return nil
        end
        local player, calls = makePlayer()

        command.onTrigger(player, 'ifrit_normal')

        assert(#reloadCalls(calls) == 0, 'an unregistered quest should not reload content')
        local text = errorText(calls)
        assert(text ~= nil and
            string.find(text, 'Quest 110100 is not registered', 1, true) ~= nil and
            string.find(text, '!reloadquest', 1, true) ~= nil, tostring(text))
    end)

    it('does not reload a director that a quest file serves', function()
        local command = loadContentCommand(
            { ['InstanceRaid/InstanceRaidLesserGaruda'] = { _source = 'scripts/quests/grand_company/twin_adder/y.lua' } })
        local player, calls = makePlayer()

        command.onTrigger(player, 'garuda_normal')

        local reloads = reloadCalls(calls)
        assert(#reloads == 1 and reloads[1][2] == 'instances/quests/The_Howling_Eye/In_for_Garuda_Wakening.lua',
            'a quest-served director should not be reloaded')
        local text = errorText(calls)
        assert(text ~= nil and
            string.find(text, 'InstanceRaid/InstanceRaidLesserGaruda is served by', 1, true) ~= nil and
            string.find(text, '!reloadquest', 1, true) ~= nil, tostring(text))
    end)

    it('requests the director file of a definition no quest serves', function()
        local command = loadContentCommand({})
        local player, calls = makePlayer()

        command.onTrigger(player, 'garuda_normal')

        local reloads = reloadCalls(calls)
        assert(#reloads == 2 and reloads[2][2] == 'directors/InstanceRaid/InstanceRaidLesserGaruda.lua',
            'a director with no quest source should reload its directors file')
        local text = errorText(calls)
        assert(text == nil, tostring(text))
    end)

    it('drops the loaded helpers under the route folder before reloading', function()
        local command, env = loadContentCommand()
        local ifrit = 'instances/quests/The_Bowl_of_Embers/ifrit'
        env.package.loaded[ifrit] = true
        env.package.loaded['instances/quests/The_Bowl_of_Embers/other'] = true
        env.package.loaded['instances/quests/Central_Shroud/helper'] = true
        env.package.loaded['globals/ifrit'] = true
        local player = makePlayer()

        command.onTrigger(player, 'ifrit_hard')

        assert(env.package.loaded[ifrit] == nil and
            env.package.loaded['instances/quests/The_Bowl_of_Embers/other'] == nil,
            'helpers beside the route should load again')
        assert(env.package.loaded['instances/quests/Central_Shroud/helper'] == true and
            env.package.loaded['globals/ifrit'] == true, 'other folders and shared modules should stay loaded')
    end)
end)

describe('garuda and ifrit verbs', function()
    local function run(name, argument)
        local command, env = loadCommand(name)
        local requests = {}
        local encounter =
        {
            requestPull = function() requests[#requests + 1] = 'pull' end,
            request = function(fields) requests[#requests + 1] = fields.move or 'request' end,
        }
        env.bahamut[name] = encounter
        local messages = {}
        local player =
        {
            actorId = 0x100,
            sendMessage = function(_self, messageType, sender, message)
                messages[#messages + 1] = { messageType, sender, message }
            end,
        }
        command.onTrigger(player, argument)
        return messages, requests
    end

    for _, name in ipairs({ 'garuda', 'ifrit' }) do
        it(name .. ' names an unknown verb before its usage line', function()
            local messages, requests = run(name, 'dance now')
            assert(#requests == 0, 'an unknown verb must not request anything')
            assert(#messages == 2 and messages[1][1] == bahamut.messageType.SYSTEM_ERROR)
            assert(messages[1][3]:find('Unknown verb "dance". Use pull, damage, hp, ', 1, true) == 1, messages[1][3])
            assert(messages[2][3]:find('Usage: !' .. name .. ' pull | damage', 1, true) == 1, messages[2][3])
        end)

        it(name .. ' asks for a verb when none is given', function()
            local messages = run(name, nil)
            assert(#messages == 2 and messages[1][3]:find('A verb is required.', 1, true) == 1, messages[1][3])
        end)

        it(name .. ' names an unknown or missing move', function()
            local messages, requests = run(name, 'move bogus')
            assert(#requests == 0 and messages[1][3]:find('Unknown move "bogus". Use ', 1, true) == 1, messages[1][3])
            messages = run(name, 'move')
            assert(messages[1][3]:find('A move is required. Use ', 1, true) == 1, messages[1][3])
        end)
    end

    it('queues a known move', function()
        local messages, requests = run('garuda', 'move wheel')
        assert(requests[1] == 'wheel' and #messages == 1 and messages[1][1] == bahamut.messageType.SYSTEM)
        assert(messages[1][3] == 'Queued for the next fight tick.')
    end)
end)
