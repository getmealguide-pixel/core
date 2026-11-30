/*
* This program is free software; you can redistribute it and/or modify
* it under the terms of the GNU General Public License as published by
* the Free Software Foundation; either version 2 of the License, or
* (at your option) any later version.
*
* This program is distributed in the hope that it will be useful,
* but WITHOUT ANY WARRANTY; without even the implied warranty of
* MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
* GNU General Public License for more details.
*
* You should have received a copy of the GNU General Public License
* along with this program; if not, write to the Free Software
* Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
*/

#ifndef MANGOS_PARTYBOTAI_H
#define MANGOS_PARTYBOTAI_H

#include "CombatBotBaseAI.h"
#include <deque>
#include "Group.h"
#include "ObjectAccessor.h"

// 26 fight report: what kept a bot from its role duty on its last think tick (each early return of
// UpdateAI sets one). Order of UpdateAI = brain priority (survival > encounter > commands > role duty).
enum PartyBotBlock : uint8
{
    PB_BLOCK_NONE,
    PB_BLOCK_ORB,          // Razorgore orb job
    PB_BLOCK_LEADER_AWAY,  // leader in a battleground or on a taxi
    PB_BLOCK_SURVIVAL,     // potion, healthstone, mana gem, bandage
    PB_BLOCK_CONSUMES,     // flask
    PB_BLOCK_FIRE,         // walks out of ground fire
    PB_BLOCK_KITE,
    PB_BLOCK_SPOT_PULL,
    PB_BLOCK_THREAT_CAP,   // damage dealer holds back (threat cap, boss not on a tank)
    PB_BLOCK_AUTOREPEAT,   // wand or gun running (not hunters)
    PB_BLOCK_DEVICE,
    PB_BLOCK_CAMP,
    PB_BLOCK_STEALTH,
    PB_BLOCK_RANGED_PULL,
    PB_BLOCK_PULL_WAIT,
    PB_BLOCK_GRAB,         // tank runs out for a boss on a non-tank
    PB_BLOCK_SPOT_WALK,    // walks back to its spot
    PB_BLOCK_OT_WAIT,      // off-tank waits for the main tank's threat
    PB_BLOCK_OT_HOLD,      // off-tank holds under the holding tank's threat
    PB_BLOCK_EAT_DRINK,
    PB_BLOCK_BUFFING,      // out of combat: buffs / a cast while the group fights
    PB_BLOCK_HIDE,         // 27: out of the boss's sight until its stacking debuff is gone (Firemaw)
    PB_BLOCK_THAD_SLIDE,   // 38: Thaddius: Magnetic Pull / jump down (server slide)
    PB_BLOCK_THAD_HOLD,    // 38: Thaddius: its add at the hold %, the other add not yet
    PB_BLOCK_CTHUN_GLARE,  // 39: C'Thun: walks out of the Dark Glare's way
    PB_BLOCK_CTHUN_RUSH,   // 39: C'Thun: waits its turn in the staggered rush
    PB_BLOCK_CTHUN_STOMACH, // 39: C'Thun phase 2: grabbed by the Mouth Tentacle / walks to the stomach exit / thrown out
    PB_BLOCK_COUNT
};

// 26 fight report: where a bot's fight time went (one bucket per tick).
enum PartyBotFightState : uint8
{
    PB_FS_CAST,       // a cast or channel runs
    PB_FS_BLOCKED,    // a PartyBotBlock reason
    PB_FS_GCD,        // global cooldown after its last spell
    PB_FS_SWING,      // only auto-attack / auto shot running
    PB_FS_MOVE,       // running (chase, follow, spot)
    PB_FS_IDLE,       // nothing at all
    PB_FS_DEAD,
    PB_FS_NO_CONTROL, // stunned, feared, charmed
    PB_FS_COUNT
};

struct PartyBotFightStats
{
    uint32 fightId = 0;                  // raid fight these numbers belong to
    uint32 startMs = 0;                  // raid fight start (ms)
    uint32 joinedAfterMs = 0;            // counted from this long after the fight start
    uint32 lastTickMs = 0;
    uint8 tankSlot = 0;                  // last slot held alive in the fight (PB_TANK_SLOT_NONE = 0)
    uint32 stateMs[PB_FS_COUNT] = {};
    uint32 blockMs[PB_BLOCK_COUNT] = {};
    uint8 lastState = 0, lastBlock = 0;   // 2026-11-17 fight recording: what the bot did at the last tick
    std::map<uint32, uint32> casts;      // spell id -> casts started
    uint32 cancels = 0;                  // own casts the bot stopped (heal target full, threat hold)
    uint32 targetSwitches = 0;
    ObjectGuid lastVictimGuid;
    bool oom = false;                    // below PB_FIGHT_OOM_PCT mana now
    uint32 oomCount = 0;
    uint32 oomFirstMs = 0;               // ms after the fight start
    uint32 oomMs = 0;
    uint32 lastMana = 0;
    uint64 damage = 0;                   // effective (no overkill), own
    uint64 petDamage = 0;                // pet, totem, possessed creature
    uint64 heal = 0;                     // effective (27: HoT ticks and priest shield absorbs included)
    uint64 overheal = 0;
    uint64 absorb = 0;                   // 27: part of heal prevented by priest shields
    std::map<std::string, std::pair<uint64, uint64>> healBySpell; // 27: spell name -> effective, overheal
    uint64 healTanks = 0;                // 27: effective healing on tank-slot players
    uint64 overhealTanks = 0;
    uint64 manaSpent = 0;
    std::vector<std::string> deaths;     // "m:ss killer (last hit)"
    std::map<std::string, uint64> taken; // damage taken by spell name ("melee"), no overkill
};

// How the follow layer follows the leader.
enum PartyBotFollowMode : uint8
{
    PB_FOLLOW_LOOSE,   // spread out 3-6 yd around the leader
    PB_FOLLOW_ARRIVE,  // run to the leader and stack; turns loose once the leader moves
    PB_FOLLOW_STACKED, // "toggle": stay stacked on the leader all the time
};

// Area spells of damage dealers (.partybot aoe auto|on|off).
enum PartyBotAoEMode : uint8
{
    PB_AOE_AUTO,   // packs of PartyBot.AutoAoE.MinTargets+, never near crowd control
    PB_AOE_FORCED, // "on": any pack size, also near crowd control; back to auto after the fight
    PB_AOE_OFF,    // no damaging area spells
};

// Tank slots: main tank and numbered off-tanks. Everyone else has PB_TANK_SLOT_NONE.
enum PartyBotTankSlot : uint8
{
    PB_TANK_SLOT_NONE = 0,
    PB_TANK_SLOT_MT   = 1,
    PB_TANK_SLOT_OT1  = 2,  // OTn = PB_TANK_SLOT_OT1 + n - 1
    PB_TANK_SLOT_MAX  = 11, // OT1..OT9
};

typedef std::map<ObjectGuid, uint8> PartyBotTankSlotMap;

// F6: enemy ground fire near a bot: burning already (dynamic object) or about to land (cast).
struct PartyBotGroundDanger
{
    float x, y, z, radius;
    uint32 timeLeft;         // ms: until it lands (landing) or burns out
    std::string spellName;
    bool landing;
};

// F3 kite steps: take the boss, run the path out, wait at its end, Feign Death, run back.
enum PartyBotKitePhase : uint8
{
    PB_KITE_NONE,
    PB_KITE_TAKE,
    PB_KITE_OUT,
    PB_KITE_END,
    PB_KITE_FEIGN,
    PB_KITE_BACK,
    PB_KITE_RETURN,          // back at the path start: walk to the spot the kiter stood on at the pull
};

// 20a saved spots: named positions per map (spots_map<id>.txt in the server folder). "staging" is
// where the raid waits; every other spot is a place the raid walks to from staging.
#define PB_SPELL_DISARM_TRAP 1842
#define PB_STAGING_SPOT "staging"
#define PB_PULL_SPOT "pull"                      // hunter pull spot (.partybot hunterpull)
#define PB_SPOT_FLOOR_TOLERANCE 3.0f             // spot ground this far above/below staging = other floor

#define PB_SPOT_CLOSE_SPACING 2.0f               // 23a close style: bots this far apart around the spot

// 23a how the bots of one spot stand: stacked on it, close around it, or spread = one bot per point
// the leader ran (.partybot spot run), a point list shared by the spots of its group ("healer+ranged").
enum PartyBotSpotStyle : uint8 { PB_SPOT_STACKED, PB_SPOT_CLOSE, PB_SPOT_SPREAD };

struct PartyBotSpotPoint
{
    float x, y, z;
};

struct PartyBotSpot
{
    std::string name;
    float x, y, z;
    PartyBotSpotStyle style = PB_SPOT_STACKED;
    std::string group;                           // spread: the spot names sharing the points, "+" joined
    float yards = 0.0f;                          // spread: minimum distance between the recorded points
    std::vector<PartyBotSpotPoint> points;       // spread: one per bot, in the group's bot order
};

// 20a devices: disarmable traps (Disarm Trap lock, a trap spell) that reach a saved spot or the
// straight walk from staging to a spot.
struct PartyBotDevice
{
    ObjectGuid guid;
    uint32 dbGuid;
    float x, y, z, radius;
    bool up;                  // spawned and armed
    std::vector<std::string> reaches; // spot names and "staging>spot" walks it reaches
    float stagingDistance;    // sweep order: nearest to staging first (trap 1)
};

// Task 22 boss profiles: one plain text file per boss in the server folder, bosses\<map>_<name>.txt
// (user-editable). The leader's active profile replaces the map's spots and the global threat cap.
enum PartyBotBossPull : uint8
{
    PB_BOSS_PULL_NONE,                    // .partybot boss go runs the opening only
    PB_BOSS_PULL_TANK,                    // tank pull from the "pull" spot (tankpull), others wait the timer
    PB_BOSS_PULL_HOSTILE,                 // event boss: tanks on their spots, timer starts when he fights
};
enum PartyBotThreatMode : uint8
{
    PB_THREAT_CAP,                        // stop% / start% of the best backup tank, hold while he is off a tank
    PB_THREAT_OFFTANK,                    // only hold while the boss is off a tank (or not in its melee)
    PB_THREAT_OFF,
};
enum PartyBotGearSwap : uint8
{
    PB_GEAR_SWAP_NONE,
    PB_GEAR_SWAP_ONYXIA,                  // Onyxia Scale Cloak only
    PB_GEAR_SWAP_FR,                      // every slot: the owned piece with the most fire resistance
    PB_GEAR_SWAP_NR,                      // 30 GL3: the role's nature resistance pieces (tanks heavy, a few for melee/shaman)
    PB_GEAR_SWAP_SR,                      // 30 GL3: warlocks' shadow resistance set (Twins Vek'lor tanks)
    PB_GEAR_SWAP_FROSTR,                  // 33 GL5: frost resistance sets (Sapphiron); "fr" stays FIRE resistance
    PB_GEAR_SWAP_4HM,                     // 33 GL4+: fury warriors' tank set (Four Horsemen secondary tanks)
};
inline char const* GetGearSwapName(PartyBotGearSwap swap)
{
    switch (swap)
    {
        case PB_GEAR_SWAP_ONYXIA: return "onyxia";
        case PB_GEAR_SWAP_FR:     return "fr";
        case PB_GEAR_SWAP_NR:     return "nr";
        case PB_GEAR_SWAP_SR:     return "sr";
        case PB_GEAR_SWAP_FROSTR: return "frostr";
        case PB_GEAR_SWAP_4HM:    return "4hm";
        default:                  return "none";
    }
}

#define PB_CAST_HIDE_CASTING "breath cast" // 2026-11-17 CastHideDue: the boss casts a hidecast spell now
#define PB_SPELL_SUMMON_FELHUNTER 691     // 2026-11-17 plan line dispel: warlocks bring the felhunter
#define PB_NPC_FELHUNTER 417
#define PB_SPELL_SUMMON_IMP 688           // 2026-11-21 user: warlocks default to the Imp (Blood Pact)
#define PB_NPC_IMP 416
enum { PB_LEVER_JOB_NONE = 0, PB_LEVER_JOB_WALK = 1, PB_LEVER_JOB_WAIT = 2, PB_LEVER_JOB_RUN = 3, PB_LEVER_JOB_HIDE = 4 };

// 28 Boss Planner: one spot button of a boss plan ("planspot" line). name = the spot, or for spread the
// group of spots that share the points ("ranged+healer").
struct PartyBotPlanSpot
{
    std::string name;
    PartyBotSpotStyle style = PB_SPOT_STACKED;
    float yards = 0.0f;                   // spread only: distance between the points
    std::string label;                    // button text
};

// 2026-11-17 Chromaggus plan line "cure <item> <aura> .. [min <n>] [after <s>]": a bot with that item in its bags uses it
// when it has at least <min> of the auras (default 1), the first of them for at least <after> seconds (default 0).
struct PartyBotItemCure
{
    uint32 item = 0;
    std::vector<uint32> auras;
    uint8 minAuras = 1;
    uint32 afterSeconds = 0;
    uint8 supply = 0;                     // "supply <n>": out of a fight every bot is topped up to n of the item
    std::vector<std::pair<std::string, uint8>> supplyFor; // "<mt|ot1|hunter1|healer3|hunter|healer|tank|dps> <n> ..": count per assignment
};

// 2026-11-17 Chromaggus: plan lines read by the bots each tick (one small copy instead of the whole plan).
// 2026-11-19 23:xx (user: "I only save 3 anchors: center, left, right; everything else is placed automatically"): plan lines
// anchors / layout / place / limit. Anchors are saved spots named anchor_<name>; place lines compute the other spots from them.
struct PartyBotPlace
{
    std::string spot;                     // computed spot name
    bool group = false;                   // group spot (layout spacing) or single (exact point)
    std::string from, toward;             // base point and direction point (an anchor_<name> spot or an earlier placed spot)
    float yards = 0.0f;                   // distance from the base
    bool full = false;                    // "full": the distance to the direction point, kept inside the range
    float angle = 0.0f;                   // degrees, turned from the direction (positive = counter-clockwise)
    float minYards = 0.0f, maxYards = 0.0f; // allowed distances from the base
};
struct PartyBotLimit
{
    std::string a, b;                     // two spots (anchor or computed)
    float minYards = 0.0f, maxYards = 0.0f;
};

