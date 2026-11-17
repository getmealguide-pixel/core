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

#ifndef MANGOS_PLAYERBOTAI_H
#define MANGOS_PLAYERBOTAI_H

#include "PlayerAI.h"
#include "WorldSession.h"

struct PlayerBotEntry;
class WorldSession;
class PlayerBotAI;

PlayerBotAI* CreatePlayerBotAI(std::string ainame);

class PlayerBotAI: public PlayerAI
{
    public:
        explicit PlayerBotAI(Player* pPlayer = nullptr) : PlayerAI(pPlayer), botEntry(nullptr) {}
        virtual ~PlayerBotAI() override
        {
            Remove();
        }
        void Remove() override;

        virtual bool OnSessionLoaded(PlayerBotEntry* entry, WorldSession* sess);
        virtual void OnBotEntryLoad(PlayerBotEntry* entry) {}
        // Server has sent a packet to this session. 2026-11-17: the plain bot (self-test leader/watcher) answers a map
        // change (SMSG_NEW_WORLD) like CombatBotBaseAI does; without it a far teleport never finished (not in world =
        // no UpdateAI). Bots that override this handle their own packets.
        virtual void OnPacketReceived(WorldPacket const* packet);
        void UpdateAI(uint32 const /*diff*/) override; // Handle delayed teleports
        virtual void OnPlayerLogin() {}
        virtual void OnDamageTaken(Unit* /*pAttacker*/, uint32 /*damage*/, SpellEntry const* /*pSpell*/) {} // 23: death-cause log
        // 28 stage 4: a unit's spell landed on this bot (also when a shield absorbed all of its damage).
        virtual void OnSpellHitBy(Unit* /*pCaster*/, SpellEntry const* /*pSpell*/) {}
        virtual void OnDamageDone(Unit* /*pVictim*/, uint32 /*damage*/, bool /*byPet*/) {} // 26: fight report
        // 26: fight report. 27: also HoT ticks and shield absorbs (absorb = true: amount == gain, damage prevented).
        virtual void OnHealDone(Unit* /*pVictim*/, SpellEntry const* /*pSpell*/, uint32 /*amount*/, int32 /*gain*/, bool /*absorb*/) {}
        // 27: routes healing by a unit (a bot, its pet or totem) to the bot's fight report.
        static void ReportHeal(Unit* pHealer, Unit* pVictim, SpellEntry const* pSpell, uint32 amount, int32 gain, bool absorb = false);
        virtual void BeforeAddToMap(Player* player) {} // me=nullptr at call
        // Helpers
        // gender: GENDER_MALE / GENDER_FEMALE, anything else = random (ignored when cloning).
        bool SpawnNewPlayer(WorldSession* sess, uint8 classId, uint32 raceId, uint32 mapId, uint32 instanceId, float dx, float dy, float dz, float o, Player* pClone = nullptr, uint8 gender = GENDER_NONE);
        PlayerBotEntry* botEntry;
};

class PlayerCreatorAI: public PlayerBotAI
{
    public:
        explicit PlayerCreatorAI(Player* pPlayer, uint8 _race_, uint8 _class_, uint32 mapId, uint32 instanceId, float x, float y, float z, float o) :
            PlayerBotAI(pPlayer), m_race(_race_), m_class(_class_), m_mapId(mapId), m_instanceId(instanceId), m_x(x), m_y(y), m_z(z), m_o(o)
        {
        }
        bool OnSessionLoaded(PlayerBotEntry* entry, WorldSession* sess) override
        {
            return SpawnNewPlayer(sess, m_class, m_race, m_mapId, m_instanceId, m_x, m_y, m_z, m_o);
        }
    protected:
        uint8 m_race;
        uint8 m_class;
        uint32 m_mapId;
        uint32 m_instanceId;
        float m_x;
        float m_y;
        float m_z;
        float m_o;
};

class PlayerBotFleeingAI : public PlayerBotAI
{
    public:
        PlayerBotFleeingAI() : PlayerBotAI() {}
        void OnPlayerLogin() override;
};

class MageOrgrimmarAttackerAI: public PlayerBotAI
{
    public:
        explicit MageOrgrimmarAttackerAI(Player* pPlayer = nullptr) : PlayerBotAI(pPlayer) {}
        bool OnSessionLoaded(PlayerBotEntry* entry, WorldSession* sess) override;
        void UpdateAI(uint32 const /*diff*/) override;
};

class PopulateAreaBotAI: public PlayerBotAI
{
    public:
        explicit PopulateAreaBotAI(uint32 map, float x, float y, float z, uint32 team, float radius, Player* pPlayer = nullptr) : PlayerBotAI(pPlayer), _map(map), _x(x), _y(y), _z(z), _radius(radius), _team(team) {}
        void BeforeAddToMap(Player* player) override; // me=nullptr at call
        void OnPlayerLogin() override;
    protected:
        uint32 _map;
        float _x, _y, _z;
        float _radius;
        uint32 _team;
};
#endif
