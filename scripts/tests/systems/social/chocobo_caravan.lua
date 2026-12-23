-----------------------------------
-- Spec: Chocobo caravan lifecycle
-----------------------------------

describe('chocobo caravan lifecycle', function()
    local previousWorldManager
    local previousClientFunction
    local content
    local player
    local area
    local director
    local escort
    local enemies
    local nextActorId
    local nextRunId = 0
    local completionCalls
    local finished
    local publicWarps

    setup(function()
        previousWorldManager = _G.getWorldManager
        previousClientFunction = _G.callClientFunction
    end)

    teardown(function()
        _G.getWorldManager = previousWorldManager
        _G.callClientFunction = previousClientFunction
    end)

    before_each(function()
        dofile('scripts/data/caravan_routes.lua')
        require('globals/caravan')
        content = dofile('scripts/caravans/Regional.lua')
        enemies = {}
        nextActorId = 0x1000
        completionCalls = 0
        finished = 0
        publicWarps = 0
        local private = { name = bahamut.caravan.areaName }
        player =
        {
            actorId = 0x100,
            gcCurrent = 1,
            pendingCaravanCargo = 0,
            endEvent = function() end,
            dead = false,
            groupId = 0,
            getZoneId = function() return 130 end,
            getServerTime = function() return 1000 end,
            getPrivateArea = function() return private end,
            getContentGroupId = function(self) return self.groupId end,
            isDead = function(self) return self.dead end,
            getHP = function(self) return self.dead and 0 or 1000 end,
            getPartyEntrants = function() return {} end,
        }
        nextRunId = nextRunId + 1
        director =
        {
            actorId = 0x800,
            runId = nextRunId,
            addMember = function() end,
            startContentGroup = function() end,
            updateCaravan = function(self, initialize, finishTime, progress, movement, hpStatus)
                self.progress = progress
                self.movement = movement
                self.hpStatus = hpStatus
            end,
            completeCaravan = function(self, cargo, company, offset)
                completionCalls = completionCalls + 1
                player.pendingCaravanCargo = cargo
                player.pendingCaravanCompany = company
                player.pendingCaravanOffset = offset
                player.pendingCaravanKills = 4
            end,
        }
        local function newActor()
            nextActorId = nextActorId + 1
            return
            {
                actorId = nextActorId,
                hp = 3000,
                getHP = function(self) return self.hp end,
                getMaxHP = function() return 3000 end,
                moveTo = function(self, x, y, z) self.x, self.y, self.z = x, y, z end,
                addBaseEnmity = function() end,
                engage = function() end,
            }
        end
        area =
        {
            runId = nextRunId,
            runElapsedSeconds = 0,
            warpComplete = true,
            getAllies = function() return escort and escort.hp > 0 and { escort } or {} end,
            getMobs = function() return enemies end,
            getContentDirector = function() return director end,
            spawnActor = function() return newActor() end,
            contentFinished = function()
                finished = finished + 1
                content.onDestroy(player, area, director)
            end,
        }
        _G.getWorldManager = function()
            return
            {
                spawnBattleNpcById = function(id)
                    local actor = newActor()
                    if id == 130900 then
                        escort = actor
                    else
                        enemies[#enemies + 1] = actor
                    end

                    return actor
                end,
                warpToPublicArea = function()
                    publicWarps = publicWarps + 1
                    private = nil
                end,
            }
        end
        content.onCreate(player, area, director)
    end)

    local function tick(seconds)
        area.runElapsedSeconds = seconds
        content.onUpdate(player, area, director)
    end

    local function succeed()
        tick(8)
        enemies = {}
        tick(8)
        tick(16)
        enemies = {}
        tick(16)
        tick(24)
    end

    it('starts and progresses without depending on tick count', function()
        assert(content:runOf(area) ~= nil)
        assert(bahamut.caravan.getDirectorRun(director) == content:runOf(area))
        tick(4)
        assert(director.progress == 16)
        assert(escort.x > 1121.300)
        tick(4)
        assert(director.progress == 16)
    end)

    it('holds at each wave and queues success once', function()
        tick(8)
        assert(#enemies == 2 and director.movement == 2)
        tick(10)
        assert(director.progress == 33)
        enemies = {}
        tick(10)
        tick(18)
        assert(#enemies == 2)
        enemies = {}
        tick(18)
        tick(26)
        assert(completionCalls == 1 and finished == 1 and publicWarps == 1)
        tick(27)
        assert(completionCalls == 1 and finished == 1)
        assert(player.pendingCaravanCargo == 9)
    end)

    it('plays the guide dialogue before claiming cargo and claims once', function()
        succeed()
        local guide = dofile('scripts/actor_templates/populace/PopulaceCaravanGuide.lua')
        local claimedCargo = 0
        local rewardDialogues = 0
        _G.callClientFunction = function(owner, name, cargo, seals, company, playerCompany, kills, offset)
            if name == 'caravanGuardReward' then
                assert(claimedCargo == 0)
                assert(cargo == 9 and seals == nil and company == 1 and playerCompany == 1 and kills == 4 and offset == 0)
                rewardDialogues = rewardDialogues + 1
            end
        end
        player.claimCaravanReward = function(self)
            assert(rewardDialogues == 1)
            claimedCargo = claimedCargo + self.pendingCaravanCargo
            self.pendingCaravanCargo = 0
        end
        guide.onEventStarted(player, {}, 'talkDefault')
        assert(claimedCargo == 9 and player.pendingCaravanCargo == 0)
        guide.onEventStarted(player, {}, 'talkDefault')
        assert(claimedCargo == 9 and rewardDialogues == 1)
    end)

    it('admits signup with pending cargo and forwards the route initializer', function()
        succeed()
        local created = false
        local warped = false
        player.getZone = function()
            return
            {
                createContentArea = function(
                    self,
                    owner,
                    path,
                    contentScript,
                    name,
                    directorPath,
                    zoneId,
                    company,
                    placeStart,
                    placeEnd,
                    name1,
                    name2,
                    name3)
                    assert(owner == player and name == bahamut.caravan.areaName)
                    assert(contentScript == 'CaravanGuard/CaravanGuardDirector' and directorPath == contentScript)
                    assert(zoneId == 130 and company == 1 and placeStart == 1031 and placeEnd == 1030)
                    assert(name1 == 3210501 and name2 == 3210502 and name3 == 3210503)
                    created = true
                    return area
                end,
            }
        end
        player.addDirector = function(self, added) assert(added == director) end
        director.startDirector = function(self, immediate) assert(immediate) end
        _G.getWorldManager = function()
            return
            {
                changeZoneContent = function(_self, _player, _area, _x, _y, _z, _rot, spawnType)
                    assert(spawnType == 15, 'no script releases a type 16 loading screen')
                    warped = true
                end,
            }
        end
        assert(bahamut.caravan.start(player, { actorClassId = 1500213 }) == true)
        assert(created and warped)
        assert(player.pendingCaravanCargo == 9)
    end)

    it('fails when the caravan is destroyed before arrival', function()
        escort.hp = 0
        tick(24)
        assert(finished == 1 and completionCalls == 0)
        assert(player.pendingCaravanCargo == 0)
        assert(content:runOf(area) == nil)
    end)

    it('times out even before the client arrives', function()
        area.warpComplete = false
        tick(299)
        assert(finished == 0)
        tick(300)
        assert(finished == 1 and completionCalls == 0)
        assert(player.pendingCaravanCargo == 0)
    end)

    it('abandons without a reward and ignores repeated aborts', function()
        content.onAbort(player, area, director)
        content.onAbort(player, area, director)
        assert(finished == 1 and completionCalls == 0)
        assert(player.pendingCaravanCargo == 0)
    end)

    it('releases script state on disconnect destruction', function()
        content.onDestroy(player, area, director)
        tick(10)
        assert(content:runOf(area) == nil)
        assert(finished == 0 and completionCalls == 0)
    end)

    it('refuses a second concurrent run', function()
        player.groupId = 1
        assert(bahamut.caravan.start(player, { actorClassId = 1500213 }) == false)
        assert(content:runOf(area) ~= nil)
    end)

    it('fails on owner KO', function()
        player.dead = true
        tick(1)
        assert(finished == 1 and completionCalls == 0)
    end)

    it('keeps another run when a different area is destroyed', function()
        local otherArea = { runId = nextRunId + 1000 }
        local otherState = { ownerId = 0x200 }
        content:begin(otherArea, otherState)
        content.onDestroy(player, area, director)
        assert(content:runOf(otherArea) == otherState)
        content.onDestroy(player, otherArea, director)
        assert(content:runOf(otherArea) == nil)
    end)
end)