struct PartyBotPlanExtras
{
    // "hidecast <spell> .. first <s> every <s> ahead <s>": everyone except the tank on spot mt walks to its hide spot
    // <ahead> s before the boss's next listed cast (first <s> after the pull, then <s> after each cast start) and on its cast
    // start; back once it landed. Per group on/off (panel).
    std::vector<uint32> hideCastSpells;
    uint32 hideCastFirst = 0, hideCastEvery = 0;
    uint8 hideCastAhead = 3;
    bool hideCastTank = true, hideCastMelee = true, hideCastRanged = true, hideCastHealer = true;
    uint32 leverEntry = 0;                // "lever <object>": the pulling tank uses it on spot pull; the others wait hidden
    std::vector<uint32> resetDoors;       // "resetdoor <object> ..": closed again by .partybot boss reset
    bool burstHot = false;                // "burst ... hot": the pre-heal healers also put a heal over time on the tank
    std::vector<uint32> dispelOrder;      // "dispel <aura> .. [most <aura> ..]": strict order before "most", then whoever has most
    uint8 dispelStrict = 1;               //     auras in strict order (default: the first)
    std::vector<uint32> dispelHealerOnly; //     "<aura>h": strict only on healers
    std::vector<std::pair<std::string, std::vector<std::string>>> healJobs; // "healjob <slot> <healers>": heal that tank first
    uint32 leverRogue = 0;                // "leverrogue <n>": rogue number for the lever (0 = rogue1)
    std::vector<uint32> healFocus;        // "healfocus <aura> ..": the boss, his target or the MT has one: healers on his target
    uint32 healFirstAura = 0;             // "healfirst <aura> <pct>": members with it below pct healed first after the tanks
    uint8 healFirstPct = 0;
    uint32 mutationAura = 0;              // "mutation <aura>": never attacked; the fight report lists it as a dispel failure
    std::vector<PartyBotItemCure> cures;  // "cure <item> <aura> .."
    uint8 lowHpPct = 0;                   // "lowhp <pct>": below it every healer heals the boss's target first
    bool threatTimer = false;             // "threatmode timer" (user 2026-11-27): no threat cap; damage dealers stop dpsStopS s at a mechanic
    uint8 dpsStopS = 3;                   // "dpsstop <s>": the stop length in threat timer mode
    uint32 dpsDelaySeconds = 0;           // "dpsdelay <s>": damage dealers start <s> after the boss is on the MT (onspot pull)
    std::vector<std::pair<uint32, uint32>> shimmer; // "shimmer <aura> <school> ..": boss aura -> school he is weak to
    bool shimmerOn = true;                // "shimmer off" / panel: damage dealers keep their normal spells
    uint32 breathData = 0;                // "breaths <data> <spell> x5": instance data of the boss's 2 breaths (Boss info)
    std::vector<uint32> breathSpells;
    // 2026-11-18 Nefarian (user brief section D):
    std::vector<uint32> ignoreEntries;    // "ignore <entry> ..": never attacked, no boss (Nefarius behind his Barrier)
    uint32 phase2Entry = 0;               // "phase2 <entry>": phase 2 boss (Nefarian); once he is up the side spots end
    bool sidesOn = false;                 // "sides <ax> <ay> <bx> <by> [<class> a|b ..]": phase 1 split in two sides by add spawn
    float sideX[2] = { 0.0f, 0.0f }, sideY[2] = { 0.0f, 0.0f };
    std::vector<std::pair<uint8, uint8>> sideClasses; //     class -> side (0 = a, 1 = b), e.g. "mage a"
    std::vector<std::pair<std::string, std::vector<uint32>>> killFor; // "killfor melee|hunter|caster <entry> ..": per group
    uint32 mcAura = 0;                    // "mc <aura>": never attacked; the nearest mage that reaches him polymorphs him
    uint32 fearSpell = 0, fearFirst = 0, fearEvery = 0; // "fearcast <spell> first <s> every <s> ahead <s>": warriors Berserker
    uint8 fearAhead = 2;                  //     Rage <ahead> s before (first after he landed), Tremor Totem, Will of the Forsaken
    bool tremorOn = true;                 // "tremor off": shamans keep their normal earth totem
    uint32 callNoHealAura = 0;            // "callheal <aura>": a healer with it casts no direct heals (HoTs, shields only)
    uint32 callIceBlockAura = 0;          // "calliceblock <aura>": a mage with it casts Ice Block at once
    uint32 callHoldAura = 0;              // "callhold <aura>": a bot with it stands on its spot and does nothing
    bool spareRanged = false;             // "spareranged on": hunters carry a copy of their ranged weapon, equip it when broken
    uint32 bowOffBeforeMs = 0, bowOffAfterMs = 0; // "bowoff <s> <s>": hunters take the bow off <s> before his class call, back <s> after it
    bool pauseCallOn = true;              // "pausecall <pct> <aura> .. [add <entry> ..]" / "pausecall off": damage dealers stop at
    uint8 pauseCallPct = 0;               //     <pct> boss health until a class call (one of the auras, or a new add) came
    std::vector<uint32> pauseCallAuras;
    std::vector<uint32> pauseCallAdds;
    uint32 gatherEntry = 0;               // "gather <entry>": off-tanks 3 + 4 gather these with Challenging Shout on spot adds
    // 2026-11-18 Nefarian try 4 (user paste 17:2x):
    bool tankNoShoot = false;             // "noshoot on": tanks never shoot (no ranged weapon spell for tanks)
    bool trapsLine = false;               // "traps on|off": side hunters keep a Frost Trap at their side's spawn point (phase 1)
    bool trapsOn = false;                 //     panel "Nef traps"
    uint8 mtHealers = 0;                  // "mthealers <n>": when the phase 2 boss appears n healers go with the MT, heal it first
    uint8 manaRunePct = 0;                // "manarune <pct>": mana users use a Demonic Rune at or below pct mana (health 50%+)
    std::vector<uint32> noDispelAuras;    // "nodispel <aura> ..": never dispelled (Brood Power debuffs come back at once)
    // 2026-11-19 Twin Emperors (user brief, plan approved 2026-11-19):
    uint32 twinsMelee = 0, twinsCaster = 0; // "twins <melee emperor> <caster emperor> [ahead <s>]": two emperors, sides a/b
    uint8 twinsAhead = 5;                 //     melee and casters change sides <s> before the teleport (server timer)
    std::vector<uint32> clearEntries;     // "clear <entry> ..": .partybot boss clear kills these (B-Teleport)
    std::string roster;                   // "roster <name>": the Add Raid step adds raid_<name>.txt
    std::vector<std::string> anchors;     // "anchors <name> ..": the user saves only spots anchor_<name>
    std::string layout = "close";         // "layout stack|close|spread": spacing of group spots (0 / 2 / 5 yd)
    std::vector<PartyBotPlace> places;    // "place <spot> single|group from <p> toward <p> <yd>|full [angle <deg>] [range <min> <max>]"
    std::vector<PartyBotLimit> limits;    // "limit <spot> <spot> <min> <max>"
    std::map<std::string, float> spacing; // "spacing <yd> <spot> ..": these group spots use <yd> between bots (else the layout's)
    bool sapph = false;                   // 34 "sapphiron": Sapphiron rules (air spots, ice block cover, breath zone, landing wait)
    bool hunterStep = false;              // 34 "hunterstep on": hunters step out of the dead zone (from the boss edge) also on a spot
    bool kt = false;                      // 35 "kelthuzad": Kel'Thuzad rules (Stage start, phase 1 adds, 5:20 move, MT pull, heal wait)
    float ktMeleeYd = 12.0f;              //    "kelthuzad melee <yd>": phase 1 melee take a soldier this close (user 2026-11-22)
    float ktNearYd = 20.0f;               //    ".. near <yd>": emergency / slow distance of soldiers and soul weavers (user 2026-11-22)
    bool fhm = false;                     // 36 "fourhorsemen": Four Horsemen rules (corners, mark rotation, pull to the corners)
    bool patch = false;                   // 37 "patchwerk": Patchwerk rules (Hateful Strike soakers, threat order, melee wait)
    uint32 thadStalagg = 0, thadFeugen = 0; // 38 "thaddius <stalagg> <feugen> [hold <pct>] [<class> a|b ..]": Thaddius phase 1
    uint8 thadHold = 4;                   //    sides by sideClasses (a = Stalagg, b = Feugen); damage stops at <pct> until both are there
    bool cthun = false;                   // 39 "cthun": C'Thun phase 1 rules (Dark Glare dodge; creature and spell ids fixed in code)
    uint8 cthunRunS = 3;                  // 39 "cthun <run> <gap>": the raid rides in this many seconds after the Eye woke (panel)
    uint8 cthunGapYd = 13;                // .. this many yards between riders of one side (0 = all at once)
    bool noth = false;                    // 40 "noth": Noth rules (balcony ignore, decurse first, off-tanks on adds, [Noth] log)
    bool maex = false;                    // 41 "maexxna": Maexxna rules (pre_raid wait, Web Wraps in the kill line, [Maex] log)
    bool gluth = false;                   // 42 "gluth": Gluth rules (chow tanks, Mortal Wound swap, Roar cover, Decimate AoE, [Gluth] log)
    bool feignTrapOff = false;            // 42 "feigntrap off": hunters' automatic Feign Death + Frost Trap off (user 2026-11-26)
    // 43 Loatheb (plan line loatheb, tactic A approved 2026-11-27; every value a Boss Planner control, user "Knut tunes it himself"):
    bool loatheb = false;                 // "loatheb": heal queue under Corrupted Mind, spore groups, Doom potions, bandage step-out
    uint8 lqOrder = 0;                    // "lqorder priest|shaman|druid": the class that heals first in the queue (then the others)
    uint8 lqGapS = 4;                     // "lqgap <s>": seconds between two queue heal starts
    uint8 lqBelowPct = 85;                // "lqbelow <pct>": a queue heal starts only while his target is below this
    uint8 lqEmergPct = 35;                // "lqemerg <pct>": below this the gap is skipped (0 = never)
    uint8 sporeGroups = 7;                // "sporegroups <n>": groups of 5 taking turns on the spores (0 = anyone kills a spore at once)
    bool sporeHealers = true;             // "sporehealers on|off": healers are in spore groups too
    uint8 sporeAheadS = 5;                // "sporeahead <s>": the group walks to the spore spot this long before the spawn
    uint8 sporeWaitS = 8;                 // "sporewait <s>": a spore is killed once its group is in 10 yd, at the latest this long after it came
    bool loathPot = true;                 // "shadowpot on|off": Greater Shadow Protection Potion before the pull, again when the shield is gone
    bool meleeNature = false;             // "meleepot shadow|nature": melee drink the nature one instead (Poison Aura)
    uint8 lifePct = 35;                   // "lifepct <pct>": Healthstone, then a healing potion below this
    uint8 bandagePct = 70;                // "bandagepct <pct>": bandage below this (0 = no bandage)
    bool bandageStep = true;              // "bandagestep on|off": melee walk to spot bandage (out of the Poison Aura) to bandage
    uint8 raidHealPct = 0;                // "raidheal <pct>": spare queue heals (his target above lqbelow, 4+ healers ready) on the
                                          //     lowest raid member below pct (0 = off: his target only)
    bool sporeChase = false;              // "sporechase on|off": the spore group walks after its crawling spore (stays within 5 yd)
    uint8 healDmgMana = 20;               // "healdmgmana <pct>": healers cast damage spells only above this mana (the rest is the queue heal's)
    // 44 Grobbulus (plan line grobbulus, tactic A "station ring" approved 2026-11-28; every value a Boss Planner control):
    bool grobb = false;                   // "grobbulus": station hops, injection drop + delayed cleanse, cloud step-out, [Grobb] log
    bool grobbMelee = true;               // "grobbmelee on|off": melee + OT1 fight him (off: they stay in the camp and kill slimes)
    bool grobbCleanse = true;             // "grobbcleanse on|off": cleanse the injection once he stands on his drop point (off: never)
    bool grobbMtLeave = true;             // "grobbleave on|off": melee + OT1 walk to the camp while the MT carries the injection
    uint8 grobbDropYd = 21;               // "grobbdrop <yd>": a drop point / a cleanse needs everyone else this far (explosion 20 yd)
    uint8 grobbReachYd = 28;              // "grobbreach <yd>": a drop point wants a disease cleanser within this (Cure Disease 30 yd)
    uint8 grobbMarginYd = 3;              // "grobbmargin <yd>": a station / drop point is free when every cloud stays this far
    uint8 grobbPot = 2;                   // "naturepot off|pull|cd": Greater Nature Protection Potion: none / before the pull / + again when gone
                                          //     (44 Grobbulus, 45 Anub'Rekhan)
    // 45 Anub'Rekhan (plan line anubrekhan; half-ring kite, guards first, loose camps approved 2026-11-28; every value a panel control):
    bool anub = false;                    // "anubrekhan": route kite at Locust Swarm, pack hunter, swarm walk, guard tanks, [Anub] log
    uint8 anubKiteDelayS = 0;             // "anubkitedelay <s>": the MT starts the route this long after his swarm cast starts (0-3)
    uint8 anubPackYd = 1;                 // "anubpack 1|0": pack hunter keeps Aspect of the Pack on for the whole swarm run (0 = no Pack)
    uint8 anubMeleeLeaveS = 0;            // "anubmeleeleave <s>": melee walk to spot swarm this long after the last swarm (0 = at his cast)
    uint8 anubMeleeBackS = 0;             // "anubmeleeback <s>": melee wait this long after the swarm before they go back (0-10)
    uint8 anubGapYd = 8;                  // "anubgap <yd>": bots apart on the camp spots ranged / healer (_b) (Impale lines)
    uint8 anubGuardOt[3] = { 1, 2, 3 };   // "anubguards <ot> <ot> <ot>": OT numbers for guard 1 (east spawn), guard 2 (west), extra guards
    // 46 Heigan the Unclean (plan line heigan; user picked 2026-11-29: saved section spots + real tick count, teleport: tunnel mouth then
    // a tick; every value a panel control):
    bool heigan = false;                  // "heigan": section dance by the server's eruption ticks, platform casters, tunnel return, [Heigan] log
    uint16 heiganOffsetMs = 300;          // "heiganoffset <ms>": bots walk to the next safe section this long after a tick (0-1500)
    uint8 heiganP1 = 0;                   // "heiganp1 melee|all": phase 1 dancers: tanks + melee (casters on spot plat) / everyone
    uint8 heiganReturn = 0;               // "heiganreturn mouth|platform": teleported: tunnel mouth, step in after a tick (platform: via plat)
    uint8 heiganGapYd = 30;               // "heigangap <yd>": phase 1: the MT keeps him this far (3D centre) from spot plat (Mana Burn 28)
    // 47 Gothik the Harvester (plan line gothik; user picked 2026-11-29: guide split, kill + ghost hold, his side hits him; every value
    // a panel control):
    bool gothik = false;                  // "gothik": live / dead side split by the combat gate, side rules, pull, ghost hold, [Gothik] log
    uint8 gothDeadTanks = 2;              // "gothdeadtanks <n>": tanks on the dead side (OT1..OTn; the MT and the rest live) (1-3)
    uint8 gothDeadHeal = 5;               // "gothdeadheal <n>": healers on the dead side (shamans, druids, priests in this order) (2-8)
    bool gothHuntersDead = true;          // "gothhunters dead|live": hunters on the dead side (physical damage on the ghosts)
    uint8 gothHold = 6;                   // "gothhold <n>": live damage dealers pause on live adds held by a tank while n+ ghosts live (0 = off)
    uint8 gothLiveFirst = 0;              // "gothlive rider|dk|trainee": live kill order starts with this add (then the guide order)
    uint8 gothDeadFirst = 0;              // "gothdead trainee|rider|dk|horse": dead kill order starts with this ghost (then the guide order)
    uint8 gothDpsWait = 3;                // "gothdpswait <s>": after his teleport his side's damage dealers wait until a tank has him (at most s)
    // 48 Grand Widow Faerlina (plan line faerlina; user 2026-11-29 "proceed with whatever tactic you think is best"; every value a
    // panel control):
    bool faer = false;                    // "faerlina": add tank jobs, worshippers spared, priest Mind Control + Widow's Embrace, [Faer] log
    uint8 faerMcPriest = 3;               // "faermc <n>": the Mind Control priest (priest<n>; dead / missing: the next priest) (1-5)
    uint8 faerAheadS = 8;                 // "faerahead <s>": the Mind Control cast starts this long before her next Enrage (3-20)
    uint8 faerEmbraceNow = 0;             // "faerembrace after|now": after = Embrace once she enrages (60 s free); now = at once (30 s delay)
    uint8 faerStopPct = 50;               // "faerstop <pct>": worshipper tanks stop hitting a worshipper below this health (0 = never stop)
    // 49 Instructor Razuvious (plan line razuvious; user picked 2026-11-29: priest Mind Control pull, 2 priests alternate, hide before each
    // Disrupting Shout via hidecast; every value a panel control):
    bool raz = false;                     // "razuvious": understudy Mind Control rotation, swap, OT holds, MT backup, [Raz] log
    uint8 razMc1 = 1, razMc2 = 2;         // "razmc1 <n>" / "razmc2 <n>": the two Mind Control priests (priest<n>; others are backups) (1-5)
    uint8 razAheadS = 12;                 // "razahead <s>": the next priest starts its Mind Control when the tanking control has this left (5-30)
    uint8 razSwapS = 4;                   // "razswap <s>": the new understudy taunts when the old control has this left (2-15)
    uint8 razSwapPct = 25;                // "razswappct <pct>": ... or when the tanking understudy is below this health (0-60)
    uint8 razPullMt = 0;                  // "razpull priest|mt": B-Go: a priest controls an understudy that pulls / the MT pulls with Shield Wall
    uint32 burstTimerSpell = 0;          // 41 "burst <spell> .. every <first> <every>": an instant burst by its fixed timer
    uint32 burstFirst = 0, burstEvery = 0; //    (first <first> s after the pull, then <every> s after it last landed)
};

struct PartyBotBossProfile
{
    std::string name;                     // file name part after "<map>_" (lower case)
    uint32 mapId = 0;
    uint32 entry = 0;                     // boss creature entry
    float radius = 60.0f;                 // leader this close (same floor): automatic activation; 0 = never
    std::vector<std::string> opening;     // .partybot boss go steps before the pull: comestay, stealth, sweep
    PartyBotBossPull pull = PB_BOSS_PULL_TANK;
    uint32 pullSeconds = 10;              // pull timer of the others
    int32 otWaitSeconds = -1;             // 23: off-tanks attack once he is on a tank this long; -1 = 3 s or tank 1.5x threat
    PartyBotThreatMode threat = PB_THREAT_CAP;
    uint8 capStop = 80, capStart = 60;
    bool curses = true;                   // warlock boss curses (20b)
    bool knockbackOff = false;            // 2026-11-17 (user Firemaw): "knockback off": the leader's bots are not knocked back
                                          //     by the boss (Wing Buffet moved the tank, the boss followed and turned on the raid)
    bool camp = true;                     // sweep rogue camps the device that reaches a role spot (20b)
    PartyBotGearSwap gear = PB_GEAR_SWAP_NONE;
    std::vector<PartyBotSpot> spots;
    std::vector<std::string> notes;
    std::vector<std::pair<uint32, uint32>> resetData; // 23: instance data <type> <value> set by .partybot boss reset
    uint8 healTank = 0;                   // 23: healers that heal only the boss's target (priests first)
    uint8 healBomb = 0;                   // 23: healers that heal only bombed players (druids first)
    bool homeSpots = false;               // 25: "spots home": role spots only while nothing is to be fought
    uint32 eggWaitSeconds = 0;            // 25: damage dealers wait this long after Razorgore's last egg (0 = no wait)
    bool aoeOff = false;                  // 25: "aoe off": damage dealers' automatic area spells off while active
    bool petsOn = false;                  // 25: "pets on": raid pets attack the hunter's/warlock's target (adds too)
    std::vector<uint32> killOrder;        // 25: "kill <entry> ..": damage dealers take these first, in this order
    uint32 hideAura = 0;                  // 27: "hide <aura> <stacks> healer <stacks>": at that many stacks a bot
    uint8 hideStacks = 0;                 //     walks to spot "hide" (out of the boss's sight) until the aura is gone
    uint8 hideHealerStacks = 0;
    uint8 hideTankStacks = 0;             // 2026-11-17 (user panel): per group; 0 = hideStacks ("hide .. tank <n> melee <n> ranged <n>")
    uint8 hideMeleeStacks = 0;
    uint8 hideRangedStacks = 0;
    uint8 rotateStacks = 0;               // 2026-11-17 (user Firemaw): "rotate <stacks>": tank rotation (tanks onspot), 0 = off
    uint8 HideStacksFor(uint8 role) const // the hide value of a role (healers: 0 = never)
    {
        uint8 const own = role == ROLE_TANK ? hideTankStacks : role == ROLE_MELEE_DPS ? hideMeleeStacks :
            role == ROLE_RANGE_DPS ? hideRangedStacks : role == ROLE_HEALER ? hideHealerStacks : hideStacks;
        return role == ROLE_HEALER || own ? own : hideStacks;
    }
    std::vector<uint32> burstSpells;      // 28 stage 4: "burst <spell> ..": the boss's big hit on the tank (cast start = prepare)
    uint32 tranqAura = 0;                 // "tranq <aura>": hunters remove this boss frenzy with Tranquilizing Shot in turn
    std::vector<uint32> swapSpells;       // 27: "tankswap <spell> ..": after one of the boss's spells lands on its tank
                                          //     the next tank taunts (MT, OT1, OT2, ...); Ebonroc: Wing Buffet + Shadow
    uint32 swapEverySeconds = 0;          // 2026-11-17: "tankswap <spell> .. every <s>": the swap spell's fixed timer (first
                                          //     <s> after the pull); a hiding front tank comes back before it (tanks onspot)
    bool pullOnSpot = false;              // 2026-11-17 (user Firemaw): "pull tank onspot": everyone waits on its own spot (no
                                          //     timer, no pull hiding); all start once the boss attacks the MT standing on spot mt
    bool tanksOnSpot = false;             // 2026-11-17 (user Firemaw): "tanks onspot": tanks never leave their spot (no grab, no
                                          //     spot exchange; backup takeover stays); the tank on spot mt takes the boss back
                                          //     after a swap; it never hides; other tanks hide at the hide value and come back
                                          //     for a taunt (next swap spell, boss on a non-tank)
    bool capTopTank = false;              // 2026-11-17 (user Firemaw): "threat cap <stop> <start> toptank": reference = the
                                          //     highest tank threat on the boss (default: the best tank he does not hit)
    int32 healWaitSeconds = -1;           // 27: "healwait <s>": on a tank pull healers wait only <s> (-1 = whole timer)
    std::vector<PartyBotPlanSpot> planSpots; // 28: the plan's spot buttons (Boss Planner panel, Check)
    std::vector<PartyBotPlanSpot> computedPlanSpots; // 2026-11-19 anchor plans: planspots of computed spots (file only)
    std::vector<std::pair<std::string, std::string>> actions; // 28: panel boss buttons: label, commands (";" between)
    std::string mainTank = "auto";        // 28 stage 2: "maintank auto|me|<bot name>" (applied while the plan is on)
    std::vector<std::string> healMelee;   // 28 stage 4: "healgroup melee <healerN|classN> ..": melee-side healers (melee spot,
                                          //     heal only the melee group, hide at hidemelee, wait the pull timer with melee)
    std::vector<std::string> steps;       // 28 stage 4: "step <button>": the panel's guided order (action label, Add Raid,
                                          //     Spots, Get in position)
    PartyBotPlanExtras extras;            // 2026-11-17 Chromaggus lines
};

// 28 stage 2: fight switches of a leader's active plan (panel). Reset on Panic, wipe, kill, plan off.
struct PartyBotPlanSwitches
{
    bool dpsPause = false;                // damage dealers hold (pull wait) until switched off
    bool nuke = false;                    // damage dealers ignore the threat cap and the hide spots
    bool swapOff = false;                 // tank rotation (profile tankswap) off
    bool ktGo = false;                    // 35 Kel'Thuzad: B-Go pressed: the MT steps into the start trigger
    bool razGo = false;                   // 49 Razuvious: B-Go pressed: the pull (priest Mind Control or MT) until he fights
    bool gothGo = false;                  // 47 Gothik: B-Go pressed: the pull mage walks to spot pull and casts at him
};

enum PartyBotSweepState : uint8 { PB_SWEEP_NONE, PB_SWEEP_RUNNING, PB_SWEEP_DONE, PB_SWEEP_INCOMPLETE };
enum PartyBotConsumeMode : uint8 { PB_CONSUMES_AUTO, PB_CONSUMES_FULL, PB_CONSUMES_NOFLASK, PB_CONSUMES_OFF };
enum PartyBotHealJob : uint8 { PB_HEAL_JOB_NONE, PB_HEAL_JOB_RAID, PB_HEAL_JOB_TANK, PB_HEAL_JOB_BOMB };

class Guild; // 38: the header is also read by boss_thaddius.cpp (scripts), where Guild.h is not included
struct PlayerPremadeSpecTemplate;
struct PartyBotFightRecord; // 26: one raid fight per leader (PartyBotAI.cpp)

struct PartyBotGluthState; // 42 Gluth raid-wide state (PartyBotAI.cpp)

class PartyBotAI : public CombatBotBaseAI
{
public:

    PartyBotAI(Player* pLeader, Player* pClone, CombatBotRoles role, uint8 race, uint8 class_, uint8 level, uint32 mapId, uint32 instanceId, float x, float y, float z, float o)
        : CombatBotBaseAI(), m_race(race), m_class(class_), m_level(level), m_mapId(mapId), m_instanceId(instanceId), m_x(x), m_y(y), m_z(z), m_o(o)
    {
        m_role = role;
        m_leaderGuid = pLeader->GetObjectGuid();
        m_cloneGuid = pClone ? pClone->GetObjectGuid() : ObjectGuid();
        m_updateTimer.Reset(2000);
    }
    PartyBotAI(Player* pLeader, uint32 mapId, uint32 instanceId, float x, float y, float z, float o)
        : CombatBotBaseAI(), m_mapId(mapId), m_instanceId(instanceId), m_x(x), m_y(y), m_z(z), m_o(o)
    {
        m_role = ROLE_INVALID;
        m_leaderGuid = pLeader->GetObjectGuid();
        m_updateTimer.Reset(2000);
    }

    bool OnSessionLoaded(PlayerBotEntry* entry, WorldSession* sess) final;
    void OnPlayerLogin() final;
    void UpdateAI(uint32 const diff) final;
    void OnPacketReceived(WorldPacket const* packet) final;

    void CloneFromPlayer(Player const* pPlayer);
    void AddToPlayerGroup();

    bool CanTryToCastSpell(Unit const* pTarget, SpellEntry const* pSpellEntry) const final;
    Player* GetPartyLeader() const;
    bool AttackStart(Unit* pVictim);
    // reason: why this target (for the [Target] log line).
    Unit* SelectAttackTarget(Player* pLeader, char const*& reason) const;
    Unit* SelectPartyAttackTarget() const;
    Player* SelectResurrectionTarget() const;
    Player* SelectShieldTarget() const;
    Unit* GetMarkedTarget(RaidTargetIcon mark) const;
    bool CanUseCrowdControl(SpellEntry const* pSpellEntry, Unit* pTarget) const;
    bool DrinkAndEat();
    bool ShouldAutoRevive() const;
    bool CrowdControlMarkedTargets();
    // A marked enemy that still needs this bot's crowd control (not CC'd, released, ordered or
    // already attacked by others).
    bool IsCCMarkPending(Unit const* pTarget) const;
    bool HasPendingCCMark() const;
    // In spell range and sight of the class CC spell (a bot on stay never walks for a CC mark).
    bool IsInCrowdControlReach(Unit const* pTarget) const;
    // Chain spells (Multi-Shot, Chain Lightning, Cleave) obey the area-spell rules for the enemies
    // they can jump to.
    bool IsChainSpellSafe(Unit const* pTarget, SpellEntry const* pSpellEntry) const;
    bool EnterCombatDruidForm();
    bool ShouldEnterStealth() const;
    bool EnterStealthIfNeeded(SpellEntry const* pStealthSpell);

