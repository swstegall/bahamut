-----------------------------------
-- Spec: Skirmish gate, entry, encounter, outcome and exit
-----------------------------------

dofile('scripts/enum/actor_state.lua')
dofile('scripts/enum/game_message.lua')
dofile('scripts/enum/message_type.lua')
dofile('scripts/enum/zone.lua')
dofile('scripts/utils/utils.lua')
dofile('scripts/globals/interaction/content.lua')
dofile('scripts/data/skirmishes.lua')
dofile('scripts/globals/skirmish.lua')

local skirmish = bahamut.skirmish
local rules = skirmish.rules
local now = 1000000

local function quiet(fields)
    return setmetatable(fields or {}, { __index = function() return function() end end })
end

-- A party member's handle: level 50 DoW, enlisted, no lockout unless given.
local function member(actorId, fields)
    local handle =
    {
        actorId = actorId,
        gcCurrent = 1,
        skirmishTimer = 0,
        level = 50,
        war = true,
        magic = false,
        positionX = 1,
        positionY = 1,
        positionZ = 1,
    }
    for key, value in pairs(fields or {}) do handle[key] = value end

    handle.getLevel = function(self) return self.level end
    handle.isDiscipleOfWar = function(self) return self.war end
    handle.isDiscipleOfMagic = function(self) return self.magic end
    handle.getName = function() return 'Member' .. actorId end
    return handle
end

