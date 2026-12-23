# Combat commands

Weaponskills, magic, and abilities enter through the event channel, become a
queued battle command, resolve on a state transition, and return command
feedback.

The runtime contract is owned by
[`map_runtime.cpp`](../../src/map/map_runtime.cpp),
[`map_runtime_battle.cpp`](../../src/map/map_runtime_battle.cpp),
[`map_runtime_mob_combat.cpp`](../../src/map/map_runtime_mob_combat.cpp),
[`map_runtime_mob_casting.cpp`](../../src/map/map_runtime_mob_casting.cpp),
[`session_handlers_event.cpp`](../../src/map/session/session_handlers_event.cpp), and
[`src/map/battle/`](../../src/map/battle/).

[Combat damage](combat-damage.md) owns hit rate, damage, healing, defenses and
tuning multipliers. [Status effects](status-effects.md) owns status hooks,
overwrite, periodic effects, control resistance and landing chance.

## Request wire

The client does not send a dedicated combat-command opcode. Hotbar actions use
serverbound `EventStart` opcode `0x012D`.

The payload is 216 bytes. Its parsed shape lives in
[`0x012d_event_start.h`](../../src/common/protocol/game/c2s/0x012d_event_start.h).

| Field | Combat use |
|---|---|
| `triggerActorId` | Actor that initiated the event |
| `ownerActorId` | Battle command actor id and command id |
| `eventName` | Event class name |
| `encodedLuaParams` | Typed Lua parameter vector |

Lua parameter type codes live in
[`lua_params.h`](../../src/common/protocol/game/support/lua_params.h).

## Discrimination

[`actions.sql`](../../sql/actions.sql) stores action metadata. Its validated
`family` field selects the ability, spell, weaponskill, mob skill, gathering,
synthesis, or parley definition loader, or marks a mob-transition id. Each
native owner loads only its own family.
The four battle families project command type, script, costs, animation,
timing, potency, and range to `BattleCommandRegistry`. Script mappings come
from the corresponding action directory's explicit Command ID headers.

`EventStart` resolves the subsystem owner from those definitions. Battle
owners enter combat dispatch after actor-context validation. Gathering uses
its own adapter, requiring a living Disciple of the Hand or Land with the action
acquired and equipped. The Eluder definitions include crafting-class actions.
Synthesis actions execute within the existing
`CraftCommand` session. Parley retains its game-command event path.

The native `CommandAcquisition` projection reads only
identity, class/level acquisition indexes, and hotbar recast metadata. Neither
a known identity nor an explicit Lua mapping grants acquisition or execution.
Client-only identities remain separate from executable definitions.

All families retain their complete imported rows, including reference fields,
in `actions.sql`.

The target is the session's locked target from `SetTarget`. Combat dispatch
does not decode the target from the event parameter vector.

## Dispatch

1. Session handling parses `EventStart` and records the event owner.
2. Runtime intent handling resolves the typed subsystem owner.
3. Command processing resolves the registered specification and locked target.
4. Validation queues the request in the session state machine.

Lua for a supported action does not run at event start. It runs when the queued
command reaches its resolution transition. Commands without a supported
handler retain the generic resolution path.

## Validation

Validation order is part of the command contract.

| Requirement | Failure |
|---|---|
| Session exists | `MissingSession` |
| Character exists | `MissingCharacter` |
| Caster is alive | `CasterIsKO` |
| Command is registered | `InvalidCommandId` |
| Post-Raise lock has ended, unless using an item | `RaiseCommandLocked` |
| Control statuses permit the command type | `ControlStatusPrevented` or `CommandNotAvailable` |
| Caster is active when required by the command type | `NotActive` |
| Required target is valid | `MissingTarget` |
| Command slot is idle | `CommandSlotBusy` |
| Command's own recast has elapsed | `RecastNotReady` |
| Target is within configured range | Error specific to the range |
| Required MP or TP is available | Error specific to the resource |
| Command type is supported | `UnsupportedCommandType` |

Raise may target a friendly KO player. Second Wind always targets the caster
(`main_target` 31, no status required). Cure/Regen target a friendly alive
player (self included) via `valid_target` bits. Normal attack commands reject
friendly or defeated mob targets.

Range checks use the horizontal gap between the two bodies' surfaces (centre
distance less both body radii), minimum range, and height limits from the
registry specification for mob and player targets alike
(`|dY| <= height/2`). A zero range disables range
validation for that command. A zero minimum range never refuses. A self-targeted
command measures zero. Spells are measured again when their cast completes, for
players (`CanFinalizeBattleCommand`) and monster casters alike.

Body radius comes from the appearance model's client size record:
`radius = base x 0.1 x scale[SIZE slot] / 1000` (`battle/body_radius.h`).
Players without a record use 0.3 yalms, other actors 0.5. The client spaces
melee surface to surface, so every battle range, auto-attack reach, monster
stop ring and AoE shape is measured to the body's surface.

AoE circles and cones are horizontal, reach a candidate's body surface, and
share the `range_height / 2` band with targeting (a zero `range_height` leaves
height open).

A weaponskill requested from passive stance draws the weapon only once it is
admitted. A refused weaponskill leaves the weapon sheathed.

Magic checks MP before its nominal catalog TP and retains both quotes through
finalization. Nonzero Magic TP is paid once per command. A quoted zero leaves TP
untouched. The existing minimum TP lock applies, while weaponskill/ranged
SAVE_TP pricing remains separate. Weaponskills and ranged attacks check TP.
Own-class Archer Decoy at active levels 2-50 checks quoted MP. Other Ability
contexts have no MP gate. An Ability with a nonzero catalog TP cost, such as
Life Surge's 250, checks and pays that raw TP like Magic's TP quote. Items queue with no resource gate. Item use itself flows
through the client-command path (`ItemCommand.lua` -> `itemUse.dispatch` ->
`consumables`), which validates the package/slot stack, while battle-queue
Item entries have no catalog rows.

A recast refusal sends text 32544 and a busy command slot sends 32535. A
command whose catalog `recast_time` is 0 starts no cooldown unless a script
sets one.

An accepted request records the source, target, command type, command id,
queue time, and script name. Only an idle state machine accepts a new request.

