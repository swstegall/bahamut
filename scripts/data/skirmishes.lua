-----------------------------------
-- Skirmish Catalog
-- The two isles Storm Captain Loetahlsyn sends a party to, and the rules the
-- runs share. Enemy rows live in each isle's data/zones/<isle>/mobs.yaml.
-----------------------------------

bahamut = bahamut or {}
bahamut.skirmish = bahamut.skirmish or {}

local skirmish = bahamut.skirmish

-- minParty, maxParty and minLevel come from the client's processNotWarp text.
skirmish.rules =
{
    minParty = 4,
    maxParty = 8,
    minLevel = 45,
    limitSeconds = 30 * 60,
    winLockoutSeconds = 15 * 60,
    lossLockoutSeconds = 5 * 60,
    -- Every present player knocked out this long is a wipe.
    wipeGraceSeconds = 10,
    -- A wipe shows its defeat this long before the return. A timeout returns at once.
    defeatReturnSeconds = 10,
}

-- The Giantsgall weapons, one per class in the order PGL GLA MRD ARC LNC CNJ THM. A win
-- grants one at random to one entrant at random.
skirmish.rewardItems = { 4020411, 4030608, 4040511, 4070411, 4080511, 5020411, 5030411 }

-- Where every exit lands: Storm Captain Loetahlsyn's post in Limsa Lominsa.
skirmish.exit = { x = -640.400, y = 1.023, z = 406.023, rot = 0.0, zoneId = bahamut.zone.LIMSA_LOMINSA_230, spawnType = 2 }

local raidPath = '/Area/PrivateArea/Occupancy/RaidDungeonSimple'
skirmish.areaPath = raidPath

-- processWarpAsk answers 2 for Locke's Lie and 3 for Turtleback Island. An
-- isle with fronts spawns them all at once. One with waves sends one attacker
-- at a time to shuffled points. The final boss follows once all have fallen.
skirmish.isles =
{
    lockes_lie =
    {
        choice = 2,
        zoneId = bahamut.zone.LOCKES_LIE,
        areaName = 'SkirmishLockesLie',
        script = 'skirmishes/Lockes_Lie',
        director = 'Quest/QuestDirectorNMRush01',
        entry = { x = 950.0, y = 1.0, z = 1040.0, rot = 0.0, spawnType = 15 },
        fronts =
        {
            { 236000, 236001, 236002, 236003, 236004 },
            { 236005 },
            { 236006, 236007, 236008 },
            { 236009, 236010, 236011, 236012, 236013 },
        },
        final = { 236014 },
        exitGuide = { classId = 1002088, x = 1038.312, y = 1.040, z = 1008.240, rot = 0.353 },
    },
    turtleback_island =
    {
        choice = 3,
        zoneId = bahamut.zone.TURTLEBACK_ISLAND,
        areaName = 'SkirmishTurtlebackIsland',
        script = 'skirmishes/Turtleback_Island',
        director = 'Quest/QuestDirectorNMRush02',
        entry = { x = -1098.503, y = 0.795, z = 1009.137, rot = 1.522, spawnType = 15 },
        -- Spawn ids by attacker then point: 237000 + attacker * 5 + point.
        pointCount = 5,
        waves = { 237000, 237005, 237010, 237015 },
        final = 237020,
        -- A fifth of the limit.
        waveSeconds = 360,
        exitGuide = { classId = 1002089, x = -1080.890, y = 2.110, z = 1019.516, rot = -2.352 },
    },
}

return skirmish
