-----------------------------------
-- Template: Guildleve Warp Point
-----------------------------------

---@type BahamutActorScript
local entity = {}

entity.init = function(npc)
    return false, false, 0, 0
end

entity.onEventStarted = function(player, npc, triggerName)
    local director = player:getGuildleveDirector()
    if director == nil then
        -- Outside a guildleve the point is a Behest's, standing in for its battlewarden.
        require('globals/behest')
        Behest.warpPointTalk(player, npc)
        return
    end

    local data = getGuildleveData(director.guildleveId)
    if data == nil then
        player:endEvent()
        return
    end

    local campId = director.campId or (data.campOverride ~= nil and data.campOverride > 0
        and data.campOverride or data.aetheryte)
    local reward = player:getGuildleveReward(director.guildleveId, director.attemptCount)
    if type(reward) == 'table' then
        if reward.claimed ~= true then
            if player:claimGuildleveReward(reward.guildleveId, reward.attemptCount) ~= true then
                player:endEvent()
                return
            end

            bahamut.guildleve.showRegionalReward(player, reward)
        end
    elseif reward == false then
        player:endEvent()
        return
    else
        -- The inherited generic Director has no stored reward quote.
        bahamut.guildleve.showRegionalReward(player,
            {
                guildleveId = director.guildleveId,
                completionTime = director.completionTime,
                difficulty = director.selectedDifficulty,
                gil = 0,
            })
    end

    local choice = callClientFunction(player, 'eventTalkGuildleveWarp', campId, 0)
    if choice == 3 then
        local destination = bahamut.aetheryte.teleportPositions[campId]
        if destination == nil then
            player:endEvent()
            return
        end

        local landing = bahamut.utils.getRandomPointInBand(destination[1], destination[3], 3, 5)
        local rotation = bahamut.utils.getAngleFacing(landing.x, landing.y, destination[1], destination[3])
        if director.isPartyParticipant ~= true then
            player:getZone():contentFinished()
            director:endDirector()
        end

        -- A camp in this zone is a move, not a zone change: EndEvent first, then
        -- type 2 with no SetMap. xivl-decomp:docs/actor/zone-arrival-and-loading-release.md, Retail sequences
        if destination[5] == player:getZoneId() then
            -- The zone change detaches a participant; a move does not.
            if director.isPartyParticipant == true then
                director:endDirector()
            end

            player:endEvent()
            getWorldManager():warpToPosition(player, landing.x, destination[2], landing.y, rotation)
            return
        end

        getWorldManager():changeZone(player, nil, 0, 2,
            landing.x, destination[2], landing.y, rotation, destination[5])
    elseif choice == 4 then
        -- A participant stays in the zone but leaves the run: ending its mirror detaches it.
        if director.isPartyParticipant ~= true then
            player:getZone():contentFinished()
        end

        director:endDirector()
    end

    player:endEvent()
end

return entity