    void WakeUp();
    Player* SelectThornsTarget() const;          // 26: tanks and melee only
    void UpdateCleavePosition();                 // 26: adds turned away from the raid, melee behind them
    uint32 m_cleaveMoveTime = 0;                 // 26: last step around an enemy (ms)
    // 26 fight report (PlayerBots.log [Fight], one block per raid fight).
    void UpdateFightReport();                    // every tick: raid fight start/end, this bot's time buckets
    void CountFightCast(uint32 spellId);
    void OnDamageDone(Unit* pVictim, uint32 damage, bool byPet) override;
    void OnHealDone(Unit* pVictim, SpellEntry const* pSpell, uint32 amount, int32 gain, bool absorb) override;
    void SaveFightLineOnRemoval();               // bot removed mid-fight: its line stays in the report
    std::string BuildFightLine(uint64& damage, uint64& heal, uint64& overheal, std::map<std::string, uint64>& taken) const;
    void EvaluateFight(PartyBotFightRecord& rec, uint32 now);
    void WriteFightReport(PartyBotFightRecord& rec, char const* why, uint32 endMs);
    // 2026-11-17 fight recording (boss fights, file per fight for tools/fightview.py; see PB_REC_* in the .cpp)
    void RecordFight(PartyBotFightRecord& rec, uint32 now);
    void RecordFightSnapshot(PartyBotFightRecord& rec, Creature* pBoss, std::vector<Player*> const& members, uint32 t,
        std::string const& reason, PartyBotBossProfile const* pProfile) const;
    void RecordBossHit(Unit const* pCaster, SpellEntry const* pSpell, uint32 damage, bool isDamage);
    void OrderStay();
    // Player's attack/pull order: leaves stay/hold and attacks; the target beats the skull and
    // other marks until it dies or another order replaces it. overrideCC (attack, not pull): the
    // target may be a CC mark (the bot's own CC duty then skips it too). ranged (rpull): shoot the
    // target and wait for it instead of running in (melee pull without a ranged weapon).
    void OrderAttack(Unit* pTarget, bool overrideCC, bool ranged = false);
    bool UpdateRangedPull();
    void EndRangedPull(char const* why);
    // Ranged weapon (bow, gun, crossbow, thrown) of non-hunters: its shoot/throw spell (learned
    // when missing), and one shot with it (ammo added when needed).
    SpellEntry const* GetRangedWeaponSpell();
    bool ShootRangedWeapon(Unit* pTarget);
    // Walks until the enemy is within range and in sight (point movement), leaving a stay spot.
    // Returns true while walking. tag/what: for the log line.
    bool WalkIntoRange(Unit* pTarget, float range, char const* tag, char const* what, float margin = 8.0f);
    void ClearOrderedTarget();
    // Pull timer for damage dealers: they hold still until it ends; a bot with a CC mark first
    // walks into range of the marked enemy and crowd-controls it. Any new order ends the wait.
    // toRoleSpot: tank pull, walk to the role spot when over. armedBossGuid (22): the timer only starts
    // once that boss fights (user main tank, event boss); until then the bot waits.
    void StartPullWait(uint32 duration, bool toRoleSpot = false, ObjectGuid armedBossGuid = ObjectGuid());
#define PB_ONSPOT_PULL_WAIT_MS 600000             // pull onspot: no timer (the duration only marks the wait as running)
    void EndPullWait(char const* why);
    bool IsPullWaiting() const { return m_pullWaitDuration != 0; }
    void UpdateArmedPullWait();                   // 22: armed wait: timer starts once the boss fights
    void UpdatePullWait();
    // Task 19d: healers with a CC mark crowd-control it at once on pull/rpull (no wait) and while
    // the group fights, also out of combat; an urgent heal (anyone below PB_URGENT_HEAL_PCT) first.
    void StartHealerPullCC(uint32 duration);
    bool IsHealerCCActive() const;
    bool IsPullCCWindow() const;
    bool HealsBeforeCC();
    // B1 diagnostics: logs whether this bot's last CC cast landed, was cancelled or did not land.
    // replaced: a new CC cast already started (judged at once, not when casting stops).
    void UpdateCCCastOutcome(bool replaced = false);
    void UpdateDiagnostics();
    void LogBossVictims();                        // every tick: boss victim changes (first live bot logs)
    void LogUnhealableAllies();                  // healer: hurt allies out of reach or sight
    bool CastGroupHeal();                        // healer: Prayer of Healing / Chain Heal when several are hurt
    // 27 healer model (task b): heal by need with per-class spell kinds (main, fast, HoT).
    bool UpdateHealerHeals();                    // healer bots (priest, druid, shaman): one heal decision per tick
    SpellEntry const* SelectHealRank(Unit const* pTarget, uint8 kind, int32 need, float* pFloor = nullptr) const;
    float GetHealAmount(Unit const* pTarget, SpellEntry const* pSpell, bool withPeriodic) const;
    int32 GetHealNeed(Unit const* pTarget) const;
    bool CastMainHeal(Unit* pTarget, int32 need);
    bool CastHealOverTime(Unit* pTarget, int32 need);
    bool CastInnervate();
    bool IsHealCastWasted(Spell const* pSpell) const; // healer: own heal would mostly overheal (cancel it)
    void CollectGroundDangers(std::vector<PartyBotGroundDanger>& dangers) const;
    PartyBotGroundDanger const* GetGroundDangerAt(std::vector<PartyBotGroundDanger> const& dangers,
        float x, float y, float z, float margin) const;
    bool IsGoodFireEscapeSpot(float x, float y, float z) const;
    bool UpdateGroundFire();                     // F6: step out of enemy ground fire; true while walking out
    void StartKiteReturn();                      // F3: path run back: to the own spot or the pull spot
    bool IsKitedByOtherKiter(Unit const* pEnemy) const;
    bool MayChase(Unit* pVictim) const override; // F6: ranged / healers: no chase while ground fire is near
    bool HoldSpotInGroundFire();                 // F6: hold spot burning: wait beside it
    void LogGroundFireAura();                    // F6, every tick: standing in enemy ground fire
    void OnCastStarted(Unit* pTarget, SpellEntry const* pSpellEntry) final;
    void OrderHoldSpot(uint32 mapId, float x, float y, float z);
    void OrderFollow();
    void OrderStackedFollow(bool stacked);
    bool IsStackedFollowing() const { return m_followMode == PB_FOLLOW_STACKED; }
    void SetFollowMode(PartyBotFollowMode mode);
    void UpdateFollowMode(Player const* pLeader);
    void StartFollowing(Player* pLeader);
    void ReactToLeaderMovement();
    void StandUpToFollow();
    void BreakActionsAndFollowNow();
    void BreakCurrentActions();
    void FaceCombatTarget();
    void SetHoldPosition(bool hold);
    void SetHoldSpotHere();
    bool ReturnToHoldSpot();
    // Stay and toggle both forbid moving on its own (no chasing, running away, movement spells).
    bool CanMoveOnOwn() const final { return !m_holdPosition && m_followMode != PB_FOLLOW_STACKED; }

    // Tank slots. Manual choices win; then the leader's tanking players and tank bots fill
    // MT, OT1, OT2... in group order. Players' manual choices live in a shared table (not bots).
    static void ResolveTankSlots(Group* pGroup, PartyBotTankSlotMap& slots);
    static std::string GetTankSlotName(uint8 slot);
    static bool GetPlayerTankSlotChoice(ObjectGuid guid, uint8& slot);
    static void SetPlayerTankSlotChoice(ObjectGuid guid, bool manual, uint8 slot);
    static void ClearManualTankSlot(Group* pGroup, uint8 slot);
    PartyBotTankSlotMap const& GetTankSlots() const;
    static uint8 GetSlotOf(PartyBotTankSlotMap const& slots, Unit const* pUnit);
    uint8 GetHealPriority(Unit const* pUnit) const final;
    // Target that beats any other: the ordered target, else the skull, else other focus marks
    // (marks only once they are fighting). reason: "ordered", "skull" or "focus mark".
    Unit* GetPreferredTarget(char const*& reason) const;
    Unit* GetFocusMarkTarget(char const*& reason) const;
    // A mark given to any bot of the group with ccmark: no bot attacks it unless ordered to, or
    // unless every bot holding the mark released it (could not crowd-control that enemy).
    bool IsForbiddenTarget(Unit const* pTarget) const;
    bool IsMutatedPlayer(Unit const* pUnit) const; // 2026-11-17 plan line mutation: has the aura (never attacked)
    void RecordAfflictions(PartyBotFightRecord& rec, std::vector<Player*> const& members, uint32 t, PartyBotPlanExtras const& extras);
    // Automatic CC mark per CC-capable bot (one fixed mark per class). reset: all CC marks are
    // handed out fresh (.partybot mark); otherwise manual ccmark assignments are kept. Announced
    // in party chat and logged when the assignment changed (always on reset).
    static void AssignCCMarks(Player* pLeader, bool reset, char const* why);
    bool HasCrowdControlSpell() const;
    SpellEntry const* GetCrowdControlSpellFor(Unit const* pTarget) const;
    // The bot cannot crowd-control this enemy (creature type or immunity): it says so once in
    // party chat and the enemy is attacked normally.
    void ReleaseCCMark(Unit* pTarget, SpellEntry const* pSpellEntry, char const* why);
    void ReleaseCCMarkForAttackOrder(Unit* pTarget);

    // F3 kiting (19g): the leader records a one-way path per map (saved to kitepath_map<id>.txt in
    // the server folder); a hunter set as kiter takes the boss, runs the path, Feign Deaths at its
    // end and runs it back.
    static void UpdateKitePathRecordings();          // every world tick (PlayerBotMgr::Update)
    static void StartKitePathRecording(Player* pLeader);
    static int32 SaveKitePathRecording(Player* pLeader); // points saved, -1 = not recording, -2 = file error
    static bool ClearKitePath(uint32 mapId);
    static uint32 GetKitePathSize(uint32 mapId);
    void SetKiter(bool on);
    bool IsKiter() const { return m_kiter; }
    bool IsKiteIdle() const { return m_kitePhase == PB_KITE_NONE; }
    Player* GetKiterOf(Unit const* pEnemy) const;   // group bot kiting this enemy, if any
    bool IsKiteCandidate(Unit const* pBoss) const;
    char const* StartKitePull(Unit* pBoss);         // nullptr = started, else why not
    void SayInParty(std::string const& text) const;