Player spells, including job spells and songs, at active class levels 1-50
retain their raw catalog MP input and store one effective MP quote on the
queued request. The quote is `ceil(levelBase * rawMpCost / 1000)`:

| Caster level L | Level base |
|---|---|
| 1-10 | `100 + 10*L` |
| 11-20 | `200 + 20*(L-10)` |
| 21-30 | `400 + 40*(L-20)` |
| 31-40 | `800 + 70*(L-30)` |
| 41-50 | `1500 + 130*(L-40)` |

Cure's raw input 40 quotes 5 MP at level 1, 7 at level 6, 16 at level 20,
and 112 at level 50, including when equipped as an additional action.
A computed zero remains an explicit quote. Admission quotes
a combo follow-up spell at its normal cost; only a weaponskill or ranged skill
waives its TP.
It checks availability without paying. Resolution prepares supported Lua output once,
preflights it, and rechecks current MP and the valid actor, class, and
boundary context.
Finalization applies pending pool changes, then debits and publishes the quoted
amount once. A valid zero-effect completion finalizes. Lost context, insufficient
MP, and handler or preflight failure end the request without effects,
payment, or successful recast bookkeeping.

The Parsimony status (223233) and its numbers are declared on its row in
`data/status_effects.yaml` and read from the generated `kMpRules` table. A
caster holding it at admission pays `floor(quote / 2)`
MP for an attack spell (Magic with action type 2). Cure and status spells keep
their quote. A combo follow-up spell is halved like any attack spell. The request records the Parsimony
instance generation. On finalization the sum of the Lua damage amounts over all
targets, taken before damage reactions and counting a miss as 0, returns
`ceil(sum * 0.215)` MP (`* 1.25` at status tier 2, the Enhanced Parsimony trait
27323) once, clamped by the MP pool, with one MP_RECOVERED row (33007) on the
caster showing the computed amount. The granted instance is then removed (loss
text 30331) even when nothing returned. A replaced or expired instance returns
and removes nothing. An interrupted or cancelled cast keeps Parsimony and pays
no MP.

Own-class Archer Decoy uses the same level base and thousandths arithmetic
above with its raw MP input 100: 12 MP at level 2, 40 at level 20, and 280 at
level 50. Its active level supplies the price. Another saved class level does
not. Admission requires its level-2 unlock and acquired Archer level, captures
the quote, and pays nothing. Both finalization checks retain the valid
class/level/job/boundary and acquisition checks. Registry price changes do not
reprice an accepted request. Preparation, effects, one MP debit, pool
publication and successful recast use the same guarded command owner.
Below-unlock requests and changed or unaffordable finalizations grant no status
and pay nothing. The existing basic/Enhanced Decoy status choice and raw TP 0
remain unchanged. Cross-class and above-50 Decoy retain their unquoted resource
behavior.

Magic's TP quote is its raw catalog requirement, including zero. MP refusal
precedes TP refusal. Successful nonzero TP payment uses the existing AddTP
minimum lock after pending pool changes. A quoted zero skips AddTP. It does
not use the weaponskill fallback or SAVE_TP payment rule.

A weaponskill (or ranged attack) requested from passive stance auto-draws
first: the server publishes Active and holds resolution for the 750ms draw
presentation, so the result never lands while the draw animation owns the
model. Magic can cast and complete while remaining passive, without a draw
delay. Abilities and items keep the `NotActive` refusal from passive stance.

Engagement schedules the first player auto-attack at 75 percent of the
status-adjusted weapon delay, including when the weapon is already
drawn. Later swings use the full delay. Repeating engagement on an existing
target does not restart the timer.

Attack delay adds the signed `DELAY` modifier (59) to the weapon delay,
with a minimum of 1 ms, then applies Slow. Haste then multiplies the delay by
(100 - N) / 100 for an integer magnitude N from 1 to 99, never below 1 ms;
nothing currently applies the status. Mobs use their combat delay as
the base. Hundred Fists subtracts `floor(0.33 * weapon delay)` in milliseconds.

Combat resolves every 333 ms. Player commands, casts, auto-attacks and mob
combat AI use this clock. A due cast or swing resolves on the next combat
tick. Swings advance from their scheduled deadline so a 2500 ms weapon
uses 2331 or 2664 ms gaps, averaging 2500 ms over time. Only polling lag
under one combat tick, and under the swing delay, carries forward. A swing
held back longer restarts its delay, so it never lands two swings in one round.

## State transitions

[`battle_command_state_machine.h`](../../src/map/battle/battle_command_state_machine.h)
owns state and timing. Magic queues with the catalog `castTimeMs` (fallback
2500ms). Instant commands queue with zero. A runtime tick reports transition
events (`castCompleted`, `actionDue`, `recastBegan/Ended`) independently of
the final state, so one large jump still resolves exactly once.

| Transition | Resolution |
|---|---|
| Leave `Casting` | Finalize and resolve magic; finalized commands emit `spellUsed` |
| `Animating` to `Recasting` | Resolve weaponskill or ability |

Weaponskills emit `weaponskillUsed` and deduct TP. Abilities emit
`abilityUsed`. Magic is not resolved again after leaving `Casting`.

A player's Ability, Magic and Weaponskill results sit at least 1000 ms apart
(`kPlayerCommandResultFloorMs`), based on observed result spacing. The
window starts when a resolution sends its result or finalizes a guarded command.
One that cancels or refuses first starts none. A press inside the window waits
in the pending slot like a press during execution, and the next tick after the
window drains it. Per-command recasts and cast times still apply. Item and
Range keep their own animate time and the 1250 ms recast gate. The catalog
`animation_duration` column is not read.

Player magic clears `playerWork.castCommandClient` and
`playerWork.castEndClient` through the named `playerWork/castState` property
group when it completes, including a valid zero-effect result. Interruption
and cancellation clear the owned cast presentation and end the request.

Raise revives only after successful command finalization and only for the same
valid friendly KO target. A KO caster does not execute queued command work.

TP and MP changes use the runtime resource helpers. Their clamps and modifiers
remain canonical in the implementation.

