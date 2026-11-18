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

#include "PartyBotAI.h"
#include "Player.h"
#include "Bag.h"
#include "Guild.h"
#include "GuildMgr.h"
#include "CreatureAI.h"
#include "MotionMaster.h"
#include "ObjectMgr.h"
#include "PlayerBotMgr.h"
#include "Opcodes.h"
#include "World.h"
#include "WorldPacket.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "Chat.h"
#include "Utilities/Random.h"
#include "PathFinder.h"
#include "DynamicObject.h"
#include "CellImpl.h"
#include "GridNotifiersImpl.h"

#include "GameObject.h"
#include "InstanceData.h"

#include <algorithm>
#include <array>
#include <ctime>
#include <cstdio>
#include <fstream>
#include <functional>
#include <mutex>
#include <random>
#include <sstream>
#include <set>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif
#include "Config/Config.h"
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

// Time between two AI updates (config PartyBot.UpdateInterval).
static uint32 GetUpdateInterval()
{
    return sWorld.getConfig(CONFIG_UINT32_PARTY_BOT_UPDATE_INTERVAL);
}

// Radius of an area spell (first effect that has one; 10 yd if none).
static float GetAreaRadius(SpellEntry const* pSpellEntry)
{
    for (auto radiusIndex : pSpellEntry->EffectRadiusIndex)
        if (radiusIndex)
            return Spells::GetSpellRadius(sSpellRadiusStore.LookupEntry(radiusIndex));
    return 10.0f;
}

// Self-centred spells (Arcane Explosion, Whirlwind) hit around the caster, others around the target
// (ground spells land on the target's position).
static Unit const* GetAreaCenter(Unit const* pCaster, Unit const* pTarget, SpellEntry const* pSpellEntry)
{
    return pSpellEntry->rangeIndex == SPELL_RANGE_IDX_SELF_ONLY ? pCaster : pTarget;
}

// Free eating/drinking: the effect of vendor food/drink for the bot's level (minimum level of the
// food, food spell, drink spell). Was one fixed level-45 effect for every level.
static struct { uint32 minLevel, food, drink; } const PB_FOOD_DRINK[] =
{
    {  1,   433,   430 },
    {  5,   434,   431 },
    { 15,   435,   432 },
    { 25,  1127,  1133 },
    { 35,  1129,  1135 },
    { 45,  1131,  1137 },
    { 55, 29073, 22734 }, // Conjured Cinnamon Roll / Conjured Crystal Water
};

static uint32 GetFoodSpellId(Player const* pPlayer, bool drink)
{
    uint32 spellId = 0;
    for (auto const& entry : PB_FOOD_DRINK)
        if (pPlayer->GetLevel() >= entry.minLevel)
            spellId = drink ? entry.drink : entry.food;
    return spellId;
}

static bool IsEating(Player const* pPlayer)
{
    for (auto const& entry : PB_FOOD_DRINK)
        if (pPlayer->HasAura(entry.food))
            return true;
    return false;
}

static bool IsDrinking(Player const* pPlayer)
{
    for (auto const& entry : PB_FOOD_DRINK)
        if (pPlayer->HasAura(entry.drink))
            return true;
    return false;
}

static void StopEatingDrinking(Player* pPlayer)
{
    for (auto const& entry : PB_FOOD_DRINK)
    {
        pPlayer->RemoveAurasDueToSpell(entry.food);
        pPlayer->RemoveAurasDueToSpell(entry.drink);
    }
}

// Task 16c supplies (user 2026-11-11): item of the highest rank whose minimum (level, or First Aid
// skill for bandages) the bot has. Ids checked against the DB.
struct PartyBotSupplyRank { uint32 minValue, itemId; };
static PartyBotSupplyRank const PB_HEALING_POTIONS[] = // Minor .. Major Healing Potion, by level
    { { 1, 118 }, { 3, 858 }, { 12, 929 }, { 21, 1710 }, { 35, 3928 }, { 45, 13446 } };
static PartyBotSupplyRank const PB_MANA_POTIONS[] =    // Minor .. Major Mana Potion, by level
    { { 5, 2455 }, { 14, 3385 }, { 22, 3827 }, { 31, 6149 }, { 41, 13443 }, { 49, 13444 } };
static PartyBotSupplyRank const PB_BANDAGES[] =        // Linen .. Heavy Runecloth Bandage, by skill
    { { 1, 1251 }, { 20, 2581 }, { 50, 3530 }, { 75, 3531 }, { 100, 6450 }, { 125, 6451 },
      { 150, 8544 }, { 175, 8545 }, { 200, 14529 }, { 225, 14530 } };

template <size_t N>
static uint32 GetBestSupplyRank(PartyBotSupplyRank const (&ranks)[N], uint32 value)
{
    uint32 itemId = 0;
    for (auto const& rank : ranks)
        if (value >= rank.minValue)
            itemId = rank.itemId;
    return itemId;
}

// Apprentice, Journeyman, Expert, Artisan First Aid (max skill 75, 150, 225, 300).
static uint32 const PB_FIRST_AID_SPELLS[] = { 3273, 3274, 7924, 10846 };
#define PB_FIRST_AID_RANK_SKILL 75
#define PB_SPELL_RECENTLY_BANDAGED 11196
#define PB_ITEM_BOTTOMLESS_BAG 14156          // 18 slots (no 32-slot bag in 1.12)
#define PB_ITEM_HEALTHSTONE 19013            // 23: Major Healthstone (Improved Healthstone 2/2, the bot warlocks' talents)
#define PB_ITEM_FIRE_PROTECTION 13457        // 23: Greater Fire Protection Potion
#define PB_ITEM_SHADOW_PROTECTION 13459      // 28 stage 4: Greater Shadow Protection Potion (Firemaw Shadow Flame is shadow in 1.12)
#define PB_SPELL_SHADOW_PROTECTION 17548     // ... its shield aura
#define PB_SPELL_FIRE_PROTECTION 17543       // ... its shield aura
#define PB_NPC_RAZORGORE 12435               // 25: Razorgore the Untamed
#define PB_GO_ORB_OF_DOMINATION 177808       // 25: his control orb
#define PB_GO_BLACK_DRAGON_EGG 177807        // 25: the 30 eggs
#define PB_SPELL_DESTROY_EGG 19873           // 25: Razorgore's egg spell (3 s cast, 7 s cooldown, 10 yd)
#define PB_SPELL_POSSESS_RAZORGORE 19832     // 25: the orb's control aura on Razorgore (90 s)
#define PB_SPELL_MIND_EXHAUSTION 23958       // 25: the orb's lockout on the clicker (60 s)
#define PB_ORB_EGG_REACH 6.0f                // 25: Razorgore stops this close to the egg (centre to egg, 2D)
#define PB_ORB_WALK_TIMEOUT 30000            // 25: ms to reach the orb and see the fight start
#define PB_ORB_EGG_TIMEOUT 30000             // 25: ms to reach and break one egg (else skipped for now)
#define PB_ITEM_FLASK_TITANS 13510
#define PB_ITEM_FLASK_WISDOM 13511
#define PB_POTION_HEALTH_PCT 35.0f            // warrior/rogue/tank: healing potion when attacked below this
#define PB_MANA_POTION_PCT 50.0f              // mana users: mana potion at or below this
#define PB_BANDAGE_HEALTH_PCT 50.0f          // tank, melee, ranged: bandage below this
#define PB_HEALER_BANDAGE_HEALTH_PCT 60.0f    // healer without mana for its cheapest heal: bandage below this

// Best mana restore of an energize spell (mana gem, mana potion), 0 if none.
static int32 GetMaxManaRestore(SpellEntry const* pSpellEntry)
{
    for (uint32 i = 0; i < MAX_EFFECT_INDEX; ++i)
        if (pSpellEntry->Effect[i] == SPELL_EFFECT_ENERGIZE && pSpellEntry->EffectMiscValue[i] == POWER_MANA)
            return pSpellEntry->EffectBasePoints[i] + pSpellEntry->EffectDieSides[i];
    return 0;
}

// The bot's item with this entry in the backpack or a bag.
static Item* FindInventoryItem(Player const* pPlayer, uint32 itemId)
{
    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        if (Item* pItem = pPlayer->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            if (pItem->GetEntry() == itemId)
                return pItem;
    for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
        if (Bag* pBag = dynamic_cast<Bag*>(pPlayer->GetItemByPos(INVENTORY_SLOT_BAG_0, bag)))
            for (uint8 slot = 0; slot < pBag->GetBagSize(); ++slot)
                if (Item* pItem = pBag->GetItemByPos(slot))
                    if (pItem->GetEntry() == itemId)
                        return pItem;
    return nullptr;
}

enum PartyBotSpells
{
    PB_SPELL_AUTO_SHOT = 75,
    PB_SPELL_SHOOT_WAND = 5019,
    PB_SPELL_SHOOT_BOW = 2480,
    PB_SPELL_SHOOT_GUN = 7918,
    PB_SPELL_SHOOT_CROSSBOW = 7919,
    PB_SPELL_THROW = 2764,
    PB_SPELL_HONORLESS_TARGET = 2479,
};

#define PB_MIN_FOLLOW_DIST 3.0f
#define PB_MAX_FOLLOW_DIST 6.0f
#define PB_MIN_FOLLOW_ANGLE 0.0f
#define PB_MAX_FOLLOW_ANGLE 6.0f
#define PB_STACK_DIST 1.5f
#define PB_RANGED_PULL_WAIT (6 * IN_MILLISECONDS)     // rpull: wait this long after the shot for the target
#define PB_RANGED_PULL_TIMEOUT (10 * IN_MILLISECONDS) // rpull: melee pull if no shot left by then
#define PB_HOLD_SPOT_TOLERANCE 2.0f
#define PB_JOIN_TOPUP_MS 30000       // user 2026-11-14: a new bot's out-of-fight spending is refilled this long
#define PB_BANDAGE_NO_DAMAGE_MS 3000 // 23: no bandage within this long after losing health
#define PB_HOLD_NO_PROGRESS_TIMEOUT (5 * IN_MILLISECONDS)
#define PB_BOMB_SPOT "bomb"          // 23: Burning Adrenaline walk-out spot (.partybot spot save bomb)
#define PB_LAST_STAND_HEALTH_PCT 25.0f // 23 (was 20): tank Last Stand below this health
#define PB_MELEE_STEP_IN_MARGIN 1.5f // 23a: a melee stepping in from its spot stops this far inside its reach
#define PB_MELEE_LEASH 15.0f         // 20b: melee on its role spot steps out for a target this close to the spot
#define PB_TANK_LEASH 20.0f          // 25: a tank on a home spot fights enemies this close to the spot
#define PB_HIDE_REACHED 0.6f         // 2026-11-18: a hider stands this close to its hide point (stacked on it; path end tolerance)
#define PB_STUN_COVER_THREAT_PCT 0.9f // 2026-11-18: the Time Lapse cover tank hits only below this share of the MT's threat
#define PB_LEVER_MT_WAIT_MS 60000           // 2026-11-17: the lever rogue waits this long for the MT on spot mtpull / a tank to take him
#define PB_THREAT_FEIGN_MS 1500     // 20b: a hunter feigning for threat stands up after this (ms)
#define PB_OT_THREAT_DELAY 3000      // 20b: off-tank attacks once the boss has been on the main tank this long (ms)
#define PB_OT_DELAY_TIMEOUT 30000    // 20b: ... or after this long anyway (ms)
#define PB_HUNTER_SPOT_COMBAT_DIST 10.0f // 23: a hunter's moved hold point is this far (combat distance) from a big boss
#define PB_THREAT_CAP_HIT 2000.0f    // 26: threat cap counts this much (a crit) on top of the current threat
#define PB_KILL_MELEE_RANGE 15.0f    // 26: melee take kill-order enemies this close first
#define PB_FOCUS_HIT 700             // 26: damage one group member already on an add is counted to deal next
#define PB_KILL_FINISH_PCT 35.0f     // 26: a kill-order enemy under this health is finished before switching kinds
#define PB_CLEAVE_RANGE 12.0f        // 26: a non-boss enemy's front cleave reaches group members this close to it
#define PB_CLEAVE_CONE (60.0f * M_PI_F / 180.0f) // 26: ... within this angle of its facing
#define PB_CLEAVE_MOVE_MS 3000       // 26: one step around an enemy per this time (no dancing)
#define PB_DEATH_LOG_HITS 4          // 23: hits kept for the death log
#define PB_FIGHT_EVAL_MS 200         // 26: raid fight start/end checked this often
#define PB_FIGHT_QUIET_MS 5000       // 26: fight over once no live member fought this long (combat ends ~5 s after the last hit)
#define PB_FIGHT_STALE_MS 30000      // 26: no bot of the leader checked the fight this long: written as it is
#define PB_FIGHT_OOM_PCT 10.0f       // 26: out of mana below this
#define PB_OT_HOLD_HIGH 0.9f         // 23: off-tank stops attacking at this share of the holding tank's boss threat
#define PB_OT_HOLD_LOW 0.8f          // 23: ... and attacks again below this share
#define PB_OT_WAIT_MAX 25            // 23: profile otwait limit (s), below PB_OT_DELAY_TIMEOUT
#define PB_GRAB_THREAT_LEAD 1.5f     // 20b: grabbing tank walks the boss back at this threat lead ...
#define PB_GRAB_MAX_BUILD 8000       // 20b: ... or after the boss was on it this long (ms)
#define PB_URGENT_HEAL_PCT 50.0f   // healers heal before crowd control below this (19d)
#define PB_STEP_BACK_TRIGGER 8.0f         // B7: hunter dead zone (no Auto Shot closer than this)
#define PB_STEP_BACK_DISTANCE 15.0f       // B7: spot this far from the target (~12 yd walk)
#define PB_STEP_BACK_INTERVAL 3000        // B7: at most one try per 3 s
#define PB_STEP_BACK_MAX_TIME 5000        // B7: a step back that takes longer is over
#define PB_STEP_BACK_CC_CLEARANCE 10.0f   // B7: spot this far from CC'd / CC-marked enemies
#define PB_STEP_BACK_AGGRO_CLEARANCE 20.0f // B7: spot this far from enemies not fighting yet
#define PB_EAT_DRINK_START_PCT 70.0f // out of combat, sit down below this health/mana %
#define PB_AUTO_AOE_RADIUS 10.0f     // pack size = enemies within this of the target (incl. the target)
#define PB_AOE_CC_MARK_RANGE 40.0f   // no auto AoE while a CC-marked enemy is this close
#define PB_TANK_SAFE_LEAD 1.5f       // tank threat >= this x anyone else's = enemy is safe
#define PB_TANK_DANGER_LEAD 1.15f    // tank threat below this x someone else's = about to switch
#define PB_TANK_THREAT_FLOOR 10.0f   // per tank level: threat counted as "anyone else" at minimum
#define PB_SUNDER_REFRESH_MS 5000    // re-apply a full Sunder Armor stack with this much time left
#define PB_SHIELD_BLOCK_HEALTH_PCT 60.0f // tank Shield Block when below this health...
#define PB_SHIELD_BLOCK_SPARE_RAGE 400   // ...or with this much rage (x10) to spare
#define PB_BLOODRAGE_MAX_RAGE 200        // B13: tank Bloodrage in a fight below this rage (x10)...
#define PB_BLOODRAGE_MIN_HEALTH_PCT 50.0f // ...and above this health % (it costs health)
#define PB_HEAL_SKIP_LOG_PCT 80.0f    // healer log: hurt allies below this health it cannot reach
#define PB_FIRE_SEARCH_RANGE 45.0f    // F6: enemy ground fire / ground casts looked for within this
#define PB_FIRE_STEP_OUT 3.0f         // F6: escape spot this far outside the fire edge
#define PB_FIRE_SPOT_MARGIN 1.5f      // F6: escape spot at least this far from any other fire
#define PB_FIRE_DODGE_MAX_TIME 4000   // F6: a step out that takes longer is over
#define PB_FIRE_NO_CHASE_RANGE 6.0f   // F6: ranged / healers do not chase while fire is this close (beyond its edge)
#define PB_FIRE_RANGED_REACH 30.0f    // F6: ranged damage dealers keep their target within this
#define PB_KITE_POINT_SPACING 4.0f    // F3: recorded kite path: a point every 4 yd
#define PB_KITE_POINT_REACHED 2.5f    // F3: kiter is at a path point within this
#define PB_KITE_CLAIM_RANGE 50.0f     // F3: kiter takes bosses within this of the path start
#define PB_KITE_OPEN_TIMEOUT 20000    // F3: kiter pull: the boss must be fighting within 20 s (walk to the path start)
#define PB_KITE_RUN_START 20.0f       // F3: without Distracting Shot: run out once the boss on the kiter is this close
#define PB_KITE_OUT_GRACE 4000        // F3: just ran off: the boss may need this long to start fighting
#define PB_KITE_END_WAIT 3000         // F3: at the path end, Feign Death after this long
#define PB_KITE_FEIGN_HEALTH_PCT 50.0f // F3: caught by the boss on the way out below this health: Feign Death
#define PB_KITE_FEIGN_MIN_TIME 2000   // F3: lie still at least this long
#define PB_KITE_BACK_CLEARANCE 30.0f  // F3: get up once the boss has turned away and is this far
#define PB_KITE_RETURN_TIMEOUT 15000 // F3: the walk to the pull spot ends after this
#define PB_KITE_BACK_GAP 30.0f        // F3: running back, stay this far behind a walking boss (aggro range 20)

bool PartyBotAI::OnSessionLoaded(PlayerBotEntry* entry, WorldSession* sess)
{
    if (!m_race && !m_class)
    {
        sess->LoginPlayer(entry->playerGUID);
        return true;
    }

    return SpawnNewPlayer(sess, m_class, m_race, m_mapId, m_instanceId, m_x, m_y, m_z, m_o, sObjectAccessor.FindPlayer(m_cloneGuid), m_gender);
}

void PartyBotAI::CloneFromPlayer(Player const* pPlayer)
{
    if (!pPlayer)
        return;

    if (pPlayer->GetLevel() != me->GetLevel())
    {
        me->GiveLevel(pPlayer->GetLevel());
        me->InitTalentForLevel();
        me->SetUInt32Value(PLAYER_XP, 0);
    }

    // Learn all of the target's spells.
    for (const auto& spell : pPlayer->GetSpellMap())
    {
        if (spell.second.disabled)
            continue;

        if (spell.second.state == PLAYERSPELL_REMOVED)
            continue;

        SpellEntry const* pSpellEntry = sSpellMgr.GetSpellEntry(spell.first);
        if (!pSpellEntry)
            continue;

        uint32 const firstRankId = sSpellMgr.GetFirstSpellInChain(spell.first);
        if (!me->HasSpell(spell.first))
            me->LearnSpell(spell.first, false, (firstRankId == spell.first && GetTalentSpellPos(firstRankId)));
    }

    me->GetHonorMgr().SetHighestRank(pPlayer->GetHonorMgr().GetHighestRank());
    me->GetHonorMgr().SetRank(pPlayer->GetHonorMgr().GetRank());

    // Unequip current gear
    for (int i = EQUIPMENT_SLOT_START; i < EQUIPMENT_SLOT_END; ++i)
        me->AutoUnequipItemFromSlot(i);

    // Copy gear from target.
    for (int i = EQUIPMENT_SLOT_START; i < EQUIPMENT_SLOT_END; ++i)
    {
        if (Item* pItem = pPlayer->GetItemByPos(INVENTORY_SLOT_BAG_0, i))
        {
            me->SatisfyItemRequirements(pItem->GetProto());
            me->StoreNewItemInBestSlots(pItem->GetEntry(), 1, pItem->GetEnchantmentId(EnchantmentSlot(0)));
        }
    }
}

Player* PartyBotAI::GetPartyLeader() const
{
    Group* pGroup = me->GetGroup();
    if (!pGroup)
        return nullptr;

    if (Player* originalLeader = ObjectAccessor::FindPlayerNotInWorld(m_leaderGuid))
    {
        if (me->InBattleGround() == originalLeader->InBattleGround())
        {
            // In case the original spawner is not in the same group as the bots anymore.
            if (pGroup != originalLeader->GetGroup())
                return nullptr;

            // In case the current leader is the bot itself and it's not inside a Battleground.
            ObjectGuid currentLeaderGuid = pGroup->GetLeaderGuid();
            if (currentLeaderGuid == me->GetObjectGuid() && !me->InBattleGround())
                return nullptr;
        }

        return originalLeader;
    }
    return nullptr;
}

bool PartyBotAI::DrinkAndEat()
{
    if (m_isBuffing)
        return false;

    if (me->GetVictim())
        return false;

    // Like a player: sit down only when clearly low; once sitting, eat/drink up to full.
    bool const isEating = IsEating(me);
    bool const isDrinking = IsDrinking(me);
    bool const isSitting = isEating || isDrinking;
    float const healthPct = me->GetHealthPercent();
    float const manaPct = me->GetPowerType() == POWER_MANA ? me->GetPowerPercent(POWER_MANA) : 100.0f;

    bool const needToEat = healthPct < 100.0f && (isSitting || healthPct < PB_EAT_DRINK_START_PCT);
    bool const needToDrink = manaPct < 100.0f && (isSitting || manaPct < PB_EAT_DRINK_START_PCT);

    if (!needToEat && !needToDrink)
        return false;

    if (!isSitting)
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Brain] %s: sits down to %s (health %.0f%%, mana %.0f%%, food %u, drink %u)",
            me->GetName(), needToDrink ? (needToEat ? "eat and drink" : "drink") : "eat", healthPct, manaPct,
            GetFoodSpellId(me, false), GetFoodSpellId(me, true));

    // Mage: Evocation first (when ready), drink afterwards for what is still missing.
    if (me->GetClass() == CLASS_MAGE && !isSitting && manaPct < PB_EAT_DRINK_START_PCT &&
        m_spells.mage.pEvocation && CanTryToCastSpell(me, m_spells.mage.pEvocation))
    {
        if (me->GetMotionMaster()->GetCurrentMovementGeneratorType())
        {
            me->StopMoving();
            me->GetMotionMaster()->Clear(false, true);
            me->GetMotionMaster()->MoveIdle();
        }
        if (DoCastSpell(me, m_spells.mage.pEvocation) == SPELL_CAST_OK)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: Evocation before drinking (mana %.0f%%)",
                me->GetName(), manaPct);
            return true;
        }
    }

    if (!isEating && needToEat)
    {
        if (me->GetMotionMaster()->GetCurrentMovementGeneratorType())
        {
            me->StopMoving();
            me->GetMotionMaster()->Clear(false, true);
            me->GetMotionMaster()->MoveIdle();
        }
        if (SpellEntry const* pSpellEntry = sSpellMgr.GetSpellEntry(GetFoodSpellId(me, false)))
        {
            me->CastSpell(me, pSpellEntry, true);
            me->RemoveSpellCooldown(pSpellEntry);
        }
        return true;
    }

    if (!isDrinking && needToDrink)
    {
        if (me->GetMotionMaster()->GetCurrentMovementGeneratorType())
        {
            me->StopMoving();
            me->GetMotionMaster()->Clear(false, true);
            me->GetMotionMaster()->MoveIdle();
        }
        if (SpellEntry const* pSpellEntry = sSpellMgr.GetSpellEntry(GetFoodSpellId(me, true)))
        {
            me->CastSpell(me, pSpellEntry, true);
            me->RemoveSpellCooldown(pSpellEntry);
        }
        return true;
    }

    return needToEat || needToDrink;
}

bool PartyBotAI::ShouldAutoRevive() const
{
    if (me->GetDeathState() == DEAD)
        return true;

    bool alivePlayerNearby = false;
    Group* pGroup = me->GetGroup();
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        if (Player* pMember = itr->getSource())
        {
            if (pMember == me)
                continue;

            if (pMember->IsInCombat())
                return false;

            if (pMember->IsAlive())
            {
                if (IsHealerClass(pMember->GetClass()))
                    return false;

                if (me->IsWithinDistInMap(pMember, 15.0f))
                    alivePlayerNearby = true;
            }
        }
    }

    return alivePlayerNearby;
}

static Creature* FindWorldBossNear(WorldObject const* pObj, float range);

bool PartyBotAI::CanTryToCastSpell(Unit const* pTarget, SpellEntry const* pSpellEntry) const
{
    if (!CombatBotBaseAI::CanTryToCastSpell(pTarget, pSpellEntry))
        return false;

    // 20b: no damaging area spells on or beside a boss unless "aoe on" (forced): Arcane Explosion and
    // co. on whelps next to Broodlord pulled him off the tanks. Tanks keep their shouts; heals stay.
    if (m_aoeMode != PB_AOE_FORCED && m_role != ROLE_TANK && pSpellEntry->IsAreaOfEffectSpell() &&
        !pSpellEntry->IsPositiveSpell() && FindWorldBossNear(pTarget ? pTarget : me, 15.0f))
        return false;

    // Holding position or stacked: no spells that move the caster (Charge, Intercept, Feral Charge, Blink).
    if (!CanMoveOnOwn() &&
       (pSpellEntry->HasEffect(SPELL_EFFECT_CHARGE) || pSpellEntry->HasEffect(SPELL_EFFECT_LEAP)))
        return false;

    // Following a moving leader (toggle: always; other follow modes: out of combat and no
    // target): only instant spells, a cast would stop the bot. A bot with a target fights.
    if (!m_holdPosition && (pSpellEntry->IsChanneledSpell() || pSpellEntry->GetCastTime(me) > 0) &&
       (m_followMode == PB_FOLLOW_STACKED || (!me->IsInCombat() && !me->GetVictim())))
    {
        Player const* pLeader = GetPartyLeader();
        if (me->IsMoving() || (pLeader && pLeader->IsMoving()))
            return false;
    }

    // B7 hunter stepping back: only instant spells (a cast would stop the walk).
    if ((pSpellEntry->IsChanneledSpell() || pSpellEntry->GetCastTime(me) > 0) && IsSteppingBack())
        return false;

    if (pSpellEntry->IsAreaOfEffectSpell() && !pSpellEntry->IsPositiveSpell() && !IsInDuel())
    {
        // AoE is free to use (the tank tab-tanks and catches up). Rules: never break crowd control
        // (forced AoE of damage dealers excepted), never pull enemies that are not fighting yet
        // (weak ones excepted). Damage dealers with aoe off cast no damaging area spells.
        bool const dps = m_role == ROLE_MELEE_DPS || m_role == ROLE_RANGE_DPS;
        if (dps && GetEffectiveAoEMode() == PB_AOE_OFF && IsDamageAreaSpell(pSpellEntry))
            return false;
        bool const forced = dps && m_aoeMode == PB_AOE_FORCED;

        // Not near a CC-marked enemy, even before its crowd control lands (tanks: radius rule only).
        if (!forced && m_role != ROLE_TANK && GetCCMarkedEnemyNearby())
            return false;

        std::list<Unit*> targets;
        me->GetEnemyListInRadiusAround(GetAreaCenter(me, pTarget, pSpellEntry), GetAreaRadius(pSpellEntry), targets);

        for (auto const& pEnemy : targets)
        {
            if (!forced && pEnemy->HasBreakableByDamageCrowdControlAura())
                return false;

            if (!pEnemy->IsInCombat() && (pEnemy->GetLevel() + 5) > me->GetLevel() &&
                pEnemy->IsValidAttackTarget(me))
                return false;
        }
    }
    else if (pTarget && !pSpellEntry->IsPositiveSpell() && !IsInDuel() && !IsChainSpellSafe(pTarget, pSpellEntry))
        return false;

    return true;
}

// Chain spells are not area spells in the spell data, but jump to enemies next to the target
// (ranged: up to 10 yd per jump, as the core searches; melee such as Cleave: around the caster).
// Same rules as area spells: never break crowd control (CC marks: not for tanks), never pull
// enemies that are not fighting yet (weak ones excepted).
bool PartyBotAI::IsChainSpellSafe(Unit const* pTarget, SpellEntry const* pSpellEntry) const
{
    uint32 jumps = 0;
    for (uint32 i = 0; i < MAX_EFFECT_INDEX; ++i)
        if (pSpellEntry->Effect[i] && pSpellEntry->EffectChainTarget[i] > 1)
            jumps = std::max(jumps, pSpellEntry->EffectChainTarget[i] - 1);
    if (!jumps)
        return true;

    bool const melee = pSpellEntry->DmgClass == SPELL_DAMAGE_CLASS_MELEE;
    std::list<Unit*> targets;
    me->GetEnemyListInRadiusAround(melee ? me : pTarget, melee ? ATTACK_DISTANCE + 2.0f : jumps * CHAIN_SPELL_JUMP_RADIUS,
        targets);
    for (auto const& pEnemy : targets)
    {
        if (pEnemy == pTarget)
            continue;
        if (pEnemy->HasBreakableByDamageCrowdControlAura() || (m_role != ROLE_TANK && IsForbiddenTarget(pEnemy)))
            return false;
        if (!pEnemy->IsInCombat() && (pEnemy->GetLevel() + 5) > me->GetLevel() && pEnemy->IsValidAttackTarget(me))
            return false;
    }
    return true;
}

bool PartyBotAI::CanUseCrowdControl(SpellEntry const* pSpellEntry, Unit* pTarget) const
{
    if (IsInDuel())
        return true;

    if (pSpellEntry->HasAuraInterruptFlag(AURA_INTERRUPT_DAMAGE_CANCELS) &&
        AreOthersOnSameTarget(pTarget->GetObjectGuid()))
        return false;

    if (pSpellEntry->HasSingleTargetAura())
    {
        auto const& singleAuras = me->GetSingleCastSpellTargets();
        if (singleAuras.find(pSpellEntry) != singleAuras.end())
            return false;
    }

    return true;
}

bool PartyBotAI::AttackStart(Unit* pVictim)
{
    m_isBuffing = false;

    if (me->IsMounted())
        me->RemoveSpellsCausingAura(SPELL_AURA_MOUNTED);

    if (me->Attack(pVictim, true))
    {
        BeginChasing(pVictim);
        return true;
    }

    return false;
}

Unit* PartyBotAI::GetMarkedTarget(RaidTargetIcon mark) const
{
    ObjectGuid targetGuid = me->GetGroup()->GetTargetWithIcon(mark);
    if (targetGuid.IsUnit())
        return me->GetMap()->GetUnit(targetGuid);

    return nullptr;
}

Unit* PartyBotAI::SelectAttackTarget(Player* pLeader, char const*& reason) const
{
    if (IsInDuel())
    {
        if (me->m_duel->opponent && IsValidHostileTarget(me->m_duel->opponent))
        {
            reason = "duel";
            return me->m_duel->opponent;
        }
    }
    else
    {
        // Ordered target, skull, focus marks.
        if (Unit* pPreferred = GetPreferredTarget(reason))
            return pPreferred;

        // Who is the leader attacking.
        if (Unit* pVictim = pLeader->GetVictim())
        {
            if (IsValidHostileTarget(pVictim) && !IsForbiddenTarget(pVictim) && !IsOutsideTankArea(pVictim))
            {
                reason = "leader's target";
                return pVictim;
            }
        }
    }

    // Who is attacking me. A tank takes a boss first (20a: whelps hitting the tank never pull it
    // off Broodlord).
    if (m_role == ROLE_TANK)
        for (const auto pAttacker : me->GetAttackers())
            if (IsBossTarget(pAttacker) && IsValidHostileTarget(pAttacker) && !IsForbiddenTarget(pAttacker))
            {
                reason = "boss attacks me";
                return pAttacker;
            }
    for (const auto pAttacker : me->GetAttackers())
    {
        if (IsValidHostileTarget(pAttacker) && !IsForbiddenTarget(pAttacker))
        {
            reason = "attacks me";
            return pAttacker;
        }
    }

    if (!IsInDuel())
    {
        // Check if other group members are under attack.
        if (Unit* pPartyAttacker = SelectPartyAttackTarget())
        {
            reason = "attacks a group member";
            return pPartyAttacker;
        }
    }

    // Assist pet if its in combat.
    if (Pet* pPet = me->GetPet())
    {
        if (Unit* pPetAttacker = pPet->GetAttackerForHelper())
            if (IsValidHostileTarget(pPetAttacker) && !IsForbiddenTarget(pPetAttacker))
            {
                reason = "attacks my pet";
                return pPetAttacker;
            }
    }

    return nullptr;
}

Unit* PartyBotAI::SelectPartyAttackTarget() const
{
    Group* pGroup = me->GetGroup();
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        if (Player* pMember = itr->getSource())
        {
            // We already checked self.
            if (pMember == me)
                continue;
            // 20b: a sweeping / camping rogue being hit does not pull the group into a fight.
            if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                if (pAI->HasDeviceJob() || pAI->IsCamping())
                    continue;

            for (const auto pAttacker : pMember->GetAttackers())
            {
                if (IsValidHostileTarget(pAttacker) && !IsForbiddenTarget(pAttacker) &&
                    me->IsWithinDist(pAttacker, 50.0f) && !IsOutsideTankArea(pAttacker))
                    return pAttacker;
            }
            // 25: enemies hitting a creature a member controls (Razorgore on the orb) count too.
            if (Unit* pCharm = pMember->GetCharm())
                for (const auto pAttacker : pCharm->GetAttackers())
                    if (IsValidHostileTarget(pAttacker) && !IsForbiddenTarget(pAttacker) && me->IsWithinDist(pAttacker, 50.0f) &&
                        !IsOutsideTankArea(pAttacker))
                        return pAttacker;
        }
    }

    return nullptr;
}

Player* PartyBotAI::SelectResurrectionTarget() const
{
    if (IsInDuel())
        return nullptr;

    Group* pGroup = me->GetGroup();
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        if (Player* pMember = itr->getSource())
        {
            // Can't resurrect self.
            if (pMember == me)
                continue;

            if (pMember->GetDeathState() != CORPSE)
                continue;

            if (!me->IsWithinLOSInMap(pMember))
                continue;

            if (m_resurrectionSpell->IsTargetInRange(me, pMember))
                return pMember;
        }
    }

    return nullptr;
}

Player* PartyBotAI::SelectShieldTarget() const
{
    if (IsInDuel())
        return nullptr;

    Group* pGroup = me->GetGroup();
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        if (Player* pMember = itr->getSource())
        {
            // We already checked self.
            if (pMember == me)
                continue;

            if ((pMember->GetHealthPercent() < 90.0f) &&
                IsHealTargetAllowed(pMember) && // 28 stage 4: melee-side healers shield only the melee group
                !pMember->GetAttackers().empty() &&
                !pMember->IsImmuneToMechanic(MECHANIC_SHIELD))
                return pMember;
        }
    }

    return nullptr;
}

bool PartyBotAI::WalkIntoRange(Unit* pTarget, float range, char const* tag, char const* what, float margin)
{
    // 2026-11-17 (user: only saved spots while a boss plan is on): no step toward the target; the spot must be in range.
    if (HasActiveBossProfile(m_leaderGuid))
        return false;
    bool const inRange = me->IsWithinDistInMap(pTarget, range - 2.0f);
    bool const inSight = me->IsWithinLOSInMap(pTarget);
    if (inRange && inSight)
    {
        if (m_approachGuid == pTarget->GetObjectGuid())
        {
            m_approachGuid.Clear();
            me->StopMoving();
            me->GetMotionMaster()->Clear(false, true);
            me->GetMotionMaster()->MoveIdle();
        }
        return false;
    }

    // A point on the line to the target, well inside range (closer when sight is blocked).
    // Chase movement cannot be used: it stops when the target is not the bot's victim.
    float const wanted = inSight ? range - margin : 5.0f;
    float const distance = me->GetDistance(pTarget);
    float const ratio = distance > wanted ? (distance - wanted) / distance : 0.0f;
    float const x = me->GetPositionX() + (pTarget->GetPositionX() - me->GetPositionX()) * ratio;
    float const y = me->GetPositionY() + (pTarget->GetPositionY() - me->GetPositionY()) * ratio;
    float const z = me->GetPositionZ() + (pTarget->GetPositionZ() - me->GetPositionZ()) * ratio;

    if (m_approachGuid != pTarget->GetObjectGuid())
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[%s] %s: walks into %s range of %s (%.0f yd away%s)", tag,
            me->GetName(), what, GetLogName(pTarget).c_str(), distance, inSight ? "" : ", no line of sight");
        m_approachGuid = pTarget->GetObjectGuid();
        if (m_holdPosition)
            SetHoldPosition(false);
    }
    if (me->GetStandState() != UNIT_STAND_STATE_STAND)
        me->SetStandState(UNIT_STAND_STATE_STAND);
    me->GetMotionMaster()->MovePoint(0, x, y, z, MOVE_PATHFINDING | MOVE_RUN_MODE);
    return true;
}

SpellEntry const* PartyBotAI::GetRangedWeaponSpell()
{
    if (me->GetClass() == CLASS_HUNTER) // Auto Shot
        return nullptr;

    Item* pWeapon = me->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_RANGED);
    ItemPrototype const* pProto = pWeapon ? pWeapon->GetProto() : nullptr;
    if (!pProto || pProto->Class != ITEM_CLASS_WEAPON)
        return nullptr;

    uint32 spellId;
    switch (pProto->SubClass)
    {
        case ITEM_SUBCLASS_WEAPON_BOW:      spellId = PB_SPELL_SHOOT_BOW;      break;
        case ITEM_SUBCLASS_WEAPON_GUN:      spellId = PB_SPELL_SHOOT_GUN;      break;
        case ITEM_SUBCLASS_WEAPON_CROSSBOW: spellId = PB_SPELL_SHOOT_CROSSBOW; break;
        case ITEM_SUBCLASS_WEAPON_THROWN:   spellId = PB_SPELL_THROW;          break;
        default:                            return nullptr; // wands: casters use Shoot themselves
    }

    // A player learns these with the weapon skill at the trainer.
    if (!me->HasSpell(spellId))
    {
        me->LearnSpell(spellId, false);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Shoot] %s: learns spell %u for %s", me->GetName(), spellId,
            pProto->Name1);
    }
    return sSpellMgr.GetSpellEntry(spellId);
}

bool PartyBotAI::ShootRangedWeapon(Unit* pTarget)
{
    SpellEntry const* pSpellEntry = GetRangedWeaponSpell();
    if (!pSpellEntry || !CanTryToCastSpell(pTarget, pSpellEntry) || !me->IsWithinLOSInMap(pTarget))
        return false;

    SpellCastResult result = DoCastSpell(pTarget, pSpellEntry);
    if (result == SPELL_FAILED_NEED_AMMO || result == SPELL_FAILED_NO_AMMO)
    {
        AddRangedAmmo();
        result = DoCastSpell(pTarget, pSpellEntry);
    }
    return result == SPELL_CAST_OK;
}

// Crowd-controls the CC marks given to this bot (pull timer, in and out of combat). Out of spell
// range or line of sight it first walks there, except on stay (it says so once and stays). Never
// the target of its own attack order. Returns true while it casts or walks for it.
static char const* GetCreatureTypeName(uint32 creatureType)
{
    switch (creatureType)
    {
        case CREATURE_TYPE_BEAST:      return "beast";
        case CREATURE_TYPE_DRAGONKIN:  return "dragonkin";
        case CREATURE_TYPE_DEMON:      return "demon";
        case CREATURE_TYPE_ELEMENTAL:  return "elemental";
        case CREATURE_TYPE_GIANT:      return "giant";
        case CREATURE_TYPE_UNDEAD:     return "undead";
        case CREATURE_TYPE_HUMANOID:   return "humanoid";
        case CREATURE_TYPE_CRITTER:    return "critter";
        case CREATURE_TYPE_MECHANICAL: return "mechanical";
    }
    return "wrong creature type";
}

bool PartyBotAI::HasCrowdControlSpell() const
{
    return GetCrowdControlSpell() || (me->GetClass() == CLASS_WARLOCK && m_spells.warlock.pFear);
}

// The class CC spell; a warlock fears what it cannot banish (not a demon or elemental, or no
// Banish yet).
SpellEntry const* PartyBotAI::GetCrowdControlSpellFor(Unit const* pTarget) const
{
    SpellEntry const* pSpellEntry = GetCrowdControlSpell();
    if (me->GetClass() == CLASS_WARLOCK && m_spells.warlock.pFear &&
        (!pSpellEntry || (pSpellEntry->TargetCreatureType &&
                         !(pSpellEntry->TargetCreatureType & pTarget->GetCreatureTypeMask()))))
        return m_spells.warlock.pFear;
    return pSpellEntry;
}

bool PartyBotAI::CrowdControlMarkedTargets()
{
    if (!HasCrowdControlSpell())
        return false;

    for (auto mark : m_marksToCC)
    {
        Unit* pTarget = GetMarkedTarget(mark);
        if (!pTarget || !IsCCMarkPending(pTarget))
            continue;

        SpellEntry const* pSpellEntry = GetCrowdControlSpellFor(pTarget);
        if (!pSpellEntry)
            continue;

        // Never start a fight for a CC mark: an enemy that is not fighting yet is never crowd-
        // controlled or walked to, also not during a pull timer (B10: a resisted CC before the
        // tank's pull lands gives the CC bot first aggro, and a boss next to the mark with it).
        if (!pTarget->IsInCombat())
        {
            if (m_ccIdleLoggedGuid != pTarget->GetObjectGuid())
            {
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[CC] %s: %s waits for %s (not fighting yet, %s)",
                    me->GetName(), pSpellEntry->SpellName[0].c_str(), GetLogName(pTarget).c_str(),
                    IsPullCCWindow() ? "pull not landed" : "no pull order");
                m_ccIdleLoggedGuid = pTarget->GetObjectGuid();
            }
            continue;
        }

        // Wrong creature type or immune: release the mark instead of trying forever.
        if (pSpellEntry->TargetCreatureType && !(pSpellEntry->TargetCreatureType & pTarget->GetCreatureTypeMask()))
        {
            ReleaseCCMark(pTarget, pSpellEntry, GetCreatureTypeName(pTarget->GetCreatureType()));
            continue;
        }
        if (pTarget->IsImmuneToSpell(pSpellEntry, false) ||
           (pSpellEntry->Mechanic && pTarget->IsImmuneToMechanic(Mechanics(pSpellEntry->Mechanic))))
        {
            ReleaseCCMark(pTarget, pSpellEntry, "immune");
            continue;
        }

        // On stay (stay, comestay, move here) the bot never walks off its spot for a CC mark.
        if (m_holdPosition && !IsInCrowdControlReach(pTarget))
        {
            if (m_ccOutOfReachGuid != pTarget->GetObjectGuid())
            {
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[CC] %s: on stay, %s out of %s range or sight (%.0f yd), stays",
                    me->GetName(), GetLogName(pTarget).c_str(), pSpellEntry->SpellName[0].c_str(), me->GetDistance(pTarget));
                SayInParty(std::string("Can't reach ") + pTarget->GetName() + " for " + pSpellEntry->SpellName[0] +
                    " from my spot.");
                m_ccOutOfReachGuid = pTarget->GetObjectGuid();
            }
            continue;
        }

        float const range = Spells::GetSpellMaxRange(sSpellRangeStore.LookupEntry(pSpellEntry->rangeIndex));
        if (WalkIntoRange(pTarget, range, "CC", pSpellEntry->SpellName[0].c_str()))
            return true;

        if (!CanTryToCastSpell(pTarget, pSpellEntry))
            continue;

        m_ccCastForMark = true;                  // OnCastStarted: source "mark"
        SpellCastResult const result = DoCastSpell(pTarget, pSpellEntry);
        m_ccCastForMark = false;
        if (result == SPELL_CAST_OK)
        {
            me->ClearUnitState(UNIT_STATE_MELEE_ATTACKING);
            m_ccFailGuid.Clear();
            return true;
        }
        if (m_ccFailGuid != pTarget->GetObjectGuid() || m_ccFailResult != uint32(result))
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[CC] %s: %s on %s fails (cast result %u)", me->GetName(),
                pSpellEntry->SpellName[0].c_str(), GetLogName(pTarget).c_str(), uint32(result));
            m_ccFailGuid = pTarget->GetObjectGuid();
            m_ccFailResult = uint32(result);
        }
        if (result == SPELL_FAILED_BAD_TARGETS || result == SPELL_FAILED_IMMUNE || result == SPELL_FAILED_HIGHLEVEL)
            ReleaseCCMark(pTarget, pSpellEntry, result == SPELL_FAILED_HIGHLEVEL ? "level too high" : "not a valid target");
    }
    return false;
}

bool PartyBotAI::IsCCMarkPending(Unit const* pTarget) const
{
    return pTarget->GetObjectGuid() != m_orderedTargetGuid &&
          !m_releasedCC.count(pTarget->GetObjectGuid()) &&
          !pTarget->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL) &&
           IsValidHostileTarget(pTarget) && !AreOthersOnSameTarget(pTarget->GetObjectGuid());
}

bool PartyBotAI::HasPendingCCMark() const
{
    if (!HasCrowdControlSpell())
        return false;

    for (auto mark : m_marksToCC)
        if (Unit const* pTarget = GetMarkedTarget(mark))
            if (IsCCMarkPending(pTarget) && (!m_holdPosition || IsInCrowdControlReach(pTarget)))
                return true;
    return false;
}

bool PartyBotAI::IsInCrowdControlReach(Unit const* pTarget) const
{
    SpellEntry const* pSpellEntry = GetCrowdControlSpellFor(pTarget);
    if (!pSpellEntry)
        return false;
    float const range = Spells::GetSpellMaxRange(sSpellRangeStore.LookupEntry(pSpellEntry->rangeIndex));
    return me->IsWithinDistInMap(pTarget, range - 2.0f) && me->IsWithinLOSInMap(pTarget);
}

void PartyBotAI::ReleaseCCMark(Unit* pTarget, SpellEntry const* pSpellEntry, char const* why)
{
    if (!m_releasedCC.insert(pTarget->GetObjectGuid()).second)
        return;

    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Mark] %s: cannot %s %s (%s), mark released, attacked normally",
        me->GetName(), pSpellEntry->SpellName[0].c_str(), GetLogName(pTarget).c_str(), why);
    SayInParty(std::string("Can't ") + pSpellEntry->SpellName[0] + " " + pTarget->GetName() + " (" + why +
        ") - attacking it instead.");
}

// B9: an attack order on one of this bot's CC marks releases the mark for this fight (also for
// healers, who get no attack order), so the bot does not crowd-control it again.
void PartyBotAI::ReleaseCCMarkForAttackOrder(Unit* pTarget)
{
    Group* pGroup = me->GetGroup();
    if (!pGroup)
        return;
    for (auto mark : m_marksToCC)
        if (pGroup->GetTargetWithIcon(mark) == pTarget->GetObjectGuid() &&
            m_releasedCC.insert(pTarget->GetObjectGuid()).second)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Mark] %s: CC mark on %s released (attack order)", me->GetName(),
                GetLogName(pTarget).c_str());
            return;
        }
}

void PartyBotAI::SayInParty(std::string const& text) const
{
    Group* pGroup = me->GetGroup();
    if (!pGroup)
        return;

    WorldPacket data;
    ChatHandler::BuildChatPacket(data, CHAT_MSG_PARTY, text.c_str(), LANG_UNIVERSAL, CHAT_TAG_NONE,
        me->GetObjectGuid(), me->GetName());
    pGroup->BroadcastPacket(&data, false);
}

static char const* GetRaidIconName(RaidTargetIcon icon)
{
    static char const* const names[TARGET_ICON_COUNT] =
        { "star", "circle", "diamond", "triangle", "moon", "square", "cross", "skull" };
    return icon < TARGET_ICON_COUNT ? names[icon] : "?";
}

// "moon = Ade (Polymorph), triangle = Ki (Shackle Undead, manual)"; empty if no bot has a CC mark.
static std::string DescribeCCMarks(std::vector<PartyBotAI*> const& bots)
{
    std::string text;
    for (PartyBotAI const* pAI : bots)
    {
        SpellEntry const* pSpell = pAI->GetCrowdControlSpell();
        std::string spellName = pSpell ? pSpell->SpellName[0] : std::string("no CC spell");
        if (pAI->me->GetClass() == CLASS_WARLOCK && pAI->m_spells.warlock.pFear)
            spellName = pSpell ? spellName + ", else Fear" : std::string("Fear");
        for (auto mark : pAI->m_marksToCC)
        {
            text += text.empty() ? "" : ", ";
            text += std::string(GetRaidIconName(mark)) + " = " + pAI->me->GetName() + " (" +
                spellName + (pAI->m_ccMarksAuto ? ")" : ", manual)");
        }
    }
    return text;
}

void PartyBotAI::AssignCCMarks(Player* pLeader, bool reset, char const* why)
{
    Group* pGroup = pLeader ? pLeader->GetGroup() : nullptr;
    if (!pGroup)
        return;

    std::vector<PartyBotAI*> bots;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        if (Player* pMember = itr->getSource())
            if (PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI()))
                if (pAI->m_initialized)
                    bots.push_back(pAI);

    std::string const before = DescribeCCMarks(bots);

    // Manual assignments stay (and keep their marks) unless reset; automatic ones are redone.
    std::set<RaidTargetIcon> taken;
    for (PartyBotAI* pAI : bots)
    {
        if (reset || pAI->m_ccMarksAuto)
        {
            pAI->m_marksToCC.clear();
            pAI->m_ccMarksAuto = false;
        }
        if (reset)
            pAI->m_releasedCC.clear();
        taken.insert(pAI->m_marksToCC.begin(), pAI->m_marksToCC.end());
    }

    // One fixed mark per class; another bot of the same class takes the next free spare mark.
    static std::pair<uint8, RaidTargetIcon> const classMarks[] =
    {
        { CLASS_MAGE,    RAID_TARGET_ICON_MOON },
        { CLASS_PRIEST,  RAID_TARGET_ICON_TRIANGLE },
        { CLASS_WARLOCK, RAID_TARGET_ICON_DIAMOND },
        { CLASS_ROGUE,   RAID_TARGET_ICON_STAR },
        { CLASS_DRUID,   RAID_TARGET_ICON_CIRCLE },
        { CLASS_PALADIN, RAID_TARGET_ICON_SQUARE },
    };
    static RaidTargetIcon const spareMarks[] =
        { RAID_TARGET_ICON_SQUARE, RAID_TARGET_ICON_CIRCLE, RAID_TARGET_ICON_DIAMOND, RAID_TARGET_ICON_TRIANGLE,
          RAID_TARGET_ICON_STAR };

    for (auto const& classMark : classMarks)
    {
        for (PartyBotAI* pAI : bots)
        {
            if (pAI->me->GetClass() != classMark.first || !pAI->m_marksToCC.empty() || !pAI->HasCrowdControlSpell())
                continue;

            RaidTargetIcon mark = classMark.second;
            if (taken.count(mark))
            {
                auto const itr = std::find_if(std::begin(spareMarks), std::end(spareMarks),
                    [&taken](RaidTargetIcon spare) { return !taken.count(spare); });
                if (itr == std::end(spareMarks))
                    continue;
                mark = *itr;
            }
            pAI->m_marksToCC.push_back(mark);
            pAI->m_ccMarksAuto = true;
            taken.insert(mark);
        }
    }

    std::string const after = DescribeCCMarks(bots);
    if (!reset && after == before)
        return;

    std::string const text = after.empty() ? "no CC marks (no bot can crowd-control)" : after;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Mark] %s: CC marks (%s): %s", pLeader->GetName(), why, text.c_str());
    if (!bots.empty())
        bots.front()->SayInParty("CC marks: " + text);
}

void PartyBotAI::AddToPlayerGroup()
{
    Player* pPlayer = ObjectAccessor::FindPlayer(m_leaderGuid);
    if (!pPlayer)
        return;

    Group* group = pPlayer->GetGroup();
    if (!group)
    {
        group = new Group;
        // new group: if can't add then delete
        if (!group->Create(pPlayer->GetObjectGuid(), pPlayer->GetName()))
        {
            delete group;
            return;
        }
        sObjectMgr.AddGroup(group);
    }

    if (me->GetGroup() != group)
    {
        if (me->GetGroup())
            me->RemoveFromGroup();

        // A full party becomes a raid (several bots added at once all pass the add check first).
        if (!group->isRaidGroup() && group->IsFull())
        {
            group->ConvertToRaid();
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: party full, converted to a raid", pPlayer->GetName());
        }
        bool const joined = group->AddMember(me->GetObjectGuid(), me->GetName());
        if (joined)
            sPlayerBotMgr.NoteRaidJoin(pPlayer->GetObjectGuid()); // 2026-11-18: saved raid layout once the joins stop
        if (!joined)
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: could not join %s's group (full?)", me->GetName(), pPlayer->GetName());
        else if (group->isRaidGroup() && m_role == ROLE_HEALER)
        {
            // 23 (Vael test 00:22): party heals (Prayer of Healing, Tranquility, totems) reach only the own
            // raid group; all priests sat in groups 5-6 and the melee groups died to Fire Nova. A joining
            // healer moves to the group with the fewest healers that has room (ties: the lowest group).
            uint8 healers[MAX_RAID_SUBGROUPS] = {};
            for (GroupReference* itr = group->GetFirstMember(); itr != nullptr; itr = itr->next())
                if (Player* pMember = itr->getSource())
                    if (pMember != me)
                        if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                            if (pAI->GetRole() == ROLE_HEALER && group->GetMemberGroup(pMember->GetObjectGuid()) < MAX_RAID_SUBGROUPS)
                                ++healers[group->GetMemberGroup(pMember->GetObjectGuid())];
            // Healers join after the damage dealers (00:45 test: groups 1-6 were full, all 11 healers
            // landed in groups 7-8): a full group trades a non-healer bot for this healer.
            uint8 const current = group->GetMemberGroup(me->GetObjectGuid());
            uint8 best = current;
            for (uint8 sub = 0; sub < MAX_RAID_SUBGROUPS; ++sub)
                if (best >= MAX_RAID_SUBGROUPS || healers[sub] < healers[best])
                    best = sub;
            if (best < MAX_RAID_SUBGROUPS && best != current && healers[best] < healers[current])
            {
                Player* pTrade = nullptr;
                if (!group->HasFreeSlotSubGroup(best))
                    for (GroupReference* itr = group->GetFirstMember(); itr != nullptr && !pTrade; itr = itr->next())
                        if (Player* pMember = itr->getSource())
                            if (group->GetMemberGroup(pMember->GetObjectGuid()) == best)
                                if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                                    if (pAI->GetRole() != ROLE_HEALER)
                                        pTrade = pMember;
                if (group->HasFreeSlotSubGroup(best))
                    group->ChangeMembersGroup(me->GetObjectGuid(), best);
                else if (pTrade)
                    group->SwapMembersSubGroups(me, pTrade);
                if (group->GetMemberGroup(me->GetObjectGuid()) == best)
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: healer moves to raid group %u (%u healer(s) there before)%s%s",
                        me->GetName(), uint32(best) + 1, uint32(healers[best]), pTrade ? ", trades places with " : "",
                        pTrade ? pTrade->GetName() : "");
            }
        }
    }
}

void PartyBotAI::OnPacketReceived(WorldPacket const* packet)
{
    //printf("Bot received %s\n", LookupOpcodeName(packet->GetOpcode()));
    switch (packet->GetOpcode())
    {
        case SMSG_LEARNED_SPELL:
        case SMSG_SUPERCEDED_SPELL:
        case SMSG_REMOVED_SPELL:
        {
            if (m_initialized)
                m_resetSpellData = true;
            return;
        }
        case SMSG_DUEL_REQUESTED:
        {
            auto data = std::make_unique<WorldPackets::Duel::DuelAccepted>();
            data->playerGuid = me->GetObjectGuid();
            me->GetSession()->QueuePacket(std::move(data));
            return;
        }
        case SMSG_PARTYKILLLOG:
        {
            if (!me)
                return;

            if (Group const* pGroup = me->GetGroup())
            {
                if (pGroup->GetLootMethod() == ROUND_ROBIN ||
                    pGroup->GetLootMethod() == GROUP_LOOT ||
                    pGroup->GetLootMethod() == NEED_BEFORE_GREED)
                {
                    ObjectGuid victimGuid = *(((uint64*)(*packet).contents()) + 1);
                    if (Creature* pCreature = me->GetMap()->GetCreature(victimGuid))
                    {
                        pCreature->m_Events.AddLambdaEventAtOffset([pCreature, guid = me->GetGUID()]()
                        {
                            if (pCreature->loot.roundRobinPlayer == guid)
                            {
                                // unassign loot from bot so real players can loot
                                pCreature->loot.roundRobinPlayer = 0;
                                pCreature->ForceValuesUpdateAtIndex(UNIT_DYNAMIC_FLAGS);
                            }
                        }, 1);
                    }
                }
            }
            
            return;
        }
    }

    CombatBotBaseAI::OnPacketReceived(packet);
}

void PartyBotAI::OnPlayerLogin()
{
    if (!m_initialized)
        me->SetFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_SPAWNING);
}

void PartyBotAI::UpdateAI(uint32 const diff)
{
    // 26: raid fight report (also for the orb bot, dead and crowd-controlled bots).
    if (m_initialized && me->IsInWorld())
        UpdateFightReport();

    // 25: the orb job owns the bot completely, every world tick (its own body stands still while it steers).
    if (m_initialized && me->IsInWorld() && !me->IsBeingTeleported() && UpdateOrbJob())
    {
        m_block = PB_BLOCK_ORB;
        return;
    }

    if (m_initialized && me->IsInWorld())
    {
        // Toggle: always; other follow modes: out of combat (a cast must not hold the bot back).
        // 25: a bot with a home spot never follows (it goes back to the spot instead).
        if (!m_holdPosition && !m_homeSpot && (m_followMode == PB_FOLLOW_STACKED || !me->IsInCombat()))
            ReactToLeaderMovement();

        if (!m_holdPosition && !m_homeSpot)
            StandUpToFollow();

        FaceCombatTarget();

        // Every tick, so a cancelled CC cast is timed to ~one world tick.
        UpdateCCCastOutcome();

        UpdateDiagnostics();

        LogBossVictims();

        LogGroundFireAura();

        LogDeviceAura();

        LogSweepRogueThreats();

        TrackSpotPull();

        UpdateKiteMovement();

        // 23: the hostile-pull main tank thinks on the very world tick the boss starts fighting
        // (Vaelastrasz turns hostile on his talker; he must not face the raid).
        if (!m_hostilePullGuid.IsEmpty())
            if (Unit* pBoss = me->GetMap()->GetUnit(m_hostilePullGuid))
                if (pBoss->IsInCombat() || (m_hostilePullWasFriendly && IsValidHostileTarget(pBoss)))
                    WakeUp();

        // 23: a running chase stops once a big target is in melee reach (it would end inside his body).
        if ((GetRole() == ROLE_MELEE_DPS || m_role == ROLE_TANK) &&
            me->GetMotionMaster()->GetCurrentMovementGeneratorType() == CHASE_MOTION_TYPE)
            if (Unit* pChased = me->GetVictim())
                if (IsBigMeleeTarget(pChased) && me->CanReachWithMeleeAutoAttack(pChased))
                    StepIntoBigMeleeReach(pChased);

        // Entering combat (attacked, or the group pulled): think on the next tick, not after
        // the rest of the update interval.
        bool const inCombat = me->IsInCombat();
        if (inCombat && !m_wasInCombat)
            WakeUp();
        else if (!inCombat && m_wasInCombat)
        {
            m_releasedCC.clear(); // fight over: released CC marks count again next pull
            m_supplyBagFullLogged = false;
            m_petDismissedForFight = false; // 2026-11-17: a pet dismissed during the fight comes back now
            m_petHid = false;
        }
        m_wasInCombat = inCombat;

        UpdateForcedAoE();

        CheckAmmoBagHaste();

        // Warlock pets passive from the moment they exist (they attack only on the warlock's order).
        if (Pet* pPet = me->GetPet())
            if (pPet->GetPetType() == SUMMON_PET && pPet->IsAlive() && !pPet->HasReactState(REACT_PASSIVE))
                pPet->SetReactState(REACT_PASSIVE);

    }

    m_updateTimer.Update(diff);
    if (m_updateTimer.Passed())
        m_updateTimer.Reset(GetUpdateInterval());
    // 23 (user 2026-11-15, Vael "DPS is a joke"): in a fight a bot that is not casting thinks every world
    // tick (was only every PartyBot.UpdateInterval = 500 ms: up to half a second idle after every cast and
    // global cooldown). A pause (longer timer) still waits.
    else if (!m_initialized || !me->IsInCombat() || me->IsNonMeleeSpellCasted(false, false, true) ||
             m_updateTimer.GetExpiry() > GetUpdateInterval())
        return;

    if (!me->IsInWorld() || me->IsBeingTeleported())
        return;

    // 26: a think tick; each early return below names what kept the bot from its role duty.
    m_block = PB_BLOCK_NONE;

    if (!m_initialized)
    {
        AddToPlayerGroup();

        // Armour cannot be equipped in combat: a bot hit while it spawns (whelps) would stay naked.
        // The combat flag is lifted for the setup below and put back afterwards.
        bool const spawnInCombat = me->IsInCombat();
        if (spawnInCombat)
            me->RemoveFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_IN_COMBAT);

        if (m_race && m_class) // temporary character
        {
            if (m_level && m_level != me->GetLevel())
            {
                me->GiveLevel(m_level);
                me->InitTalentForLevel();
                me->SetUInt32Value(PLAYER_XP, 0);
            }

            if (!m_cloneGuid.IsEmpty())
            {
                CloneFromPlayer(sObjectAccessor.FindPlayer(m_cloneGuid));
                AutoAssignRole();
            }
            else
            {
                LearnPremadeSpecForClass();

                if (m_role == ROLE_INVALID)
                    AutoAssignRole();

                // Ding sync: role talents and trainer spells from the start; the bot earns no XP
                // itself and only levels together with the leader.
                LearnSpellsAndTalentsForLevel(true);
                me->SetPersonalXpRate(0.0f);

                // Random/premade setting: scored gear for class, role and level instead.
                if (sWorld.getConfig(CONFIG_UINT32_PARTY_BOT_AUTO_EQUIP) == PLAYER_BOT_AUTO_EQUIP_STARTING_GEAR)
                    AutoEquipGear(PLAYER_BOT_AUTO_EQUIP_STARTING_GEAR);
                else
                    EquipRoleGear();

                // fix client bug causing some item slots to not be visible
                if (Player* pLeader = GetPartyLeader())
                {
                    me->SetVisibility(VISIBILITY_OFF);
                    pLeader->UpdateVisibilityOf(pLeader, me);
                    me->SetVisibility(VISIBILITY_ON);
                }
            }
            me->UpdateSkillsToMaxSkillsForLevel();
        }
        else // loaded from db
        {
            if (m_role == ROLE_INVALID)
                AutoAssignRole();

            if (me->IsGameMaster())
                me->SetGameMaster(false);

            me->TeleportTo(m_mapId, m_x, m_y, m_z, m_o);
        }

        ResetSpellData();
        PopulateSpellData();
        AddAllSpellReagents();
        EquipAmmoBag();
        FillEmptyBagSlots();
        AddRangedAmmo();
        UpdateFirstAid();
        ApplyBotGuild(); // 24e
        if (spawnInCombat)
        {
            me->SetFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_IN_COMBAT);
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Gear] %s: was in combat while spawning, geared anyway", me->GetName());
        }
        me->RemoveFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_SPAWNING);
        SummonPetIfNeeded();
        me->SetHealthPercent(100.0f);
        me->SetPowerPercent(me->GetPowerType(), 100.0f);

        uint32 newzone, newarea;
        me->GetZoneAndAreaId(newzone, newarea);
        me->UpdateZone(newzone, newarea);

        m_initialized = true;
        m_joinTime = WorldTimer::getMSTime();
        AssignCCMarks(ObjectAccessor::FindPlayer(m_leaderGuid), false, "bot added");
        return;
    }

    // setrole respec (added bots), once out of combat.
    if (m_pendingRespec && !me->IsInCombat())
        RespecForRole();

    if (m_resetSpellData)
    {
        ResetSpellData();
        PopulateSpellData();
        m_resetSpellData = false;
        // A newly learned CC spell (ding) can give this bot a CC mark.
        AssignCCMarks(ObjectAccessor::FindPlayer(m_leaderGuid), false, "spells learned");
    }

    Player* pLeader = GetPartyLeader();
    if (!pLeader)
    {
        botEntry->requestRemoval = true;
        return;
    }

    if (!pLeader->IsInWorld())
        return;

    UpdateDeviceMonitor();

    if (IsLevelSynced() && pLeader->GetLevel() > me->GetLevel())
        SyncLevelWithLeader(pLeader);

    if (pLeader->InBattleGround() &&
        !me->InBattleGround())
    {
        if (m_receivedBgInvite)
        {
            SendBattlefieldPortPacket();
            m_receivedBgInvite = false;
            return;
        }

        // Remain idle until we can join battleground.
        m_block = PB_BLOCK_LEADER_AWAY;
        return;
    }

    if (pLeader->IsTaxiFlying())
    {
        if (me->GetMotionMaster()->GetCurrentMovementGeneratorType())
        {
            me->GetMotionMaster()->Clear(false, true);
            me->GetMotionMaster()->MoveIdle();
        }
        m_block = PB_BLOCK_LEADER_AWAY;
        return;
    }

    if (me->HasUnitState(UNIT_STATE_FEIGN_DEATH) && me->HasAuraType(SPELL_AURA_FEIGN_DEATH) &&
       !me->IsInCombat() && (!me->GetPet() || !me->GetPet()->IsInCombat()) &&
       !me->SelectRandomUnfriendlyTarget(nullptr, 20.0f, false, true))
        me->RemoveSpellsCausingAura(SPELL_AURA_FEIGN_DEATH);
    // 20b (user 2026-11-14 10:40): Feign Death for threat wipes the threat when it lands; the hunter
    // stands up after PB_THREAT_FEIGN_MS and fights on (10:32 test: they lay there for the whole fight).
    // 25 (user 2026-11-15): the Feign Death loop's Frost Trap goes down while the hunter is out of combat
    // (feigned): traps cannot be laid in combat.
    if (m_feignTrapPending && me->HasAuraType(SPELL_AURA_FEIGN_DEATH) && me->GetClass() == CLASS_HUNTER)
    {
        m_feignTrapPending = false;
        SpellCastResult const result = m_spells.hunter.pFrostTrap ? me->CastSpell(me, m_spells.hunter.pFrostTrap, false) :
            SPELL_FAILED_UNKNOWN;
        if (result == SPELL_CAST_OK)
            CountFightCast(m_spells.hunter.pFrostTrap->Id);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Hunter] %s: Frost Trap while feigned: %s (result %u)", me->GetName(),
            result == SPELL_CAST_OK ? "laid" : "failed", uint32(result));
    }
    if (m_threatFeignTime && WorldTimer::getMSTimeDiffToNow(m_threatFeignTime) >= PB_THREAT_FEIGN_MS)
    {
        m_threatFeignTime = 0;
        if (me->HasAuraType(SPELL_AURA_FEIGN_DEATH))
        {
            me->RemoveSpellsCausingAura(SPELL_AURA_FEIGN_DEATH);
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Threat] %s: stands up from Feign Death, fights on", me->GetName());
        }
    }

    if (me->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
    {
        BreakCrowdControlEffects();
        return;
    }

    if (me->IsDead())
    {
        m_wasDead = true;
        if (m_bandageSpellId)
            EndBandage();

        if (me->InBattleGround())
        {
            if (me->GetDeathState() == CORPSE)
            {
                me->BuildPlayerRepop();
                me->RepopAtGraveyard();
            }
        }
        else
        {
            if (ShouldAutoRevive())
            {
                me->ResurrectPlayer(0.5f);
                me->SpawnCorpseBones();
                me->CastSpell(me, PB_SPELL_HONORLESS_TARGET, true);
            }
        }

        return;
    }

    if (m_wasDead)
    {
        m_wasDead = false;
        RepairGear("revived");
    }

    // User 2026-11-14: a new bot joins ready. What it spends out of a fight in its first
    // PB_JOIN_TOPUP_MS (the raid buff round) is refilled (22:49 test: priests and mages sat down
    // at 3% mana right after `raid`).
    if (m_joinTime)
    {
        if (me->IsInCombat() || WorldTimer::getMSTimeDiffToNow(m_joinTime) >= PB_JOIN_TOPUP_MS)
        {
            m_joinTime = 0;
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Brain] %s: join refill over (health %.0f%%, mana %.0f%%)", me->GetName(),
                me->GetHealthPercent(), me->GetPowerType() == POWER_MANA ? me->GetPowerPercent(POWER_MANA) : 100.0f);
        }
        else
        {
            me->SetHealth(me->GetMaxHealth());
            if (me->GetPowerType() == POWER_MANA)
                me->SetPower(POWER_MANA, me->GetMaxPower(POWER_MANA));
        }
    }
    // 22: a boss gear swap whose profile ended while this bot was dead (or away) is undone now.
    if (HasGearSwap() && m_gearSwapFromProfile && !HasActiveBossProfile(m_leaderGuid))
        RestoreGearSwap("boss profile ended");

    // 23: last health loss (bandages break on any damage; Vael's Fire Nova hits the raid every 2 s).
    if (me->GetHealth() < m_lastHealth)
        m_lastDamageTime = WorldTimer::getMSTime();
    m_lastHealth = me->GetHealth();

    // Survival layer (16c): potions, mana gem, bandages; also ends/stops a running bandage.
    if (UpdateSurvival())
    {
        m_block = PB_BLOCK_SURVIVAL;
        return;
    }
    // 23: queued raid consumables (flask).
    if (UpdateConsumes())
    {
        m_block = PB_BLOCK_CONSUMES;
        return;
    }
    // 2026-11-17 (plan line cure): Hourglass Sand / potions from its bags on the boss's afflictions.
    if (UpdatePlanCures())
    {
        m_block = PB_BLOCK_SURVIVAL;
        return;
    }

    // F6: out of enemy ground fire, also on stay / move here, during a pull wait and while casting
    // (the kiter is left out while it kites).
    if (UpdateGroundFire())
    {
        m_block = PB_BLOCK_FIRE;
        return;
    }

    // 23: bombed (Burning Adrenaline): to the bomb spot (sets the hold spot, fighting goes on from there).
    UpdateBombWalk();

    // 28 stage 4: the boss starts a burst spell on his tank: tank cooldowns + potion, shield, pre-heals.
    if (UpdateBurstPrep())
        return;
    // 2026-11-18 (plan line lowhp): boss at or below it: tank cooldowns, healer cooldowns on his target.
    if (UpdateLowHpCooldowns())
        return;
    // 2026-11-17 (user Chromaggus priority 1: "Tranq on every Frenzy, at once"): before threat cap, pull/DPS waits and hiding.
    if (me->GetClass() == CLASS_HUNTER && me->IsInCombat() && UpdateTranqShot())
        return;
    // 2026-11-17 (user Chromaggus): the lever rogue's job (lever, Sprint, run to spot mt, Vanish once a tank has him).
    if (UpdateLeverJob())
        return;
    // 2026-11-17 (user rule): a priest shields the tank at the swap spell's cast start (1 s before it lands).
    if (UpdateSwapShield())
        return;
    // 2026-11-17 16:1x (user): OT1 taunts PB_PRE_SWAP_TAUNT_S before the swap spell; MT dead: the tank he hits takes spot mt.
    UpdateTakeMtSpot();
    if (UpdatePreSwapTaunt())
        return;
    // 27: taunt swap (before the off-tank waits/holds below) and hiding from a stacking debuff.
    if (UpdateTauntSwap())
        return;
    // 2026-11-17 (plan line tanks onspot): spot mt takes the boss back after a swap; a non-tank's boss is taunted from a
    // tank's spot; a backup takes a dead tank's spot (before hiding: a hiding backup is called too).
    // 2026-11-17 (user Chromaggus): the off-tank he attacks while the MT is stunned (Time Lapse) tanks him on its own spot.
    if (UpdateStunCover())
        return;
    if (UpdateMtRetaunt())
        return;
    if (UpdateSpotRescueTaunt())
        return;
    if (UpdateSpotFetch())
    {
        m_block = PB_BLOCK_GRAB;
        return;
    }
    UpdateTankRotation();
    UpdateBackupTakeover();
    if (UpdateStackHide())
    {
        m_block = PB_BLOCK_HIDE;
        return;
    }

    // F3: a kiter with a boss runs its path (beats casts in progress, orders and stay).
    if (UpdateKite())
    {
        m_block = PB_BLOCK_KITE;
        return;
    }

    // 20a encounter layer: hunter pull from the pull spot (beats auto shot, pull wait, stay, role duty).
    if (UpdateSpotPull())
    {
        m_block = PB_BLOCK_SPOT_PULL;
        return;
    }

    // 20b threat cap (user 2026-11-14): a damage dealer too close to the off-tanks' boss threat holds
    // back like during a pull wait (survival, fire dodge, kite above still run). Before the casting
    // check so a running cast on the boss is stopped.
    if (UpdateBossCurse())
        return;
    if (UpdateThreatDrop())
        return;
    if (UpdateThreatCap())
    {
        UpdatePullWait();
        m_block = PB_BLOCK_THREAT_CAP;
        return;
    }

    if (me->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
    {
        // Stop auto shot if no target.
        if (!me->GetVictim())
            me->InterruptSpell(CURRENT_AUTOREPEAT_SPELL, true);
        else if (me->GetClass() == CLASS_HUNTER)
        {
            if (me->GetCombatDistance(me->GetVictim()) < 8.0f)
                me->InterruptSpell(CURRENT_AUTOREPEAT_SPELL, true);
            else
                UpdateInCombatAI_Hunter();
        }
        else
            m_block = PB_BLOCK_AUTOREPEAT;

        return;
    }

    if (Spell* pCurrentSpell = me->GetCurrentSpell(CURRENT_GENERIC_SPELL))
    {
        // Interrupt pre casted heals if target is not injured.
        if (pCurrentSpell->getState() == SPELL_STATE_PREPARING &&
            pCurrentSpell->m_spellInfo->IsHealSpell())
        {
            // 25: by GUID: the raw target pointer dangles once the target left the map (crash 2026-11-15).
            // 27: healers also cancel in the last 0.5 s when the heal would mostly overheal (no mana spent yet).
            if (IsHealCastWasted(pCurrentSpell))
            {
                me->InterruptSpell(CURRENT_GENERIC_SPELL, true);
                ++m_fight.cancels;
            }
        }
    }

    if (me->IsNonMeleeSpellCasted(false, false, true))
        return;

    // 20a encounter layer: a rogue with devices to disarm (beats ranged pull, pull wait, stay, role duty).
    if (UpdateDeviceJob())
    {
        m_block = PB_BLOCK_DEVICE;
        return;
    }
    // 20b: a rogue camping a device (after the sweep) stays there and disarms it again.
    if (UpdateCampJob())
    {
        m_block = PB_BLOCK_CAMP;
        return;
    }
    // .partybot stealth: the rogue gets stealthed (Vanish in combat) and attacks nothing (it still
    // follows the leader); ends with .partybot stealth off, an attack order or the walk to its spot.
    if (m_stealthOrder)
    {
        SpellEntry const* pStealth = m_spells.rogue.pStealth;
        if (pStealth && !me->HasAura(pStealth->Id))
        {
            if (!me->IsInCombat() && CanTryToCastSpell(me, pStealth) && DoCastSpell(me, pStealth) == SPELL_CAST_OK)
            {
                m_block = PB_BLOCK_STEALTH;
                return;
            }
            if (me->IsInCombat() && m_spells.rogue.pVanish && CanTryToCastSpell(me, m_spells.rogue.pVanish) &&
                DoCastSpell(me, m_spells.rogue.pVanish) == SPELL_CAST_OK)
            {
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: Vanish for the stealth order (in combat)", me->GetName());
                m_block = PB_BLOCK_STEALTH;
                return;
            }
        }
        if (me->GetVictim())
            me->AttackStop(true);
        m_block = PB_BLOCK_STEALTH;
        return;
    }

    if (!m_rangedPullGuid.IsEmpty() && UpdateRangedPull())
    {
        m_block = PB_BLOCK_RANGED_PULL;
        return;
    }

    UpdateArmedPullWait();
    if (IsPullWaiting())
    {
        // 25: waiting on a home spot: stand there.
        UpdateHomeSpot(true);
        if (m_homeSpot && m_holdPosition)
            ReturnToHoldSpot();

        // 23: a bot that ate/drank while it waited stands up the moment a fight starts.
        if ((IsEating(me) || IsDrinking(me)) && (me->IsInCombat() || SelectPartyAttackTarget()))
        {
            StopEatingDrinking(me);
            if (me->GetStandState() != UNIT_STAND_STATE_STAND)
                me->SetStandState(UNIT_STAND_STATE_STAND);
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Brain] %s: stops eating/drinking, the fight starts (pull wait)", me->GetName());
        }
        // Being hit does not end the wait (the tank grabs loose enemies; survival runs above).
        // 2026-11-17 (user Firemaw, plan line pull tank onspot): no timer; the wait ends once the boss attacks the MT on spot mt.
        bool mtSpotReached = false;
        if (m_pullWaitUntilMtSpot)
        {
            Creature* pPullBoss = FindWorldBossNear(me, 100.0f);
            mtSpotReached = pPullBoss && pPullBoss->IsInCombat() && IsBossOnMtSpot(pPullBoss);
        }
        if (mtSpotReached)
        {
            bool const fromHide = m_pullWaitOnHide;
            EndPullWait("boss on the MT on spot mt");
            // 2026-11-17 (user Chromaggus: "long initial DPS pause during the pull"; plan line dpsdelay <s>): damage dealers
            // walk to their spots and wait that long more.
            uint32 const delay = GetBossExtras(m_leaderGuid).dpsDelaySeconds;
            if (delay && (m_role == ROLE_MELEE_DPS || m_role == ROLE_RANGE_DPS))
            {
                StartPullWait(delay * IN_MILLISECONDS, true, ObjectGuid());
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: boss on the MT; DPS waits %u s more (plan dpsdelay)", me->GetName(), delay);
                GoToRoleSpot();
            }
            else if (fromHide)
                GoToRoleSpot(); // 2026-11-17 (user): melee/ranged walk from their hide spot to their spot and attack
        }
        else if (!m_pullWaitUntilMtSpot && m_pullWaitArmedGuid.IsEmpty() && WorldTimer::getMSTimeDiffToNow(m_pullWaitStart) >= m_pullWaitDuration)
        {
            bool const toRoleSpot = m_pullWaitToRoleSpot && !m_pullWaitWalked;
            EndPullWait("pull timer over");
            if (toRoleSpot)
                GoToRoleSpot();
        }
        else
        {
            // 20b (user 2026-11-14 01:37): walk to the role spot as soon as the boss is on a tank
            // (01:32 test: healers walked only at the timer end and reached heal range 15 s after
            // the pull). Attacks and heals still wait for the timer.
            if (m_pullWaitToRoleSpot && !m_pullWaitWalked && IsBossOnTankNear())
            {
                m_pullWaitWalked = true;
                GoToRoleSpot();
            }
            UpdatePullWait();
            m_block = PB_BLOCK_PULL_WAIT;
            return;
        }
    }

    if (me->GetTargetGuid() == me->GetObjectGuid())
        me->ClearTarget();

    bool const mayFollow = !m_holdPosition;
    // "toggle": stay stacked on the leader at all times, also in combat.
    bool const stackedFollow = mayFollow && m_followMode == PB_FOLLOW_STACKED;

    // 22 hostile pull: the main tank holds its spot until the boss fights, then grabs him (runs out,
    // builds threat, walks him back to the spot) unless he already comes for it.
    if (!m_hostilePullGuid.IsEmpty())
    {
        Unit* pBoss = me->GetMap()->GetUnit(m_hostilePullGuid);
        if (!pBoss || !pBoss->IsAlive())
        {
            m_hostilePullGuid.Clear();
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: hostile pull ends (boss gone)", me->GetName());
        }
        else if (IsValidHostileTarget(pBoss) && (pBoss->IsInCombat() || m_hostilePullWasFriendly))
        {
            m_hostilePullGuid.Clear();
            Unit const* pVictim = pBoss->GetVictim();
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: %s fights (on %s, %.1f yd away), main tank %s", me->GetName(),
                GetLogName(pBoss).c_str(), pVictim ? pVictim->GetName() : "nobody", me->GetDistance(pBoss, SizeFactor::None),
                pVictim == me ? "holds him" : m_roleSpotName.empty() ? "attacks (no spot)" : "grabs him");
            if (pVictim != me)
            {
                if (m_roleSpotName.empty())
                    OrderAttack(pBoss, false);
                else
                    StartSpotGrab(pBoss, m_roleSpotName, m_holdX, m_holdY, m_holdZ);
            }
        }
    }

    // 20b: the top live tank runs out for a boss on a non-tank (taunt reach is melee) and brings it back.
    if (UpdateSpotGrab())
    {
        m_block = PB_BLOCK_GRAB;
        return;
    }

    // 20b: an off-tank holding its role spot takes over the main tank spot once it has a boss's aggro.
    // 27 (user 2026-11-16 Firemaw: the boss must never face the raid): the tank that held spot mt takes this
    // off-tank's spot in exchange (no two tanks on spot mt, so Wing Buffet hits only the holder).
    // 2026-11-17 (plan line tanks onspot): never; tanks keep their spots (spot mt taunts him back instead).
    bool spotPullOnSpot = false, spotTanksOnSpot = false;
    uint32 spotSwapEvery = 0;
    GetBossSpotRules(m_leaderGuid, spotPullOnSpot, spotTanksOnSpot, spotSwapEvery);
    if (m_role == ROLE_TANK && m_holdPosition && !m_roleSpotName.empty() && m_roleSpotName != "mt" && !spotTanksOnSpot)
        for (auto const pAttacker : me->GetAttackers())
            if (pAttacker->GetVictim() == me && IsBossTarget(pAttacker))
            {
                std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
                auto const mt = std::find_if(spots.begin(), spots.end(), [](PartyBotSpot const& s) { return s.name == "mt"; });
                if (mt != spots.end())
                {
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: has the aggro of %s, moves from spot %s to spot mt (%.1f yd)",
                        me->GetName(), GetLogName(pAttacker).c_str(), m_roleSpotName.c_str(),
                        me->GetDistance(mt->x, mt->y, mt->z, SizeFactor::None));
                    if (Group* pGroup = me->GetGroup())
                        for (GroupReference* gitr = pGroup->GetFirstMember(); gitr != nullptr; gitr = gitr->next())
                            if (Player* pOther = gitr->getSource())
                                if (PartyBotAI* pOtherAI = dynamic_cast<PartyBotAI*>(pOther->AI()))
                                    if (pOther != me && pOtherAI->m_role == ROLE_TANK && pOtherAI->m_roleSpotName == "mt")
                                    {
                                        pOtherAI->m_holdX = m_holdX; pOtherAI->m_holdY = m_holdY; pOtherAI->m_holdZ = m_holdZ;
                                        pOtherAI->m_roleSpotName = m_roleSpotName;
                                        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: lost spot mt to %s, takes spot %s",
                                            pOther->GetName(), me->GetName(), m_roleSpotName.c_str());
                                    }
                    m_holdX = mt->x; m_holdY = mt->y; m_holdZ = mt->z;
                    m_roleSpotName = "mt";
                }
                break;
            }

    UpdateHomeSpot(false);

    // Holding position: getting back to the spot comes before role duty. 26: a fighting tank keeps its instant
    // attacks and taunts while it walks its enemies back (they follow it in melee reach).
    if (m_holdPosition && ReturnToHoldSpot() && !(m_role == ROLE_TANK && me->IsInCombat()))
    {
        m_block = PB_BLOCK_SPOT_WALK;
        return;
    }
    FaceBossOnSpot();
    UpdateMeleeLeash();
    if (UpdateOffTankDelay())
    {
        m_block = PB_BLOCK_OT_WAIT;
        return;
    }
    if (UpdateOffTankThreatHold())
    {
        m_block = PB_BLOCK_OT_HOLD;
        return;
    }
    // 26: adds turned away from the raid (tank) and melee out of their front (cleave); fighting goes on.
    UpdateCleavePosition();

    // The group is fighting (a member within 50 yd is attacked) but this bot is not hit yet:
    // it joins the fight or heals instead of sitting down or buffing; a sitting bot stands up.
    bool const groupFighting = !me->IsInCombat() && !IsInDuel() && SelectPartyAttackTarget();
    m_groupFighting = groupFighting;

    if (m_role == ROLE_HEALER)
        LogUnhealableAllies();

    if (!me->IsInCombat())
    {
        if (groupFighting && (IsEating(me) || IsDrinking(me)))
        {
            StopEatingDrinking(me);
            if (me->GetStandState() != UNIT_STAND_STATE_STAND)
                me->SetStandState(UNIT_STAND_STATE_STAND);
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Brain] %s: stops eating/drinking, the group is fighting",
                me->GetName());
        }

        // User 2026-11-14: not in a fight and not moving = eat/drink at once. On stay / a spot:
        // freely; following: once near the leader (stacked: on the leader) while the leader stands.
        bool const mayEatDrink = !groupFighting && !me->IsMoving() && (!mayFollow ||
            (!pLeader->IsMoving() &&
              me->IsWithinDist(pLeader, stackedFollow ? PB_STACK_DIST : PB_MAX_FOLLOW_DIST + 2.0f, true, SizeFactor::None)));
        if (mayEatDrink && DrinkAndEat())
        {
            if (!me->IsWithinDistInMap(pLeader, 100.0f))
            {
                me->SetHealth(me->GetMaxHealth());
                if (me->GetPowerType() == POWER_MANA)
                    me->SetPower(POWER_MANA, me->GetMaxPower(POWER_MANA));
            }
            else if (me->IsMounted())
                me->RemoveSpellsCausingAura(SPELL_AURA_MOUNTED);
            m_block = PB_BLOCK_EAT_DRINK;
            return;
        }

        if (!groupFighting)
            KeepManaGem();

        // Teleport to leader if too far away.
        if (mayFollow && !me->IsWithinDistInMap(pLeader, 100.0f) && !IsInDuel())
        {
            if (!me->IsStopped())
                me->StopMoving();
            me->GetMotionMaster()->Clear(false, true);
            me->GetMotionMaster()->MoveIdle();
            char name[128] = {};
            snprintf(name, sizeof(name), "%s", pLeader->GetName());
            ChatHandler(me).HandleGonameCommand(name);
            return;
        }
    }

    if (me->GetStandState() != UNIT_STAND_STATE_STAND)
        me->SetStandState(UNIT_STAND_STATE_STAND);

    if (me->GetSheath() == SHEATH_STATE_UNARMED && !me->IsMounted())
        me->SetSheath(SHEATH_STATE_MELEE);

    // Not while the group fights: damage dealers and tanks go straight to target selection
    // (healers keep this, their out-of-combat code heals the members that are being hit).
    if (!me->IsInCombat() && !me->IsMounted() && (!groupFighting || GetRole() == ROLE_HEALER))
    {
        // Buffs and other instant spells always go out. While the leader moves (not on stay)
        // cast-time spells are refused (CanTryToCastSpell) and the bot keeps following instead
        // of waiting for its buff global cooldown.
        UpdateOutOfCombatAI();

        if (mayFollow && pLeader->IsMoving())
            m_isBuffing = false;
        else if (m_isBuffing || me->IsNonMeleeSpellCasted())
        {
            m_block = PB_BLOCK_BUFFING;
            return;
        }
    }

    // An attack/pull order ends when its target is gone (dead, despawned).
    if (!m_orderedTargetGuid.IsEmpty())
    {
        Unit* pOrdered = me->GetMap()->GetUnit(m_orderedTargetGuid);
        if (!pOrdered || !pOrdered->IsAlive())
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Attack] %s: ordered target gone, back to normal targets", me->GetName());
            ClearOrderedTarget();
        }
    }

    Unit* pVictim = me->GetVictim();

    if (GetRole() != ROLE_HEALER)
    {
        if (pVictim && IsValidHostileTarget(pVictim))
        {
            char const* reason = "";
            if (IsForbiddenTarget(pVictim))
            {
                // Never hit a CC mark or a kited boss unless ordered to, never Razorgore while eggs stand.
                Player const* pKiter = GetKiterOf(pVictim);
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Mark] %s: leaves %s (%s%s)", me->GetName(), GetLogName(pVictim).c_str(),
                    IsUntouchableRazorgore(pVictim) ? "Razorgore while eggs stand" : IsMutatedPlayer(pVictim) ? "mutated player, never attacked" :
                    pKiter ? "kited by " : "CC mark",
                    pKiter && !IsUntouchableRazorgore(pVictim) ? pKiter->GetName() : "");
                me->AttackStop(true);
                pVictim = nullptr;
            }
            else if (IsOutsideTankArea(pVictim))
            {
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: leaves %s (more than %.0f yd from its spot %s)", me->GetName(),
                    GetLogName(pVictim).c_str(), PB_TANK_LEASH, m_roleSpotName.c_str());
                me->AttackStop(true);
                pVictim = nullptr;
            }
            else if (m_role != ROLE_TANK)
            {
                // Damage dealers switch at once to the ordered target, the skull or a focus mark
                // (tanks decide in UpdateTankDuty).
                Unit* pPreferred = GetPreferredTarget(reason);
                if (pPreferred && pPreferred != pVictim)
                {
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Target] %s: %s -> %s (%s)", me->GetName(),
                        GetLogName(pVictim).c_str(), GetLogName(pPreferred).c_str(), reason);
                    me->AttackStop(true);
                    AttackStart(pPreferred);
                    return;
                }
            }
        }

        if (!pVictim || !IsValidHostileTarget(pVictim))
        {
            if (pVictim)
                me->AttackStop();

            char const* reason = "";
            if (Unit* pNewVictim = SelectAttackTarget(pLeader, reason))
            {
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Target] %s: picks %s (%s)", me->GetName(),
                    GetLogName(pNewVictim).c_str(), reason);
                AttackStart(pNewVictim);
                return;
            }
        }
    }

    if (mayFollow && !me->IsInCombat())
    {
        // Mount if leader is mounted and we don't have a target.
        if (pLeader->IsMounted() && !me->GetVictim())
        {
            if (!me->IsMounted())
            {
                // Leave shapeshift before mounting.
                if (me->IsInDisallowedMountForm() &&
                    me->GetDisplayId() != me->GetNativeDisplayId() &&
                    me->HasAuraType(SPELL_AURA_MOD_SHAPESHIFT))
                    me->RemoveSpellsCausingAura(SPELL_AURA_MOD_SHAPESHIFT);

                auto auraList = pLeader->GetAurasByType(SPELL_AURA_MOUNTED);
                if (!auraList.empty())
                {
                    bool oldStateCastTime = me->HasCheatOption(PLAYER_CHEAT_NO_CAST_TIME);
                    bool oldStatePower = me->HasCheatOption(PLAYER_CHEAT_NO_POWER);
                    me->SetCheatOption(PLAYER_CHEAT_NO_CAST_TIME, true);
                    me->SetCheatOption(PLAYER_CHEAT_NO_POWER, true);
                    me->CastSpell(me, (*auraList.begin())->GetId(), true);
                    me->SetCheatOption(PLAYER_CHEAT_NO_CAST_TIME, oldStateCastTime);
                    me->SetCheatOption(PLAYER_CHEAT_NO_POWER, oldStatePower);
                }
            }
        }
        else if (me->IsMounted())
            me->RemoveSpellsCausingAura(SPELL_AURA_MOUNTED);
    }

    if (!pVictim && mayFollow)
        UpdateFollowMode(pLeader);

    if (!me->IsMoving())
    {
        if (!pVictim || stackedFollow)
        {
            if (mayFollow && me->GetMotionMaster()->GetCurrentMovementGeneratorType() != FOLLOW_MOTION_TYPE)
                StartFollowing(pLeader);
        }

        // Stacked bots keep the follow: AttackStart only starts auto-attack, chasing is blocked.
        if (pVictim)
        {
            if (!me->HasUnitState(UNIT_STATE_MELEE_ATTACKING) &&
               (GetRole() == ROLE_MELEE_DPS || m_role == ROLE_TANK) &&
                IsValidHostileTarget(pVictim) &&
                AttackStart(pVictim))
                return;

            switch (me->GetMotionMaster()->GetCurrentMovementGeneratorType())
            {
                case IDLE_MOTION_TYPE:
                case FOLLOW_MOTION_TYPE:
                    BeginChasing(pVictim);
                    break;
            }
        }
    }

    // In combat, or the group fights and this bot has a target (not hit yet): full rotation.
    if (me->IsInCombat() || (groupFighting && me->GetVictim()))
        UpdateInCombatAI();
}


void PartyBotAI::OrderStay()
{
    SetFollowMode(PB_FOLLOW_LOOSE);
    SetHoldPosition(true);
}

void PartyBotAI::OrderAttack(Unit* pTarget, bool overrideCC, bool ranged)
{
    m_stealthOrder = false;
    EndPullWait("attack order");
    EndForcedAoE(overrideCC ? "attack order" : "pull order");
    m_orderedTargetGuid = pTarget->GetObjectGuid();
    m_orderOverridesCC = overrideCC;
    // B9: an attack order also hits a crowd-controlled enemy (and breaks the CC); a pull never does.
    m_breakCCTargetGuid = overrideCC ? pTarget->GetObjectGuid() : ObjectGuid();
    if (overrideCC && pTarget->HasBreakableByDamageCrowdControlAura())
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Attack] %s: attacks crowd-controlled %s (attack order breaks the CC)",
            me->GetName(), GetLogName(pTarget).c_str());
    if (IsForbiddenTarget(pTarget))
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: will not pull %s (CC mark; use attack to override)",
            me->GetName(), GetLogName(pTarget).c_str());
        ClearOrderedTarget();
        return;
    }

    // F6: stepping out of fire: finish it; the order target is set, the attack follows.
    if (m_fireDodging && me->GetMotionMaster()->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Move] %s: finishes stepping out of fire before attacking %s",
            me->GetName(), GetLogName(pTarget).c_str());
        if (m_holdPosition)
            SetHoldPosition(false);
        me->Attack(pTarget, true);
        return;
    }

    // B9 (19g): a tank holding a boss keeps it; the order is left to the other bots (the tank takes
    // the target once the boss is gone or no longer on it).
    if (m_role == ROLE_TANK)
        if (Unit* pBoss = me->GetVictim())
            if (pBoss != pTarget && pBoss->GetVictim() == me && IsBossTarget(pBoss) && IsValidHostileTarget(pBoss))
            {
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: keeps boss %s, order on %s left to the others",
                    me->GetName(), GetLogName(pBoss).c_str(), GetLogName(pTarget).c_str());
                return;
            }

    BreakCurrentActions();
    if (m_holdPosition && m_homeSpot)
    {
        // 25: a home spot stays: the bot comes back to it once nothing is left to fight.
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Attack] %s: leaves home spot %s to attack %s", me->GetName(),
            m_roleSpotName.c_str(), GetLogName(pTarget).c_str());
        m_holdPosition = false;
        m_returningToHoldSpot = false;
    }
    else if (m_holdPosition)
    {
        // After the fight the bot follows the leader again (it does not return to the spot).
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Attack] %s: leaves stay to attack %s", me->GetName(), GetLogName(pTarget).c_str());
        SetHoldPosition(false);
    }

    m_rangedPullGuid.Clear();
    if (ranged)
    {
        if (GetRangedWeaponSpell())
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: ranged pull on %s", me->GetName(), GetLogName(pTarget).c_str());
            m_rangedPullGuid = pTarget->GetObjectGuid();
            m_rangedPullStart = WorldTimer::getMSTime();
            m_rangedPullShotTime = 0;
            if (me->GetVictim())
                me->AttackStop(true);
            me->StopMoving();
            me->GetMotionMaster()->Clear(false, true);
            me->GetMotionMaster()->MoveIdle();
            return;
        }
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: no ranged weapon, pulls %s in melee", me->GetName(),
            GetLogName(pTarget).c_str());
    }

    if (me->GetVictim() && me->GetVictim() != pTarget)
        me->AttackStop(true);
    AttackStart(pTarget);
}

void PartyBotAI::ClearOrderedTarget()
{
    m_orderedTargetGuid.Clear();
    m_orderOverridesCC = false;
    m_breakCCTargetGuid.Clear();
    m_rangedPullGuid.Clear();
}

// Ranged pull (tank): walk into shooting range, shoot the target, then wait on the spot until it
// reaches melee (or PB_RANGED_PULL_WAIT after the shot), then tank as usual. Returns true while busy.
bool PartyBotAI::UpdateRangedPull()
{
    Unit* pTarget = me->GetMap()->GetUnit(m_rangedPullGuid);
    if (!pTarget || !pTarget->IsAlive() || !IsValidHostileTarget(pTarget))
    {
        EndRangedPull("target gone");
        return false;
    }

    if (m_rangedPullShotTime)
    {
        if (me->CanReachWithMeleeAutoAttack(pTarget))
            EndRangedPull("target arrived");
        else if (WorldTimer::getMSTimeDiffToNow(m_rangedPullShotTime) > PB_RANGED_PULL_WAIT)
            EndRangedPull("target did not come");
        else
            return true;
        return false;
    }

    SpellEntry const* pShot = GetRangedWeaponSpell();
    SpellRangeEntry const* pRange = pShot ? sSpellRangeStore.LookupEntry(pShot->rangeIndex) : nullptr;
    if (!pRange)
    {
        EndRangedPull("no ranged weapon");
        return false;
    }
    if (WorldTimer::getMSTimeDiffToNow(m_rangedPullStart) > PB_RANGED_PULL_TIMEOUT)
    {
        EndRangedPull("could not shoot in time");
        return false;
    }
    if (me->GetCombatDistance(pTarget) < pRange->minRange)
    {
        EndRangedPull("too close to shoot");
        return false;
    }

    if (WalkIntoRange(pTarget, Spells::GetSpellMaxRange(pRange), "Pull", pShot->SpellName[0].c_str()))
        return true;

    if (ShootRangedWeapon(pTarget))
    {
        m_rangedPullShotTime = WorldTimer::getMSTime();
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: shot %s, waiting for it", me->GetName(), GetLogName(pTarget).c_str());
    }
    return true;
}

// Ends the ranged pull; the tank then attacks the pulled target (still its ordered target).
void PartyBotAI::EndRangedPull(char const* why)
{
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: ranged pull over (%s)", me->GetName(), why);
    Unit* pTarget = me->GetMap()->GetUnit(m_rangedPullGuid);
    m_rangedPullGuid.Clear();
    if (pTarget && pTarget->IsAlive() && IsValidHostileTarget(pTarget))
        AttackStart(pTarget);
}

void PartyBotAI::StartPullWait(uint32 duration, bool toRoleSpot, ObjectGuid armedBossGuid)
{
    m_pullWaitStart = WorldTimer::getMSTime();
    m_pullWaitDuration = duration;
    m_pullWaitToRoleSpot = toRoleSpot;
    m_pullWaitArmedGuid = armedBossGuid;
    m_pullWaitWalked = false;
    m_pullWaitUntilMtSpot = false; // pull onspot: set by the caller
    m_pullWaitOnHide = false;
    m_approachGuid.Clear();
    EndForcedAoE("pull order");
    BreakCurrentActions();
    me->StopMoving();
    me->GetMotionMaster()->Clear(false, true);
    me->GetMotionMaster()->MoveIdle();
}

// 2026-11-17 (user Firemaw, plan line pull tank onspot): every bot waits on its own spot, no timer, until the boss attacks the MT on
// spot mt. User 12:3x: melee wait on spot hidemelee (out of his sight) instead and walk to their melee spot at the start.
// User 13:4x: ranged the same on spot hideranged. 2026-11-18 (user Chromaggus: "during the pull every bot waits at its hide
// spot except the MT and the lever puller, all healers too"): on lever plans healers (melee healers too) wait on their own
// hide spot (Hide healer / Hide melee heal, as for a breath) and walk to their spot once he is on the MT on spot mt.
void PartyBotAI::StartOnSpotPullWait()
{
    StartPullWait(PB_ONSPOT_PULL_WAIT_MS, false, ObjectGuid());
    bool const healerHides = m_role == ROLE_HEALER && GetBossExtras(m_leaderGuid).leverEntry;
    if (m_role == ROLE_MELEE_DPS || m_role == ROLE_RANGE_DPS || healerHides)
    {
        std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
        char const* hideName = m_role == ROLE_MELEE_DPS ? "hidemelee" : "hideranged";
        PartyBotSpot const* pHideSpot = nullptr;
        if (healerHides)
        {
            pHideSpot = FindOwnHideSpot(spots);
            hideName = pHideSpot ? pHideSpot->name.c_str() : "hidehealer";
        }
        else
        {
            auto const found = std::find_if(spots.begin(), spots.end(), [hideName](PartyBotSpot const& s) { return s.name == hideName; });
            pHideSpot = found != spots.end() ? &*found : nullptr;
        }
        if (pHideSpot)
        {
            PartyBotSpot const* pHide = pHideSpot;
            OrderHoldSpot(me->GetMapId(), pHide->x, pHide->y, pHide->z); // a move order keeps the wait
            m_pullWaitOnHide = true;
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: waits on spot %s until the boss is on the MT on spot mt (%.1f yd)",
                me->GetName(), hideName, me->GetDistance(pHide->x, pHide->y, pHide->z, SizeFactor::None));
        }
        else
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: no spot %s saved: waits on its own spot", me->GetName(), hideName);
            GoToRoleSpot();
        }
    }
    else
        GoToRoleSpot(); // a move order keeps the wait
    m_pullWaitWalked = true;
    m_pullWaitUntilMtSpot = true;
}

void PartyBotAI::EndPullWait(char const* why)
{
    m_healerPullCCDuration = 0;                  // any new order also ends a healer's pull CC
    if (!IsPullWaiting())
        return;

    m_pullWaitDuration = 0;
    m_pullWaitToRoleSpot = false;
    m_pullWaitArmedGuid.Clear();
    m_pullWaitUntilMtSpot = false;
    m_pullWaitOnHide = false;
    m_dpsPause = false;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: stops waiting (%s)", me->GetName(), why);
}

// 22: an armed wait (user main tank, event boss) starts its timer once the boss fights.
void PartyBotAI::UpdateArmedPullWait()
{
    if (!IsPullWaiting() || m_pullWaitArmedGuid.IsEmpty())
        return;
    Unit* pBoss = me->GetMap()->GetUnit(m_pullWaitArmedGuid);
    if (!pBoss || !pBoss->IsAlive())
        EndPullWait("boss gone before the pull");
    else if (pBoss->IsInCombat())
    {
        m_pullWaitArmedGuid.Clear();
        m_pullWaitStart = WorldTimer::getMSTime();
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: %s fights (on %s), pull timer %.0f s starts", me->GetName(),
            GetLogName(pBoss).c_str(), pBoss->GetVictim() ? pBoss->GetVictim()->GetName() : "nobody", m_pullWaitDuration / 1000.0f);
    }
}

// While the pull timer runs: crowd-control this bot's CC marks (walking there first), otherwise
// stand still. Healers wait too on a tank pull and do not heal: a boss in zone combat takes heal
// threat, and the main tank has almost none yet (20b test 00:34: boss left the tank for a healer).
void PartyBotAI::UpdatePullWait()
{
    if (CrowdControlMarkedTargets())
        return;

    // Stay / move here during the wait: walk to the spot (B11).
    if (m_holdPosition && ReturnToHoldSpot())
        return;

    if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() != IDLE_MOTION_TYPE)
    {
        me->StopMoving();
        me->GetMotionMaster()->Clear(false, true);
        me->GetMotionMaster()->MoveIdle();
    }
    FaceBossOnSpot();

    // 23 (user 2026-11-14): waiting on its place before the fight (boss speech): eat/drink there
    // (22:49 test: mages waited the whole speech at 3-10% mana). UpdateAI stands it up once a
    // fight starts.
    if (!me->IsInCombat() && !SelectPartyAttackTarget())
        DrinkAndEat();
}

void PartyBotAI::StartHealerPullCC(uint32 duration)
{
    m_healerPullCCStart = WorldTimer::getMSTime();
    m_healerPullCCDuration = duration;
}

// Pull timer running: DPS pull wait or a healer's pull CC (CC marks are CC'd once the pull lands).
bool PartyBotAI::IsPullCCWindow() const
{
    return IsPullWaiting() || (m_healerPullCCDuration &&
        WorldTimer::getMSTimeDiffToNow(m_healerPullCCStart) < m_healerPullCCDuration);
}

// A healer crowd-controls its marks after a pull order (for the pull timer) or while the group
// fights; out of a fight it never starts one with crowd control.
bool PartyBotAI::IsHealerCCActive() const
{
    if (m_role != ROLE_HEALER)
        return false;
    return m_groupFighting || me->IsInCombat() || IsPullCCWindow();
}

// Healers: an ally below PB_URGENT_HEAL_PCT is healed before a pending CC mark (logged once).
bool PartyBotAI::HealsBeforeCC()
{
    if (m_role != ROLE_HEALER)
        return false;

    Unit* pInjured = SelectHealTarget(PB_URGENT_HEAL_PCT, PB_URGENT_HEAL_PCT);
    if (!pInjured)
    {
        m_healFirstLogged = false;
        return false;
    }
    if (!m_healFirstLogged && HasPendingCCMark())
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[CC] %s: heals first, %s at %.0f%% (CC mark waits)", me->GetName(),
            GetLogName(pInjured).c_str(), pInjured->GetHealthPercent());
        m_healFirstLogged = true;
    }
    return true;
}

// Once the last CC cast is no longer being cast: did its aura land on the target, was the cast
// cancelled early (moved, interrupted, stunned...) or did it finish without landing (resisted,
// missed, immune; bots get no hit result)?
// Every cast of the bot's CC spell is tracked, from a CC mark or from the stock class rotation
// (e.g. druid Hibernate on its own attacker). A new one first judges the previous one.
void PartyBotAI::OnCastStarted(Unit* pTarget, SpellEntry const* pSpellEntry)
{
    CountFightCast(pSpellEntry->Id);
    bool const isCC = pSpellEntry == GetCrowdControlSpell() ||
        (me->GetClass() == CLASS_WARLOCK && pSpellEntry == m_spells.warlock.pFear);
    if (!isCC || pTarget == me)
        return;

    if (m_ccCastSpellId)
        UpdateCCCastOutcome(true);

    m_ccCastSpellId = pSpellEntry->Id;
    m_ccCastSource = m_ccCastForMark ? "mark" : "stock auto-CC";
    m_ccCastTargetGuid = pTarget->GetObjectGuid();
    m_ccCastStart = WorldTimer::getMSTime();
    m_ccCastTime = pSpellEntry->GetCastTime(me);
    m_ccCastX = me->GetPositionX();
    m_ccCastY = me->GetPositionY();
}

// 26 fight report (PlayerBots.log [Fight]): one block per raid fight. A fight starts when a member of the
// leader's group (on the checking bot's map) fights and ends PB_FIGHT_QUIET_MS after the last live member
// left combat (kill, wipe, reset). One line per bot: damage, healing, mana, where its time went (cast,
// global cooldown, auto-attack, moving, idle, held back by an early return of UpdateAI, dead, no control),
// casts per spell, cancelled casts, target switches, out-of-mana time, deaths.
struct PartyBotFightLine
{
    uint8 order;      // tanks, healers, melee, ranged
    std::string name;
    std::string text;
};

struct PartyBotFightRecord
{
    uint32 id = 0;
    bool active = false;
    uint32 startMs = 0;
    time_t startTime = 0;
    uint32 quietSince = 0;                       // no live member in combat since (ms), 0 = fighting
    uint32 lastEvalMs = 0;
    ObjectGuid bossGuid;                         // first world boss seen fighting
    std::string bossName;
    std::vector<PartyBotFightLine> removedLines; // bots removed during the fight
    std::map<std::string, uint64> removedTaken;
    uint64 removedDamage = 0;
    uint64 removedHeal = 0;
    uint64 removedOverheal = 0;
    // 2026-11-17 fight recording (boss fights; PB_REC_*)
    FILE* recFile = nullptr;
    bool recTried = false;                       // the file is opened once per fight
    uint32 recPollMs = 0, recSampleMs = 0;
    ObjectGuid recVictim;                        // whom the boss hits
    Spell const* recCast = nullptr;              // boss cast in progress: identity only, never read
    uint32 recCastId = 0, recLastCastId = 0;
    std::set<ObjectGuid> recRoster, recDead;
    // 2026-11-17 (user Chromaggus: a mutation = dispel failure in the report): the plan's afflictions per member (aura -> since t)
    std::map<ObjectGuid, std::map<uint32, uint32>> recAfflict;
    std::set<ObjectGuid> recMutated;
};

static std::mutex s_fightMutex;
static std::map<ObjectGuid, PartyBotFightRecord> s_fights; // leader -> current / last fight
static uint32 s_lastFightId = 0;

static_assert(PB_BLOCK_COUNT == 22, "fight report: block names below");
static char const* GetFightBlockName(uint8 block)
{
    static char const* const names[PB_BLOCK_COUNT] = { "", "orb job", "leader away", "potion/bandage", "consumables",
        "fire dodge", "kiting", "spot pull", "threat hold", "wand/gun running", "device job", "device camp",
        "stealth order", "ranged pull", "pull wait", "boss grab", "walk to spot", "off-tank wait", "off-tank threat hold",
        "eat/drink", "buffing", "hiding from stacks" };
    return block < PB_BLOCK_COUNT ? names[block] : "?";
}

static std::string FormatFightAmount(uint64 amount)
{
    char buffer[32];
    if (amount >= 1000000)
        snprintf(buffer, sizeof(buffer), "%.2fm", amount / 1000000.0);
    else if (amount >= 1000)
        snprintf(buffer, sizeof(buffer), "%.1fk", amount / 1000.0);
    else
        snprintf(buffer, sizeof(buffer), "%u", uint32(amount));
    return buffer;
}

// m:ss
static std::string FormatFightTime(uint32 ms)
{
    char buffer[16];
    snprintf(buffer, sizeof(buffer), "%u:%02u", ms / 60000, (ms / 1000) % 60);
    return buffer;
}

static std::string FormatClock(time_t time)
{
    std::tm parts = {};
#ifdef _WIN32
    localtime_s(&parts, &time);
#else
    localtime_r(&time, &parts);
#endif
    char buffer[16];
    strftime(buffer, sizeof(buffer), "%H:%M:%S", &parts);
    return buffer;
}

static uint8 FightRoleOrder(CombatBotRoles role)
{
    return role == ROLE_TANK ? 0 : role == ROLE_HEALER ? 1 : role == ROLE_MELEE_DPS ? 2 : 3;
}

static uint32 FightSeconds(uint32 ms)
{
    return (ms + 500) / 1000;
}

// 2026-11-17 fight recording (user-approved plan "timeline + map"): every raid fight with a world boss also writes
// <LogsDir>/fights/<start>_<boss>_<fight id>.txt, read by tools/fightview.py (timeline, flags, uptime, map). Same start
// and end as the [Fight] report. Times are ms since the fight start. Lines:
//   fight <id> start <date> <time> map <map> instance <id> boss <entry> <name> plan <plan|->
//   R <name> <label> <class> <role>            roster (label: mt, ot1, healer2, melee5, ranged3, leader, -)
//   T <ms> <reason>                            a snapshot follows: every second ("tick"; then also H <name>:<threat> ..,
//                                              his whole threat list) and at the start and end
//   B <x> <y> <z> <facing> <hp%> <victim|->    of every boss cast with a cast time ("cast_start <spell>"; the
//   S <name> <x> <y> <z> <facing> <hp%> <alive> <stacks> <hide> <state> <block>   end = the moment it lands).
//                                              stacks: the plan's hide aura; hide 0 = not hiding, 1 = hiding unseen,
//                                              2 = hiding, SEEN; state/block: numbers into the "states"/"blocks" lines
//                                              (what the bot did, fight report buckets; -1 = not a bot)
//   E <ms> cast_start <id> on <target> | cast <ms> | cone <deg> | radius <yd> | <spell name>
//   E <ms> cast_end <id> <spell name>          E <ms> hit <id> <bot> (the cast-time spell landed on it)
//   E <ms> victim <new> | from <old> | threat <name> <threat>, ..   E <ms> dmg <bot> <amount> <health after> <spell|melee>
//   E <ms> death <name> | <last hits>          end <duration ms> <why>
#define PB_REC_KEEP 50          // newest recordings kept
#define PB_REC_POLL_MS 50       // boss cast, boss target and deaths checked this often
#define PB_REC_SAMPLE_MS 1000   // position snapshot

static std::string RecordDir()
{
    std::string dir = sConfig.GetStringDefault("LogsDir", "");
    if (!dir.empty() && dir.back() != '/' && dir.back() != '\\')
        dir += '/';
    return dir + "fights";
}

// Creates the folder and keeps the newest PB_REC_KEEP - 1 recordings (names start with the date: name order = age).
static void RecordPrune(std::string const& dir)
{
    std::vector<std::string> names;
#ifdef _WIN32
    _mkdir(dir.c_str());
    _finddata_t data;
    intptr_t const handle = _findfirst((dir + "/*.txt").c_str(), &data);
    if (handle != -1)
    {
        do
            names.push_back(data.name);
        while (_findnext(handle, &data) == 0);
        _findclose(handle);
    }
#else
    mkdir(dir.c_str(), 0755);
    if (DIR* pDir = opendir(dir.c_str()))
    {
        while (dirent* pEntry = readdir(pDir))
        {
            std::string const name = pEntry->d_name;
            if (name.size() > 4 && name.compare(name.size() - 4, 4, ".txt") == 0)
                names.push_back(name);
        }
        closedir(pDir);
    }
#endif
    std::sort(names.begin(), names.end());
    for (size_t i = 0; i + PB_REC_KEEP - 1 < names.size(); ++i)
        remove((dir + "/" + names[i]).c_str());
}

static char const* RecordClassName(uint8 playerClass)
{
    static char const* const names[] = { "", "warrior", "paladin", "hunter", "rogue", "priest", "", "shaman", "mage", "warlock", "", "druid" };
    return playerClass < sizeof(names) / sizeof(names[0]) && *names[playerClass] ? names[playerClass] : "?";
}

void PartyBotAI::RecordFight(PartyBotFightRecord& rec, uint32 now)
{
    if (rec.bossGuid.IsEmpty())
        return;
    Creature* pBoss = me->GetMap()->GetCreature(rec.bossGuid);
    PartyBotBossProfile profile;
    bool const plan = GetActiveBossProfile(m_leaderGuid, profile);
    if (!rec.recTried)
    {
        rec.recTried = true;
        std::string const dir = RecordDir();
        RecordPrune(dir);
        std::tm parts = {};
#ifdef _WIN32
        localtime_s(&parts, &rec.startTime);
#else
        localtime_r(&rec.startTime, &parts);
#endif
        char stamp[32], date[32];
        strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", &parts);
        strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &parts);
        std::string boss = rec.bossName;
        for (char& c : boss)
            if (!isalnum(static_cast<unsigned char>(c)))
                c = '_';
        std::string const path = dir + "/" + stamp + "_" + boss + "_" + std::to_string(rec.id) + ".txt";
        rec.recFile = fopen(path.c_str(), "w");
        if (!rec.recFile)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Fight] #%u cannot write the recording %s", rec.id, path.c_str());
            return;
        }
        fprintf(rec.recFile, "fight %u start %s map %u instance %u boss %u %s plan %s\n", rec.id, date, me->GetMapId(),
            me->GetInstanceId(), pBoss ? pBoss->GetEntry() : 0, boss.c_str(), plan ? profile.name.c_str() : "-");
        // The S lines' state and block numbers (fight report names).
        static char const* const stateNames[PB_FS_COUNT] = { "cast", "held", "gcd", "swing", "move", "idle", "dead", "no control" };
        fprintf(rec.recFile, "states");
        for (char const* name : stateNames)
            fprintf(rec.recFile, "|%s", name);
        fprintf(rec.recFile, "\nblocks");
        for (uint8 i = 0; i < PB_BLOCK_COUNT; ++i)
            fprintf(rec.recFile, "|%s", GetFightBlockName(i));
        fprintf(rec.recFile, "\n");
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Fight] #%u recording to %s", rec.id, path.c_str());
    }
    if (!rec.recFile || (rec.recPollMs && WorldTimer::getMSTimeDiff(rec.recPollMs, now) < PB_REC_POLL_MS))
        return;
    rec.recPollMs = now;
    uint32 const t = WorldTimer::getMSTimeDiff(rec.startMs, now);
    FILE* const pFile = rec.recFile;

    // Roster (once per member) and deaths (with the bot's last hits).
    std::vector<Player*> members;
    if (Group* pGroup = me->GetGroup())
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (pMember->IsInMap(me))
                    members.push_back(pMember);
    for (Player* pMember : members)
    {
        ObjectGuid const guid = pMember->GetObjectGuid();
        PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI());
        if (rec.recRoster.insert(guid).second)
        {
            std::string label = guid == m_leaderGuid ? "leader" : pAI ? pAI->GetNumberName() : "";
            fprintf(pFile, "R %s %s %s %s\n", pMember->GetName(), label.empty() ? "-" : label.c_str(), RecordClassName(pMember->GetClass()),
                !pAI ? "player" : pAI->m_role == ROLE_TANK ? "tank" : pAI->m_role == ROLE_HEALER ? "healer" :
                pAI->m_role == ROLE_MELEE_DPS ? "melee" : pAI->m_role == ROLE_RANGE_DPS ? "ranged" : "-");
        }
        if (!pMember->IsAlive())
        {
            if (rec.recDead.insert(guid).second)
            {
                std::string hits;
                if (pAI)
                    for (std::string const& hit : pAI->m_diagLastHits)
                        hits += (hits.empty() ? "" : " | ") + hit;
                fprintf(pFile, "E %u death %s | %s\n", t, pMember->GetName(), hits.empty() ? "no hits recorded" : hits.c_str());
            }
        }
        else
            rec.recDead.erase(guid);
    }
    if (plan)
        RecordAfflictions(rec, members, t, profile.extras);
    if (!pBoss)
        return;

    // Whom the boss hits (with the top of his threat list: why he changed).
    Unit const* pVictim = pBoss->GetVictim();
    ObjectGuid const victim = pVictim ? pVictim->GetObjectGuid() : ObjectGuid();
    if (victim != rec.recVictim)
    {
        std::vector<std::pair<float, std::string>> threat;
        for (auto const* pRef : pBoss->GetThreatManager().getThreatList())
            if (Unit const* pUnit = me->GetMap()->GetUnit(pRef->getUnitGuid()))
                threat.push_back({ pRef->getThreat(), pUnit->GetName() });
        std::sort(threat.rbegin(), threat.rend());
        std::string top;
        for (size_t i = 0; i < threat.size() && i < 4; ++i)
            top += (i ? ", " : "") + threat[i].second + ' ' + std::to_string(uint32(threat[i].first));
        Unit const* pOld = rec.recVictim.IsEmpty() ? nullptr : me->GetMap()->GetUnit(rec.recVictim);
        fprintf(pFile, "E %u victim %s | from %s | threat %s\n", t, pVictim ? pVictim->GetName() : "-",
            pOld ? pOld->GetName() : "-", top.empty() ? "-" : top.c_str());
        rec.recVictim = victim;
    }

    // Boss casts with a cast time: start and end (= the moment it lands), each with a snapshot of everyone.
    Spell const* pCast = pBoss->GetCurrentSpell(CURRENT_GENERIC_SPELL);
    if (!pCast)
        pCast = pBoss->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
    uint32 const castId = pCast ? pCast->m_spellInfo->Id : 0;
    if (rec.recCastId && (pCast != rec.recCast || castId != rec.recCastId))
    {
        SpellEntry const* pOld = sSpellMgr.GetSpellEntry(rec.recCastId);
        std::string const name = pOld ? pOld->SpellName[0] : "?";
        fprintf(pFile, "E %u cast_end %u %s\n", t, rec.recCastId, name.c_str());
        RecordFightSnapshot(rec, pBoss, members, t, "cast_end " + name, plan ? &profile : nullptr);
        rec.recCastId = 0;
        rec.recCast = nullptr;
    }
    if (pCast && !rec.recCastId)
    {
        SpellEntry const* pSpell = pCast->m_spellInfo;
        Unit const* pTarget = pCast->m_targets.getUnitTarget();
        // 2026-11-17 (Chromaggus): a spell_cone row counts only when the spell really targets a cone (1.12 breaths hit everyone
        // in his sight; their rows are for older data).
        bool coneTarget = false;
        for (uint8 i = 0; i < MAX_EFFECT_INDEX; ++i)
            if (pSpell->EffectImplicitTargetA[i] == TARGET_ENUM_UNITS_ENEMY_IN_CONE_24 || pSpell->EffectImplicitTargetB[i] == TARGET_ENUM_UNITS_ENEMY_IN_CONE_24)
                coneTarget = true;
        float const cone = coneTarget ? sSpellMgr.GetSpellCone(pSpell->Id) * 180.0f / M_PI_F : 0.0f;
        float const radius = Spells::GetSpellRadius(sSpellRadiusStore.LookupEntry(pSpell->EffectRadiusIndex[0]));
        fprintf(pFile, "E %u cast_start %u on %s | cast %d | cone %.0f | radius %.1f | %s\n", t, pSpell->Id,
            pTarget ? pTarget->GetName() : "-", pCast->GetCastTime(), cone, radius, pSpell->SpellName[0].c_str());
        rec.recCastId = pSpell->Id;
        rec.recLastCastId = pSpell->Id;
        rec.recCast = pCast;
        RecordFightSnapshot(rec, pBoss, members, t, "cast_start " + pSpell->SpellName[0], plan ? &profile : nullptr);
    }

    if (!rec.recSampleMs || WorldTimer::getMSTimeDiff(rec.recSampleMs, now) >= PB_REC_SAMPLE_MS)
    {
        rec.recSampleMs = now;
        RecordFightSnapshot(rec, pBoss, members, t, "tick", plan ? &profile : nullptr);
    }
}

// 2026-11-17 (user Chromaggus: "if a player gets all 5 anyway, the fight report flags it as a dispel failure: who, which
// afflictions, which dispeller missed"): every gain and loss of the plan's dispel/cure auras ("E t afflict"), and on the
// mutation aura one "E t mutation" line: how long each affliction sat on him, and per type every bot that could remove it
// (alive, hiding, distance, sight), Hourglass Sand in his bags for the undispellable one.
void PartyBotAI::RecordAfflictions(PartyBotFightRecord& rec, std::vector<Player*> const& members, uint32 t, PartyBotPlanExtras const& extras)
{
    std::vector<uint32> auras = extras.dispelOrder;
    for (auto const& cure : extras.cures)
        for (uint32 aura : cure.auras)
            if (std::find(auras.begin(), auras.end(), aura) == auras.end())
                auras.push_back(aura);
    if (auras.empty() && !extras.mutationAura)
        return;
    auto const auraName = [](uint32 aura)
    {
        SpellEntry const* pSpell = sSpellMgr.GetSpellEntry(aura);
        std::string name = pSpell ? pSpell->SpellName[0] : std::to_string(aura);
        std::string::size_type const colon = name.find(": ");
        return colon == std::string::npos ? name : name.substr(colon + 2); // "Brood Affliction: Blue" -> "Blue"
    };
    for (Player* pMember : members)
    {
        ObjectGuid const guid = pMember->GetObjectGuid();
        std::map<uint32, uint32>& had = rec.recAfflict[guid];
        if (extras.mutationAura && pMember->HasAura(extras.mutationAura))
        {
            if (rec.recMutated.insert(guid).second)
            {
                // The script takes all 5 off in the same tick: the last known set is what he had.
                std::string list, missed;
                for (auto const& entry : had)
                {
                    SpellEntry const* pAura = sSpellMgr.GetSpellEntry(entry.first);
                    char part[96];
                    snprintf(part, sizeof(part), "%s %.1f s", auraName(entry.first).c_str(), (t - entry.second) / 1000.0f);
                    list += (list.empty() ? "" : ", ") + std::string(part);
                    uint32 const dispel = pAura ? pAura->Dispel : 0;
                    std::string who;
                    for (Player* pOther : members)
                    {
                        PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pOther->AI());
                        if (!pAI || pOther == pMember)
                            continue;
                        bool const felhunter = pOther->GetClass() == CLASS_WARLOCK && pOther->GetPet() &&
                            pOther->GetPet()->GetEntry() == PB_NPC_FELHUNTER;
                        // m_spells is one union per class: read only the bot's own class part.
                        uint8 const cls = pOther->GetClass();
                        bool const priest = cls == CLASS_PRIEST, paladin = cls == CLASS_PALADIN && pAI->m_spells.paladin.pCleanse;
                        bool const druid = cls == CLASS_DRUID, shaman = cls == CLASS_SHAMAN;
                        bool can = false;
                        switch (dispel)
                        {
                            case DISPEL_MAGIC: can = (priest && pAI->m_spells.priest.pDispelMagic) || paladin || felhunter; break;
                            case DISPEL_CURSE: can = (cls == CLASS_MAGE && pAI->m_spells.mage.pRemoveLesserCurse) ||
                                (druid && pAI->m_spells.druid.pRemoveCurse); break;
                            case DISPEL_DISEASE: can = (priest && pAI->m_spells.priest.pAbolishDisease) || (shaman && pAI->m_spells.shaman.pCureDisease) ||
                                paladin; break;
                            case DISPEL_POISON: can = (druid && (pAI->m_spells.druid.pAbolishPoison || pAI->m_spells.druid.pCurePoison)) ||
                                (shaman && pAI->m_spells.shaman.pCurePoison) || paladin; break;
                            default: break;
                        }
                        if (!can)
                            continue;
                        char state[128];
                        snprintf(state, sizeof(state), "%s%s %.0f yd%s%s%s", pOther->GetName(), felhunter && dispel == DISPEL_MAGIC ? " (felhunter)" : "",
                            pOther->GetDistance(pMember), !pOther->IsAlive() ? " DEAD" : "", pAI->m_hiding ? " hiding" : "",
                            pOther->IsAlive() && !pOther->IsWithinLOSInMap(pMember) ? " no sight" : "");
                        who += (who.empty() ? "" : ", ") + std::string(state);
                    }
                    if (!dispel)
                    {
                        // Not dispellable: the cure item in his bags?
                        for (auto const& cure : extras.cures)
                            if (std::find(cure.auras.begin(), cure.auras.end(), entry.first) != cure.auras.end())
                            {
                                ItemPrototype const* pProto = sObjectMgr.GetItemPrototype(cure.item);
                                who = std::string(pProto ? pProto->Name1 : "cure item") + (FindInventoryItem(pMember, cure.item) ? " in his bags" : " NOT in his bags");
                                break;
                            }
                    }
                    missed += (missed.empty() ? "" : "; ") + auraName(entry.first) + ": " + (who.empty() ? std::string("nobody can remove it") : who);
                }
                if (rec.recFile)
                    fprintf(rec.recFile, "E %u mutation %s | had %s | dispellers %s\n", t, pMember->GetName(), list.empty() ? "-" : list.c_str(),
                        missed.empty() ? "-" : missed.c_str());
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Fight] #%u DISPEL FAILURE: %s mutated | had %s | dispellers %s", rec.id, pMember->GetName(),
                    list.empty() ? "-" : list.c_str(), missed.empty() ? "-" : missed.c_str());
            }
            had.clear();
            continue;
        }
        rec.recMutated.erase(guid);
        for (uint32 aura : auras)
        {
            bool const has = pMember->IsAlive() && pMember->HasAura(aura);
            auto const itr = had.find(aura);
            if (has && itr == had.end())
            {
                had[aura] = t;
                if (rec.recFile)
                    fprintf(rec.recFile, "E %u afflict + %s %s\n", t, pMember->GetName(), auraName(aura).c_str());
            }
            else if (!has && itr != had.end())
            {
                if (rec.recFile)
                    fprintf(rec.recFile, "E %u afflict - %s %s %.1f\n", t, pMember->GetName(), auraName(aura).c_str(), (t - itr->second) / 1000.0f);
                had.erase(itr);
            }
        }
    }
}

void PartyBotAI::RecordFightSnapshot(PartyBotFightRecord& rec, Creature* pBoss, std::vector<Player*> const& members, uint32 t,
    std::string const& reason, PartyBotBossProfile const* pProfile) const
{
    FILE* const pFile = rec.recFile;
    Unit const* pVictim = pBoss->GetVictim();
    fprintf(pFile, "T %u %s\nB %.1f %.1f %.1f %.2f %.0f %s\n", t, reason.c_str(), pBoss->GetPositionX(), pBoss->GetPositionY(),
        pBoss->GetPositionZ(), pBoss->GetOrientation(), pBoss->GetHealthPercent(), pVictim ? pVictim->GetName() : "-");
    // 2026-11-17 (user: tanks' vs healers' threat over time): his whole threat list on every tick snapshot.
    if (reason == "tick")
    {
        fprintf(pFile, "H");
        for (auto const* pRef : pBoss->GetThreatManager().getThreatList())
            if (Unit const* pUnit = me->GetMap()->GetUnit(pRef->getUnitGuid()))
                fprintf(pFile, " %s:%u", pUnit->GetName(), uint32(pRef->getThreat()));
        fprintf(pFile, "\n");
    }
    for (Player* pMember : members)
    {
        uint32 stacks = 0;
        if (pProfile && pProfile->hideAura)
            if (SpellAuraHolder const* pHolder = pMember->GetSpellAuraHolder(pProfile->hideAura))
                stacks = pHolder->GetStackAmount();
        uint32 hide = 0;
        int32 state = -1, block = 0;
        if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
        {
            if (pAI->m_hiding && pMember->IsAlive())
                hide = pBoss->IsWithinLOSInMap(pMember) ? 2 : 1; // Flame Buffet's own rule: sight from him (Spell.cpp)
            if (pAI->m_fight.fightId == rec.id)
            {
                state = pAI->m_fight.lastState;
                block = pAI->m_fight.lastBlock;
            }
        }
        fprintf(pFile, "S %s %.1f %.1f %.1f %.2f %.0f %u %u %u %d %d\n", pMember->GetName(), pMember->GetPositionX(), pMember->GetPositionY(),
            pMember->GetPositionZ(), pMember->GetOrientation(), pMember->GetHealthPercent(), pMember->IsAlive() ? 1 : 0, stacks, hide, state, block);
    }
}

// Damage the fight's boss did to this bot, and which bots his cast-time spell landed on.
void PartyBotAI::RecordBossHit(Unit const* pCaster, SpellEntry const* pSpell, uint32 damage, bool isDamage)
{
    std::lock_guard<std::mutex> lock(s_fightMutex);
    auto const itr = s_fights.find(m_leaderGuid);
    if (itr == s_fights.end() || !itr->second.active || !itr->second.recFile || pCaster->GetObjectGuid() != itr->second.bossGuid)
        return;
    PartyBotFightRecord& rec = itr->second;
    uint32 const t = WorldTimer::getMSTimeDiff(rec.startMs, WorldTimer::getMSTime());
    if (isDamage)
        fprintf(rec.recFile, "E %u dmg %s %u %u %s\n", t, me->GetName(), damage, me->GetHealth() > damage ? me->GetHealth() - damage : 0,
            pSpell ? pSpell->SpellName[0].c_str() : "melee");
    else if (pSpell && pSpell->Id == rec.recLastCastId)
        fprintf(rec.recFile, "E %u hit %u %s\n", t, pSpell->Id, me->GetName());
}

void PartyBotAI::UpdateFightReport()
{
    uint32 const now = WorldTimer::getMSTime();
    uint32 fightId = 0, fightStart = 0;
    {
        std::lock_guard<std::mutex> lock(s_fightMutex);
        PartyBotFightRecord& rec = s_fights[m_leaderGuid];
        // Nobody checked this fight for a long time (all its bots gone): written as it is.
        if (rec.active && WorldTimer::getMSTimeDiff(rec.lastEvalMs, now) > PB_FIGHT_STALE_MS)
            WriteFightReport(rec, "no bot left to watch it", rec.lastEvalMs);
        if (!rec.lastEvalMs || WorldTimer::getMSTimeDiff(rec.lastEvalMs, now) >= PB_FIGHT_EVAL_MS)
        {
            rec.lastEvalMs = now;
            EvaluateFight(rec, now);
        }
        if (rec.active)
            RecordFight(rec, now);
        if (rec.active)
        {
            fightId = rec.id;
            fightStart = rec.startMs;
        }
    }
    if (!fightId)
        return;

    uint32 const mana = me->GetMaxPower(POWER_MANA) ? me->GetPower(POWER_MANA) : 0;
    if (m_fight.fightId != fightId)
    {
        m_fight = PartyBotFightStats();
        m_fight.fightId = fightId;
        m_fight.startMs = fightStart;
        m_fight.joinedAfterMs = WorldTimer::getMSTimeDiff(fightStart, now);
        m_fight.lastTickMs = now;
        m_fight.lastMana = mana;
        if (Unit const* pVictim = me->GetVictim())
            m_fight.lastVictimGuid = pVictim->GetObjectGuid();
        return;
    }
    uint32 const slice = WorldTimer::getMSTimeDiff(m_fight.lastTickMs, now);
    m_fight.lastTickMs = now;
    if (m_role == ROLE_TANK && me->IsAlive())
        m_fight.tankSlot = GetSlotOf(GetTankSlots(), me);

    Unit* pVictim = me->GetVictim();
    PartyBotFightState state;
    if (!me->IsAlive())
        state = PB_FS_DEAD;
    else if (me->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
        state = PB_FS_NO_CONTROL;
    else if (me->IsNonMeleeSpellCasted(false, false, true))
        state = PB_FS_CAST;
    else if (m_block != PB_BLOCK_NONE)
        state = PB_FS_BLOCKED;
    else if (me->HasGCD(nullptr))
        state = PB_FS_GCD;
    else if (me->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL) ||
            (pVictim && me->HasUnitState(UNIT_STATE_MELEE_ATTACKING) && me->CanReachWithMeleeAutoAttack(pVictim)))
        state = PB_FS_SWING;
    else if (me->IsMoving())
        state = PB_FS_MOVE;
    else
        state = PB_FS_IDLE;
    m_fight.stateMs[state] += slice;
    if (state == PB_FS_BLOCKED)
        m_fight.blockMs[m_block] += slice;
    m_fight.lastState = uint8(state);
    m_fight.lastBlock = state == PB_FS_BLOCKED ? uint8(m_block) : 0;

    // A switch = a new enemy while the last one still lives (picking the next after a kill is none).
    if (pVictim && pVictim->GetObjectGuid() != m_fight.lastVictimGuid)
    {
        if (Unit const* pOld = m_fight.lastVictimGuid.IsEmpty() ? nullptr : me->GetMap()->GetUnit(m_fight.lastVictimGuid))
            if (pOld->IsAlive())
                ++m_fight.targetSwitches;
        m_fight.lastVictimGuid = pVictim->GetObjectGuid();
    }

    if (me->GetMaxPower(POWER_MANA))
    {
        if (me->IsAlive() && mana < m_fight.lastMana)
            m_fight.manaSpent += m_fight.lastMana - mana;
        m_fight.lastMana = mana;
        bool const oom = me->IsAlive() && me->GetPowerPercent(POWER_MANA) < PB_FIGHT_OOM_PCT;
        if (oom && !m_fight.oom)
        {
            ++m_fight.oomCount;
            if (!m_fight.oomFirstMs)
                m_fight.oomFirstMs = std::max(1u, WorldTimer::getMSTimeDiff(m_fight.startMs, now));
        }
        if (oom)
            m_fight.oomMs += slice;
        m_fight.oom = oom;
    }
}

void PartyBotAI::EvaluateFight(PartyBotFightRecord& rec, uint32 now)
{
    Group* pGroup = me->GetGroup();
    if (!pGroup)
        return;
    uint32 members = 0, dead = 0;
    bool fighting = false;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        if (Player* pMember = itr->getSource())
            if (pMember->IsInMap(me))
            {
                ++members;
                if (!pMember->IsAlive())
                    ++dead;
                else if (pMember->IsInCombat())
                    fighting = true;
            }

    if (!rec.active)
    {
        if (!fighting)
            return;
        rec = PartyBotFightRecord();
        rec.id = ++s_lastFightId;
        rec.active = true;
        rec.startMs = now;
        rec.startTime = time(nullptr);
        rec.lastEvalMs = now;
        return;
    }

    if (rec.bossGuid.IsEmpty())
        if (Creature* pBoss = FindWorldBossNear(me, 100.0f))
            if (pBoss->IsInCombat())
            {
                rec.bossGuid = pBoss->GetObjectGuid();
                rec.bossName = pBoss->GetName();
            }

    if (fighting)
    {
        rec.quietSince = 0;
        return;
    }
    if (!rec.quietSince)
    {
        rec.quietSince = now;
        return;
    }
    if (WorldTimer::getMSTimeDiff(rec.quietSince, now) < PB_FIGHT_QUIET_MS)
        return;
    char why[64];
    if (dead == members)
        snprintf(why, sizeof(why), "wipe, all %u dead", members);
    else
        snprintf(why, sizeof(why), "%u of %u dead", dead, members);
    WriteFightReport(rec, why, rec.quietSince);
}

void PartyBotAI::WriteFightReport(PartyBotFightRecord& rec, char const* why, uint32 endMs)
{
    std::vector<PartyBotFightLine> lines = rec.removedLines;
    uint64 damage = rec.removedDamage, heal = rec.removedHeal, overheal = rec.removedOverheal;
    std::map<std::string, uint64> taken = rec.removedTaken;
    if (Group* pGroup = me->GetGroup())
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (pMember->IsInMap(me))
                    if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                        if (pAI->m_fight.fightId == rec.id)
                            lines.push_back({ FightRoleOrder(pAI->m_role), pMember->GetName(), pAI->BuildFightLine(damage, heal, overheal, taken) });
    std::sort(lines.begin(), lines.end(), [](PartyBotFightLine const& a, PartyBotFightLine const& b)
    {
        return a.order != b.order ? a.order < b.order : a.name < b.name;
    });

    uint32 const durationMs = WorldTimer::getMSTimeDiff(rec.startMs, endMs);
    std::string boss = "none";
    if (!rec.bossGuid.IsEmpty())
    {
        Creature const* pBoss = me->GetMap()->GetCreature(rec.bossGuid);
        boss = rec.bossName + (!pBoss ? " (gone)" : pBoss->IsAlive() ? " (alive)" : " (dead)");
    }
    uint32 const seconds = std::max(1u, FightSeconds(durationMs));
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Fight] #%u %s-%s (%u s) | end: %s | boss: %s | %u bots: damage %s (%u dps), healing %s (overheal %u%%)",
        rec.id, FormatClock(rec.startTime).c_str(), FormatClock(rec.startTime + time_t(durationMs / 1000)).c_str(), FightSeconds(durationMs),
        why, boss.c_str(), uint32(lines.size()), FormatFightAmount(damage).c_str(), uint32(damage / seconds), FormatFightAmount(heal).c_str(),
        heal + overheal ? uint32(overheal * 100 / (heal + overheal)) : 0);
    // 26: what the bots took, by source (what the healers had to heal).
    std::vector<std::pair<uint64, std::string>> sources;
    uint64 takenTotal = 0;
    for (auto const& itr : taken)
    {
        sources.push_back({ itr.second, itr.first });
        takenTotal += itr.second;
    }
    std::sort(sources.rbegin(), sources.rend());
    std::string sourceText;
    for (size_t i = 0; i < sources.size() && i < 8; ++i)
        sourceText += (i ? ", " : "") + sources[i].second + ' ' + FormatFightAmount(sources[i].first);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Fight] #%u damage taken %s: %s", rec.id, FormatFightAmount(takenTotal).c_str(),
        sourceText.empty() ? "none" : sourceText.c_str());
    for (PartyBotFightLine const& line : lines)
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Fight] #%u %s", rec.id, line.text.c_str());
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Fight] #%u end of report", rec.id);
    if (rec.recFile)
    {
        fprintf(rec.recFile, "end %u %s\n", durationMs, why);
        fclose(rec.recFile);
        rec.recFile = nullptr;
    }
    rec.active = false;
}

std::string PartyBotAI::BuildFightLine(uint64& damage, uint64& heal, uint64& overheal, std::map<std::string, uint64>& taken) const
{
    static char const* const classNames[] = { "", "warrior", "paladin", "hunter", "rogue", "priest", "", "shaman", "mage", "warlock", "", "druid" };
    std::ostringstream out;
    out << me->GetName() << ' ' << (me->GetClass() < sizeof(classNames) / sizeof(classNames[0]) ? classNames[me->GetClass()] : "?") << ' '
        << (m_role == ROLE_TANK ? "tank" : m_role == ROLE_HEALER ? "healer" : m_role == ROLE_MELEE_DPS ? "melee" : m_role == ROLE_RANGE_DPS ? "ranged" : "?");
    if (m_role == ROLE_TANK && m_fight.tankSlot != PB_TANK_SLOT_NONE)
        out << ' ' << GetTankSlotName(m_fight.tankSlot);
    if (m_fight.joinedAfterMs > 3000)
        out << " (joined at " << FormatFightTime(m_fight.joinedAfterMs) << ')';

    uint32 countedMs = 0;
    for (uint32 const ms : m_fight.stateMs)
        countedMs += ms;
    uint32 const seconds = std::max(1u, FightSeconds(countedMs));
    uint64 const ownDamage = m_fight.damage + m_fight.petDamage;
    damage += ownDamage;
    heal += m_fight.heal;
    overheal += m_fight.overheal;
    out << " | damage " << FormatFightAmount(ownDamage) << " (" << ownDamage / seconds << " dps";
    if (m_fight.petDamage)
        out << ", pet " << FormatFightAmount(m_fight.petDamage);
    out << ')';
    if (m_fight.heal || m_fight.overheal)
    {
        out << " heal " << FormatFightAmount(m_fight.heal) << " (" << m_fight.heal / seconds << " hps, overheal "
            << m_fight.overheal * 100 / (m_fight.heal + m_fight.overheal) << "%";
        if (m_fight.absorb)
            out << ", shields " << FormatFightAmount(m_fight.absorb);
        out << ')';
    }
    if (m_fight.manaSpent)
    {
        out << " | mana spent " << FormatFightAmount(m_fight.manaSpent);
        if (m_fight.heal)
        {
            char ratio[16];
            snprintf(ratio, sizeof(ratio), "%.1f", double(m_fight.heal) / m_fight.manaSpent);
            out << " (" << ratio << " heal per mana)";
        }
    }

    static char const* const stateNames[PB_FS_COUNT] = { "cast", "", "gcd", "swing", "move", "idle", "dead", "no control" };
    out << " | time " << FightSeconds(countedMs) << " s:";
    for (uint8 i = 0; i < PB_FS_COUNT; ++i)
        if (i != PB_FS_BLOCKED && FightSeconds(m_fight.stateMs[i]))
            out << ' ' << stateNames[i] << ' ' << FightSeconds(m_fight.stateMs[i]);
    if (FightSeconds(m_fight.stateMs[PB_FS_BLOCKED]))
    {
        std::vector<std::pair<uint32, uint8>> blocks;
        for (uint8 i = 1; i < PB_BLOCK_COUNT; ++i)
            if (FightSeconds(m_fight.blockMs[i]))
                blocks.push_back({ m_fight.blockMs[i], i });
        std::sort(blocks.rbegin(), blocks.rend());
        out << " held back " << FightSeconds(m_fight.stateMs[PB_FS_BLOCKED]) << " (";
        for (size_t i = 0; i < blocks.size(); ++i)
            out << (i ? ", " : "") << GetFightBlockName(blocks[i].second) << ' ' << FightSeconds(blocks[i].first);
        out << ')';
    }

    std::vector<std::pair<uint32, uint32>> casts; // count, spell
    uint32 castCount = 0;
    for (auto const& itr : m_fight.casts)
    {
        casts.push_back({ itr.second, itr.first });
        castCount += itr.second;
    }
    std::sort(casts.begin(), casts.end(), [](std::pair<uint32, uint32> const& a, std::pair<uint32, uint32> const& b)
    {
        return a.first != b.first ? a.first > b.first : a.second < b.second;
    });
    out << " | casts " << castCount;
    for (size_t i = 0; i < casts.size(); ++i)
    {
        SpellEntry const* pSpell = sSpellMgr.GetSpellEntry(casts[i].second);
        out << (i ? ", " : ": ") << (pSpell ? pSpell->SpellName[0].c_str() : "?");
        if (uint8 const rank = sSpellMgr.GetSpellRank(casts[i].second))
            out << " r" << uint32(rank);
        out << ' ' << casts[i].first;
    }
    if (m_fight.cancels)
        out << " | cancelled " << m_fight.cancels;
    // 27: healers: healing per spell (all ranks) with its overheal, largest first.
    if (m_role == ROLE_HEALER && !m_fight.healBySpell.empty())
    {
        std::vector<std::pair<uint64, std::string>> spells;
        for (auto const& itr : m_fight.healBySpell)
            spells.push_back({ itr.second.first, itr.first });
        std::sort(spells.rbegin(), spells.rend());
        out << " | healed by";
        for (size_t i = 0; i < spells.size() && i < 6; ++i)
        {
            auto const& amounts = m_fight.healBySpell.at(spells[i].second);
            out << (i ? ", " : " ") << spells[i].second << ' ' << FormatFightAmount(amounts.first) << " ("
                << (amounts.first + amounts.second ? amounts.second * 100 / (amounts.first + amounts.second) : 0) << "% over)";
        }
        uint64 const healOthers = m_fight.heal - m_fight.healTanks, overOthers = m_fight.overheal - m_fight.overhealTanks;
        out << " | on tanks " << FormatFightAmount(m_fight.healTanks) << " (" << (m_fight.healTanks + m_fight.overhealTanks ?
            m_fight.overhealTanks * 100 / (m_fight.healTanks + m_fight.overhealTanks) : 0) << "% over), others "
            << FormatFightAmount(healOthers) << " (" << (healOthers + overOthers ? overOthers * 100 / (healOthers + overOthers) : 0) << "% over)";
    }
    if (!m_fight.taken.empty())
    {
        std::vector<std::pair<uint64, std::string>> sources;
        uint64 total = 0;
        for (auto const& itr : m_fight.taken)
        {
            sources.push_back({ itr.second, itr.first });
            total += itr.second;
            taken[itr.first] += itr.second;
        }
        std::sort(sources.rbegin(), sources.rend());
        out << " | taken " << FormatFightAmount(total) << " (";
        for (size_t i = 0; i < sources.size() && i < 3; ++i)
            out << (i ? ", " : "") << sources[i].second << ' ' << FormatFightAmount(sources[i].first);
        out << ')';
    }
    out << " | target switches " << m_fight.targetSwitches;
    if (me->GetMaxPower(POWER_MANA))
    {
        if (m_fight.oomCount)
            out << " | OOM " << m_fight.oomCount << "x from " << FormatFightTime(m_fight.oomFirstMs) << ", "
                << FightSeconds(m_fight.oomMs) << " s";
        else
            out << " | OOM no";
    }
    if (!m_fight.deaths.empty())
    {
        out << " | died";
        for (size_t i = 0; i < m_fight.deaths.size(); ++i)
            out << (i ? "; " : " ") << m_fight.deaths[i];
    }
    return out.str();
}

void PartyBotAI::CountFightCast(uint32 spellId)
{
    if (m_fight.fightId)
        ++m_fight.casts[spellId];
}

void PartyBotAI::OnDamageDone(Unit* /*pVictim*/, uint32 damage, bool byPet)
{
    if (!m_fight.fightId)
        return;
    if (byPet)
        m_fight.petDamage += damage;
    else
        m_fight.damage += damage;
}

void PartyBotAI::OnHealDone(Unit* pVictim, SpellEntry const* pSpell, uint32 amount, int32 gain, bool absorb)
{
    if (!m_fight.fightId)
        return;
    uint32 const effective = gain > 0 ? uint32(gain) : 0;
    uint32 const over = amount > effective ? amount - effective : 0;
    m_fight.heal += effective;
    m_fight.overheal += over;
    if (pVictim && GetSlotOf(GetTankSlots(), pVictim) != PB_TANK_SLOT_NONE)
    {
        m_fight.healTanks += effective;
        m_fight.overhealTanks += over;
    }
    if (absorb)
        m_fight.absorb += effective;
    // 27: per spell (all ranks), to judge spell and rank choice.
    auto& bySpell = m_fight.healBySpell[pSpell ? pSpell->SpellName[0] : "?"];
    bySpell.first += effective;
    bySpell.second += over;
}

// Called by PlayerBotMgr before a bot leaves (remove, leader gone): its line stays in the running fight's
// report; the last bot of the fight writes the report at once.
void PartyBotAI::SaveFightLineOnRemoval()
{
    if (!me || !m_fight.fightId)
        return;
    std::lock_guard<std::mutex> lock(s_fightMutex);
    auto const itr = s_fights.find(m_leaderGuid);
    if (itr == s_fights.end() || !itr->second.active || itr->second.id != m_fight.fightId)
        return;
    PartyBotFightRecord& rec = itr->second;
    uint32 const now = WorldTimer::getMSTime();
    std::string const text = BuildFightLine(rec.removedDamage, rec.removedHeal, rec.removedOverheal, rec.removedTaken) +
        " | removed at " + FormatFightTime(WorldTimer::getMSTimeDiff(rec.startMs, now));
    rec.removedLines.push_back({ FightRoleOrder(m_role), me->GetName(), text });
    m_fight.fightId = 0;

    bool otherBot = false;
    if (Group* pGroup = me->GetGroup())
        for (GroupReference* gitr = pGroup->GetFirstMember(); gitr != nullptr && !otherBot; gitr = gitr->next())
            if (Player* pMember = gitr->getSource())
                if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                    otherBot = pAI->m_fight.fightId == rec.id;
    if (!otherBot)
        WriteFightReport(rec, "all bots removed", now);
}

// B12 diagnostics, every tick (also while the bot is crowd-controlled or dead):
// - every bot: death, with the enemy last targeting it (area damage is not traced);
// - tanks: loss of control (the auras doing it, time left, caster) and regain.
void PartyBotAI::UpdateDiagnostics()
{
    bool const alive = me->IsAlive();
    if (alive && !me->IsInCombat())
        m_diagLastAttackerGuid.Clear();
    else if (alive)
    {
        for (auto const pAttacker : me->GetAttackers())
            if (pAttacker->GetVictim() == me)
            {
                m_diagLastAttackerGuid = pAttacker->GetObjectGuid();
                break;
            }
    }
    if (alive != m_diagAlive)
    {
        if (!alive)
        {
            Unit const* pKiller = me->GetMap()->GetUnit(m_diagLastAttackerGuid);
            std::string hits;
            for (auto const& hit : m_diagLastHits)
                hits += (hits.empty() ? "" : " | ") + hit;
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Brain] %s: dies (enemy last on it: %s; last hits: %s)", me->GetName(),
                pKiller ? GetLogName(pKiller).c_str() : "unknown", hits.empty() ? "none" : hits.c_str());
            if (m_fight.fightId) // 26: fight report
                m_fight.deaths.push_back(FormatFightTime(WorldTimer::getMSTimeDiff(m_fight.startMs, WorldTimer::getMSTime())) + " " +
                    (pKiller ? pKiller->GetName() : "unknown") + (m_diagLastHits.empty() ? "" : " (last hit " + m_diagLastHits.back() + ")"));
            m_diagLastHits.clear();
        }
        m_diagAlive = alive;
        m_diagLastAttackerGuid.Clear();
    }

    if (m_role != ROLE_TANK)
        return;

    bool const inControl = !alive || !me->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL);
    if (inControl != m_diagInControl)
    {
        m_diagInControl = inControl;
        if (!inControl)
        {
            m_diagLostControlTime = WorldTimer::getMSTime();
            std::string causes;
            static AuraType const controlAuras[] = { SPELL_AURA_MOD_CONFUSE, SPELL_AURA_MOD_FEAR, SPELL_AURA_MOD_STUN,
                SPELL_AURA_MOD_CHARM, SPELL_AURA_MOD_POSSESS };
            for (AuraType const type : controlAuras)
                for (Aura const* pAura : me->GetAurasByType(type))
                {
                    Unit const* pCaster = pAura->GetCaster();
                    char buffer[200];
                    snprintf(buffer, sizeof(buffer), "%s%s (%u, %.1f s, by %s)", causes.empty() ? "" : ", ",
                        pAura->GetSpellProto()->SpellName[0].c_str(), pAura->GetId(), pAura->GetAuraDuration() / 1000.0f,
                        pCaster ? GetLogName(pCaster).c_str() : "unknown");
                    causes += buffer;
                }
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: loses control: %s", me->GetName(),
                causes.empty() ? "no control aura found" : causes.c_str());
        }
        else if (alive)
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: back in control after %.1f s", me->GetName(),
                WorldTimer::getMSTimeDiffToNow(m_diagLostControlTime) / 1000.0f);
    }
}

// Every tick: each change of a boss's victim among the group members, with or without tanks.
// Logged by the first live bot of the group only (one line per change).
void PartyBotAI::LogBossVictims()
{
    Group* pGroup = me->GetGroup();
    if (!pGroup || !me->IsAlive())
    {
        m_diagBossVictims.clear();
        return;
    }
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (pMember == me)
            break;
        if (pMember && pMember->IsAlive() && pMember->IsInMap(me) && dynamic_cast<PartyBotAI*>(pMember->AI()))
        {
            m_diagBossVictims.clear(); // an earlier bot logs
            return;
        }
    }

    // Bosses already seen fighting the group: dead, or reset (evading / out of combat). A reset
    // clears every group bot's pull job and pull wait (OnBossReset); stay bots walk back by themselves.
    for (auto itr = m_diagBossVictims.begin(); itr != m_diagBossVictims.end();)
    {
        Unit* pBoss = me->GetMap()->GetUnit(itr->first);
        float const seconds = WorldTimer::getMSTimeDiffToNow(itr->second.start) / 1000.0f;
        // 2026-11-17 (Chromaggus 18:23:11: he could not reach the off-tank on its hide spot; the core shows that as evade while he
        // still fights): only a real evade (not "target not reachable") is a reset.
        Creature const* pBossCreature = pBoss ? pBoss->ToCreature() : nullptr;
        if (pBoss && pBoss->IsAlive() && pBoss->IsInCombat() &&
            !(pBossCreature && pBossCreature->IsInEvadeMode() && !pBossCreature->IsEvadeBecauseTargetNotReachable()))
        {
            ++itr;
            continue;
        }
        if (!pBoss)
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Boss] fight with %s ends after %.1f s (boss gone)", itr->first.GetString().c_str(), seconds);
        else if (!pBoss->IsAlive())
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Boss] %s dies after %.1f s", GetLogName(pBoss).c_str(), seconds);
            for (GroupReference* ref = pGroup->GetFirstMember(); ref != nullptr; ref = ref->next())
                if (Player* pMember = ref->getSource())
                    if (PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI()))
                    {
                        pAI->LeaveRoleSpot("boss died");
                        pAI->EndCamp("boss died");
                    }
        }
        else
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Boss] %s resets after %.1f s (%s, at %.1f %.1f %.1f)", GetLogName(pBoss).c_str(), seconds,
                pBoss->ToCreature() && pBoss->ToCreature()->IsInEvadeMode() ? "evading" : "out of combat",
                pBoss->GetPositionX(), pBoss->GetPositionY(), pBoss->GetPositionZ());
            for (GroupReference* ref = pGroup->GetFirstMember(); ref != nullptr; ref = ref->next())
                if (Player* pMember = ref->getSource())
                    if (PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI()))
                        pAI->OnBossReset(pBoss);
        }
        itr = m_diagBossVictims.erase(itr);
    }

    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || !pMember->IsInMap(me))
            continue;
        for (auto const pAttacker : pMember->GetAttackers())
        {
            if (!pAttacker->IsAlive() || !IsBossTarget(pAttacker))
                continue;
            Unit const* pBossVictim = pAttacker->GetVictim();
            ObjectGuid const victimGuid = pBossVictim ? pBossVictim->GetObjectGuid() : ObjectGuid();
            auto found = m_diagBossVictims.find(pAttacker->GetObjectGuid());
            if (found != m_diagBossVictims.end() && found->second.victim == victimGuid)
                continue;
            Unit const* pOld = found != m_diagBossVictims.end() ? me->GetMap()->GetUnit(found->second.victim) : nullptr;
            if (pBossVictim)
            {
                // 20b: threat of the new and the old victim (Knock Away halves the holder's threat).
                float newThreat = 0.0f, oldThreat = 0.0f;
                if (pAttacker->CanHaveThreatList())
                {
                    newThreat = pAttacker->GetThreatManager().getThreat(const_cast<Unit*>(pBossVictim));
                    if (pOld)
                        oldThreat = pAttacker->GetThreatManager().getThreat(const_cast<Unit*>(pOld));
                }
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Boss] %s now attacks %s (%.1f yd, stealth %s, threat %.0f; was %s, threat %.0f; boss facing %.2f, health %.0f%%)",
                    GetLogName(pAttacker).c_str(), pBossVictim->GetName(), pAttacker->GetDistance(pBossVictim, SizeFactor::None),
                    pBossVictim->HasAuraType(SPELL_AURA_MOD_STEALTH) ? "yes" : "no", newThreat, pOld ? pOld->GetName() : "nobody", oldThreat,
                    pAttacker->GetOrientation(), pAttacker->GetHealthPercent());
            }
            else
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Boss] %s now attacks nobody (was %s)",
                    GetLogName(pAttacker).c_str(), pOld ? pOld->GetName() : "nobody");
            uint32 const start = found != m_diagBossVictims.end() ? found->second.start : WorldTimer::getMSTime();
            m_diagBossVictims[pAttacker->GetObjectGuid()] = { victimGuid, start };
        }
    }
}

// Healer diagnostics: a hurt group member this healer cannot heal (out of reach of the bot heal
// rule, HEAL_TARGET_RANGE, or out of sight) is logged once, again when the reason changes.
void PartyBotAI::LogUnhealableAllies()
{
    Group* pGroup = me->GetGroup();
    if (!pGroup || (!me->IsInCombat() && !m_groupFighting))
    {
        m_healSkipLogged.clear();
        return;
    }

    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || pMember == me)
            continue;
        ObjectGuid const guid = pMember->GetObjectGuid();

        uint8 reason = 0;
        if (pMember->IsAlive() && pMember->IsInMap(me) && pMember->GetHealthPercent() < PB_HEAL_SKIP_LOG_PCT)
        {
            if (!me->IsWithinDist(pMember, HEAL_TARGET_RANGE))
                reason = 1;
            else if (!me->IsWithinLOSInMap(pMember))
                reason = 2;
        }

        auto const logged = m_healSkipLogged.find(guid);
        uint8 const before = logged != m_healSkipLogged.end() ? logged->second : 0;
        if (reason == before)
            continue;
        if (reason)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Heal] %s: cannot heal %s at %.0f%% (%s, %.0f yd)", me->GetName(),
                pMember->GetName(), pMember->GetHealthPercent(), reason == 1 ? "out of reach" : "out of sight",
                me->GetDistance(pMember));
            m_healSkipLogged[guid] = reason;
        }
        else
        {
            if (pMember->IsAlive() && pMember->IsInMap(me) && pMember->GetHealthPercent() < PB_HEAL_SKIP_LOG_PCT)
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Heal] %s: %s in reach again (%.0f%%, %.0f yd)", me->GetName(),
                    pMember->GetName(), pMember->GetHealthPercent(), me->GetDistance(pMember));
            m_healSkipLogged.erase(guid);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// F6 ground fire (19h). Enemy ground spells (Flamestrike: 2.5 s cast, 5 yd, burns 8 s) are seen
// two ways: while the enemy casts (the landing spot is fixed at cast start) and once they burn
// (a dynamic object with a damaging persistent area aura). A bot inside steps just outside, to a
// reachable spot in sight and clear of other fire, CC'd and idle enemies; healers keep the tanks
// within heal range, ranged damage dealers their target within 30 yd. Bots on stay / move here wait
// beside their spot until the fire is gone. The kiter is left out while it kites.
// ---------------------------------------------------------------------------------------------
static bool IsDamagingGroundAura(uint32 auraType)
{
    return auraType == SPELL_AURA_PERIODIC_DAMAGE || auraType == SPELL_AURA_PERIODIC_DAMAGE_PERCENT ||
           auraType == SPELL_AURA_PERIODIC_LEECH;
}

// Radius of the ground damage of a spell (0 = not a damaging ground spell).
static float GetGroundDamageRadius(SpellEntry const* pSpell)
{
    float radius = 0.0f;
    for (uint32 i = 0; i < MAX_EFFECT_INDEX; ++i)
    {
        bool const damaging = (pSpell->Effect[i] == SPELL_EFFECT_PERSISTENT_AREA_AURA &&
                               IsDamagingGroundAura(pSpell->EffectApplyAuraName[i])) ||
                              (pSpell->Effect[i] == SPELL_EFFECT_SCHOOL_DAMAGE && pSpell->EffectRadiusIndex[i]);
        if (damaging)
            radius = std::max(radius, Spells::GetSpellRadius(sSpellRadiusStore.LookupEntry(pSpell->EffectRadiusIndex[i])));
    }
    return radius;
}

struct PartyBotHostileGroundCheck
{
    Unit const* m_bot;
    float m_range;
    PartyBotHostileGroundCheck(Unit const* pBot, float range) : m_bot(pBot), m_range(range) {}
    bool operator()(WorldObject* pObject) const
    {
        if (pObject->GetTypeId() != TYPEID_DYNAMICOBJECT || !m_bot->IsWithinDist(pObject, m_range))
            return false;
        DynamicObject const* pDyn = static_cast<DynamicObject const*>(pObject);
        Unit const* pCaster = pDyn->GetUnitCaster();
        if (!pCaster || !pCaster->IsHostileTo(m_bot))
            return false;
        SpellEntry const* pSpell = sSpellMgr.GetSpellEntry(pDyn->GetSpellId());
        return pSpell && pSpell->Effect[pDyn->GetEffIndex()] == SPELL_EFFECT_PERSISTENT_AREA_AURA &&
               IsDamagingGroundAura(pSpell->EffectApplyAuraName[pDyn->GetEffIndex()]);
    }
};

void PartyBotAI::CollectGroundDangers(std::vector<PartyBotGroundDanger>& dangers) const
{
    // Burning already.
    std::list<WorldObject*> objects;
    PartyBotHostileGroundCheck check(me, PB_FIRE_SEARCH_RANGE);
    MaNGOS::WorldObjectListSearcher<PartyBotHostileGroundCheck> searcher(objects, check);
    Cell::VisitGridObjects(me, searcher, PB_FIRE_SEARCH_RANGE);
    for (auto const pObject : objects)
    {
        DynamicObject const* pDyn = static_cast<DynamicObject const*>(pObject);
        SpellEntry const* pSpell = sSpellMgr.GetSpellEntry(pDyn->GetSpellId());
        dangers.push_back({ pDyn->GetPositionX(), pDyn->GetPositionY(), pDyn->GetPositionZ(), pDyn->GetRadius(),
            pDyn->GetDuration(), pSpell ? pSpell->SpellName[0] : "ground fire", false });
    }

    // About to land: enemy ground spells being cast (landing spot fixed at cast start).
    std::list<Unit*> enemies;
    me->GetEnemyListInRadiusAround(me, PB_FIRE_SEARCH_RANGE, enemies);
    for (auto const pEnemy : enemies)
    {
        Spell const* pCast = pEnemy->GetCurrentSpell(CURRENT_GENERIC_SPELL);
        if (!pCast || pCast->getState() != SPELL_STATE_PREPARING ||
            !(pCast->m_targets.m_targetMask & TARGET_FLAG_DEST_LOCATION))
            continue;
        float const radius = GetGroundDamageRadius(pCast->m_spellInfo);
        if (radius <= 0.0f)
            continue;
        dangers.push_back({ pCast->m_targets.m_destX, pCast->m_targets.m_destY, pCast->m_targets.m_destZ, radius,
            pCast->GetCastedTime(), pCast->m_spellInfo->SpellName[0], true });
    }
}

PartyBotGroundDanger const* PartyBotAI::GetGroundDangerAt(std::vector<PartyBotGroundDanger> const& dangers,
    float x, float y, float z, float margin) const
{
    for (auto const& danger : dangers)
    {
        float const dx = x - danger.x;
        float const dy = y - danger.y;
        float const dz = z - danger.z;
        float const reach = danger.radius + me->GetObjectBoundingRadius() + margin;
        if (dx * dx + dy * dy + dz * dz < reach * reach)
            return &danger;
    }
    return nullptr;
}

// Role reach from an escape spot: healers keep every live slotted tank in heal range and sight,
// ranged damage dealers their target within PB_FIRE_RANGED_REACH and sight.
bool PartyBotAI::IsGoodFireEscapeSpot(float x, float y, float z) const
{
    if (m_role == ROLE_HEALER)
    {
        for (auto const& itr : GetTankSlots())
            if (Player const* pTank = ObjectAccessor::FindPlayer(itr.first))
                if (pTank->IsAlive() && pTank->IsInMap(me) &&
                   (pTank->GetDistance(x, y, z) > HEAL_TARGET_RANGE || !pTank->IsWithinLOS(x, y, z)))
                    return false;
        return true;
    }
    if (m_role == ROLE_RANGE_DPS)
        if (Unit const* pVictim = me->GetVictim())
            return pVictim->GetDistance(x, y, z) <= PB_FIRE_RANGED_REACH && pVictim->IsWithinLOS(x, y, z);
    return true;
}

bool PartyBotAI::UpdateGroundFire()
{
    // Melee damage dealers stay on the boss (the tank walks it out of the fire). The kiter is left out
    // while taking the boss, running out, waiting and feigning (not on the way back).
    if (!me->IsAlive() || m_role == ROLE_MELEE_DPS || HasActiveBossProfile(m_leaderGuid) || // 2026-11-17: only saved spots
       (m_kitePhase != PB_KITE_NONE && m_kitePhase != PB_KITE_BACK && m_kitePhase != PB_KITE_RETURN) ||
        me->HasUnitState(UNIT_STATE_CAN_NOT_MOVE | UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
    {
        m_fireDodging = false;
        return false;
    }

    // Walking out: let it finish.
    if (m_fireDodging)
    {
        if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE &&
            WorldTimer::getMSTimeDiffToNow(m_fireDodgeTime) < PB_FIRE_DODGE_MAX_TIME)
            return true;
        m_fireDodging = false;
    }

    if (!me->IsInCombat() && !m_groupFighting)
        return false;

    std::vector<PartyBotGroundDanger> dangers;
    CollectGroundDangers(dangers);
    PartyBotGroundDanger const* pFire = GetGroundDangerAt(dangers, me->GetPositionX(), me->GetPositionY(),
        me->GetPositionZ(), 0.0f);

    // A tank holding its target walks it out: fire on the tank or on the target (landing or burning)
    // -> the tank steps so far out that the target, following into melee, stands outside too.
    Unit* pHeld = m_role == ROLE_TANK && me->GetVictim() && me->GetVictim()->GetVictim() == me ? me->GetVictim() : nullptr;
    if (!pFire && pHeld)
        pFire = GetGroundDangerAt(dangers, pHeld->GetPositionX(), pHeld->GetPositionY(), pHeld->GetPositionZ(), 0.0f);
    if (!pFire)
    {
        // Ranged / healers: a running chase stops while fire is near (MayChase blocks new ones).
        if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() == CHASE_MOTION_TYPE && !MayChase(me->GetVictim()))
        {
            me->StopMoving();
            me->GetMotionMaster()->Clear(false, true);
            me->GetMotionMaster()->MoveIdle();
        }
        return false;
    }

    // Straight out from the fire centre (away from the own target when standing on the centre),
    // then up to 180 degrees to either side.
    float baseAngle;
    if (me->GetDistance2d(pFire->x, pFire->y) > 0.5f)
        baseAngle = std::atan2(me->GetPositionY() - pFire->y, me->GetPositionX() - pFire->x);
    else if (Unit const* pVictim = me->GetVictim())
        baseAngle = pVictim->GetAngle(me);
    else
        baseAngle = me->GetOrientation() + M_PI_F;

    std::list<Unit*> enemies;
    me->GetEnemyListInRadiusAround(me, PB_FIRE_SEARCH_RANGE, enemies);
    Unit const* pSightAnchor = me->GetVictim() ? me->GetVictim() : me;
    float const distance = pFire->radius + me->GetObjectBoundingRadius() + PB_FIRE_STEP_OUT +
        (pHeld ? pHeld->GetCombatReach() : 0.0f);
    static float const offsets[] = { 0.0f, M_PI_F / 6, -M_PI_F / 6, M_PI_F / 3, -M_PI_F / 3, M_PI_F / 2, -M_PI_F / 2,
        2 * M_PI_F / 3, -2 * M_PI_F / 3, M_PI_F };
    bool found = false;
    bool roleKept = false;
    float bestX = 0.0f, bestY = 0.0f, bestZ = 0.0f;
    for (float offset : offsets)
    {
        float const angle = baseAngle + offset;
        float x = pFire->x + distance * std::cos(angle);
        float y = pFire->y + distance * std::sin(angle);
        float z = me->GetPositionZ();
        me->UpdateAllowedPositionZ(x, y, z);
        if (GetGroundDangerAt(dangers, x, y, z, PB_FIRE_SPOT_MARGIN) || !me->IsWithinLOS(x, y, z) ||
            !IsSafeStepBackSpot(pSightAnchor, x, y, z, enemies))
            continue;
        bool const good = IsGoodFireEscapeSpot(x, y, z);
        if (!found || (good && !roleKept))
        {
            bestX = x; bestY = y; bestZ = z;
            found = true;
            roleKept = good;
        }
        if (good)
            break;
    }

    char when[48];
    if (pFire->landing)
        snprintf(when, sizeof(when), "landing in %.1f s", pFire->timeLeft / 1000.0f);
    else
        snprintf(when, sizeof(when), "burning, %.0f s left", pFire->timeLeft / 1000.0f);

    if (!found)
    {
        if (!m_fireNoSpotTime || WorldTimer::getMSTimeDiffToNow(m_fireNoSpotTime) > 5000)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Move] %s: in %s (%s), no safe spot to step out to, stays",
                me->GetName(), pFire->spellName.c_str(), when);
            m_fireNoSpotTime = WorldTimer::getMSTime();
        }
        return false;
    }

    if (me->GetCurrentSpell(CURRENT_GENERIC_SPELL))
        me->InterruptSpell(CURRENT_GENERIC_SPELL);
    if (me->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
        me->InterruptSpell(CURRENT_CHANNELED_SPELL);
    if (me->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
        me->InterruptSpell(CURRENT_AUTOREPEAT_SPELL, true);

    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Move] %s: %s%s out of %s (%s) -> %.0f yd from its centre (fire %.1f %.1f, from %.1f %.1f to %.1f %.1f)%s%s",
        me->GetName(), pHeld ? "walks " : "steps", pHeld ? GetLogName(pHeld).c_str() : "", pFire->spellName.c_str(), when,
        distance, pFire->x, pFire->y, me->GetPositionX(), me->GetPositionY(),
        bestX, bestY, m_holdPosition ? ", leaves its spot" : "",
        roleKept ? "" : (m_role == ROLE_HEALER ? ", no spot with all tanks in heal range" :
                         m_role == ROLE_RANGE_DPS ? ", no spot in range of its target" : ""));
    me->GetMotionMaster()->MovePoint(0, bestX, bestY, bestZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
    m_fireDodging = true;
    m_fireDodgeTime = WorldTimer::getMSTime();
    return true;
}

// Ranged damage dealers and healers do not chase (move to range or sight) while enemy ground fire
// is within PB_FIRE_NO_CHASE_RANGE: a chase walked them back into the fire they had just left.
// Nearest live world boss (rank 3) within range of pObj, or nullptr.
static Creature* FindWorldBossNear(WorldObject const* pObj, float range)
{
    std::list<Unit*> units;
    MaNGOS::AnyUnitInObjectRangeCheck check(pObj, range);
    MaNGOS::UnitListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(units, check);
    Cell::VisitAllObjects(pObj, searcher, range);
    Creature* pBest = nullptr;
    for (Unit* pUnit : units)
        if (Creature* pCreature = pUnit->ToCreature())
            if (pCreature->IsAlive() && pCreature->IsWorldBoss() &&
                (!pBest || pObj->GetDistance(pCreature, SizeFactor::None) < pObj->GetDistance(pBest, SizeFactor::None)))
                pBest = pCreature;
    return pBest;
}

#define PB_IDLE_BOSS_KEEP_AWAY 47.0f // 20b: no chasing / pet attacks on targets this close to an idle boss

// 20b: whelps flying around Broodlord's room were chased by bots and pets into his aggro range.
bool PartyBotAI::PetMayAttack(Unit const* pVictim) const
{
    Creature const* pBoss = FindWorldBossNear(pVictim, PB_IDLE_BOSS_KEEP_AWAY);
    return !pBoss || pBoss->IsInCombat() || pBoss == pVictim;
}

bool PartyBotAI::MayChase(Unit* pVictim) const
{
    // 20b: never run after a target near an idle boss (it stays where it is and hits what comes).
    if (pVictim && !PetMayAttack(pVictim))
        return false;
    if ((m_role != ROLE_RANGE_DPS && m_role != ROLE_HEALER) || (!me->IsInCombat() && !m_groupFighting))
        return true;
    std::vector<PartyBotGroundDanger> dangers;
    CollectGroundDangers(dangers);
    return !GetGroundDangerAt(dangers, me->GetPositionX(), me->GetPositionY(), me->GetPositionZ(), PB_FIRE_NO_CHASE_RANGE);
}

// Stay / move here: while the held spot burns (or fire is about to land on it), wait beside it.
bool PartyBotAI::HoldSpotInGroundFire()
{
    std::vector<PartyBotGroundDanger> dangers;
    if (me->IsInCombat() || m_groupFighting)
        CollectGroundDangers(dangers);
    PartyBotGroundDanger const* pFire = dangers.empty() ? nullptr :
        GetGroundDangerAt(dangers, m_holdX, m_holdY, m_holdZ, 0.0f);
    if (pFire)
    {
        if (!m_fireHoldWaitLogged)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Move] %s: waits beside its spot (%s on it, %.0f s)", me->GetName(),
                pFire->spellName.c_str(), pFire->timeLeft / 1000.0f);
            m_fireHoldWaitLogged = true;
        }
        return true;
    }
    if (m_fireHoldWaitLogged)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Move] %s: fire on its spot is gone, returns", me->GetName());
        m_fireHoldWaitLogged = false;
    }
    return false;
}

// Every tick: log entering and leaving enemy ground fire (the area aura is on the bot while inside).
void PartyBotAI::LogGroundFireAura()
{
    Aura const* pFire = nullptr;
    static AuraType const types[] = { SPELL_AURA_PERIODIC_DAMAGE, SPELL_AURA_PERIODIC_DAMAGE_PERCENT, SPELL_AURA_PERIODIC_LEECH };
    for (AuraType const type : types)
    {
        for (Aura const* pAura : me->GetAurasByType(type))
        {
            Unit const* pCaster = pAura->GetCaster();
            if (pAura->IsPersistent() && pCaster && pCaster->IsHostileTo(me))
            {
                pFire = pAura;
                break;
            }
        }
        if (pFire)
            break;
    }

    if (pFire && !m_inFireLogged)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Move] %s: burns in %s (standing in ground fire at %.1f %.1f%s)", me->GetName(),
            pFire->GetSpellProto()->SpellName[0].c_str(), me->GetPositionX(), me->GetPositionY(),
            m_fireDodging ? ", stepping out" : "");
        m_inFireLogged = true;
        m_inFireTime = WorldTimer::getMSTime();
    }
    else if (!pFire && m_inFireLogged)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Move] %s: out of ground fire after %.1f s", me->GetName(),
            WorldTimer::getMSTimeDiffToNow(m_inFireTime) / 1000.0f);
        m_inFireLogged = false;
    }
}

void PartyBotAI::UpdateCCCastOutcome(bool replaced)
{
    if (!m_ccCastSpellId)
        return;

    if (!replaced)
        if (Spell* pSpell = me->GetCurrentSpell(CURRENT_GENERIC_SPELL))
            if (pSpell->m_spellInfo->Id == m_ccCastSpellId && pSpell->getState() != SPELL_STATE_FINISHED)
                return;

    uint32 const spellId = m_ccCastSpellId;
    m_ccCastSpellId = 0;
    SpellEntry const* pSpellEntry = sSpellMgr.GetSpellEntry(spellId);
    std::string const spellName = std::string(pSpellEntry ? pSpellEntry->SpellName[0].c_str() : "CC spell") +
        " (" + m_ccCastSource + ")";
    uint32 const elapsed = WorldTimer::getMSTimeDiffToNow(m_ccCastStart);

    Unit* pTarget = me->GetMap()->GetUnit(m_ccCastTargetGuid);
    if (!pTarget || !pTarget->IsAlive())
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[CC] %s: %s target gone (dead or despawned)", me->GetName(),
            spellName.c_str());
        return;
    }

    std::string const target = GetLogName(pTarget);
    if (pTarget->HasAura(spellId))
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[CC] %s: %s landed on %s", me->GetName(), spellName.c_str(),
            target.c_str());
    else if (elapsed + 100 < m_ccCastTime)
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[CC] %s: %s on %s cancelled after %.1f of %.1f s (moved %.1f yd%s)",
            me->GetName(), spellName.c_str(), target.c_str(), elapsed / 1000.0f, m_ccCastTime / 1000.0f,
            me->GetDistance2d(m_ccCastX, m_ccCastY), replaced ? ", replaced by a new cast" : "");
    else
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[CC] %s: %s on %s did not land (resisted, missed or immune)",
            me->GetName(), spellName.c_str(), target.c_str());
}

// Hold a given spot (comestay: the leader's position; aedm "move here": the clicked ground);
// ReturnToHoldSpot walks there and keeps the bot there like stay. The order wins at once over
// whatever the bot is doing: casts, eating/drinking, attacks and attack orders are dropped.
void PartyBotAI::OrderHoldSpot(uint32 mapId, float x, float y, float z)
{
    BreakCurrentActions();
    ClearOrderedTarget();
    // B11: a move order keeps the pull wait (the bot walks to the spot and still waits).
    if (IsPullWaiting() && !m_pullWaitArmedGuid.IsEmpty())
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: keeps waiting on move order (timer starts when the boss fights)", me->GetName());
    else if (IsPullWaiting())
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: keeps waiting on move order (%.1f s left)", me->GetName(),
            (m_pullWaitDuration - std::min(m_pullWaitDuration, WorldTimer::getMSTimeDiffToNow(m_pullWaitStart))) / 1000.0f);
    if (me->GetVictim())
        me->AttackStop(true);
    m_moveOrderTime = WorldTimer::getMSTime();

    SetFollowMode(PB_FOLLOW_LOOSE);
    SetHoldPosition(true);

    m_holdMapId = mapId;
    m_holdX = x;
    m_holdY = y;
    m_holdZ = z;
}

void PartyBotAI::OrderFollow()
{
    m_orbMt = false;
    m_pullTargetGuids.clear();
    ClearOrderedTarget();
    m_hostilePullGuid.Clear();
    EndPullWait("follow order");
    LeaveRoleSpot("follow order");
    EndCamp("follow order");
    SetHoldPosition(false);
    SetFollowMode(PB_FOLLOW_ARRIVE);
    BreakActionsAndFollowNow();
}

void PartyBotAI::OrderStackedFollow(bool stacked)
{
    ClearOrderedTarget();
    EndPullWait("toggle order");
    SetHoldPosition(false);
    SetFollowMode(stacked ? PB_FOLLOW_STACKED : PB_FOLLOW_LOOSE);
    if (stacked)
        BreakActionsAndFollowNow();
    else
        BreakCurrentActions();
}

// Movement orders win over whatever the bot is doing: stop casting (also channels), eating and
// drinking, and stand up.
void PartyBotAI::BreakCurrentActions()
{
    if (!me->IsAlive() || me->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
        return;

    Spell const* pSpell = me->GetCurrentSpell(CURRENT_GENERIC_SPELL);
    if (!pSpell)
        pSpell = me->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
    if (pSpell)
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: stops casting %s for the order", me->GetName(),
            pSpell->m_spellInfo->SpellName[0].c_str());
    if (IsEating(me) || IsDrinking(me))
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: stops eating/drinking for the order", me->GetName());

    me->InterruptNonMeleeSpells(false);
    StopEatingDrinking(me);
    if (me->GetStandState() != UNIT_STAND_STATE_STAND)
        me->SetStandState(UNIT_STAND_STATE_STAND);
    m_isBuffing = false;
}

// Follow orders: break current actions and start moving to the leader right away (not on the
// next AI update).
void PartyBotAI::BreakActionsAndFollowNow()
{
    if (!me->IsAlive() || me->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
        return;

    BreakCurrentActions();

    if (Player* pLeader = GetPartyLeader())
        if (pLeader->IsInWorld() && me->IsInMap(pLeader))
            StartFollowing(pLeader);
}

static char const* GetPartyBotFollowModeName(PartyBotFollowMode mode)
{
    switch (mode)
    {
        case PB_FOLLOW_ARRIVE:
            return "arrive";
        case PB_FOLLOW_STACKED:
            return "stacked";
        default:
            return "loose";
    }
}

void PartyBotAI::SetFollowMode(PartyBotFollowMode mode)
{
    m_arrivedAtLeader = false;

    if (mode == m_followMode)
        return;

    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Brain] %s: follow mode %s -> %s", me->GetName(),
        GetPartyBotFollowModeName(m_followMode), GetPartyBotFollowModeName(mode));
    m_followMode = mode;

    // Drop the current follow so the next update restarts it with the new distance.
    // Entering "toggle" also drops any chase, so the bot goes straight to the leader.
    MovementGeneratorType const currentMove = me->GetMotionMaster()->GetCurrentMovementGeneratorType();
    if (currentMove == FOLLOW_MOTION_TYPE || (mode == PB_FOLLOW_STACKED && currentMove != IDLE_MOTION_TYPE))
    {
        me->StopMoving();
        me->GetMotionMaster()->Clear(false, true);
        me->GetMotionMaster()->MoveIdle();
    }
}

// "follow": once the bot has stacked on the leader and the leader moves, spread out (loose).
void PartyBotAI::UpdateFollowMode(Player const* pLeader)
{
    if (m_followMode != PB_FOLLOW_ARRIVE)
        return;

    if (!m_arrivedAtLeader)
    {
        if (me->IsWithinDist(pLeader, PB_STACK_DIST, true, SizeFactor::None))
            m_arrivedAtLeader = true;
    }
    else if (pLeader->IsMoving())
        SetFollowMode(PB_FOLLOW_LOOSE);
}

void PartyBotAI::StartFollowing(Player* pLeader)
{
    if (m_followMode == PB_FOLLOW_LOOSE)
        me->GetMotionMaster()->MoveFollow(pLeader, urand(PB_MIN_FOLLOW_DIST, PB_MAX_FOLLOW_DIST), frand(PB_MIN_FOLLOW_ANGLE, PB_MAX_FOLLOW_ANGLE));
    else
        me->GetMotionMaster()->MoveFollow(pLeader, 0.0f, 0.0f, true);
}

// Checked every world tick for every bot: when standing, always face the hostile target it is
// attacking or casting at (like a mob turns to its target), if it is in line of sight.
void PartyBotAI::FaceCombatTarget()
{
    if (!me->IsAlive() || me->IsMoving() || me->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
        return;

    Unit* pTarget = me->GetVictim();
    if (Spell* pSpell = me->GetCurrentSpell(CURRENT_GENERIC_SPELL))
        // 25: by GUID: the raw target pointer dangles once the target left the map (a Razorgore add despawns
        // the moment it dies; reading it crashed the server 2026-11-15 12:43).
        if (Unit* pSpellTarget = me->GetMap()->GetUnit(pSpell->m_targets.getUnitTargetGuid()))
            if (pSpellTarget != me && me->IsHostileTo(pSpellTarget))
                pTarget = pSpellTarget;

    if (!pTarget || pTarget == me || !pTarget->IsAlive() || !pTarget->IsInMap(me))
        return;

    if (!me->HasInArc(pTarget, M_PI_F / 3) && me->IsWithinLOSInMap(pTarget))
        me->SetFacingToObject(pTarget);
}

// Checked every world tick (toggle: always; other follow modes: out of combat). When the leader
// starts moving, drop any cast that would keep the bot in place and run the full AI on the next
// tick so it follows at once.
void PartyBotAI::ReactToLeaderMovement()
{
    Player* pLeader = GetPartyLeader();
    bool const leaderMoving = pLeader && pLeader->IsInWorld() && pLeader->IsMoving();
    bool const startedMoving = leaderMoving && !m_leaderWasMoving;
    m_leaderWasMoving = leaderMoving;

    // Not while paused (an active pause keeps the update timer longer than one interval) or
    // waiting for a pull timer.
    // Not while disarming devices or pulling from the pull spot either (the leader moving must not
    // cancel a Disarm Trap cast or the hunter's walk).
    if (!startedMoving || !me->IsAlive() || m_updateTimer.GetExpiry() > GetUpdateInterval() || IsPullWaiting() ||
        !m_rangedPullGuid.IsEmpty() || HasDeviceJob() || HasSpotPull())
        return;

    if (Spell* pSpell = me->GetCurrentSpell(CURRENT_GENERIC_SPELL))
        if (pSpell->getState() == SPELL_STATE_PREPARING)
            me->InterruptSpell(CURRENT_GENERIC_SPELL);

    if (me->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
        me->InterruptSpell(CURRENT_CHANNELED_SPELL);

    WakeUp();
}

// Mage, out of combat: carries the mana gem of its highest Conjure Mana spell (free, no cast).
void PartyBotAI::KeepManaGem()
{
    if (me->GetClass() != CLASS_MAGE)
        return;
    SpellEntry const* pSpellEntry = GetBestCreateItemSpell("Conjure Mana");
    if (!pSpellEntry)
        return;
    uint32 const itemId = GetCreatedItemId(pSpellEntry);
    if (me->HasItemCount(itemId, 1))
        return;
    AddItemToInventory(itemId);
    if (ItemPrototype const* pProto = sObjectMgr.GetItemPrototype(itemId))
        if (me->HasItemCount(itemId, 1))
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: gets %s", me->GetName(), pProto->Name1);
}

// Mage, in combat: uses its mana gem once the missing mana is at least the gem's best restore
// (nothing wasted). Shares the 2 min cooldown with healthstones.
bool PartyBotAI::UseManaGem()
{
    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
    {
        Item* pItem = me->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        if (!pItem || strncmp(pItem->GetProto()->Name1, "Mana ", 5) != 0)
            continue;
        uint32 const spellId = pItem->GetProto()->Spells[0].SpellId;
        SpellEntry const* pSpellEntry = spellId ? sSpellMgr.GetSpellEntry(spellId) : nullptr;
        int32 const restore = pSpellEntry ? GetMaxManaRestore(pSpellEntry) : 0;
        if (!restore)
            continue;
        if (int32(me->GetMaxPower(POWER_MANA) - me->GetPower(POWER_MANA)) < restore ||
            !me->IsSpellReady(pSpellEntry, pItem->GetProto()))
            return false;
        float const manaPct = me->GetPowerPercent(POWER_MANA);
        std::string const name = pItem->GetProto()->Name1;
        if (UseItemEffect(pItem))
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: uses %s (mana %.0f%%)", me->GetName(),
                name.c_str(), manaPct);
            return true;
        }
        return false;
    }
    return false;
}

// Task 16c survival layer: every AI update after the death check, before the auto-shot and
// channel returns. Order: running bandage (stop rules), healing potion, mana (gem, potion),
// new bandage. Never two at once: nothing is used while a spell is cast or channeled.
bool PartyBotAI::UpdateSurvival()
{
    if (m_bandageSpellId)
    {
        Spell const* pChannel = me->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
        if (pChannel && pChannel->m_spellInfo->Id == m_bandageSpellId)
        {
            char const* stop = nullptr;
            if (me->GetHealth() >= me->GetMaxHealth())
                stop = "full health";
            else if (HasPendingCCMark())
                stop = "own CC mark needs crowd control";
            else if (m_holdPosition && !IsOnHoldSpot())
                stop = "off the hold spot";

            if (!stop)
                return true;

            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: stops bandaging (%s, health %.0f%%)",
                me->GetName(), stop, me->GetHealthPercent());
            me->InterruptSpell(CURRENT_CHANNELED_SPELL);
        }
        else // finished, or broken by the core (damage, moving, item use)
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: bandage over (health %.0f%%)",
                me->GetName(), me->GetHealthPercent());
        EndBandage();
    }

    if (!me->IsInCombat() || IsInDuel() || me->IsNonMeleeSpellCasted(false, false, true))
        return false;

    // Healing potion: warriors, rogues and tanks only, while hit and low.
    if (!me->GetAttackers().empty() && me->GetHealthPercent() < PB_POTION_HEALTH_PCT &&
       (me->GetClass() == CLASS_WARRIOR || me->GetClass() == CLASS_ROGUE || m_role == ROLE_TANK))
    {
        if (uint32 const itemId = GetBestSupplyRank(PB_HEALING_POTIONS, me->GetLevel()))
        {
            if (UseSupplyItem(itemId, "low health while attacked"))
            {
                return true;
            }
        }
    }

    // 23 (user 2026-11-15): a warlock in the raid = every member carries a Major Healthstone; used below
    // PB_POTION_HEALTH_PCT by anyone (Fire Nova hits nobody "attacked"), before a healing potion.
    if (me->GetHealthPercent() < PB_POTION_HEALTH_PCT && !IsDoomedToDie(me) && IsWarlockInGroup() &&
        UseSupplyItem(PB_ITEM_HEALTHSTONE, "low health, healthstone of the raid's warlock"))
    {
        return true;
    }

    // 23: Greater Fire Protection Potion in a boss fight when the consumables are on (its shield gone).
    // 28 stage 4: with a burst line, tanks keep it for the burst (UpdateBurstPrep; Flame Buffet ate it in seconds).
    if (GetConsumeMode(m_leaderGuid, me->GetMapId()) != PB_CONSUMES_OFF && !me->HasAura(PB_SPELL_FIRE_PROTECTION) &&
        HasActiveBossProfile(m_leaderGuid) && !(m_role == ROLE_TANK && HasBossBurst(m_leaderGuid)) &&
        UseSupplyItem(PB_ITEM_FIRE_PROTECTION, "boss fight, fire shield"))
    {
        return true;
    }

    // Mana users: the mage's own gem first, then a mana potion. Not in Bear/Cat Form (rage/energy:
    // mana is useless there and the potion cooldown would block a healing potion).
    if (me->GetPowerType() == POWER_MANA &&
       ((me->GetClass() == CLASS_MAGE && UseManaGem()) || UseManaPotion()))
    {
        return true;
    }

    char const* why = "";
    if (ShouldBandage(why) && StartBandage(why))
    {
        return true;
    }

    return false;
}

// 2026-11-17: the count of an assignment list (cure .. supply) that fits this bot: its tank slot (mt, ot1), class number
// (hunter1), role number (healer3), class (hunter), then role (tank, healer, dps). 0 = none.
uint8 PartyBotAI::GetSupplyFor(std::vector<std::pair<std::string, uint8>> const& list) const
{
    static char const* const classNames[] = { "", "warrior", "paladin", "hunter", "rogue", "priest", "", "shaman", "mage", "warlock", "", "druid" };
    std::string const className = me->GetClass() < 12 ? classNames[me->GetClass()] : "";
    std::string const role = m_role == ROLE_TANK ? "tank" : m_role == ROLE_HEALER ? "healer" : "dps";
    for (std::string const& key : { GetNumberName(), GetClassNumberName(), className, role })
        for (auto const& entry : list)
            if (!key.empty() && entry.first == key)
                return entry.second;
    return 0;
}

// 2026-11-17 (user Chromaggus: "Hourglass Sand used at once on Bronze, only by bots that have it in their bags"; plan line
// cure <item> <aura> .. [min <n>] [after <s>]): a bot with the item in its bags (never added) uses it when it has at least
// <min> of the auras, the oldest of them for at least <after> s. Item cooldowns (potions: shared) are respected.
bool PartyBotAI::UpdatePlanCures()
{
    PartyBotPlanExtras const extras = GetBossExtras(m_leaderGuid);
    if (extras.cures.empty() || !me->IsAlive())
    {
        m_cureAuraSinceMs.clear();
        return false;
    }
    uint32 const now = WorldTimer::getMSTime();
    // 2026-11-17 (user Chromaggus: "where are the Hourglass Sands? did you not even give them"): cure ... supply <n>: out of a
    // fight every bot is topped up to <n> of the item.
    if (!me->IsInCombat())
        for (auto const& cure : extras.cures)
        {
            uint8 const want = cure.supplyFor.empty() ? cure.supply : GetSupplyFor(cure.supplyFor);
            uint32 const have = me->GetItemCount(cure.item);
            if (want && have < want && AddItemToInventory(cure.item, want - have))
                if (ItemPrototype const* pProto = sObjectMgr.GetItemPrototype(cure.item))
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: gets %u %s (plan cure supply)", me->GetName(),
                        want - have, pProto->Name1);
        }
    for (auto const& cure : extras.cures)
        for (uint32 aura : cure.auras)
        {
            if (me->HasAura(aura))
                m_cureAuraSinceMs.emplace(aura, now);
            else
                m_cureAuraSinceMs.erase(aura);
        }
    if (me->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
        return false;
    // 2026-11-17 (user: "tanks and hunters at once; healers at once unless mid-cast on a tank below 50%").
    bool healingLowTank = false;
    if (Spell const* pCurrent = me->GetCurrentSpell(CURRENT_GENERIC_SPELL))
        if (Unit const* pTarget = pCurrent->m_targets.getUnitTarget())
            healingLowTank = m_role == ROLE_HEALER && GetSlotOf(GetTankSlots(), pTarget) != PB_TANK_SLOT_NONE && pTarget->GetHealthPercent() < 50.0f;
    if (healingLowTank)
        return false;
    for (auto const& cure : extras.cures)
    {
        uint32 count = 0, oldestMs = 0;
        std::string names;
        for (uint32 aura : cure.auras)
        {
            auto const itr = m_cureAuraSinceMs.find(aura);
            if (itr == m_cureAuraSinceMs.end())
                continue;
            ++count;
            oldestMs = std::max(oldestMs, WorldTimer::getMSTimeDiff(itr->second, now));
            if (SpellEntry const* pAura = sSpellMgr.GetSpellEntry(aura))
                names += (names.empty() ? "" : ", ") + pAura->SpellName[0];
        }
        if (count < cure.minAuras || oldestMs < cure.afterSeconds * IN_MILLISECONDS)
            continue;
        Item* pItem = FindInventoryItem(me, cure.item);
        ItemPrototype const* pProto = sObjectMgr.GetItemPrototype(cure.item);
        SpellEntry const* pSpell = pProto ? sSpellMgr.GetSpellEntry(pProto->Spells[0].SpellId) : nullptr;
        if (!pItem || !pSpell || !me->IsSpellReady(pSpell, pProto))
            continue;
        if (me->IsNonMeleeSpellCasted(false))
            me->InterruptNonMeleeSpells(false);
        if (UseItemEffect(pItem))
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Cure] %s: uses %s on %s (%.1f s on)", me->GetName(), pProto->Name1, names.c_str(),
                oldestMs / 1000.0f);
            return true;
        }
    }
    return false;
}

bool PartyBotAI::UseSupplyItem(uint32 itemId, char const* why)
{
    ItemPrototype const* pProto = sObjectMgr.GetItemPrototype(itemId);
    SpellEntry const* pSpellEntry = pProto ? sSpellMgr.GetSpellEntry(pProto->Spells[0].SpellId) : nullptr;
    // Cooldown first (potions share 2 min on the bot): no item is added while it runs.
    if (!pSpellEntry || !me->IsSpellReady(pSpellEntry, pProto))
        return false;

    Item* pItem = FindInventoryItem(me, itemId);
    bool const added = !pItem;
    if (added)
    {
        if (!AddItemToInventory(itemId) || !(pItem = FindInventoryItem(me, itemId)))
        {
            if (!m_supplyBagFullLogged)
            {
                m_supplyBagFullLogged = true;
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: bags full, no %s (%s)", me->GetName(),
                    pProto->Name1, why);
            }
            return false;
        }
    }

    float const healthPct = me->GetHealthPercent();
    float const manaPct = me->GetMaxPower(POWER_MANA) ? me->GetPowerPercent(POWER_MANA) : 0.0f;
    if (UseItemEffect(pItem)) // the item may be gone now (used up)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: uses %s (%s, health %.0f%%, mana %.0f%%)",
            me->GetName(), pProto->Name1, why, healthPct, manaPct);
        return true;
    }

    if (added)
        me->DestroyItemCount(itemId, 1, true);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: could not use %s (%s)%s", me->GetName(),
        pProto->Name1, why, added ? ", added item removed" : "");
    return false;
}

static std::map<ObjectGuid, uint8> s_consumeModes;

void PartyBotAI::SetConsumeMode(ObjectGuid leaderGuid, uint8 mode)
{
    s_consumeModes[leaderGuid] = mode;
}

// auto (no order given) = full in Blackwing Lair (map 469) only (user: not MC or Onyxia).
uint8 PartyBotAI::GetConsumeMode(ObjectGuid leaderGuid, uint32 mapId)
{
    auto const itr = s_consumeModes.find(leaderGuid);
    uint8 const mode = itr == s_consumeModes.end() ? PB_CONSUMES_AUTO : itr->second;
    if (mode != PB_CONSUMES_AUTO)
        return mode;
    return mapId == 469 ? PB_CONSUMES_FULL : PB_CONSUMES_OFF;
}

// Flask (Titans: tanks + melee; Distilled Wisdom: hunters, casters, healers), used by UpdateConsumes; a buff
// already on is skipped. User rules 2026-11-16: no elixirs (stat buffs); flasks and patch 1.6 potions only.
void PartyBotAI::QueueConsumes(char const* why)
{
    uint8 const mode = GetConsumeMode(m_leaderGuid, me->GetMapId());
    m_consumeQueue.clear();
    if (mode == PB_CONSUMES_OFF || me->GetLevel() < 50)
        return;
    bool const titans = m_role == ROLE_TANK || m_role == ROLE_MELEE_DPS;
    if (mode == PB_CONSUMES_FULL)
        m_consumeQueue.push_back(titans ? PB_ITEM_FLASK_TITANS : PB_ITEM_FLASK_WISDOM);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: consumables %s (%s): %u to use", me->GetName(),
        mode == PB_CONSUMES_FULL ? "with flask" : "without flask", why, uint32(m_consumeQueue.size()));
}

// Consumables off: flask and protection potion buffs removed.
void PartyBotAI::RemoveConsumes()
{
    m_consumeQueue.clear();
    for (uint32 itemId : { PB_ITEM_FLASK_TITANS, PB_ITEM_FLASK_WISDOM, PB_ITEM_FIRE_PROTECTION, PB_ITEM_SHADOW_PROTECTION })
        if (ItemPrototype const* pProto = sObjectMgr.GetItemPrototype(itemId))
            me->RemoveAurasDueToSpell(pProto->Spells[0].SpellId);
}

// One queued consumable per update (not while casting); true when one was used.
bool PartyBotAI::UpdateConsumes()
{
    if (m_consumeQueue.empty() || me->IsNonMeleeSpellCasted(false, false, true))
        return false;
    uint32 const itemId = m_consumeQueue.front();
    ItemPrototype const* pProto = sObjectMgr.GetItemPrototype(itemId);
    if (!pProto || me->HasAura(pProto->Spells[0].SpellId))
    {
        m_consumeQueue.erase(m_consumeQueue.begin());
        return false;
    }
    if (!UseSupplyItem(itemId, "raid consumables"))
        return false; // shared cooldown: next update
    m_consumeQueue.erase(m_consumeQueue.begin());
    return true;
}

bool PartyBotAI::IsWarlockInGroup() const
{
    if (Group* pGroup = me->GetGroup())
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player const* pMember = itr->getSource())
                if (pMember->GetClass() == CLASS_WARLOCK)
                    return true;
    return me->GetClass() == CLASS_WARLOCK;
}

// Mana potion of the bot's level at PB_MANA_POTION_PCT or less (user 2026-11-11: early, so the
// 2 min cooldown runs before the bot is out of mana).
bool PartyBotAI::UseManaPotion()
{
    uint32 const itemId = GetBestSupplyRank(PB_MANA_POTIONS, me->GetLevel());
    if (!itemId || me->GetPowerPercent(POWER_MANA) > PB_MANA_POTION_PCT)
        return false;

    return UseSupplyItem(itemId, "mana");
}

// Bandage rules (in combat, checked by UpdateSurvival): nobody attacks the bot, no Recently
// Bandaged, no pull wait, on its spot when holding one, own CC marks handled; then by role.
bool PartyBotAI::ShouldBandage(char const*& why) const
{
    if (!me->GetAttackers().empty() || me->HasAura(PB_SPELL_RECENTLY_BANDAGED) || IsPullWaiting() ||
       (m_holdPosition && !IsOnHoldSpot()) || HasPendingCCMark())
        return false;

    // 23: not while taking area damage (22:50 Vael test: Fire Nova broke every bandage at once).
    if (m_lastDamageTime && WorldTimer::getMSTimeDiffToNow(m_lastDamageTime) < PB_BANDAGE_NO_DAMAGE_MS)
        return false;

    // Toggle: the bot moves with the leader, a bandage would break at once.
    if (!m_holdPosition && m_followMode == PB_FOLLOW_STACKED)
        if (Player const* pLeader = GetPartyLeader())
            if (pLeader->IsMoving())
                return false;

    float const healthPct = me->GetHealthPercent();
    switch (m_role)
    {
        case ROLE_TANK:
            // Not while anything still fights the group (it may need the tank any second).
            if (me->GetVictim() || healthPct >= PB_BANDAGE_HEALTH_PCT || SelectPartyAttackTarget())
                return false;
            why = "tank, no target";
            return true;
        case ROLE_HEALER:
        {
            if (healthPct >= PB_HEALER_BANDAGE_HEALTH_PCT)
                return false;
            uint32 cheapestHeal = UINT32_MAX;
            for (auto const& pSpellEntry : m_spellListDirectHeal)
                cheapestHeal = std::min(cheapestHeal, Spell::CalculatePowerCost(pSpellEntry, me, nullptr, nullptr, false));
            for (auto const& pSpellEntry : m_spellListPeriodicHeal)
                cheapestHeal = std::min(cheapestHeal, Spell::CalculatePowerCost(pSpellEntry, me, nullptr, nullptr, false));
            if (cheapestHeal != UINT32_MAX && me->GetPower(POWER_MANA) >= cheapestHeal)
                return false;
            why = "healer without mana for a heal";
            return true;
        }
        default:
            if (healthPct >= PB_BANDAGE_HEALTH_PCT)
                return false;
            why = "low health, not attacked";
            return true;
    }
}

// Best bandage for the First Aid skill, used on the bot itself. Standing still first; melee and
// auto shot stop (own attacks break it), the target is attacked again afterwards.
bool PartyBotAI::StartBandage(char const* why)
{
    uint32 const itemId = GetBestSupplyRank(PB_BANDAGES, me->GetSkillValuePure(SKILL_FIRST_AID));
    ItemPrototype const* pProto = itemId ? sObjectMgr.GetItemPrototype(itemId) : nullptr;
    if (!pProto)
        return false;

    if (me->IsMoving() || me->GetMotionMaster()->GetCurrentMovementGeneratorType() != IDLE_MOTION_TYPE)
    {
        me->StopMoving();
        me->GetMotionMaster()->Clear(false, true);
        me->GetMotionMaster()->MoveIdle();
    }

    Unit* pVictim = me->GetVictim();
    if (!UseSupplyItem(itemId, why))
        return false;

    m_bandageSpellId = pProto->Spells[0].SpellId;
    m_bandageTargetGuid = pVictim ? pVictim->GetObjectGuid() : ObjectGuid();
    if (pVictim)
        me->AttackStop();
    if (me->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
        me->InterruptSpell(CURRENT_AUTOREPEAT_SPELL, true);
    return true;
}

void PartyBotAI::EndBandage()
{
    m_bandageSpellId = 0;
    ObjectGuid const targetGuid = m_bandageTargetGuid;
    m_bandageTargetGuid.Clear();
    if (targetGuid.IsEmpty() || !me->IsAlive() || me->GetVictim())
        return;

    Unit* pTarget = me->GetMap()->GetUnit(targetGuid);
    if (pTarget && IsValidHostileTarget(pTarget) && !IsForbiddenTarget(pTarget) && AttackStart(pTarget))
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: attacks %s again after bandaging", me->GetName(),
            GetLogName(pTarget).c_str());
}

bool PartyBotAI::IsOnHoldSpot() const
{
    return me->GetMapId() == m_holdMapId &&
           me->GetDistance(m_holdX, m_holdY, m_holdZ, SizeFactor::None) <= PB_HOLD_SPOT_TOLERANCE;
}

// First Aid: the spell ranks up to the skill, skill = level x 5 (max 300). Never lowered.
// (UpdateSkillsToMaxSkillsForLevel skips professions.)
void PartyBotAI::UpdateFirstAid()
{
    uint16 const skill = uint16(std::min<uint32>(me->GetLevel() * 5, 300));
    uint16 const maxSkill = ((skill + PB_FIRST_AID_RANK_SKILL - 1) / PB_FIRST_AID_RANK_SKILL) * PB_FIRST_AID_RANK_SKILL;
    for (uint32 i = 0; i < 4 && PB_FIRST_AID_RANK_SKILL * i < maxSkill; ++i)
        if (!me->HasSpell(PB_FIRST_AID_SPELLS[i]))
            me->LearnSpell(PB_FIRST_AID_SPELLS[i], false);

    uint16 const oldSkill = me->GetSkillValuePure(SKILL_FIRST_AID);
    uint16 const oldMax = me->GetSkillMaxPure(SKILL_FIRST_AID);
    if (oldSkill >= skill && oldMax >= maxSkill)
        return;

    uint16 const newSkill = std::max(oldSkill, skill);
    me->SetSkill(SKILL_FIRST_AID, newSkill, std::max(oldMax, maxSkill));
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: First Aid %u -> %u/%u (bandage %u)", me->GetName(),
        oldSkill, me->GetSkillValuePure(SKILL_FIRST_AID), me->GetSkillMaxPure(SKILL_FIRST_AID),
        GetBestSupplyRank(PB_BANDAGES, newSkill));
}

// Bottomless Bag in every empty bag slot; existing bags stay. Hunters keep one slot free (quiver).
void PartyBotAI::FillEmptyBagSlots()
{
    std::vector<uint8> emptySlots;
    for (uint8 slot = INVENTORY_SLOT_BAG_START; slot < INVENTORY_SLOT_BAG_END; ++slot)
        if (!me->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            emptySlots.push_back(slot);
    if (me->GetClass() == CLASS_HUNTER && !emptySlots.empty())
        emptySlots.pop_back();

    uint32 added = 0;
    for (uint8 slot : emptySlots)
    {
        uint16 dest;
        if (me->CanEquipNewItem(slot, dest, PB_ITEM_BOTTOMLESS_BAG, false) != EQUIP_ERR_OK ||
            !me->EquipNewItem(dest, PB_ITEM_BOTTOMLESS_BAG, true))
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: cannot equip Bottomless Bag in bag slot %u",
                me->GetName(), slot);
            break;
        }
        ++added;
    }
    if (added)
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: gets %u Bottomless Bag(s)", me->GetName(), added);
}

void PartyBotAI::RepairGear(char const* why)
{
    me->DurabilityRepairAll(false, 0.0f);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: gear repaired (%s)", me->GetName(), why);
}

// Checked every world tick unless on stay: following the leader beats eating/drinking, so a
// sitting bot stands up the moment the leader moves (and follows on the next tick).
void PartyBotAI::StandUpToFollow()
{
    bool const isEating = IsEating(me);
    bool const isDrinking = IsDrinking(me);
    if (!isEating && !isDrinking)
        return;

    // Not while paused (an active pause keeps the update timer longer than one interval) or
    // waiting for a pull timer.
    if (m_updateTimer.GetExpiry() > GetUpdateInterval() || IsPullWaiting())
        return;

    Player* pLeader = GetPartyLeader();
    if (!pLeader || !pLeader->IsInWorld() || !pLeader->IsMoving())
        return;

    StopEatingDrinking(me);
    if (me->GetStandState() != UNIT_STAND_STATE_STAND)
        me->SetStandState(UNIT_STAND_STATE_STAND);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Brain] %s: stops %s to follow", me->GetName(),
        isDrinking ? (isEating ? "eating and drinking" : "drinking") : "eating");
    WakeUp();
}

void PartyBotAI::SetHoldPosition(bool hold)
{
    m_holdPosition = hold;
    m_returningToHoldSpot = false;
    // Any new stay / move order or release replaces a 20b role spot (GoToRoleSpot sets it afterwards).
    m_roleSpotName.clear();
    m_homeSpot = false;
    m_roleSpotLeash = false;
    m_leashSteppedOut = false;
    m_otDelayBossGuid.Clear();
    m_grabBossGuid.Clear();
    m_hostilePullGuid.Clear();

    if (hold)
    {
        me->StopMoving();
        me->GetMotionMaster()->Clear(false, true);
        me->GetMotionMaster()->MoveIdle();
        SetHoldSpotHere();
    }
}

// Run the AI on the next world tick. An active pause (timer longer than one interval) is kept.
void PartyBotAI::WakeUp()
{
    if (m_updateTimer.GetExpiry() <= GetUpdateInterval())
        m_updateTimer.Reset(0);
}

void PartyBotAI::SetHoldSpotHere()
{
    m_holdMapId = me->GetMapId();
    m_holdX = me->GetPositionX();
    m_holdY = me->GetPositionY();
    m_holdZ = me->GetPositionZ();
}

// Returns true while the bot is walking back to its held spot.
bool PartyBotAI::ReturnToHoldSpot()
{
    // F6: the spot burns (or fire is about to land on it): wait beside it.
    if (HoldSpotInGroundFire())
        return false;

    if (me->GetMapId() != m_holdMapId)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Brain] %s: left the map of its spot, holding here", me->GetName());
        m_returningToHoldSpot = false;
        SetHoldSpotHere();
        return false;
    }

    float const distance = me->GetDistance(m_holdX, m_holdY, m_holdZ, SizeFactor::None);
    // 20b melee leash: off the spot while its target stays near the spot (UpdateMeleeLeash steps out).
    if (distance > PB_HOLD_SPOT_TOLERANCE && IsLeashTargetNear())
    {
        m_returningToHoldSpot = false;
        return false;
    }
    if (distance <= PB_HOLD_SPOT_TOLERANCE)
    {
        m_moveOrderTime = 0;
        if (m_returningToHoldSpot)
        {
            if (m_roleSpotName.empty())
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Brain] %s: back on spot", me->GetName());
            else
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: on spot %s (%.1f yd off)", me->GetName(),
                    m_roleSpotName.c_str(), distance);
            m_returningToHoldSpot = false;
            m_leashSteppedOut = false;
        }
        return false;
    }

    if (!m_returningToHoldSpot)
    {
        if (m_moveOrderTime)
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Brain] %s: %.1f yd from spot, moving there (%u ms after the order)",
                me->GetName(), distance, WorldTimer::getMSTimeDiffToNow(m_moveOrderTime));
        else
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Brain] %s: %.1f yd from spot, moving there", me->GetName(), distance);
        m_moveOrderTime = 0;
        m_returningToHoldSpot = true;
        m_returnBestDistance = distance;
        m_returnProgressTime = WorldTimer::getMSTime();
    }
    else if (distance < m_returnBestDistance - 1.0f)
    {
        m_returnBestDistance = distance;
        m_returnProgressTime = WorldTimer::getMSTime();
    }
    else if (WorldTimer::getMSTimeDiffToNow(m_returnProgressTime) > PB_HOLD_NO_PROGRESS_TIMEOUT)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Brain] %s: cannot reach spot (%.1f yd away), holding here", me->GetName(), distance);
        m_returningToHoldSpot = false;
        me->StopMoving();
        me->GetMotionMaster()->Clear(false, true);
        me->GetMotionMaster()->MoveIdle();
        SetHoldSpotHere();
        return false;
    }

    if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() != POINT_MOTION_TYPE)
    {
        me->GetMotionMaster()->MovePoint(0, m_holdX, m_holdY, m_holdZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
    }

    return true;
}

void PartyBotAI::UpdateOutOfCombatAI()
{
    if (!IsInDuel())
    {
        if (m_resurrectionSpell)
            if (Player* pTarget = SelectResurrectionTarget())
                if (CanTryToCastSpell(pTarget, m_resurrectionSpell))
                    if (DoCastSpell(pTarget, m_resurrectionSpell) == SPELL_CAST_OK)
                        return;

        if (m_role != ROLE_TANK && (me->GetVictim() || IsHealerCCActive()) && !HealsBeforeCC() &&
            CrowdControlMarkedTargets())
            return;
    }

    if (CheckForDispelTargets())
        return;

    // 2026-11-17 (user Chromaggus: "felhunters Devour Magic"; plan line dispel): a warlock that knows Summon Felhunter brings
    // the felhunter (its demon is otherwise random), out of a fight.
    if (me->GetClass() == CLASS_WARLOCK && me->HasSpell(PB_SPELL_SUMMON_FELHUNTER) && !GetBossExtras(m_leaderGuid).dispelOrder.empty())
    {
        Pet* pPet = me->GetPet();
        if (pPet && pPet->GetEntry() != PB_NPC_FELHUNTER)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pet] %s: dismisses %s for the felhunter (plan dispel line)", me->GetName(), pPet->GetName());
            me->RemovePet(PET_SAVE_NOT_IN_SLOT);
        }
        if (!me->GetPet() && !me->GetPetGuid() && !me->GetCharmGuid() && !m_petDismissedForFight)
        {
            me->CastSpell(me, PB_SPELL_SUMMON_FELHUNTER, true);
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pet] %s: summons the felhunter (Devour Magic)", me->GetName());
            return;
        }
    }

    switch (me->GetClass())
    {
        case CLASS_PALADIN:
            UpdateOutOfCombatAI_Paladin();
            break;
        case CLASS_SHAMAN:
            UpdateOutOfCombatAI_Shaman();
            break;
        case CLASS_HUNTER:
            UpdateOutOfCombatAI_Hunter();
            break;
        case CLASS_MAGE:
            UpdateOutOfCombatAI_Mage();
            break;
        case CLASS_PRIEST:
            UpdateOutOfCombatAI_Priest();
            break;
        case CLASS_WARLOCK:
            UpdateOutOfCombatAI_Warlock();
            break;
        case CLASS_WARRIOR:
            UpdateOutOfCombatAI_Warrior();
            break;
        case CLASS_ROGUE:
            UpdateOutOfCombatAI_Rogue();
            break;
        case CLASS_DRUID:
            UpdateOutOfCombatAI_Druid();
            break;
    }
}

// The highest-level premade spec of the bot's class and role (the level 60 PvE specs).
PlayerPremadeSpecTemplate const* PartyBotAI::GetRoleSpec() const
{
    PlayerPremadeSpecTemplate const* pSpec = nullptr;
    for (auto const& itr : sObjectMgr.GetPlayerPremadeSpecTemplates())
    {
        if (itr.second.requiredClass == me->GetClass() && itr.second.role == m_role &&
           (!pSpec || itr.second.level > pSpec->level))
            pSpec = &itr.second;
    }
    return pSpec;
}

// Ranks of a talent the bot has learned (0 = none).
static uint32 GetLearnedTalentRanks(Player const* pPlayer, TalentEntry const* pTalent)
{
    for (int32 rank = MAX_TALENT_RANK - 1; rank >= 0; --rank)
        if (pTalent->RankID[rank] && pPlayer->HasSpell(pTalent->RankID[rank]))
            return rank + 1;
    return 0;
}

// Spends free talent points on the spec. A spec spell that is a higher trainer rank of a
// talent (e.g. Bloodthirst rank 4) counts as rank 1 of that talent. Each point goes to the
// spec's main tree (most ranks) first, deepest talent the talent rules allow first, then to
// the other trees, so key talents arrive as soon as their tier opens.
void PartyBotAI::LearnRoleSpecTalents(PlayerPremadeSpecTemplate const& spec)
{
    struct SpecTalent
    {
        TalentEntry const* talent;
        uint32 ranks; // ranks the spec wants
    };
    std::vector<SpecTalent> talents;
    std::map<uint32, uint32> ranksPerTab;

    for (uint32 spellId : spec.spells)
    {
        TalentSpellPos const* pPos = GetTalentSpellPos(spellId);
        if (!pPos)
        {
            uint32 const firstRankId = sSpellMgr.GetFirstSpellInChain(spellId);
            if (firstRankId && firstRankId != spellId)
                pPos = GetTalentSpellPos(firstRankId);
        }
        if (!pPos)
            continue; // not a talent (trainer spell)

        TalentEntry const* pTalent = sTalentStore.LookupEntry(pPos->talent_id);
        if (!pTalent)
            continue;

        // A trainer rank maps to rank 1 of its talent; keep the highest rank per talent.
        uint32 const ranks = (GetTalentSpellPos(spellId) ? pPos->rank : 0) + 1;
        auto itr = std::find_if(talents.begin(), talents.end(),
            [pTalent](SpecTalent const& st) { return st.talent == pTalent; });
        if (itr == talents.end())
        {
            talents.push_back({ pTalent, ranks });
            ranksPerTab[pTalent->TalentTab] += ranks;
        }
        else if (ranks > itr->ranks)
        {
            ranksPerTab[pTalent->TalentTab] += ranks - itr->ranks;
            itr->ranks = ranks;
        }
    }

    uint32 mainTab = 0;
    uint32 mainRanks = 0;
    for (auto const& itr : ranksPerTab)
    {
        if (itr.second > mainRanks)
        {
            mainTab = itr.first;
            mainRanks = itr.second;
        }
    }

    // Main tree first, then deepest tier first; spec order otherwise.
    std::stable_sort(talents.begin(), talents.end(), [mainTab](SpecTalent const& a, SpecTalent const& b)
    {
        bool const aMain = a.talent->TalentTab == mainTab;
        bool const bMain = b.talent->TalentTab == mainTab;
        if (aMain != bMain)
            return aMain;
        return a.talent->Row > b.talent->Row;
    });

    std::vector<std::pair<TalentEntry const*, uint32>> learned; // talent, ranks after this call (learn order)
    while (me->GetFreeTalentPoints())
    {
        bool learnedOne = false;
        for (SpecTalent const& st : talents)
        {
            uint32 const current = GetLearnedTalentRanks(me, st.talent);
            if (current >= st.ranks)
                continue;

            if (me->LearnTalent(st.talent->TalentID, current))
            {
                auto itr = std::find_if(learned.begin(), learned.end(),
                    [&st](std::pair<TalentEntry const*, uint32> const& l) { return l.first == st.talent; });
                if (itr == learned.end())
                    learned.emplace_back(st.talent, current + 1);
                else
                    itr->second = current + 1;
                learnedOne = true;
                break;
            }
        }
        if (!learnedOne)
            break;
    }

    if (learned.empty())
        return;

    std::string list;
    for (auto const& itr : learned)
    {
        uint32 maxRanks = 0;
        while (maxRanks < MAX_TALENT_RANK && itr.first->RankID[maxRanks])
            ++maxRanks;
        SpellEntry const* pSpellEntry = sSpellMgr.GetSpellEntry(itr.first->RankID[0]);
        if (!list.empty())
            list += ", ";
        list += (pSpellEntry ? pSpellEntry->SpellName[0] : std::to_string(itr.first->TalentID)) +
            " " + std::to_string(itr.second) + "/" + std::to_string(maxRanks);
    }
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Talent] %s: level %u, spec %s: %s",
        me->GetName(), me->GetLevel(), spec.name.c_str(), list.c_str());
}

// Talents of the role's spec, then class quest spells, then trainer spells up to the current level
// (in this order: higher ranks need rank 1, e.g. Bloodthirst needs the talent, Dire Bear Form the
// quest Bear Form). resetTalents starts the talents over (new bot, respec). Points the spec
// cannot use stay unspent and are logged.
void PartyBotAI::LearnSpellsAndTalentsForLevel(bool resetTalents)
{
    if (resetTalents)
        me->ResetTalents(true);

    PlayerPremadeSpecTemplate const* pSpec = GetRoleSpec();
    if (pSpec)
        LearnRoleSpecTalents(*pSpec);

    // Class quest spells (warlock demons and mounts, Berserker Stance, Bear Form, Tame Beast):
    // trainers do not teach them, so without this a bot that dings never gets them.
    char args[] = "";
    ChatHandler(me).HandleLearnAllQuestsCommand(args);
    ChatHandler(me).HandleLearnAllTrainerCommand(args);
    LearnClassBookSpells();

    if (uint32 const unspent = me->GetFreeTalentPoints())
    {
        if (pSpec)
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Talent] %s: level %u, %u points unspent (spec %s)",
                me->GetName(), me->GetLevel(), unspent, pSpec->name.c_str());
        else
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Talent] %s: level %u, %u points unspent (no spec for role %s)",
                me->GetName(), me->GetLevel(), unspent, GetRoleName(m_role));
    }
}

// Class books that only drop in raids (checked in the loot tables): bots start pre-raid.
#define PB_ITEM_TOME_TRANQ_SHOT 16665
static uint32 const RaidOnlyClassBooks[] =
{
    // Ruins of Ahn'Qiraj (Kurinnaxx, Rajaxx, Moam, Buru, Ayamiss, Ossirian)
    21214, 21279, 21280,    // mage: Frostbolt XI, Fireball XII, Arcane Missiles VIII
    21281, 21282, 21283,    // warlock: Shadow Bolt X, Immolate VIII, Corruption VII
    21284, 21285, 21287,    // priest: Greater Heal V, Renew X, Prayer of Healing V
    21288, 21289, 21290,    // paladin: Blessing of Wisdom VI, Blessing of Might VII, Holy Light IX
    21291, 21292, 21293,    // shaman: Healing Wave X, Strength of Earth Totem V, Grace of Air Totem III
    21294, 21295, 21296,    // druid: Healing Touch XI, Starfire VII, Rejuvenation XI
    21297, 21298, 21299,    // warrior: Heroic Strike IX, Battle Shout VII, Revenge VI
    21300, 21302, 21303,    // rogue: Backstab IX, Deadly Poison V, Feint V
    21304, 21306, 21307,    // hunter: Multi-Shot V, Serpent Sting IX, Aspect of the Hawk VII
    PB_ITEM_TOME_TRANQ_SHOT, // Tome of Tranquilizing Shot (Lucifron, Molten Core): learned from gear level 2
    22739,                  // Tome of Polymorph: Turtle (Gahz'ranka, Zul'Gurub)
};

// Class books (one class, no profession, obtainable, usable at the bot's level) teach spells that no
// trainer or quest gives, e.g. Prayer of Fortitude, Gift of the Wild, Arcane Brilliance. Grimoires
// teach the demon (target pet) and are left out.
void PartyBotAI::LearnClassBookSpells()
{
    std::string learned;
    std::string skipped;
    for (auto const& itr : sObjectMgr.GetItemPrototypeMap())
    {
        ItemPrototype const& proto = itr.second;
        if (proto.Class != ITEM_CLASS_RECIPE || proto.SubClass != ITEM_SUBCLASS_BOOK ||
            proto.HasExtraFlag(ITEM_EXTRA_NOT_OBTAINABLE) || proto.RequiredSkill ||
            (proto.AllowableClass & CLASSMASK_ALL_PLAYABLE) != me->GetClassMask() ||
            proto.RequiredLevel > me->GetLevel() ||
            proto.Spells[0].SpellTrigger != ITEM_SPELLTRIGGER_ON_USE)
            continue;

        SpellEntry const* pTeach = sSpellMgr.GetSpellEntry(proto.Spells[0].SpellId);
        if (!pTeach)
            continue;

        for (uint32 i = 0; i < MAX_EFFECT_INDEX; ++i)
        {
            uint32 const spellId = pTeach->EffectTriggerSpell[i];
            if (pTeach->Effect[i] != SPELL_EFFECT_LEARN_SPELL || pTeach->EffectImplicitTargetA[i] != TARGET_UNIT_CASTER ||
                !spellId || me->HasSpell(spellId))
                continue;

            SpellEntry const* pSpell = sSpellMgr.GetSpellEntry(spellId);
            std::string const name = pSpell ? pSpell->SpellName[0] + (pSpell->Rank[0].empty() ? "" : " (" + pSpell->Rank[0] + ")") : std::to_string(spellId);
            // User rules 2026-11-16: Molten Core loot is allowed from gear level 2 (pre-BWL): Tome of Tranquilizing Shot.
            bool const mcBookAllowed = proto.ItemId == PB_ITEM_TOME_TRANQ_SHOT && GetDefaultGearLevel() >= 2;
            if (!mcBookAllowed &&
                std::find(std::begin(RaidOnlyClassBooks), std::end(RaidOnlyClassBooks), proto.ItemId) != std::end(RaidOnlyClassBooks))
            {
                skipped += (skipped.empty() ? "" : ", ") + name;
                continue;
            }

            me->LearnSpell(spellId, false);
            learned += (learned.empty() ? "" : ", ") + name;
        }
    }

    if (!learned.empty())
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Book] %s: level %u, learned %s", me->GetName(), me->GetLevel(), learned.c_str());
    if (!skipped.empty())
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Book] %s: level %u, raid-drop books skipped: %s", me->GetName(), me->GetLevel(), skipped.c_str());
}

// setrole on an added bot: talents start over for the new role (the caller waits until the
// bot is out of combat). Spell data is rebuilt on the next update.
void PartyBotAI::RespecForRole()
{
    m_pendingRespec = false;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Talent] %s: respec for role %s",
        me->GetName(), GetRoleName(m_role));
    LearnSpellsAndTalentsForLevel(true);
    m_resetSpellData = true;
}

// 24b: players' own gear swap records (equipment slot -> item worn before) and the role of their last
// .partybot me. Commands only (world thread); guarded anyway like the other shared tables.
static std::mutex s_playerSwapMutex;
static std::map<ObjectGuid, std::map<uint8, ObjectGuid>> s_playerSwaps;
static std::map<ObjectGuid, CombatBotRoles> s_playerSetupRoles;
static std::map<ObjectGuid, uint8> s_playerSetupLevels;             // 24d: gear level of the last .partybot me

static bool PlayerHasGearSwap(ObjectGuid guid)
{
    std::lock_guard<std::mutex> lock(s_playerSwapMutex);
    return s_playerSwaps.count(guid) != 0;
}

static void SetPlayerSetupRole(ObjectGuid guid, CombatBotRoles role, uint8 gearLevel)
{
    std::lock_guard<std::mutex> lock(s_playerSwapMutex);
    s_playerSetupRoles[guid] = role;
    s_playerSetupLevels[guid] = gearLevel;
}

std::string PartyBotAI::PlayerGearSwap(Player* pPlayer, PartyBotGearSwap swap)
{
    if (!pPlayer->IsAlive())
        return "!You are dead (items cannot be changed). Nothing was changed.";
    ObjectGuid const guid = pPlayer->GetObjectGuid();
    CombatBotRoles role = ROLE_INVALID;
    uint8 gearLevel = GetDefaultGearLevel(); // without a .partybot me: the bots' gear level
    std::map<uint8, ObjectGuid> record;
    {
        std::lock_guard<std::mutex> lock(s_playerSwapMutex);
        auto const roleItr = s_playerSetupRoles.find(guid);
        if (roleItr != s_playerSetupRoles.end())
            role = roleItr->second;
        auto const levelItr = s_playerSetupLevels.find(guid);
        if (levelItr != s_playerSetupLevels.end())
            gearLevel = levelItr->second;
        auto const swapItr = s_playerSwaps.find(guid);
        if (swapItr != s_playerSwaps.end())
            record = swapItr->second;
    }
    char const* roleHow = "your last .partybot me";
    if (role == ROLE_INVALID)
    {
        PartyBotTankSlotMap slots;
        ResolveTankSlots(pPlayer->GetGroup(), slots);
        role = GetSlotOf(slots, pPlayer) != PB_TANK_SLOT_NONE ? ROLE_TANK : ROLE_RANGE_DPS;
        roleHow = role == ROLE_TANK ? "you hold a tank slot" : "no .partybot me yet, no tank slot";
    }

    PartyBotAI tool(pPlayer, nullptr, role, pPlayer->GetRace(), pPlayer->GetClass(), pPlayer->GetLevel(), pPlayer->GetMapId(),
        pPlayer->GetInstanceId(), pPlayer->GetPositionX(), pPlayer->GetPositionY(), pPlayer->GetPositionZ(), pPlayer->GetOrientation());
    tool.SetPlayer(pPlayer);
    tool.m_gearSwapOriginals = record;
    std::string detail;
    if (swap == PB_GEAR_SWAP_NONE)
    {
        if (record.empty())
            return "!No FR/Onyxia swap of yours is recorded (none made, or the server restarted since: your own items are in your bags).";
        tool.RestoreGearSwap("your .partybot me normal", &detail);
    }
    else
    {
        // Test characters: test pieces at any gear level; on "fr" other gear levels' pieces in the bags are
        // ignored ("onyxia" names its cloak: an owned one is used at any gear level).
        std::set<uint32> const excluded = GetOtherGearLevelItems(pPlayer->GetClass(), role, gearLevel);
        tool.ApplyGearSwap(swap, true, gearLevel, swap == PB_GEAR_SWAP_FR ? &excluded : nullptr, &detail);
    }
    {
        std::lock_guard<std::mutex> lock(s_playerSwapMutex);
        if (tool.m_gearSwapOriginals.empty())
            s_playerSwaps.erase(guid);
        else
            s_playerSwaps[guid] = tool.m_gearSwapOriginals;
    }
    std::string const text = std::string("Gear (as ") + GetRoleName(role) + ", gear level " + std::to_string(gearLevel) + ", " + roleHow +
        "): " + detail + ".";
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Me] %s: %s", pPlayer->GetName(), text.c_str());
    return text;
}

// 24 .partybot me (user 2026-11-14): a test character gets what a new max-level bot of the role gets, in
// the bot's order (PartyBotAI spawn): level, premade spec, role talents + quest/trainer spells + class books,
// weapon/armour skills, bags, the gear level outfit, spell reagents, quiver + ammo, First Aid. The steps
// run through a temporary PartyBotAI whose "me" is the player; it is never attached to him.
std::string PartyBotAI::SetUpPlayerLikeBot(Player* pPlayer, CombatBotRoles role, uint8 gearLevel)
{
    uint32 const maxLevel = sWorld.getConfig(CONFIG_UINT32_MAX_PLAYER_LEVEL);
    if (!FindGearLevelOutfit(pPlayer->GetClass(), role, uint8(maxLevel), gearLevel))
    {
        std::string levels;
        for (uint8 level = 1; level <= 9; ++level)
            if (FindGearLevelOutfit(pPlayer->GetClass(), role, uint8(maxLevel), level))
                levels += (levels.empty() ? "" : ", ") + std::to_string(level);
        return "!No gear level " + std::to_string(gearLevel) + " outfit for your class and role " + GetRoleName(role) +
            ". Gear levels that exist for it: " + (levels.empty() ? "none" : levels) + ". Nothing was changed.";
    }

    // 24b: an active FR/Onyxia swap is undone first (the new outfit replaces what is worn).
    if (PlayerHasGearSwap(pPlayer->GetObjectGuid()))
        PlayerGearSwap(pPlayer, PB_GEAR_SWAP_NONE);
    SetPlayerSetupRole(pPlayer->GetObjectGuid(), role, gearLevel);

    PartyBotAI tool(pPlayer, nullptr, role, pPlayer->GetRace(), pPlayer->GetClass(), uint8(maxLevel), pPlayer->GetMapId(),
        pPlayer->GetInstanceId(), pPlayer->GetPositionX(), pPlayer->GetPositionY(), pPlayer->GetPositionZ(), pPlayer->GetOrientation());
    tool.SetPlayer(pPlayer);

    uint32 const oldLevel = pPlayer->GetLevel();
    size_t const oldSpells = pPlayer->GetSpellMap().size();
    if (oldLevel < maxLevel)
    {
        pPlayer->GiveLevel(maxLevel);
        pPlayer->InitTalentForLevel();
        pPlayer->SetUInt32Value(PLAYER_XP, 0);
    }
    tool.LearnPremadeSpecForClass();
    tool.LearnSpellsAndTalentsForLevel(true);
    pPlayer->UpdateSkillsToMaxSkillsForLevel();
    tool.FillEmptyBagSlots();

    // 24c (user 2026-11-14): outfit pieces the player already owns are switched in from the bags, missing ones
    // are created; each worn item takes the bag place of the piece replacing it, so switching gear levels
    // needs no free bag space and duplicates nothing. Slot choice as for bots (first allowed slot not taken
    // by an earlier outfit piece, in outfit order). Worn items in slots the outfit leaves free go to the bags
    // (mailed when full). Nothing is destroyed.
    tool.LearnArmorProficiencies();
    PlayerPremadeGearTemplate const* pOutfit = FindGearLevelOutfit(pPlayer->GetClass(), role, uint8(maxLevel), gearLevel);
    auto findInBags = [pPlayer](uint32 itemId) -> Item*
    {
        for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
            if (Item* pItem = pPlayer->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                if (pItem->GetEntry() == itemId)
                    return pItem;
        for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
            if (Bag* pBag = dynamic_cast<Bag*>(pPlayer->GetItemByPos(INVENTORY_SLOT_BAG_0, bag)))
                for (uint32 slot = 0; slot < pBag->GetBagSize(); ++slot)
                    if (Item* pItem = pBag->GetItemByPos(uint8(slot)))
                        if (pItem->GetEntry() == itemId)
                            return pItem;
        return nullptr;
    };
    std::set<uint8> claimed;
    uint32 switched = 0, created = 0, kept = 0;
    std::string notWorn;
    for (auto const& entry : pOutfit->items)
    {
        if (entry.requiredTeam && entry.requiredTeam != uint32(pPlayer->GetTeam()))
            continue;
        ItemPrototype const* pProto = sObjectMgr.GetItemPrototype(entry.itemId);
        if (!pProto)
            continue;
        bool worn = false;
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END && !worn; ++slot)
            if (Item const* pWorn = pPlayer->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                if (pWorn->GetEntry() == entry.itemId && !claimed.count(slot))
                {
                    claimed.insert(slot);
                    worn = true;
                }
        if (worn)
        {
            ++kept;
            continue;
        }
        pPlayer->SatisfyItemRequirements(pProto);
        Item* pItem = findInBags(entry.itemId);
        bool const isNew = !pItem;
        if (isNew)
        {
            ItemPosCountVec dest;
            if (pPlayer->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, entry.itemId, 1) == EQUIP_ERR_OK)
                pItem = pPlayer->StoreNewItem(dest, entry.itemId, true);
            if (!pItem)
            {
                notWorn += (notWorn.empty() ? "" : ", ") + std::string(pProto->Name1) + " (bags full)";
                continue;
            }
        }
        if (entry.enchantId && pItem->GetEnchantmentId(PERM_ENCHANTMENT_SLOT) != entry.enchantId)
            pItem->SetEnchantment(PERM_ENCHANTMENT_SLOT, entry.enchantId, 0, 0);
        uint8 slots[4];
        pProto->GetAllowedEquipSlots(slots, pPlayer->GetClass(), pPlayer->CanDualWield());
        uint32 lastError = 0;
        bool equipped = false;
        for (uint8 slot : slots)
        {
            if (slot == NULL_SLOT || claimed.count(slot))
                continue;
            uint16 dest = 0;
            InventoryResult const result = pPlayer->CanEquipItem(slot, dest, pItem, true);
            lastError = uint32(result);
            if (result != EQUIP_ERR_OK)
                continue;
            pPlayer->SwapItem(pItem->GetPos(), uint16((INVENTORY_SLOT_BAG_0 << 8) | slot));
            if (pPlayer->GetItemByPos(INVENTORY_SLOT_BAG_0, slot) == pItem)
            {
                claimed.insert(slot);
                equipped = true;
                ++(isNew ? created : switched);
                break;
            }
        }
        if (!equipped)
            notWorn += (notWorn.empty() ? "" : ", ") + std::string(pProto->Name1) + " (error " + std::to_string(lastError) + ")";
    }
    uint32 bagged = 0;
    std::string mailed;
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
    {
        Item* pItem = pPlayer->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        // 24e: shirt and tabard are not gear: they stay.
        if (!pItem || claimed.count(slot) || slot == EQUIPMENT_SLOT_BODY || slot == EQUIPMENT_SLOT_TABARD)
            continue;
        ItemPosCountVec dest;
        uint8 bagSlot = 0;
        bool const fits = pPlayer->CanStoreItem(NULL_BAG, NULL_SLOT, dest, pItem, bagSlot, false) == EQUIP_ERR_OK;
        std::string const name = pItem->GetProto()->Name1;
        pPlayer->AutoUnequipItemFromSlot(slot);
        if (fits)
            ++bagged;
        else
            mailed += (mailed.empty() ? "" : ", ") + name;
    }
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Gear] %s: gear level %u, set '%s': %u already worn, %u switched in from the bags, %u created%s%s",
        pPlayer->GetName(), uint32(gearLevel), pOutfit->name.c_str(), kept, switched, created, notWorn.empty() ? "" : ", NOT worn: ",
        notWorn.c_str());
    pPlayer->UpdateSkillsToMaxSkillsForLevel(); // weapon types of the outfit
    EquipGuildTabard(pPlayer); // 24e: in a guild -> the Guild Tabard
    tool.ResetSpellData();
    tool.PopulateSpellData();
    tool.AddAllSpellReagents();
    tool.EquipAmmoBag();
    tool.AddRangedAmmo();
    tool.UpdateFirstAid();

    uint32 wanted = 0, worn = 0;
    std::string missing;
    for (auto const& item : pOutfit->items)
    {
        if (item.requiredTeam && item.requiredTeam != uint32(pPlayer->GetTeam()))
            continue;
        ++wanted;
        if (pPlayer->HasItemWithIdEquipped(item.itemId))
            ++worn;
        else if (ItemPrototype const* pProto = sObjectMgr.GetItemPrototype(item.itemId))
            missing += (missing.empty() ? "" : ", ") + std::string(pProto->Name1);
    }
    PlayerPremadeSpecTemplate const* pSpec = tool.GetRoleSpec();
    char text[1024];
    snprintf(text, sizeof(text), "Set up as %s: level %u -> %u, spell book %+d, talents %s (%u unspent), gear level %u outfit '%s' "
        "%u of %u worn (%u switched in from your bags, %u created)%s%s; other old gear: %u item(s) to your bags%s%s.%s", GetRoleName(role), oldLevel, pPlayer->GetLevel(),
        int32(pPlayer->GetSpellMap().size()) - int32(oldSpells), pSpec ? pSpec->name.c_str() : "none (no spec for this role)",
        pPlayer->GetFreeTalentPoints(), uint32(gearLevel), pOutfit->name.c_str(), worn, wanted, switched, created, missing.empty() ? "" : ", NOT worn: ",
        missing.c_str(), bagged, mailed.empty() ? "" : ", mailed to you (bags full): ", mailed.c_str(),
        pPlayer->GetClass() == CLASS_HUNTER ? " Quiver/pouch and ammo added." : "");
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Me] %s: %s", pPlayer->GetName(), text);
    return text;
}

// ---------------------------------------------------------------------------------------------
// 24e bot guild. The guild's faction is its leader's.
#define PB_ITEM_GUILD_TABARD 5976

Guild* PartyBotAI::GetBotGuild(Team team)
{
    std::ifstream file("botguild.txt");
    std::string name;
    if (!file || !std::getline(file, name))
        return nullptr;
    while (!name.empty() && (name.back() == '\r' || name.back() == ' '))
        name.pop_back();
    Guild* pGuild = name.empty() ? nullptr : sGuildMgr.GetGuildByName(name);
    if (!pGuild || sObjectMgr.GetPlayerTeamByGUID(pGuild->GetLeaderGuid()) != team)
        return nullptr;
    return pGuild;
}

void PartyBotAI::EquipGuildTabard(Player* pPlayer)
{
    if (!pPlayer->GetGuildId() || !pPlayer->IsAlive())
        return;
    Item const* pWorn = pPlayer->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_TABARD);
    if (pWorn && pWorn->GetEntry() == PB_ITEM_GUILD_TABARD)
        return;
    uint16 const pos = uint16((INVENTORY_SLOT_BAG_0 << 8) | EQUIPMENT_SLOT_TABARD);
    bool const inCombat = pPlayer->IsInCombat();
    if (inCombat)
        pPlayer->RemoveFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_IN_COMBAT);
    char const* how = "";
    if (!pWorn)
    {
        uint16 dest = 0;
        if (pPlayer->CanEquipNewItem(EQUIPMENT_SLOT_TABARD, dest, PB_ITEM_GUILD_TABARD, false) == EQUIP_ERR_OK &&
            pPlayer->EquipNewItem(dest, PB_ITEM_GUILD_TABARD, true))
            how = "new";
    }
    else
    {
        // Another tabard is worn: an owned Guild Tabard (else a new one in the bags) takes its place.
        Item* pTabard = nullptr;
        for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END && !pTabard; ++slot)
            if (Item* pItem = pPlayer->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                if (pItem->GetEntry() == PB_ITEM_GUILD_TABARD)
                    pTabard = pItem;
        for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END && !pTabard; ++bag)
            if (Bag* pBag = dynamic_cast<Bag*>(pPlayer->GetItemByPos(INVENTORY_SLOT_BAG_0, bag)))
                for (uint32 slot = 0; slot < pBag->GetBagSize() && !pTabard; ++slot)
                    if (Item* pItem = pBag->GetItemByPos(uint8(slot)))
                        if (pItem->GetEntry() == PB_ITEM_GUILD_TABARD)
                            pTabard = pItem;
        how = "from the bags";
        if (!pTabard)
        {
            ItemPosCountVec dest;
            if (pPlayer->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, PB_ITEM_GUILD_TABARD, 1) == EQUIP_ERR_OK)
                pTabard = pPlayer->StoreNewItem(dest, PB_ITEM_GUILD_TABARD, true);
            how = "new";
        }
        if (pTabard)
            pPlayer->SwapItem(pTabard->GetPos(), pos);
    }
    if (inCombat)
        pPlayer->SetFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_IN_COMBAT);
    Item const* pNow = pPlayer->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_TABARD);
    if (pNow && pNow->GetEntry() == PB_ITEM_GUILD_TABARD)
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Guild] %s: puts on the Guild Tabard (%s)", pPlayer->GetName(), how);
    else
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Guild] %s: could NOT put on the Guild Tabard (bags full?)", pPlayer->GetName());
}

void PartyBotAI::ApplyBotGuild()
{
    Guild* pGuild = GetBotGuild(me->GetTeam());
    if (!pGuild)
        return;
    if (me->GetGuildId() != pGuild->GetId())
    {
        me->SetInGuild(pGuild->GetId());
        me->SetRank(pGuild->GetLowestRank());
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Guild] %s: shows guild %s (not in the roster)", me->GetName(), pGuild->GetName().c_str());
    }
    EquipGuildTabard(me);
}

void PartyBotAI::JoinBotGuildOnFirstLogin(Player* pPlayer)
{
    if (pPlayer->GetGuildId())
        return;
    Guild* pGuild = GetBotGuild(pPlayer->GetTeam());
    if (!pGuild)
        return;
    GuildAddStatus const status = pGuild->AddMember(pPlayer->GetObjectGuid(), pGuild->GetLowestRank());
    if (status != GuildAddStatus::OK)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Guild] %s: new character could NOT join %s (status %u)", pPlayer->GetName(),
            pGuild->GetName().c_str(), uint32(status));
        return;
    }
    pPlayer->SetInGuild(pGuild->GetId());
    pPlayer->SetRank(pGuild->GetLowestRank());
    ChatHandler(pPlayer).PSendSysMessage("New character: you joined the guild %s (leave any time with /gquit; you will not be added again).",
        pGuild->GetName().c_str());
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Guild] %s: new character joins %s on its first login", pPlayer->GetName(),
        pGuild->GetName().c_str());
}

void PartyBotAI::SyncLevelWithLeader(Player const* pLeader)
{
    uint32 const oldLevel = me->GetLevel();
    uint32 const newLevel = std::min(pLeader->GetLevel(), sWorld.getConfig(CONFIG_UINT32_MAX_PLAYER_LEVEL));
    if (newLevel <= oldLevel)
        return;

    size_t const oldSpellCount = me->GetSpellMap().size();

    me->GiveLevel(newLevel);
    me->InitTalentForLevel();
    me->SetUInt32Value(PLAYER_XP, 0);
    LearnSpellsAndTalentsForLevel(false);
    me->UpdateSkillsToMaxSkillsForLevel();
    if (sWorld.getConfig(CONFIG_UINT32_PARTY_BOT_AUTO_EQUIP) != PLAYER_BOT_AUTO_EQUIP_STARTING_GEAR)
        EquipRoleGear(); // regear for the new level
    EquipGuildTabard(me); // 24e: the regear took it off

    ResetSpellData();
    PopulateSpellData();
    AddAllSpellReagents();
    EquipAmmoBag();
    FillEmptyBagSlots();
    AddRangedAmmo();
    UpdateFirstAid();
    RepairGear("level up");
    if (me->GetClass() == CLASS_HUNTER)
        MaintainHunterPet();

    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Ding] %s: %u -> %u, spell book %+d, %u talent points unspent",
        me->GetName(), oldLevel, newLevel, int32(me->GetSpellMap().size()) - int32(oldSpellCount),
        me->GetFreeTalentPoints());
}

// Manual tank slots of real players (bots keep theirs in their AI). Commands and map threads
// both read it, so it is guarded.
static std::mutex s_playerTankSlotsLock;
static std::map<ObjectGuid, uint8> s_playerTankSlots;

bool PartyBotAI::GetPlayerTankSlotChoice(ObjectGuid guid, uint8& slot)
{
    std::lock_guard<std::mutex> guard(s_playerTankSlotsLock);
    auto itr = s_playerTankSlots.find(guid);
    if (itr == s_playerTankSlots.end())
        return false;
    slot = itr->second;
    return true;
}

void PartyBotAI::SetPlayerTankSlotChoice(ObjectGuid guid, bool manual, uint8 slot)
{
    std::lock_guard<std::mutex> guard(s_playerTankSlotsLock);
    if (manual)
        s_playerTankSlots[guid] = slot;
    else
        s_playerTankSlots.erase(guid);
}

// Removes a manual slot from whoever holds it, so a slot is never given twice.
void PartyBotAI::ClearManualTankSlot(Group* pGroup, uint8 slot)
{
    if (!pGroup || slot == PB_TANK_SLOT_NONE)
        return;

    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember)
            continue;

        if (PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI()))
        {
            if (pAI->m_tankSlotManual && pAI->m_tankSlotChoice == slot)
                pAI->m_tankSlotManual = false;
        }
        else
        {
            uint8 choice;
            if (GetPlayerTankSlotChoice(pMember->GetObjectGuid(), choice) && choice == slot)
                SetPlayerTankSlotChoice(pMember->GetObjectGuid(), false, PB_TANK_SLOT_NONE);
        }
    }
}

std::string PartyBotAI::GetTankSlotName(uint8 slot)
{
    if (slot == PB_TANK_SLOT_MT)
        return "MT";
    if (slot >= PB_TANK_SLOT_OT1 && slot < PB_TANK_SLOT_MAX)
        return "OT" + std::to_string(slot - PB_TANK_SLOT_OT1 + 1);
    return "none";
}

void PartyBotAI::ResolveTankSlots(Group* pGroup, PartyBotTankSlotMap& slots)
{
    slots.clear();
    if (!pGroup)
        return;

    bool taken[PB_TANK_SLOT_MAX] = {};
    std::vector<Player*> autoPlayers; // real players who are tanking (shield or tank form)
    std::vector<Player*> autoBots;    // bots with the tank role

    // 1. Manual choices.
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember)
            continue;

        bool manual = false;
        uint8 choice = PB_TANK_SLOT_NONE;
        bool autoTank = false;

        if (PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI()))
        {
            manual = pAI->m_tankSlotManual;
            choice = pAI->m_tankSlotChoice;
            autoTank = pAI->GetRole() == ROLE_TANK;
        }
        else
        {
            manual = GetPlayerTankSlotChoice(pMember->GetObjectGuid(), choice);
            if (IsTankClass(pMember->GetClass()))
            {
                Item* pOffhand = pMember->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND);
                autoTank = IsTankingForm(pMember->GetShapeshiftForm()) ||
                          (pOffhand && pOffhand->GetProto()->InventoryType == INVTYPE_SHIELD);
            }
        }

        if (manual)
        {
            if (choice != PB_TANK_SLOT_NONE && choice < PB_TANK_SLOT_MAX && !taken[choice])
            {
                slots[pMember->GetObjectGuid()] = choice;
                taken[choice] = true;
            }
        }
        else if (autoTank)
        {
            if (pMember->AI())
                autoBots.push_back(pMember);
            else
                autoPlayers.push_back(pMember);
        }
    }

    // 2. Automatic: tanking players first (the user is MT when tanking), then tank bots. 28 (user 2026-11-16,
    // bug 3): a tanking player gets a slot by himself only while the group has no tank bot.
    bool const tankBots = std::any_of(slots.begin(), slots.end(), [](auto const& s)
        { Player* p = ObjectAccessor::FindPlayer(s.first); return p && dynamic_cast<PartyBotAI*>(p->AI()); }) || !autoBots.empty();
    if (tankBots)
        autoPlayers.clear();
    std::vector<Player*> autoTanks = autoPlayers;
    autoTanks.insert(autoTanks.end(), autoBots.begin(), autoBots.end());

    uint8 next = PB_TANK_SLOT_MT;
    for (Player* pTank : autoTanks)
    {
        while (next < PB_TANK_SLOT_MAX && taken[next])
            ++next;
        if (next >= PB_TANK_SLOT_MAX)
            break;
        slots[pTank->GetObjectGuid()] = next;
        taken[next] = true;
    }
}

// Resolved once per world tick and shared by all checks of that tick.
PartyBotTankSlotMap const& PartyBotAI::GetTankSlots() const
{
    uint32 const now = WorldTimer::getMSTime();
    if (now != m_tankSlotCacheTime)
    {
        ResolveTankSlots(me->GetGroup(), m_tankSlotCache);
        m_tankSlotCacheTime = now;
    }
    return m_tankSlotCache;
}

uint8 PartyBotAI::GetSlotOf(PartyBotTankSlotMap const& slots, Unit const* pUnit)
{
    if (!pUnit)
        return PB_TANK_SLOT_NONE;
    auto itr = slots.find(pUnit->GetObjectGuid());
    return itr == slots.end() ? PB_TANK_SLOT_NONE : itr->second;
}

uint8 PartyBotAI::GetHealPriority(Unit const* pUnit) const
{
    if (pUnit->GetTypeId() != TYPEID_PLAYER || !me->GetGroup())
        return 0;
    // 23: with tank healers assigned, raid healers give tanks no priority until they drop below 50%.
    if (m_healJob == PB_HEAL_JOB_RAID && pUnit->GetHealthPercent() >= PB_URGENT_HEAL_PCT && HasActiveBossProfile(m_leaderGuid))
        return 0;

    switch (GetSlotOf(GetTankSlots(), pUnit))
    {
        case PB_TANK_SLOT_NONE:
            return 0;
        case PB_TANK_SLOT_MT:
            return 2;
        default:
            return 1;
    }
}

// 23 (user 2026-11-14): group heals when several are hurt (Vael's Fire Nova hits the whole raid every
// 2 s; healers only cast single heals). A tank below PB_URGENT_HEAL_PCT gets its single heal first.
// Priest: Prayer of Healing (own party in range), druid: Tranquility (own party in range), shaman:
// Chain Heal on the hurt member with the most hurt raid members near it (jumps).
bool PartyBotAI::CastGroupHeal()
{
    if (IsDirectHealPaused(nullptr)) // 2026-11-17: no direct heals in the swap-spell pause
        return false;
    Group* pGroup = me->GetGroup();
    if (m_role != ROLE_HEALER || !pGroup)
        return false;

    SpellEntry const* pSpell = nullptr;
    float healPct = 0.0f;
    uint32 minHurt = 3;
    switch (me->GetClass())
    {
        // 27 (CLASS_RESEARCH 6a): Prayer of Healing when 3+ of the party are below 70%. Tranquility only on
        // command / boss sheet (7a, user rule): never cast by itself.
        case CLASS_PRIEST: pSpell = m_spells.priest.pPrayerOfHealing; healPct = 70.0f; break;
        case CLASS_SHAMAN: pSpell = m_spells.shaman.pChainHeal;       healPct = 85.0f; break;
        default: return false;
    }
    if (!pSpell)
        return false;

    if (Unit const* pUrgent = SelectHealTarget(PB_URGENT_HEAL_PCT, PB_URGENT_HEAL_PCT))
        if (GetHealPriority(pUrgent))
            return false;

    auto const isHurt = [&](Player const* pMember)
    {
        return pMember->IsAlive() && pMember->GetHealthPercent() < healPct && !IsDoomedToDie(pMember) &&
            me->IsValidHelpfulTarget(pMember) && IsHealTargetAllowed(pMember); // 28 stage 4: melee side counts melee only
    };

    Unit* pTarget = nullptr;
    uint32 hurt = 0;
    if (me->GetClass() == CLASS_SHAMAN)
    {
        // Chain Heal jumps (12.5 yd in 1.12) to the most hurt raid members near its target.
        float const jump = 12.5f;
        float bestPct = 100.0f;
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        {
            Player* pCandidate = itr->getSource();
            // Not a member another healer is already casting on (identical healers at once).
            if (!pCandidate || !isHurt(pCandidate) || !IsValidHealTarget(pCandidate, healPct) ||
                AreOthersOnSameTarget(pCandidate->GetObjectGuid(), false, true))
                continue;
            uint32 nearHurt = 0;
            for (GroupReference* itr2 = pGroup->GetFirstMember(); itr2 != nullptr; itr2 = itr2->next())
                if (Player const* pOther = itr2->getSource())
                    if (isHurt(pOther) && pOther->IsWithinDist(pCandidate, jump, true, SizeFactor::None))
                        ++nearHurt;   // counts the candidate itself
            if (nearHurt > hurt || (nearHurt == hurt && pCandidate->GetHealthPercent() < bestPct))
            {
                hurt = nearHurt;
                bestPct = pCandidate->GetHealthPercent();
                pTarget = pCandidate;
            }
        }
    }
    else
    {
        // Party-wide spells: the bot's own raid party around it; not while another member of the
        // party casts the same group heal (it would only overheal).
        float const radius = std::max(10.0f, Spells::GetSpellRadius(sSpellRadiusStore.LookupEntry(pSpell->EffectRadiusIndex[0])));
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        {
            Player const* pMember = itr->getSource();
            if (!pMember || (pMember != me && !pGroup->SameSubGroup(me, pMember)))
                continue;
            for (auto const type : { CURRENT_GENERIC_SPELL, CURRENT_CHANNELED_SPELL })
                if (Spell const* pCast = pMember->GetCurrentSpell(type))
                    if (pMember != me && pCast->m_spellInfo->SpellName[0] == pSpell->SpellName[0])
                        return false;
            if (isHurt(pMember) && me->IsWithinDist(pMember, radius, true, SizeFactor::None) && me->IsWithinLOSInMap(pMember))
                ++hurt;
        }
        pTarget = me;
    }

    if (!pTarget || hurt < minHurt || !CanTryToCastSpell(pTarget, pSpell))
        return false;
    if (DoCastSpell(pTarget, pSpell) != SPELL_CAST_OK)
        return false;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Heal] %s: %s on %s (%u hurt below %.0f%%)", me->GetName(),
        pSpell->SpellName[0].c_str(), pTarget->GetName(), hurt, healPct);
    return true;
}

// 27 (task b healers, CLASS_RESEARCH 6a/7a/8a): heal spell kinds per class. Main = efficient heal (downranked by
// need), fast = emergency heal (costs more per heal), HoT = heal over time (tanks being hit, while moving).
// Priest Lesser Heal only counts while it is not under 35% of Greater Heal (low-level priests).
enum PartyBotHealKind : uint8
{
    PB_HEAL_MAIN,
    PB_HEAL_FAST,
    PB_HEAL_HOT,
};

#define PB_HEAL_EMERGENCY_PCT      35.0f // anyone below: fast heal
#define PB_HEAL_TANK_EMERGENCY_PCT 50.0f // a tank below: fast heal
#define PB_HEAL_DYING_TANK_PCT     25.0f // a tank below: Nature's Swiftness + strongest main heal
#define PB_HEAL_WORTH_FACTOR       0.8f  // main heal only when the need is 80% of the smallest rank worth casting
#define PB_HEAL_CANCEL_FACTOR      0.3f  // cancel an own heal in its last 0.5 s when the need fell under 30% of it

static bool IsHealOfKind(uint8 playerClass, SpellEntry const* pSpell, uint8 kind)
{
    std::string const& name = pSpell->SpellName[0];
    switch (playerClass)
    {
        case CLASS_PRIEST:
            return kind == PB_HEAL_MAIN ? (name == "Heal" || name == "Greater Heal" || name == "Lesser Heal") :
                kind == PB_HEAL_FAST ? name == "Flash Heal" : name == "Renew";
        case CLASS_DRUID:
            return kind == PB_HEAL_MAIN ? name == "Healing Touch" :
                kind == PB_HEAL_FAST ? name == "Regrowth" : name == "Rejuvenation";
        case CLASS_SHAMAN:
            return kind == PB_HEAL_MAIN ? name == "Healing Wave" :
                kind == PB_HEAL_FAST && name == "Lesser Healing Wave";
    }
    return false;
}

static bool HasHealKinds(uint8 playerClass)
{
    return playerClass == CLASS_PRIEST || playerClass == CLASS_DRUID || playerClass == CLASS_SHAMAN;
}

// Average heal of the spell on the target with the healer's +healing (direct part; HoT ticks too if asked).
float PartyBotAI::GetHealAmount(Unit const* pTarget, SpellEntry const* pSpell, bool withPeriodic) const
{
    float heal = 0.0f;
    for (uint32 i = 0; i < MAX_SPELL_EFFECTS; ++i)
    {
        float const base = float(pSpell->EffectBasePoints[i] + 1) + float(std::max(0, pSpell->EffectDieSides[i] - 1)) / 2.0f;
        if (pSpell->Effect[i] == SPELL_EFFECT_HEAL)
            heal += me->SpellHealingBonusDone(pTarget, pSpell, SpellEffectIndex(i), base, HEAL);
        else if (withPeriodic && pSpell->Effect[i] == SPELL_EFFECT_APPLY_AURA &&
                 pSpell->EffectApplyAuraName[i] == SPELL_AURA_PERIODIC_HEAL && pSpell->EffectAmplitude[i])
            heal += (pSpell->GetDuration() / pSpell->EffectAmplitude[i]) *
                me->SpellHealingBonusDone(pTarget, pSpell, SpellEffectIndex(i), base, DOT);
    }
    return heal;
}

// Missing health + one melee round of every attacker in reach (lands during the cast) - heals other group members
// are casting on the target now. 27 (kill 23:45: priests 50-62% overheal on Greater Heal, out of mana from 2:07):
// the melee round after the target's armor (raw weapon damage made tank needs 2-3x too big -> top ranks).
int32 PartyBotAI::GetHealNeed(Unit const* pTarget) const
{
    float incoming = 0.0f;
    for (auto const& pAttacker : pTarget->GetAttackers())
        if (pAttacker->CanReachWithMeleeAutoAttack(pTarget))
            incoming += pAttacker->CalcArmorReducedDamage(pTarget,
                uint32((pAttacker->GetFloatValue(UNIT_FIELD_MINDAMAGE) + pAttacker->GetFloatValue(UNIT_FIELD_MAXDAMAGE)) / 2));
    return int32(pTarget->GetMaxHealth() - pTarget->GetHealth()) + int32(incoming) - GetIncomingHeals(pTarget);
}

// The weakest castable rank of the kind whose heal covers the need; none covers it: the strongest castable rank.
// Never a rank under 35% of the strongest rank of the kind the bot knows (task 25/26: no rank-1 spam; out of mana
// = no cast, mana regenerates). pFloor: heal of the weakest allowed rank (the smallest heal worth casting).
SpellEntry const* PartyBotAI::SelectHealRank(Unit const* pTarget, uint8 kind, int32 need, float* pFloor) const
{
    std::vector<std::pair<float, SpellEntry const*>> ranks;
    if (kind == PB_HEAL_HOT)
    {
        for (auto const pSpell : m_spellListPeriodicHeal)
            if (IsHealOfKind(me->GetClass(), pSpell, kind))
                ranks.push_back({ GetHealAmount(pTarget, pSpell, true), pSpell });
    }
    else
    {
        for (auto const pSpell : m_spellListDirectHeal)
            if (IsHealOfKind(me->GetClass(), pSpell, kind))
                ranks.push_back({ GetHealAmount(pTarget, pSpell, false), pSpell });
    }
    if (ranks.empty())
        return nullptr;
    std::sort(ranks.begin(), ranks.end(), [](std::pair<float, SpellEntry const*> const& a, std::pair<float, SpellEntry const*> const& b)
    {
        return a.first < b.first;
    });
    float const floor = ranks.back().first * 0.35f;
    SpellEntry const* pStrongest = nullptr;
    SpellEntry const* pBest = nullptr;
    bool floorSet = false;
    for (auto const& rank : ranks)
    {
        if (rank.first < floor)
            continue;
        if (pFloor && !floorSet)
        {
            *pFloor = rank.first;
            floorSet = true;
        }
        if (!CanTryToCastSpell(pTarget, rank.second))
            continue;
        pStrongest = rank.second;
        if (!pBest && rank.first >= float(need))
            pBest = rank.second;
    }
    return pBest ? pBest : pStrongest;
}

// 2026-11-17 (user rule, Firemaw, final version 11:5x: "Priest shields the tank Firemaw is on 1 s before Wing Buffet and
// before Shadow Flame. After each taunt swap: 2 s HoTs only. A tank below 30% gets a direct heal at once."): the shield
// goes on when PB_SHIELD_BEFORE_MS of a swap (tankswap) or burst (burst) cast remain; the pause starts at every taunt that
// takes the boss off another tank (swap taunt, spot mt taking him back, taunt off). Weakened Soul (15 s) blocks a shield
// on the same tank: that shield is skipped and logged.
#define PB_SWAP_HEAL_PAUSE_MS 2000
#define PB_SWAP_HEAL_TANK_PCT 30.0f
#define PB_SHIELD_BEFORE_MS 1000
bool PartyBotAI::IsDirectHealPaused(Unit const* pTarget) const
{
    if (pTarget && pTarget->GetHealthPercent() < PB_SWAP_HEAL_TANK_PCT && GetSlotOf(GetTankSlots(), pTarget) != PB_TANK_SLOT_NONE)
        return false;
    if (Group* pGroup = me->GetGroup())
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                    if (pAI->m_swapTauntMs && WorldTimer::getMSTimeDiffToNow(pAI->m_swapTauntMs) < PB_SWAP_HEAL_PAUSE_MS)
                        return true;
    return false;
}

// The first priest (by guid) who can reach the tank shields it once per swap or burst cast (interrupting its own cast),
// when PB_SHIELD_BEFORE_MS of the cast remain.
bool PartyBotAI::UpdateSwapShield()
{
    if (m_role != ROLE_HEALER || me->GetClass() != CLASS_PRIEST || !m_spells.priest.pPowerWordShield || !me->IsAlive() ||
        !me->IsInCombat() || m_hiding || IsPullWaiting())
        return false;
    Creature* pBoss = FindWorldBossNear(me, 100.0f);
    Spell const* pCast = pBoss && pBoss->IsInCombat() ? pBoss->GetCurrentSpell(CURRENT_GENERIC_SPELL) : nullptr;
    if (!pCast || pCast == m_swapShieldCast ||
        !(IsBossSwapSpell(m_leaderGuid, pCast->m_spellInfo->Id) || IsBossBurstSpell(m_leaderGuid, pCast->m_spellInfo->Id)) ||
        pCast->GetCastedTime() > PB_SHIELD_BEFORE_MS) // remaining cast time
        return false;
    Unit* pTank = pCast->m_targets.getUnitTarget();
    if (!pTank || pTank == pBoss)
        pTank = pBoss->GetVictim();
    if (!pTank || !pTank->IsAlive() || GetSlotOf(GetTankSlots(), pTank) == PB_TANK_SLOT_NONE)
        return false;
    auto const canReach = [pTank](Player const* pPriest) { return pPriest->IsWithinDist(pTank, HEAL_TARGET_RANGE) && pPriest->IsWithinLOSInMap(pTank); };
    if (Group* pGroup = me->GetGroup())
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (pMember != me && pMember->IsAlive() && pMember->GetClass() == CLASS_PRIEST && pMember->GetGUIDLow() < me->GetGUIDLow())
                    if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                        if (pAI->m_role == ROLE_HEALER && !pAI->m_hiding && canReach(pMember))
                        {
                            m_swapShieldCast = pCast; // another priest's job
                            return false;
                        }
    if (!canReach(me) || pTank->HasAura(6788)) // Weakened Soul
    {
        m_swapShieldCast = pCast;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Heal] %s: no Power Word: Shield on %s before %s (%s)", me->GetName(), pTank->GetName(),
            pCast->m_spellInfo->SpellName[0].c_str(), pTank->HasAura(6788) ? "Weakened Soul" : "out of range or sight");
        return false;
    }
    if (me->IsNonMeleeSpellCasted(false))
        me->InterruptNonMeleeSpells(false);
    if (DoCastSpell(pTank, m_spells.priest.pPowerWordShield) != SPELL_CAST_OK)
        return false; // global cooldown: again next tick while his cast runs
    m_swapShieldCast = pCast;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Heal] %s: Power Word: Shield on %s before %s", me->GetName(), pTank->GetName(),
        pCast->m_spellInfo->SpellName[0].c_str());
    return true;
}

bool PartyBotAI::CastMainHeal(Unit* pTarget, int32 need)
{
    if (IsDirectHealPaused(pTarget))
        return false;
    if (!HasHealKinds(me->GetClass()))
        return HealInjuredTargetDirect(pTarget);
    if (need <= 0)
        return false;
    SpellEntry const* pSpell = SelectHealRank(pTarget, PB_HEAL_MAIN, need);
    return pSpell && DoCastSpell(pTarget, pSpell) == SPELL_CAST_OK;
}

// Own-kind HoT (Renew / Rejuvenation) when the target has no heal over time yet (one per target, any healer).
bool PartyBotAI::CastHealOverTime(Unit* pTarget, int32 need)
{
    if (!HasHealKinds(me->GetClass()))
        return HealInjuredTargetPeriodic(pTarget);
    if (pTarget->HasAuraType(SPELL_AURA_PERIODIC_HEAL))
        return false;
    SpellEntry const* pSpell = SelectHealRank(pTarget, PB_HEAL_HOT, need);
    return pSpell && DoCastSpell(pTarget, pSpell) == SPELL_CAST_OK;
}

// 27 (CLASS_RESEARCH 7a): Innervate on a healer under 20% mana (a priest first: most spirit), self included.
bool PartyBotAI::CastInnervate()
{
    SpellEntry const* pInnervate = m_spells.druid.pInnervate;
    Group* pGroup = me->GetGroup();
    if (!pInnervate || !me->IsSpellReady(pInnervate))
        return false;
    Player* pBest = nullptr;
    auto const isHealer = [](Player* pMember)
    {
        if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
            return pAI->m_role == ROLE_HEALER;
        uint8 const cls = pMember->GetClass(); // the player: any healing class
        return cls == CLASS_PRIEST || cls == CLASS_DRUID || cls == CLASS_SHAMAN || cls == CLASS_PALADIN;
    };
    auto const consider = [&](Player* pMember)
    {
        if (!pMember || !pMember->IsAlive() || pMember->GetPowerType() != POWER_MANA || !isHealer(pMember) ||
            pMember->GetPowerPercent(POWER_MANA) >= 20.0f || pMember->HasAura(pInnervate->Id) ||
            !pMember->IsInMap(me) || !me->IsWithinDist(pMember, HEAL_TARGET_RANGE) || !me->IsWithinLOSInMap(pMember))
            return;
        if (!pBest || (pMember->GetClass() == CLASS_PRIEST && pBest->GetClass() != CLASS_PRIEST) ||
            (pMember->GetClass() == pBest->GetClass() && pMember->GetPowerPercent(POWER_MANA) < pBest->GetPowerPercent(POWER_MANA)))
            pBest = pMember;
    };
    if (pGroup)
    {
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            consider(itr->getSource());
    }
    else
        consider(me);
    if (!pBest || !CanTryToCastSpell(pBest, pInnervate) || DoCastSpell(pBest, pInnervate) != SPELL_CAST_OK)
        return false;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Heal] %s: Innervate on %s (%.0f%% mana)", me->GetName(), pBest->GetName(),
        pBest->GetPowerPercent(POWER_MANA));
    return true;
}

// 27 (task b; kill 23:15-23:21: priests 60-70 Renews on players at 80-90% and 0.6-1.5 heal per mana, druids Regrowth
// as main heal, all healers out of mana from 2:38-5:32): healer bots heal by need, not by a health line.
//  1. Nature's Swiftness running: strongest main heal on the most urgent target.
//  2. Emergency (anyone < 35%, a tank < 50%): dying tank (< 25%) Nature's Swiftness first; druid Swiftmend on a
//     target with its HoT; else fast heal (Flash Heal / Regrowth / Lesser Healing Wave), main heal if none.
//  3. Druid: Innervate on a healer under 20% mana. 4. Group heal (Prayer of Healing / Chain Heal).
//  5. Main heal (weakest rank covering the need) on the neediest target (tanks first, then lowest health) whose
//     need is 80% of the smallest rank worth casting: no top-ups (5-second rule, mana regenerates meanwhile);
//     while moving a HoT instead (instant).
//  6. HoT on a tank being hit that has none.
// Pets only outside raids. Returns true when a spell went out.
bool PartyBotAI::UpdateHealerHeals()
{
    if (HealHoldAtPull())
        return false;
    if (m_role != ROLE_HEALER || !HasHealKinds(me->GetClass()))
        return false;

    float floor = 0.0f;
    SelectHealRank(me, PB_HEAL_MAIN, 0, &floor);
    int32 const worthNeed = int32(floor * PB_HEAL_WORTH_FACTOR);
    bool const raid = me->GetMap()->IsRaid();
    PartyBotTankSlotMap const& tankSlots = GetTankSlots();

    Unit* pEmergency = nullptr;
    uint8 emergencyPrio = 0;
    int32 emergencyNeed = 0;
    Unit* pNeedy = nullptr;
    uint8 needyPrio = 0;
    int32 needyNeed = 0;
    Unit* pNeedyPet = nullptr;
    int32 needyPetNeed = 0;
    std::vector<Unit*> hitTanks;

    auto const consider = [&](Unit* pUnit, bool pet)
    {
        if (!IsValidHealTarget(pUnit, 100.0f))
            return;
        float const pct = pUnit->GetHealthPercent();
        int32 const need = GetHealNeed(pUnit);
        if (pet)
        {
            if (need >= worthNeed && (!pNeedyPet || pct < pNeedyPet->GetHealthPercent()))
            {
                pNeedyPet = pUnit;
                needyPetNeed = need;
            }
            return;
        }
        bool const tank = GetSlotOf(tankSlots, pUnit) != PB_TANK_SLOT_NONE;
        uint8 const prio = GetHealPriority(pUnit);
        if (tank && pct < 95.0f && GetIncomingdamage(pUnit) > 0)
            hitTanks.push_back(pUnit);
        if (need <= 0)
            return;
        if (pct < PB_HEAL_EMERGENCY_PCT || (tank && pct < PB_HEAL_TANK_EMERGENCY_PCT))
        {
            if (!pEmergency || prio > emergencyPrio || (prio == emergencyPrio && pct < pEmergency->GetHealthPercent()))
            {
                pEmergency = pUnit;
                emergencyPrio = prio;
                emergencyNeed = need;
            }
        }
        if (need >= worthNeed &&
            (!pNeedy || prio > needyPrio || (prio == needyPrio && pct < pNeedy->GetHealthPercent())))
        {
            pNeedy = pUnit;
            needyPrio = prio;
            needyNeed = need;
        }
    };
    if (Group* pGroup = me->GetGroup())
    {
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        {
            Player* pMember = itr->getSource();
            if (!pMember || !pMember->IsInMap(me))
                continue;
            consider(pMember, false);
            if (!raid)
                if (Pet* pPet = pMember->GetPet())
                    consider(pPet, true);
        }
    }
    else
        consider(me, false);

    // 1. Nature's Swiftness running (cast last tick): the strongest main heal, instant.
    SpellEntry const* pSwiftness = me->GetClass() == CLASS_DRUID ? m_spells.druid.pNaturesSwiftness :
        me->GetClass() == CLASS_SHAMAN ? m_spells.shaman.pNaturesSwiftness : nullptr;
    if (pSwiftness && me->HasAura(pSwiftness->Id))
        if (Unit* pTarget = pEmergency ? pEmergency : pNeedy)
            if (SpellEntry const* pSpell = IsDirectHealPaused(pTarget) ? nullptr : SelectHealRank(pTarget, PB_HEAL_MAIN, INT32_MAX))
                if (DoCastSpell(pTarget, pSpell) == SPELL_CAST_OK)
                {
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Heal] %s: Nature's Swiftness %s on %s (%.0f%%)", me->GetName(),
                        pSpell->SpellName[0].c_str(), pTarget->GetName(), pTarget->GetHealthPercent());
                    return true;
                }

    // 2. Emergency (2026-11-17: in the swap-spell pause a HoT, unless it is a tank below PB_SWAP_HEAL_TANK_PCT).
    if (pEmergency && IsDirectHealPaused(pEmergency) && CastHealOverTime(pEmergency, emergencyNeed))
        return true;
    if (pEmergency && !IsDirectHealPaused(pEmergency))
    {
        if (pSwiftness && GetSlotOf(tankSlots, pEmergency) != PB_TANK_SLOT_NONE &&
            pEmergency->GetHealthPercent() < PB_HEAL_DYING_TANK_PCT && CanTryToCastSpell(me, pSwiftness) &&
            SelectHealRank(pEmergency, PB_HEAL_MAIN, INT32_MAX) && DoCastSpell(me, pSwiftness) == SPELL_CAST_OK)
        {
            // Off the global cooldown: the heal goes out at once (else next tick, step 1).
            if (SpellEntry const* pSpell = SelectHealRank(pEmergency, PB_HEAL_MAIN, INT32_MAX))
                DoCastSpell(pEmergency, pSpell);
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Heal] %s: Nature's Swiftness for dying tank %s (%.0f%%)", me->GetName(),
                pEmergency->GetName(), pEmergency->GetHealthPercent());
            return true;
        }
        if (me->GetClass() == CLASS_DRUID && m_spells.druid.pSwiftmend &&
            pEmergency->GetAura(SPELL_AURA_PERIODIC_HEAL, SPELLFAMILY_DRUID, uint64(0x50)) &&
            CanTryToCastSpell(pEmergency, m_spells.druid.pSwiftmend) &&
            DoCastSpell(pEmergency, m_spells.druid.pSwiftmend) == SPELL_CAST_OK)
            return true;
        if (SpellEntry const* pSpell = SelectHealRank(pEmergency, PB_HEAL_FAST, emergencyNeed))
            if (DoCastSpell(pEmergency, pSpell) == SPELL_CAST_OK)
                return true;
        if (CastMainHeal(pEmergency, emergencyNeed))
            return true;
    }

    // 3. Mana for the healers.
    if (me->GetClass() == CLASS_DRUID && CastInnervate())
        return true;

    // 4. Several hurt.
    if (CastGroupHeal())
        return true;

    // 5. Main heal by need.
    Unit* pTarget = pNeedy ? pNeedy : pNeedyPet;
    int32 const need = pNeedy ? needyNeed : needyPetNeed;
    if (pTarget)
    {
        if ((me->IsMoving() || IsDirectHealPaused(pTarget)) && CastHealOverTime(pTarget, need))
            return true;
        if (CastMainHeal(pTarget, need))
            return true;
    }

    // 6. A tank being hit keeps a heal over time.
    for (Unit* pTank : hitTanks)
        if (CastHealOverTime(pTank, INT32_MAX))
            return true;

    return false;
}

// 27: an own heal in its last 0.5 s that would now mostly overheal (others healed the target meanwhile).
// Never a group heal: Prayer of Healing targets the priest, Chain Heal jumps on to others.
bool PartyBotAI::IsHealCastWasted(Spell const* pSpell) const
{
    std::string const& name = pSpell->m_spellInfo->SpellName[0];
    if (name == "Prayer of Healing" || name == "Chain Heal" || name == "Tranquility")
        return false;
    Unit* pTarget = me->GetMap()->GetUnit(pSpell->m_targets.getUnitTargetGuid());
    if (!pTarget)
        return false;
    // 28 stage 4: a pre-heal for a burst lands after the hit: never cancelled.
    if (pTarget->GetObjectGuid() == m_burstHealGuid && int32(m_burstHealUntilMs - WorldTimer::getMSTime()) > 0)
        return false;
    if (pTarget->GetHealth() == pTarget->GetMaxHealth())
        return true;
    if (m_role != ROLE_HEALER || !HasHealKinds(me->GetClass()) || pSpell->GetCastedTime() > 500)
        return false;
    float const amount = GetHealAmount(pTarget, pSpell->m_spellInfo, false);
    return amount > 0.0f && float(GetHealNeed(pTarget)) < amount * PB_HEAL_CANCEL_FACTOR;
}

// 23 (user 2026-11-15): the last few hits a bot took, for the death log (which spell, from whom, how much).
void PartyBotAI::OnDamageTaken(Unit* pAttacker, uint32 damage, SpellEntry const* pSpell)
{
    if (!me || !pAttacker)
        return;
    char hit[160];
    snprintf(hit, sizeof(hit), "%s %s %u (health %u)", pAttacker == me ? "self" : pAttacker->GetName(),
        pSpell ? pSpell->SpellName[0].c_str() : "melee", damage, me->GetHealth() > damage ? me->GetHealth() - damage : 0);
    m_diagLastHits.push_back(hit);
    if (m_diagLastHits.size() > PB_DEATH_LOG_HITS)
        m_diagLastHits.pop_front();
    if (m_fight.fightId) // 26: fight report, damage taken by source
    {
        m_fight.taken[pSpell ? pSpell->SpellName[0] : "melee"] += std::min(damage, me->GetHealth());
        RecordBossHit(pAttacker, pSpell, damage, true);
    }
}

// 27 taunt swap: the boss's swap spell (Firemaw Wing Buffet) landed on this tank while he was hitting it. 28 stage 4
// (Firemaw 13:12:56: three Power Word: Shields absorbed Wing Buffet on the holding tank = no damage, no swap, his
// threat halved anyway, the boss went for a healer): read from the spell hit, not from the damage.
void PartyBotAI::OnSpellHitBy(Unit* pCaster, SpellEntry const* pSpell)
{
    if (me && pCaster && pSpell && m_fight.fightId)
        RecordBossHit(pCaster, pSpell, 0, false);
    if (!me || !pCaster || !pSpell || m_role != ROLE_TANK || pCaster->GetVictim() != me || !IsBossSwapSpell(m_leaderGuid, pSpell->Id))
        return;
    m_swapHitMs = WorldTimer::getMSTime();
    m_swapBossGuid = pCaster->GetObjectGuid();
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: hit by %s of %s (swap spell): the next tank taunts", me->GetName(),
        pSpell->SpellName[0].c_str(), GetLogName(pCaster).c_str());
}

Unit* PartyBotAI::GetPreferredTarget(char const*& reason) const
{
    if (!m_orderedTargetGuid.IsEmpty())
        if (Unit* pOrdered = me->GetMap()->GetUnit(m_orderedTargetGuid))
            if (IsValidHostileTarget(pOrdered) && !IsForbiddenTarget(pOrdered))
            {
                reason = "ordered";
                return pOrdered;
            }

    if (Unit* pMark = GetFocusMarkTarget(reason))
        return pMark;
    return GetKillOrderTarget(reason); // 25
}

// The skull is always a focus mark; focusmark adds more. A mark counts only once it is fighting
// (bots never pull a marked pack on their own) and never when it is a CC mark.
Unit* PartyBotAI::GetFocusMarkTarget(char const*& reason) const
{
    Group* pGroup = me->GetGroup();
    if (!pGroup)
        return nullptr;

    auto const isUsable = [this](Unit* pTarget)
    {
        return pTarget && pTarget->IsInCombat() && IsValidHostileTarget(pTarget) && !IsForbiddenTarget(pTarget);
    };

    if (Unit* pSkull = GetMarkedTarget(RAID_TARGET_ICON_SKULL))
        if (isUsable(pSkull))
        {
            reason = "skull";
            return pSkull;
        }

    for (auto markId : m_marksToFocus)
        if (Unit* pTarget = GetMarkedTarget(markId))
            if (isUsable(pTarget))
            {
                reason = "focus mark";
                return pTarget;
            }

    return nullptr;
}

bool PartyBotAI::IsForbiddenTarget(Unit const* pTarget) const
{
    // 25: never Razorgore while an egg stands, not even on an attack order.
    if (IsUntouchableRazorgore(pTarget))
        return true;
    // 2026-11-17 (user Chromaggus: "bots don't attack him"; plan line mutation): a mutated (mind-controlled) player.
    if (pTarget->IsPlayer() && IsMutatedPlayer(pTarget))
        return true;

    if (m_orderOverridesCC && pTarget->GetObjectGuid() == m_orderedTargetGuid)
        return false;

    // F3: a boss kited by a group hunter is left to it.
    if (Player const* pKiter = GetKiterOf(pTarget))
        return pKiter != me;

    Group* pGroup = me->GetGroup();
    if (!pGroup)
        return false;

    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        PartyBotAI const* pAI = pMember ? dynamic_cast<PartyBotAI const*>(pMember->AI()) : nullptr;
        if (!pAI)
            continue;
        for (auto mark : pAI->m_marksToCC)
            if (pGroup->GetTargetWithIcon(mark) == pTarget->GetObjectGuid() &&
               !pAI->m_releasedCC.count(pTarget->GetObjectGuid()))
                return true;
    }
    return false;
}

bool PartyBotAI::IsBossTarget(Unit const* pUnit) const
{
    // 25: Razorgore while eggs stand is no boss to fight: no tank grab, backup threat or off-tank wait on him
    // (14:48 test: corner tanks froze 2 min trying to grab him after an orb re-click).
    if (IsUntouchableRazorgore(pUnit))
        return false;
    if (pUnit->GetTypeId() == TYPEID_UNIT && static_cast<Creature const*>(pUnit)->IsWorldBoss())
        return true;

    for (auto markId : m_marksToFocus)
        if (markId != RAID_TARGET_ICON_SKULL && GetMarkedTarget(markId) == pUnit)
            return true;
    return false;
}

// The boss owner is the highest-slot tank (MT, then OT1...) that is alive within 50 yd and in
// control of itself: a disoriented (Conflagration), feared or stunned MT hands the boss to OT1.
bool PartyBotAI::IsBossTankOwner(PartyBotTankSlotMap const& slots) const
{
    uint8 const mySlot = GetSlotOf(slots, me);
    for (auto const& itr : slots)
    {
        if (itr.first == me->GetObjectGuid() || (mySlot != PB_TANK_SLOT_NONE && itr.second >= mySlot))
            continue;
        Player const* pTank = ObjectAccessor::FindPlayer(itr.first);
        if (pTank && pTank->IsAlive() && pTank->IsInMap(me) && me->IsWithinDist(pTank, 50.0f) &&
           !pTank->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
            return false; // a higher tank can take it
    }
    return true;
}

// Nearest enemy attacking a group member without a tank slot, that no other tank bot is
// already going for (so off-tanks share the adds out). Bosses only: the boss owner takes them
// even when another tank is going for them.
Unit* PartyBotAI::SelectLooseEnemy(PartyBotTankSlotMap const& slots, LooseBossFilter filter) const
{
    Group* pGroup = me->GetGroup();
    Unit* pBest = nullptr;
    float bestDistance = 0.0f;

    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || pMember == me || GetSlotOf(slots, pMember) != PB_TANK_SLOT_NONE)
            continue;
        // 20b: tanks do not run out for enemies on a sweeping / camping rogue.
        if (PartyBotAI const* pRogueAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
            if (pRogueAI->HasDeviceJob() || pRogueAI->IsCamping())
                continue;

        for (auto const pAttacker : pMember->GetAttackers())
        {
            if (!IsValidHostileTarget(pAttacker) || IsForbiddenTarget(pAttacker) || !me->IsWithinDist(pAttacker, 50.0f) ||
                IsOutsideTankArea(pAttacker))
                continue;

            if (filter != PB_LOOSE_ANY && IsBossTarget(pAttacker) != (filter == PB_LOOSE_BOSSES_ONLY))
                continue;

            bool claimed = false;
            for (GroupReference* itr2 = pGroup->GetFirstMember(); filter != PB_LOOSE_BOSSES_ONLY && itr2 != nullptr; itr2 = itr2->next())
            {
                Player* pOther = itr2->getSource();
                if (pOther && pOther != me && pOther->AI() && pOther->GetVictim() == pAttacker &&
                    GetSlotOf(slots, pOther) != PB_TANK_SLOT_NONE)
                {
                    claimed = true;
                    break;
                }
            }
            if (claimed)
                continue;

            float const distance = me->GetDistance(pAttacker);
            if (!pBest || distance < bestDistance)
            {
                pBest = pAttacker;
                bestDistance = distance;
            }
        }
    }

    return pBest;
}

// Taunts an enemy that attacks someone else, but never one that attacks another tank
// (bot or player). Area taunts only when this bot is the only tank.
bool PartyBotAI::TauntIfAllowed(Unit* pEnemy, PartyBotTankSlotMap const& slots, bool otherTanks)
{
    Unit* pEnemyVictim = pEnemy->GetVictim();
    if (!pEnemyVictim || pEnemyVictim == me)
        return false;

    if (GetSlotOf(slots, pEnemyVictim) != PB_TANK_SLOT_NONE)
        return false;

    // 2026-11-17 15:3x (Firemaw evade 15:30:59: a tank on the doorway backup spot taunted him with this generic taunt, he could not
    // reach it): tanks onspot: a world boss is taunted only by a tank standing on a front spot.
    if (IsBossTarget(pEnemy) && (!IsOnFrontSpot() || !IsStandingOnSpot()))
        return false;

    // 20b: taunt-immune creatures (DB immunity_flags 0x02, e.g. Broodlord): taunts do nothing (01:33
    // test: 12 taunts, boss never moved); only threat from attacks gets them back.
    if (Creature const* pCreature = pEnemy->ToCreature())
        if (pCreature->HasImmunityFlag(CREATURE_IMMUNITY_TAUNT))
        {
            if (m_tauntImmuneLoggedGuid != pEnemy->GetObjectGuid())
            {
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: %s is taunt-immune, builds threat with attacks only",
                    me->GetName(), GetLogName(pEnemy).c_str());
                m_tauntImmuneLoggedGuid = pEnemy->GetObjectGuid();
            }
            return false;
        }

    // Several tanks on the same enemy: only the highest slot (MT, then OT1...) taunts it.
    uint8 const mySlot = GetSlotOf(slots, me);
    for (GroupReference* itr = me->GetGroup()->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pOther = itr->getSource();
        if (!pOther || pOther == me || pOther->GetVictim() != pEnemy || !pOther->IsAlive() ||
            pOther->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
            continue;
        uint8 const otherSlot = GetSlotOf(slots, pOther);
        if (otherSlot != PB_TANK_SLOT_NONE && (mySlot == PB_TANK_SLOT_NONE || otherSlot < mySlot))
            return false;
    }

    for (auto const& pSpellEntry : m_spellListTaunt)
    {
        if (otherTanks && pSpellEntry->IsAreaOfEffectSpell())
            continue;

        if (CanTryToCastSpell(pEnemy, pSpellEntry) &&
            DoCastSpell(pEnemy, pSpellEntry) == SPELL_CAST_OK)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: taunts %s off %s", me->GetName(),
                GetLogName(pEnemy).c_str(), GetLogName(pEnemyVictim).c_str());
            return true;
        }
    }
    return false;
}

// Tank threat on an enemy divided by the highest threat anyone else has on it. withFloor: that
// highest threat is at least a level-based floor, so an enemy nobody else hit yet is not safe
// until the tank built some; without it the lead shows real danger (an enemy about to switch).
float PartyBotAI::GetThreatLead(Unit* pEnemy, bool withFloor) const
{
    if (!pEnemy->CanHaveThreatList())
        return 100.0f;

    float myThreat = 0.0f;
    float othersMax = withFloor ? me->GetLevel() * PB_TANK_THREAT_FLOOR : 0.0f;
    for (auto const* pRef : pEnemy->GetThreatManager().getThreatList())
    {
        if (pRef->getUnitGuid() == me->GetObjectGuid())
            myThreat = pRef->getThreat();
        else
            othersMax = std::max(othersMax, pRef->getThreat());
    }
    if (othersMax <= 0.0f)
        return 100.0f;
    return myThreat / othersMax;
}

// Tab-tanking over the enemies attacking this tank (in melee reach):
// - an enemy about to be pulled by someone else (real lead < 1.15) gets the tank at once,
//   unless the current target is in the same danger;
// - otherwise, once the current target is safe (lead >= 1.5), the tank moves to the least
//   safe enemy. It keeps hitting a target until it is safe, so it rotates over the pack and
//   comes back to the one the damage dealers focus. Returns the (new) victim.
Unit* PartyBotAI::TabForThreat(Unit* pVictim)
{
    if (!pVictim || pVictim->GetVictim() != me)
        return pVictim;

    bool const victimSafe = GetThreatLead(pVictim, true) >= PB_TANK_SAFE_LEAD;
    bool const victimInDanger = GetThreatLead(pVictim, false) < PB_TANK_DANGER_LEAD;

    Unit* pBest = nullptr;
    float bestLead = PB_TANK_SAFE_LEAD;
    bool bestInDanger = false;
    for (auto const pAttacker : me->GetAttackers())
    {
        if (pAttacker == pVictim || pAttacker->GetVictim() != me ||
           !IsValidHostileTarget(pAttacker) || IsForbiddenTarget(pAttacker) ||
            pAttacker->HasBreakableByDamageCrowdControlAura() ||
           !me->CanReachWithMeleeAutoAttack(pAttacker))
            continue;

        float const realLead = GetThreatLead(pAttacker, false);
        if (realLead < PB_TANK_DANGER_LEAD)
        {
            if (!victimInDanger && (!bestInDanger || realLead < bestLead))
            {
                pBest = pAttacker;
                bestLead = realLead;
                bestInDanger = true;
            }
            continue;
        }

        float const lead = GetThreatLead(pAttacker, true);
        if (victimSafe && !bestInDanger && lead < bestLead)
        {
            pBest = pAttacker;
            bestLead = lead;
        }
    }

    if (!pBest)
        return pVictim;

    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: leaves %s, builds threat on %s (lead %.2f%s)",
        me->GetName(), GetLogName(pVictim).c_str(), GetLogName(pBest).c_str(), bestLead, bestInDanger ? ", about to be pulled" : "");
    me->AttackStop(true);
    AttackStart(pBest);
    return pBest;
}

// Tank role duty. "Mark" below = the preferred target: attack/pull order, else skull, else a
// focus mark (GetPreferredTarget).
// - Mark + single focus: only the mark (raids).
// - Otherwise the tank always goes for loose enemies (attacking a group member without a tank
//   slot): it switches to them, taunts and builds threat. With a mark it leaves the mark
//   while the mark attacks this tank or another tank, and returns once the mark hits someone else.
// - Between loose enemies it builds threat on every enemy hitting it (TabForThreat).
bool PartyBotAI::UpdateTankDuty()
{
    PartyBotTankSlotMap const& slots = GetTankSlots();
    uint8 const mySlot = GetSlotOf(slots, me);
    if (mySlot != m_loggedTankSlot)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: slot %s -> %s", me->GetName(),
            GetTankSlotName(m_loggedTankSlot).c_str(), GetTankSlotName(mySlot).c_str());
        m_loggedTankSlot = mySlot;
    }

    bool otherTanks = false;
    for (auto const& itr : slots)
        if (itr.first != me->GetObjectGuid())
            otherTanks = true;

    Unit* pVictim = me->GetVictim();
    if (pVictim && !IsValidHostileTarget(pVictim))
        pVictim = nullptr;

    char const* markReason = "";
    Unit* pMark = GetPreferredTarget(markReason);
    if (pMark && m_singleFocus)
    {
        if (pVictim != pMark)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Target] %s: %s -> %s (%s, singlefocus)", me->GetName(),
                pVictim ? GetLogName(pVictim).c_str() : "none", GetLogName(pMark).c_str(), markReason);
            me->AttackStop(true);
            AttackStart(pMark);
        }
        return TauntIfAllowed(pMark, slots, otherTanks);
    }

    // Boss rule (19b, 19g): a tank stays on a boss while it holds it, and the boss owner (MT) also
    // while the boss is loose. Marks, pull and attack orders, loose adds and threat rescue never
    // pull it off (only singlefocus above does): other tanks take them. Loose bosses go to the owner.
    bool const bossOwner = IsBossTankOwner(slots);
    if (pVictim && IsBossTarget(pVictim) &&
       (pVictim->GetVictim() == me ||
       (bossOwner && GetSlotOf(slots, pVictim->GetVictim()) == PB_TANK_SLOT_NONE)))
    {
        if (m_heldBossGuid != pVictim->GetObjectGuid())
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s (%s): stays on boss %s", me->GetName(),
                GetTankSlotName(mySlot).c_str(), GetLogName(pVictim).c_str());
            m_heldBossGuid = pVictim->GetObjectGuid();
        }
        // An add no other tank goes for is left to the group (CC, damage dealers).
        if (Unit* pLoose = SelectLooseEnemy(slots, PB_LOOSE_NO_BOSSES))
            if (m_looseAddLoggedGuid != pLoose->GetObjectGuid())
            {
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: keeps boss %s, no free off-tank for %s (attacks %s)",
                    me->GetName(), GetLogName(pVictim).c_str(), GetLogName(pLoose).c_str(),
                    pLoose->GetVictim() ? pLoose->GetVictim()->GetName() : "nobody");
                m_looseAddLoggedGuid = pLoose->GetObjectGuid();
            }
        return TauntIfAllowed(pVictim, slots, otherTanks);
    }
    m_heldBossGuid.Clear();

    if (bossOwner)
    {
        if (Unit* pBoss = SelectLooseEnemy(slots, PB_LOOSE_BOSSES_ONLY))
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s (%s): grabs boss %s from %s", me->GetName(),
                GetTankSlotName(mySlot).c_str(), GetLogName(pBoss).c_str(),
                pBoss->GetVictim() ? pBoss->GetVictim()->GetName() : "nobody");
            me->AttackStop(true);
            AttackStart(pBoss);
            m_heldBossGuid = pBoss->GetObjectGuid();
            return TauntIfAllowed(pBoss, slots, otherTanks);
        }
    }

    // 20b (user 2026-11-14 01:37, 09:45): a taunt-immune boss on someone else: every slotted tank keeps
    // hitting him, so after Knock Away (-50% threat on the holder) the next highest threat is a tank,
    // not a damage dealer. Loose adds are left to the damage dealers meanwhile.
    if (mySlot != PB_TANK_SLOT_NONE)
        if (Unit* pBoss = FindTauntImmuneBossFighting())
        {
            if (pVictim != pBoss)
            {
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s (%s): backup threat on taunt-immune %s (held by %s)",
                    me->GetName(), GetTankSlotName(mySlot).c_str(), GetLogName(pBoss).c_str(), pBoss->GetVictim()->GetName());
                me->AttackStop(true);
                AttackStart(pBoss);
            }
            return false; // tank rotation on the boss
        }

    // With a mark: free to leave it while it is covered - on us (even with a thin threat lead:
    // enemies already hitting group members come first) or held by another tank. A boss mark is
    // left to the boss owner.
    Unit* pMarkVictim = pMark ? pMark->GetVictim() : nullptr;
    bool const markHeld = (pMarkVictim &&
        (pMarkVictim == me || GetSlotOf(slots, pMarkVictim) != PB_TANK_SLOT_NONE)) ||
        (pMark && !bossOwner && IsBossTarget(pMark));
    // Back to the mark when it hits someone else; a mark that fights nobody yet (pull target on its
    // way, or not pulled) waits until no loose enemy is left.
    LooseBossFilter const looseFilter = bossOwner ? PB_LOOSE_ANY : PB_LOOSE_NO_BOSSES;
    if (pMark && pVictim != pMark && !markHeld && (pMarkVictim || !SelectLooseEnemy(slots, looseFilter)))
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Target] %s: %s -> %s (%s)", me->GetName(),
            pVictim ? GetLogName(pVictim).c_str() : "none", GetLogName(pMark).c_str(), markReason);
        me->AttackStop(true);
        AttackStart(pMark);
        return TauntIfAllowed(pMark, slots, otherTanks);
    }

    // Grab a loose enemy unless the current target is one already (a loose boss counts only for
    // the boss owner).
    bool const victimIsLoose = pVictim && pVictim->GetVictim() && pVictim->GetVictim() != me &&
        GetSlotOf(slots, pVictim->GetVictim()) == PB_TANK_SLOT_NONE && (bossOwner || !IsBossTarget(pVictim));
    if (!victimIsLoose)
    {
        if (Unit* pLoose = SelectLooseEnemy(slots, looseFilter))
        {
            if (pLoose != pVictim)
            {
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s (%s): grabs %s from %s", me->GetName(),
                    GetTankSlotName(mySlot).c_str(), GetLogName(pLoose).c_str(),
                    pLoose->GetVictim() ? pLoose->GetVictim()->GetName() : "nobody");
                me->AttackStop(true);
                AttackStart(pLoose);
                pVictim = pLoose;
            }
        }
    }

    if (!pVictim)
        return false;

    pVictim = TabForThreat(pVictim);

    if ((bossOwner || !IsBossTarget(pVictim)) && TauntIfAllowed(pVictim, slots, otherTanks))
        return true;
    return pMark && (bossOwner || !IsBossTarget(pMark)) && TauntIfAllowed(pMark, slots, otherTanks);
}

// Damaging area spells only: fears, roots, stuns and spells without damage (shouts, taunts) are left
// to the class code.
bool PartyBotAI::IsDamageAreaSpell(SpellEntry const* pSpellEntry)
{
    if (!pSpellEntry->IsAreaOfEffectSpell() || pSpellEntry->IsPositiveSpell())
        return false;

    bool damage = false;
    for (uint32 i = 0; i < MAX_EFFECT_INDEX; ++i)
    {
        switch (pSpellEntry->EffectApplyAuraName[i])
        {
            case SPELL_AURA_MOD_FEAR:
            case SPELL_AURA_MOD_ROOT:
            case SPELL_AURA_MOD_STUN:
            case SPELL_AURA_MOD_CONFUSE:
                return false;
            case SPELL_AURA_PERIODIC_DAMAGE:
                damage = true;
                break;
        }
        switch (pSpellEntry->Effect[i])
        {
            case SPELL_EFFECT_SCHOOL_DAMAGE:
            case SPELL_EFFECT_HEALTH_LEECH:
            case SPELL_EFFECT_WEAPON_DAMAGE_NOSCHOOL:
            case SPELL_EFFECT_WEAPON_PERCENT_DAMAGE:
            case SPELL_EFFECT_WEAPON_DAMAGE:
            case SPELL_EFFECT_NORMALIZED_WEAPON_DMG:
                damage = true;
                break;
        }
    }
    return damage;
}

bool PartyBotAI::CastAreaOfEffectSpell(Unit* pTarget)
{
    for (auto const& pSpell : m_spells.raw.spells)
    {
        if (!pSpell || !IsDamageAreaSpell(pSpell) || !pSpell->IsTargetInRange(me, pTarget))
            continue;

        if (!CanTryToCastSpell(pTarget, pSpell) || DoCastSpell(pTarget, pSpell) != SPELL_CAST_OK)
            continue;

        if (m_aoeMode == PB_AOE_FORCED)
        {
            // Name crowd-controlled or CC-marked enemies inside the area.
            std::list<Unit*> targets;
            me->GetEnemyListInRadiusAround(GetAreaCenter(me, pTarget, pSpell), GetAreaRadius(pSpell), targets);
            for (auto const& pEnemy : targets)
                if (pEnemy->HasBreakableByDamageCrowdControlAura() || IsForbiddenTarget(pEnemy))
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[AoE] %s: AoE forced, CC mob hit (%s by %s)",
                        me->GetName(), GetLogName(pEnemy).c_str(), pSpell->SpellName[0].c_str());
        }
        return true;
    }
    return false;
}

Unit* PartyBotAI::GetCCMarkedEnemyNearby() const
{
    Group* pGroup = me->GetGroup();
    if (!pGroup)
        return nullptr;

    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        PartyBotAI const* pAI = pMember ? dynamic_cast<PartyBotAI const*>(pMember->AI()) : nullptr;
        if (!pAI)
            continue;
        for (auto mark : pAI->m_marksToCC)
        {
            Unit* pEnemy = GetMarkedTarget(mark);
            if (pEnemy && pEnemy->IsAlive() && pEnemy->IsInMap(me) &&
                me->IsWithinDistInMap(pEnemy, PB_AOE_CC_MARK_RANGE) && IsForbiddenTarget(pEnemy))
                return pEnemy;
        }
    }
    return nullptr;
}

void PartyBotAI::SetAoEMode(PartyBotAoEMode mode, char const* why)
{
    static char const* const names[] = { "auto", "on", "off" };
    if (mode == m_aoeMode)
        return;

    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[AoE] %s: aoe %s -> %s (%s)", me->GetName(), names[m_aoeMode],
        names[mode], why);
    m_aoeMode = mode;
    m_forcedAoEFought = false;
}

void PartyBotAI::EndForcedAoE(char const* why)
{
    if (m_aoeMode == PB_AOE_FORCED)
        SetAoEMode(PB_AOE_AUTO, why);
}

// Forced AoE lasts one fight: it ends once the bot has fought and is out of combat (pack dead).
void PartyBotAI::UpdateForcedAoE()
{
    if (m_aoeMode != PB_AOE_FORCED)
        return;

    if (me->IsInCombat())
        m_forcedAoEFought = true;
    else if (m_forcedAoEFought)
        EndForcedAoE("fight over");
}

// Task 18b shared interrupts.
// Interrupts with a cooldown above this are "long" (Counterspell, Silence, Bash): used only when
// no short one (Kick, Pummel, Shield Bash, Earth Shock) of the group is ready for that cast.
static uint32 const PB_INTERRUPT_LONG_COOLDOWN = 15 * IN_MILLISECONDS;
// A long interrupt still fires when less than this is left of the cast.
static uint32 const PB_INTERRUPT_LAST_CHANCE = 1 * IN_MILLISECONDS;
// How long a claimed cast stays reserved for the bot that interrupted it.
static uint32 const PB_INTERRUPT_CLAIM_TIME = 1500;

struct PartyBotInterruptClaim
{
    ObjectGuid botGuid;
    uint32 spellId;
    uint32 claimTime;
};
// Enemy caster -> the bot that interrupted its current cast. Shared by all bots (map threads).
static std::mutex s_interruptClaimsLock;
static std::map<ObjectGuid, PartyBotInterruptClaim> s_interruptClaims;

// The enemy's cast that an interrupt would stop (same rule as Spell::EffectInterruptCast:
// silence-type spells with a cast time, or channels that actions cancel), or nullptr.
static Spell const* GetInterruptibleCast(Unit const* pCaster)
{
    if (Spell const* pSpell = pCaster->GetCurrentSpell(CURRENT_GENERIC_SPELL))
    {
        if (pSpell->GetCastTime() > 0 && pSpell->getState() == SPELL_STATE_PREPARING &&
            pSpell->m_spellInfo->PreventionType == SPELL_PREVENTION_TYPE_SILENCE &&
            pSpell->m_spellInfo->HasSpellInterruptFlag(SPELL_INTERRUPT_FLAG_DAMAGE_PUSHBACK))
            return pSpell;
    }
    if (Spell const* pSpell = pCaster->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
    {
        if (pSpell->getState() == SPELL_STATE_CASTING &&
            pSpell->m_spellInfo->PreventionType == SPELL_PREVENTION_TYPE_SILENCE &&
            pSpell->m_spellInfo->HasChannelInterruptFlag(AURA_INTERRUPT_ACTION_CANCELS))
            return pSpell;
    }
    return nullptr;
}

// True if another bot already interrupted this cast (claims of ended casts are dropped).
static bool IsInterruptClaimed(Unit const* pCaster, uint32 spellId)
{
    std::lock_guard<std::mutex> guard(s_interruptClaimsLock);
    uint32 const now = WorldTimer::getMSTime();
    for (auto itr = s_interruptClaims.begin(); itr != s_interruptClaims.end();)
    {
        if (WorldTimer::getMSTimeDiff(itr->second.claimTime, now) >= PB_INTERRUPT_CLAIM_TIME)
            itr = s_interruptClaims.erase(itr);
        else
            ++itr;
    }
    auto itr = s_interruptClaims.find(pCaster->GetObjectGuid());
    return itr != s_interruptClaims.end() && itr->second.spellId == spellId;
}

static void ClaimInterrupt(Unit const* pCaster, uint32 spellId, ObjectGuid botGuid)
{
    std::lock_guard<std::mutex> guard(s_interruptClaimsLock);
    s_interruptClaims[pCaster->GetObjectGuid()] = { botGuid, spellId, WorldTimer::getMSTime() };
}

SpellEntry const* PartyBotAI::GetReadyInterrupt(Unit* pCaster, bool shortCooldownOnly) const
{
    if (m_role == ROLE_HEALER || m_preventCasting)
        return nullptr;

    SpellEntry const* candidates[2] = { nullptr, nullptr };
    switch (me->GetClass())
    {
        case CLASS_WARRIOR: // Pummel needs Berserker Stance, Shield Bash a shield (no stance dancing)
            candidates[0] = m_spells.warrior.pPummel;
            if (IsWearingShield(me))
                candidates[1] = m_spells.warrior.pShieldBash;
            break;
        case CLASS_ROGUE:
            candidates[0] = m_spells.rogue.pKick;
            break;
        case CLASS_SHAMAN:
            candidates[0] = m_spells.shaman.pEarthShock;
            break;
        case CLASS_MAGE:
            candidates[0] = m_spells.mage.pCounterspell;
            break;
        case CLASS_PRIEST:
            candidates[0] = m_spells.priest.pSilence;
            break;
        case CLASS_DRUID: // Bear Form only (the shapeshift check in CanTryToCastSpell)
            candidates[0] = m_spells.druid.pBash;
            break;
    }

    for (SpellEntry const* pSpellEntry : candidates)
    {
        if (!pSpellEntry)
            continue;
        if (shortCooldownOnly &&
            std::max(pSpellEntry->RecoveryTime, pSpellEntry->CategoryRecoveryTime) > PB_INTERRUPT_LONG_COOLDOWN)
            continue;
        if (CanTryToCastSpell(pCaster, pSpellEntry) && me->IsWithinLOSInMap(pCaster))
            return pSpellEntry;
    }
    return nullptr;
}

bool PartyBotAI::GroupHasShortInterruptReady(Unit* pCaster) const
{
    Group* pGroup = me->GetGroup();
    if (!pGroup)
        return false;

    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || pMember == me || !pMember->IsAlive() || !pMember->IsInWorld() ||
            pMember->GetMap() != me->GetMap() || pMember->IsNonMeleeSpellCasted(false, false, true))
            continue;

        if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
        {
            if (!pAI->IsPullWaiting() && pAI->GetReadyInterrupt(pCaster, true))
                return true;
        }
    }
    return false;
}

bool PartyBotAI::UpdateInterrupts()
{
    if (m_role == ROLE_HEALER || m_preventCasting)
        return false;

    Group* pGroup = me->GetGroup();
    if (!pGroup)
        return false;

    // Enemies fighting the group: everyone attacking a member, and every member's target.
    // Own target first.
    std::vector<Unit*> enemies;
    auto addEnemy = [&](Unit* pUnit)
    {
        if (pUnit && pUnit->IsAlive() && std::find(enemies.begin(), enemies.end(), pUnit) == enemies.end())
            enemies.push_back(pUnit);
    };
    addEnemy(me->GetVictim());
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || !pMember->IsInWorld() || pMember->GetMap() != me->GetMap())
            continue;
        addEnemy(pMember->GetVictim());
        for (Unit* pAttacker : pMember->GetAttackers())
            addEnemy(pAttacker);
    }

    for (Unit* pCaster : enemies)
    {
        // Under crowd control or a CC mark: left to the crowd control.
        if (!IsValidHostileTarget(pCaster) || IsForbiddenTarget(pCaster))
            continue;

        Spell const* pCast = GetInterruptibleCast(pCaster);
        if (!pCast || IsInterruptClaimed(pCaster, pCast->m_spellInfo->Id))
            continue;

        SpellEntry const* pInterrupt = GetReadyInterrupt(pCaster, false);
        if (!pInterrupt)
            continue;

        // Long cooldown: leave the cast to a short interrupt of the group, unless it is about to land.
        if (std::max(pInterrupt->RecoveryTime, pInterrupt->CategoryRecoveryTime) > PB_INTERRUPT_LONG_COOLDOWN &&
            pCast->GetCastedTime() > PB_INTERRUPT_LAST_CHANCE && GroupHasShortInterruptReady(pCaster))
            continue;

        uint32 const castSpellId = pCast->m_spellInfo->Id;
        std::string const castName = pCast->m_spellInfo->SpellName[0];
        uint32 const timeLeft = pCast->GetCastedTime();
        if (DoCastSpell(pCaster, pInterrupt) == SPELL_CAST_OK)
        {
            ClaimInterrupt(pCaster, castSpellId, me->GetObjectGuid());
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Interrupt] %s: %s -> %s (%s, %.1f s left)%s", me->GetName(),
                pInterrupt->SpellName[0].c_str(), GetLogName(pCaster).c_str(), castName.c_str(), timeLeft / 1000.0f,
                pCaster == me->GetVictim() ? "" : " [not own target]");
            return true;
        }
    }
    return false;
}

void PartyBotAI::UpdateInCombatAI()
{
    if (!IsInDuel() && UpdateInterrupts())
        return;

    if (!IsInDuel())
    {
        if (m_role == ROLE_TANK)
        {
            if (UpdateTankDuty())
                return;
        }
        else if (!HealsBeforeCC() && CrowdControlMarkedTargets())
            return;
    }

    if (CheckForDispelTargets())
        return;

    // Melee and tanks that may not move (stay, move-here spot, toggle): an enemy out of melee
    // reach is shot with the ranged weapon (bow, gun, crossbow, thrown) instead.
    if (!CanMoveOnOwn() && (m_role == ROLE_MELEE_DPS || m_role == ROLE_TANK))
        if (Unit* pVictim = me->GetVictim())
            if (!me->CanReachWithMeleeAutoAttack(pVictim) && ShootRangedWeapon(pVictim))
                return;

    // Area spells of damage dealers: auto on a pack of PartyBot.AutoAoE.MinTargets+ enemies around
    // the target, forced on any pack. CanTryToCastSpell keeps the crowd control and not-yet-pulled
    // rules (forced: not-yet-pulled only).
    if (GetEffectiveAoEMode() != PB_AOE_OFF && !IsInDuel() && (m_role == ROLE_MELEE_DPS || m_role == ROLE_RANGE_DPS))
    {
        if (Unit* pVictim = me->GetVictim())
        {
            uint32 const minTargets = m_aoeMode == PB_AOE_FORCED ? 1 :
                sWorld.getConfig(CONFIG_UINT32_PARTY_BOT_AUTO_AOE_MIN_TARGETS);
            if (me->GetEnemyCountInRadiusAround(pVictim, PB_AUTO_AOE_RADIUS) >= minTargets &&
                CastAreaOfEffectSpell(pVictim))
                return;
        }
    }

    if (UpdateHealJob())
        return;

    // 2026-11-17 (user Chromaggus: "Red-afflicted players at low health get healed first after the tanks"; plan line healfirst):
    if (m_role == ROLE_HEALER && UpdateHealFirst())
        return;

    // 2026-11-17 (user Chromaggus: pets "come back with them"): the pet that hid with this bot attacks its target again
    // (warlock pets get no other order during a fight; the hunter's rotation sends its pet too).
    if (m_petHid)
        if (Unit* pVictim = me->GetVictim())
            if (Pet* pPet = me->GetPet())
            {
                if (pPet->IsAlive() && !pPet->GetVictim())
                    CommandPetAttack(pVictim);
                if (!pPet->IsAlive() || pPet->GetVictim())
                {
                    m_petHid = false;
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pet] %s: %s back in the fight", me->GetName(), GetLogName(pPet).c_str());
                }
            }

    // 2026-11-17 (plan line shimmer): the spell of the school the boss is weak to now.
    if (m_role == ROLE_RANGE_DPS)
        if (Unit* pVictim = me->GetVictim())
            if (CastShimmerSpell(pVictim))
                return;

    switch (me->GetClass())
    {
        case CLASS_PALADIN:
            UpdateInCombatAI_Paladin();
            break;
        case CLASS_SHAMAN:
            UpdateInCombatAI_Shaman();
            break;
        case CLASS_HUNTER:
            UpdateInCombatAI_Hunter();
            break;
        case CLASS_MAGE:
            UpdateInCombatAI_Mage();
            break;
        case CLASS_PRIEST:
            UpdateInCombatAI_Priest();
            break;
        case CLASS_WARLOCK:
            UpdateInCombatAI_Warlock();
            break;
        case CLASS_WARRIOR:
            UpdateInCombatAI_Warrior();
            break;
        case CLASS_ROGUE:
            UpdateInCombatAI_Rogue();
            break;
        case CLASS_DRUID:
            UpdateInCombatAI_Druid();
            break;
    }

    if (me->GetVictim() && !HoldDpsCooldowns())
        UseTrinketEffects();
}

// 2026-11-17 (user Chromaggus: "dispels by type, Black first, then players with the most afflictions"): every dispel spell
// this bot has (mage Remove Lesser Curse, druid Remove Curse + Abolish/Cure Poison, priest Dispel Magic + Abolish Disease,
// shaman Cure Disease + Cure Poison, paladin Cleanse) against every group member it reaches (30 yd, sight): a player with
// the plan's first aura that this spell removes comes first, then the most plan auras, then the most important removable one.
static uint32 GetSpellDispelMask(SpellEntry const* pSpell)
{
    uint32 mask = 0;
    for (uint8 i = 0; i < MAX_EFFECT_INDEX; ++i)
        if (pSpell->Effect[i] == SPELL_EFFECT_DISPEL)
            mask |= Spells::GetDispellMask(DispelType(pSpell->EffectMiscValue[i]));
    return mask;
}

bool PartyBotAI::CastPlanDispel(PartyBotPlanExtras const& extras)
{
    std::vector<SpellEntry const*> spells;
    switch (me->GetClass())
    {
        case CLASS_PALADIN: spells = { m_spells.paladin.pCleanse }; break;
        case CLASS_SHAMAN: spells = { m_spells.shaman.pCureDisease, m_spells.shaman.pCurePoison }; break;
        case CLASS_MAGE: spells = { m_spells.mage.pRemoveLesserCurse }; break;
        case CLASS_PRIEST: spells = { m_spells.priest.pDispelMagic, m_spells.priest.pAbolishDisease }; break;
        case CLASS_DRUID: spells = { m_spells.druid.pRemoveCurse,
            m_spells.druid.pAbolishPoison ? m_spells.druid.pAbolishPoison : m_spells.druid.pCurePoison }; break;
        default: return false;
    }
    Group* pGroup = me->GetGroup();
    if (!pGroup)
        return false;
    SpellEntry const* pBestSpell = nullptr;
    Player* pBest = nullptr;
    int32 bestScore = 0;
    std::string bestWhy;
    for (SpellEntry const* pSpell : spells)
    {
        if (!pSpell)
            continue;
        uint32 const mask = GetSpellDispelMask(pSpell);
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        {
            Player* pMember = itr->getSource();
            if (!pMember || !pMember->IsInMap(me) || !me->IsValidHelpfulTarget(pMember) || pMember->IsGameMaster() ||
                !me->IsWithinDist(pMember, 30.0f) || !IsValidDispelTarget(pMember, pSpell) || !me->IsWithinLOSInMap(pMember))
                continue;
            int32 count = 0, removable = -1;
            for (size_t i = 0; i < extras.dispelOrder.size(); ++i)
                if (SpellAuraHolder const* pHolder = pMember->GetSpellAuraHolder(extras.dispelOrder[i]))
                {
                    ++count;
                    if (removable < 0 && ((1 << pHolder->GetSpellProto()->Dispel) & mask))
                        removable = int32(i);
                }
            // Any other harmful aura this spell removes still counts (lowest).
            // 2026-11-17 (user: "Black first, then disease on Red-afflicted players, then the most afflictions"): the strict
            // auras (before "most") by their order, then the number of listed auras.
            int32 const strict = int32(extras.dispelStrict);
            PartyBotAI const* pMemberAI = dynamic_cast<PartyBotAI const*>(pMember->AI());
            bool const memberHealer = pMemberAI ? pMemberAI->m_role == ROLE_HEALER : false;
            bool const strictHere = removable >= 0 && removable < strict && (memberHealer ||
                std::find(extras.dispelHealerOnly.begin(), extras.dispelHealerOnly.end(), extras.dispelOrder[removable]) == extras.dispelHealerOnly.end());
            int32 const score = (strictHere ? (strict - removable) * 100000 : 0) + count * 1000 + (removable >= 0 ? 100 - removable : 1);
            if (score > bestScore && CanTryToCastSpell(pMember, pSpell))
            {
                bestScore = score;
                pBest = pMember;
                pBestSpell = pSpell;
                SpellEntry const* pAura = removable >= 0 ? sSpellMgr.GetSpellEntry(extras.dispelOrder[removable]) : nullptr;
                bestWhy = (pAura ? pAura->SpellName[0] : std::string("other debuff")) + ", " + std::to_string(count) + " listed on him";
            }
        }
    }
    if (!pBest || DoCastSpell(pBest, pBestSpell) != SPELL_CAST_OK)
        return false;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Dispel] %s: %s on %s (%s)", me->GetName(), pBestSpell->SpellName[0].c_str(), pBest->GetName(),
        bestWhy.c_str());
    return true;
}

// 2026-11-17 (user Chromaggus: "felhunters Devour Magic"): this warlock's felhunter eats a magic plan aura (Blue) off the
// group member with the most plan auras it reaches (30 yd, sight of the pet). Returns true when the pet cast.
bool PartyBotAI::UpdateFelhunterDispel(PartyBotPlanExtras const& extras)
{
    if (me->GetClass() != CLASS_WARLOCK)
        return false;
    Pet* pPet = me->GetPet();
    if (!pPet || !pPet->IsAlive() || pPet->IsNonMeleeSpellCasted(false) || pPet->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
        return false;
    SpellEntry const* pDevour = nullptr;
    for (uint32 id : { 19736u, 19734u, 19731u, 19505u }) // Devour Magic rank 4 .. 1
        if (pPet->HasSpell(id))
        {
            pDevour = sSpellMgr.GetSpellEntry(id);
            break;
        }
    if (!pDevour || !pPet->IsSpellReady(pDevour))
        return false;
    Group* pGroup = me->GetGroup();
    if (!pGroup)
        return false;
    Player* pBest = nullptr;
    uint32 bestCount = 0;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || !pMember->IsAlive() || !pMember->IsInMap(me) || pMember->IsGameMaster() || !pPet->IsWithinDist(pMember, 30.0f) ||
            !pPet->IsWithinLOSInMap(pMember))
            continue;
        bool magic = false;
        uint32 count = 0;
        for (uint32 aura : extras.dispelOrder)
            if (SpellAuraHolder const* pHolder = pMember->GetSpellAuraHolder(aura))
            {
                ++count;
                if (pHolder->GetSpellProto()->Dispel == DISPEL_MAGIC)
                    magic = true;
            }
        if (magic && count > bestCount)
        {
            bestCount = count;
            pBest = pMember;
        }
    }
    if (!pBest || pPet->CastSpell(pBest, pDevour, false) != SPELL_CAST_OK)
        return false;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Dispel] %s: felhunter %s on %s (%u listed auras)", me->GetName(), pDevour->SpellName[0].c_str(),
        pBest->GetName(), bestCount);
    return true;
}

// 2026-11-17 (user Chromaggus: "Skin Shimmer school switching"; plan line shimmer <aura> <school> ..): when the target has one
// of the listed auras (Chromaggus: -76% from every magic school, +1100% from one), a caster damage dealer casts its spell of
// that school (mage fire/frost/arcane, warlock shadow/fire, shaman nature/fire/frost, druid nature/arcane, priest shadow, hunter
// arcane/nature). A school
// it has no spell for: its normal rotation. Panel switch "School switch" off: normal rotation.
bool PartyBotAI::CastShimmerSpell(Unit* pVictim)
{
    uint32 school = UINT32_MAX;
    PartyBotPlanExtras const extras = GetBossExtras(m_leaderGuid);
    if (extras.shimmer.empty())
        return false;
    for (auto const& entry : extras.shimmer)
        if (pVictim->HasAura(entry.first))
            school = entry.second;
    if (school == UINT32_MAX)
        return false;
    // 2026-11-18 (user round 3: "during Frost vulnerability I see 0 Frostbolts"; kill 12:31: the bots switched on the real aura,
    // BigWigs guesses the school from the first 550+ hit after the emote, often a spell of the old school still in flight):
    // the panel shows the real school from the aura (the first bot that sees a new one tells the leader).
    {
        static std::map<ObjectGuid, uint32> s_shownSchool;
        auto const shown = s_shownSchool.find(pVictim->GetObjectGuid());
        if (shown == s_shownSchool.end() || shown->second != school)
        {
            s_shownSchool[pVictim->GetObjectGuid()] = school;
            static char const* const names[] = { "Physical", "Holy", "Fire", "Nature", "Frost", "Shadow", "Arcane" };
            if (Player* pLeader = ObjectAccessor::FindPlayer(m_leaderGuid))
                if (pLeader->GetSession() && !pLeader->GetSession()->GetBot())
                    ChatHandler(pLeader).SendSysMessage((std::string("BP~weak~") + (school < 7 ? names[school] : "?") + "~" +
                        pVictim->GetName()).c_str());
        }
    }
    if (!extras.shimmerOn)
        return false;
    std::vector<SpellEntry const*> spells; // in order; m_spells is one union per class
    switch (me->GetClass())
    {
        case CLASS_MAGE:
            if (school == SPELL_SCHOOL_FIRE) spells = { m_spells.mage.pFireball, m_spells.mage.pFireBlast, m_spells.mage.pScorch };
            else if (school == SPELL_SCHOOL_FROST) spells = { m_spells.mage.pFrostbolt };
            else if (school == SPELL_SCHOOL_ARCANE) spells = { m_spells.mage.pArcaneMissiles };
            break;
        case CLASS_WARLOCK:
            if (school == SPELL_SCHOOL_SHADOW) spells = { m_spells.warlock.pShadowBolt };
            else if (school == SPELL_SCHOOL_FIRE) spells = { pVictim->HasAura(m_spells.warlock.pImmolate ? m_spells.warlock.pImmolate->Id : 0) ?
                nullptr : m_spells.warlock.pImmolate, m_spells.warlock.pSearingPain };
            break;
        case CLASS_SHAMAN:
            if (school == SPELL_SCHOOL_NATURE) spells = { m_spells.shaman.pLightningBolt };
            else if (school == SPELL_SCHOOL_FIRE) spells = { m_spells.shaman.pFlameShock };
            else if (school == SPELL_SCHOOL_FROST) spells = { m_spells.shaman.pFrostShock };
            break;
        case CLASS_DRUID:
            if (me->GetShapeshiftForm() != FORM_NONE && me->GetShapeshiftForm() != FORM_MOONKIN)
                break;
            if (school == SPELL_SCHOOL_NATURE) spells = { m_spells.druid.pWrath };
            else if (school == SPELL_SCHOOL_ARCANE) spells = { m_spells.druid.pStarfire, m_spells.druid.pMoonfire };
            break;
        case CLASS_PRIEST:
            if (school == SPELL_SCHOOL_SHADOW) spells = { m_spells.priest.pMindBlast, m_spells.priest.pMindFlay };
            break;
        case CLASS_HUNTER: // 2026-11-18 (user spec: "hunter Arcane Shot"); auto shot is physical (unchanged by the shimmer)
            if (school == SPELL_SCHOOL_ARCANE) spells = { m_spells.hunter.pArcaneShot };
            else if (school == SPELL_SCHOOL_NATURE) spells = { pVictim->HasAura(m_spells.hunter.pSerpentSting ? m_spells.hunter.pSerpentSting->Id : 0) ?
                nullptr : m_spells.hunter.pSerpentSting };
            break;
        default:
            break;
    }
    // 2026-11-17 (user Chromaggus: "including a wand of that school if they have one in their bags"): no spell of that school:
    // a wand of that school from the bags goes on (once per school change) and the bot shoots it.
    bool hasSpell = false;
    for (SpellEntry const* pSpell : spells)
        hasSpell = hasSpell || pSpell;
    if (!hasSpell && me->HasSpell(PB_SPELL_SHOOT_WAND))
    {
        Item* pWorn = me->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_RANGED);
        ItemPrototype const* pWornProto = pWorn ? pWorn->GetProto() : nullptr;
        bool const wornFits = pWornProto && pWornProto->SubClass == ITEM_SUBCLASS_WEAPON_WAND && pWornProto->Damage[0].DamageType == school;
        if (!wornFits)
        {
            Item* pWand = nullptr;
            for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END && !pWand; ++bag)
                if (Bag* pBag = static_cast<Bag*>(me->GetItemByPos(INVENTORY_SLOT_BAG_0, bag)))
                    for (uint32 i = 0; i < pBag->GetBagSize() && !pWand; ++i)
                        if (Item* pItem = pBag->GetItemByPos(uint8(i)))
                            if (pItem->GetProto()->Class == ITEM_CLASS_WEAPON && pItem->GetProto()->SubClass == ITEM_SUBCLASS_WEAPON_WAND &&
                                pItem->GetProto()->Damage[0].DamageType == school)
                                pWand = pItem;
            for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END && !pWand; ++slot)
                if (Item* pItem = me->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                    if (pItem->GetProto()->Class == ITEM_CLASS_WEAPON && pItem->GetProto()->SubClass == ITEM_SUBCLASS_WEAPON_WAND &&
                        pItem->GetProto()->Damage[0].DamageType == school)
                        pWand = pItem;
            uint16 dest = 0;
            if (!pWand || me->IsNonMeleeSpellCasted(false) || me->CanEquipItem(EQUIPMENT_SLOT_RANGED, dest, pWand, true) != EQUIP_ERR_OK)
                return false;
            me->SwapItem(pWand->GetPos(), uint16((INVENTORY_SLOT_BAG_0 << 8) | EQUIPMENT_SLOT_RANGED));
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Shimmer] %s: puts on %s (school %u, he is weak to it)", me->GetName(),
                pWand->GetProto()->Name1, school);
            return true;
        }
        if (me->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL) || me->IsMoving())
            return me->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL) != nullptr;
        if (me->CastSpell(pVictim, PB_SPELL_SHOOT_WAND, false) == SPELL_CAST_OK)
        {
            if (m_shimmerLoggedSchool != school)
            {
                m_shimmerLoggedSchool = school;
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Shimmer] %s: weak to school %u: shoots its wand", me->GetName(), school);
            }
            return true;
        }
        return false;
    }
    for (SpellEntry const* pSpell : spells)
        if (pSpell && CanTryToCastSpell(pVictim, pSpell) && DoCastSpell(pVictim, pSpell) == SPELL_CAST_OK)
        {
            if (m_shimmerLoggedSchool != school)
            {
                m_shimmerLoggedSchool = school;
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Shimmer] %s: %s weak to school %u: %s", me->GetName(), GetLogName(pVictim).c_str(),
                    school, pSpell->SpellName[0].c_str());
            }
            return true;
        }
    return false;
}

bool PartyBotAI::CheckForDispelTargets()
{
    if (me->GetShapeshiftForm() != FORM_NONE)
        return false;

    // 27 (CLASS_RESEARCH 6a): healers heal first while anyone is below 35%.
    if (m_role == ROLE_HEALER && SelectHealTarget(PB_HEAL_EMERGENCY_PCT, PB_HEAL_EMERGENCY_PCT))
        return false;

    // 2026-11-17 (Chromaggus plan line dispel): the plan's order instead of the class's fixed one.
    PartyBotPlanExtras const extras = GetBossExtras(m_leaderGuid);
    if (!extras.dispelOrder.empty())
    {
        UpdateFelhunterDispel(extras); // the pet's cast: no global cooldown of this bot
        return CastPlanDispel(extras);
    }

    switch (me->GetClass())
    {
        case CLASS_PALADIN:
        {
            if (m_spells.paladin.pCleanse)
            {
                if (Unit* pFriend = SelectDispelTarget(m_spells.paladin.pCleanse))
                {
                    if (CanTryToCastSpell(pFriend, m_spells.paladin.pCleanse))
                    {
                        if (DoCastSpell(pFriend, m_spells.paladin.pCleanse) == SPELL_CAST_OK)
                            return true;
                    }
                }
            }
            break;
        }
        case CLASS_SHAMAN:
        {
            if (m_spells.shaman.pCureDisease)
            {
                if (Unit* pFriend = SelectDispelTarget(m_spells.shaman.pCureDisease))
                {
                    if (CanTryToCastSpell(pFriend, m_spells.shaman.pCureDisease))
                    {
                        if (DoCastSpell(pFriend, m_spells.shaman.pCureDisease) == SPELL_CAST_OK)
                            return true;
                    }
                }
            }

            if (m_spells.shaman.pCurePoison)
            {
                if (Unit* pFriend = SelectDispelTarget(m_spells.shaman.pCurePoison))
                {
                    if (CanTryToCastSpell(pFriend, m_spells.shaman.pCurePoison))
                    {
                        if (DoCastSpell(pFriend, m_spells.shaman.pCurePoison) == SPELL_CAST_OK)
                            return true;
                    }
                }
            }
            break;
        }
        case CLASS_MAGE:
        {
            if (m_spells.mage.pRemoveLesserCurse)
            {
                if (Unit* pFriend = SelectDispelTarget(m_spells.mage.pRemoveLesserCurse))
                {
                    if (CanTryToCastSpell(pFriend, m_spells.mage.pRemoveLesserCurse))
                    {
                        if (DoCastSpell(pFriend, m_spells.mage.pRemoveLesserCurse) == SPELL_CAST_OK)
                            return true;
                    }
                }
            }
            break;
        }
        case CLASS_PRIEST:
        {
            if (m_spells.priest.pDispelMagic)
            {
                if (Unit* pFriend = SelectDispelTarget(m_spells.priest.pDispelMagic))
                {
                    if (CanTryToCastSpell(pFriend, m_spells.priest.pDispelMagic))
                    {
                        if (DoCastSpell(pFriend, m_spells.priest.pDispelMagic) == SPELL_CAST_OK)
                            return true;
                    }
                }
            }
            if (m_spells.priest.pAbolishDisease)
            {
                if (Unit* pFriend = SelectDispelTarget(m_spells.priest.pAbolishDisease))
                {
                    if (CanTryToCastSpell(pFriend, m_spells.priest.pAbolishDisease))
                    {
                        if (DoCastSpell(pFriend, m_spells.priest.pAbolishDisease) == SPELL_CAST_OK)
                            return true;
                    }
                }
            }
            break;
        }
        case CLASS_DRUID:
        {
            SpellEntry const* pDispelSpell = m_spells.druid.pAbolishPoison ?
                m_spells.druid.pAbolishPoison :
                m_spells.druid.pCurePoison;

            if (pDispelSpell)
            {
                if (Unit* pFriend = SelectDispelTarget(pDispelSpell))
                {
                    if (CanTryToCastSpell(pFriend, pDispelSpell))
                    {
                        if (DoCastSpell(pFriend, pDispelSpell) == SPELL_CAST_OK)
                            return true;
                    }
                }
            }

            if (m_spells.druid.pRemoveCurse)
            {
                if (Unit* pFriend = SelectDispelTarget(m_spells.druid.pRemoveCurse))
                {
                    if (CanTryToCastSpell(pFriend, m_spells.druid.pRemoveCurse))
                    {
                        if (DoCastSpell(pFriend, m_spells.druid.pRemoveCurse) == SPELL_CAST_OK)
                            return true;
                    }
                }
            }
            break;
        }
    }

    return false;
}

void PartyBotAI::UpdateOutOfCombatAI_Paladin()
{
    if (m_spells.paladin.pAura &&
        CanTryToCastSpell(me, m_spells.paladin.pAura))
    {
        if (DoCastSpell(me, m_spells.paladin.pAura) == SPELL_CAST_OK)
            return;
    }

    if (m_role == ROLE_TANK &&
        m_spells.paladin.pRighteousFury &&
        CanTryToCastSpell(me, m_spells.paladin.pRighteousFury))
    {
        if (DoCastSpell(me, m_spells.paladin.pRighteousFury) == SPELL_CAST_OK)
            return;
    }

    if (m_spells.paladin.pBlessingBuff)
    {
        if (Player* pTarget = SelectBuffTarget(m_spells.paladin.pBlessingBuff))
        {
            if (CanTryToCastSpell(pTarget, m_spells.paladin.pBlessingBuff))
            {
                if (DoCastSpell(pTarget, m_spells.paladin.pBlessingBuff) == SPELL_CAST_OK)
                {
                    m_isBuffing = true;
                    me->ClearTarget();
                    return;
                }
            }
        }
    }

    if (m_isBuffing &&
       (!m_spells.paladin.pBlessingBuff ||
        !me->HasGCD(m_spells.paladin.pBlessingBuff)))
    {
        m_isBuffing = false;
    }

    if (m_role == ROLE_HEALER &&
        FindAndHealInjuredAlly())
        return;
}

void PartyBotAI::UpdateInCombatAI_Paladin()
{
    if (m_spells.paladin.pDivineShield &&
       (me->GetHealthPercent() < 20.0f) &&
       (m_role != ROLE_TANK) &&
        CanTryToCastSpell(me, m_spells.paladin.pDivineShield))
    {
        if (DoCastSpell(me, m_spells.paladin.pDivineShield) == SPELL_CAST_OK)
            return;
    }

    if (Unit* pFriend = me->FindLowestHpFriendlyUnit(30.0f, 70, true, me))
    {
        if (m_spells.paladin.pBlessingOfProtection &&
           !IsPhysicalDamageClass(pFriend->GetClass()) &&
            CanTryToCastSpell(pFriend, m_spells.paladin.pBlessingOfProtection))
        {
            if (DoCastSpell(pFriend, m_spells.paladin.pBlessingOfProtection) == SPELL_CAST_OK)
                return;
        }
        if (m_spells.paladin.pBlessingOfSacrifice &&
           (me->GetHealthPercent() > 80.0f) &&
            CanTryToCastSpell(pFriend, m_spells.paladin.pBlessingOfSacrifice))
        {
            if (DoCastSpell(pFriend, m_spells.paladin.pBlessingOfSacrifice) == SPELL_CAST_OK)
                return;
        }
        if (m_spells.paladin.pLayOnHands &&
           (pFriend->GetHealthPercent() < 15.0f) &&
            CanTryToCastSpell(pFriend, m_spells.paladin.pLayOnHands))
        {
            if (DoCastSpell(pFriend, m_spells.paladin.pLayOnHands) == SPELL_CAST_OK)
                return;
        }
    }

    if (!me->GetAttackers().empty())
    {
        if (m_spells.paladin.pHolyShield &&
            CanTryToCastSpell(me, m_spells.paladin.pHolyShield))
        {
            if (DoCastSpell(me, m_spells.paladin.pHolyShield) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.paladin.pTurnUndead &&
            m_role != ROLE_TANK)
        {
            Unit* pAttacker = SelectAttackerDifferentFrom(me->GetVictim());
            if (pAttacker && pAttacker->GetCreatureType() == CREATURE_TYPE_UNDEAD &&
                CanTryToCastSpell(pAttacker, m_spells.paladin.pTurnUndead))
            {
                if (DoCastSpell(pAttacker, m_spells.paladin.pTurnUndead) == SPELL_CAST_OK)
                    return;
            }
        }
    }

    if (GetRole() == ROLE_HEALER)
    {
        if (m_spells.paladin.pHolyShock &&
            me->GetHealthPercent() < 50.0f &&
            CanTryToCastSpell(me, m_spells.paladin.pHolyShock))
        {
            if (m_spells.paladin.pDivineFavor &&
                CanTryToCastSpell(me, m_spells.paladin.pDivineFavor))
            {
                DoCastSpell(me, m_spells.paladin.pDivineFavor);
            }

            if (DoCastSpell(me, m_spells.paladin.pHolyShock) == SPELL_CAST_OK)
                return;
        }

        if (FindAndHealInjuredAlly(80.0f, 90.0f))
            return;

        if (FindAndPreHealTarget())
            return;
    }
    else
    {
        if (m_spells.paladin.pLayOnHands &&
           (me->GetHealthPercent() < 15.0f) &&
            CanTryToCastSpell(me, m_spells.paladin.pLayOnHands))
        {
            if (DoCastSpell(me, m_spells.paladin.pLayOnHands) == SPELL_CAST_OK)
                return;
        }

        bool const hasSeal = m_spells.paladin.pSeal && me->HasAura(m_spells.paladin.pSeal->Id);

        if (!hasSeal &&
            m_spells.paladin.pSeal &&
            CanTryToCastSpell(me, m_spells.paladin.pSeal))
        {
            me->CastSpell(me, m_spells.paladin.pSeal, false);
        }

        if (Unit* pVictim = me->GetVictim())
        {
            if (hasSeal && m_spells.paladin.pJudgement &&
               (me->GetPowerPercent(POWER_MANA) > 30.0f) &&
                CanTryToCastSpell(pVictim, m_spells.paladin.pJudgement))
            {
                if (DoCastSpell(pVictim, m_spells.paladin.pJudgement) == SPELL_CAST_OK)
                    return;
            }
            if (m_spells.paladin.pHammerOfJustice &&
               (pVictim->IsNonMeleeSpellCasted() ||
               (me->GetHealthPercent() < 20.0f && !me->GetAttackers().empty())) &&
                CanTryToCastSpell(pVictim, m_spells.paladin.pHammerOfJustice))
            {
                if (DoCastSpell(pVictim, m_spells.paladin.pHammerOfJustice) == SPELL_CAST_OK)
                    return;
            }
            if (m_spells.paladin.pHammerOfWrath &&
                pVictim->GetHealthPercent() < 20.0f &&
                CanTryToCastSpell(pVictim, m_spells.paladin.pHammerOfWrath))
            {
                if (DoCastSpell(pVictim, m_spells.paladin.pHammerOfWrath) == SPELL_CAST_OK)
                    return;
            }
            if (m_spells.paladin.pConsecration &&
               (GetAttackersInRangeCount(10.0f) > 2) &&
                CanTryToCastSpell(me, m_spells.paladin.pConsecration))
            {
                if (DoCastSpell(me, m_spells.paladin.pConsecration) == SPELL_CAST_OK)
                    return;
            }
            if (m_spells.paladin.pHolyShock &&
                CanTryToCastSpell(pVictim, m_spells.paladin.pHolyShock))
            {
                if (m_spells.paladin.pDivineFavor &&
                    CanTryToCastSpell(me, m_spells.paladin.pDivineFavor))
                {
                    DoCastSpell(me, m_spells.paladin.pDivineFavor);
                }

                if (DoCastSpell(pVictim, m_spells.paladin.pHolyShock) == SPELL_CAST_OK)
                    return;
            }
            if (m_spells.paladin.pExorcism &&
                pVictim->IsCreature() &&
                (pVictim->GetCreatureType() == CREATURE_TYPE_UNDEAD) &&
                CanTryToCastSpell(pVictim, m_spells.paladin.pExorcism))
            {
                if (DoCastSpell(pVictim, m_spells.paladin.pExorcism) == SPELL_CAST_OK)
                    return;
            }
            if (m_spells.paladin.pHolyWrath &&
                pVictim->IsCreature() &&
               (pVictim->GetCreatureType() == CREATURE_TYPE_UNDEAD ||
                pVictim->GetCreatureType() == CREATURE_TYPE_DEMON) &&
               (me->GetAttackers().size() < 3) && // too much pushback
                CanTryToCastSpell(pVictim, m_spells.paladin.pHolyWrath))
            {
                if (DoCastSpell(pVictim, m_spells.paladin.pHolyWrath) == SPELL_CAST_OK)
                    return;
            }
            if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() == IDLE_MOTION_TYPE
                && !me->CanReachWithMeleeAutoAttack(pVictim))
            {
                BeginChasing(pVictim);
            }
        }
    }

    if (m_spells.paladin.pBlessingOfFreedom &&
       (me->HasUnitState(UNIT_STATE_ROOT) || me->HasAuraType(SPELL_AURA_MOD_DECREASE_SPEED)) &&
        CanTryToCastSpell(me, m_spells.paladin.pBlessingOfFreedom))
    {
        if (DoCastSpell(me, m_spells.paladin.pBlessingOfFreedom) == SPELL_CAST_OK)
            return;
    }

    if (GetRole() != ROLE_HEALER &&
        me->GetHealthPercent() < 30.0f)
        HealInjuredTarget(me);
}

void PartyBotAI::UpdateOutOfCombatAI_Shaman()
{
    if (m_spells.shaman.pWeaponBuff &&
        CanTryToCastSpell(me, m_spells.shaman.pWeaponBuff))
    {
        if (CastWeaponBuff(m_spells.shaman.pWeaponBuff, EQUIPMENT_SLOT_MAINHAND) == SPELL_CAST_OK)
            return;
    }

    if (m_spells.shaman.pLightningShield &&
        CanTryToCastSpell(me, m_spells.shaman.pLightningShield))
    {
        if (DoCastSpell(me, m_spells.shaman.pLightningShield) == SPELL_CAST_OK)
            return;
    }

    // 27: same need rules as in combat (a healer without threat runs this while the raid fights).
    if (UpdateHealerHeals())
        return;

    if (me->GetVictim())
    {
        if (SummonShamanTotems())
            return;

        UpdateInCombatAI_Shaman();
    }
}

void PartyBotAI::UpdateInCombatAI_Shaman()
{
    if (m_spells.shaman.pManaTideTotem &&
       (me->GetPowerPercent(POWER_MANA) < 50.0f) &&
        CanTryToCastSpell(me, m_spells.shaman.pManaTideTotem))
    {
        if (DoCastSpell(me, m_spells.shaman.pManaTideTotem) == SPELL_CAST_OK)
            return;
    }

    if (GetRole() != ROLE_HEALER)
    {
        if (Unit* pVictim = me->GetVictim())
        {
            if (m_spells.shaman.pElementalMastery && !HoldDpsCooldowns() &&
                me->GetAttackers().empty() &&
                CanTryToCastSpell(me, m_spells.shaman.pElementalMastery))
            {
                if (DoCastSpell(me, m_spells.shaman.pElementalMastery) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.shaman.pFrostShock &&
                pVictim->IsMoving() &&
                CanTryToCastSpell(pVictim, m_spells.shaman.pFrostShock))
            {
                if (DoCastSpell(pVictim, m_spells.shaman.pFrostShock) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.shaman.pStormstrike &&
                CanTryToCastSpell(pVictim, m_spells.shaman.pStormstrike))
            {
                if (DoCastSpell(pVictim, m_spells.shaman.pStormstrike) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.shaman.pChainLightning &&
                CanTryToCastSpell(pVictim, m_spells.shaman.pChainLightning))
            {
                if (DoCastSpell(pVictim, m_spells.shaman.pChainLightning) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.shaman.pPurge &&
                IsValidDispelTarget(pVictim, m_spells.shaman.pPurge) &&
                CanTryToCastSpell(pVictim, m_spells.shaman.pPurge))
            {
                if (DoCastSpell(pVictim, m_spells.shaman.pPurge) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.shaman.pFlameShock &&
                CanTryToCastSpell(pVictim, m_spells.shaman.pFlameShock))
            {
                if (DoCastSpell(pVictim, m_spells.shaman.pFlameShock) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.shaman.pLightningBolt &&
               (GetRole() == ROLE_RANGE_DPS || !me->CanReachWithMeleeAutoAttack(pVictim)) &&
                CanTryToCastSpell(pVictim, m_spells.shaman.pLightningBolt))
            {
                if (DoCastSpell(pVictim, m_spells.shaman.pLightningBolt) == SPELL_CAST_OK)
                    return;
            }
        }
    }

    if (SummonShamanTotems())
        return;

    if (GetRole() == ROLE_HEALER)
    {
        if (UpdateHealerHeals()) // 27
            return;
    }
    else if (me->GetHealthPercent() < 20.0f)
        HealInjuredTarget(me);
}

// Hunter pet upkeep: passive (attacks only on the hunter's order, so it waits out a pull timer
// like the hunter), level = hunter level, always happy (bots carry no pet food).
void PartyBotAI::MaintainHunterPet()
{
    Pet* pPet = me->GetPet();
    if (!pPet || !pPet->IsAlive() || pPet->GetPetType() != HUNTER_PET)
        return;

    if (!pPet->HasReactState(REACT_PASSIVE))
    {
        pPet->SetReactState(REACT_PASSIVE);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pet] %s: pet %s (level %u) set passive",
            me->GetName(), GetLogName(pPet).c_str(), pPet->GetLevel());
    }

    if (pPet->GetLevel() != me->GetLevel())
    {
        uint32 const oldLevel = pPet->GetLevel();
        pPet->GivePetLevel(me->GetLevel());
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pet] %s: pet %s level %u -> %u (hunter %u)",
            me->GetName(), GetLogName(pPet).c_str(), oldLevel, pPet->GetLevel(), me->GetLevel());
    }

    if (pPet->GetPower(POWER_HAPPINESS) < pPet->GetMaxPower(POWER_HAPPINESS))
        pPet->SetPower(POWER_HAPPINESS, pPet->GetMaxPower(POWER_HAPPINESS));
}

// The pet attacks what the hunter attacks (passive pets only act on orders).
void PartyBotAI::CommandPetAttack(Unit* pVictim)
{
    Pet* pPet = me->GetPet();
    if (!pPet || !pPet->IsAlive() || pPet->GetVictim() == pVictim || !pPet->GetCharmInfo() || !PetMayAttack(pVictim))
        return;
    // Raids: the pet is sent only at a world boss that is on a tank (never at whelps / trash); 25: the boss
    // profile's "pets on" sends it at the master's target (adds).
    if (me->GetMap()->IsRaid() && !GetBossPetsOn(m_leaderGuid))
    {
        Creature const* pBoss = pVictim->ToCreature();
        if (!pBoss || !pBoss->IsWorldBoss() || !pBoss->GetVictim() ||
            GetSlotOf(GetTankSlots(), pBoss->GetVictim()) == PB_TANK_SLOT_NONE)
            return;
    }

    pPet->GetCharmInfo()->SetIsCommandAttack(true);
    pPet->AI()->AttackStart(pVictim);
}

void PartyBotAI::UpdateOutOfCombatAI_Hunter()
{
    MaintainHunterPet();

    if (m_spells.hunter.pAspectOfTheHawk &&
        CanTryToCastSpell(me, m_spells.hunter.pAspectOfTheHawk))
    {
        if (DoCastSpell(me, m_spells.hunter.pAspectOfTheHawk) == SPELL_CAST_OK)
            return;
    }

    // Party aura, lasts until death; CanTryToCastSpell skips it while it is up.
    if (m_spells.hunter.pTrueshotAura &&
        CanTryToCastSpell(me, m_spells.hunter.pTrueshotAura))
    {
        if (DoCastSpell(me, m_spells.hunter.pTrueshotAura) == SPELL_CAST_OK)
            return;
    }

    if (Unit* pVictim = me->GetVictim())
    {
        if (m_spells.hunter.pHuntersMark &&
            CanTryToCastSpell(pVictim, m_spells.hunter.pHuntersMark))
        {
            if (DoCastSpell(pVictim, m_spells.hunter.pHuntersMark) == SPELL_CAST_OK)
                return;
        }

        CommandPetAttack(pVictim);

        UpdateInCombatAI_Hunter();
    }
    else
        if (!m_petDismissedForFight) // 2026-11-17: dismissed for the fight (Chromaggus pet hiding)
            SummonPetIfNeeded();
}

bool PartyBotAI::IsSteppingBack() const
{
    return m_steppingBack && WorldTimer::getMSTimeDiffToNow(m_stepBackTime) < PB_STEP_BACK_MAX_TIME &&
        me->GetMotionMaster()->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE;
}

bool PartyBotAI::IsSafeStepBackSpot(Unit const* pVictim, float x, float y, float z,
    std::list<Unit*> const& enemies) const
{
    if (!pVictim->IsWithinLOS(x, y, z))
        return false;

    for (auto const& pEnemy : enemies)
    {
        if (!pEnemy->IsAlive())
            continue;
        float const distance = pEnemy->GetDistance(x, y, z);
        if (distance < PB_STEP_BACK_CC_CLEARANCE &&
           (pEnemy->HasBreakableByDamageCrowdControlAura() || IsForbiddenTarget(pEnemy)))
            return false;
        if (distance < PB_STEP_BACK_AGGRO_CLEARANCE && !pEnemy->IsInCombat() &&
           (pEnemy->GetLevel() + 5) > me->GetLevel() && pEnemy->IsValidAttackTarget(me))
            return false;
    }

    // Walkable and no long detour (cliffs, walls).
    PathFinder path(me);
    path.ExcludeSteepSlopes();
    path.calculate(x, y, z);
    if (!(path.getPathType() & PATHFIND_NORMAL))
        return false;
    return path.Length() <= me->GetDistance(x, y, z, SizeFactor::None) * 1.5f + 3.0f;
}

// ---------------------------------------------------------------------------------------------
// 20a saved spots and devices. Spots: .partybot spot save <name> stores the leader's position per
// map in spots_map<id>.txt. Devices: disarmable traps (lock needs Disarm Trap, trap spell) whose
// spell radius reaches a saved spot or the straight walk from "staging" to a spot. A sweep hands
// the armed ones to the group's rogue bots: each walks (stealthed) to its devices, nearest to
// staging first, casts Disarm Trap only on an armed device, then walks back to staging. Every
// disarm, failure, re-arm (with the group members in range) and device aura on a bot is logged.
// ---------------------------------------------------------------------------------------------
#define PB_DEVICE_CAST_RANGE 4.0f            // Disarm Trap range is 5 yd
#define PB_DEVICE_STAND_DIST 2.5f             // walk to this far from the device
#define PB_DEVICE_MAX_TRIES 3                 // failed casts on one device before it is skipped
#define PB_DEVICE_WATCH_TIME (180 * IN_MILLISECONDS) // re-arm log: give up after this
#define PB_DEVICE_SEARCH_MARGIN 30.0f         // device search radius beyond the farthest spot
#define PB_DEVICE_RUN_SPEED 7.0f              // yd/s, sweep split estimate only
#define PB_DEVICE_CAST_SECONDS 2.5f           // Disarm Trap cast + reaction, sweep split estimate only
#define PB_DEVICE_ENEMY_LOG_RANGE 10.0f       // "stealth lost" log lists enemies this close
#define PB_STAGING_REACHED 3.0f

static std::mutex s_spotMutex;
static std::map<uint32, std::vector<PartyBotSpot>> s_spots;            // map id -> spots
static std::set<uint32> s_spotsLoaded;

static std::string GetSpotFile(uint32 mapId)
{
    return "spots_map" + std::to_string(mapId) + ".txt";
}

// 23a spot style after "x y z" in the spots and profile files: nothing (stacked), "close", or
// "spread <group> <yards> <count> x y z ...".
static void WriteSpotStyle(std::ostream& out, PartyBotSpot const& spot)
{
    if (spot.style == PB_SPOT_CLOSE)
    {
        out << " close";
        if (spot.yards > 0.0f)
            out << ' ' << spot.yards;
    }
    else if (spot.style == PB_SPOT_SPREAD)
    {
        out << " spread " << spot.group << ' ' << spot.yards << ' ' << spot.points.size();
        for (auto const& point : spot.points)
            out << ' ' << point.x << ' ' << point.y << ' ' << point.z;
    }
}

// false = unreadable style (the spot stays stacked).
static bool ReadSpotStyle(std::istream& in, PartyBotSpot& spot)
{
    std::string word;
    if (!(in >> word))
        return true;
    std::transform(word.begin(), word.end(), word.begin(), ::tolower);
    if (word == "close")
    {
        // 28 stage 2: "close <yards>" = adjustable spacing (no number: PB_SPOT_CLOSE_SPACING).
        spot.style = PB_SPOT_CLOSE;
        float yards = 0.0f;
        if (in >> yards && yards >= 0.5f && yards <= 10.0f)
            spot.yards = yards;
        return true;
    }
    uint32 count = 0;
    if (word != "spread" || !(in >> spot.group >> spot.yards >> count) || count == 0 || count > 200)
        return false;
    std::transform(spot.group.begin(), spot.group.end(), spot.group.begin(), ::tolower);
    for (uint32 i = 0; i < count; ++i)
    {
        PartyBotSpotPoint point;
        if (!(in >> point.x >> point.y >> point.z))
        {
            spot.group.clear();
            spot.points.clear();
            return false;
        }
        spot.points.push_back(point);
    }
    spot.style = PB_SPOT_SPREAD;
    return true;
}

// Caller holds s_spotMutex.
static std::vector<PartyBotSpot>& LoadSpotsLocked(uint32 mapId)
{
    if (s_spotsLoaded.insert(mapId).second)
    {
        // One spot per line: name x y z [style].
        std::ifstream file(GetSpotFile(mapId));
        std::string line;
        while (std::getline(file, line))
        {
            std::istringstream in(line);
            PartyBotSpot spot;
            if (!(in >> spot.name >> spot.x >> spot.y >> spot.z))
                continue;
            if (!ReadSpotStyle(in, spot))
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: spot %s has an unreadable style, kept stacked",
                    GetSpotFile(mapId).c_str(), spot.name.c_str());
            s_spots[mapId].push_back(spot);
        }
    }
    return s_spots[mapId];
}

// Caller holds s_spotMutex.
static bool WriteSpotsLocked(uint32 mapId)
{
    std::vector<PartyBotSpot> const& spots = s_spots[mapId];
    if (spots.empty())
    {
        std::remove(GetSpotFile(mapId).c_str());
        return true;
    }
    std::ofstream file(GetSpotFile(mapId), std::ios::trunc);
    if (!file)
        return false;
    file.setf(std::ios::fixed);
    file.precision(2);
    for (auto const& spot : spots)
    {
        file << spot.name << ' ' << spot.x << ' ' << spot.y << ' ' << spot.z;
        WriteSpotStyle(file, spot);
        file << '\n';
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// 22 boss profiles. The active profile of each leader (copied from its file on activation) is read by
// the bots through the getters below; commands and the world tick change it (PlayerBotMgr).
#define PB_BOSS_FOLDER "bosses"

static std::mutex s_bossMutex;
static std::map<ObjectGuid, PartyBotBossProfile> s_activeBoss;        // leader -> active profile
static std::map<ObjectGuid, PartyBotPlanSwitches> s_planSwitches;     // 28: leader -> fight switches (s_bossMutex)

std::string PartyBotAI::GetBossProfileFile(uint32 mapId, std::string const& name)
{
    return std::string(PB_BOSS_FOLDER) + "/" + std::to_string(mapId) + "_" + name + ".txt";
}

static std::string ToLower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), ::tolower);
    return text;
}

bool PartyBotAI::LoadBossProfile(uint32 mapId, std::string const& name, PartyBotBossProfile& profile, std::string& problems)
{
    std::ifstream file(GetBossProfileFile(mapId, name));
    if (!file)
        return false;
    profile = PartyBotBossProfile();
    profile.mapId = mapId;
    profile.name = name;
    problems.clear();
    uint32 lineNo = 0;
    auto problem = [&problems, &lineNo](std::string const& text)
    {
        problems += (problems.empty() ? "" : "; ") + ("line " + std::to_string(lineNo) + ": " + text);
    };
    auto onOff = [&problem](std::istringstream& in, bool& value, char const* key)
    {
        std::string word;
        in >> word;
        word = ToLower(word);
        if (word == "on")
            value = true;
        else if (word == "off")
            value = false;
        else
            problem(std::string(key) + " needs on or off");
    };
    std::string line;
    while (std::getline(file, line))
    {
        ++lineNo;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        std::istringstream in(line);
        std::string key;
        if (!(in >> key) || key[0] == '#')
            continue;
        key = ToLower(key);
        if (key == "entry")
        {
            if (!(in >> profile.entry))
                problem("entry needs the boss creature number");
        }
        else if (key == "radius")
        {
            float radius = 0.0f;
            if (in >> radius && radius >= 0.0f && radius <= 200.0f)
                profile.radius = radius;
            else
                problem("radius needs 0 to 200 yards (kept 60)");
        }
        else if (key == "opening")
        {
            profile.opening.clear();
            std::string step;
            while (in >> step)
            {
                step = ToLower(step);
                if (step == "comestay" || step == "stealth" || step == "sweep")
                    profile.opening.push_back(step);
                else
                    problem("unknown opening step " + step + " (comestay, stealth, sweep)");
            }
        }
        else if (key == "pull")
        {
            std::string mode;
            in >> mode;
            mode = ToLower(mode);
            uint32 seconds = 0;
            bool const hasSeconds = bool(in >> seconds);
            if (mode == "none")
                profile.pull = PB_BOSS_PULL_NONE;
            else if (mode == "tank" && !hasSeconds)
            {
                // 2026-11-17 (user Firemaw): "pull tank onspot": no timer, everyone starts once the boss is on the MT on spot mt.
                in.clear();
                std::string word;
                in >> word;
                profile.pull = PB_BOSS_PULL_TANK;
                if (ToLower(word) == "onspot")
                    profile.pullOnSpot = true;
                else
                    problem("pull tank needs seconds 1 to 120 or onspot (kept " + std::to_string(profile.pullSeconds) + " s)");
            }
            else if (mode == "tank" || mode == "hostile")
            {
                profile.pull = mode == "tank" ? PB_BOSS_PULL_TANK : PB_BOSS_PULL_HOSTILE;
                if (hasSeconds && seconds >= 1 && seconds <= 120)
                    profile.pullSeconds = seconds;
                else
                    problem("pull " + mode + " needs seconds 1 to 120 (kept " + std::to_string(profile.pullSeconds) + ")");
                std::string word;
                if (mode == "tank" && in >> word && ToLower(word) == "onspot")
                    profile.pullOnSpot = true; // "pull tank <s> onspot" (2026-11-18: the panel's seconds kept)
            }
            else
                problem("pull needs tank <seconds>, hostile <seconds> or none");
        }
        else if (key == "heal")
        {
            // heal tank <n> bomb <n>
            std::string word;
            uint32 count = 0;
            bool ok = true;
            while (in >> word)
            {
                if (!(in >> count) || count > 10 || (word != "tank" && word != "bomb"))
                {
                    ok = false;
                    break;
                }
                (word == "tank" ? profile.healTank : profile.healBomb) = uint8(count);
            }
            if (!ok)
                problem("heal needs tank <0-10> bomb <0-10>");
        }
        else if (key == "resetdata")
        {
            uint32 type = 0, value = 0;
            if (in >> type >> value)
                profile.resetData.emplace_back(type, value);
            else
                problem("resetdata needs <type> <value> (instance data numbers)");
        }
        else if (key == "spots")
        {
            std::string mode;
            in >> mode;
            mode = ToLower(mode);
            if (mode == "home" || mode == "hold")
                profile.homeSpots = mode == "home";
            else
                problem("spots needs home (only while nothing is fought) or hold");
        }
        else if (key == "aoe")
        {
            std::string mode;
            in >> mode;
            mode = ToLower(mode);
            if (mode == "off" || mode == "auto")
                profile.aoeOff = mode == "off";
            else
                problem("aoe needs off (no automatic area spells of damage dealers) or auto");
        }
        else if (key == "pets")
        {
            std::string mode;
            in >> mode;
            mode = ToLower(mode);
            if (mode == "on" || mode == "off")
                profile.petsOn = mode == "on";
            else
                problem("pets needs on (raid pets attack adds too) or off");
        }
        else if (key == "kill")
        {
            profile.killOrder.clear();
            uint32 entry = 0;
            while (in >> entry)
                profile.killOrder.push_back(entry);
            if (profile.killOrder.empty())
                problem("kill needs creature entries in order, e.g. kill 12420 12416");
        }
        else if (key == "hide")
        {
            // 27: hide <aura spell> <stacks> [healer <stacks>]
            uint32 aura = 0, stacks = 0, healerStacks = 0;
            std::string word;
            if (in >> aura >> stacks && aura && stacks >= 1 && stacks <= 100)
            {
                healerStacks = stacks;
                uint32 groupStacks[3] = { 0, 0, 0 }; // tank, melee, ranged (0 = the main value)
                while (in >> word)
                {
                    // 2026-11-17 (user Firemaw): "healer never" = healers never hide (healerStacks 0); per group: tank/melee/ranged <n>.
                    word = ToLower(word);
                    std::string value;
                    in >> value;
                    uint32 n = 0;
                    bool const numberOk = bool(std::istringstream(value) >> n) && n >= 1 && n <= 100;
                    if (word == "healer" && ToLower(value) == "never")
                        healerStacks = 0;
                    else if (word == "healer" && numberOk)
                        healerStacks = n;
                    else if ((word == "tank" || word == "melee" || word == "ranged") && numberOk)
                        groupStacks[word == "tank" ? 0 : word == "melee" ? 1 : 2] = n;
                    else
                        problem("hide: after the stacks only healer <1-100|never>, tank <n>, melee <n>, ranged <n> (" + word + " " + value + ")");
                }
                profile.hideTankStacks = uint8(groupStacks[0]);
                profile.hideMeleeStacks = uint8(groupStacks[1]);
                profile.hideRangedStacks = uint8(groupStacks[2]);
                profile.hideAura = aura;
                profile.hideStacks = uint8(stacks);
                profile.hideHealerStacks = uint8(healerStacks);
            }
            else
                problem("hide needs <aura spell> <stacks 1-100> [healer <stacks>], e.g. hide 23341 8 healer 10");
        }
        else if (key == "burst")
        {
            // 28 stage 4: burst <spell> ..: the boss's big hits on his tank (Firemaw Shadow Flame 22539).
            uint32 spell = 0;
            while (in >> spell)
                if (spell)
                    profile.burstSpells.push_back(spell);
            if (profile.burstSpells.empty())
                problem("burst needs the boss spell, e.g. burst 22539");
            // 2026-11-17 (Chromaggus): optional "hot": the pre-heal healers also put a heal over time on the tank.
            in.clear();
            std::string word;
            if (in >> word)
            {
                if (ToLower(word) == "hot")
                    profile.extras.burstHot = true;
                else
                    problem("burst: after the spells only hot, e.g. burst 23308 hot");
            }
        }
        else if (key == "hidecast")
        {
            // 2026-11-17 (Chromaggus breaths): hidecast <spell> .. first <s> every <s> [ahead <s>]
            PartyBotPlanExtras& ex = profile.extras;
            ex.hideCastSpells.clear();
            uint32 spell = 0;
            while (in >> spell)
                if (spell)
                    ex.hideCastSpells.push_back(spell);
            in.clear();
            std::string word;
            uint32 value = 0;
            bool ok = !ex.hideCastSpells.empty();
            while (ok && in >> word)
            {
                word = ToLower(word);
                if (!(in >> value))
                    ok = false;
                else if (word == "first" && value <= 300)
                    ex.hideCastFirst = value;
                else if (word == "every" && value >= 5 && value <= 300)
                    ex.hideCastEvery = value;
                else if (word == "ahead" && value >= 1 && value <= 10)
                    ex.hideCastAhead = uint8(value);
                else
                    ok = false;
            }
            if (!ok)
            {
                ex.hideCastSpells.clear();
                problem("hidecast needs the boss spells, then first <s> every <5-300 s> [ahead <1-10 s>], e.g. hidecast 23308 23310 first 30 every 30 ahead 3");
            }
        }
        else if (key == "hidegroups")
        {
            // 2026-11-17: hidegroups <tank|melee|ranged|healer> .. = the groups that hide for hidecast (panel switches).
            PartyBotPlanExtras& ex = profile.extras;
            ex.hideCastTank = ex.hideCastMelee = ex.hideCastRanged = ex.hideCastHealer = false;
            std::string word;
            while (in >> word)
            {
                word = ToLower(word);
                if (word == "tank") ex.hideCastTank = true;
                else if (word == "melee") ex.hideCastMelee = true;
                else if (word == "ranged") ex.hideCastRanged = true;
                else if (word == "healer") ex.hideCastHealer = true;
                else if (word != "none")
                    problem("hidegroups: unknown group " + word + " (tank, melee, ranged, healer, none)");
            }
        }
        else if (key == "healfocus")
        {
            uint32 aura = 0;
            while (in >> aura)
                if (aura)
                    profile.extras.healFocus.push_back(aura);
            if (profile.extras.healFocus.empty())
                problem("healfocus needs auras, e.g. healfocus 23128 23313");
        }
        else if (key == "healjob")
        {
            // 2026-11-17: healjob <mt|ot1|..> <priest1|healer2|..> ..: these healers heal that tank first.
            std::string slot, who;
            std::vector<std::string> names;
            in >> slot;
            while (in >> who)
                names.push_back(ToLower(who));
            if (slot.empty() || names.empty())
                problem("healjob needs a tank slot and healers, e.g. healjob mt priest1 priest2");
            else
                profile.extras.healJobs.push_back({ ToLower(slot), names });
        }
        else if (key == "leverrogue")
        {
            uint32 number = 0;
            if (in >> number && number >= 1 && number <= 20)
                profile.extras.leverRogue = number;
            else
                problem("leverrogue needs a rogue number (1 = rogue1)");
        }
        else if (key == "healfirst")
        {
            uint32 aura = 0, pct = 0;
            if (in >> aura >> pct && aura && pct >= 1 && pct <= 100)
            {
                profile.extras.healFirstAura = aura;
                profile.extras.healFirstPct = uint8(pct);
            }
            else
                problem("healfirst needs <aura> <health %>, e.g. healfirst 23155 50");
        }
        else if (key == "dpsdelay")
        {
            uint32 seconds = 0;
            if (in >> seconds && seconds <= 120)
                profile.extras.dpsDelaySeconds = seconds;
            else
                problem("dpsdelay needs seconds 0 to 120");
        }
        else if (key == "lever")
        {
            uint32 entry = 0;
            if (in >> entry && entry)
                profile.extras.leverEntry = entry;
            else
                problem("lever needs the object number, e.g. lever 179148");
        }
        else if (key == "resetdoor")
        {
            uint32 entry = 0;
            while (in >> entry)
                if (entry)
                    profile.extras.resetDoors.push_back(entry);
            if (profile.extras.resetDoors.empty())
                problem("resetdoor needs object numbers, e.g. resetdoor 179116 179148");
        }
        else if (key == "dispel")
        {
            // 2026-11-17: dispel <aura> .. [most <aura> ..]: the auras before "most" in strict order, then whoever has most.
            profile.extras.dispelOrder.clear();
            profile.extras.dispelStrict = 1;
            std::string word;
            bool most = false;
            while (in >> word)
            {
                if (ToLower(word) == "most")
                {
                    most = true;
                    profile.extras.dispelStrict = uint8(profile.extras.dispelOrder.size());
                    continue;
                }
                uint32 const aura = uint32(std::strtoul(word.c_str(), nullptr, 10));
                if (aura)
                {
                    profile.extras.dispelOrder.push_back(aura);
                    // 2026-11-17 (user: "Blue on healers first"): <aura>h = in the strict order only on healers.
                    if (ToLower(word).back() == 'h')
                        profile.extras.dispelHealerOnly.push_back(aura);
                }
            }
            (void)most;
            if (profile.extras.dispelOrder.empty())
                problem("dispel needs the auras, most important first, e.g. dispel 23154 23153 23155 23169");
        }
        else if (key == "mutation")
        {
            uint32 aura = 0;
            if (in >> aura && aura)
                profile.extras.mutationAura = aura;
            else
                problem("mutation needs the aura, e.g. mutation 23174");
        }
        else if (key == "cure")
        {
            // 2026-11-17: cure <item> <aura> .. [min <n>] [after <s>]
            PartyBotItemCure cure;
            bool ok = bool(in >> cure.item) && cure.item;
            uint32 aura = 0;
            while (ok && in >> aura)
                if (aura)
                    cure.auras.push_back(aura);
            in.clear();
            std::string word;
            uint32 value = 0;
            while (ok && in >> word)
            {
                word = ToLower(word);
                if (!(in >> value))
                    ok = false;
                else if (word == "min" && value >= 1 && value <= 10)
                    cure.minAuras = uint8(value);
                else if (word == "after" && value <= 60)
                    cure.afterSeconds = value;
                else if (word == "supply" && value <= 50)
                    cure.supply = uint8(value);
                // 2026-11-17 (user: "MT 10, OT1 10, hunter1-3 8 each, every healer 5, DPS none"): count per assignment: a tank
                // slot (mt, ot1), class number (hunter1), role number (healer3), class (hunter) or role (tank, healer, dps).
                else if (value <= 50 && !word.empty() && std::isalpha(static_cast<unsigned char>(word[0])))
                    cure.supplyFor.push_back({ word, uint8(value) });
                else
                    ok = false;
            }
            if (ok && !cure.auras.empty())
                profile.extras.cures.push_back(cure);
            else
                problem("cure needs <item> <aura> .. [min <n>] [after <s>], e.g. cure 19183 23170");
        }
        else if (key == "lowhp")
        {
            uint32 pct = 0;
            if (in >> pct && pct >= 1 && pct <= 50)
                profile.extras.lowHpPct = uint8(pct);
            else
                problem("lowhp needs a boss health percent 1 to 50, e.g. lowhp 20");
        }
        else if (key == "shimmer")
        {
            // 2026-11-17: shimmer <aura> <fire|frost|shadow|nature|arcane> .. | shimmer off
            static std::pair<char const*, uint32> const schools[] = { { "fire", SPELL_SCHOOL_FIRE }, { "frost", SPELL_SCHOOL_FROST },
                { "shadow", SPELL_SCHOOL_SHADOW }, { "nature", SPELL_SCHOOL_NATURE }, { "arcane", SPELL_SCHOOL_ARCANE } };
            std::string first;
            in >> first;
            if (ToLower(first) == "off")
                profile.extras.shimmerOn = false;
            else
            {
                std::istringstream pairs(first + " " + std::string(std::istreambuf_iterator<char>(in), {}));
                uint32 aura = 0;
                std::string school;
                bool ok = true;
                while (ok && pairs >> aura >> school)
                {
                    uint32 found = UINT32_MAX;
                    for (auto const& s : schools)
                        if (ToLower(school) == s.first)
                            found = s.second;
                    if (found == UINT32_MAX || !aura)
                        ok = false;
                    else
                        profile.extras.shimmer.push_back({ aura, found });
                }
                if (!ok || profile.extras.shimmer.empty())
                {
                    profile.extras.shimmer.clear();
                    problem("shimmer needs <aura> <fire|frost|shadow|nature|arcane> pairs, e.g. shimmer 22277 fire 22278 frost");
                }
            }
        }
        else if (key == "breaths")
        {
            // 2026-11-17: breaths <instance data> <spell> x5 (Chromaggus: data 14, the script's order).
            uint32 spell = 0;
            profile.extras.breathSpells.clear();
            bool ok = bool(in >> profile.extras.breathData);
            while (ok && in >> spell)
                profile.extras.breathSpells.push_back(spell);
            if (!ok || profile.extras.breathSpells.size() != 5)
            {
                profile.extras.breathSpells.clear();
                problem("breaths needs the instance data number and the 5 breath spells in the script's order");
            }
        }
        else if (key == "tranq")
        {
            uint32 aura = 0;
            if (in >> aura && aura)
                profile.tranqAura = aura;
            else
                problem("tranq needs the boss's frenzy aura, e.g. tranq 23342");
        }
        else if (key == "tankswap")
        {
            uint32 spell = 0;
            while (in >> spell)
                if (spell)
                    profile.swapSpells.push_back(spell);
            if (profile.swapSpells.empty())
                problem("tankswap needs the boss spell, e.g. tankswap 23339");
            // 2026-11-17: optional "every <s>" (the swap spell's fixed timer).
            in.clear();
            std::string word;
            uint32 every = 0;
            if (in >> word)
            {
                if (ToLower(word) == "every" && in >> every && every >= 5 && every <= 300)
                    profile.swapEverySeconds = every;
                else
                    problem("tankswap: after the spells only every <seconds 5-300>, e.g. tankswap 23339 every 30");
            }
        }
        else if (key == "rotate")
        {
            uint32 n = 0;
            if (in >> n && n <= 100)
                profile.rotateStacks = uint8(n);
            else
                problem("rotate needs the stacks 0-100 (0 = off), e.g. rotate 6");
        }
        else if (key == "knockback")
        {
            std::string mode;
            in >> mode;
            if (ToLower(mode) == "off")
                profile.knockbackOff = true;
            else
                problem("knockback needs off (no line: bots are knocked back)");
        }
        else if (key == "tanks")
        {
            std::string mode;
            in >> mode;
            if (ToLower(mode) == "onspot")
                profile.tanksOnSpot = true;
            else
                problem("tanks needs onspot");
        }
        else if (key == "healwait")
        {
            int32 seconds = -1;
            if (in >> seconds && seconds >= 1 && seconds <= 30)
                profile.healWaitSeconds = seconds;
            else
                problem("healwait needs seconds 1 to 30");
        }
        else if (key == "eggwait")
        {
            uint32 seconds = 0;
            if (in >> seconds && seconds <= 60)
                profile.eggWaitSeconds = seconds;
            else
                problem("eggwait needs seconds 0 to 60");
        }
        else if (key == "otwait")
        {
            int32 seconds = -1;
            if (in >> seconds && seconds >= 0 && seconds <= PB_OT_WAIT_MAX)
                profile.otWaitSeconds = seconds;
            else
                problem("otwait needs seconds 0 to " + std::to_string(PB_OT_WAIT_MAX) + " (kept default)");
        }
        else if (key == "threat")
        {
            std::string mode;
            in >> mode;
            mode = ToLower(mode);
            int stop = 0, start = 0;
            // 2026-11-17: start may equal stop (user Firemaw: "stop at 90%, resume below"); optional "toptank".
            if (mode == "cap" && in >> stop >> start && stop >= 10 && stop <= 150 && start >= 0 && start <= stop)
            {
                profile.threat = PB_THREAT_CAP;
                profile.capStop = uint8(stop);
                profile.capStart = uint8(start);
                std::string word;
                if (in >> word)
                {
                    if (ToLower(word) == "toptank")
                        profile.capTopTank = true;
                    else
                        problem("threat cap: after the numbers only toptank");
                }
            }
            else if (mode == "offtank")
                profile.threat = PB_THREAT_OFFTANK;
            else if (mode == "off")
                profile.threat = PB_THREAT_OFF;
            else
                problem("threat needs cap <stop%> <start%> (start below stop), offtank or off");
        }
        else if (key == "curses")
            onOff(in, profile.curses, "curses");
        else if (key == "camp")
            onOff(in, profile.camp, "camp");
        else if (key == "gear")
        {
            std::string mode;
            in >> mode;
            mode = ToLower(mode);
            if (mode == "none")
                profile.gear = PB_GEAR_SWAP_NONE;
            else if (mode == "onyxia")
                profile.gear = PB_GEAR_SWAP_ONYXIA;
            else if (mode == "fr")
                profile.gear = PB_GEAR_SWAP_FR;
            else
                problem("gear needs none, onyxia or fr");
        }
        else if (key == "spot")
        {
            PartyBotSpot spot;
            if (in >> spot.name >> spot.x >> spot.y >> spot.z)
            {
                spot.name = ToLower(spot.name);
                if (!ReadSpotStyle(in, spot))
                    problem("spot " + spot.name + ": unreadable close/spread part (kept stacked)");
                auto const itr = std::find_if(profile.spots.begin(), profile.spots.end(),
                    [&spot](PartyBotSpot const& s) { return s.name == spot.name; });
                if (itr != profile.spots.end())
                    *itr = spot;
                else
                    profile.spots.push_back(spot);
            }
            else
                problem("spot needs a name and x y z");
        }
        else if (key == "planspot")
        {
            // 28: planspot <name> stacked|close <label..> | planspot <name>[+<name>..] spread <yards> <label..>
            PartyBotPlanSpot planSpot;
            std::string style;
            bool ok = bool(in >> planSpot.name >> style);
            planSpot.name = ToLower(planSpot.name);
            style = ToLower(style);
            if (ok && style == "close")
                planSpot.style = PB_SPOT_CLOSE;
            else if (ok && style == "spread")
            {
                planSpot.style = PB_SPOT_SPREAD;
                ok = bool(in >> planSpot.yards) && planSpot.yards >= 1.0f && planSpot.yards <= 30.0f;
            }
            else
                ok = ok && style == "stacked";
            std::getline(in, planSpot.label);
            planSpot.label.erase(0, planSpot.label.find_first_not_of(' '));
            if (planSpot.label.empty())
                planSpot.label = planSpot.name;
            if (ok && planSpot.label.find('~') == std::string::npos)
                profile.planSpots.push_back(planSpot);
            else
                problem("planspot needs <name> stacked|close <label> or <name>[+<name>..] spread <yards 1-30> <label> (no ~ in the label)");
        }
        else if (key == "action")
        {
            // 28: action <label>~<command>[; <command>..]: a boss button of the panel (runs the commands as typed).
            std::string text;
            std::getline(in, text);
            size_t const sep = text.find('~');
            std::string label = sep == std::string::npos ? "" : text.substr(0, sep);
            std::string commands = sep == std::string::npos ? "" : text.substr(sep + 1);
            label.erase(0, label.find_first_not_of(' '));
            label.erase(label.find_last_not_of(' ') + 1);
            commands.erase(0, commands.find_first_not_of(' '));
            if (label.empty() || commands.empty() || commands.find('~') != std::string::npos)
                problem("action needs <label>~<command>[; <command>..] (one ~)");
            else
                profile.actions.emplace_back(label, commands);
        }
        else if (key == "healgroup")
        {
            // 28 stage 4: healgroup melee <healerN|<class>N> ..: melee-side healers (role or class numbers).
            std::string group, who;
            in >> group;
            std::vector<std::string> names;
            bool ok = ToLower(group) == "melee";
            while (ok && in >> who)
            {
                who = ToLower(who);
                size_t const digit = who.find_first_of("0123456789");
                std::string const kind = digit == std::string::npos ? who : who.substr(0, digit);
                ok = digit != std::string::npos && digit > 0 && who.find_first_not_of("0123456789", digit) == std::string::npos &&
                    (kind == "healer" || kind == "priest" || kind == "shaman" || kind == "druid" || kind == "paladin");
                if (ok)
                    names.push_back(who);
            }
            if (ok && !names.empty())
                profile.healMelee = names;
            else
                problem("healgroup needs melee and healer numbers (healer2, shaman1, priest1, ..)");
        }
        else if (key == "step")
        {
            // 28 stage 4: step <button>: one guided step of the panel (an action label of this plan, Add Raid, Spots
            // or Get in position), in file order.
            std::string text;
            std::getline(in, text);
            text.erase(0, text.find_first_not_of(' '));
            text.erase(text.find_last_not_of(' ') + 1);
            if (text.empty() || text.find('~') != std::string::npos)
                problem("step needs a button name (an action label, Add Raid, Spots or Get in position; no ~)");
            else
                profile.steps.push_back(text);
        }
        else if (key == "maintank")
        {
            std::string who;
            if (in >> who)
                profile.mainTank = ToLower(who);
            else
                problem("maintank needs auto, me or a bot name");
        }
        else if (key == "note")
        {
            std::string text;
            std::getline(in, text);
            text.erase(0, text.find_first_not_of(' '));
            if (!text.empty())
                profile.notes.push_back(text);
        }
        else
            problem("unknown setting " + key);
    }
    if (!profile.entry)
        problems += std::string(problems.empty() ? "" : "; ") + "no entry line (boss creature number)";
    return true;
}

bool PartyBotAI::WriteBossProfile(PartyBotBossProfile const& profile)
{
#ifdef _WIN32
    _mkdir(PB_BOSS_FOLDER);
#else
    mkdir(PB_BOSS_FOLDER, 0755);
#endif
    std::ofstream file(GetBossProfileFile(profile.mapId, profile.name), std::ios::trunc);
    if (!file)
        return false;
    file << "# Boss profile \"" << profile.name << "\" (map " << profile.mapId << "). One setting per line. After editing,\n"
            "# type .partybot boss " << profile.name << " in game to load it again.\n"
            "# entry = boss creature number. radius = yards for automatic activation (0 = never).\n"
            "# opening = steps of .partybot boss go before the pull: comestay stealth sweep (any of them, in order).\n"
            "# pull tank <s> (a tank pulls from spot pull, the others wait <s>) | hostile <s> (tanks on their spots,\n"
            "#   timer starts when he fights) | none. You as main tank: no bot pull, timer from your first hit.\n"
            "#   pull tank onspot: everyone waits on its own spot (no timer, no hiding) until the boss attacks the MT on spot mt.\n"
            "# otwait <s>: off-tanks attack once he is on a tank <s> seconds (no line: 3 s or tank 1.5x threat).\n"
            "# spots home: bots use their spot only while nothing is fought (and in a wait); fighting they move freely.\n"
            "#   The mt spot is always held. No line: spots are held (the bots fight from them).\n"
            "# eggwait <s>: Razorgore: damage dealers wait <s> after the last egg (they stand on their spot meanwhile).\n"
            "# aoe off: damage dealers cast no automatic area spells while the profile is on (no line: auto).\n"
            "# pets on: raid pets attack their master's target, adds too (no line: only a boss on a tank).\n"
            "# kill <entry> ..: damage dealers take fighting enemies of these creature entries first, in this order.\n"
            "# hide <aura> <stacks> [healer <stacks>]: a bot with that many stacks of the aura walks to spot hide (out of\n"
            "#   the boss's sight) and comes back when the aura is gone; never the tank he hits. healer never: healers never hide.\n"
            "#   Per group: tank <n> melee <n> ranged <n> (no word: the first value).\n"
            "# tranq <aura>: when the boss has this frenzy aura, the lowest-numbered hunter with Tranquilizing Shot ready\n"
            "#   (alive, in range and sight) removes it; the hunters take turns.\n"
            "# tankswap <spell> ..: when one of the boss's spells lands on the tank he hits, the next tank (MT, OT1, OT2, ..., in\n"
            "#   melee, taunt ready, not hiding) taunts him; tanks keep their own spots (no move to spot mt). every <s>: the\n"
            "#   spell's fixed timer (first <s> after the pull).\n"
            "# rotate <stacks>: tanks onspot: the front tank not holding him at <stacks> of the hide aura hands its spot and taunt\n"
            "#   job to the next ready backup (no taunt due soon), hides on spot hide and is a backup once clean. 0 = off.\n"
            "# knockback off: the bots are not knocked back by the boss (his knockback spells do everything else).\n"
            "# tanks onspot: tanks never leave their spot (only a backup takes a dead tank's spot); the tank on spot mt\n"
            "#   taunts him back after a swap and never hides; other tanks hide at the hide value and come back for a taunt.\n"
            "# healwait <s>: on a tank pull healers wait only <s> seconds (no line: the whole pull timer).\n"
            "# burst <spell> ..: the boss's big hits on his tank. When he starts casting one: that tank drinks a fire protection\n"
            "#   or shadow protection potion (by the spell's school) and Shield Wall/Last Stand when low, a priest shields it,\n"
            "#   2 healers pre-heal it.\n"
            "# spot boss: where the boss stands in the fight (Check measures the other spots from it). The tank he hits stands\n"
            "#   on spot mt; front tank spots are mt and the ot spots in his melee reach of spot boss (backups: out of reach).\n"
            "# resetdata <type> <value>: instance data .partybot boss reset sets before the boss respawns (one per line).\n"
            "# heal tank <n> bomb <n>: n healers heal only the boss's target (priests first), n only bombed players\n"
            "#   (druids first); the other healers heal the raid (tanks only below 50%). Set at boss go.\n"
            "# threat cap <stop%> <start%> [toptank: of the highest tank threat] | offtank (hold only while he is off a tank) | off.\n"
            "# curses on|off (warlock boss curses). camp on|off (a sweep rogue camps the device near the role spots).\n"
            "# gear none|onyxia|fr (put on at activation; back on boss death, .partybot boss off, .partybot gear normal).\n"
            "# spot <name> x y z: staging, pull, mt, ot1.., melee, ranged, healer (.partybot spot save <name>).\n"
            "#   after x y z: close (.partybot spot save <name> close) or spread <group> <yards> <count> + points\n"
            "#   (.partybot spot run <name>[+<name>..] <yards>): one bot per point.\n"
            "# planspot <name> stacked|close <label> | planspot <name>[+<name>..] spread <yards> <label>: the spot\n"
            "#   buttons of the Boss Planner panel (in this order) and the spots Check expects.\n"
            "# action <label>~<command>[; <command>..]: a boss button of the panel; runs the commands as if typed.\n"
            "# step <button>: guided steps of the panel, in this order: an action label, Add Raid, Spots (all plan spots\n"
            "#   saved) or Get in position. Each step's button shows when the one before succeeded.\n"
            "# maintank auto|me|<bot name>: main tank while the plan is on (auto: first tank bot; you only without tank bots).\n"
            "# healgroup melee <healerN|shamanN|priestN|..> ..: melee-side healers: stand on spot meleeheal (else melee), heal only melee (and\n"
            "#   each other), hide at spot hidemelee, wait the pull timer with the melee. The other healers heal the raid.\n"
            "# Spots named pre_<role|slot|class|bot> are Prepare spots (Get in position); spot close <yards> = spacing.\n"
            "# burst <spell> .. hot: the pre-heal healers also put a heal over time on the tank.\n"
            "# hidecast <spell> .. first <s> every <s> ahead <s>: everyone except the tank on spot mt walks to its hide spot <ahead> s\n"
            "#   before the boss's next listed cast (first <s> after the pull, then <s> after each cast start) and when he starts one;\n"
            "#   back once it landed. hidegroups tank melee ranged healer: the groups that hide (panel switches).\n"
            "# lever <object>: the lever rogue (leverrogue <n>, else rogue1) uses this object on spot pull, Sprint + Evasion, runs to\n"
            "#   spot mtpull, Vanishes once a tank has him and hides with the melee; the MT waits on spot mtpull; everyone else waits\n"
            "#   on its hide spot until he attacks the MT on spot mt. Spot othold: where the off-tank he attacks during Time Lapse holds him. resetdoor <object> ..: closed by Reset boss.\n"
            "# dispel <aura> ..: dispellers take the first listed aura first, then whoever has the most listed auras.\n"
            "# mutation <aura>: a player with it is never attacked; the fight report lists it as a dispel failure.\n"
            "# cure <item> <aura> .. [min <n>] [after <s>]: a bot with the item in its bags uses it on n of the auras (after s seconds).\n"
            "# lowhp <pct>: boss at or below it: healers heal his target first and use cooldowns on it; his tank uses Shield Wall,\n"
            "#   Last Stand, Healthstone (panel: Low HP cooldowns at %). 0 = off.\n"
            "# dpsdelay <s>: pull tank onspot: damage dealers start <s> after the boss is on the MT on spot mt.\n"
            "# shimmer <aura> <school> .. | shimmer off: damage dealers use the spell of the school the boss is weak to.\n"
            "# breaths <data> <spell> x5: Boss info shows the instance's 2 breaths (Chromaggus script order).\n";
    file.setf(std::ios::fixed);
    file.precision(2);
    file << "entry " << profile.entry << '\n';
    file << "radius " << profile.radius << '\n';
    file << "opening";
    for (auto const& step : profile.opening)
        file << ' ' << step;
    file << '\n';
    file << "pull " << (profile.pull == PB_BOSS_PULL_NONE ? "none" : profile.pull == PB_BOSS_PULL_TANK ? "tank" : "hostile");
    // 2026-11-18 (user: "I set the pull timer to 30 s, sometimes it goes back to 10 s"): the seconds are written with onspot
    // too (the panel value was lost at every plan reload).
    if (profile.pull != PB_BOSS_PULL_NONE)
        file << ' ' << profile.pullSeconds;
    if (profile.pull == PB_BOSS_PULL_TANK && profile.pullOnSpot)
        file << " onspot";
    file << '\n';
    if (profile.otWaitSeconds >= 0)
        file << "otwait " << profile.otWaitSeconds << '\n';
    if (profile.homeSpots)
        file << "spots home\n";
    if (profile.eggWaitSeconds)
        file << "eggwait " << profile.eggWaitSeconds << '\n';
    if (profile.aoeOff)
        file << "aoe off\n";
    if (profile.petsOn)
        file << "pets on\n";
    if (profile.hideAura)
    {
        file << "hide " << profile.hideAura << ' ' << uint32(profile.hideStacks) << " healer " <<
            (profile.hideHealerStacks ? std::to_string(profile.hideHealerStacks) : std::string("never"));
        if (profile.hideTankStacks)
            file << " tank " << uint32(profile.hideTankStacks);
        if (profile.hideMeleeStacks)
            file << " melee " << uint32(profile.hideMeleeStacks);
        if (profile.hideRangedStacks)
            file << " ranged " << uint32(profile.hideRangedStacks);
        file << '\n';
    }
    if (profile.tranqAura)
        file << "tranq " << profile.tranqAura << '\n';
    if (!profile.swapSpells.empty())
    {
        file << "tankswap";
        for (uint32 spell : profile.swapSpells)
            file << ' ' << spell;
        if (profile.swapEverySeconds)
            file << " every " << profile.swapEverySeconds;
        file << '\n';
    }
    if (profile.tanksOnSpot)
        file << "tanks onspot\n";
    if (profile.knockbackOff)
        file << "knockback off\n";
    if (profile.rotateStacks)
        file << "rotate " << uint32(profile.rotateStacks) << '\n';
    if (!profile.burstSpells.empty())
    {
        file << "burst";
        for (uint32 spell : profile.burstSpells)
            file << ' ' << spell;
        if (profile.extras.burstHot)
            file << " hot";
        file << '\n';
    }
    // 2026-11-17 Chromaggus lines.
    PartyBotPlanExtras const& ex = profile.extras;
    if (!ex.hideCastSpells.empty())
    {
        file << "hidecast";
        for (uint32 spell : ex.hideCastSpells)
            file << ' ' << spell;
        file << " first " << ex.hideCastFirst << " every " << ex.hideCastEvery << " ahead " << uint32(ex.hideCastAhead) << '\n';
        if (!ex.hideCastTank || !ex.hideCastMelee || !ex.hideCastRanged || !ex.hideCastHealer)
        {
            std::string groups = std::string(ex.hideCastTank ? " tank" : "") + (ex.hideCastMelee ? " melee" : "") +
                (ex.hideCastRanged ? " ranged" : "") + (ex.hideCastHealer ? " healer" : "");
            file << "hidegroups" << (groups.empty() ? std::string(" none") : groups) << '\n';
        }
    }
    if (ex.leverEntry)
        file << "lever " << ex.leverEntry << '\n';
    if (ex.dpsDelaySeconds)
        file << "dpsdelay " << ex.dpsDelaySeconds << '\n';
    if (!ex.healFocus.empty())
    {
        file << "healfocus";
        for (uint32 aura : ex.healFocus)
            file << ' ' << aura;
        file << '\n';
    }
    if (ex.healFirstAura)
        file << "healfirst " << ex.healFirstAura << ' ' << uint32(ex.healFirstPct) << '\n';
    for (auto const& job : ex.healJobs)
    {
        file << "healjob " << job.first;
        for (auto const& name : job.second)
            file << ' ' << name;
        file << '\n';
    }
    if (ex.leverRogue)
        file << "leverrogue " << ex.leverRogue << '\n';
    if (!ex.resetDoors.empty())
    {
        file << "resetdoor";
        for (uint32 entry : ex.resetDoors)
            file << ' ' << entry;
        file << '\n';
    }
    if (!ex.dispelOrder.empty())
    {
        file << "dispel";
        for (size_t i = 0; i < ex.dispelOrder.size(); ++i)
            file << (i == ex.dispelStrict && ex.dispelStrict != 1 ? " most " : " ") << ex.dispelOrder[i] <<
                (std::find(ex.dispelHealerOnly.begin(), ex.dispelHealerOnly.end(), ex.dispelOrder[i]) != ex.dispelHealerOnly.end() ? "h" : "");
        file << '\n';
    }
    if (ex.mutationAura)
        file << "mutation " << ex.mutationAura << '\n';
    for (auto const& cure : ex.cures)
    {
        file << "cure " << cure.item;
        for (uint32 aura : cure.auras)
            file << ' ' << aura;
        if (cure.minAuras > 1)
            file << " min " << uint32(cure.minAuras);
        if (cure.afterSeconds)
            file << " after " << cure.afterSeconds;
        if (cure.supply)
            file << " supply " << uint32(cure.supply);
        for (auto const& entry : cure.supplyFor)
            file << ' ' << entry.first << ' ' << uint32(entry.second);
        file << '\n';
    }
    if (ex.lowHpPct)
        file << "lowhp " << uint32(ex.lowHpPct) << '\n';
    if (!ex.shimmer.empty())
    {
        static char const* const schoolNames[] = { "physical", "holy", "fire", "nature", "frost", "shadow", "arcane" };
        file << "shimmer";
        for (auto const& entry : ex.shimmer)
            file << ' ' << entry.first << ' ' << (entry.second < 7 ? schoolNames[entry.second] : "fire");
        file << '\n';
    }
    if (!ex.shimmerOn)
        file << "shimmer off\n";
    if (!ex.breathSpells.empty())
    {
        file << "breaths " << ex.breathData;
        for (uint32 spell : ex.breathSpells)
            file << ' ' << spell;
        file << '\n';
    }
    if (profile.healWaitSeconds > 0)
        file << "healwait " << profile.healWaitSeconds << '\n';
    if (!profile.killOrder.empty())
    {
        file << "kill";
        for (uint32 entry : profile.killOrder)
            file << ' ' << entry;
        file << '\n';
    }
    for (auto const& data : profile.resetData)
        file << "resetdata " << data.first << ' ' << data.second << '\n';
    if (profile.healTank || profile.healBomb)
        file << "heal tank " << uint32(profile.healTank) << " bomb " << uint32(profile.healBomb) << '\n';
    if (profile.threat == PB_THREAT_CAP)
        file << "threat cap " << uint32(profile.capStop) << ' ' << uint32(profile.capStart) << (profile.capTopTank ? " toptank" : "") << '\n';
    else
        file << "threat " << (profile.threat == PB_THREAT_OFFTANK ? "offtank" : "off") << '\n';
    file << "curses " << (profile.curses ? "on" : "off") << '\n';
    file << "camp " << (profile.camp ? "on" : "off") << '\n';
    file << "gear " << (profile.gear == PB_GEAR_SWAP_NONE ? "none" : profile.gear == PB_GEAR_SWAP_ONYXIA ? "onyxia" : "fr") << '\n';
    for (auto const& spot : profile.spots)
    {
        file << "spot " << spot.name << ' ' << spot.x << ' ' << spot.y << ' ' << spot.z;
        WriteSpotStyle(file, spot);
        file << '\n';
    }
    for (auto const& planSpot : profile.planSpots)
    {
        file << "planspot " << planSpot.name << ' ' <<
            (planSpot.style == PB_SPOT_CLOSE ? "close" : planSpot.style == PB_SPOT_SPREAD ? "spread" : "stacked");
        if (planSpot.style == PB_SPOT_SPREAD)
            file << ' ' << planSpot.yards;
        file << ' ' << planSpot.label << '\n';
    }
    for (auto const& action : profile.actions)
        file << "action " << action.first << '~' << action.second << '\n';
    for (auto const& step : profile.steps)
        file << "step " << step << '\n';
    if (profile.mainTank != "auto")
        file << "maintank " << profile.mainTank << '\n';
    if (!profile.healMelee.empty())
    {
        file << "healgroup melee";
        for (auto const& name : profile.healMelee)
            file << ' ' << name;
        file << '\n';
    }
    for (auto const& note : profile.notes)
        file << "note " << note << '\n';
    return bool(file);
}

// 28: every boss plan file of every map, as (map, name).
std::vector<std::pair<uint32, std::string>> PartyBotAI::ListAllBossProfiles()
{
    std::vector<std::pair<uint32, std::string>> plans;
    auto add = [&plans](std::string const& file)
    {
        size_t const sep = file.find('_');
        if (sep == std::string::npos || sep == 0 || file.size() <= sep + 5 || file.compare(file.size() - 4, 4, ".txt") != 0 ||
            file.find_first_not_of("0123456789") != sep)
            return;
        plans.emplace_back(uint32(std::stoul(file.substr(0, sep))), ToLower(file.substr(sep + 1, file.size() - sep - 5)));
    };
#ifdef _WIN32
    _finddata_t data;
    intptr_t const handle = _findfirst((std::string(PB_BOSS_FOLDER) + "/*_*.txt").c_str(), &data);
    if (handle != -1)
    {
        do
            add(data.name);
        while (_findnext(handle, &data) == 0);
        _findclose(handle);
    }
#else
    if (DIR* pDir = opendir(PB_BOSS_FOLDER))
    {
        while (dirent* pEntry = readdir(pDir))
            add(pEntry->d_name);
        closedir(pDir);
    }
#endif
    std::sort(plans.begin(), plans.end());
    return plans;
}

std::vector<std::string> PartyBotAI::ListBossProfiles(uint32 mapId)
{
    std::vector<std::string> names;
    std::string const prefix = std::to_string(mapId) + "_";
    auto add = [&names, &prefix](std::string const& file)
    {
        if (file.size() > prefix.size() + 4 && file.compare(0, prefix.size(), prefix) == 0 &&
            file.compare(file.size() - 4, 4, ".txt") == 0)
            names.push_back(ToLower(file.substr(prefix.size(), file.size() - prefix.size() - 4)));
    };
#ifdef _WIN32
    _finddata_t data;
    intptr_t const handle = _findfirst((std::string(PB_BOSS_FOLDER) + "/" + prefix + "*.txt").c_str(), &data);
    if (handle != -1)
    {
        do
            add(data.name);
        while (_findnext(handle, &data) == 0);
        _findclose(handle);
    }
#else
    if (DIR* pDir = opendir(PB_BOSS_FOLDER))
    {
        while (dirent* pEntry = readdir(pDir))
            add(pEntry->d_name);
        closedir(pDir);
    }
#endif
    std::sort(names.begin(), names.end());
    return names;
}

bool PartyBotAI::GetActiveBossProfile(ObjectGuid leaderGuid, PartyBotBossProfile& profile)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    if (itr == s_activeBoss.end())
        return false;
    profile = itr->second;
    return true;
}

void PartyBotAI::SetActiveBossProfile(ObjectGuid leaderGuid, PartyBotBossProfile const* pProfile)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    if (pProfile)
        s_activeBoss[leaderGuid] = *pProfile;
    else
        s_activeBoss.erase(leaderGuid);
}

bool PartyBotAI::SetActiveBossThreat(ObjectGuid leaderGuid, PartyBotThreatMode mode, uint8 stop, uint8 start)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    if (itr == s_activeBoss.end())
        return false;
    itr->second.threat = mode;
    if (mode == PB_THREAT_CAP)
    {
        itr->second.capStop = stop;
        itr->second.capStart = start;
    }
    return WriteBossProfile(itr->second);
}

PartyBotThreatMode PartyBotAI::GetBossThreatMode(ObjectGuid leaderGuid, uint8& stopPct, uint8& startPct)
{
    {
        std::lock_guard<std::mutex> lock(s_bossMutex);
        auto const itr = s_activeBoss.find(leaderGuid);
        if (itr != s_activeBoss.end())
        {
            stopPct = itr->second.capStop;
            startPct = itr->second.capStart;
            // 28: switch Nuke: no threat cap while the plan is on.
            auto const sw = s_planSwitches.find(leaderGuid);
            return sw != s_planSwitches.end() && sw->second.nuke ? PB_THREAT_OFF : itr->second.threat;
        }
    }
    return sPlayerBotMgr.GetThreatCap(stopPct, startPct) ? PB_THREAT_CAP : PB_THREAT_OFF;
}

bool PartyBotAI::HasActiveBossProfile(ObjectGuid leaderGuid)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    return s_activeBoss.count(leaderGuid) != 0;
}

bool PartyBotAI::GetBossHomeSpots(ObjectGuid leaderGuid)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    return itr != s_activeBoss.end() && itr->second.homeSpots;
}

bool PartyBotAI::GetBossAoEOff(ObjectGuid leaderGuid)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    return itr != s_activeBoss.end() && itr->second.aoeOff;
}

bool PartyBotAI::GetBossPetsOn(ObjectGuid leaderGuid)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    return itr != s_activeBoss.end() && itr->second.petsOn;
}

std::vector<uint32> PartyBotAI::GetBossKillOrder(ObjectGuid leaderGuid)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    return itr == s_activeBoss.end() ? std::vector<uint32>() : itr->second.killOrder;
}

// 25: damage dealers: the fighting enemy within 40 yd that comes first in the profile's kill order (nearest of
// the same kind); looked up every 500 ms.
Unit* PartyBotAI::GetKillOrderTarget(char const*& reason) const
{
    if (m_role != ROLE_MELEE_DPS && m_role != ROLE_RANGE_DPS)
        return nullptr;
    uint32 const now = WorldTimer::getMSTime();
    if (WorldTimer::getMSTimeDiff(m_killOrderTime, now) < 500)
    {
        Unit* pCached = m_killOrderGuid.IsEmpty() ? nullptr : me->GetMap()->GetUnit(m_killOrderGuid);
        if (pCached && pCached->IsAlive() && IsValidHostileTarget(pCached) && !IsForbiddenTarget(pCached))
        {
            reason = "kill order";
            return pCached;
        }
        if (m_killOrderGuid.IsEmpty())
            return nullptr;
    }
    m_killOrderTime = now;
    m_killOrderGuid.Clear();
    std::vector<uint32> const order = GetBossKillOrder(m_leaderGuid);
    if (order.empty())
        return nullptr;
    std::list<Unit*> units;
    MaNGOS::AnyUnitInObjectRangeCheck check(me, 40.0f);
    MaNGOS::UnitListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(units, check);
    Cell::VisitAllObjects(me, searcher, 40.0f);
    // 26 (kill 22:12: mages 420 damage per Frostbolt instead of ~540 after "weakest first": everyone shot the same
    // nearly dead add): an add whose health is below what the group members already on it deal next
    // (PB_FOCUS_HIT each) counts as done; the next weakest is taken.
    std::map<ObjectGuid, uint32> attackersOn;
    if (Group* pGroup = me->GetGroup())
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (pMember != me && pMember->IsAlive() && pMember->GetVictim())
                    ++attackersOn[pMember->GetVictim()->GetObjectGuid()];
    auto const isDone = [&attackersOn](Unit const* pUnit)
    {
        auto const itr = attackersOn.find(pUnit->GetObjectGuid());
        return itr != attackersOn.end() && pUnit->GetHealth() <= itr->second * PB_FOCUS_HIT;
    };
    Unit* pBest = nullptr;
    size_t bestRank = order.size();
    float bestDist = 0.0f;
    bool bestDone = true;
    bool bestNear = false;
    for (Unit* pUnit : units)
    {
        if (pUnit->GetTypeId() != TYPEID_UNIT || !pUnit->IsAlive() || !pUnit->IsInCombat())
            continue;
        size_t const rank = std::find(order.begin(), order.end(), pUnit->GetEntry()) - order.begin();
        if (rank >= order.size())
            continue;
        if (!IsValidHostileTarget(pUnit) || IsForbiddenTarget(pUnit))
            continue;
        // 26 (user 2026-11-15 kill: "not focused on killing them, mages almost kill a mob and then switch"; 482
        // kill-order switches of 8 mages in 4 min, each bot took the nearest): of the top kind the one with the
        // least health, so the damage dealers converge on one enemy; same health: the nearest.
        float const dist = me->GetDistance(pUnit);
        bool const done = isDone(pUnit);
        // 26 (kill 22:49: melee ran 127-157 s of 344 across the room): melee take kill-order enemies within
        // PB_KILL_MELEE_RANGE before farther ones of any kind; then kind, not yet done, least health, nearest.
        bool const nearUnit = m_role != ROLE_MELEE_DPS || dist <= PB_KILL_MELEE_RANGE;
        bool better;
        if (!pBest)
            better = true;
        else if (nearUnit != bestNear)
            better = nearUnit;
        else if (rank != bestRank)
            better = rank < bestRank;
        else if (done != bestDone)
            better = !done;
        else if (pUnit->GetHealth() != pBest->GetHealth())
            better = pUnit->GetHealth() < pBest->GetHealth();
        else
            better = dist < bestDist;
        if (better)
        {
            pBest = pUnit;
            bestRank = rank;
            bestDist = dist;
            bestDone = done;
            bestNear = nearUnit;
        }
    }
    if (!pBest)
        return nullptr;
    // Keep the current target when it is of the same kind (no switching between two mages), and (26) any kill-order
    // enemy under PB_KILL_FINISH_PCT health is finished before a higher kind is taken.
    if (Unit* pVictim = me->GetVictim())
        if (pVictim != pBest && pVictim->IsAlive() && IsValidHostileTarget(pVictim) && !IsForbiddenTarget(pVictim) &&
           (pVictim->GetEntry() == pBest->GetEntry() ||
           (pVictim->GetHealthPercent() < PB_KILL_FINISH_PCT &&
            std::find(order.begin(), order.end(), pVictim->GetEntry()) != order.end())))
            pBest = pVictim;
    m_killOrderGuid = pBest->GetObjectGuid();
    reason = "kill order";
    return pBest;
}

PartyBotAoEMode PartyBotAI::GetEffectiveAoEMode() const
{
    return m_aoeMode == PB_AOE_AUTO && GetBossAoEOff(m_leaderGuid) ? PB_AOE_OFF : m_aoeMode;
}

bool PartyBotAI::GetBossHide(ObjectGuid leaderGuid, uint32& aura, uint8& stacks, uint8& healerStacks)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    if (itr == s_activeBoss.end() || !itr->second.hideAura)
        return false;
    aura = itr->second.hideAura;
    stacks = itr->second.hideStacks;
    healerStacks = itr->second.hideHealerStacks;
    return true;
}

std::vector<std::string> PartyBotAI::GetBossHealMelee(ObjectGuid leaderGuid)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    return itr == s_activeBoss.end() ? std::vector<std::string>() : itr->second.healMelee;
}

bool PartyBotAI::IsBossBurstSpell(ObjectGuid leaderGuid, uint32 spellId)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    return itr != s_activeBoss.end() &&
        std::find(itr->second.burstSpells.begin(), itr->second.burstSpells.end(), spellId) != itr->second.burstSpells.end();
}

bool PartyBotAI::HasBossBurst(ObjectGuid leaderGuid)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    return itr != s_activeBoss.end() && !itr->second.burstSpells.empty();
}

bool PartyBotAI::IsBossSwapSpell(ObjectGuid leaderGuid, uint32 spellId)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    if (itr == s_activeBoss.end())
        return false;
    auto const sw = s_planSwitches.find(leaderGuid);
    if (sw != s_planSwitches.end() && sw->second.swapOff) // 28: tank rotation switch
        return false;
    return std::find(itr->second.swapSpells.begin(), itr->second.swapSpells.end(), spellId) != itr->second.swapSpells.end();
}

uint32 PartyBotAI::GetBossTranqAura(ObjectGuid leaderGuid)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    return itr != s_activeBoss.end() ? itr->second.tranqAura : 0;
}

bool PartyBotAI::IsMutatedPlayer(Unit const* pUnit) const
{
    uint32 aura = 0;
    {
        std::lock_guard<std::mutex> lock(s_bossMutex);
        auto const itr = s_activeBoss.find(m_leaderGuid);
        aura = itr != s_activeBoss.end() ? itr->second.extras.mutationAura : 0;
    }
    return aura && pUnit->HasAura(aura);
}

PartyBotPlanExtras PartyBotAI::GetBossExtras(ObjectGuid leaderGuid)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    return itr != s_activeBoss.end() ? itr->second.extras : PartyBotPlanExtras();
}

// 2026-11-17 (user: show which 2 breaths this instance has): the Chromaggus script's choice from instance data 14
// (boss_chromaggus.cpp: first = spells[v % 5], second index = v / 5, +1 when >= the first index).
std::string PartyBotAI::GetBreathText(Map* pMap, PartyBotPlanExtras const& extras)
{
    if (extras.breathSpells.size() != 5 || !pMap)
        return "";
    InstanceData* pInstance = pMap->GetInstanceData();
    if (!pInstance)
        return "Breaths: not in the instance";
    uint32 const value = uint32(pInstance->GetData64(extras.breathData));
    uint32 const first = value % 5;
    uint32 second = value / 5;
    if (second >= first)
        ++second;
    auto const name = [&](uint32 index)
    {
        SpellEntry const* pSpell = sSpellMgr.GetSpellEntry(extras.breathSpells[index % 5]);
        return pSpell ? pSpell->SpellName[0] : std::to_string(extras.breathSpells[index % 5]);
    };
    return "Breaths: " + name(first) + " (30 s, then every 60 s) + " + name(second) + " (60 s, then every 60 s)";
}

// Plan line "tranq <aura>" (Flamegor's Frenzy every 10 s, Tranquilizing Shot 20 s cooldown; also Magmadar, Chromaggus,
// Huhuran): while the boss has the aura, the lowest-numbered hunter whose shot is off cooldown, with the mana, alive, not
// hiding or feigned, and with the boss in range and sight shoots it (stops a cast for it). The others keep their rotation;
// the next frenzy goes to the next ready hunter. True when this bot shot.
#define PB_TRANQ_FLIGHT_MS 1200 // 2026-11-17: a Tranquilizing Shot lands within this; still Frenzy after it = missed, next hunter
bool PartyBotAI::UpdateTranqShot()
{
    if (!m_spells.hunter.pTranquilizingShot)
        return false;
    uint32 const aura = GetBossTranqAura(m_leaderGuid);
    PartyBotBossProfile profile;
    if (!aura || !GetActiveBossProfile(m_leaderGuid, profile))
        return false;
    Creature* pBoss = me->FindNearestCreature(profile.entry, 60.0f, true);
    if (!pBoss || !pBoss->IsInCombat() || !pBoss->HasAura(aura))
        return false;
    Group* pGroup = me->GetGroup();
    if (!pGroup)
        return false;
    auto const canShoot = [pBoss](Player* pHunter, PartyBotAI const* pAI)
    {
        SpellEntry const* pShot = pAI->m_spells.hunter.pTranquilizingShot;
        if (!pShot || !pHunter->IsAlive() || pAI->m_hiding || pHunter->HasAuraType(SPELL_AURA_FEIGN_DEATH) ||
            pHunter->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL) || !pHunter->IsSpellReady(pShot) ||
            pHunter->GetPower(POWER_MANA) < Spell::CalculatePowerCost(pShot, pHunter))
            return false;
        SpellRangeEntry const* pRange = sSpellRangeStore.LookupEntry(pShot->rangeIndex);
        float const dist = pHunter->GetDistance(pBoss);
        // 19:31 (one Tranquilizing Shot in a whole fight): the chosen hunter must really be able to cast it now.
        return dist <= Spells::GetSpellMaxRange(pRange) && dist >= Spells::GetSpellMinRange(pRange) && pHunter->IsWithinLOSInMap(pBoss) &&
            pAI->CanTryToCastSpell(pBoss, pShot) && !pHunter->HasGCD(pShot);
    };
    PartyBotAI const* pChosen = nullptr;
    uint32 best = UINT32_MAX;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        if (Player* pMember = itr->getSource())
            if (pMember->GetClass() == CLASS_HUNTER && pMember->IsInMap(me))
                if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                    if (canShoot(pMember, pAI) && pAI->GetClassNumber() < best)
                    {
                        best = pAI->GetClassNumber();
                        pChosen = pAI;
                    }
    // 2026-11-18 (user: "hunter still refuses to tranq during the pull timer"; 11:59:34 the first Frenzy got no shot and the log
    // said nothing): no hunter able to shoot = each hunter's reason, once per Frenzy (logged by the lowest-numbered hunter).
    if (!pChosen)
    {
        static std::map<ObjectGuid, uint32> s_noTranqLoggedMs;
        uint32& loggedMs = s_noTranqLoggedMs[pBoss->GetObjectGuid()];
        bool lowest = true;
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr && lowest; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (pMember != me && pMember->GetClass() == CLASS_HUNTER && pMember->IsAlive() && pMember->IsInMap(me))
                    if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                        lowest = pAI->GetClassNumber() > GetClassNumber();
        if (lowest && (!loggedMs || WorldTimer::getMSTimeDiffToNow(loggedMs) > 8000))
        {
            loggedMs = WorldTimer::getMSTime();
            std::string reasons;
            for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
                if (Player* pMember = itr->getSource())
                    if (pMember->GetClass() == CLASS_HUNTER && pMember->IsInMap(me))
                        if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                        {
                            SpellEntry const* pShot = pAI->m_spells.hunter.pTranquilizingShot;
                            char const* why = !pShot ? "no spell" : !pMember->IsAlive() ? "dead" : pAI->m_hiding ? "hiding" :
                                pMember->HasAuraType(SPELL_AURA_FEIGN_DEATH) ? "feigned" :
                                pMember->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL) ? "stunned/no control" :
                                !pMember->IsSpellReady(pShot) ? "cooldown" : pMember->HasGCD(pShot) ? "global cooldown" :
                                pMember->GetPower(POWER_MANA) < Spell::CalculatePowerCost(pShot, pMember) ? "no mana" :
                                !pMember->IsWithinLOSInMap(pBoss) ? "no sight" : !pAI->CanTryToCastSpell(pBoss, pShot) ? "cast rules (range/state)" :
                                "range";
                            char part[96];
                            snprintf(part, sizeof(part), "%s%s %.0f yd: %s", reasons.empty() ? "" : "; ", pMember->GetName(), pMember->GetDistance(pBoss), why);
                            reasons += part;
                        }
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tranq] NO HUNTER CAN SHOOT on %s's Frenzy: %s", GetLogName(pBoss).c_str(), reasons.c_str());
        }
    }
    if (pChosen != this)
        return false;
    // 2026-11-17 (user: "if hunter 1 tranqs and fails, hunter 2 goes instantly"): the next ready hunter shoots once the last shot
    // had PB_TRANQ_FLIGHT_MS to land and the Frenzy is still on (missed / resisted); no second shot at a hit still in the air.
    static std::map<ObjectGuid, uint32> s_lastTranqMs;
    auto const last = s_lastTranqMs.find(pBoss->GetObjectGuid());
    if (last != s_lastTranqMs.end() && WorldTimer::getMSTimeDiffToNow(last->second) < PB_TRANQ_FLIGHT_MS)
        return false;
    if (me->IsNonMeleeSpellCasted(false))
        me->InterruptNonMeleeSpells(false);
    if (me->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
        me->InterruptSpell(CURRENT_AUTOREPEAT_SPELL, true);
    // 2026-11-18 (user: "hunter not tranqing on DPS pause / pull timer"; 11:47:33 result 124 = target not in front: the hunters
    // walked to/from their hide spot and a moving bot cannot turn): stop, face him, shoot (its walk goes on afterwards).
    if (me->IsMoving())
    {
        me->StopMoving();
        me->GetMotionMaster()->Clear(false, true);
        me->GetMotionMaster()->MoveIdle();
    }
    me->SetFacingToObject(pBoss);
    if (!me->HasInArc(pBoss))
        return true; // turned now; it shoots next update
    SpellCastResult const result = DoCastSpell(pBoss, m_spells.hunter.pTranquilizingShot);
    if (result != SPELL_CAST_OK)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tranq] %s (hunter%u): Tranquilizing Shot FAILED (result %u, %.0f yd)", me->GetName(), best,
            uint32(result), me->GetDistance(pBoss));
        return false;
    }
    s_lastTranqMs[pBoss->GetObjectGuid()] = WorldTimer::getMSTime();
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tranq] %s (hunter%u): Tranquilizing Shot on %s (%.0f yd)", me->GetName(), best,
        GetLogName(pBoss).c_str(), me->GetDistance(pBoss));
    return true;
}

bool PartyBotAI::HasBossSwap(ObjectGuid leaderGuid)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    if (itr == s_activeBoss.end() || itr->second.swapSpells.empty())
        return false;
    auto const sw = s_planSwitches.find(leaderGuid);
    return sw == s_planSwitches.end() || !sw->second.swapOff;
}

PartyBotPlanSwitches PartyBotAI::GetPlanSwitches(ObjectGuid leaderGuid)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_planSwitches.find(leaderGuid);
    return itr == s_planSwitches.end() ? PartyBotPlanSwitches() : itr->second;
}

void PartyBotAI::SetPlanSwitches(ObjectGuid leaderGuid, PartyBotPlanSwitches const& switches)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    if (!switches.dpsPause && !switches.nuke && !switches.swapOff)
        s_planSwitches.erase(leaderGuid);
    else
        s_planSwitches[leaderGuid] = switches;
}

uint32 PartyBotAI::GetBossEggWait(ObjectGuid leaderGuid)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    return itr == s_activeBoss.end() ? 0 : itr->second.eggWaitSeconds;
}

bool PartyBotAI::GetBossCurses(ObjectGuid leaderGuid)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    return itr == s_activeBoss.end() || itr->second.curses;
}

void PartyBotAI::GetBossSpotRules(ObjectGuid leaderGuid, bool& pullOnSpot, bool& tanksOnSpot, uint32& swapEverySeconds)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    bool const on = itr != s_activeBoss.end();
    pullOnSpot = on && itr->second.pull == PB_BOSS_PULL_TANK && itr->second.pullOnSpot;
    tanksOnSpot = on && itr->second.tanksOnSpot;
    swapEverySeconds = on ? itr->second.swapEverySeconds : 0;
}

uint8 PartyBotAI::GetBossHideStacksFor(ObjectGuid leaderGuid, uint8 role)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    return itr == s_activeBoss.end() || !itr->second.hideAura ? 0 : itr->second.HideStacksFor(role);
}

// 2026-11-17 (user Firemaw: "knockback OFF for the bots"): a party bot whose leader's active plan says knockback off ignores a
// creature's knockback (the spell's other effects, e.g. Wing Buffet's threat halving, still land).
bool PartyBotAI::IgnoresKnockback(Unit* pTarget, WorldObject const* pCaster)
{
    if (!pTarget || !pCaster || !pCaster->IsCreature() || !pTarget->IsPlayer())
        return false;
    PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(static_cast<Player*>(pTarget)->AI());
    if (!pAI)
        return false;
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(pAI->m_leaderGuid);
    return itr != s_activeBoss.end() && itr->second.knockbackOff;
}

uint8 PartyBotAI::GetBossRotateStacks(ObjectGuid leaderGuid)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    return itr == s_activeBoss.end() || !itr->second.tanksOnSpot ? 0 : itr->second.rotateStacks;
}

bool PartyBotAI::IsBossCapTopTank(ObjectGuid leaderGuid)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    return itr != s_activeBoss.end() && itr->second.capTopTank;
}

int32 PartyBotAI::GetBossOtWait(ObjectGuid leaderGuid)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    return itr == s_activeBoss.end() ? -1 : itr->second.otWaitSeconds;
}

bool PartyBotAI::SetActiveBossWaits(ObjectGuid leaderGuid, int32 dpsSeconds, int32 otSeconds)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    if (itr == s_activeBoss.end())
        return false;
    if (dpsSeconds != -2)
        itr->second.pullSeconds = uint32(dpsSeconds);
    if (otSeconds != -2)
        itr->second.otWaitSeconds = otSeconds;
    return WriteBossProfile(itr->second);
}

bool PartyBotAI::GetBossCamp(ObjectGuid leaderGuid)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    return itr == s_activeBoss.end() || itr->second.camp;
}

std::string PartyBotAI::GetSpotOwner(ObjectGuid leaderGuid, uint32 mapId)
{
    std::lock_guard<std::mutex> lock(s_bossMutex);
    auto const itr = s_activeBoss.find(leaderGuid);
    if (itr != s_activeBoss.end() && itr->second.mapId == mapId)
        return "boss profile " + itr->second.name;
    return "map " + std::to_string(mapId);
}

// The spots a leader's spot commands change: the active boss profile's on this map (written to its
// file), else the map's (spots_map<id>.txt). edit returns false = nothing changed (nothing written).
// Result: 1 changed + written, 0 nothing changed, -1 file error. owner = "boss profile x" / "map 469".
// 28: plan = that boss plan of the leader's map instead (the active copy too when it is the active profile).
static int32 EditLeaderSpots(Player* pLeader, std::function<bool(std::vector<PartyBotSpot>&)> const& edit, std::string& owner,
    std::string const& plan = "")
{
    uint32 const mapId = pLeader->GetMapId();
    if (!plan.empty())
    {
        owner = "plan " + plan;
        std::lock_guard<std::mutex> lock(s_bossMutex);
        auto const itr = s_activeBoss.find(pLeader->GetObjectGuid());
        if (itr != s_activeBoss.end() && itr->second.mapId == mapId && itr->second.name == plan)
        {
            if (!edit(itr->second.spots))
                return 0;
            return PartyBotAI::WriteBossProfile(itr->second) ? 1 : -1;
        }
        PartyBotBossProfile profile;
        std::string problems;
        if (!PartyBotAI::LoadBossProfile(mapId, plan, profile, problems))
            return -1;
        if (!edit(profile.spots))
            return 0;
        return PartyBotAI::WriteBossProfile(profile) ? 1 : -1;
    }
    {
        std::lock_guard<std::mutex> lock(s_bossMutex);
        auto const itr = s_activeBoss.find(pLeader->GetObjectGuid());
        if (itr != s_activeBoss.end() && itr->second.mapId == mapId)
        {
            owner = "boss profile " + itr->second.name;
            if (!edit(itr->second.spots))
                return 0;
            return PartyBotAI::WriteBossProfile(itr->second) ? 1 : -1;
        }
    }
    owner = "map " + std::to_string(mapId);
    std::lock_guard<std::mutex> lock(s_spotMutex);
    if (!edit(LoadSpotsLocked(mapId)))
        return 0;
    return WriteSpotsLocked(mapId) ? 1 : -1;
}

std::vector<std::string> PartyBotAI::SplitSpotGroup(std::string const& group)
{
    std::vector<std::string> names;
    std::istringstream in(group);
    for (std::string name; std::getline(in, name, '+');)
        if (!name.empty() && std::find(names.begin(), names.end(), name) == names.end())
            names.push_back(name);
    return names;
}

std::string PartyBotAI::JoinSpotGroup(std::vector<std::string> const& names)
{
    std::string group;
    for (auto const& name : names)
        group += (group.empty() ? "" : "+") + name;
    return group;
}

// 23a: spot name changes style or goes away: the other spread spots of its group stop sharing their
// points with it (their bots keep the points in order, without name's bots).
static void DetachFromSpreadGroups(std::vector<PartyBotSpot>& spots, std::string const& name)
{
    for (auto& spot : spots)
    {
        if (spot.style != PB_SPOT_SPREAD || spot.name == name)
            continue;
        std::vector<std::string> names = PartyBotAI::SplitSpotGroup(spot.group);
        auto const itr = std::find(names.begin(), names.end(), name);
        if (itr == names.end())
            continue;
        names.erase(itr);
        spot.group = PartyBotAI::JoinSpotGroup(names);
    }
}

static char const* GetSpotStyleName(PartyBotSpotStyle style)
{
    return style == PB_SPOT_CLOSE ? "close" : style == PB_SPOT_SPREAD ? "spread" : "stacked";
}

bool PartyBotAI::SaveSpot(Player* pLeader, std::string const& name, float x, float y, float z, PartyBotSpotStyle style,
    std::string const& plan, float yards)
{
    PartyBotSpot spot = { name, x, y, z };
    spot.style = style;
    spot.yards = style == PB_SPOT_CLOSE ? yards : 0.0f;
    std::string owner;
    int32 const result = EditLeaderSpots(pLeader, [&spot](std::vector<PartyBotSpot>& spots)
    {
        DetachFromSpreadGroups(spots, spot.name);
        auto const itr = std::find_if(spots.begin(), spots.end(), [&spot](PartyBotSpot const& s) { return s.name == spot.name; });
        if (itr != spots.end())
            *itr = spot;
        else
            spots.push_back(spot);
        return true;
    }, owner, plan);
    if (result < 0)
        return false;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: spot %s (%s) saved in %s (%.1f, %.1f, %.1f)", pLeader->GetName(),
        name.c_str(), GetSpotStyleName(style), owner.c_str(), x, y, z);
    // 2026-11-18 (user: "an overall healer save overrules the melee healers"): saving spot healer empties the plan's
    // healgroup melee (every healer to the Healer spot; melee healers are picked again with the Melee healer button).
    if (name == "healer")
    {
        uint32 const mapId = pLeader->GetMapId();
        std::lock_guard<std::mutex> lock(s_bossMutex);
        auto const itr = s_activeBoss.find(pLeader->GetObjectGuid());
        bool const active = itr != s_activeBoss.end() && itr->second.mapId == mapId && (plan.empty() || itr->second.name == plan);
        PartyBotBossProfile profile;
        std::string problems;
        PartyBotBossProfile* pProfile = active ? &itr->second : nullptr;
        if (!pProfile && !plan.empty() && LoadBossProfile(mapId, plan, profile, problems))
            pProfile = &profile;
        if (pProfile && !pProfile->healMelee.empty())
        {
            pProfile->healMelee.clear();
            bool const written = WriteBossProfile(*pProfile);
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: spot healer saved: melee healers of plan %s cleared%s", pLeader->GetName(),
                pProfile->name.c_str(), written ? "" : " (FILE NOT WRITTEN)");
        }
    }
    return true;
}

bool PartyBotAI::SaveSpreadSpots(Player* pLeader, std::vector<std::string> const& names, float yards,
    std::vector<PartyBotSpotPoint> const& points, std::string const& plan)
{
    if (names.empty() || points.empty())
        return false;
    std::string const group = JoinSpotGroup(names);
    std::string owner;
    int32 const result = EditLeaderSpots(pLeader, [&](std::vector<PartyBotSpot>& spots)
    {
        for (auto const& name : names)
            DetachFromSpreadGroups(spots, name);
        for (auto const& name : names)
        {
            auto itr = std::find_if(spots.begin(), spots.end(), [&name](PartyBotSpot const& s) { return s.name == name; });
            if (itr == spots.end())
            {
                // A spot without its own saved place: the first point (the run's start) is the spot.
                PartyBotSpot const created = { name, points.front().x, points.front().y, points.front().z };
                spots.push_back(created);
                itr = spots.end() - 1;
            }
            itr->style = PB_SPOT_SPREAD;
            itr->group = group;
            itr->yards = yards;
            itr->points = points;
        }
        return true;
    }, owner, plan);
    if (result < 0)
        return false;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: spread %s saved in %s: %u points, %.0f yd apart", pLeader->GetName(),
        group.c_str(), owner.c_str(), uint32(points.size()), yards);
    return true;
}

bool PartyBotAI::ClearSpot(Player* pLeader, std::string const& name, std::string const& plan)
{
    std::string owner;
    return EditLeaderSpots(pLeader, [&name](std::vector<PartyBotSpot>& spots)
    {
        size_t const before = spots.size();
        if (name == "all")
            spots.clear();
        else
        {
            DetachFromSpreadGroups(spots, name);
            spots.erase(std::remove_if(spots.begin(), spots.end(), [&name](PartyBotSpot const& s) { return s.name == name; }), spots.end());
        }
        return spots.size() != before;
    }, owner, plan) > 0;
}

std::vector<PartyBotSpot> PartyBotAI::GetPlanSpots(ObjectGuid leaderGuid, uint32 mapId, std::string const& plan)
{
    {
        std::lock_guard<std::mutex> lock(s_bossMutex);
        auto const itr = s_activeBoss.find(leaderGuid);
        if (itr != s_activeBoss.end() && itr->second.mapId == mapId && itr->second.name == plan)
            return itr->second.spots;
    }
    PartyBotBossProfile profile;
    std::string problems;
    return LoadBossProfile(mapId, plan, profile, problems) ? profile.spots : std::vector<PartyBotSpot>();
}

std::vector<PartyBotSpot> PartyBotAI::GetSpots(ObjectGuid leaderGuid, uint32 mapId)
{
    {
        std::lock_guard<std::mutex> lock(s_bossMutex);
        auto const itr = s_activeBoss.find(leaderGuid);
        if (itr != s_activeBoss.end() && itr->second.mapId == mapId)
            return itr->second.spots;
    }
    std::lock_guard<std::mutex> lock(s_spotMutex);
    return LoadSpotsLocked(mapId);
}

// ---------------------------------------------------------------------------------------------
// 22 profile gear swap. "onyxia" = the back slot gets the Onyxia Scale Cloak; "fr" = every armour,
// jewellery and back slot gets the owned bag piece with the most fire resistance (item + enchant) if
// it beats the worn one. Test fill (gear level 2+ bots, any level for the player's .partybot me; test
// only, real play uses owned items): missing pieces are created in the bags first - the Onyxia Scale Cloak
// for every bot from gear level 2, and on "fr" the FR set of the bot's role/armour class (tanks: GEAR_DRAFT.md,
// 21b: cloth/leather/mail/plate DPS). Enchants: the list's (+20 FR arcanum on tanks, +7 FR cloak), else the
// enchant of the item worn in that slot now (head/legs/gloves/bracers keep theirs); normal items keep theirs.
#define PB_ITEM_ONYXIA_SCALE_CLOAK 15138
#define PB_ENCHANT_FR_ARCANUM 1505      // Lesser Arcanum of Resilience: +20 fire resistance
#define PB_ENCHANT_FR_CLOAK 2463        // Enchant Cloak - Fire Resistance: +7

struct PartyBotSwapFill
{
    uint32 itemId;
    uint8 slot;
    uint32 enchantId;                   // 0 = the enchant of the worn item in that slot
};
// Gear level 1 (user 2026-11-14, option B without shoulders): pre-raid pieces only - no Molten Core gear (every
// Dark Iron FR craft needs Fiery/Lava Core), no Onyxia items, normal items' enchants untouched.
static PartyBotSwapFill const s_tankFireFillGl1[] =
{
    { 16309, EQUIPMENT_SLOT_NECK,     0 },                      // Drakefire Amulet (quest)
    { 12905, EQUIPMENT_SLOT_BACK,     PB_ENCHANT_FR_CLOAK },    // Wildfire Cape (UBRS) +7 FR (approved)
    { 12602, EQUIPMENT_SLOT_OFFHAND,  0 },                      // Draconian Deflector (UBRS)
    { 11767, EQUIPMENT_SLOT_WRISTS,   0 },                      // Emberplate Armguards (BRD)
    { 13527, EQUIPMENT_SLOT_FEET,     0 },                      // Lavawalker Greaves (Stratholme)
    { 11604, EQUIPMENT_SLOT_CHEST,    0 },                      // Dark Iron Plate (blacksmithing, BRD materials)
    { 12631, EQUIPMENT_SLOT_HANDS,    0 },                      // Fiery Plate Gauntlets (blacksmithing)
    { 11811, EQUIPMENT_SLOT_TRINKET2, 0 },                      // Smoking Heart of the Mountain (BRD craft)
};
// Gear level 2+ (GEAR_DRAFT.md tank FR swap).
static PartyBotSwapFill const s_tankFireFill[] =
{
    { 19148, EQUIPMENT_SLOT_HEAD,     PB_ENCHANT_FR_ARCANUM },  // Dark Iron Helm
    { 17013, EQUIPMENT_SLOT_LEGS,     PB_ENCHANT_FR_ARCANUM },  // Dark Iron Leggings
    { 19164, EQUIPMENT_SLOT_HANDS,    0 },                      // Dark Iron Gauntlets
    { 17014, EQUIPMENT_SLOT_WRISTS,   0 },                      // Dark Iron Bracers
    { 18638, EQUIPMENT_SLOT_TRINKET2, 0 },                      // Hyper-Radiant Flame Reflector (needs Engineering)
    { 12602, EQUIPMENT_SLOT_OFFHAND,  0 },                      // Draconian Deflector (user 2026-11-14), keeps the shield enchant
    { 16309, EQUIPMENT_SLOT_NECK,     0 },                      // Drakefire Amulet (user 2026-11-14)
};
// 21b (user 2026-11-14, revised): healers/DPS keep their own gear (Tier 1 set bonus kept: at most one Tier 1
// piece swapped; the Tier 2 legs slot is free) and add a few FR pieces with stats for their role plus one FR ring;
// only tanks wear heavy FR. Weapons, off-hand, wand, neck and trinkets stay (outfits already carry Onyxia Tooth
// Pendant / Royal Seal of Eldre'Thalas where they fit). Back: gear level 1 Wildfire Cape (+7 FR, created only),
// gear level 2+ the Onyxia Scale Cloak (+7, filled for every bot above). Gear level 1 = no Molten Core/Onyxia
// items. Pieces copy the worn slot's enchant.
#define PB_FILL_WILDFIRE_CAPE { 12905, EQUIPMENT_SLOT_BACK, PB_ENCHANT_FR_CLOAK }
#define PB_FILL_OCEANS_BREEZE { 18399, EQUIPMENT_SLOT_FINGER1, 0 }   // ring 15 FR, 7 agi 4 str 4 sta (MC Hydraxian quest)
#define PB_FILL_TIDAL_LOOP    { 18398, EQUIPMENT_SLOT_FINGER1, 0 }   // ring 15 FR, 7 int 4 spi 4 sta (same quest)
// Black Dragon Mail: 2 pieces +1% hit (hunter, fury warrior).
static PartyBotSwapFill const s_blackDragonFillGl1[] =
{
    PB_FILL_WILDFIRE_CAPE,
    { 15050, EQUIPMENT_SLOT_CHEST,    0 },                      // Black Dragonscale Breastplate 12 (+50 AP)
    { 15052, EQUIPMENT_SLOT_LEGS,     0 },                      // Black Dragonscale Leggings 13 (+54 AP)
};
static PartyBotSwapFill const s_blackDragonFill[] =
{
    { 15052, EQUIPMENT_SLOT_LEGS,     0 },                      // Black Dragonscale Leggings 13 (+54 AP; Tier 2 legs slot)
    { 16984, EQUIPMENT_SLOT_FEET,     0 },                      // Black Dragonscale Boots 24 (+28 AP; MC materials)
    PB_FILL_OCEANS_BREEZE,
};
static PartyBotSwapFill const s_mageFireFillGl1[] =
{
    PB_FILL_WILDFIRE_CAPE,
    { 13369, EQUIPMENT_SLOT_FEET,     0 },                      // Fire Striders 15 (+29 fire damage, Stratholme)
};
static PartyBotSwapFill const s_mageFireFill[] =
{
    { 13369, EQUIPMENT_SLOT_FEET,     0 },                      // Fire Striders 15 (+29 fire damage)
    { 19165, EQUIPMENT_SLOT_LEGS,     0 },                      // Flarecore Leggings 16 (+43 spell damage; MC)
    PB_FILL_TIDAL_LOOP,
};
static PartyBotSwapFill const s_casterFireFillGl1[] =             // warlock, priest (gear level 1)
{
    PB_FILL_WILDFIRE_CAPE,
};
static PartyBotSwapFill const s_warlockFireFill[] =               // warlock, shadow priest
{
    { 16979, EQUIPMENT_SLOT_HANDS,    0 },                      // Flarecore Gloves 25 (14 int; MC materials)
    { 19165, EQUIPMENT_SLOT_LEGS,     0 },                      // Flarecore Leggings 16 (+43 spell damage)
    PB_FILL_TIDAL_LOOP,
};
static PartyBotSwapFill const s_priestHealFireFill[] =
{
    { 16980, EQUIPMENT_SLOT_SHOULDERS, 0 },                     // Flarecore Mantle 24 (10 int, 10 spirit; MC)
    PB_FILL_TIDAL_LOOP,
};
static PartyBotSwapFill const s_rogueFireFillGl1[] =
{
    PB_FILL_WILDFIRE_CAPE,
    { 18325, EQUIPMENT_SLOT_HEAD,     0 },                      // Felhide Cap 8 (21 agi, Dire Maul)
};
static PartyBotSwapFill const s_rogueFireFill[] =
{
    { 19163, EQUIPMENT_SLOT_WAIST,    0 },                      // Molten Belt 12 (28 agi; MC materials)
    PB_FILL_OCEANS_BREEZE,
};
static PartyBotSwapFill const s_druidFireFillGl1[] =
{
    PB_FILL_WILDFIRE_CAPE,
    { 12464, EQUIPMENT_SLOT_HANDS,    0 },                      // Bloodfire Talons 10 (int, spirit, +18 spell damage)
};
static PartyBotSwapFill const s_druidFireFill[] =
{
    { 18875, EQUIPMENT_SLOT_LEGS,     0 },                      // Salamander Scale Pants 10 (+51 healing; MC)
    { 19162, EQUIPMENT_SLOT_WAIST,    0 },                      // Corehound Belt 12 (+62 healing; MC materials)
    PB_FILL_TIDAL_LOOP,
};
static PartyBotSwapFill const s_shamanFireFillGl1[] =
{
    PB_FILL_WILDFIRE_CAPE,
    { 15047, EQUIPMENT_SLOT_CHEST,    0 },                      // Red Dragonscale Breastplate 12 (+66 healing)
};
static PartyBotSwapFill const s_shamanFireFill[] =
{
    PB_FILL_TIDAL_LOOP,                                         // 23 user: shoulders stay Tier 1 (was Fiery Chain Shoulders)
};

// The FR test set of a role/class at a gear level (3+ use the gear level 2 set, like the outfits).
static std::vector<PartyBotSwapFill> GetFireFill(uint8 playerClass, CombatBotRoles role, uint8 gearLevel)
{
    std::vector<PartyBotSwapFill> fill;
    bool const gl2 = gearLevel >= 2;
    auto add = [&fill](PartyBotSwapFill const* pFirst, size_t count) { fill.insert(fill.end(), pFirst, pFirst + count); };
#define PB_ADD_FILL(gl1List, gl2List) gl2 ? add(gl2List, sizeof(gl2List) / sizeof(gl2List[0])) : add(gl1List, sizeof(gl1List) / sizeof(gl1List[0]))
    if (role == ROLE_TANK)
        PB_ADD_FILL(s_tankFireFillGl1, s_tankFireFill);
    else switch (playerClass)
    {
        case CLASS_MAGE:    PB_ADD_FILL(s_mageFireFillGl1, s_mageFireFill); break;
        case CLASS_WARLOCK: PB_ADD_FILL(s_casterFireFillGl1, s_warlockFireFill); break;
        case CLASS_PRIEST:
            if (role == ROLE_HEALER)
                PB_ADD_FILL(s_casterFireFillGl1, s_priestHealFireFill);
            else
                PB_ADD_FILL(s_casterFireFillGl1, s_warlockFireFill);
            break;
        case CLASS_ROGUE:   PB_ADD_FILL(s_rogueFireFillGl1, s_rogueFireFill); break;
        case CLASS_DRUID:   PB_ADD_FILL(s_druidFireFillGl1, s_druidFireFill); break;
        case CLASS_SHAMAN:  PB_ADD_FILL(s_shamanFireFillGl1, s_shamanFireFill); break;
        case CLASS_HUNTER:
        case CLASS_WARRIOR:
        case CLASS_PALADIN: PB_ADD_FILL(s_blackDragonFillGl1, s_blackDragonFill); break;
        default: break;
    }
#undef PB_ADD_FILL
    return fill;
}

std::set<uint32> PartyBotAI::GetFireTestItems(uint8 playerClass, CombatBotRoles role, uint8 gearLevel)
{
    std::set<uint32> items;
    if (gearLevel >= 2)
        items.insert(PB_ITEM_ONYXIA_SCALE_CLOAK);
    for (auto const& piece : GetFireFill(playerClass, role, gearLevel))
        items.insert(piece.itemId);
    return items;
}

std::set<uint32> PartyBotAI::GetOtherGearLevelItems(uint8 playerClass, CombatBotRoles role, uint8 gearLevel)
{
    uint8 const maxLevel = uint8(sWorld.getConfig(CONFIG_UINT32_MAX_PLAYER_LEVEL));
    // 21b: outfits of EVERY role of the class: other gear levels' outfit items are excluded unless this gear level
    // uses them too (a gear level 1 dps must not put on its gear level 2 tank outfit's Molten Core/Onyxia pieces
    // from the bags). FR test pieces: only the own role's set of this gear level (a dps never puts on the tank FR
    // set lying in its bags; user: only tanks wear heavy FR).
    static CombatBotRoles const s_roles[] = { ROLE_TANK, ROLE_HEALER, ROLE_MELEE_DPS, ROLE_RANGE_DPS };
    std::set<uint32> mine = GetFireTestItems(playerClass, role, gearLevel), others;
    for (uint8 level = 1; level <= 9; ++level)
        for (CombatBotRoles const anyRole : s_roles)
        {
            for (uint32 itemId : GetFireTestItems(playerClass, anyRole, level))
                others.insert(itemId);
            if (PlayerPremadeGearTemplate const* pOutfit = FindGearLevelOutfit(playerClass, anyRole, maxLevel, level))
                for (auto const& item : pOutfit->items)
                    (level == gearLevel ? mine : others).insert(item.itemId);
        }
    for (uint32 itemId : mine)
        others.erase(itemId);
    return others;
}

// .partybot gear N on a bot (test tool): FR/Onyxia test pieces of other gear levels leave its bags, so a gear
// level 1 bot never puts on gear level 2 test pieces (bots in real play never get test pieces).
void PartyBotAI::RemoveOtherLevelFireTestItems(uint8 gearLevel)
{
    std::set<uint32> keep = GetFireTestItems(me->GetClass(), m_role, gearLevel);
    std::string removed;
    for (uint8 level = 1; level <= 2; ++level)
        for (uint32 itemId : GetFireTestItems(me->GetClass(), m_role, level))
            if (!keep.count(itemId))
                if (uint32 const count = me->GetItemCount(itemId))
                {
                    if (me->HasItemWithIdEquipped(itemId))
                        continue; // worn (only possible during a swap): restore handles it
                    me->DestroyItemCount(itemId, count, true);
                    if (ItemPrototype const* pProto = sObjectMgr.GetItemPrototype(itemId))
                        removed += (removed.empty() ? "" : ", ") + std::string(pProto->Name1);
                }
    if (!removed.empty())
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Gear] %s: gear level %u: test pieces of other gear levels removed: %s", me->GetName(),
            uint32(gearLevel), removed.c_str());
}

// Pairs: the second slot first, so a single FR ring/trinket replaces the second one (draft: trinket 2).
static uint8 const s_fireSwapSlots[] =
{
    EQUIPMENT_SLOT_HEAD, EQUIPMENT_SLOT_NECK, EQUIPMENT_SLOT_SHOULDERS, EQUIPMENT_SLOT_BACK, EQUIPMENT_SLOT_CHEST,
    EQUIPMENT_SLOT_WRISTS, EQUIPMENT_SLOT_HANDS, EQUIPMENT_SLOT_WAIST, EQUIPMENT_SLOT_LEGS, EQUIPMENT_SLOT_FEET,
    EQUIPMENT_SLOT_FINGER2, EQUIPMENT_SLOT_FINGER1, EQUIPMENT_SLOT_TRINKET2, EQUIPMENT_SLOT_TRINKET1,
    EQUIPMENT_SLOT_OFFHAND, // shields only: a worn shield for an owned shield with more fire resistance
};

static int32 GetItemFireResistance(Item const* pItem)
{
    int32 value = pItem->GetProto()->FireRes;
    for (uint32 e = 0; e < MAX_ENCHANTMENT_SLOT; ++e)
        if (SpellItemEnchantmentEntry const* pEnchant = sSpellItemEnchantmentStore.LookupEntry(pItem->GetEnchantmentId(EnchantmentSlot(e))))
            for (uint32 i = 0; i < 3; ++i)
            {
                if (pEnchant->type[i] == ITEM_ENCHANTMENT_TYPE_RESISTANCE && pEnchant->spellid[i] == SPELL_SCHOOL_FIRE)
                    value += int32(pEnchant->amount[i]);
                // 21b: 1.12 resistance enchants (cloak +7 FR 2463, arcanum +20 FR 1505) are "equip spell" enchants:
                // a hidden aura spell adds the resistance while the item is worn.
                else if (pEnchant->type[i] == ITEM_ENCHANTMENT_TYPE_EQUIP_SPELL)
                    if (SpellEntry const* pSpell = sSpellMgr.GetSpellEntry(pEnchant->spellid[i]))
                        for (uint32 j = 0; j < MAX_EFFECT_INDEX; ++j)
                            if (pSpell->EffectApplyAuraName[j] == SPELL_AURA_MOD_RESISTANCE &&
                                (pSpell->EffectMiscValue[j] & SPELL_SCHOOL_MASK_FIRE))
                                value += pSpell->CalculateSimpleValue(SpellEffectIndex(j));
            }
    return value;
}

std::string PartyBotAI::ApplyGearSwap(PartyBotGearSwap swap, bool testFill, uint8 gearLevel, std::set<uint32> const* pExcluded,
    std::string* pDetail)
{
    if (swap == PB_GEAR_SWAP_NONE || !me->IsAlive())
        return "";
    std::string created, skipped;

    // Test fill: create what the bot does not own yet.
    auto fill = [&](uint32 itemId, uint8 slot, uint32 enchantId)
    {
        ItemPrototype const* pProto = sObjectMgr.GetItemPrototype(itemId);
        if (!pProto || me->GetItemCount(itemId) > 0)
            return;
        InventoryResult const use = me->CanUseItem(pProto);
        if (use != EQUIP_ERR_OK)
        {
            skipped += (skipped.empty() ? "" : ", ") + std::string(pProto->Name1) + " (cannot use, error " + std::to_string(uint32(use)) + ")";
            return;
        }
        ItemPosCountVec dest;
        if (me->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, itemId, 1) != EQUIP_ERR_OK)
        {
            skipped += (skipped.empty() ? "" : ", ") + std::string(pProto->Name1) + " (bags full)";
            return;
        }
        Item* pItem = me->StoreNewItem(dest, itemId, true);
        if (!pItem)
            return;
        Item const* pWorn = me->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        uint32 const enchant = enchantId ? enchantId : pWorn ? pWorn->GetEnchantmentId(PERM_ENCHANTMENT_SLOT) : 0;
        if (enchant)
            pItem->SetEnchantment(PERM_ENCHANTMENT_SLOT, enchant, 0, 0);
        created += (created.empty() ? "" : ", ") + std::string(pProto->Name1);
    };
    // 24d/21b: the FR set of the role/armour class and gear level (gear level 1 = pre-raid pieces only);
    // the Onyxia Scale Cloak (raid) only from gear level 2.
    if (testFill && swap == PB_GEAR_SWAP_FR && me->GetLevel() >= sWorld.getConfig(CONFIG_UINT32_MAX_PLAYER_LEVEL))
        for (auto const& piece : GetFireFill(me->GetClass(), m_role, gearLevel))
            fill(piece.itemId, piece.slot, piece.enchantId);
    if (testFill && gearLevel >= 2 && me->GetLevel() >= sWorld.getConfig(CONFIG_UINT32_MAX_PLAYER_LEVEL))
    {
        // user 2026-11-14: the Onyxia Scale Cloak always carries the +7 fire resistance enchant (test gear).
        fill(PB_ITEM_ONYXIA_SCALE_CLOAK, EQUIPMENT_SLOT_BACK, PB_ENCHANT_FR_CLOAK);
        // An owned cloak without it (created earlier by test gear) gets it too; a worn one is re-applied.
        auto enchantCloak = [this, &created](Item* pItem, bool worn)
        {
            if (!pItem || pItem->GetEntry() != PB_ITEM_ONYXIA_SCALE_CLOAK || pItem->GetEnchantmentId(PERM_ENCHANTMENT_SLOT) == PB_ENCHANT_FR_CLOAK)
                return;
            if (worn)
                me->ApplyEnchantment(pItem, PERM_ENCHANTMENT_SLOT, false);
            pItem->SetEnchantment(PERM_ENCHANTMENT_SLOT, PB_ENCHANT_FR_CLOAK, 0, 0);
            if (worn)
                me->ApplyEnchantment(pItem, PERM_ENCHANTMENT_SLOT, true);
            created += (created.empty() ? "" : ", ") + std::string("+7 fire resistance on the owned Onyxia Scale Cloak");
        };
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < INVENTORY_SLOT_ITEM_END; ++slot) // worn + backpack
            enchantCloak(me->GetItemByPos(INVENTORY_SLOT_BAG_0, slot), slot < EQUIPMENT_SLOT_END);
        for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
            if (Bag* pBag = dynamic_cast<Bag*>(me->GetItemByPos(INVENTORY_SLOT_BAG_0, bag)))
                for (uint32 slot = 0; slot < pBag->GetBagSize(); ++slot)
                    enchantCloak(pBag->GetItemByPos(uint8(slot)), false);
    }

    // Choose: slot -> bag item.
    std::vector<std::pair<uint8, Item*>> plan;
    std::set<Item*> used;
    auto bagItems = [this]()
    {
        std::vector<Item*> items;
        for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
            if (Item* pItem = me->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                items.push_back(pItem);
        for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
            if (Bag* pBag = dynamic_cast<Bag*>(me->GetItemByPos(INVENTORY_SLOT_BAG_0, bag)))
                for (uint32 slot = 0; slot < pBag->GetBagSize(); ++slot)
                    if (Item* pItem = pBag->GetItemByPos(uint8(slot)))
                        items.push_back(pItem);
        return items;
    };
    std::vector<Item*> const owned = bagItems();
    // 21b: of a ring/trinket pair the slot whose worn item has less fire resistance is filled first, so a new
    // FR piece replaces a non-FR one, not a worn FR piece (tie: the listed order, second slot first).
    std::vector<uint8> slots(std::begin(s_fireSwapSlots), std::end(s_fireSwapSlots));
    for (size_t i = 0; i + 1 < slots.size(); ++i)
        if ((slots[i] == EQUIPMENT_SLOT_FINGER2 || slots[i] == EQUIPMENT_SLOT_TRINKET2))
        {
            Item const* pFirst = me->GetItemByPos(INVENTORY_SLOT_BAG_0, slots[i]);
            Item const* pSecond = me->GetItemByPos(INVENTORY_SLOT_BAG_0, slots[i + 1]);
            if ((pFirst ? GetItemFireResistance(pFirst) : 0) > (pSecond ? GetItemFireResistance(pSecond) : 0))
                std::swap(slots[i], slots[i + 1]);
        }
    for (uint8 slot : slots)
    {
        if (swap == PB_GEAR_SWAP_ONYXIA && slot != EQUIPMENT_SLOT_BACK)
            continue;
        Item const* pWorn = me->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        // 27 (Firemaw test 01:20: Shadow Flame 58k, killed 2 tanks): on "fr" too the back slot takes the owned Onyxia
        // Scale Cloak (Shadow Flame protection beats a few points of fire resistance).
        bool const onyxiaBack = slot == EQUIPMENT_SLOT_BACK && (swap == PB_GEAR_SWAP_ONYXIA ||
            std::any_of(owned.begin(), owned.end(), [](Item* pItem) { return pItem->GetEntry() == PB_ITEM_ONYXIA_SCALE_CLOAK; }));
        if (onyxiaBack && pWorn && pWorn->GetEntry() == PB_ITEM_ONYXIA_SCALE_CLOAK)
            continue;
        bool const shieldSlot = slot == EQUIPMENT_SLOT_OFFHAND;
        if (shieldSlot && (!pWorn || pWorn->GetProto()->InventoryType != INVTYPE_SHIELD))
            continue;
        int32 best = pWorn ? GetItemFireResistance(pWorn) : 0;
        Item* pBest = nullptr;
        for (Item* pItem : owned)
        {
            if (used.count(pItem) || (shieldSlot && pItem->GetProto()->InventoryType != INVTYPE_SHIELD) ||
                (pExcluded && pExcluded->count(pItem->GetEntry())))
                continue;
            if (onyxiaBack ? pItem->GetEntry() != PB_ITEM_ONYXIA_SCALE_CLOAK : GetItemFireResistance(pItem) <= best)
                continue;
            uint16 dest = 0;
            if (me->CanEquipItem(slot, dest, pItem, true) != EQUIP_ERR_OK || dest != ((INVENTORY_SLOT_BAG_0 << 8) | slot))
                continue;
            best = GetItemFireResistance(pItem);
            pBest = pItem;
        }
        if (pBest)
        {
            plan.push_back({ slot, pBest });
            used.insert(pBest);
        }
    }

    // Swap (armour cannot be changed in combat: the combat flag is lifted for it, like .partybot gear).
    bool const inCombat = me->IsInCombat();
    if (inCombat)
        me->RemoveFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_IN_COMBAT);
    std::string worn, failed;
    for (auto const& step : plan)
    {
        uint8 const slot = step.first;
        Item* pNew = step.second;
        Item const* pOld = me->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        ObjectGuid const oldGuid = pOld ? pOld->GetObjectGuid() : ObjectGuid();
        std::string const name = pNew->GetProto()->Name1;
        me->SwapItem(pNew->GetPos(), uint16((INVENTORY_SLOT_BAG_0 << 8) | slot));
        if (me->GetItemByPos(INVENTORY_SLOT_BAG_0, slot) == pNew)
        {
            if (!m_gearSwapOriginals.count(slot)) // a second swap keeps the first original
                m_gearSwapOriginals[slot] = oldGuid;
            worn += (worn.empty() ? "" : ", ") + name;
        }
        else
            failed += (failed.empty() ? "" : ", ") + name;
    }
    if (inCombat)
        me->SetFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_IN_COMBAT);

    int32 fire = 0;
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
        if (Item const* pItem = me->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            fire += GetItemFireResistance(pItem);
    char line[1024];
    snprintf(line, sizeof(line), "%s swap: put on %s%s%s%s%s%s%s; fire resistance from gear %d", swap == PB_GEAR_SWAP_FR ? "fr" : "onyxia",
        worn.empty() ? "nothing" : worn.c_str(), created.empty() ? "" : "; test items created: ", created.c_str(),
        skipped.empty() ? "" : "; skipped: ", skipped.c_str(), failed.empty() ? "" : "; FAILED to equip: ", failed.c_str(), fire);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Gear] %s: %s", me->GetName(), line);
    if (pDetail)
        *pDetail = line;
    return worn.empty() && failed.empty() ? "nothing to put on" : failed.empty() ? "ok" : "some failed";
}

std::string PartyBotAI::RestoreGearSwap(char const* why, std::string* pDetail)
{
    // Dead bots cannot change items: they keep the record and restore once alive (UpdateAI).
    if (m_gearSwapOriginals.empty() || !me->IsAlive())
        return "";
    bool const inCombat = me->IsInCombat();
    if (inCombat)
        me->RemoveFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_IN_COMBAT);
    std::string back, failed;
    for (auto const& entry : m_gearSwapOriginals)
    {
        uint8 const slot = entry.first;
        uint16 const pos = uint16((INVENTORY_SLOT_BAG_0 << 8) | slot);
        if (entry.second.IsEmpty())
        {
            // The slot was empty: the swap piece goes back to the bags.
            if (Item* pWorn = me->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            {
                ItemPosCountVec dest;
                uint8 bagSlot = 0;
                if (me->CanStoreItem(NULL_BAG, NULL_SLOT, dest, pWorn, bagSlot, false) == EQUIP_ERR_OK)
                {
                    me->RemoveItem(INVENTORY_SLOT_BAG_0, slot, true);
                    me->StoreItem(dest, pWorn, true);
                    back += (back.empty() ? "" : ", ") + std::string("(empty slot)");
                }
                else
                    failed += (failed.empty() ? "" : ", ") + std::string(pWorn->GetProto()->Name1) + " (bags full)";
            }
            continue;
        }
        Item* pOriginal = me->GetItemByGuid(entry.second);
        if (!pOriginal)
        {
            failed += (failed.empty() ? "" : ", ") + std::string("slot ") + std::to_string(uint32(slot)) + " (original item gone)";
            continue;
        }
        if (pOriginal->GetPos() == pos)
            continue;
        std::string const name = pOriginal->GetProto()->Name1;
        me->SwapItem(pOriginal->GetPos(), pos);
        if (me->GetItemByPos(INVENTORY_SLOT_BAG_0, slot) == pOriginal)
            back += (back.empty() ? "" : ", ") + name;
        else
            failed += (failed.empty() ? "" : ", ") + name;
    }
    if (inCombat)
        me->SetFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_IN_COMBAT);
    m_gearSwapOriginals.clear();
    std::string const line = "swap undone (" + std::string(why) + "): back on " + (back.empty() ? std::string("nothing") : back) +
        (failed.empty() ? "" : "; FAILED: " + failed);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Gear] %s: %s", me->GetName(), line.c_str());
    if (pDetail)
        *pDetail = line;
    return failed.empty() ? "ok" : "some failed";
}

static PartyBotSpot const* FindSpot(std::vector<PartyBotSpot> const& spots, char const* name)
{
    for (auto const& spot : spots)
        if (spot.name == name)
            return &spot;
    return nullptr;
}

static float GetPointDistance(float x1, float y1, float z1, float x2, float y2, float z2)
{
    return std::sqrt((x1 - x2) * (x1 - x2) + (y1 - y2) * (y1 - y2) + (z1 - z2) * (z1 - z2));
}

// Distance from a point to the straight line a -> b (3D).
static float GetSegmentDistance(float px, float py, float pz, PartyBotSpot const& a, PartyBotSpot const& b)
{
    float const dx = b.x - a.x, dy = b.y - a.y, dz = b.z - a.z;
    float const lengthSq = dx * dx + dy * dy + dz * dz;
    float t = lengthSq > 0.0f ? ((px - a.x) * dx + (py - a.y) * dy + (pz - a.z) * dz) / lengthSq : 0.0f;
    t = std::max(0.0f, std::min(1.0f, t));
    return GetPointDistance(px, py, pz, a.x + t * dx, a.y + t * dy, a.z + t * dz);
}

bool PartyBotAI::IsDisarmableDevice(GameObject const* pGo)
{
    GameObjectInfo const* pInfo = pGo->GetGOInfo();
    if (!pInfo || pInfo->type != GAMEOBJECT_TYPE_TRAP || !pInfo->trap.spellId || !pGo->GetOwnerGuid().IsEmpty())
        return false;
    LockEntry const* pLock = sLockStore.LookupEntry(pInfo->GetLockId());
    if (!pLock)
        return false;
    for (uint32 i = 0; i < MAX_LOCK_CASE; ++i)
        if (pLock->Type[i] == LOCK_KEY_SKILL && pLock->Index[i] == LOCKTYPE_DISARM_TRAP)
            return true;
    return false;
}

bool PartyBotAI::IsDeviceUp(GameObject const* pGo)
{
    return pGo->IsInWorld() && pGo->isSpawned() && pGo->GetGoState() == GO_STATE_READY;
}

float PartyBotAI::GetDeviceRadius(GameObject const* pGo)
{
    SpellEntry const* pSpell = sSpellMgr.GetSpellEntry(pGo->GetGOInfo()->trap.spellId);
    return pSpell ? GetAreaRadius(pSpell) : 0.0f;
}

struct PartyBotDeviceCheck
{
    bool operator()(GameObject* pGo) const { return PartyBotAI::IsDisarmableDevice(pGo); }
};

// The hunter pull spot is left out: the hunter stands there only for its shot, and the devices
// reaching it may lie inside the boss's aggro range (no rogue is sent there).
std::vector<PartyBotDevice> PartyBotAI::CollectDevices(Player* pLeader)
{
    std::vector<PartyBotDevice> devices;
    std::vector<PartyBotSpot> spots = GetSpots(pLeader->GetObjectGuid(), pLeader->GetMapId());
    spots.erase(std::remove_if(spots.begin(), spots.end(), [](PartyBotSpot const& s) { return s.name == PB_PULL_SPOT; }), spots.end());
    if (spots.empty())
        return devices;

    PartyBotSpot const* pStaging = FindSpot(spots, PB_STAGING_SPOT);
    PartyBotSpot const center = pStaging ? *pStaging :
        PartyBotSpot{ "", pLeader->GetPositionX(), pLeader->GetPositionY(), pLeader->GetPositionZ() };
    float searchRadius = 0.0f;
    for (auto const& spot : spots)
        searchRadius = std::max(searchRadius, GetPointDistance(center.x, center.y, center.z, spot.x, spot.y, spot.z));
    searchRadius += PB_DEVICE_SEARCH_MARGIN;

    std::list<GameObject*> objects;
    PartyBotDeviceCheck check;
    MaNGOS::GameObjectListSearcher<PartyBotDeviceCheck> searcher(objects, check);
    Cell::VisitGridObjects(center.x, center.y, pLeader->GetMap(), searcher, searchRadius, false);

    for (GameObject* pGo : objects)
    {
        float const x = pGo->GetPositionX(), y = pGo->GetPositionY(), z = pGo->GetPositionZ();
        float const radius = GetDeviceRadius(pGo);
        PartyBotDevice device = { pGo->GetObjectGuid(), pGo->GetGUIDLow(), x, y, z, radius, IsDeviceUp(pGo), {},
            GetPointDistance(x, y, z, center.x, center.y, center.z) };
        for (auto const& spot : spots)
            if (GetPointDistance(x, y, z, spot.x, spot.y, spot.z) <= radius)
                device.reaches.push_back(spot.name);
        if (pStaging)
            for (auto const& spot : spots)
                if (&spot != pStaging && GetSegmentDistance(x, y, z, *pStaging, spot) <= radius)
                    device.reaches.push_back(std::string(PB_STAGING_SPOT) + ">" + spot.name);
        if (!device.reaches.empty())
            devices.push_back(device);
    }

    std::sort(devices.begin(), devices.end(), [](PartyBotDevice const& a, PartyBotDevice const& b)
    {
        return a.stagingDistance < b.stagingDistance;
    });
    return devices;
}

// One sweep per leader: which rogues still work, for the "sweep done" line.
struct PartyBotSweep
{
    uint32 start = 0;
    uint32 devices = 0;
    uint32 disarmed = 0;
    std::string died;                                                  // rogues that died during the sweep
    std::set<ObjectGuid> pending;
};
static std::mutex s_sweepMutex;
static std::map<ObjectGuid, PartyBotSweep> s_sweeps;                   // leader -> sweep
static std::map<ObjectGuid, PartyBotSweep> s_sweepsDone;               // 22: leader -> last finished sweep

static void FinishSweepPart(ObjectGuid leaderGuid, Player const* pRogue, char const* how, uint32 disarmed, bool died)
{
    std::lock_guard<std::mutex> lock(s_sweepMutex);
    auto const itr = s_sweeps.find(leaderGuid);
    if (itr == s_sweeps.end() || !itr->second.pending.erase(pRogue->GetObjectGuid()))
        return;
    PartyBotSweep& sweep = itr->second;
    sweep.disarmed += disarmed;
    if (died)
        sweep.died += (sweep.died.empty() ? "" : ", ") + std::string(pRogue->GetName());
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: sweep part %s (%u disarmed, +%.1f s)", pRogue->GetName(), how,
        disarmed, WorldTimer::getMSTimeDiffToNow(sweep.start) / 1000.0f);
    if (sweep.pending.empty())
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] sweep done in %.1f s: %u of %u disarmed, %u not; rogues died: %s",
            WorldTimer::getMSTimeDiffToNow(sweep.start) / 1000.0f, std::min(sweep.disarmed, sweep.devices), sweep.devices,
            sweep.devices > sweep.disarmed ? sweep.devices - sweep.disarmed : 0, sweep.died.empty() ? "none" : sweep.died.c_str());
        s_sweepsDone[leaderGuid] = sweep;
        s_sweeps.erase(itr);
    }
}

static std::vector<std::pair<Player*, PartyBotAI*>> GetSweepRogues(Player* pLeader)
{
    std::vector<std::pair<Player*, PartyBotAI*>> rogues;
    if (Group* pGroup = pLeader->GetGroup())
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI()))
                    if (pMember->GetClass() == CLASS_ROGUE && pMember->IsAlive() && pMember->IsInWorld() &&
                        pMember->GetMap() == pLeader->GetMap() && pMember->HasSpell(PB_SPELL_DISARM_TRAP))
                        rogues.push_back({ pMember, pAI });
    return rogues;
}

std::string PartyBotAI::StartSweep(Player* pLeader)
{
    if (pLeader->IsGameMaster())
        return "!Turn GM mode off first (.gm off): enemies ignore a GM, so the prep would not match a real run.";
    if (GetSpots(pLeader->GetObjectGuid(), pLeader->GetMapId()).empty())
        return "!No saved spots on this map. Save them with .partybot spot save <name>";

    std::vector<std::pair<Player*, PartyBotAI*>> const rogues = GetSweepRogues(pLeader);
    if (rogues.empty())
        return "!No rogue bot that knows Disarm Trap in your group.";

    std::vector<PartyBotDevice> armed;
    for (auto const& device : CollectDevices(pLeader))
        if (device.up)
            armed.push_back(device);
    if (armed.empty())
        return "!No armed device reaches a saved spot or a walk from staging.";

    StopSweep(pLeader, false);
    bool const campOn = GetBossCamp(pLeader->GetObjectGuid()); // 22: boss profile "camp off" = no camping

    // Fixed order (user 2026-11-13): devices are numbered nearest to staging first (trap 1, 2, 3...)
    // and rogues in group order (rogue1, rogue2...): trap N goes to rogue N; with fewer rogues the
    // rest wrap around (rogue1 also takes trap N+1). The finish estimate is for the log only.
    std::vector<float> finish(rogues.size(), 0.0f);
    std::vector<std::array<float, 3>> ends;
    std::vector<std::string> parts(rogues.size());
    for (auto const& rogue : rogues)
        ends.push_back({ rogue.first->GetPositionX(), rogue.first->GetPositionY(), rogue.first->GetPositionZ() });
    for (size_t n = 0; n < armed.size(); ++n)
    {
        PartyBotDevice const& device = armed[n];
        size_t const i = n % rogues.size();
        finish[i] += GetPointDistance(ends[i][0], ends[i][1], ends[i][2], device.x, device.y, device.z) / PB_DEVICE_RUN_SPEED +
            PB_DEVICE_CAST_SECONDS;
        ends[i] = { device.x, device.y, device.z };
        rogues[i].second->AddDeviceToSweep(device.guid, device.dbGuid);
        parts[i] += (parts[i].empty() ? "" : " ") + std::to_string(device.dbGuid);
        // 20b: a device that reaches a role spot itself (not only a walk from staging) is camped by
        // the rogue that disarms it (user: rogue3 camps trap 3 near the tanks and melee).
        bool const reachesRoleSpot = std::any_of(device.reaches.begin(), device.reaches.end(),
            [](std::string const& name) { return name != PB_STAGING_SPOT && name.find('>') == std::string::npos; });
        bool const alreadyCamped = std::any_of(rogues.begin(), rogues.end(),
            [&device](std::pair<Player*, PartyBotAI*> const& r) { return r.second->m_campGuid == device.guid; });
        if (campOn && reachesRoleSpot && !alreadyCamped && !rogues[i].second->IsCamping())
        {
            rogues[i].second->SetCampDevice(device.guid, device.dbGuid);
            parts[i] += " (camps it)";
        }
    }

    std::string text;
    {
        std::lock_guard<std::mutex> lock(s_sweepMutex);
        s_sweepsDone.erase(pLeader->GetObjectGuid());
        PartyBotSweep& sweep = s_sweeps[pLeader->GetObjectGuid()];
        sweep.start = WorldTimer::getMSTime();
        sweep.devices = uint32(armed.size());
        sweep.pending.clear();
        for (size_t i = 0; i < rogues.size(); ++i)
        {
            if (parts[i].empty())
                continue;
            sweep.pending.insert(rogues[i].first->GetObjectGuid());
            char line[256];
            snprintf(line, sizeof(line), "%srogue%u %s: %s (est. %.0f s)", text.empty() ? "" : "; ", uint32(i + 1),
                rogues[i].first->GetName(), parts[i].c_str(), finish[i]);
            text += line;
        }
    }
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: sweep starts, %u armed devices: %s", pLeader->GetName(),
        uint32(armed.size()), text.c_str());
    return text;
}

void PartyBotAI::StopSweep(Player* pLeader, bool endCamps)
{
    for (auto const& rogue : GetSweepRogues(pLeader))
    {
        rogue.second->ClearDeviceJob("sweep stopped");
        if (endCamps)
            rogue.second->EndCamp("sweep stopped");
    }
    std::lock_guard<std::mutex> lock(s_sweepMutex);
    s_sweeps.erase(pLeader->GetObjectGuid());
    s_sweepsDone.erase(pLeader->GetObjectGuid());
}

PartyBotSweepState PartyBotAI::GetSweepState(ObjectGuid leaderGuid, std::string& result)
{
    std::lock_guard<std::mutex> lock(s_sweepMutex);
    if (s_sweeps.count(leaderGuid))
        return PB_SWEEP_RUNNING;
    auto const itr = s_sweepsDone.find(leaderGuid);
    if (itr == s_sweepsDone.end())
        return PB_SWEEP_NONE;
    PartyBotSweep const& sweep = itr->second;
    char text[256];
    snprintf(text, sizeof(text), "%u of %u devices disarmed, rogues died: %s", std::min(sweep.disarmed, sweep.devices), sweep.devices,
        sweep.died.empty() ? "none" : sweep.died.c_str());
    result = text;
    return sweep.disarmed >= sweep.devices && sweep.died.empty() ? PB_SWEEP_DONE : PB_SWEEP_INCOMPLETE;
}

void PartyBotAI::AddDeviceToSweep(ObjectGuid guid, uint32 dbGuid)
{
    if (!HasDeviceJob())
    {
        m_deviceJobStart = WorldTimer::getMSTime();
        m_deviceDisarmed = 0;
        m_deviceWasStealthed = false;
        m_deviceAttackersLogged.clear();
    }
    m_deviceQueue.push_back({ guid, dbGuid });
    m_deviceReturning = false;
    m_deviceTries = 0;
    WakeUp();
}

void PartyBotAI::ClearDeviceJob(char const* why)
{
    if (!HasDeviceJob())
        return;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: device job ends (%s), %u device(s) left", me->GetName(), why,
        uint32(m_deviceQueue.size()));
    m_deviceQueue.clear();
    m_deviceReturning = false;
    m_deviceCastGuid.Clear();
    m_deviceTries = 0;
}

// Encounter layer: true while the rogue works on its devices (beats orders, stay and role duty).
bool PartyBotAI::UpdateDeviceJob()
{
    if (!HasDeviceJob())
        return false;
    SpellEntry const* pStealth = m_spells.rogue.pStealth;
    bool const stealthed = pStealth && me->HasAura(pStealth->Id);
    float const elapsed = WorldTimer::getMSTimeDiffToNow(m_deviceJobStart) / 1000.0f;

    // The last Disarm Trap cast is over (UpdateAI returns while casting): did the device go down?
    if (!m_deviceCastGuid.IsEmpty())
    {
        ObjectGuid const castGuid = m_deviceCastGuid;
        m_deviceCastGuid.Clear();
        GameObject* pGo = me->GetMap()->GetGameObject(castGuid);
        if (!m_deviceQueue.empty() && m_deviceQueue.front().guid == castGuid)
        {
            uint32 const dbGuid = m_deviceQueue.front().dbGuid;
            if (pGo && !IsDeviceUp(pGo))
            {
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: disarmed %u (+%.1f s, stealth %s)", me->GetName(),
                    dbGuid, elapsed, stealthed ? "yes" : "no");
                m_deviceWatch[castGuid] = { dbGuid, WorldTimer::getMSTime(), GetDeviceRadius(pGo) };
                ++m_deviceDisarmed;
                m_deviceQueue.erase(m_deviceQueue.begin());
                m_deviceTries = 0;
            }
            else
            {
                ++m_deviceTries;
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: Disarm Trap on %u did not disarm it (try %u, cast interrupted?)",
                    me->GetName(), dbGuid, uint32(m_deviceTries));
            }
        }
    }

    if (!m_deviceQueue.empty())
    {
        // Stealth hold: stealthed before walking among the devices (out of combat only).
        if (pStealth && !stealthed && !me->IsInCombat() && CanTryToCastSpell(me, pStealth) &&
            DoCastSpell(me, pStealth) == SPELL_CAST_OK)
            return true;

        DeviceJobEntry const entry = m_deviceQueue.front();
        if (m_deviceTries >= PB_DEVICE_MAX_TRIES)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: gives up on %u after %u tries", me->GetName(), entry.dbGuid,
                uint32(m_deviceTries));
            m_deviceQueue.erase(m_deviceQueue.begin());
            m_deviceTries = 0;
            return true;
        }

        GameObject* pGo = me->GetMap()->GetGameObject(entry.guid);
        if (!pGo || !IsDeviceUp(pGo))
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: skips %u (%s)", me->GetName(), entry.dbGuid,
                pGo ? "already disarmed" : "gone");
            m_deviceQueue.erase(m_deviceQueue.begin());
            m_deviceTries = 0;
            return true;
        }

        if (me->GetDistance(pGo->GetPositionX(), pGo->GetPositionY(), pGo->GetPositionZ(), SizeFactor::None) > PB_DEVICE_CAST_RANGE)
        {
            if (!me->IsMoving() || me->GetMotionMaster()->GetCurrentMovementGeneratorType() != POINT_MOTION_TYPE)
            {
                float const angle = pGo->GetAngle(me);
                me->GetMotionMaster()->MovePoint(0, pGo->GetPositionX() + PB_DEVICE_STAND_DIST * std::cos(angle),
                    pGo->GetPositionY() + PB_DEVICE_STAND_DIST * std::sin(angle), pGo->GetPositionZ(),
                    MOVE_PATHFINDING | MOVE_RUN_MODE);
            }
            return true;
        }

        if (me->IsMoving())
        {
            me->StopMoving();
            me->GetMotionMaster()->Clear(false, true);
            me->GetMotionMaster()->MoveIdle();
        }
        SpellEntry const* pDisarm = sSpellMgr.GetSpellEntry(PB_SPELL_DISARM_TRAP);
        if (!pDisarm)
        {
            ClearDeviceJob("no Disarm Trap spell data");
            return false;
        }
        EnsureSpellReagents(pDisarm); // Thieves' Tools
        SpellCastResult const result = me->CastSpell(pGo, pDisarm, false);
        if (result == SPELL_CAST_OK)
            m_deviceCastGuid = entry.guid;
        else
        {
            ++m_deviceTries;
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: cannot cast Disarm Trap on %u (result %u, try %u)",
                me->GetName(), entry.dbGuid, uint32(result), uint32(m_deviceTries));
        }
        return true;
    }

    // 20b: a camping rogue stays at its device instead (the sweep part counts as done once).
    if (IsCamping())
    {
        m_deviceReturning = false;
        if (!m_campReported)
        {
            m_campReported = true;
            std::string const why = "camps device " + std::to_string(m_campDbGuid);
            FinishSweepPart(m_leaderGuid, me, why.c_str(), m_deviceDisarmed, false);
        }
        return UpdateCampJob();
    }

    // Own devices done: back to the staging spot, then the sweep part is over.
    if (!m_deviceReturning)
    {
        m_deviceReturning = true;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: own devices done (%u disarmed, +%.1f s), back to staging",
            me->GetName(), m_deviceDisarmed, elapsed);
    }
    std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
    PartyBotSpot const* pStaging = FindSpot(spots, PB_STAGING_SPOT);
    if (!pStaging || me->GetDistance(pStaging->x, pStaging->y, pStaging->z, SizeFactor::None) <= PB_STAGING_REACHED)
    {
        m_deviceReturning = false;
        FinishSweepPart(m_leaderGuid, me, pStaging ? "back at staging" : "done (no staging spot)", m_deviceDisarmed, false);
        return false;
    }
    if (!me->IsMoving() || me->GetMotionMaster()->GetCurrentMovementGeneratorType() != POINT_MOTION_TYPE)
        me->GetMotionMaster()->MovePoint(0, pStaging->x, pStaging->y, pStaging->z, MOVE_PATHFINDING | MOVE_RUN_MODE);
    return true;
}

void PartyBotAI::SetCampDevice(ObjectGuid guid, uint32 dbGuid)
{
    m_campGuid = guid;
    m_campDbGuid = dbGuid;
    m_campReported = false;
    m_campBossTanked = false;
}

void PartyBotAI::EndCamp(char const* why)
{
    if (!IsCamping())
        return;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: stops camping %u (%s)", me->GetName(), m_campDbGuid, why);
    m_campGuid.Clear();
    m_campDbGuid = 0;
    m_campReported = false;
}

// 25: Razorgore's egg phase (.partybot orb). The bot walks to the Orb of Domination and clicks it once the fight
// runs (the script casts Mind Exhaustion 60 s on the clicker and Possess 90 s on Razorgore). While it controls him
// the bot's own AI is off and its body stands still (a turn, stun or disorient ends the control channel): it walks
// Razorgore to the nearest egg and casts Destroy Egg (3 s cast, 7 s cooldown, breaks the nearest egg in 10 yd);
// the egg nearest the orb comes last. When the control ends it clicks again at once (the lockout is shorter than
// the control). After the last egg the job ends: Razorgore turns on the bot (the script gives it endless threat)
// and its normal tank duty takes over. Every step goes to the log as [Orb].
void PartyBotAI::StartOrbJob(ObjectGuid orbGuid)
{
    m_orbState = PB_ORB_WALK;
    m_orbGuid = orbGuid;
    m_orbEggGuid.Clear();
    m_orbLastEggGuid.Clear();
    m_orbSkippedEggs.clear();
    m_orbStateTime = WorldTimer::getMSTime();
    m_orbStartTime = m_orbStateTime;
    m_orbControlTime = 0;
    m_orbEggTime = 0;
    m_orbCastTime = 0;
    m_orbEggsBroken = 0;
    m_orbClicks = 0;
    m_orbLastCastResult = -1;
    m_orbWaitWhy = nullptr;
    m_orbMt = true;
    if (GameObject* pOrb = me->GetMap()->GetGameObject(orbGuid))
        if (GameObject* pLastEgg = pOrb->FindNearestGameObject(PB_GO_BLACK_DRAGON_EGG, 60.0f))
            m_orbLastEggGuid = pLastEgg->GetObjectGuid();
    me->InterruptNonMeleeSpells(false);
    me->AttackStop();
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Orb] %s: orb job started (walk to the Orb of Domination; %s)", me->GetName(),
        m_orbLastEggGuid.IsEmpty() ? "no egg near the orb" : "the egg nearest the orb comes last");
}

void PartyBotAI::EndOrbJob(char const* why)
{
    if (m_orbState == PB_ORB_NONE)
        return;
    m_orbState = PB_ORB_NONE;
    SpellAuraHolder const* pExhaustion = me->GetSpellAuraHolder(PB_SPELL_MIND_EXHAUSTION);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Orb] %s: orb job ended after %.1f s: %s (eggs broken %u, clicks %u, Mind "
        "Exhaustion %.1f s left)", me->GetName(), WorldTimer::getMSTimeDiff(m_orbStartTime, WorldTimer::getMSTime()) / 1000.0f,
        why, m_orbEggsBroken, m_orbClicks, pExhaustion ? pExhaustion->GetAuraDuration() / 1000.0f : 0.0f);
    m_orbGuid.Clear();
    m_orbEggGuid.Clear();
    m_orbLastEggGuid.Clear();
    m_orbSkippedEggs.clear();
    WakeUp(); // back to normal duty on the next tick
}

// 25: Razorgore must not be hurt while an egg stands (his death then blows up the whole raid).
bool PartyBotAI::IsUntouchableRazorgore(Unit const* pTarget) const
{
    if (pTarget->GetTypeId() != TYPEID_UNIT || pTarget->GetEntry() != PB_NPC_RAZORGORE)
        return false;
    uint32 const now = WorldTimer::getMSTime();
    if (m_eggCheckGuid != pTarget->GetObjectGuid() || WorldTimer::getMSTimeDiff(m_eggCheckTime, now) >= 1000)
    {
        m_eggCheckGuid = pTarget->GetObjectGuid();
        m_eggCheckTime = now;
        m_eggsStand = pTarget->FindNearestGameObject(PB_GO_BLACK_DRAGON_EGG, 150.0f) != nullptr;
    }
    return m_eggsStand;
}

bool PartyBotAI::UpdateOrbJob()
{
    if (m_orbState == PB_ORB_NONE)
        return false;

    if (!me->IsAlive())
    {
        EndOrbJob("the bot died");
        return false;
    }

    uint32 const now = WorldTimer::getMSTime();
    Unit* pCharm = me->GetCharm();
    Creature* pBoss = (pCharm && pCharm->GetEntry() == PB_NPC_RAZORGORE) ? pCharm->ToCreature() : nullptr;

    if (m_orbState == PB_ORB_WALK)
    {
        GameObject* pOrb = me->GetMap()->GetGameObject(m_orbGuid);
        if (!pOrb || !pOrb->isSpawned())
        {
            EndOrbJob("the orb is gone");
            return false;
        }
        if (!me->IsWithinDist(pOrb, INTERACTION_DISTANCE - 1.0f))
        {
            if (WorldTimer::getMSTimeDiff(m_orbStateTime, now) > PB_ORB_WALK_TIMEOUT)
            {
                EndOrbJob("orb not reached in 30 s");
                return false;
            }
            if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() != POINT_MOTION_TYPE)
                me->GetMotionMaster()->MovePoint(0, pOrb->GetPositionX(), pOrb->GetPositionY(), pOrb->GetPositionZ(),
                    MOVE_PATHFINDING | MOVE_RUN_MODE);
            return true;
        }

        // Stand still for good: a re-path or a turn would end the control channel at once.
        me->GetMotionMaster()->Clear(false, true);
        me->GetMotionMaster()->MoveIdle();
        me->StopMoving();
        me->AttackStop();

        Creature* pRaz = me->FindNearestCreature(PB_NPC_RAZORGORE, 200.0f, true);
        if (!pRaz)
        {
            EndOrbJob("Razorgore not found (dead or gone)");
            return false;
        }
        bool const fighting = pRaz->IsInCombat() && !pRaz->IsInEvadeMode();
        // No fight: before the first click wait up to 30 s for the pull; after a control the script puts him
        // back into the fight within a tick or two, so 5 s without it means the fight is over (wipe, reset).
        if (!fighting && WorldTimer::getMSTimeDiff(m_orbStateTime, now) > (m_orbClicks ? 5000u : uint32(PB_ORB_WALK_TIMEOUT)))
        {
            EndOrbJob(m_orbClicks ? "the fight is over (Razorgore not fighting)" : "the fight did not start in 30 s");
            return false;
        }
        // The orb works only while he fights; a disoriented, stunned or feared clicker loses the control channel
        // at once (Conflagration, War Stomp), and Mind Exhaustion blocks the click: wait at the orb.
        char const* waitWhy = !fighting ? "fight not running" :
            me->HasAura(PB_SPELL_MIND_EXHAUSTION) ? "Mind Exhaustion" :
            me->HasUnitState(UNIT_STATE_CONFUSED) ? "bot disoriented" : me->HasUnitState(UNIT_STATE_STUNNED) ? "bot stunned" :
            me->HasUnitState(UNIT_STATE_FLEEING) ? "bot feared" : nullptr;
        if (waitWhy)
        {
            if (m_orbWaitWhy != waitWhy)
            {
                m_orbWaitWhy = waitWhy;
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Orb] %s: at the orb, waits: %s", me->GetName(), waitWhy);
            }
            return true;
        }
        ++m_orbClicks;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Orb] %s: click %u, %.1f s after %s (Razorgore hp %u/%u, %.1f yd away)",
            me->GetName(), m_orbClicks, WorldTimer::getMSTimeDiff(m_orbStateTime, now) / 1000.0f,
            m_orbClicks == 1 ? "the job started" : "the control ended", pRaz->GetHealth(), pRaz->GetMaxHealth(),
            me->GetDistance(pRaz));
        pOrb->Use(me);
        Spell const* pChannel = me->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Orb] %s: after the click: channel %u, Razorgore has Possess %u, control %u",
            me->GetName(), pChannel ? pChannel->m_spellInfo->Id : 0, uint32(pRaz->HasAura(PB_SPELL_POSSESS_RAZORGORE)),
            uint32(me->GetCharmGuid() == pRaz->GetObjectGuid()));
        m_orbState = PB_ORB_CONTROL;
        m_orbStateTime = now;
        m_orbControlTime = 0;
        m_orbWaitWhy = nullptr;
        return true;
    }

    // PB_ORB_CONTROL
    if (!pBoss)
    {
        if (!m_orbControlTime && WorldTimer::getMSTimeDiff(m_orbStateTime, now) < 1000)
            return true; // the possess may land a tick later

        std::list<GameObject*> eggs;
        me->GetGameObjectListWithEntryInGrid(eggs, PB_GO_BLACK_DRAGON_EGG, 200.0f);
        char why[200];
        snprintf(why, sizeof(why), "%s after %.1f s (bot disoriented %u, stunned %u, feared %u), %u eggs left",
            m_orbControlTime ? "control ended" : "the click gave no control",
            WorldTimer::getMSTimeDiff(m_orbControlTime ? m_orbControlTime : m_orbStateTime, now) / 1000.0f,
            uint32(me->HasUnitState(UNIT_STATE_CONFUSED)), uint32(me->HasUnitState(UNIT_STATE_STUNNED)),
            uint32(me->HasUnitState(UNIT_STATE_FLEEING)), uint32(eggs.size()));
        if (eggs.empty())
        {
            EndOrbJob("all eggs broken: Razorgore turns on the main tank");
            // 25 (user): the main tank takes him to its spot mt (the wall below the orb); the damage dealers wait
            // the profile's eggwait on their spots so the off-tanks get second place on his threat (Conflagration).
            GoToRoleSpot();
            uint32 const wait = GetBossEggWait(m_leaderGuid);
            uint32 count = 0;
            if (Group* pGroup = wait ? me->GetGroup() : nullptr)
                for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
                    if (Player* pMember = itr->getSource())
                        if (PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI()))
                            if (pMember != me && (pAI->m_role == ROLE_MELEE_DPS || pAI->m_role == ROLE_RANGE_DPS) && !pAI->IsCamping())
                            {
                                pMember->AttackStop(true);
                                pAI->StartPullWait(wait * IN_MILLISECONDS);
                                ++count;
                            }
            // Phase 2: ranged and corner tanks leave their spots in the fight (spells reach 30 yd, the ranged spots are
            // 25-39 yd from mt); everyone comes back to the spot once nothing is fought. 26 (user 2026-11-15: healers
            // followed the leader in phase 2): healers keep the middle spread (all points within 39 yd of mt = heal range).
            if (Group* pGroup = me->GetGroup())
                for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
                    if (Player* pMember = itr->getSource())
                        if (PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI()))
                            if (pAI->m_role != ROLE_HEALER)
                                pAI->ReleaseHomeSpotsHold();
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Orb] %s: last egg: %u damage dealer(s) wait %u s", me->GetName(), count, wait);
            return false;
        }
        // Click again at once (back at the orb: the body never left it).
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Orb] %s: %s, clicks again", me->GetName(), why);
        m_orbState = PB_ORB_WALK;
        m_orbStateTime = now;
        m_orbControlTime = 0;
        m_orbEggGuid.Clear();
        m_orbCastTime = 0;
        return true;
    }

    if (!m_orbControlTime)
    {
        m_orbControlTime = now;
        SpellAuraHolder const* pPossess = pBoss->GetSpellAuraHolder(PB_SPELL_POSSESS_RAZORGORE);
        SpellAuraHolder const* pExhaustion = me->GetSpellAuraHolder(PB_SPELL_MIND_EXHAUSTION);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Orb] %s: controls Razorgore (Possess %.1f s, Mind Exhaustion %.1f s, "
            "Razorgore hp %u/%u)", me->GetName(), pPossess ? pPossess->GetAuraDuration() / 1000.0f : 0.0f,
            pExhaustion ? pExhaustion->GetAuraDuration() / 1000.0f : 0.0f, pBoss->GetHealth(), pBoss->GetMaxHealth());
    }

    GameObject* pEgg = m_orbEggGuid.IsEmpty() ? nullptr : me->GetMap()->GetGameObject(m_orbEggGuid);
    if (!m_orbEggGuid.IsEmpty() && (!pEgg || !pEgg->isSpawned()))
    {
        std::list<GameObject*> eggs;
        pBoss->GetGameObjectListWithEntryInGrid(eggs, PB_GO_BLACK_DRAGON_EGG, 200.0f);
        if (m_orbCastTime)
        {
            ++m_orbEggsBroken;
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Orb] %s: egg %u broken %.1f s after it was chosen (%.1f s after the cast "
                "started), %u eggs left", me->GetName(), m_orbEggsBroken, WorldTimer::getMSTimeDiff(m_orbEggTime, now) / 1000.0f,
                WorldTimer::getMSTimeDiff(m_orbCastTime, now) / 1000.0f, uint32(eggs.size()));
        }
        else
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Orb] %s: chosen egg vanished before the cast, %u eggs left",
                me->GetName(), uint32(eggs.size()));
        m_orbEggGuid.Clear();
        m_orbCastTime = 0;
        pEgg = nullptr;
    }

    if (!pEgg)
    {
        // Nearest egg to Razorgore; eggs he could not reach after the others; the egg nearest the orb last.
        std::list<GameObject*> eggs;
        pBoss->GetGameObjectListWithEntryInGrid(eggs, PB_GO_BLACK_DRAGON_EGG, 200.0f);
        GameObject* pBest = nullptr;
        int bestRank = 3;
        float bestDist = 0.0f;
        for (GameObject* pCandidate : eggs)
        {
            if (!pCandidate->isSpawned())
                continue;
            int const rank = pCandidate->GetObjectGuid() == m_orbLastEggGuid ? 2 :
                m_orbSkippedEggs.count(pCandidate->GetObjectGuid()) ? 1 : 0;
            float const dist = pBoss->GetDistance2d(pCandidate->GetPositionX(), pCandidate->GetPositionY(), SizeFactor::None);
            if (!pBest || rank < bestRank || (rank == bestRank && dist < bestDist))
            {
                pBest = pCandidate;
                bestRank = rank;
                bestDist = dist;
            }
        }
        if (!pBest)
            return true; // the last egg broke: the script ends the control this tick, the branch above ends the job
        if (bestRank == 1)
            m_orbSkippedEggs.clear(); // only skipped eggs (and the orb egg) left: try them all again
        pEgg = pBest;
        m_orbEggGuid = pEgg->GetObjectGuid();
        m_orbEggTime = now;
        m_orbCastTime = 0;
        m_orbLastCastResult = -1;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Orb] %s: egg chosen at %.2f %.2f %.2f, %.1f yd from Razorgore (%u eggs left%s)",
            me->GetName(), pEgg->GetPositionX(), pEgg->GetPositionY(), pEgg->GetPositionZ(), bestDist, uint32(eggs.size()),
            bestRank == 2 ? ", the orb egg" : bestRank == 1 ? ", retry" : "");
    }

    if (WorldTimer::getMSTimeDiff(m_orbEggTime, now) > PB_ORB_EGG_TIMEOUT)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Orb] %s: egg at %.2f %.2f %.2f not broken in 30 s (Razorgore %.1f yd from it, "
            "height %.1f), skipped for now", me->GetName(), pEgg->GetPositionX(), pEgg->GetPositionY(), pEgg->GetPositionZ(),
            pBoss->GetDistance2d(pEgg->GetPositionX(), pEgg->GetPositionY(), SizeFactor::None), pBoss->GetPositionZ());
        m_orbSkippedEggs.insert(m_orbEggGuid);
        m_orbEggGuid.Clear();
        m_orbCastTime = 0;
        if (pBoss->GetMotionMaster()->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE)
            pBoss->GetMotionMaster()->MovementExpired(false);
        return true;
    }

    if (pBoss->IsNonMeleeSpellCasted(false))
        return true; // Destroy Egg is being cast

    if (pBoss->GetDistance2d(pEgg->GetPositionX(), pEgg->GetPositionY(), SizeFactor::None) > PB_ORB_EGG_REACH)
    {
        if (pBoss->GetMotionMaster()->GetCurrentMovementGeneratorType() != POINT_MOTION_TYPE)
            pBoss->GetMotionMaster()->MovePoint(0, pEgg->GetPositionX(), pEgg->GetPositionY(), pEgg->GetPositionZ(),
                MOVE_PATHFINDING | MOVE_RUN_MODE);
        return true;
    }

    // In reach: stop him (drop the walk, keep the idle base) and cast once the 7 s cooldown is over.
    if (pBoss->GetMotionMaster()->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE)
        pBoss->GetMotionMaster()->MovementExpired(false);
    if (pBoss->IsMoving())
        pBoss->StopMoving();

    SpellEntry const* pDestroyEgg = sSpellMgr.GetSpellEntry(PB_SPELL_DESTROY_EGG);
    if (!pDestroyEgg || !pBoss->IsSpellReady(pDestroyEgg))
        return true;

    SpellCastResult const result = pBoss->CastSpell(pBoss, PB_SPELL_DESTROY_EGG, false);
    if (result == SPELL_CAST_OK)
    {
        m_orbCastTime = now;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Orb] %s: Destroy Egg cast started %.1f s after the egg was chosen",
            me->GetName(), WorldTimer::getMSTimeDiff(m_orbEggTime, now) / 1000.0f);
    }
    else if (int32(result) != m_orbLastCastResult)
    {
        m_orbLastCastResult = int32(result);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Orb] %s: Destroy Egg not cast, result %u (retries)", me->GetName(),
            uint32(result));
    }
    return true;
}

// Encounter layer after the sweep: the camper stands stealthed beside its device (no fighting, no
// pull wait, no role spot) and disarms it again as soon as it re-arms (normal device queue).
bool PartyBotAI::UpdateCampJob()
{
    if (!IsCamping() || HasDeviceJob() || !me->IsAlive())
        return false;
    GameObject* pGo = me->GetMap()->GetGameObject(m_campGuid);
    if (!pGo)
    {
        EndCamp("device gone");
        return false;
    }
    if (me->GetVictim())
        me->AttackStop(true);

    // Until the boss is on a tank the camper waits at staging: a boss being pulled attacks the nearest
    // player, stealthed or not (01:03 test: the camper at trap 3 became his first target).
    Creature* pBoss = FindWorldBossNear(pGo, 60.0f);
    bool const bossOnTank = pBoss && pBoss->IsInCombat() && pBoss->GetVictim() &&
        GetSlotOf(GetTankSlots(), pBoss->GetVictim()) != PB_TANK_SLOT_NONE;
    // 20b: only until the boss was on a tank once this fight. 01:33 test: the boss went to a warlock,
    // the camper walked back to staging and trap 3 re-armed on all five tanks, never disarmed again.
    if (!pBoss || !pBoss->IsInCombat())
        m_campBossTanked = false;
    else if (bossOnTank && !m_campBossTanked)
    {
        m_campBossTanked = true;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: boss on %s, camps device %u until the fight ends",
            me->GetName(), pBoss->GetVictim()->GetName(), m_campDbGuid);
    }
    if (pBoss && !m_campBossTanked)
    {
        std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
        if (PartyBotSpot const* pStaging = FindSpot(spots, PB_STAGING_SPOT))
            if (me->GetDistance(pStaging->x, pStaging->y, pStaging->z, SizeFactor::None) > PB_STAGING_REACHED)
            {
                if (!me->IsMoving() || me->GetMotionMaster()->GetCurrentMovementGeneratorType() != POINT_MOTION_TYPE)
                    me->GetMotionMaster()->MovePoint(0, pStaging->x, pStaging->y, pStaging->z, MOVE_PATHFINDING | MOVE_RUN_MODE);
                return true;
            }
        if (me->IsMoving())
        {
            me->StopMoving();
            me->GetMotionMaster()->Clear(false, true);
            me->GetMotionMaster()->MoveIdle();
        }
        return true;
    }

    if (IsDeviceUp(pGo))
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: camped device %u re-armed, disarms it", me->GetName(), m_campDbGuid);
        AddDeviceToSweep(m_campGuid, m_campDbGuid);
        return true;
    }
    SpellEntry const* pStealth = m_spells.rogue.pStealth;
    if (pStealth && !me->HasAura(pStealth->Id) && !me->IsInCombat() && CanTryToCastSpell(me, pStealth) &&
        DoCastSpell(me, pStealth) == SPELL_CAST_OK)
        return true;
    if (me->GetDistance(pGo->GetPositionX(), pGo->GetPositionY(), pGo->GetPositionZ(), SizeFactor::None) > PB_DEVICE_CAST_RANGE)
    {
        if (!me->IsMoving() || me->GetMotionMaster()->GetCurrentMovementGeneratorType() != POINT_MOTION_TYPE)
        {
            float const angle = pGo->GetAngle(me);
            me->GetMotionMaster()->MovePoint(0, pGo->GetPositionX() + PB_DEVICE_STAND_DIST * std::cos(angle),
                pGo->GetPositionY() + PB_DEVICE_STAND_DIST * std::sin(angle), pGo->GetPositionZ(), MOVE_PATHFINDING | MOVE_RUN_MODE);
        }
        return true;
    }
    if (me->IsMoving())
    {
        me->StopMoving();
        me->GetMotionMaster()->Clear(false, true);
        me->GetMotionMaster()->MoveIdle();
    }
    return true;
}

// Every update: a dead rogue leaves its sweep; devices this bot disarmed are watched until they
// re-arm (logged with the group members then in range).
void PartyBotAI::UpdateDeviceMonitor()
{
    if (HasDeviceJob() && me->IsDead())
    {
        FinishSweepPart(m_leaderGuid, me, "ended: died", m_deviceDisarmed, true);
        ClearDeviceJob("died");
    }
    if (IsCamping() && me->IsDead())
    {
        ObjectGuid const deviceGuid = m_campGuid;
        uint32 const dbGuid = m_campDbGuid;
        EndCamp("died");
        HandOverCamp(deviceGuid, dbGuid);
    }

    for (auto itr = m_deviceWatch.begin(); itr != m_deviceWatch.end();)
    {
        GameObject* pGo = me->GetMap()->GetGameObject(itr->first);
        uint32 const age = WorldTimer::getMSTimeDiffToNow(itr->second.disarmTime);
        if (pGo && IsDeviceUp(pGo))
        {
            std::string inRange;
            if (Group* pGroup = me->GetGroup())
                for (GroupReference* ref = pGroup->GetFirstMember(); ref != nullptr; ref = ref->next())
                    if (Player* pMember = ref->getSource())
                        if (pMember->IsAlive() && pMember->IsInWorld() && pMember->GetMap() == me->GetMap() &&
                            pMember->GetDistance(pGo->GetPositionX(), pGo->GetPositionY(), pGo->GetPositionZ(), SizeFactor::None) <= itr->second.radius)
                            inRange += (inRange.empty() ? "" : ", ") + std::string(pMember->GetName());
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %u re-armed %.1f s after %s disarmed it; in range: %s",
                itr->second.dbGuid, age / 1000.0f, me->GetName(), inRange.empty() ? "nobody" : inRange.c_str());
            itr = m_deviceWatch.erase(itr);
        }
        else if (!pGo || age > PB_DEVICE_WATCH_TIME)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %u: no re-arm seen (%s, %.0f s)", itr->second.dbGuid,
                pGo ? "watch time over" : "gone", age / 1000.0f);
            itr = m_deviceWatch.erase(itr);
        }
        else
            ++itr;
    }
}

// Every tick while this rogue has a device job: stealth lost (with combat state, current cast and the
// enemies within 10 yd) and each new enemy attacking it.
void PartyBotAI::LogSweepRogueThreats()
{
    if (!HasDeviceJob() || !me->IsAlive())
        return;
    float const elapsed = WorldTimer::getMSTimeDiffToNow(m_deviceJobStart) / 1000.0f;
    bool const stealthed = me->HasAuraType(SPELL_AURA_MOD_STEALTH);
    if (m_deviceWasStealthed && !stealthed)
    {
        std::string nearby;
        std::list<Unit*> enemies;
        me->GetEnemyListInRadiusAround(me, PB_DEVICE_ENEMY_LOG_RANGE, enemies);
        for (auto const pEnemy : enemies)
        {
            char buffer[120];
            snprintf(buffer, sizeof(buffer), "%s%s %.1f yd%s", nearby.empty() ? "" : ", ", GetLogName(pEnemy).c_str(),
                me->GetDistance(pEnemy, SizeFactor::None), pEnemy->IsInCombat() ? " (fighting)" : "");
            nearby += buffer;
        }
        Spell const* pCast = me->GetCurrentSpell(CURRENT_GENERIC_SPELL);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: stealth lost (+%.1f s, in combat %s, casting %s, at %.1f %.1f); "
            "enemies within %.0f yd: %s", me->GetName(), elapsed, me->IsInCombat() ? "yes" : "no",
            pCast ? pCast->m_spellInfo->SpellName[0].c_str() : "nothing", me->GetPositionX(), me->GetPositionY(),
            PB_DEVICE_ENEMY_LOG_RANGE, nearby.empty() ? "none" : nearby.c_str());
    }
    m_deviceWasStealthed = stealthed;

    for (auto const pAttacker : me->GetAttackers())
    {
        if (pAttacker->GetVictim() != me || m_deviceAttackersLogged.count(pAttacker->GetObjectGuid()))
            continue;
        m_deviceAttackersLogged.insert(pAttacker->GetObjectGuid());
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: attacked by %s (+%.1f s, %.1f yd, stealth %s, hp %.0f%%)",
            me->GetName(), GetLogName(pAttacker).c_str(), elapsed, me->GetDistance(pAttacker, SizeFactor::None), stealthed ? "yes" : "no",
            me->GetHealthPercent());
    }
}

// ---------------------------------------------------------------------------------------------
// 20a hunter pull (option E): the boss comes to the raid. WALK to the saved "pull" spot, SHOOT one
// instant shot (Arcane Shot, else the ranged weapon shot; out of range or sight: up to 2 steps of
// 3 yd closer), BACK to the own spot (stay spot, else "ranged", else staging) while the boss
// follows; the job ends when someone else took the boss and the hunter is back. The pet gets no
// order (hunter pets are always passive). Logged: run speed changes, walked distance, pickup.
#define PB_SPOTPULL_TIMEOUT 20000           // no pull within 20 s (walk + shot) = failed
#define PB_LEVER_REACH 10.0f                // 2026-11-17 plan line lever: the hunter uses the lever this close to spot pull
#define PB_LEVER_VANISH_HEALTH_PCT 40.0f    // 2026-11-18: the lever rogue vanishes below this health while he attacks it
#define PB_SPOTPULL_TANK_TIMEOUT 360000     // 27/28: a tank waiting for a patrolling boss (Firemaw, ~150 s round): two rounds
#define PB_SPOTPULL_PATROL_NEAR 70.0f       // 27: ... walks out to shoot him only once he is this close on its floor
#define PB_SPOTPULL_AFTER_SHOT 20000        // after the shot: pickup + walk back within 20 s
#define PB_SPOTPULL_SHOT_WAIT 3000          // shot cast, boss not fighting after 3 s: shoot again
#define PB_LEVER_MT_SHOOT_RANGE 30.0f       // 2026-11-18: the MT on spot mtpull shoots only this close (gun range)
#define PB_SPOTPULL_REACHED 1.5f            // yd: on a spot
#define PB_SPOTPULL_SEEN_WAIT 2000          // tank on the pull spot: 2 s for the boss to see it before shooting / stepping closer
#define PB_SPOTPULL_TRASH_DIST 25.0f        // 28 stage 4: no tank shot while another enemy (not fighting) is this close to the boss

char const* PartyBotAI::StartSpotPull(Unit* pBoss)
{
    bool const tank = m_role == ROLE_TANK;
    if ((me->GetClass() != CLASS_HUNTER && !tank) || !me->IsAlive())
        return "not a live hunter or tank";
    if (m_kitePhase != PB_KITE_NONE || HasDeviceJob())
        return "busy (kiting or disarming)";
    if (!pBoss->IsAlive() || !pBoss->IsInMap(me))
        return "boss not here";
    if (pBoss->IsInCombat())
        return "the boss is already fighting";
    std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
    // 28: the pull starts from spot pull, else the tank's prepare spot (Firemaw: pre_mt).
    std::string ownSlot = tank ? GetTankSlotName(GetSlotOf(GetTankSlots(), me)) : "";
    std::transform(ownSlot.begin(), ownSlot.end(), ownSlot.begin(), ::tolower);
    PartyBotSpot const* pPull = FindPullSpot(spots, ownSlot);
    // 2026-11-17 (user Chromaggus): with a lever line the tank pulls from spot mtpull (spot pull is the lever rogue's).
    if (tank && GetBossExtras(m_leaderGuid).leverEntry)
        pPull = FindSpot(spots, "mtpull");
    if (!pPull)
        return tank ? "no \"pull\" spot (lever plan: \"mtpull\") and no prepare spot for its slot (pre_mt, ..)" : "no \"pull\" spot on this map (.partybot spot save pull)";
    if (!tank && !m_spells.hunter.pArcaneShot && !m_spells.hunter.pAimedShot)
        return "no Arcane Shot or Aimed Shot";

    // Own spot after the pull. Tank: the spot named after its tank slot (mt, ot1, ...), else the stay
    // spot, else staging. Hunter: the stay spot, else the saved ranged spot, else staging. Else here.
    std::string slotSpot;
    if (tank)
    {
        slotSpot = GetTankSlotName(GetSlotOf(GetTankSlots(), me));
        std::transform(slotSpot.begin(), slotSpot.end(), slotSpot.begin(), ::tolower);
    }
    PartyBotSpot const* pSlotSpot = tank ? FindSpot(spots, slotSpot.c_str()) : nullptr;
    PartyBotSpot const* pBack = FindSpot(spots, "ranged");
    if (!pBack || tank)
        pBack = FindSpot(spots, PB_STAGING_SPOT);
    if (pSlotSpot)
    {
        m_spotPullBackX = pSlotSpot->x; m_spotPullBackY = pSlotSpot->y; m_spotPullBackZ = pSlotSpot->z;
        m_spotPullBackName = "spot " + pSlotSpot->name;
    }
    else if (m_holdPosition)
    {
        m_spotPullBackX = m_holdX; m_spotPullBackY = m_holdY; m_spotPullBackZ = m_holdZ;
        m_spotPullBackName = "stay spot";
    }
    else if (pBack)
    {
        m_spotPullBackX = pBack->x; m_spotPullBackY = pBack->y; m_spotPullBackZ = pBack->z;
        m_spotPullBackName = "spot " + pBack->name;
    }
    else
    {
        m_spotPullBackX = me->GetPositionX(); m_spotPullBackY = me->GetPositionY(); m_spotPullBackZ = me->GetPositionZ();
        m_spotPullBackName = "start position";
    }

    m_spotPullBossGuid = pBoss->GetObjectGuid();
    m_spotPullPhase = PB_SPOTPULL_WALK;
    m_spotPullStart = WorldTimer::getMSTime();
    m_spotPullShotTime = 0;
    m_spotPullLastResult = SPELL_CAST_OK;
    m_spotPullX = pPull->x; m_spotPullY = pPull->y; m_spotPullZ = pPull->z;
    m_spotPullLastX = me->GetPositionX(); m_spotPullLastY = me->GetPositionY();
    m_spotPullWalked = 0.0f;
    m_spotPullSpeedLogged = me->GetSpeed(MOVE_RUN);
    m_spotPullPickedUp = false;
    m_spotPullBackDone = false;
    m_spotPullTank = tank;
    m_spotPullArriveTime = 0;
    m_spotPullReached = false;
    m_spotPullDistMs = 0;
    m_spotPullDist = 0.0f;
    m_spotPullApproaching = false;
    m_spotPullWaitLogMs = 0;
    // 28 stage 4 (user: no potions before the pull): the puller drinks nothing until the pull is done.
    if (!m_consumeQueue.empty())
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: %u consumable(s) dropped: it pulls", me->GetName(), uint32(m_consumeQueue.size()));
        m_consumeQueue.clear();
    }

    if (me->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
        me->InterruptSpell(CURRENT_AUTOREPEAT_SPELL, true);
    me->AttackStop();
    Pet const* pPet = me->GetPet();
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: %s pull on %s: walks to spot pull (%.1f yd; spot %.1f yd from the boss), "
        "back to %s; run speed %.1f yd/s; pet: %s", me->GetName(), tank ? "tank" : "hunter", GetLogName(pBoss).c_str(),
        me->GetDistance(pPull->x, pPull->y, pPull->z, SizeFactor::None),
        pBoss->GetDistance(pPull->x, pPull->y, pPull->z, SizeFactor::None), m_spotPullBackName.c_str(), m_spotPullSpeedLogged,
        !pPet ? "none" : pPet->HasReactState(REACT_PASSIVE) ? "passive" : "NOT passive");
    SayInParty(std::string("Pulling ") + pBoss->GetName() + (tank ? " to my spot." : " to the raid."));
    WakeUp();
    return nullptr;
}

void PartyBotAI::EndSpotPull(char const* why, bool failed)
{
    if (!HasSpotPull())
        return;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, failed ? "[Pull] %s: %s pull FAILED: %s (+%.1f s)" : "[Pull] %s: %s pull ends: %s (+%.1f s)",
        me->GetName(), m_spotPullTank ? "tank" : "hunter", why, WorldTimer::getMSTimeDiffToNow(m_spotPullStart) / 1000.0f);
    Unit* pBoss = me->GetMap()->GetUnit(m_spotPullBossGuid);
    bool const fightOn = pBoss && pBoss->IsAlive() && pBoss->IsInCombat() &&
        !(pBoss->ToCreature() && pBoss->ToCreature()->IsInEvadeMode());
    bool const tank = m_spotPullTank;
    m_spotPullBossGuid.Clear();
    if (me->IsMoving())
    {
        me->StopMoving();
        me->GetMotionMaster()->Clear(false, true);
        me->GetMotionMaster()->MoveIdle();
    }
    // A failed pull: nobody waits any longer. 20b: a tank pull whose boss fights anyway (he went for
    // someone else) still sends the tank and the waiting bots to their role spots.
    if (failed)
    {
        if (Group* pGroup = me->GetGroup())
            for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
                if (Player* pMember = itr->getSource())
                    if (PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI()))
                    {
                        // Fight on (boss went for someone else): the pull timer keeps running (user
                        // 2026-11-14: ending it let 37 DPS start 3 s in); the tanks go to grab.
                        if (fightOn)
                            continue;
                        pAI->EndPullWait(tank ? "tank pull failed" : "hunter pull failed");
                        pAI->ReleaseOffTankHold("pull failed, no fight");
                    }
        if (tank && fightOn)
            GoToRoleSpot();
    }
}

// 22 hostile pull (event boss, e.g. Vaelastrasz): walk to the own slot spot and hold it; the boss is
// grabbed as soon as he fights (UpdateAI). A follow, stay or move order or a boss reset ends the job.
void PartyBotAI::StartHostilePull(Unit* pBoss)
{
    EndPullWait("hostile pull");
    GoToRoleSpot();
    m_hostilePullGuid = pBoss->GetObjectGuid();
    // 23: a boss friendly at boss go (Vael asleep/talking) is grabbed the moment he turns hostile, before
    // he picks a random target and walks off his spot (00:04 test: he went for a ranged bot 30 yd away).
    m_hostilePullWasFriendly = !IsValidHostileTarget(pBoss);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: hostile pull on %s: holds spot %s, grabs him once he fights", me->GetName(),
        GetLogName(pBoss).c_str(), m_roleSpotName.empty() ? "(none saved: stays here)" : m_roleSpotName.c_str());
    WakeUp();
}

void PartyBotAI::CancelBossOpening(char const* why)
{
    m_orbMt = false;
    m_pullTargetGuids.clear();
    if (m_homeSpot)
        LeaveRoleSpot(why); // 25: the profile is off: follow again
    if (!m_pullWaitArmedGuid.IsEmpty())
        EndPullWait(why);
    if (!m_hostilePullGuid.IsEmpty())
    {
        m_hostilePullGuid.Clear();
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: hostile pull ends (%s)", me->GetName(), why);
    }
    if (!m_otDelayBossGuid.IsEmpty() && !m_otWalked)
        ReleaseOffTankHold(why);
}

void PartyBotAI::ResetBossOrders(char const* why)
{
    m_prepareHold = false;
    EndSpotPull(why, true);
    ReleaseOffTankHold(why);
    EndSpotGrab(why, false);
    if (!IsKiteIdle())
        EndKite(why);
    if (m_hiding)
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Hide] %s: hiding ends (%s)", me->GetName(), why);
    m_hiding = false;
    m_hideForPull = false;
    m_stealthOrder = false;
    m_otDelayBossGuid.Clear();
    OrderFollow(); // pull waits, hostile pull, orb job, role spot, camp, hold, ordered target; follows now
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: boss orders reset (%s), follows", me->GetName(), why);
}

void PartyBotAI::OnBossReset(Unit const* pBoss)
{
    if (m_hostilePullGuid == pBoss->GetObjectGuid())
        m_hostilePullGuid.Clear();
    if (HasSpotPull() && m_spotPullBossGuid == pBoss->GetObjectGuid())
        EndSpotPull("boss reset", true);
    EndPullWait("boss reset");
    ReleaseOffTankHold("boss reset");
    EndSpotGrab("boss reset", false); // else the grab end would put the tank back on its spot
    LeaveRoleSpot("boss reset");
}

// 20b: an off-tank still holding for a pull that will not come (reset, failed pull without a fight).
void PartyBotAI::ReleaseOffTankHold(char const* why)
{
    if (m_otDelayBossGuid.IsEmpty() || !m_roleSpotName.empty())
        return;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: off-tank stops holding (%s), follows", me->GetName(), why);
    SetHoldPosition(false); // also clears the job
}

// 20b: tank pull timer over: walk to the saved spot of the own role (melee, ranged, healer; tanks:
// their slot mt, ot1, ...), stack exactly on it and hold it like stay. Melee get a short leash.
void PartyBotAI::GoToRoleSpot()
{
    if (IsCamping())
        return; // the camp beats the role spot
    m_prepareHold = false;
    if (m_stealthOrder)
    {
        m_stealthOrder = false;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: stealth order ends (walks to its spot)", me->GetName());
    }
    std::string const name = GetRoleSpotName();
    std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
    PartyBotSpot const* pSpot = name.empty() ? nullptr : FindSpot(spots, name.c_str());
    if (!pSpot)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: no spot \"%s\" saved on this map, follows as before", me->GetName(),
            name.empty() ? "?" : name.c_str());
        return;
    }
    float x = pSpot->x, y = pSpot->y, z = pSpot->z;
    std::string const where = GetOwnSpotPoint(*pSpot, x, y, z);
    OrderHoldSpot(me->GetMapId(), x, y, z);
    m_roleSpotName = name;
    m_homeSpot = name != "mt" && GetBossHomeSpots(m_leaderGuid);
    // 2026-11-17 (user rule: while a boss plan is on, bots go only to saved plan spots; approved exceptions: melee reach): only melee
    // damage dealers leave a home spot in a fight (hunters hold it too); tanks never step in from their spot.
    // 2026-11-17 21:3x (user Chromaggus: "the off-tank is in the melee area to build threat"; 21:19 OT1 stood 15 yd from him and
    // only shot its gun, 2.9k threat): on hidecast plans the off-tanks step in from their spot into his melee reach like melee.
    bool const offTankStepIn = m_role == ROLE_TANK && name != "mt" && !GetBossExtras(m_leaderGuid).hideCastSpells.empty();
    m_homeHoldInFight = m_homeSpot && m_role != ROLE_MELEE_DPS;
    m_roleSpotLeash = (m_role == ROLE_MELEE_DPS || offTankStepIn) && !m_homeSpot;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: walks to spot %s%s (%.1f yd)%s", me->GetName(), name.c_str(), where.c_str(),
        me->GetDistance(x, y, z, SizeFactor::None), !m_homeSpot ? (m_roleSpotLeash ? ", melee leash" : "") :
        m_role == ROLE_TANK ? ", home spot (held; fights what comes into its reach)" : m_homeHoldInFight ? ", home spot (held in fights)" :
        ", home spot (free in a fight)");
}

std::string PartyBotAI::GetRoleSpotName() const
{
    // 25: the bot that took Razorgore's orb tanks him on spot mt, whatever its slot.
    if (m_orbMt && m_role == ROLE_TANK)
        return "mt";
    // 23 (user 2026-11-15): a spot of this bot, then of its class (hunter, mage, ..), beats its role spot. 28 (user
    // 2026-11-16): the bot's own spot is saved under its role number (healer2), not its name. Tanks keep their slot
    // spots (mt, ot1..).
    if (m_role != ROLE_TANK)
    {
        std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
        std::string const own = GetNumberName();
        if (!own.empty() && FindSpot(spots, own.c_str()))
            return own;
        static char const* const classNames[] = { "", "warrior", "paladin", "hunter", "rogue", "priest", "", "shaman", "mage", "warlock", "", "druid" };
        if (me->GetClass() < sizeof(classNames) / sizeof(classNames[0]) && *classNames[me->GetClass()] &&
            FindSpot(spots, classNames[me->GetClass()]))
            return classNames[me->GetClass()];
    }
    std::string name;
    switch (m_role)
    {
        case ROLE_MELEE_DPS: name = "melee"; break;
        case ROLE_RANGE_DPS: name = "ranged"; break;
        case ROLE_HEALER:
            // 28 stage 4: melee-side healers: their own spot "meleeheal" when saved, else the melee spot.
            if (IsMeleeHealer())
                name = FindSpot(GetSpots(m_leaderGuid, me->GetMapId()), "meleeheal") ? "meleeheal" : "melee";
            else
                name = "healer";
            break;
        case ROLE_TANK:
        {
            name = GetTankSlotName(GetSlotOf(GetTankSlots(), me));
            std::transform(name.begin(), name.end(), name.begin(), ::tolower);
            // 28 (user 2026-11-16, bug 4): a spare tank whose slot has no saved spot joins the highest saved
            // off-tank spot below its slot (it is last in the taunt order anyway: slot order).
            if (name.size() == 3 && name.compare(0, 2, "ot") == 0)
            {
                std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
                if (!FindSpot(spots, name.c_str()))
                    for (char n = char(name[2] - 1); n >= '1'; --n)
                    {
                        std::string const lower = std::string("ot") + n;
                        if (FindSpot(spots, lower.c_str()))
                            return lower;
                    }
            }
            break;
        }
        default: break;
    }
    return name;
}

#define PB_DPS_PAUSE_MS (60 * MINUTE * IN_MILLISECONDS) // 28: Pause DPS switch (ends when switched off)
#define PB_SPREAD_MAX_SLOTS 331                           // 28: quick-save spread: 10 hex rings searched
static void GetHexSlotOffset(uint32 slot, float spacing, float& dx, float& dy);

// 28: the n-th bot of its role / class among the leader's bots, by guid (join order). Same roster, same numbers;
// a bot removed during the raid moves the later ones of its role up by one.
static uint32 GetBotRank(Player* me, ObjectGuid leaderGuid, std::function<bool(PartyBotAI const*, Player const*)> const& same)
{
    uint32 rank = 1;
    if (Group* pGroup = me->GetGroup())
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (pMember != me && pMember->GetGUIDLow() < me->GetGUIDLow())
                    if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                        if (pAI->GetLeaderGuid() == leaderGuid && same(pAI, pMember))
                            ++rank;
    return rank;
}

uint32 PartyBotAI::GetRoleNumber() const
{
    if (m_role != ROLE_MELEE_DPS && m_role != ROLE_RANGE_DPS && m_role != ROLE_HEALER)
        return 0;
    CombatBotRoles const role = m_role;
    return GetBotRank(me, m_leaderGuid, [role](PartyBotAI const* pAI, Player const*) { return pAI->GetRole() == role; });
}

uint32 PartyBotAI::GetClassNumber() const
{
    uint8 const cls = me->GetClass();
    return GetBotRank(me, m_leaderGuid, [cls](PartyBotAI const*, Player const* pMember) { return pMember->GetClass() == cls; });
}

std::string PartyBotAI::GetNumberName() const
{
    switch (m_role)
    {
        case ROLE_MELEE_DPS: return "melee" + std::to_string(GetRoleNumber());
        case ROLE_RANGE_DPS: return "ranged" + std::to_string(GetRoleNumber());
        case ROLE_HEALER:    return "healer" + std::to_string(GetRoleNumber());
        case ROLE_TANK:
        {
            std::string slot = GetTankSlotName(GetSlotOf(GetTankSlots(), me));
            std::transform(slot.begin(), slot.end(), slot.begin(), ::tolower);
            return slot == "none" ? "" : slot;
        }
        default: return "";
    }
}

std::string PartyBotAI::GetClassNumberName() const
{
    static char const* const classNames[] = { "", "warrior", "paladin", "hunter", "rogue", "priest", "", "shaman", "mage", "warlock", "", "druid" };
    if (me->GetClass() >= sizeof(classNames) / sizeof(classNames[0]) || !*classNames[me->GetClass()])
        return "";
    return classNames[me->GetClass()] + std::to_string(GetClassNumber());
}

// 28 stage 4 (user 2026-11-16, Firemaw): a healer named in the active plan's "healgroup melee" line (by role number
// healer2 or class number shaman1) is a melee-side healer. Checked once a second (numbers change with the roster).
bool PartyBotAI::IsMeleeHealer() const
{
    if (m_role != ROLE_HEALER)
        return false;
    uint32 const now = WorldTimer::getMSTime();
    if (m_meleeHealerCheckMs && WorldTimer::getMSTimeDiff(m_meleeHealerCheckMs, now) < IN_MILLISECONDS)
        return m_meleeHealer;
    m_meleeHealerCheckMs = now ? now : 1;
    std::vector<std::string> const names = GetBossHealMelee(m_leaderGuid);
    std::string const number = GetNumberName(), classNumber = GetClassNumberName();
    bool const melee = std::find(names.begin(), names.end(), number) != names.end() ||
        std::find(names.begin(), names.end(), classNumber) != names.end();
    if (melee != m_meleeHealer)
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, melee ? "[Heal] %s (%s, %s): melee-side healer (spot melee, heals the melee group, hides at hidemelee)" :
            "[Heal] %s (%s, %s): no longer a melee-side healer (heals the raid)", me->GetName(), number.c_str(), classNumber.c_str());
    m_meleeHealer = melee;
    return melee;
}

// 28 stage 4: a melee-side healer heals only the melee group: itself, melee damage dealers and the other melee-side
// healers. Tanks, ranged, the other healers and players are the raid-side healers' job.
bool PartyBotAI::IsHealTargetAllowed(Unit const* pTarget) const
{
    if (pTarget == me || !IsMeleeHealer())
        return true;
    Player const* pPlayer = pTarget->ToPlayer();
    PartyBotAI const* pAI = pPlayer ? dynamic_cast<PartyBotAI const*>(const_cast<Player*>(pPlayer)->AI()) : nullptr;
    return pAI && (pAI->GetRole() == ROLE_MELEE_DPS || pAI->IsMeleeHealer());
}

// 28 stage 2 Prepare phase: the bot's pre-pull spot.
std::string PartyBotAI::GetPrepareSpotName() const
{
    std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
    std::vector<std::string> candidates;
    if (m_role != ROLE_TANK && !GetNumberName().empty())
        candidates.push_back("pre_" + GetNumberName()); // 28: own prepare spot by role number
    static char const* const classNames[] = { "", "warrior", "paladin", "hunter", "rogue", "priest", "", "shaman", "mage", "warlock", "", "druid" };
    if (m_role != ROLE_TANK && me->GetClass() < sizeof(classNames) / sizeof(classNames[0]) && *classNames[me->GetClass()])
        candidates.push_back(std::string("pre_") + classNames[me->GetClass()]);
    std::string role;
    switch (m_role)
    {
        case ROLE_MELEE_DPS: role = "melee"; break;
        case ROLE_RANGE_DPS: role = "ranged"; break;
        case ROLE_HEALER:
            if (IsMeleeHealer())
                candidates.push_back("pre_meleeheal"); // 28 stage 4: then pre_melee
            role = IsMeleeHealer() ? "melee" : "healer";
            break;
        case ROLE_TANK:
            role = GetTankSlotName(GetSlotOf(GetTankSlots(), me));
            std::transform(role.begin(), role.end(), role.begin(), ::tolower);
            break;
        default: break;
    }
    if (!role.empty() && role != "none")
        candidates.push_back("pre_" + role);
    for (auto const& name : candidates)
        if (FindSpot(spots, name.c_str()))
            return name;
    // 2026-11-17 (Chromaggus plan line lever): with no prepare spot, everyone but the main tank waits on its hide spot (out
    // of his sight: he attacks the first player he sees when the lever opens his cage).
    if (GetBossExtras(m_leaderGuid).leverEntry && !(m_role == ROLE_TANK && role == "mt"))
        if (PartyBotSpot const* pHide = FindOwnHideSpot(spots))
            return pHide->name;
    return "";
}

// "Get in position": hold the prepare spot (its own place on a close/spread one), else the fight spot.
std::string PartyBotAI::GoToPrepareSpot()
{
    std::string const name = GetPrepareSpotName();
    if (name.empty())
    {
        GoToRoleSpot();
        return m_roleSpotName.empty() ? "" : m_roleSpotName;
    }
    std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
    PartyBotSpot const* pSpot = FindSpot(spots, name.c_str());
    float x = pSpot->x, y = pSpot->y, z = pSpot->z;
    std::string const where = GetOwnSpotPoint(*pSpot, x, y, z);
    m_stealthOrder = false;
    OrderHoldSpot(me->GetMapId(), x, y, z);
    m_prepareHold = true;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: walks to prepare spot %s%s (%.1f yd)", me->GetName(), name.c_str(), where.c_str(),
        me->GetDistance(x, y, z, SizeFactor::None));
    return name;
}

// Phase 1 (the boss fights): a bot still on its prepare spot goes to its fight spot; one waiting for the
// pull timer goes there when the timer ends; the pulling tank keeps its pull job.
void PartyBotAI::LeavePrepareHold(char const* why)
{
    if (!m_prepareHold)
        return;
    m_prepareHold = false;
    // 28 stage 4 (Firemaw 13:09:55: the pull ended in the same tick, phase 1 sent the main tank 33 yd to spot mt instead of
    // hitting the boss first; low threat, OT1 took him again and again): a pulling or grabbing tank keeps its job.
    if (HasSpotPull() || !m_grabBossGuid.IsEmpty())
        return;
    // 2026-11-17 (user Chromaggus: "when Chromaggus attacks the MT on spot mt, OT1 walks to the OT1 spot"): on a lever plan an
    // off-tank stays on its prepare (hide) spot; its off-tank wait walks it to its spot then (UpdateOffTankDelay).
    if (m_role == ROLE_TANK && !m_otDelayBossGuid.IsEmpty() && GetBossExtras(m_leaderGuid).leverEntry)
    {
        m_prepareHold = true;
        return;
    }
    if (IsPullWaiting())
    {
        m_pullWaitToRoleSpot = true;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: leaves its prepare spot when the pull timer ends (%s)", me->GetName(), why);
        return;
    }
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: prepare spot -> fight spot (%s)", me->GetName(), why);
    GoToRoleSpot();
}

void PartyBotAI::SetDpsPause(bool on)
{
    if (m_role != ROLE_MELEE_DPS && m_role != ROLE_RANGE_DPS)
        return;
    if (on)
    {
        bool const toRoleSpot = IsPullWaiting() && m_pullWaitToRoleSpot;
        me->AttackStop(true);
        StartPullWait(PB_DPS_PAUSE_MS, toRoleSpot);
        m_dpsPause = true;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: DPS pause on", me->GetName());
    }
    else if (m_dpsPause)
    {
        bool const toRoleSpot = m_pullWaitToRoleSpot;
        EndPullWait("DPS pause off");
        if (toRoleSpot)
            GoToRoleSpot();
    }
}

// 28 stage 2 quick save. See the header.
char const* PartyBotAI::CheckSpotPlace(Map* pMap, float cx, float cy, float cz, float x, float y, float& z)
{
    z = pMap->GetHeight(x, y, cz + 3.0f);
    if (z <= INVALID_HEIGHT || std::fabs(z - cz) > PB_SPOT_FLOOR_TOLERANCE)
        return "no ground on this floor";
    GridMapLiquidData liquid;
    GridMapLiquidStatus const status = pMap->GetTerrain()->getLiquidStatus(x, y, z + 0.5f, MAP_LIQUID_TYPE_MAGMA | MAP_LIQUID_TYPE_SLIME, &liquid);
    if (status & (LIQUID_MAP_IN_WATER | LIQUID_MAP_UNDER_WATER))
        return "lava or slime";
    if ((x != cx || y != cy) && !pMap->isInLineOfSight(cx, cy, cz + 2.0f, x, y, z + 2.0f))
        return "wall or no sight to the marker";
    return nullptr;
}

std::vector<PartyBotSpotPoint> PartyBotAI::BuildSpreadPoints(Map* pMap, float cx, float cy, float cz, uint32 count,
    float yards, std::string& report)
{
    std::vector<PartyBotSpotPoint> points;
    std::map<std::string, uint32> skipped;
    // Hex rings around the marker, nearest first: an even blob centred on it, not a ring.
    for (uint32 slot = 0; points.size() < count && slot < PB_SPREAD_MAX_SLOTS; ++slot)
    {
        float dx, dy, z;
        GetHexSlotOffset(slot, yards, dx, dy);
        if (char const* why = CheckSpotPlace(pMap, cx, cy, cz, cx + dx, cy + dy, z))
        {
            ++skipped[why];
            continue;
        }
        points.push_back({ cx + dx, cy + dy, z });
    }
    report.clear();
    for (auto const& entry : skipped)
        report += (report.empty() ? "" : ", ") + std::to_string(entry.second) + " " + entry.first;
    return points;
}

PartyBotSpot const* PartyBotAI::FindPullSpot(std::vector<PartyBotSpot> const& spots, std::string const& tankSlot)
{
    if (PartyBotSpot const* pPull = FindSpot(spots, PB_PULL_SPOT))
        return pPull;
    return tankSlot.empty() ? nullptr : FindSpot(spots, ("pre_" + tankSlot).c_str());
}

// 23a close style: slot n of a hexagonal grid around the spot (0 = the spot, then rings of 6, 12, ..),
// neighbours spacing apart.
static void GetHexSlotOffset(uint32 slot, float spacing, float& dx, float& dy)
{
    dx = dy = 0.0f;
    if (!slot)
        return;
    uint32 ring = 1, first = 1;
    while (slot >= first + 6 * ring)
    {
        first += 6 * ring;
        ++ring;
    }
    uint32 const k = slot - first, side = k / ring, step = k % ring;
    float const a1 = side * M_PI_F / 3.0f, a2 = (side + 1) * M_PI_F / 3.0f, t = float(step) / ring;
    dx = (std::cos(a1) + (std::cos(a2) - std::cos(a1)) * t) * ring * spacing;
    dy = (std::sin(a1) + (std::sin(a2) - std::sin(a1)) * t) * ring * spacing;
}

#define PB_SPOT_CLOSE_MAX_SLOTS 91       // 23a close: 5 rings around the spot

// 23a: this bot's own place on a close/spread spot (x y z in = the spot, out = the place). Fixed order:
// the group's bots of the spot (spread: of every spot in its group) by guid, dead ones keep their
// place. Close: the n-th hex slot with floor and line of sight to the spot. Spread: the n-th recorded
// point; more bots than points = the rest stand on the spot. Returns the log text.
std::string PartyBotAI::GetOwnSpotPoint(PartyBotSpot const& spot, float& x, float& y, float& z) const
{
    if (spot.style == PB_SPOT_STACKED)
        return "";
    std::vector<std::string> const names = spot.style == PB_SPOT_SPREAD ? SplitSpotGroup(spot.group) : std::vector<std::string>{ spot.name };
    // 28: a prepare spot ("pre_..") is shared by the bots whose prepare spot it is.
    bool const prepare = spot.name.compare(0, 4, "pre_") == 0;
    std::vector<uint32> order;
    if (Group* pGroup = me->GetGroup())
    {
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        {
            Player* pMember = itr->getSource();
            PartyBotAI const* pAI = pMember ? dynamic_cast<PartyBotAI const*>(pMember->AI()) : nullptr;
            if (pAI && std::find(names.begin(), names.end(), prepare ? pAI->GetPrepareSpotName() : pAI->GetRoleSpotName()) != names.end())
                order.push_back(pMember->GetGUIDLow());
        }
    }
    std::sort(order.begin(), order.end());
    auto const own = std::find(order.begin(), order.end(), me->GetGUIDLow());
    uint32 const index = uint32(own - order.begin());
    uint32 const count = std::max<uint32>(uint32(order.size()), index + 1);
    char text[160];

    if (spot.style == PB_SPOT_SPREAD)
    {
        if (index >= spot.points.size())
        {
            snprintf(text, sizeof(text), " (spread %s: no point left, %u points for %u bots: stands on the spot)", spot.group.c_str(),
                uint32(spot.points.size()), count);
            return text;
        }
        x = spot.points[index].x;
        y = spot.points[index].y;
        z = spot.points[index].z;
        snprintf(text, sizeof(text), " point %u/%u (spread %s)", index + 1, uint32(spot.points.size()), spot.group.c_str());
        return text;
    }

    // Close: hex slots that have ground on the spot's floor and line of sight to the spot.
    uint32 valid = 0;
    for (uint32 slot = 0; slot < PB_SPOT_CLOSE_MAX_SLOTS; ++slot)
    {
        float dx, dy;
        GetHexSlotOffset(slot, spot.yards > 0.0f ? spot.yards : PB_SPOT_CLOSE_SPACING, dx, dy);
        float const px = spot.x + dx, py = spot.y + dy;
        float const pz = me->GetMap()->GetHeight(px, py, spot.z + 3.0f);
        if (slot && (pz <= INVALID_HEIGHT || std::fabs(pz - spot.z) > PB_SPOT_FLOOR_TOLERANCE ||
            !me->GetMap()->isInLineOfSight(spot.x, spot.y, spot.z + 2.0f, px, py, pz + 2.0f)))
            continue;
        if (valid++ == index)
        {
            x = px;
            y = py;
            z = slot ? pz : spot.z;
            snprintf(text, sizeof(text), " place %u/%u (close)", index + 1, count);
            return text;
        }
    }
    snprintf(text, sizeof(text), " (close: no free place for bot %u, stands on the spot)", index + 1);
    return text;
}

// 25: a tank holding its home spot (corner) fights only enemies within PB_TANK_LEASH of the spot.
bool PartyBotAI::IsOutsideTankArea(Unit const* pUnit) const
{
    return m_role == ROLE_TANK && m_homeSpot && m_holdPosition && pUnit->GetMapId() == m_holdMapId &&
        pUnit->GetDistance(m_holdX, m_holdY, m_holdZ, SizeFactor::None) > PB_TANK_LEASH;
}

// 25 (user 2026-11-15): a home spot is held only while nothing is to be fought (no target, no attack order, no
// enemy on this bot, a group member or what a member controls) or while waiting; then the bot walks back to it.
// In a fight it moves freely (it does not freeze in a bad place).
void PartyBotAI::UpdateHomeSpot(bool waiting)
{
    if (!m_homeSpot || m_roleSpotName.empty() || me->GetMapId() != m_holdMapId)
        return;
    Unit const* pOrdered = m_orderedTargetGuid.IsEmpty() ? nullptr : me->GetMap()->GetUnit(m_orderedTargetGuid);
    bool orderAlive = pOrdered && pOrdered->IsAlive();
    // The pull's attack orders in a row (orb guards), then the spot.
    if (!orderAlive && !m_pullTargetGuids.empty())
    {
        for (ObjectGuid const& guid : m_pullTargetGuids)
            if (Unit* pNext = me->GetMap()->GetUnit(guid))
                if (pNext->IsAlive() && IsValidHostileTarget(pNext))
                {
                    OrderAttack(pNext, true);
                    orderAlive = true;
                    break;
                }
        if (!orderAlive)
            m_pullTargetGuids.clear();
    }
    bool const fight = !waiting && (orderAlive || (!m_homeHoldInFight && (me->GetVictim() || !me->GetAttackers().empty() ||
        SelectPartyAttackTarget())));
    if (fight && m_holdPosition)
    {
        m_holdPosition = false;
        m_returningToHoldSpot = false;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: leaves home spot %s for the fight", me->GetName(), m_roleSpotName.c_str());
    }
    else if (!fight && !m_holdPosition)
    {
        m_holdPosition = true;
        m_returningToHoldSpot = false;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: %s, back to home spot %s (%.1f yd)", me->GetName(),
            waiting ? "waits" : "nothing to fight", m_roleSpotName.c_str(), me->GetDistance(m_holdX, m_holdY, m_holdZ, SizeFactor::None));
    }
}

void PartyBotAI::LeaveRoleSpot(char const* why)
{
    if (m_roleSpotName.empty())
        return;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: leaves spot %s (%s), follows", me->GetName(), m_roleSpotName.c_str(), why);
    SetHoldPosition(false); // also clears the role spot
}

bool PartyBotAI::IsLeashTargetNear() const
{
    if (!m_roleSpotLeash || !m_holdPosition)
        return false;
    Unit const* pVictim = me->GetVictim();
    // 26 (user 2026-11-15 Razorgore: "tanks run around through the raid with 5 dragonspawn, cleave inside the raid"):
    // a tank whose target attacks it goes back to its spot (the enemies follow); it leaves the spot only to reach an
    // enemy that hits someone else.
    if (m_role == ROLE_TANK && pVictim && pVictim->GetVictim() == me)
        return false;
    // 2026-11-17 21:4x (Chromaggus 21:34: his centre 14.6-16 yd from spot melee, melee idle 37-57%): on hidecast plans the
    // distance is to his edge (combat reach), so a big dragon near the spot counts as near. Other plans unchanged.
    SizeFactor const size = GetBossExtras(m_leaderGuid).hideCastSpells.empty() ? SizeFactor::None : SizeFactor::CombatReach;
    return pVictim && pVictim->IsAlive() && pVictim->GetMapId() == m_holdMapId &&
        pVictim->GetDistance(m_holdX, m_holdY, m_holdZ, size) <= (m_role == ROLE_TANK ? PB_TANK_LEASH : PB_MELEE_LEASH);
}

// Off-tank on a tank pull: holds where it stands (walking in early could aggro the boss before the
// main tank's pull), walks to its slot spot once the boss fights, attacks after PB_OT_THREAT_DELAY.
bool PartyBotAI::UpdateSpotGrab()
{
    if (m_role != ROLE_TANK || !me->GetGroup())
        return false;
    // 2026-11-17 (user Firemaw, plan line tanks onspot: "Tanks never leave their spot for any other reason"): no run-out grab;
    // UpdateSpotRescueTaunt taunts from the spot instead.
    bool pullOnSpot = false, tanksOnSpot = false;
    uint32 swapEvery = 0;
    GetBossSpotRules(m_leaderGuid, pullOnSpot, tanksOnSpot, swapEvery);
    if (tanksOnSpot)
    {
        if (!m_grabBossGuid.IsEmpty())
            EndSpotGrab("tanks onspot: no grab", true);
        return false;
    }
    PartyBotTankSlotMap const& slots = GetTankSlots();

    if (m_grabBossGuid.IsEmpty())
    {
        if (!m_holdPosition || m_roleSpotName.empty() || !me->IsInCombat())
            return false;
        uint8 const mySlot = GetSlotOf(slots, me);
        if (mySlot == PB_TANK_SLOT_NONE)
            return false;
        // 20b (user 2026-11-14 08:50, 09:45): a taunt-immune boss out of reach: every slotted tank runs
        // after him (08:43 test: OT1/OT2 held their spots and shot guns for 75 s while he killed the
        // ranged). Not while an off-tank still waits its attack delay.
        if (m_otDelayBossGuid.IsEmpty() || m_otAttackFree)
            if (Unit* pImmune = FindTauntImmuneBossFighting())
                if (!me->CanReachWithMeleeAutoAttack(pImmune))
                {
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s (%s): runs after taunt-immune %s (on %s, %.1f yd away)",
                        me->GetName(), GetTankSlotName(mySlot).c_str(), GetLogName(pImmune).c_str(),
                        GetLogName(pImmune->GetVictim()).c_str(), me->GetDistance(pImmune, SizeFactor::None));
                    StartSpotGrab(pImmune, m_roleSpotName, m_holdX, m_holdY, m_holdZ);
                }
    }

    if (m_grabBossGuid.IsEmpty())
    {
        uint8 const mySlot = GetSlotOf(slots, me);
        // Only the top live slotted tank (MT, else the lowest OT) runs out.
        Unit* pBoss = nullptr;
        for (GroupReference* itr = me->GetGroup()->GetFirstMember(); itr != nullptr; itr = itr->next())
        {
            Player* pMember = itr->getSource();
            if (!pMember || !pMember->IsAlive() || !pMember->IsInMap(me))
                continue;
            uint8 const slot = GetSlotOf(slots, pMember);
            if (slot != PB_TANK_SLOT_NONE && slot < mySlot)
                return false;
            if (!pBoss && slot == PB_TANK_SLOT_NONE)
                for (auto const pAttacker : pMember->GetAttackers())
                    if (pAttacker->GetVictim() == pMember && IsBossTarget(pAttacker) && IsValidHostileTarget(pAttacker))
                    {
                        pBoss = pAttacker;
                        break;
                    }
        }
        if (!pBoss)
            return false;

        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: leaves spot %s to grab %s from %s (%.1f yd away)", me->GetName(),
            m_roleSpotName.c_str(), GetLogName(pBoss).c_str(), GetLogName(pBoss->GetVictim()).c_str(),
            me->GetDistance(pBoss, SizeFactor::None));
        StartSpotGrab(pBoss, m_roleSpotName, m_holdX, m_holdY, m_holdZ);
    }

    Unit* pBoss = me->GetMap()->GetUnit(m_grabBossGuid);
    if (pBoss && IsForbiddenTarget(pBoss))
    {
        EndSpotGrab("boss may not be attacked (Razorgore while eggs stand)", true);
        return false;
    }
    if (!pBoss || !pBoss->IsAlive() || !pBoss->IsInCombat())
    {
        EndSpotGrab("boss gone or out of combat", true);
        return false;
    }
    Unit* pVictim = pBoss->GetVictim();
    // 20b: a taunt-immune boss held by another tank: keep running after him and hitting him (backup
    // threat for the next Knock Away). Free melee until he is on this tank (then build, walk back).
    Creature const* pBossCreature = pBoss->ToCreature();
    bool const keepBackup = pBossCreature && pBossCreature->HasImmunityFlag(CREATURE_IMMUNITY_TAUNT);
    if (pVictim && pVictim != me && GetSlotOf(slots, pVictim) != PB_TANK_SLOT_NONE && !keepBackup)
    {
        EndSpotGrab("boss on another tank", true);
        return false;
    }
    if (pVictim == me)
    {
        // A taunt only lends the aggro: build real threat with the tank rotation first (role duty),
        // then walk the boss back (ReturnToHoldSpot; the boss follows).
        if (!m_grabOnMeSince)
            m_grabOnMeSince = WorldTimer::getMSTime();
        // Boss coming at this tank (right after a tank pull): meet him instead of waiting.
        if (!me->CanReachWithMeleeAutoAttack(pBoss) && me->GetMotionMaster()->GetCurrentMovementGeneratorType() != CHASE_MOTION_TYPE &&
            !(me->GetMotionMaster()->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE && me->IsMoving()) &&
            !StepIntoBigMeleeReach(pBoss))
            me->GetMotionMaster()->MoveChase(pBoss, 1.0f, 0.0f);
        float const lead = GetThreatLead(pBoss, true);
        uint32 const onMe = WorldTimer::getMSTimeDiffToNow(m_grabOnMeSince);
        // 20b (user 2026-11-14 09:45): a taunt-immune boss on this tank by real threat (lead >= 1.0 over
        // the floor) is walked back at once, out of the raid (09:38 test: 8-10 s tanked in the raid);
        // right after a pull (no threat yet) the tank still builds first.
        if (keepBackup && lead >= 1.0f)
        {
            char why[96];
            snprintf(why, sizeof(why), "boss on me, threat lead %.1fx, taunt-immune: walks him back now", lead);
            EndSpotGrab(why, true);
        }
        else if (lead >= PB_GRAB_THREAT_LEAD || onMe >= PB_GRAB_MAX_BUILD)
        {
            char why[96];
            snprintf(why, sizeof(why), "boss on me, threat lead %.1fx after %.1f s", lead, onMe / 1000.0f);
            EndSpotGrab(why, true);
        }
        return false; // role duty: threat rotation
    }
    m_grabOnMeSince = 0;

    if (me->GetVictim() != pBoss)
        me->Attack(pBoss, true);
    if (!me->CanReachWithMeleeAutoAttack(pBoss))
    {
        if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() != CHASE_MOTION_TYPE &&
            !(me->GetMotionMaster()->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE && me->IsMoving()) &&
            !StepIntoBigMeleeReach(pBoss))
            me->GetMotionMaster()->MoveChase(pBoss, 1.0f, 0.0f);
        return true;
    }
    StepIntoBigMeleeReach(pBoss); // in reach: a chase still running into a big boss stops here
    // In reach: taunt; if no taunt is ready, the tank rotation builds threat (role duty).
    return TauntIfAllowed(pBoss, slots, false);
}

// 20b: run out to the boss, build threat (role duty), then bring him back to the given spot.
void PartyBotAI::StartSpotGrab(Unit* pBoss, std::string const& spotName, float x, float y, float z)
{
    m_grabSpotName = spotName;
    m_grabSpotX = x; m_grabSpotY = y; m_grabSpotZ = z;
    m_grabStart = WorldTimer::getMSTime();
    m_grabOnMeSince = 0;
    m_otDelayBossGuid.Clear(); // an off-tank waiting for threat: the boss needs it now
    m_otAttackFree = true;
    m_holdPosition = false;    // direct: the role spot stays remembered
    m_returningToHoldSpot = false;
    m_grabBossGuid = pBoss->GetObjectGuid();
    me->Attack(pBoss, true);
}

// 20b: a living, fighting, taunt-immune boss within 60 yd whose victim is a group member other than this bot.
Unit* PartyBotAI::FindTauntImmuneBossFighting() const
{
    Group* pGroup = me->GetGroup();
    if (!pGroup)
        return nullptr;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || pMember == me || !pMember->IsAlive() || !pMember->IsInMap(me))
            continue;
        for (auto const pAttacker : pMember->GetAttackers())
        {
            Creature const* pCreature = pAttacker->ToCreature();
            if (pCreature && pAttacker->GetVictim() == pMember && pAttacker->IsAlive() && IsBossTarget(pAttacker) &&
                pCreature->HasImmunityFlag(CREATURE_IMMUNITY_TAUNT) && IsValidHostileTarget(pAttacker) &&
                me->IsWithinDistInMap(pAttacker, 60.0f))
                return pAttacker;
        }
    }
    return nullptr;
}

// 20b: a fighting world boss within 100 yd attacks a slotted tank.
bool PartyBotAI::IsBossOnTankNear() const
{
    Creature const* pBoss = FindWorldBossNear(me, 100.0f);
    return pBoss && pBoss->IsInCombat() && pBoss->GetVictim() &&
        GetSlotOf(GetTankSlots(), pBoss->GetVictim()) != PB_TANK_SLOT_NONE &&
        pBoss->CanReachWithMeleeAutoAttack(pBoss->GetVictim());
}

// 20b (user 2026-11-14 09:45): non-tanks fighting a world boss use their threat drops - when the boss
// attacks them, or (Feint: whenever ready in melee reach; Fade, Feign Death) once their threat is 70%
// of the threat of whoever he attacks. Vanish and Ice Block only when he attacks them (Ice Block keeps
// the threat, it only saves the mage). Mages, warlocks, warriors, shamans and druids have no threat
// drop in 1.12 (Tranquil Air Totem covers groups without a tank).
bool PartyBotAI::UpdateThreatDrop()
{
    if (m_role == ROLE_TANK || !me->IsInCombat() || !me->IsAlive())
        return false;
    Creature* pBoss = FindWorldBossNear(me, 100.0f);
    if (!pBoss || !pBoss->IsInCombat() || !pBoss->CanHaveThreatList() || !pBoss->GetVictim())
        return false;
    Unit* pHolder = pBoss->GetVictim();
    bool const onMe = pHolder == me;
    float const myThreat = pBoss->GetThreatManager().getThreat(me);
    float const holderThreat = onMe ? myThreat : pBoss->GetThreatManager().getThreat(pHolder);
    bool const high = onMe || (holderThreat > 0.0f && myThreat >= 0.7f * holderThreat);
    if (!high && me->GetClass() != CLASS_ROGUE)
        return false;

    SpellEntry const* pDrop = nullptr;
    Unit* pTarget = me;
    switch (me->GetClass())
    {
        case CLASS_ROGUE:
            if (onMe && m_spells.rogue.pVanish && CanTryToCastSpell(me, m_spells.rogue.pVanish))
                pDrop = m_spells.rogue.pVanish;
            else if (m_spells.rogue.pFeint && me->CanReachWithMeleeAutoAttack(pBoss) && myThreat > 0.0f &&
                CanTryToCastSpell(pBoss, m_spells.rogue.pFeint))
            {
                pDrop = m_spells.rogue.pFeint;
                pTarget = pBoss;
            }
            break;
        case CLASS_PRIEST:
            if (m_spells.priest.pFade && CanTryToCastSpell(me, m_spells.priest.pFade))
                pDrop = m_spells.priest.pFade;
            break;
        case CLASS_HUNTER:
            if (m_spells.hunter.pFeignDeath && CanTryToCastSpell(me, m_spells.hunter.pFeignDeath))
                pDrop = m_spells.hunter.pFeignDeath;
            break;
        case CLASS_MAGE:
            if (onMe && m_spells.mage.pIceBlock && CanTryToCastSpell(me, m_spells.mage.pIceBlock))
                pDrop = m_spells.mage.pIceBlock;
            break;
        default:
            break;
    }
    if (!pDrop)
        return false;
    if (me->IsNonMeleeSpellCasted(false, false, true))
    {
        if (!onMe)
            return false; // finish the cast; the drop follows
        me->InterruptNonMeleeSpells(false);
    }
    if (DoCastSpell(pTarget, pDrop) != SPELL_CAST_OK)
        return false;
    if (me->GetClass() == CLASS_HUNTER && pDrop == m_spells.hunter.pFeignDeath) // m_spells is a per-class union
        m_threatFeignTime = WorldTimer::getMSTime();
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Threat] %s: %s (%s; threat %.0f, %s %.0f)", me->GetName(), pDrop->SpellName[0].c_str(),
        onMe ? "boss attacks me" : high ? "threat 70%+ of the boss target" : "on cooldown in reach", myThreat,
        pHolder->GetName(), holderThreat);
    return true;
}

// 20b (user 2026-11-14 09:45, 10:58): totems by the shaman's party (raid subgroup).
// Air: a slotted tank in the party -> Windfury, else Grace of Air; no tank -> Tranquil Air (-20% threat).
// Earth: a tank or melee damage dealer -> Strength of Earth; else Stoneskin. Never Earthbind/Tremor/
// Stoneclaw (no use on a raid boss). Water: any mana user -> Mana Spring, else Healing Stream (Mana Tide
// stays when the stock code drops it). Fire: none - only Flametongue / Frost Resistance are allowed (no
// damaging fire totems) and Flametongue overwrites Windfury and rogue poisons. A change is logged once.
SpellEntry const* PartyBotAI::ChooseTotem(TotemSlot slot) const
{
    bool tank = false, melee = false, mana = false;
    std::string party;
    if (Group* pGroup = me->GetGroup())
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (pMember->GetSubGroup() == me->GetSubGroup())
                {
                    PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI());
                    bool const isTank = GetSlotOf(GetTankSlots(), pMember) != PB_TANK_SLOT_NONE;
                    tank = tank || isTank;
                    melee = melee || isTank || (pAI ? pAI->m_role == ROLE_MELEE_DPS :
                        (pMember->GetClass() == CLASS_WARRIOR || pMember->GetClass() == CLASS_ROGUE));
                    mana = mana || pMember->GetPowerType() == POWER_MANA;
                }
    SpellEntry const* pAir = tank ? (m_spells.shaman.pWindfuryTotem ? m_spells.shaman.pWindfuryTotem : m_spells.shaman.pGraceOfAirTotem) :
        m_spells.shaman.pTranquilAirTotem;
    SpellEntry const* pEarth = (tank || melee) ? m_spells.shaman.pStrengthOfEarthTotem : m_spells.shaman.pStoneskinTotem;
    SpellEntry const* pWater = mana ? m_spells.shaman.pManaSpringTotem : m_spells.shaman.pHealingStreamTotem;
    if (!pWater)
        pWater = m_spells.shaman.pManaSpringTotem ? m_spells.shaman.pManaSpringTotem : m_spells.shaman.pHealingStreamTotem;

    std::string const choice = std::string(pAir ? pAir->SpellName[0] : "no air") + ", " + (pEarth ? pEarth->SpellName[0] : "no earth") +
        ", " + (pWater ? pWater->SpellName[0] : "no water") + ", no fire";
    if (choice != m_totemChoiceLogged)
    {
        m_totemChoiceLogged = choice;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Totem] %s: party %u (tank %s, melee %s, mana users %s): %s", me->GetName(),
            uint32(me->GetSubGroup()) + 1, tank ? "yes" : "no", melee ? "yes" : "no", mana ? "yes" : "no", choice.c_str());
    }
    switch (slot)
    {
        case TOTEM_SLOT_AIR: return pAir;
        case TOTEM_SLOT_EARTH: return pEarth;
        case TOTEM_SLOT_WATER: return pWater;
        default: return nullptr;
    }
}

// 20b (user 2026-11-14 11:40): on world bosses the first living warlock bot of the raid (group order) keeps
// Curse of Shadow up, the second Curse of the Elements; the others keep their Curse of Agony. A dead
// warlock's curse moves to the next one in order.
SpellEntry const* PartyBotAI::GetAssignedBossCurse() const
{
    // 22: a boss profile may switch the boss curses off (the warlocks then keep their own curses).
    if (me->GetClass() != CLASS_WARLOCK || !me->GetGroup() || !GetBossCurses(m_leaderGuid))
        return nullptr;
    uint32 index = 0;
    for (GroupReference* itr = me->GetGroup()->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || pMember->GetClass() != CLASS_WARLOCK || !pMember->IsAlive() || !dynamic_cast<PartyBotAI*>(pMember->AI()))
            continue;
        if (pMember == me)
            break;
        ++index;
    }
    if (index == 0)
        return m_spells.warlock.pCurseofShadow;
    if (index == 1)
        return m_spells.warlock.pCurseoftheElements;
    return nullptr;
}

// 20b: the assigned curse goes on a fighting world boss once the pull wait is over (also while the threat
// cap holds this warlock back: a curse adds next to no threat), is cast again when it is missing (resisted,
// dispelled, expired) or has under 4 s left. Not during a pull wait or stopdps order. Out of range / sight:
// logged once per boss, retried every update.
bool PartyBotAI::UpdateBossCurse()
{
    if (me->GetClass() != CLASS_WARLOCK || !me->IsInCombat() || IsPullWaiting() || me->IsNonMeleeSpellCasted(false, false, true))
        return false;
    SpellEntry const* pCurse = GetAssignedBossCurse();
    if (!pCurse)
        return false;
    Creature* pBoss = FindWorldBossNear(me, 100.0f);
    if (!pBoss || !pBoss->IsInCombat() || !pBoss->GetVictim() || !IsValidHostileTarget(pBoss))
        return false;
    if (SpellAuraHolder const* pHolder = pBoss->GetSpellAuraHolder(pCurse->Id))
        if (pHolder->GetAuraDuration() > 4000)
            return false;
    if (!CanTryToCastSpell(pBoss, pCurse))
    {
        if (m_bossCurseLoggedGuid != pBoss->GetObjectGuid())
        {
            m_bossCurseLoggedGuid = pBoss->GetObjectGuid();
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Curse] %s: cannot cast %s on %s yet (%.1f yd, sight %s)", me->GetName(),
                pCurse->SpellName[0].c_str(), GetLogName(pBoss).c_str(), me->GetDistance(pBoss, SizeFactor::None),
                me->IsWithinLOSInMap(pBoss) ? "yes" : "no");
        }
        return false;
    }
    if (DoCastSpell(pBoss, pCurse) != SPELL_CAST_OK)
        return false;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Curse] %s: %s on %s", me->GetName(), pCurse->SpellName[0].c_str(), GetLogName(pBoss).c_str());
    return true;
}

// The threat cap's reference: the best slotted live tank that is not his current target (he goes to it when the
// holder's threat is halved), with no such tank the best tank at all; never above the tank he hits now. 0 = no tank threat.
float PartyBotAI::GetBossThreatReference(Creature* pBoss, std::string& refName) const
{
    PartyBotTankSlotMap const& slots = GetTankSlots();
    Unit const* pHolder = pBoss->GetVictim();
    float backup = 0.0f, anyTank = 0.0f;
    std::string backupName, anyName;
    for (auto const* pRef : pBoss->GetThreatManager().getThreatList())
    {
        Unit const* pUnit = me->GetMap()->GetUnit(pRef->getUnitGuid());
        if (!pUnit || !pUnit->IsAlive() || GetSlotOf(slots, pUnit) == PB_TANK_SLOT_NONE)
            continue;
        float const threat = pRef->getThreat();
        if (threat > anyTank)
        {
            anyTank = threat;
            anyName = pUnit->GetName();
        }
        if (pUnit != pHolder && threat > backup)
        {
            backup = threat;
            backupName = pUnit->GetName();
        }
    }
    // 26 (Razorgore 15:56: the main tank has 1,000,000 threat; while Conflagration holds him the boss is on an
    // off-tank and the damage dealers must stay under that off-tank too): never above the threat of the tank
    // the boss hits now.
    // 2026-11-17 (user Firemaw, plan line threat cap .. toptank: "Stop attacking at 90% of the top tank's threat"): the highest
    // tank threat on the boss.
    if (IsBossCapTopTank(m_leaderGuid))
    {
        refName = anyName;
        return anyTank;
    }
    // 2026-11-17 (user Chromaggus: "OT1 makes threat so he is always 2nd; DPS take it very slow"): plans with hidecast measure
    // against OT1 (alive, not the one he hits): damage dealers and OT2+ stay below it, so after Time Lapse he goes to OT1.
    // OT1 itself measures against the MT (alive): MT > OT1 > everyone else.
    if (!GetBossExtras(m_leaderGuid).hideCastSpells.empty() && GetSlotOf(slots, me) == PB_TANK_SLOT_OT1)
        for (auto const& slot : slots)
            if (slot.second == PB_TANK_SLOT_MT)
                if (Unit* pMt = me->GetMap()->GetUnit(slot.first))
                    if (pMt->IsAlive())
                    {
                        refName = pMt->GetName();
                        return std::max(1.0f, pBoss->GetThreatManager().getThreat(pMt));
                    }
    if (!GetBossExtras(m_leaderGuid).hideCastSpells.empty())
        for (auto const& slot : slots)
            if (slot.second == PB_TANK_SLOT_OT1 && slot.first != (pHolder ? pHolder->GetObjectGuid() : ObjectGuid()) && slot.first != me->GetObjectGuid())
                if (Unit* pOt1 = me->GetMap()->GetUnit(slot.first))
                    if (pOt1->IsAlive())
                    {
                        float const ot1 = pBoss->GetThreatManager().getThreat(pOt1);
                        if (ot1 > 0.0f)
                        {
                            refName = pOt1->GetName();
                            return ot1;
                        }
                    }
    float reference = backup > 0.0f ? backup : anyTank;
    refName = backup > 0.0f ? backupName : anyName;
    float const holderThreat = pHolder && GetSlotOf(slots, pHolder) != PB_TANK_SLOT_NONE ?
        pBoss->GetThreatManager().getThreat(const_cast<Unit*>(pHolder)) : 0.0f;
    // 28 stage 4 (Firemaw 13:57-14:00: after every Wing Buffet he turned to a damage dealer for a moment): no longer the
    // holder as reference when a swap taunt is ready; never above the backup tank, which he goes to when the holder's
    // threat is halved.
    if (holderThreat > 0.0f && holderThreat < reference)
    {
        reference = holderThreat;
        refName = pHolder->GetName();
    }
    return reference;
}

void PartyBotAI::EndThreatCap(char const* why)
{
    if (!m_threatCapped)
        return;
    m_threatCapped = false;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Threat] %s: attacks again (%s, held %.1f s)", me->GetName(), why,
        WorldTimer::getMSTimeDiffToNow(m_threatCapSince) / 1000.0f);
}

// 20b threat cap (.partybot threatcap): only damage dealers, only while a world boss (rank 3) fights.
// My threat on him (plus the damage still to come from my damage-over-time spells on him) against the
// best slotted tank that is not his current target (after Knock Away that tank should take him); with
// no such tank, the best tank at all. Stop at stop%, attack again at start% (gap: no one-spell stutter).
// An attack order on the boss and no tank threat at all (tanks dead) switch it off for this bot.
// Biggest single threat jump per boss and class (UpdateThreatCap margin); a boss's entries go when he leaves the fight.
static std::map<std::pair<ObjectGuid, uint8>, float> s_threatStepMax;

bool PartyBotAI::UpdateThreatCap()
{
    // 22: the leader's boss profile sets the mode (cap / offtank = only the hold while the boss is off a
    // tank / off); without a profile the global threat cap (threatcap.txt) applies.
    uint8 stopPct = 0, startPct = 0;
    PartyBotThreatMode const mode = GetBossThreatMode(m_leaderGuid, stopPct, startPct);
    // 2026-11-17 (user Chromaggus: OT1 always 2nd on threat): on hidecast plans OT2 and later stay below OT1 like damage dealers.
    uint8 const mySlot = m_role == ROLE_TANK ? GetSlotOf(GetTankSlots(), me) : uint8(PB_TANK_SLOT_NONE);
    // 19:31 (OT1 had 167% of the MT's threat, he stayed on OT1, OT1 never hid and was Time Lapsed): OT1 stays below the MT.
    bool const cappedTank = m_role == ROLE_TANK && mySlot >= PB_TANK_SLOT_OT1 && !GetBossExtras(m_leaderGuid).hideCastSpells.empty();
    if ((m_role != ROLE_MELEE_DPS && m_role != ROLE_RANGE_DPS && !cappedTank) || !me->IsInCombat() || mode == PB_THREAT_OFF)
    {
        EndThreatCap("cap off or not fighting");
        return false;
    }
    Creature* pBoss = FindWorldBossNear(me, 100.0f);
    if (!pBoss || !pBoss->IsInCombat() || !pBoss->CanHaveThreatList() || !pBoss->GetVictim())
    {
        m_aggroRunToMt = false;
        m_threatLastBoss.Clear();
        if (pBoss && !pBoss->IsInCombat())
            for (auto itr = s_threatStepMax.begin(); itr != s_threatStepMax.end();)
                itr = itr->first.first == pBoss->GetObjectGuid() ? s_threatStepMax.erase(itr) : std::next(itr);
        EndThreatCap("no boss fighting");
        return false;
    }
    if (m_orderedTargetGuid == pBoss->GetObjectGuid())
    {
        EndThreatCap("attack order on the boss");
        return false;
    }
    // 2026-11-18 (user: "OT1 took over after the MT died, went to spot mt and did not attack"; 11:32:19 it held back at 119% of
    // OT4 while he attacked it): a capped tank he attacks with no living MT tanks him at full threat (while the MT lives it stays
    // below it: he goes back to the MT at 110%).
    bool liveMt = false;
    for (auto const& slot : GetTankSlots())
        if (slot.second == PB_TANK_SLOT_MT)
            if (Unit const* pMt = me->GetMap()->GetUnit(slot.first))
                liveMt = pMt->IsAlive();
    if (cappedTank && pBoss->GetVictim() == me && !liveMt)
    {
        EndThreatCap("it tanks him");
        return false;
    }
    // 26: Razorgore while his eggs stand is possessed and fights adds (no tank): no hold in the egg phase.
    if (IsUntouchableRazorgore(pBoss))
    {
        EndThreatCap("Razorgore's eggs stand");
        return false;
    }

    float myThreat = pBoss->GetThreatManager().getThreat(me);
    for (Aura const* pAura : pBoss->GetAurasByType(SPELL_AURA_PERIODIC_DAMAGE))
        if (pAura->GetCasterGuid() == me->GetObjectGuid() && pAura->GetModifier()->periodictime > 0)
            myThreat += pAura->GetModifier()->m_amount * float(pAura->GetAuraDuration() / pAura->GetModifier()->periodictime);

    PartyBotTankSlotMap const& slots = GetTankSlots();
    Unit const* pHolder = pBoss->GetVictim();
    std::string refName;
    float const reference = GetBossThreatReference(pBoss, refName);
    bool const capOn = mode == PB_THREAT_CAP;
    if (capOn && reference <= 0.0f)
    {
        EndThreatCap("no tank threat on the boss");
        return false;
    }
    // Offtank mode: the hold below needs a live slotted tank in the group (else nobody would ever take him).
    if (!capOn)
    {
        bool tankAlive = false;
        if (Group* pGroup = me->GetGroup())
            for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr && !tankAlive; itr = itr->next())
                if (Player* pMember = itr->getSource())
                    tankAlive = pMember->IsAlive() && pMember->IsInMap(me) && GetSlotOf(slots, pMember) != PB_TANK_SLOT_NONE;
        if (!tankAlive)
        {
            EndThreatCap("no live tank");
            return false;
        }
    }
    // 26 (kill 22:36: warlocks went from under 90% to 126% of the off-tank with one Shadow Bolt; Razorgore turned on
    // warlocks 4 times while Conflagration held the main tank): one more big hit (PB_THREAT_CAP_HIT) counts in advance.
    // 2026-11-17 21:3x (Chromaggus 21:19: one Shadow Bolt into his Shimmer weakness (+1100%) took a warlock from under the cap
    // to 6461 = 220% of OT1; Time Lapse sent him to it): the margin is the biggest single jump any bot of this class made
    // on this boss so far (at least PB_THREAT_CAP_HIT).
    float const rawThreat = pBoss->GetThreatManager().getThreat(me);
    float& classStep = s_threatStepMax[std::make_pair(pBoss->GetObjectGuid(), uint8(me->GetClass()))];
    if (m_threatLastBoss == pBoss->GetObjectGuid() && rawThreat - m_threatLast > classStep)
    {
        classStep = rawThreat - m_threatLast;
        if (classStep > PB_THREAT_CAP_HIT)
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Threat] %s: one hit gave %.0f threat on %s: the cap now keeps that much room for its class",
                me->GetName(), classStep, GetLogName(pBoss).c_str());
    }
    m_threatLastBoss = pBoss->GetObjectGuid();
    m_threatLast = rawThreat;
    float const pct = reference > 0.0f ? (myThreat + std::max(PB_THREAT_CAP_HIT, classStep)) * 100.0f / reference : 0.0f;
    // 20b (user 2026-11-14 10:58): while the boss is not on a tank, or a tank is still bringing him back
    // (not in his melee reach), every damage dealer holds, whatever its threat (10:50 test: DPS kept
    // hitting while the boss killed the ranged and the tanks ran him back).
    bool bossLoose = GetSlotOf(slots, pHolder) == PB_TANK_SLOT_NONE || !pBoss->CanReachWithMeleeAutoAttack(pHolder);
    // 2026-11-17 (user Chromaggus: "DPS pause during Time Lapse until the MT has him back"): on hidecast plans damage dealers
    // also hold while a live MT is not the one he attacks.
    if (!bossLoose && !GetBossExtras(m_leaderGuid).hideCastSpells.empty())
        for (auto const& slot : slots)
            if (slot.second == PB_TANK_SLOT_MT && pHolder && slot.first != pHolder->GetObjectGuid())
                if (Unit const* pMt = me->GetMap()->GetUnit(slot.first))
                    if (pMt->IsAlive())
                        bossLoose = true;

    // 23 (user 2026-11-15, Vael 11:26: a fury warrior kept the boss 7 s in the melee group and got the
    // tank bomb there): a melee damage dealer the boss attacks runs to the mt spot at once (the tanks take
    // him back there) and walks back to its own spot once a tank has him.
    if (m_role == ROLE_MELEE_DPS)
    {
        if (pHolder == me && !m_aggroRunToMt)
        {
            std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
            auto const mt = std::find_if(spots.begin(), spots.end(), [](PartyBotSpot const& s) { return s.name == "mt"; });
            if (mt != spots.end())
            {
                std::string const ownSpot = m_roleSpotName;
                OrderHoldSpot(me->GetMapId(), mt->x, mt->y, mt->z);
                m_roleSpotName = ownSpot;
                m_aggroRunToMt = true;
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Threat] %s: has the aggro of %s, runs to spot mt (%.1f yd)", me->GetName(),
                    GetLogName(pBoss).c_str(), me->GetDistance(mt->x, mt->y, mt->z, SizeFactor::None));
            }
        }
        else if (m_aggroRunToMt && pHolder != me)
        {
            m_aggroRunToMt = false;
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Threat] %s: aggro lost (%s has %s), back to its own spot", me->GetName(),
                pHolder->GetName(), GetLogName(pBoss).c_str());
            GoToRoleSpot();
        }
    }

    if (!m_threatCapped && ((capOn && pct >= stopPct) || bossLoose))
    {
        m_threatCapped = true;
        m_threatCapSince = WorldTimer::getMSTime();
        if (bossLoose && (!capOn || pct < stopPct))
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Threat] %s: holds back, %s is on %s (%s)", me->GetName(), GetLogName(pBoss).c_str(),
                pHolder->GetName(), GetSlotOf(slots, pHolder) == PB_TANK_SLOT_NONE ? "not a tank" : "tank not in melee yet");
        else
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Threat] %s: holds back on %s: threat %.0f = %.0f%% of %s (%.0f; boss on %s)",
                me->GetName(), GetLogName(pBoss).c_str(), myThreat, pct, refName.c_str(), reference, pHolder->GetName());
    }
    // 2026-11-17: start == stop (user: "Resume below"): attack again under stop%.
    else if (m_threatCapped && (!capOn || (startPct < stopPct ? pct <= startPct : pct < stopPct)) && !bossLoose)
    {
        char why[128];
        if (capOn)
            snprintf(why, sizeof(why), "threat %.0f = %.0f%% of %s", myThreat, pct, refName.c_str());
        else
            snprintf(why, sizeof(why), "%s has the boss in melee", pHolder->GetName());
        EndThreatCap(why);
    }
    if (!m_threatCapped)
        return false;

    // Holding back: no swings, no auto shot / wand, no cast running on the boss.
    if (me->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
        me->InterruptSpell(CURRENT_AUTOREPEAT_SPELL, true);
    if (Spell* pSpell = me->GetCurrentSpell(CURRENT_GENERIC_SPELL))
        if (pSpell->m_targets.getUnitTarget() == pBoss)
        {
            me->InterruptSpell(CURRENT_GENERIC_SPELL, true);
            ++m_fight.cancels;
        }
    if (Spell* pSpell = me->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
        if (pSpell->m_targets.getUnitTarget() == pBoss || !pSpell->m_spellInfo->IsPositiveSpell())
        {
            me->InterruptSpell(CURRENT_CHANNELED_SPELL, true);
            ++m_fight.cancels;
        }
    if (me->GetVictim())
        me->AttackStop(true);
    if (Pet* pPet = me->GetPet())
        if (pPet->GetVictim() == pBoss)
            pPet->AttackStop(true);
    return true;
}

// 20b: the camper of a device died: the nearest living rogue bot of the group takes the device over.
void PartyBotAI::HandOverCamp(ObjectGuid deviceGuid, uint32 dbGuid)
{
    // 11:20 test: a silent early return here left trap 3 without a camper. The dead camper lies at the
    // device, so its position is used when the device object is not found; every outcome is logged.
    Group* pGroup = me->GetGroup();
    if (!pGroup)
        if (Player* pLeader = ObjectAccessor::FindPlayer(m_leaderGuid))
            pGroup = pLeader->GetGroup();
    if (!pGroup)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: died camping %u, no group found: nobody takes it over", me->GetName(), dbGuid);
        return;
    }
    WorldObject const* pGo = me->GetMap()->GetGameObject(deviceGuid);
    if (!pGo)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: device %u object not found, hands over by own position", me->GetName(), dbGuid);
        pGo = me;
    }
    PartyBotAI* pBest = nullptr;
    Player* pBestPlayer = nullptr;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || pMember == me || !pMember->IsAlive() || !pMember->IsInMap(me) || pMember->GetClass() != CLASS_ROGUE)
            continue;
        PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI());
        if (!pAI || pAI->IsCamping() || pAI->HasDeviceJob())
            continue;
        if (!pBestPlayer || pMember->GetDistance(pGo, SizeFactor::None) < pBestPlayer->GetDistance(pGo, SizeFactor::None))
        {
            pBest = pAI;
            pBestPlayer = pMember;
        }
    }
    if (!pBest)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: died camping %u, no living rogue bot to take it over", me->GetName(), dbGuid);
        return;
    }
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: takes over camping device %u from %s (died, %.1f yd away)",
        pBestPlayer->GetName(), dbGuid, me->GetName(), pBestPlayer->GetDistance(pGo, SizeFactor::None));
    pBest->SetCampDevice(deviceGuid, dbGuid);
    pBest->m_campReported = true; // no sweep part to report
}

void PartyBotAI::EndSpotGrab(char const* why, bool backToSpot)
{
    if (m_grabBossGuid.IsEmpty())
        return;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: grab ends (%s, +%.1f s)%s", me->GetName(), why,
        WorldTimer::getMSTimeDiffToNow(m_grabStart) / 1000.0f, backToSpot ? (", back to spot " + m_grabSpotName).c_str() : "");
    m_grabBossGuid.Clear();
    if (backToSpot)
    {
        m_holdPosition = true; // direct: keeps the role spot (SetHoldPosition would clear it)
        m_holdMapId = me->GetMapId();
        m_holdX = m_grabSpotX; m_holdY = m_grabSpotY; m_holdZ = m_grabSpotZ;
        m_roleSpotName = m_grabSpotName;
        m_returningToHoldSpot = false;
    }
}

void PartyBotAI::StartOffTankDelay(Unit* pBoss, bool walkNow)
{
    SetFollowMode(PB_FOLLOW_LOOSE);
    SetHoldPosition(true); // clears the delay state; set below
    m_otDelayBossGuid = pBoss->GetObjectGuid();
    m_otDelayStart = WorldTimer::getMSTime();
    m_otDelayOnTankSince = 0;
    m_otWalked = false;
    m_otAttackFree = false;
    if (me->GetVictim())
        me->AttackStop(true);
    int32 const otWait = GetBossOtWait(m_leaderGuid);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: off-tank holds until %s is pulled, then walks to its spot; attacks once he is on the main tank for %.0f s%s",
        me->GetName(), GetLogName(pBoss).c_str(), otWait < 0 ? PB_OT_THREAT_DELAY / 1000.0f : float(otWait),
        otWait < 0 ? " (or the tank has 1.5x threat)" : " (profile otwait)");
    if (!walkNow)
        return;
    // 23 hostile pull: the boss is not hostile yet, so the off-tank takes its slot spot now. GoToRoleSpot
    // clears the job (SetHoldPosition), so it is put back; the attack wait still starts when he fights
    // (UpdateOffTankDelay walks again then: already there).
    uint32 const start = m_otDelayStart;
    GoToRoleSpot();
    m_otDelayBossGuid = pBoss->GetObjectGuid();
    m_otDelayStart = start;
    m_otDelayOnTankSince = 0;
    m_otWalked = false;
    m_otAttackFree = false;
}

// Off-tank on a tank pull: no attacks (stands on its spot) until the boss has been in melee of
// another tank for PB_OT_THREAT_DELAY, unless something attacks the off-tank first.
bool PartyBotAI::UpdateOffTankDelay()
{
    if (m_otDelayBossGuid.IsEmpty())
        return false;
    Unit* pBoss = me->GetMap()->GetUnit(m_otDelayBossGuid);
    if (!pBoss || !pBoss->IsAlive())
    {
        if (m_roleSpotName.empty())
            ReleaseOffTankHold("boss gone"); // still holding where it stood
        else
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: off-tank job ends (boss gone)", me->GetName());
            m_otDelayBossGuid.Clear();
        }
        return false;
    }

    // Boss pulled (fighting): walk to the slot spot now (also when the attack wait already ended, e.g.
    // a whelp hit the off-tank). GoToRoleSpot replaces the hold and clears the job state, so it is put
    // back afterwards; no saved spot = follow as before.
    // 2026-11-17 (user Chromaggus: "when Chromaggus attacks the MT on spot mt, OT1 walks to the OT1 spot"): on a lever plan the
    // off-tanks stay hidden until then.
    if (!m_otWalked && pBoss->IsInCombat() && (!GetBossExtras(m_leaderGuid).leverEntry || IsBossOnMtSpot(pBoss)))
    {
        ObjectGuid const bossGuid = m_otDelayBossGuid;
        uint32 const start = m_otDelayStart;
        bool const attackFree = m_otAttackFree;
        GoToRoleSpot();
        if (m_roleSpotName.empty())
            SetHoldPosition(false);
        m_otWalked = true;
        if (attackFree)
            return false; // job done
        m_otDelayBossGuid = bossGuid;
        // 22: the timeout counts from the pull (the user as main tank may pull long after the order).
        m_otDelayStart = WorldTimer::getMSTime();
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: %s pulled (+%.1f s after the order), walks to its spot", me->GetName(),
            GetLogName(pBoss).c_str(), WorldTimer::getMSTimeDiffToNow(start) / 1000.0f);
        m_otDelayOnTankSince = 0;
        return true; // walking (ReturnToHoldSpot) next update
    }
    // Attack wait over, still holding until the pull: role duty (fights what reaches it).
    if (m_otAttackFree)
        return false;

    std::string end;
    if (!me->GetAttackers().empty())
        end = std::string("attacked by ") + GetLogName(*me->GetAttackers().begin());
    else if (m_pullWaitUntilMtSpot)
    {
        // 2026-11-17 (plan line pull tank onspot): no timer, no threat lead; starts once the boss attacks the MT on spot mt.
        if (pBoss->IsInCombat() && IsBossOnMtSpot(pBoss))
            end = "boss on the MT on spot mt";
    }
    else if (m_otWalked && WorldTimer::getMSTimeDiffToNow(m_otDelayStart) > PB_OT_DELAY_TIMEOUT)
        end = "timeout, boss never stayed on another tank";
    else
    {
        Unit const* pVictim = pBoss->GetVictim();
        // 20b (user 2026-11-14 09:45): start as soon as the tank holding him has enough threat
        // (09:36 test: the 3 s in melee only came 20 s after the pull, after the walk back).
        float holderThreat = 0.0f, othersMax = pBoss->GetLevel() * PB_TANK_THREAT_FLOOR;
        if (pVictim && pBoss->CanHaveThreatList() && GetSlotOf(GetTankSlots(), pVictim) != PB_TANK_SLOT_NONE)
            for (auto const* pRef : pBoss->GetThreatManager().getThreatList())
            {
                if (pRef->getUnitGuid() == pVictim->GetObjectGuid())
                    holderThreat = pRef->getThreat();
                else
                    othersMax = std::max(othersMax, pRef->getThreat());
            }
        // 23: a profile otwait is exact (the user tries timings): no early start on the threat lead.
        int32 const otWait = GetBossOtWait(m_leaderGuid);
        uint32 const waitMs = otWait < 0 ? PB_OT_THREAT_DELAY : uint32(otWait) * IN_MILLISECONDS;
        if (otWait < 0 && pVictim && pVictim != me && holderThreat >= PB_GRAB_THREAT_LEAD * othersMax)
        {
            char buffer[128];
            snprintf(buffer, sizeof(buffer), "%s has %.1fx threat", pVictim->GetName(), holderThreat / othersMax);
            end = buffer;
        }
        else if (pVictim && pVictim != me && pBoss->CanReachWithMeleeAutoAttack(pVictim))
        {
            if (!m_otDelayOnTankSince)
                m_otDelayOnTankSince = WorldTimer::getMSTime();
            else if (WorldTimer::getMSTimeDiffToNow(m_otDelayOnTankSince) >= waitMs)
                end = std::string("boss on ") + pVictim->GetName() + " for " + std::to_string(waitMs / 1000) + " s";
        }
        else
            m_otDelayOnTankSince = 0;
    }
    if (!end.empty())
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: off-tank starts (%s, +%.1f s)%s", me->GetName(), end.c_str(),
            WorldTimer::getMSTimeDiffToNow(m_otDelayStart) / 1000.0f, m_otWalked ? "" : ", walks to its spot once the boss is pulled");
        m_otAttackFree = true;
        m_pullWaitUntilMtSpot = false;
        if (m_otWalked)
            m_otDelayBossGuid.Clear();
        return false;
    }
    if (me->GetVictim())
        me->AttackStop(true);
    // 23 (user 2026-11-14): holding for the pull with no fight yet: eat/drink there; stand up once
    // the boss or this bot fights.
    if (!pBoss->IsInCombat() && !me->IsInCombat() && !me->IsMoving())
        DrinkAndEat();
    else if (IsEating(me) || IsDrinking(me))
    {
        StopEatingDrinking(me);
        if (me->GetStandState() != UNIT_STAND_STATE_STAND)
            me->SetStandState(UNIT_STAND_STATE_STAND);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Brain] %s: stops eating/drinking, the fight starts (off-tank hold)", me->GetName());
    }
    return true;
}

// 23 (Vael test 23:49): an off-tank on a boss another tank holds stops attacking at PB_OT_HOLD_HIGH of the
// holder's threat and attacks again below PB_OT_HOLD_LOW (with Essence of the Red the off-tanks out-threatened
// the main tank at 13 s; the boss turned and Breath + chained Cleave killed the melee). Not while the holder
// is bombed (Burning Adrenaline): then the off-tanks build all they can to take over when he dies.
bool PartyBotAI::UpdateOffTankThreatHold()
{
    if (m_role != ROLE_TANK)
        return false;
    Unit* pBoss = !m_otThreatHoldGuid.IsEmpty() ? me->GetMap()->GetUnit(m_otThreatHoldGuid) : me->GetVictim();
    Unit* pHolder = pBoss && pBoss->IsAlive() && pBoss->IsInCombat() && pBoss->CanHaveThreatList() && IsBossTarget(pBoss) ?
        pBoss->GetVictim() : nullptr;
    char const* release = nullptr;
    float myThreat = 0.0f, holderThreat = 0.0f;
    if (!pHolder || pHolder == me || GetSlotOf(GetTankSlots(), pHolder) == PB_TANK_SLOT_NONE)
        release = "boss not held by another tank";
    else if (IsDoomedToDie(pHolder))
        release = "the holding tank is bombed";
    else
    {
        myThreat = pBoss->GetThreatManager().getThreat(me);
        holderThreat = pBoss->GetThreatManager().getThreat(pHolder);
        if (m_otThreatHoldGuid.IsEmpty() && myThreat < PB_OT_HOLD_HIGH * holderThreat)
            return false;
        if (!m_otThreatHoldGuid.IsEmpty() && myThreat < PB_OT_HOLD_LOW * holderThreat)
            release = "threat low enough again";
    }
    if (release)
    {
        if (!m_otThreatHoldGuid.IsEmpty())
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: attacks again (%s)", me->GetName(), release);
        m_otThreatHoldGuid.Clear();
        return false;
    }
    if (m_otThreatHoldGuid.IsEmpty())
    {
        m_otThreatHoldGuid = pBoss->GetObjectGuid();
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: holds back on %s (threat %.0f = %.0f%% of %s's)", me->GetName(),
            GetLogName(pBoss).c_str(), myThreat, holderThreat > 0.0f ? 100.0f * myThreat / holderThreat : 0.0f, pHolder->GetName());
    }
    if (me->GetVictim())
        me->AttackStop(true);
    return true;
}

// 23 (user 2026-11-14): a bot standing on its spot with a boss profile active and no target turns to
// face the boss (it arrived facing the way it walked: the main tank showed Vael its back).
void PartyBotAI::FaceBossOnSpot()
{
    if (!m_holdPosition || me->GetVictim() || me->IsMoving() || !HasActiveBossProfile(m_leaderGuid))
        return;
    Creature* pBoss = !m_faceBossGuid.IsEmpty() ? me->GetMap()->GetCreature(m_faceBossGuid) : nullptr;
    if (!pBoss || !pBoss->IsAlive())
    {
        m_faceBossGuid.Clear();
        PartyBotBossProfile profile;
        if (!GetActiveBossProfile(m_leaderGuid, profile) ||
            !(pBoss = me->FindNearestCreature(profile.entry, 150.0f, true)))
            return;
        m_faceBossGuid = pBoss->GetObjectGuid();
    }
    if (!me->HasInArc(pBoss, M_PI_F / 6))
        me->SetFacingToObject(pBoss);
}

// 23 (user 2026-11-15, Vael kill 01:15): tank healer = heals the tank the boss is hitting (below 95%);
// bomb healer = heals bombed players (they double their damage until the bomb kills them, user). Both fall
// back to normal (raid) healing when their target needs nothing.
// 2026-11-17 (user Chromaggus: "below 20%: healers focus the MT"; plan line lowhp <pct>): the boss below it.
bool PartyBotAI::IsBossLowHpFocus() const
{
    uint8 pct = 0;
    {
        std::lock_guard<std::mutex> lock(s_bossMutex);
        auto const itr = s_activeBoss.find(m_leaderGuid);
        pct = itr != s_activeBoss.end() ? itr->second.extras.lowHpPct : 0;
    }
    PartyBotPlanExtras const extras = GetBossExtras(m_leaderGuid);
    if (!pct && extras.healFocus.empty())
        return false;
    Creature* pBoss = FindWorldBossNear(me, 100.0f);
    if (!pBoss || !pBoss->IsInCombat())
        return false;
    if (pct && pBoss->GetHealthPercent() <= float(pct))
        return true;
    // 2026-11-17 (user Chromaggus: heavy healing on the MT during Frenzy, after Corrosive Acid; heal the OT during Time Lapse):
    // plan line healfocus <aura> ..: the boss, his target or the MT has one of them.
    Unit const* pVictim = pBoss->GetVictim();
    Unit const* pMt = nullptr;
    for (auto const& slot : GetTankSlots())
        if (slot.second == PB_TANK_SLOT_MT)
            pMt = me->GetMap()->GetUnit(slot.first);
    for (uint32 aura : extras.healFocus)
        if (pBoss->HasAura(aura) || (pVictim && pVictim->HasAura(aura)) || (pMt && pMt->HasAura(aura)))
            return true;
    return false;
}

// 2026-11-17 plan line healfirst <aura> <pct>: the group member with the aura below <pct> health (lowest first), in reach and sight.
bool PartyBotAI::UpdateHealFirst()
{
    if (HealHoldAtPull())
        return false;
    PartyBotPlanExtras const extras = GetBossExtras(m_leaderGuid);
    Group* pGroup = me->GetGroup();
    if (!extras.healFirstAura || !pGroup || me->IsNonMeleeSpellCasted(false))
        return false;
    Player* pBest = nullptr;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        if (Player* pMember = itr->getSource())
            if (pMember->IsAlive() && pMember->IsInMap(me) && pMember->HasAura(extras.healFirstAura) &&
                pMember->GetHealthPercent() < float(extras.healFirstPct) && me->IsWithinDist(pMember, HEAL_TARGET_RANGE) &&
                me->IsWithinLOSInMap(pMember) && IsHealTargetAllowed(pMember) &&
                (!pBest || pMember->GetHealthPercent() < pBest->GetHealthPercent()))
                pBest = pMember;
    if (!pBest || !CastMainHeal(pBest, GetHealNeed(pBest)))
        return false;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Heal] %s: %s first (%.0f%%, has the healfirst aura)", me->GetName(), pBest->GetName(),
        pBest->GetHealthPercent());
    return true;
}

// 2026-11-17 (user Chromaggus: "MT healers: priest1, priest2, shaman1, shaman2; OT1 + backup healers: priest3, druid1"; plan line
// healjob): an assigned healer heals its tank first (below 95%, in reach and sight).
bool PartyBotAI::UpdateAssignedHeal()
{
    if (HealHoldAtPull())
        return false;
    PartyBotPlanExtras const extras = GetBossExtras(m_leaderGuid);
    if (extras.healJobs.empty() || me->IsNonMeleeSpellCasted(false))
        return false;
    std::string const number = GetNumberName(), classNumber = GetClassNumberName();
    for (auto const& job : extras.healJobs)
    {
        if (std::find(job.second.begin(), job.second.end(), number) == job.second.end() &&
            std::find(job.second.begin(), job.second.end(), classNumber) == job.second.end())
            continue;
        Player* pTank = nullptr;
        for (auto const& slot : GetTankSlots())
        {
            std::string name = GetTankSlotName(slot.second);
            std::transform(name.begin(), name.end(), name.begin(), ::tolower);
            if (name == job.first)
                pTank = me->GetMap()->GetPlayer(slot.first);
        }
        if (!pTank || !pTank->IsAlive() || pTank->GetHealthPercent() >= 95.0f || !me->IsWithinDist(pTank, HEAL_TARGET_RANGE) ||
            !me->IsWithinLOSInMap(pTank))
            return false;
        return CastMainHeal(pTank, GetHealNeed(pTank));
    }
    return false;
}

bool PartyBotAI::UpdateHealJob()
{
    if (HealHoldAtPull())
        return false;
    // 2026-11-17 (plan line lowhp): below it every healer has the tank job (the boss's target first).
    bool const lowFocus = m_role == ROLE_HEALER && IsBossLowHpFocus();
    if (lowFocus != m_lowHpFocusLogged)
    {
        m_lowHpFocusLogged = lowFocus;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Heal] %s: %s", me->GetName(), lowFocus ? "boss below the lowhp line: heals his target first" :
            "lowhp focus over");
    }
    if (m_role == ROLE_HEALER && !lowFocus && UpdateAssignedHeal())
        return true;
    if (m_role != ROLE_HEALER || (m_healJob != PB_HEAL_JOB_TANK && m_healJob != PB_HEAL_JOB_BOMB && !lowFocus) ||
        !HasActiveBossProfile(m_leaderGuid))
        return false;
    if (m_healJob == PB_HEAL_JOB_TANK || lowFocus)
    {
        Creature* pBoss = !m_healJobBossGuid.IsEmpty() ? me->GetMap()->GetCreature(m_healJobBossGuid) : nullptr;
        if (!pBoss || !pBoss->IsAlive())
        {
            m_healJobBossGuid.Clear();
            PartyBotBossProfile profile;
            if (!GetActiveBossProfile(m_leaderGuid, profile) || !(pBoss = me->FindNearestCreature(profile.entry, 100.0f, true)))
                return false;
            m_healJobBossGuid = pBoss->GetObjectGuid();
        }
        Unit* pTank = pBoss->IsInCombat() ? pBoss->GetVictim() : nullptr;
        if (!pTank || !pTank->IsPlayer() || !pTank->IsAlive() || pTank->GetHealthPercent() >= 95.0f ||
            !me->IsWithinDist(pTank, HEAL_TARGET_RANGE) || !me->IsWithinLOSInMap(pTank))
            return false;
        return CastMainHeal(pTank, GetHealNeed(pTank)); // 27: main heal by need
    }
    Player* pBombed = nullptr;
    if (Group* pGroup = me->GetGroup())
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (pMember->IsAlive() && IsDoomedToDie(pMember) && pMember->GetHealthPercent() < 100.0f &&
                    me->IsWithinDist(pMember, HEAL_TARGET_RANGE) && me->IsWithinLOSInMap(pMember) &&
                    (!pBombed || pMember->GetHealthPercent() < pBombed->GetHealthPercent()))
                    pBombed = pMember;
    if (!pBombed)
        return false;
    if (CastHealOverTime(pBombed, INT32_MAX)) // 27: own-kind HoT / main heal by need
        return true;
    return pBombed->GetHealthPercent() < 90.0f && CastMainHeal(pBombed, GetHealNeed(pBombed));
}

// 26 (user 2026-11-15 Razorgore: "the tank stands inside the raid with the dragonspawn, 10 cleaves per 4 s on the
// raid"): a non-boss enemy faces the tank it hits and cleaves its front. A tank holding one in melee reach steps
// around it to the side away from the ranged/healers standing in its front (within PB_CLEAVE_RANGE, PB_CLEAVE_CONE),
// so the enemy turns its back to them; a melee damage dealer in the front of an enemy that hits someone else steps
// behind it. Same distance from the enemy (melee reach kept), same floor, enemy in sight; one step per
// PB_CLEAVE_MOVE_MS. Bosses keep their own rules (spots). Off while a boss plan is on (2026-11-17 only saved spots).
void PartyBotAI::UpdateCleavePosition()
{
    if ((m_role != ROLE_TANK && m_role != ROLE_MELEE_DPS) || !me->IsInCombat() || me->IsMoving() ||
        me->IsNonMeleeSpellCasted(false, false, true) || HasActiveBossProfile(m_leaderGuid))
        return;
    Unit* pVictim = me->GetVictim();
    if (!pVictim || !pVictim->IsAlive() || IsBossTarget(pVictim) || !me->CanReachWithMeleeAutoAttack(pVictim) ||
        !pVictim->GetVictim())
        return;
    if (m_cleaveMoveTime && WorldTimer::getMSTimeDiffToNow(m_cleaveMoveTime) < PB_CLEAVE_MOVE_MS)
        return;
    float const vx = pVictim->GetPositionX(), vy = pVictim->GetPositionY();
    float const facing = pVictim->GetOrientation();
    auto const inFront = [&](WorldObject const* pObj)
    {
        return std::fabs(std::remainder(pVictim->GetAngle(pObj) - facing, 2.0f * M_PI_F)) <= PB_CLEAVE_CONE;
    };
    float angle;
    char const* why;
    if (m_role == ROLE_TANK)
    {
        if (pVictim->GetVictim() != me)
            return;
        float sx = 0.0f, sy = 0.0f;
        uint32 count = 0;
        if (Group* pGroup = me->GetGroup())
            for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
                if (Player* pMember = itr->getSource())
                    if (pMember != me && pMember->IsAlive() && pMember->IsInMap(me))
                        if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                            if ((pAI->m_role == ROLE_HEALER || pAI->m_role == ROLE_RANGE_DPS) &&
                                pVictim->GetDistance2d(pMember) <= PB_CLEAVE_RANGE && inFront(pMember))
                            {
                                sx += pMember->GetPositionX();
                                sy += pMember->GetPositionY();
                                ++count;
                            }
        if (!count)
            return;
        angle = std::atan2(vy - sy / count, vx - sx / count); // from their middle through the enemy, beyond it
        why = "ranged/healers in its front";
    }
    else
    {
        if (pVictim->GetVictim() == me || !inFront(me))
            return;
        angle = facing + M_PI_F; // behind it
        why = "melee in its front";
    }
    float const radius = std::max(1.0f, std::min(me->GetDistance2d(vx, vy),
        me->GetCombatReachToTarget(pVictim, false, 0.0f, true) - PB_MELEE_STEP_IN_MARGIN));
    float const x = vx + radius * std::cos(angle), y = vy + radius * std::sin(angle);
    float z = me->GetPositionZ();
    me->UpdateAllowedPositionZ(x, y, z);
    m_cleaveMoveTime = WorldTimer::getMSTime();
    if (std::fabs(z - me->GetPositionZ()) > 3.0f || !pVictim->IsWithinLOS(x, y, z))
        return;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Move] %s: %s faces %s, %s: steps %.1f yd around it", me->GetName(),
        GetLogName(pVictim).c_str(), pVictim->GetVictim()->GetName(), why, me->GetDistance2d(x, y));
    me->GetMotionMaster()->MovePoint(0, x, y, z, MOVE_PATHFINDING | MOVE_RUN_MODE);
}

// Melee on its role spot: a target near the spot (PB_MELEE_LEASH) but out of melee reach is
// chased; once it leaves that area ReturnToHoldSpot walks the bot back.
void PartyBotAI::UpdateMeleeLeash()
{
    if (!IsLeashTargetNear())
        return;
    Unit* pVictim = me->GetVictim();
    if (me->CanReachWithMeleeAutoAttack(pVictim) ||
       (me->IsMoving() && me->GetMotionMaster()->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE))
        return;
    // 23a: step straight in from the own place toward the target, only just into melee reach (no chase
    // around it: behind a dragon is his tail). A moving target gets a new point once this one is reached.
    float const reach = std::max(1.0f, me->GetCombatReachToTarget(pVictim, false, 0.0f, true) - PB_MELEE_STEP_IN_MARGIN);
    float const angle = pVictim->GetAngle(m_holdX, m_holdY);
    float const x = pVictim->GetPositionX() + reach * std::cos(angle);
    float const y = pVictim->GetPositionY() + reach * std::sin(angle);
    float z = me->GetMap()->GetHeight(x, y, pVictim->GetPositionZ() + 3.0f);
    if (z <= INVALID_HEIGHT)
        z = pVictim->GetPositionZ();
    if (std::fabs(z - m_holdZ) > 3.0f)
        return; // 25: never step out to another floor (balcony)
    me->GetMotionMaster()->MovePoint(0, x, y, z, MOVE_PATHFINDING | MOVE_RUN_MODE);
    if (!m_leashSteppedOut)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: steps in from spot %s toward %s to reach him (%.1f yd from the spot, stands %.1f yd from him)",
            me->GetName(), m_roleSpotName.c_str(), GetLogName(pVictim).c_str(),
            pVictim->GetDistance(m_holdX, m_holdY, m_holdZ, SizeFactor::None), reach);
        m_leashSteppedOut = true;
    }
}

// 23 Vaelastrasz Burning Adrenaline: a bombed bot that nothing is attacking (the bombed main tank holds
// the boss and stays) walks to the saved spot "bomb" and holds it, still casting from there, so the
// explosion (10 yd) hits nobody else. One bomb spot only (user 2026-11-15: bomb2 removed). No bomb spot:
// stays (logged once).
void PartyBotAI::UpdateBombWalk()
{
    if (!me->IsAlive() || !IsDoomedToDie(me) || m_roleSpotName == PB_BOMB_SPOT)
        return;
    for (Unit const* pAttacker : me->GetAttackers())
        if (pAttacker->GetVictim() == me)
            return;
    std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
    PartyBotSpot const* pBomb = FindSpot(spots, PB_BOMB_SPOT);
    if (!pBomb)
    {
        if (!m_bombSpotMissingLogged)
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: Burning Adrenaline, but no spot \"bomb\" saved: stays", me->GetName());
        m_bombSpotMissingLogged = true;
        return;
    }
    OrderHoldSpot(me->GetMapId(), pBomb->x, pBomb->y, pBomb->z);
    m_roleSpotName = pBomb->name;
    m_roleSpotLeash = false;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: Burning Adrenaline: walks to spot bomb (%.1f yd), fights from there",
        me->GetName(), me->GetDistance(pBomb->x, pBomb->y, pBomb->z, SizeFactor::None));
}

// Walks to x y z (point movement, started once); true when within reached yd.
static bool WalkToPoint(Player* pBot, float x, float y, float z, float reached = PB_SPOTPULL_REACHED)
{
    if (pBot->GetDistance(x, y, z, SizeFactor::None) <= reached)
    {
        if (pBot->IsMoving())
        {
            pBot->StopMoving();
            pBot->GetMotionMaster()->Clear(false, true);
            pBot->GetMotionMaster()->MoveIdle();
        }
        return true;
    }
    if (!pBot->IsMoving() || pBot->GetMotionMaster()->GetCurrentMovementGeneratorType() != POINT_MOTION_TYPE)
        pBot->GetMotionMaster()->MovePoint(0, x, y, z, MOVE_PATHFINDING | MOVE_RUN_MODE);
    return false;
}

#define PB_HIDE_SPOT "hide"          // 27: out of the boss's sight (.partybot spot save hide)
#define PB_HIDE_MAX_MS 45000         // 27: back to the fight after this long even with the debuff still on

// 27 (user 2026-11-16 after the Firemaw kill: ranged ran far to the one hide spot): melee use spot "hidemelee",
// ranged and healers "hideranged"; without it (and for tanks) spot "hide". 2026-11-17 (user Firemaw): healers use spot
// "hidehealer" (button Hide healer) when it is saved.
static PartyBotSpot const* FindHideSpot(std::vector<PartyBotSpot> const& spots, uint8 role)
{
    PartyBotSpot const* pSpot = nullptr;
    if (role == ROLE_MELEE_DPS)
        pSpot = FindSpot(spots, "hidemelee");
    else if (role == ROLE_HEALER && (pSpot = FindSpot(spots, "hidehealer")))
        return pSpot;
    if (!pSpot && (role == ROLE_RANGE_DPS || role == ROLE_HEALER))
        pSpot = FindSpot(spots, "hideranged");
    return pSpot ? pSpot : FindSpot(spots, PB_HIDE_SPOT);
}

// 2026-11-17 (user: quick save, target bot, hide): a bot's own hide spot "hide_<role number>" (hide_healer2, hide_ot1) beats its
// group's hide spot.
PartyBotSpot const* PartyBotAI::FindOwnHideSpot(std::vector<PartyBotSpot> const& spots) const
{
    std::string const number = GetNumberName();
    if (!number.empty())
        if (PartyBotSpot const* pOwn = FindSpot(spots, ("hide_" + number).c_str()))
            return pOwn;
    // 2026-11-18 (user: "no hide melee healer button?"): melee healers hide on spot hidemeleeheal (Hide melee heal) when saved.
    if (IsMeleeHealer())
        if (PartyBotSpot const* pMeleeHeal = FindSpot(spots, "hidemeleeheal"))
            return pMeleeHeal;
    return FindHideSpot(spots, IsMeleeHealer() ? uint8(ROLE_MELEE_DPS) : uint8(m_role));
}

#define PB_SWAP_WINDOW_MS 4000       // 27: the next tank taunts within this long after the swap spell hit
#define PB_SWAP_CAST_ONCE_MS 3000    // 28 stage 4: one swap announcement per boss cast
#define PB_TAUNT_OFF_PCT 30.0f       // 28 stage 4: the tank he hits below this calls the next tank (taunt off)
#define PB_PRE_SWAP_TAUNT_S 3.0f     // 2026-11-17 (user): OT1 taunts this long before the swap spell (Wing Buffet)
#define PB_PRE_SWAP_WALK_S 3.0f      // 2026-11-17 17:2x: OT1 out of his reach steps in this long before the pre-taunt time
#define PB_PRE_SWAP_RETRY_MS 1000    // 2026-11-17: a second pre-swap taunt only this long after the first (the first needs time to land)
#define PB_HIDE_TAUNT_MARGIN_S 5.0f  // 2026-11-17 tanks onspot: a hiding front tank is back this long before the swap spell
                                     // (16:1x: 2 -> 5 s, it taunts PB_PRE_SWAP_TAUNT_S before)

// 2026-11-18 (user Chromaggus fixes round 2: "rogue1 pulls the lever, INSTANTLY uses Sprint, runs to spot mt, uses Vanish as
// soon as the MT has Chromaggus or anytime he needs to; after Vanish normal melee; hunters no longer pull"): Boss Go gives the
// lever rogue (plan leverrogue = rogue number, else rogue1) this job: walk to spot pull, wait until the MT waits on spot
// mtpull (its pull job), use the lever, Sprint, run to spot mt, Vanish once a tank has him (or below PB_LEVER_VANISH_HEALTH_PCT
// health: survival first, logged as a risk when no tank has threat), then its normal melee duty (after dpsdelay). It never
// attacks during the job. 2026-11-18 10:5x (user: "why isn't the rogue running to the MT pull spot, why doesn't he go hide
// after the MT got him; Evasion at the same time as Sprint"): it runs to spot mtpull (where the MT waits), Sprint + Evasion
// after the lever, and after Vanish it waits on its hide spot like the melee (StartOnSpotPullWait: until he is on the MT on
// spot mt, then dpsdelay, then its spot).
void PartyBotAI::StartLeverJob()
{
    m_leverJob = PB_LEVER_JOB_WALK;
    m_leverJobMs = WorldTimer::getMSTime();
    if (me->GetVictim())
        me->AttackStop(true);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: lever rogue: walks to the lever (spot pull)", me->GetName());
}

bool PartyBotAI::UpdateLeverJob()
{
    if (m_leverJob == PB_LEVER_JOB_NONE)
        return false;
    PartyBotPlanExtras const extras = GetBossExtras(m_leaderGuid);
    std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
    PartyBotSpot const* pLeverSpot = FindSpot(spots, PB_PULL_SPOT);
    PartyBotSpot const* pMtSpot = FindSpot(spots, "mtpull");
    auto const endJob = [this](char const* why)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: lever job ends (%s), back to its spot", me->GetName(), why);
        m_leverJob = PB_LEVER_JOB_NONE;
        ReturnToHoldSpot();
    };
    if (!me->IsAlive() || !extras.leverEntry || !pLeverSpot || !pMtSpot)
    {
        endJob(!me->IsAlive() ? "dead" : !extras.leverEntry ? "plan off" : !pLeverSpot ? "no spot pull saved" : "no spot mtpull saved");
        return false;
    }
    if (me->GetVictim())
        me->AttackStop(true);
    if (m_leverJob == PB_LEVER_JOB_WALK)
    {
        if (!WalkToPoint(me, pLeverSpot->x, pLeverSpot->y, pLeverSpot->z))
            return true;
        m_leverJob = PB_LEVER_JOB_WAIT;
        m_leverJobMs = WorldTimer::getMSTime();
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: at the lever, waits for the MT on spot mtpull", me->GetName());
        return true;
    }
    if (m_leverJob == PB_LEVER_JOB_HIDE)
    {
        if (me->IsNonMeleeSpellCasted(false))
            return true; // Vanish still going out
        m_leverJob = PB_LEVER_JOB_NONE;
        EndPullWait("lever job done");
        StartOnSpotPullWait(); // hides with the melee until he is on the MT on spot mt (then dpsdelay, then its spot)
        return false;
    }
    if (m_leverJob == PB_LEVER_JOB_RUN)
    {
        Player* pMt = nullptr;
        for (auto const& slot : GetTankSlots())
            if (slot.second == PB_TANK_SLOT_MT)
                pMt = me->GetMap()->GetPlayer(slot.first);
        Creature* pBoss = FindWorldBossNear(me, 150.0f);
        Unit const* pVictim = pBoss && pBoss->IsInCombat() ? pBoss->GetVictim() : nullptr;
        bool const tankHas = pVictim && pVictim != me && GetSlotOf(GetTankSlots(), pVictim) != PB_TANK_SLOT_NONE;
        bool const lowHealth = pVictim == me && me->GetHealthPercent() < PB_LEVER_VANISH_HEALTH_PCT;
        if (tankHas || lowHealth)
        {
            SpellEntry const* pVanish = m_spells.rogue.pVanish;
            bool const vanished = pVanish && me->IsSpellReady(pVanish) && DoCastSpell(me, pVanish) == SPELL_CAST_OK;
            float const tankThreat = pBoss && pMt ? pBoss->GetThreatManager().getThreat(pMt) : 0.0f;
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: %s: %s, lever job ends%s", me->GetName(),
                tankHas ? (std::string(pVictim->GetName()) + " has him").c_str() : "low health while he attacks it",
                vanished ? "Vanish" : "no Vanish (not ready)", !tankHas && tankThreat <= 0.0f ? " (RISK: no tank has threat)" : "");
            m_leverJob = PB_LEVER_JOB_HIDE; // 10:47: an order in the same update cancelled the Vanish cast
            return true;
        }
        if (WorldTimer::getMSTimeDiffToNow(m_leverJobMs) > PB_LEVER_MT_WAIT_MS || !pMt || !pMt->IsAlive())
        {
            endJob(!pMt || !pMt->IsAlive() ? "no live MT" : "no tank took him within 60 s");
            return false;
        }
        // Sprint + Evasion (one may wait for the other's global cooldown), runs to spot mtpull and stands there: he follows it
        // into the MT's reach.
        for (SpellEntry const* pSpell : { m_spells.rogue.pSprint, m_spells.rogue.pEvasion })
            if (pSpell && !me->HasAura(pSpell->Id) && me->IsSpellReady(pSpell) && CanTryToCastSpell(me, pSpell) &&
                DoCastSpell(me, pSpell) == SPELL_CAST_OK)
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: %s while running to spot mtpull", me->GetName(), pSpell->SpellName[0].c_str());
        if (WalkToPoint(me, pMtSpot->x, pMtSpot->y, pMtSpot->z) && me->IsMoving())
            me->StopMoving();
        return true;
    }
    // Wait for the MT waiting on spot mtpull (its pull job is in the wait phase).
    bool mtReady = false;
    if (Group* pGroup = me->GetGroup())
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr && !mtReady; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                    mtReady = pAI->HasSpotPull() && pAI->m_spotPullTank && pAI->m_spotPullPhase == PB_SPOTPULL_SHOOT;
    if (!mtReady)
    {
        if (WorldTimer::getMSTimeDiffToNow(m_leverJobMs) > PB_LEVER_MT_WAIT_MS)
            endJob("the MT never reached spot mtpull");
        return m_leverJob != PB_LEVER_JOB_NONE;
    }
    GameObject* pLever = me->FindNearestGameObject(extras.leverEntry, PB_LEVER_REACH);
    if (!pLever)
    {
        endJob("NO LEVER near spot pull: re-save spot pull at the lever");
        return false;
    }
    if (pLever->GetGoState() == GO_STATE_READY)
        pLever->Use(me);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: uses the lever (%.1f yd); his cage opens, Sprint + Evasion, runs to spot mtpull (%.1f yd)",
        me->GetName(), me->GetDistance(pLever), me->GetDistance(pMtSpot->x, pMtSpot->y, pMtSpot->z, SizeFactor::None));
    m_leverJob = PB_LEVER_JOB_RUN;
    m_leverJobMs = WorldTimer::getMSTime();
    return true;
}

// 2026-11-18 (user approved; fights #4/#9: 8 s into the pull he turned to healer11, heal threat 1300 vs the MT's 133): on lever
// plans healers do not heal while the MT has less than PB_PULL_HEAL_MT_THREAT threat on him, unless a group member is below
// PB_PULL_HEAL_EMERGENCY_PCT health.
#define PB_PULL_HEAL_MT_THREAT 2000.0f
#define PB_PULL_HEAL_EMERGENCY_PCT 40.0f
bool PartyBotAI::HealHoldAtPull() const
{
    if (m_role != ROLE_HEALER || !GetBossExtras(m_leaderGuid).leverEntry)
        return false;
    Creature* pBoss = FindWorldBossNear(me, 100.0f);
    Unit const* pMt = nullptr;
    for (auto const& slot : GetTankSlots())
        if (slot.second == PB_TANK_SLOT_MT)
            pMt = me->GetMap()->GetUnit(slot.first);
    bool hold = pBoss && pBoss->IsInCombat() && pMt && pMt->IsAlive() &&
        pBoss->GetThreatManager().getThreat(const_cast<Unit*>(pMt)) < PB_PULL_HEAL_MT_THREAT;
    if (hold)
        if (Group* pGroup = me->GetGroup())
            for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr && hold; itr = itr->next())
                if (Player* pMember = itr->getSource())
                    if (pMember->IsAlive() && pMember->IsInMap(me) && pMember->GetHealthPercent() < PB_PULL_HEAL_EMERGENCY_PCT)
                        hold = false;
    if (hold != m_pullHealHoldLogged)
    {
        m_pullHealHoldLogged = hold;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Heal] %s: %s", me->GetName(), hold ? "holds heals until the MT has 2000 threat (pull)" :
            "heals again");
    }
    return hold;
}

// 2026-11-18 (user: "save the tanks' Shield Wall + Last Stand for the enrage; DPS hold their cooldowns from 50% until 20%";
// Chromaggus 11:29-11:30: the MT's normal low-health rule used Shield Wall at 36% and Last Stand at 25% health with him at
// ~45%, none left for his enrage below 20%, MT died at 12%). Plans with lowhp only.
// Boss above the lowhp line: a tank keeps Shield Wall and Last Stand unless it is about to die (below
// PB_SAVE_TANK_CD_EMERGENCY_PCT health).
#define PB_SAVE_TANK_CD_EMERGENCY_PCT 15.0f
#define PB_HOLD_DPS_CD_FROM_PCT 50.0f
bool PartyBotAI::SaveTankCooldowns() const
{
    uint8 const pct = GetBossExtras(m_leaderGuid).lowHpPct;
    if (!pct || m_role != ROLE_TANK || me->GetHealthPercent() < PB_SAVE_TANK_CD_EMERGENCY_PCT)
        return false;
    Creature const* pBoss = FindWorldBossNear(me, 100.0f);
    return pBoss && pBoss->IsInCombat() && pBoss->GetHealthPercent() > float(pct);
}

// Boss between PB_HOLD_DPS_CD_FROM_PCT and the lowhp line: damage dealers keep their big cooldowns (Arcane Power, Presence
// of Mind, Death Wish, Recklessness, Adrenaline Rush, Blade Flurry, Elemental Mastery, trinkets) for the lowhp line, then
// all at once. Above 50% they use them when ready (most are 3 min: the held use is only delayed).
bool PartyBotAI::HoldDpsCooldowns() const
{
    uint8 const pct = GetBossExtras(m_leaderGuid).lowHpPct;
    if (!pct || (m_role != ROLE_MELEE_DPS && m_role != ROLE_RANGE_DPS))
        return false;
    Creature const* pBoss = FindWorldBossNear(me, 100.0f);
    bool const hold = pBoss && pBoss->IsInCombat() && pBoss->GetHealthPercent() <= PB_HOLD_DPS_CD_FROM_PCT &&
        pBoss->GetHealthPercent() > float(pct);
    if (hold != m_dpsCdHoldLogged)
    {
        m_dpsCdHoldLogged = hold;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[LowHp] %s: %s", me->GetName(), hold ? "holds its cooldowns for the lowhp line" :
            "cooldowns free again");
    }
    return hold;
}

// 2026-11-18 (user Chromaggus round 2: "Knut got him low but the tanks died near the end; at or below a panel % (default 20)
// tanks use Shield Wall, Last Stand, Healthstone; healers use their cooldowns on the tank with aggro"; plan line lowhp, panel
// Advanced -> Fight): the boss at or below lowhp % (his enrage at 20%: +100% physical damage). The tank he attacks: Shield
// Wall at once, Last Stand below PB_LOWHP_LAST_STAND_PCT, Healthstone below PB_LOWHP_HEALTHSTONE_PCT. Healers on his target
// (a tank): priest Power Word: Shield (no Weakened Soul) and Inner Focus, druid/shaman Nature's Swiftness + their main heal
// below PB_LOWHP_SWIFTNESS_PCT (the normal rule waits for a dying tank). One action per update.
#define PB_LOWHP_LAST_STAND_PCT 60.0f
#define PB_LOWHP_HEALTHSTONE_PCT 50.0f
#define PB_LOWHP_SWIFTNESS_PCT 60.0f
bool PartyBotAI::UpdateLowHpCooldowns()
{
    if ((m_role != ROLE_TANK && m_role != ROLE_HEALER) || !me->IsAlive() || !me->IsInCombat() || m_hiding ||
        me->IsNonMeleeSpellCasted(false))
        return false;
    uint8 const pct = GetBossExtras(m_leaderGuid).lowHpPct;
    Creature* pBoss = pct ? FindWorldBossNear(me, 100.0f) : nullptr;
    if (!pBoss || !pBoss->IsInCombat() || pBoss->GetHealthPercent() > float(pct))
        return false;
    Unit* pVictim = pBoss->GetVictim();
    if (!pVictim || GetSlotOf(GetTankSlots(), pVictim) == PB_TANK_SLOT_NONE)
        return false;
    auto const cast = [this](Unit* pTarget, SpellEntry const* pSpell, char const* why)
    {
        if (!pSpell || !CanTryToCastSpell(pTarget, pSpell) || DoCastSpell(pTarget, pSpell) != SPELL_CAST_OK)
            return false;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[LowHp] %s: %s on %s (%s)", me->GetName(), pSpell->SpellName[0].c_str(),
            pTarget->GetName(), why);
        return true;
    };
    if (m_role == ROLE_TANK)
    {
        if (pVictim != me || me->GetClass() != CLASS_WARRIOR)
            return false;
        if (cast(me, m_spells.warrior.pShieldWall, "boss at the lowhp line"))
            return true;
        bool const wallOn = m_spells.warrior.pShieldWall && me->HasAura(m_spells.warrior.pShieldWall->Id);
        if (!wallOn && me->GetHealthPercent() < PB_LOWHP_LAST_STAND_PCT && cast(me, m_spells.warrior.pLastStand, "boss at the lowhp line, low health"))
            return true;
        if (me->GetHealthPercent() < PB_LOWHP_HEALTHSTONE_PCT && IsWarlockInGroup() &&
            UseSupplyItem(PB_ITEM_HEALTHSTONE, "boss at the lowhp line, low health"))
            return true;
        return false;
    }
    // Healers: only a tank they can reach and see.
    if (!me->IsWithinDist(pVictim, HEAL_TARGET_RANGE) || !me->IsWithinLOSInMap(pVictim))
        return false;
    switch (me->GetClass())
    {
        case CLASS_PRIEST:
            if (!pVictim->HasAura(6788) /* Weakened Soul */ && !pVictim->HasAuraType(SPELL_AURA_SCHOOL_ABSORB) &&
                cast(pVictim, m_spells.priest.pPowerWordShield, "tank he attacks, boss at the lowhp line"))
                return true;
            if (pVictim->GetHealthPercent() < 80.0f && m_spells.priest.pInnerFocus && !me->HasAura(m_spells.priest.pInnerFocus->Id) &&
                cast(me, m_spells.priest.pInnerFocus, "next heal on the tank, boss at the lowhp line"))
                return true;
            return false;
        case CLASS_DRUID:
        case CLASS_SHAMAN:
        {
            SpellEntry const* pSwiftness = me->GetClass() == CLASS_DRUID ? m_spells.druid.pNaturesSwiftness : m_spells.shaman.pNaturesSwiftness;
            if (!pSwiftness || pVictim->GetHealthPercent() >= PB_LOWHP_SWIFTNESS_PCT || !SelectHealRank(pVictim, PB_HEAL_MAIN, INT32_MAX) ||
                !cast(me, pSwiftness, "tank he attacks low, boss at the lowhp line"))
                return false;
            if (SpellEntry const* pHeal = SelectHealRank(pVictim, PB_HEAL_MAIN, INT32_MAX))
                DoCastSpell(pVictim, pHeal); // instant now (Nature's Swiftness is off the global cooldown)
            return true;
        }
        default:
            return false;
    }
}

// 2026-11-17 20:4x (user Chromaggus: "off-tank builds threat in the melee area, hides before the breath, after it goes to take
// aggro so the MT gets him back easily without the position going crazy"). 2026-11-18 (user: "he hides from Time Lapse; with
// aggro he moves to the MT until the MT is awake and has aggro again, then back to his spot; healers heal him from both
// sides"). 2026-11-18 round 2 (user: "OT dragged him all the way to spot mt, too far forward: ranged and healers got hit;
// new panel button OT hold, the OT with aggro goes there, NOT spot mt"): a tank (not the MT) he attacks while the MT is
// stunned (Time Lapse) leaves its hide spot, runs to spot othold and holds him there; the cover lasts while he attacks it
// and the MT lives (also after the stun, until the MT's threat takes him back; he is taunt-immune), then it walks back to
// its own spot. No spot othold saved: it tanks him where it is. Plans with hidecast and tanks onspot only. MT dead:
// UpdateTakeMtSpot (the tank he hits takes spot mt).
bool PartyBotAI::UpdateStunCover()
{
    bool pullOnSpot = false, tanksOnSpot = false;
    uint32 every = 0;
    GetBossSpotRules(m_leaderGuid, pullOnSpot, tanksOnSpot, every);
    if (m_role != ROLE_TANK || !me->IsAlive() || !tanksOnSpot || m_roleSpotName == "mt" || GetBossExtras(m_leaderGuid).hideCastSpells.empty())
    {
        m_stunCover = false;
        return false;
    }
    Creature* pBoss = FindWorldBossNear(me, 100.0f);
    Player* pMt = nullptr;
    for (auto const& slot : GetTankSlots())
        if (slot.second == PB_TANK_SLOT_MT)
            pMt = me->GetMap()->GetPlayer(slot.first);
    bool const cover = pBoss && pBoss->IsInCombat() && pBoss->GetVictim() == me && pMt && pMt != me && pMt->IsAlive() &&
        (m_stunCover || pMt->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL));
    std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
    PartyBotSpot const* pHoldSpot = FindSpot(spots, "othold");
    if (!cover)
    {
        if (m_stunCover)
        {
            m_stunCover = false;
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: Time Lapse cover ends (%s), back to its spot", me->GetName(),
                pBoss && pMt && pBoss->GetVictim() == pMt ? "the MT has him" : "cover over");
            if (m_holdPosition)
                WalkToPoint(me, m_holdX, m_holdY, m_holdZ);
        }
        return false;
    }
    if (!m_stunCover)
    {
        m_stunCover = true;
        if (m_hiding)
        {
            m_hiding = false;
            m_hideForCast = false;
        }
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: %s on it while the MT is stunned: %s", me->GetName(),
            GetLogName(pBoss).c_str(), pHoldSpot ? "runs to spot othold and holds him there" : "no spot othold saved: tanks him where it is");
    }
    // To spot othold; there: stand still facing him. No spot othold: where it is.
    if (!pHoldSpot || WalkToPoint(me, pHoldSpot->x, pHoldSpot->y, pHoldSpot->z))
        if (me->IsMoving())
        {
            me->StopMoving();
            me->GetMotionMaster()->Clear(false, true);
            me->GetMotionMaster()->MoveIdle();
        }
    // It holds him without passing the MT's threat (else he stays on it once the MT wakes): hits only below 90% of the MT.
    bool const belowMt = pBoss->GetThreatManager().getThreat(me) < PB_STUN_COVER_THREAT_PCT * pBoss->GetThreatManager().getThreat(pMt);
    if (belowMt && me->GetVictim() != pBoss)
        me->Attack(pBoss, false);
    else if (!belowMt && me->GetVictim())
        me->AttackStop(true);
    if (!me->IsMoving())
        me->SetFacingToObject(pBoss);
    return true;
}

// 2026-11-17 (Chromaggus breaths, plan line hidecast): his listed spells' fixed timer per boss: fight start (first seen in
// combat) and each listed cast start. Due = casting one now, or the next one within <ahead> s (first <first> s after the
// pull, then <every> s after the last cast start); a cast that does not come within PB_CAST_HIDE_LATE_MS of its time is no
// longer waited for (the next cast start hides everyone again).
#define PB_CAST_HIDE_LATE_MS 6000
static std::map<ObjectGuid, uint32> s_castHideFightStartMs, s_castHideCastStartMs;
char const* PartyBotAI::CastHideDue(Creature* pBoss, PartyBotPlanExtras const& extras) const
{
    if (extras.hideCastSpells.empty())
        return nullptr;
    ObjectGuid const guid = pBoss->GetObjectGuid();
    uint32 const now = WorldTimer::getMSTime();
    if (!pBoss->IsInCombat())
    {
        s_castHideFightStartMs.erase(guid);
        s_castHideCastStartMs.erase(guid);
        return nullptr;
    }
    s_castHideFightStartMs.emplace(guid, now);
    if (Spell const* pCast = pBoss->GetCurrentSpell(CURRENT_GENERIC_SPELL))
        if (std::find(extras.hideCastSpells.begin(), extras.hideCastSpells.end(), pCast->m_spellInfo->Id) != extras.hideCastSpells.end())
        {
            auto const itr = s_castHideCastStartMs.find(guid);
            if (itr == s_castHideCastStartMs.end() || WorldTimer::getMSTimeDiff(itr->second, now) > 5000)
                s_castHideCastStartMs[guid] = now;
            return PB_CAST_HIDE_CASTING;
        }
    if (!extras.hideCastEvery)
        return nullptr;
    auto const itr = s_castHideCastStartMs.find(guid);
    int32 const sinceAnchor = itr != s_castHideCastStartMs.end() ? int32(WorldTimer::getMSTimeDiff(itr->second, now)) :
        int32(WorldTimer::getMSTimeDiff(s_castHideFightStartMs[guid], now));
    int32 const untilNext = int32((itr != s_castHideCastStartMs.end() ? extras.hideCastEvery : extras.hideCastFirst) * IN_MILLISECONDS) - sinceAnchor;
    if (untilNext <= int32(extras.hideCastAhead * IN_MILLISECONDS) && untilNext > -PB_CAST_HIDE_LATE_MS)
        return "breath due";
    return nullptr;
}

// 2026-11-17 (panel switches per group): does this bot's group hide for hidecast?
bool PartyBotAI::IsCastHideGroupOn(PartyBotPlanExtras const& extras) const
{
    switch (m_role)
    {
        case ROLE_TANK: return extras.hideCastTank;
        case ROLE_MELEE_DPS: return extras.hideCastMelee;
        case ROLE_RANGE_DPS: return extras.hideCastRanged;
        case ROLE_HEALER: return extras.hideCastHealer;
        default: return false;
    }
}

// 2026-11-17 (user Chromaggus: "priests shield and HoT the MT a few seconds before each breath"): once per breath, a healer
// about to hide casts one instant on the tank he hits while it still sees it: a priest Power Word: Shield (when the tank has
// none and no Weakened Soul), else (plan line burst ... hot) a heal over time when the tank has none. True: cast (hides next tick).
bool PartyBotAI::PrepareTankBeforeHide(PartyBotPlanExtras const& extras)
{
    if (m_castPrepMs && WorldTimer::getMSTimeDiffToNow(m_castPrepMs) < 10000)
        return false;
    m_castPrepMs = WorldTimer::getMSTime();
    Creature* pBoss = FindWorldBossNear(me, 100.0f);
    Unit* pTank = pBoss ? pBoss->GetVictim() : nullptr;
    if (!pTank || !pTank->IsPlayer() || !pTank->IsAlive() || !me->IsWithinDist(pTank, HEAL_TARGET_RANGE) || !me->IsWithinLOSInMap(pTank) ||
        me->IsNonMeleeSpellCasted(false))
        return false;
    SpellEntry const* pShield = me->GetClass() == CLASS_PRIEST ? m_spells.priest.pPowerWordShield : nullptr; // one union per class
    if (pShield && !pTank->HasAura(6788) /* Weakened Soul */ && !pTank->HasAuraType(SPELL_AURA_SCHOOL_ABSORB) &&
        CanTryToCastSpell(pTank, pShield) && DoCastSpell(pTank, pShield) == SPELL_CAST_OK)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Burst] %s: %s on %s before the breath, then hides", me->GetName(),
            pShield->SpellName[0].c_str(), pTank->GetName());
        return true;
    }
    if (extras.burstHot && CastHealOverTime(pTank, INT32_MAX))
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Burst] %s: heal over time on %s before the breath, then hides", me->GetName(), pTank->GetName());
        return true;
    }
    return false;
}

// 27 (Firemaw Flame Buffet: every 2-3 s to everyone in his sight, +150 fire damage taken per stack, 20 s):
// profile "hide <aura> <stacks> healer <stacks>". A bot with that many stacks walks to spot "hide", stands
// there until the aura is gone (no new stacks out of sight), then goes back to its normal duty (its spot or
// its target). Never the boss's current target; at most half of the healers at once.
bool PartyBotAI::UpdateStackHide()
{
    uint32 aura = 0;
    uint8 stacks = 0, healerStacks = 0;
    // 28: switch Nuke: damage dealers do not hide.
    bool const nuke = (m_role == ROLE_MELEE_DPS || m_role == ROLE_RANGE_DPS) && GetPlanSwitches(m_leaderGuid).nuke;
    bool const stackPlan = GetBossHide(m_leaderGuid, aura, stacks, healerStacks);
    // 2026-11-17 (Chromaggus plan line hidecast): hide from his breaths too (alone or with a stack hide).
    PartyBotPlanExtras const extras = GetBossExtras(m_leaderGuid);
    bool const castPlan = !extras.hideCastSpells.empty();
    if (!me->IsAlive() || nuke || (!stackPlan && !castPlan))
    {
        if (m_hiding)
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Hide] %s: hiding ends (%s)", me->GetName(), me->IsAlive() ? "boss profile off" : "dead");
        m_hiding = false;
        m_hideForCast = false;
        return false;
    }
    SpellAuraHolder const* pHolder = me->GetSpellAuraHolder(aura);
    uint32 const myStacks = pHolder ? pHolder->GetStackAmount() : 0;
    Unit* pBoss = nullptr;
    bool targeted = false;
    for (Unit* pAttacker : me->GetAttackers())
        if (pAttacker->GetVictim() == me && IsBossTarget(pAttacker))
            targeted = true;

    // 2026-11-17 (user Firemaw rules): "healer never" = healers never hide; "pull tank onspot" = nobody moves during the pull
    // wait; "tanks onspot" = the tank on spot mt never hides, the other tanks hide but stay / come back when a taunt is due.
    bool pullOnSpot = false, tanksOnSpot = false;
    uint32 swapEvery = 0;
    GetBossSpotRules(m_leaderGuid, pullOnSpot, tanksOnSpot, swapEvery);
    // 2026-11-17 (Chromaggus): the next breath is due (its group's switch on, in combat, the boss fighting).
    // Called also out of combat: a boss out of combat (wipe, reset) clears his timer for the next pull.
    char const* castWhy = nullptr;
    if (castPlan)
        if (Creature* pCastBoss = FindWorldBossNear(me, 100.0f))
        {
            char const* const due = CastHideDue(pCastBoss, extras);
            if (me->IsInCombat() && IsCastHideGroupOn(extras))
                castWhy = due;
        }
    char const* noHide = m_role == ROLE_HEALER && !healerStacks && !castWhy && !(m_hiding && m_hideForCast) ? "healers never hide" :
        pullOnSpot && (IsPullWaiting() || WaitsForMtSpot()) ? "pull wait on its own spot" :
        tanksOnSpot && m_role == ROLE_TANK && m_roleSpotName == "mt" ? "holds spot mt" : nullptr;
    if (noHide)
    {
        if (m_hiding)
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Hide] %s: back to the fight (%s, %u stacks)", me->GetName(), noHide, myStacks);
        m_hiding = false;
        m_hideForPull = false;
        m_hideForCast = false;
        return false;
    }
    // A front tank (its spot in the boss's melee reach of spot boss) is needed for a taunt: the boss is on a non-tank, or the
    // next swap spell comes within the walk from its hide spot (+ PB_HIDE_TAUNT_MARGIN_S) or is being cast.
    char const* tauntNeed = nullptr;
    if (tanksOnSpot && m_role == ROLE_TANK && me->IsInCombat() && !m_roleSpotName.empty())
        if (Creature* pFightBoss = FindWorldBossNear(me, 100.0f))
            if (pFightBoss->IsInCombat())
            {
                std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
                PartyBotSpot const* pBossSpot = FindSpot(spots, "boss");
                PartyBotSpot const* pOwn = FindSpot(spots, m_roleSpotName.c_str());
                PartyBotSpot const* pHide = FindOwnHideSpot(spots);
                float const reach = pFightBoss->GetCombatReach() + me->GetCombatReach() + 4.0f / 3.0f;
                (void)reach;
                (void)pBossSpot;
                // 16:3x (OT1 saved 9.5 yd from spot boss never taunted): the front tanks are MT and OT1 by spot name.
                bool const front = pOwn && m_roleSpotName == "ot1";
                if (front)
                {
                    Unit const* pVictim = pFightBoss->GetVictim();
                    float const walk = pHide ? std::sqrt(std::pow(pOwn->x - pHide->x, 2.0f) + std::pow(pOwn->y - pHide->y, 2.0f)) : 0.0f;
                    float const lead = walk / std::max(1.0f, me->GetSpeed(MOVE_RUN)) + PB_HIDE_TAUNT_MARGIN_S;
                    if (!pVictim || GetSlotOf(GetTankSlots(), pVictim) == PB_TANK_SLOT_NONE)
                        tauntNeed = "boss on a non-tank";
                    else if (IsSwapTauntDue(pFightBoss, lead))
                        tauntNeed = "the swap spell comes";
                }
            }

    // 27 (Firemaw kill 01:32: melee stood 541 s on spot hide): hiding returns before UpdateAI checks the pull
    // timer, so a bot hiding for the pull runs that timer here (armed start too) and ends its wait itself.
    if (m_hiding && m_hideForPull && IsPullWaiting())
    {
        UpdateArmedPullWait();
        if (IsPullWaiting() && m_pullWaitArmedGuid.IsEmpty() && WorldTimer::getMSTimeDiffToNow(m_pullWaitStart) >= m_pullWaitDuration)
        {
            bool const toRoleSpot = m_pullWaitToRoleSpot && !m_pullWaitWalked;
            EndPullWait("pull timer over");
            if (toRoleSpot)
                GoToRoleSpot();
        }
    }

    // 27 (user 2026-11-16 Firemaw): melee wait out the pull timer on spot hide (no stacks before they start).
    // 28 stage 4: melee-side healers wait it out with them (they get the whole timer, not healwait).
    bool const pullHide = !pullOnSpot && (m_role == ROLE_MELEE_DPS || IsMeleeHealer()) && IsPullWaiting() && !m_dpsPause &&
        me->IsInCombat() && !targeted;
    if (m_hiding && m_hideForPull)
    {
        if (pullHide || myStacks)
            m_hideForPull = pullHide; // timer over with stacks left: normal hiding until they are gone
        else
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Hide] %s: pull timer over, leaves spot hide (%.1f s away)", me->GetName(),
                WorldTimer::getMSTimeDiffToNow(m_hideStartMs) / 1000.0f);
            m_hiding = false;
            m_hideForPull = false;
            return false;
        }
    }
    else if (m_hiding)
    {
        // 2026-11-17 (hidecast): a breath due while hiding for stacks keeps it hidden until the breath is over too.
        if (castWhy && !m_hideForCast)
            m_hideForCast = true;
        if (castWhy && !strcmp(castWhy, PB_CAST_HIDE_CASTING))
            m_hideCastSeen = true;
        char const* end = !myStacks && !castWhy ? (m_hideForCast ? (m_hideCastSeen ? "breath over" : "breath did not come") : "debuff gone") :
            targeted ? "the boss attacks it" :
            WorldTimer::getMSTimeDiffToNow(m_hideStartMs) > PB_HIDE_MAX_MS ? "45 s, debuff still on" :
            tauntNeed ? tauntNeed :
            !tanksOnSpot && m_role == ROLE_TANK && !OtherTankReady(me) ? "no other tank ready to taunt" : nullptr;
        if (end)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Hide] %s: back to the fight (%s, %.1f s away, %u stacks)", me->GetName(), end,
                WorldTimer::getMSTimeDiffToNow(m_hideStartMs) / 1000.0f, myStacks);
            m_hiding = false;
            m_hideForCast = false;
            return false;
        }
    }
    else
    {
        // 2026-11-17 (user panel): the hide value of this bot's group; tank rotation: hide now with any stacks.
        uint8 const myLimit = GetBossHideStacksFor(m_leaderGuid, uint8(IsMeleeHealer() ? ROLE_MELEE_DPS : m_role));
        if (m_rotateHide && (!myStacks || targeted))
            m_rotateHide = false;
        bool const stackStart = myStacks && !targeted && me->IsInCombat() && ((myLimit && myStacks >= myLimit) || m_rotateHide);
        bool const castStart = castWhy && !targeted;
        if (!pullHide && !stackStart && !castStart)
        {
            m_hideReturnLogged = false;
            return false;
        }
        // tanks onspot: a front tank stays while a taunt is due (it hides right after, e.g. once spot mt took him back).
        if (tauntNeed)
        {
            if (!m_hideReturnLogged)
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Hide] %s: %u stacks, stays for the taunt (%s)", me->GetName(), myStacks, tauntNeed);
            m_hideReturnLogged = true;
            return false;
        }
        m_hideReturnLogged = false;
        // 28 stage 4 (self-test 15:10:55: every off-tank was hiding at the first Wing Buffet, nobody taunted): a tank hides
        // only while another tank (not the one he hits) stays ready to taunt. Not with tanks onspot (the rule above instead).
        if (m_role == ROLE_TANK && !pullHide && !tanksOnSpot && !OtherTankReady(me))
        {
            if (!m_hideTankStayLogged)
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Hide] %s: %u stacks, but no other tank is ready to taunt: stays", me->GetName(), myStacks);
            m_hideTankStayLogged = true;
            return false;
        }
        m_hideTankStayLogged = false;
        m_hideForPull = pullHide;
        // 27 (Firemaw test 01:20: healers held back by a "half the healers" cap took 12-15 stacks and died first):
        // no cap; hidden healers keep healing from the hide spot (below).
        std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
        PartyBotSpot const* pSpot = FindOwnHideSpot(spots);
        if (!pSpot)
        {
            if (!m_hideSpotMissingLogged)
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Hide] %s: %u stacks, but no spot \"hide\" saved: stays", me->GetName(), myStacks);
            m_hideSpotMissingLogged = true;
            return false;
        }
        // 2026-11-17 (user Chromaggus: "priests shield and HoT the MT before each breath"): a healer first puts its one instant
        // on the tank he hits (shield, else a heal over time), still in sight of it, then walks to its hide spot.
        if (castStart && !stackStart && !pullHide && m_role == ROLE_HEALER && PrepareTankBeforeHide(extras))
            return true;
        m_hiding = true;
        m_hideArrived = false;
        m_hideStartMs = WorldTimer::getMSTime();
        m_hideForCast = castStart && !stackStart && !pullHide;
        m_hideCastSeen = false;
        std::string const why = pullHide ? std::string("pull timer") : stackStart && pHolder ?
            std::to_string(myStacks) + " stacks of " + pHolder->GetSpellProto()->SpellName[0] : std::string(castWhy ? castWhy : "breath");
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Hide] %s: %s, walks to spot %s (%.1f yd)", me->GetName(), why.c_str(), pSpot->name.c_str(),
            me->GetDistance(pSpot->x, pSpot->y, pSpot->z, SizeFactor::None));
        if (me->IsNonMeleeSpellCasted(false))
            me->InterruptNonMeleeSpells(false);
        if (me->GetVictim())
            me->AttackStop(true);
    }

    std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
    PartyBotSpot const* pSpot = FindOwnHideSpot(spots);
    if (!pSpot)
    {
        m_hiding = false;
        return false;
    }
    // 2026-11-18 (user round 2: "with Stack, ranged sometimes don't stack on the saved hide spot, a warlock not hugging the
    // wall, and get hit"): a hider stopped PB_SPOTPULL_REACHED (1.5 yd) short of the point, on the side it came from (his
    // side); it walks onto the point (PB_HIDE_REACHED).
    if (WalkToPoint(me, pSpot->x, pSpot->y, pSpot->z, PB_HIDE_REACHED) && !m_hideArrived)
    {
        m_hideArrived = true;
        if (pHolder)
            pBoss = me->GetMap()->GetUnit(pHolder->GetCasterGuid());
        // 2026-11-17 (Chromaggus 19:40: OT1 on Hide tanks got Time Lapse, the log said "boss unknown"): breath hiding checks the
        // sight of the boss itself.
        if (!pBoss)
            pBoss = FindWorldBossNear(me, 100.0f);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Hide] %s: on spot hide after %.1f s (%s)", me->GetName(),
            WorldTimer::getMSTimeDiffToNow(m_hideStartMs) / 1000.0f,
            !pBoss ? "boss unknown" : pBoss->IsWithinLOSInMap(me) ? "BOSS STILL IN SIGHT: spot does not hide" : "out of his sight");
    }
    // 2026-11-17 (user Chromaggus): hunter and warlock pets hide with their owner before each breath.
    if (m_hideForCast)
        UpdatePetHide(castWhy);
    // 27: a healer on the hide spot heals whoever it can see from there (no new stacks out of his sight).
    if (m_hideArrived && m_role == ROLE_HEALER && !me->IsNonMeleeSpellCasted(false))
        UpdateHealerHeals();
    return true;
}

// 2026-11-17 (user Chromaggus: "hunter pets and warlock felhunters hide with their owner before each breath and come back
// with them; if a pet can't follow, the owner dismisses it for the fight"): while the owner hides from a breath its pet stops
// attacking and follows it (passive pets attack again only on the owner's order, i.e. once the owner fights again). When the
// breath's cast starts, a pet still in the boss's sight and more than PB_PET_HIDE_NEAR yd from its hidden owner did not follow:
// the owner dismisses it until the fight is over (a hunter calls it back, a warlock summons again, out of combat).
#define PB_PET_HIDE_NEAR 5.0f
void PartyBotAI::UpdatePetHide(char const* castWhy)
{
    Pet* pPet = me->GetPet();
    if (!pPet || !pPet->IsAlive() || (pPet->GetPetType() != HUNTER_PET && pPet->GetPetType() != SUMMON_PET))
        return;
    if (castWhy && !strcmp(castWhy, PB_CAST_HIDE_CASTING) && m_hideArrived)
    {
        Creature* pBoss = FindWorldBossNear(me, 100.0f);
        float const dist = pPet->GetDistance(me);
        if (pBoss && dist > PB_PET_HIDE_NEAR && pBoss->IsWithinLOSInMap(pPet))
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pet] %s: %s did not follow into hiding (%.1f yd away, in %s's sight): dismissed for this fight",
                me->GetName(), GetLogName(pPet).c_str(), dist, GetLogName(pBoss).c_str());
            m_petDismissedForFight = true;
            me->RemovePet(pPet->GetPetType() == HUNTER_PET ? PET_SAVE_AS_CURRENT : PET_SAVE_NOT_IN_SLOT);
            return;
        }
    }
    CharmInfo* pCharm = pPet->GetCharmInfo();
    bool const wasAttacking = pPet->GetVictim() != nullptr;
    if (wasAttacking)
    {
        pPet->AttackStop();
        pPet->InterruptNonMeleeSpells(false);
    }
    if (pCharm)
    {
        pCharm->SetIsCommandAttack(false);
        pCharm->SetCommandState(COMMAND_FOLLOW);
    }
    m_petHid = true;
    if (pPet->GetMotionMaster()->GetCurrentMovementGeneratorType() != FOLLOW_MOTION_TYPE)
    {
        pPet->GetMotionMaster()->MoveFollow(me, PET_FOLLOW_DIST, PET_FOLLOW_ANGLE);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pet] %s: %s follows it into hiding%s", me->GetName(), GetLogName(pPet).c_str(),
            wasAttacking ? " (stops attacking)" : "");
    }
}

// 28 stage 4: another live tank bot (not pExcept, not the boss's target) is in melee reach of the boss, not hiding,
// with a taunt ready. No boss fighting = true (nothing to keep ready for).
bool PartyBotAI::OtherTankReady(Player const* pExcept) const
{
    Creature* pBoss = FindWorldBossNear(me, 100.0f);
    if (!pBoss || !pBoss->IsInCombat())
        return true;
    Group* pGroup = me->GetGroup();
    if (!pGroup)
        return true;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || pMember == pExcept || pMember == pBoss->GetVictim() || !pMember->IsAlive() || !pMember->IsInMap(me))
            continue;
        PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI());
        if (pAI && pAI->m_role == ROLE_TANK && !pAI->m_hiding && pMember->CanReachWithMeleeAutoAttack(pBoss) &&
            pAI->HasTauntReady(pBoss))
            return true;
    }
    return false;
}

bool PartyBotAI::HasTauntReady(Unit* pEnemy) const
{
    for (auto const& pSpell : m_spellListTaunt)
        if (!pSpell->IsAreaOfEffectSpell() && CanTryToCastSpell(pEnemy, pSpell))
            return true;
    return false;
}

// 27 (Firemaw Wing Buffet every 30 s: knocks the tank back, halves its threat): profile "tankswap <spell>".
// When the spell hits the tank the boss is hitting, the next tank in slot order after it (MT, OT1, OT2, ...;
// alive, not hiding, in melee reach of the boss, taunt ready) taunts within PB_SWAP_WINDOW_MS. Every tank
// bot computes the same order; only the first one taunts. Done once another tank has him.
// 28 stage 4 (user 2026-11-16 Firemaw: tanks died to Shadow Flame + melee; "no fire protection potion, no priest shield,
// no Last Stand, no Shield Wall, no taunt off?"): plan line "burst <spell>". When the boss STARTS casting it (Shadow
// Flame: 2 s cast, fire): the tank he hits drinks a Greater Fire Protection Potion (fire spell, its shield not up) and
// uses Shield Wall below 70% health or Last Stand below 50%; the first priest (class number, not melee side) shields
// that tank; the first 3 raid-side healers (role number) start a main heal on it, sized for the hit, which lands just
// after it and is not cancelled as wasted. Once per cast per bot.
#define PB_BURST_PREP_MS 3000
#define PB_BURST_HEALERS 2   // self-test 15:10: 3 pre-heals put a healer's threat above a fresh tank's
bool PartyBotAI::UpdateBurstPrep()
{
    if (!me->IsAlive() || !me->IsInCombat() || !HasBossBurst(m_leaderGuid) || IsPullWaiting())
        return false;
    // Healers act once per cast; the tank retries during the cast (its global cooldown blocks potions, self-test 15:10).
    bool const sameCast = m_burstPrepMs && WorldTimer::getMSTimeDiffToNow(m_burstPrepMs) < PB_BURST_PREP_MS;
    if (sameCast && (m_role != ROLE_TANK || (m_burstPotionDone && m_burstCooldownDone)))
        return false;
    Creature* pBoss = FindWorldBossNear(me, 60.0f);
    if (!pBoss || !pBoss->IsInCombat())
        return false;
    Spell const* pCast = pBoss->GetCurrentSpell(CURRENT_GENERIC_SPELL);
    if (!pCast || !IsBossBurstSpell(m_leaderGuid, pCast->m_spellInfo->Id))
        return false;
    Unit* pTank = pBoss->GetVictim();
    if (!pTank || !pTank->IsAlive())
        return false;
    // 2026-11-17 (user): no step out of the cone to a computed point (09:24 self-test: the whole raid ran across the
    // room). Bots stay on their saved spots; the spots keep them out of his front.
    if (m_role != ROLE_TANK && m_role != ROLE_HEALER)
        return false;
    if (!sameCast)
    {
        m_burstPrepMs = WorldTimer::getMSTime();
        m_burstPotionDone = m_burstCooldownDone = false;
    }
    SpellEntry const* pBurst = pCast->m_spellInfo;
    // Self-test 15:26: Shadow Flame is SHADOW in the 1.12 spell data (fire only in older builds): the potion follows the school.
    uint32 const schoolMask = pBurst->GetSpellSchoolMask();
    uint32 const potion = (schoolMask & SPELL_SCHOOL_MASK_FIRE) ? PB_ITEM_FIRE_PROTECTION :
        (schoolMask & SPELL_SCHOOL_MASK_SHADOW) ? PB_ITEM_SHADOW_PROTECTION : 0;
    uint32 const potionAura = potion == PB_ITEM_FIRE_PROTECTION ? PB_SPELL_FIRE_PROTECTION : PB_SPELL_SHADOW_PROTECTION;

    if (m_role == ROLE_TANK)
    {
        if (pTank != me)
        {
            m_burstPotionDone = m_burstCooldownDone = true;
            return false;
        }
        if (!m_burstPotionDone)
        {
            if (!potion || me->HasAura(potionAura))
            {
                m_burstPotionDone = true; // nothing to drink (no fire/shadow, shield up)
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Burst] %s: no potion before %s (%s)", me->GetName(), pBurst->SpellName[0].c_str(),
                    !potion ? "neither fire nor shadow" : "its protection already up");
            }
            else if (UseSupplyItem(potion, "before the boss's burst"))
            {
                m_burstPotionDone = true;
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Burst] %s: %s before %s (health %.0f%%)", me->GetName(),
                    potion == PB_ITEM_FIRE_PROTECTION ? "Greater Fire Protection Potion" : "Greater Shadow Protection Potion",
                    pBurst->SpellName[0].c_str(), me->GetHealthPercent());
                return true;
            }
            else if (!sameCast)
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Burst] %s: protection potion failed before %s (cooldown or cast blocked; retrying)",
                    me->GetName(), pBurst->SpellName[0].c_str());
        }
        if (!m_burstCooldownDone)
        {
            SpellEntry const* pCooldown = SaveTankCooldowns() ? nullptr : me->GetHealthPercent() < 70.0f && m_spells.warrior.pShieldWall &&
                me->IsSpellReady(m_spells.warrior.pShieldWall) ? m_spells.warrior.pShieldWall :
                me->GetHealthPercent() < 50.0f && m_spells.warrior.pLastStand && me->IsSpellReady(m_spells.warrior.pLastStand) ?
                m_spells.warrior.pLastStand : nullptr;
            if (!pCooldown)
                m_burstCooldownDone = true;
            else if (CanTryToCastSpell(me, pCooldown) && DoCastSpell(me, pCooldown) == SPELL_CAST_OK)
            {
                m_burstCooldownDone = true;
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Burst] %s: %s before %s (health %.0f%%)", me->GetName(),
                    pCooldown->SpellName[0].c_str(), pBurst->SpellName[0].c_str(), me->GetHealthPercent());
                return true;
            }
        }
        return false;
    }

    // Healers (not the melee side): the first PB_BURST_HEALERS pre-heal. 2026-11-17 (user): the first priest shields 1 s before
    // the hit (UpdateSwapShield); it starts no pre-heal (the shield would interrupt it) and does not count among the pre-healers.
    if (IsMeleeHealer() || !me->IsWithinDist(pTank, HEAL_TARGET_RANGE) || !me->IsWithinLOSInMap(pTank) || m_hiding)
        return false;
    uint32 healersBefore = 0;
    bool shieldPriestBefore = false;
    std::vector<Player*> before;
    if (Group* pGroup = me->GetGroup())
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (pMember != me && pMember->IsAlive() && pMember->GetGUIDLow() < me->GetGUIDLow())
                    if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                        if (pAI->m_role == ROLE_HEALER && !pAI->IsMeleeHealer() && !pAI->m_hiding &&
                            pMember->IsWithinDist(pTank, HEAL_TARGET_RANGE) && pMember->IsWithinLOSInMap(pTank))
                            before.push_back(pMember);
    std::sort(before.begin(), before.end(), [](Player const* a, Player const* b) { return a->GetGUIDLow() < b->GetGUIDLow(); });
    for (Player const* pMember : before)
    {
        if (pMember->GetClass() == CLASS_PRIEST && !shieldPriestBefore)
        {
            shieldPriestBefore = true; // the shield priest: no pre-heal
            continue;
        }
        ++healersBefore;
    }
    if (me->GetClass() == CLASS_PRIEST && !shieldPriestBefore)
        return false; // this bot is the shield priest
    if (healersBefore >= PB_BURST_HEALERS || me->IsNonMeleeSpellCasted(false))
        return false;
    // 2026-11-17 (Chromaggus plan line burst ... hot): a heal over time instead of the main heal (instant; once per cast).
    if (GetBossExtras(m_leaderGuid).burstHot && CastHealOverTime(pTank, INT32_MAX))
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Burst] %s: heal over time on %s before %s", me->GetName(), pTank->GetName(),
            pBurst->SpellName[0].c_str());
        return true;
    }
    int32 const expected = std::max(GetHealNeed(pTank), int32(pBurst->EffectBasePoints[0] + 1));
    m_burstHealGuid = pTank->GetObjectGuid();
    m_burstHealUntilMs = WorldTimer::getMSTime() + 5000;
    if (CastMainHeal(pTank, expected))
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Burst] %s: pre-heal on %s before %s (%d expected)", me->GetName(), pTank->GetName(),
            pBurst->SpellName[0].c_str(), expected);
        return true;
    }
    m_burstHealGuid.Clear();
    return false;
}

bool PartyBotAI::UpdateTauntSwap()
{
    if (m_role != ROLE_TANK || !me->IsAlive() || !me->IsInCombat() || !HasBossSwap(m_leaderGuid))
        return false;
    Group* pGroup = me->GetGroup();
    if (!pGroup)
        return false;
    if (Creature* pTimerBoss = FindWorldBossNear(me, 100.0f))
        TrackSwapTimer(pTimerBoss); // 2026-11-17: the swap spell's timer from the pull on (tanks onspot)
    // 28 stage 4 (self-test 14:49:29: the halving after Wing Buffet put Firemaw on a healer 22 yd away, the taunt came
    // 1.2 s later, he walked 15 yd off spot boss): the tank he hits announces the swap when he STARTS casting the swap
    // spell (1 s cast), so the next tank already has the top threat when the halving lands.
    // Self-test 14:55: announced again every tick of the cast (the taunt clears the mark; the victim changes) = 2-3 taunts
    // per Wing Buffet. One announcement per boss per PB_SWAP_CAST_ONCE_MS.
    static std::map<ObjectGuid, uint32> s_swapCastAnnounced;
    // 2026-11-17 16:1x: tanks onspot: only the tank on spot mt announces (OT1 holds him on purpose after the early taunt).
    bool swapPullOnSpot = false, swapTanksOnSpot = false;
    uint32 swapEvery = 0;
    GetBossSpotRules(m_leaderGuid, swapPullOnSpot, swapTanksOnSpot, swapEvery);
    // 28 stage 4 (user: "taunt off"): the tank he hits below PB_TAUNT_OFF_PCT health calls the next tank (once per 6 s).
    if (me->GetHealthPercent() < PB_TAUNT_OFF_PCT && (!m_swapHitMs || WorldTimer::getMSTimeDiffToNow(m_swapHitMs) > 6000))
        for (Unit* pAttacker : me->GetAttackers())
            if (pAttacker->GetVictim() == me && IsBossTarget(pAttacker))
            {
                m_swapHitMs = WorldTimer::getMSTime();
                m_swapBossGuid = pAttacker->GetObjectGuid();
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: low health (%.0f%%) under %s: the next tank taunts it off",
                    me->GetName(), me->GetHealthPercent(), GetLogName(pAttacker).c_str());
                break;
            }
    for (Unit* pAttacker : me->GetAttackers())
        if (pAttacker->GetVictim() == me && IsBossTarget(pAttacker))
            if (Spell const* pCast = pAttacker->GetCurrentSpell(CURRENT_GENERIC_SPELL))
                if (IsBossSwapSpell(m_leaderGuid, pCast->m_spellInfo->Id) &&
                    WorldTimer::getMSTimeDiffToNow(s_swapCastAnnounced[pAttacker->GetObjectGuid()]) > PB_SWAP_CAST_ONCE_MS &&
                    (m_roleSpotName == "mt" || !swapTanksOnSpot))
                {
                    s_swapCastAnnounced[pAttacker->GetObjectGuid()] = WorldTimer::getMSTime();
                    m_swapHitMs = WorldTimer::getMSTime();
                    m_swapBossGuid = pAttacker->GetObjectGuid();
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: %s starts casting %s on it: the next tank taunts now",
                        me->GetName(), GetLogName(pAttacker).c_str(), pCast->m_spellInfo->SpellName[0].c_str());
                }
    PartyBotAI const* pHitAI = nullptr;
    Player* pHit = nullptr;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        if (Player* pMember = itr->getSource())
            if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                if (pAI->m_swapHitMs && WorldTimer::getMSTimeDiffToNow(pAI->m_swapHitMs) <= PB_SWAP_WINDOW_MS &&
                    (!pHitAI || WorldTimer::getMSTimeDiff(pHitAI->m_swapHitMs, pAI->m_swapHitMs) < 0x80000000))
                {
                    pHitAI = pAI;
                    pHit = pMember;
                }
    if (!pHitAI || pHit == me)
        return false;
    Unit* pBoss = me->GetMap()->GetUnit(pHitAI->m_swapBossGuid);
    if (!pBoss || !pBoss->IsAlive() || !pBoss->IsInCombat())
        return false;
    PartyBotTankSlotMap const& slots = GetTankSlots();
    Unit const* pVictim = pBoss->GetVictim();
    if (pVictim && pVictim != pHit && GetSlotOf(slots, pVictim) != PB_TANK_SLOT_NONE)
        return false; // another tank has him already

    uint8 const hitSlot = GetSlotOf(slots, pHit);
    Player* pNext = nullptr;
    uint32 nextOrder = UINT32_MAX;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || pMember == pHit || !pMember->IsAlive() || !pMember->IsInMap(me))
            continue;
        PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI());
        uint8 const slot = GetSlotOf(slots, pMember);
        if (!pAI || pAI->m_role != ROLE_TANK || slot == PB_TANK_SLOT_NONE || pAI->m_hiding || !pAI->IsOnFrontSpot() || !pAI->IsStandingOnSpot() ||
            pMember->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL) ||
            !pMember->CanReachWithMeleeAutoAttack(pBoss) || !pAI->HasTauntReady(pBoss))
            continue;
        uint32 const order = (uint32(slot) + PB_TANK_SLOT_MAX - uint32(hitSlot)) % PB_TANK_SLOT_MAX; // next slots first
        if (order < nextOrder)
        {
            nextOrder = order;
            pNext = pMember;
        }
    }
    if (pNext != me)
        return false;
    for (auto const& pSpell : m_spellListTaunt)
        if (!pSpell->IsAreaOfEffectSpell() && CanTryToCastSpell(pBoss, pSpell) && DoCastSpell(pBoss, pSpell) == SPELL_CAST_OK)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: taunt swap: %s takes %s from %s (%.1f s after the swap spell)",
                me->GetName(), pSpell->SpellName[0].c_str(), GetLogName(pBoss).c_str(), pHit->GetName(),
                WorldTimer::getMSTimeDiffToNow(pHitAI->m_swapHitMs) / 1000.0f);
            // 27 (test 01:20: 3 tanks taunted one after another as each one's taunt went on cooldown): one taunt per hit.
            pHitAI->m_swapHitMs = 0;
            if (me->GetVictim() != pBoss)
                me->Attack(pBoss, true);
            StartSwapHealPause(pBoss, pHit);
            return true;
        }
    return false;
}

// 2026-11-17 (user Firemaw: "After each taunt swap: 2 s HoTs only. A tank below 30% gets a direct heal at once."): this tank
// just taunted the boss off another tank.
void PartyBotAI::StartSwapHealPause(Unit const* pBoss, Unit const* pFrom)
{
    m_swapTauntMs = WorldTimer::getMSTime();
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Heal] taunt swap (%s took %s from %s): healers pause direct heals %u s (HoTs only; a tank below %.0f%% is healed)",
        me->GetName(), GetLogName(pBoss).c_str(), pFrom ? pFrom->GetName() : "-", PB_SWAP_HEAL_PAUSE_MS / 1000, PB_SWAP_HEAL_TANK_PCT);
}

// 2026-11-17 (plan line tankswap ... every <s>): true while the boss casts a swap spell, or when his next one is due within
// leadSeconds (fixed timer: first <s> after the pull, then <s> after each cast start). Without "every": only while casting.
// Every tank in combat updates it each tick (UpdateTauntSwap), from the pull on: fight start and each swap cast start per boss.
static std::map<ObjectGuid, uint32> s_swapFightStartMs, s_swapCastStartMs;
void PartyBotAI::TrackSwapTimer(Creature* pBoss) const
{
    ObjectGuid const guid = pBoss->GetObjectGuid();
    uint32 const now = WorldTimer::getMSTime();
    if (!pBoss->IsInCombat())
    {
        s_swapFightStartMs.erase(guid);
        s_swapCastStartMs.erase(guid);
        return;
    }
    s_swapFightStartMs.emplace(guid, now);
    if (Spell const* pCast = pBoss->GetCurrentSpell(CURRENT_GENERIC_SPELL))
        if (IsBossSwapSpell(m_leaderGuid, pCast->m_spellInfo->Id))
        {
            auto const itr = s_swapCastStartMs.find(guid);
            if (itr == s_swapCastStartMs.end() || WorldTimer::getMSTimeDiff(itr->second, now) > 5000)
                s_swapCastStartMs[guid] = now; // this cast's start
        }
}

bool PartyBotAI::IsSwapTauntDue(Creature* pBoss, float leadSeconds) const
{
    TrackSwapTimer(pBoss);
    if (!pBoss->IsInCombat())
        return false;
    if (Spell const* pCast = pBoss->GetCurrentSpell(CURRENT_GENERIC_SPELL))
        if (IsBossSwapSpell(m_leaderGuid, pCast->m_spellInfo->Id))
            return true;
    ObjectGuid const guid = pBoss->GetObjectGuid();
    uint32 const now = WorldTimer::getMSTime();
    uint32 const fightStart = s_swapFightStartMs[guid];
    auto const itr = s_swapCastStartMs.find(guid);
    bool pullOnSpot = false, tanksOnSpot = false;
    uint32 every = 0;
    GetBossSpotRules(m_leaderGuid, pullOnSpot, tanksOnSpot, every);
    if (!every)
        return false;
    uint32 const last = itr != s_swapCastStartMs.end() ? itr->second : fightStart;
    int32 const untilNext = int32(every * IN_MILLISECONDS) - int32(WorldTimer::getMSTimeDiff(last, now));
    return untilNext <= int32(leadSeconds * IN_MILLISECONDS);
}

// 2026-11-17 (plan line pull tank onspot): the boss attacks a tank that stands on spot mt (PB_HOLD_SPOT_TOLERANCE) and
// reaches it with his melee.
bool PartyBotAI::IsBossOnMtSpot(Unit* pBoss) const
{
    Unit* pVictim = pBoss ? pBoss->GetVictim() : nullptr;
    if (!pVictim || !pVictim->IsAlive() || GetSlotOf(GetTankSlots(), pVictim) == PB_TANK_SLOT_NONE)
        return false;
    std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
    PartyBotSpot const* pMt = FindSpot(spots, "mt");
    return pMt && pVictim->GetDistance(pMt->x, pMt->y, pMt->z, SizeFactor::None) <= PB_HOLD_SPOT_TOLERANCE &&
        pBoss->CanReachWithMeleeAutoAttack(pVictim);
}

// 2026-11-17 (user Firemaw, plan line tanks onspot: "After the knockback, the MT returns to spot mt and re-taunts."): the tank
// holding spot mt, back on that spot, taunts the boss off another tank once his swap spell is over (not while it is below the
// taunt-off health: then the other tank keeps him).
bool PartyBotAI::UpdateMtRetaunt()
{
    if (m_role != ROLE_TANK || !me->IsAlive() || !me->IsInCombat() || !m_holdPosition || m_roleSpotName != "mt" ||
        WaitsForMtSpot())
        return false;
    bool pullOnSpot = false, tanksOnSpot = false;
    uint32 every = 0;
    GetBossSpotRules(m_leaderGuid, pullOnSpot, tanksOnSpot, every);
    if (!tanksOnSpot)
        return false;
    Creature* pBoss = FindWorldBossNear(me, 100.0f);
    if (!pBoss || !pBoss->IsInCombat())
        return false;
    Unit* pVictim = pBoss->GetVictim();
    if (!pVictim || pVictim == me || GetSlotOf(GetTankSlots(), pVictim) == PB_TANK_SLOT_NONE)
        return false; // he is on this tank, or on a non-tank (UpdateSpotRescueTaunt)
    if (Spell const* pCast = pBoss->GetCurrentSpell(CURRENT_GENERIC_SPELL))
        if (IsBossSwapSpell(m_leaderGuid, pCast->m_spellInfo->Id))
            return false; // the swap spell still runs
    if (IsSwapTauntDue(pBoss, PB_PRE_SWAP_TAUNT_S + 1.0f))
        return false; // 16:1x: OT1 has him on purpose until the swap spell landed
    if (me->GetHealthPercent() < PB_TAUNT_OFF_PCT || me->GetDistance(m_holdX, m_holdY, m_holdZ, SizeFactor::None) > PB_HOLD_SPOT_TOLERANCE ||
        me->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL) || !me->CanReachWithMeleeAutoAttack(pBoss) || !HasTauntReady(pBoss))
        return false;
    for (auto const& pSpell : m_spellListTaunt)
        if (!pSpell->IsAreaOfEffectSpell() && CanTryToCastSpell(pBoss, pSpell) && DoCastSpell(pBoss, pSpell) == SPELL_CAST_OK)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: back on spot mt, %s takes %s back from %s", me->GetName(),
                pSpell->SpellName[0].c_str(), GetLogName(pBoss).c_str(), pVictim->GetName());
            if (me->GetVictim() != pBoss)
                me->Attack(pBoss, true);
            StartSwapHealPause(pBoss, pVictim);
            return true;
        }
    return false;
}

// 2026-11-17 (user Firemaw, plan line tanks onspot: tanks never leave their spot): the boss attacks a non-tank: the first tank
// (slot order MT, OT1, ..) that reaches him from where it stands (not hiding, taunt ready) taunts him. Nobody runs out.
bool PartyBotAI::UpdateSpotRescueTaunt()
{
    if (m_role != ROLE_TANK || !me->IsAlive() || !me->IsInCombat() || m_hiding || WaitsForMtSpot() || !IsOnFrontSpot() || !IsStandingOnSpot())
        return false;
    bool pullOnSpot = false, tanksOnSpot = false;
    uint32 every = 0;
    GetBossSpotRules(m_leaderGuid, pullOnSpot, tanksOnSpot, every);
    if (!tanksOnSpot)
        return false;
    Creature* pBoss = FindWorldBossNear(me, 100.0f);
    Group* pGroup = me->GetGroup();
    if (!pBoss || !pBoss->IsInCombat() || !pGroup)
        return false;
    Unit* pVictim = pBoss->GetVictim();
    PartyBotTankSlotMap const& slots = GetTankSlots();
    if (!pVictim || GetSlotOf(slots, pVictim) != PB_TANK_SLOT_NONE)
        return false;
    Player* pFirst = nullptr;
    uint8 firstSlot = PB_TANK_SLOT_NONE;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || !pMember->IsAlive() || !pMember->IsInMap(me))
            continue;
        PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI());
        uint8 const slot = GetSlotOf(slots, pMember);
        if (!pAI || pAI->m_role != ROLE_TANK || slot == PB_TANK_SLOT_NONE || pAI->m_hiding || !pAI->IsOnFrontSpot() || !pAI->IsStandingOnSpot() ||
            pMember->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL) || !pMember->CanReachWithMeleeAutoAttack(pBoss) ||
            !pAI->HasTauntReady(pBoss))
            continue;
        if (!pFirst || slot < firstSlot)
        {
            pFirst = pMember;
            firstSlot = slot;
        }
    }
    if (pFirst != me)
        return false;
    for (auto const& pSpell : m_spellListTaunt)
        if (!pSpell->IsAreaOfEffectSpell() && CanTryToCastSpell(pBoss, pSpell) && DoCastSpell(pBoss, pSpell) == SPELL_CAST_OK)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: %s takes %s from %s (not a tank), from spot %s", me->GetName(),
                pSpell->SpellName[0].c_str(), GetLogName(pBoss).c_str(), pVictim->GetName(),
                m_roleSpotName.empty() ? "-" : m_roleSpotName.c_str());
            if (me->GetVictim() != pBoss)
                me->Attack(pBoss, true);
            return true;
        }
    return false;
}

// 2026-11-17 15:1x (Firemaw stepped toward OT1 that taunted while walking in from the backup spot): tanks onspot: a tank taunts
// only standing on its spot (PB_HOLD_SPOT_TOLERANCE); true without tanks onspot or without a spot.
bool PartyBotAI::IsStandingOnSpot() const
{
    bool pullOnSpot = false, tanksOnSpot = false;
    uint32 every = 0;
    GetBossSpotRules(m_leaderGuid, pullOnSpot, tanksOnSpot, every);
    if (!tanksOnSpot || !m_holdPosition || m_roleSpotName.empty())
        return true;
    return me->GetDistance(m_holdX, m_holdY, m_holdZ, SizeFactor::None) <= PB_HOLD_SPOT_TOLERANCE;
}

bool PartyBotAI::IsOnFrontSpot() const
{
    bool pullOnSpot = false, tanksOnSpot = false;
    uint32 every = 0;
    GetBossSpotRules(m_leaderGuid, pullOnSpot, tanksOnSpot, every);
    if (!tanksOnSpot)
        return true;
    // 16:3x (user: OT1's spot is where the healers see it; it was 9.5 yd from spot boss and never taunted): the front tanks are
    // the tanks on spots mt and ot1 (user design); whether one reaches the boss is checked where it taunts.
    return m_roleSpotName == "mt" || m_roleSpotName == "ot1";
}

// 2026-11-17 16:1x (user Firemaw: "make Offtank taunt right before buffet happens ... 3 second so he has time to do aoe taunt"):
// the lowest-slot front ot tank (on its spot, not hiding, in reach) taunts the boss off the tank on spot mt when the swap spell
// is due within PB_PRE_SWAP_TAUNT_S; single-target taunts first, then the area taunt (Challenging Shout), again until the boss
// attacks it or the cast starts. The MT takes him back after the swap spell landed (UpdateMtRetaunt).
// 2026-11-17 17:2x (user, kill 17:10: Firemaw stood 7 yd off spot boss, OT1 9.8 yd away on its spot never reached him, no
// pre-taunt for 3 min, every Wing Buffet sent him to a DPS: "the OT who is gonna taunt doesn't move forward to be ready to grab
// him ... so he can get him closer to his ot spot"): out of his reach, OT1 steps in PB_PRE_SWAP_WALK_S before the taunt time,
// waits there, taunts, then walks back to spot ot1 (the hold-spot return) and he follows it.
bool PartyBotAI::UpdatePreSwapTaunt()
{
    auto const endStepIn = [this](char const* why)
    {
        if (!m_preSwapStepIn)
            return;
        m_preSwapStepIn = false;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: pre-taunt step-in ends (%s), back to spot %s (%.1f yd)", me->GetName(), why,
            m_roleSpotName.empty() ? "-" : m_roleSpotName.c_str(), me->GetDistance(m_holdX, m_holdY, m_holdZ, SizeFactor::None));
        if (me->IsMoving())
        {
            me->StopMoving();
            me->GetMotionMaster()->Clear(false, true);
            me->GetMotionMaster()->MoveIdle();
        }
    };
    bool pullOnSpot = false, tanksOnSpot = false;
    uint32 every = 0;
    GetBossSpotRules(m_leaderGuid, pullOnSpot, tanksOnSpot, every);
    if (!tanksOnSpot || !every || m_role != ROLE_TANK || !me->IsAlive() || !me->IsInCombat() || m_hiding || WaitsForMtSpot() ||
        m_roleSpotName == "mt" || !IsOnFrontSpot() || me->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL) ||
        (!m_preSwapStepIn && !IsStandingOnSpot()))
    {
        endStepIn("no pre-taunt now");
        return false;
    }
    Creature* pBoss = FindWorldBossNear(me, 100.0f);
    Group* pGroup = me->GetGroup();
    if (!pBoss || !pBoss->IsInCombat() || !pGroup)
    {
        endStepIn("boss gone");
        return false;
    }
    if (Spell const* pCast = pBoss->GetCurrentSpell(CURRENT_GENERIC_SPELL))
        if (IsBossSwapSpell(m_leaderGuid, pCast->m_spellInfo->Id))
        {
            endStepIn("swap spell cast started");
            return false; // too late: the cast-start swap (UpdateTauntSwap) is the fallback
        }
    if (!IsSwapTauntDue(pBoss, PB_PRE_SWAP_TAUNT_S + PB_PRE_SWAP_WALK_S))
    {
        m_preSwapTauntMs = 0;
        endStepIn("swap spell not due");
        return false;
    }
    Unit* pVictim = pBoss->GetVictim();
    PartyBotAI const* pVictimAI = pVictim && pVictim->IsPlayer() ? dynamic_cast<PartyBotAI const*>(static_cast<Player*>(pVictim)->AI()) : nullptr;
    if (!pVictim || pVictim == me || !pVictimAI || pVictimAI->m_roleSpotName != "mt")
    {
        endStepIn(pVictim == me ? "he attacks it" : "he is not on the MT");
        return false; // he is not on the tank of spot mt
    }
    // The first front ot tank in slot order does it.
    PartyBotTankSlotMap const& slots = GetTankSlots();
    Player* pFirst = nullptr;
    uint8 firstSlot = PB_TANK_SLOT_NONE;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || !pMember->IsAlive() || !pMember->IsInMap(me))
            continue;
        PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI());
        uint8 const slot = GetSlotOf(slots, pMember);
        if (!pAI || pAI->m_role != ROLE_TANK || slot == PB_TANK_SLOT_NONE || pAI->m_hiding || pAI->m_roleSpotName == "mt" ||
            !pAI->IsOnFrontSpot() || (!pAI->m_preSwapStepIn && !pAI->IsStandingOnSpot()) ||
            pMember->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
            continue;
        if (!pFirst || slot < firstSlot)
        {
            pFirst = pMember;
            firstSlot = slot;
        }
    }
    if (pFirst != me)
    {
        endStepIn("another tank does it");
        return false;
    }
    bool tauntReady = false;
    for (auto const& pSpell : m_spellListTaunt)
        tauntReady = tauntReady || me->IsSpellReady(pSpell);
    if (!tauntReady)
    {
        endStepIn("no taunt ready");
        return false;
    }
    if (!me->CanReachWithMeleeAutoAttack(pBoss))
    {
        if (!m_preSwapStepIn)
        {
            m_preSwapStepIn = true;
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: steps in to %s for the pre-taunt (%.1f yd, out of his reach on spot %s)",
                me->GetName(), GetLogName(pBoss).c_str(), me->GetDistance(pBoss, SizeFactor::None), m_roleSpotName.c_str());
        }
        if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() != CHASE_MOTION_TYPE)
            me->GetMotionMaster()->MoveChase(pBoss, 1.0f, 0.0f);
        return true;
    }
    if (m_preSwapStepIn && me->IsMoving())
    {
        me->StopMoving();
        me->GetMotionMaster()->Clear(false, true);
        me->GetMotionMaster()->MoveIdle();
        me->SetFacingToObject(pBoss);
        if (me->GetVictim() != pBoss)
            me->Attack(pBoss, true);
    }
    if (!IsSwapTauntDue(pBoss, PB_PRE_SWAP_TAUNT_S))
        return m_preSwapStepIn; // stepped in: waits in his reach for the taunt time; on its spot: normal fighting
    // 2026-11-17 (16:34:12, 16:43:47: Challenging Shout went out in the tick after the Taunt, before the Taunt had landed = 10 min
    // cooldown wasted): another taunt only PB_PRE_SWAP_RETRY_MS after the first, if he still is on the MT then.
    if (m_preSwapTauntMs && WorldTimer::getMSTimeDiffToNow(m_preSwapTauntMs) < PB_PRE_SWAP_RETRY_MS)
        return m_preSwapStepIn;
    // Single-target taunts first, then the area taunt.
    for (int pass = 0; pass < 2; ++pass)
        for (auto const& pSpell : m_spellListTaunt)
            if (pSpell->IsAreaOfEffectSpell() == (pass == 1) && CanTryToCastSpell(pBoss, pSpell))
            {
                if (DoCastSpell(pBoss, pSpell) != SPELL_CAST_OK)
                    continue;
                bool const first = !m_preSwapTauntMs;
                if (first)
                    m_preSwapTauntMs = WorldTimer::getMSTime();
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: %s %s off %s before the swap spell (%s)", me->GetName(),
                    pSpell->SpellName[0].c_str(), GetLogName(pBoss).c_str(), pVictim->GetName(),
                    first ? "3 s ahead" : "again: the first taunt did not take him");
                if (me->GetVictim() != pBoss)
                    me->Attack(pBoss, true);
                StartSwapHealPause(pBoss, pVictim);
                return true;
            }
    return m_preSwapStepIn;
}

// 2026-11-17 16:1x (user: "Every tank who is tanking Firemaw when MT is dead takes his spot. Only OT1 during taunt offs stays
// where he is."): no living tank holds spot mt and the boss attacks this tank: it takes spot mt (its old spot is filled by the
// backup takeover). While the MT lives nothing moves (OT1 keeps its spot in swaps and taunt-offs).
void PartyBotAI::UpdateTakeMtSpot()
{
    bool pullOnSpot = false, tanksOnSpot = false;
    uint32 every = 0;
    GetBossSpotRules(m_leaderGuid, pullOnSpot, tanksOnSpot, every);
    if (!tanksOnSpot || m_role != ROLE_TANK || !me->IsAlive() || !me->IsInCombat() || m_roleSpotName == "mt" || !m_holdPosition)
        return;
    Creature* pBoss = FindWorldBossNear(me, 100.0f);
    Group* pGroup = me->GetGroup();
    if (!pBoss || !pBoss->IsInCombat() || pBoss->GetVictim() != me || !pGroup)
        return;
    // 2026-11-17 (every pull and 16:35:08 "takes spot mt from spot -"): the MT has no spot name while it pulls, brings him back
    // (spot grab) or stands on a prepare spot; it still is the MT. A tank without a spot name counts for its slot's spot.
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        if (Player* pMember = itr->getSource())
            if (pMember->IsAlive() && pMember->IsInMap(me))
                if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                    if (pAI->m_role == ROLE_TANK && (pAI->m_roleSpotName.empty() ? pAI->GetRoleSpotName() : pAI->m_roleSpotName) == "mt")
                        return; // the MT (or a tank that took its spot) lives
    std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
    PartyBotSpot const* pMt = FindSpot(spots, "mt");
    if (!pMt)
        return;
    float x = pMt->x, y = pMt->y, z = pMt->z;
    GetOwnSpotPoint(*pMt, x, y, z);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: no living MT, %s attacks it: takes spot mt from spot %s (%.1f yd)", me->GetName(),
        GetLogName(pBoss).c_str(), m_roleSpotName.empty() ? "-" : m_roleSpotName.c_str(), me->GetDistance(x, y, z, SizeFactor::None));
    if (m_hiding)
        m_hiding = false;
    OrderHoldSpot(me->GetMapId(), x, y, z);
    m_roleSpotName = "mt";
    m_homeSpot = false;
    m_homeHoldInFight = false;
    m_roleSpotLeash = false;
    if (me->GetVictim() != pBoss)
        me->Attack(pBoss, true);
}

bool PartyBotAI::IsTauntOffCooldown() const
{
    for (auto const& pSpell : m_spellListTaunt)
        if (!pSpell->IsAreaOfEffectSpell() && me->IsSpellReady(pSpell))
            return true;
    return false;
}

// 2026-11-17 13:4x (user Firemaw, tanks onspot exception): see the header. The tank chosen is the lowest slot (MT, OT1, OT2, ..)
// that is alive, can act and has Taunt off cooldown, hiding or not. Nobody walks while a tank reaches him from its spot
// (UpdateSpotRescueTaunt taunts there). The walk ends with the taunt (back to the own spot: ReturnToHoldSpot, he follows),
// when a tank has him, or when this tank's Taunt is on cooldown (the next tank goes).
bool PartyBotAI::UpdateSpotFetch()
{
    auto const endFetch = [this](char const* why)
    {
        if (m_fetchBossGuid.IsEmpty())
            return;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: fetch ends (%s, +%.1f s), back to spot %s (%.1f yd)", me->GetName(), why,
            WorldTimer::getMSTimeDiffToNow(m_fetchStartMs) / 1000.0f, m_roleSpotName.empty() ? "-" : m_roleSpotName.c_str(),
            me->GetDistance(m_holdX, m_holdY, m_holdZ, SizeFactor::None));
        m_fetchBossGuid.Clear();
        if (me->IsMoving())
        {
            me->StopMoving();
            me->GetMotionMaster()->Clear(false, true);
            me->GetMotionMaster()->MoveIdle();
        }
    };
    bool pullOnSpot = false, tanksOnSpot = false;
    uint32 every = 0;
    GetBossSpotRules(m_leaderGuid, pullOnSpot, tanksOnSpot, every);
    if (m_role != ROLE_TANK || !me->IsAlive() || !me->IsInCombat() || !tanksOnSpot || WaitsForMtSpot() || !m_holdPosition)
    {
        endFetch("no fetch now");
        return false;
    }
    Creature* pBoss = FindWorldBossNear(me, 100.0f);
    Group* pGroup = me->GetGroup();
    if (!pBoss || !pBoss->IsInCombat() || !pGroup)
    {
        endFetch("boss gone or out of combat");
        return false;
    }
    PartyBotTankSlotMap const& slots = GetTankSlots();
    Unit* pVictim = pBoss->GetVictim();
    // 2026-11-17 15:0x: a tank on a backup spot counts as "not a tank" here (he must not stay in the doorway).
    PartyBotAI const* pVictimAI = pVictim && pVictim->IsPlayer() ? dynamic_cast<PartyBotAI const*>(static_cast<Player*>(pVictim)->AI()) : nullptr;
    bool const onFrontTank = pVictim && GetSlotOf(slots, pVictim) != PB_TANK_SLOT_NONE && (!pVictimAI || pVictimAI->IsOnFrontSpot());
    if (!pVictim || onFrontTank)
    {
        endFetch(pVictim ? "a tank has him" : "he attacks nobody");
        return false;
    }
    // 2026-11-17 (Chromaggus lever pull): while the MT waits on spot mtpull (he follows the lever rogue first) nobody fetches.
    if (HasSpotPull() || (pVictimAI && pVictimAI->m_leverJob != PB_LEVER_JOB_NONE))
    {
        endFetch("the MT's lever pull runs");
        return false;
    }
    if (!IsOnFrontSpot())
        return false; // backups never walk out
    if (m_fetchBossGuid.IsEmpty())
    {
        Player* pFetcher = nullptr;
        uint8 fetcherSlot = PB_TANK_SLOT_NONE;
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        {
            Player* pMember = itr->getSource();
            if (!pMember || !pMember->IsAlive() || !pMember->IsInMap(me))
                continue;
            PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI());
            uint8 const slot = GetSlotOf(slots, pMember);
            if (!pAI || pAI->m_role != ROLE_TANK || slot == PB_TANK_SLOT_NONE || pMember->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL) ||
                !pAI->IsOnFrontSpot() || pMember == pVictim)
                continue;
            if (!pAI->m_hiding && pMember->CanReachWithMeleeAutoAttack(pBoss) && pAI->HasTauntReady(pBoss))
                return false; // a tank taunts him from its spot (UpdateSpotRescueTaunt)
            if (!pAI->IsTauntOffCooldown() || pAI->WaitsForMtSpot())
                continue;
            if (!pFetcher || slot < fetcherSlot)
            {
                pFetcher = pMember;
                fetcherSlot = slot;
            }
        }
        if (pFetcher != me)
            return false;
        m_fetchBossGuid = pBoss->GetObjectGuid();
        m_fetchStartMs = WorldTimer::getMSTime();
        if (m_hiding)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Hide] %s: back to the fight (fetches %s)", me->GetName(), GetLogName(pBoss).c_str());
            m_hiding = false;
        }
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s (%s): %s is on %s (not a tank), no tank reaches him: walks to taunt range (%.1f yd)",
            me->GetName(), GetTankSlotName(fetcherSlot).c_str(), GetLogName(pBoss).c_str(), pVictim->GetName(),
            me->GetDistance(pBoss, SizeFactor::None));
    }
    if (pBoss->GetObjectGuid() != m_fetchBossGuid)
    {
        endFetch("another boss");
        return false;
    }
    if (!IsTauntOffCooldown())
    {
        endFetch("Taunt on cooldown: the next tank goes");
        return false;
    }
    for (auto const& pSpell : m_spellListTaunt)
        if (!pSpell->IsAreaOfEffectSpell() && CanTryToCastSpell(pBoss, pSpell))
        {
            if (DoCastSpell(pBoss, pSpell) != SPELL_CAST_OK)
                return true; // global cooldown: next tick
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: %s takes %s from %s (not a tank) after a %.1f s walk", me->GetName(),
                pSpell->SpellName[0].c_str(), GetLogName(pBoss).c_str(), pVictim->GetName(),
                WorldTimer::getMSTimeDiffToNow(m_fetchStartMs) / 1000.0f);
            if (me->GetVictim() != pBoss)
                me->Attack(pBoss, true);
            endFetch("taunted");
            return false;
        }
    // Out of taunt range (or sight): walk toward him.
    if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() != CHASE_MOTION_TYPE)
        me->GetMotionMaster()->MoveChase(pBoss, 1.0f, 0.0f);
    return true;
}

// 2026-11-17 (user Firemaw: MT and OT1 rotate, OT2-OT5 wait out of his reach as backups; "build the backup takeover,
// saved spots only"): front tank spots = spot mt and every ot spot within the boss's melee reach of spot boss (taunt
// is melee range in 1.12). A tank on a spot out of his reach is a backup. Front spots that no living tank holds are
// filled by the living backups in slot order (OT2 first), each walking to that saved spot and holding it; the taunt
// swap then uses it like any tank in reach. Once a second, in a boss fight with a plan on.
#define PB_BACKUP_CHECK_MS 1000
void PartyBotAI::UpdateBackupTakeover()
{
    if (m_role != ROLE_TANK || !me->IsAlive() || !me->IsInCombat() || !m_holdPosition || m_roleSpotName.empty() ||
        !HasActiveBossProfile(m_leaderGuid))
        return;
    if (m_backupCheckMs && WorldTimer::getMSTimeDiffToNow(m_backupCheckMs) < PB_BACKUP_CHECK_MS)
        return;
    m_backupCheckMs = WorldTimer::getMSTime();
    Creature* pBoss = FindWorldBossNear(me, 100.0f);
    Group* pGroup = me->GetGroup();
    std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
    PartyBotSpot const* pBossSpot = FindSpot(spots, "boss");
    if (!pBoss || !pBoss->IsInCombat() || !pGroup || !pBossSpot)
        return;
    float const reach = pBoss->GetCombatReach() + me->GetCombatReach() + 4.0f / 3.0f;
    auto const isFront = [&](std::string const& name)
    {
        PartyBotSpot const* pSpot = FindSpot(spots, name.c_str());
        if (!pSpot)
            return false;
        if (name == "mt")
            return true;
        if (name.size() < 3 || name.compare(0, 2, "ot") != 0 || !std::isdigit(static_cast<unsigned char>(name[2])))
            return false;
        // 2026-11-17 16:3x: tanks onspot: the front spots are mt and ot1 by name (user design), wherever they are saved.
        bool takePullOnSpot = false, takeTanksOnSpot = false;
        uint32 takeEvery = 0;
        GetBossSpotRules(m_leaderGuid, takePullOnSpot, takeTanksOnSpot, takeEvery);
        if (takeTanksOnSpot)
            return name == "ot1";
        return std::sqrt(std::pow(pSpot->x - pBossSpot->x, 2.0f) + std::pow(pSpot->y - pBossSpot->y, 2.0f)) <= reach;
    };
    // The front spot a living tank stands for: its current spot, else (still on the pull or a prepare spot: self-test
    // 10:00, the puller's spot mt counted as free and a backup took it) its slot's fight spot.
    auto const frontOf = [&isFront](PartyBotAI const* pAI)
    {
        if (isFront(pAI->m_roleSpotName))
            return pAI->m_roleSpotName;
        std::string const slotSpot = pAI->GetRoleSpotName();
        return isFront(slotSpot) ? slotSpot : std::string();
    };
    if (!frontOf(this).empty())
        return; // a front tank
    PartyBotTankSlotMap const& slots = GetTankSlots();
    std::set<std::string> held;
    std::vector<std::pair<uint8, ObjectGuid>> backups; // living backups by slot
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        if (Player* pMember = itr->getSource())
            if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                if (pAI->m_role == ROLE_TANK && pMember->IsAlive() && pMember->IsInMap(me))
                {
                    std::string const front = frontOf(pAI);
                    if (!front.empty())
                        held.insert(front);
                    else if (!pAI->m_roleSpotName.empty())
                        backups.push_back({ GetSlotOf(slots, pMember), pMember->GetObjectGuid() });
                }
    std::sort(backups.begin(), backups.end());
    std::vector<std::string> vacant;
    for (PartyBotSpot const& spot : spots)
        if (isFront(spot.name) && !held.count(spot.name) && std::find(vacant.begin(), vacant.end(), spot.name) == vacant.end())
            vacant.push_back(spot.name);
    // 2026-11-17 16:1x (user): a dead MT's spot goes to the tank the boss attacks (UpdateTakeMtSpot), not to a backup.
    if (pBoss->GetVictim() && pBoss->GetVictim()->IsAlive() && GetSlotOf(slots, pBoss->GetVictim()) != PB_TANK_SLOT_NONE)
        vacant.erase(std::remove(vacant.begin(), vacant.end(), std::string("mt")), vacant.end());
    std::sort(vacant.begin(), vacant.end(), [](std::string const& a, std::string const& b)
        { return a == "mt" ? b != "mt" : b == "mt" ? false : a < b; }); // mt first, then ot1, ot2, ..
    size_t index = 0;
    while (index < backups.size() && backups[index].second != me->GetObjectGuid())
        ++index;
    if (index >= backups.size() || index >= vacant.size())
        return;
    std::string const name = vacant[index];
    PartyBotSpot const* pSpot = FindSpot(spots, name.c_str());
    float x = pSpot->x, y = pSpot->y, z = pSpot->z;
    GetOwnSpotPoint(*pSpot, x, y, z);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s (%s): backup takes front spot %s (no living tank holds it), walks %.1f yd from spot %s",
        me->GetName(), GetTankSlotName(GetSlotOf(slots, me)).c_str(), name.c_str(), me->GetDistance(x, y, z, SizeFactor::None),
        m_roleSpotName.c_str());
    if (m_hiding)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Hide] %s: back to the fight (backup takes spot %s)", me->GetName(), name.c_str());
        m_hiding = false;
    }
    OrderHoldSpot(me->GetMapId(), x, y, z);
    m_roleSpotName = name;
    m_homeSpot = name != "mt" && GetBossHomeSpots(m_leaderGuid);
    m_homeHoldInFight = m_homeSpot;
    m_roleSpotLeash = false;
}

// 2026-11-17 13:5x (user Firemaw, plan line rotate <stacks>): "when the front tank that isn't holding Firemaw (OT1) reaches the
// rotation stack value, and no taunt is due within the next few seconds, the next ready tank (OT2, then OT3...) takes over OT1's
// spot and taunt job. OT1 goes to the tank hide spot and becomes a backup when its stacks are gone." Run by the backup that takes
// over (the lowest slot that is not hiding, below the stack value, with Taunt off cooldown): it swaps saved spots with the
// stacked tank (that one gets the backup spot and hides now). A taunt is due = the swap spell within this backup's walk +
// PB_HIDE_TAUNT_MARGIN_S, or being cast. Once a second, tanks onspot, boss held by a tank.
bool PartyBotAI::UpdateTankRotation()
{
    if (m_role != ROLE_TANK || !me->IsAlive() || !me->IsInCombat() || !m_holdPosition || m_roleSpotName.empty() || m_hiding ||
        WaitsForMtSpot() || me->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
        return false;
    uint8 const rotate = GetBossRotateStacks(m_leaderGuid);
    uint32 aura = 0;
    uint8 stacks = 0, healerStacks = 0;
    if (!rotate || !GetBossHide(m_leaderGuid, aura, stacks, healerStacks))
        return false;
    if (m_rotateCheckMs && WorldTimer::getMSTimeDiffToNow(m_rotateCheckMs) < 1000)
        return false;
    m_rotateCheckMs = WorldTimer::getMSTime();
    Creature* pBoss = FindWorldBossNear(me, 100.0f);
    Group* pGroup = me->GetGroup();
    PartyBotTankSlotMap const& slots = GetTankSlots();
    if (!pBoss || !pBoss->IsInCombat() || !pGroup || !pBoss->GetVictim() || GetSlotOf(slots, pBoss->GetVictim()) == PB_TANK_SLOT_NONE)
        return false;
    std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
    PartyBotSpot const* pBossSpot = FindSpot(spots, "boss");
    if (!pBossSpot)
        return false;
    float const reach = pBoss->GetCombatReach() + me->GetCombatReach() + 4.0f / 3.0f;
    auto const isFrontOt = [&](std::string const& name)
    {
        (void)reach;
        return name == "ot1" && FindSpot(spots, name.c_str()) != nullptr; // 16:3x: front by name (MT + OT1)
    };
    auto const stacksOf = [aura](Player const* pPlayer)
    {
        SpellAuraHolder const* pHolder = pPlayer->GetSpellAuraHolder(aura);
        return pHolder ? pHolder->GetStackAmount() : 0u;
    };
    if (m_roleSpotName == "mt" || isFrontOt(m_roleSpotName) || stacksOf(me) >= rotate || !IsTauntOffCooldown())
        return false; // only a ready backup takes over
    PartyBotAI* pOldAI = nullptr;
    Player* pOld = nullptr;
    Player* pFirst = nullptr;
    uint8 firstSlot = PB_TANK_SLOT_NONE;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || !pMember->IsAlive() || !pMember->IsInMap(me))
            continue;
        PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI());
        uint8 const slot = GetSlotOf(slots, pMember);
        if (!pAI || pAI->m_role != ROLE_TANK || slot == PB_TANK_SLOT_NONE || pAI->m_roleSpotName.empty())
            continue;
        if (isFrontOt(pAI->m_roleSpotName))
        {
            if (!pOld && pMember != pBoss->GetVictim() && stacksOf(pMember) >= rotate)
            {
                pOld = pMember;
                pOldAI = pAI;
            }
            continue;
        }
        if (pAI->m_roleSpotName == "mt" || pAI->m_hiding || stacksOf(pMember) >= rotate || !pAI->IsTauntOffCooldown() ||
            pMember->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
            continue;
        if (!pFirst || slot < firstSlot)
        {
            pFirst = pMember;
            firstSlot = slot;
        }
    }
    if (!pOld || pFirst != me)
        return false;
    PartyBotSpot const* pFront = FindSpot(spots, pOldAI->m_roleSpotName.c_str());
    if (!pFront)
        return false;
    float x = pFront->x, y = pFront->y, z = pFront->z;
    GetOwnSpotPoint(*pFront, x, y, z);
    float const walk = me->GetDistance(x, y, z, SizeFactor::None) / std::max(1.0f, me->GetSpeed(MOVE_RUN)) + PB_HIDE_TAUNT_MARGIN_S;
    if (IsSwapTauntDue(pBoss, walk))
        return false; // a taunt comes before this tank would be there
    std::string const frontName = pOldAI->m_roleSpotName;
    std::string const backupName = m_roleSpotName;
    float const bx = m_holdX, by = m_holdY, bz = m_holdZ;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s (%s): rotation: takes spot %s and its taunt job from %s (%u stacks, rotate at %u), walks %.1f yd; %s hides and holds spot %s",
        me->GetName(), GetTankSlotName(firstSlot).c_str(), frontName.c_str(), pOld->GetName(), stacksOf(pOld), uint32(rotate),
        me->GetDistance(x, y, z, SizeFactor::None), pOld->GetName(), backupName.c_str());
    // The stacked tank: the backup spot, hides now (UpdateStackHide), comes back there once clean.
    pOldAI->m_roleSpotName = backupName;
    pOldAI->m_holdX = bx; pOldAI->m_holdY = by; pOldAI->m_holdZ = bz;
    pOldAI->m_returningToHoldSpot = false;
    pOldAI->m_homeSpot = false;
    pOldAI->m_rotateHide = true;
    // This tank: the front spot (like a backup takeover).
    OrderHoldSpot(me->GetMapId(), x, y, z);
    m_roleSpotName = frontName;
    m_homeSpot = GetBossHomeSpots(m_leaderGuid);
    m_homeHoldInFight = m_homeSpot;
    m_roleSpotLeash = false;
    return false;
}

// 28 stage 4 (user 2026-11-16): the pulling tank stays on the pull spot. It shoots its ranged weapon only when the boss is in
// range, in sight and walking toward it (his distance shrank over the last half second) or standing still, with no other enemy within
// PB_SPOTPULL_TRASH_DIST of him (never pull trash). A shot that did not start the fight is repeated under the same rule.
// Without a ranged weapon it waits until the boss sees it. Always true (the job goes on until the boss fights or timeout).
bool PartyBotAI::UpdateTankPullShot(Unit* pBoss, float sinceStart)
{
    float const dist = me->GetDistance(pBoss, SizeFactor::None);
    uint32 const now = WorldTimer::getMSTime();
    bool approaching = false;
    if (!m_spotPullDistMs || WorldTimer::getMSTimeDiff(m_spotPullDistMs, now) >= 500)
    {
        approaching = m_spotPullDistMs && dist < m_spotPullDist - 0.3f;
        m_spotPullApproaching = approaching;
        m_spotPullDist = dist;
        m_spotPullDistMs = now ? now : 1;
    }
    else
        approaching = m_spotPullApproaching;

    auto const waitLog = [&](char const* why)
    {
        if (m_spotPullWaitLogMs && WorldTimer::getMSTimeDiffToNow(m_spotPullWaitLogMs) < 10000)
            return;
        m_spotPullWaitLogMs = WorldTimer::getMSTime();
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: waits on the pull spot: %s (%s %.1f yd, +%.0f s)", me->GetName(), why,
            GetLogName(pBoss).c_str(), dist, sinceStart);
    };

    SpellEntry const* pShot = GetRangedWeaponSpell();
    if (!pShot)
    {
        waitLog("no ranged weapon, he has to see me");
        return true;
    }
    // 2026-11-16 (Ebonroc rests 5 min at his patrol end, Flamegor wanders in place): a boss standing still is shot too;
    // only one walking away is not (13:02: the shot missed as Firemaw walked out of range).
    if (!approaching && pBoss->IsMoving())
    {
        waitLog("he is walking away from me");
        return true;
    }
    // Never pull trash: no other enemy (not fighting yet) near him.
    std::list<Unit*> enemies;
    MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck check(pBoss, me, PB_SPOTPULL_TRASH_DIST);
    MaNGOS::UnitListSearcher<MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck> searcher(enemies, check);
    Cell::VisitAllObjects(pBoss, searcher, PB_SPOTPULL_TRASH_DIST);
    for (Unit* pOther : enemies)
        if (pOther != pBoss && pOther->IsAlive() && !pOther->IsInCombat() && pOther->IsCreature() && !pOther->IsPet())
        {
            waitLog((std::string("trash near him: ") + pOther->GetName()).c_str());
            return true;
        }
    me->SetFacingToObject(pBoss);
    SpellCastResult const result = DoCastSpell(pBoss, pShot);
    m_spotPullLastResult = result;
    if (result != SPELL_CAST_OK)
    {
        waitLog(result == SPELL_FAILED_OUT_OF_RANGE ? "coming closer, not in range yet" : result == SPELL_FAILED_LINE_OF_SIGHT ?
            "coming closer, not in sight yet" : "shot not ready");
        return true;
    }
    if (m_spotPullShotTime)
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: boss not fighting 3 s after the shot, shoots again", me->GetName());
    m_spotPullShotTime = now ? now : 1;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: shoots %s at %s (+%.1f s, %.1f yd, he walks toward me)", me->GetName(),
        pShot->SpellName[0].c_str(), GetLogName(pBoss).c_str(), sinceStart, dist);
    return true;
}

bool PartyBotAI::UpdateSpotPull()
{
    if (!HasSpotPull())
        return false;
    Unit* pBoss = me->GetMap()->GetUnit(m_spotPullBossGuid);
    if (!pBoss || !pBoss->IsAlive())
    {
        EndSpotPull("boss gone or dead", !m_spotPullShotTime);
        return false;
    }
    // A tank back on its spot already fights (role duty, holding the spot); the job only waits
    // for the arrival log.
    bool const tankOnSpot = m_spotPullTank && m_spotPullBackDone;
    float const sinceStart = WorldTimer::getMSTimeDiffToNow(m_spotPullStart) / 1000.0f;

    if (m_spotPullPhase != PB_SPOTPULL_BACK)
    {
        // Lever plan: he follows the lever rogue first; the MT waits on spot mtpull (below) until he is in its reach or past it.
        bool const leverPull = m_spotPullTank && GetBossExtras(m_leaderGuid).leverEntry;
        if (pBoss->IsInCombat() && !(leverPull && pBoss->GetVictim() != me))
        {
            Unit const* pVictim = pBoss->GetVictim();
            if (!m_spotPullShotTime && (!m_spotPullTank || pVictim != me))
            {
                // A tank is pulled by being seen (no shot); anyone else pulling first is a failed pull.
                std::string const why = std::string("the boss started fighting before the pull (attacks ") +
                    (pVictim ? pVictim->GetName() : "nobody") + ")";
                EndSpotPull(why.c_str(), true);
                return false;
            }
            if (!m_spotPullShotTime)
            {
                m_spotPullShotTime = WorldTimer::getMSTime();
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: seen by %s (+%.1f s, %.1f yd, no shot needed)", me->GetName(),
                    GetLogName(pBoss).c_str(), sinceStart, me->GetDistance(pBoss, SizeFactor::None));
            }
            // 20b (user 2026-11-14 01:37): the tank hits the boss first and only then walks him back
            // to its spot. Walking back with zero threat let the zone-combat boss go for the waiting
            // raid (01:32 test: Ovagowar 1.7 s, Ojutakevukil 3.5 s after the pull); he is taunt-immune.
            if (m_spotPullTank)
            {
                // Only a saved role spot ("spot mt") becomes the role spot; any other back point is held unnamed.
                std::string const spotName = m_spotPullBackName.rfind("spot ", 0) == 0 ? m_spotPullBackName.substr(5) : std::string();
                float const backX = m_spotPullBackX, backY = m_spotPullBackY, backZ = m_spotPullBackZ;
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: %s pulled %.1f s after the pull, attacks %s; tank attacks him first, then brings him to %s (%.1f yd)",
                    me->GetName(), GetLogName(pBoss).c_str(), WorldTimer::getMSTimeDiffToNow(m_spotPullShotTime) / 1000.0f,
                    pVictim ? pVictim->GetName() : "nobody", m_spotPullBackName.c_str(),
                    me->GetDistance(backX, backY, backZ, SizeFactor::None));
                EndSpotPull("tank attacks the boss first", false);
                SetFollowMode(PB_FOLLOW_LOOSE);
                StartSpotGrab(pBoss, spotName, backX, backY, backZ);
                return false;
            }
            m_spotPullPhase = PB_SPOTPULL_BACK;
            m_spotPullLastX = me->GetPositionX();
            m_spotPullLastY = me->GetPositionY();
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: %s pulled %.1f s after the pull, attacks %s; walks back to %s (%.1f yd)",
                me->GetName(), GetLogName(pBoss).c_str(), WorldTimer::getMSTimeDiffToNow(m_spotPullShotTime) / 1000.0f,
                pVictim ? pVictim->GetName() : "nobody", m_spotPullBackName.c_str(),
                me->GetDistance(m_spotPullBackX, m_spotPullBackY, m_spotPullBackZ, SizeFactor::None));
        }
        else if (WorldTimer::getMSTimeDiffToNow(m_spotPullStart) > (m_spotPullTank ? PB_SPOTPULL_TANK_TIMEOUT : PB_SPOTPULL_TIMEOUT))
        {
            char why[128];
            snprintf(why, sizeof(why), "no pull within %u s (%s, last cast result %u)", PB_SPOTPULL_TIMEOUT / IN_MILLISECONDS,
                m_spotPullPhase == PB_SPOTPULL_WALK ? "walking to the pull spot" : "shooting", uint32(m_spotPullLastResult));
            EndSpotPull(why, true);
            return false;
        }
    }

    switch (m_spotPullPhase)
    {
        case PB_SPOTPULL_WALK:
        {
            if (!WalkToPoint(me, m_spotPullX, m_spotPullY, m_spotPullZ))
                return true;
            m_spotPullPhase = PB_SPOTPULL_SHOOT;
            m_spotPullArriveTime = WorldTimer::getMSTime();
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: on the pull spot (+%.1f s, %.1f yd from %s, sight %s)", me->GetName(),
                sinceStart, me->GetDistance(pBoss, SizeFactor::None), GetLogName(pBoss).c_str(), me->IsWithinLOSInMap(pBoss) ? "yes" : "no");
            return true;
        }
        case PB_SPOTPULL_SHOOT:
        {
            // 2026-11-18 (user: "MT remained docile even when Chromaggus ran past him"; MT pull spot kept, user 10:5x): on a lever
            // plan the MT waits on spot mtpull. Once he fights: Defensive Stance + Bloodrage (rage for the opener); in its melee
            // reach, or past it (nearer to spot mt than the MT), it attacks him and brings him to spot mt (grab, rotation opens
            // at once); within PB_LEVER_MT_SHOOT_RANGE and in sight it shoots (10:19: the shot at 46 yd never landed).
            if (m_spotPullTank && GetBossExtras(m_leaderGuid).leverEntry)
            {
                if (!pBoss->IsInCombat())
                    return true;
                if (me->GetClass() == CLASS_WARRIOR && !me->IsNonMeleeSpellCasted(false))
                {
                    if (m_spells.warrior.pDefensiveStance && me->GetShapeshiftForm() != FORM_DEFENSIVESTANCE &&
                        CanTryToCastSpell(me, m_spells.warrior.pDefensiveStance))
                        DoCastSpell(me, m_spells.warrior.pDefensiveStance);
                    else if (m_spells.warrior.pBloodrage && CanTryToCastSpell(me, m_spells.warrior.pBloodrage) &&
                        DoCastSpell(me, m_spells.warrior.pBloodrage) == SPELL_CAST_OK)
                        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: Bloodrage on spot mtpull while he comes (rage %u)", me->GetName(),
                            me->GetPower(POWER_RAGE) / 10);
                }
                bool const inReach = me->CanReachWithMeleeAutoAttack(pBoss);
                bool const passed = pBoss->GetDistance(m_spotPullBackX, m_spotPullBackY, m_spotPullBackZ, SizeFactor::None) <
                    me->GetDistance(m_spotPullBackX, m_spotPullBackY, m_spotPullBackZ, SizeFactor::None);
                if (inReach || passed)
                {
                    if (!m_spotPullShotTime)
                        m_spotPullShotTime = WorldTimer::getMSTime();
                    std::string const spotName = m_spotPullBackName.rfind("spot ", 0) == 0 ? m_spotPullBackName.substr(5) : std::string();
                    float const backX = m_spotPullBackX, backY = m_spotPullBackY, backZ = m_spotPullBackZ;
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: %s %s (+%.1f s, he attacks %s): attacks him, then brings him to %s (%.1f yd)",
                        me->GetName(), GetLogName(pBoss).c_str(), inReach ? "in its reach" : "ran past it", sinceStart,
                        pBoss->GetVictim() ? pBoss->GetVictim()->GetName() : "nobody", m_spotPullBackName.c_str(),
                        me->GetDistance(backX, backY, backZ, SizeFactor::None));
                    EndSpotPull(inReach ? "he is in its reach" : "he ran past it", false);
                    SetFollowMode(PB_FOLLOW_LOOSE);
                    StartSpotGrab(pBoss, spotName, backX, backY, backZ);
                    return false;
                }
                SpellEntry const* pShot = GetRangedWeaponSpell();
                if (!pShot || me->IsNonMeleeSpellCasted(false, false, true) ||
                    (m_spotPullShotTime && WorldTimer::getMSTimeDiffToNow(m_spotPullShotTime) < PB_SPOTPULL_SHOT_WAIT) ||
                    me->GetDistance(pBoss) > PB_LEVER_MT_SHOOT_RANGE || !me->IsWithinLOSInMap(pBoss))
                    return true;
                me->SetFacingToObject(pBoss);
                if (DoCastSpell(pBoss, pShot) == SPELL_CAST_OK)
                {
                    m_spotPullShotTime = WorldTimer::getMSTime();
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: shoots %s at %s from spot mtpull (+%.1f s, %.1f yd, he attacks %s)", me->GetName(),
                        pShot->SpellName[0].c_str(), GetLogName(pBoss).c_str(), sinceStart, me->GetDistance(pBoss),
                        pBoss->GetVictim() ? pBoss->GetVictim()->GetName() : "nobody");
                }
                return true;
            }
            if ((m_spotPullShotTime && WorldTimer::getMSTimeDiffToNow(m_spotPullShotTime) < PB_SPOTPULL_SHOT_WAIT) ||
                me->IsNonMeleeSpellCasted(false, false, true))
                return true; // shot on its way, or another cast still running
            // 28 stage 4 (user 2026-11-16 after the 13:25 test: the main tank chased the patrol into the room, pulled the trash and
            // died): a pulling tank NEVER leaves the pull spot. It shoots only while the boss is in range AND walking toward it,
            // with no other enemy near him; otherwise it waits for the next pass of his patrol (the timeout ends a stuck pull).
            if (m_spotPullTank)
                return UpdateTankPullShot(pBoss, sinceStart);
            me->SetFacingToObject(pBoss);
            // Hunter: Arcane Shot (instant), else Aimed Shot; tank: its ranged weapon shot, if any.
            SpellEntry const* pShot = m_spotPullTank ? GetRangedWeaponSpell() :
                m_spells.hunter.pArcaneShot && me->IsSpellReady(m_spells.hunter.pArcaneShot) ? m_spells.hunter.pArcaneShot :
                m_spells.hunter.pAimedShot && me->IsSpellReady(m_spells.hunter.pAimedShot) ? m_spells.hunter.pAimedShot : nullptr;
            if (!pShot && !m_spotPullTank)
                return true; // both on cooldown: wait (the timeout ends a stuck pull)
            SpellCastResult const previous = m_spotPullLastResult;
            SpellCastResult const result = DoCastSpell(pBoss, pShot);
            m_spotPullLastResult = result;
            if (result == SPELL_CAST_OK)
            {
                if (m_spotPullShotTime)
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: boss not fighting 3 s after the shot, shoots again", me->GetName());
                m_spotPullShotTime = WorldTimer::getMSTime();
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: shoots %s at %s (+%.1f s, %.1f yd, run speed %.1f yd/s)", me->GetName(),
                    pShot->SpellName[0].c_str(), GetLogName(pBoss).c_str(), sinceStart, me->GetDistance(pBoss, SizeFactor::None),
                    me->GetSpeed(MOVE_RUN));
                return true;
            }
            // 2026-11-17 (user: only saved spots): no steps closer; it waits on the pull spot (the timeout ends a stuck pull).
            if ((result == SPELL_FAILED_OUT_OF_RANGE || result == SPELL_FAILED_LINE_OF_SIGHT) && result != previous)
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: no shot from the pull spot (%s, %.1f yd): waits there", me->GetName(),
                    result == SPELL_FAILED_OUT_OF_RANGE ? "out of range" : "no line of sight", me->GetDistance(pBoss, SizeFactor::None));
            return true; // other results (cooldown, facing): try again next update until the timeout
        }
        case PB_SPOTPULL_BACK:
        {
            if (!m_spotPullBackDone && WalkToPoint(me, m_spotPullBackX, m_spotPullBackY, m_spotPullBackZ))
            {
                m_spotPullBackDone = true;
                float const seconds = WorldTimer::getMSTimeDiffToNow(m_spotPullShotTime) / 1000.0f;
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: back on %s %.1f s after the shot: walked %.1f yd, average %.1f yd/s",
                    me->GetName(), m_spotPullBackName.c_str(), seconds, m_spotPullWalked, seconds > 0.0f ? m_spotPullWalked / seconds : 0.0f);
                if (m_spotPullTank)
                {
                    // The tank holds its spot from now on (no chasing; back if pushed > 2 yd), turns
                    // to the boss and starts attacking him (swings land once he is in melee range).
                    SetFollowMode(PB_FOLLOW_LOOSE);
                    SetHoldPosition(true); // sets the spot here; then exactly the saved spot
                    m_holdMapId = me->GetMapId();
                    m_holdX = m_spotPullBackX; m_holdY = m_spotPullBackY; m_holdZ = m_spotPullBackZ;
                    if (m_spotPullBackName.rfind("spot ", 0) == 0) // 20b: released on boss death / reset / follow
                        m_roleSpotName = m_spotPullBackName.substr(5);
                    me->SetFacingToObject(pBoss);
                    bool const attacking = me->Attack(pBoss, true);
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: holds %s, faces %s (%.1f yd away), attack %s", me->GetName(),
                        m_spotPullBackName.c_str(), GetLogName(pBoss).c_str(), me->GetDistance(pBoss, SizeFactor::None),
                        attacking ? "started" : "FAILED");
                }
            }
            if (m_spotPullBackDone && (m_spotPullTank ? m_spotPullReached : m_spotPullPickedUp))
            {
                EndSpotPull(m_spotPullTank ? "boss on the tank, tank holds its spot" : "boss taken, hunter back", false);
                return false;
            }
            // 20b: tank back on its spot, boss on a non-tank: end the job, the spot grab takes over.
            if (m_spotPullTank && m_spotPullBackDone && pBoss->GetVictim() && pBoss->GetVictim() != me &&
                GetSlotOf(GetTankSlots(), pBoss->GetVictim()) == PB_TANK_SLOT_NONE)
            {
                std::string const why = std::string("boss on ") + pBoss->GetVictim()->GetName() + ", tank goes to grab it";
                EndSpotPull(why.c_str(), false);
                return false;
            }
            if (WorldTimer::getMSTimeDiffToNow(m_spotPullShotTime) > PB_SPOTPULL_AFTER_SHOT)
            {
                EndSpotPull(!m_spotPullBackDone ? "walk back not finished within 20 s of the pull" : m_spotPullTank ?
                    "the boss did not reach the tank within 20 s of the pull" : "nobody took the boss from the hunter within 20 s of the shot", false);
                return false;
            }
            return !tankOnSpot;
        }
    }
    return true;
}

// Every tick while the hunter pull runs: run speed changes (with the slowing auras), walked
// distance after the shot, and the pickup (the boss leaves the hunter for someone else).
void PartyBotAI::TrackSpotPull()
{
    if (!HasSpotPull())
        return;
    if (!me->IsAlive())
    {
        EndSpotPull("hunter died", !m_spotPullShotTime);
        return;
    }
    float const sinceStart = WorldTimer::getMSTimeDiffToNow(m_spotPullStart) / 1000.0f;
    float const speed = me->GetSpeed(MOVE_RUN);
    if (std::fabs(speed - m_spotPullSpeedLogged) > 0.05f)
    {
        std::string slows;
        for (Aura const* pAura : me->GetAurasByType(SPELL_AURA_MOD_DECREASE_SPEED))
            slows += (slows.empty() ? "" : ", ") + pAura->GetSpellProto()->SpellName[0];
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: run speed %.1f -> %.1f yd/s (+%.1f s, %s; slowed by: %s)", me->GetName(),
            m_spotPullSpeedLogged, speed, sinceStart, m_spotPullShotTime ? "after the shot" : "before the shot",
            slows.empty() ? "nothing" : slows.c_str());
        m_spotPullSpeedLogged = speed;
    }

    if (m_spotPullPhase == PB_SPOTPULL_BACK)
    {
        m_spotPullWalked += std::sqrt(std::pow(me->GetPositionX() - m_spotPullLastX, 2.0f) + std::pow(me->GetPositionY() - m_spotPullLastY, 2.0f));
        m_spotPullLastX = me->GetPositionX();
        m_spotPullLastY = me->GetPositionY();
    }

    Unit const* pBoss = me->GetMap()->GetUnit(m_spotPullBossGuid);
    if (!m_spotPullShotTime || !pBoss || !pBoss->IsInCombat())
        return;
    Unit const* pVictim = pBoss->GetVictim();
    if (m_spotPullTank)
    {
        // Tank: when the boss reaches it in melee, and whether he went for anyone else first.
        if (!m_spotPullReached && pVictim == me && pBoss->CanReachWithMeleeAutoAttack(me))
        {
            m_spotPullReached = true;
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] arrival: %s reached %s %.1f s after the pull; tank %.1f yd from %s, %s",
                GetLogName(pBoss).c_str(), me->GetName(), WorldTimer::getMSTimeDiffToNow(m_spotPullShotTime) / 1000.0f,
                me->GetDistance(m_spotPullBackX, m_spotPullBackY, m_spotPullBackZ, SizeFactor::None), m_spotPullBackName.c_str(),
                m_spotPullBackDone ? "tank already back" : "tank still walking back");
        }
        else if (!m_spotPullPickedUp && pVictim && pVictim != me)
        {
            m_spotPullPickedUp = true;
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: %s attacks %s instead of the tank (%.1f s after the pull, %.1f yd from it)",
                me->GetName(), GetLogName(pBoss).c_str(), pVictim->GetName(), WorldTimer::getMSTimeDiffToNow(m_spotPullShotTime) / 1000.0f,
                pBoss->GetDistance(pVictim, SizeFactor::None));
        }
        return;
    }
    if (m_spotPullPickedUp || !pVictim || pVictim == me)
        return;
    m_spotPullPickedUp = true;
    std::string tankSpot = "no saved spot";
    char buffer[96];
    Player* pVictimPlayer = pVictim->IsPlayer() ? ObjectAccessor::FindPlayer(pVictim->GetObjectGuid()) : nullptr;
    PartyBotAI const* pVictimAI = pVictimPlayer ? dynamic_cast<PartyBotAI const*>(pVictimPlayer->AI()) : nullptr;
    if (pVictimAI && pVictimAI->m_holdPosition)
    {
        snprintf(buffer, sizeof(buffer), "%.1f yd from its stay spot", pVictim->GetDistance(pVictimAI->m_holdX, pVictimAI->m_holdY,
            pVictimAI->m_holdZ, SizeFactor::None));
        tankSpot = buffer;
    }
    else
    {
        std::vector<PartyBotSpot> const spots = GetSpots(m_leaderGuid, me->GetMapId());
        if (PartyBotSpot const* pMt = FindSpot(spots, "mt"))
        {
            snprintf(buffer, sizeof(buffer), "%.1f yd from spot mt", pVictim->GetDistance(pMt->x, pMt->y, pMt->z, SizeFactor::None));
            tankSpot = buffer;
        }
    }
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] pickup: %s took %s %.1f s after the shot; %s; boss %.1f yd from %s, "
        "%s %.1f yd from the pull spot", pVictim->GetName(), GetLogName(pBoss).c_str(),
        WorldTimer::getMSTimeDiffToNow(m_spotPullShotTime) / 1000.0f, tankSpot.c_str(), pBoss->GetDistance(me, SizeFactor::None),
        me->GetName(), me->GetName(), me->GetDistance(m_spotPullX, m_spotPullY, m_spotPullZ, SizeFactor::None));
}

// Every tick: an aura from a device's trap spell on this bot, once per exposure. A game object
// caster is kept as the holder's real caster (the caster guid is the bot itself then).
void PartyBotAI::LogDeviceAura()
{
    for (auto const& itr : me->GetSpellAuraHolderMap())
    {
        ObjectGuid const casterGuid = itr.second->GetRealCasterGuid();
        if (!casterGuid.IsGameObject())
            continue;
        GameObject* pGo = me->GetMap()->GetGameObject(casterGuid);
        if (!pGo || !IsDisarmableDevice(pGo))
            continue;
        if (casterGuid != m_deviceAuraLoggedGuid)
        {
            m_deviceAuraLoggedGuid = casterGuid;
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] %s: hit by %s from device %u (%.1f yd)", me->GetName(),
                itr.second->GetSpellProto()->SpellName[0].c_str(), pGo->GetGUIDLow(),
                me->GetDistance(pGo->GetPositionX(), pGo->GetPositionY(), pGo->GetPositionZ(), SizeFactor::None));
        }
        return;
    }
    m_deviceAuraLoggedGuid.Clear();
}

// ---------------------------------------------------------------------------------------------
// F3 kiting (19g). The leader records a one-way path (.partybot kitepath record / save), stored per
// map in kitepath_map<id>.txt in the server folder. A hunter set as kiter (.partybot kiter on):
// TAKE  a boss attacking the group: Distracting Shot and shots until the boss attacks the hunter;
// OUT   runs the path to its end without stopping (Aspect of the Cheetah, instant shots only);
// END   waits there PB_KITE_END_WAIT, then Feign Death (at once if the boss reaches it);
// FEIGN lies still until the boss has turned away and is PB_KITE_BACK_CLEARANCE away;
// BACK  runs the path back, staying PB_KITE_BACK_GAP behind the boss, then fights normally.
// From TAKE to END the other bots leave the boss alone (IsForbiddenTarget); after Feign Death the
// boss is released for the rest of the fight. Feign Death of bots is never resisted (SpellAuras.cpp).
// ---------------------------------------------------------------------------------------------
struct PartyBotKitePoint
{
    float x, y, z;
};
struct PartyBotKiteRecording
{
    uint32 mapId = 0;
    std::vector<PartyBotKitePoint> points;
};
static std::mutex s_kiteMutex;
static std::map<uint32, std::vector<PartyBotKitePoint>> s_kitePaths;   // map id -> path
static std::set<uint32> s_kitePathsLoaded;
static std::map<ObjectGuid, PartyBotKiteRecording> s_kiteRecordings;   // leader -> recording

static std::string GetKitePathFile(uint32 mapId)
{
    return "kitepath_map" + std::to_string(mapId) + ".txt";
}

// Caller holds s_kiteMutex.
static std::vector<PartyBotKitePoint> const& LoadKitePathLocked(uint32 mapId)
{
    if (s_kitePathsLoaded.insert(mapId).second)
    {
        std::ifstream file(GetKitePathFile(mapId));
        PartyBotKitePoint point;
        while (file >> point.x >> point.y >> point.z)
            s_kitePaths[mapId].push_back(point);
    }
    return s_kitePaths[mapId];
}

static std::vector<PartyBotKitePoint> GetKitePath(uint32 mapId)
{
    std::lock_guard<std::mutex> lock(s_kiteMutex);
    return LoadKitePathLocked(mapId);
}

static float GetKitePointDistance(Unit const* pUnit, PartyBotKitePoint const& point)
{
    return pUnit->GetDistance(point.x, point.y, point.z, SizeFactor::None);
}

static char const* GetKitePhaseName(PartyBotKitePhase phase)
{
    switch (phase)
    {
        case PB_KITE_TAKE: return "take";
        case PB_KITE_OUT: return "out";
        case PB_KITE_END: return "end";
        case PB_KITE_FEIGN: return "feign";
        case PB_KITE_BACK: return "back";
        case PB_KITE_RETURN: return "return";
        default: return "none";
    }
}

// ---------------------------------------------------------------------------------------------
// 23a spread recording (.partybot spot run <names> <yards>). Each world tick: a point drops where the
// leader stands once he is <yards> from the last point (rough spacing; running back along the same line
// works) and not on top of any point, on the floor where he started and in the boss's line of sight;
// chat confirms each point; done (saved) at one point per bot.
#define PB_SPOT_RUN_MIN_GAP 1.0f        // 23a: a new point never closer than this to any earlier one

struct PartyBotSpotRunRecording
{
    uint32 mapId = 0;
    std::vector<std::string> names;
    float yards = 0.0f;
    uint32 needed = 0;
    bool sightCheck = false;              // points must see sightX/Y/Z (where the boss is fought)
    float sightX = 0.0f, sightY = 0.0f, sightZ = 0.0f;
    float floorZ = 0.0f;                  // the leader's height at the start
    std::vector<PartyBotSpotPoint> points;
    bool refused = false;                 // the last place was refused (said once until a point drops)
    std::string plan;                     // 28: saved into this boss plan ("" = active profile / map spots)
};
static std::mutex s_spotRunMutex;
static std::map<ObjectGuid, PartyBotSpotRunRecording> s_spotRuns;  // leader -> recording

// Caller holds s_spotRunMutex. reply = the chat text.
static int32 FinishSpotRunLocked(Player* pLeader, PartyBotSpotRunRecording const& run, std::string& reply)
{
    std::string const group = PartyBotAI::JoinSpotGroup(run.names);
    if (run.points.empty())
    {
        reply = "Spread " + group + ": no point recorded, nothing saved.";
        return 0;
    }
    if (!PartyBotAI::SaveSpreadSpots(pLeader, run.names, run.yards, run.points, run.plan))
    {
        reply = "Spread " + group + ": could not write the file, nothing saved.";
        return -2;
    }
    char text[256];
    snprintf(text, sizeof(text), "Spread %s done: %u point(s) for %u bot(s), %.0f yd apart, saved in %s.", group.c_str(),
        uint32(run.points.size()), run.needed, run.yards,
        run.plan.empty() ? PartyBotAI::GetSpotOwner(pLeader->GetObjectGuid(), run.mapId).c_str() : ("plan " + run.plan).c_str());
    reply = text;
    // 28: the Boss Planner panel marks the button as saved (hidden data line).
    if (!run.plan.empty())
        ChatHandler(pLeader).SendSysMessage(("BP~state~" + std::to_string(run.mapId) + "~" + run.plan + "~" + group + "~ok").c_str());
    return int32(run.points.size());
}

bool PartyBotAI::GetSpotRunRecording(ObjectGuid leaderGuid, std::string& group, std::string& plan)
{
    std::lock_guard<std::mutex> lock(s_spotRunMutex);
    auto const itr = s_spotRuns.find(leaderGuid);
    if (itr == s_spotRuns.end())
        return false;
    group = JoinSpotGroup(itr->second.names);
    plan = itr->second.plan;
    return true;
}

void PartyBotAI::StartSpotRunRecording(Player* pLeader, std::vector<std::string> const& names, float yards, uint32 needed,
    Creature const* pBoss, std::string const& plan)
{
    std::lock_guard<std::mutex> lock(s_spotRunMutex);
    PartyBotSpotRunRecording& run = s_spotRuns[pLeader->GetObjectGuid()];
    run = PartyBotSpotRunRecording();
    run.mapId = pLeader->GetMapId();
    run.names = names;
    run.yards = yards;
    run.needed = needed;
    run.floorZ = pLeader->GetPositionZ();
    run.plan = plan;
    // 27 (user 2026-11-16: Firemaw patrols; points were refused while he walked out of sight, 2 of 26 saved): the
    // sight check looks from where he is fought, spot mt, else his spawn point, never from where he is now.
    std::string sightFrom = "none";
    std::vector<PartyBotSpot> const spots = plan.empty() ? GetSpots(pLeader->GetObjectGuid(), pLeader->GetMapId()) :
        GetPlanSpots(pLeader->GetObjectGuid(), pLeader->GetMapId(), plan);
    if (PartyBotSpot const* pMt = FindSpot(spots, "mt"))
    {
        run.sightCheck = true;
        run.sightX = pMt->x;
        run.sightY = pMt->y;
        run.sightZ = pMt->z;
        sightFrom = "spot mt";
    }
    else if (pBoss)
    {
        run.sightCheck = true;
        pBoss->GetRespawnCoord(run.sightX, run.sightY, run.sightZ);
        sightFrom = std::string(pBoss->GetName()) + "'s spawn point";
    }
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: records spread %s: %u points, %.0f yd apart, sight check from %s", pLeader->GetName(),
        JoinSpotGroup(names).c_str(), needed, yards, sightFrom.c_str());
}

int32 PartyBotAI::StopSpotRunRecording(Player* pLeader, std::string& reply)
{
    std::lock_guard<std::mutex> lock(s_spotRunMutex);
    auto const itr = s_spotRuns.find(pLeader->GetObjectGuid());
    if (itr == s_spotRuns.end())
        return -1;
    int32 const saved = FinishSpotRunLocked(pLeader, itr->second, reply);
    s_spotRuns.erase(itr);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: stops the spread recording: %s", pLeader->GetName(), reply.c_str());
    return saved;
}

void PartyBotAI::UpdateSpotRunRecordings()
{
    std::lock_guard<std::mutex> lock(s_spotRunMutex);
    for (auto itr = s_spotRuns.begin(); itr != s_spotRuns.end();)
    {
        PartyBotSpotRunRecording& run = itr->second;
        Player* pLeader = ObjectAccessor::FindPlayer(itr->first);
        if (!pLeader || !pLeader->IsInWorld() || pLeader->GetMapId() != run.mapId)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] spread recording %s dropped (leader gone or left the map), %u point(s) lost",
                JoinSpotGroup(run.names).c_str(), uint32(run.points.size()));
            itr = s_spotRuns.erase(itr);
            continue;
        }
        float const x = pLeader->GetPositionX(), y = pLeader->GetPositionY(), z = pLeader->GetPositionZ();
        bool const tooClose = !run.points.empty() &&
           (pLeader->GetDistance(run.points.back().x, run.points.back().y, run.points.back().z, SizeFactor::None) < run.yards ||
            std::any_of(run.points.begin(), run.points.end(), [&](PartyBotSpotPoint const& p)
                { return pLeader->GetDistance(p.x, p.y, p.z, SizeFactor::None) < PB_SPOT_RUN_MIN_GAP; }));
        if (!tooClose)
        {
            char const* why = nullptr;
            if (std::fabs(z - run.floorZ) > PB_SPOT_FLOOR_TOLERANCE)
                why = "another floor";
            else if (run.sightCheck && !pLeader->GetMap()->isInLineOfSight(run.sightX, run.sightY, run.sightZ + 2.0f, x, y, z + 2.0f))
                why = "the boss cannot see this place from where he is fought";
            char text[256];
            if (why)
            {
                if (!run.refused)
                {
                    snprintf(text, sizeof(text), "No point here: %s. Move on.", why);
                    ChatHandler(pLeader).SendSysMessage(text);
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: spread point refused at %.1f %.1f %.1f (%s)", pLeader->GetName(),
                        x, y, z, why);
                }
                run.refused = true;
            }
            else
            {
                run.refused = false;
                run.points.push_back({ x, y, z });
                snprintf(text, sizeof(text), "Point %u/%u saved (%s).", uint32(run.points.size()), run.needed,
                    JoinSpotGroup(run.names).c_str());
                ChatHandler(pLeader).SendSysMessage(text);
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: spread %s point %u/%u at %.1f %.1f %.1f", pLeader->GetName(),
                    JoinSpotGroup(run.names).c_str(), uint32(run.points.size()), run.needed, x, y, z);
            }
        }
        if (run.points.size() >= run.needed)
        {
            std::string reply;
            FinishSpotRunLocked(pLeader, run, reply);
            ChatHandler(pLeader).SendSysMessage(reply.c_str());
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: %s", pLeader->GetName(), reply.c_str());
            itr = s_spotRuns.erase(itr);
            continue;
        }
        ++itr;
    }
}

// Every world tick, with or without bots: each recording leader adds a point every few yards.
void PartyBotAI::UpdateKitePathRecordings()
{
    std::lock_guard<std::mutex> lock(s_kiteMutex);
    for (auto& itr : s_kiteRecordings)
    {
        Player* pLeader = ObjectAccessor::FindPlayer(itr.first);
        if (!pLeader || !pLeader->IsInWorld() || pLeader->GetMapId() != itr.second.mapId)
            continue;
        if (GetKitePointDistance(pLeader, itr.second.points.back()) >= PB_KITE_POINT_SPACING)
            itr.second.points.push_back({ pLeader->GetPositionX(), pLeader->GetPositionY(), pLeader->GetPositionZ() });
    }
}

void PartyBotAI::StartKitePathRecording(Player* pLeader)
{
    std::lock_guard<std::mutex> lock(s_kiteMutex);
    PartyBotKiteRecording& recording = s_kiteRecordings[pLeader->GetObjectGuid()];
    recording.mapId = pLeader->GetMapId();
    recording.points.clear();
    recording.points.push_back({ pLeader->GetPositionX(), pLeader->GetPositionY(), pLeader->GetPositionZ() });
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: records a kite path on map %u", pLeader->GetName(), recording.mapId);
}

int32 PartyBotAI::SaveKitePathRecording(Player* pLeader)
{
    std::lock_guard<std::mutex> lock(s_kiteMutex);
    auto const itr = s_kiteRecordings.find(pLeader->GetObjectGuid());
    if (itr == s_kiteRecordings.end())
        return -1;

    PartyBotKiteRecording recording = itr->second;
    s_kiteRecordings.erase(itr);
    // The end is where the leader stands now.
    if (pLeader->GetMapId() == recording.mapId &&
        GetKitePointDistance(pLeader, recording.points.back()) >= PB_KITE_POINT_REACHED)
        recording.points.push_back({ pLeader->GetPositionX(), pLeader->GetPositionY(), pLeader->GetPositionZ() });

    std::ofstream file(GetKitePathFile(recording.mapId), std::ios::trunc);
    if (!file)
        return -2;
    file.setf(std::ios::fixed);
    file.precision(2);
    for (auto const& point : recording.points)
        file << point.x << ' ' << point.y << ' ' << point.z << '\n';

    s_kitePaths[recording.mapId] = recording.points;
    s_kitePathsLoaded.insert(recording.mapId);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: kite path saved for map %u (%u points, %s)", pLeader->GetName(),
        recording.mapId, uint32(recording.points.size()), GetKitePathFile(recording.mapId).c_str());
    return int32(recording.points.size());
}

bool PartyBotAI::ClearKitePath(uint32 mapId)
{
    std::lock_guard<std::mutex> lock(s_kiteMutex);
    bool const existed = !LoadKitePathLocked(mapId).empty();
    s_kitePaths[mapId].clear();
    std::remove(GetKitePathFile(mapId).c_str());
    return existed;
}

uint32 PartyBotAI::GetKitePathSize(uint32 mapId)
{
    std::lock_guard<std::mutex> lock(s_kiteMutex);
    return uint32(LoadKitePathLocked(mapId).size());
}

// On (again): bosses kited earlier in this fight may be kited once more.
void PartyBotAI::SetKiter(bool on)
{
    m_kiter = on;
    m_kiteNoPathLogged = false;
    m_kiteReleased.clear();
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: kiter %s", me->GetName(), on ? "on" : "off");
    if (!on && m_kitePhase != PB_KITE_NONE)
        EndKite("kiter off");
}

// A boss this kiter would kite: kiter on, alive, a path on this map, the boss not released this
// fight and near the path start (other bosses on the map are fought normally).
bool PartyBotAI::IsKiteCandidate(Unit const* pBoss) const
{
    if (!m_kiter || me->GetClass() != CLASS_HUNTER || !me->IsAlive() || !pBoss || !pBoss->IsAlive() ||
        !pBoss->IsInMap(me) || m_kiteReleased.count(pBoss->GetObjectGuid()) || !IsBossTarget(pBoss))
        return false;
    std::vector<PartyBotKitePoint> const path = GetKitePath(me->GetMapId());
    return path.size() >= 2 && GetKitePointDistance(pBoss, path.front()) <= PB_KITE_CLAIM_RANGE;
}

// Another group kiter already has this enemy on its kite (two kiters never take the same one).
bool PartyBotAI::IsKitedByOtherKiter(Unit const* pEnemy) const
{
    Group* pGroup = me->GetGroup();
    for (GroupReference* itr = pGroup ? pGroup->GetFirstMember() : nullptr; itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        PartyBotAI const* pAI = pMember && pMember != me ? dynamic_cast<PartyBotAI const*>(pMember->AI()) : nullptr;
        if (pAI && pAI->m_kiter && pAI->m_kitePhase != PB_KITE_NONE && pAI->m_kiteTargetGuid == pEnemy->GetObjectGuid())
            return true;
    }
    return false;
}

// .partybot kiter pull: the kiter opens on the boss itself. Returns why not, nullptr when started.
char const* PartyBotAI::StartKitePull(Unit* pBoss)
{
    if (m_kitePhase != PB_KITE_NONE && m_kiteTargetGuid == pBoss->GetObjectGuid())
        return nullptr;
    m_kiteReleased.erase(pBoss->GetObjectGuid());
    std::vector<PartyBotKitePoint> const path = GetKitePath(me->GetMapId());
    if (path.size() < 2)
        return "no kite path on this map";
    if (!pBoss->IsAlive() || !pBoss->IsInMap(me) || GetKitePointDistance(pBoss, path.front()) > PB_KITE_CLAIM_RANGE)
        return "too far from the kite path start";
    if (m_kitePhase != PB_KITE_NONE)
        EndKite("new kiter pull");

    m_kiteTargetGuid = pBoss->GetObjectGuid();
    m_kiteIndex = -1;
    m_kiteDistracted = false;
    m_kiteOpened = false;
    m_kiteRangeTrim = 0.0f;
    m_kiteAtStart = false;
    m_kiteReturnMapId = me->GetMapId();
    m_kiteReturnX = me->GetPositionX();
    m_kiteReturnY = me->GetPositionY();
    m_kiteReturnZ = me->GetPositionZ();
    SetKitePhase(PB_KITE_TAKE);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: opens on %s (kiter pull, %.0f yd, pull spot %.1f %.1f)", me->GetName(),
        GetLogName(pBoss).c_str(), me->GetDistance(pBoss), m_kiteReturnX, m_kiteReturnY);
    SayInParty(std::string("Pulling and kiting ") + pBoss->GetName() + ".");
    WakeUp();
    return nullptr;
}

// The group bot that has this boss for its kite: from before the pull (no tank or damage dealer
// touches a boss an armed kiter would kite) until Feign Death releases it.
Player* PartyBotAI::GetKiterOf(Unit const* pEnemy) const
{
    Group* pGroup = me->GetGroup();
    if (!pGroup || !pEnemy)
        return nullptr;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || !pMember->IsAlive())
            continue;
        PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI());
        if (!pAI || !pAI->m_kiter)
            continue;
        if (pAI->m_kiteTargetGuid == pEnemy->GetObjectGuid() &&
           (pAI->m_kitePhase == PB_KITE_TAKE || pAI->m_kitePhase == PB_KITE_OUT || pAI->m_kitePhase == PB_KITE_END))
            return pMember;
        if (pAI->m_kitePhase == PB_KITE_NONE && pAI->IsKiteCandidate(pEnemy))
            return pMember;
    }
    return nullptr;
}

void PartyBotAI::SetKitePhase(PartyBotKitePhase phase)
{
    m_kitePhase = phase;
    m_kitePhaseTime = WorldTimer::getMSTime();
    m_kiteWaitLogged = false;
}

void PartyBotAI::EndKite(char const* why)
{
    Unit* pBoss = me->GetMap()->GetUnit(m_kiteTargetGuid);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: kite over (%s, step %s, boss %s)", me->GetName(), why,
        GetKitePhaseName(m_kitePhase), pBoss ? GetLogName(pBoss).c_str() : "gone");
    if (m_kitePhase == PB_KITE_OUT || m_kitePhase == PB_KITE_BACK || m_kitePhase == PB_KITE_RETURN)
    {
        me->StopMoving();
        me->GetMotionMaster()->Clear(false, true);
        me->GetMotionMaster()->MoveIdle();
    }
    if (!m_kiteTargetGuid.IsEmpty())
        m_kiteReleased.insert(m_kiteTargetGuid);
    m_kiteTargetGuid.Clear();
    m_kiteIndex = -1;
    SetKitePhase(PB_KITE_NONE);
}

// Every tick (running must not stall between AI updates): path points out and back, waiting
// behind the boss, getting up from Feign Death.
void PartyBotAI::UpdateKiteMovement()
{
    if (m_kitePhase == PB_KITE_NONE)
        return;
    if (!me->IsAlive())
    {
        EndKite("kiter died");
        return;
    }

    Unit* pBoss = me->GetMap()->GetUnit(m_kiteTargetGuid);
    bool const bossThere = pBoss && pBoss->IsAlive() && pBoss->IsInCombat();

    if (m_kitePhase == PB_KITE_FEIGN)
    {
        // User rules 2026-11-16 (no bot cheats): Feign Death can be resisted like a player's. Resisted = the boss
        // still fights the hunter: get up at once and run back to the raid (the tanks take the boss there).
        if (me->HasAuraType(SPELL_AURA_FEIGN_DEATH) && !me->IsFeigningDeathSuccessfully())
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: Feign Death resisted, gets up and runs back", me->GetName());
            me->RemoveSpellsCausingAura(SPELL_AURA_FEIGN_DEATH);
            SetKitePhase(PB_KITE_BACK);
            WakeUp();
            return;
        }
        if (WorldTimer::getMSTimeDiffToNow(m_kitePhaseTime) >= PB_KITE_FEIGN_MIN_TIME &&
           (!me->HasAuraType(SPELL_AURA_FEIGN_DEATH) || !bossThere ||
           (pBoss->GetVictim() != me && !me->IsWithinDist(pBoss, PB_KITE_BACK_CLEARANCE))))
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: gets up after %.1f s (boss %s, on %s, %.0f yd), runs back",
                me->GetName(), WorldTimer::getMSTimeDiffToNow(m_kitePhaseTime) / 1000.0f,
                bossThere ? GetLogName(pBoss).c_str() : "gone",
                bossThere && pBoss->GetVictim() ? pBoss->GetVictim()->GetName() : "nobody",
                bossThere ? me->GetDistance(pBoss) : 0.0f);
            me->RemoveSpellsCausingAura(SPELL_AURA_FEIGN_DEATH);
            SetKitePhase(PB_KITE_BACK);
            WakeUp();
        }
        return;
    }

    if (m_kitePhase == PB_KITE_RETURN)
    {
        if (m_fireDodging || me->HasUnitState(UNIT_STATE_CAN_NOT_MOVE | UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
            return;
        if (me->GetMapId() != m_kiteReturnMapId ||
            me->GetDistance(m_kiteReturnX, m_kiteReturnY, m_kiteReturnZ, SizeFactor::None) < PB_KITE_POINT_REACHED)
        {
            EndKite("back at the pull spot");
            WakeUp();
            return;
        }
        if (WorldTimer::getMSTimeDiffToNow(m_kitePhaseTime) > PB_KITE_RETURN_TIMEOUT)
        {
            EndKite("pull spot not reached in time");
            WakeUp();
            return;
        }
        if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() != POINT_MOTION_TYPE)
            me->GetMotionMaster()->MovePoint(0, m_kiteReturnX, m_kiteReturnY, m_kiteReturnZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
        return;
    }

    if ((m_kitePhase != PB_KITE_OUT && m_kitePhase != PB_KITE_BACK) || m_kiteIndex < 0 || m_fireDodging ||
        me->HasUnitState(UNIT_STATE_CAN_NOT_MOVE | UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
        return;

    std::vector<PartyBotKitePoint> const path = GetKitePath(me->GetMapId());
    if (path.size() < 2)
    {
        EndKite("kite path gone");
        return;
    }
    int32 const last = int32(path.size()) - 1;
    m_kiteIndex = std::min(m_kiteIndex, last);

    // Back: never closer than PB_KITE_BACK_GAP to the boss (it walks back the same way).
    if (m_kitePhase == PB_KITE_BACK && pBoss && pBoss->IsAlive() && pBoss->GetVictim() != me && pBoss->IsMoving() &&
        me->IsWithinDist(pBoss, PB_KITE_BACK_GAP))
    {
        if (!m_kiteWaitLogged)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: waits, boss %.0f yd ahead", me->GetName(), me->GetDistance(pBoss));
            m_kiteWaitLogged = true;
        }
        if (me->IsMoving())
        {
            me->StopMoving();
            me->GetMotionMaster()->Clear(false, true);
            me->GetMotionMaster()->MoveIdle();
        }
        return;
    }
    m_kiteWaitLogged = false;

    bool moveOn = me->GetMotionMaster()->GetCurrentMovementGeneratorType() != POINT_MOTION_TYPE;
    if (GetKitePointDistance(me, path[m_kiteIndex]) < PB_KITE_POINT_REACHED)
    {
        if (m_kitePhase == PB_KITE_OUT && m_kiteIndex == last)
        {
            me->StopMoving();
            me->GetMotionMaster()->Clear(false, true);
            me->GetMotionMaster()->MoveIdle();
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: at the path end after %.1f s (boss %.0f yd), Feign Death in %.0f s",
                me->GetName(), WorldTimer::getMSTimeDiffToNow(m_kitePhaseTime) / 1000.0f,
                bossThere ? me->GetDistance(pBoss) : 0.0f, PB_KITE_END_WAIT / 1000.0f);
            SetKitePhase(PB_KITE_END);
            WakeUp();
            return;
        }
        if (m_kitePhase == PB_KITE_BACK && m_kiteIndex == 0)
        {
            StartKiteReturn();
            WakeUp();
            return;
        }
        m_kiteIndex += m_kitePhase == PB_KITE_OUT ? 1 : -1;
        moveOn = true;
    }
    if (moveOn)
    {
        PartyBotKitePoint const& point = path[m_kiteIndex];
        me->GetMotionMaster()->MovePoint(0, point.x, point.y, point.z, MOVE_PATHFINDING | MOVE_RUN_MODE);
    }
}

// Take -> out: run the path from its point nearest to the hunter.
void PartyBotAI::StartKiteRunOut(Unit* pBoss, char const* why)
{
    std::vector<PartyBotKitePoint> const path = GetKitePath(me->GetMapId());
    int32 nearest = 0;
    for (int32 i = 1; i < int32(path.size()); ++i)
        if (GetKitePointDistance(me, path[i]) < GetKitePointDistance(me, path[nearest]))
            nearest = i;
    m_kiteIndex = nearest;
    if (me->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
        me->InterruptSpell(CURRENT_AUTOREPEAT_SPELL, true);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: runs out (%s) after %.1f s from point %i of %u (boss %.0f yd, on %s)",
        me->GetName(), why, WorldTimer::getMSTimeDiffToNow(m_kitePhaseTime) / 1000.0f, nearest, uint32(path.size()),
        me->GetDistance(pBoss), pBoss->GetVictim() ? pBoss->GetVictim()->GetName() : "nobody");
    SetKitePhase(PB_KITE_OUT);
    UpdateKiteMovement();
}

// Path start reached on the way back: an own move-here spot wins (ReturnToHoldSpot walks there);
// else walk to the spot the kiter stood on when the kite began. There the kite ends and the hunter
// fights freely (normal shooting range, steps back if the boss comes close).
void PartyBotAI::StartKiteReturn()
{
    if (m_holdPosition)
    {
        EndKite("back at the path start, to its own spot");
        return;
    }
    // 2026-11-17 (user: only saved spots while a boss plan is on): back to its saved role spot, not to where it stood.
    if (HasActiveBossProfile(m_leaderGuid) && !GetRoleSpotName().empty())
    {
        EndKite("back at the path start, to its saved spot");
        GoToRoleSpot();
        return;
    }
    if (m_kiteReturnMapId != me->GetMapId() ||
        me->GetDistance(m_kiteReturnX, m_kiteReturnY, m_kiteReturnZ, SizeFactor::None) < PB_KITE_POINT_REACHED)
    {
        EndKite("back at the path start (= pull spot)");
        return;
    }
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: back at the path start, walks to its pull spot (%.1f %.1f, %.0f yd)",
        me->GetName(), m_kiteReturnX, m_kiteReturnY,
        me->GetDistance(m_kiteReturnX, m_kiteReturnY, m_kiteReturnZ, SizeFactor::None));
    SetKitePhase(PB_KITE_RETURN);
    me->GetMotionMaster()->MovePoint(0, m_kiteReturnX, m_kiteReturnY, m_kiteReturnZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
}

// Returns true while the kite runs (the rest of the AI update is skipped).
bool PartyBotAI::UpdateKite()
{
    if (!m_kiter || me->GetClass() != CLASS_HUNTER)
        return false;

    Unit* pBoss = m_kiteTargetGuid.IsEmpty() ? nullptr : me->GetMap()->GetUnit(m_kiteTargetGuid);
    bool const bossThere = pBoss && pBoss->IsAlive() && pBoss->IsInCombat() &&
        !(pBoss->ToCreature() && pBoss->ToCreature()->IsInEvadeMode());

    if (pBoss && pBoss->IsAlive() && !pBoss->IsInCombat() &&
       (m_kitePhase == PB_KITE_TAKE ||
       (m_kitePhase == PB_KITE_OUT && WorldTimer::getMSTimeDiffToNow(m_kitePhaseTime) < PB_KITE_OUT_GRACE)))
    {
        // Opening (kiter pull) or just ran off: the boss is not fighting yet.
        if (m_kitePhase == PB_KITE_TAKE && WorldTimer::getMSTimeDiffToNow(m_kitePhaseTime) > PB_KITE_OPEN_TIMEOUT)
        {
            EndKite("could not open on the boss in time");
            return false;
        }
    }
    else if (m_kitePhase == PB_KITE_TAKE || m_kitePhase == PB_KITE_OUT || m_kitePhase == PB_KITE_END)
    {
        if (!bossThere)
        {
            EndKite("boss dead, reset or fight over");
            return false;
        }
        if (m_orderOverridesCC && m_orderedTargetGuid == m_kiteTargetGuid)
        {
            EndKite("attack order on the boss");
            return false;
        }
    }

    // Start: a boss attacking a group member.
    if (m_kitePhase == PB_KITE_NONE)
    {
        Group* pGroup = me->GetGroup();
        if (!pGroup)
            return false;
        pBoss = nullptr;
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr && !pBoss; itr = itr->next())
        {
            Player* pMember = itr->getSource();
            if (!pMember || !pMember->IsInMap(me))
                continue;
            for (auto const pAttacker : pMember->GetAttackers())
                if (IsKiteCandidate(pAttacker) && !IsKitedByOtherKiter(pAttacker))
                {
                    pBoss = pAttacker;
                    break;
                }
        }
        if (!pBoss)
            return false;

        uint32 const points = GetKitePathSize(me->GetMapId());
        if (points < 2)
        {
            if (!m_kiteNoPathLogged)
            {
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: no kite path for map %u, fights %s normally",
                    me->GetName(), me->GetMapId(), GetLogName(pBoss).c_str());
                SayInParty("No kite path recorded here - I fight normally.");
                m_kiteNoPathLogged = true;
            }
            return false;
        }

        m_kiteTargetGuid = pBoss->GetObjectGuid();
        m_kiteIndex = -1;
        m_kiteDistracted = false;
        m_kiteOpened = false;
        m_kiteRangeTrim = 0.0f;
        m_kiteAtStart = true; // the boss already fights: no walk to the path start
        m_kiteReturnMapId = me->GetMapId();
        m_kiteReturnX = me->GetPositionX();
        m_kiteReturnY = me->GetPositionY();
        m_kiteReturnZ = me->GetPositionZ();
        SetKitePhase(PB_KITE_TAKE);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: takes %s (on %s, %.0f yd; path %u points)", me->GetName(),
            GetLogName(pBoss).c_str(), pBoss->GetVictim() ? pBoss->GetVictim()->GetName() : "nobody",
            me->GetDistance(pBoss), points);
        SayInParty(std::string("Kiting ") + pBoss->GetName() + ".");
    }

    if (m_kitePhase == PB_KITE_FEIGN)
        return true; // lying still (UpdateKiteMovement gets up)

    if (m_kitePhase == PB_KITE_RETURN)
        return true; // walking to the pull spot (UpdateKiteMovement)

    if (m_kitePhase == PB_KITE_BACK)
    {
        // Feigned before running out: not on the path, nothing to run back.
        if (m_kiteIndex < 0)
        {
            EndKite("feigned before running out");
            return false;
        }
        // Running back (UpdateKiteMovement); no shots at the boss on the way.
        if (m_spells.hunter.pAspectOfTheCheetah && !me->HasAura(m_spells.hunter.pAspectOfTheCheetah->Id) &&
            CanTryToCastSpell(me, m_spells.hunter.pAspectOfTheCheetah))
            DoCastSpell(me, m_spells.hunter.pAspectOfTheCheetah);
        return true;
    }

    // Attack state only once the boss fights (attacking first would wake it before the opener).
    if (pBoss->IsInCombat() && me->GetVictim() != pBoss)
    {
        if (me->GetVictim())
            me->AttackStop(true);
        me->Attack(pBoss, false);
    }

    bool const onMe = pBoss->GetVictim() == me;
    bool const caught = onMe && pBoss->CanReachWithMeleeAutoAttack(me);

    // Feign Death: at the end after PB_KITE_END_WAIT or once the boss reaches the kiter; on the
    // way out only when caught and hurt.
    bool const feignNow = (m_kitePhase == PB_KITE_END &&
        (caught || WorldTimer::getMSTimeDiffToNow(m_kitePhaseTime) >= PB_KITE_END_WAIT)) ||
        (caught && me->GetHealthPercent() < PB_KITE_FEIGN_HEALTH_PCT);
    if (feignNow && m_spells.hunter.pFeignDeath)
    {
        if (CanTryToCastSpell(me, m_spells.hunter.pFeignDeath) &&
            DoCastSpell(me, m_spells.hunter.pFeignDeath) == SPELL_CAST_OK)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: Feign Death at step %s (boss %.0f yd%s, health %.0f%%), boss released",
                me->GetName(), GetKitePhaseName(m_kitePhase), me->GetDistance(pBoss), caught ? ", caught" : "",
                me->GetHealthPercent());
            me->StopMoving();
            me->GetMotionMaster()->Clear(false, true);
            me->GetMotionMaster()->MoveIdle();
            m_kiteReleased.insert(m_kiteTargetGuid);
            SetKitePhase(PB_KITE_FEIGN);
            return true;
        }
        if (m_kitePhase == PB_KITE_END && !m_kiteWaitLogged)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: Feign Death not possible (%s)", me->GetName(),
                me->IsSpellReady(m_spells.hunter.pFeignDeath) ? "cast failed" : "on cooldown");
            m_kiteWaitLogged = true;
        }
    }

    // Faster than the boss: Aspect of the Cheetah from the start (before the opener) to the end.
    if ((m_kitePhase == PB_KITE_TAKE || m_kitePhase == PB_KITE_OUT) &&
        m_spells.hunter.pAspectOfTheCheetah && !me->HasAura(m_spells.hunter.pAspectOfTheCheetah->Id) &&
        CanTryToCastSpell(me, m_spells.hunter.pAspectOfTheCheetah) &&
        DoCastSpell(me, m_spells.hunter.pAspectOfTheCheetah) == SPELL_CAST_OK)
        return true;

    if (m_kitePhase == PB_KITE_END)
    {
        me->SetFacingToObject(pBoss);
        return true;
    }

    if (m_kitePhase == PB_KITE_OUT)
    {
        // Running without stopping (UpdateKiteMovement); instant shots only: Distracting Shot right
        // after the opener and whenever the boss is on someone else, else Arcane Shot.
        if ((!m_kiteDistracted || !onMe) && m_spells.hunter.pDistractingShot &&
            CanTryToCastSpell(pBoss, m_spells.hunter.pDistractingShot) &&
            DoCastSpell(pBoss, m_spells.hunter.pDistractingShot) == SPELL_CAST_OK)
        {
            m_kiteDistracted = true;
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: Distracting Shot on the run (boss on %s, %.0f yd)", me->GetName(),
                pBoss->GetVictim() ? pBoss->GetVictim()->GetName() : "nobody", me->GetDistance(pBoss));
            return true;
        }
        if (m_spells.hunter.pArcaneShot && CanTryToCastSpell(pBoss, m_spells.hunter.pArcaneShot))
            DoCastSpell(pBoss, m_spells.hunter.pArcaneShot);
        return true;
    }

    // Never cut the own cast (Aimed Shot opener).
    if (me->IsNonMeleeSpellCasted(false, false, true))
        return true;


    // Take: run out from the nearest path point once Distracting Shot is out (or the boss is on
    // the hunter and close, when there is no Distracting Shot).
    if (onMe && (m_kiteDistracted || me->GetCombatDistance(pBoss) < PB_KITE_RUN_START))
    {
        StartKiteRunOut(pBoss, "boss on me");
        return true;
    }

    // Kiter pull: first to the path start (the user's chosen spot), then open from there.
    if (!m_kiteAtStart && !pBoss->IsInCombat())
    {
        std::vector<PartyBotKitePoint> const path = GetKitePath(me->GetMapId());
        if (!path.empty() && GetKitePointDistance(me, path.front()) >= PB_KITE_POINT_REACHED)
        {
            if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() != POINT_MOTION_TYPE)
            {
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: walks to the kite path start (%.0f yd)", me->GetName(),
                    GetKitePointDistance(me, path.front()));
                me->GetMotionMaster()->MovePoint(0, path.front().x, path.front().y, path.front().z, MOVE_PATHFINDING | MOVE_RUN_MODE);
            }
            return true;
        }
        m_kiteAtStart = true;
        me->StopMoving();
        me->GetMotionMaster()->Clear(false, true);
        me->GetMotionMaster()->MoveIdle();
    }

    // Take: opener from as far as possible (Conflagration and Flamestrike reach 30 yd): cast from where
    // the hunter stands when in range, else walk in only as far as needed, a few yards at a time.
    me->SetFacingToObject(pBoss);
    SpellEntry const* pShot = GetRangedWeaponSpell();
    float const range = pShot ? Spells::GetSpellMaxRange(sSpellRangeStore.LookupEntry(pShot->rangeIndex)) : 30.0f;
    if (!pBoss->IsInCombat() && !m_kiteOpened)
    {
        SpellEntry const* pOpener = m_spells.hunter.pAimedShot && me->IsSpellReady(m_spells.hunter.pAimedShot) ?
            m_spells.hunter.pAimedShot : m_spells.hunter.pArcaneShot;
        SpellCastResult const result = pOpener ? DoCastSpell(pBoss, pOpener) : SPELL_FAILED_ERROR;
        if (result == SPELL_CAST_OK)
        {
            m_kiteOpened = true;
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: opens with %s on %s (%.0f yd)", me->GetName(),
                pOpener->SpellName[0].c_str(), GetLogName(pBoss).c_str(), me->GetDistance(pBoss));
            return true;
        }
        if (result == SPELL_FAILED_OUT_OF_RANGE || result == SPELL_FAILED_LINE_OF_SIGHT)
        {
            // Not in reach yet: walk in (1 yd inside range); still not in reach there: 3 yd closer.
            if (!WalkIntoRange(pBoss, range - m_kiteRangeTrim, "Kite", "shots", 1.0f))
                m_kiteRangeTrim += 3.0f;
        }
        return true;
    }

    // Opener cast: run at once (the boss follows the shot); Distracting Shot goes out on the run.
    if (m_kiteOpened)
    {
        StartKiteRunOut(pBoss, "opener cast");
        return true;
    }

    // Distracting Shot right after the opener, then whenever the boss is on someone else.
    if ((!m_kiteDistracted || !onMe) && m_spells.hunter.pDistractingShot &&
        CanTryToCastSpell(pBoss, m_spells.hunter.pDistractingShot) &&
        DoCastSpell(pBoss, m_spells.hunter.pDistractingShot) == SPELL_CAST_OK)
    {
        m_kiteDistracted = true;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Kite] %s: Distracting Shot on %s (on %s, %.0f yd)", me->GetName(),
            GetLogName(pBoss).c_str(), pBoss->GetVictim() ? pBoss->GetVictim()->GetName() : "nobody", me->GetDistance(pBoss));
        // The boss already fights (opener landed): run at once, no standing.
        if (pBoss->IsInCombat())
            StartKiteRunOut(pBoss, "right after Distracting Shot");
        return true;
    }
    if (m_spells.hunter.pArcaneShot && CanTryToCastSpell(pBoss, m_spells.hunter.pArcaneShot) &&
        DoCastSpell(pBoss, m_spells.hunter.pArcaneShot) == SPELL_CAST_OK)
        return true;
    if (!me->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
        ShootRangedWeapon(pBoss);
    return true;
}

bool PartyBotAI::HunterStepBack(Unit* pVictim)
{
    if (m_steppingBack && !IsSteppingBack())
        m_steppingBack = false;

    if (m_role != ROLE_RANGE_DPS || !CanMoveOnOwn() || IsPullWaiting() || m_steppingBack || HasActiveBossProfile(m_leaderGuid) ||
        me->GetCombatDistance(pVictim) >= PB_STEP_BACK_TRIGGER || pVictim->GetVictim() == me ||
        (m_stepBackTime && WorldTimer::getMSTimeDiffToNow(m_stepBackTime) < PB_STEP_BACK_INTERVAL))
        return false;

    // An enemy that attacks the hunter would only follow: stock melee until the tank takes it.
    for (auto const& pAttacker : me->GetAttackers())
        if (me->GetCombatDistance(pAttacker) < PB_STEP_BACK_TRIGGER)
            return false;

    m_stepBackTime = WorldTimer::getMSTime();

    std::list<Unit*> enemies;
    me->GetEnemyListInRadiusAround(me, PB_STEP_BACK_DISTANCE + PB_STEP_BACK_AGGRO_CLEARANCE + 10.0f, enemies);

    // Away from the target, towards the leader (straight away when the leader stands at the target);
    // then up to 60 degrees to either side.
    Player* pLeader = GetPartyLeader();
    float const baseAngle = pLeader && !pLeader->IsWithinDist(pVictim, PB_STEP_BACK_TRIGGER) ?
        pVictim->GetAngle(pLeader) : pVictim->GetAngle(me);
    static float const offsets[] = { 0.0f, M_PI_F / 6, -M_PI_F / 6, M_PI_F / 3, -M_PI_F / 3 };
    for (float offset : offsets)
    {
        float const angle = baseAngle + offset;
        float x = pVictim->GetPositionX() + PB_STEP_BACK_DISTANCE * cos(angle);
        float y = pVictim->GetPositionY() + PB_STEP_BACK_DISTANCE * sin(angle);
        float z = me->GetPositionZ();
        me->UpdateAllowedPositionZ(x, y, z);
        if (!IsSafeStepBackSpot(pVictim, x, y, z, enemies))
            continue;

        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Move] %s: steps back from %s (%.0f yd, on %s) -> %.0f yd",
            me->GetName(), GetLogName(pVictim).c_str(), me->GetCombatDistance(pVictim),
            pVictim->GetVictim() ? GetLogName(pVictim->GetVictim()).c_str() : "nobody", PB_STEP_BACK_DISTANCE);
        m_steppingBack = true;
        m_stepBackFailGuid.Clear();
        if (me->GetCurrentSpell(CURRENT_GENERIC_SPELL))
            me->InterruptSpell(CURRENT_GENERIC_SPELL);
        me->GetMotionMaster()->MovePoint(0, x, y, z, MOVE_PATHFINDING | MOVE_RUN_MODE);
        return true;
    }

    if (m_stepBackFailGuid != pVictim->GetObjectGuid())
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Move] %s: no safe spot to step back from %s, stays",
            me->GetName(), GetLogName(pVictim).c_str());
        m_stepBackFailGuid = pVictim->GetObjectGuid();
    }
    return false;
}

void PartyBotAI::UpdateInCombatAI_Hunter()
{
    MaintainHunterPet();

    if (UpdateTranqShot())
        return;

    // 25 (user 2026-11-15): in a boss fight, Feign Death every time it is ready together with the Frost Trap, lay
    // the trap while feigned (out of combat), stand up after PB_THREAT_FEIGN_MS and shoot on; the whole fight.
    if (m_spells.hunter.pFeignDeath && m_spells.hunter.pFrostTrap && HasActiveBossProfile(m_leaderGuid) &&
        !me->HasAuraType(SPELL_AURA_FEIGN_DEATH) && !me->IsNonMeleeSpellCasted(false) &&
        me->IsSpellReady(m_spells.hunter.pFeignDeath) && me->IsSpellReady(m_spells.hunter.pFrostTrap) &&
        CanTryToCastSpell(me, m_spells.hunter.pFeignDeath) && DoCastSpell(me, m_spells.hunter.pFeignDeath) == SPELL_CAST_OK)
    {
        m_threatFeignTime = WorldTimer::getMSTime();
        m_feignTrapPending = true;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Hunter] %s: Feign Death for the Frost Trap", me->GetName());
        return;
    }

    if (Unit* pVictim = me->GetVictim())
    {
        CommandPetAttack(pVictim);

        // Walking away: instant shots only (CanTryToCastSpell), no melee strikes.
        if (HunterStepBack(pVictim) || IsSteppingBack())
        {
            if (m_spells.hunter.pArcaneShot && CanTryToCastSpell(pVictim, m_spells.hunter.pArcaneShot))
                DoCastSpell(pVictim, m_spells.hunter.pArcaneShot);
            return;
        }

        if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() == IDLE_MOTION_TYPE
            && me->GetDistance(pVictim) > 30.0f)
        {
            BeginChasing(pVictim);
        }

        if (m_spells.hunter.pVolley &&
           (me->GetEnemyCountInRadiusAround(pVictim, 10.0f) > 2) &&
            CanTryToCastSpell(pVictim, m_spells.hunter.pVolley))
        {
            if (DoCastSpell(pVictim, m_spells.hunter.pVolley) == SPELL_CAST_OK)
                return;
        }

        // 23 (Vael tests 22:50 + 23:49): hunters on their ranged points never shot; why Auto Shot does not
        // start is logged on every change of the reason.
        char idle[160] = {};
        if (!me->HasSpell(PB_SPELL_AUTO_SHOT))
            snprintf(idle, sizeof(idle), "no Auto Shot spell");
        else if (!me->IsMoving() && me->GetCombatDistance(pVictim) <= 8.0f)
        {
            snprintf(idle, sizeof(idle), "too close (%.1f yd combat distance)", me->GetCombatDistance(pVictim));
            // 23 (00:04 test): a hunter holding a spot inside its dead zone of a big boss (Vael: 25 yd from
            // his centre is still "too close") moves its hold point straight back until the combat
            // distance is PB_HUNTER_SPOT_COMBAT_DIST (in sight of the boss; else up to 30 deg to a side).
            if (m_holdPosition && !pVictim->IsMoving() && !HasActiveBossProfile(m_leaderGuid)) // 2026-11-17: saved spots only
            {
                // Centre-to-centre distance (GetDistance2d subtracts the sizes: the 00:22 test moved 0 yd).
                float const back = PB_HUNTER_SPOT_COMBAT_DIST - me->GetCombatDistance(pVictim);
                float const dist = std::sqrt(std::pow(me->GetPositionX() - pVictim->GetPositionX(), 2.0f) +
                    std::pow(me->GetPositionY() - pVictim->GetPositionY(), 2.0f)) + back;
                float const baseAngle = pVictim->GetAngle(me);
                static float const offsets[] = { 0.0f, M_PI_F / 12, -M_PI_F / 12, M_PI_F / 6, -M_PI_F / 6 };
                for (float offset : offsets)
                {
                    float x = pVictim->GetPositionX() + dist * cos(baseAngle + offset);
                    float y = pVictim->GetPositionY() + dist * sin(baseAngle + offset);
                    float z = me->GetPositionZ();
                    me->UpdateAllowedPositionZ(x, y, z);
                    if (std::fabs(z - me->GetPositionZ()) > 3.0f || !pVictim->IsWithinLOS(x, y, z))
                        continue;
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: too close to shoot %s: hold point %.1f yd further back",
                        me->GetName(), GetLogName(pVictim).c_str(), back);
                    m_holdX = x; m_holdY = y; m_holdZ = z;
                    break;
                }
            }
        }
        else if (!me->IsMoving() && !me->IsNonMeleeSpellCasted())
        {
            SpellCastResult const result = me->CastSpell(pVictim, PB_SPELL_AUTO_SHOT, false);
            switch (result)
            {
                case SPELL_FAILED_NEED_AMMO:
                case SPELL_FAILED_NO_AMMO:
                {
                    AddRangedAmmo();
                    break;
                }
                default:
                    break;
            }
            if (result == SPELL_CAST_OK)
                CountFightCast(PB_SPELL_AUTO_SHOT);
            else
                snprintf(idle, sizeof(idle), "Auto Shot fails (result %u), %.1f yd combat distance, sight %s, facing %s",
                    uint32(result), me->GetCombatDistance(pVictim), me->IsWithinLOSInMap(pVictim) ? "yes" : "NO",
                    me->HasInArc(pVictim, M_PI_F / 3) ? "yes" : "NO");
        }
        if (m_hunterIdleReason != idle)
        {
            m_hunterIdleReason = idle;
            if (*idle)
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Hunter] %s: no Auto Shot on %s: %s", me->GetName(),
                    GetLogName(pVictim).c_str(), idle);
        }

        if (m_spells.hunter.pConcussiveShot &&
            pVictim->IsMoving() && (pVictim->GetVictim() == me) &&
            CanTryToCastSpell(pVictim, m_spells.hunter.pConcussiveShot))
        {
            if (DoCastSpell(pVictim, m_spells.hunter.pConcussiveShot) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.hunter.pAimedShot &&
            CanTryToCastSpell(pVictim, m_spells.hunter.pAimedShot))
        {
            if (DoCastSpell(pVictim, m_spells.hunter.pAimedShot) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.hunter.pArcaneShot &&
            CanTryToCastSpell(pVictim, m_spells.hunter.pArcaneShot))
        {
            if (DoCastSpell(pVictim, m_spells.hunter.pArcaneShot) == SPELL_CAST_OK)
                return;
        }

        // 25: a sting only on a boss or a 30k+ health target (adds die before it ticks out).
        if (m_spells.hunter.pSerpentSting && (IsBossTarget(pVictim) || pVictim->GetHealth() >= 30000) &&
            CanTryToCastSpell(pVictim, m_spells.hunter.pSerpentSting))
        {
            if (DoCastSpell(pVictim, m_spells.hunter.pSerpentSting) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.hunter.pMultiShot &&
            CanTryToCastSpell(pVictim, m_spells.hunter.pMultiShot))
        {
            if (DoCastSpell(pVictim, m_spells.hunter.pMultiShot) == SPELL_CAST_OK)
                return;
        }

        if (GetAttackersInRangeCount(8.0f))
        {
            Unit* pAttacker = *me->GetAttackers().begin();

            if (m_spells.hunter.pScareBeast &&
                CanTryToCastSpell(pAttacker, m_spells.hunter.pScareBeast))
            {
                if (DoCastSpell(pAttacker, m_spells.hunter.pScareBeast) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.hunter.pDisengage &&
                CanTryToCastSpell(pAttacker, m_spells.hunter.pDisengage))
            {
                if (DoCastSpell(pAttacker, m_spells.hunter.pDisengage) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.hunter.pAspectOfTheMonkey &&
                CanTryToCastSpell(me, m_spells.hunter.pAspectOfTheMonkey))
            {
                if (DoCastSpell(me, m_spells.hunter.pAspectOfTheMonkey) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.hunter.pFeignDeath &&
               (me->GetHealthPercent() < 20.0f) &&
                CanTryToCastSpell(me, m_spells.hunter.pFeignDeath))
            {
                if (DoCastSpell(me, m_spells.hunter.pFeignDeath) == SPELL_CAST_OK)
                    return;
            }
        }

        if (pVictim->CanReachWithMeleeAutoAttack(me))
        {
            if (m_spells.hunter.pWingClip &&
                CanTryToCastSpell(pVictim, m_spells.hunter.pWingClip))
            {
                DoCastSpell(pVictim, m_spells.hunter.pWingClip);
            }

            if (m_spells.hunter.pMongooseBite &&
                CanTryToCastSpell(pVictim, m_spells.hunter.pMongooseBite))
            {
                DoCastSpell(pVictim, m_spells.hunter.pMongooseBite);
            }

            if (m_spells.hunter.pRaptorStrike &&
                CanTryToCastSpell(pVictim, m_spells.hunter.pRaptorStrike))
            {
                DoCastSpell(pVictim, m_spells.hunter.pRaptorStrike);
            }
        }
        else
        {
            if (m_spells.hunter.pAspectOfTheHawk &&
                CanTryToCastSpell(me, m_spells.hunter.pAspectOfTheHawk))
            {
                if (DoCastSpell(me, m_spells.hunter.pAspectOfTheHawk) == SPELL_CAST_OK)
                    return;
            }
        }
    }
}

void PartyBotAI::UpdateOutOfCombatAI_Mage()
{
    SpellEntry const* pBuffSpell = nullptr;
    if (Player* pTarget = SelectBuffTarget(m_spells.mage.pArcaneIntellect, m_spells.mage.pArcaneBrilliance, pBuffSpell))
    {
        if (CanTryToCastSpell(pTarget, pBuffSpell))
        {
            if (DoCastSpell(pTarget, pBuffSpell) == SPELL_CAST_OK)
            {
                m_isBuffing = true;
                me->ClearTarget();
                return;
            }
        }
    }

    if (m_spells.mage.pIceArmor &&
        CanTryToCastSpell(me, m_spells.mage.pIceArmor))
    {
        if (DoCastSpell(me, m_spells.mage.pIceArmor) == SPELL_CAST_OK)
        {
            m_isBuffing = true;
            me->ClearTarget();
            return;
        }
    }

    if (m_spells.mage.pIceBarrier &&
        CanTryToCastSpell(me, m_spells.mage.pIceBarrier))
    {
        if (DoCastSpell(me, m_spells.mage.pIceBarrier) == SPELL_CAST_OK)
        {
            m_isBuffing = true;
            me->ClearTarget();
            return;
        }
    }

    if (m_isBuffing &&
       (!m_spells.mage.pArcaneIntellect ||
        !me->HasGCD(m_spells.mage.pArcaneIntellect)))
    {
        m_isBuffing = false;
    }

    if (me->GetVictim())
        UpdateInCombatAI_Mage();
}

void PartyBotAI::UpdateInCombatAI_Mage()
{
    if (Unit* pVictim = me->GetVictim())
    {
        if (m_spells.mage.pCombustion &&
            CanTryToCastSpell(me, m_spells.mage.pCombustion))
        {
            if (DoCastSpell(me, m_spells.mage.pCombustion) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.mage.pPyroblast &&
           ((m_spells.mage.pPresenceOfMind && me->HasAura(m_spells.mage.pPresenceOfMind->Id)) ||
            (!pVictim->IsInCombat() && (pVictim->GetMaxHealth() > me->GetMaxHealth()) && (me->GetDistance(pVictim) > 30.0f))) &&
            CanTryToCastSpell(pVictim, m_spells.mage.pPyroblast))
        {
            if (DoCastSpell(pVictim, m_spells.mage.pPyroblast) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.mage.pIceBlock &&
           (me->GetHealthPercent() < 10.0f) &&
            CanTryToCastSpell(me, m_spells.mage.pIceBlock))
        {
            if (DoCastSpell(me, m_spells.mage.pIceBlock) == SPELL_CAST_OK)
                return;
        }

        if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() == IDLE_MOTION_TYPE
            && me->GetDistance(pVictim) > 30.0f)
        {
            BeginChasing(pVictim);
        }
        else if (GetAttackersInRangeCount(10.0f))
        {
            // Party bots never run away from what hits them (the tank comes for it); they
            // shield or root it and keep casting.
            if (m_spells.mage.pManaShield &&
               (me->GetPowerPercent(POWER_MANA) > 20.0f) &&
                CanTryToCastSpell(me, m_spells.mage.pManaShield))
            {
                if (DoCastSpell(me, m_spells.mage.pManaShield) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.mage.pFrostNova &&
               !pVictim->HasUnitState(UNIT_STATE_ROOT) &&
               !pVictim->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL) &&
                CanTryToCastSpell(me, m_spells.mage.pFrostNova))
            {
                if (DoCastSpell(me, m_spells.mage.pFrostNova) == SPELL_CAST_OK)
                    return;
            }
        }

        if (me->GetEnemyCountInRadiusAround(me, 10.0f) > 1)
        {
            if (m_spells.mage.pConeofCold && !me->IsMoving() &&
                CanTryToCastSpell(me, m_spells.mage.pConeofCold))
            {
                if (DoCastSpell(pVictim, m_spells.mage.pConeofCold) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.mage.pBlastWave &&
                CanTryToCastSpell(me, m_spells.mage.pBlastWave))
            {
                if (DoCastSpell(me, m_spells.mage.pBlastWave) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.mage.pArcaneExplosion &&
                CanTryToCastSpell(me, m_spells.mage.pArcaneExplosion))
            {
                if (DoCastSpell(me, m_spells.mage.pArcaneExplosion) == SPELL_CAST_OK)
                    return;
            }
        }

        if (m_spells.mage.pBlizzard &&
           (me->GetEnemyCountInRadiusAround(pVictim, 10.0f) > 2) &&
            CanTryToCastSpell(pVictim, m_spells.mage.pBlizzard))
        {
            if (DoCastSpell(pVictim, m_spells.mage.pBlizzard) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.mage.pPolymorph)
        {
            if (Unit* pTarget = SelectAttackerDifferentFrom(pVictim))
            {
                if (pTarget->GetHealthPercent() > 20.0f &&
                    CanTryToCastSpell(pTarget, m_spells.mage.pPolymorph) &&
                    CanUseCrowdControl(m_spells.mage.pPolymorph, pTarget))
                {
                    if (DoCastSpell(pTarget, m_spells.mage.pPolymorph) == SPELL_CAST_OK)
                        return;
                }
            }
        }

        if (m_spells.mage.pArcanePower && !HoldDpsCooldowns() &&
            (me->GetPowerPercent(POWER_MANA) > 50.0f) &&
            CanTryToCastSpell(me, m_spells.mage.pArcanePower))
        {
            if (DoCastSpell(me, m_spells.mage.pArcanePower) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.mage.pPresenceOfMind && !HoldDpsCooldowns() &&
           (me->GetPowerPercent(POWER_MANA) > 50.0f) &&
            CanTryToCastSpell(me, m_spells.mage.pPresenceOfMind))
        {
            if (DoCastSpell(me, m_spells.mage.pPresenceOfMind) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.mage.pScorch &&
           (pVictim->GetHealthPercent() < 20.0f) &&
            CanTryToCastSpell(pVictim, m_spells.mage.pScorch))
        {
            if (DoCastSpell(pVictim, m_spells.mage.pScorch) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.mage.pFrostbolt &&
            CanTryToCastSpell(pVictim, m_spells.mage.pFrostbolt))
        {
            if (DoCastSpell(pVictim, m_spells.mage.pFrostbolt) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.mage.pFireBlast &&
            CanTryToCastSpell(pVictim, m_spells.mage.pFireBlast))
        {
            if (DoCastSpell(pVictim, m_spells.mage.pFireBlast) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.mage.pFireball &&
            CanTryToCastSpell(pVictim, m_spells.mage.pFireball))
        {
            if (DoCastSpell(pVictim, m_spells.mage.pFireball) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.mage.pEvocation &&
           (me->GetPowerPercent(POWER_MANA) < 30.0f) &&
           (GetAttackersInRangeCount(10.0f) == 0) &&
            CanTryToCastSpell(me, m_spells.mage.pEvocation))
        {
            if (DoCastSpell(me, m_spells.mage.pEvocation) == SPELL_CAST_OK)
                return;
        }

        if (me->HasSpell(PB_SPELL_SHOOT_WAND) &&
           !me->IsMoving() &&
           (me->GetPowerPercent(POWER_MANA) < 5.0f) &&
           !me->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
            if (me->CastSpell(pVictim, PB_SPELL_SHOOT_WAND, false) == SPELL_CAST_OK)
                CountFightCast(PB_SPELL_SHOOT_WAND);
    }
}

void PartyBotAI::UpdateOutOfCombatAI_Priest()
{
    SpellEntry const* pBuffSpell = nullptr;
    if (Player* pTarget = SelectBuffTarget(m_spells.priest.pPowerWordFortitude, m_spells.priest.pPrayerofFortitude, pBuffSpell))
    {
        if (CanTryToCastSpell(pTarget, pBuffSpell))
        {
            if (DoCastSpell(pTarget, pBuffSpell) == SPELL_CAST_OK)
            {
                m_isBuffing = true;
                me->ClearTarget();
                return;
            }
        }
    }

    if (Player* pTarget = SelectBuffTarget(m_spells.priest.pDivineSpirit, m_spells.priest.pPrayerofSpirit, pBuffSpell))
    {
        if (CanTryToCastSpell(pTarget, pBuffSpell))
        {
            if (DoCastSpell(pTarget, pBuffSpell) == SPELL_CAST_OK)
            {
                m_isBuffing = true;
                me->ClearTarget();
                return;
            }
        }
    }

    if (Player* pTarget = SelectBuffTarget(m_spells.priest.pShadowProtection, m_spells.priest.pPrayerofShadowProtection, pBuffSpell))
    {
        if (CanTryToCastSpell(pTarget, pBuffSpell))
        {
            if (DoCastSpell(pTarget, pBuffSpell) == SPELL_CAST_OK)
            {
                m_isBuffing = true;
                me->ClearTarget();
                return;
            }
        }
    }

    if (m_spells.priest.pInnerFire &&
        CanTryToCastSpell(me, m_spells.priest.pInnerFire))
    {
        if (DoCastSpell(me, m_spells.priest.pInnerFire) == SPELL_CAST_OK)
        {
            m_isBuffing = true;
            me->ClearTarget();
            return;
        }
    }

    if (m_isBuffing &&
       (!m_spells.priest.pPowerWordFortitude ||
        !me->HasGCD(m_spells.priest.pPowerWordFortitude)))
    {
        m_isBuffing = false;
    }

    // 27: same need rules as in combat (a healer without threat runs this while the raid fights).
    if (UpdateHealerHeals())
        return;

    if (me->GetVictim())
        UpdateInCombatAI_Priest();
}

void PartyBotAI::UpdateInCombatAI_Priest()
{
    // Shield self only when hit or hurt, not at every pull.
    if (m_spells.priest.pPowerWordShield &&
       (!me->GetAttackers().empty() || me->GetHealthPercent() < 50.0f) &&
        CanTryToCastSpell(me, m_spells.priest.pPowerWordShield))
    {
        if (DoCastSpell(me, m_spells.priest.pPowerWordShield) == SPELL_CAST_OK)
            return;
    }

    if (!me->GetAttackers().empty() &&
        m_role != ROLE_TANK)
    {
        if (m_spells.priest.pFade &&
            CanTryToCastSpell(me, m_spells.priest.pFade))
        {
            if (DoCastSpell(me, m_spells.priest.pFade) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.priest.pShackleUndead)
        {
            Unit* pAttacker = *me->GetAttackers().begin();
            if ((pAttacker->GetHealth() > me->GetHealth()) &&
                CanTryToCastSpell(pAttacker, m_spells.priest.pShackleUndead) &&
                CanUseCrowdControl(m_spells.priest.pShackleUndead, pAttacker))
            {
                if (DoCastSpell(pAttacker, m_spells.priest.pShackleUndead) == SPELL_CAST_OK)
                    return;
            }
        }
    }

    if (m_spells.priest.pInnerFocus &&
       (me->GetPowerPercent(POWER_MANA) < 50.0f) &&
        CanTryToCastSpell(me, m_spells.priest.pInnerFocus))
    {
        DoCastSpell(me, m_spells.priest.pInnerFocus);
    }

    if (GetRole() == ROLE_HEALER || (!me->GetVictim() && me->GetShapeshiftForm() == FORM_NONE))
    {
        // Shield allies being attacked.
        if (m_spells.priest.pPowerWordShield)
        {
            // 25 (Razorgore: 96 shields while everyone was hit, healers out of mana): raids shield only a tank or a
            // player under 50% health. 26 (kill 22:12: a priest cast 35 shields = 17.5k of its 19.7k mana, all priests
            // out of mana from 1:32-3:10): tanks too only when low (under 60%).
            Player* pTarget = SelectShieldTarget();
            if (pTarget && me->GetMap()->IsRaid() && pTarget->GetHealthPercent() >=
                (GetSlotOf(GetTankSlots(), pTarget) == PB_TANK_SLOT_NONE ? 50.0f : 60.0f))
                pTarget = nullptr;
            if (pTarget)
            {
                if (CanTryToCastSpell(pTarget, m_spells.priest.pPowerWordShield))
                {
                    if (DoCastSpell(pTarget, m_spells.priest.pPowerWordShield) == SPELL_CAST_OK)
                        return;
                }
            }
        }

        if (GetRole() == ROLE_HEALER)
        {
            if (UpdateHealerHeals()) // 27
                return;
        }
        else
        {
            // Direct heal more seriously injured.
            if (Unit* pTarget = SelectHealTarget(60.0f, 80.0f))
                if (HealInjuredTargetDirect(pTarget))
                    return;

            // Apply HoT aura for small injuries.
            if (Unit* pTarget = SelectPeriodicHealTarget(80.0f, 90.0f))
                if (HealInjuredTargetPeriodic(pTarget))
                    return;
        }
    }
    else if (Unit* pVictim = me->GetVictim())
    {
        if (m_spells.priest.pShadowform &&
            CanTryToCastSpell(me, m_spells.priest.pShadowform))
        {
            if (DoCastSpell(me, m_spells.priest.pShadowform) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.priest.pVampiricEmbrace &&
            CanTryToCastSpell(pVictim, m_spells.priest.pVampiricEmbrace))
        {
            if (DoCastSpell(pVictim, m_spells.priest.pVampiricEmbrace) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.priest.pMindBlast &&
            CanTryToCastSpell(pVictim, m_spells.priest.pMindBlast))
        {
            if (DoCastSpell(pVictim, m_spells.priest.pMindBlast) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.priest.pShadowWordPain &&
            CanTryToCastSpell(pVictim, m_spells.priest.pShadowWordPain))
        {
            if (DoCastSpell(pVictim, m_spells.priest.pShadowWordPain) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.priest.pDevouringPlague &&
            CanTryToCastSpell(pVictim, m_spells.priest.pDevouringPlague))
        {
            if (DoCastSpell(pVictim, m_spells.priest.pDevouringPlague) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.priest.pPsychicScream &&
            GetAttackersInRangeCount(10.0f) &&
            CanTryToCastSpell(me, m_spells.priest.pPsychicScream))
        {
            if (DoCastSpell(me, m_spells.priest.pPsychicScream) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.priest.pManaBurn &&
           (pVictim->GetPowerType() == POWER_MANA) &&
            CanTryToCastSpell(pVictim, m_spells.priest.pManaBurn))
        {
            if (DoCastSpell(pVictim, m_spells.priest.pManaBurn) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.priest.pMindFlay &&
           (!GetAttackersInRangeCount(10.0f) || me->HasAuraType(SPELL_AURA_SCHOOL_ABSORB)) &&
            CanTryToCastSpell(pVictim, m_spells.priest.pMindFlay))
        {
            if (DoCastSpell(pVictim, m_spells.priest.pMindFlay) == SPELL_CAST_OK)
                return;
        }

        if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() == IDLE_MOTION_TYPE
            && me->GetDistance(pVictim) > 30.0f)
        {
            BeginChasing(pVictim);
        }

        if (me->GetShapeshiftForm() == FORM_NONE)
        {
            if (m_spells.priest.pHolyNova &&
                GetAttackersInRangeCount(10.0f) > 2 &&
                CanTryToCastSpell(me, m_spells.priest.pHolyNova))
            {
                if (DoCastSpell(me, m_spells.priest.pHolyNova) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.priest.pSmite &&
                CanTryToCastSpell(pVictim, m_spells.priest.pSmite))
            {
                if (DoCastSpell(pVictim, m_spells.priest.pSmite) == SPELL_CAST_OK)
                    return;
            }
        }

        if (me->HasSpell(PB_SPELL_SHOOT_WAND) &&
           !me->IsMoving() &&
           (me->GetPowerPercent(POWER_MANA) < 10.0f) &&
           !me->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
            if (me->CastSpell(pVictim, PB_SPELL_SHOOT_WAND, false) == SPELL_CAST_OK)
                CountFightCast(PB_SPELL_SHOOT_WAND);
    }
}

void PartyBotAI::UpdateOutOfCombatAI_Warlock()
{
    if (m_spells.warlock.pDetectInvisibility)
    {
        if (Player* pTarget = SelectBuffTarget(m_spells.warlock.pDetectInvisibility))
        {
            if (CanTryToCastSpell(pTarget, m_spells.warlock.pDetectInvisibility))
            {
                if (DoCastSpell(pTarget, m_spells.warlock.pDetectInvisibility) == SPELL_CAST_OK)
                {
                    m_isBuffing = true;
                    me->ClearTarget();
                    return;
                }
            }
        }
    }

    if (m_spells.warlock.pDemonArmor &&
        CanTryToCastSpell(me, m_spells.warlock.pDemonArmor))
    {
        if (DoCastSpell(me, m_spells.warlock.pDemonArmor) == SPELL_CAST_OK)
        {
            m_isBuffing = true;
            me->ClearTarget();
            return;
        }
    }

    if (m_isBuffing &&
       (!m_spells.warlock.pDetectInvisibility ||
        !me->HasGCD(m_spells.warlock.pDetectInvisibility)))
    {
        m_isBuffing = false;
    }

    if (Unit* pVictim = me->GetVictim())
    {
        if (Pet* pPet = me->GetPet())
        {
            // 20b: passive like hunter pets (no running off after whelps); same attack rules as the
            // hunter pet (raids: only a boss that is on a tank).
            if (!pPet->HasReactState(REACT_PASSIVE))
                pPet->SetReactState(REACT_PASSIVE);
            if (!pPet->GetVictim())
                CommandPetAttack(pVictim);
        }

        UpdateInCombatAI_Warlock();
    }
    else
        if (!m_petDismissedForFight) // 2026-11-17: dismissed for the fight (Chromaggus pet hiding)
            SummonPetIfNeeded();
}

void PartyBotAI::UpdateInCombatAI_Warlock()
{
    if (Unit* pVictim = me->GetVictim())
    {
        if (m_spells.warlock.pDeathCoil &&
           (pVictim->CanReachWithMeleeAutoAttack(me) || pVictim->IsNonMeleeSpellCasted()) &&
            CanTryToCastSpell(pVictim, m_spells.warlock.pDeathCoil))
        {
            if (DoCastSpell(pVictim, m_spells.warlock.pDeathCoil) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.warlock.pShadowburn &&
           (pVictim->GetHealthPercent() < 10.0f) &&
            CanTryToCastSpell(pVictim, m_spells.warlock.pShadowburn))
        {
            if (DoCastSpell(pVictim, m_spells.warlock.pShadowburn) == SPELL_CAST_OK)
                return;
        }

        bool const raid = me->GetMap()->IsRaid();
        // 25: raids: no Searing Pain (less damage per mana than Shadow Bolt, high threat), no fears (feared adds
        // run into the raid), Immolate only for the Conflagrate spec, Life Tap before the mana runs out.
        if (!raid && m_spells.warlock.pSearingPain &&
           (pVictim->GetHealthPercent() < 20.0f) &&
            CanTryToCastSpell(pVictim, m_spells.warlock.pSearingPain))
        {
            if (DoCastSpell(pVictim, m_spells.warlock.pSearingPain) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.warlock.pBanish &&
            me->GetAttackers().size() > 1)
        {
            Unit* pAttacker = *me->GetAttackers().begin();
            if ((pAttacker->GetHealth() > me->GetHealth()) &&
                CanTryToCastSpell(pAttacker, m_spells.warlock.pBanish))
            {
                if (DoCastSpell(pAttacker, m_spells.warlock.pBanish) == SPELL_CAST_OK)
                    return;
            }
        }

        if (m_spells.warlock.pRainOfFire &&
           (me->GetEnemyCountInRadiusAround(pVictim, 10.0f) > 2) &&
            CanTryToCastSpell(pVictim, m_spells.warlock.pRainOfFire))
        {
            if (DoCastSpell(pVictim, m_spells.warlock.pRainOfFire) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.warlock.pDemonicSacrifice)
        {
            if (Pet* pPet = me->GetPet())
            {
                if (pPet->IsAlive() &&
                    CanTryToCastSpell(pPet, m_spells.warlock.pDemonicSacrifice))
                {
                    if (DoCastSpell(pPet, m_spells.warlock.pDemonicSacrifice) == SPELL_CAST_OK)
                        return;
                }
            }
        }

        // 25 (Razorgore: 251 damage-over-time casts on adds of 7-9k health, 45 Shadow Bolts): damage over time only
        // on a boss or a target with 30k+ health; quick kills get Shadow Bolt.
        bool const longTarget = IsBossTarget(pVictim) || pVictim->GetHealth() >= 30000;

        if (longTarget && m_spells.warlock.pImmolate && (!raid || m_spells.warlock.pConflagrate) &&
            CanTryToCastSpell(pVictim, m_spells.warlock.pImmolate))
        {
            if (DoCastSpell(pVictim, m_spells.warlock.pImmolate) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.warlock.pConflagrate &&
            CanTryToCastSpell(pVictim, m_spells.warlock.pConflagrate))
        {
            if (DoCastSpell(pVictim, m_spells.warlock.pConflagrate) == SPELL_CAST_OK)
                return;
        }

        if (longTarget && m_spells.warlock.pCorruption &&
            CanTryToCastSpell(pVictim, m_spells.warlock.pCorruption))
        {
            if (DoCastSpell(pVictim, m_spells.warlock.pCorruption) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.warlock.pSiphonLife &&
           (me->GetHealthPercent() < 80.0f) &&
            CanTryToCastSpell(pVictim, m_spells.warlock.pSiphonLife))
        {
            if (DoCastSpell(pVictim, m_spells.warlock.pSiphonLife) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.warlock.pDrainLife &&
           (me->GetHealthPercent() < 30.0f) &&
            CanTryToCastSpell(pVictim, m_spells.warlock.pDrainLife))
        {
            if (DoCastSpell(pVictim, m_spells.warlock.pDrainLife) == SPELL_CAST_OK)
                return;
        }

        if (!raid && m_spells.warlock.pFear &&
            pVictim->GetVictim() == me &&
            CanTryToCastSpell(pVictim, m_spells.warlock.pFear))
        {
            if (DoCastSpell(pVictim, m_spells.warlock.pFear) == SPELL_CAST_OK)
                return;
        }

        // 20b: a warlock with an assigned boss curse never replaces it with Curse of Agony on a boss
        // (one curse per warlock and target).
        if (longTarget && m_spells.warlock.pCurseofAgony && !(IsBossTarget(pVictim) && GetAssignedBossCurse()) &&
            CanTryToCastSpell(pVictim, m_spells.warlock.pCurseofAgony))
        {
            if (DoCastSpell(pVictim, m_spells.warlock.pCurseofAgony) == SPELL_CAST_OK)
                return;
        }

        if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() == IDLE_MOTION_TYPE
            && me->GetDistance(pVictim) > 30.0f)
        {
            BeginChasing(pVictim);
        }

        if (!raid && m_spells.warlock.pHowlofTerror &&
            GetAttackersInRangeCount(10.0f) > 1 &&
            CanTryToCastSpell(me, m_spells.warlock.pHowlofTerror))
        {
            if (DoCastSpell(me, m_spells.warlock.pHowlofTerror) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.warlock.pLifeTap && raid &&
           (me->GetPowerPercent(POWER_MANA) < 30.0f) && (me->GetHealthPercent() > 60.0f) &&
            CanTryToCastSpell(me, m_spells.warlock.pLifeTap))
        {
            if (DoCastSpell(me, m_spells.warlock.pLifeTap) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.warlock.pShadowBolt &&
            CanTryToCastSpell(pVictim, m_spells.warlock.pShadowBolt))
        {
            if (DoCastSpell(pVictim, m_spells.warlock.pShadowBolt) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.warlock.pLifeTap &&
           (me->GetPowerPercent(POWER_MANA) < 10.0f) &&
           (me->GetHealthPercent() > 70.0f) &&
            CanTryToCastSpell(me, m_spells.warlock.pLifeTap))
        {
            if (DoCastSpell(me, m_spells.warlock.pLifeTap) == SPELL_CAST_OK)
                return;
        }

        if (me->HasSpell(PB_SPELL_SHOOT_WAND) &&
           !me->IsMoving() &&
           (me->GetPowerPercent(POWER_MANA) < 5.0f) &&
           !me->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
            if (me->CastSpell(pVictim, PB_SPELL_SHOOT_WAND, false) == SPELL_CAST_OK)
                CountFightCast(PB_SPELL_SHOOT_WAND);
    }
}

void PartyBotAI::UpdateOutOfCombatAI_Warrior()
{
    if (m_spells.warrior.pBattleStance &&
        CanTryToCastSpell(me, m_spells.warrior.pBattleStance))
    {
        if (DoCastSpell(me, m_spells.warrior.pBattleStance) == SPELL_CAST_OK)
            return;
    }

    // No Bloodrage out of combat (B13): it puts the warrior in combat, healers heal it and the group
    // counts as fighting. Without rage the shout waits for the fight (UpdateInCombatAI_Warrior).
    if (m_spells.warrior.pBattleShout &&
       !me->HasAura(m_spells.warrior.pBattleShout->Id) &&
        CanTryToCastSpell(me, m_spells.warrior.pBattleShout))
        DoCastSpell(me, m_spells.warrior.pBattleShout);

    if (Unit* pVictim = me->GetVictim())
    {
        if (m_spells.warrior.pCharge &&
            CanTryToCastSpell(pVictim, m_spells.warrior.pCharge))
        {
            if (DoCastSpell(pVictim, m_spells.warrior.pCharge) == SPELL_CAST_OK)
                return;
        }
    }
}

void PartyBotAI::UpdateInCombatAI_Warrior()
{
    // Tank: Defensive Stance first in every fight (more threat, Revenge); out of combat the bot
    // returns to Battle Stance for Charge.
    if (m_role == ROLE_TANK && m_spells.warrior.pDefensiveStance &&
        !me->HasAura(m_spells.warrior.pDefensiveStance->Id) &&
        CanTryToCastSpell(me, m_spells.warrior.pDefensiveStance) &&
        DoCastSpell(me, m_spells.warrior.pDefensiveStance) == SPELL_CAST_OK)
        return;

    if (Unit* pVictim = me->GetVictim())
    {
        // 23 Vaelastrasz: a bombed tank (Burning Adrenaline) dies at the explosion anyway: every
        // defensive cooldown now, so it surely holds the boss until then.
        if (m_role == ROLE_TANK && IsDoomedToDie(me))
        {
            for (SpellEntry const* pSpell : { m_spells.warrior.pShieldWall, m_spells.warrior.pLastStand })
            {
                if (pSpell && CanTryToCastSpell(me, pSpell) && DoCastSpell(me, pSpell) == SPELL_CAST_OK)
                {
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: Burning Adrenaline: %s (health %.0f%%)", me->GetName(),
                        pSpell->SpellName[0].c_str(), me->GetHealthPercent());
                    return;
                }
            }
        }

        // Tank short of rage in a real fight: Bloodrage for early threat (B13).
        if (m_role == ROLE_TANK && m_spells.warrior.pBloodrage && me->IsInCombat() &&
            me->GetPower(POWER_RAGE) < PB_BLOODRAGE_MAX_RAGE &&
            me->GetHealthPercent() > PB_BLOODRAGE_MIN_HEALTH_PCT &&
            CanTryToCastSpell(me, m_spells.warrior.pBloodrage) &&
            DoCastSpell(me, m_spells.warrior.pBloodrage) == SPELL_CAST_OK)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: Bloodrage (rage %u, health %.0f%%)",
                me->GetName(), me->GetPower(POWER_RAGE) / 10, me->GetHealthPercent());
            return;
        }

        if (m_spells.warrior.pExecute &&
           (pVictim->GetHealthPercent() < 20.0f) &&
            CanTryToCastSpell(pVictim, m_spells.warrior.pExecute))
        {
            if (DoCastSpell(pVictim, m_spells.warrior.pExecute) == SPELL_CAST_OK)
                return;
        }

        // 25: damage dealers: Bloodthirst / Mortal Strike / Whirlwind first (their main damage).
        if (m_role != ROLE_TANK)
            for (SpellEntry const* pMain : { m_spells.warrior.pBloodthirst, m_spells.warrior.pMortalStrike })
                if (pMain && CanTryToCastSpell(pVictim, pMain) && DoCastSpell(pVictim, pMain) == SPELL_CAST_OK)
                    return;
        if (m_role != ROLE_TANK && m_spells.warrior.pWhirlwind && me->CanReachWithMeleeAutoAttack(pVictim) &&
            CanTryToCastSpell(me, m_spells.warrior.pWhirlwind) && DoCastSpell(me, m_spells.warrior.pWhirlwind) == SPELL_CAST_OK)
            return;

        if (m_spells.warrior.pOverpower &&
            CanTryToCastSpell(pVictim, m_spells.warrior.pOverpower))
        {
            if (DoCastSpell(pVictim, m_spells.warrior.pOverpower) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.warrior.pLastStand && !SaveTankCooldowns() &&
            me->GetHealthPercent() < PB_LAST_STAND_HEALTH_PCT &&
            CanTryToCastSpell(me, m_spells.warrior.pLastStand))
        {
            if (DoCastSpell(me, m_spells.warrior.pLastStand) == SPELL_CAST_OK)
            {
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: Last Stand (health %.0f%%)", me->GetName(), me->GetHealthPercent());
                return;
            }
        }

        if (m_spells.warrior.pConcussionBlow &&
           (pVictim->IsNonMeleeSpellCasted() || pVictim->IsMoving() || (me->GetHealthPercent() < 50.0f)) &&
            CanTryToCastSpell(pVictim, m_spells.warrior.pConcussionBlow))
        {
            if (DoCastSpell(pVictim, m_spells.warrior.pConcussionBlow) == SPELL_CAST_OK)
                return;
        }

        // Tank rage order: Revenge (cheap, most threat) > Sunder stacks > Shield Block only when
        // hurt or with spare rage, so Shield Block cannot starve Sunder of rage.
        // Revenge: Defensive Stance, after a block/dodge/parry (aura state checked by the cast rules).
        if (m_spells.warrior.pRevenge &&
            CanTryToCastSpell(pVictim, m_spells.warrior.pRevenge))
        {
            if (DoCastSpell(pVictim, m_spells.warrior.pRevenge) == SPELL_CAST_OK)
            {
                if (m_role == ROLE_TANK)
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: Revenge on %s (rage %u)",
                        me->GetName(), GetLogName(pVictim).c_str(), me->GetPower(POWER_RAGE) / 10);
                return;
            }
        }

        // Sunder Armor: stack to the maximum (5), then refresh shortly before it runs out.
        // While a Sunder is due and the tank is in reach, rage is saved for it (see below).
        bool saveRageForSunder = false;
        // 20b (user 2026-11-14 08:50): a tank hitting a boss that attacks someone else spends all rage
        // on threat: Shield Slam, else Sunder Armor every time (also at 5/5), nothing else (08:43 test:
        // OT1/OT2 at rage 8-27 used Rend, Sunder only as a refresh).
        bool const bossBackup = m_role == ROLE_TANK && IsBossTarget(pVictim) && pVictim->GetVictim() != me;
        if (bossBackup && m_spells.warrior.pShieldSlam && me->GetShapeshiftForm() == FORM_DEFENSIVESTANCE && IsWearingShield(me) &&
            CanTryToCastSpell(pVictim, m_spells.warrior.pShieldSlam) && DoCastSpell(pVictim, m_spells.warrior.pShieldSlam) == SPELL_CAST_OK)
            return;
        if (m_spells.warrior.pSunderArmor && m_role == ROLE_TANK)
        {
            uint32 stacks = 0;
            int32 remaining = 0;
            if (SpellAuraHolder const* pHolder = pVictim->GetSpellAuraHolder(m_spells.warrior.pSunderArmor->Id))
            {
                stacks = pHolder->GetStackAmount();
                remaining = pHolder->GetAuraDuration();
            }
            uint32 const maxStacks = std::max<uint32>(1, m_spells.warrior.pSunderArmor->GetStackAmount());

            bool const sunderDue = stacks < maxStacks || remaining < PB_SUNDER_REFRESH_MS || bossBackup;
            saveRageForSunder = sunderDue && me->CanReachWithMeleeAutoAttack(pVictim) &&
                me->GetPower(POWER_RAGE) < Spell::CalculatePowerCost(m_spells.warrior.pSunderArmor, me);

            if (sunderDue &&
                CanTryToCastSpell(pVictim, m_spells.warrior.pSunderArmor) &&
                DoCastSpell(pVictim, m_spells.warrior.pSunderArmor) == SPELL_CAST_OK)
            {
                if (stacks < maxStacks)
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: Sunder Armor (%u) on %s, stack %u/%u (rage %u)",
                        me->GetName(), m_spells.warrior.pSunderArmor->Id, GetLogName(pVictim).c_str(), stacks + 1, maxStacks,
                        me->GetPower(POWER_RAGE) / 10);
                else
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: Sunder Armor (%u) on %s, refresh %u/%u (%.1f s left, rage %u)",
                        me->GetName(), m_spells.warrior.pSunderArmor->Id, GetLogName(pVictim).c_str(), stacks, maxStacks, remaining / 1000.0f,
                        me->GetPower(POWER_RAGE) / 10);
                return;
            }
        }

        if (me->GetShapeshiftForm() == FORM_DEFENSIVESTANCE &&
            IsWearingShield(me))
        {
            if (!me->GetAttackers().empty())
            {
                if (m_spells.warrior.pShieldBlock &&
                    (m_role != ROLE_TANK || me->GetHealthPercent() < PB_SHIELD_BLOCK_HEALTH_PCT ||
                     me->GetPower(POWER_RAGE) >= PB_SHIELD_BLOCK_SPARE_RAGE) &&
                    CanTryToCastSpell(me, m_spells.warrior.pShieldBlock))
                {
                    if (DoCastSpell(me, m_spells.warrior.pShieldBlock) == SPELL_CAST_OK)
                    {
                        if (m_role == ROLE_TANK)
                            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: Shield Block (health %.0f%%, rage %u)",
                                me->GetName(), me->GetHealthPercent(), me->GetPower(POWER_RAGE) / 10);
                        return;
                    }
                }

                if (m_spells.warrior.pShieldWall && !SaveTankCooldowns() &&
                   (me->GetHealthPercent() < 40.0f) &&
                    CanTryToCastSpell(me, m_spells.warrior.pShieldWall))
                {
                    if (DoCastSpell(me, m_spells.warrior.pShieldWall) == SPELL_CAST_OK)
                    {
                        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Tank] %s: Shield Wall (health %.0f%%)", me->GetName(), me->GetHealthPercent());
                        return;
                    }
                }
            }

            if (m_spells.warrior.pShieldSlam &&
                CanTryToCastSpell(pVictim, m_spells.warrior.pShieldSlam))
            {
                if (DoCastSpell(pVictim, m_spells.warrior.pShieldSlam) == SPELL_CAST_OK)
                    return;
            }
        }

        // Not enough rage for a due Sunder: spend nothing else (Revenge, Shield Block when hurt and
        // taunts above still go out), auto-attack builds the rage.
        if (saveRageForSunder)
            return;

        if (m_spells.warrior.pThunderClap &&
            m_role == ROLE_TANK &&
            CanTryToCastSpell(pVictim, m_spells.warrior.pThunderClap))
        {
            if (DoCastSpell(pVictim, m_spells.warrior.pThunderClap) == SPELL_CAST_OK)
                return;
        }

        bool const raidDps = m_role != ROLE_TANK && me->GetMap()->IsRaid();
        if (m_spells.warrior.pHamstring && !raidDps &&
            pVictim->IsMoving() &&
           !pVictim->HasUnitState(UNIT_STATE_ROOT) &&
           !pVictim->HasAuraType(SPELL_AURA_MOD_DECREASE_SPEED) &&
            CanTryToCastSpell(pVictim, m_spells.warrior.pHamstring))
        {
            if (DoCastSpell(pVictim, m_spells.warrior.pHamstring) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.warrior.pRend && !me->GetMap()->IsRaid() &&
            CanTryToCastSpell(pVictim, m_spells.warrior.pRend))
        {
            if (DoCastSpell(pVictim, m_spells.warrior.pRend) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.warrior.pIntimidatingShout &&
           (me->GetHealthPercent() < 30.0f) &&
           (GetAttackersInRangeCount(10.0f) > 2) &&
            CanTryToCastSpell(pVictim, m_spells.warrior.pIntimidatingShout))
        {
            if (DoCastSpell(pVictim, m_spells.warrior.pIntimidatingShout) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.warrior.pRetaliation &&
           (GetAttackersInRangeCount(10.0f) > 2) &&
            CanTryToCastSpell(me, m_spells.warrior.pRetaliation))
        {
            if (DoCastSpell(me, m_spells.warrior.pRetaliation) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.warrior.pSweepingStrikes &&
            CanTryToCastSpell(me, m_spells.warrior.pSweepingStrikes) &&
           (me->GetEnemyCountInRadiusAround(pVictim, 10.0f) > 2))
        {
            if (DoCastSpell(me, m_spells.warrior.pSweepingStrikes) == SPELL_CAST_OK)
                return;
        }

        if (m_role != ROLE_TANK &&
           (me->GetHealthPercent() > 60.0f) && (pVictim->GetHealthPercent() > 40.0f) &&
           !me->HasUnitState(UNIT_STATE_ROOT) &&
           !me->IsImmuneToMechanic(MECHANIC_FEAR))
        {
            if (m_spells.warrior.pRecklessness && !HoldDpsCooldowns() &&
                CanTryToCastSpell(me, m_spells.warrior.pRecklessness))
            {
                if (DoCastSpell(me, m_spells.warrior.pRecklessness) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.warrior.pDeathWish && !HoldDpsCooldowns() &&
                CanTryToCastSpell(me, m_spells.warrior.pDeathWish))
            {
                if (DoCastSpell(me, m_spells.warrior.pDeathWish) == SPELL_CAST_OK)
                    return;
            }
        }

        if (m_spells.warrior.pMortalStrike &&
            CanTryToCastSpell(pVictim, m_spells.warrior.pMortalStrike))
        {
            if (DoCastSpell(pVictim, m_spells.warrior.pMortalStrike) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.warrior.pBloodthirst &&
            CanTryToCastSpell(pVictim, m_spells.warrior.pBloodthirst))
        {
            if (DoCastSpell(pVictim, m_spells.warrior.pBloodthirst) == SPELL_CAST_OK)
                return;
        }

        if ((me->GetHealthPercent() < 20.0f) ||
            m_role == ROLE_TANK)
        {
            if (m_spells.warrior.pDefensiveStance &&
                CanTryToCastSpell(me, m_spells.warrior.pDefensiveStance))
            {
                DoCastSpell(me, m_spells.warrior.pDefensiveStance);
            }
        }
        else
        {
            if (m_spells.warrior.pBerserkerStance &&
                CanTryToCastSpell(me, m_spells.warrior.pBerserkerStance))
            {
                DoCastSpell(me, m_spells.warrior.pBerserkerStance);
            }
        }

        if (m_spells.warrior.pIntercept &&
            CanTryToCastSpell(pVictim, m_spells.warrior.pIntercept))
        {
            if (DoCastSpell(pVictim, m_spells.warrior.pIntercept) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.warrior.pWhirlwind &&
            CanTryToCastSpell(me, m_spells.warrior.pWhirlwind))
        {
            if (DoCastSpell(me, m_spells.warrior.pWhirlwind) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.warrior.pDisarm && !me->GetMap()->IsRaid() &&
            IsMeleeWeaponClass(pVictim->GetClass()) &&
            CanTryToCastSpell(pVictim, m_spells.warrior.pDisarm))
        {
            if (DoCastSpell(pVictim, m_spells.warrior.pDisarm) == SPELL_CAST_OK)
                return;
        }

        // Self-cast area debuff: the "aura already on target" rule checks the caster, so check the enemy.
        if (m_spells.warrior.pDemoralizingShout &&
            m_role == ROLE_TANK &&
           !pVictim->HasAura(m_spells.warrior.pDemoralizingShout->Id) &&
            CanTryToCastSpell(me, m_spells.warrior.pDemoralizingShout))
        {
            if (DoCastSpell(me, m_spells.warrior.pDemoralizingShout) == SPELL_CAST_OK)
                return;
        }

        // Battle Shout in the fight (B13: out of combat there is often no rage for it).
        if (m_spells.warrior.pBattleShout &&
           !me->HasAura(m_spells.warrior.pBattleShout->Id) &&
            CanTryToCastSpell(me, m_spells.warrior.pBattleShout))
        {
            if (DoCastSpell(me, m_spells.warrior.pBattleShout) == SPELL_CAST_OK)
                return;
        }

        if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() == IDLE_MOTION_TYPE
            && !me->CanReachWithMeleeAutoAttack(pVictim))
        {
            BeginChasing(pVictim);
        }

        // 25 (Razorgore: 454 Cleave + 238 Heroic Strike, only 65 Bloodthirst): damage dealers dump rage on the next
        // swing only with 60+ rage, or 35+ while Bloodthirst/Mortal Strike and Whirlwind are on cooldown.
        uint32 const rage = me->GetPower(POWER_RAGE);
        bool const strikeReady = (m_spells.warrior.pBloodthirst && me->IsSpellReady(m_spells.warrior.pBloodthirst)) ||
            (m_spells.warrior.pMortalStrike && me->IsSpellReady(m_spells.warrior.pMortalStrike)) ||
            (m_spells.warrior.pWhirlwind && me->IsSpellReady(m_spells.warrior.pWhirlwind));
        bool const dumpRage = m_role == ROLE_TANK ? rage > 300 : (rage >= 600 || (rage >= 350 && !strikeReady));
        if (dumpRage)
        {
            if (m_spells.warrior.pCleave && me->GetEnemyCountInRadiusAround(pVictim, 8.0f) > 1)
            {
                if (CanTryToCastSpell(pVictim, m_spells.warrior.pCleave))
                {
                    if (DoCastSpell(pVictim, m_spells.warrior.pCleave) == SPELL_CAST_OK)
                        return;
                }
            }
            else
            {
                if (m_spells.warrior.pHeroicStrike &&
                    CanTryToCastSpell(pVictim, m_spells.warrior.pHeroicStrike))
                {
                    if (DoCastSpell(pVictim, m_spells.warrior.pHeroicStrike) == SPELL_CAST_OK)
                        return;
                }
            }
        }
    }
    else // no victim
    {
        if (m_spells.warrior.pBattleShout &&
            CanTryToCastSpell(me, m_spells.warrior.pBattleShout))
        {
            if (DoCastSpell(me, m_spells.warrior.pBattleShout) == SPELL_CAST_OK)
                return;
        }
    }
}

bool PartyBotAI::ShouldEnterStealth() const
{
    if (me->IsMounted())
        return false;

    // 20a stealth hold: a rogue with devices to disarm stays stealthed.
    if (HasDeviceJob())
        return true;

    if (me->GetVictim() || me->InBattleGround() || me->IsFFAPvP())
        return true;

    if (me->GetHealthPercent() < 10.0f)
        return true;

    if (Player* pLeader = GetPartyLeader())
    {
        if (pLeader->IsDead() || pLeader->IsFeigningDeathSuccessfully() ||
            pLeader->HasAuraType(SPELL_AURA_MOD_STEALTH) ||
            pLeader->HasAuraType(SPELL_AURA_MOD_INVISIBILITY))
            return true;
    }

    return false;
}

bool PartyBotAI::EnterStealthIfNeeded(SpellEntry const* pStealthSpell)
{
    if (pStealthSpell)
    {
        bool const shouldStealth = ShouldEnterStealth();

        if (me->HasAura(pStealthSpell->Id))
        {
            if (!shouldStealth)
                me->RemoveAurasDueToSpellByCancel(pStealthSpell->Id);
        }
        else
        {
            if (shouldStealth &&
                CanTryToCastSpell(me, pStealthSpell) &&
                DoCastSpell(me, pStealthSpell) == SPELL_CAST_OK)
                return true;
        }
    }

    return false;
}

void PartyBotAI::UpdateOutOfCombatAI_Rogue()
{
    if (m_spells.rogue.pMainHandPoison &&
        CanTryToCastSpell(me, m_spells.rogue.pMainHandPoison))
    {
        if (CastWeaponBuff(m_spells.rogue.pMainHandPoison, EQUIPMENT_SLOT_MAINHAND) == SPELL_CAST_OK)
            return;
    }

    if (m_spells.rogue.pOffHandPoison &&
        CanTryToCastSpell(me, m_spells.rogue.pOffHandPoison))
    {
        if (CastWeaponBuff(m_spells.rogue.pOffHandPoison, EQUIPMENT_SLOT_OFFHAND) == SPELL_CAST_OK)
            return;
    }

    if (EnterStealthIfNeeded(m_spells.rogue.pStealth))
        return;

    if (me->GetVictim())
        UpdateInCombatAI_Rogue();
}

void PartyBotAI::UpdateInCombatAI_Rogue()
{
    if (Unit* pVictim = me->GetVictim())
    {
        if (me->HasAuraType(SPELL_AURA_MOD_STEALTH))
        {
            if (m_spells.rogue.pPremeditation &&
                CanTryToCastSpell(pVictim, m_spells.rogue.pPremeditation))
            {
                DoCastSpell(pVictim, m_spells.rogue.pPremeditation);
            }

            if (pVictim->IsCaster())
            {
                if (m_spells.rogue.pGarrote &&
                    CanTryToCastSpell(pVictim, m_spells.rogue.pGarrote))
                {
                    if (DoCastSpell(pVictim, m_spells.rogue.pGarrote) == SPELL_CAST_OK)
                        return;
                }
            }
            else
            {
                if (m_spells.rogue.pAmbush &&
                    CanTryToCastSpell(pVictim, m_spells.rogue.pAmbush))
                {
                    if (DoCastSpell(pVictim, m_spells.rogue.pAmbush) == SPELL_CAST_OK)
                        return;
                }

                if (m_spells.rogue.pCheapShot &&
                    CanTryToCastSpell(pVictim, m_spells.rogue.pCheapShot))
                {
                    if (DoCastSpell(pVictim, m_spells.rogue.pCheapShot) == SPELL_CAST_OK)
                        return;
                }
            }
        }
        else
        {
            if (m_spells.rogue.pVanish &&
                (me->GetHealthPercent() < 10.0f))
            {
                if (m_spells.rogue.pPreparation &&
                    !me->IsSpellReady(m_spells.rogue.pVanish) &&
                    CanTryToCastSpell(me, m_spells.rogue.pPreparation))
                {
                    if (DoCastSpell(me, m_spells.rogue.pPreparation) == SPELL_CAST_OK)
                        return;
                }

                if (CanTryToCastSpell(me, m_spells.rogue.pVanish))
                {
                    if (DoCastSpell(me, m_spells.rogue.pVanish) == SPELL_CAST_OK)
                        return;
                }
            }
        }

        // 26 (fight report 15:51: 1 Eviscerate and 1-2 Slice and Dice in 376 s; 21 target switches and dying adds
        // lost the points): raids: Slice and Dice from 2 points, Eviscerate at 5 or from 3 on a target under 25%.
        SpellAuraHolder const* pSnD = m_spells.rogue.pSliceAndDice ? me->GetSpellAuraHolder(m_spells.rogue.pSliceAndDice->Id) : nullptr;
        bool const snDLow = m_spells.rogue.pSliceAndDice && (!pSnD || pSnD->GetAuraDuration() < 3000) &&
            pVictim->GetHealthPercent() > 10.0f;
        uint8 const comboPoints = me->GetComboPoints();
        if (comboPoints > 4 || (me->GetMap()->IsRaid() &&
           ((snDLow && comboPoints >= 2) || (comboPoints >= 3 && pVictim->GetHealthPercent() < 25.0f))))
        {
            std::vector<SpellEntry const*> vSpells;

            // Give priority to Slice and Dice over other finishing moves.
            if (snDLow)
                vSpells.push_back(m_spells.rogue.pSliceAndDice);
            else if (me->GetMap()->IsRaid() && m_spells.rogue.pEviscerate)
                vSpells.push_back(m_spells.rogue.pEviscerate); // 25: raids: Eviscerate (no random Kidney/Expose/Rupture)
            else
            {
                if (m_spells.rogue.pEviscerate)
                    vSpells.push_back(m_spells.rogue.pEviscerate);
                if (m_spells.rogue.pKidneyShot && !pVictim->IsImmuneToMechanic(MECHANIC_STUN))
                    vSpells.push_back(m_spells.rogue.pKidneyShot);
                if (m_spells.rogue.pExposeArmor)
                    vSpells.push_back(m_spells.rogue.pExposeArmor);
                if (m_spells.rogue.pRupture)
                    vSpells.push_back(m_spells.rogue.pRupture);
            }

            if (!vSpells.empty())
            {
                SpellEntry const* pComboSpell = SelectRandomContainerElement(vSpells);
                if (CanTryToCastSpell(pVictim, pComboSpell))
                {
                    if (DoCastSpell(pVictim, pComboSpell) == SPELL_CAST_OK)
                        return;
                }
            }
        }

        if (m_spells.rogue.pBlind && !me->GetMap()->IsRaid())
        {
            if (Unit* pTarget = SelectAttackerDifferentFrom(pVictim))
            {
                if (CanTryToCastSpell(pTarget, m_spells.rogue.pBlind) &&
                    CanUseCrowdControl(m_spells.rogue.pBlind, pTarget))
                {
                    if (DoCastSpell(pTarget, m_spells.rogue.pBlind) == SPELL_CAST_OK)
                    {
                        me->AttackStop();
                        AttackStart(pVictim);
                        return;
                    }
                }
            }
        }

        // 25: raids: Adrenaline Rush on cooldown.
        if (m_spells.rogue.pAdrenalineRush && !HoldDpsCooldowns() &&
           (me->GetMap()->IsRaid() || !me->GetPower(POWER_ENERGY)) &&
            CanTryToCastSpell(me, m_spells.rogue.pAdrenalineRush))
        {
            if (DoCastSpell(me, m_spells.rogue.pAdrenalineRush) == SPELL_CAST_OK)
                return;
        }

        if (!me->HasAuraType(SPELL_AURA_MOD_STEALTH))
        {
            if (m_spells.rogue.pEvasion &&
               (me->GetHealthPercent() < 80.0f) &&
               ((GetAttackersInRangeCount(10.0f) > 2) || !IsRangedDamageClass(pVictim->GetClass())) &&
                CanTryToCastSpell(me, m_spells.rogue.pEvasion))
            {
                if (DoCastSpell(me, m_spells.rogue.pEvasion) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.rogue.pColdBlood &&
                CanTryToCastSpell(me, m_spells.rogue.pColdBlood))
            {
                DoCastSpell(me, m_spells.rogue.pColdBlood);
            }

            if (m_spells.rogue.pBladeFlurry && !HoldDpsCooldowns() &&
                CanTryToCastSpell(me, m_spells.rogue.pBladeFlurry))
            {
                if (DoCastSpell(me, m_spells.rogue.pBladeFlurry) == SPELL_CAST_OK)
                    return;
            }
        }

        if (m_spells.rogue.pBackstab &&
            CanTryToCastSpell(pVictim, m_spells.rogue.pBackstab))
        {
            if (DoCastSpell(pVictim, m_spells.rogue.pBackstab) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.rogue.pGhostlyStrike &&
            CanTryToCastSpell(pVictim, m_spells.rogue.pGhostlyStrike))
        {
            if (DoCastSpell(pVictim, m_spells.rogue.pGhostlyStrike) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.rogue.pHemorrhage &&
            CanTryToCastSpell(pVictim, m_spells.rogue.pHemorrhage))
        {
            if (DoCastSpell(pVictim, m_spells.rogue.pHemorrhage) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.rogue.pSinisterStrike &&
            CanTryToCastSpell(pVictim, m_spells.rogue.pSinisterStrike))
        {
            if (DoCastSpell(pVictim, m_spells.rogue.pSinisterStrike) == SPELL_CAST_OK)
                return;
        }

        if (m_spells.rogue.pSprint &&
           !me->HasUnitState(UNIT_STATE_ROOT) &&
           !me->CanReachWithMeleeAutoAttack(pVictim) &&
            CanTryToCastSpell(me, m_spells.rogue.pSprint))
        {
            if (DoCastSpell(me, m_spells.rogue.pSprint) == SPELL_CAST_OK)
                return;
        }
    }
}

bool PartyBotAI::EnterCombatDruidForm()
{
    if (m_spells.druid.pCatForm &&
        GetRole() == ROLE_MELEE_DPS &&
        CanTryToCastSpell(me, m_spells.druid.pCatForm))
    {
        if (DoCastSpell(me, m_spells.druid.pCatForm) == SPELL_CAST_OK)
            return true;
    }

    if (m_spells.druid.pBearForm &&
       (m_role == ROLE_TANK || GetRole() == ROLE_MELEE_DPS) &&
        CanTryToCastSpell(me, m_spells.druid.pBearForm))
    {
        if (DoCastSpell(me, m_spells.druid.pBearForm) == SPELL_CAST_OK)
            return true;
    }

    if (m_spells.druid.pMoonkinForm &&
        GetRole() == ROLE_RANGE_DPS &&
        CanTryToCastSpell(me, m_spells.druid.pMoonkinForm))
    {
        if (DoCastSpell(me, m_spells.druid.pMoonkinForm) == SPELL_CAST_OK)
            return true;
    }

    return false;
}

// 26 (user 2026-11-15): Thorns only on tanks and melee (casters, healers and hunters are not hit in melee;
// the druid spent its mana on 40 Thorns). Bots by role; players: slotted tank, warrior or rogue.
Player* PartyBotAI::SelectThornsTarget() const
{
    SpellEntry const* pThorns = m_spells.druid.pThorns;
    Group* pGroup = me->GetGroup();
    if (!pThorns || !pGroup || (me->GetVictim() && !me->IsInCombat()))
        return nullptr;
    PartyBotTankSlotMap const& slots = GetTankSlots();
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        if (Player* pMember = itr->getSource())
        {
            bool melee;
            if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                melee = pAI->m_role == ROLE_TANK || pAI->m_role == ROLE_MELEE_DPS;
            else
                melee = GetSlotOf(slots, pMember) != PB_TANK_SLOT_NONE || pMember->GetClass() == CLASS_WARRIOR ||
                    pMember->GetClass() == CLASS_ROGUE;
            if (melee && me->IsValidHelpfulTarget(pMember) && !pMember->IsGameMaster() && IsValidBuffTarget(pMember, pThorns) &&
                me->IsWithinLOSInMap(pMember) && me->IsWithinDist(pMember, 30.0f))
                return pMember;
        }
    return nullptr;
}

void PartyBotAI::UpdateOutOfCombatAI_Druid()
{
    // Make sure bot leaves combat form if his role is changed to healer.
    if (GetRole() == ROLE_HEALER && me->GetShapeshiftForm() != FORM_NONE &&
        me->HasAuraType(SPELL_AURA_MOD_SHAPESHIFT))
    {
        me->RemoveSpellsCausingAura(SPELL_AURA_MOD_SHAPESHIFT);
        return;
    }

    // Feral druids (tank: bear, melee: cat) always keep enough mana to shift back after buffing.
    SpellEntry const* pFeralForm = m_role == ROLE_TANK ? m_spells.druid.pBearForm :
                                   (m_role == ROLE_MELEE_DPS ? m_spells.druid.pCatForm : nullptr);
    auto keepsBearFormMana = [this, pFeralForm](SpellEntry const* pSpell)
    {
        if (!pFeralForm)
            return true;
        return me->GetPower(POWER_MANA) >= Spell::CalculatePowerCost(pSpell, me) +
               Spell::CalculatePowerCost(pFeralForm, me);
    };

    // Out of combat and no target: a feral druid leaves its form when someone needs Mark of the
    // Wild or Thorns and the mana allows it; it buffs below and shifts back afterwards.
    if (pFeralForm && !me->GetVictim() && me->GetShapeshiftForm() != FORM_NONE &&
        me->HasAuraType(SPELL_AURA_MOD_SHAPESHIFT))
    {
        SpellEntry const* pNeededBuff = nullptr;
        bool needsBuff = SelectBuffTarget(m_spells.druid.pMarkoftheWild, m_spells.druid.pGiftoftheWild, pNeededBuff) &&
                         pNeededBuff && keepsBearFormMana(pNeededBuff);
        if (!needsBuff && m_spells.druid.pThorns)
            needsBuff = SelectThornsTarget() && keepsBearFormMana(m_spells.druid.pThorns);
        if (needsBuff)
        {
            me->RemoveSpellsCausingAura(SPELL_AURA_MOD_SHAPESHIFT);
            return;
        }
    }

    SpellEntry const* pBuffSpell = nullptr;
    if (Player* pTarget = SelectBuffTarget(m_spells.druid.pMarkoftheWild, m_spells.druid.pGiftoftheWild, pBuffSpell))
    {
        if (keepsBearFormMana(pBuffSpell) && CanTryToCastSpell(pTarget, pBuffSpell))
        {
            if (DoCastSpell(pTarget, pBuffSpell) == SPELL_CAST_OK)
            {
                m_isBuffing = true;
                me->ClearTarget();
                return;
            }
        }
    }

    if (m_spells.druid.pThorns)
    {
        if (Player* pTarget = SelectThornsTarget())
        {
            if (keepsBearFormMana(m_spells.druid.pThorns) && CanTryToCastSpell(pTarget, m_spells.druid.pThorns))
            {
                if (DoCastSpell(pTarget, m_spells.druid.pThorns) == SPELL_CAST_OK)
                {
                    m_isBuffing = true;
                    me->ClearTarget();
                    return;
                }
            }
        }
    }

    if (m_spells.druid.pNaturesGrasp &&
        CanTryToCastSpell(me, m_spells.druid.pNaturesGrasp))
    {
        if (DoCastSpell(me, m_spells.druid.pNaturesGrasp) == SPELL_CAST_OK)
            return;
    }

    if (m_isBuffing &&
       (!m_spells.druid.pMarkoftheWild ||
        !me->HasGCD(m_spells.druid.pMarkoftheWild)))
    {
        m_isBuffing = false;
    }

    if (me->GetShapeshiftForm() == FORM_NONE)
    {
        if (EnterCombatDruidForm())
            return;

        // 27: healers by need (also while the raid fights and this druid has no threat yet); others as before.
        if (GetRole() == ROLE_HEALER ? UpdateHealerHeals() :
            (me->GetPowerPercent(POWER_MANA) > 80.0f && FindAndHealInjuredAlly()))
            return;
    }
    else if (me->GetShapeshiftForm() == FORM_CAT)
    {
        if (EnterStealthIfNeeded(m_spells.druid.pProwl))
            return;
    }

    if (me->GetVictim())
        UpdateInCombatAI_Druid();
}

void PartyBotAI::UpdateInCombatAI_Druid()
{
    ShapeshiftForm const form = me->GetShapeshiftForm();

    if (m_spells.druid.pBarkskin &&
        (form == FORM_NONE || form == FORM_MOONKIN) &&
        (me->GetHealthPercent() < 50.0f) &&
        CanTryToCastSpell(me, m_spells.druid.pBarkskin))
    {
        if (DoCastSpell(me, m_spells.druid.pBarkskin) == SPELL_CAST_OK)
            return;
    }

    // Tanks shift to bear form before anything else (no healing/HoTs in caster form first).
    if (form == FORM_NONE && m_role == ROLE_TANK && EnterCombatDruidForm())
        return;

    if (form == FORM_NONE)
    {
        if (m_spells.druid.pHibernate &&
            m_role != ROLE_TANK &&
            !me->GetAttackers().empty())
        {
            Unit* pAttacker = *me->GetAttackers().begin();
            if (CanTryToCastSpell(pAttacker, m_spells.druid.pHibernate) &&
                CanUseCrowdControl(m_spells.druid.pHibernate, pAttacker))
            {
                if (DoCastSpell(pAttacker, m_spells.druid.pHibernate) == SPELL_CAST_OK)
                    return;
            }
        }

        if (GetRole() == ROLE_HEALER)
        {
            if (UpdateHealerHeals()) // 27: also Swiftmend and Innervate
                return;
        }
        else
        {
            // Prioritize applying HoTs.
            if (Unit* pTarget = SelectPeriodicHealTarget(80.0f, 90.0f))
                if (HealInjuredTargetPeriodic(pTarget))
                    return;

            // Direct heal: Swiftmend first (instant) when the target has a druid's Rejuvenation or
            // Regrowth (same check as the core's Swiftmend script).
            if (Unit* pTarget = SelectHealTarget(60.0f, 70.0f))
            {
                if (m_spells.druid.pSwiftmend &&
                    pTarget->GetAura(SPELL_AURA_PERIODIC_HEAL, SPELLFAMILY_DRUID, uint64(0x50)) &&
                    CanTryToCastSpell(pTarget, m_spells.druid.pSwiftmend) &&
                    DoCastSpell(pTarget, m_spells.druid.pSwiftmend) == SPELL_CAST_OK)
                    return;

                if (HealInjuredTargetDirect(pTarget))
                    return;
            }

            if (m_spells.druid.pInnervate &&
               (me->GetHealthPercent() > 40.0f) &&
               (me->GetPowerPercent(POWER_MANA) < 10.0f) &&
                CanTryToCastSpell(me, m_spells.druid.pInnervate))
            {
                if (DoCastSpell(me, m_spells.druid.pInnervate) == SPELL_CAST_OK)
                    return;
            }
        }

        if (EnterCombatDruidForm())
            return;
    }

    Unit* pVictim = me->GetVictim();
    if (!pVictim)
        return;

    if (form != FORM_NONE &&
        me->HasUnitState(UNIT_STATE_ROOT) &&
        me->HasAuraType(SPELL_AURA_MOD_SHAPESHIFT) &&
        (m_role != ROLE_TANK || !me->CanReachWithMeleeAutoAttack(pVictim)))
        me->RemoveSpellsCausingAura(SPELL_AURA_MOD_SHAPESHIFT);

    if (GetRole() == ROLE_HEALER)
        return;

    switch (form)
    {
        case FORM_CAT:
        {
            if (me->HasDistanceCasterMovement())
                me->SetCasterChaseDistance(0.0f);

            if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() == IDLE_MOTION_TYPE
                && !me->CanReachWithMeleeAutoAttack(pVictim))
            {
                BeginChasing(pVictim);
            }

            if (me->HasAuraType(SPELL_AURA_MOD_STEALTH))
            {
                if (m_spells.druid.pPounce &&
                    CanTryToCastSpell(pVictim, m_spells.druid.pPounce))
                {
                    if (DoCastSpell(pVictim, m_spells.druid.pPounce) == SPELL_CAST_OK)
                        return;
                }
                if (m_spells.druid.pRavage &&
                    CanTryToCastSpell(pVictim, m_spells.druid.pRavage))
                {
                    if (DoCastSpell(pVictim, m_spells.druid.pRavage) == SPELL_CAST_OK)
                        return;
                }
                if (m_spells.druid.pTigersFury &&
                    CanTryToCastSpell(me, m_spells.druid.pTigersFury))
                {
                    if (DoCastSpell(me, m_spells.druid.pTigersFury) == SPELL_CAST_OK)
                        return;
                }
                return;
            }

            if (m_spells.druid.pCower &&
                GetAttackersInRangeCount(8.0f))
            {
                Unit* pAttacker = *me->GetAttackers().begin();
                if (CanTryToCastSpell(me, m_spells.druid.pCower))
                {
                    if (DoCastSpell(me, m_spells.druid.pCower) == SPELL_CAST_OK)
                        return;
                }
            }

            if (me->GetComboPoints() > 4)
            {
                if (m_spells.druid.pFerociousBite &&
                    CanTryToCastSpell(pVictim, m_spells.druid.pFerociousBite))
                {
                    if (DoCastSpell(pVictim, m_spells.druid.pFerociousBite) == SPELL_CAST_OK)
                        return;
                }

                if (m_spells.druid.pRip &&
                    CanTryToCastSpell(pVictim, m_spells.druid.pRip))
                {
                    if (DoCastSpell(pVictim, m_spells.druid.pRip) == SPELL_CAST_OK)
                        return;
                }
            }

            if (!me->CanReachWithMeleeAutoAttack(pVictim))
            {
                if (m_spells.druid.pFaerieFireFeral &&
                    CanTryToCastSpell(pVictim, m_spells.druid.pFaerieFireFeral))
                {
                    if (DoCastSpell(pVictim, m_spells.druid.pFaerieFireFeral) == SPELL_CAST_OK)
                        return;
                }

                if (m_spells.druid.pDash &&
                    pVictim->IsMoving() &&
                    CanTryToCastSpell(me, m_spells.druid.pDash))
                {
                    if (DoCastSpell(me, m_spells.druid.pDash) == SPELL_CAST_OK)
                        return;
                }
            }

            if (m_spells.druid.pShred &&
                CanTryToCastSpell(pVictim, m_spells.druid.pShred))
            {
                if (DoCastSpell(pVictim, m_spells.druid.pShred) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.druid.pRake &&
                CanTryToCastSpell(pVictim, m_spells.druid.pRake))
            {
                if (DoCastSpell(pVictim, m_spells.druid.pRake) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.druid.pClaw &&
                CanTryToCastSpell(pVictim, m_spells.druid.pClaw))
            {
                if (DoCastSpell(pVictim, m_spells.druid.pClaw) == SPELL_CAST_OK)
                    return;
            }

            break;
        }
        case FORM_BEAR:
        case FORM_DIREBEAR:
        {
            if (me->HasDistanceCasterMovement())
                me->SetCasterChaseDistance(0.0f);

            if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() == IDLE_MOTION_TYPE
                && !me->CanReachWithMeleeAutoAttack(pVictim))
            {
                BeginChasing(pVictim);
            }

            if (m_spells.druid.pFeralCharge &&
                CanTryToCastSpell(pVictim, m_spells.druid.pFeralCharge))
            {
                if (DoCastSpell(pVictim, m_spells.druid.pFeralCharge) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.druid.pFrenziedRegeneration &&
                (me->GetHealthPercent() < 30.0f) &&
                CanTryToCastSpell(me, m_spells.druid.pFrenziedRegeneration))
            {
                if (DoCastSpell(me, m_spells.druid.pFrenziedRegeneration) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.druid.pFaerieFireFeral &&
                CanTryToCastSpell(pVictim, m_spells.druid.pFaerieFireFeral))
            {
                if (DoCastSpell(pVictim, m_spells.druid.pFaerieFireFeral) == SPELL_CAST_OK)
                    return;
            }

            if ((me->GetPower(POWER_RAGE) > 800) ||
                (GetAttackersInRangeCount(10.0f) > 1))
            {
                if (m_spells.druid.pDemoralizingRoar &&
                    CanTryToCastSpell(pVictim, m_spells.druid.pDemoralizingRoar))
                {
                    if (DoCastSpell(pVictim, m_spells.druid.pDemoralizingRoar) == SPELL_CAST_OK)
                        return;
                }

                if (m_spells.druid.pSwipe &&
                    CanTryToCastSpell(pVictim, m_spells.druid.pSwipe))
                {
                    if (DoCastSpell(pVictim, m_spells.druid.pSwipe) == SPELL_CAST_OK)
                        return;
                }
            }

            if (m_spells.druid.pMaul &&
                CanTryToCastSpell(pVictim, m_spells.druid.pMaul))
            {
                if (DoCastSpell(pVictim, m_spells.druid.pMaul) == SPELL_CAST_OK)
                    return;
            }
            break;
        }
        case FORM_NONE:
        case FORM_MOONKIN:
        {
            if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() == IDLE_MOTION_TYPE &&
                me->GetDistance(pVictim) > 30.0f)
            {
                BeginChasing(pVictim);
            }
            else if (pVictim->CanReachWithMeleeAutoAttack(me) &&
                    (pVictim->GetVictim() == me))
            {
                // Rooted, not run from (party bots never run away; the tank comes for it).
                if (m_spells.druid.pEntanglingRoots &&
                    CanTryToCastSpell(pVictim, m_spells.druid.pEntanglingRoots))
                {
                    if (DoCastSpell(pVictim, m_spells.druid.pEntanglingRoots) == SPELL_CAST_OK)
                        return;
                }
            }

            if (m_spells.druid.pFaerieFire &&
               (pVictim->GetClass() == CLASS_ROGUE) &&
                CanTryToCastSpell(pVictim, m_spells.druid.pFaerieFire))
            {
                if (DoCastSpell(pVictim, m_spells.druid.pFaerieFire) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.druid.pInsectSwarm &&
                CanTryToCastSpell(pVictim, m_spells.druid.pInsectSwarm))
            {
                if (DoCastSpell(pVictim, m_spells.druid.pInsectSwarm) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.druid.pHurricane &&
               (me->GetEnemyCountInRadiusAround(pVictim, 10.0f) > 2) &&
                CanTryToCastSpell(pVictim, m_spells.druid.pHurricane))
            {
                if (DoCastSpell(pVictim, m_spells.druid.pHurricane) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.druid.pMoonfire &&
                CanTryToCastSpell(pVictim, m_spells.druid.pMoonfire))
            {
                if (DoCastSpell(pVictim, m_spells.druid.pMoonfire) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.druid.pStarfire &&
               (pVictim->GetHealthPercent() > 50.0f) &&
                CanTryToCastSpell(pVictim, m_spells.druid.pStarfire))
            {
                if (DoCastSpell(pVictim, m_spells.druid.pStarfire) == SPELL_CAST_OK)
                    return;
            }

            if (m_spells.druid.pWrath &&
                CanTryToCastSpell(pVictim, m_spells.druid.pWrath))
            {
                if (DoCastSpell(pVictim, m_spells.druid.pWrath) == SPELL_CAST_OK)
                    return;
            }

            break;
        }
    }
}