    // 20a saved spots (.partybot spot save|clear|info) and devices (.partybot devices, .partybot sweep).
    // 22: with an active boss profile on that map the spots are the profile's (saved into its file),
    // else the map's (spots_map<id>.txt).
    // 28: plan = save into that boss plan of the leader's map (the active copy too when it is the active one).
    // 28 stage 2: yards = close spacing (0 = PB_SPOT_CLOSE_SPACING).
    static bool SaveSpot(Player* pLeader, std::string const& name, float x, float y, float z,
        PartyBotSpotStyle style = PB_SPOT_STACKED, std::string const& plan = "", float yards = 0.0f); // false = file error
    // 28 stage 2 quick save: why a place cannot hold a bot (nullptr = fine; z out = its ground): no ground on the
    // center's floor, lava/slime, or no line of sight to the center.
    static char const* CheckSpotPlace(Map* pMap, float cx, float cy, float cz, float x, float y, float& z);
    // count points spread around the center (hex grid, nearest first), yards apart; bad places skipped and
    // counted in report ("3 no ground, 1 lava, ..").
    static std::vector<PartyBotSpotPoint> BuildSpreadPoints(Map* pMap, float cx, float cy, float cz, uint32 count,
        float yards, std::string& report);
    // The spot a tank pull starts from: "pull", else the puller's prepare spot ("pre_" + its tank slot).
    static PartyBotSpot const* FindPullSpot(std::vector<PartyBotSpot> const& spots, std::string const& tankSlot);
    static PartyBotPlanSwitches GetPlanSwitches(ObjectGuid leaderGuid);
    static void MarkBossGo(ObjectGuid leaderGuid);        // user 2026-11-29: the pull starts now (B-Go): priests shield the tanks (every plan)
    bool UpdatePullShield();                              // priests: Power Word: Shield on the tanks in the first seconds after B-Go
    static void SetPlanSwitches(ObjectGuid leaderGuid, PartyBotPlanSwitches const& switches);
    // 23a spread: the points for every spot in names (spots missing so far are created at the first point).
    static bool SaveSpreadSpots(Player* pLeader, std::vector<std::string> const& names, float yards,
        std::vector<PartyBotSpotPoint> const& points, std::string const& plan = "");
    static std::vector<std::string> SplitSpotGroup(std::string const& group);
    static std::string JoinSpotGroup(std::vector<std::string> const& names);
    // 23a spread recording (.partybot spot run <names> <yards>): every world tick a point is dropped where
    // the leader stands once he is <yards> from every earlier point; done when there is one per bot.
    static void UpdateSpotRunRecordings();
    static void StartSpotRunRecording(Player* pLeader, std::vector<std::string> const& names, float yards, uint32 needed,
        Creature const* pBoss, std::string const& plan = "");
    static int32 StopSpotRunRecording(Player* pLeader, std::string& reply); // points saved, -1 = not recording
    static bool GetSpotRunRecording(ObjectGuid leaderGuid, std::string& group, std::string& plan); // 28: false = none
    static bool ClearSpot(Player* pLeader, std::string const& name, std::string const& plan = ""); // "all" clears every spot
    static std::vector<PartyBotSpot> GetSpots(ObjectGuid leaderGuid, uint32 mapId);
    static std::string GetSpotOwner(ObjectGuid leaderGuid, uint32 mapId); // "boss profile x" / "map 469"
    // 22 boss profiles (see PartyBotBossProfile). Load: false = no such file; problems = lines ignored.
    static std::string GetBossProfileFile(uint32 mapId, std::string const& name);
    static bool LoadBossProfile(uint32 mapId, std::string const& name, PartyBotBossProfile& profile, std::string& problems);
    static bool WriteBossProfile(PartyBotBossProfile const& profile);
    // 2026-11-19 anchor spots: computes the plan's place lines from its anchors (floor, sight, walkable, limits), saves them as
    // the plan's spots; notes = anchors moved into range, problems = rules not met (both in plain words). false = not computed.
    static bool ComputeAnchorSpots(Player* pLeader, std::string const& planName, std::vector<std::string>& notes,
        std::vector<std::string>& problems, uint32* pPlaced = nullptr);
    static bool SetAnchorLayout(Player* pLeader, std::string const& planName, std::string const& layout);
    static std::string GetSpotLabel(std::string const& name); // boss_a -> "Boss A", anchor_left -> "Left"
    static std::vector<std::string> ListBossProfiles(uint32 mapId);
    static std::vector<std::pair<uint32, std::string>> ListAllBossProfiles(); // 28: every map: (map, name)
    // 28: the spots of a plan of this map: the active copy when it is the leader's active profile, else its file.
    static std::vector<PartyBotSpot> GetPlanSpots(ObjectGuid leaderGuid, uint32 mapId, std::string const& plan);
    static bool GetActiveBossProfile(ObjectGuid leaderGuid, PartyBotBossProfile& profile);
    static void SetActiveBossProfile(ObjectGuid leaderGuid, PartyBotBossProfile const* pProfile); // nullptr = none
    static bool SetActiveBossThreat(ObjectGuid leaderGuid, PartyBotThreatMode mode, uint8 stop, uint8 start); // false: none / file error
    // Settings for the bots of a leader: active profile, else the defaults (threatcap.txt, curses, camp on).
    static PartyBotThreatMode GetBossThreatMode(ObjectGuid leaderGuid, uint8& stopPct, uint8& startPct);
    static bool HasActiveBossProfile(ObjectGuid leaderGuid);
    static bool GetBossHomeSpots(ObjectGuid leaderGuid);   // 25
    static uint32 GetBossEggWait(ObjectGuid leaderGuid);   // 25
    static bool GetBossHide(ObjectGuid leaderGuid, uint32& aura, uint8& stacks, uint8& healerStacks); // 27
    static std::vector<std::string> GetBossHealMelee(ObjectGuid leaderGuid); // 28 stage 4: active plan's healgroup melee
    static bool IsBossBurstSpell(ObjectGuid leaderGuid, uint32 spellId);     // 28 stage 4: plan line burst
    static bool HasBossBurst(ObjectGuid leaderGuid);
    static bool IsBossSwapSpell(ObjectGuid leaderGuid, uint32 spellId); // 27: plan line tankswap (rotation switch on)
    static bool HasBossSwap(ObjectGuid leaderGuid);
    static void GetBossSpotRules(ObjectGuid leaderGuid, bool& pullOnSpot, bool& tanksOnSpot, uint32& swapEverySeconds); // 2026-11-17
    static bool IsBossCapTopTank(ObjectGuid leaderGuid); // 2026-11-17: threat cap ... toptank
    static uint8 GetBossHideStacksFor(ObjectGuid leaderGuid, uint8 role); // 2026-11-17: per-group hide value (0 = never/none)
    static uint8 GetBossRotateStacks(ObjectGuid leaderGuid); // 2026-11-17: plan line rotate (0 = off)
    static uint32 GetBossTranqAura(ObjectGuid leaderGuid); // plan line tranq (0 = none)
    static PartyBotPlanExtras GetBossExtras(ObjectGuid leaderGuid); // 2026-11-17 Chromaggus lines (empty: no plan)
    static std::string GetBreathText(Map* pMap, PartyBotPlanExtras const& extras); // "breaths" line: the instance's 2 breaths
    static bool GetBossAoEOff(ObjectGuid leaderGuid);      // 25
    static bool GetBossPetsOn(ObjectGuid leaderGuid);      // 25
    static std::vector<uint32> GetBossKillOrder(ObjectGuid leaderGuid); // 25
    Unit* GetKillOrderTarget(char const*& reason) const;   // 25
    mutable ObjectGuid m_killOrderGuid;                    // 25: cached kill-order target (500 ms)
    mutable uint32 m_killOrderTime = 0;
    static bool GetBossCurses(ObjectGuid leaderGuid);
    static bool IgnoresKnockback(Unit* pTarget, WorldObject const* pCaster); // 2026-11-17: plan line knockback off (bots only)
    static bool GetBossCamp(ObjectGuid leaderGuid);
    static int32 GetBossOtWait(ObjectGuid leaderGuid);  // seconds, -1 = default (no active profile or no otwait line)
    // 23: .partybot boss dpswait|otwait: seconds into the active profile (-2 = leave as is); false = none / file error.
    static bool SetActiveBossWaits(ObjectGuid leaderGuid, int32 dpsSeconds, int32 otSeconds);
    ObjectGuid GetLeaderGuid() const { return m_leaderGuid; }
    // 22 profile gear swap: the bot puts on the pieces chosen for the swap (test gear levels fill missing
    // ones from the DB first) and remembers the exact items it took off; restore puts those back.
    // Both return a short result for the leader's chat line (empty = nothing to do).
    // pDetail (24b): the full result line (also logged). gearLevel (24d) picks the test set; pExcluded: item
    // entries never put on (the player's other gear levels).
    std::string ApplyGearSwap(PartyBotGearSwap swap, bool testFill, uint8 gearLevel, std::set<uint32> const* pExcluded = nullptr,
        std::string* pDetail = nullptr);
    // 24d: FR/Onyxia test pieces of a gear level for a role; items of the other gear levels (outfits + test pieces)
    // that this level does not use; bots dropping other levels' test pieces (".partybot gear N").
    static std::set<uint32> GetFireTestItems(uint8 playerClass, CombatBotRoles role, uint8 gearLevel);
    // 30: nature (nr) / shadow (sr) resistance test pieces of a role at a gear level (gear level 3+ only).
    static std::set<uint32> GetResistTestItems(PartyBotGearSwap swap, uint8 playerClass, CombatBotRoles role, uint8 gearLevel);
    static std::set<uint32> GetOtherGearLevelItems(uint8 playerClass, CombatBotRoles role, uint8 gearLevel);
    void RemoveOtherLevelFireTestItems(uint8 gearLevel);
    std::string RestoreGearSwap(char const* why, std::string* pDetail = nullptr);
    bool HasGearSwap() const { return !m_gearSwapOriginals.empty(); }
    // 33 (GL4+, user 2026-11-20): tank bots' weapons by tank slot - Thunderfury only on the main tank slot (old MT back to
    // its off-tank weapon), GL5 off-tank mix Quel'Serrar / Widow's Remorse and Blessed Qiraji Bulwark / The Plague Bearer.
    void UpdateTankWeapons();
    bool IsFireVulnerabilityStacker() const; // 33: this fire mage keeps Fire Vulnerability up on bosses
    // 22 hostile pull: the main tank holds its spot and grabs the boss as soon as he fights.
    void StartHostilePull(Unit* pBoss);
    // 22 boss profile off: waits for a boss that has not fought yet end (armed timer, hostile pull, off-tank hold).
    void CancelBossOpening(char const* why);
    // 28 (Boss Planner Panic, wipe, kill): every boss order ends (pull jobs and waits, holds, spots, hiding,
    // camps, kite, stealth order, grabs); the bot follows the leader and does its normal duty.
    void ResetBossOrders(char const* why);
    // 2026-11-24 (user: one Ready button after a wipe): alive again where it lies, full health / mana / energy, rage 0, every
    // cooldown ready, no debuffs (marks), standing (no eat / drink); its boss orders end; the join refill covers the buff round.
    void MakeReady();
    bool TeleportToHoldSpot();                   // Ready: onto its hold point at once (after Get in position); false = none
    static std::vector<PartyBotDevice> CollectDevices(Player* pLeader); // sorted: nearest to staging first
    static bool IsDisarmableDevice(GameObject const* pGo);
    static bool IsDeviceUp(GameObject const* pGo);
    static float GetDeviceRadius(GameObject const* pGo);
    // Hands the armed devices to the group's rogue bots that know Disarm Trap; returns the
    // assignment text for the leader, or an error text starting with '!'.
    static std::string StartSweep(Player* pLeader);
    static void StopSweep(Player* pLeader, bool endCamps = true); // a new sweep keeps device camps
    static PartyBotSweepState GetSweepState(ObjectGuid leaderGuid, std::string& result); // 22: result of the last sweep
    bool HasDeviceJob() const { return !m_deviceQueue.empty() || m_deviceReturning; }
    void AddDeviceToSweep(ObjectGuid guid, uint32 dbGuid);
    void ClearDeviceJob(char const* why);
    bool UpdateDeviceJob();                       // true while the bot works on its devices
    void UpdateDeviceMonitor();                   // re-arm log for devices this bot disarmed
    void LogDeviceAura();                         // every tick: hit by a device's trap spell
    void LogSweepRogueThreats();                  // every tick: sweep rogue loses stealth / is attacked
    // 20a pull from the saved "pull" spot (.partybot hunterpull / tankpull): walk there, pull (hunter:
    // one instant shot; tank: being seen, else a ranged shot from the pull spot), walk back to the own
    // spot; the boss follows. A tank then holds its spot.
    char const* StartSpotPull(Unit* pBoss);       // nullptr = started, else why not
    bool HasSpotPull() const { return !m_spotPullBossGuid.IsEmpty(); }
    uint32 m_spotPullWaitLogMs = 0;               // 27: last "waits for the patrol" log
    void EndSpotPull(char const* why, bool failed);
    bool UpdateSpotPull();                        // true while the job runs (encounter layer)
    void TrackSpotPull();                         // every tick: real run speed, walked distance, tank pickup
    void OnBossReset(Unit const* pBoss);          // boss evaded: drop the pull job and the pull wait
    // 20b: after a tank pull timer each bot holds its saved role spot (melee, ranged, healer, mt/ot1..).
    void GoToRoleSpot();
    std::string GetRoleSpotName() const;          // melee, ranged, healer; tanks their slot (mt, ot1, ..); "" = none
    std::string GetFightSpotName() const;         // 2026-11-18: GetRoleSpotName without the plan's phase rules (Nefarian sides)
    std::vector<std::string> GetRoleSpotNames() const; // 2026-11-18: every spot the bot uses in any phase of the active plan
    // 28 (user 2026-11-16): bots are numbered per role (healer1, ranged3, melee2; tanks keep mt/ot1..) and per class
    // (hunter1, mage2) by join order (guid) among the leader's bots: the same roster file gives the same numbers.
    // Per-bot spots are saved under the role number, never under the (random) bot name.
    uint32 GetRoleNumber() const;                 // 0 = no numbered role (tank, none)
    uint32 GetClassNumber() const;
    std::string GetNumberName() const;            // "healer2"; tanks their slot ("mt", "ot1"); "" = none
    std::string GetClassNumberName() const;       // "mage1"
    bool IsMeleeHealer() const;                   // 28 stage 4: healer named in the active plan's healgroup melee
    bool IsHealTargetAllowed(Unit const* pTarget) const override; // 28 stage 4: melee-side healer -> melee group only
    mutable uint32 m_meleeHealerCheckMs = 0;      // 28 stage 4: IsMeleeHealer cache (checked once a second)
    mutable bool m_meleeHealer = false;
    // 28 stage 2 Prepare phase: "pre_<bot name>", "pre_<class>" (not tanks), "pre_<role spot>"; "" = none saved.
    std::string GetPrepareSpotName() const;
    std::string GoToPrepareSpot();                // holds its prepare spot (else its fight spot); returns which
    void LeavePrepareHold(char const* why);       // phase 1: from the prepare spot to the fight spot
    bool m_prepareHold = false;
    void SetDpsPause(bool on);                    // 28: the Pause DPS switch (damage dealers only)
    bool m_dpsPause = false;
    std::string GetOwnSpotPoint(PartyBotSpot const& spot, float& x, float& y, float& z) const; // 23a close/spread place
    void LeaveRoleSpot(char const* why);          // logged; back to following
    // 25: a home spot (profile "spots home", every role spot but mt): held only while nothing is to be fought or
    // during a wait; in a fight the bot moves freely and comes back afterwards.
    // Melee leave it in any fight; ranged, healers and tanks hold it (tanks fight what comes near it) and leave
    // it only for an attack order (the orb guards at the pull).
    void UpdateHomeSpot(bool waiting);
    bool m_homeSpot = false;
    bool m_homeHoldInFight = false;              // 25: ranged/healer/tank: the home spot is held in fights too
    std::vector<ObjectGuid> m_pullTargetGuids;   // 25: attack orders in a row (orb guards), then the home spot
    bool m_orbMt = false;                        // 25: took Razorgore's orb: its role spot is mt (phase 2)
    bool IsOutsideTankArea(Unit const* pUnit) const; // 25: a corner tank fights only near its home spot
    PartyBotAoEMode GetEffectiveAoEMode() const;     // 25: auto is off while the boss profile says aoe off
    void SetPullTargets(std::vector<ObjectGuid> const& guids) { m_pullTargetGuids = guids; }
    void ReleaseHomeSpotsHold() { m_homeHoldInFight = false; } // 25: last egg: everyone fights freely
    bool IsLeashTargetNear() const;               // melee on its role spot: target close enough to step out
    bool IsNefSideMeleeReach(Unit const* pAdd) const; // phase 1 melee: drake within side leash and an own-side healer's reach
    bool HasMeleeAttacker() const;                // an enemy hits this bot from within its melee reach
    bool IsTankBusyInMelee(Unit const* pVictim) const; // tank: target comes at it or an enemy hits it (no ranged shot)
    void UpdateMeleeLeash();
    void UpdateBombWalk();                        // 23: bombed (Burning Adrenaline) non-target walks to spot bomb
    bool m_bombSpotMissingLogged = false;
    // 27 stacking-debuff hiding (profile "hide") and taunt swap (profile "tankswap")
    bool UpdateStackHide();                      // true while walking to / standing on spot hide
    bool UpdateTranqShot();                      // hunter: Tranquilizing Shot on the boss's frenzy (plan line tranq), in turn
    bool UpdateTauntSwap();                      // tank: taunts after the boss's swap spell landed on another tank
    bool HasTauntReady(Unit* pEnemy) const;
    bool UpdateBurstPrep();                       // 28 stage 4: boss starts a burst spell: tank cooldowns, shield, pre-heals
    bool UpdateLowHpCooldowns();                  // 2026-11-18 plan line lowhp: boss at or below it: tank + healer cooldowns
    bool SaveTankCooldowns() const;               // 2026-11-18: lowhp plan, boss above it: keep Shield Wall / Last Stand
    bool HoldDpsCooldowns() const;                // 2026-11-18: lowhp plan, boss 50%..lowhp: DPS keep their cooldowns
    bool HealHoldAtPull() const;                  // 2026-11-18: lever plans: no heals until the MT has 2000 threat
    mutable bool m_pullHealHoldLogged = false;
    mutable bool m_dpsCdHoldLogged = false;
    // 2026-11-18 Nefarian (user brief section D; plan lines ignore, phase2, sides, killfor, mc, fearcast, callheal,
    // calliceblock, callhold, spareranged, pausecall, gather; all off without those lines). PartyBotAI.cpp "Nefarian".
    void RefreshPlanCache() const;                // every PB_PLAN_CACHE_MS: plan extras copy, phase 2 boss, own side
    int8 ComputeSide() const;                     // 0 = side a, 1 = side b, -1 = no sides
    int8 GetEnemySide(Unit const* pUnit) const;   // nearest side spawn point to where the enemy was summoned (-1 = unknown)
    bool IsPhase2AddsFirst(Unit const* pUnit) const; // damage dealers: phase 2 boss while drakes / Bone Constructs fight
    bool IsNefHolder() const;                      // the tank that holds the phase 2 boss now (MT once free)
    bool IsNefBossTank() const;                    // a tank that may fight the phase 2 boss now (sides plans; else true)
    Unit* GetNefAddTarget(char const*& reason) const; // damage dealers: adds by victim (MT, healers, rest)
    mutable bool m_nefAnyAddsAlive = false;        // phase 2 boss up and side adds (any side) or gather adds fight
    mutable bool m_ownSideAddNow = false;          // an add of this bot's side fights (any phase)
    mutable bool m_nefSideAddsAnyAlive = false;    // phase 2 boss up and side adds (any side) fight (no constructs)
    bool IsNefOffSideAdd(Unit const* pUnit) const; // phase 1, melee + tanks: other side's add while the own side has one (not on own members)
    mutable uint32 m_nefAddTargetMs = 0;           // GetNefAddTarget cache
    mutable ObjectGuid m_nefAddTargetGuid;
    bool IsPlanIgnored(Unit const* pUnit) const;  // plan line ignore
    bool IsSideSpawned(Creature const* pCreature) const; // summoned at a side spawn point
    bool IsSidePhase() const;                     // phase 1 for this bot (side spots, side rules)
    bool IsPhase2Flying(Unit const* pUnit) const; // phase 2 boss not landed yet: no target
    bool IsNefEarlyMtHit(Unit const* pUnit) const; // MT on spot mt: he walks on the floor in its reach before he landed
    bool IsNefBossLeftToHolder(Unit const* pUnit) const; // tank that is no phase 2 boss tank: leaves him (not picked again)
    bool IsNefSpotInReach(Unit const* pBoss) const; // fearcast phase 2: own spot point within his melee reach (walk there)
    bool IsNefTotemTank() const;                  // off-tank free for the corrupted totems (user D)
    Unit* GetNefTotemTarget(char const*& reason) const; // user D: own corrupted totem (spread by group place)
    bool UpdateNefTotemAttack();                  // user D: tanks auto-attack only, casters wand a totem
    uint32 PathMoveFlags(float x, float y, float z) const; // boss plan: straight line when sight + floor are clear
    uint32 PathMoveFlags() const;                 // bot walks: straight path while a boss plan is on (no navmesh zig-zag)
    bool IsPartyEarthShaman() const;              // fearcast plans: the party's earth totem shaman (Earthbind P1, Tremor after landing)
    mutable bool m_flightHealHoldLogged = false;  // healer paused (heal threat on Nefarian before he lands)
    mutable uint32 m_nefTotemMs = 0;              // GetNefTotemTarget cache
    mutable ObjectGuid m_nefTotemGuid;
    bool m_nefEarlyHitLogged = false;
    bool IsPhase2DpsHeld(Unit const* pUnit) const; // phase 2 boss before the MT held him dpsdelay s (damage dealers)
    uint32 GetPlanBossEntry(PartyBotBossProfile const& profile) const; // phase 2 boss when he is up, else the plan entry
    bool UpdateNefarian();                        // phase spots, mc polymorph, fear prep, class calls, gather; true = tick used
    bool UpdateFearPrep();                        // warriors: Berserker Rage before the boss's fear cast (stance dance)
    bool GetFearCover(Creature* pBoss, ObjectGuid& holder, ObjectGuid& cover, bool& holderCovers) const; // his fear cast: who stops it
    bool IsFearGcdHeld(SpellEntry const* pSpell) const; // tank with a job in his fear cast: no other global-cooldown spell
    bool IsNefTremorShaman() const;               // fearcast: the Tremor shaman of the MT's party (spot tremor)
    uint32 GetSpareRangedEntry() const;           // spareranged: the ranged weapon of the pre-raid outfit (else the worn one)
    bool UpdateBowOff();                          // bowoff: bow off before his class call, Feign Death + Frost Trap, bow back after
    bool UpdateNefFacing();                       // MT: keeps his nose on the line landing point -> spot mt (within MT left/right)
    void UpdateNefPlace();                        // MT: fight report, Nefarian out of his place (edge or side); moves nobody
    bool UpdateMcPolymorph();                     // mage: polymorph a mind-controlled group member
    bool UpdateClassCalls();                      // Ice Block (mage call), hold spot (druid call), spare ranged weapon
    bool UpdateGatherAdds();                      // off-tanks 1+2: Challenging Shout on the gather adds, back to spot adds
    bool IsGatherTank() const;
    bool IsGatherPhase() const;
    mutable uint32 m_planCacheMs = 0;
    mutable PartyBotPlanExtras m_planCache;
    mutable int8 m_planSide = -1;
    mutable ObjectGuid m_phase2Guid;              // the phase 2 boss (alive), empty = phase 1
    bool IsHoldingTank(PartyBotTankSlotMap const& slots, Unit const* pUnit) const; // slotted tank holding adds (sides: MT leaving = no)
    static bool HasDispellableAuraBesides(Unit const* pTarget, uint32 mask, std::vector<uint32> const& skip); // plan line nodispel
    bool UseManaRune();                            // plan line manarune: Demonic Rune at or below pct mana
    bool UpdateNefTraps();                         // plan line traps: side hunters keep a Frost Trap on spot trapa / trapb
    bool IsNefTrapper() const;                     // one of the first 2 hunters of its side
    bool UpdateNefMtHeal();                        // plan line mthealers: an MT healer heals the MT first in phase 2
    bool IsNefLeftoverTank() const;                // side tank with adds on it after its side left: brings them to spot adds
    mutable bool m_nefMtHealer = false;            // one of the plan's MT healers (healer numbers 1..n)
    bool m_nefTrapsArmed = false;                  // boss go happened: traps may go down out of combat
    bool m_nefTrapsFought = false;                 // a fight ran since boss go (its end disarms)
    uint8 m_nefTrapJob = 0;                        // 0 idle, 1 walking to spot trapa/trapb, 2 on it, 3 feigned, 4 trap cast running
    uint32 m_nefTrapJobMs = 0;
    bool m_nefTrapSpotMissingLogged = false;
    bool UpdateCombatRebirth();                    // boss plan fight: a druid healer casts Rebirth on a dead tank
    ObjectGuid m_rebirthFailLoggedGuid;
    bool UpdateNefEarthbind();                     // phase 1: the side's Earthbind shaman keeps Earthbind Totem on spot earthbinda/b
    bool IsNefEarthbindShaman() const;             // lowest-numbered living shaman of its side, its side's Earthbind spot saved
    mutable bool m_nefWhiteHit = false;            // OT3/OT4 without adds white-hit the landed phase 2 boss (UpdateTankDuty)
    Player* GetNefSpotMtHolder() const;            // fearcast phase 2: the MT alive, else the tank bot on spot mt
    Player* GetNefCoverTank() const;               // fearcast phase 2: lowest-slot living off-tank that is not the holder
    bool IsNefFearCoverTank() const;
    bool m_nefWasCover = false;
    uint32 m_nefWayMs = 0;                         // walking through spot sidebway to the phase 2 spot since
    uint8 m_nefBindJob = 0;                        // 0 idle, 1 walking to its side's Earthbind spot, 2 totem cast running
    uint32 m_nefBindJobMs = 0;
    void ArmNefTraps() { m_nefTrapsArmed = true; m_nefTrapsFought = false; }
    mutable bool m_gatherPhase = false;
    mutable bool m_sideAddsAlive = false;         // side adds still fight while the phase 2 boss is up
    std::string m_nefSpotPhase;                   // phase the spot logic last saw: "1", "2", "gather" ("" = not yet)
    bool m_nefLeftSpot = false;                   // the phase change took the bot off its spot (no spot for that phase)
    uint32 m_nefStanceDanceMs = 0;                // tank switched to Berserker Stance for Berserker Rage
    bool m_nefSpareAddTried = false;              // hunter: spare ranged weapon added once (failures not retried)
    uint32 m_nefMainRanged = 0;                   // hunter: main ranged weapon in the bags while the spare is worn
    uint8 m_bowOffPhase = 0;                      // bowoff: 0 bow on, 1 off waiting for the call, 2 call came (back on soon)
    uint32 m_bowOffEntry = 0, m_bowOffMs = 0, m_bowOffCallMs = 0, m_bowOffLastLeft = 0, m_bowOffFdMs = 0;
    bool m_bowOffTrapDone = false;
    // 2026-11-19 Twin Emperors (plan line twins): seats = tank slots mt warrior A, ot1 warrior B, ot2 warlock A, ot3 warlock B,
    // ot4 backup warrior, ot5 backup warlock; side a/b = the plan spots boss_a / boss_b.
    struct TwinsView
    {
        Creature* pMelee = nullptr;       // Vek'nilash (spell immune, melee)
        Creature* pCaster = nullptr;      // Vek'lor (physical immune, caster)
        int8 meleeSide = -1, casterSide = -1;
        uint32 teleportLeftMs = 0;        // server timer, 0 = not fighting
        bool fight = false;               // an emperor fights
        bool preTeleport = false;         // the teleport comes within the plan's ahead seconds
        uint8 ahead = 5;
        bool justTeleported = false;      // the last teleport was less than PB_TWINS_AFTER_TELE_MS ago
    };
    static uint32 GetTwinsFlipMs(ObjectGuid const& meleeGuid); // when Vek'nilash's side last flipped (teleport), 0 = never
    bool IsTwinsPlan() const;
    bool GetTwinsView(TwinsView& view) const;
    static int8 UpdateTwinsMeleeSide(Creature const* pMelee, Creature const* pCaster, std::vector<PartyBotSpot> const& spots,
        bool fight);                                     // shared side of Vek'nilash, flips when he teleports (jump)
    int8 GetTwinsSideOf(WorldObject const* pObj) const; // nearer to spot boss_a (0) or boss_b (1); -1 = spots missing
    uint8 GetTwinsSeat(Player const* pPlayer) const;    // effective seat (a backup covers a dead seat), PB_TANK_SLOT_NONE = none
    Player* GetTwinsSeatHolder(uint8 seat) const;       // living player acting in that seat
    static bool IsTwinsWarriorSeat(uint8 seat) { return seat == PB_TANK_SLOT_MT || seat == PB_TANK_SLOT_OT1; }
    static bool IsTwinsWarlockSeat(uint8 seat) { return seat == PB_TANK_SLOT_OT1 + 1 || seat == PB_TANK_SLOT_OT1 + 2; }
    static int8 GetTwinsSeatSide(uint8 seat) { return seat == PB_TANK_SLOT_MT || seat == PB_TANK_SLOT_OT1 + 1 ? 0 :
        seat == PB_TANK_SLOT_OT1 || seat == PB_TANK_SLOT_OT1 + 2 ? 1 : -1; }
    std::string GetTwinsSpotName() const;
    bool IsTwinsForbidden(Unit const* pTarget) const;   // twins target rules (sides, immunities, gates, normal bugs)
    char const* GetTwinsForbidReason(Unit const* pTarget) const;
    Unit* GetTwinsPriorityTarget(char const*& reason) const; // hunters/mages: Explode bug, then Mutated bug
    bool IsTwinsEmperorHeld(TwinsView const& view, Creature const* pEmperor) const; // on its tank (DPS may attack)
    bool UpdateTwins();                                  // seats, healers, spots, pets; true = tick used
    bool UpdateTwinsWarrior(TwinsView const& view, uint8 seat);
    bool UpdateTwinsWarlock(TwinsView const& view, uint8 seat);
    bool WalkAroundTwinsCaster(Creature const* pLor, float toX, float toY, float toZ, float safe = 14.0f); // around an emperor
    bool IsTwinsCounterspellVictim(Creature const* pLor, Player const* pVictim) const; // mages Counterspell his Shadow Bolt on it
    bool TryTwinsCounterspell(TwinsView const& view);
    // 2026-11-20 pull catch (user: warlock head start + a healer, warrior near Vek'lor ready for the teleport): the warlock seat,
    // warrior seat and the pull priest of Vek'lor's side hold him at his platform until the first teleport.
    static void SetTwinsCatch(ObjectGuid leaderGuid, int8 catchSide, int8 meleeSide); // catchSide -1 = off
    bool GetTwinsCatch(TwinsView const& view, int8& catchSide) const;
    bool UpdateTwinsCatch(TwinsView const& view, uint8 seat);
    bool GetTwinsCatchPoint(Creature const* pLor, int8 side, float dist, bool low, float& x, float& y, float& z) const;
    bool TryTwinsWarriorRush(Unit* pTarget);             // Intercept (Berserker Stance for it) toward its emperor
    bool HasTwinsStairs() const;                         // spots stairs_a + stairs_b saved: healers 50/50 on them
    bool TryTwinsSoulstone();                            // before the pull: warlock n soulstones its assigned tank
    bool TrySoulstone();                                 // out of combat: warlock 1-4 keeps a soulstone on MT, OT1, priest 1, priest 2
    bool UpdateTwinsHeal(TwinsView const& view);
    int8 GetTwinsHealSide() const;
    void GetTwinsHealers(std::vector<std::pair<Player*, uint32>>& healers) const; // living healers in the map + healer number
    static int8 GetTwinsHealSideOf(uint32 number, std::vector<std::pair<Player*, uint32>> const& healers, int8 casterSide,
        bool* pKeeper = nullptr);
    Unit* GetTwinsGuardBug(char const*& zone) const;     // backup / spare warrior tanks: the Mutated bug to take; zone = where (log)
    void AddTwinsDangers(std::vector<PartyBotGroundDanger>& dangers) const; // Explode bugs (15 yd, 3 s)
    bool m_twinsPullJob = false;                         // twins pull: walks to its pull spot (boss_x / wl_x)
    bool m_twinsPullPriest = false;                      // twins pull: the priest that heals the catching warlock
    bool m_twinsPullHealer = false;                      // twins pull: the healer that follows the pulling warrior (pocket healer)
    uint32 m_twinsPullHealerMs = 0;                      // .. since the emperors fight
    uint32 m_twinsPocketMoveMs = 0;                      // .. its last walk order
    uint32 m_twinsPullBackMs = 0;                        // pulling warrior: builds threat on Vek'nilash before walking back, since
    uint32 m_twinsPullMeleeMs = 0;                       // .. in melee reach of him since
    bool m_twinsPullBackTeleport = false;                // .. started by a teleport landing him far from its boss spot (melee time only)
    bool m_twinsHoldBackDone = false;                    // .. its walk back of this hold started (no second fight-first)
    bool m_twinsBackPaused = false;                      // .. walk back paused at low health: fights him facing him
    bool UpdateTwinsPullHealer(TwinsView const& view);
    void MoveNextToTwinsCaster(Creature const* pLor);   // point walk next to Vek'lor (before a teleport)
    void GetTwinsWarlockStand(Creature const* pLor, float& x, float& y, float& z) const; // warlock seat: outside Burst, in reach
    float m_twinsStandX = 0.0f, m_twinsStandY = 0.0f;  // .. its last stand order
    uint32 m_twinsCatchPains = 0;                        // pull catch warlock: Searing Pains cast in this pull
    bool m_twinsRunBack = false;                         // .. catch over: walks back to its spot first
    bool m_twinsRunBackDone = false;                     // .. that walk was started in this pull
    bool m_twinsPainPending = false;                     // .. a catch Searing Pain is being cast (counted when it hit)
    float m_twinsPainThreat = 0.0f;                      // .. its threat on Vek'lor when that cast started
    bool m_twinsFireStay = false;                        // twins: stepped out of fire with its duty kept: stays there
    std::string m_twinsFireStaySpot;                     // .. while its spot is still this one
    bool m_twinsRearLogged = false;                      // twins melee: "steps behind him" logged for this step
    bool m_twinsCatchMember = false;                     // twins pull: in the catch at Vek'lor's platform (this tick)
    float m_twinsCatchRefX = 0.0f, m_twinsCatchRefY = 0.0f; // where Vek'lor stood when the catch point was computed
    float m_twinsCatchX = 0.0f, m_twinsCatchY = 0.0f, m_twinsCatchZ = 0.0f;
    float m_twinsCatchDist = 0.0f;                       // the catch point's distance (0 = none computed)
    bool m_twinsCatchOk = false;                         // a catch point was found at that distance
    uint32 m_twinsSafeWalkMs = 0;                        // pull priest: walking to its stair around both emperors since
    bool m_twinsSafeRouted = false;                      // .. its current walk was checked against both emperors
    bool m_twinsSlotSet = false;                         // its tank slot was set by the twins seat assignment
    // 34 Sapphiron (plan line sapphiron, user brief claude/SAPPHIRON_BRIEF.md, approved 2026-11-21): air phase spots, ice block
    // cover after Icebolt 5, the fixed Frost Breath zone, landing wait, decurse, tank healer replacement, potions, log lines.
    bool IsSapphPlan() const;
    bool UpdateSapphiron();                              // true = tick used
    std::string GetSapphSpotName() const;                // ground: tank slot / party spot p<N>; air: air<N> (MT keeps mt)
    bool UpdateSapphHide(Creature* pBoss, uint32 hoverMs, uint32 blockCount); // ice block cover from Frost Breath; true = walking / in cover
    void ReleaseSapphBlock();                            // gives its ice block place back
    bool UpdateSapphPotions();                           // frost protection / mana potion / Jujus in the fight; true = used one
    void UpdateSapphLogs(Creature* pBoss, uint32 pullMs); // Life Drain times, healer mana at 5/10 min, totem coverage
    void OnSapphDamage(Unit* pAttacker, uint32 damage, SpellEntry const* pSpell); // breath / aura / icebolt hit lines
    void AddSapphDangers(std::vector<PartyBotGroundDanger>& dangers) const; // Blizzard npcs + the trail they walk (try 2 fix 2)
    bool UpdateSapphTotem();                             // Frost Resistance Totem dropped again before heals (try 2 fix 6)
    void UpdateSapphStage(Creature* pBoss, uint32 blockCount); // air phase: walks near its nearest ice block early (try 3)
    Creature* GetSapphBoss() const;                      // Sapphiron near this bot (sapphiron plan), else nullptr
    bool IsSapphMtAhead() const;                         // dps / off-tanks may start: MT has 4000 threat (or 10 s); not sapph: true
    bool WalkAroundPoint(float cx, float cy, float toX, float toY, float toZ, float safe, char const* tag, char const* what,
        float* viaX = nullptr, float* viaY = nullptr);   // via: the waypoint it walks to (when it returns true)
    // 35 Kel'Thuzad (plan line kelthuzad, user brief KT_BRIEF.md, part 2 approved 2026-11-22): Stage start, phase 1 roles, 5:20 move,
    // MT pull to the middle, heal wait at 5:35.
    bool IsKtPlan() const;
    bool IsKtAddFighting() const;
    // After the 5:20 yell (the alcove adds are gone): the real phase is 2/3, or this bot is held in phase 1 by leftover adds.
    bool IsKtPostYell() const { return m_ktAddsLeft || m_ktPhase >= 2; }
    bool UpdateKtWeaverHold(uint32 now);                // off-tank: holds a leftover soul weaver from its side; true = tick used
    bool UpdateKelThuzad();                              // true = tick used
    std::string GetKtSpotName() const;                   // its spot in the current phase
    std::string GetKtSpotNameFor(uint8 phase, bool homeBusy) const; // .. in a phase (0 Stage, 1 phase 1, 2 yell, 3 phase 2)
    bool IsKtForbidden(Unit const* pTarget) const;       // soldiers for melee/tanks, phase 1 circle, MT clean, DPS wait
    bool UpdateKtShackle();                              // fix47: priests shackle up to 3 Guardians of Icecrown; true = tick used
    bool UpdateKtAddTank();                             // off-tanks pick up abominations / soul weavers; true = tick used
    bool UpdateKtFrostNova();                            // a mage roots a soldier that came close; true = cast
    void LogKtAdds(Creature* pKt, uint32 now);           // [KT] add positions every 5 s (one bot per raid)
    bool HasFreeKtOffTank() const;                       // an off-tank holds fewer than 2 abominations
    bool UpdateKtMeleeBehind(uint32 now);                // melee step behind an abomination a tank holds; true = moving
    float GetKtReach() const;                            // ranged: max range of its main spell with talents
    Unit* GetKtP1Target(char const*& reason) const;      // phase 1 target of a damage dealer (user priority list 2026-11-22)
    std::vector<Player*> GetKtRaid() const;              // living raid members in the map (bots and players)
    bool UpdateKtMageSoldierBlast();                     // fix53: mage emergency Fire Blast on a soldier within 12 yd; true = cast
    bool UpdateKtSoldierDots();                          // fix53: warlock Corruption / hunter Serpent Sting on near soldiers; true = cast
    uint32 m_ktDotDiagMs = 0;                            // fix55: last "soldier DoTs check" log line (every 5 s)
    uint32 m_ktWeaverLooseMs = 0;                        // fix60b: since when a weaver is off its tank (adds hold restart)
    bool m_ktSteppedIn = false;                          // fix62: phase 2 ranged stepped in toward him (hold point, not its spot)
    uint32 m_ktOutRangeMs = 0;                           // fix62: since when out of its reach of him
    void UpdateKtRangeStepIn(Creature const* pKt, std::vector<PartyBotSpot> const& spots, uint8 phase, uint32 now);
    bool m_ktSoldierDotCast = false;                     // fix56: UpdateKtSoldierDots is casting (CanTryToCastSpell lets the DoT through)
    bool IsKtAlcoveSafe(float x, float y) const;         // fix56: point keeps PB_KT_ALCOVE_SAFE from every alcove centre
    bool UpdateKtLifeTap();                              // fix55: KT phase 1 warlock Life Tap below 80% mana above 85% health
    bool IsKtAbomTarget(Unit const* pVictim) const;      // fix51: KT plan, victim an abomination (burst cooldowns, Concussion Blow)
    bool IsKtAbomSettledOnMe(Unit const* pAbom) const;   // fix52: it attacks me, stands in my reach, held 3 s (Concussion Blow)
    bool UpdateKtWarlockDots();                          // fix51: phase 1 warlock DoTs every held abomination above 30%; true = cast
    bool UpdateKtHealerDamage();                         // phase 1: a healer with nothing to heal hits a soldier / weaver
    ObjectGuid m_ktHealDmgGuid;                          // .. its last damage target (log once per target)
    bool UpdateKtConcussive();                           // a hunter slows a soldier that came close; true = cast
    void UpdateKtAddWatch(uint32 now);                   // acceptance lines: each soldier / weaver death, distance, reached
    void CheckKtWastedCast(uint32 now);                  // a cast interrupted because its add died (counted, logged)
    bool IsKtLogger() const;                             // the raid's first living bot writes the raid-wide lines
    // fix36 (user spec 2026-11-22 20:3x, claude/kt_layout.py): phase 2 layout, front tank, Chains threat wipe, no res in the fight.
    bool IsKtHoldOffBoss() const;                        // fix59: KT phase 2, a non-front tank keeps off him (not in the Chains rush)
    uint32 GetKtWipeAgeMs() const;                       // ms since the last Chains threat wipe (UINT32_MAX: none in the last 60 s)
    void UpdateKtWipe(uint32 now);                       // sees a fresh Chains aura on a raid member: wipe time
    Player* UpdateKtFrontTank(uint32 now);               // phase 2: the tank on spot mt (MT, OT1 while the MT is chained / after)
    Player* GetKtFrontTank() const;                      // .. the last one picked (nullptr: none yet)
    int GetKtMeleeHealCluster() const;                   // healer: 0 cluster a, 1 cluster b, -1 a ring healer
    bool UpdateKtClusterHeal();                          // melee-cluster healer: its 3 melee first; true = cast
    mutable std::string m_ktSlotName;                    // phase 2 slot of a melee / ranged / healer (GetKtSpotNameFor) ..
    mutable uint32 m_ktSlotMs = 0;                       // .. worked out at (kept 1 s: the roster walk is 40 x 40)
    mutable int m_ktHealCluster = -1;                    // GetKtMeleeHealCluster ..
    mutable uint32 m_ktHealClusterMs = 0;                // .. worked out at (kept 1 s)
    bool m_rebirthWalk = false;                          // fix41: walked into Rebirth range (back to its spot after the cast)
    bool UpdateKtFrostBlastHeal();                       // fix41: every healer heals the most hurt Frost Blast victim first
    bool UpdateKtFrostWard();                            // fix60b: mages keep Frost Ward up from the yell
    bool UpdateKtVolleyHeal();                           // fix57: before the next Volley, whoever it would kill first
    bool UpdateKtPolyWalk(SpellEntry const* pPoly);      // fix41: KT mage walks into Polymorph range of an un-CC'd chained member
    void UpdateKtWeaverWalk(float midX, float midY);     // fix43: KT mage / warlock walks toward a far weaver (max 19.5 yd out)
    uint32 m_ktWalkEndMs = 0;                            // fix49: when the last weaver walk ended
    // 36 Four Horsemen (plan line fourhorsemen, tactic V1 approved 2026-11-23): 4 corners (one Horseman each, his tank spot
    // <name>_tank and group spot <name>_group), mark-free spot rest. Every bot leaves a corner at the plan's rotate value of that
    // Horseman's mark and enters a corner only with 0 stacks of its mark (else it waits on rest). 8 tanks: 4 hold, 4 rest.
    bool IsFhmPlan() const;
    // 37 Patchwerk (plan line patchwerk, plan approved 2026-11-25): Hateful Strike hits the player with the most health among
    // the first 4 players on his threat list who stand in his melee reach, never his target while another one is there
    // (boss_patchwerk.cpp DoHatefulStrike). Soakers = living tank-slot players in his melee reach that he does not attack.
    bool IsPatchPlan() const;
    uint32 GetPatchSoakers(Creature* pBoss, float& lowest, std::string& lowestName) const; // count; lowest threat of them
    void UpdatePatchMeleeWait(Creature* pBoss, float myThreat, float room, uint8 stopPct, bool& hold); // melee: spot meleeout
    void UpdatePatchHealerTop();                         // log: a healer is his top threat after the MT died
    // 38 Thaddius (plan line thaddius, phase 1 tactic B approved 2026-11-25): Stalagg (side a) and Feugen (side b) on their tanks,
    // Magnetic Pull swaps the tanks (bots slid by the server), damage stops at the hold % until both adds are there, the MT and
    // every bot whose spot lies on his floor jumps down from its side's edge spot (drop_a / drop_b) to land_a / land_b.
    bool IsThadPlan() const;
    static void ThaddiusPull(Player* pBot, WorldObject const* pCaster); // boss_thaddius.cpp Magnetic Pull on a bot tank
    static void StartThadPull(ObjectGuid leaderGuid);    // B-Go: the side tanks walk to their adds
    static void ClearThadPull(ObjectGuid leaderGuid);    // plan on: no B-Go pending
    bool UpdateThaddius();                               // spots, jump down, tank duty, hold, side heals, pets; true = tick used
    bool UpdateThadSlide();                              // a server slide runs: the bot does nothing else (every world tick)
    std::string GetThadSpotName() const;
    bool IsThadForbidden(Unit const* pTarget) const;
    Unit* GetThadTarget(char const*& reason) const;
    // 39 C'Thun (plan line cthun, phase 1, user 2026-11-25 "whatever is easiest to code" = safe half): Dark Glare dodge. In the
    // Eye's 3 s Rotate Trigger cast the bots near its facing walk in to its middle; once the turn direction is known, a bot in
    // the rest of the sweep walks forward (ahead of the beam) to a saved point past the sweep end; after the glare: own spot.
    bool IsCthunPlan() const;
    bool UpdateCthun();                                  // the glare dodge; true = tick used (walking out of the beam's way)
    void UpdateCthunCast();                              // every world tick: stops its own cast when it must walk now
    bool UpdateCthunRush();                              // staggered rush wait (every world tick); true = waits its turn
    void UpdateQirajiMount();                            // AQ40 (user 2026-11-25 "get them scarab mounts"): ride to its spot
    bool IsCthunForbidden(Unit const* pTarget) const;    // in the glare: an enemy standing in the beam's way (not the Eye)
    // Ring point of a spread spot by the angle of the bot's pre_cthun wait point (order = the group's bots by guid, index = its own).
    uint32 GetCthunRingIndex(PartyBotSpot const& spot, std::vector<uint32> const& order, uint32 index) const;
    // 40 Noth (plan line noth, user 2026-11-26 NOTH_BRIEF.md): balcony = ignored (IsPlanIgnored), decursers remove the curse
    // first (also while holding back), off-tanks never build threat on him while the MT lives (his blinks wipe it).
    bool IsNothPlan() const;
    bool UpdateNoth();                                   // true = tick used (a curse removed)
    bool IsNothMtOnly() const;                           // the MT lives: only it builds threat on Noth (blinks wipe threat)
    void LogNoth(Creature* pNoth);                       // raid-wide [Noth] lines (first living bot)
    // 41 Maexxna (plan line maexxna, user 2026-11-26 MAEXXNA_BRIEF.md): everyone but the MT waits on pre_raid, Web Wraps are in
    // the kill line although they never fight, [Maex] log lines; Web Spray pre-heal by the burst timer (burst .. every).
    bool IsMaexPlan() const;
    bool UpdateMaex();                                   // Necrotic Poison on a tank cured first; the [Maex] log (first living bot)
    bool MayShamanCure() const { return IsMaexPlan() || IsFaerPlan(); } // shaman Cure Poison / Cure Disease (new 2026-11-26): Maexxna + 48 Faerlina plans only
    bool IsMaexHold(Unit const* pTarget) const;          // damage dealers leave her alone at <= 34% until the next Web Spray
    void LogMaex(Creature* pMaex);
    SpellEntry const* GetTimedBurstDue(Creature* pBoss) const; // burst .. every: the timed burst due within PB_BURST_PREP_MS
    // 42 Gluth (plan line gluth, user 2026-11-26 GLUTH_BRIEF.md): MT/OT1/OT2 tank him (Mortal Wound swap by threat, he is taunt
    // immune), OT3+OT4 hold the Zombie Chows on their spots away from him (he eats every chow within 15 yd), only decimated chows
    // (5%) are killed (ranged kill line, mages Arcane Explosion as they walk past), Berserker Rage + Tremor against his Roar.
    bool IsGluthPlan() const;
    bool UpdateGluth();                                  // true = tick used (Berserker Rage, Arcane Explosion / Frost Nova)
    uint8 GetGluthJob(Unit const* pUnit) const;          // 0 none, 1 Gluth tank (MT/OT1/OT2), 2 chow tank (OT3/OT4; OT2 once both died)
    bool IsGluthForbidden(Unit const* pTarget) const;    // chows: only chow tanks (decimated: damage dealers); Gluth: not chow tanks
    bool IsGluthSwapFrom() const;                        // this tank hands him over (Mortal Wound stacks): it stops attacking
    bool IsGluthSwapTo() const;                          // this tank takes him over: no threat cap
    Unit* GetGluthHolder() const;                        // the Gluth tank he attacks now (healjob mt)
    static float GetGluthChowUrgency(Unit const* pUnit, Creature const* pGluth); // decimated chow: walking first, then nearest to him; -1 = not one
    Creature* FindGluthForKillLine() const;              // Gluth while the gluth plan is on, else nullptr
    bool HasGluthDecimatedChowNear() const;
    char const* GetDpsStopReason(Creature const* pBoss) const; // threat timer mode: why damage dealers stop now (nullptr = no stop)
    bool HoldOffBoss(Creature* pBoss);                   // the threat hold itself: no attacks / casts on him (adds are fought)              // a decimated chow within 40 yd (damage dealers do not bandage)
    // 43 Loatheb (plan line loatheb): heal queue on his target (Corrupted Mind: one heal a minute per healer), spore groups of 5 taking
    // turns (spots spore_a / spore_b), Greater Shadow Protection Potions for Inevitable Doom, melee bandage on spot bandage.
    bool IsLoathebPlan() const;
    bool UpdateLoatheb();                                // true = tick used (queue heal, healer damage, spore trip, bandage step-out)
    bool IsLoathebForbidden(Unit const* pTarget) const;  // spores: only the group whose turn it is, once its members are in 10 yd
    bool IsLoathebHelpBlocked(SpellEntry const* pSpellEntry) const; // a helpful spell that would start / renew the healing lock
    bool UpdateLoathebSurvival();                        // Healthstone / potions / bandage rules of the plan (true = tick used)
    bool IsLoathebBandageBlocked() const;                // Doom on the bot (its hit would break the bandage)
    int8 GetLoathebSporeSide() const;                    // spore point of this Loatheb spawn: 0 a, 1 b, -1 unknown (boss script data)
    static std::vector<std::string> GetLoathebAssignText(Group* pGroup, ObjectGuid leaderGuid, PartyBotPlanExtras const& ex); // Show numbers / panel
    // 44 Grobbulus (plan line grobbulus): station hops of the tank he hits, injection walk to a drop point behind him + delayed
    // cleanse, melee / OT1 leave while the MT carries it, Poison Clouds as growing ground dangers; [Grobb] log lines.
    bool IsGrobbPlan() const;
    bool UpdateGrobb();                                  // true = tick used (hop, drop walk / wait, melee walk to the camp)
    bool IsGrobbForbidden(Unit const* pTarget) const;    // melee / OT1: him while slimes-only or the MT carries the injection
    bool IsGrobbCleanseBlocked(Player const* pMember) const; // injection on a member that is not on its drop point yet
    void AddGrobbDangers(std::vector<PartyBotGroundDanger>& dangers) const; // Poison Clouds (radius grows 2 -> 20 yd in 60 s)
    bool GetGrobbStation(float& x, float& y, float& z) const; // the station the tank he hits holds now (false = none / spot mt)
    static std::vector<std::string> GetGrobbAssignText(Group* pGroup, ObjectGuid leaderGuid, PartyBotPlanExtras const& ex); // Show numbers / Check
    // 45 Anub'Rekhan (plan line anubrekhan): the MT runs the saved route mt k1..k4 mtb at Locust Swarm (side flips), a hunter of the
    // MT's party runs along with Aspect of the Pack, everyone else waits on spot swarm, guard tanks hold their crypt guards; [Anub] lines.
    bool IsAnubPlan() const;
    static uint8 GetSpotParty(Player const* pMember);    // party for party spots (p<n>, air<n>): see the Anub'Rekhan section
    bool UpdateAnub();                                   // true = tick used (route run, pack run, swarm walk, guard fetch / taunt)
    bool UpdateAnubWebPause(uint32 fightS);              // damage dealers wait on a guard right after its Web (no target switch)
    bool IsAnubForbidden(Unit const* pTarget) const;     // him during the swarm for everyone but his target
    bool GetAnubMtSpot(float& x, float& y, float& z) const; // side B: spot mtb (false = side A / none)
    uint8 GetAnubGuardJob() const;                       // this tank's guard job: 1, 2, 3 (extra), 0 none
    bool IsAnubGuardBusy() const;                        // guard tank and a crypt guard of its job (or one without a living tank) lives
    int8 GetAnubSide() const;                            // 0 A (spot mt end), 1 B (spot mtb end), -1 no fight
    static std::vector<std::string> GetAnubAssignText(Group* pGroup, ObjectGuid leaderGuid, PartyBotPlanExtras const& ex); // Show numbers / Check
    // 46 Heigan the Unclean (plan line heigan): everyone on the floor stands on the section spot that is safe at the next eruption tick
    // (mt = section 1, s2, s3, s4; the server's order 1-2-3-4-3-2, counted from the real ticks), casters on spot plat in phase 1,
    // teleported bots walk tun1.. to spot mouth and step in after a tick; [Heigan] log lines.
    bool IsHeiganPlan() const;
    bool UpdateHeigan();                                 // true = tick used (pre-tick step back to its spot, MT step)
    std::string GetHeiganSpotName() const;               // its spot now ("" = the normal rules)
    bool IsHeiganCastBlocked(SpellEntry const* pSpellEntry) const; // a cast that would still run at its next section walk
    static std::vector<std::string> GetHeiganAssignText(Group* pGroup, ObjectGuid leaderGuid, PartyBotPlanExtras const& ex); // Show numbers / Check
    // 47 Gothik the Harvester (plan line gothik): live / dead side split by the combat gate, nothing crosses the shut gate, B-Go pull by
    // a live mage, ghost hold, his side's tank taunts him after each teleport, gate-open merge; [Gothik] log lines.
    bool IsGothikPlan() const;
    bool UpdateGothik();
    std::string GetGothikSpotName() const;               // its side spot ("" = the normal rules)
    bool IsGothikForbidden(Unit const* pTarget) const;   // other side while the gate is shut, immune Gothik, pace hold, ghosts for casters
    bool IsGothikOffSide(Unit const* pUnit) const;       // gate shut and the unit stands on the other side of it
    bool GetGothikKillOrder(std::vector<uint32>& order) const; // the plan's order for this bot (false = not this plan)
    static int8 GetGothikAssignedSide(Group* pGroup, ObjectGuid leaderGuid, Player const* pMember, PartyBotPlanExtras const& ex); // 0 live, 1 dead
    static std::string GetGothikPullerName(Group* pGroup, ObjectGuid leaderGuid);
    static std::vector<std::string> GetGothikAssignText(Group* pGroup, ObjectGuid leaderGuid, PartyBotPlanExtras const& ex); // Show numbers / Check
    // 48 Grand Widow Faerlina (plan line faerlina): OT1 / OT2 hold the Followers, OT3 / OT4 two Worshippers each on their spots; the
    // worshippers are never attacked by anyone else; the Mind Control priest walks to spot mcpriest before each Enrage, controls a
    // worshipper, walks it to her and casts Widow's Embrace (kills it, removes her Enrage); [Faer] log lines.
    bool IsFaerPlan() const;
    bool UpdateFaerlina();                               // add tank jobs; the raid-wide [Faer] state; true = tick used
    bool UpdateFaerMcJob();                              // the Mind Control priest (owns the bot like the orb job); true = tick used
    bool IsFaerForbidden(Unit const* pTarget) const;     // a worshipper for everyone but its tank
    Unit* GetFaerTankTarget() const;                     // add tank: the add it keeps (nullptr = no job now: generic tank rules)
    bool IsFaerMcPriest() const;                         // this bot does the Mind Control now
    static std::vector<std::string> GetFaerAssignText(Group* pGroup, ObjectGuid leaderGuid, PartyBotPlanExtras const& ex); // Show numbers / Check
    // 49 Instructor Razuvious (plan line razuvious): only a Mind-Controlled Deathknight Understudy tanks him. Two priests take turns: the next
    // one controls a fresh understudy before the tanking control ends, it waits beside him and taunts (+ Shield Wall) at the swap; Shield
    // Wall before each Unbalancing Strike; OT1-OT4 hold the free understudies (no damage on them); the MT takes him only while he is loose;
    // healers heal the tanking understudy; hidecast hides casters from Disrupting Shout; [Raz] log lines.
    bool IsRazPlan() const;
    bool UpdateRazuvious();                              // OT / MT jobs, B-Go MT pull, the raid-wide [Raz] state; true = tick used
    // User 2026-11-30 (Razorgore): corner tanks fetch the adds to their corner (taunt, walk back; mages tanked where they stand).
    bool m_vaelDrag = false;                             // Vael: the tank on spot mt walks him back to his pull place
    uint32 m_vaelDragMs = 0;                             // .. last hold-point update
    bool UpdateRazorgoreAdds();                          // true = tick used
    ObjectGuid m_rzgGrabGuid;                            // corner tank: the add it fetches
    ObjectGuid m_rzgLogGuid;                             // .. fetch log once per add
    uint32 m_rzgMoveMs = 0;                              // .. last walk order
    bool m_rzgOn = false;                                // .. Razorgore plan corner tank this tick (no leash for its adds)
    bool m_rzgBackLogged = false;                        // .. walk-back log once
    bool UpdateRazMcJob();                               // a Mind Control priest (owns the bot like the orb job); true = tick used
    bool IsRazForbidden(Unit const* pTarget) const;      // understudies for everyone; him for tanks unless the MT and he is loose
    bool IsRazTankUnderstudy(Unit const* pUnit) const;   // a group member's controlled understudy (heal it like a tank)
    uint8 GetRazMcState() const { return m_razMc; }      // Mind Control job state (0 = none)
    static std::vector<std::string> GetRazAssignText(Group* pGroup, ObjectGuid leaderGuid, PartyBotPlanExtras const& ex); // Show numbers / Check
    bool CastBerserkerRageStance(char const* why);       // Berserker Rage, Berserker Stance first (fearcast plans, Gluth)
    void TickGluthState(Creature* pGluth, PartyBotGluthState& st, uint32 now); // raid-wide state + [Gluth] lines (s_gluthMutex held)
    bool IsFhmFury() const { return m_fhmFury; } // a fury warrior tanking while the plan is on (roster: still a melee line)
    static void StartFhmPull(ObjectGuid leaderGuid);     // B-Go: the 4 corner tanks walk to spot pull, the rest waits
    static void ClearFhmPull(ObjectGuid leaderGuid);     // plan on / Get in position: no B-Go pending
    static std::string CheckFhmSpots(std::vector<PartyBotSpot> const& spots, Map const* pMap); // Spots step rules ("" = ok)
    // Corner groups of the healers and damage dealers (tanks rotate on their own): guid -> (start corner, healer order 0-2 in it).
    // Class-balanced: 3 healers per corner (shamans spread), one warlock (Imp) per corner, melee never on Zeliek.
    static std::map<ObjectGuid, std::pair<int8, uint8>> GetFhmGroupPlan(Group* pGroup, ObjectGuid leaderGuid);
    bool UpdateFourHorsemen();                           // spots, corner moves, fury tank role; true = tick used
    bool UpdateFhmTankRotation();                        // the tank hand-off on a corner (from UpdateTankRotation)
    void OnFhmRevived();                                 // first tick alive again: a tank gives up its corner job
    void ResetFhmFight();                                // fight over / Ready: no corner, rotation not started (spot stage)
    std::string GetFhmSpotName() const;                  // its spot now
    int8 GetFhmStartCorner() const;                      // first corner (group / tank order), -1 = a resting tank
    uint8 GetFhmFirstLeave() const;                      // marks of its first corner (healers staggered 1 / 2 / 3)
    bool IsFhmHolder() const;                            // a tank whose corner Horseman attacks it
    bool IsFhmForbidden(Unit const* pTarget) const;      // other corners' Horsemen, spirits, Zeliek for melee
    Unit* GetFhmTarget(char const*& reason) const;       // the Horseman of its corner
    void AddFhmDangers(std::vector<PartyBotGroundDanger>& dangers) const; // Void Zones
    void GetFhmDetour(float& x, float& y, float& z) const; // a point beside a Void Zone on the way to x y z
    bool FhmWayBlocked(float tx, float ty, float tz, float maxLen) const; // a Void Zone on the straight way ahead (not the one it is in)
    bool IsFhmMarkFree(float x, float y, int8 except = -1) const; // x y is out of the mark range of every Horseman, alive or dead (its spirit)
    bool UpdateFhmPullShield();     // 4HM B-Go: priests shield the corner tanks before they fight (no threat)
    Creature* GetFhmHorseman(int8 corner) const;         // the living Horseman of a corner (nullptr: dead / not here)
    uint8 GetFhmStacks(int8 corner) const;               // its stacks of that Horseman's mark
    int8 m_fhmCorner = -1;                               // corner (Horseman index) it stands on / walks to; -1 = none (rest)
    int8 m_fhmLast = -1;                                 // the corner it left last (the next one is clockwise from it)
    uint8 m_fhmLeaveAt = 0;                              // marks it takes on this corner; 0 = rotation not started
    bool m_fhmStarted = false;                           // started its first corner this fight
    bool m_fhmFury = false;                              // a fury warrior acting as tank while the plan is on
    uint32 m_fhmSyncMs = 0;                              // last spot sync
    uint32 m_fhmTauntMs = 0;                             // last hand-off taunt
    uint32 m_fhmShoutMs = 0;                             // last hand-off Challenging Shout (6 s fixate, no threat)
    uint32 m_fhmOverLogMs = 0;                           // last "over the stack limit" line
    uint32 m_fhmHealHoldLogMs = 0;                       // last "holds heals" line (healer heal-threat gate)
    int8 m_fhmRunTo = -1;                                // a Horseman attacks it: it runs to his tank spot (-1 = no)
    uint32 m_fhmOutReachMs = 0;                          // a corner tank out of its Horseman's melee reach since
    uint32 m_fhmNoStepLogMs = 0;                         // last "no free point in his reach" log line
    uint32 m_fhmPetHeelMs = 0;                           // last pet "stay at the heels" order on Zeliek's corner
    uint32 m_fhmMeteorWaitMs = 0;                        // waiting outside Thane's Meteor range since (walking into his corner)
    uint32 m_fhmRestCheckMs = 0;                         // last "rest place in a mark range?" check (IsFhmMarkFree)
    uint32 m_fhmGroupNextMs = 0;                         // next "group place in another mark range?" check
    float m_fhmWalkX = 0.0f, m_fhmWalkY = 0.0f, m_fhmWalkZ = 0.0f; // its own walk's point (ReturnToHoldSpot), Void Zone re-check
    bool m_fhmWalkSet = false;
    uint32 m_fhmWalkCheckMs = 0;                         // last re-check of that walk's way
    uint32 m_fhmWalkWaitMs = 0;                          // waiting outside a Void Zone on its way since (no way round)
    bool m_fhmGrabbed = false;                           // a corner tank: its Horseman attacked it on this corner (pull done)
    bool m_fhmIncoming = false;                          // a tank walking in to take a corner over (claimed, not yet holding)
    int8 m_fhmStart = -2;                                // its first corner, worked out once per fight (-2 = not yet, -1 = rest)
    mutable ObjectGuid m_fhmGuid[4];                     // the Horsemen (looked up every 2 s)
    mutable uint32 m_fhmGuidMs = 0;
    ObjectGuid m_ktWalkGuid;                            // fix45: the weaver of the current walk
    bool m_ktWeaverWalk = false;                        // .. walked off its spot for that
    bool m_polyWalk = false;                            // .. walked off its spot for that (back once nothing is left to sheep)
    uint32 m_ktSelfResLogMs = 0;                         // fix41: self-res wait for the Volley logged (0: not yet this death)
    uint32 m_ktClusterMs = 0;                           // melee: last move of its cluster point round him
    uint32 m_ktAddsLeftMs = 0;                         // after the yell: phase 1 soldiers / weavers still fighting (checked every 500 ms)
    bool m_ktAddsLeft = false;
    uint32 m_ktAddsSeenMs = 0;                         // fix53: last time a holding add was seen (the hold ends PB_KT_ADDS_RELEASE_MS later)
    uint32 m_ktFightsMs = 0;                           // fix42: when he started fighting (raw phase 3), 0 = not
    bool m_ktDetonateOut = false;                        // walked out of the stack for Detonate Mana
    mutable uint32 m_ktPickMs = 0;                       // phase 1 target pick cache (250 ms)
    mutable ObjectGuid m_ktPickGuid;
    mutable char const* m_ktPickReason = "";
    uint32 m_ktWatchMs = 0;                              // last add watch scan
    float m_ktStackX = 0.0f, m_ktStackY = 0.0f;          // centre of spot kt_p1 (the stack; anchor_middle if missing)
    ObjectGuid m_ktCastGuid;                             // the add its current cast aims at ..
    uint32 m_ktCastId = 0;                               // .. that spell ..
    uint32 m_ktCastEndMs = 0;                            // .. and when the cast would end
    bool m_raidPoisonChosen = false;                     // rogue: Instant Poison on both weapons chosen (UpdateOutOfCombatAI_Rogue)
    uint8 m_ktPhase = 0;                                 // 0 not started, 1 phase 1, 2 the 5:20 yell, 3 phase 2 (he fights)
    bool m_ktHomeBusy = false;                           // he still stands within 12 yd of anchor_kthome
    bool m_ktMtWalk = false;                             // phase 2: the MT has threat and walks him to the middle
    bool m_ktMidValid = false;                           // anchor_middle known (m_ktMidX / Y)
    float m_ktMidX = 0.0f, m_ktMidY = 0.0f;
    uint32 m_ktStartMs = 0;                              // the encounter was seen IN_PROGRESS since
    uint32 m_ktP2Ms = 0;                                 // phase 2 began at
    uint32 m_ktArriveMs = 0;                             // he arrived on the middle at (damage dealers start 3 s later)
    uint32 m_ktSyncMs = 0;                               // last walk to a phase spot
    uint32 m_ktTriggerMs = 0;                            // MT: start trigger last sent
    mutable uint32 m_ktHeldLogMs = 0;                    // wait log throttle
    ObjectGuid m_ktGrabGuid;                             // off-tank: the add it walks to
    ObjectGuid m_ktWeaverGuid;                           // off-tank after the yell: the soul weaver it holds from the side
    float m_ktWeaverSide = 1.0f;                         // .. which side (+1 / -1 along the circle), fixed when it took it
    uint32 m_ktWeaverMoveMs = 0;                         // .. last walk order
    uint32 m_ktGrabMs = 0;
    ObjectGuid m_ktGrabEndGuid;                          // the add of the last grab that ended ..
    uint32 m_ktGrabEndMs = 0;                            // .. at (no new grab on it for 3 s)
    uint32 m_ktAddLogMs = 0;                             // last add position line
    uint32 m_ktBehindMs = 0;                             // last step behind an abomination
    uint32 m_ktMeetMs = 0;                               // off-tank: last walk to the meeting point
    bool m_ktAbomIn = false;                             // off-tank: holds an abomination at the stack edge
    uint8 m_sapphPhase = 0;                              // 0 ground, 1 air, 2 cover (ice block), 3 landing wait
    ObjectGuid m_sapphBlockGuid;                         // ice block it hides behind
    float m_sapphHideX = 0.0f, m_sapphHideY = 0.0f, m_sapphHideZ = 0.0f;
    bool m_sapphBreathSeen = false;                      // the Frost Breath cast was seen in this air phase
    uint32 m_sapphBreathEndMs = 0;                       // .. its cast ended (landed) at
    uint32 m_sapphLifeDrainMs = 0;                       // Life Drain on this bot since (log)
    uint32 m_sapphAuraTicks = 0;                         // Frost Aura ticks logged in this fight
    uint32 m_sapphAuraLastMs = 0;
    uint8 m_sapphManaLogged = 0;                         // healer mana lines logged (5 / 10 min)
    bool m_sapphTotemLogged = false;                     // totem coverage line 60 s after the pull written
    uint32 m_sapphLandedMs = 0;                          // he landed at (totem coverage line 15 s later; 0 = none due)
    uint32 m_sapphWalkLogMs = 0;
    bool m_sapphViaSet = false;                          // pre-pull walk-around: waypoint it walks to (no new order before it)
    float m_sapphViaX = 0.0f, m_sapphViaY = 0.0f;
    uint32 m_sapphViaMs = 0;                             // try 8: when it set that waypoint
    uint32 m_sapphBlockCount = 0;                        // ice blocks standing when it picked its cover (a new one: pick again)
    uint32 m_sapphStageCount = 0;                        // ice blocks standing at its last staging pick (try 3)
    bool m_sapphNoCover = false;                         // its last pick found no cover (next look 1 s later or at a new block)
    bool m_twinsDrag = false;
    uint32 m_twinsPullWalkMs = 0;                       // warrior puller: last walk order to Vek'nilash                            // warrior: brings Vek'nilash back (he is on someone else)
    mutable uint32 m_twinsViewMs = 0;
    mutable int8 m_twinsHealSide = -1;                   // healer side cache (GetTwinsHealSide) ..
    mutable uint32 m_twinsHealSideMs = 0;                // .. computed at
    mutable int8 m_twinsHealKeeper = -1;                 // last logged keeper state (1 keeper, 0 follows Vek'lor)
    mutable ObjectGuid m_twinsMeleeGuid, m_twinsCasterGuid;
    uint32 m_twinsSpotLogMs = 0;
    std::string m_twinsJobLogged;                        // last logged job (log on change)
    float m_nefLandX = 0.0f, m_nefLandY = 0.0f;   // where the phase 2 boss landed (facing reference)
    uint32 m_nefFaceMoveMs = 0;                   // MT facing correction: last step
    bool m_nefFaceMissingLogged = false;
    bool m_nefOffPlace = false;                   // he stands out of his place (fight report)
    uint32 m_nefOffSinceMs = 0;
    ObjectGuid m_dispelWalkGuid;                  // plan dispel: walking into dispel range of this tank (spot return paused)
    uint32 m_dispelWalkMs = 0;
    uint32 m_holdRetryMs = 0;                     // boss plans: no progress to the saved spot: retry walking after this time
    bool m_nefSideLogged = false;                 // fearcast: "in his front/tail" logged for this step
    bool m_nefSpareFailLogged = false;
    uint32 m_nefLandMs = 0;                       // phase 2 boss started chasing (landed)
    uint32 m_nefFearCastMs = 0;                   // his last fear cast start
    Spell const* m_nefFearCast = nullptr;
    uint32 m_nefFlameStartMs = 0;                 // his last breath (plan burst spell) cast start / end (manarune)
    uint32 m_nefFlameEndMs = 0;
    Spell const* m_nefFlameCast = nullptr;
    uint32 m_nefMtSinceMs = 0;                    // since when the MT is his target (dpsdelay)
    uint32 m_nefIceBlockMs = 0;                   // mage call: Ice Block cast (cancelled once the call aura is gone)
    bool m_nefHoldLogged = false;
    uint32 m_nefSpareCheckMs = 0;
    mutable uint32 m_nefDpsHeldLogMs = 0;
    uint32 m_burstPrepMs = 0;                   // 28 stage 4: last burst this bot prepared for
    bool m_burstPotionDone = false, m_burstCooldownDone = false; // 28 stage 4: tank, this cast
    ObjectGuid m_burstHealGuid;                   // 28 stage 4: pre-heal target (not cancelled as wasted)
    uint32 m_burstHealUntilMs = 0;
    void UpdateBackupTakeover();                  // 2026-11-17: a backup tank takes a front tank spot no living tank holds
    uint32 m_backupCheckMs = 0;
    bool m_hiding = false;
    bool m_hideForPull = false;                  // 27: melee waiting out the pull timer on spot hide
    bool m_hideForCast = false;                  // 2026-11-17 plan line hidecast: hiding from the boss's next breath
    bool m_hideCastSeen = false;                 //     the breath's cast was seen while hiding (back once it is over)
    char const* CastHideDue(Creature* pBoss, PartyBotPlanExtras const& extras) const; // why to hide now (nullptr: no)
    bool IsCastHideGroupOn(PartyBotPlanExtras const& extras) const;
    bool PrepareTankBeforeHide(PartyBotPlanExtras const& extras); // healer: shield / HoT on the tank, then hide
    void UpdatePetHide(char const* castWhy);     // 2026-11-17: the pet hides with its owner (dismissed if it can't follow)
    bool m_petDismissedForFight = false;         //     no pet summoned again until the fight is over
    bool m_petHid = false;                       //     the pet hid with this bot: send it at the target again
    uint32 m_castPrepMs = 0;                     //     last breath prepared for
    bool UpdatePlanCures();                      // 2026-11-17 plan line cure: items on afflictions
    std::map<uint32, uint32> m_cureAuraSinceMs;  //     aura -> first seen (ms)
    bool CastShimmerSpell(Unit* pVictim);        // 2026-11-17 plan line shimmer: the spell of the school he is weak to
    bool IsBossLowHpFocus() const;               // 2026-11-17 plan lines lowhp / healfocus: healers on the boss's target
    bool UpdateHealFirst();                      // 2026-11-17 plan line healfirst
    bool UpdateAssignedHeal();                   // 2026-11-17 plan line healjob
    uint8 GetSupplyFor(std::vector<std::pair<std::string, uint8>> const& list) const; // 2026-11-17 cure .. supply per assignment
    bool m_lowHpFocusLogged = false;
    uint32 m_shimmerLoggedSchool = UINT32_MAX;   //     last school logged by CastShimmerSpell
    bool UpdateFelhunterDispel(PartyBotPlanExtras const& extras); // 2026-11-17: felhunter Devour Magic on the plan's auras
    bool CastPlanDispel(PartyBotPlanExtras const& extras);       // 2026-11-17: plan line dispel order
    void StartLeverJob();                        // 2026-11-17: the lever hunter's job (lever, then its hide spot)
    bool UpdateLeverJob();
    uint8 m_leverJob = 0;                        //     PB_LEVER_JOB_*
    uint32 m_leverJobMs = 0;
    bool UpdateStunCover();                      // 2026-11-17: off-tank tanks on spot mt while the MT is stunned
    bool m_stunCover = false;
    uint32 m_hideStartMs = 0;
    bool m_hideArrived = false;
    bool m_hideTankStayLogged = false;            // 28 stage 4: "stays, no other tank ready" logged
    bool OtherTankReady(Player const* pExcept) const; // 28 stage 4: a tank (not pExcept, not the one he hits) can taunt now
    bool m_hideSpotMissingLogged = false;
    ObjectGuid m_swapBossGuid;                   // boss whose swap spell hit this tank last
    mutable uint32 m_swapHitMs = 0;              // when (0 = none or taunted already; others taunt within PB_SWAP_WINDOW_MS)
    // 20b: an off-tank on a tank pull waits until the boss has been on another tank for a few seconds.
    void StartOffTankDelay(Unit* pBoss, bool walkNow = false); // walkNow (23 hostile pull): to the slot spot at once
    bool UpdateOffTankDelay();                    // true while waiting (no role duty)
    bool UpdateOffTankThreatHold();               // 23: true while an off-tank stays under the holding tank's threat
    void OnDamageTaken(Unit* pAttacker, uint32 damage, SpellEntry const* pSpell) override;
    void OnSpellHitBy(Unit* pCaster, SpellEntry const* pSpell) override; // 28 stage 4: taunt swap trigger
    void FaceBossOnSpot();                        // 23: on its spot, no target: face the active profile's boss
    void ReleaseOffTankHold(char const* why);
    // 20b: the top live tank on its role spot runs out for a boss on a non-tank, taunts, walks it back.
    bool UpdateSpotGrab();                        // true while running out / chasing
    void StartSpotGrab(Unit* pBoss, std::string const& spotName, float x, float y, float z);
    void EndSpotGrab(char const* why, bool backToSpot);
    Unit* FindTauntImmuneBossFighting() const;
    bool UpdateThreatCap();                       // true while this damage dealer holds back for threat
    bool UpdateThreatDrop();
    SpellEntry const* GetAssignedBossCurse() const; // 20b: warlock 1 Curse of Shadow, warlock 2 Curse of the Elements
    bool UpdateBossCurse();
    ObjectGuid m_bossCurseLoggedGuid;             // 20b: boss whose curse reach problem was logged
    bool m_feignTrapPending = false;              // 25: raid Feign Death loop: lay the Frost Trap while feigned
    uint32 m_threatFeignTime = 0;                 // 20b: Feign Death cast for threat at (ms), 0 = none                      // 20b: Feint / Fade / Feign Death / Vanish / Ice Block on bosses
    SpellEntry const* ChooseTotem(TotemSlot slot) const override;
    mutable std::string m_totemChoiceLogged;     // 20b: last logged totem choice
    void EndThreatCap(char const* why);
    void HandOverCamp(ObjectGuid deviceGuid, uint32 dbGuid);
    bool IsBossOnTankNear() const;
    // 20b: a sweep rogue camps the device that reaches a role spot and disarms it whenever it re-arms.
    void SetCampDevice(ObjectGuid guid, uint32 dbGuid);
    bool IsCamping() const { return !m_campGuid.IsEmpty(); }
    void SetStealthOrder(bool on) { m_stealthOrder = on; }
    // 25: Razorgore's Orb of Domination (.partybot orb): walk to the orb, click it, steer the possessed boss from
    // egg to egg (the orb egg last), click again whenever the control ends, until all eggs are broken.
    void StartOrbJob(ObjectGuid orbGuid);
    bool IsOrbJobActive() const { return m_orbState != PB_ORB_NONE; }
    bool PetMayAttack(Unit const* pVictim) const;  // 20b: never near an idle world boss
    bool UpdateCampJob();                         // true while camping (encounter layer)
    void EndCamp(char const* why);
    // Loose enemies: any, bosses only (claims by other tanks ignored), or no bosses.
    enum LooseBossFilter { PB_LOOSE_ANY, PB_LOOSE_BOSSES_ONLY, PB_LOOSE_NO_BOSSES };
    Unit* SelectLooseEnemy(PartyBotTankSlotMap const& slots, LooseBossFilter filter = PB_LOOSE_ANY) const;
    // Boss (19b): rank 3 creature or an enemy with one of this bot's focusmark icons (not skull).
    bool IsBossTarget(Unit const* pUnit) const;
    // Takes loose bosses: the MT, or any tank when no MT is alive within 50 yd.
    bool IsBossTankOwner(PartyBotTankSlotMap const& slots) const;
    bool TauntIfAllowed(Unit* pEnemy, PartyBotTankSlotMap const& slots, bool otherTanks);
    bool UpdateTankDuty();
    // Threat on every enemy: threat lead on an enemy, and switching to the least safe enemy
    // on this tank once the current target is safe (tab-tanking).
    float GetThreatLead(Unit* pEnemy, bool withFloor) const;
    Unit* TabForThreat(Unit* pVictim);