Resolution also ships the charaWork recast pair (`maxCommandRecastTime` and
`commandSlot_recastTime`) for the hotbar slot the command was actually pressed
from, resolved by scanning the caster's hotbar for the matching command id.
Script changes to `recastTimeMs` set both the native cooldown and this
hotbar recast. Native admission keeps milliseconds, while the hotbar and
saved recast round up to whole seconds. Learned Swift Bloodbath (27202)
shortens Bloodbath's catalog recast from 60 to 45 s. Swift Necrogenesis
(27322) shortens Necrogenesis from 90 to 60 s. Fists of Wind multiplies a
weaponskill's script-adjusted recast by 0.8, rounded down to milliseconds.

## Player auto-attack admission

Each eligible swing validates the current target through `TargetFind`, then
checks current positions before dispatching Lua or applying swing effects.
Horizontal reach, surface to surface, is 5 yalms for normal weapons (the
melee weaponskill range in the client's command data), 6 for lances, and 20 for
bows, guns, long-range weapons, and throwing weapons. Farshot extends ranged
reach to 30. The equipped main-hand catalog ID supplies the category.

Effective reach adds both body radii and oriented core lengths. Core lengths
are zero. The maximum absolute height difference is 5 yalms. Auto-attack has no facing requirement and never turns
the player.

A refusal leaves the attack clock unchanged, so returning within reach can use
the elapsed delay.

Monster auto-attack measures the same way with a shorter reach: 2 yalms
surface to surface (`MobState::attackRange`), so a large model swings only
just past its own body. It keeps the 5-yalm height limit and is measured
from where the tick's movement step left the monster. Out of reach the swing stays ready and
lands as soon as the monster closes. A melee monster chases to both body radii
plus 0.5 yalms, and its move packet goes out on every combat tick.
Automatic ranged classification does not consume ammunition. Manual commands
retain their catalog range checks.

Light Shot and Heavy Shot require an owned bow and PACK-linked arrow instance.
Each finalized shot consumes one arrow, including miss and parry. Admission,
handler and inventory-save failures consume none. The final arrow is removed
with its equipment references in one transaction before results are published.
Heavy Shot retains its weaponskill TP cost. A player weaponskill adds the
equipped arrow's `weapon.ammo_virtual_damage_power` to the bow's weapon damage.
Auto-attacks and Light Shot use the bow alone.
Light Shot's recast uses the equipped bow's attack delay in milliseconds.
Its hotbar duration rounds up to whole seconds. A script recast override
retains precedence.

## Feedback

`SendBattleActionResult` selects a `CommandResult` packet by action count.

| Variant | Opcode | Capacity |
|---|---|---|
| `CommandResultX00` | `0x013C` | Animation only |
| `CommandResultX01` | `0x0139` | One action |
| `CommandResultX10` | `0x013A` | Up to ten actions |
| `CommandResultX18` | `0x013B` | Up to eighteen actions |

Larger action sets are split across packets. Attack commands normally use one
action row containing the completion animation and result. Commands without a
damage row use the variant with animation only.

Rejections that return an action row use the variant with one action. `NotActive`
uses a system message instead.

A rejection row whose target resolves to no actor carries the client's null
handle `0xE0000000`, because the client drops a line with an unresolved target
(`xivl-decomp:docs/resource/battle-log-line-path.md` BL-01). This is client
safety. The retail value is not known.

## Spell interruption

Damage landing at any point of a magic cast rolls the retail
interrupt rate: 1.25 per percent of max HP dealt, plus 0.12 per point the
attacker's level-implied skill exceeds the caster's magic skill, plus the
level-delta bonus and the +10 crit bonus when the landing blow crit,
minus spell-interrupt resistance, capped at 95 percent.
Attackers two or more levels down never interrupt unless notorious. A caster
holding Sanguine Rite at any tier is never interrupted by damage. Success
sends one row from the caster to itself carrying the spell id and animation
`0x7F000002` for players or `0x7F000063` for mobs. Players send text 30209.
Mob casters send text 0. The draw
is a deterministic hash of time, victim, and damage, since all chance
otherwise lives in Lua. Instant casts skip `Casting` and are never
interrupted. Per-school caster skill uses the attack magic potency bonus for
players and attack magic potency for mobs until the damage site carries the school.

A player magic cast also holds the caster's position. Stopped position
updates in the first 500 ms may move the anchor. Other movement
more than 0.2 from it in three dimensions interrupts with the same row. A
magic command with a cast time requested while moving waits up to 500 ms
for a stop before starting its cast bar. Continued movement refuses it with
30211. Instant spells, including those made instant by Presence of Mind,
may start while moving.

## Cast visuals

Queuing a magic command emits the client-facing absolute whole-second
deadline (`playerWork.castEndClient` + `castCommandClient` on the
`_getServerTime` clock, `playerWork/castState`) plus the chant substat and
the begin-casting row (text 30128), mirroring the mob cast path.
Authoritative scheduling (`castStartedAt` + `CastDurationMs`), local
`castTimeMs` metadata, the client deadline, and chant visuals stay separate.
The row animation ORs the catalog `cast_type` onto the cast base. The chant
follows the same `cast_type`, for players and mobs alike: motion 2 (THM/BLM)
sends 0x50 and motion 3 (CNJ/WHM) sends 0x60, as every retail cast in the
1.2x captures does. Motions never seen in a capture (8, ARC/BRD) send 0xF0.
A `setSubStatMode` during a cast or a skill readies resends the chant the
actor is holding, so the mode change doesn't drop it before the result. Instant
casts (`cast_time` 0) skip `Casting` and cannot be interrupted. Force-cast
uses the override if nonzero, otherwise the multiplier if nonzero, with no
additive stage. In practice: leave both at defaults
for retail timing. Set the override to a millisecond value to force every
spell to that cast time (useful for testing cast bars and interrupts), or
set the multiplier to scale all cast times proportionally (0.5 halves,
2.0 doubles). Instant spells ignore both knobs.

## Lua routing

Action scripts can declare `<object>.aoeOverride` with `trait`, `onCombo`,
`shape`, `origin`, `party` and `snapshot` fields. Native catalog loading loads
every present action script into the cache and reads its override once. An
absent script declares no override. A script load failure or invalid override
metadata refuses startup with the script path and reason. Metadata changes require a map restart.

`shape` and `origin` are required integers from `bahamut.aoeType` and
`bahamut.aoeOrigin`, matching the SQL `aoe_type` and `aoe_target` encodings.
`bahamut.aoeOrigin.TARGET` uses the primary target and `SELF` uses the caster.
Dimensions come from the action's SQL row. `trait` is an optional trait ID
defaulting to zero. `onCombo` and `party` are optional booleans defaulting to
false. At least one condition must be active, and every specified trait or
combo condition must hold. Combo state is frozen when the
request is admitted. `party` limits a caster-centered circle to current party
recipients. `snapshot` is an optional boolean defaulting to true, capturing the
origin at queue time. `snapshot = false` reads the origin when the effect resolves.
Target filtering and fan-out stay native.

Enhanced Rampart declares a party circle around the caster with
`snapshot = false`. Enhanced Flash II declares a circle around the target.
Quick Nock declares a single-target combo override.

Per-action behavior that the engine cannot infer from the SQL row is declared
in the leaf as top-level `<object>.<field> = <literal>` lines, where `<object>` is the local the leaf returns: `abilityObject` (abilities and gathering), `spellObject`, `weaponskillObject` or `mobskillObject`, with a matching `---@type` annotation from `scripts/specs/types/action_callbacks.lua`.
`python -m tools.codegen` reads them with the Command ID header and writes them
into the typed `BattleCommandSpec` in the `src/map/*.generated.inc` definition
files. A malformed or repeated line, a declaration inside a block or a long comment, and a misspelled field (a plain string, boolean or numeric literal assigned to an unknown `<object>.<name>`), a leaf whose local is not its family's name, and metadata declared on another family's name fail generation. An integer field accepts only a plain decimal from 1 to its bound. `0`, a sign, a decimal point or an out-of-range value fails generation. The C++ reads the typed
members and names no action id.

| Field | Value | Effect |
|---|---|---|
| `targetPolicy` | `"self"`, `"friendly"`, `"friendly_ko"`, `"hostile"` | Overrides the policy derived from `main_target` and `valid_target`. Second Wind is `"self"`, Cure, Regen and Benediction `"friendly"`, Raise `"friendly_ko"`. The declaration also serves a command whose `actions` row is absent. |
| `aoeRelation` | `"hostile"`, `"all_combatants"` | Whom a mob skill's circle strikes. Magitek Cannon strikes every combatant in it. |
| `areaConversion` | `true` | A held Sacred Prism turns the single-target spell into a 15-yalm area around its target and lengthens its cast by half. |
| `recastFollowsWeaponDelay` | `true` | The player recast is the equipped weapon's delay, not the catalog seconds. Light Shot. |
| `ownClassScaledMp` | `true` | MP follows the spell cost curve of the caster's own class level up to level 50, and the command is refused or unbound unless that class is main. Decoy. |
| `enmityCutMax` | integer 1 to 65535 | The command must record exactly one `enmityContainer.updateEnmity(caster, -amount)` on its selected hostile target, with `amount` no larger than this. The target's enmity toward the caster drops by `amount` and stops at zero; an absent entry is not created. A cut from a command without the field is dropped. Freeze. |
| `partyEnmity` | `true` | `addBaseEnmity` aimed at a player holder adds the amount (scaled by the caster's enmity medicine) to the caster on each living hostile mob whose list already holds that holder. Rampart. |
| `comboHalvesCast` | `true` | A combo follow-up casts in half the time. Fira and Firaga. |
| `manualShot` | `true` | The command needs the equipped bow and its arrows at cast and again at result. Light Shot and Heavy Shot. |
| `selfEnmityCut` | integer 1 to 65535 | The command removes this much of the caster's enmity from every living mob in scope that tracks the caster; an entry stops at zero. Chameleon and Elusive Jump. |
| `activationEnmity` | integer 1 to 65535 | The command adds this much flat enmity, split evenly across the mobs engaged with the caster. Hallowed Ground. |
| `hostileMobAtFoe` | `true` | Spells only. A hostile mob casts the leaf at its foe; players and allied mobs keep the row's target. Absorb ATK and Blizzara. |
| `hostileMobOnly` | `true` | Spells only, with no other field. Only a hostile mob takes the leaf, at its foe; players and allied mobs keep the generic path, and the magnitude generator leaves the row's potency alone. Bind. |

The two hostile-mob fields stay out of the shared `BattleCommandSpec`. The
generator lists their leaves in `kHostileMobRoutes` of `spell.generated.inc`,
which the mob casting paths read.

The battle command registry maps 136 player action scripts and three mob
skills from their Command ID headers. Player scripts may define
`onBattleCommand(source, target, command)`. A leaf that omits it gets a default
installed when the script loads that calls the startup-loaded
[`scripts/globals/actions.lua`](../../scripts/globals/actions.lua) runtime with
the leaf, source, target and command. Mob skill leaves get the same default for
`onMobBattleCommand`. A content module override of an omitted hook receives
that default as `super`.
The runtime seeds action parameters from the command metadata, runs Prepare,
Start, optional Combo and Positional, then the family finish callback. Every
callback except the finish one is optional: a script defines only the hooks it
uses, and a missing Prepare or Start behaves like one that returns 0. The
catalog stores positional bonuses as Front 1, Rear 2 and Flank 4. Dispatch
translates them to the hit-direction bits Lua compares (Front 1, Right 2,
Rear 4, Left 8), so a Flank row fires from either side and a Rear row from
behind. It
flushes results through the battle handles (`pushActionResult`,
`addBaseEnmity`, `addStatusEffect`, and container HP/MP actions). Shared class
and job mechanics live under `scripts/globals/class_utils/` and
`scripts/globals/job_utils/`. A leaf keeps its metadata lines and hooks and
delegates an ability's rule to a `use<Ability>` or `apply<Ability>` function in
the module of the class or job that owns it.

`scripts/globals/actions.lua` holds no ability, status or spell ids. A rule
that changes a shared calculation is registered by its owning module with
`bahamut.actionRules.begin(module)`, `add(stage, order, name, rule)` and
`commit()` from `scripts/globals/action_rules.lua`, and the adapter walks each
stage in ascending order. Orders are unique per stage across modules. A commit
replaces everything its module registered before, so a reload drops removed
rules, and a refused or failed load keeps the old set. An error in a rule
propagates. Reloading `actions` or `action_rules` with `reloadglobal` also
reloads the registered modules, in name order. Products start at 1 and sums
at 0, so an empty stage changes nothing. Stages:

| Stage | Rule receives | Returns |
|---|---|---|
| `sourceView` | source, command | replacement source view |
| `commandStart`, `playerCommandStart` | source, command, params, state, container, commandType (read once per stage) | nothing |
| `physicalAttackScale` | caster, command | factor |
| `forcedCrit` | caster, command | true for a guaranteed crit |
| `physicalMiss` | caster | nothing |
| `physicalHit` | caster, params | nothing |
| `enmity` | value, source, params | new value |
| `autoAttackEnmity` | source | factor |
| `magicBaseScale` | caster, command | factor |
| `magicAttackPower`, `healAmount`, `spellDamage` | value, caster, command | new value |
| `critRamp` | table `{read, spend}`; `read(caster)` | effect and rating; `spend(caster, effect, container)` consumes it |
| `statusAccuracy` | caster, command, params, expected | accuracy delta, or nil to pass |
| `statusChanceBonus` | caster, statusId | bonus |
| `statusMarker` | statusId | true to mark the status |

Owners: Marauder line (`job_utils/warrior.lua`) Mighty Strikes and Antagonize;
`class_utils/archer.lua` Raging Strike, Barrage and Quelling Strike;
`class_utils/lancer.lua` Keen Flurry, Blood for Blood and Power Surge;
`class_utils/gladiator.lua` Flash with Sentinel and the mob Blind bonus;
`class_utils/conjurer.lua` Shroud of Saints and Cleric Stance;
`class_utils/thaumaturge.lua` Dark Seal, Brink of Death, Excruciate, the Sleep
line accuracy and the Aspir and Absorb TP marker. A new rule goes in its
owner's module, never in the adapter.

A supported mapping owns the command's outcome: pushed rows ship as the
feedback rows and apply HP through `DamageMob` for mob targets and
as heals for player targets, suppressing the generic damage row even on
zero-effect or script failure. A Lua error never becomes generic damage.
Only script-less commands use the potency fallback. Generic status is
likewise suppressed when a supported handler owns it. Crit flags ride the
optional third `pushActionResult` argument into Critical wire effects and
the spell-interrupt bonus. A third argument of 2 or 3 instead marks a blocked
or parried mob swing. Commands
with no pushed rows (Provoke, stances, Raise) resolve visually with the
animation-only variant. Status identity and presentation stay distinct: the
`0x0179` row name labels the whole record, never individual SubStat nibbles. Self-targeted commands (`main_target` 31) retarget
to the caster at queue time, so HP-only self actions such as Second Wind
heal instead of hitting the lock.

Second Wind heals along a piecewise-linear level curve fitted to captures:
Lv26 200, Lv27 209, Lv30 241 and Lv50 580, linear between those anchors and
held at 580 above Lv50. Lv6, the learn level, anchors at 60, linear up
to Lv26 and held at 60 below Lv6. The caster rolls a uniform 0.974-1.026 variance
on the curve value, a Pugilist adds INT / 2, and Enhanced Second Wind
multiplies the result by 1.25. The final amount rounds to the nearest HP.

A heal row gives the healer 0.6 enmity per HP actually restored, split
evenly across the living mobs whose enmity lists hold the healer or the
recipient. Overcure adds nothing, and absorb rows such as Drain add none.
Damage enmity is the HP removed. Antagonize scales both by 1.5, or 1.65 at
tier 2. Sentinel multiplies damage enmity and Flash's fixed enmity by 1.2,
stacking multiplicatively with Antagonize. Native scales are declared on the
status rows in `data/status_effects.yaml` and read from the generated
`kEnmityRules` table: Antagonize, Shroud of Saints (0.5) and Sentinel (damage
only) carry `enmity_scale`, Warmonger and Sonorous Blast carry
`enmity_magnitude_sign`.

Provoke, Flash and Rampart add fixed enmity: 550, 380 and 190 at every
level. The values do not decay.

Hallowed Ground divides 1140 enmity among
living mobs within 50 yalms whose enmity lists hold the caster, in the same
zone and instance. Each mob receives the integer share.
After an enmity increase or reduction, each stored entry on a mob's enmity
list is capped at the lowest stored entry plus 27000. A single entry has no
spread cap.

Prepare runs at resolution. A command is a combo when the previous weaponskill,
ranged skill or spell names it as a follow-up and resolved at most 12 s earlier.
Only weaponskills, ranged skills and spells touch the chain.
Abilities and items leave it alone. A step with a follow-up applies Combo
(223205) for that window when it landed at least one hit and is either step 1
or a valid follow-up. Any other weaponskill, ranged skill or spell removes
Combo with loss text 30331, so a missed opener or a cold step 2 opens
nothing. A valid weaponskill or ranged-skill follow-up costs no TP, at
admission and at payment, and an ineligible skill pays in full. A spell
follow-up pays its normal TP and MP quote. The published
`comboCostBonusRate` is 1 when a follow-up is a weaponskill or ranged skill and
0 otherwise, so the client shows a spell follow-up at its full cost.

HP absorb emits a drain heal row. MP and TP absorb have no established
message packet contract. Mob status writes emit a `0x0179` snapshot on the
command channel. Player status changes reach the party roster, with nearby
visibility scoping unknown. Area commands use `TargetFind` for circles,
cones, and oriented boxes. Player and mob areas keep the primary target
when present, then the nearest actors to the area center, up to eight
targets. Equal distances sort by actor ID. Boxes use the catalog minimum
and maximum forward distances, width, height, and rotation. A zero height
leaves the vertical span unrestricted. The telegraph origin stays at its
queued position when the target moves during
the cast.

Blizzara (27309) hits enemies in a circle of radius 8 around the caster and
needs no selected target. A mob casts it at a foe within 8. Protect (27351)
reaches only party members around its target.

Curaga and Protect, including the mob Protect rows (29015 to 29017) and the
Curaga rows 29046 and 29047, use an area radius of 20. Fire (27310), Flare
(27318), Swiftsong and the archer Wide Volley use an area radius of 5. These
are ruled values: the client command sheet declares an effect range of 8 for
Curaga, Protect, Swiftsong, Fire and the archer Wide Volley, 5 for the mob
Protect rows and 0 for Flare
(`xivl-client-data:derived/command_battle_params.csv`).

Ballad of Magi, Paeon of War, Minuet of Rigor and Battle Voice use an area
radius of 8, the range the client command sheet declares for the self-centred
songs and Battle Voice.

Shell, Shell II, Shell III, Wide Volley (mob) and Wide Volley II (mob) use an
area radius of 5, the effect range the client command sheet declares for them
(`xivl-client-data:derived/command_battle_params.csv`).

The mob Fire, Burn and Flare rows (28932, 28934, 28935, 28962, 28964, 28986 and
28987) use the sheet effect range of 5.

An empty script name keeps its type fallback in
[`lua_battle_command.cpp`](../../src/map/lua/lua_battle_command.cpp). The
fallback file is `default.lua` across action families.
Shared weaponskill, magic, and ability helpers live under
[`scripts/globals/`](../../scripts/globals/).

Traits share command acquisition: `hasTrait` reads the caster's acquired
command set, so a learned trait id satisfies the hook checks. Flat stat
traits follow [Actor resources](actor-resources.md#stat-traits). Modifier
reads flow through `getMod` on the session store. A player's STR, VIT, DEX,
INT, MND, PIE, accuracy and healing, enhancing, and enfeebling magic potencies
also include the character parameter projection, which already holds attribute
medicine. `getMod(DELAY)` includes the equipped weapon delay. `addMod` and
`subtractMod` record `setMod` against the current value. Player commands and
auto-attacks dispatch the attacker's STR, displayed attack, DEX and main-hand
delay alongside the existing accuracy and magic inputs.

## Ability scripts

Fists of Fire raises Attack and Fists of Earth raises Defense by 20 percent,
or 25 percent at tier 2. Their stat layers are defined in
[Actor resources](actor-resources.md#hp-and-mp). Fire, Wind, and Earth
stances make auto-attacks use the matching element and the mob's affinity.
Each stance spends 28 MP every 3 s, reduced to 25 MP with Temple Cyclas in
the body slot. A tick with insufficient MP removes the stance.

Battle Voice grants HP Boost to each affected target for 60 s. Its Battle
Voice status applies only to the bard for 30 s. HP Boost's maximum and gain heal
follow [Actor resources](actor-resources.md#hp-and-mp).

Antagonize (27187) puts Antagonize (223251) on the caster for 15 s, at tier
2 when Fighter's Burgeonet is in the head slot. While it holds, fixed script
enmity from the holder's actions, such as Provoke's, scales by 1.5, or 1.65 at
tier 2. Native damage and heal enmity scale the same way.

Mighty Strikes (27189) puts Mighty Strikes (223252) on the caster for 15 s.
While it holds, a Marauder-class holder's physical script hits and auto-attacks
crit without a crit roll once they hit. The class stands for its axes.

Power Surge (27261) puts Power Surge I (223212) on the caster for 60 s. Each
stage lowers Defense by 158 and raises Attack: Power Surge I, II (223213) and
III (223214) add 115, 231 and 346, or 126, 254 and 380 with Enhanced Power
Surge (the bonus times 1.1, rounded down). Each weaponskill or Jump the
holder uses refreshes the status to 60 s. The fourth such action under stage I
replaces it with stage II, and the tenth under stage II replaces it with stage
III. Stage III only refreshes. Counts start at zero when a stage is gained, and
an area weaponskill counts once. Using the ability while any stage is held ends
it. Power Surge and Life Surge exclude each other, and Dread Spike consumes a
held surge.

Quelling Strike (27221) puts
Quelling Strike (223104) on the caster for 30 s, carrying 300 as its magnitude,
or 450 with Enhanced Quelling Strike. A player holder's next auto-attack or
weaponskill, whichever comes first, scales its enmity by 0.8 in
`class_utils/archer.lua`. The native command flow then adds the magnitude to
TP and ends the status. A weaponskill adds it in the same payment as its cost,
once per command and hit or miss, clamped to the TP cap once. An auto-attack
adds it only if a swing lands. A miss still uses the status up, and a spell or
ability leaves it. Using the ability while Raging Strike (223221) is held ends
Raging Strike and adds 100 TP for each of its stacks. Mobs are unaffected.

Presence of Mind (27344, and the common ability row 26529) puts Presence of
Mind (223116) on the caster for 30 s. The holder's next spell casts instantly
with no recast, then the status is consumed. An ability leaves it in place.

Resonance (27301) puts Resonance (223230) on the caster. The holder's next
spell reaches its target at 1.25 times its range and range height, checked at
admission and again when the cast finishes. The area around the target is
unchanged. The status is consumed only when that spell finishes.
An interrupted or cancelled cast keeps it, and an ability leaves it in place.

Divine Veil (27147) puts Divine Veil (223248) on the caster. When another
player's Cure or Cura heals the holder, every party member within 8 yalms of
the holder, the holder included, gains Divine Regen (223264) for 30 s. A solo
holder counts as a party of one. Its magnitude is 85, or 113 at tier 2 from
the Gallant Cuisses. Divine Veil is not consumed.

Refill (27258) and the arrow stock row (22310) resolve with their animation
and a single 0 result row. Neither restocks arrows, which are owned PACK items
that manual shots consume, and neither applies a status or adds enmity.

Spinning Heel (27107) removes Hundred Fists (223244) from the caster and puts
Spinning Heel (223245) on it for 20 s. Hundred Fists removes Spinning Heel the
same way, so the two never run together.
While it holds, the modifier HIT_COUNT (119) is one higher and each auto-attack
swings `1 + HIT_COUNT` times, rolling every hit on its own. Each hit is a
result row with its own hit number. The reduced auto-attack damage the client
text mentions has no published size and is not applied.

Stone Throw (22114) is a physical hit for its row potency of 50, the client
magnitude, through the hit, variance, defense and crit path with that flat
amount. A miss pushes 0.
Every Disciple of the Hand and Land holds it from level 1, as a command of
their own class rather than an additional action, and character creation
places it on the action bar after the class's other starting commands.

Sleepga (27317) resolves like Sleep on each target in its radius-8 circle: a
magic resist roll, then Sleep (228001) for 60 s at the row's 0.9 chance.

## Death, Raise, and Return

Lethal damage moves the session to KO, plays the dead actor state, and arms
the 60-second death timer. KO persists when the timer drains: the corpse
waits for a Raise or a release, and KO sessions cannot cast, engage, or
auto-attack.

Slain mobs hold the corpse for 19 seconds (450-frame collapse/death
pose plus 30-frame fade at 30fps, with collapse grace) before the
RemoveActor despawn. The killing blow's own action row and the dead-state
trio carry the visuals, and ambient respawn schedules from removal.

Raise revives in place at the penalized maximum HP with cleared incoming mob
enmity and the raise animation. Raise and the Tonic in-place raise preserve TP and clamp retained
MP to the resulting maximum. The Tonic restores HP to the maximum after
the penalty and projects the resulting stats before publishing revival.
The Raise leaf offers the revival to its KO target with
`target:offerRaise(suppressPenalty)` once the cast lands, and passes whether
the caster holds the Enhanced Raise trait. The Weakness and Brink of Death
aftermath follows `src/map/battle/raise.h`: plain Raise applies Weakness,
a second Raise while weakened progresses to Brink of Death, and a suppressed
offer applies no penalty. Raise is the only revival spell.

Weakness reduces maximum HP and MP by 25 percent. Brink of Death reduces
those pools, Attack, Defense, all four magic potencies, and elemental
resistances by half. The rounding and shared stat bases are defined in
[Actor resources](actor-resources.md#hp-and-mp).
After the Raise spell revives a player, a 7 s action lock prevents commands
and auto-attacks. Items are exempt. A refused command uses text 32708.
Return clears the lock.

Return releases the corpse to its homepoint through the same revive path
with the warp-home option. It restores HP and MP to their maximums and keeps
TP. KO and Return each wear every equipped item by 5 percent of its catalog
maximum durability, rounded up and clamped at zero remaining condition.
Levels 1-9 lose nothing. Levels 10-19 halve the loss. Modifier 56,
`REDUCED_DURABILITY_LOSS`, reduces the percentage before rounding.
The normal item wear update publishes and saves the new condition.
Gear that reaches zero condition stops contributing stats. The
player-initiated KO dialog has no captured
packet contract. The offer props and the accept/refuse reply are
uncaptured, so revival resolves immediately. Releases run
through `!return` (permission 0: usable
by every KO'd player, `player:returnHome()`) and rescues through `!raise`
(`target:raise()`, in place). The Raise spell itself resolves through the
normal battle-command pipeline above.

## Mob command data

Foul Bite is client command 23144, a melee, single-target
`MobAttackWeaponSkill`. Its catalog row uses range height 10 and range
width 2 from the exact client subclass profile. See the
command parameters (xivl-client-data:derived/command_battle_params.csv)
and subclass profile (xivl-client-scripts:manifests/monster_attack_weapon_skill_profiles.json).

Haughtpox uses the two Bomb Toss records and Firecracker Shower as circular
attacks. The
battle-command evidence map (xivl-captures:studies/historical-battlecommand-workbook/derived/evidence-map.md)
owns the command-shape evidence for those catalog rows.

A mob skill with a windup and a nonzero `cast_type` readies before it
resolves. The mob sends `SetActorSubStat` (`0x0144`) with its chant, then a
`CommandResultX01` (`0x0139`) to itself: animation `0x6F000000 | cast_type`,
the skill's command id, text 30127 "readies", effect 1. The chant goes back to
0 just before the skill's result, or when the skill is cancelled. The chant
follows the readies motion: 11 to 16 send `(26 - cast_type) << 4`, so 0xF0 for
motion 11 down to 0xA0 for motion 16. The windup is `cast_time` for a
skill-list pick and the script's windup for `useSkillAt`. A `cast_type` of 0
winds up silently.

Evidence: retail capture `ifrit_fight.xiv` (client 1.23b, XIV_MON), Ifrit's
Eruption, Incinerate, Vulcan Burst, Radiant Plume and Hellfire. Every readies
used this shape with its own motion and chant (motions 13, 12, 11, 15, 16 with
chants 0xD0, 0xE0, 0xF0, 0xB0, 0xA0). Motion 14 with chant 0xC0 is only seen in
an earlier client's capture.

Mob weapon skills resolve their per-ID script path when one is registered.
Other mob skills use `actions/mobskills/default`, which applies the current
mob physical damage calculation. Supported shared spells run their spell
callback with native actor-context validation. Unscripted mob spells
retain native scaled damage or healing.

Cure-family mob spells heal mob allies and fizzle when aimed at a player.
An allied mob picking a healing spell from its list targets the in-range
friendly mob, itself included, with the lowest HP fraction below half, and the
lower actor id breaks a tie. A hostile mob heals the same way, but only itself,
a living member of its own claim group, or a mob linked into its fight. A
friendly spell that applies a status, such as Stoneskin, goes on the caster
while that status is not already up. A mob has no magic potency of its own:
its Cure heals and its Stoneskin shields as a Conjurer of its level, and a
hostile list caster's area spell reaches up to eight foes around its target.

A hostile mob, notorious monsters included, casts from any seeded spell list
at any level. The one behavior-declared caster is the Thaumaturge in
`scripts/data/mob_behaviors.lua`. It uses its own spell list on its own
casting path. Hostile mobs may cast the class spells named in `HOSTILE_MOB_SPELLS` of
`tools/codegen/build_action_definitions.py`, which cover the seeded lists 1
to 6, and every class-zero spell with a Lua leaf. A list entry that is not a
spell, such as a mob skill id in a notorious monster's list, never casts.
Blizzara and Absorb ATK, ACC and EVA in those lists declare `hostileMobAtFoe` on
their shared leaves. Their other spells declare `hostileMobOnly`, so players keep
the generic path and the row's potency, and the mob leaves of Fire II,
Blizzard II, Thunder II and Shadowsear scale that potency to the client
magnitude. Either field aims a hostile mob's cast at its foe, which the rows
with `main_target` 31 need. The mob leaves of Burn II, Frost II and Shock II
add their damage-over-time status to the hit, and Scourge II lowers magic
resistance without damage. The map server refuses to start when a pool names
a spell list that is not seeded. An allied mob from level 1 to 50 casts from
any seeded spell list at hostile targets, and fights in melee once it can
afford no spell on the list.

## Registry and defaults

[`battle_command_registry.cpp`](../../src/map/battle/battle_command_registry.cpp)
owns supported script mappings and standalone fallback registrations. The SQL
catalog replaces fallback metadata during production init while keeping
those script mappings. Equipped weapon family selects weaponskills. A soul
crystal changes the job without changing that weapon family.

Registry fields override runtime defaults. Default timing, animation, resource,
and potency behavior lives in `map_runtime_battle.cpp`,
[`battle_command_state_machine.cpp`](../../src/map/battle/battle_command_state_machine.cpp),
and [`settings/default/main.lua`](../../settings/default/main.lua).

Implementation defaults are not retail evidence.

## Scope

This path accepts magic, weaponskills, abilities, ranged attacks, and items.
Notorious monsters use the hard empirical profile and `NM_*` adjustments.
Both ambient and content spawns resolve notoriety from the shared profile
or its actor class path. See [mob population](mob-population.md) for the
applied model and its evidence limits. Effects triggered by hits beyond spikes/counter retaliation, crafting,
gathering, and complete damage or healing formulas are separate contracts.
Combo projection, positional gating, telegraphed AoE fan-out, and party
status fan-out are implemented. A caster in the holder's party gets the
holder's status packets once. Per-school interrupt skill, duration/magnitude status refresh fan-out, and the
ItemState use path remain follow-ups.

## Active and passive mode

Weapon draw and sheathe are a separate `EventStart` flow, not a battle
command: `ActivateCommand` (`/Command/Game/ActivateCommand`) is a
`commandForced` owner, not a registered command id. The client fires static
actor 0xA0F05209 (id 21001, Active Mode) only from its own main state 0, and
0xA0F0520A (id 21002, Passive Mode) only from its own main state 2, so the
request always matches the client's belief. `player:setBattleMode` accepts
the owner's actor id or the bare command id and honours the request
regardless of what the server's own `actorState` currently holds.

The reply is `SetActorState` (`0x0134`, main state 2 or 0, sub state 0)
followed by `CommandResultX01` (`0x0139`, animation `0x7C000062`, command id
echoing the pressed command, one self-hit row: target the player, amount 0,
effectId 1, param 0, hitNum 1), then `EndEvent`. No `CommandResultX00`
precedes it. A Passive Mode request or server-side disengage abandons any
in-flight battle command and clears the attack target.

Evidence: xivl-captures:derived/payload_samples.json capture
battle_mode_passive_mode.pcapng, xivl-client-data:derived/command_battle_params.csv.

## Setting actions

Actions & Traits set/move/remove is also a `commandForced` `EventStart`, not
a registered command: static actor 0xA0F02EEA (id 12010,
`/Command/EquipAbilityCommand`) with Lua params `(slot, commandId)`. `slot`
1-30 is a 1-based hotbar slot, 0 means the first open slot. `commandId` 0
requests removal from that slot. `scripts/commands/client/EquipAbilityCommand.lua`
passes the raw pair to one `player:equipAbility(widgetSlot, commandId)`
operation. The map validates the active class, command unlock, and slot,
then atomically persists and projects the resulting class-specific hotbar.

The 30 visible slots determine the Additional Actions count. Each foreign-class
slot counts, including duplicate IDs in saved rows. A non-job class has
capacity 1 below level 10, then `min(2 + floor((level - 10) / 5), 10)`. Standard jobs
have capacity 3 below level 40, 4 at levels 40-49, and 5 from level 50.
Placement checks the resulting layout, so a replacement at capacity or a move
does not require an extra slot. Existing excess layouts are retained. A change
cannot increase an already excessive count, and loading never deletes saved
rows to meet capacity.

Additional actions require their source-class level, a visible equipped slot,
the catalog's discipline or weapon-class mask, and a supported source class
for the active standard job. Compatibility bytes follow the same eligibility
at login, placement, level acquisition and class/job transitions. Job-owned actions
cannot serve as additional actions. Catalog membership and acquisition flags
do not alone establish additional-action execution permission.

Class changes prepare missing native actions in the lowest free visible slots
and preserve saved manual placements and unexpired recasts. The class or
equipment transition and new hotbar rows save together before publication.
The Synthesize starter command is present only for crafting classes, at login
and after a class change.

Actions of the current class or job stay equipped. They may move or swap,
but cannot be removed or overwritten by a new action. The retail widget
registers placement confirmation for Additional Actions. Its current-class
and job icons only expose selection and details. See the
retail binding and removal policy (xivl-client-scripts:docs/action-bar-placement.md).

Removing an Additional Action clears its slot without sending an acquisition
update. Acquisition state is independent of hotbar occupancy: the retail
removal path changes neither acquisition array, and the relevant action-list
checks do not read `commandAcquired`. The retained capture shows a move and
move back, with no acquisition writes. A pure-removal reply remains uncaptured.
See the retail acquisition analysis (xivl-client-scripts:docs/action-bar-placement.md).

Equipping a command already on the bar moves it instead of duplicating it:
the target slot's occupant, if any, takes the vacated slot, and each entry
keeps its own recast timer. Equipping the same command back into its own
slot is a plain overwrite.

The reply to a successful set or remove is the `charaWork/command` and
`charaWork/commandDetailForSelf` property writes (two per touched slot, the
vacated slot first on a move), then a `GameMessageWithActor` (`0x0157`
family) from WorldMaster (`0x5FF80001`) with `int32` params `(slot,
commandId)` (text id 30603 for a set, 30604 for a remove), then
`CommandResultX01` (`0x0139`, animation `0x7C000062`, command id 12010, one
self-hit row: target the player, amount 0, effectId 1, param 0, hitNum 1),
then `EndEvent`.

Gates, all message-only (no property writes, no ack):

| Text id | Case |
|---|---|
| 30716 | Remove: the slot is already empty |
| 30719 | First-open placement: the command is already on the bar |
| 30720 | First-open placement: no open slot |
| 30742 | Set: not yet acquired at the action's own class or job level |
| 30745 | Remove or replace: the occupant belongs to the current class or job |

Evidence: xivl-captures:derived/payload_samples.json (the 0x0159 and 0x0139
bytes for action_and_traits.pcapng) and xivl-captures:derived/sequences.json
(perCapture action_and_traits.pcapng collapsed indices 43-49 and 57-63 for
the ordering). 30604's param shape is inferred from 30603's, not
independently captured. The gate text ids come from `data/game_messages.yaml`.