-- The leader with a party of helpers. Clearing leads makes them a plain member.
local function leader(helpers, fields)
    local player = member(1, fields)
    player.trace = { messages = {}, settles = {}, syncs = {}, ended = 0 }
    player.leads = true
    player.helpers = helpers
    player.getID = function() return 1 end
    player.getServerTime = function() return now end
    player.getPartyRoster = function() return {} end
    player.isPartyLeader = function(self) return self.leads end
    player.getPartyEntrants = function(self, cap)
        if #self.helpers + 1 > cap then
            return nil, 'partyTooLarge'
        end

        return self.helpers
    end
    player.sendMessage = function(self, channel, _sender, text)
        self.trace.messages[#self.trace.messages + 1] = { channel = channel, text = text }
    end
    player.endEvent = function(self) self.trace.ended = self.trace.ended + 1 end
    player.settleSkirmish = function(self, lockout, recipientId, itemId)
        self.trace.settles[#self.trace.settles + 1] = { lockout = lockout, recipientId = recipientId, itemId = itemId }
        return true
    end
    player.syncSkirmishDirector = function(self, limitTime, directNumber)
        self.trace.syncs[#self.trace.syncs + 1] = { limitTime = limitTime, directNumber = directNumber }
        return true
    end
    return player
end

local function party(count, fields)
    local helpers = {}
    for i = 1, count - 1 do helpers[i] = member(100 + i, fields) end

    return helpers
end

describe('Skirmish gate', function()
    it('admits a ready party of four to eight', function()
        for _, size in ipairs({ 4, 8 }) do
            local ids = skirmish.gate(leader(party(size)), now)
            assert(ids ~= nil and #ids == size - 1, 'party of ' .. size)
        end
    end)

    it('refuses a member who is not the leader', function()
        local player = leader(party(4))
        player.leads = false
        local ids, reason = skirmish.gate(player, now)
        assert(ids == nil and reason == 'notLeader')
    end)

    it('refuses a party below four or above eight', function()
        for _, size in ipairs({ 1, 3, 9 }) do
            local ids, reason = skirmish.gate(leader(party(size)), now)
            assert(ids == nil and reason == 'partySize', 'party of ' .. size)
        end
    end)

    it('refuses a member below level 45 or of a Hand', function()
        local helpers = party(4)
        helpers[2].level = 44
        local ids, reason, who = skirmish.gate(leader(helpers), now)
        assert(ids == nil and reason == 'level' and who == helpers[2])

        helpers[2].level = 45
        assert(skirmish.gate(leader(helpers), now) ~= nil, 'level 45 enters')

        helpers[3].war = false
        ids, reason = skirmish.gate(leader(helpers), now)
        assert(ids == nil and reason == 'level')

        helpers[3].magic = true
        assert(skirmish.gate(leader(helpers), now) ~= nil, 'a Disciple of Magic enters')
    end)

    it('refuses a member with no Grand Company', function()
        local helpers = party(4)
        helpers[1].gcCurrent = 0
        local ids, reason = skirmish.gate(leader(helpers), now)
        assert(ids == nil and reason == 'grandCompany')

        ids, reason = skirmish.gate(leader(party(4), { gcCurrent = 0 }), now)
        assert(ids == nil and reason == 'grandCompany', 'the leader too')
    end)

    it('refuses a member under lockout until it ends', function()
        local helpers = party(4)
        helpers[3].skirmishTimer = now + 1
        local ids, reason, who = skirmish.gate(leader(helpers), now)
        assert(ids == nil and reason == 'lockout' and who == helpers[3])

        helpers[3].skirmishTimer = now
        assert(skirmish.gate(leader(helpers), now) ~= nil, 'an ended lockout enters')
    end)
end)

describe('Skirmish guide', function()
    local saved = {}
    local calls, answer, created, zoneChanges

    before_each(function()
        saved.callClientFunction = callClientFunction
        saved.getWorldManager = getWorldManager
        calls, created, zoneChanges = {}, nil, {}
        rawset(_G, 'callClientFunction', function(player, name, ...)
            calls[#calls + 1] = { player = player, name = name }
            return answer
        end)
        rawset(_G, 'getWorldManager', function()
            return
            {
                changeZoneContent = function(_self, player, area, x, y, z, rot, spawnType)
                    zoneChanges[#zoneChanges + 1] = { player = player, area = area, x = x, z = z, spawnType = spawnType }
                end,
                changeZone = function(_self, player, _area, _instance, spawnType, x, y, z, rot, zoneId)
                    zoneChanges[#zoneChanges + 1] = { player = player, zoneId = zoneId, x = x, z = z, spawnType = spawnType }
                end,
            }
        end)
    end)

    after_each(function()
        rawset(_G, 'callClientFunction', saved.callClientFunction)
        rawset(_G, 'getWorldManager', saved.getWorldManager)
    end)

    local function withZone(player)
        local director = quiet({ started = false })
        director.startDirector = function(self) self.started = true end
        local area = { getContentDirector = function() return director end }
        player.getZone = function()
            return
            {
                createPartyContentArea = function(_self, owner, ids, cap, path, script, areaName, directorPath, zoneId)
                    created =
                    {
                        owner = owner,
                        ids = ids,
                        cap = cap,
                        path = path,
                        script = script,
                        areaName = areaName,
                        director = directorPath,
                        zoneId = zoneId,
                    }
                    return area
                end,
            }
        end
        player.addDirector = function(self, d) self.director = d end
        player.setLoginDirector = function(self, d) self.loginDirector = d end
        return area, director
    end

    it('ends the talk when No is chosen', function()
        local player = leader(party(4))
        withZone(player)
        answer = 1
        skirmish.talk(player, { actorClassId = 1002087 })
        assert(#calls == 1 and calls[1].name == 'processWarpAsk' and calls[1].player == player)
        assert(created == nil and player.trace.ended == 1)
    end)

    it('creates the chosen isle for the party and lands the leader', function()
        for key, isle in pairs(skirmish.isles) do
            local player = leader(party(5))
            local area, director = withZone(player)
            answer = isle.choice
            zoneChanges = {}
            skirmish.talk(player, { actorClassId = 1002087 })
            assert(created ~= nil and created.areaName == isle.areaName, key)
            assert(created.zoneId == isle.zoneId and created.script == isle.script and created.director == isle.director)
            assert(created.cap == 8 and #created.ids == 4 and created.path == skirmish.areaPath)
            assert(director.started and player.director == director and player.loginDirector == director)
            assert(#zoneChanges == 1 and zoneChanges[1].area == area and zoneChanges[1].x == isle.entry.x)
            assert(zoneChanges[1].spawnType == 15, 'no script releases a type 16 loading screen')
            assert(player.trace.ended == 1)
        end
    end)

    it('shows the client requirements for a refused party', function()
        local player = leader(party(3))
        withZone(player)
        answer = 2
        skirmish.talk(player, { actorClassId = 1002087 })
        assert(#calls == 2 and calls[2].name == 'processNotWarp')
        assert(created == nil and player.trace.ended == 1)
    end)

    it('names the member under lockout instead', function()
        local helpers = party(4)
        helpers[1].skirmishTimer = now + 60
        local player = leader(helpers)
        withZone(player)
        answer = 3
        skirmish.talk(player, { actorClassId = 1002087 })
        assert(#calls == 1 and #player.trace.messages == 1)
        assert(player.trace.messages[1].text:find('Member101', 1, true))
        assert(created == nil)
    end)

    it('returns a player from the isle when the exit guide hears Yes', function()
        local finished = 0
        for _, owns in ipairs({ true, false }) do
            local player = leader({})
            player.ownsContentArea = function() return owns end
            player.getZone = function() return { contentFinished = function() finished = finished + 1 end } end
            answer = 1
            zoneChanges = {}
            skirmish.talk(player, { actorClassId = skirmish.isles.lockes_lie.exitGuide.classId })
            assert(calls[#calls].name == 'processReturnAsk')
            assert(#zoneChanges == 1 and zoneChanges[1].zoneId == skirmish.exit.zoneId and zoneChanges[1].x == skirmish.exit.x)
        end

        assert(finished == 1, 'only the leader closes the isle')

        local player = leader({})
        player.ownsContentArea = function() return true end
        answer = 2
        zoneChanges = {}
        skirmish.talk(player, { actorClassId = skirmish.isles.turtleback_island.exitGuide.classId })
        assert(#zoneChanges == 0 and player.trace.ended == 1, 'No stays on the isle')
    end)
end)

describe('Skirmish run', function()
    local saved = {}
    local runs = bahamut.content.runs
    local nextRunId = 0
    local hp, lines, zoneChanges

    before_each(function()
        saved.getWorldManager = getWorldManager
        saved.getWorldMaster = getWorldMaster
        hp, lines, zoneChanges = {}, {}, {}
        rawset(_G, 'getWorldMaster', function() return { actorId = 0x5ff80001 } end)
        rawset(_G, 'getWorldManager', function()
            return
            {
                spawnBattleNpcById = function(spawnId, area)
                    local mob = quiet({ actorId = 0x40000000 + spawnId })
                    area.mobs[#area.mobs + 1] = mob
                    hp[mob.actorId] = 1000
                    return mob
                end,
                changeZone = function(_self, player, _area, _instance, _spawnType, x, _y, _z, _rot, zoneId)
                    zoneChanges[#zoneChanges + 1] = { player = player, zoneId = zoneId, x = x }
                end,
            }
        end)
    end)

    after_each(function()
        rawset(_G, 'getWorldManager', saved.getWorldManager)
        rawset(_G, 'getWorldMaster', saved.getWorldMaster)
    end)

    local function start(key)
        nextRunId = nextRunId + 1
        local isle = skirmish.isles[key]
        local owner = leader(party(4))
        owner.getPrivateArea = function() return { name = isle.areaName } end
        owner.getActorInInstance = function(_self, actorId)
            return { getHP = function() return hp[actorId] end }
        end
        local area =
        {
            runId = nextRunId,
            runElapsedSeconds = 0,
            mobs = {},
            players = { owner },
            finished = 0,
            spawned = {},
        }
        area.getPlayers = function(self)
            local live = {}
            for _, player in ipairs(self.players) do
                if bahamut.utils.hasLivePosition(player) then live[#live + 1] = player end
            end

            return live
        end
        area.getMobs = function(self)
            local live = {}
            for _, mob in ipairs(self.mobs) do
                if hp[mob.actorId] > 0 then live[#live + 1] = mob end
            end

            return live
        end
        area.sendGameMessage = function(_self, _sender, messageId) lines[#lines + 1] = messageId end
        area.contentFinished = function(self) self.finished = self.finished + 1 end
        area.spawnActor = function(self, classId, uniqueId, x)
            self.spawned[#self.spawned + 1] = { classId = classId, uniqueId = uniqueId, x = x }
        end
        local director = quiet()
        area.getContentDirector = function() return director end

        local content = skirmish.newContent(key)
        content.onCreate(owner, area, director)
        -- Native marks the area admitted once the create commits.
        area.admitted = true
        return content, area, owner, runs[area.runId]
    end

    local function tick(content, area, owner, seconds)
        for _ = 1, seconds or 1 do
            area.runElapsedSeconds = area.runElapsedSeconds + 1
            content.onUpdate(owner, area)
        end
    end

    local function defeat(actorIds)
        for _, actorId in ipairs(actorIds) do hp[actorId] = 0 end
    end

    it('starts the duty timer for the arrivals', function()
        local content, area, owner, run = start('lockes_lie')
        assert(run.limitAt == now + rules.limitSeconds)
        tick(content, area, owner, 5)
        assert(#owner.trace.syncs == 3, 'three ticks of resends')
        assert(owner.trace.syncs[1].limitTime == run.limitAt and owner.trace.syncs[1].directNumber == 1)
    end)

    it('spawns every Locke\'s Lie front, then the Great Elm, and wins', function()
        local content, area, owner, run = start('lockes_lie')
        assert(#area.mobs == 14 and #run.fronts == 4)
        tick(content, area, owner)
        assert(run.final == nil)

        for index, ids in ipairs(run.fronts) do
            defeat(ids)
            tick(content, area, owner)
            assert((run.final ~= nil) == (index == #run.fronts), 'the boss waits for every front')
        end

        assert(#run.final == 1 and run.final[1] == 0x40000000 + 236014)
        defeat(run.final)
        tick(content, area, owner)
        assert(run.phase == 'won' and #owner.trace.settles == 1)
        local settled = owner.trace.settles[1]
        assert(settled.lockout == rules.winLockoutSeconds and settled.recipientId == owner.actorId)
        local known = false
        for _, itemId in ipairs(skirmish.rewardItems) do known = known or itemId == settled.itemId end

        assert(known, 'one Giantsgall weapon')
        assert(owner.trace.syncs[#owner.trace.syncs].directNumber == 3, 'the timer ends')
        assert(#area.spawned == 1 and area.spawned[1].classId == skirmish.isles.lockes_lie.exitGuide.classId)

        -- A won isle stays for the exit guide and closes at the limit.
        tick(content, area, owner, 30)
        assert(area.finished == 0 and #owner.trace.settles == 1)
        area.runElapsedSeconds = rules.limitSeconds - 1
        tick(content, area, owner)
        assert(area.finished == 1 and #owner.trace.settles == 1, 'no second settle')
        assert(#zoneChanges == 1 and zoneChanges[1].zoneId == skirmish.exit.zoneId)
    end)

    it('sends Turtleback attackers on a defeat or the wave timer, then the golem', function()
        local content, area, owner, run = start('turtleback_island')
        local isle = skirmish.isles.turtleback_island
        assert(#area.mobs == 1 and #run.fronts == 1)

        defeat(run.fronts[1])
        tick(content, area, owner)
        assert(#run.fronts == 2, 'a defeat sends the next attacker')

        tick(content, area, owner, isle.waveSeconds)
        assert(#run.fronts == 3, 'the wave timer sends the next attacker')

        local points = {}
        for wave, ids in ipairs(run.fronts) do
            local point = ids[1] - 0x40000000 - isle.waves[wave]
            assert(point >= 0 and point < isle.pointCount)
            assert(not points[point], 'each attacker on its own point')
            points[point] = true
        end

        defeat(run.fronts[2])
        defeat(run.fronts[3])
        tick(content, area, owner)
        assert(#run.fronts == 4 and run.final == nil)
        defeat(run.fronts[4])
        tick(content, area, owner)
        assert(run.final ~= nil and run.final[1] - 0x40000000 >= isle.final)
        defeat(run.final)
        tick(content, area, owner)
        assert(run.phase == 'won' and owner.trace.settles[1].lockout == rules.winLockoutSeconds)
    end)

    it('fails at the time limit and returns the party at once', function()
        local content, area, owner = start('lockes_lie')
        area.runElapsedSeconds = rules.limitSeconds - 1
        tick(content, area, owner)
        assert(#owner.trace.settles == 1 and owner.trace.settles[1].lockout == rules.lossLockoutSeconds)
        assert(owner.trace.settles[1].itemId == 0)
        assert(area.finished == 1 and #zoneChanges == 1)
        local unbound = false
        for _, messageId in ipairs(lines) do unbound = unbound or messageId == bahamut.gameMessage.UNBOUND_FROM_DUTY end

        assert(unbound)
    end)

    it('fails a wipe after its grace and returns the party after the defeat', function()
        local content, area, owner = start('lockes_lie')
        tick(content, area, owner)
        owner.positionX, owner.positionY, owner.positionZ = 0, 0, 0
        tick(content, area, owner, rules.wipeGraceSeconds)
        assert(#owner.trace.settles == 0, 'the grace holds the run')
        tick(content, area, owner)
        assert(#owner.trace.settles == 1 and owner.trace.settles[1].lockout == rules.lossLockoutSeconds)
        assert(area.finished == 0)
        tick(content, area, owner, rules.defeatReturnSeconds)
        assert(area.finished == 1 and #zoneChanges == 1 and #owner.trace.settles == 1)
    end)

    it('fails the run when the leader leaves the isle', function()
        local content, area, owner = start('turtleback_island')
        owner.getPrivateArea = function() return nil end
        tick(content, area, owner)
        assert(#owner.trace.settles == 1 and owner.trace.settles[1].lockout == rules.lossLockoutSeconds)
        assert(area.finished == 1)
    end)

    it('keeps the isle until a leader in another private area can close it', function()
        local content, area, owner, run = start('turtleback_island')
        owner.getPrivateArea = function() return { name = 'OtherPrivateArea' } end
        tick(content, area, owner, 2)
        assert(#owner.trace.settles == 1 and area.finished == 0)
        assert(runs[area.runId] == run and not run.done, 'the run waits for the close')

        owner.getPrivateArea = function() return nil end
        tick(content, area, owner)
        assert(area.finished == 1 and #owner.trace.settles == 1)
    end)

    it('settles a loss when the isle is torn down with no outcome', function()
        local content, area, owner = start('turtleback_island')
        tick(content, area, owner)
        content.onDestroy(owner, area, nil)
        assert(#owner.trace.settles == 1 and owner.trace.settles[1].lockout == rules.lossLockoutSeconds)
        assert(runs[area.runId] == nil, 'the run is cleared')

        content, area, owner = start('turtleback_island')
        area.runElapsedSeconds = rules.limitSeconds - 1
        tick(content, area, owner)
        content.onDestroy(owner, area, nil)
        assert(#owner.trace.settles == 1, 'a settled run settles once')
    end)

    it('settles a loss when the leader logs out before the first tick', function()
        local content, area, owner = start('turtleback_island')
        content.onDestroy(owner, area, nil)
        assert(#owner.trace.settles == 1 and owner.trace.settles[1].lockout == rules.lossLockoutSeconds)
        assert(runs[area.runId] == nil, 'the run is cleared')
    end)

    it('charges nothing when a failed creation rolls back', function()
        local content, area, owner = start('turtleback_island')
        -- The rollback fires onDestroy inside the create, before admission.
        area.admitted = false
        content.onDestroy(owner, area, nil)
        assert(#owner.trace.settles == 0 and #owner.trace.syncs == 0)
        assert(runs[area.runId] == nil, 'the run is cleared')
    end)

    it('holds the timer resends while an entrant is still loading', function()
        local content, area, owner = start('lockes_lie')
        local loading = true
        local syncs = 0
        owner.syncSkirmishDirector = function()
            syncs = syncs + 1
            return not loading
        end

        tick(content, area, owner, 5)
        assert(syncs == 5, 'every tick resends while one loads')
        loading = false
        tick(content, area, owner, 5)
        assert(syncs == 8, 'three counted resends after the arrival')
    end)
end)