    // Ding sync (temporary .partybot add bots only): match the leader's level, then learn
    // trainer spells and talents of the bot's role.
    bool IsLevelSynced() const { return m_race && m_class && m_cloneGuid.IsEmpty(); }
    void SyncLevelWithLeader(Player const* pLeader);
    void LearnSpellsAndTalentsForLevel(bool resetTalents);
    // 24 .partybot me: sets a real player (test character) up like a new max-level bot of that role -
    // the same steps, run on the player through a temporary helper object (no AI is attached to the
    // player). Worn items go to the bags (mailed when the bags are full). Returns the chat reply;
    // refusals start with '!'.
    static std::string SetUpPlayerLikeBot(Player* pPlayer, CombatBotRoles role, uint8 gearLevel);
    // 24b .partybot me fr|onyxia|normal: the profile gear swap on the player himself (role = the one of his
    // last .partybot me, else tank when he holds a tank slot). The record of his own items lives in memory
    // until normal (lost on a server restart; the items stay in his bags). Reply; refusals start with '!'.
    static std::string PlayerGearSwap(Player* pPlayer, PartyBotGearSwap swap);
    // 24e guild (user 2026-11-14, option B): server folder botguild.txt names a guild (e.g. Panacea). Bots of its
    // faction show it (name + rank field only, not in the roster) and wear the Guild Tabard; a real player's new
    // character joins it as a real member on its first login. No file / unknown guild = off.
    static Guild* GetBotGuild(Team team);
    void ApplyBotGuild();
    static void EquipGuildTabard(Player* pPlayer);   // the Guild Tabard on a guild member (owned one, else a new one)
    static void JoinBotGuildOnFirstLogin(Player* pPlayer);
    // Class book spells up to the bot's level (Prayer of Fortitude, Gift of the Wild...), raid-drop
    // books skipped. Log "[Book]".
    void LearnClassBookSpells();
    // Task 17 talents: the role's level 60 premade spec (nullptr if none), spent main tree
    // first, deepest talent first. Log "[Talent]".
    PlayerPremadeSpecTemplate const* GetRoleSpec() const;
    void LearnRoleSpecTalents(PlayerPremadeSpecTemplate const& spec);
    // setrole on an added bot: new talents for the new role, once out of combat.
    void RespecForRole();
    bool m_pendingRespec = false;

