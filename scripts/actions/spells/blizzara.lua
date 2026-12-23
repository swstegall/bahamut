-----------------------------------
-- Spell: Blizzara
-- Command ID: 27309
-----------------------------------

---@type BahamutSpellScript
local spellObject = {}

-- The row's main target names the caster. A hostile mob casts it at its foe.
spellObject.hostileMobAtFoe = true

function spellObject.onSpellCast(caster, target, params, action, actionContainer)
    params.statWeights = { intelligence = 0.25 } -- client stat pair A
    action.amount = params.basePotency

    action.doAction(caster, target, params, actionContainer)

    action.tryStatus(caster, target, params, actionContainer, true)
end

return spellObject
