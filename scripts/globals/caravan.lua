-----------------------------------
-- Chocobo caravan entry
-----------------------------------

require('globals/interaction/content')

bahamut = bahamut or {}
bahamut.caravan = bahamut.caravan or {}
local caravan = bahamut.caravan

caravan.areaName = 'SimpleContentCaravan'
caravan.directorPath = 'CaravanGuard/CaravanGuardDirector'

-- The owner stands in the caravan's private area while the run lasts.
Caravan = Caravan or Content:extend({ scope = 'privateArea' })

Content.declare(caravan.areaName,
    {
        script = 'caravans/Regional',
        exclusive = true,
        tickBeforeArrival = true,
    })

function caravan.getDirectorRun(director)
    return bahamut.content.runs[director.runId]
end

function caravan.routeForZone(zoneId)
    for classId, route in pairs(caravan.routes) do
        if route.zone == zoneId then
            return route, classId
        end
    end
end

function caravan.start(player, npc)
    local route = caravan.routes[npc.actorClassId]
    if not route or player:getZoneId() ~= route.zone or player:getContentGroupId() ~= 0 or
        player:getPrivateArea() ~= nil or player:isDead() then
        return false
    end

    local entrants = player:getPartyEntrants(8)
    if not entrants then
        return false
    end

    player:endEvent()
    local zone = player:getZone()
    local area
    local path = '/Area/PrivateArea/Content/PrivateAreaMasterSimpleContent'
    if #entrants > 0 then
        local ids = {}
        for _, entrant in ipairs(entrants) do
            table.insert(ids, entrant.actorId)
        end

        area = zone:createPartyContentArea(player, ids, 8, path, caravan.directorPath, caravan.areaName, caravan.directorPath,
            route.zone, route.company, route.placeStart, route.placeEnd, route.name, route.name + 1, route.name + 2)
    else
        area = zone:createContentArea(player, path, caravan.directorPath, caravan.areaName, caravan.directorPath,
            route.zone, route.company, route.placeStart, route.placeEnd, route.name, route.name + 1, route.name + 2)
    end

    local director = area:getContentDirector()
    player:addDirector(director)
    director:startDirector(true)
    -- Type 15: no script here releases the loading screen that type 16 keeps up.
    -- xivl-decomp:docs/actor/zone-arrival-and-loading-release.md, Types that keep the screen
    getWorldManager():changeZoneContent(player, area, route.x, route.y, route.z, route.rot, 15)
    return true
end

return caravan