    // Area spells. Damage area spells only (no fears, roots, shouts or taunts); the first one in
    // range that the casting rules allow is cast at the target (ground spells land on its spot).
    static bool IsDamageAreaSpell(SpellEntry const* pSpellEntry);
    bool CastAreaOfEffectSpell(Unit* pTarget);
    // A living enemy with any bot's CC mark within PB_AOE_CC_MARK_RANGE of this bot.
    Unit* GetCCMarkedEnemyNearby() const;
    void SetAoEMode(PartyBotAoEMode mode, char const* why);
    void EndForcedAoE(char const* why);
    void UpdateForcedAoE();

    void MaintainHunterPet();
    // B7: a ranged hunter whose target is in its melee dead zone (< 8 yd) but fighting someone else
    // walks ~12 yd away (towards the leader) and shoots again. Not on stay/toggle or during the pull
    // wait, not while an enemy that attacks the hunter is that close; the spot must be reachable, in
    // sight of the target, away from CC'd/CC-marked enemies and from enemies not fighting yet.
    bool HunterStepBack(Unit* pVictim);
    bool IsSafeStepBackSpot(Unit const* pVictim, float x, float y, float z, std::list<Unit*> const& enemies) const;
    bool IsSteppingBack() const;
    // Task 16b: mage own mana gem (kept out of combat, used in combat).
    void KeepManaGem();
    bool UseManaGem();

    // Task 16c survival: free potions/bandages on demand, First Aid skill, repair, bags.
    // Returns true while the survival layer acts (item used, bandaging): nothing else this update.
    bool UpdateSurvival();
    // One supply item (potion, bandage): a carried one, else one added for free once its spell is
    // ready, used at once; a failed use destroys the added item. Full bags: skipped, logged once per fight.
    bool UseSupplyItem(uint32 itemId, char const* why);
    bool UseManaPotion();
    // 23 (user 2026-11-15): raid consumables. Mode per leader: auto (= full in Blackwing Lair only), full,
    // noflask, off. Flasks go on at boss go or the order; protection potions in boss fights (no elixirs: user rules).
    static void SetConsumeMode(ObjectGuid leaderGuid, uint8 mode);
    static uint8 GetConsumeMode(ObjectGuid leaderGuid, uint32 mapId);
    void QueueConsumes(char const* why);
    void RemoveConsumes();
    bool UpdateConsumes();
    bool IsWarlockInGroup() const;
    void SetHealJob(uint8 job) { m_healJob = job; }
    bool UpdateHealJob();                          // 23: tank / bomb healer jobs (boss profile heal line)
    uint8 m_healJob = PB_HEAL_JOB_NONE;
    ObjectGuid m_healJobBossGuid;
    bool m_aggroRunToMt = false;                  // 23: melee with the boss's aggro runs to spot mt
    bool m_gluthAeCast = false;                   // 42 Gluth: the mage's own Arcane Explosion on decimated chows (aoe off lets it through)
    uint8 m_gluthTankSpot = 0;                    // 42 Gluth chow tank: 0 its pile spot (ot3/ot4), 1 spot chowwait
    ObjectGuid m_gluthFetchGuid;                   // 42 Gluth: the walking chow this chow tank runs to (fetch log once per chow)
    // 43 Loatheb
    mutable bool m_loathebQueueCast = false;      // the queue heal is being cast (the healing-lock gate lets it through)
    uint32 m_loathebFreeUntilMs = 0;              // after its own queue heal: totems may go down until then (the lock runs anyway)
    uint8 m_loathebTrip = 0;                      // 0 none, 1 spore trip, 2 melee bandage step-out, 3 totem walk (melee party shaman)
    uint32 m_loathebTripMs = 0;                   // when the trip started
    uint32 m_loathebTripSpore = 0;                // spore number of the trip (1, 2, ..)
    bool m_loathebTripSoon = false;               // its group's spore trip runs or starts within PB_LOATHEB_NO_BANDAGE_MS (no bandage)
    bool m_loathebTripDue = false;                // its spore trip starts within PB_LOATHEB_TRIP_DUE_MS (no queue heal turn)
    ObjectGuid m_loathebDmgGuid;                  // healer damage target (log once per target)
    // 44 Grobbulus
    uint8 m_grobbWalk = 0;                        // 0 none, 1 injection drop walk / wait, 2 walk to the camp (melee / OT1), 3 cure walk
    float m_grobbDropX = 0.0f, m_grobbDropY = 0.0f, m_grobbDropZ = 0.0f; // the drop point of its injection
    uint32 m_grobbDropMs = 0;                     // when the drop point was picked (re-check every second)
    uint32 m_grobbHopSeq = 0;                     // the boss cloud number of its last hop (tank he hits)
    uint32 m_grobbHopMs = 0;                      // when it last hopped
    uint32 m_grobbSideMs = 0;                     // OT1 / melee: last step out of his front cone
    ObjectGuid m_grobbCureGuid;                   // cleanser: the carrier it walks out to cure (m_grobbWalk 3)
    // 45 Anub'Rekhan
    uint8 m_anubWalk = 0;                         // 0 none, 1 swarm middle, 2 ring run (MT), 3 pack run (hunter), 4 guard fetch, 5 guard turn, 6 guard to its spot, 7 scarab gather, 8 Web pause
    bool m_anubRunning = false;                   // ring run: moving (false = waiting, he is far enough behind)
    ObjectGuid m_anubPauseGuid;                   // Web pause: the guard it waits on
    float m_anubTx = 0.0f, m_anubTy = 0.0f, m_anubTz = 0.0f; // guard tank: the point it walks its guard to (guard faces away from the raid)
    uint32 m_anubSeq = 0;                         // the swarm number it last reacted to
    int8 m_anubDir = 1;                           // kite circle: +1 = counter-clockwise (angle up), -1 = clockwise
    bool m_anubToEnd = false;                     // ring run: swarm over, walking him to the nearer end (mt / mtb)
    bool m_anubEndRing = false;                   // walk back: still on the kite circle (never across the centre)
    float m_anubEndX = 0.0f, m_anubEndY = 0.0f, m_anubEndZ = 0.0f; // walk back: the end spot
    float m_anubKiteR = 42.0f;                    // kite circle radius round the hall centre
    uint32 m_anubMoveMs = 0;                      // last move order (refresh every 500 ms)
    bool m_anubHotDone = false;                   // pre-HoT on the MT done for m_anubSeq
    uint32 m_anubSlimeMs = 0;                     // last slime step-out
    bool m_anubGatherAe = false;                  // scarab gather: first Arcane Explosion of this gather logged
    // 46 Heigan the Unclean
    uint8 m_heiganPort = 0;                       // teleported: 0 no, 1 walks the tunnel spots, 2 waits on spot mouth, 3 via spot plat
    uint8 m_heiganRouteIdx = 0;                   // tunnel walk: the next tun spot (then mouth)
    uint32 m_heiganPortTick = 0;                  // the tick number when it reached the mouth / plat (it steps on after the next one)
    uint32 m_heiganStepTick = 0;                  // MT: the tick number of its last step (once per section)
    uint32 m_heiganGuardTick = 0;                 // pre-tick step back: logged for this tick number
    // 47 Gothik
    int8 m_gothSide = -1;                         // assigned side (0 live, 1 dead), fixed while he fights
    uint32 m_gothPullLogMs = 0;                   // pull mage: last "cannot cast" line
    uint32 m_gothGuardLogMs = 0;                  // last "stopped a walk across the gate" line
    uint32 m_gothTauntLogMs = 0;                  // last taunt attempt line
    // 48 Faerlina
    uint8 m_faerMc = 0;                           // Mind Control job: 0 none, 1 walk to spot mcpriest, 2 cast, 3 control
    ObjectGuid m_faerMcTarget;                    // the worshipper it casts at / controls
    uint32 m_faerMcStateMs = 0;                   // when the job state began
    uint32 m_faerMcMoveMs = 0;                    // last move order (walk / the controlled worshipper)
    uint32 m_faerMcLogMs = 0;                     // last repeated job line
    bool m_faerMcEmbraced = false;                // the controlled worshipper started Widow's Embrace
    uint32 m_faerTankMoveMs = 0;                  // add tank: last move order
    uint32 m_faerTankLogMs = 0;                   // add tank: last repeated line
    ObjectGuid m_faerTankLogged;                  // add tank: the add of the last "fetches" line
    // 49 Razuvious
    uint8 m_razMc = 0;                            // Mind Control job: 0 none, 1 walk to its spot, 2 cast, 3 controls (waits beside him), 4 tanks
    uint32 m_razMcStateMs = 0;                    // when the job state began
    uint32 m_razMcMoveMs = 0;                     // last move order (walk / the controlled understudy)
    uint32 m_razMcCastMs = 0;                     // a Mind Control cast started (no-control check)
    uint32 m_razMcLogMs = 0;                      // last repeated job line
    uint32 m_razTankMoveMs = 0;                   // OT / MT: last move order
    uint32 m_razTankLogMs = 0;                    // OT / MT: last repeated line
    ObjectGuid m_razTankLogged;                   // OT: the understudy of the last "fetches" line
    ObjectGuid m_razChaseGuid;                    // OT: the understudy it chases (MoveChase)
    uint32 m_razMcLeftMs = 0;                     // Mind Control job: control time left at the last tick (an early break is logged with it)
    bool m_patchOut = false;                      // 37 Patchwerk: melee damage dealer waits on spot meleeout
    uint32 m_patchTopCheckMs = 0;                 // 37 Patchwerk: last healer top-threat check
    uint32 m_patchTopLogMs = 0;                   // 37 Patchwerk: last healer top-threat log line
    ObjectGuid m_patchJobTankGuid;                // 37 Patchwerk: tank a healjob healer took over after its tank died (log once)
    // 38 Thaddius
    Creature* GetThadAdd(int8 side) const;        // 0 Stalagg, 1 Feugen (alive, also in fake death)
    bool IsThadKillWindow() const;                // both adds up and at or below the hold %
    std::string GetThadCampName() const;          // phase 2: plus_/minus_ + melee/ranged by its charge ("" = no camp)
    void UpdateThadPace();                        // each side's health % per s (kill window timing)
    bool GetThadTimeToKill(int8 side, float& seconds) const;
    uint32 GetThadData() const;                   // instance data TYPE_THADDIUS (naxxramas.h 12)
    int8 GetThadDuty() const;                     // tank: side of the add it holds or must take, -1 none
    void StartThadSlide(float x, float y, float z, float speed, float peak, char const* why); // arc: peak yd above the line
    uint32 m_thadSlideEnd = 0;                    // a server slide runs until (ms)
    float m_thadSlideX = 0.0f, m_thadSlideY = 0.0f, m_thadSlideZ = 0.0f;
    uint8 m_thadHoldLogged = 0;                   // hold state logged: 0 none, 1 hold, 2 kill window sync wait
    bool m_thadSunderLogged = false;              // holding tank's Sunder Armor logged (once per hold)
    uint32 m_thadRouteLogMs = 0;                  // "walks to the edge" logged
    uint32 m_thadGroundMs = 0;                    // last height-vs-ground check (floating bots)
    uint32 m_thadCapLogMs = 0;                    // last "why it still holds" threat cap line
    mutable bool m_thadPullGo = false;            // B-Go: this first tank started its walk in (no more pull sync waits)
    uint32 m_thadLogMs = 0;                       // raid-wide summary line (one bot)
    ObjectGuid m_thadVictim[2];                   // logger: last victim of each add (Magnetic Pull / take-over lines)
    mutable ObjectGuid m_thadAddGuid[2];          // Stalagg / Feugen (cached 1 s)
    mutable uint32 m_thadAddMs = 0;
    uint32 m_thadChargeLogMs = 0;                 // logger: charge summary in phase 2 (polarity fix check)
    // 39 C'Thun
    struct CthunGlare
    {
        int8 dir = 0;             // +1 / -1 once the glare turns (0 = windup / none)
        float facing = 0.0f;      // the Eye's facing now (= the last beam line; in the windup: the start line)
        float reach = 0.0f;       // degrees ahead of the facing the beam still reaches (with the margin)
    };
    Creature* GetCthunEye() const;                // the Eye of C'Thun in combat, else nullptr
    bool GetCthunGlare(Creature const* pEye, CthunGlare& glare) const;
    bool GetCthunWindup(Creature const* pEye, float& start) const;   // Rotate Trigger windup: true + the real start line
    void FindCthunWindupStep(Creature const* pEye, float start, float& x, float& y, float& z, std::string& where) const;
    bool IsCthunInSweep(CthunGlare const& glare, float angle) const; // angle (from the Eye) the beam still reaches
    bool IsCthunMoveSafe(Creature const* pEye, CthunGlare const& glare, float x, float y) const; // straight walk from here
    bool FindCthunDodge(Creature const* pEye, CthunGlare const& glare, float& x, float& y, float& z, std::string& where) const;
    bool IsCthunClear(CthunGlare const& glare, float angle) const; // angle the beam never reaches again (past its end or behind it)
    bool GetCthunHome(float& x, float& y, float& z) const;         // its own point of its role spot
    bool IsOnCthunWait() const;                                    // holds the raid wait spot pre_cthun
    // 39 C'Thun phase 2 (user 2026-11-26 "p2 reached, script it"): the Eye is dead, C'Thun's body fights.
    Creature* GetCthunBody() const;               // phase 2: C'Thun's body in combat with the Eye dead or gone, else nullptr
    bool IsInCthunStomach() const;                // in C'Thun's stomach (map 531, below z -50)
    bool UpdateCthunStomach();                    // every tick: grabbed / in the stomach / thrown out; true = tick used
    bool UpdateCthunClaw(Creature* pBody);        // phase 2: claw tank job, step out of a tanked claw's reach; true = tick used
    Unit* GetCthunClawFor(Creature const* pBody) const; // the Giant Claw Tentacle this tank holds (tanks by spot mt, ot1..ot4)
    void GoToCthunReturnPoint(char const* why);   // phase 2 walk back: nearest free saved point of its role's band
    uint8 m_cthunStomach = 0;                     // 0 none, 1 fights in the stomach, 2 walks to the exit, 3 on the exit (punt),
                                                  // 4 thrown out (waits to land up there)
    uint32 m_cthunStomachMs = 0;                  // when the punt was triggered / the bot was thrown out
    ObjectGuid m_cthunClawGuid;                   // the Giant Claw Tentacle it tanks (phase 2 claw job)
    bool m_cthunClawStep = false;                 // stepped out of a tanked claw's reach (back to its spot once it is gone)
    ObjectGuid m_cthunClawStepGuid;               // .. the claw it stepped away from
    uint32 m_cthunRouteMs = 0;                    // ride in: when its current route point was ordered (stuck guard)
    bool m_cthunPhase2 = false;                   // C'Thun's body fights, the Eye is dead (set by UpdateCthun)
    uint8 m_cthunMode = 0;                        // 0 none, 2 dodge walk, 3 holds a safe place, 4 home via the
                                                  // middle (first leg), 5 walks home (the beam has passed its spot),
                                                  // 6 windup: steps off the start line
    float m_cthunX = 0.0f, m_cthunY = 0.0f, m_cthunZ = 0.0f; // its glare place (walk-in / dodge / hold)
    bool m_cthunRushLogged = false;               // surge: it has ridden in this fight (or needed no ride)
    bool m_cthunShortStopLogged = false;          // pre-pull: stopped short of C'Thun's sight (logged once per wait)
    uint32 m_cthunRushSeen = 0;                   // when it first saw the Eye fighting (surge fallback timer)
    bool m_cthunViaMode = false;                  // surge: riding its route in (side / round the tank)
    bool m_cthunArrived = false;                  // reached its spot in this fight (no mounting in combat after that)
    std::vector<PartyBotSpotPoint> m_cthunRoute;  // .. the points still ahead (then its own point)
    bool m_cthunWasSpot = false;                  // it held a role spot when the glare took it (after it: back there, else follow)
    std::vector<uint32> m_consumeQueue;           // items still to use (flask)
    bool ShouldBandage(char const*& why) const;
    bool StartBandage(char const* why);
    void EndBandage();
    bool IsOnHoldSpot() const;
    void UpdateFirstAid();          // First Aid spell + skill = level x 5 (add, ding)
    void FillEmptyBagSlots();       // Bottomless Bag in every empty bag slot (add, ding)
    void RepairGear(char const* why);
    void CommandPetAttack(Unit* pVictim);

    // Task 18b shared interrupts: one check for every class, before the rotations. Any enemy
    // fighting the group that casts an interruptible spell is interrupted once (shared claim
    // list); short-cooldown interrupts first. Healers never interrupt; bots never move for it.
    // Log "[Interrupt]".
    bool UpdateInterrupts();
    // This bot's usable interrupt (ready, in range, in sight) on pCaster, or nullptr.
    SpellEntry const* GetReadyInterrupt(Unit* pCaster, bool shortCooldownOnly) const;
    // Another bot of the group could interrupt pCaster now with a short-cooldown interrupt.
    bool GroupHasShortInterruptReady(Unit* pCaster) const;
    bool CheckForDispelTargets();
    void UpdateInCombatAI() final;
    void UpdateOutOfCombatAI() final;
    void UpdateInCombatAI_Paladin() final;
    void UpdateOutOfCombatAI_Paladin() final;
    void UpdateInCombatAI_Shaman() final;
    void UpdateOutOfCombatAI_Shaman() final;
    void UpdateInCombatAI_Hunter() final;
    void UpdateOutOfCombatAI_Hunter() final;
    void UpdateInCombatAI_Mage() final;
    void UpdateOutOfCombatAI_Mage() final;
    void UpdateInCombatAI_Priest() final;
    void UpdateOutOfCombatAI_Priest() final;
    void UpdateInCombatAI_Warlock() final;
    void UpdateOutOfCombatAI_Warlock() final;
    void UpdateInCombatAI_Warrior() final;
    void UpdateOutOfCombatAI_Warrior() final;
    void UpdateInCombatAI_Rogue() final;
    void UpdateOutOfCombatAI_Rogue() final;
    void UpdateInCombatAI_Druid() final;
    void UpdateOutOfCombatAI_Druid() final;

    std::vector<RaidTargetIcon> m_marksToCC;
    bool m_ccMarksAuto = false;                  // m_marksToCC was handed out by AssignCCMarks
    std::set<ObjectGuid> m_releasedCC;           // CC-marked enemies this bot could not crowd-control
    std::vector<RaidTargetIcon> m_marksToFocus;
    ShortTimeTracker m_updateTimer;
    ObjectGuid m_leaderGuid;
    ObjectGuid m_cloneGuid;
    uint8 m_race = 0;
    uint8 m_class = 0;
    uint8 m_level = 0;
    uint8 m_gender = GENDER_NONE; // requested gender of a new bot (GENDER_NONE = random)
    uint32 m_mapId = 0;
    uint32 m_instanceId = 0;
    float m_x = 0.0f;
    float m_y = 0.0f;
    float m_z = 0.0f;
    float m_o = 0.0f;
    bool m_resetSpellData = false;
    bool m_holdPosition = false;
    PartyBotFollowMode m_followMode = PB_FOLLOW_LOOSE;
    bool m_arrivedAtLeader = false;
    bool m_leaderWasMoving = false;
    bool m_wasInCombat = false;
    bool m_wasDead = false;                      // revive -> repair
    bool m_diagAlive = true;                     // B12 diagnostics: last seen alive state
    bool m_diagInControl = true;                 // B12: tank last seen in control
    uint32 m_diagLostControlTime = 0;            // B12: when the tank lost control (ms)
    ObjectGuid m_diagLastAttackerGuid;           // B12: enemy last hitting this bot
    struct BossFightDiag { ObjectGuid victim; uint32 start; };
    std::map<ObjectGuid, BossFightDiag> m_diagBossVictims; // boss -> victim last logged, fight start (ms)
    std::map<ObjectGuid, uint8> m_healSkipLogged; // hurt ally -> 1 out of reach, 2 out of sight (logged)
    bool m_fireDodging = false;                  // F6: walking out of ground fire
    uint32 m_fireDodgeTime = 0;                  // F6: when the step out began (ms)
    uint32 m_fireNoSpotTime = 0;                 // F6: last "no safe spot" log (ms)
    bool m_fireHoldWaitLogged = false;           // F6: "waits, fire on its spot" logged
    bool m_inFireLogged = false;                 // F6: "burns in ..." logged
    uint32 m_inFireTime = 0;                     // F6: when the bot entered fire (ms)
    bool m_supplyBagFullLogged = false;          // "bags full" logged this fight
    std::map<uint32, uint32> m_supplyFailMs;     // 34 (Sapphiron try 2: Juju tried every 0.3 s): item -> last failed use (retry after 30 s)
    uint32 m_bandageSpellId = 0;                 // spell of the bandage being channeled, 0 = none
    ObjectGuid m_bandageTargetGuid;              // enemy attacked before bandaging (re-attacked after)
    bool m_returningToHoldSpot = false;
    bool m_pullWaitToRoleSpot = false;           // 20b: the running pull wait ends with GoToRoleSpot
    std::string m_roleSpotName;                  // 20b: role spot held (empty = none)
    bool m_roleSpotLeash = false;                // 20b: melee may step out of the role spot to hit
    bool m_leashSteppedOut = false;              // 20b: logged step-out (reset on return)
    ObjectGuid m_otDelayBossGuid;                // 20b: off-tank waits for the main tank's threat (empty = no)
    std::deque<std::string> m_diagLastHits;      // 23: last hits taken (death log)
    ObjectGuid m_otThreatHoldGuid;               // 23: boss this off-tank holds back on (threat near the holder's)
    bool m_hostilePullWasFriendly = false;        // 23: hostile-pull boss was friendly at boss go (grab when hostile)
    ObjectGuid m_faceBossGuid;                   // 23: boss a bot on its spot faces (cached)
    std::string m_hunterIdleReason;              // 23: last reason a hunter did not start Auto Shot (logged on change)
    uint32 m_otDelayStart = 0;                   // 20b: wait start (ms)
    uint32 m_otDelayOnTankSince = 0;             // 20b: boss in melee of another tank since (ms), 0 = not
    bool m_otWalked = false;                     // 20b: off-tank left for its spot (after the boss was pulled)
    bool m_otAttackFree = false;                 // 20b: off-tank's attack wait is over
    ObjectGuid m_grabBossGuid;                   // 20b: boss this tank runs out to grab (empty = none)
    std::string m_grabSpotName;                  // 20b: role spot to bring it back to
    float m_grabSpotX = 0.0f, m_grabSpotY = 0.0f, m_grabSpotZ = 0.0f;
    uint32 m_grabStart = 0;
    uint32 m_grabOnMeSince = 0;                  // 20b: boss on this grabbing tank since (ms)
    ObjectGuid m_campGuid;                       // 20b: device this rogue camps (empty = none)
    uint32 m_campDbGuid = 0;
    bool m_campReported = false;                 // sweep part reported as "camps"
    bool m_campBossTanked = false;               // 20b: boss has been on a tank this fight (camper may leave staging)
    bool m_pullWaitWalked = false;               // 20b: walked to the role spot during the pull wait
    ObjectGuid m_tauntImmuneLoggedGuid;          // 20b: taunt-immune boss already logged
    bool m_threatCapped = false;                 // 20b: threat cap holds this damage dealer back
    ObjectGuid m_threatLastBoss;                 // 2026-11-17: boss and threat of the last cap check (single-hit jump)
    float m_threatLast = 0.0f;
    float GetBossThreatReference(Creature* pBoss, std::string& refName) const; // the threat cap's reference tank threat
    // 2026-11-17 (user rule, Firemaw): a priest shields the tank he hits 1 s before a swap or burst spell lands; after each
    // taunt swap (a tank taunts him off another tank) healers cast no direct heal for PB_SWAP_HEAL_PAUSE_MS (HoTs only),
    // except on a tank below PB_SWAP_HEAL_TANK_PCT.
    bool UpdateSwapShield();
    bool IsDirectHealPaused(Unit const* pTarget) const; // pTarget nullptr: any direct heal (group heals)
    uint32 m_swapTauntMs = 0;                     // tank: it taunted the boss off another tank (heal pause start)
    Spell const* m_swapShieldCast = nullptr;      // priest: swap cast already handled (identity only, never read)
    // 2026-11-17 (user Firemaw, plan line "tanks onspot"):
    bool UpdateMtRetaunt();                       // tank on spot mt: taunts the boss back off another tank once on its spot
    bool UpdateSpotRescueTaunt();                 // boss on a non-tank: the first tank in reach (slot order) taunts from its spot
    void StartSwapHealPause(Unit const* pBoss, Unit const* pFrom); // this tank taunted the boss off another tank
    // 2026-11-17 13:4x (user Firemaw: "Firemaw got loose and no tank went to get him"): the boss is on a non-tank and no tank
    // reaches him from where it stands: the MT (dead or Taunt on cooldown: the next tank in slot order) walks into taunt
    // range, taunts, then walks straight back to its own spot (he follows).
    bool UpdateSpotFetch();                       // true while walking out to the boss
    bool IsTauntOffCooldown() const;              // a single-target taunt is off cooldown (range not checked)
    // 2026-11-17 15:0x (Firemaw evade: backup OT4 taunted him from the doorway backup spot, he could not reach it): tanks onspot:
    // only a tank on a front spot (mt, or an ot spot in the boss's melee reach of spot boss) taunts; true without tanks onspot.
    bool IsOnFrontSpot() const;
    bool IsStandingOnSpot() const;
    // 2026-11-17 16:1x (user Firemaw): "OT1 taunts 3 s before Wing Buffet (time for the area taunt)"; "every tank who is tanking
    // Firemaw when the MT is dead takes his spot".
    bool UpdatePreSwapTaunt();                    // front ot tank: taunts PB_PRE_SWAP_TAUNT_S before the swap spell
    uint32 m_preSwapTauntMs = 0;                  // first taunt of this pre-swap window (0 = none)
    bool m_preSwapStepIn = false;                 // OT1 walked out of its spot into his reach for the pre-taunt
    void UpdateTakeMtSpot();                      // MT dead: the tank he attacks takes spot mt                // tanks onspot: within PB_HOLD_SPOT_TOLERANCE of its own spot
    ObjectGuid m_fetchBossGuid;                   // boss this tank walks out to (empty = none)
    uint32 m_fetchStartMs = 0;
    bool IsSwapTauntDue(Creature* pBoss, float leadSeconds) const; // next swap spell within leadSeconds or being cast
    void TrackSwapTimer(Creature* pBoss) const;   // fight start and swap cast starts per boss (from the pull on)
    bool IsBossOnMtSpot(Unit* pBoss) const;       // pull onspot: the boss attacks a tank standing on spot mt, in its reach
    bool m_pullWaitUntilMtSpot = false;           // pull onspot: this wait ends on IsBossOnMtSpot (no timer)
    bool m_pullWaitOnHide = false;                // pull onspot, melee/ranged: waits on its hide spot, walks to its role spot at the start
    void StartOnSpotPullWait();                   // pull onspot: wait (no timer) on the own spot; melee on hidemelee, ranged on hideranged
    bool WaitsForMtSpot() const                   // pull onspot: still waiting (pull wait, or an off-tank's attack wait)
    {
        return m_pullWaitUntilMtSpot && (IsPullWaiting() || (!m_otDelayBossGuid.IsEmpty() && !m_otAttackFree));
    }
    bool m_hideReturnLogged = false;              // tanks onspot: "stays for the taunt" logged
    bool m_rotateHide = false;                    // 2026-11-17 tank rotation: hide now (any stacks), backup once clean
    PartyBotSpot const* FindOwnHideSpot(std::vector<PartyBotSpot> const& spots) const; // hide_<number> (target bot), else the group's
    bool UpdateTankRotation();                    // 2026-11-17 (user Firemaw, plan line rotate): see PartyBotAI.cpp
    uint32 m_rotateCheckMs = 0;
    uint32 m_threatCapSince = 0;                 // 20b: hold start (ms)
    bool m_stealthOrder = false;                 // .partybot stealth: rogue stays stealthed, no attacks
    // 25: orb job (see StartOrbJob).
    enum OrbState { PB_ORB_NONE, PB_ORB_WALK, PB_ORB_CONTROL };
    bool UpdateOrbJob();                          // true while the orb job owns the bot (top of UpdateAI)
    void EndOrbJob(char const* why);
    OrbState m_orbState = PB_ORB_NONE;
    ObjectGuid m_orbGuid;                        // the Orb of Domination
    ObjectGuid m_orbEggGuid;                     // egg Razorgore walks to / breaks
    uint32 m_orbStateTime = 0;                   // ms: walk start, or the click
    uint32 m_orbControlTime = 0;                 // ms: control began (0 = not yet)
    uint32 m_orbEggTime = 0;                     // ms: egg chosen
    uint32 m_orbCastTime = 0;                    // ms: Destroy Egg cast started on m_orbEggGuid (0 = none)
    uint32 m_orbEggsBroken = 0;                  // eggs broken during this control
    int32 m_orbLastCastResult = -1;              // last logged failed cast result (log once per result)
    char const* m_orbWaitWhy = nullptr;          // last logged reason the bot waits at the orb
    ObjectGuid m_orbLastEggGuid;                 // the egg nearest the orb (broken last)
    std::set<ObjectGuid> m_orbSkippedEggs;       // eggs not broken in 30 s (tried again after the others)
    uint32 m_orbStartTime = 0;                   // ms: job start
    uint32 m_orbClicks = 0;                      // orb clicks this job
    bool IsUntouchableRazorgore(Unit const* pTarget) const; // Razorgore while an egg stands
    mutable ObjectGuid m_eggCheckGuid;           // cache of IsUntouchableRazorgore (1 s)
    mutable uint32 m_eggCheckTime = 0;
    mutable bool m_eggsStand = false;
    uint32 m_returnProgressTime = 0;
    float m_returnBestDistance = 0.0f;
    uint32 m_holdMapId = 0;
    float m_holdX = 0.0f;
    float m_holdY = 0.0f;
    float m_holdZ = 0.0f;
    bool m_tankSlotManual = false;               // slot set by command (else automatic)
    uint8 m_tankSlotChoice = PB_TANK_SLOT_NONE;  // the manual slot
    bool m_singleFocus = false;                  // tank only: stays on its preferred target, ignores loose enemies
    ObjectGuid m_orderedTargetGuid;              // target of the last attack/pull order
    uint32 m_moveOrderTime = 0;                  // when the last move order came (for the reaction log)
    uint32 m_pullWaitStart = 0;                  // pull timer start (ms)
    uint32 m_pullWaitDuration = 0;               // pull timer length (ms), 0 = not waiting
    ObjectGuid m_pullWaitArmedGuid;              // 22: timer starts once this boss fights (empty = running)
    ObjectGuid m_hostilePullGuid;                // 22: main tank grabs this boss once he fights (empty = none)
    std::map<uint8, ObjectGuid> m_gearSwapOriginals; // 22: equipment slot -> item worn before the swap
    // 21b: the swap came from a boss profile (undone when no profile is active); a manual .partybot gear fr|onyxia
    // stays on until .partybot gear normal (or a profile takes it over).
    bool m_gearSwapFromProfile = false;
    PartyBotGearSwap m_gearSwapKind = PB_GEAR_SWAP_NONE; // 33: the swap whose pieces are worn now (frostr: frost totem)
    uint32 m_tankWeaponCheckMs = 0;              // 33: last UpdateTankWeapons check
    uint32 m_healerPullCCStart = 0;              // healer: pull order time (CC marks at once)
    uint32 m_healerPullCCDuration = 0;           // healer: pull timer length (ms), 0 = none
    bool m_groupFighting = false;                // a group member nearby is attacked, this bot not yet
    bool m_healFirstLogged = false;              // "heals first" logged until no urgent heal is needed
    uint32 m_ccCastSpellId = 0;                  // last CC cast still to be judged (0 = none)
    char const* m_ccCastSource = "";             // "mark" or "stock auto-CC"
    bool m_ccCastForMark = false;                // set while CrowdControlMarkedTargets casts
    ObjectGuid m_ccCastTargetGuid;
    uint32 m_ccCastStart = 0;
    uint32 m_ccCastTime = 0;                     // its cast time (ms)
    float m_ccCastX = 0.0f;                      // bot position at cast start (moved = cancel reason)
    float m_ccCastY = 0.0f;
    uint32 m_stepBackTime = 0;                   // B7: last step-back try (ms), 0 = none
    bool m_steppingBack = false;                 // B7: walking to the step-back spot
    bool m_kiter = false;                        // F3: this hunter kites bosses on the recorded path
    PartyBotKitePhase m_kitePhase = PB_KITE_NONE; // F3: kite step
    uint32 m_kitePhaseTime = 0;                  // F3: when the step began (ms)
    ObjectGuid m_kiteTargetGuid;                 // F3: boss being kited
    std::set<ObjectGuid> m_kiteReleased;         // F3: bosses kited or released this fight
    int32 m_kiteIndex = -1;                      // F3: path point the kiter runs to
    bool m_kiteWaitLogged = false;               // F3: "waits, boss ahead" logged once per wait
    bool m_kiteDistracted = false;               // F3: Distracting Shot used since taking the boss
    bool m_kiteAtStart = true;                   // F3: kiter pull: reached the path start (opens from there)
    bool m_kiteOpened = false;                   // F3: opener cast on a boss not fighting yet
    float m_kiteRangeTrim = 0.0f;                // F3: opener out of reach where WalkIntoRange stopped: walk closer
    uint32 m_kiteReturnMapId = 0;                // F3: where the kiter stood when the kite began
    float m_kiteReturnX = 0.0f;
    float m_kiteReturnY = 0.0f;
    float m_kiteReturnZ = 0.0f;
    bool m_kiteNoPathLogged = false;             // F3: "no kite path" logged once
    bool UpdateKite();
    void UpdateKiteMovement();                   // every tick: path running, getting up
    void SetKitePhase(PartyBotKitePhase phase);
    void StartKiteRunOut(Unit* pBoss, char const* why);
    void EndKite(char const* why);
    // 20a device job (rogues): disarm the queue front first; then walk back to staging.
    struct DeviceJobEntry { ObjectGuid guid; uint32 dbGuid; };
    std::vector<DeviceJobEntry> m_deviceQueue;
    bool m_deviceReturning = false;              // queue done: walking back to the staging spot
    uint32 m_deviceJobStart = 0;                 // when the sweep part began (ms)
    uint32 m_deviceDisarmed = 0;                 // devices disarmed in this sweep part
    ObjectGuid m_deviceCastGuid;                 // device of the Disarm Trap cast to judge (empty = none)
    uint8 m_deviceTries = 0;                     // failed tries on the queue front
    bool m_deviceWasStealthed = false;           // stealth state last tick (log: stealth lost)
    std::set<ObjectGuid> m_deviceAttackersLogged; // enemies logged attacking this rogue this job
    struct DeviceWatch { uint32 dbGuid; uint32 disarmTime; float radius; };
    std::map<ObjectGuid, DeviceWatch> m_deviceWatch; // disarmed devices waiting for their re-arm (log)
    ObjectGuid m_deviceAuraLoggedGuid;           // aura holder caster (device) logged while the aura lasts
    // 20a hunter pull job.
    enum SpotPullPhase : uint8 { PB_SPOTPULL_WALK, PB_SPOTPULL_SHOOT, PB_SPOTPULL_BACK };
    ObjectGuid m_spotPullBossGuid;               // boss to pull (empty = no job)
    SpotPullPhase m_spotPullPhase = PB_SPOTPULL_WALK;
    uint32 m_spotPullStart = 0;                  // job start (ms)
    uint32 m_spotPullShotTime = 0;               // shot cast (ms), 0 = not yet
    SpellCastResult m_spotPullLastResult = SPELL_CAST_OK; // last shot attempt (timeout log)
    float m_spotPullX = 0.0f, m_spotPullY = 0.0f, m_spotPullZ = 0.0f; // pull spot
    float m_spotPullBackX = 0.0f, m_spotPullBackY = 0.0f, m_spotPullBackZ = 0.0f; // own spot after the shot
    std::string m_spotPullBackName;              // name of that spot (log)
    float m_spotPullLastX = 0.0f, m_spotPullLastY = 0.0f; // last tick position (walked distance)
    float m_spotPullWalked = 0.0f;               // yd walked since the shot
    float m_spotPullSpeedLogged = 0.0f;          // run speed last logged (yd/s)
    bool m_spotPullPickedUp = false;             // hunter: boss left it for someone else; tank: boss on someone else (logged)
    bool m_spotPullBackDone = false;             // back on the own spot
    bool m_spotPullTank = false;                 // a tank pulls (pulled by being seen; takes the boss on its spot)
    uint32 m_spotPullArriveTime = 0;             // reached the pull spot (ms)
    bool m_spotPullReached = false;              // tank: the boss reached it in melee (logged)
    uint32 m_spotPullDistMs = 0;                 // 28 stage 4: last distance sample (ms; 0 = none)
    float m_spotPullDist = 0.0f;                 // 28 stage 4: boss distance at that sample
    bool m_spotPullApproaching = false;          // 28 stage 4: he came closer since the sample before
    bool UpdateTankPullShot(Unit* pBoss, float sinceStart); // 28 stage 4: wait on the pull spot, shoot when he comes
    ObjectGuid m_stepBackFailGuid;               // B7: "no safe spot" logged once for this target
    ObjectGuid m_ccIdleLoggedGuid;               // CC mark not fighting yet, no pull order (logged once)
    ObjectGuid m_ccFailGuid;                     // last failed CC cast: target and result (logged once)
    uint32 m_ccFailResult = 0;
    ObjectGuid m_approachGuid;                   // enemy this bot walks towards (CC, ranged pull)
    ObjectGuid m_rangedPullGuid;                 // rpull target until it arrives
    uint32 m_rangedPullStart = 0;                // when the rpull order came
    uint32 m_rangedPullShotTime = 0;             // when the rpull shot left, 0 = not yet
    bool m_orderOverridesCC = false;             // attack order (not pull) may hit a CC mark
    PartyBotAoEMode m_aoeMode = PB_AOE_AUTO;     // damage dealers' area spells
    bool m_forcedAoEFought = false;              // forced AoE: the bot has fought since it was set
    uint8 m_loggedTankSlot = PB_TANK_SLOT_NONE;
    ObjectGuid m_heldBossGuid;                   // boss this tank stays on (logged once)
    ObjectGuid m_looseAddLoggedGuid;             // loose add left to the group while holding a boss (logged once)
    ObjectGuid m_ccOutOfReachGuid;               // CC mark out of reach while on stay (logged once)
    uint32 m_lastHealth = 0;                     // health at the last update (damage detection)
    uint32 m_lastDamageTime = 0;                 // last update the bot lost health (bandage rule)
    uint32 m_joinTime = 0;                       // set up at: out-of-fight spending refilled for PB_JOIN_TOPUP_MS
    mutable PartyBotTankSlotMap m_tankSlotCache;
    mutable uint32 m_tankSlotCacheTime = 0;
    PartyBotBlock m_block = PB_BLOCK_NONE;       // 26: early return of the last think tick
    PartyBotFightStats m_fight;                  // 26: this bot's numbers of the current raid fight
};

#endif
