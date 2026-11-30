#include "Common.h"
#include "Policies/SingletonImp.h"
#include "PlayerBotMgr.h"
#include "GameObject.h"
#include "ObjectMgr.h"
#include "World.h"
#include "WorldSession.h"
#include "AccountMgr.h"
#include "Config/Config.h"
#include "Chat.h"
#include "Player.h"
#include "Group.h"
#include "Bag.h"
#include "PlayerBotAI.h"
#include "PartyBotAI.h"
#include "BattleBotAI.h"
#include "BattleBotWaypoints.h"
#include "BattleGroundMgr.h"
#include "MapManager.h"
#include "MapPersistentStateMgr.h"
#include "InstanceData.h"
#include "Language.h"
#include "Utilities/Random.h"
#include "Spell.h"
#include "CellImpl.h"
#include "GridNotifiersImpl.h"

#include <algorithm>
#include <functional>
#include <cctype>
#include <sstream>
#include <fstream>

INSTANTIATE_SINGLETON_1(PlayerBotMgr);


PlayerBotMgr::PlayerBotMgr()
{
    m_totalChance = 0;
    m_maxAccountId = 0;

    // Config
    m_confMinRandomBots         = 3;
    m_confMaxRandomBots         = 10;
    m_confRandomBotsRefresh     = 60000;
    m_confUpdateDiff            = 10000;
    m_confEnableRandomBots      = false;
    m_confDebug                 = false;
    m_confBattleBotAutoJoin     = false;

    // Time
    m_elapsedTime = 0;
    m_lastBotsRefresh = 0;
    m_lastUpdate = 0;
    m_lastBattleBotQueueUpdate = 0;
}

PlayerBotMgr::~PlayerBotMgr()
{

}

void PlayerBotMgr::LoadConfig()
{
    m_confEnableRandomBots = sConfig.GetBoolDefault("RandomBot.Enable", false);
    m_confMinRandomBots = sConfig.GetIntDefault("RandomBot.MinBots", 3);
    m_confMaxRandomBots = sConfig.GetIntDefault("RandomBot.MaxBots", 10);
    m_confRandomBotsRefresh = sConfig.GetIntDefault("RandomBot.Refresh", 60000);
    m_confAllowSaving = sConfig.GetBoolDefault("PlayerBot.AllowSaving", false);
    m_confDebug = sConfig.GetBoolDefault("PlayerBot.Debug", false);
    m_confUpdateDiff = sConfig.GetIntDefault("PlayerBot.UpdateMs", 10000);
    m_confBattleBotAutoJoin = sConfig.GetBoolDefault("BattleBot.AutoJoin", false);

    if (!sWorld.getConfig(CONFIG_BOOL_FORCE_LOGOUT_DELAY))
        m_tempBots.clear();
}

void PlayerBotMgr::Load()
{
    // 1- Clean
    DeleteAll();
    m_bots.clear();
    m_tempBots.clear();
    m_totalChance = 0;

    // 2- Configuration
    LoadConfig();

    // 3- Load usable account ID
    std::unique_ptr<QueryResult> result = LoginDatabase.PQuery(
                              "SELECT MAX(`id`)"
                              " FROM `account`");
    if (!result)
    {
        sLog.Out(LOG_BASIC, LOG_LVL_ERROR, "Playerbot: unable to load max account id.");
        return;
    }
    Field* fields = result->Fetch();
    m_maxAccountId = fields[0].GetUInt32() + 10000;

    // 4- LoadFromDB
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, ">> [PlayerBotMgr] Loading Bots ...");
    result = CharacterDatabase.PQuery(
                 "SELECT char_guid, chance, ai"
                 " FROM playerbot");
    if (!result)
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "Table `playerbot` is empty.");
    else
    {
        do
        {
            fields = result->Fetch();
            uint32 guid = fields[0].GetUInt32();
            uint32 acc = GenBotAccountId();
            uint32 chance = fields[1].GetUInt32();

            std::shared_ptr<PlayerBotEntry> entry = std::make_shared<PlayerBotEntry>(guid, acc, chance);
            entry->ai.reset(CreatePlayerBotAI(fields[2].GetCppString()));
            entry->ai->botEntry = entry.get();
            if (!sObjectMgr.GetPlayerNameByGUID(guid, entry->name))
                entry->name = "<Unknown>";
            entry->ai->OnBotEntryLoad(entry.get());
            m_bots.insert({ entry->playerGUID, entry });
            m_totalChance += chance;
        }
        while (result->NextRow());
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "%u bots loaded", m_bots.size());
    }

    // 5- Check config/DB
    if (m_confMinRandomBots >= m_bots.size() && !m_bots.empty())
        m_confMinRandomBots = m_bots.size() - 1;
    if (m_confMaxRandomBots > m_bots.size())
        m_confMaxRandomBots = m_bots.size();
    if (m_confMaxRandomBots <= m_confMinRandomBots)
        m_confMaxRandomBots = m_confMinRandomBots + 1;

    // 6- Start initial bots
    if (m_confEnableRandomBots)
    {
        for (uint32 i = 0; i < m_confMinRandomBots; i++)
            AddRandomBot();
    }

    // 7- Fill stats info
    m_stats.confMaxOnline = m_confMaxRandomBots;
    m_stats.confMinOnline = m_confMinRandomBots;
    m_stats.totalBots = m_bots.size();
    m_stats.confRandomBotsRefresh = m_confRandomBotsRefresh;
    m_stats.confUpdateDiff = m_confUpdateDiff;

    // 8- Show stats if debug
    if (m_confDebug)
    {
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[PlayerBotMgr] Between %u and %u bots online", m_confMinRandomBots, m_confMaxRandomBots);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[PlayerBotMgr] %u now loading", m_stats.loadingCount);
    }
}

void PlayerBotMgr::DeleteAll()
{
    m_stats.onlineCount = 0;
    m_stats.loadingCount = 0;

    for (auto i = m_bots.begin(); i != m_bots.end(); i++)
    {
        if (i->second->state != PB_STATE_OFFLINE)
        {
            OnBotLogout(i->second.get());
            m_totalChance += i->second->chance;
        }
    }
    m_tempBots.clear();

    if (m_confDebug)
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[PlayerBotMgr] Deleting all bots [OK]");
}

void PlayerBotMgr::OnBotLogin(PlayerBotEntry *e)
{
    e->state = PB_STATE_ONLINE;
    if (m_confDebug)
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[PlayerBot][Login]  '%s' GUID:%u Acc:%u", e->name.c_str(), e->playerGUID, e->accountId);
}
void PlayerBotMgr::OnBotLogout(PlayerBotEntry *e)
{
    e->state = PB_STATE_OFFLINE;
    if (m_confDebug)
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[PlayerBot][Logout] '%s' GUID:%u Acc:%u", e->name.c_str(), e->playerGUID, e->accountId);
}

void PlayerBotMgr::OnPlayerInWorld(Player* player)
{
    if (PlayerBotEntry* e = player->GetSession()->GetBot())
    {
        player->SetAI(e->ai.get());
        e->ai->SetPlayer(player);
        e->ai->OnPlayerLogin();
    }
}

static void UpdateBossProfiles(uint32 diff);
static void UpdateSelfTest(uint32 diff); // 28 stage 4: boss plan self-test (selftest_request.txt)
static void UpdateRaidLayouts();        // 2026-11-18: raid layout restore after Add Raid
// 34 (Sapphiron, user 2026-11-21: "every party with a shaman keeps its totem"): roster lines may end in "group <1-8>"; the last
// Add Raid's groups (class number -> raid group) beat the saved raid layout file for that leader.
static std::vector<std::pair<Player*, PartyBotAI*>> GetLeaderBots(Player* pLeader);
static std::mutex s_rosterGroupsMutex;
static std::map<ObjectGuid, std::map<std::string, uint8>> s_rosterGroups;

std::set<ObjectGuid> PlayerBotMgr::GetPartyBotLeaders() const
{
    std::set<ObjectGuid> leaders;
    for (auto const& itr : m_bots)
        if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(itr.second->ai.get()))
            leaders.insert(pAI->GetLeaderGuid());
    return leaders;
}

void PlayerBotMgr::Update(uint32 diff)
{
    // F3: kite path recordings follow their leader every world tick (bots not needed).
    PartyBotAI::UpdateKitePathRecordings();
    // 23a: spread recordings (.partybot spot run) follow their leader every world tick.
    PartyBotAI::UpdateSpotRunRecordings();
    // 22: boss profiles (activation near a boss, boss death, boss go after the sweep).
    UpdateBossProfiles(diff);
    UpdateSelfTest(diff);
    UpdateRaidLayouts(); // 2026-11-18: saved raid groups back after Add Raid

    // Temporary bots.
    std::map<uint32, uint32>::iterator it;
    for (it = m_tempBots.begin(); it != m_tempBots.end(); ++it)
    {
        if (it->second < diff)
            it->second = 0;
        else
            it->second -= diff;
    }
    it = m_tempBots.begin();
    while (it != m_tempBots.end())
    {
        if (!it->second)
        {
            // Update of "chatBot" too.
            for (auto iter = m_bots.begin(); iter != m_bots.end(); ++iter)
                if (iter->second->accountId == it->first)
                {
                    iter->second->state = PB_STATE_OFFLINE; // Will get logged out at next WorldSession::Update call
                    m_bots.erase(iter);
                    break;
                }
            m_tempBots.erase(it);
            it = m_tempBots.begin();
        }
        else
            ++it;
    }

    m_elapsedTime += diff;
    if (!((m_elapsedTime - m_lastUpdate) > m_confUpdateDiff))
        return; // No need to update
    m_lastUpdate = m_elapsedTime;

    for (auto iter = m_bots.begin(); iter != m_bots.end();)
    {
        if (!m_confEnableRandomBots && !iter->second->customBot)
        {
            ++iter;
            continue;
        }

        if (iter->second->state == PB_STATE_ONLINE)
        {
            if (iter->second->requestRemoval)
            {
                if (iter->second->ai && iter->second->ai->me)
                {
                    // 26: a bot leaving mid-fight keeps its line in the fight report.
                    if (PartyBotAI* pPartyAI = dynamic_cast<PartyBotAI*>(iter->second->ai.get()))
                        pPartyAI->SaveFightLineOnRemoval();

                    if (!iter->second->ai->me->IsAlive())
                    {
                        // don't leave permanent corpse
                        iter->second->ai->me->ResurrectPlayer(1.0f);
                        iter->second->ai->me->SpawnCorpseBones();
                    }
                    iter->second->ai->me->RemoveFromGroup();

                    // Party bot gone: hand out the CC marks again (manual ones are kept).
                    if (PartyBotAI* pPartyAI = dynamic_cast<PartyBotAI*>(iter->second->ai.get()))
                        PartyBotAI::AssignCCMarks(ObjectAccessor::FindPlayer(pPartyAI->m_leaderGuid), false, "bot removed");
                }

                DeleteBot(iter);

                if (WorldSession* sess = sWorld.FindSession(iter->second->accountId))
                    sess->LogoutPlayer(m_confAllowSaving);

                iter->second->requestRemoval = false;

                if (iter->second->customBot)
                    iter = m_bots.erase(iter);
                else
                    ++iter;
                continue;
            }
        }

        // Connection of pending bots
        if (iter->second->state != PB_STATE_LOADING)
        {
            ++iter;
            continue;
        }

        WorldSession* sess = sWorld.FindSession(iter->second->accountId);

        if (!sess)
        {
            // This may happen : just wait for the World to add the session.
            ++iter;
            continue;
        }

        if (iter->second->ai->OnSessionLoaded(iter->second.get(), sess))
        {
            OnBotLogin(iter->second.get());
            m_stats.loadingCount--;

            if (iter->second->isChatBot)
                m_stats.onlineChat++;
            else
                m_stats.onlineCount++;
        }
        else
        {
            sLog.Out(LOG_BASIC, LOG_LVL_ERROR, "PLAYERBOT: Unable to load session id %u", iter->second->accountId);
            DeleteBot(iter);

            if (iter->second->customBot)
                iter = m_bots.erase(iter);
            else
                ++iter;
            continue;
        }

        ++iter;
    }

    if (m_confBattleBotAutoJoin && (m_lastBattleBotQueueUpdate <= (sWorld.GetGameTime() - 10)))
    {
        m_lastBattleBotQueueUpdate = sWorld.GetGameTime();
        for (uint32 queueType = BATTLEGROUND_QUEUE_AV; queueType < MAX_BATTLEGROUND_QUEUE_TYPES; ++queueType)
        {
            bool hasPlayerInQueue[MAX_BATTLEGROUND_BRACKETS] = {};
            uint32 queuedAllianceCount[MAX_BATTLEGROUND_BRACKETS] = {};
            uint32 queuedHordeCount[MAX_BATTLEGROUND_BRACKETS] = {};
            BattleGroundQueue const& bgQueue = sBattleGroundMgr.m_battleGroundQueues[queueType];
            for (auto const& itr : bgQueue.m_queuedPlayers)
            {
                if (itr.second.groupInfo->isInvitedToBgInstanceGuid)
                    continue;

                if (Player* pPlayer = sObjectAccessor.FindPlayer(itr.first))
                {
                    BattleGroundTypeId bgTypeId = itr.second.groupInfo->bgTypeId;
                    BattleGroundBracketId bgBracketId = pPlayer->GetBattleGroundBracketIdFromLevel(bgTypeId);
                    if (bgBracketId == BG_BRACKET_ID_NONE)
                        continue;

                    if (itr.second.groupInfo->groupTeam == ALLIANCE)
                        ++queuedAllianceCount[bgBracketId];
                    else
                        ++queuedHordeCount[bgBracketId];

                    if (!pPlayer->IsBot())
                        hasPlayerInQueue[bgBracketId] = true;
                }
            }

            for (uint32 bracketId = BG_BRACKET_ID_FIRST; bracketId < MAX_BATTLEGROUND_BRACKETS; ++bracketId)
            {
                if (!hasPlayerInQueue[bracketId])
                    continue;

                if (!queuedAllianceCount[bracketId] && !queuedHordeCount[bracketId])
                    continue;

                BattleGroundTypeId bgTypeId = BattleGroundMgr::BgTemplateId(BattleGroundQueueTypeId(queueType));
                BattleGround* bg = sBattleGroundMgr.GetBattleGroundTemplate(bgTypeId);
                ASSERT(bg);

                uint32 const minLevel = bg->GetMinLevel() + 10 * bracketId;
                ASSERT(minLevel <= PLAYER_MAX_LEVEL);
                uint32 const maxLevel = std::min<uint32>(minLevel + 9, PLAYER_MAX_LEVEL);

                for (uint32 i = queuedAllianceCount[bracketId]; i < bg->GetMinPlayersPerTeam(); ++i)
                {
                    uint32 const botLevel = urand(minLevel, maxLevel);
                    AddBattleBot(BattleGroundQueueTypeId(queueType), ALLIANCE, botLevel, true);
                }
                for (uint32 i = queuedHordeCount[bracketId]; i < bg->GetMinPlayersPerTeam(); ++i)
                {
                    uint32 const botLevel = urand(minLevel, maxLevel);
                    AddBattleBot(BattleGroundQueueTypeId(queueType), HORDE, botLevel, true);
                }
            }
        }
    }

    if (m_confEnableRandomBots)
    {
        uint32 updatesCount = (m_elapsedTime - m_lastBotsRefresh) / m_confRandomBotsRefresh;
        for (uint32 i = 0; i < updatesCount; ++i)
        {
            AddOrRemoveBot();
            m_lastBotsRefresh += m_confRandomBotsRefresh;
        }
    }
}

/*
Toutes les X minutes, ajoute ou enleve un bot.
*/
bool PlayerBotMgr::AddOrRemoveBot()
{
    uint32 alea = urand(m_confMinRandomBots, m_confMaxRandomBots);
    /*
    10 --- --- --- --- --- --- --- --- --- --- 20 bots
                NumActuel
    [alea ici : remove    ][    ici, add    ]
    */
    if (alea > m_stats.onlineCount)
        return AddRandomBot();
    else
        return DeleteRandomBot();

}

bool PlayerBotMgr::AddBot(PlayerBotAI* ai)
{
    // Find a correct accountid ?
    std::shared_ptr<PlayerBotEntry> e = std::make_shared<PlayerBotEntry>();
    e->ai.reset(ai);
    e->accountId = GenBotAccountId();
    e->playerGUID = sObjectMgr.GeneratePlayerLowGuid();
    e->customBot = true;
    ai->botEntry = e.get();
    m_bots.insert({ e->playerGUID, e });
    return AddBot(e->playerGUID, false);
}

bool PlayerBotMgr::AddBot(uint32 playerGUID, bool chatBot, PlayerBotAI* pAI)
{
    uint32 accountId = 0;
    auto iter = m_bots.find(playerGUID);
    if (iter == m_bots.end())
        accountId = sObjectMgr.GetPlayerAccountIdByGUID(playerGUID);
    else
        accountId = iter->second->accountId;

    if (!accountId)
    {
        sLog.Out(LOG_BASIC, LOG_LVL_DETAIL, "Player account %u not found...", playerGUID);
        return false;
    }

    if (sWorld.FindSession(accountId))
    {
        sLog.Out(LOG_BASIC, LOG_LVL_ERROR, "[PlayerBotMgr] Account %u is already online!", accountId);
        return false;
    }

    std::shared_ptr<PlayerBotEntry> e;
    if (iter != m_bots.end())
    {
        e = iter->second;

        if (pAI) // new AI
        {
            e->ai.reset(pAI);
            e->customBot = true;
        }
    }
    else
    {
        sLog.Out(LOG_BASIC, LOG_LVL_DETAIL, "[PlayerBotMgr] Adding temporary PlayerBot with GUID %u.", playerGUID);
        e = std::make_shared<PlayerBotEntry>();
        e->state        = PB_STATE_LOADING;
        e->playerGUID   = playerGUID;
        e->chance       = 10;
        e->accountId    = accountId;
        e->isChatBot    = chatBot;
        if (pAI)
        {
            e->ai.reset(pAI);
            e->customBot = true;
        }
        else
        {
            e->ai.reset(new PlayerBotAI(nullptr));
            e->customBot = false;
        }
        m_bots.insert({ playerGUID , e });
    }

    e->ai->botEntry = e.get();
    e->state = PB_STATE_LOADING;
    WorldSession* session = new WorldSession(accountId, nullptr, sAccountMgr.GetSecurity(accountId), 0, LOCALE_enUS);
    session->SetBot(e);
    sWorld.AddSession(session);
    m_stats.loadingCount++;
    if (chatBot)
        AddTempBot(accountId, 20000);

    return true;
}

bool PlayerBotMgr::AddRandomBot()
{
    uint32 alea = urand(0, m_totalChance);
    bool done = false;
    for (auto it = m_bots.begin(); it != m_bots.end() && !done; it++)
    {
        if (it->second->state != PB_STATE_OFFLINE)
            continue;
        if (it->second->customBot)
            continue;
        uint32 chance = it->second->chance;

        if (chance >= alea)
        {
            AddBot(it->first);
            done = true;
        }
        alea -= chance;
    }
    return done;
}

void PlayerBotMgr::AddTempBot(uint32 account, uint32 time)
{
    m_tempBots[account] = time;
}

void PlayerBotMgr::RefreshTempBot(uint32 account)
{
    if (m_tempBots.find(account) != m_tempBots.end())
    {
        uint32& delay = m_tempBots[account];
        if (delay < 1000)
            delay = 1000;
    }
}

bool PlayerBotMgr::DeleteBot(uint32 playerGUID)
{
    auto iter = m_bots.find(playerGUID);
    if (iter == m_bots.end())
        return false;

    return DeleteBot(iter);
}

bool PlayerBotMgr::DeleteBot(std::map<uint64, std::shared_ptr<PlayerBotEntry>>::iterator iter)
{
    if (iter->second->state == PB_STATE_LOADING)
        m_stats.loadingCount--;
    else if (iter->second->state == PB_STATE_ONLINE)
        m_stats.onlineCount--;

    OnBotLogout(iter->second.get());
    return true;
}

bool PlayerBotMgr::DeleteRandomBot()
{
    if (m_stats.onlineCount < 1)
        return false;
    uint32 idDelete = urand(0, m_stats.onlineCount);
    uint32 onlinePassed = 0;
    std::map<uint32, PlayerBotEntry*>::iterator iter;
    for (auto iter = m_bots.begin(); iter != m_bots.end(); iter++)
    {
        if (!iter->second->customBot && !iter->second->isChatBot && iter->second->state == PB_STATE_ONLINE)
        {
            onlinePassed++;
            if (onlinePassed == idDelete)
            {
                OnBotLogout(iter->second.get());
                m_stats.onlineCount--;
                return true;
            }
        }
    }
    return false;
}

uint8 SelectRandomRaceForClass(uint8 playerClass, Team playerTeam)
{
    std::vector<uint32> validRaces;
    for (uint32 raceId = 1; raceId < MAX_RACES; ++raceId)
    {
        if (playerTeam == ALLIANCE)
        {
            if (!((1 << (raceId - 1)) & RACEMASK_ALLIANCE))
                continue;
        }
        else if (playerTeam == HORDE)
        {
            if (!((1 << (raceId - 1)) & RACEMASK_HORDE))
                continue;
        }

        if (sObjectMgr.GetPlayerInfo(raceId, playerClass))
            validRaces.push_back(raceId);
    }

    if (validRaces.empty())
        return 0;

    return SelectRandomContainerElement(validRaces);
}

void PlayerBotMgr::AddBattleBot(BattleGroundQueueTypeId queueType, Team botTeam, uint32 botLevel, bool temporary)
{
    std::vector<uint32> availableClasses = { CLASS_WARRIOR, CLASS_HUNTER, CLASS_ROGUE, CLASS_MAGE, CLASS_WARLOCK, CLASS_PRIEST, CLASS_DRUID };
    if (botTeam == HORDE)
        availableClasses.push_back(CLASS_SHAMAN);
    else
        availableClasses.push_back(CLASS_PALADIN);

    uint8 botClass = SelectRandomContainerElement(availableClasses);
    uint8 botRace = SelectRandomRaceForClass(botClass, botTeam);
    if (!botRace)
        return;

    // Spawn bot on GM Island
    uint32 const instanceId = sMapMgr.GetContinentInstanceId(1, 16224.356f, 16284.763f);
    BattleBotAI* ai = new BattleBotAI(botRace, botClass, botLevel, 1, instanceId, 16224.356f, 16284.763f, 13.175f, 4.56f, queueType, temporary);
    AddBot(ai);

    if (botTeam == ALLIANCE)
    {
        if (temporary)
        {
            sWorld.SendWorldTextToBGAndQueue(LANG_ALLIANCE_BATTLEBOT_TEMP_ADDED, botLevel, queueType, botLevel, queueType);
            sLog.Out(LOG_BG, LOG_LVL_BASIC, "[PlayerBotMgr] Adding temporary level %u alliance battlebot to bg queue %u.", botLevel, queueType);
        }
        else
        {
            sWorld.SendWorldTextToBGAndQueue(LANG_ALLIANCE_BATTLEBOT_ADDED, botLevel, queueType, botLevel, queueType);
            sLog.Out(LOG_BG, LOG_LVL_BASIC, "[PlayerBotMgr] Adding level %u alliance battlebot to bg queue %u.", botLevel, queueType);
        }
    }
    else
    {
        if (temporary)
        {
            sWorld.SendWorldTextToBGAndQueue(LANG_HORDE_BATTLEBOT_TEMP_ADDED, botLevel, queueType, botLevel, queueType);
            sLog.Out(LOG_BG, LOG_LVL_BASIC, "[PlayerBotMgr] Adding temporary level %u horde battlebot to bg queue %u.", botLevel, queueType);
        }
        else
        {
            sWorld.SendWorldTextToBGAndQueue(LANG_HORDE_BATTLEBOT_ADDED, botLevel, queueType, botLevel, queueType);
            sLog.Out(LOG_BG, LOG_LVL_BASIC, "[PlayerBotMgr] Adding level %u horde battlebot to bg queue %u.", botLevel, queueType);
        }
    }
}

void PlayerBotMgr::DeleteBattleBots()
{
    for (auto const& itr : m_bots)
    {
        if (dynamic_cast<BattleBotAI*>(itr.second->ai.get()))
            itr.second->requestRemoval = true;
    }
    m_confBattleBotAutoJoin = false;
}

bool PlayerBotMgr::ForceAccountConnection(WorldSession* sess)
{
    if (sess->GetBot())
        return sess->GetBot()->state != PB_STATE_OFFLINE;

    // Temporary bots.
    return m_tempBots.find(sess->GetAccountId()) != m_tempBots.end();
}

bool PlayerBotMgr::IsPermanentBot(uint32 playerGUID)
{
    auto iter = m_bots.find(playerGUID);
    return iter != m_bots.end();
}

bool PlayerBotMgr::IsChatBot(uint32 playerGuid)
{
    auto iter = m_bots.find(playerGuid);
    return iter != m_bots.end() && iter->second->isChatBot;
}

void PlayerBotMgr::AddAllBots()
{
    for (auto it = m_bots.begin(); it != m_bots.end(); it++)
    {
        if (!it->second->isChatBot && it->second->state == PB_STATE_OFFLINE)
            AddBot(it->first);
    }
}

bool ChatHandler::HandleBotReloadCommand(char * args)
{
    sPlayerBotMgr.Load();
    SendSysMessage("PlayerBot system reloaded");
    return true;
}

bool ChatHandler::HandleBotAddRandomCommand(char * args)
{
    uint32 count = 1;
    char* sCount = strtok((char*)args, " ");
    if (sCount)
        count = uint32(atoi(sCount));
    for (uint32 i = 0; i < count; ++i)
        sPlayerBotMgr.AddRandomBot();
    PSendSysMessage("%u bots added", count);
    return true;
}

bool ChatHandler::HandleBotStopCommand(char * args)
{
    sPlayerBotMgr.DeleteAll();
    SendSysMessage("All the bots have been unloaded.");
    return true;
}

bool ChatHandler::HandleBotAddAllCommand(char * args)
{
    sPlayerBotMgr.AddAllBots();
    SendSysMessage("All bots have been loaded.");
    return true;
}

bool ChatHandler::HandleBotAddCommand(char* args)
{
    uint32 guid = 0;
    char *charname = nullptr;
    if (*args)
    {
        charname = strtok((char*)args, " ");
        if (charname && strcmp(charname, "") == 0)
            return false;

        guid = sObjectMgr.GetPlayerGuidByName(charname).GetCounter();
        if (!guid)
        {
            PSendSysMessage("Player not found : '%s'", charname);
            SetSentErrorMessage(true);
            return false;
        }
    }
    if (!guid || !sPlayerBotMgr.AddBot(guid))
    {
        SendSysMessage("[PlayerBotMgr] Unable to load bot.");
        return true;
    }
    PSendSysMessage("[PlayerBotMgr] Bot added : '%s', GUID=%u", charname ? charname : "NULL", guid);
    return true;
}

bool ChatHandler::HandleBotDeleteCommand(char * args)
{
    char *charname = strtok((char*)args, " ");

    if (!charname || strcmp(charname, "") == 0)
    {
        SendSysMessage("Syntax : $playerName");
        SetSentErrorMessage(true);
        return false;
    }
    uint32 lowGuid = sObjectMgr.GetPlayerGuidByName(charname).GetCounter();
    if (!lowGuid)
    {
        PSendSysMessage("Unable to find player: '%s'", charname);
        SetSentErrorMessage(true);
        return false;
    }
    if (sPlayerBotMgr.DeleteBot(lowGuid))
    {
        PSendSysMessage("Bot %s (GUID:%u) disconnected.", charname, lowGuid);
        return true;
    }
    else
    {
        PSendSysMessage("Bot %s (GUID:%u) : unable to disconnect.", charname, lowGuid);
        SetSentErrorMessage(true);
        return false;
    }
}

bool ChatHandler::HandleBotInfoCommand(char * args)
{
    uint32 online = sWorld.GetActiveSessionCount();

    PlayerBotStats stats = sPlayerBotMgr.GetStats();
    SendSysMessage("-- PlayerBot stats --");
    PSendSysMessage("Min:%u Max:%u Total:%u", stats.confMinOnline, stats.confMaxOnline, stats.totalBots);
    PSendSysMessage("Loading : %u, Online : %u, Chat : %u", stats.loadingCount, stats.onlineCount, stats.onlineChat);
    PSendSysMessage("%up + %ub = %u",
                    (online - stats.onlineCount), stats.onlineCount, online);
    return true;
}

bool ChatHandler::HandleBotStartCommand(char * args)
{
    sPlayerBotMgr.Start();
    return true;
}

bool ChatHandler::PartyBotAddRequirementCheck(Player const* pPlayer, Player const* pTarget)
{
    if (pPlayer->IsTaxiFlying())
    {
        SendSysMessage("Cannot add bots while flying.");
        return false;
    }

    // Spawning bots inside BG will cause server crash on BG end.
    if (pPlayer->InBattleGround())
    {
        SendSysMessage("Cannot add bots inside battlegrounds.");
        return false;
    }

    // A full party is no limit: the bot's group join converts it to a raid.
    if (pPlayer->GetGroup() && ((pPlayer->GetGroup()->isRaidGroup() && pPlayer->GetGroup()->IsFull()) || sWorld.getConfig(CONFIG_UINT32_PARTY_BOT_MAX_BOTS) &&
        (pPlayer->GetGroup()->GetMembersCount() - 1 >= sWorld.getConfig(CONFIG_UINT32_PARTY_BOT_MAX_BOTS))))
    {
        SendSysMessage("Cannot add more bots. Group is full.");
        return false;
    }

    if (Map const* pMap = pPlayer->GetMap())
    {
        // 2026-11-17 (user): GMs do not count, as in the server's own limit (DungeonMap::CanEnter): a GM watching in
        // the raid copy (40 players + watcher) blocked every re-added bot.
        if (pMap->IsDungeon() &&
            pMap->GetPlayersCountExceptGMs() >= pMap->GetMapEntry()->maxPlayers)
        {
            SendSysMessage("Cannot add more bots. Instance is full.");
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: add refused: instance full (%u players, %u without GMs, limit %u)",
                pPlayer->GetName(), uint32(pMap->GetPlayers().getSize()), pMap->GetPlayersCountExceptGMs(), pMap->GetMapEntry()->maxPlayers);
            return false;
        }
    }

    if (pTarget && pTarget->GetTeam() != pPlayer->GetTeam())
    {
        SendSysMessage("Cannot clone enemy faction characters.");
        return false;
    }

    // Restrictions when the command is made public to avoid abuse.
    if (GetSession()->GetSecurity() <= SEC_PLAYER && !sWorld.getConfig(CONFIG_BOOL_PARTY_BOT_SKIP_CHECKS))
    {
        if (pPlayer->IsDead())
        {
            SendSysMessage("Cannot add bots while dead.");
            return false;
        }

        if (pPlayer->IsInCombat())
        {
            SendSysMessage("Cannot add bots while in combat.");
            return false;
        }

        if (pPlayer->GetMap()->IsDungeon())
        {
            SendSysMessage("Cannot add bots while inside instances.");
            return false;
        }

        // Clone command.
        if (pTarget)
        {
            if (pTarget->IsDead())
            {
                SendSysMessage("Cannot clone dead characters.");
                return false;
            }

            if (pTarget->IsInCombat())
            {
                SendSysMessage("Cannot clone characters that are in combat.");
                return false;
            }

            if (pTarget->GetLevel() > pPlayer->GetLevel() + 10)
            {
                SendSysMessage("Cannot clone higher level characters.");
                return false;
            }
        }
    }

    return true;
}

// All .partybot commands look up bots through here, so a commanded bot reacts on the next
// world tick instead of waiting for its next AI update (up to PartyBot.UpdateInterval).
static PartyBotAI* GetCommandedPartyBotAI(Player* pBot)
{
    PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pBot->AI());
    if (pAI)
        pAI->WakeUp();
    return pAI;
}

// The role "dps" means for a class (add, setrole, slot none). Shamans and druids are casters
// (Elemental, Balance): enhancement and cat specs are not supported.
static CombatBotRoles GetDpsRoleForClass(uint8 playerClass)
{
    if (playerClass == CLASS_SHAMAN || playerClass == CLASS_DRUID)
        return ROLE_RANGE_DPS;
    return CombatBotBaseAI::IsMeleeDamageClass(playerClass) ? ROLE_MELEE_DPS : ROLE_RANGE_DPS;
}

bool ChatHandler::HandlePartyBotAddCommand(char* args)
{
    Player* pPlayer = m_session->GetPlayer();
    if (!pPlayer)
        return false;

    if (!PartyBotAddRequirementCheck(pPlayer, nullptr))
    {
        SetSentErrorMessage(true);
        return false;
    }

    // Optional words in any order: race, gender, class, role, level. Missing parts are picked
    // at random among the combinations that are valid with the given ones.
    static std::map<std::string, uint8> const classWords =
    {
        { "warrior", CLASS_WARRIOR }, { "paladin", CLASS_PALADIN }, { "hunter", CLASS_HUNTER },
        { "rogue", CLASS_ROGUE }, { "priest", CLASS_PRIEST }, { "shaman", CLASS_SHAMAN },
        { "mage", CLASS_MAGE }, { "warlock", CLASS_WARLOCK }, { "druid", CLASS_DRUID },
    };
    static std::map<std::string, uint8> const raceWords =
    {
        { "human", RACE_HUMAN }, { "dwarf", RACE_DWARF }, { "nightelf", RACE_NIGHTELF },
        { "gnome", RACE_GNOME }, { "orc", RACE_ORC }, { "undead", RACE_UNDEAD },
        { "tauren", RACE_TAUREN }, { "troll", RACE_TROLL },
    };
    static std::map<std::string, CombatBotRoles> const roleWords =
    {
        { "tank", ROLE_TANK }, { "healer", ROLE_HEALER }, { "melee", ROLE_MELEE_DPS },
        { "meleedps", ROLE_MELEE_DPS }, { "ranged", ROLE_RANGE_DPS }, { "rangedps", ROLE_RANGE_DPS },
        { "dps", ROLE_INVALID }, // melee or ranged, depending on the class
    };

    auto refuse = [this](std::string const& message)
    {
        SendSysMessage(message.c_str());
        SetSentErrorMessage(true);
        return false;
    };
    auto nameOf = [](std::map<std::string, uint8> const& words, uint8 value)
    {
        for (auto const& itr : words)
            if (itr.second == value)
            {
                std::string name = itr.first;
                name[0] = toupper(name[0]);
                return name;
            }
        return std::string("?");
    };

    uint8 botClass = 0;
    uint8 botRace = 0;
    uint8 botGender = GENDER_NONE;
    uint32 botLevel = pPlayer->GetLevel();
    bool levelGiven = false;
    bool roleGiven = false;
    std::string roleWord;
    std::string specTag; // 33: "fire" = fire mage talents
    CombatBotRoles botRole = ROLE_INVALID;
    // Custom levels only for GM accounts or when checks are skipped.
    bool const mayChooseLevel = GetSession()->GetSecurity() > SEC_PLAYER || sWorld.getConfig(CONFIG_BOOL_PARTY_BOT_SKIP_CHECKS);

    while (char* arg = ExtractArg(&args))
    {
        std::string word = arg;
        std::transform(word.begin(), word.end(), word.begin(), ::tolower);

        if (classWords.count(word))
        {
            if (botClass)
                return refuse("Two classes given.");
            botClass = classWords.at(word);
        }
        else if (raceWords.count(word))
        {
            if (botRace)
                return refuse("Two races given.");
            botRace = raceWords.at(word);
        }
        else if (word == "male" || word == "female")
        {
            if (botGender != GENDER_NONE)
                return refuse("Two genders given.");
            botGender = word == "male" ? GENDER_MALE : GENDER_FEMALE;
        }
        else if (roleWords.count(word))
        {
            if (roleGiven)
                return refuse("Two roles given.");
            roleGiven = true;
            roleWord = word;
            botRole = roleWords.at(word);
        }
        else if (word == "fire") // 33 (raid_naxx.txt "mage fire"): the fire talent template (mages only)
            specTag = word;
        else if (!word.empty() && std::all_of(word.begin(), word.end(), ::isdigit))
        {
            if (!mayChooseLevel)
                return refuse("You cannot choose the bot level.");
            if (levelGiven)
                return refuse("Two levels given.");
            levelGiven = true;
            botLevel = std::stoul(word);
        }
        else
            return refuse("Unknown word '" + word + "'. Use race, male/female, class, role (tank, healer, dps, melee, ranged), fire (mage) or level.");
    }

    if (!botClass && !botRace && !roleGiven && botGender == GENDER_NONE)
        return refuse("Incorrect syntax. Expected race, male/female, class and/or role.");
    if (!specTag.empty() && botClass != CLASS_MAGE)
        return refuse("'fire' needs the class word mage (fire mage talents).");

    Team const team = pPlayer->GetTeam();
    uint32 const teamRaceMask = team == ALLIANCE ? RACEMASK_ALLIANCE : RACEMASK_HORDE;
    char const* teamName = team == ALLIANCE ? "Alliance" : "Horde";

    if (botRace && !((1 << (botRace - 1)) & teamRaceMask))
        return refuse(nameOf(raceWords, botRace) + " is " + (team == ALLIANCE ? "Horde" : "Alliance") + "; you are " + teamName + ".");

    // A class fits if it can do the role and some allowed race can play it.
    auto roleFits = [&](uint8 playerClass)
    {
        if (!roleGiven)
            return true;
        if (botRole == ROLE_INVALID) // "dps"
            return CombatBotBaseAI::IsMeleeDamageClass(playerClass) || CombatBotBaseAI::IsRangedDamageClass(playerClass);
        return CombatBotBaseAI::CanClassDoRole(playerClass, botRole);
    };
    auto raceFits = [&](uint8 playerClass)
    {
        if (botRace)
            return sObjectMgr.GetPlayerInfo(botRace, playerClass) != nullptr;
        return SelectRandomRaceForClass(playerClass, team) != 0;
    };

    if (botClass)
    {
        if (botRace && !raceFits(botClass))
            return refuse(nameOf(raceWords, botRace) + " cannot be a " + nameOf(classWords, botClass) + ".");
        if (!raceFits(botClass))
            return refuse(std::string("No ") + teamName + " race can be a " + nameOf(classWords, botClass) + ".");
        if (!roleFits(botClass))
            return refuse(nameOf(classWords, botClass) + " cannot be a " + roleWord + ".");
    }
    else
    {
        std::vector<uint8> candidates;
        for (auto const& itr : classWords)
            if (raceFits(itr.second) && roleFits(itr.second))
                candidates.push_back(itr.second);
        if (candidates.empty())
            return refuse(std::string("No valid ") + teamName + " class for that combination.");
        botClass = SelectRandomContainerElement(candidates);
    }

    if (roleGiven && botRole == ROLE_INVALID) // "dps"
        botRole = GetDpsRoleForClass(botClass);
    else if (!roleGiven) // decided now, so it is known and shown at once
        botRole = CombatBotBaseAI::GetDefaultRoleForClass(botClass);

    if (!botRace)
        botRace = SelectRandomRaceForClass(botClass, team);

    float x, y, z;
    pPlayer->GetNearPoint(pPlayer, x, y, z, 0, 5.0f, frand(0.0f, 6.0f));

    PartyBotAI* ai = new PartyBotAI(pPlayer, nullptr, botRole, botRace, botClass, botLevel, pPlayer->GetMapId(), pPlayer->GetMap()->GetInstanceId(), x, y, z, pPlayer->GetOrientation());
    ai->m_gender = botGender;
    ai->m_specTag = specTag;
    if (sPlayerBotMgr.AddBot(ai))
        PSendSysMessage("New party bot added: %s%s %s, %s.",
            botGender == GENDER_NONE ? "" : (botGender == GENDER_MALE ? "male " : "female "),
            nameOf(raceWords, botRace).c_str(), nameOf(classWords, botClass).c_str(),
            CombatBotBaseAI::GetRoleName(botRole));
    else
    {
        delete ai;
        SendSysMessage("Error spawning bot.");
        SetSentErrorMessage(true);
        return false;
    }

    return true;
}

bool ChatHandler::HandlePartyBotCloneCommand(char* args)
{
    Player* pPlayer = m_session->GetPlayer();
    if (!pPlayer)
        return false;

    Player* pTarget = GetSelectedPlayer();
    if (!pTarget)
    {
        SendSysMessage(LANG_NO_CHAR_SELECTED);
        SetSentErrorMessage(true);
        return false;
    }

    if (!PartyBotAddRequirementCheck(pPlayer, pTarget))
    {
        SetSentErrorMessage(true);
        return false;
    }

    uint8 botRace = pTarget->GetRace();
    uint8 botClass = pTarget->GetClass();

    float x, y, z;
    pPlayer->GetNearPoint(pPlayer, x, y, z, 0, 5.0f, frand(0.0f, 6.0f));

    PartyBotAI* ai = new PartyBotAI(pPlayer, pTarget, ROLE_INVALID, botRace, botClass, pPlayer->GetLevel(), pPlayer->GetMapId(), pPlayer->GetMap()->GetInstanceId(), x, y, z, pPlayer->GetOrientation());
    if (sPlayerBotMgr.AddBot(ai))
        SendSysMessage("New party bot added.");
    else
    {
        delete ai;
        SendSysMessage("Error spawning bot.");
        SetSentErrorMessage(true);
        return false;
    }

    return true;
}

bool ChatHandler::HandlePartyBotLoadCommand(char* args)
{
    Player* pPlayer = m_session->GetPlayer();
    if (!pPlayer)
        return false;

    std::string name = ExtractPlayerNameFromLink(&args);
    if (name.empty())
    {
        SendSysMessage(LANG_PLAYER_NOT_FOUND);
        SetSentErrorMessage(true);
        return false;
    }

    ObjectGuid guid = sObjectMgr.GetPlayerGuidByName(name).GetCounter();
    if (!guid)
    {
        SendSysMessage(LANG_PLAYER_NOT_FOUND);
        SetSentErrorMessage(true);
        return false;
    }

    if (sObjectAccessor.FindPlayerNotInWorld(guid))
    {
        SendSysMessage("Player is already online!");
        SetSentErrorMessage(true);
        return false;
    }

    float x, y, z;
    pPlayer->GetNearPoint(pPlayer, x, y, z, 0, 5.0f, frand(0.0f, 6.0f));

    PartyBotAI* pAI = new PartyBotAI(pPlayer, pPlayer->GetMapId(), pPlayer->GetMap()->GetInstanceId(), x, y, z, pPlayer->GetOrientation());

    if (!sPlayerBotMgr.AddBot(guid, false, pAI))
    {
        delete pAI;
        SendSysMessage("Error spawning bot.");
        SetSentErrorMessage(true);
        return false;
    }

    PSendSysMessage("Loading %s as party bot.", name.c_str());
    return true;
}

bool ChatHandler::HandlePartyBotSetRoleCommand(char* args)
{
    if (!args)
        return false;

    Player* pTarget = GetSelectedPlayer();
    if (!pTarget)
    {
        SendSysMessage(LANG_NO_CHAR_SELECTED);
        SetSentErrorMessage(true);
        return false;
    }

    CombatBotRoles role = ROLE_INVALID;
    std::string roleStr = args;

    if (roleStr == "tank")
        role = ROLE_TANK;
    else if (roleStr == "dps")
        role = GetDpsRoleForClass(pTarget->GetClass());
    else if (roleStr == "meleedps")
        role = ROLE_MELEE_DPS;
    else if (roleStr == "rangedps")
        role = ROLE_RANGE_DPS;
    else if (roleStr == "healer")
        role = ROLE_HEALER;

    if (role == ROLE_INVALID)
        return false;

    if (!CombatBotBaseAI::CanClassDoRole(pTarget->GetClass(), role))
    {
        PSendSysMessage("%s cannot be a %s (wrong class).", pTarget->GetName(), roleStr.c_str());
        SetSentErrorMessage(true);
        return false;
    }

    if (pTarget->AI())
    {
        if (PartyBotAI* pAI = GetCommandedPartyBotAI(pTarget))
        {
            bool const roleChanged = pAI->m_role != role;
            pAI->m_role = role;
            if (role != ROLE_TANK)
                pAI->m_tankSlotManual = false;
            pAI->ResetSpellData();
            pAI->PopulateSpellData();
            PSendSysMessage("%s is now a %s.", pTarget->GetName(), roleStr.c_str());

            // Task 17: added bots get the new role's talents once out of combat; saved (loaded)
            // and cloned characters keep theirs.
            if (!pAI->IsLevelSynced())
            {
                PSendSysMessage("%s keeps its talents (saved or cloned character).", pTarget->GetName());
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Talent] %s: role %s, talents kept (saved or cloned character)",
                    CombatBotBaseAI::GetLogName(pTarget).c_str(), CombatBotBaseAI::GetRoleName(role));
            }
            else if (roleChanged || pAI->m_pendingRespec)
            {
                pAI->m_pendingRespec = true;
                if (pTarget->IsInCombat())
                {
                    PSendSysMessage("%s gets new talents when the fight ends.", pTarget->GetName());
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Talent] %s: respec for role %s waits for the fight to end",
                        CombatBotBaseAI::GetLogName(pTarget).c_str(), CombatBotBaseAI::GetRoleName(role));
                }
                else
                    PSendSysMessage("%s gets new talents now.", pTarget->GetName());
            }
            return true;
        }
    }

    SendSysMessage("Target is not a party bot.");
    SetSentErrorMessage(true);
    return false;
}

// .partybot slot mt|ot1..ot9|none|auto on the selected bot, or on yourself / another player.
bool ChatHandler::HandlePartyBotSlotCommand(char* args)
{
    char* arg = ExtractArg(&args);
    if (!arg)
    {
        SendSysMessage("Usage: .partybot slot mt|ot1..ot9|none|auto (on the selected bot or yourself).");
        SetSentErrorMessage(true);
        return false;
    }

    std::string slotStr = arg;
    std::transform(slotStr.begin(), slotStr.end(), slotStr.begin(), ::tolower);

    bool manual = true;
    uint8 slot = PB_TANK_SLOT_NONE;
    if (slotStr == "auto")
        manual = false;
    else if (slotStr == "mt")
        slot = PB_TANK_SLOT_MT;
    else if (slotStr.size() == 3 && slotStr.compare(0, 2, "ot") == 0 && slotStr[2] >= '1' && slotStr[2] <= '9')
        slot = PB_TANK_SLOT_OT1 + (slotStr[2] - '1');
    else if (slotStr != "none")
    {
        SendSysMessage("Unknown slot. Use mt, ot1..ot9, none or auto.");
        SetSentErrorMessage(true);
        return false;
    }

    Player* pPlayer = GetSession()->GetPlayer();
    Player* pTarget = GetSelectedPlayer(); // yourself when nothing is selected
    // 27: "me" after the slot = always yourself, whatever is targeted (command buttons).
    if (char* who = ExtractArg(&args))
        if (std::string(who) == "me")
            pTarget = pPlayer;
    if (!pTarget)
    {
        SendSysMessage(LANG_NO_CHAR_SELECTED);
        SetSentErrorMessage(true);
        return false;
    }

    Group* pGroup = pTarget->GetGroup();
    if (!pGroup || pGroup != pPlayer->GetGroup())
    {
        SendSysMessage("Target is not in your group.");
        SetSentErrorMessage(true);
        return false;
    }

    if (slot != PB_TANK_SLOT_NONE && !CombatBotBaseAI::IsTankClass(pTarget->GetClass()))
    {
        PSendSysMessage("%s cannot tank (wrong class).", pTarget->GetName());
        SetSentErrorMessage(true);
        return false;
    }

    if (manual && slot != PB_TANK_SLOT_NONE)
        PartyBotAI::ClearManualTankSlot(pGroup, slot);

    if (pTarget->AI())
    {
        PartyBotAI* pAI = GetCommandedPartyBotAI(pTarget);
        if (!pAI)
        {
            SendSysMessage("Target is not a party bot.");
            SetSentErrorMessage(true);
            return false;
        }

        // A bot given a slot becomes a tank; "none" turns it into damage dealer.
        CombatBotRoles newRole = pAI->m_role;
        if (manual && slot != PB_TANK_SLOT_NONE)
            newRole = ROLE_TANK;
        else if (manual)
            newRole = GetDpsRoleForClass(pTarget->GetClass());

        pAI->m_tankSlotManual = manual && slot != PB_TANK_SLOT_NONE;
        pAI->m_tankSlotChoice = slot;
        if (newRole != pAI->m_role)
        {
            pAI->m_role = newRole;
            pAI->ResetSpellData();
            pAI->PopulateSpellData();
        }
    }
    else
        PartyBotAI::SetPlayerTankSlotChoice(pTarget->GetObjectGuid(), manual, slot);

    if (!manual)
        PSendSysMessage("%s: tank slot is automatic again.", pTarget->GetName());
    else if (slot == PB_TANK_SLOT_NONE)
        PSendSysMessage("%s: no tank slot%s.", pTarget->GetName(), pTarget->AI() ? " (now dps)" : "");
    else
        PSendSysMessage("%s is now %s.", pTarget->GetName(), PartyBotAI::GetTankSlotName(slot).c_str());

    return true;
}

// .partybot slots: lists the current tank slots of your group.
bool ChatHandler::HandlePartyBotSlotsCommand(char* /*args*/)
{
    Player* pPlayer = GetSession()->GetPlayer();
    Group* pGroup = pPlayer->GetGroup();
    if (!pGroup)
    {
        SendSysMessage("You are not in a group.");
        SetSentErrorMessage(true);
        return false;
    }

    PartyBotTankSlotMap slots;
    PartyBotAI::ResolveTankSlots(pGroup, slots);

    std::vector<std::pair<uint8, ObjectGuid>> ordered;
    for (auto const& itr : slots)
        ordered.emplace_back(itr.second, itr.first);
    std::sort(ordered.begin(), ordered.end());

    if (ordered.empty())
        SendSysMessage("No tanks in the group.");

    for (auto const& itr : ordered)
    {
        Player* pMember = sObjectMgr.GetPlayer(itr.second);
        if (!pMember)
            continue;

        char const* how = "auto";
        bool singleFocus = false;
        if (PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI()))
        {
            if (pAI->m_tankSlotManual)
                how = "set";
            singleFocus = pAI->m_singleFocus;
        }
        else
        {
            uint8 choice;
            if (PartyBotAI::GetPlayerTankSlotChoice(pMember->GetObjectGuid(), choice))
                how = "set";
        }

        PSendSysMessage("%s: %s (%s%s)", PartyBotAI::GetTankSlotName(itr.first).c_str(),
            pMember->GetName(), how, singleFocus ? ", single focus" : "");
    }

    // Everyone else: bots with their role.
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || slots.count(pMember->GetObjectGuid()))
            continue;
        if (PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI()))
            PSendSysMessage("%s: %s", pMember->GetName(), CombatBotBaseAI::GetRoleName(pAI->GetRole()));
    }
    return true;
}

enum PartyBotOnOffSetting : uint8
{
    PB_SETTING_SINGLE_FOCUS,
};

static void SetPartyBotOnOffSetting(PartyBotAI* pAI, uint8 setting, bool on)
{
    switch (setting)
    {
        case PB_SETTING_SINGLE_FOCUS:
            pAI->m_singleFocus = on;
            break;
    }
}

// On/off bot settings: ".partybot <name> on|off [all]". A selected bot wins over "all".
bool ChatHandler::HandlePartyBotOnOffHelper(char* args, char const* name, uint8 setting)
{
    char* arg1 = ExtractArg(&args);
    char* arg2 = ExtractArg(&args);
    if (!arg1 || (strcmp(arg1, "on") != 0 && strcmp(arg1, "off") != 0))
    {
        PSendSysMessage("Usage: .partybot %s on|off [all]", name);
        SetSentErrorMessage(true);
        return false;
    }

    bool const on = strcmp(arg1, "on") == 0;
    bool const all = arg2 && strcmp(arg2, "all") == 0;
    Player* pPlayer = GetSession()->GetPlayer();

    Player* pTarget = GetSelectedPlayer();
    if (pTarget && pTarget != pPlayer && dynamic_cast<PartyBotAI*>(pTarget->AI()))
    {
        SetPartyBotOnOffSetting(GetCommandedPartyBotAI(pTarget), setting, on);
        PSendSysMessage("%s %s %s.", pTarget->GetName(), name, on ? "on" : "off");
        return true;
    }

    if (!all)
    {
        SendSysMessage("Select a party bot or add 'all'.");
        SetSentErrorMessage(true);
        return false;
    }

    Group* pGroup = pPlayer->GetGroup();
    if (!pGroup)
    {
        SendSysMessage("You are not in a group.");
        SetSentErrorMessage(true);
        return false;
    }

    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        if (Player* pMember = itr->getSource())
            if (pMember != pPlayer && dynamic_cast<PartyBotAI*>(pMember->AI()))
                SetPartyBotOnOffSetting(GetCommandedPartyBotAI(pMember), setting, on);

    PSendSysMessage("All party bots %s %s.", name, on ? "on" : "off");
    return true;
}

// .partybot singlefocus on|off [all]: tank lock. On: tanks stay on their preferred target (attack
// order, skull or focus mark) only; off: they also grab loose enemies. No effect on other roles.
bool ChatHandler::HandlePartyBotSingleFocusCommand(char* args)
{
    return HandlePartyBotOnOffHelper(args, "singlefocus", PB_SETTING_SINGLE_FOCUS);
}

// .partybot kitepath record|save|clear|info (F3): the one-way kite path of the current map. While
// recording, the leader's position is noted every few yards; save ends the path where the leader
// stands and writes kitepath_map<id>.txt.
bool ChatHandler::HandlePartyBotKitePathCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    std::string const arg = args ? args : "";
    if (arg == "record")
    {
        PartyBotAI::StartKitePathRecording(pPlayer);
        SendSysMessage("Recording the kite path from here: walk to the end spot, then type .partybot kitepath save");
        return true;
    }
    if (arg == "save")
    {
        int32 const points = PartyBotAI::SaveKitePathRecording(pPlayer);
        if (points < 0)
        {
            SendSysMessage(points == -1 ? "Not recording. Start with .partybot kitepath record" : "Could not write the kite path file.");
            SetSentErrorMessage(true);
            return false;
        }
        PSendSysMessage("Kite path saved for this map: %i points.", points);
        return true;
    }
    if (arg == "clear")
    {
        PSendSysMessage(PartyBotAI::ClearKitePath(pPlayer->GetMapId()) ? "Kite path of this map deleted." : "This map has no kite path.");
        return true;
    }
    if (arg.empty() || arg == "info")
    {
        PSendSysMessage("Kite path on this map: %u points.", PartyBotAI::GetKitePathSize(pPlayer->GetMapId()));
        return true;
    }
    return false;
}

// 20a: "234875 up" list of the devices that reach one spot or walk name.
static std::string DescribeDevicesReaching(std::vector<PartyBotDevice> const& devices, std::string const& name)
{
    if (name == PB_PULL_SPOT || name == std::string(PB_STAGING_SPOT) + ">" + PB_PULL_SPOT)
        return "not checked (hunter pull spot, never swept)";
    std::string text;
    for (auto const& device : devices)
        if (std::find(device.reaches.begin(), device.reaches.end(), name) != device.reaches.end())
            text += (text.empty() ? "" : ", ") + std::to_string(device.dbGuid) + (device.up ? " up" : " down");
    return text.empty() ? "no device" : text;
}

// .partybot spot save <name> [close | x y] | run <name>[+<name>..] <yards> | run stop | clear <name|all> |
// go | info (20a): named spots of the current map in spots_map<id>.txt (or the active boss profile), at the
// leader's position or at x y (ground found under x y, searched down from just above the leader's height,
// so a spot near a boss needs no walk there). "staging" is where the raid waits; info shows the devices
// that reach each spot and each walk from staging. 23a: close = the spot's bots stand around it
// PB_SPOT_CLOSE_SPACING apart; run = record one point per bot of those spots while running (spread);
// go = every bot walks to its own place on its role spot now.
// Saves spot name at x y z (the leader's map) after the floor check (a gap in the floor finds the ground of a
// lower room): spots must be on the staging floor (or, for staging itself and without staging, on the
// leader's floor). 28: plan = into that boss plan. False: reply = why not; true: reply = where saved.
static bool SaveSpotHere(Player* pPlayer, std::string const& name, bool close, float x, float y, float z, std::string const& plan,
    std::string& reply)
{
    std::vector<PartyBotSpot> const known = plan.empty() ? PartyBotAI::GetSpots(pPlayer->GetObjectGuid(), pPlayer->GetMapId()) :
        PartyBotAI::GetPlanSpots(pPlayer->GetObjectGuid(), pPlayer->GetMapId(), plan);
    auto const staging = std::find_if(known.begin(), known.end(), [](PartyBotSpot const& s) { return s.name == PB_STAGING_SPOT; });
    bool const vsStaging = staging != known.end() && name != PB_STAGING_SPOT;
    float const floorZ = vsStaging ? staging->z : pPlayer->GetPositionZ();
    char line[256];
    if (std::fabs(z - floorZ) > PB_SPOT_FLOOR_TOLERANCE)
    {
        snprintf(line, sizeof(line), "Spot %s not saved: ground at %.1f %.1f is %.1f, %.1f yd %s %s (%.1f). A gap in the floor?",
            name.c_str(), x, y, z, std::fabs(z - floorZ), z < floorZ ? "below" : "above", vsStaging ? "staging" : "you", floorZ);
        reply = line;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: %s", pPlayer->GetName(), line);
        return false;
    }
    if (!PartyBotAI::SaveSpot(pPlayer, name, x, y, z, close ? PB_SPOT_CLOSE : PB_SPOT_STACKED, plan))
    {
        reply = "Spot " + name + " not saved: could not write the file.";
        return false;
    }
    std::string const owner = plan.empty() ? PartyBotAI::GetSpotOwner(pPlayer->GetObjectGuid(), pPlayer->GetMapId()) : "plan " + plan;
    snprintf(line, sizeof(line), "Spot %s (%s) saved in %s at %.1f %.1f, ground height %.1f (you: %.1f).", name.c_str(),
        close ? "close" : "stacked", owner.c_str(), x, y, z, pPlayer->GetPositionZ());
    reply = line;
    return true;
}

// 2026-11-18 (user, Nefarian spot saving): a bot uses one of these spots in some phase of the plan (prepare: its pre_ spot).
// A class spot (warlock, ..) counts for every non-tank bot of that class before it is saved (it beats the role spot once saved).
// 39 C'Thun: when the leader's planner recording started (a repeat press in the grace time does not save it early).
#define PB_PLAN_RUN_GRACE_MS 10000
static std::map<ObjectGuid, uint32> s_planRunStartMs;

static bool UsesAnySpot(PartyBotAI const* pAI, std::vector<std::string> const& names, bool prepare)
{
    // 39 C'Thun (21:11: "Raid wait not started: no bot stands on pre_cthun"): every bot of the plan waits on pre_cthun, whatever its role.
    if (std::find(names.begin(), names.end(), "pre_cthun") != names.end() && pAI->GetPrepareSpotName() == "pre_cthun")
        return true;
    std::vector<std::string> own = pAI->GetRoleSpotNames();
    std::string className = pAI->GetClassNumberName();
    className.erase(std::find_if(className.begin(), className.end(), ::isdigit), className.end());
    if (pAI->GetRole() != ROLE_TANK && !className.empty())
        own.push_back(className);
    for (std::string const& name : own)
        if (std::find(names.begin(), names.end(), prepare ? "pre_" + name : name) != names.end())
            return true;
    return false;
}

bool ChatHandler::HandlePartyBotSpotCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    std::istringstream in(args ? args : "");
    std::string action, name;
    in >> action >> name;
    std::transform(name.begin(), name.end(), name.begin(), ::tolower);

    if (action == "save" && !name.empty() && name != "all")
    {
        float x = pPlayer->GetPositionX(), y = pPlayer->GetPositionY(), z = pPlayer->GetPositionZ();
        std::vector<std::string> rest;
        for (std::string word; in >> word;)
        {
            std::transform(word.begin(), word.end(), word.begin(), ::tolower);
            rest.push_back(word);
        }
        bool const close = rest.size() == 1 && rest[0] == "close";
        bool atCoords = false;
        if (rest.size() == 2)
        {
            std::istringstream coords(rest[0] + " " + rest[1]);
            float cx = 0.0f, cy = 0.0f;
            if (coords >> cx >> cy)
            {
                x = cx;
                y = cy;
                atCoords = true;
            }
        }
        if (!rest.empty() && !close && !atCoords)
        {
            SendSysMessage("Use .partybot spot save <name> (stacked), .partybot spot save <name> close, or .partybot spot save <name> x y.");
            SetSentErrorMessage(true);
            return false;
        }
        if (atCoords)
        {
            z = pPlayer->GetMap()->GetHeight(x, y, pPlayer->GetPositionZ() + 5.0f);
            if (z <= INVALID_HEIGHT)
            {
                PSendSysMessage("No ground under %.1f %.1f near your height: spot not saved.", x, y);
                SetSentErrorMessage(true);
                return false;
            }
        }
        std::string reply;
        if (!SaveSpotHere(pPlayer, name, close, x, y, z, "", reply))
        {
            SendSysMessage(reply.c_str());
            SetSentErrorMessage(true);
            return false;
        }
        std::vector<PartyBotDevice> const devices = PartyBotAI::CollectDevices(pPlayer);
        PSendSysMessage("%s Devices reaching it: %s.", reply.c_str(), DescribeDevicesReaching(devices, name).c_str());
        return true;
    }
    // 23a: every bot of the group walks to its role spot now (its own close/spread point) and holds it,
    // as after a pull timer; .partybot follow ends it. Shows the spots before a fight.
    if (action == "go")
    {
        std::string sent, without;
        if (Group* pGroup = pPlayer->GetGroup())
        {
            for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            {
                Player* pMember = itr->getSource();
                PartyBotAI* pAI = pMember ? GetCommandedPartyBotAI(pMember) : nullptr;
                if (!pAI || !pMember->IsAlive())
                    continue;
                pAI->GoToRoleSpot();
                std::string& list = pAI->m_roleSpotName.empty() ? without : sent;
                list += (list.empty() ? "" : ", ") + std::string(pMember->GetName());
            }
        }
        PSendSysMessage("Spot go: %s walk to their spots (%s).%s%s", sent.empty() ? "no bot" : sent.c_str(),
            PartyBotAI::GetSpotOwner(pPlayer->GetObjectGuid(), pPlayer->GetMapId()).c_str(),
            without.empty() ? "" : " No spot (follow as before): ", without.c_str());
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] %s: spot go -> %s; no spot: %s", pPlayer->GetName(),
            sent.empty() ? "nobody" : sent.c_str(), without.empty() ? "none" : without.c_str());
        return true;
    }
    if (action == "run" && name == "stop")
    {
        std::string reply;
        if (PartyBotAI::StopSpotRunRecording(pPlayer, reply) == -1)
            reply = "No spread recording is running.";
        SendSysMessage(reply.c_str());
        return true;
    }
    if (action == "run" && !name.empty())
    {
        float yards = 0.0f;
        std::vector<std::string> const names = PartyBotAI::SplitSpotGroup(name);
        if (!(in >> yards) || yards < 1.0f || yards > 30.0f || names.empty() ||
            std::find(names.begin(), names.end(), "all") != names.end())
        {
            SendSysMessage("Use .partybot spot run <name>[+<name>..] <yards 1-30>, e.g. .partybot spot run ranged+healer 4");
            SetSentErrorMessage(true);
            return false;
        }
        // One point per bot of those spots in the raid now.
        uint32 needed = 0;
        if (Group* pGroup = pPlayer->GetGroup())
            for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
                if (Player* pMember = itr->getSource())
                    if (PartyBotAI const* pAI = dynamic_cast<PartyBotAI const*>(pMember->AI()))
                        if (UsesAnySpot(pAI, names, false))
                            ++needed;
        std::string const group = PartyBotAI::JoinSpotGroup(names);
        if (!needed)
        {
            PSendSysMessage("No bot in your raid uses %s (roles: melee, ranged, healer; tanks: mt, ot1, ..): nothing to record.",
                group.c_str());
            SetSentErrorMessage(true);
            return false;
        }
        PartyBotBossProfile profile;
        bool const inProfile = PartyBotAI::GetActiveBossProfile(pPlayer->GetObjectGuid(), profile) && profile.mapId == pPlayer->GetMapId();
        // 27: only his spawn point is used (sight fallback when spot mt is not saved); he may patrol far away.
        Creature const* pBoss = inProfile ? pPlayer->FindNearestCreature(profile.entry, 300.0f, true) : nullptr;
        PartyBotAI::StartSpotRunRecording(pPlayer, names, yards, needed, pBoss);
        PSendSysMessage("Recording spread %s: %u points (one per bot), %.0f yd apart, saving in %s%s. Run now: each point is announced, "
            "it stops by itself at %u. Stop early: .partybot spot run stop", group.c_str(), needed, yards,
            PartyBotAI::GetSpotOwner(pPlayer->GetObjectGuid(), pPlayer->GetMapId()).c_str(),
            inProfile ? "" : " (no boss profile on)", needed);
        std::vector<PartyBotSpot> const spots = PartyBotAI::GetSpots(pPlayer->GetObjectGuid(), pPlayer->GetMapId());
        bool const hasMt = std::any_of(spots.begin(), spots.end(), [](PartyBotSpot const& s) { return s.name == "mt"; });
        SendSysMessage(hasMt ? "Points must see spot mt (where the boss is tanked)." :
            pBoss ? "No spot mt saved: points must see the boss's spawn point." :
            "No spot mt saved and no boss found: points are not checked for his line of sight.");
        return true;
    }
    if (action == "clear" && !name.empty())
    {
        PSendSysMessage(PartyBotAI::ClearSpot(pPlayer, name) ? "Spot(s) %s deleted (%s)." : "No spot %s (%s).", name.c_str(),
            PartyBotAI::GetSpotOwner(pPlayer->GetObjectGuid(), pPlayer->GetMapId()).c_str());
        return true;
    }
    if (action.empty() || action == "info")
    {
        std::vector<PartyBotSpot> const spots = PartyBotAI::GetSpots(pPlayer->GetObjectGuid(), pPlayer->GetMapId());
        std::string const owner = PartyBotAI::GetSpotOwner(pPlayer->GetObjectGuid(), pPlayer->GetMapId());
        if (spots.empty())
        {
            PSendSysMessage("No spots in %s. Stand on one and type .partybot spot save <name> (first: staging).", owner.c_str());
            return true;
        }
        PSendSysMessage("Spots of %s:", owner.c_str());
        std::vector<PartyBotDevice> const devices = PartyBotAI::CollectDevices(pPlayer);
        // 23: with a boss profile on, each spot also shows whether the boss sees it and its height
        // against him (more than PB_SPOT_FLOOR_TOLERANCE = another floor). Only reports, moves nothing.
        float const bossSearchRange = 100.0f;
        PartyBotBossProfile profile;
        bool const inProfile = PartyBotAI::GetActiveBossProfile(pPlayer->GetObjectGuid(), profile) && profile.mapId == pPlayer->GetMapId();
        Creature const* pBoss = inProfile ? pPlayer->FindNearestCreature(profile.entry, bossSearchRange, true) : nullptr;
        bool const hasStaging = std::any_of(spots.begin(), spots.end(), [](PartyBotSpot const& s) { return s.name == PB_STAGING_SPOT; });
        for (auto const& spot : spots)
        {
            // Also logged, so the list can be read from PlayerBots.log.
            char line[512];
            char bossPart[160] = "";
            if (pBoss)
            {
                float const dz = spot.z - pBoss->GetPositionZ();
                snprintf(bossPart, sizeof(bossPart), " %s: %s, %.0f yd from him, height %+.1f (%s)", pBoss->GetName(),
                    pBoss->IsWithinLOS(spot.x, spot.y, spot.z) ? "in sight" : "NOT IN SIGHT",
                    pBoss->GetDistance(spot.x, spot.y, spot.z, SizeFactor::None), dz,
                    std::fabs(dz) > PB_SPOT_FLOOR_TOLERANCE ? "OTHER FLOOR" : "same floor");
            }
            char stylePart[96] = "";
            if (spot.style == PB_SPOT_CLOSE)
                snprintf(stylePart, sizeof(stylePart), " [close]");
            else if (spot.style == PB_SPOT_SPREAD)
                snprintf(stylePart, sizeof(stylePart), " [spread %s, %u points %.0f yd apart]", spot.group.c_str(),
                    uint32(spot.points.size()), spot.yards);
            snprintf(line, sizeof(line), "Spot %s%s (%.1f %.1f %.1f, %.0f yd from you):%s %s.", spot.name.c_str(), stylePart, spot.x, spot.y,
                spot.z, pPlayer->GetDistance(spot.x, spot.y, spot.z, SizeFactor::None), bossPart,
                DescribeDevicesReaching(devices, spot.name).c_str());
            SendSysMessage(line);
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] info: %s", line);
            // 23a: spread points, each checked against the boss (log; chat only lists the bad ones).
            if (spot.style == PB_SPOT_SPREAD && pBoss)
            {
                std::string bad;
                for (size_t i = 0; i < spot.points.size(); ++i)
                {
                    PartyBotSpotPoint const& point = spot.points[i];
                    float const dz = point.z - pBoss->GetPositionZ();
                    bool const inSight = pBoss->IsWithinLOS(point.x, point.y, point.z);
                    bool const sameFloor = std::fabs(dz) <= PB_SPOT_FLOOR_TOLERANCE;
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] info:   %s point %u (%.1f %.1f %.1f): %s, %.0f yd from him, height %+.1f (%s)",
                        spot.name.c_str(), uint32(i + 1), point.x, point.y, point.z, inSight ? "in sight" : "NOT IN SIGHT",
                        pBoss->GetDistance(point.x, point.y, point.z, SizeFactor::None), dz, sameFloor ? "same floor" : "OTHER FLOOR");
                    if (!inSight || !sameFloor)
                        bad += (bad.empty() ? "" : ", ") + std::to_string(i + 1);
                }
                PSendSysMessage("  %s points: %s.", spot.name.c_str(), bad.empty() ? "all in sight, same floor" :
                    ("problem at " + bad + " (see PlayerBots.log)").c_str());
            }
            if (hasStaging && spot.name != PB_STAGING_SPOT)
            {
                snprintf(line, sizeof(line), "  walk staging>%s: %s.", spot.name.c_str(),
                    DescribeDevicesReaching(devices, std::string(PB_STAGING_SPOT) + ">" + spot.name).c_str());
                SendSysMessage(line);
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] info: %s", line);
            }
        }
        if (!hasStaging)
            SendSysMessage("No staging spot yet: walks are not checked.");
        if (inProfile && !pBoss)
        {
            char line[160];
            snprintf(line, sizeof(line), "Boss of profile %s not alive within %.0f yd: sight and height not checked.", profile.name.c_str(),
                bossSearchRange);
            SendSysMessage(line);
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Spot] info: %s", line);
        }
        return true;
    }
    return false;
}

// .partybot devices (20a): every device that reaches a saved spot or a walk from staging, nearest
// to staging first (trap 1, 2... = the sweep order), and the group's rogue bots that can disarm them.
bool ChatHandler::HandlePartyBotDevicesCommand(char* /*args*/)
{
    Player* pPlayer = GetSession()->GetPlayer();
    std::vector<PartyBotDevice> const devices = PartyBotAI::CollectDevices(pPlayer);
    uint32 armed = 0;
    for (auto const& device : devices)
    {
        std::string reaches;
        for (auto const& name : device.reaches)
            reaches += (reaches.empty() ? "" : ", ") + name;
        char line[512];
        snprintf(line, sizeof(line), "%u %s, %.0f yd range, %.0f yd from staging: %s", device.dbGuid, device.up ? "up" : "down",
            device.radius, device.stagingDistance, reaches.c_str());
        SendSysMessage(line);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] list: %s", line);
        armed += device.up ? 1 : 0;
    }

    std::string rogues;
    if (Group* pGroup = pPlayer->GetGroup())
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (dynamic_cast<PartyBotAI*>(pMember->AI()) && pMember->GetClass() == CLASS_ROGUE &&
                    pMember->HasSpell(PB_SPELL_DISARM_TRAP))
                    rogues += (rogues.empty() ? "" : ", ") + std::string(pMember->GetName());
    PSendSysMessage("%u device(s), %u armed. Rogue bots with Disarm Trap: %s.", uint32(devices.size()), armed,
        rogues.empty() ? "none" : rogues.c_str());
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Device] list: %u device(s), %u armed, rogue bots with Disarm Trap: %s",
        uint32(devices.size()), armed, rogues.empty() ? "none" : rogues.c_str());
    return true;
}

// .partybot sweep [stop] (20a): the group's rogue bots disarm every armed device of the list,
// trap N to rogue N (nearest to staging = trap 1), then walk back to staging. Logs "[Device] sweep done in N s".
bool ChatHandler::HandlePartyBotSweepCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    if (args && std::string(args) == "stop")
    {
        PartyBotAI::StopSweep(pPlayer);
        SendSysMessage("Sweep stopped.");
        return true;
    }
    std::string const text = PartyBotAI::StartSweep(pPlayer);
    if (!text.empty() && text[0] == '!')
    {
        SendSysMessage(text.c_str() + 1);
        SetSentErrorMessage(true);
        return false;
    }
    PSendSysMessage("Sweep starts: %s", text.c_str());
    return true;
}

// Kiter pull / hunter pull: damage dealer bots wait (pull timer), healers with a CC mark CC it.
// pSkip (the kiter / pulling tank) gets no wait; names go to paused / healerCC for the log.
// toRoleSpots (20b tank pull): off-tanks walk to their slot spot (ot1, ot2, ...) at once (no wait);
// healers without a CC mark wait too, and every waiting bot walks to its role spot when the timer is over.
// armedBossGuid (22): the waiting bots start their timer only once that boss fights.
// placeNow (23 hostile pull, the boss is not hostile yet, e.g. Vaelastrasz's speech): everyone walks to its
// own place at once (the waits still start when he fights), and healers do not wait at all (heavy damage
// from the first seconds; user 2026-11-14).
// healerDuration (27, profile healwait): healers on a tank pull wait only this long (0 = the whole duration).
// onSpot (2026-11-17, plan line pull tank onspot): see below and PartyBotAI::StartOnSpotPullWait.
static void PausePartyBotsForPull(Group* pGroup, Player* pLeader, Player* pSkip, uint32 duration,
    std::string& paused, std::string& healerCC, bool toRoleSpots = false, Unit* pBoss = nullptr,
    ObjectGuid armedBossGuid = ObjectGuid(), bool placeNow = false, uint32 healerDuration = 0, bool onSpot = false, bool otHidden = false)
{
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || pMember == pLeader || pMember == pSkip)
            continue;
        PartyBotAI* pAI = GetCommandedPartyBotAI(pMember);
        if (!pAI || pAI->IsCamping()) // a camping rogue stays at its device
            continue;
        // 2026-11-17 (user Firemaw, plan line pull tank onspot): "Everyone waits on their own saved spot. Nobody follows or moves.
        // Everyone else starts only when Firemaw is on the MT at spot mt." Every bot walks to its own spot now and waits there
        // (no timer); off-tanks start attacking at the same moment.
        if (onSpot && pBoss)
        {
            if (pAI->m_role == ROLE_TANK)
            {
                // 2026-11-17 (Chromaggus lever plan): off-tanks stay where they wait (hidden) until he is on the MT on spot mt.
                pAI->StartOffTankDelay(pBoss, !otHidden);
                pAI->m_pullWaitUntilMtSpot = true;
                // 45 Anub'Rekhan (user test 08:51: "off tanks are not moving right after the MT to grab the guards": they waited on
                // pre_raid, 60+ yd from where the guards meet the MT): guard tanks 1 + 2 walk to spot pull with the MT at once (the
                // guards run to him there; UpdateAnub taunts them in reach and walks them to the guard spots).
                uint8 const anubJob = pAI->IsAnubPlan() ? pAI->GetAnubGuardJob() : 0;
                if (anubJob == 1 || anubJob == 2)
                {
                    std::vector<PartyBotSpot> const anubSpots = PartyBotAI::GetSpots(pLeader->GetObjectGuid(), pMember->GetMapId());
                    for (PartyBotSpot const& spot : anubSpots)
                        if (spot.name == "pull")
                        {
                            pAI->OrderHoldSpot(pMember->GetMapId(), spot.x, spot.y, spot.z);
                            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Anub] %s: guard tank %u walks to spot pull with the MT (%.0f yd)",
                                pMember->GetName(), uint32(anubJob), pMember->GetDistance(spot.x, spot.y, spot.z, SizeFactor::None));
                        }
                }
                continue;
            }
            pAI->StartOnSpotPullWait(); // own spot; melee on spot hidemelee (user 2026-11-17 12:3x)
            paused += paused.empty() ? pMember->GetName() : std::string(", ") + pMember->GetName();
            continue;
        }
        if (toRoleSpots && pAI->m_role == ROLE_TANK)
        {
            if (pBoss)
                pAI->StartOffTankDelay(pBoss, placeNow); // holds (placeNow: on its spot), attacks once the boss is on a tank
            else
                pAI->GoToRoleSpot();
            continue;
        }
        if (placeNow && pAI->m_role == ROLE_HEALER && !pAI->HasPendingCCMark())
        {
            pAI->GoToRoleSpot(); // heals from its place from the start
            continue;
        }
        if (pAI->m_role == ROLE_MELEE_DPS || pAI->m_role == ROLE_RANGE_DPS ||
           (toRoleSpots && pAI->m_role == ROLE_HEALER && !pAI->HasPendingCCMark()))
        {
            // 28 stage 4: melee-side healers wait the whole timer with the melee (spot hidemelee), not healwait.
            pAI->StartPullWait(pAI->m_role == ROLE_HEALER && healerDuration && !pAI->IsMeleeHealer() ? std::min(duration, healerDuration) : duration,
                toRoleSpots, armedBossGuid);
            if (placeNow)
                pAI->GoToRoleSpot(); // walks there now, still waits (a move order keeps the wait)
            paused += paused.empty() ? pMember->GetName() : std::string(", ") + pMember->GetName();
        }
        else if (pAI->m_role == ROLE_HEALER && pAI->HasPendingCCMark())
        {
            pAI->StartHealerPullCC(duration);
            healerCC += healerCC.empty() ? pMember->GetName() : std::string(", ") + pMember->GetName();
        }
    }
}

// 23: .partybot helm|cloak show|hide [all]: the selected bot (or every bot) shows or hides its helmet /
// cloak, as the client's Show Helm / Show Cloak options do for a player (lasts while the bot exists).
bool ChatHandler::HandlePartyBotLookHelper(char* args, uint32 flag, char const* what)
{
    Player* pPlayer = GetSession()->GetPlayer();
    std::string mode;
    if (char* arg = ExtractArg(&args))
        mode = arg;
    std::transform(mode.begin(), mode.end(), mode.begin(), ::tolower);
    char* word = ExtractArg(&args);
    bool const all = word && std::string(word) == "all";
    if (mode != "show" && mode != "hide")
    {
        PSendSysMessage("Usage: .partybot %s show|hide [all]  (select a bot, or add 'all').", what);
        SetSentErrorMessage(true);
        return false;
    }
    std::vector<Player*> bots;
    if (all)
    {
        if (Group* pGroup = pPlayer->GetGroup())
            for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
                if (Player* pMember = itr->getSource())
                    if (pMember != pPlayer && GetCommandedPartyBotAI(pMember))
                        bots.push_back(pMember);
    }
    else if (Player* pTarget = GetSelectedPlayer())
    {
        if (GetCommandedPartyBotAI(pTarget))
            bots.push_back(pTarget);
    }
    if (bots.empty())
    {
        SendSysMessage(all ? "No party bot in your group." : "Select a party bot, or add 'all'.");
        SetSentErrorMessage(true);
        return false;
    }
    std::string names;
    for (Player* pBot : bots)
    {
        if (mode == "hide")
            pBot->SetFlag(PLAYER_FLAGS, flag);
        else
            pBot->RemoveFlag(PLAYER_FLAGS, flag);
        names += (names.empty() ? "" : ", ") + std::string(pBot->GetName());
    }
    PSendSysMessage("%s %s: %s.", mode == "hide" ? "Hides" : "Shows", what, names.c_str());
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Gear] %s: %s %s on %s", pPlayer->GetName(), mode.c_str(), what, names.c_str());
    return true;
}

bool ChatHandler::HandlePartyBotHelmCommand(char* args)
{
    return HandlePartyBotLookHelper(args, PLAYER_FLAGS_HIDE_HELM, "helm");
}

bool ChatHandler::HandlePartyBotCloakCommand(char* args)
{
    return HandlePartyBotLookHelper(args, PLAYER_FLAGS_HIDE_CLOAK, "cloak");
}

// .partybot hunterpull / tankpull (20a), boss selected: a hunter bot (hunterpull) or the group's
// highest tank bot (tankpull: MT first) walks to the saved "pull" spot, pulls the boss and walks
// back to its own spot; the boss follows. Damage dealers (the hunter too) wait 10 s plus the walk.
// .partybot gear <1|2> [all] (21a): the selected bot, or all bots in the group, put on the outfit of that
// gear level (1 = pre-raid set, 2 = pre-BWL outfit from GEAR_DRAFT.md). "all" also makes it the gear
// level of bots added later (saved in gearlevel.txt). Max level bots only.
// 22: .partybot gear normal [all] puts back the exact items a boss profile gear swap took off.
// 21b: .partybot gear fr|onyxia [all] makes the same swap as a boss profile's "gear fr|onyxia" (test pieces
// created at gear level 2+, like the profile); "normal" undoes it.
// 30 (GL3, user 2026-11-19): gear 3 = pre-AQ40 outfit; gear nr = nature resistance pieces of the role (tanks heavy,
// fury/healer shaman/rogue two pieces, others none); gear sr = warlocks' shadow resistance set. Both work like fr
// (test pieces created at gear level 3, "normal" puts the exact items back).
// 33 (Naxx, user 2026-11-20): gear 4 = pre-Naxx outfit, gear 5 = pre-Sapphiron/Kel'Thuzad outfit; gear frostr = frost resistance
// sets (gear level 5 test pieces, Sapphiron), gear 4hm = fury warriors' tank set (Four Horsemen); "normal" undoes both.
bool ChatHandler::HandlePartyBotGearCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    uint32 level = 0;
    std::string const first = args ? std::string(args) : std::string();
    bool const normal = first.compare(0, 6, "normal") == 0;
    PartyBotGearSwap swap = PB_GEAR_SWAP_NONE;
    for (PartyBotGearSwap const candidate : { PB_GEAR_SWAP_FR, PB_GEAR_SWAP_ONYXIA, PB_GEAR_SWAP_NR, PB_GEAR_SWAP_SR, PB_GEAR_SWAP_FROSTR,
        PB_GEAR_SWAP_4HM })
    {
        std::string const name = GetGearSwapName(candidate);
        if (first.compare(0, name.size(), name) == 0 && (first.size() == name.size() || first[name.size()] == ' '))
            swap = candidate;
    }
    if (normal || swap != PB_GEAR_SWAP_NONE)
        ExtractArg(&args);
    if (!normal && swap == PB_GEAR_SWAP_NONE && (!ExtractUInt32(&args, level) || level < 1 || level > 5))
    {
        SendSysMessage("Usage: .partybot gear 1|2|3|4|5|fr|onyxia|nr|sr|frostr|4hm|normal [all]  (1 = pre-raid, 2 = MC/Onyxia/dungeon outfit, 3 = pre-AQ40 outfit, 4 = pre-Naxx outfit, 5 = pre-Sapphiron/Kel'Thuzad outfit, fr/onyxia/nr/sr/frostr/4hm = gear swap (fr = FIRE resistance, nr/sr: gear level 3+, frostr = frost resistance: gear level 4+, 4hm = fury tank set: gear level 4+), normal = undo it). Select a bot, or add 'all'.");
        SetSentErrorMessage(true);
        return false;
    }
    char* word = ExtractArg(&args);
    bool const all = word && std::string(word) == "all";

    std::vector<Player*> bots;
    if (all)
    {
        if (Group* pGroup = pPlayer->GetGroup())
            for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
                if (Player* pMember = itr->getSource())
                    if (pMember != pPlayer && GetCommandedPartyBotAI(pMember))
                        bots.push_back(pMember);
    }
    else if (Player* pTarget = GetSelectedPlayer())
    {
        if (GetCommandedPartyBotAI(pTarget))
            bots.push_back(pTarget);
    }
    if (bots.empty() && !all)
    {
        SendSysMessage("Select a party bot, or add 'all'.");
        SetSentErrorMessage(true);
        return false;
    }

    if (normal)
    {
        uint32 restored = 0;
        for (Player* pBot : bots)
            if (!dynamic_cast<PartyBotAI*>(pBot->AI())->RestoreGearSwap("gear normal order").empty())
                ++restored;
        PSendSysMessage("Gear normal: %u bot(s) put their own items back (%u had no boss gear swap).", restored,
            uint32(bots.size()) - restored);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Gear] %s: gear normal for %s: %u bot(s) restored", pPlayer->GetName(),
            all ? "all" : "selected bot", restored);
        return true;
    }

    if (swap != PB_GEAR_SWAP_NONE)
    {
        uint8 const gearLevel = CombatBotBaseAI::GetDefaultGearLevel();
        uint32 changed = 0, nothing = 0;
        std::string dead;
        for (Player* pBot : bots)
        {
            if (!pBot->IsAlive())
            {
                dead += (dead.empty() ? "" : ", ") + std::string(pBot->GetName());
                continue;
            }
            PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pBot->AI());
            pAI->m_gearSwapFromProfile = false; // manual: stays on until .partybot gear normal
            std::string const result = pAI->ApplyGearSwap(swap, gearLevel >= 2, gearLevel);
            if (result == "ok")
                ++changed;
            else
                ++nothing;
        }
        PSendSysMessage("Gear %s: %u bot(s) swapped, %u with nothing to put on or a failed piece (see PlayerBots.log)%s%s. '.partybot gear normal' puts their items back.",
            GetGearSwapName(swap), changed, nothing, dead.empty() ? "" : "; dead, skipped: ", dead.c_str());
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Gear] %s: gear %s for %s (gear level %u): %u swapped, %u nothing/failed%s%s",
            pPlayer->GetName(), GetGearSwapName(swap), all ? "all" : "selected bot", uint32(gearLevel), changed, nothing,
            dead.empty() ? "" : ", dead: ", dead.c_str());
        return true;
    }

    uint32 done = 0;
    std::string skipped;
    for (Player* pBot : bots)
    {
        if (!pBot->IsAlive() || pBot->GetLevel() < sWorld.getConfig(CONFIG_UINT32_MAX_PLAYER_LEVEL))
        {
            skipped += (skipped.empty() ? "" : ", ") + std::string(pBot->GetName());
            continue;
        }
        // Armour cannot be equipped in combat: the combat flag is lifted for the swap.
        bool const inCombat = pBot->IsInCombat();
        if (inCombat)
            pBot->RemoveFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_IN_COMBAT);
        PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pBot->AI());
        pAI->RestoreGearSwap("new gear level"); // 22: the outfit replaces what is worn; originals first
        pAI->EquipRoleGear(uint8(level));
        pAI->RemoveOtherLevelFireTestItems(uint8(level)); // 24d
        PartyBotAI::EquipGuildTabard(pBot);               // 24e: the regear took it off
        // Same follow-up as a level-up regear: max weapon skills for new weapon types, spell data
        // (ranged weapon type), quiver/pouch and ammo for a bow <-> gun change.
        pBot->UpdateSkillsToMaxSkillsForLevel();
        pAI->ResetSpellData();
        pAI->PopulateSpellData();
        pAI->EquipAmmoBag();
        pAI->AddRangedAmmo();
        if (inCombat)
            pBot->SetFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_IN_COMBAT);
        ++done;
    }
    if (all)
        CombatBotBaseAI::SetDefaultGearLevel(uint8(level));

    PSendSysMessage("Gear level %u: %u bot(s) re-geared%s%s%s.", level, done, all ? ", new bots get it too" : "",
        skipped.empty() ? "" : "; skipped (dead or below 60): ", skipped.c_str());
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Gear] %s: gear level %u for %s: %u bot(s)%s%s", pPlayer->GetName(), level,
        all ? "all (default for new bots)" : "selected bot", done, skipped.empty() ? "" : ", skipped ", skipped.c_str());
    return true;
}

// .partybot me <tank|heal|dps> [gear level] (24): your own test character (select yourself or nothing) gets
// what a new max-level bot of that role gets: level, trainer/quest spells, class books, role talents, the gear
// level outfit (default: the bots' gear level), weapon skills, bags, reagents, hunter quiver + ammo, First Aid.
// Worn items go to your bags (mailed when full). Refused without changes: a role the class cannot do, no
// outfit for that gear level, dead, in combat.
bool ChatHandler::HandlePartyBotMeCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    auto refuse = [this, pPlayer](std::string const& text)
    {
        SendSysMessage(text.c_str());
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Me] %s: refused: %s", pPlayer->GetName(), text.c_str());
        SetSentErrorMessage(true);
        return false;
    };
    Player* pSelected = GetSelectedPlayer();
    if (pSelected && pSelected != pPlayer)
        return refuse("Select yourself or nothing: .partybot me only changes your own character.");

    std::string word;
    if (char* arg = ExtractArg(&args))
        word = arg;
    std::transform(word.begin(), word.end(), word.begin(), ::tolower);
    // 24b: .partybot me fr|onyxia|normal - the boss profile gear swap on yourself, and back.
    if (word == "fr" || word == "onyxia" || word == "normal")
    {
        std::string const reply = PartyBotAI::PlayerGearSwap(pPlayer, word == "fr" ? PB_GEAR_SWAP_FR :
            word == "onyxia" ? PB_GEAR_SWAP_ONYXIA : PB_GEAR_SWAP_NONE);
        if (!reply.empty() && reply[0] == '!')
            return refuse(reply.substr(1));
        SendSysMessage(reply.c_str());
        return true;
    }
    CombatBotRoles role = ROLE_INVALID;
    if (word == "tank")
        role = ROLE_TANK;
    else if (word == "heal" || word == "healer")
        role = ROLE_HEALER;
    else if (word == "dps")
        role = GetDpsRoleForClass(pPlayer->GetClass());
    else
        return refuse("Usage: .partybot me tank|heal|dps [gear level 1-9] (default: the bots' gear level): sets up your own test character like a bot of that role. .partybot me fr|onyxia|normal: fire resistance / Onyxia cloak swap on yourself, normal = your own items back.");

    uint32 gearLevel = CombatBotBaseAI::GetDefaultGearLevel();
    if (char* arg = ExtractArg(&args))
    {
        gearLevel = uint32(atoi(arg));
        if (gearLevel < 1 || gearLevel > 9)
            return refuse("Gear level: a number from 1 to 9, e.g. .partybot me tank 2");
    }
    if (!CombatBotBaseAI::CanClassDoRole(pPlayer->GetClass(), role))
        return refuse(std::string("Your class cannot be ") + (word == "dps" ? "damage" : word) + " (bots cannot either). Nothing was changed.");
    if (!pPlayer->IsAlive())
        return refuse("You are dead. Nothing was changed.");
    if (pPlayer->IsInCombat())
        return refuse("You are in combat. Nothing was changed.");

    std::string const reply = PartyBotAI::SetUpPlayerLikeBot(pPlayer, role, uint8(gearLevel));
    if (!reply.empty() && reply[0] == '!')
        return refuse(reply.substr(1));
    SendSysMessage(reply.c_str());
    return true;
}

// .partybot raid [name] (default bwl): adds every bot listed in raid_<name>.txt (server folder), one
// ".partybot add" line per bot (e.g. "warrior tank orc male"), in file order (first tank = MT).
bool ChatHandler::HandlePartyBotRaidCommand(char* args)
{
    std::string name = "bwl";
    if (char* word = ExtractArg(&args))
        name = word;
    std::string const file = "raid_" + name + ".txt";
    FILE* pFile = fopen(file.c_str(), "r");
    if (!pFile)
    {
        PSendSysMessage("No roster file %s in the server folder.", file.c_str());
        SetSentErrorMessage(true);
        return false;
    }
    uint32 added = 0, failed = 0;
    char line[256];
    // 34: "group <n>" at the end of a line puts that bot in raid group n (class numbers follow the file order, after the leader's
    // bots of that class already in the raid).
    Player* pRaidLeader = GetSession()->GetPlayer();
    std::map<std::string, uint32> classCount;
    for (auto const& bot : GetLeaderBots(pRaidLeader))
    {
        std::string number = bot.second->GetClassNumberName();
        number.erase(std::find_if(number.begin(), number.end(), [](char c) { return std::isdigit(uint8(c)); }), number.end());
        ++classCount[number];
    }
    std::map<std::string, uint8> groups;
    while (fgets(line, sizeof(line), pFile))
    {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0] || line[0] == '#')
            continue;
        std::string text = line;
        int8 wantedGroup = -1;
        size_t const at = text.find(" group ");
        if (at != std::string::npos)
        {
            int const number = atoi(text.c_str() + at + 7);
            if (number >= 1 && number <= MAX_RAID_SUBGROUPS)
                wantedGroup = int8(number - 1);
            text.erase(at);
        }
        std::string classWord = text.substr(0, text.find(' '));
        std::transform(classWord.begin(), classWord.end(), classWord.begin(), ::tolower);
        // 45 Anub'Rekhan (user 2026-11-28 "move a hunter in"): "you group <n>" = the leader's own raid group (no bot), so a hunter
        // can take the leader's slot in the main tank's party (Aspect of the Pack is a party aura).
        if (classWord == "you")
        {
            if (wantedGroup >= 0)
                groups["you"] = uint8(wantedGroup);
            continue;
        }
        std::vector<char> buffer(text.begin(), text.end());
        buffer.push_back(0);
        if (HandlePartyBotAddCommand(buffer.data()))
        {
            ++added;
            uint32 const number = ++classCount[classWord];
            if (wantedGroup >= 0)
                groups[classWord + std::to_string(number)] = uint8(wantedGroup);
        }
        else
            ++failed;
    }
    fclose(pFile);
    {
        std::lock_guard<std::mutex> lock(s_rosterGroupsMutex);
        if (groups.empty())
            s_rosterGroups.erase(pRaidLeader->GetObjectGuid());
        else
            s_rosterGroups[pRaidLeader->GetObjectGuid()] = groups;
    }
    SetSentErrorMessage(false);
    PSendSysMessage("Raid %s: %u bot(s) added, %u failed.", name.c_str(), added, failed);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: raid %s: %u added, %u failed", GetSession()->GetPlayer()->GetName(),
        name.c_str(), added, failed);
    if (!added)
        SetSentErrorMessage(true); // 28 stage 4: nobody added = not done (a guided step reads the result)
    return added > 0;
}

// .partybot wait <seconds>: every damage dealer bot stops attacking and stands for that long (also in a
// fight, to let the tank build threat); healers and tanks keep going.
bool ChatHandler::HandlePartyBotWaitCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    uint32 seconds = 0;
    if (!ExtractUInt32(&args, seconds) || seconds < 1 || seconds > 120)
    {
        SendSysMessage("Usage: .partybot wait <seconds 1-120>");
        SetSentErrorMessage(true);
        return false;
    }
    uint32 count = 0;
    if (Group* pGroup = pPlayer->GetGroup())
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (PartyBotAI* pAI = GetCommandedPartyBotAI(pMember))
                    if ((pAI->m_role == ROLE_MELEE_DPS || pAI->m_role == ROLE_RANGE_DPS) && !pAI->IsCamping())
                    {
                        pMember->AttackStop(true);
                        pAI->StartPullWait(seconds * IN_MILLISECONDS);
                        ++count;
                    }
    PSendSysMessage("%u damage dealer(s) wait %u s.", count, seconds);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: wait %u s for %u damage dealer(s)", pPlayer->GetName(), seconds, count);
    return true;
}

// .partybot stealth [off]: every rogue bot in the group gets stealthed (Vanish in combat) and attacks
// nothing until "off", an attack order or the walk to its role spot after a tank pull.
bool ChatHandler::HandlePartyBotStealthCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    bool const on = !(args && std::string(args).find("off") != std::string::npos);
    std::string names;
    if (Group* pGroup = pPlayer->GetGroup())
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (pMember->GetClass() == CLASS_ROGUE)
                    if (PartyBotAI* pAI = GetCommandedPartyBotAI(pMember))
                    {
                        pAI->SetStealthOrder(on);
                        names += (names.empty() ? "" : ", ") + std::string(pMember->GetName());
                    }
    PSendSysMessage("Stealth %s: %s.", on ? "on" : "off", names.empty() ? "no rogue bots" : names.c_str());
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: stealth %s for %s", pPlayer->GetName(), on ? "on" : "off",
        names.empty() ? "no rogue bots" : names.c_str());
    return true;
}

// .partybot slay [yards] (GM helper, default 30, max 60): instantly kills enemies around the player
// on the same floor (height within 5 yd) and in line of sight; never world bosses (rank 3).
bool ChatHandler::HandlePartyBotSlayCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    float range = 30.0f;
    if (args && *args)
        range = float(atoi(args));
    if (range < 1.0f || range > 60.0f)
    {
        SendSysMessage("Range: 1 to 60 yards, e.g. .partybot slay 30");
        SetSentErrorMessage(true);
        return false;
    }

    std::list<Unit*> units;
    MaNGOS::AnyUnitInObjectRangeCheck check(pPlayer, range);
    MaNGOS::UnitListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(units, check);
    Cell::VisitAllObjects(pPlayer, searcher, range);

    uint32 killed = 0, skipped = 0;
    std::string names;
    for (Unit* pUnit : units)
    {
        Creature* pCreature = pUnit->ToCreature();
        if (!pCreature || !pCreature->IsAlive() || !pPlayer->IsValidAttackTarget(pCreature, true))
            continue;
        if (pCreature->IsWorldBoss() || std::fabs(pCreature->GetPositionZ() - pPlayer->GetPositionZ()) > 5.0f ||
            !pPlayer->IsWithinLOSInMap(pCreature))
        {
            ++skipped;
            continue;
        }
        pPlayer->DealDamage(pCreature, pCreature->GetHealth(), nullptr, DIRECT_DAMAGE, SPELL_SCHOOL_MASK_NORMAL, nullptr, false);
        ++killed;
        if (names.size() < 300)
            names += (names.empty() ? "" : ", ") + CombatBotBaseAI::GetLogName(pCreature);
    }
    PSendSysMessage("Slay: %u enemies killed within %.0f yd (%u skipped: boss, other floor or no sight).", killed, range, skipped);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: slay %.0f yd: %u killed (%s), %u skipped", pPlayer->GetName(), range,
        killed, names.empty() ? "none" : names.c_str(), skipped);
    return true;
}

bool ChatHandler::HandlePartyBotHunterPullCommand(char* /*args*/)
{
    return HandlePartyBotSpotPullHelper(false, nullptr);
}

// .partybot tankpull [seconds] (20b): the others wait that long (default: 10 s + the tank's walk),
// then walk to their saved role spots.
bool ChatHandler::HandlePartyBotTankPullCommand(char* args)
{
    return HandlePartyBotSpotPullHelper(true, args);
}

// 22: the leader holds the main tank slot (`slot mt` on yourself, or a tanking leader filled in first).
static bool IsLeaderMainTank(Player* pLeader)
{
    Group* pGroup = pLeader->GetGroup();
    if (!pGroup)
        return false;
    PartyBotTankSlotMap slots;
    PartyBotAI::ResolveTankSlots(pGroup, slots);
    return PartyBotAI::GetSlotOf(slots, pLeader) == PB_TANK_SLOT_MT;
}

// 22: a pull no bot starts - the leader is the main tank (pulls himself), or an event boss turns hostile on
// his own (hostile): off-tanks hold until he fights, then walk to their spots; damage dealers and healers
// wait, their timer starts once he fights (never earlier), then they walk to their spots. Hostile with a
// main tank bot: it holds spot mt and grabs him once he fights.
static std::string StartArmedPull(Player* pLeader, Unit* pBoss, uint32 seconds, bool hostile)
{
    Group* pGroup = pLeader->GetGroup();
    bool const leaderMainTank = IsLeaderMainTank(pLeader);
    Player* pMainTank = nullptr;
    if (hostile && !leaderMainTank)
    {
        PartyBotTankSlotMap slots;
        PartyBotAI::ResolveTankSlots(pGroup, slots);
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr && !pMainTank; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (pMember->IsAlive() && dynamic_cast<PartyBotAI*>(pMember->AI()) &&
                    PartyBotAI::GetSlotOf(slots, pMember) == PB_TANK_SLOT_MT)
                    pMainTank = pMember;
        if (pMainTank)
            dynamic_cast<PartyBotAI*>(pMainTank->AI())->StartHostilePull(pBoss);
    }
    std::string paused, healerCC;
    PausePartyBotsForPull(pGroup, pLeader, pMainTank, seconds * IN_MILLISECONDS, paused, healerCC, true, pBoss, pBoss->GetObjectGuid(),
        hostile);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: %s pull on %s (main tank %s): timer %u s from his first fight, waiting: %s, healer CC: %s",
        pLeader->GetName(), hostile ? "hostile" : "leader", CombatBotBaseAI::GetLogName(pBoss).c_str(),
        leaderMainTank ? "you" : pMainTank ? pMainTank->GetName() : "none alive", seconds, paused.empty() ? "none" : paused.c_str(),
        healerCC.empty() ? "none" : healerCC.c_str());
    char text[256];
    if (leaderMainTank)
        snprintf(text, sizeof(text), "You are the main tank: pull %s when ready. Everyone else waits and starts %u s after he fights.",
            pBoss->GetName(), seconds);
    else if (pMainTank)
        snprintf(text, sizeof(text), "%s holds spot mt and takes %s once he turns hostile. Everyone walks to its place now; "
            "healers heal from the start, damage dealers wait %u s from then.", pMainTank->GetName(), pBoss->GetName(), seconds);
    else
        snprintf(text, sizeof(text), "No live main tank: the off-tanks take %s once he fights. Everyone else waits %u s from then.",
            pBoss->GetName(), seconds);
    return text;
}

// 20a/20b hunter or tank pull from the "pull" spot for the leader's group. waitSeconds 0 = 10 s + the walk.
// 22: a tank pull while the leader is the main tank is an armed pull (no bot pulls). False: reply = why not.
static bool StartGroupSpotPull(Player* pLeader, Unit* pBoss, bool tank, uint32 waitSeconds, std::string& reply)
{
    char const* const kind = tank ? "tank" : "hunter";
    Group* pGroup = pLeader->GetGroup();
    if (tank && IsLeaderMainTank(pLeader))
    {
        reply = StartArmedPull(pLeader, pBoss, waitSeconds ? waitSeconds : 10, false);
        return true;
    }

    // 27 (test 00:58: Boss Go pressed 3 times restarted the main tank's pull each time): one pull at a time.
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        if (Player* pMember = itr->getSource())
            if (PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI()))
                if (pAI->HasSpotPull())
                {
                    reply = std::string("A pull is running already: ") + pMember->GetName() + " is on it.";
                    return false;
                }

    // Candidates: hunter bots in group order, or tank bots by tank slot (MT, OT1, ...; unslotted last).
    std::vector<std::pair<uint8, Player*>> candidates;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        if (Player* pMember = itr->getSource())
            if (PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI()))
                if (pMember->IsAlive() && (tank ? pAI->m_role == ROLE_TANK : pMember->GetClass() == CLASS_HUNTER))
                {
                    uint8 const slot = tank ? PartyBotAI::GetSlotOf(pAI->GetTankSlots(), pMember) : 0;
                    candidates.push_back({ slot == PB_TANK_SLOT_NONE && tank ? uint8(PB_TANK_SLOT_MAX) : slot, pMember });
                }
    std::stable_sort(candidates.begin(), candidates.end(), [](auto const& a, auto const& b) { return a.first < b.first; });

    Player* pPuller = nullptr;
    std::string refusals;
    for (auto const& candidate : candidates)
    {
        if (char const* why = dynamic_cast<PartyBotAI*>(candidate.second->AI())->StartSpotPull(pBoss))
            refusals += (refusals.empty() ? "" : "; ") + std::string(candidate.second->GetName()) + ": " + why;
        else
        {
            pPuller = candidate.second;
            break;
        }
    }
    if (!pPuller)
    {
        reply = refusals.empty() ? std::string("No live ") + kind + " bot in your group." :
            std::string("No ") + kind + " can pull: " + refusals;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: %s pull refused: %s", pLeader->GetName(), kind, reply.c_str());
        return false;
    }

    std::vector<PartyBotSpot> const spots = PartyBotAI::GetSpots(pLeader->GetObjectGuid(), pLeader->GetMapId());
    // 28: the pull starts from spot pull, else the puller's prepare spot (pre_mt).
    PartyBotAI const* pPullerAI = dynamic_cast<PartyBotAI const*>(pPuller->AI());
    PartyBotSpot const* pPull = PartyBotAI::FindPullSpot(spots, pPullerAI && tank ? pPullerAI->GetRoleSpotName() : "");
    float const walk = pPull ? 2.0f * pPuller->GetDistance(pPull->x, pPull->y, pPull->z, SizeFactor::None) : 0.0f;
    uint32 const duration = waitSeconds ? waitSeconds * IN_MILLISECONDS : 10 * IN_MILLISECONDS + uint32(walk / 7.0f * IN_MILLISECONDS);
    std::string paused, healerCC;
    // 27: profile healwait: healers wait only that long on a tank pull (Firemaw hits the main tank from second one).
    uint32 healerDuration = 0;
    PartyBotBossProfile profile;
    bool const hasProfile = tank && PartyBotAI::GetActiveBossProfile(pLeader->GetObjectGuid(), profile);
    bool const onSpot = hasProfile && profile.pull == PB_BOSS_PULL_TANK && profile.pullOnSpot;
    // 2026-11-18 (user Chromaggus round 2: "switch the lever puller from hunter to rogue; hunters keep the Tranq rotation only"):
    // the lever rogue (plan leverrogue = rogue number, else rogue1) gets the lever job; the MT waits on spot mtpull.
    bool const leverPull = hasProfile && profile.extras.leverEntry;
    Player* pLeverRogue = nullptr;
    if (leverPull)
    {
        uint32 const wanted = profile.extras.leverRogue ? profile.extras.leverRogue : 1;
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr && !pLeverRogue; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI()))
                    if (pMember->GetClass() == CLASS_ROGUE && pMember->IsAlive() && pAI->GetClassNumber() == wanted)
                        pLeverRogue = pMember;
    }
    if (hasProfile && profile.healWaitSeconds > 0 && !onSpot)
        healerDuration = uint32(profile.healWaitSeconds) * IN_MILLISECONDS;
    // 27: a tank pull's waits start when the boss fights (fetching a patrolling boss takes longer than the timer).
    PausePartyBotsForPull(pGroup, pLeader, tank ? pPuller : nullptr, duration, paused, healerCC, tank, pBoss,
        tank ? pBoss->GetObjectGuid() : ObjectGuid(), false, healerDuration, onSpot,
        leverPull || (hasProfile && (profile.extras.maex || profile.extras.gluth || profile.extras.loatheb || profile.extras.grobb || profile.extras.anub || profile.extras.heigan))); // 43 Loatheb, 44 Grobbulus, 45 Anub'Rekhan too // 41 Maexxna, 42 Gluth: off-tanks wait on pre_raid until the boss is on the MT
    if (pLeverRogue)
        if (PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pLeverRogue->AI()))
            pAI->StartLeverJob();
    if (healerDuration)
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: healers wait %u s (profile healwait)", pLeader->GetName(),
            healerDuration / IN_MILLISECONDS);

    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: %s pull %s by %s, %s paused %.1f s (%s): %s, healer CC: %s",
        pLeader->GetName(), kind, CombatBotBaseAI::GetLogName(pBoss).c_str(), pPuller->GetName(),
        tank ? "others" : "DPS", duration / 1000.0f, waitSeconds ? "set" : "auto",
        paused.empty() ? "none" : paused.c_str(), healerCC.empty() ? "none" : healerCC.c_str());
    char text[400];
    if (leverPull)
        snprintf(text, sizeof(text), "%s waits on spot mtpull for %s. %s uses the lever, Sprints to spot mt and Vanishes once the MT has him. "
            "Everyone else waits hidden until he is on the MT on spot mt.", pPuller->GetName(), pBoss->GetName(),
            pLeverRogue ? pLeverRogue->GetName() : "NO ROGUE (no lever pull)");
    else if (onSpot)
        snprintf(text, sizeof(text), "%s pulls %s from the pull spot. Everyone else waits on their own spot until %s attacks it on spot mt.",
            pPuller->GetName(), pBoss->GetName(), pBoss->GetName());
    else if (tank)
        snprintf(text, sizeof(text), "%s pulls %s from the pull spot. Everyone else waits %.0f s, then walks to their spot.",
            pPuller->GetName(), pBoss->GetName(), duration / 1000.0f);
    else
        snprintf(text, sizeof(text), "%s pulls %s from the pull spot. Damage dealers wait %.0f s.", pPuller->GetName(),
            pBoss->GetName(), duration / 1000.0f);
    reply = text;
    return true;
}

bool ChatHandler::HandlePartyBotSpotPullHelper(bool tank, char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    uint32 waitSeconds = 0;
    if (args && *args)
    {
        waitSeconds = uint32(atoi(args));
        if (waitSeconds < 1 || waitSeconds > 120)
        {
            SendSysMessage("Wait time: a number of seconds from 1 to 120, e.g. .partybot tankpull 12");
            SetSentErrorMessage(true);
            return false;
        }
    }
    Unit* pBoss = GetSelectedUnit();
    if (!pBoss || pBoss == pPlayer || !pPlayer->IsValidAttackTarget(pBoss, true) || !pPlayer->GetGroup())
    {
        PSendSysMessage("Select the boss (and be in a group with a %s bot).", tank ? "tank" : "hunter");
        SetSentErrorMessage(true);
        return false;
    }
    // 22: no seconds given: the pull timer of the active boss profile.
    PartyBotBossProfile profile;
    if (tank && !waitSeconds && PartyBotAI::GetActiveBossProfile(pPlayer->GetObjectGuid(), profile) &&
        profile.pull != PB_BOSS_PULL_NONE)
        waitSeconds = profile.pullSeconds;
    std::string reply;
    bool const ok = StartGroupSpotPull(pPlayer, pBoss, tank, waitSeconds, reply);
    SendSysMessage(reply.c_str());
    if (!ok)
        SetSentErrorMessage(true);
    return ok;
}

// .partybot kiter pull (F3), boss selected: the group's kiter opens on the boss (Aimed Shot, then
// Distracting Shot); damage dealers wait like on a pull, healers CC their marks; tanks get no order
// (they take the adds that come to the group and never touch the kited boss).
bool ChatHandler::HandlePartyBotKiterPullHelper()
{
    Player* pPlayer = GetSession()->GetPlayer();
    Unit* pBoss = GetSelectedUnit();
    Group* pGroup = pPlayer->GetGroup();
    if (!pBoss || pBoss == pPlayer || !pPlayer->IsValidAttackTarget(pBoss, true) || !pGroup)
    {
        SendSysMessage("Select the boss (and be in a group with your kiter).");
        SetSentErrorMessage(true);
        return false;
    }

    // The first free kiter (several kiters share the map's kite path, one enemy each).
    PartyBotAI* pKiterAI = nullptr;
    Player* pKiter = nullptr;
    bool anyKiter = false;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr && !pKiterAI; itr = itr->next())
        if (Player* pMember = itr->getSource())
            if (PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI()))
                if (pAI->IsKiter() && pMember->IsAlive())
                {
                    anyKiter = true;
                    if (pAI->IsKiteIdle())
                    {
                        pKiterAI = pAI;
                        pKiter = pMember;
                    }
                }
    if (!pKiterAI)
    {
        SendSysMessage(anyKiter ? "All kiters are busy kiting. Set another hunter with .partybot kiter on" :
            "No kiter: click your hunter bot and type .partybot kiter on");
        SetSentErrorMessage(true);
        return false;
    }
    if (char const* why = pKiterAI->StartKitePull(pBoss))
    {
        PSendSysMessage("%s cannot kite %s: %s.", pKiter->GetName(), pBoss->GetName(), why);
        SetSentErrorMessage(true);
        return false;
    }

    std::string paused, healerCC;
    PausePartyBotsForPull(pGroup, pPlayer, pKiter, 10 * IN_MILLISECONDS, paused, healerCC);

    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: kiter pull %s, kiter %s, DPS paused 10 s: %s, healer CC: %s",
        pPlayer->GetName(), CombatBotBaseAI::GetLogName(pBoss).c_str(), pKiter->GetName(),
        paused.empty() ? "none" : paused.c_str(), healerCC.empty() ? "none" : healerCC.c_str());
    PSendSysMessage("%s pulls and kites %s. DPS party bots are paused for 10 seconds; tanks take the adds.",
        pKiter->GetName(), pBoss->GetName());
    return true;
}

// .partybot kiter [on|off|pull] (F3): on/off for the selected hunter bot; pull: see above.
bool ChatHandler::HandlePartyBotKiterCommand(char* args)
{
    if (args && std::string(args) == "pull")
        return HandlePartyBotKiterPullHelper();

    Player* pTarget = GetSelectedPlayer();
    PartyBotAI* pAI = pTarget ? dynamic_cast<PartyBotAI*>(pTarget->AI()) : nullptr;
    if (!pAI || pTarget->GetClass() != CLASS_HUNTER)
    {
        SendSysMessage("Select a hunter party bot.");
        SetSentErrorMessage(true);
        return false;
    }
    std::string const arg = args ? args : "";
    if (!arg.empty() && arg != "on" && arg != "off")
        return false;
    bool const on = arg.empty() ? !pAI->IsKiter() : arg == "on";
    GetCommandedPartyBotAI(pTarget);
    pAI->SetKiter(on);
    PSendSysMessage("%s %s kite bosses (kite path on this map: %u points).", pTarget->GetName(), on ? "will" : "will not",
        PartyBotAI::GetKitePathSize(pTarget->GetMapId()));
    return true;
}

bool ChatHandler::HandlePartyBotAttackStartCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    Unit* pTarget = GetSelectedUnit();
    if (!pTarget || (pTarget == pPlayer))
    {
        SendSysMessage(LANG_SELECT_CHAR_OR_CREATURE);
        SetSentErrorMessage(true);
        return false;
    }

    Group* pGroup = pPlayer->GetGroup();
    if (!pGroup)
    {
        SendSysMessage("You are not in a group.");
        SetSentErrorMessage(true);
        return false;
    }

    // Healers keep healing (they have no attack duty); everyone else leaves stay and attacks.
    std::string attackers;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        if (Player* pMember = itr->getSource())
        {
            if (pMember == pPlayer)
                continue;

            if (pMember->AI())
            {
                if (PartyBotAI* pAI = GetCommandedPartyBotAI(pMember))
                {
                    pAI->ReleaseCCMarkForAttackOrder(pTarget);
                    if (pAI->GetRole() != ROLE_HEALER && pMember->IsValidAttackTarget(pTarget))
                    {
                        pAI->OrderAttack(pTarget, true);
                        attackers += attackers.empty() ? pMember->GetName() : std::string(", ") + pMember->GetName();
                    }
                }
            }
        }
    }

    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Attack] %s: attack %s -> %s", pPlayer->GetName(), CombatBotBaseAI::GetLogName(pTarget).c_str(),
        attackers.empty() ? "nobody" : attackers.c_str());
    PSendSysMessage("All party bots are now attacking %s.", pTarget->GetName());
    return true;
}

void StopPartyBotAttackHelper(PartyBotAI* pAI, Player* pBot)
{
    pAI->ClearOrderedTarget();
    pBot->AttackStop(true);
    pBot->InterruptNonMeleeSpells(false);
    if (!pBot->IsStopped())
        pBot->StopMoving();
    if (pBot->GetMotionMaster()->GetCurrentMovementGeneratorType() == CHASE_MOTION_TYPE)
        pBot->GetMotionMaster()->Clear();
    if (pAI->m_updateTimer.GetExpiry() < 3000)
        pAI->m_updateTimer.Reset(3000);
}

bool ChatHandler::HandlePartyBotAttackStopCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    Unit* pTarget = GetSelectedUnit();
    if (!pTarget || (pTarget == pPlayer))
    {
        SendSysMessage(LANG_SELECT_CHAR_OR_CREATURE);
        SetSentErrorMessage(true);
        return false;
    }

    Group* pGroup = pPlayer->GetGroup();
    if (!pGroup)
    {
        SendSysMessage("You are not in a group.");
        SetSentErrorMessage(true);
        return false;
    }

    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        if (Player* pMember = itr->getSource())
        {
            if (pMember == pPlayer)
                continue;

            if (pMember->AI())
            {
                if (PartyBotAI* pAI = GetCommandedPartyBotAI(pMember))
                {
                    if (pMember->GetVictim() == pTarget)
                        StopPartyBotAttackHelper(pAI, pMember);
                }
            }
        }
    }

    PSendSysMessage("All party bots have stopped attacking %s.", pTarget->GetName());
    return true;
}

// .partybot aoe auto|on|off [all]: area spells of damage dealers. auto (default): packs of
// PartyBot.AutoAoE.MinTargets+ and never near crowd control; on: forced for one fight (any pack,
// also near crowd control; ends on fight over, attack, pull, aoe auto/off); off: none.
// A selected bot wins over "all".
bool ChatHandler::HandlePartyBotAoECommand(char* args)
{
    char* arg1 = ExtractArg(&args);
    char* arg2 = ExtractArg(&args);
    PartyBotAoEMode mode;
    if (arg1 && strcmp(arg1, "auto") == 0)
        mode = PB_AOE_AUTO;
    else if (arg1 && strcmp(arg1, "on") == 0)
        mode = PB_AOE_FORCED;
    else if (arg1 && strcmp(arg1, "off") == 0)
        mode = PB_AOE_OFF;
    else
    {
        SendSysMessage("Usage: .partybot aoe auto|on|off [all]");
        SetSentErrorMessage(true);
        return false;
    }

    Player* pPlayer = GetSession()->GetPlayer();
    Player* pTarget = GetSelectedPlayer();
    if (pTarget && pTarget != pPlayer && dynamic_cast<PartyBotAI*>(pTarget->AI()))
    {
        GetCommandedPartyBotAI(pTarget)->SetAoEMode(mode, "command");
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[AoE] %s: aoe %s -> %s", pPlayer->GetName(), arg1, CombatBotBaseAI::GetLogName(pTarget).c_str());
        PSendSysMessage("%s: aoe %s.", pTarget->GetName(), arg1);
        return true;
    }

    if (!arg2 || strcmp(arg2, "all") != 0)
    {
        SendSysMessage("Select a party bot or add 'all'.");
        SetSentErrorMessage(true);
        return false;
    }

    Group* pGroup = pPlayer->GetGroup();
    if (!pGroup)
    {
        SendSysMessage("You are not in a group.");
        SetSentErrorMessage(true);
        return false;
    }

    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        if (Player* pMember = itr->getSource())
            if (pMember != pPlayer && dynamic_cast<PartyBotAI*>(pMember->AI()))
                GetCommandedPartyBotAI(pMember)->SetAoEMode(mode, "command");

    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[AoE] %s: aoe %s -> all bots", pPlayer->GetName(), arg1);
    PSendSysMessage("All party bots: aoe %s.", arg1);
    return true;
}

bool ChatHandler::HandlePartyBotStartCastingCommand(char * args)
{
    return HandlePartyBotToggleCastingCommand(true);
}

bool ChatHandler::HandlePartyBotStopCastingCommand(char * args)
{
    return HandlePartyBotToggleCastingCommand(false);
}

bool ChatHandler::HandlePartyBotToggleCastingCommand(bool allowCasting)
{
    Player* pPlayer = GetSession()->GetPlayer();
    Player* pTarget = GetSelectedPlayer();

    if (pTarget && (pTarget != pPlayer))
    {
        if (pTarget->AI())
        {
            if (PartyBotAI* pAI = GetCommandedPartyBotAI(pTarget))
            {
                if (allowCasting)
                {
                    pAI->m_preventCasting = false;
                    PSendSysMessage("%s will be allowed to cast spells.", pTarget->GetName());
                }
                else
                {
                    pAI->m_preventCasting = true;
                    pTarget->InterruptNonMeleeSpells(false);
                    PSendSysMessage("%s will no longer cast spells.", pTarget->GetName());
                }
                return true;
            }
        }
        SendSysMessage("Target is not a party bot.");
        SetSentErrorMessage(true);
        return false;
    }

    Group* pGroup = pPlayer->GetGroup();
    if (!pGroup)
    {
        SendSysMessage("You are not in a group.");
        SetSentErrorMessage(true);
        return false;
    }

    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        if (Player* pMember = itr->getSource())
        {
            if (pMember == pPlayer)
                continue;

            if (pMember->AI())
            {
                if (PartyBotAI* pAI = GetCommandedPartyBotAI(pMember))
                {
                    if (allowCasting)
                    {
                        pAI->m_preventCasting = false;
                    }
                    else
                    {
                        pAI->m_preventCasting = true;
                        pMember->InterruptNonMeleeSpells(false);
                    }
                }
            }
        }
    }

    if (allowCasting)
        SendSysMessage("All bots are now allowed to cast spells again.");
    else
        SendSysMessage("All bots are now forbidden from casting spells.");

    return true;
}

static std::map<std::string, RaidTargetIcon> raidTargetIcons =
{
    { "star",     RAID_TARGET_ICON_STAR     },
    { "circle",   RAID_TARGET_ICON_CIRCLE   },
    { "diamond",  RAID_TARGET_ICON_DIAMOND  },
    { "triangle", RAID_TARGET_ICON_TRIANGLE },
    { "moon",     RAID_TARGET_ICON_MOON     },
    { "square",   RAID_TARGET_ICON_SQUARE   },
    { "cross",    RAID_TARGET_ICON_CROSS    },
    { "skull",    RAID_TARGET_ICON_SKULL    },
};

bool ChatHandler::HandlePartyBotControlMarkCommand(char* args)
{
    std::string mark = args;
    auto itrMark = raidTargetIcons.find(mark);
    if (itrMark == raidTargetIcons.end())
    {
        SendSysMessage("Unknown target mark. Valid names are: star, circle, diamond, triangle, moon, square, cross, skull");
        SetSentErrorMessage(true);
        return false;
    }

    Player* pPlayer = GetSession()->GetPlayer();
    Player* pTarget = GetSelectedPlayer();

    if (pTarget && (pTarget != pPlayer))
    {
        if (pTarget->AI())
        {
            if (PartyBotAI* pAI = GetCommandedPartyBotAI(pTarget))
            {
                PSendSysMessage("%s will crowd control %s.", pTarget->GetName(), args);
                // A manual mark replaces an automatic one; the other automatic marks are redone
                // around it (a bot that had this mark automatically takes a spare one).
                if (pAI->m_ccMarksAuto)
                    pAI->m_marksToCC.clear();
                pAI->m_ccMarksAuto = false;
                pAI->m_marksToCC.push_back(itrMark->second);
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Mark] %s: ccmark %s -> %s (no bot attacks it unless ordered)",
                    pPlayer->GetName(), args, CombatBotBaseAI::GetLogName(pTarget).c_str());
                PartyBotAI::AssignCCMarks(pPlayer, false, "ccmark");
                return true;
            }
        }
        SendSysMessage("Target is not a party bot.");
        SetSentErrorMessage(true);
        return false;
    }

    Group* pGroup = pPlayer->GetGroup();
    if (!pGroup)
    {
        SendSysMessage("You are not in a group.");
        SetSentErrorMessage(true);
        return false;
    }

    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        if (Player* pMember = itr->getSource())
        {
            if (pMember == pPlayer)
                continue;

            if (pMember->AI())
            {
                if (PartyBotAI* pAI = GetCommandedPartyBotAI(pMember))
                {
                    if (pAI->m_ccMarksAuto)
                        pAI->m_marksToCC.clear();
                    pAI->m_ccMarksAuto = false;
                    pAI->m_marksToCC.push_back(itrMark->second);
                }
            }
        }
    }

    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Mark] %s: ccmark %s -> all bots (no bot attacks it unless ordered)",
        pPlayer->GetName(), args);
    PSendSysMessage("All party bots will crowd control %s.", args);
    return true;
}

bool ChatHandler::HandlePartyBotFocusMarkCommand(char* args)
{
    std::string mark = args;
    auto itrMark = raidTargetIcons.find(mark);
    if (itrMark == raidTargetIcons.end())
    {
        SendSysMessage("Unknown target mark. Valid names are: star, circle, diamond, triangle, moon, square, cross, skull");
        SetSentErrorMessage(true);
        return false;
    }

    Player* pPlayer = GetSession()->GetPlayer();
    Player* pTarget = GetSelectedPlayer();

    if (pTarget && (pTarget != pPlayer))
    {
        if (pTarget->AI())
        {
            if (PartyBotAI* pAI = GetCommandedPartyBotAI(pTarget))
            {
                if (std::find(pAI->m_marksToFocus.begin(), pAI->m_marksToFocus.end(), itrMark->second) != pAI->m_marksToFocus.end())
                {
                    PSendSysMessage("%s already have focus %s.", pTarget->GetName(), args);
                    return false;
                }

                PSendSysMessage("%s will focus %s.", pTarget->GetName(), args);
                pAI->m_marksToFocus.push_back(itrMark->second);
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Mark] %s: focusmark %s -> %s", pPlayer->GetName(), args,
                    CombatBotBaseAI::GetLogName(pTarget).c_str());
                return true;
            }
        }
        SendSysMessage("Target is not a party bot.");
        SetSentErrorMessage(true);
        return false;
    }

    Group* pGroup = pPlayer->GetGroup();
    if (!pGroup)
    {
        SendSysMessage("You are not in a group.");
        SetSentErrorMessage(true);
        return false;
    }

    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        if (Player* pMember = itr->getSource())
        {
            if (pMember == pPlayer)
                continue;

            if (pMember->AI())
            {
                if (PartyBotAI* pAI = GetCommandedPartyBotAI(pMember))
                {
                    if (std::find(pAI->m_marksToFocus.begin(), pAI->m_marksToFocus.end(), itrMark->second) != pAI->m_marksToFocus.end())
                    {
                        // Already have focus mark
                        continue;
                    }
                    pAI->m_marksToFocus.push_back(itrMark->second);
                }
            }
        }
    }

    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Mark] %s: focusmark %s -> all bots", pPlayer->GetName(), args);
    PSendSysMessage("All party bots will focus %s.", args);
    return true;
}

bool ChatHandler::HandlePartyBotClearMarksCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    Player* pTarget = GetSelectedPlayer();

    if (pTarget && (pTarget != pPlayer))
    {
        if (pTarget->AI())
        {
            if (PartyBotAI* pAI = GetCommandedPartyBotAI(pTarget))
            {
                PSendSysMessage("All mark assignments cleared for %s.", pTarget->GetName());
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Mark] %s: clearmarks -> %s", pPlayer->GetName(), CombatBotBaseAI::GetLogName(pTarget).c_str());
                pAI->m_marksToCC.clear();
                pAI->m_ccMarksAuto = false;
                pAI->m_releasedCC.clear();
                pAI->m_marksToFocus.clear();
                return true;
            }
        }
        SendSysMessage("Target is not a party bot.");
        SetSentErrorMessage(true);
        return false;
    }

    Group* pGroup = pPlayer->GetGroup();
    if (!pGroup)
    {
        SendSysMessage("You are not in a group.");
        SetSentErrorMessage(true);
        return false;
    }

    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        if (Player* pMember = itr->getSource())
        {
            if (pMember == pPlayer)
                continue;

            if (pMember->AI())
            {
                if (PartyBotAI* pAI = GetCommandedPartyBotAI(pMember))
                {
                    pAI->m_marksToCC.clear();
                    pAI->m_ccMarksAuto = false;
                    pAI->m_releasedCC.clear();
                    pAI->m_marksToFocus.clear();
                }
            }
        }
    }

    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Mark] %s: clearmarks -> all bots", pPlayer->GetName());
    SendSysMessage("Mark assignments cleared for all bots.");
    return true;
}

// .partybot mark: hand out all CC marks fresh (one fixed mark per CC-capable bot; manual ccmark
// assignments are dropped). Focus marks are not touched (the skull is always a focus mark).
bool ChatHandler::HandlePartyBotMarkCommand(char* /*args*/)
{
    Player* pPlayer = GetSession()->GetPlayer();
    if (!pPlayer->GetGroup())
    {
        SendSysMessage("You are not in a group.");
        SetSentErrorMessage(true);
        return false;
    }

    PartyBotAI::AssignCCMarks(pPlayer, true, "mark command");
    SendSysMessage("CC marks handed out again (see party chat).");
    return true;
}

bool HandlePartyBotUseGObjectHelper(Player* pTarget, GameObject* pGo)
{
    if (pTarget->AI())
    {
        if (PartyBotAI* pAI = GetCommandedPartyBotAI(pTarget))
        {
            if (pTarget->IsWithinDist(pGo, INTERACTION_DISTANCE))
            {
                pGo->Use(pTarget);
                return true;
            }
        }
    }

    return false;
}

bool ChatHandler::HandlePartyBotUseGObjectCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    Player* pTarget = GetSelectedPlayer();

    GameObject* pGo = getSelectedGameObject();
    if (!pGo)
    {
        SendSysMessage(LANG_COMMAND_NOGAMEOBJECTFOUND);
        return false;
    }

    bool ok = false;

    if (pTarget && pTarget != pPlayer)
    {
        if (ok = HandlePartyBotUseGObjectHelper(pTarget, pGo))
            PSendSysMessage("%s has used the object.", pTarget->GetName());
        else
            PSendSysMessage("%s is not in range or is not a party bot.", pTarget->GetName());
        return ok;
    }
    else if (Group* pGroup = pPlayer->GetGroup())
    {
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        {
            if (Player* pMember = itr->getSource())
                ok = HandlePartyBotUseGObjectHelper(pMember, pGo) || ok;
        }

        if (ok)
            SendSysMessage("All party bots in range have used the object.");
        else
            SendSysMessage("There are no party bots in range of the object.");
        return ok;
    }

    SendSysMessage("You are not in a group.");
    SetSentErrorMessage(true);
    return false;
}

// 25: .partybot orb (test): the selected bot walks to Razorgore's Orb of Domination, takes control of him,
// breaks the nearest egg and holds him until the control ends (log [Orb]).
bool ChatHandler::HandlePartyBotOrbCommand(char* /*args*/)
{
    // A selected bot, else the group's tank bot with the lowest slot (mt, else ot1 when you hold mt yourself).
    Player* pLeader = GetSession()->GetPlayer();
    Player* pTarget = GetSelectedPlayer();
    if (pTarget && (pTarget == pLeader || !GetCommandedPartyBotAI(pTarget)))
        pTarget = nullptr;
    if (!pTarget && pLeader->GetGroup())
    {
        PartyBotTankSlotMap slots;
        PartyBotAI::ResolveTankSlots(pLeader->GetGroup(), slots);
        uint8 bestSlot = PB_TANK_SLOT_MAX;
        for (GroupReference* itr = pLeader->GetGroup()->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (pMember != pLeader && GetCommandedPartyBotAI(pMember))
                {
                    uint8 const slot = PartyBotAI::GetSlotOf(slots, pMember);
                    if (slot != PB_TANK_SLOT_NONE && slot < bestSlot)
                    {
                        bestSlot = slot;
                        pTarget = pMember;
                    }
                }
    }
    PartyBotAI* pAI = pTarget ? GetCommandedPartyBotAI(pTarget) : nullptr;
    if (!pAI)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: orb pull refused: no tank bot", pLeader->GetName());
        SendSysMessage("No tank bot: add a tank bot, or select the bot that should take the orb.");
        SetSentErrorMessage(true);
        return false;
    }
    if (pAI->IsOrbJobActive())
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: orb pull refused: %s is already on the orb job", pLeader->GetName(),
            pTarget->GetName());
        PSendSysMessage("%s is already on the orb job.", pTarget->GetName());
        SetSentErrorMessage(true);
        return false;
    }
    GameObject* pOrb = pTarget->FindNearestGameObject(177808, 150.0f); // Orb of Domination
    if (!pOrb || !pOrb->isSpawned())
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: orb pull refused: %s is more than 150 yd from the orb", pLeader->GetName(),
            pTarget->GetName());
        PSendSysMessage("%s: no Orb of Domination within 150 yards (Razorgore's room, boss not dead).", pTarget->GetName());
        SetSentErrorMessage(true);
        return false;
    }
    // User 2026-11-30 (Razorgore raid wait): the orb tank leaves its wait spot; its held spot is spot mt again (as before the wait spot),
    // so it never walks back to the entrance after the orb control. The orb job steers it to the orb first.
    if (PartyBotAI::GetBossHomeSpots(pLeader->GetObjectGuid()))
        pAI->GoToRoleSpot();
    pAI->StartOrbJob(pOrb->GetObjectGuid());

    // The pull: every other bot except healers attacks the orb guards (Grethok the Controller first: he mind
    // controls); after him they take the guards that fight them as usual.
    // Kill order: Grethok the Controller (12557) first, then the Blackwing Guardsmen (14456).
    std::vector<ObjectGuid> guards;
    for (uint32 const entry : { 12557u, 14456u })
    {
        std::list<Creature*> found;
        pOrb->GetCreatureListWithEntryInGrid(found, entry, 40.0f);
        for (Creature* pFound : found)
            if (pFound->IsAlive())
                guards.push_back(pFound->GetObjectGuid());
    }
    Creature* pGuard = guards.empty() ? nullptr : pLeader->GetMap()->GetCreature(guards.front());
    std::string attackers;
    if (pGuard && pLeader->GetGroup())
        for (GroupReference* itr = pLeader->GetGroup()->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (pMember != pLeader && pMember != pTarget)
                    if (PartyBotAI* pMemberAI = GetCommandedPartyBotAI(pMember))
                    {
                        // 25: with home spots (profile "spots home") every bot gets its spot first; it is held
                        // only while nothing is fought.
                        if (PartyBotAI::GetBossHomeSpots(pLeader->GetObjectGuid()))
                            pMemberAI->GoToRoleSpot();
                        if (pMemberAI->GetRole() != ROLE_HEALER && pMember->IsValidAttackTarget(pGuard))
                        {
                            pMemberAI->SetPullTargets(guards);
                            pMemberAI->OrderAttack(pGuard, true);
                            attackers += (attackers.empty() ? "" : ", ") + std::string(pMember->GetName());
                        }
                    }
    PSendSysMessage("%s goes to the Orb of Domination; %s.", pTarget->GetName(),
        !pGuard ? "no orb guards alive" : attackers.empty() ? "no bot attacks the guards" : "the raid attacks the orb guards");
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: orb job for %s; %s %s: %s", pLeader->GetName(), pTarget->GetName(),
        pGuard ? "attack on" : "no orb guard alive", pGuard ? pGuard->GetName() : "", attackers.c_str());
    return true;
}

bool HandlePartyBotPauseApplyHelper(Player* pTarget, uint32 duration)
{
    if (pTarget->AI())
    {
        if (PartyBotAI* pAI = GetCommandedPartyBotAI(pTarget))
        {
            pAI->m_updateTimer.Reset(duration);

            if (duration)
            {
                pTarget->StopMoving();
                pTarget->GetMotionMaster()->MoveIdle();
            }

            return true;
        }
    }

    return false;
}

bool ChatHandler::HandlePartyBotPauseHelper(char* args, bool pause)
{
    bool all = false;
    uint32 duration = 0;
    if (char* arg1 = ExtractArg(&args))
    {
        if (!(all = (strcmp(arg1, "all") == 0)) && pause)
            duration = atoi(arg1);

        if (char* arg2 = ExtractArg(&args))
        {
            if (!duration && pause)
                duration = atoi(arg2);
            else if (!all)
                all = strcmp(arg2, "all") == 0;
        }
    }

    if (pause && !duration)
        duration = 5 * MINUTE * IN_MILLISECONDS;

    // A selected party bot always wins over "all" (same rule as the movement orders).
    if (all)
        if (Player* pTarget = GetSelectedPlayer())
            if (pTarget != GetSession()->GetPlayer() && dynamic_cast<PartyBotAI*>(pTarget->AI()))
                all = false;

    if (all)
    {
        Player* pPlayer = GetSession()->GetPlayer();
        Group* pGroup = pPlayer->GetGroup();
        if (!pGroup)
        {
            SendSysMessage("You are not in a group.");
            SetSentErrorMessage(true);
            return false;
        }

        bool success = false;
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        {
            if (Player* pMember = itr->getSource())
            {
                if (pMember == pPlayer)
                    continue;

                if (HandlePartyBotPauseApplyHelper(pMember, duration))
                    success = true;
            }
        }

        if (success)
        {
            if (pause)
                PSendSysMessage("All party bots paused for %u seconds.", (duration / IN_MILLISECONDS));
            else
                SendSysMessage("All party bots unpaused.");
        }
        else
            SendSysMessage("No party bots in group.");
    }
    else
    {
        Player* pTarget = GetSelectedPlayer();
        if (!pTarget)
        {
            SendSysMessage(LANG_NO_CHAR_SELECTED);
            SetSentErrorMessage(true);
            return false;
        }

        if (HandlePartyBotPauseApplyHelper(pTarget, duration))
        {
            if (pause)
                PSendSysMessage("%s paused for %u seconds.", pTarget->GetName(), (duration / IN_MILLISECONDS));
            else
                PSendSysMessage("%s unpaused.", pTarget->GetName());
        }

        else
            SendSysMessage("Target is not a party bot.");
    }

    return true;
}

bool ChatHandler::HandlePartyBotPauseCommand(char* args)
{
    return HandlePartyBotPauseHelper(args, true);
}

bool ChatHandler::HandlePartyBotUnpauseCommand(char* args)
{
    return HandlePartyBotPauseHelper(args, false);
}

enum PartyBotMoveOrder : uint8
{
    PB_ORDER_STAY,
    PB_ORDER_FOLLOW,
    PB_ORDER_TOGGLE,
    PB_ORDER_COMESTAY,
};

static bool HandlePartyBotMoveOrderApplyHelper(Player* pTarget, Player const* pLeader, uint8 order, bool stacked)
{
    PartyBotAI* pAI = GetCommandedPartyBotAI(pTarget);
    if (!pAI)
        return false;

    switch (order)
    {
        case PB_ORDER_STAY:
            pAI->OrderStay();
            break;
        case PB_ORDER_FOLLOW:
            pAI->OrderFollow();
            break;
        case PB_ORDER_TOGGLE:
            pAI->OrderStackedFollow(stacked);
            break;
        case PB_ORDER_COMESTAY:
            pAI->OrderHoldSpot(pLeader->GetMapId(), pLeader->GetPositionX(), pLeader->GetPositionY(),
                pLeader->GetPositionZ());
            break;
    }

    return true;
}

bool ChatHandler::HandlePartyBotMoveOrderHelper(char* args, uint8 order)
{
    bool all = false;
    if (char* arg1 = ExtractArg(&args))
        all = strcmp(arg1, "all") == 0;

    Player* pPlayer = GetSession()->GetPlayer();
    std::vector<Player*> bots;

    // A selected party bot always wins over "all", so one macro serves both cases.
    Player* pTarget = GetSelectedPlayer();
    if (pTarget && pTarget != pPlayer && dynamic_cast<PartyBotAI*>(pTarget->AI()))
    {
        all = false;
        bots.push_back(pTarget);
    }
    else if (all)
    {
        Group* pGroup = pPlayer->GetGroup();
        if (!pGroup)
        {
            SendSysMessage("You are not in a group.");
            SetSentErrorMessage(true);
            return false;
        }

        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (pMember != pPlayer && dynamic_cast<PartyBotAI*>(pMember->AI()))
                    bots.push_back(pMember);

        if (bots.empty())
        {
            SendSysMessage("No party bots in group.");
            return true;
        }
    }
    else if (!pTarget)
    {
        SendSysMessage(LANG_NO_CHAR_SELECTED);
        SetSentErrorMessage(true);
        return false;
    }
    else
    {
        SendSysMessage("Target is not a party bot.");
        return true;
    }

    // Toggle: if any of the commanded bots is not stacked yet, stack them all; otherwise unstack.
    bool stacked = false;
    if (order == PB_ORDER_TOGGLE)
        for (Player* pBot : bots)
            if (!static_cast<PartyBotAI*>(pBot->AI())->IsStackedFollowing())
                stacked = true;

    for (Player* pBot : bots)
        HandlePartyBotMoveOrderApplyHelper(pBot, pPlayer, order, stacked);

    char const* result;
    switch (order)
    {
        case PB_ORDER_STAY:
            result = "holding position";
            break;
        case PB_ORDER_FOLLOW:
            result = "coming to you, then following";
            break;
        case PB_ORDER_COMESTAY:
            result = "coming to your position and staying there";
            break;
        default:
            result = stacked ? "following stacked (toggle on)" : "following loosely (toggle off)";
            break;
    }

    if (all)
        PSendSysMessage("All party bots %s.", result);
    else
        PSendSysMessage("%s %s.", bots.front()->GetName(), result);

    return true;
}

bool ChatHandler::HandlePartyBotStayCommand(char* args)
{
    return HandlePartyBotMoveOrderHelper(args, PB_ORDER_STAY);
}

bool ChatHandler::HandlePartyBotFollowCommand(char* args)
{
    return HandlePartyBotMoveOrderHelper(args, PB_ORDER_FOLLOW);
}

bool ChatHandler::HandlePartyBotToggleCommand(char* args)
{
    return HandlePartyBotMoveOrderHelper(args, PB_ORDER_TOGGLE);
}

bool ChatHandler::HandlePartyBotComeStayCommand(char* args)
{
    return HandlePartyBotMoveOrderHelper(args, PB_ORDER_COMESTAY);
}

void PlayerBotMgr::SetThreatCap(uint8 stopPct, uint8 startPct)
{
    std::lock_guard<std::mutex> guard(m_moveHereLock);
    m_threatCapLoaded = true;
    m_threatCapStop = stopPct;
    m_threatCapStart = startPct;
    if (FILE* pFile = fopen("threatcap.txt", "w"))
    {
        fprintf(pFile, "%u %u\n", uint32(stopPct), uint32(startPct));
        fclose(pFile);
    }
}

bool PlayerBotMgr::GetThreatCap(uint8& stopPct, uint8& startPct)
{
    std::lock_guard<std::mutex> guard(m_moveHereLock);
    if (!m_threatCapLoaded)
    {
        m_threatCapLoaded = true;
        if (FILE* pFile = fopen("threatcap.txt", "r"))
        {
            int stop = 0, start = 0;
            if (fscanf(pFile, "%d %d", &stop, &start) == 2 && stop >= 10 && stop <= 150 && start >= 0 && start < stop)
            {
                m_threatCapStop = uint8(stop);
                m_threatCapStart = uint8(start);
            }
            fclose(pFile);
        }
    }
    if (!m_threatCapStop)
        return false;
    stopPct = m_threatCapStop;
    startPct = m_threatCapStart;
    return true;
}

// .partybot threatcap [stop% [start%]] | off: on bosses (rank 3) every damage-dealer bot of the leader
// stops attacking at stop% of the best off-tank's threat and starts again at start% (default 80 60).
// 22: with an active boss profile the setting goes into the profile (also "offtank": hold only while the
// boss is off a tank); without one into threatcap.txt (the default for fights without a profile).
bool ChatHandler::HandlePartyBotThreatCapCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    PartyBotBossProfile profile;
    bool const inProfile = PartyBotAI::GetActiveBossProfile(pPlayer->GetObjectGuid(), profile);
    std::string const word = args ? args : "";
    if (inProfile && (word.find("off") != std::string::npos))
    {
        bool const offTank = word.find("offtank") != std::string::npos;
        if (!PartyBotAI::SetActiveBossThreat(pPlayer->GetObjectGuid(), offTank ? PB_THREAT_OFFTANK : PB_THREAT_OFF, 0, 0))
        {
            SendSysMessage("Could not write the boss profile file.");
            SetSentErrorMessage(true);
            return false;
        }
        PSendSysMessage(offTank ? "Boss profile %s: threat offtank (damage dealers only hold while the boss is off a tank)." :
            "Boss profile %s: threat cap OFF.", profile.name.c_str());
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: threat %s in boss profile %s", pPlayer->GetName(), offTank ? "offtank" : "off",
            profile.name.c_str());
        return true;
    }
    if (word.find("offtank") != std::string::npos)
    {
        SendSysMessage("Threat offtank needs an active boss profile (.partybot boss).");
        SetSentErrorMessage(true);
        return false;
    }
    if (args && std::string(args).find("off") != std::string::npos)
    {
        sPlayerBotMgr.SetThreatCap(0, 0);
        SendSysMessage("Threat cap OFF: damage dealers attack freely.");
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: threat cap off", pPlayer->GetName());
        return true;
    }
    uint32 stop = 80, start = 60;
    if (args && *args)
    {
        if (!ExtractUInt32(&args, stop))
            stop = 0;
        if (!ExtractUInt32(&args, start))
            start = stop >= 20 ? stop - 20 : 0;
    }
    if (stop < 10 || stop > 150 || start >= stop)
    {
        SendSysMessage("Usage: .partybot threatcap [stop% [start%]] (default 80 60), .partybot threatcap off, or (boss profile) offtank");
        SetSentErrorMessage(true);
        return false;
    }
    if (inProfile)
    {
        if (!PartyBotAI::SetActiveBossThreat(pPlayer->GetObjectGuid(), PB_THREAT_CAP, uint8(stop), uint8(start)))
        {
            SendSysMessage("Could not write the boss profile file.");
            SetSentErrorMessage(true);
            return false;
        }
        PSendSysMessage("Boss profile %s: threat cap %u%% / %u%% (saved in the profile).", profile.name.c_str(), stop, start);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: threat cap %u%%/%u%% in boss profile %s", pPlayer->GetName(), stop, start,
            profile.name.c_str());
        return true;
    }
    sPlayerBotMgr.SetThreatCap(uint8(stop), uint8(start));
    PSendSysMessage("Threat cap ON (bosses only, stays on after restarts until .partybot threatcap off): damage dealers stop at %u%% of the best off-tank's threat, start again at %u%%, and hold while the boss is not on a tank.", stop, start);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: threat cap on, stop %u%%, start %u%%", pPlayer->GetName(), stop, start);
    return true;
}

// ---------------------------------------------------------------------------------------------
// 22 boss profiles (files: PartyBotAI). Activation: automatic when the leader comes near a living boss
// that has a profile on this map (same floor, profile radius), or .partybot boss [name]. Ends on the
// boss's death (bots follow again), .partybot boss off, another profile, or the leader leaving the map;
// every end puts the bots' own gear back. World thread only (commands and PlayerBotMgr::Update).
#define PB_BOSS_TICK 1000                   // ms between activation / death / opening checks
#define PB_BOSS_FLOOR_HEIGHT 10.0f          // boss this much above/below the leader = other floor
#define PB_BOSS_SPOT_SEARCH 300.0f          // 27: leader near a profile spot: the boss is looked for this far
#define PB_BOSS_GO_SWEEP_TIMEOUT 180000     // boss go: the sweep must be done within 3 min

struct BossProfileState
{
    std::string name;
    uint32 mapId = 0;
    uint32 entry = 0;
    ObjectGuid bossGuid;                    // the boss (empty = not seen yet: activated by name far away)
    PartyBotGearSwap gear = PB_GEAR_SWAP_NONE;
    std::set<ObjectGuid> gearDone;          // bots that got the gear swap in this activation
    bool goSweep = false;                   // boss go: waiting for the sweep, then the pull
    uint32 goStart = 0;
    bool fought = false;                    // 28: the boss fought in this activation (wipe detection)
    bool prepare = true;                    // 28 stage 2: phase Prepare (before the boss fights), else phase 1
    uint32 quietStart = 0;                  // 28: since when he and the group are out of combat after a fight (0 = no)
    uint8 pauseCall = 0;                    // 2026-11-18 plan line pausecall: 0 = not yet, 1 = DPS paused, 2 = done (this try)
    uint32 pauseCallStart = 0;
    std::set<std::pair<ObjectGuid, uint32>> pauseCallAuras; // call auras already on members when the pause began
    std::set<ObjectGuid> pauseCallAdds;     // call adds already up when the pause began
    uint32 pauseCallBroken = 0;             // broken hunter ranged weapons when the pause began
    // 2026-11-19 Twin Emperors (plan line twins): boss go waits for the buffs, then pulls; fight report.
    uint32 twinsBuffStart = 0;              // boss go: waiting for Shadow Protection / Demon Armor since (0 = no)
    uint32 twinsFightStart = 0;             // the emperors fight since (0 = not fighting)
    int8 twinsMeleeSide = -1;               // side of Vek'nilash last seen (a change = teleport)
    uint32 twinsTeleports = 0;
    uint32 twinsTeleportMs = 0;             // last teleport
    bool twinsTakeover = true;              // a warlock tank has Vek'lor since the last teleport
    std::string twinsHolder;                // the warrior Vek'lor attacked after the last teleport
    float twinsHolderMinHp = 100.0f;        // its lowest health until the takeover
    float twinsWorstHp = 100.0f;            // lowest of the whole fight
    uint32 twinsTakeoverSum = 0, twinsTakeoverMax = 0, twinsTakeoverCount = 0, twinsNoTakeover = 0;
    bool twinsNear = false;                 // emperors within Heal Brother range now
    uint32 twinsNearCount = 0;
    std::set<ObjectGuid> twinsDead;
};
static std::map<ObjectGuid, BossProfileState> s_bossStates;   // leader -> active profile
#define PB_WIPE_QUIET_MS 5000               // 28: boss and group this long out of combat after a fight = wipe/reset

// ---------------------------------------------------------------------------------------------
// 28 Boss Planner spot markers (.partybot plan show): a temporary summoned creature on every saved spot of a
// plan (one per spread point). Never written to the DB (temporary summons are not saved); gone on show
// again, panel Panic does not touch them; gone when the leader logs out, leaves the map/instance, or after
// PB_MARKER_LIFETIME; a server restart has none. Friendly, cannot attack or be attacked: bots never target
// them (hostile checks); creatures block neither movement nor line of sight. Selecting one names its spot.
#define PB_MARKER_ENTRY 13619               // "Gizlock's Dummy": faction 35 (friendly), no AI; only its model is used
#define PB_MARKER_LIFETIME (60 * MINUTE * IN_MILLISECONDS)

struct PlanMarkers
{
    uint32 mapId = 0;
    uint32 instanceId = 0;
    std::string plan;
    std::vector<std::pair<ObjectGuid, std::string>> markers; // creature, spot text
    ObjectGuid lastNamed;                                    // marker whose name was said last
};
static std::map<ObjectGuid, PlanMarkers> s_planMarkers;      // leader -> shown markers

static void RemovePlanMarkers(ObjectGuid leaderGuid)
{
    auto const itr = s_planMarkers.find(leaderGuid);
    if (itr == s_planMarkers.end())
        return;
    if (Map* pMap = sMapMgr.FindMap(itr->second.mapId, itr->second.instanceId))
        for (auto const& marker : itr->second.markers)
            if (Creature* pMarker = pMap->GetCreature(marker.first))
                pMarker->DespawnOrUnsummon();
    s_planMarkers.erase(itr);
}

// Number of markers placed for the plan's saved spots (the leader's map).
static uint32 ShowPlanMarkers(Player* pLeader, std::string const& plan)
{
    RemovePlanMarkers(pLeader->GetObjectGuid());
    PlanMarkers& shown = s_planMarkers[pLeader->GetObjectGuid()];
    shown.mapId = pLeader->GetMapId();
    shown.instanceId = pLeader->GetInstanceId();
    shown.plan = plan;
    auto place = [&](float x, float y, float z, std::string const& text)
    {
        Creature* pMarker = pLeader->GetMap()->SummonCreature(PB_MARKER_ENTRY, x, y, z, 0.0f, TEMPSUMMON_TIMED_DESPAWN, PB_MARKER_LIFETIME);
        if (!pMarker)
            return;
        pMarker->SetFactionTemplateId(35);
        pMarker->SetFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_IMMUNE_TO_PLAYER | UNIT_FLAG_IMMUNE_TO_NPC | UNIT_FLAG_PACIFIED);
        shown.markers.emplace_back(pMarker->GetObjectGuid(), text);
    };
    std::set<std::string> groupsDone; // spots of one spread group share their points
    for (PartyBotSpot const& spot : PartyBotAI::GetPlanSpots(pLeader->GetObjectGuid(), pLeader->GetMapId(), plan))
    {
        if (spot.style != PB_SPOT_SPREAD)
        {
            place(spot.x, spot.y, spot.z, "spot " + spot.name + (spot.style == PB_SPOT_CLOSE ? " (bots stand around it)" : ""));
            continue;
        }
        if (!groupsDone.insert(spot.group).second)
            continue;
        for (size_t i = 0; i < spot.points.size(); ++i)
            place(spot.points[i].x, spot.points[i].y, spot.points[i].z, "spread " + spot.group + " point " + std::to_string(i + 1) +
                " of " + std::to_string(spot.points.size()));
    }
    uint32 const count = uint32(shown.markers.size());
    if (!count)
        s_planMarkers.erase(pLeader->GetObjectGuid());
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Planner] %s: %u spot marker(s) shown for plan %s", pLeader->GetName(), count, plan.c_str());
    return count;
}

static void UpdatePlanQuickSaves(); // 28 stage 2 (Boss Planner section)

// World tick: markers end with the leader (logout, other map or instance); a selected marker names its spot.
static void UpdatePlanMarkers()
{
    for (auto itr = s_planMarkers.begin(); itr != s_planMarkers.end();)
    {
        ObjectGuid const leaderGuid = itr->first;
        PlanMarkers& shown = itr->second;
        ++itr; // RemovePlanMarkers erases the entry
        Player* pLeader = ObjectAccessor::FindPlayer(leaderGuid);
        if (!pLeader || !pLeader->IsInWorld() || pLeader->GetMapId() != shown.mapId || pLeader->GetInstanceId() != shown.instanceId)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Planner] spot markers of plan %s removed (leader logged out or left the map)",
                shown.plan.c_str());
            RemovePlanMarkers(leaderGuid);
            continue;
        }
        ObjectGuid const selected = pLeader->GetSelectionGuid();
        auto const marker = std::find_if(shown.markers.begin(), shown.markers.end(),
            [&selected](std::pair<ObjectGuid, std::string> const& m) { return m.first == selected; });
        if (marker == shown.markers.end())
            shown.lastNamed.Clear();
        else if (shown.lastNamed != selected)
        {
            shown.lastNamed = selected;
            ChatHandler(pLeader).PSendSysMessage("Marker: %s (plan %s).", marker->second.c_str(), shown.plan.c_str());
        }
    }
}
// ---------------------------------------------------------------------------------------------
// 2026-11-22 (user: visual spot system, "Fix 2: in-game markers"): suggested save points of a plan, read from
// bosses/<map>_<plan>.mapinfo (lines "suggest <planspot> x y z <text>", in walk order; the same file draws the room PNGs,
// tools/roommap.py). B-Teleport (step or button) shows one marker per point when the leader stands in the plan's map: Gizlock's
// Dummy (friendly, no AI, immune: bots never target it), level = its number, red glow (20370, dummy aura). Selecting one names
// its number and button. Saving that spot removes it; Spots green, B-Back, leaving the map or logging out remove all. Visual
// only: no bot reads these markers, no fight rule looks at them. The user still saves every spot himself.
static std::string ToLowerText(std::string text); // below
#define PB_SUGGEST_GLOW 20370                // "Tag: Red Glow": dummy aura, visual only
#define PB_SUGGEST_FOLDER "bosses"           // same folder as the plan files (PB_BOSS_FOLDER)
struct SuggestMarker
{
    ObjectGuid guid;
    std::string spot;                        // plan spot it suggests (anchor_middle)
    std::string text;                        // what selecting it says
};
struct SuggestMarkers
{
    uint32 mapId = 0;
    uint32 instanceId = 0;
    std::string plan;
    bool pending = true;                     // placed once the leader stands in the map (B-Teleport may change maps first)
    std::vector<SuggestMarker> markers;
    ObjectGuid lastNamed;
};
static std::map<ObjectGuid, SuggestMarkers> s_suggestMarkers; // leader -> suggested save points shown

static void RemoveSuggestMarkers(ObjectGuid leaderGuid, char const* why)
{
    auto const itr = s_suggestMarkers.find(leaderGuid);
    if (itr == s_suggestMarkers.end())
        return;
    uint32 removed = 0;
    if (Map* pMap = sMapMgr.FindMap(itr->second.mapId, itr->second.instanceId))
        for (SuggestMarker const& marker : itr->second.markers)
            if (Creature* pMarker = pMap->GetCreature(marker.guid))
            {
                pMarker->DespawnOrUnsummon();
                ++removed;
            }
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Planner] suggested save markers of plan %s removed (%u, %s)", itr->second.plan.c_str(),
        removed, why);
    s_suggestMarkers.erase(itr);
}

// B-Teleport: the plan's suggested points are shown once the leader is in the map (world tick).
static void RequestSuggestMarkers(Player* pLeader, uint32 mapId, std::string const& planName)
{
    RemoveSuggestMarkers(pLeader->GetObjectGuid(), "shown again");
    std::ifstream file(std::string(PB_SUGGEST_FOLDER) + "/" + std::to_string(mapId) + "_" + planName + ".mapinfo");
    if (!file)
        return; // no suggested points for this plan
    SuggestMarkers& shown = s_suggestMarkers[pLeader->GetObjectGuid()];
    shown.mapId = mapId;
    shown.plan = planName;
    shown.pending = true;
}

static void PlaceSuggestMarkers(Player* pLeader, SuggestMarkers& shown)
{
    shown.pending = false;
    shown.instanceId = pLeader->GetInstanceId();
    std::ifstream file(std::string(PB_SUGGEST_FOLDER) + "/" + std::to_string(shown.mapId) + "_" + shown.plan + ".mapinfo");
    std::vector<std::pair<std::string, std::string>> points; // spot, rest of line
    std::vector<std::vector<float>> where;
    for (std::string line; std::getline(file, line);)
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        std::istringstream in(line);
        std::string key, spot;
        float x = 0.0f, y = 0.0f, z = 0.0f;
        if (!(in >> key) || key != "suggest" || !(in >> spot >> x >> y >> z))
            continue;
        std::string text;
        std::getline(in, text);
        text.erase(0, text.find_first_not_of(' '));
        points.emplace_back(ToLowerText(spot), text);
        where.push_back({ x, y, z });
    }
    // The panel button of each spot (planspot <name> <style> <label>), e.g. anchor_center -> "Save MT spot".
    std::map<std::string, std::string> buttons;
    std::ifstream planFile(std::string(PB_SUGGEST_FOLDER) + "/" + std::to_string(shown.mapId) + "_" + shown.plan + ".txt");
    for (std::string line; std::getline(planFile, line);)
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        std::istringstream in(line);
        std::string key, spot, style, label;
        if (in >> key >> spot >> style && key == "planspot" && std::getline(in, label))
            buttons[ToLowerText(spot)] = label.substr(label.find_first_not_of(' ') == std::string::npos ? 0 : label.find_first_not_of(' '));
    }
    for (size_t i = 0; i < points.size(); ++i)
    {
        Creature* pMarker = pLeader->GetMap()->SummonCreature(PB_MARKER_ENTRY, where[i][0], where[i][1], where[i][2], 0.0f,
            TEMPSUMMON_TIMED_DESPAWN, PB_MARKER_LIFETIME);
        if (!pMarker)
            continue;
        pMarker->SetFactionTemplateId(35);
        pMarker->SetFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_IMMUNE_TO_PLAYER | UNIT_FLAG_IMMUNE_TO_NPC | UNIT_FLAG_PACIFIED);
        pMarker->SetUInt32Value(UNIT_FIELD_LEVEL, uint32(i + 1)); // its number (target frame)
        pMarker->AddAura(PB_SUGGEST_GLOW);
        char text[320];
        auto const button = buttons.find(points[i].first);
        std::string const press = button != buttons.end() ? button->second : "Save " + points[i].first;
        snprintf(text, sizeof(text), "%u of %u: stand on it and press %s. %s", uint32(i + 1), uint32(points.size()), press.c_str(),
            points[i].second.c_str());
        shown.markers.push_back({ pMarker->GetObjectGuid(), points[i].first, text });
    }
    ChatHandler(pLeader).PSendSysMessage("Boss Planner: %u suggested save point(s) marked (red glow, the number is the marker's level). "
        "Click one to see its button.", uint32(shown.markers.size()));
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Planner] %s: %u suggested save marker(s) shown for plan %s", pLeader->GetName(),
        uint32(shown.markers.size()), shown.plan.c_str());
}

// A spot saved: its suggested marker goes.
static void RemoveSuggestMarkerOf(ObjectGuid leaderGuid, std::string const& planName, std::string const& spot)
{
    auto const itr = s_suggestMarkers.find(leaderGuid);
    if (itr == s_suggestMarkers.end() || itr->second.plan != planName)
        return;
    Map* pMap = sMapMgr.FindMap(itr->second.mapId, itr->second.instanceId);
    auto& markers = itr->second.markers;
    for (auto marker = markers.begin(); marker != markers.end();)
    {
        if (marker->spot != spot)
        {
            ++marker;
            continue;
        }
        if (pMap)
            if (Creature* pMarker = pMap->GetCreature(marker->guid))
                pMarker->DespawnOrUnsummon();
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Planner] suggested save marker %s of plan %s removed (saved)", spot.c_str(), planName.c_str());
        marker = markers.erase(marker);
    }
    if (markers.empty() && !itr->second.pending)
        s_suggestMarkers.erase(itr);
}

// 2026-11-28: the suggested point of a plan spot (mapinfo "suggest <spot> x y z"); a group spot (ranged+healer) also takes the
// point of its first name. False: none.
static std::map<ObjectGuid, std::string> s_suggestTeleported; // leader -> "<plan>/<spot>" its last spot button teleported it to
static bool FindSuggestPoint(uint32 mapId, std::string const& planName, std::string const& spot, float& x, float& y, float& z)
{
    std::string const first = spot.substr(0, spot.find('+'));
    std::ifstream file(std::string(PB_SUGGEST_FOLDER) + "/" + std::to_string(mapId) + "_" + planName + ".mapinfo");
    for (std::string line; std::getline(file, line);)
    {
        std::istringstream in(line);
        std::string key, name;
        float px, py, pz;
        if (in >> key >> name >> px >> py >> pz && key == "suggest" && (ToLowerText(name) == spot || ToLowerText(name) == first))
        {
            x = px; y = py; z = pz;
            return true;
        }
    }
    return false;
}

// A plan button / step ran: B-Teleport shows the suggested points, B-Back removes them.
static void OnPlanButtonRun(Player* pLeader, uint32 mapId, std::string const& planName, std::string const& label)
{
    std::string const lower = ToLowerText(label);
    if (lower == "b-teleport")
        RequestSuggestMarkers(pLeader, mapId, planName);
    else if (lower == "b-back")
        RemoveSuggestMarkers(pLeader->GetObjectGuid(), "B-Back");
}

// World tick: placed when the leader is in the map; gone when he leaves it or logs out; a selected one names its number.
static void UpdateSuggestMarkers()
{
    for (auto itr = s_suggestMarkers.begin(); itr != s_suggestMarkers.end();)
    {
        ObjectGuid const leaderGuid = itr->first;
        SuggestMarkers& shown = itr->second;
        ++itr; // RemoveSuggestMarkers erases the entry
        Player* pLeader = ObjectAccessor::FindPlayer(leaderGuid);
        if (!pLeader)
        {
            RemoveSuggestMarkers(leaderGuid, "leader logged out");
            continue;
        }
        if (shown.pending)
        {
            if (pLeader->IsInWorld() && !pLeader->IsBeingTeleported() && pLeader->GetMapId() == shown.mapId)
                PlaceSuggestMarkers(pLeader, shown);
            continue;
        }
        if (!pLeader->IsInWorld() || pLeader->GetMapId() != shown.mapId || pLeader->GetInstanceId() != shown.instanceId)
        {
            if (!pLeader->IsBeingTeleported())
                RemoveSuggestMarkers(leaderGuid, "leader left the map");
            continue;
        }
        ObjectGuid const selected = pLeader->GetSelectionGuid();
        auto const marker = std::find_if(shown.markers.begin(), shown.markers.end(),
            [&selected](SuggestMarker const& m) { return m.guid == selected; });
        if (marker == shown.markers.end())
            shown.lastNamed.Clear();
        else if (shown.lastNamed != selected)
        {
            shown.lastNamed = selected;
            ChatHandler(pLeader).PSendSysMessage("Suggested point %s", marker->text.c_str());
        }
    }
}

static std::map<ObjectGuid, ObjectGuid> s_bossAutoOff;        // leader -> boss switched off by hand (no auto while near)
static uint32 s_bossTimer = 0;

static void BossMessage(Player* pLeader, std::string const& text)
{
    ChatHandler(pLeader).SendSysMessage(text.c_str());
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Profile] %s: %s", pLeader->GetName(), text.c_str());
}

static std::vector<std::pair<Player*, PartyBotAI*>> GetLeaderBots(Player* pLeader)
{
    std::vector<std::pair<Player*, PartyBotAI*>> bots;
    if (Group* pGroup = pLeader->GetGroup())
        for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
            if (Player* pMember = itr->getSource())
                if (PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI()))
                    if (pAI->GetLeaderGuid() == pLeader->GetObjectGuid())
                        bots.push_back({ pMember, pAI });
    return bots;
}

// ---------------------------------------------------------------------------------------------
// 2026-11-18 (user round 3: "I re-organize raid groups every raid/reset by hand. The server remembers which group each bot is
// in; after every re-invite every bot goes back; if I move a bot by hand that becomes the new layout. No new buttons."):
// raidlayout_<leader>.txt in the server folder: one line "<class number> <group 1-8>" per bot (priest3 2). Bots are new
// characters at every Add Raid; the class number (by creation order) names the same job each time. Saved when the leader
// moves a bot in the raid window (subgroup change/swap opcodes); restored PB_RAID_LAYOUT_QUIET_MS after the last bot joined
// the leader's raid (moves into a free slot, else a swap with a bot that is not where it belongs). Bots without a saved
// number stay where they are.
#define PB_RAID_LAYOUT_QUIET_MS 5000
static std::map<ObjectGuid, uint32> s_raidJoinMs;
// 2026-11-24 Ready (.partybot ready): when its boss reset ran (the boss respawns within a second; the plan stays on meanwhile).
static std::map<ObjectGuid, uint32> s_readyResetMs;
#define PB_READY_GRACE_MS 5000
// 2026-11-24 test 21:26:50 (Ready after Remove all: it added the roster and said "press again"; the second press 20 s later added the
// roster again, the user pressed B-Go with nothing set up): one press is enough. Missing bots added -> Ready waits for their joins and
// finishes by itself (the leader loop below); a press meanwhile adds nothing.
static std::map<ObjectGuid, uint32> s_readyPendingMs;
#define PB_READY_PENDING_MAX_MS 60000

static std::string RaidLayoutFile(Player const* pLeader)
{
    return std::string("raidlayout_") + pLeader->GetName() + ".txt";
}

void PlayerBotMgr::SaveRaidLayout(Player* pLeader)
{
    Group* pGroup = pLeader ? pLeader->GetGroup() : nullptr;
    if (!pGroup || !pGroup->isRaidGroup() || (pLeader->GetSession() && pLeader->GetSession()->GetBot()))
        return;
    std::vector<std::pair<Player*, PartyBotAI*>> const bots = GetLeaderBots(pLeader);
    if (bots.empty())
        return;
    std::ofstream file(RaidLayoutFile(pLeader), std::ios::trunc);
    if (!file)
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Raid] %s: raid layout NOT saved (cannot write %s)", pLeader->GetName(),
            RaidLayoutFile(pLeader).c_str());
        return;
    }
    for (auto const& bot : bots)
        file << bot.second->GetClassNumberName() << ' ' << uint32(pGroup->GetMemberGroup(bot.first->GetObjectGuid())) + 1 << '\n';
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Raid] %s: raid layout saved (%u bots, you moved one)", pLeader->GetName(), uint32(bots.size()));
}

void PlayerBotMgr::NoteRaidJoin(ObjectGuid leaderGuid)
{
    s_raidJoinMs[leaderGuid] = WorldTimer::getMSTime();
}

// Moves the leader's bots to the raid group want() names (-1 = stays): into a free slot, else a swap with a bot there that belongs
// elsewhere (never the leader or a bot already in place). passes > 1: again for the moves a full group blocked the first time.
static void MoveBotsToSubgroups(Player* pLeader, std::function<int(Player const*, PartyBotAI const*)> const& want, char const* what, uint32 passes)
{
    Group* pGroup = pLeader->GetGroup();
    if (!pGroup || !pGroup->isRaidGroup())
        return;
    std::vector<std::pair<Player*, PartyBotAI*>> const bots = GetLeaderBots(pLeader);
    uint32 moved = 0, stuck = 0;
    for (uint32 pass = 0; pass < passes; ++pass)
    {
        stuck = 0;
        for (auto const& bot : bots)
        {
            int const target = want(bot.first, bot.second);
            if (target < 0 || pGroup->GetMemberGroup(bot.first->GetObjectGuid()) == uint8(target))
                continue;
            if (pGroup->HasFreeSlotSubGroup(uint8(target)))
            {
                pGroup->ChangeMembersGroup(bot.first, uint8(target));
                ++moved;
                continue;
            }
            Player* pSwap = nullptr;
            for (auto const& other : bots)
                if (other.first != bot.first && pGroup->GetMemberGroup(other.first->GetObjectGuid()) == uint8(target) &&
                    want(other.first, other.second) != target)
                {
                    pSwap = other.first;
                    break;
                }
            if (pSwap)
            {
                pGroup->SwapMembersSubGroups(bot.first, pSwap);
                ++moved;
            }
            else
                ++stuck;
        }
        if (!stuck)
            break;
    }
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Raid] %s: %s: %u bot(s) moved%s", pLeader->GetName(), what, moved,
        stuck ? (", " + std::to_string(stuck) + " could not (their group is full of bots that belong there)").c_str() : "");
}

static void ApplyRaidLayout(Player* pLeader)
{
    Group* pGroup = pLeader->GetGroup();
    std::map<std::string, uint8> wanted;
    {
        std::lock_guard<std::mutex> lock(s_rosterGroupsMutex);
        auto const itr = s_rosterGroups.find(pLeader->GetObjectGuid());
        if (itr != s_rosterGroups.end())
            wanted = itr->second; // 34: the roster's own groups (raid_naxx.txt)
    }
    std::ifstream file(RaidLayoutFile(pLeader));
    if (!pGroup || !pGroup->isRaidGroup() || (!file && wanted.empty()))
        return;
    std::string number;
    uint32 sub = 0;
    if (wanted.empty())
        while (file >> number >> sub)
            if (sub >= 1 && sub <= MAX_RAID_SUBGROUPS)
                wanted[number] = uint8(sub - 1);
    // 45: the roster's "you group <n>": the leader first (into a free slot, else a swap with a bot there that belongs elsewhere).
    auto const you = wanted.find("you");
    if (you != wanted.end() && pGroup->GetMemberGroup(pLeader->GetObjectGuid()) != you->second)
    {
        Player* pSwap = nullptr;
        if (!pGroup->HasFreeSlotSubGroup(you->second))
            for (auto const& bot : GetLeaderBots(pLeader))
                if (pGroup->GetMemberGroup(bot.first->GetObjectGuid()) == you->second)
                {
                    auto const itr = wanted.find(bot.second->GetClassNumberName());
                    if (itr == wanted.end() || itr->second != you->second)
                    {
                        pSwap = bot.first;
                        break;
                    }
                }
        if (pGroup->HasFreeSlotSubGroup(you->second))
            pGroup->ChangeMembersGroup(pLeader, you->second);
        else if (pSwap)
            pGroup->SwapMembersSubGroups(pLeader, pSwap);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Raid] %s: roster puts you in group %u: %s", pLeader->GetName(), uint32(you->second) + 1,
            pGroup->GetMemberGroup(pLeader->GetObjectGuid()) == you->second ? (pSwap ? ("swapped with " + std::string(pSwap->GetName())).c_str() : "moved") :
            "NOT MOVED (group full of bots that belong there)");
    }
    MoveBotsToSubgroups(pLeader, [&wanted](Player const*, PartyBotAI const* pAI) -> int
    {
        auto const itr = wanted.find(pAI->GetClassNumberName());
        return itr == wanted.end() ? -1 : int(itr->second);
    }, "raid layout restored", 1);
}

static void UpdateRaidLayouts()
{
    uint32 const now = WorldTimer::getMSTime();
    for (auto itr = s_raidJoinMs.begin(); itr != s_raidJoinMs.end();)
    {
        if (WorldTimer::getMSTimeDiff(itr->second, now) < PB_RAID_LAYOUT_QUIET_MS)
        {
            ++itr;
            continue;
        }
        if (Player* pLeader = ObjectAccessor::FindPlayer(itr->first))
            ApplyRaidLayout(pLeader);
        itr = s_raidJoinMs.erase(itr);
    }
}

static Creature* FindProfileBoss(Player* pLeader, uint32 entry, float range)
{
    if (!entry || range <= 0.0f)
        return nullptr;
    Creature* pBoss = pLeader->FindNearestCreature(entry, range, true);
    // 39 C'Thun: the raid waits on the floor below his room (out of Eye Beam reach); the Eye is the plan's boss from there too.
    if (pBoss && entry != 15589 && std::fabs(pBoss->GetPositionZ() - pLeader->GetPositionZ()) > PB_BOSS_FLOOR_HEIGHT)
        return nullptr;
    return pBoss;
}

// 28 stage 2: the plan's phase for the panel (prepare / 1 / off).
static void SendPlanPhase(Player* pLeader, uint32 mapId, std::string const& name, char const* phase)
{
    ChatHandler(pLeader).SendSysMessage(("BP~phase~" + std::to_string(mapId) + "~" + name + "~" + phase).c_str());
}

// 28 stage 2 (setting "maintank"): auto = no manual main tank (first tank bot; you only without tank bots, bug 3);
// me = you; a bot name = that tank bot. Returns the text for the leader.
static std::string ApplyMainTank(Player* pLeader, std::string const& mainTank)
{
    Group* pGroup = pLeader->GetGroup();
    if (!pGroup)
        return "Main tank " + mainTank + ": you are not in a group.";
    if (mainTank == "auto")
    {
        PartyBotAI::ClearManualTankSlot(pGroup, PB_TANK_SLOT_MT);
        return "Main tank: automatic (first tank bot).";
    }
    if (mainTank == "me")
    {
        if (!CombatBotBaseAI::IsTankClass(pLeader->GetClass()))
            return "Main tank: you cannot tank (class), stays automatic.";
        PartyBotAI::ClearManualTankSlot(pGroup, PB_TANK_SLOT_MT);
        PartyBotAI::SetPlayerTankSlotChoice(pLeader->GetObjectGuid(), true, PB_TANK_SLOT_MT);
        return "Main tank: you.";
    }
    // 2026-11-18 21:2x (user, Nefarian try 11 item 2: "main tank for Nefarian = an Undead warrior tank"; the roster's names change
    // with every Add Raid): maintank undead = the first Undead tank bot (group order). It takes the MT slot; the old MT takes its
    // slot, so every other tank keeps its slot (Nefarian: its phase 1 side).
    bool const undead = mainTank == "undead";
    for (auto const& bot : GetLeaderBots(pLeader))
    {
        std::string name = bot.first->GetName();
        std::transform(name.begin(), name.end(), name.begin(), ::tolower);
        if (undead ? (bot.first->GetRace() != RACE_UNDEAD || bot.second->GetRole() != ROLE_TANK) : name != mainTank)
            continue;
        if (bot.second->GetRole() != ROLE_TANK)
            return "Main tank: " + std::string(bot.first->GetName()) + " is not a tank bot, stays automatic.";
        PartyBotTankSlotMap before;
        PartyBotAI::ResolveTankSlots(pGroup, before);
        auto const mine = before.find(bot.first->GetObjectGuid());
        uint8 const oldSlot = mine != before.end() ? mine->second : uint8(PB_TANK_SLOT_NONE);
        std::pair<Player*, PartyBotAI*> oldMt(nullptr, nullptr);
        if (undead)
            for (auto const& other : GetLeaderBots(pLeader))
                if (other.first != bot.first && before.count(other.first->GetObjectGuid()) &&
                    before.at(other.first->GetObjectGuid()) == PB_TANK_SLOT_MT)
                    oldMt = other;
        PartyBotAI::ClearManualTankSlot(pGroup, PB_TANK_SLOT_MT);
        bot.second->m_tankSlotManual = true;
        bot.second->m_tankSlotChoice = PB_TANK_SLOT_MT;
        std::string swap;
        if (oldMt.second && oldSlot != PB_TANK_SLOT_NONE && oldSlot != PB_TANK_SLOT_MT)
        {
            PartyBotAI::ClearManualTankSlot(pGroup, oldSlot);
            oldMt.second->m_tankSlotManual = true;
            oldMt.second->m_tankSlotChoice = oldSlot;
            swap = " " + std::string(oldMt.first->GetName()) + " takes its slot " + PartyBotAI::GetTankSlotName(oldSlot) + ".";
        }
        return "Main tank: " + std::string(bot.first->GetName()) + "." + swap;
    }
    if (undead)
        return "Main tank undead: no Undead tank bot in your raid, stays as it is.";
    return "Main tank: " + mainTank + " is not in your raid, stays as it is.";
}

// The state's boss creature, if it is still in the leader's map.
static Creature* GetStateBoss(Player* pLeader, BossProfileState const& state)
{
    if (state.bossGuid.IsEmpty() || pLeader->GetMapId() != state.mapId)
        return nullptr;
    return pLeader->GetMap()->GetCreature(state.bossGuid);
}

static char const* PullText(PartyBotBossProfile const& profile)
{
    static char text[768];
    std::string const otWait = profile.otWaitSeconds < 0 ? std::string("3 s or 1.5x threat") : std::to_string(profile.otWaitSeconds) + " s";
    // 27: healer wait, stack hiding and taunt swap shown with the pull.
    std::string extra;
    if (profile.pull == PB_BOSS_PULL_TANK && profile.healWaitSeconds > 0)
        extra += ", healers wait " + std::to_string(profile.healWaitSeconds) + " s";
    if (profile.hideAura)
        extra += ", hide at " + std::to_string(profile.hideStacks) + " stacks (healers " +
            (profile.hideHealerStacks ? std::to_string(profile.hideHealerStacks) : std::string("never")) + ") of spell " +
            std::to_string(profile.hideAura);
    if (profile.tranqAura)
        extra += ", Tranquilizing Shot on aura " + std::to_string(profile.tranqAura);
    if (!profile.swapSpells.empty())
    {
        extra += ", taunt swap after spell";
        for (uint32 spell : profile.swapSpells)
            extra += " " + std::to_string(spell);
        if (profile.swapEverySeconds)
            extra += " every " + std::to_string(profile.swapEverySeconds) + " s";
    }
    if (profile.tanksOnSpot)
        extra += ", tanks onspot";
    // 2026-11-17 Chromaggus lines.
    PartyBotPlanExtras const& ex = profile.extras;
    if (ex.leverEntry)
        extra += ", lever " + std::to_string(ex.leverEntry) + " (others wait hidden)";
    if (!ex.hideCastSpells.empty())
        extra += ", hide " + std::to_string(ex.hideCastAhead) + " s before breaths (first " + std::to_string(ex.hideCastFirst) +
            " s, every " + std::to_string(ex.hideCastEvery) + " s)";
    if (!ex.dispelOrder.empty())
        extra += ", dispel order " + std::to_string(ex.dispelOrder.front()) + " first";
    if (ex.lowHpPct)
        extra += ", healers on the tank below " + std::to_string(ex.lowHpPct) + "%";
    if (!ex.shimmer.empty())
        extra += std::string(", school switch ") + (ex.shimmerOn ? "on" : "off");
    if (profile.pull == PB_BOSS_PULL_TANK && profile.pullOnSpot)
        snprintf(text, sizeof(text), "tank onspot (all wait on their spots until the boss is on the MT on spot mt)%s", extra.c_str());
    else if (profile.pull == PB_BOSS_PULL_NONE)
        snprintf(text, sizeof(text), "none, off-tanks wait %s%s", otWait.c_str(), extra.c_str());
    else
        snprintf(text, sizeof(text), "%s, DPS wait %u s, off-tanks wait %s%s", profile.pull == PB_BOSS_PULL_TANK ? "tank" : "hostile",
            profile.pullSeconds, otWait.c_str(), extra.c_str());
    return text;
}

static std::string ThreatText(PartyBotBossProfile const& profile)
{
    if (profile.threat == PB_THREAT_CAP)
        return "cap " + std::to_string(profile.capStop) + "/" + std::to_string(profile.capStart) + "%" +
            (profile.capTopTank ? " of the top tank" : "");
    return profile.threat == PB_THREAT_OFFTANK ? "offtank" : "off";
}

static char const* GearText(PartyBotGearSwap gear)
{
    return GetGearSwapName(gear);
}

// Gear swap for the leader's living bots that did not get it in this activation yet.
static std::string ApplyProfileGear(Player* pLeader, BossProfileState& state)
{
    if (state.gear == PB_GEAR_SWAP_NONE)
        return "";
    bool const testFill = CombatBotBaseAI::GetDefaultGearLevel() >= 2;
    uint32 changed = 0, nothing = 0;
    std::string failed, dead;
    for (auto const& bot : GetLeaderBots(pLeader))
    {
        if (state.gearDone.count(bot.first->GetObjectGuid()))
            continue;
        // 2026-11-19 Twin Emperors (user: "warlock tanks wear gear sr"): sr only on the warlock seats.
        if (state.gear == PB_GEAR_SWAP_SR && (bot.first->GetClass() != CLASS_WARLOCK || !bot.second->m_twinsSlotSet))
            continue;
        if (!bot.first->IsAlive())
        {
            dead += (dead.empty() ? "" : ", ") + std::string(bot.first->GetName());
            continue;
        }
        bot.second->m_gearSwapFromProfile = true;
        std::string const result = bot.second->ApplyGearSwap(state.gear, testFill, CombatBotBaseAI::GetDefaultGearLevel());
        state.gearDone.insert(bot.first->GetObjectGuid());
        if (result == "ok")
            ++changed;
        else if (result == "nothing to put on")
            ++nothing;
        else
            failed += (failed.empty() ? "" : ", ") + std::string(bot.first->GetName());
    }
    std::string text = std::string("Gear ") + GearText(state.gear) + (testFill ? " (test gear level: missing pieces created)" : "") +
        ": " + std::to_string(changed) + " bot(s) changed, " + std::to_string(nothing) + " had nothing to put on";
    if (!failed.empty())
        text += "; some items FAILED for: " + failed + " (see [Gear] in PlayerBots.log)";
    if (!dead.empty())
        text += "; dead, swap at .partybot boss go: " + dead;
    return text + ".";
}

static uint32 RestoreProfileGear(Player* pLeader, char const* why)
{
    uint32 restored = 0;
    for (auto const& bot : GetLeaderBots(pLeader))
        if (!bot.second->RestoreGearSwap(why).empty())
            ++restored;
    return restored;
}

// =====================================================================================================================
// 2026-11-19 Twin Emperors (plan line twins, user brief approved 2026-11-19).
// =====================================================================================================================
#define PB_TWINS_BUFF_WAIT_MS 20000          // boss go waits at most this long for Shadow Protection / Demon Armor
#define PB_TWINS_TAKEOVER_LIMIT_MS 30000     // fight report: no warlock tank on Vek'lor this long after a teleport

static char const* const s_twinsSeatNames[6] = { "Warrior A", "Warrior B", "Warlock A", "Warlock B", "Backup warrior", "Backup warlock" };

// Seats = tank slots mt, ot1, ot2, ot3, ot4, ot5: warrior tank bots (warriors A, B, backup) and warlock bots (warlocks A, B,
// backup), each by class number; a slot the leader chose for himself (.partybot slot) stays his.
static std::string AssignTwinsSlots(Player* pLeader)
{
    Group* pGroup = pLeader->GetGroup();
    if (!pGroup)
        return "Twins seats: no group.";
    uint8 leaderSlot = PB_TANK_SLOT_NONE;
    if (!PartyBotAI::GetPlayerTankSlotChoice(pLeader->GetObjectGuid(), leaderSlot))
        leaderSlot = PB_TANK_SLOT_NONE;
    std::vector<std::pair<uint32, std::pair<Player*, PartyBotAI*>>> warriors, warlocks;
    for (auto const& bot : GetLeaderBots(pLeader))
    {
        if (bot.first->GetClass() == CLASS_WARRIOR && bot.second->GetRole() == ROLE_TANK)
            warriors.push_back({ bot.second->GetClassNumber(), bot });
        else if (bot.first->GetClass() == CLASS_WARLOCK)
            warlocks.push_back({ bot.second->GetClassNumber(), bot });
    }
    auto const byNumber = [](auto const& a, auto const& b) { return a.first < b.first; };
    std::sort(warriors.begin(), warriors.end(), byNumber);
    std::sort(warlocks.begin(), warlocks.end(), byNumber);
    std::string text;
    auto const seat = [&](std::vector<std::pair<uint32, std::pair<Player*, PartyBotAI*>>> const& list, std::vector<uint8> const& slots)
    {
        size_t next = 0;
        for (uint8 slot : slots)
        {
            std::string const name = s_twinsSeatNames[slot - PB_TANK_SLOT_MT];
            if (slot == leaderSlot)
            {
                text += name + " (" + PartyBotAI::GetTankSlotName(slot) + "): you; ";
                continue;
            }
            if (next >= list.size())
            {
                text += name + " (" + PartyBotAI::GetTankSlotName(slot) + "): NOBODY; ";
                continue;
            }
            auto const& bot = list[next++].second;
            PartyBotAI::ClearManualTankSlot(pGroup, slot);
            bot.second->m_tankSlotManual = true;
            bot.second->m_tankSlotChoice = slot;
            bot.second->m_twinsSlotSet = true;
            text += name + " (" + PartyBotAI::GetTankSlotName(slot) + "): " + bot.first->GetName() + "; ";
        }
    };
    seat(warriors, { uint8(PB_TANK_SLOT_MT), uint8(PB_TANK_SLOT_OT1), uint8(PB_TANK_SLOT_OT1 + 3) });
    seat(warlocks, { uint8(PB_TANK_SLOT_OT1 + 1), uint8(PB_TANK_SLOT_OT1 + 2), uint8(PB_TANK_SLOT_OT1 + 4) });
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Twins] %s: seats: %s", pLeader->GetName(), text.c_str());
    return "Twins seats: " + text;
}

// The twins seats end with the plan (the warlocks are no tanks elsewhere).
static void ClearTwinsSlots(Player* pLeader)
{
    PartyBotAI::SetTwinsCatch(pLeader->GetObjectGuid(), -1, -1); // 2026-11-20: the pull catch ends with the plan
    for (auto const& bot : GetLeaderBots(pLeader))
    {
        bot.second->m_twinsPullJob = false;
        bot.second->m_twinsPullPriest = false;
        bot.second->m_twinsPullHealer = false;
        if (!bot.second->m_twinsSlotSet)
            continue;
        bot.second->m_twinsSlotSet = false;
        bot.second->m_tankSlotManual = false;
        bot.second->m_tankSlotChoice = PB_TANK_SLOT_NONE;
    }
}

static PartyBotSpot const* FindTwinsSpot(std::vector<PartyBotSpot> const& spots, std::string const& name)
{
    for (auto const& spot : spots)
        if (spot.name == name)
            return &spot;
    return nullptr;
}

static int8 TwinsSideOf(std::vector<PartyBotSpot> const& spots, WorldObject const* pObj)
{
    PartyBotSpot const* pA = FindTwinsSpot(spots, "boss_a");
    PartyBotSpot const* pB = FindTwinsSpot(spots, "boss_b");
    if (!pA || !pB || !pObj)
        return -1;
    return pObj->GetDistance(pA->x, pA->y, pA->z, SizeFactor::None) <= pObj->GetDistance(pB->x, pB->y, pB->z, SizeFactor::None) ? 0 : 1;
}

// 2026-11-19 anchor spots (defined with the panel code below).
static bool ReportAnchorSpots(Player* pPlayer, uint32 mapId, std::string const& planName, std::string const& prefix,
    std::string* pProblems = nullptr);

// Plan line clear: kills the listed creatures near the leader and near the plan boss (B-Teleport, boss go). Returns the count.
static uint32 ClearPlanCreatures(Player* pLeader, PartyBotBossProfile const& profile)
{
    uint32 killed = 0;
    std::vector<WorldObject*> centres = { pLeader };
    if (Creature* pBoss = pLeader->FindNearestCreature(profile.entry, 300.0f, true))
        centres.push_back(pBoss);
    for (uint32 entry : profile.extras.clearEntries)
        for (WorldObject* pCentre : centres)
        {
            std::list<Creature*> found;
            pCentre->GetCreatureListWithEntryInGrid(found, entry, 800.0f);
            for (Creature* pCreature : found)
                if (pCreature->IsAlive() && pCreature->IsInMap(pLeader))
                {
                    // 46 Heigan (user 2026-11-29 "trash keeps respawning, no way to prepare pull": the gauntlet bats / grubs come back
                    // after 30 s, maggots 60 s): on this plan a cleared creature stays dead 2 hours (this instance only).
                    // 2026-11-29 Broodlord (test 21:55: the whelps, 30 s respawn, were back before Boss Go): same 2 hours.
                    bool const longDead = profile.extras.heigan || profile.entry == 12017;
                    if (longDead)
                        pCreature->SetRespawnDelay(7200);
                    pLeader->DealDamage(pCreature, pCreature->GetHealth(), nullptr, DIRECT_DAMAGE, SPELL_SCHOOL_MASK_NORMAL, nullptr, false);
                    if (longDead)
                        pCreature->SetRespawnTime(7200);
                    ++killed;
                }
        }
    if (killed)
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Profile] %s: clear: %u creature(s) killed", pLeader->GetName(), killed);
    return killed;
}

// Boss go step 1: everyone has Shadow Protection (a priest bot knows Prayer of Shadow Protection), the warlock tanks Demon Armor.
static std::string TwinsMissingBuffs(Player* pLeader)
{
    bool priest = false;
    for (auto const& bot : GetLeaderBots(pLeader))
        if (bot.first->IsAlive() && bot.first->GetClass() == CLASS_PRIEST && bot.first->HasSpell(27683)) // Prayer of Shadow Protection
            priest = true;
    auto const hasAura = [](Player* pPlayer, char const* name)
    {
        for (auto const& holder : pPlayer->GetSpellAuraHolderMap())
            if (holder.second->GetSpellProto()->SpellName[0].find(name) != std::string::npos)
                return true;
        return false;
    };
    uint32 noShadow = 0;
    std::string noArmor;
    for (auto const& bot : GetLeaderBots(pLeader))
    {
        if (!bot.first->IsAlive() || !bot.first->IsInMap(pLeader))
            continue;
        if (priest && !hasAura(bot.first, "Shadow Protection"))
            ++noShadow;
        if (bot.second->m_twinsSlotSet && bot.first->GetClass() == CLASS_WARLOCK && !hasAura(bot.first, "Demon Armor"))
            noArmor += (noArmor.empty() ? "" : ", ") + std::string(bot.first->GetName());
    }
    std::string text;
    if (noShadow)
        text = std::to_string(noShadow) + " without Shadow Protection";
    if (!noArmor.empty())
        text += (text.empty() ? "" : "; ") + std::string("no Demon Armor: ") + noArmor;
    return text;
}

// Boss go step 2 (user brief): the warrior seat on Vek'nilash's side walks to its boss spot (he attacks it), the warlock seat
// on the other side walks to its warlock spot and Searing Pains Vek'lor; both start together. The other seats wait on spot
// center (then war_wait / wl, by the side rules); damage dealers and healers wait the pull timer, which starts when the
// emperors fight (melee on their side's melee spot, the others on spot center); no heals before it.
static bool StartTwinsPull(Player* pLeader, PartyBotBossProfile const& profile, std::string& reply)
{
    PartyBotPlanExtras const& ex = profile.extras;
    Creature* pMelee = pLeader->FindNearestCreature(ex.twinsMelee, 300.0f, true);
    Creature* pCaster = pLeader->FindNearestCreature(ex.twinsCaster, 300.0f, true);
    if (!pMelee || !pCaster)
    {
        reply = "Both emperors must be alive and near you (press B-Respawn).";
        return false;
    }
    if (pMelee->IsInCombat() || pCaster->IsInCombat())
    {
        reply = "The emperors are already fighting: no pull.";
        return false;
    }
    std::vector<PartyBotSpot> const spots = PartyBotAI::GetSpots(pLeader->GetObjectGuid(), pLeader->GetMapId());
    std::string missing;
    for (char const* name : { "boss_a", "boss_b", "war_wait_a", "war_wait_b", "wl_a", "wl_b", "melee_a", "melee_b", "caster_a",
        "caster_b", "center" })
        if (!FindTwinsSpot(spots, name))
            missing += (missing.empty() ? "" : ", ") + std::string(name);
    if (!missing.empty())
    {
        reply = "Spots not saved: " + missing + ". No pull.";
        return false;
    }
    int8 const meleeSide = TwinsSideOf(spots, pMelee);
    int8 const casterSide = 1 - meleeSide;
    uint8 const warriorSeat = meleeSide ? PB_TANK_SLOT_OT1 : PB_TANK_SLOT_MT;
    uint8 const warlockSeat = casterSide ? PB_TANK_SLOT_OT1 + 2 : PB_TANK_SLOT_OT1 + 1;
    Group* pGroup = pLeader->GetGroup();
    std::vector<std::pair<Player*, PartyBotAI*>> const bots = GetLeaderBots(pLeader);
    if (!pGroup || bots.empty())
    {
        reply = "No bots in your group.";
        return false;
    }
    PartyBotTankSlotMap slots;
    PartyBotAI::ResolveTankSlots(pGroup, slots);
    Player* pWarrior = nullptr;
    Player* pWarlock = nullptr;
    for (auto const& slot : slots)
        if (Player* pMember = ObjectAccessor::FindPlayer(slot.first))
            if (pMember->IsAlive())
            {
                if (slot.second == warriorSeat)
                    pWarrior = pMember;
                else if (slot.second == warlockSeat)
                    pWarlock = pMember;
            }
    if (!pWarrior || !pWarlock)
    {
        reply = std::string("No living ") + (!pWarrior ? s_twinsSeatNames[warriorSeat - PB_TANK_SLOT_MT] : s_twinsSeatNames[warlockSeat - PB_TANK_SLOT_MT]) +
            " (seat " + PartyBotAI::GetTankSlotName(!pWarrior ? warriorSeat : warlockSeat) + "): no pull.";
        return false;
    }
    uint32 const duration = profile.pullSeconds * IN_MILLISECONDS;
    uint32 waiting = 0;
    // 2026-11-20 pull catch (user: a healer for the warlock's pull): one priest goes with the catching warlock; a healer number above
    // the 4 keepers first (they stay on their sides), else the lowest-numbered priest.
    Player* pPriest = nullptr;
    uint32 priestNumber = 0;
    for (auto const& bot : bots)
        if (bot.first->IsAlive() && bot.first->GetClass() == CLASS_PRIEST && bot.second->GetRole() == ROLE_HEALER)
        {
            uint32 const number = bot.second->GetRoleNumber();
            // 2026-11-20 08:3x: a healer of Vek'lor's side first (odd numbers side a, even side b): after the catch its stair is the
            // near one; then a non-keeper (number above 4).
            auto const rank = [casterSide](uint32 n) { return (n > 4 ? n : n + 1000) + (int8((n - 1) % 2) == casterSide ? 0 : 2000); };
            if (number && (!pPriest || rank(number) < rank(priestNumber)))
            {
                pPriest = bot.first;
                priestNumber = number;
            }
        }
    // 2026-11-20 10:4x (user: "Give him a pocket healer who runs back when in position"): one healer follows the pulling warrior;
    // a healer of Vek'nilash's side first, then a non-keeper (number above 4); never the catching warlock's priest.
    Player* pPocket = nullptr;
    uint32 pocketNumber = 0;
    for (auto const& bot : bots)
        if (bot.first->IsAlive() && bot.first != pPriest && bot.second->GetRole() == ROLE_HEALER)
        {
            uint32 const number = bot.second->GetRoleNumber();
            auto const rank = [meleeSide](uint32 n) { return (n > 4 ? n : n + 1000) + (int8((n - 1) % 2) == meleeSide ? 0 : 2000); };
            if (number && (!pPocket || rank(number) < rank(pocketNumber)))
            {
                pPocket = bot.first;
                pocketNumber = number;
            }
        }
    Player* pGuard = nullptr;
    uint8 const guardSeat = casterSide ? PB_TANK_SLOT_OT1 : PB_TANK_SLOT_MT;
    for (auto const& slot : slots)
        if (slot.second == guardSeat)
            if (Player* pMember = ObjectAccessor::FindPlayer(slot.first))
                if (pMember->IsAlive())
                    pGuard = pMember;
    for (auto const& bot : bots)
    {
        PartyBotAI* pAI = bot.second;
        if (!bot.first->IsAlive())
            continue;
        pAI->m_twinsPullPriest = false;
        pAI->m_twinsPullHealer = false;
        pAI->m_twinsPullHealerMs = 0;
        pAI->m_twinsPocketMoveMs = 0;
        if (bot.first == pPocket)
        {
            pAI->EndPullWait("twins pull healer");
            pAI->m_twinsPullJob = false;
            pAI->m_twinsPullHealer = true;
            continue; // follows the pulling warrior (UpdateTwinsPullHealer)
        }
        if (bot.first == pPriest)
        {
            pAI->EndPullWait("twins pull priest");
            pAI->m_twinsPullJob = false;
            pAI->m_twinsPullPriest = true;
            continue; // walks to its catch point (UpdateTwinsCatch)
        }
        if (bot.first == pWarrior || bot.first == pWarlock)
        {
            pAI->EndPullWait("twins pull");
            pAI->m_twinsPullJob = true;
            pAI->GoToRoleSpot();
        }
        else if (PartyBotAI::GetSlotOf(slots, bot.first) != PB_TANK_SLOT_NONE)
        {
            pAI->EndPullWait("twins seat");
            pAI->m_twinsPullJob = false;
            pAI->GoToRoleSpot(); // spot center until the emperors fight
        }
        else if (pAI->GetRole() == ROLE_MELEE_DPS || pAI->GetRole() == ROLE_RANGE_DPS || pAI->GetRole() == ROLE_HEALER)
        {
            pAI->m_twinsPullJob = false;
            // 2026-11-19 23:5x (user: "rules are boss dependent, make your own that fits"): healers wait only the plan's healwait
            // (Twins 3 s: the warrior carries Vek'nilash ~100 yd under his hits).
            bool const healerShort = pAI->GetRole() == ROLE_HEALER && profile.healWaitSeconds > 0;
            pAI->StartPullWait(healerShort ? std::min(duration, uint32(profile.healWaitSeconds) * IN_MILLISECONDS) : duration, true,
                pMelee->GetObjectGuid());
            pAI->GoToRoleSpot(); // a move order keeps the wait
            ++waiting;
        }
    }
    PartyBotAI::SetTwinsCatch(pLeader->GetObjectGuid(), casterSide, meleeSide);
    char text[600];
    snprintf(text, sizeof(text), "%s pulls %s to spot boss_%c; %s Searing Pains %s from below his platform and holds him there until the "
        "first teleport, with priest %s and warrior %s (outside his Arcane Burst, nearest to him). %u bot(s) wait %u s from the moment "
        "the emperors fight; no heals before.", pWarrior == pLeader ? "You" : pWarrior->GetName(), pMelee->GetName(),
        meleeSide ? 'b' : 'a', pWarlock == pLeader ? "you" : pWarlock->GetName(), pCaster->GetName(),
        pPriest ? pPriest->GetName() : "(none)", pGuard ? pGuard->GetName() : "(none)", waiting, profile.pullSeconds);
    reply = text;
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Twins] %s: pull: %s", pLeader->GetName(), text);
    return true;
}

static void TwinsFightSummary(Player* pLeader, BossProfileState& state, char const* why)
{
    if (!state.twinsFightStart)
        return;
    char text[512];
    snprintf(text, sizeof(text), "Twins fight report (%s, %.0f s): %u teleport(s); warlock takeover average %.1f s, slowest %.1f s, %u without "
        "takeover in %u s; lowest health of a warrior holding Vek'lor %.0f%%; emperors within 60 yd (Heal Brother) %u time(s); %u dead.",
        why, WorldTimer::getMSTimeDiffToNow(state.twinsFightStart) / 1000.0f, state.twinsTeleports,
        state.twinsTakeoverCount ? state.twinsTakeoverSum / 1000.0f / state.twinsTakeoverCount : 0.0f, state.twinsTakeoverMax / 1000.0f,
        state.twinsNoTakeover, PB_TWINS_TAKEOVER_LIMIT_MS / IN_MILLISECONDS, state.twinsWorstHp, state.twinsNearCount,
        uint32(state.twinsDead.size()));
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Twins] %s: %s", pLeader->GetName(), text);
    BossMessage(pLeader, text);
    state.twinsFightStart = 0;
    state.twinsMeleeSide = -1;
    state.twinsTeleports = state.twinsTakeoverSum = state.twinsTakeoverMax = state.twinsTakeoverCount = state.twinsNoTakeover = 0;
    state.twinsNearCount = 0;
    state.twinsNear = false;
    state.twinsTakeover = true;
    state.twinsWorstHp = state.twinsHolderMinHp = 100.0f;
    state.twinsDead.clear();
}

// Fight report (log + summary at the end): teleports (Vek'nilash changes sides), the warrior Vek'lor attacks after each one and its
// lowest health until a warlock seat has him (takeover time), emperors within Heal Brother range, deaths.
static void UpdateTwinsMonitor(Player* pLeader, BossProfileState& state, PartyBotPlanExtras const& ex)
{
    Creature* pMelee = pLeader->FindNearestCreature(ex.twinsMelee, 300.0f, true);
    Creature* pCaster = pLeader->FindNearestCreature(ex.twinsCaster, 300.0f, true);
    bool const fight = (pMelee && pMelee->IsInCombat()) || (pCaster && pCaster->IsInCombat());
    if (!fight)
    {
        TwinsFightSummary(pLeader, state, pMelee || pCaster ? "reset" : "both dead");
        return;
    }
    uint32 const now = WorldTimer::getMSTime();
    if (!state.twinsFightStart)
    {
        state.twinsFightStart = now ? now : 1;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Twins] %s: the emperors fight", pLeader->GetName());
    }
    float const since = WorldTimer::getMSTimeDiff(state.twinsFightStart, now) / 1000.0f;
    std::vector<PartyBotSpot> const spots = PartyBotAI::GetSpots(pLeader->GetObjectGuid(), pLeader->GetMapId());
    // The bots' shared side (flips when Vek'nilash teleports).
    int8 const side = PartyBotAI::UpdateTwinsMeleeSide(pMelee, pCaster, spots, true);
    if (state.twinsMeleeSide >= 0 && side >= 0 && side != state.twinsMeleeSide)
    {
        if (!state.twinsTakeover)
            ++state.twinsNoTakeover;
        ++state.twinsTeleports;
        state.twinsTeleportMs = now ? now : 1;
        state.twinsTakeover = false;
        state.twinsHolder.clear();
        state.twinsHolderMinHp = 100.0f;
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Twins] %s: teleport %u (+%.0f s): %s now on side %c (on %s), %s on side %c (on %s)",
            pLeader->GetName(), state.twinsTeleports, since, pMelee->GetName(), side ? 'b' : 'a',
            pMelee->GetVictim() ? pMelee->GetVictim()->GetName() : "nobody yet", pCaster ? pCaster->GetName() : "Vek'lor", side ? 'a' : 'b',
            pCaster && pCaster->GetVictim() ? pCaster->GetVictim()->GetName() : "nobody yet");
    }
    if (side >= 0)
        state.twinsMeleeSide = side;
    if (!state.twinsTakeover && state.twinsTeleportMs && pCaster)
    {
        uint32 const elapsed = WorldTimer::getMSTimeDiff(state.twinsTeleportMs, now);
        Player* pVictim = pCaster->GetVictim() ? pCaster->GetVictim()->ToPlayer() : nullptr;
        PartyBotTankSlotMap slots;
        if (Group* pGroup = pLeader->GetGroup())
            PartyBotAI::ResolveTankSlots(pGroup, slots);
        uint8 const slot = pVictim ? PartyBotAI::GetSlotOf(slots, pVictim) : uint8(PB_TANK_SLOT_NONE);
        bool const warlock = slot == PB_TANK_SLOT_OT1 + 1 || slot == PB_TANK_SLOT_OT1 + 2 || slot == PB_TANK_SLOT_OT1 + 4;
        if (pVictim && warlock)
        {
            state.twinsTakeover = true;
            state.twinsTakeoverSum += elapsed;
            state.twinsTakeoverMax = std::max(state.twinsTakeoverMax, elapsed);
            ++state.twinsTakeoverCount;
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Twins] %s: teleport %u: warlock %s has %s after %.1f s (warrior %s lowest %.0f%%)",
                pLeader->GetName(), state.twinsTeleports, pVictim->GetName(), pCaster->GetName(), elapsed / 1000.0f,
                state.twinsHolder.empty() ? "-" : state.twinsHolder.c_str(), state.twinsHolderMinHp);
        }
        else if (pVictim && pCaster->GetThreatManager().getThreat(pVictim) > 0.0f) // 0 threat = his old target during the 2 s freeze
        {
            if (state.twinsHolder != pVictim->GetName())
            {
                state.twinsHolder = pVictim->GetName();
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Twins] %s: teleport %u: %s attacks %s (%s, %.0f threat)", pLeader->GetName(),
                    state.twinsTeleports, pCaster->GetName(), pVictim->GetName(), slot != PB_TANK_SLOT_NONE ?
                    PartyBotAI::GetTankSlotName(slot).c_str() : "NOT A TANK", pCaster->GetThreatManager().getThreat(pVictim));
            }
            state.twinsHolderMinHp = std::min(state.twinsHolderMinHp, pVictim->GetHealthPercent());
            state.twinsWorstHp = std::min(state.twinsWorstHp, pVictim->GetHealthPercent());
        }
        if (!state.twinsTakeover && elapsed > PB_TWINS_TAKEOVER_LIMIT_MS)
        {
            state.twinsTakeover = true;
            ++state.twinsNoTakeover;
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Twins] %s: teleport %u: NO warlock tank on %s after %u s (he attacks %s)",
                pLeader->GetName(), state.twinsTeleports, pCaster->GetName(), PB_TWINS_TAKEOVER_LIMIT_MS / IN_MILLISECONDS,
                pVictim ? pVictim->GetName() : "nobody");
        }
    }
    if (pMelee && pCaster)
    {
        bool const inRange = pMelee->IsWithinDist(pCaster, 60.0f);
        if (inRange && !state.twinsNear)
        {
            ++state.twinsNearCount;
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Twins] %s: EMPERORS WITHIN 60 yd (Heal Brother) at +%.0f s: %.1f yd (%s on %s, %s on %s)",
                pLeader->GetName(), since, pMelee->GetDistance(pCaster, SizeFactor::None), pMelee->GetName(),
                pMelee->GetVictim() ? pMelee->GetVictim()->GetName() : "nobody", pCaster->GetName(),
                pCaster->GetVictim() ? pCaster->GetVictim()->GetName() : "nobody");
        }
        state.twinsNear = inRange;
    }
    if (Group* pGroup = pLeader->GetGroup())
        for (GroupReference* ref = pGroup->GetFirstMember(); ref != nullptr; ref = ref->next())
            if (Player* pMember = ref->getSource())
                if (pMember->IsInMap(pLeader) && !pMember->IsAlive() && !state.twinsDead.count(pMember->GetObjectGuid()))
                {
                    state.twinsDead.insert(pMember->GetObjectGuid());
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Twins] %s: %s died at +%.0f s", pLeader->GetName(), pMember->GetName(), since);
                }
}

// Ends the leader's active profile: own gear back (dead bots: once alive), a waiting opening is
// cancelled; follow = the bots follow again (boss death: role spots, camps and waits end).
// 36 Four Horsemen (user 2026-11-23: "make the group organizing as well so shamans and imp buff affects important players"): while
// the plan is on, corner group k (PartyBotAI::GetFhmGroupPlan) = raid groups 2k+1 and 2k+2: its shamans' totems and its warlock's
// Imp (Blood Pact) reach the bots that stand and walk with them. Shamans and warlocks first, split over the 2 groups; tanks (they
// rotate on their own) fill the free places. The leader stays where he is. The roster's own groups come back when the plan ends.
static std::string ApplyFhmParties(Player* pLeader)
{
    Group* pGroup = pLeader->GetGroup();
    if (!pGroup || !pGroup->isRaidGroup())
        return "Four Horsemen groups: not a raid.";
    std::map<ObjectGuid, std::pair<int8, uint8>> const plan = PartyBotAI::GetFhmGroupPlan(pGroup, pLeader->GetObjectGuid());
    uint32 room[MAX_RAID_SUBGROUPS];
    for (uint8 sub = 0; sub < MAX_RAID_SUBGROUPS; ++sub)
        room[sub] = MAX_GROUP_SIZE;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
        if (Player* pMember = itr->getSource())
            if (!dynamic_cast<PartyBotAI*>(pMember->AI())) // the leader (and any player) keeps its place
                --room[pGroup->GetMemberGroup(pMember->GetObjectGuid())];
    std::vector<std::pair<Player*, PartyBotAI*>> const bots = GetLeaderBots(pLeader);
    std::map<ObjectGuid, uint8> wanted;
    for (int8 corner = 0; corner < 4; ++corner)
    {
        std::vector<std::pair<uint32, Player*>> members; // shamans, warlocks, then the rest
        for (auto const& bot : bots)
        {
            auto const itr = plan.find(bot.first->GetObjectGuid());
            if (itr == plan.end() || itr->second.first != corner)
                continue;
            uint8 const cls = bot.first->GetClass();
            members.push_back({ cls == CLASS_SHAMAN ? 0u : cls == CLASS_WARLOCK ? 1u : 2u, bot.first });
        }
        std::stable_sort(members.begin(), members.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
        uint8 const subA = uint8(corner * 2), subB = uint8(corner * 2 + 1);
        uint32 inA = 0, inB = 0;
        for (auto const& member : members)
        {
            bool const toA = room[subA] > inA && (inA <= inB || room[subB] <= inB);
            if (toA)
                wanted[member.second->GetObjectGuid()] = subA, ++inA;
            else if (room[subB] > inB)
                wanted[member.second->GetObjectGuid()] = subB, ++inB;
        }
        room[subA] -= inA;
        room[subB] -= inB;
    }
    for (auto const& bot : bots) // tanks (and anyone left): the free places
        if (!wanted.count(bot.first->GetObjectGuid()))
            for (uint8 sub = 0; sub < MAX_RAID_SUBGROUPS; ++sub)
                if (room[sub])
                {
                    wanted[bot.first->GetObjectGuid()] = sub;
                    --room[sub];
                    break;
                }
    MoveBotsToSubgroups(pLeader, [&wanted](Player const* pBot, PartyBotAI const*) -> int
    {
        auto const itr = wanted.find(pBot->GetObjectGuid());
        return itr == wanted.end() ? -1 : int(itr->second);
    }, "Four Horsemen groups (corner k = raid groups 2k+1, 2k+2)", 3);
    std::string text = "Four Horsemen groups:";
    static char const* const names[4] = { "Thane", "Mograine", "Zeliek", "Blaumeux" };
    for (int8 corner = 0; corner < 4; ++corner)
    {
        uint32 healers = 0, dps = 0;
        for (auto const& entry : plan)
            if (entry.second.first == corner)
            {
                Player* pBot = ObjectAccessor::FindPlayer(entry.first);
                PartyBotAI const* pAI = pBot ? dynamic_cast<PartyBotAI const*>(pBot->AI()) : nullptr;
                (pAI && pAI->GetRole() == ROLE_HEALER ? healers : dps)++;
            }
        text += std::string(" ") + names[corner] + " start: groups " + std::to_string(corner * 2 + 1) + "+" + std::to_string(corner * 2 + 2) +
            " (" + std::to_string(healers) + " healers, " + std::to_string(dps) + " damage)" + (corner < 3 ? ";" : ".");
    }
    return text;
}

static void DeactivateBossProfile(Player* pLeader, char const* why, bool follow)
{
    auto const itr = s_bossStates.find(pLeader->GetObjectGuid());
    if (itr == s_bossStates.end())
        return;
    std::string const name = itr->second.name;
    uint32 const mapId = itr->second.mapId;
    bool const hadGear = itr->second.gear != PB_GEAR_SWAP_NONE;
    bool const fhmGroups = PartyBotAI::GetBossExtras(pLeader->GetObjectGuid()).fhm; // 36: the roster's own groups come back below
    TwinsFightSummary(pLeader, itr->second, why); // 2026-11-19 Twin Emperors fight report (kill)
    s_bossStates.erase(itr);
    ClearTwinsSlots(pLeader); // 2026-11-19: twins seats end with the plan
    PartyBotAI::SetPlanSwitches(pLeader->GetObjectGuid(), PartyBotPlanSwitches()); // 28: fight switches end
    SendPlanPhase(pLeader, mapId, name, "off");
    PartyBotAI::SetActiveBossProfile(pLeader->GetObjectGuid(), nullptr);
    uint32 const restored = RestoreProfileGear(pLeader, why);
    for (auto const& bot : GetLeaderBots(pLeader))
    {
        if (follow)
            bot.second->ResetBossOrders(why); // 28: every boss order ends (also the device camper's stealth order)
        else
            bot.second->CancelBossOpening(why);
    }
    if (fhmGroups)
        ApplyRaidLayout(pLeader); // 36 Four Horsemen: back to the roster's groups (raid_naxx.txt: Sapphiron / Kel'Thuzad layout)
    std::string text = "Boss profile " + name + " OFF (" + why + ")";
    if (hadGear)
        text += ": " + std::to_string(restored) + " bot(s) put their own gear back";
    if (follow)
        text += std::string(hadGear ? "," : ":") + " bots follow you again";
    BossMessage(pLeader, text + ".");
}

static void ActivateBossProfile(Player* pLeader, PartyBotBossProfile const& profile, Creature* pBoss, std::string const& how,
    std::string const& problems)
{
    DeactivateBossProfile(pLeader, ("profile " + profile.name + " takes over").c_str(), false);
    s_bossAutoOff.erase(pLeader->GetObjectGuid());
    PartyBotAI::SetActiveBossProfile(pLeader->GetObjectGuid(), &profile);
    if (profile.extras.fhm)
        PartyBotAI::ClearFhmPull(pLeader->GetObjectGuid()); // 36: no old B-Go pending (try 18:18: new raid pulled at Get in position)
    if (profile.extras.thadStalagg)
        PartyBotAI::ClearThadPull(pLeader->GetObjectGuid()); // 38: no old B-Go pending
    BossProfileState& state = s_bossStates[pLeader->GetObjectGuid()];
    state = BossProfileState();
    state.name = profile.name;
    state.mapId = profile.mapId;
    state.entry = profile.entry;
    state.bossGuid = pBoss ? pBoss->GetObjectGuid() : ObjectGuid();
    state.gear = profile.gear;

    std::string opening;
    for (auto const& step : profile.opening)
        opening += (opening.empty() ? "" : " ") + step;
    char text[512];
    snprintf(text, sizeof(text), "Boss profile %s ON (%s): pull %s, threat %s, curses %s, camp %s, gear %s, %u spots, opening: %s. "
        "Next: .partybot boss go (or .partybot boss info / off).", profile.name.c_str(), how.c_str(), PullText(profile),
        ThreatText(profile).c_str(), profile.curses ? "on" : "off", profile.camp ? "on" : "off", GearText(profile.gear),
        uint32(profile.spots.size()), opening.empty() ? "none" : opening.c_str());
    BossMessage(pLeader, text);
    if (!problems.empty())
        BossMessage(pLeader, "Profile lines ignored (fix the file): " + problems);
    if (profile.extras.twinsMelee)
        BossMessage(pLeader, AssignTwinsSlots(pLeader)); // 2026-11-19: seats before the gear (sr on the warlock seats)
    std::string const gear = ApplyProfileGear(pLeader, state);
    if (!gear.empty())
        BossMessage(pLeader, gear);
    if (profile.mainTank != "auto")
        BossMessage(pLeader, ApplyMainTank(pLeader, profile.mainTank));
    SendPlanPhase(pLeader, profile.mapId, profile.name, "prepare");
}

// 36 Four Horsemen (plan line fourhorsemen): the 4 corner tanks (first 4 tanks in slot order) walk to spot pull, the Horsemen
// come to them; everyone else waits on its spot (stage) for the pull timer, then walks to its corner (PartyBotAI::UpdateFourHorsemen).
static bool StartFhmPull(Player* pLeader, PartyBotBossProfile const& profile, std::string& reply)
{
    for (uint32 entry : { 16064u, 16062u, 16063u, 16065u })
    {
        Creature* pHorseman = pLeader->FindNearestCreature(entry, 250.0f, true);
        if (!pHorseman)
        {
            reply = "All 4 Horsemen must be alive and near you (press B-Respawn).";
            return false;
        }
        if (pHorseman->IsInCombat())
        {
            reply = std::string(pHorseman->GetName()) + " is already fighting: no pull.";
            return false;
        }
    }
    std::vector<PartyBotSpot> const spots = PartyBotAI::GetSpots(pLeader->GetObjectGuid(), pLeader->GetMapId());
    std::string missing;
    for (char const* name : { "stage", "pull", "rest", "thane_tank", "thane_group", "mograine_tank", "mograine_group", "zeliek_tank",
        "zeliek_group", "blaumeux_tank", "blaumeux_group" })
        if (!FindTwinsSpot(spots, name)) // any spot by exact name
            missing += (missing.empty() ? "" : ", ") + std::string(name);
    if (!missing.empty())
    {
        reply = "Spots not saved: " + missing + ". No pull.";
        return false;
    }
    PartyBotAI::StartFhmPull(pLeader->GetObjectGuid());
    BossMessage(pLeader, ApplyFhmParties(pLeader)); // the corner groups' parties (again: bots added since Get in position)
    uint32 const duration = (profile.pullSeconds ? profile.pullSeconds : 20) * IN_MILLISECONDS;
    uint32 tanks = 0, waiting = 0;
    std::string names;
    for (auto const& bot : GetLeaderBots(pLeader))
    {
        if (!bot.first->IsAlive())
            continue;
        if (bot.second->GetRole() == ROLE_TANK && bot.second->GetFhmStartCorner() >= 0)
        {
            ++tanks;
            names += (names.empty() ? "" : ", ") + std::string(bot.first->GetName());
            bot.second->GoToRoleSpot(); // spot pull (GetFhmSpotName)
        }
        // Try 17:27 (Mograine's tank died 29 s after B-Go, no heal: his healers waited 20 s on stage, then walked ~124 yd): healers
        // wait only the plan's healwait (healwait 0: none; they walk to their corner as soon as the Horsemen fight).
        // Try 17:54: the 4 resting tanks waited on stage beside Thane, took his 20 s mark there and could not take Thane's corner
        // over (a tank takes a corner only with 0 marks of him): they go to spot rest at once (out of every mark).
        else if (bot.second->GetRole() == ROLE_TANK)
            ++waiting;
        else if (bot.second->GetRole() == ROLE_HEALER && profile.healWaitSeconds >= 0)
        {
            if (profile.healWaitSeconds > 0)
                bot.second->StartPullWait(uint32(profile.healWaitSeconds) * IN_MILLISECONDS, true);
            ++waiting;
        }
        else
        {
            bot.second->StartPullWait(duration, true);
            ++waiting;
        }
    }
    if (tanks < 4)
    {
        reply = "Only " + std::to_string(tanks) + " corner tanks (need 4: tanks + fury warriors with the plan on).";
        return false;
    }
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[4HM] %s: B-Go: corner tanks %s walk to spot pull; %u bots wait %u s", pLeader->GetName(),
        names.c_str(), waiting, duration / IN_MILLISECONDS);
    reply = "Four Horsemen pull: " + names + " walk to spot pull; " + std::to_string(waiting) + " bots wait " +
        std::to_string(duration / IN_MILLISECONDS) + " s (healers " + (profile.healWaitSeconds >= 0 ?
        std::to_string(profile.healWaitSeconds) : std::to_string(duration / IN_MILLISECONDS)) + " s), then go to their corners.";
    return true;
}

// 38 Thaddius (plan line thaddius): OT1 walks to tank_b (Feugen), OT2 to tank_a (Stalagg) at once (both from their side's wait spot,
// the same walk); each taunts its add (PartyBotAI::UpdateThaddius). OT3 / OT4 walk to their backup spots, the MT jumps down once the
// adds fight; damage dealers wait the pull timer, healers the healwait.
static bool StartThadPull(Player* pLeader, PartyBotBossProfile const& profile, std::string& reply)
{
    for (uint32 entry : { profile.extras.thadStalagg, profile.extras.thadFeugen })
    {
        Creature* pAdd = pLeader->FindNearestCreature(entry, 250.0f, true);
        if (!pAdd || !pAdd->GetHealth())
        {
            reply = "Stalagg and Feugen must be alive and near you (press B-Reset).";
            return false;
        }
        if (pAdd->IsInCombat())
        {
            reply = std::string(pAdd->GetName()) + " is already fighting: no pull.";
            return false;
        }
    }
    std::vector<PartyBotSpot> const spots = PartyBotAI::GetSpots(pLeader->GetObjectGuid(), pLeader->GetMapId());
    std::string missing;
    for (char const* name : { "wait_a", "wait_b", "tank_a", "tank_b", "backup_a", "backup_b", "melee_b", "ranged_a", "ranged_b",
        "heal_a", "heal_b", "drop_a", "land_a", "drop_b", "land_b", "mt" })
        if (!FindTwinsSpot(spots, name)) // any spot by exact name
            missing += (missing.empty() ? "" : ", ") + std::string(name);
    if (!missing.empty())
    {
        reply = "Spots not saved: " + missing + ". No pull.";
        return false;
    }
    uint32 tanks = 0;
    for (auto const& bot : GetLeaderBots(pLeader))
        tanks += bot.first->IsAlive() && bot.second->GetRole() == ROLE_TANK;
    if (tanks < 3)
    {
        reply = "Only " + std::to_string(tanks) + " living tanks (need the MT, OT1 and OT2).";
        return false;
    }
    PartyBotAI::StartThadPull(pLeader->GetObjectGuid());
    uint32 const duration = (profile.pullSeconds ? profile.pullSeconds : 10) * IN_MILLISECONDS;
    uint32 waiting = 0;
    std::string names;
    for (auto const& bot : GetLeaderBots(pLeader))
    {
        if (!bot.first->IsAlive())
            continue;
        if (bot.second->GetRole() == ROLE_TANK)
        {
            names += (names.empty() ? "" : ", ") + std::string(bot.first->GetName());
            bot.second->GoToRoleSpot(); // tank_x / backup_x (the MT: wait_a until the adds fight)
        }
        else if (bot.second->GetRole() == ROLE_HEALER && profile.healWaitSeconds >= 0)
        {
            if (profile.healWaitSeconds > 0)
                bot.second->StartPullWait(uint32(profile.healWaitSeconds) * IN_MILLISECONDS, true);
            ++waiting;
        }
        else if (bot.second->GetRole() != ROLE_HEALER)
        {
            bot.second->StartPullWait(duration, true);
            ++waiting;
        }
    }
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Thaddius] %s: B-Go: tanks %s to their spots; %u bots wait %u s", pLeader->GetName(),
        names.c_str(), waiting, duration / IN_MILLISECONDS);
    reply = "Thaddius pull: OT1 to Feugen, OT2 to Stalagg at once, backups to their spots, the MT jumps down when they fight; " +
        std::to_string(waiting) + " bots wait " + std::to_string(duration / IN_MILLISECONDS) + " s.";
    return true;
}

// The pull step of boss go (also after the sweep). False: reply = why not.
static bool StartProfilePull(Player* pLeader, PartyBotBossProfile const& profile, Creature* pBoss, std::string& reply)
{
    PartyBotAI::MarkBossGo(pLeader->GetObjectGuid()); // user 2026-11-29: pull shields (also after a sweep)
    if (!pBoss || !pBoss->IsAlive())
    {
        reply = "The boss is not here (dead or too far): no pull.";
        return false;
    }
    if (pBoss->IsInCombat())
    {
        reply = std::string(pBoss->GetName()) + " is already fighting: no pull.";
        return false;
    }
    if (profile.extras.twinsMelee) // 2026-11-19 Twin Emperors: two pullers at once
        return StartTwinsPull(pLeader, profile, reply);
    if (profile.extras.fhm) // 36 Four Horsemen: 4 corner tanks at once
        return StartFhmPull(pLeader, profile, reply);
    if (profile.extras.thadStalagg) // 38 Thaddius: two tanks at once, one per add
        return StartThadPull(pLeader, profile, reply);
    switch (profile.pull)
    {
        case PB_BOSS_PULL_NONE:
            reply = "Opening done; this profile has no pull (pull none).";
            return true;
        case PB_BOSS_PULL_HOSTILE:
            reply = StartArmedPull(pLeader, pBoss, profile.pullSeconds, true);
            return true;
        default:
            return StartGroupSpotPull(pLeader, pBoss, true, profile.pullSeconds, reply);
    }
}

// 2026-11-18 Nefarian (plan line pausecall, user D15 "Nef pause at %", panel Advanced -> Fight): the boss (phase 2 boss
// when the plan has one) at or below <pct>: damage dealers pause (the Pause DPS switch) until a class call came: a call
// aura new on a member, a new call add (infernal), or a new broken hunter ranged weapon; at the latest after
// PB_PAUSE_CALL_MAX_MS. Once per try (a wipe resets it).
#define PB_PAUSE_CALL_MAX_MS 60000
static uint32 CountBrokenHunterRanged(Player* pLeader)
{
    uint32 count = 0;
    auto isRanged = [](Item const* pItem)
    {
        uint32 const type = pItem->GetProto()->InventoryType;
        return pItem->IsBroken() && (type == INVTYPE_RANGED || type == INVTYPE_RANGEDRIGHT || type == INVTYPE_THROWN);
    };
    if (Group* pGroup = pLeader->GetGroup())
        for (GroupReference* ref = pGroup->GetFirstMember(); ref != nullptr; ref = ref->next())
            if (Player* pMember = ref->getSource())
                if (pMember->GetClass() == CLASS_HUNTER)
                {
                    if (Item* pItem = pMember->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_RANGED))
                        count += isRanged(pItem);
                    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
                        if (Item* pItem = pMember->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                            count += isRanged(pItem);
                    for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
                        if (Bag* pBag = dynamic_cast<Bag*>(pMember->GetItemByPos(INVENTORY_SLOT_BAG_0, bag)))
                            for (uint8 slot = 0; slot < pBag->GetBagSize(); ++slot)
                                if (Item* pItem = pBag->GetItemByPos(slot))
                                    count += isRanged(pItem);
                }
    return count;
}

static void UpdatePauseCall(Player* pLeader, BossProfileState& state)
{
    PartyBotPlanExtras const ex = PartyBotAI::GetBossExtras(pLeader->GetObjectGuid());
    if (!ex.pauseCallPct || state.pauseCall == 2)
        return;
    auto setPause = [pLeader](bool on)
    {
        PartyBotPlanSwitches switches = PartyBotAI::GetPlanSwitches(pLeader->GetObjectGuid());
        switches.dpsPause = on;
        PartyBotAI::SetPlanSwitches(pLeader->GetObjectGuid(), switches);
        for (auto const& bot : GetLeaderBots(pLeader))
            if (bot.second->GetRole() == ROLE_MELEE_DPS || bot.second->GetRole() == ROLE_RANGE_DPS)
                bot.second->SetDpsPause(on);
    };
    if (!ex.pauseCallOn)
    {
        if (state.pauseCall == 1)
        {
            state.pauseCall = 2;
            setPause(false);
            BossMessage(pLeader, "Nef pause switched off: damage dealers attack again.");
        }
        return;
    }
    Creature* pBoss = pLeader->FindNearestCreature(ex.phase2Entry ? ex.phase2Entry : state.entry, 250.0f, true);
    if (!pBoss || !pBoss->IsInCombat())
        return;
    Group* pGroup = pLeader->GetGroup();
    if (!pGroup)
        return;
    auto newCall = [&](bool snapshot) -> std::string
    {
        std::string what;
        for (GroupReference* ref = pGroup->GetFirstMember(); ref != nullptr; ref = ref->next())
            if (Player* pMember = ref->getSource())
                for (uint32 aura : ex.pauseCallAuras)
                    if (pMember->HasAura(aura))
                    {
                        if (snapshot)
                            state.pauseCallAuras.insert({ pMember->GetObjectGuid(), aura });
                        else if (!state.pauseCallAuras.count({ pMember->GetObjectGuid(), aura }))
                            what = "aura " + std::to_string(aura) + " on " + pMember->GetName();
                    }
        for (uint32 entry : ex.pauseCallAdds)
        {
            std::list<Creature*> adds;
            pLeader->GetCreatureListWithEntryInGrid(adds, entry, 150.0f);
            for (Creature const* pAdd : adds)
                if (pAdd->IsAlive())
                {
                    if (snapshot)
                        state.pauseCallAdds.insert(pAdd->GetObjectGuid());
                    else if (!state.pauseCallAdds.count(pAdd->GetObjectGuid()))
                        what = std::string(pAdd->GetName()) + " up";
                }
        }
        uint32 const broken = CountBrokenHunterRanged(pLeader);
        if (snapshot)
            state.pauseCallBroken = broken;
        else if (broken > state.pauseCallBroken)
            what = "a hunter ranged weapon broke";
        return what;
    };
    if (state.pauseCall == 0)
    {
        if (pBoss->GetHealthPercent() > ex.pauseCallPct)
            return;
        state.pauseCall = 1;
        state.pauseCallStart = WorldTimer::getMSTime();
        state.pauseCallAuras.clear();
        state.pauseCallAdds.clear();
        newCall(true);
        setPause(true);
        char text[200];
        snprintf(text, sizeof(text), "Nef pause: %s at %.0f%% (pause at %u%%): damage dealers stop until the next class call.",
            pBoss->GetName(), pBoss->GetHealthPercent(), uint32(ex.pauseCallPct));
        BossMessage(pLeader, text);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Nef] %s", text);
        return;
    }
    std::string const what = newCall(false);
    bool const timeout = WorldTimer::getMSTimeDiffToNow(state.pauseCallStart) >= PB_PAUSE_CALL_MAX_MS;
    if (what.empty() && !timeout)
        return;
    state.pauseCall = 2;
    setPause(false);
    std::string const text = "Nef pause over (" + (what.empty() ? std::string("no class call in 60 s") : "class call: " + what) +
        "): damage dealers attack again.";
    BossMessage(pLeader, text);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Nef] %s", text.c_str());
}

// World tick: activation near a boss, boss death, map change, opening waiting for the sweep.
static void UpdateBossProfiles(uint32 diff)
{
    s_bossTimer += diff;
    if (s_bossTimer < PB_BOSS_TICK)
        return;
    s_bossTimer = 0;
    UpdatePlanMarkers();
    UpdateSuggestMarkers(); // 2026-11-22 suggested save points (B-Teleport)
    UpdatePlanQuickSaves();

    // Leaders: players with party bots (each checked once).
    std::set<ObjectGuid> leaders = sPlayerBotMgr.GetPartyBotLeaders();
    for (auto itr = s_bossStates.begin(); itr != s_bossStates.end(); ++itr)
        leaders.insert(itr->first);

    for (ObjectGuid const& leaderGuid : leaders)
    {
        Player* pLeader = ObjectAccessor::FindPlayer(leaderGuid);
        auto const stateItr = s_bossStates.find(leaderGuid);
        if (!pLeader || !pLeader->IsInWorld())
        {
            s_readyPendingMs.erase(leaderGuid);
            // Leader offline: the profile ends without messages (bots are gone with the leader).
            if (stateItr != s_bossStates.end())
            {
                s_bossStates.erase(stateItr);
                PartyBotAI::SetActiveBossProfile(leaderGuid, nullptr);
            }
            continue;
        }
        // 2026-11-24 Ready waiting for the bots it added: it finishes once nobody joined for PB_RAID_LAYOUT_QUIET_MS (s_raidJoinMs gone).
        {
            auto const pending = s_readyPendingMs.find(leaderGuid);
            if (pending != s_readyPendingMs.end() && !s_raidJoinMs.count(leaderGuid))
            {
                s_readyPendingMs.erase(pending);
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Ready] %s: the bots have joined: Ready finishes now", pLeader->GetName());
                ChatHandler(pLeader->GetSession()).ExecuteCommandNow(".partybot ready");
                continue; // the plan was loaded again (stateItr is stale): the boss checks run next tick
            }
            if (pending != s_readyPendingMs.end() && WorldTimer::getMSTimeDiffToNow(pending->second) >= PB_READY_PENDING_MAX_MS)
            {
                s_readyPendingMs.erase(pending);
                ChatHandler(pLeader->GetSession()).SendSysMessage("Ready: the bots did not finish joining within 60 s. Press Ready again.");
            }
        }

        if (stateItr != s_bossStates.end())
        {
            BossProfileState& state = stateItr->second;
            if (pLeader->GetMapId() != state.mapId)
            {
                DeactivateBossProfile(pLeader, "you left the map", false);
                continue;
            }
            Creature* pBoss = GetStateBoss(pLeader, state);
            if (!pBoss && state.bossGuid.IsEmpty())
            {
                // Activated by name from far away: take the boss once the leader is near him.
                PartyBotBossProfile profile;
                PartyBotAI::GetActiveBossProfile(leaderGuid, profile);
                if ((pBoss = FindProfileBoss(pLeader, state.entry, std::max(profile.radius, 60.0f))))
                    state.bossGuid = pBoss->GetObjectGuid();
            }
            // 36 Four Horsemen: the fight ends with the last Horseman; a dead one hands the plan to a living one.
            if (!state.bossGuid.IsEmpty() && pBoss && !pBoss->IsAlive() && PartyBotAI::GetBossExtras(leaderGuid).fhm)
                for (uint32 entry : { 16064u, 16062u, 16063u, 16065u })
                {
                    ObjectGuid const nextGuid = sObjectMgr.GetOneCreatureByEntry(entry);
                    Creature* pNext = nextGuid.IsEmpty() ? nullptr : pLeader->GetMap()->GetCreature(nextGuid);
                    if (pNext && pNext->IsAlive())
                    {
                        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[4HM] %s: %s is dead, the plan follows %s", pLeader->GetName(),
                            pBoss->GetName(), pNext->GetName());
                        state.bossGuid = pNext->GetObjectGuid();
                        pBoss = pNext;
                        break;
                    }
                }
            // 39 C'Thun (user 2026-11-26 "p2 reached script it now"; try 15:27: the Eye's death ended the plan, every bot followed the
            // leader in one bunch): the Eye's death is phase 2, not the kill: the plan follows C'Thun's body (the fight ends with him).
            if (!state.bossGuid.IsEmpty() && pBoss && !pBoss->IsAlive() && pBoss->GetEntry() == 15589 && PartyBotAI::GetBossExtras(leaderGuid).cthun)
                if (Creature* pBody = pBoss->FindNearestCreature(15727, 300.0f, true))
                {
                    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[CThun] %s: %s is dead: phase 2, the plan follows %s", pLeader->GetName(),
                        pBoss->GetName(), pBody->GetName());
                    state.bossGuid = pBody->GetObjectGuid();
                    pBoss = pBody;
                }
            // 2026-11-24 Ready: its boss reset despawned the boss (Four Horsemen: all 4) for a respawn on his spawn spot in 1 s; that
            // is no kill and no "boss gone": the plan stays on.
            if (s_readyResetMs.count(leaderGuid))
            {
                if (WorldTimer::getMSTimeDiffToNow(s_readyResetMs[leaderGuid]) >= PB_READY_GRACE_MS)
                    s_readyResetMs.erase(leaderGuid);
                else if (!state.bossGuid.IsEmpty() && (!pBoss || !pBoss->IsAlive()))
                    continue;
            }
            if (!state.bossGuid.IsEmpty() && (!pBoss || !pBoss->IsAlive()))
            {
                if (pBoss && !pBoss->IsAlive())
                    DeactivateBossProfile(pLeader, (std::string(pBoss->GetName()) + " is dead").c_str(), true);
                else
                    DeactivateBossProfile(pLeader, "boss gone", false);
                continue;
            }
            // 28 (Boss Planner): wipe or reset = after a fight the boss and the whole group are out of combat
            // PB_WIPE_QUIET_MS: every boss order ends, the bots follow; the plan stays on for the next try.
            if (pBoss)
            {
                bool groupFighting = false;
                if (Group* pGroup = pLeader->GetGroup())
                    for (GroupReference* ref = pGroup->GetFirstMember(); ref != nullptr && !groupFighting; ref = ref->next())
                        if (Player* pMember = ref->getSource())
                            groupFighting = pMember->IsInCombat();
                // User 2026-11-29 20:31 (Razorgore, leader in GM mode: the fight "reset" 20 s in and the MT dropped the orb): a boss
                // possessed by a group member (orb) is out of combat; with the leader no longer in combat as a GM nobody kept the
                // fight on. A boss charmed by a group member = still fighting.
                if (!groupFighting && pLeader->GetGroup() && !pBoss->GetCharmerGuid().IsEmpty() &&
                    pLeader->GetGroup()->IsMember(pBoss->GetCharmerGuid()))
                    groupFighting = true;
                if (pBoss->IsInCombat())
                {
                    state.fought = true;
                    state.quietStart = 0;
                    // 28 stage 2: the boss fights = phase 1: bots leave their prepare spots for their fight spots.
                    if (state.prepare)
                    {
                        state.prepare = false;
                        uint32 moved = 0;
                        for (auto const& bot : GetLeaderBots(pLeader))
                            if (bot.second->m_prepareHold)
                            {
                                bot.second->LeavePrepareHold("phase 1");
                                ++moved;
                            }
                        BossMessage(pLeader, "Phase 1: " + std::string(pBoss->GetName()) + " fights; " + std::to_string(moved) +
                            " bot(s) leave their prepare spots.");
                        SendPlanPhase(pLeader, state.mapId, state.name, "1");
                    }
                }
                else if (!state.fought || groupFighting)
                    state.quietStart = 0;
                else if (!state.quietStart)
                    state.quietStart = WorldTimer::getMSTime();
                else if (WorldTimer::getMSTimeDiffToNow(state.quietStart) >= PB_WIPE_QUIET_MS)
                {
                    state.fought = false;
                    state.quietStart = 0;
                    state.goSweep = false;
                    state.prepare = true;
                    state.pauseCall = 0;
                    PartyBotAI::SetPlanSwitches(leaderGuid, PartyBotPlanSwitches());
                    SendPlanPhase(pLeader, state.mapId, state.name, "prepare");
                    uint32 count = 0;
                    for (auto const& bot : GetLeaderBots(pLeader))
                    {
                        bot.second->ResetBossOrders("wipe or boss reset");
                        ++count;
                    }
                    BossMessage(pLeader, std::string(pBoss->GetName()) + " reset (wipe): boss orders and fight switches cleared, " +
                        std::to_string(count) + " bot(s) follow you. Plan " + state.name + " stays on (phase Prepare) for the next try.");
                    // 39 C'Thun: a phase 2 wipe: the next try starts with the Eye again (taken by its entry once it is back).
                    if (pBoss->GetEntry() == 15727 && PartyBotAI::GetBossExtras(leaderGuid).cthun)
                        state.bossGuid.Clear();
                }
            }
            if (pBoss && state.fought)
                UpdatePauseCall(pLeader, state);
            // 2026-11-19 Twin Emperors: fight report; boss go's buff wait, then the pull.
            {
                PartyBotPlanExtras const twinsEx = PartyBotAI::GetBossExtras(leaderGuid);
                if (twinsEx.twinsMelee)
                {
                    UpdateTwinsMonitor(pLeader, state, twinsEx);
                    if (state.twinsBuffStart)
                    {
                        std::string const missing = TwinsMissingBuffs(pLeader);
                        bool const late = WorldTimer::getMSTimeDiffToNow(state.twinsBuffStart) >= PB_TWINS_BUFF_WAIT_MS;
                        if (pBoss && pBoss->IsInCombat())
                        {
                            state.twinsBuffStart = 0;
                            BossMessage(pLeader, "The emperors started fighting during the buffs: no planned pull.");
                        }
                        else if (missing.empty() || late)
                        {
                            state.twinsBuffStart = 0;
                            PartyBotBossProfile twinsProfile;
                            PartyBotAI::GetActiveBossProfile(leaderGuid, twinsProfile);
                            std::string reply;
                            StartProfilePull(pLeader, twinsProfile, pBoss, reply);
                            BossMessage(pLeader, (missing.empty() ? std::string("Buffs done. ") : "Buffs still missing after 20 s (" + missing +
                                "), pulling anyway. ") + reply);
                        }
                    }
                }
            }
            if (state.goSweep)
            {
                PartyBotBossProfile profile;
                PartyBotAI::GetActiveBossProfile(leaderGuid, profile);
                std::string result;
                PartyBotSweepState const sweep = PartyBotAI::GetSweepState(leaderGuid, result);
                if (pBoss && pBoss->IsInCombat())
                {
                    state.goSweep = false;
                    BossMessage(pLeader, std::string(pBoss->GetName()) + " started fighting during the opening: the planned pull is cancelled, the bots fight as usual.");
                }
                else if (sweep == PB_SWEEP_RUNNING)
                {
                    if (WorldTimer::getMSTimeDiffToNow(state.goStart) > PB_BOSS_GO_SWEEP_TIMEOUT)
                    {
                        state.goSweep = false;
                        BossMessage(pLeader, "Sweep not done after 3 minutes: no pull. Check the rogues, then .partybot sweep stop and .partybot boss go again.");
                    }
                }
                else if (sweep == PB_SWEEP_DONE)
                {
                    state.goSweep = false;
                    std::string reply;
                    StartProfilePull(pLeader, profile, pBoss, reply);
                    BossMessage(pLeader, "Sweep done (" + result + "). " + reply);
                }
                else
                {
                    state.goSweep = false;
                    BossMessage(pLeader, "Sweep incomplete (" + (result.empty() ? std::string("stopped") : result) +
                        "): no pull. Wait for the devices, then .partybot boss go again (or select the boss and .partybot tankpull).");
                }
            }
            continue;
        }

        // No active profile: automatic activation near a living boss with a profile on this map.
        if (pLeader->IsTaxiFlying() || !pLeader->GetGroup())
            continue;
        auto const offItr = s_bossAutoOff.find(leaderGuid);
        ObjectGuid const offGuid = offItr != s_bossAutoOff.end() ? offItr->second : ObjectGuid();
        for (std::string const& name : PartyBotAI::ListBossProfiles(pLeader->GetMapId()))
        {
            PartyBotBossProfile profile;
            std::string problems;
            if (!PartyBotAI::LoadBossProfile(pLeader->GetMapId(), name, profile, problems))
                continue;
            Creature* pBoss = FindProfileBoss(pLeader, profile.entry, profile.radius);
            // 27 (user 2026-11-16: after a server restart the Firemaw profile stayed off until the profile button;
            // he patrols far from the raid): the leader within the radius of one of the profile's own spots (same
            // floor) also turns it on, while the boss lives in this map (PB_BOSS_SPOT_SEARCH).
            PartyBotSpot const* pNearSpot = nullptr;
            if (!pBoss && profile.radius > 0.0f)
                for (PartyBotSpot const& spot : profile.spots)
                    if (std::fabs(spot.z - pLeader->GetPositionZ()) <= PB_BOSS_FLOOR_HEIGHT &&
                        pLeader->GetDistance(spot.x, spot.y, spot.z, SizeFactor::None) <= profile.radius)
                    {
                        pNearSpot = &spot;
                        break;
                    }
            if (pNearSpot)
                pBoss = pLeader->FindNearestCreature(profile.entry, PB_BOSS_SPOT_SEARCH, true);
            if (!pBoss)
            {
                // Switched off by hand: auto again once the leader was away from that boss (or he is gone).
                if (!offGuid.IsEmpty() && !pNearSpot)
                {
                    Creature* pOff = pLeader->GetMap()->GetCreature(offGuid);
                    if (!pOff || (pOff->GetEntry() == profile.entry && !pLeader->IsWithinDist(pOff, profile.radius + 10.0f)))
                        s_bossAutoOff.erase(leaderGuid);
                }
                continue;
            }
            if (pBoss->GetObjectGuid() == offGuid)
                continue;
            char how[128];
            if (pNearSpot)
                snprintf(how, sizeof(how), "automatic, you are near spot %s, %s %.0f yd away", pNearSpot->name.c_str(), pBoss->GetName(),
                    pLeader->GetDistance(pBoss, SizeFactor::None));
            else
                snprintf(how, sizeof(how), "automatic, %s %.0f yd away", pBoss->GetName(), pLeader->GetDistance(pBoss, SizeFactor::None));
            ActivateBossProfile(pLeader, profile, pBoss, how, problems);
            break;
        }
    }
}

// 23 (user 2026-11-15): .partybot consumes on | noflask | off | auto: raid consumables of your bots (auto =
// with flasks in Blackwing Lair only). on: flask now and at every boss go; on/noflask: protection potions in
// boss fights; off: buffs removed, nothing used. No elixirs (user rules 2026-11-16).
bool ChatHandler::HandlePartyBotConsumesCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    std::string word;
    if (char* arg = ExtractArg(&args))
        word = arg;
    std::transform(word.begin(), word.end(), word.begin(), ::tolower);
    uint8 mode;
    if (word == "on")
        mode = PB_CONSUMES_FULL;
    else if (word == "noflask")
        mode = PB_CONSUMES_NOFLASK;
    else if (word == "off")
        mode = PB_CONSUMES_OFF;
    else if (word == "auto")
        mode = PB_CONSUMES_AUTO;
    else
    {
        SendSysMessage("Use .partybot consumes on | noflask | off | auto (auto = with flasks in Blackwing Lair only).");
        SetSentErrorMessage(true);
        return false;
    }
    PartyBotAI::SetConsumeMode(pPlayer->GetObjectGuid(), mode);
    uint8 const effective = PartyBotAI::GetConsumeMode(pPlayer->GetObjectGuid(), pPlayer->GetMapId());
    uint32 count = 0;
    for (auto const& bot : GetLeaderBots(pPlayer))
    {
        if (effective == PB_CONSUMES_OFF)
            bot.second->RemoveConsumes();
        else
            bot.second->QueueConsumes("your order");
        ++count;
    }
    char const* text = effective == PB_CONSUMES_FULL ? "ON (flask, elixirs, food, protection potions)" :
        effective == PB_CONSUMES_NOFLASK ? "ON without flasks (elixirs, food, protection potions)" : "OFF (buffs removed)";
    PSendSysMessage("Consumables %s for %u bot(s).", text, count);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: consumables %s (%s order), %u bots", pPlayer->GetName(), text, word.c_str(), count);
    return true;
}

// fix63 (user 2026-11-23 "can world buff be separate, ony only, ... ony+nef+dm and other aka FULL"; the Onyxia and Nefarian heads
// both cast Rallying Cry of the Dragonslayer 22888 = one buff): .partybot worldbuff ony | onydm | full gives the leader and its living
// bots exactly that set; buffs of the other sets are removed. Like the real ones they are lost on death (normal auras).
//   ony   Rallying Cry of the Dragonslayer 22888
//   onydm + Fengus' Ferocity 22817, Mol'dar's Moxie 22818, Slip'kik's Savvy 22820 (Dire Maul)
//   full  + Songflower Serenade 15366, Spirit of Zandalar 24425, Warchief's Blessing 16609, Sayge (healer bots Intelligence 23766,
//         everyone else Damage 23768)
// Stacking: the core's own aura rules (SpellAuras.cpp).
static std::map<ObjectGuid, uint8> s_worldBuffTier; // 2026-11-24: last world buff level per leader (Ready gives it again)
static uint32 const PB_WB_ALL[] = { 22888, 22817, 22818, 22820, 15366, 24425, 16609,
    23735, 23736, 23737, 23738, 23766, 23767, 23768, 23769 };
bool ChatHandler::HandlePartyBotWorldBuffCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    std::string word;
    if (char* arg = ExtractArg(&args))
        word = arg;
    std::transform(word.begin(), word.end(), word.begin(), ::tolower);
    uint8 const tier = word == "ony" ? 1 : word == "onydm" ? 2 : word == "full" ? 3 : 0;
    if (!tier && word != "off")
    {
        SendSysMessage("Use .partybot worldbuff ony | onydm | full | off (Rallying Cry; + Dire Maul; + Songflower, Zandalar, Warchief, Sayge; none).");
        SetSentErrorMessage(true);
        return false;
    }
    std::vector<std::pair<Player*, bool>> members = { { pPlayer, false } };
    for (auto const& bot : GetLeaderBots(pPlayer))
        members.push_back({ bot.first, bot.second->GetRole() == ROLE_HEALER });
    // 2026-11-24 (user: Ready button gives the world buffs again; "WB off" button): the last level is kept for Ready.
    if (!tier)
    {
        s_worldBuffTier[pPlayer->GetObjectGuid()] = 0; // off: Ready gives none
        uint32 removed = 0;
        for (auto const& member : members)
            for (uint32 spellId : PB_WB_ALL)
                if (member.first->HasAura(spellId))
                {
                    member.first->RemoveAurasDueToSpell(spellId);
                    ++removed;
                }
        PSendSysMessage("World buffs off: %u buff(s) removed from you and your bots. Ready gives none now.", removed);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: world buffs off (%u removed)", pPlayer->GetName(), removed);
        return true;
    }
    s_worldBuffTier[pPlayer->GetObjectGuid()] = tier;
    uint32 count = 0;
    for (auto const& member : members)
    {
        Player* pMember = member.first;
        if (!pMember->IsAlive())
            continue;
        std::vector<uint32> want = { 22888 };
        if (tier >= 2)
            want.insert(want.end(), { 22817, 22818, 22820 });
        if (tier >= 3)
            want.insert(want.end(), { 15366, 24425, 16609, member.second ? 23766u : 23768u });
        for (uint32 spellId : PB_WB_ALL)
            if (std::find(want.begin(), want.end(), spellId) == want.end())
                pMember->RemoveAurasDueToSpell(spellId);
        for (uint32 spellId : want)
            if (!pMember->HasAura(spellId))
                pMember->AddAura(spellId);
        ++count;
    }
    char const* text = tier == 1 ? "Onyxia (Rallying Cry)" : tier == 2 ? "Onyxia + Dire Maul" : "FULL (Onyxia, Dire Maul, Songflower, Zandalar, Warchief, Sayge)";
    PSendSysMessage("World buffs %s on %u living member(s) (you included). Lost on death: press again after a wipe.", text, count);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Supply] %s: world buffs %s on %u living members", pPlayer->GetName(), text, count);
    return true;
}

// 2026-11-24 (user 18:5x: one "Ready" panel button after a wipe instead of the slow set-up; plan approved 19:1x with "Yes, reset all"
// for the cooldowns): .partybot ready = the active plan loaded again (settings, gear), its boss back home (boss reset; Four Horsemen:
// all 4), trash within 60 yd killed (slay 60), the plan's roster complete (missing roster lines added, nobody removed: press Ready
// again once they joined), every bot alive and full with its cooldowns ready (PartyBotAI::MakeReady), the last world buffs again
// (WB button; WB off = none), Get in position (groups, consumes, spots) and every bot on its spot at once. B-Go stays the user's.
bool ChatHandler::HandlePartyBotReadyCommand(char* /*args*/)
{
    Player* pPlayer = GetSession()->GetPlayer();
    ObjectGuid const leaderGuid = pPlayer->GetObjectGuid();
    PartyBotBossProfile active;
    if (!PartyBotAI::GetActiveBossProfile(leaderGuid, active))
    {
        SendSysMessage("Ready: no plan is on. Press the plan's first step (B-Teleport) once, then Ready works after every wipe.");
        SetSentErrorMessage(true);
        return false;
    }
    if (pPlayer->GetMapId() != active.mapId || !pPlayer->GetMap()->IsDungeon())
    {
        SendSysMessage("Ready: go into the plan's instance first (B-Teleport).");
        SetSentErrorMessage(true);
        return false;
    }
    if (s_readyPendingMs.count(leaderGuid) || s_raidJoinMs.count(leaderGuid))
    {
        if (!s_readyPendingMs.count(leaderGuid))
            s_readyPendingMs[leaderGuid] = WorldTimer::getMSTime() ? WorldTimer::getMSTime() : 1;
        SendSysMessage("Ready: bots are joining the raid. Ready finishes by itself once they are in (a few seconds). Wait for \"Press B-Go\".");
        return true;
    }
    auto const run = [this, pPlayer](std::string const& command) -> bool
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Ready] %s: -> .%s", pPlayer->GetName(), command.c_str());
        std::vector<char> text(command.begin(), command.end());
        text.push_back(0);
        ExecuteCommand(text.data());
        return LastCommandOk();
    };
    // Roster (frozen per raid: only added, never removed): the plan's roster lines no bot covers (class; warriors tank / melee, a
    // fury warrior tanking for the plan counts as melee).
    if (!active.extras.roster.empty())
    {
        std::string const file = "raid_" + active.extras.roster + ".txt";
        std::vector<std::string> missing;
        if (FILE* pFile = fopen(file.c_str(), "r"))
        {
            std::map<std::string, uint32> have;
            for (auto const& bot : GetLeaderBots(pPlayer))
            {
                std::string key = bot.second->GetClassNumberName();
                key.erase(std::find_if(key.begin(), key.end(), [](char c) { return std::isdigit(uint8(c)); }), key.end());
                if (bot.first->GetClass() == CLASS_WARRIOR)
                    key += bot.second->GetRole() == ROLE_TANK && !bot.second->IsFhmFury() ? " tank" : " melee";
                ++have[key];
            }
            char line[256];
            while (fgets(line, sizeof(line), pFile))
            {
                line[strcspn(line, "\r\n")] = 0;
                if (!line[0] || line[0] == '#')
                    continue;
                std::string text = line;
                size_t const at = text.find(" group ");
                if (at != std::string::npos)
                    text.erase(at);
                std::string key = text.substr(0, text.find(' '));
                std::transform(key.begin(), key.end(), key.begin(), ::tolower);
                if (key == "warrior")
                    key += (" " + text + " ").find(" tank ") != std::string::npos ? " tank" : " melee";
                auto const itr = have.find(key);
                if (itr != have.end() && itr->second)
                    --itr->second;
                else
                    missing.push_back(text);
            }
            fclose(pFile);
        }
        if (!missing.empty())
        {
            uint32 added = 0;
            std::string names;
            for (std::string const& text : missing)
            {
                std::vector<char> buffer(text.begin(), text.end());
                buffer.push_back(0);
                if (HandlePartyBotAddCommand(buffer.data()))
                    ++added;
                names += (names.empty() ? "" : ", ") + text;
            }
            SetSentErrorMessage(false);
            uint32 const now = WorldTimer::getMSTime() ? WorldTimer::getMSTime() : 1;
            s_raidJoinMs[leaderGuid] = now; // joining from now (their joins keep it fresh), so a second press adds nobody
            s_readyPendingMs[leaderGuid] = now;
            PSendSysMessage("Ready: %u of %u missing roster bot(s) added. Ready finishes by itself once they are in (a few seconds). Wait for \"Press B-Go\".",
                added, uint32(missing.size()));
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Ready] %s: roster %s: %u missing, %u added (%s); finishes after the joins", pPlayer->GetName(),
                active.extras.roster.c_str(), uint32(missing.size()), added, names.c_str());
            return true;
        }
    }
    if (GetLeaderBots(pPlayer).empty())
    {
        SendSysMessage("Ready: you have no bots. Press Add Raid first.");
        SetSentErrorMessage(true);
        return false;
    }
    // The plan again first (its settings and gear; the same as B-Teleport), so the reset below finds the profile's bosses.
    if (!run("partybot boss " + active.name))
    {
        SendSysMessage("Ready: stopped, the plan could not be loaded again (see the line above).");
        SetSentErrorMessage(true);
        return false;
    }
    s_readyResetMs[leaderGuid] = WorldTimer::getMSTime() ? WorldTimer::getMSTime() : 1; // before: the reset despawns him at once
    if (!run("partybot boss reset"))
    {
        SendSysMessage("Ready: stopped, the boss reset failed (see the line above).");
        SetSentErrorMessage(true);
        return false;
    }
    run("partybot slay 60");
    if (active.extras.fhm)
        PartyBotAI::ClearFhmPull(leaderGuid); // no B-Go pending: the corner tanks' spot is stage, not pull
    if (active.extras.thadStalagg)
        PartyBotAI::ClearThadPull(leaderGuid); // 38: no B-Go pending: tanks wait on wait_a / wait_b
    uint32 revived = 0;
    for (auto const& bot : GetLeaderBots(pPlayer))
    {
        if (!bot.first->IsAlive())
            ++revived;
        bot.second->MakeReady();
    }
    auto const tier = s_worldBuffTier.find(leaderGuid);
    std::string buffs = "none (no WB button pressed)";
    if (tier != s_worldBuffTier.end() && tier->second)
    {
        char const* word = tier->second == 1 ? "ony" : tier->second == 2 ? "onydm" : "full";
        run(std::string("partybot worldbuff ") + word);
        buffs = word;
    }
    if (!run("partybot plan prepare " + std::to_string(active.mapId) + " " + active.name))
    {
        SendSysMessage("Ready: Get in position did not work (see the line above). Press Ready again.");
        SetSentErrorMessage(true);
        return false;
    }
    uint32 placed = 0;
    for (auto const& bot : GetLeaderBots(pPlayer))
        if (bot.second->TeleportToHoldSpot())
            ++placed;
    char text[300];
    snprintf(text, sizeof(text), "Ready: %u bot(s) (%u back alive) full, cooldowns ready, world buffs %s, %u on their spots. Press B-Go.",
        uint32(GetLeaderBots(pPlayer).size()), revived, buffs.c_str(), placed);
    SetSentErrorMessage(false);
    SendSysMessage(text);
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Ready] %s: %s", pPlayer->GetName(), text);
    return true;
}

// .partybot boss [name] | off | info | go (22).
bool ChatHandler::HandlePartyBotBossCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    std::string word;
    if (char* arg = ExtractArg(&args))
        word = arg;
    std::transform(word.begin(), word.end(), word.begin(), ::tolower);
    ObjectGuid const leaderGuid = pPlayer->GetObjectGuid();
    auto const stateItr = s_bossStates.find(leaderGuid);
    BossProfileState* pState = stateItr != s_bossStates.end() ? &stateItr->second : nullptr;
    PartyBotBossProfile profile;
    bool const active = pState && PartyBotAI::GetActiveBossProfile(leaderGuid, profile);

    if (word == "off")
    {
        if (!active)
        {
            SendSysMessage("No boss profile is active.");
            return true;
        }
        if (!pState->bossGuid.IsEmpty())
            s_bossAutoOff[leaderGuid] = pState->bossGuid; // no automatic activation until you were away from him
        DeactivateBossProfile(pPlayer, "boss off order", false);
        return true;
    }

    // 2026-11-19 Twin Emperors (panel B-Teleport / B-Evade): clear = the plan's clear creatures die; evade = the plan boss (and the
    // twin) reset to their home.
    if (word == "clear")
    {
        if (!active || profile.extras.clearEntries.empty())
        {
            SendSysMessage(!active ? "No boss profile is active." : "This plan has no clear line.");
            SetSentErrorMessage(true);
            return false;
        }
        uint32 const killed = ClearPlanCreatures(pPlayer, profile);
        PSendSysMessage("Clear: %u creature(s) killed (none left alive near you or the boss).", killed);
        return true;
    }
    // 2026-11-19 anchor plans (panel Layout buttons): group spots stack / close (2 yd) / spread (5 yd); spots computed again.
    if (word == "layout")
    {
        std::string mode;
        if (char* arg = ExtractArg(&args))
            mode = arg;
        std::transform(mode.begin(), mode.end(), mode.begin(), ::tolower);
        if (!active || profile.extras.anchors.empty() || (mode != "stack" && mode != "close" && mode != "spread"))
        {
            SendSysMessage(!active ? "No boss profile is active (B-Profile first)." : profile.extras.anchors.empty() ?
                "This plan has no anchors line." : "Usage: .partybot boss layout stack|close|spread");
            SetSentErrorMessage(true);
            return false;
        }
        if (!PartyBotAI::SetAnchorLayout(pPlayer, profile.name, mode))
        {
            SendSysMessage("Could not write the plan file.");
            SetSentErrorMessage(true);
            return false;
        }
        PSendSysMessage("Layout %s: group spots %s.", mode.c_str(), mode == "stack" ? "stacked" : mode == "close" ? "2 yd apart" : "5 yd apart");
        ReportAnchorSpots(pPlayer, profile.mapId, profile.name, "Layout " + mode + ": ");
        return true;
    }
    if (word == "evade")
    {
        if (!active)
        {
            SendSysMessage("No boss profile is active.");
            SetSentErrorMessage(true);
            return false;
        }
        std::string names;
        for (uint32 entry : { profile.entry, profile.extras.twinsCaster })
            if (entry)
                if (Creature* pCreature = pPlayer->FindNearestCreature(entry, 300.0f, true))
                    if (pCreature->AI())
                    {
                        pCreature->AI()->EnterEvadeMode();
                        names += (names.empty() ? "" : ", ") + std::string(pCreature->GetName());
                    }
        PSendSysMessage("Evade: %s.", names.empty() ? "no boss alive near you" : names.c_str());
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Profile] %s: evade: %s", pPlayer->GetName(), names.empty() ? "nobody" : names.c_str());
        return true;
    }
    if (word == "info")
    {
        if (!active)
        {
            std::string names;
            for (auto const& name : PartyBotAI::ListBossProfiles(pPlayer->GetMapId()))
                names += (names.empty() ? "" : ", ") + name;
            PSendSysMessage("No boss profile is active. Profiles on this map: %s.", names.empty() ? "none" : names.c_str());
            return true;
        }
        Creature* pBoss = GetStateBoss(pPlayer, *pState);
        std::string opening;
        for (auto const& step : profile.opening)
            opening += (opening.empty() ? "" : " ") + step;
        std::string spots;
        for (auto const& spot : profile.spots)
            spots += (spots.empty() ? "" : ", ") + spot.name;
        bool const userMainTank = IsLeaderMainTank(pPlayer);
        char line[1024];
        snprintf(line, sizeof(line), "Boss profile %s (file %s): entry %u, %s, auto radius %.0f yd.", profile.name.c_str(),
            PartyBotAI::GetBossProfileFile(profile.mapId, profile.name).c_str(), profile.entry,
            pBoss ? (std::string(pBoss->GetName()) + (pBoss->IsInCombat() ? " fighting, " : " idle, ") +
                std::to_string(uint32(pPlayer->GetDistance(pBoss, SizeFactor::None))) + " yd away").c_str() : "boss not seen yet",
            profile.radius);
        SendSysMessage(line);
        snprintf(line, sizeof(line), "Opening: %s. Pull: %s%s. Threat: %s. Curses %s, camp %s, gear %s.",
            opening.empty() ? "none" : opening.c_str(), PullText(profile),
            userMainTank && profile.pull != PB_BOSS_PULL_NONE ? " (you are main tank: no bot pull, timer from your first hit)" : "",
            ThreatText(profile).c_str(), profile.curses ? "on" : "off", profile.camp ? "on" : "off", GearText(profile.gear));
        SendSysMessage(line);
        PSendSysMessage("Spots: %s.", spots.empty() ? "none (.partybot spot save <name>)" : spots.c_str());
        // 37 Patchwerk: the rules in one line (also in the log: the self-test runner reads boss info from there).
        if (profile.extras.patch)
        {
            std::string const rules = "Patchwerk rules: soakers = tanks in his melee reach he does not attack (3 needed: OT1-OT3, OT4 "
                "takes a dead tank's spot). Off-tanks and ranged stay below the MT, melee below the lowest soaker; fewer than 3 soakers "
                "or a melee above one: melee wait on spot meleeout. Healjob healers heal the tank on their tank's spot.";
            SendSysMessage(rules.c_str());
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Profile] %s: boss info %s: %s", pPlayer->GetName(), profile.name.c_str(), rules.c_str());
        }
        // 2026-11-17 (user Chromaggus): which 2 breaths this instance has.
        std::string const breaths = PartyBotAI::GetBreathText(pPlayer->GetMapId() == profile.mapId ? pPlayer->GetMap() : nullptr, profile.extras);
        if (!breaths.empty())
        {
            PSendSysMessage("%s.", breaths.c_str());
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Profile] %s: %s", pPlayer->GetName(), breaths.c_str());
        }
        for (auto const& note : profile.notes)
            PSendSysMessage("Note: %s", note.c_str());
        if (pState->goSweep)
            SendSysMessage("Boss go: waiting for the sweep, then the pull.");
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Profile] %s: info %s: opening %s, pull %s, threat %s, curses %s, camp %s, gear %s, spots %s",
            pPlayer->GetName(), profile.name.c_str(), opening.empty() ? "none" : opening.c_str(), PullText(profile),
            ThreatText(profile).c_str(), profile.curses ? "on" : "off", profile.camp ? "on" : "off", GearText(profile.gear),
            spots.empty() ? "none" : spots.c_str());
        return true;
    }

    // 23: .partybot boss dpswait <s> | otwait <s|default>: timings saved in the active profile, used from
    // the next pull. dpswait = the pull timer of the others (pull tank/hostile); otwait = off-tanks attack
    // once he is on a tank that long (default: 3 s or the tank's 1.5x threat lead).
    if (word == "dpswait" || word == "otwait")
    {
        if (!active)
        {
            SendSysMessage("No boss profile is active: .partybot boss <name> first.");
            SetSentErrorMessage(true);
            return false;
        }
        std::string value;
        if (char* arg = ExtractArg(&args))
            value = arg;
        std::transform(value.begin(), value.end(), value.begin(), ::tolower);
        bool const dps = word == "dpswait";
        int32 seconds = -3;
        if (!dps && value == "default")
            seconds = -1;
        else if (!value.empty() && std::all_of(value.begin(), value.end(), ::isdigit))
            seconds = std::atoi(value.c_str());
        // 23 (user 2026-11-14): +N / -N changes the current value (buttons); otwait default counts as 3 s.
        else if (value.size() > 1 && (value[0] == '+' || value[0] == '-') &&
                 std::all_of(value.begin() + 1, value.end(), ::isdigit))
        {
            int32 const current = dps ? int32(profile.pullSeconds) : (profile.otWaitSeconds < 0 ? 3 : profile.otWaitSeconds);
            seconds = std::max(dps ? 1 : 0, std::min(dps ? 120 : 25, current + std::atoi(value.c_str())));
        }
        if (dps ? (seconds < 1 || seconds > 120) : (seconds < -1 || seconds > 25))
        {
            SendSysMessage(dps ? "Use .partybot boss dpswait <1-120 seconds>." : "Use .partybot boss otwait <0-25 seconds> (or default).");
            SetSentErrorMessage(true);
            return false;
        }
        if (!PartyBotAI::SetActiveBossWaits(leaderGuid, dps ? seconds : -2, dps ? -2 : seconds))
        {
            SendSysMessage("Could not write the profile file.");
            SetSentErrorMessage(true);
            return false;
        }
        PartyBotAI::GetActiveBossProfile(leaderGuid, profile);
        char line[256];
        snprintf(line, sizeof(line), "Boss profile %s: %s. Used from the next pull.%s", profile.name.c_str(), PullText(profile),
            dps && profile.pull == PB_BOSS_PULL_NONE ? " (pull is none: the DPS wait is not used)" : "");
        SendSysMessage(line);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Profile] %s: %s", pPlayer->GetName(), line);
        return true;
    }

    // 23 (user 2026-11-14): .partybot boss reset [name]: the boss back on his spawn spot as before the
    // fight. The profile's resetdata lines set the instance data first (Vael: not killed, intro done), then
    // the boss respawns: an existing one despawns and respawns in 1 s, one the instance deleted (saved as
    // killed) is loaded again. Spawn position and facing come from the world DB, never changed here.
    if (word == "reset")
    {
        PartyBotBossProfile resetProfile = profile;
        bool found = active;
        if (char* arg = ExtractArg(&args))
        {
            std::string name = arg;
            std::transform(name.begin(), name.end(), name.begin(), ::tolower);
            std::string problems;
            found = PartyBotAI::LoadBossProfile(pPlayer->GetMapId(), name, resetProfile, problems);
        }
        if (!found)
        {
            SendSysMessage("No boss profile: use .partybot boss reset <name>, e.g. .partybot boss reset vaelastrasz.");
            SetSentErrorMessage(true); // 28 stage 4: a guided step sees the failure
            return false;
        }
        Map* pMap = pPlayer->GetMap();
        if (pMap->GetId() != resetProfile.mapId || !pMap->IsDungeon())
        {
            SendSysMessage("Go into the boss's instance first.");
            SetSentErrorMessage(true); // 28 stage 4: a guided step sees the failure
            return false;
        }
        if (InstanceData* pInstance = pMap->GetInstanceData())
        {
            for (auto const& data : resetProfile.resetData)
                pInstance->SetData(data.first, data.second);
            // 28 stage 4: never save an empty state text (it would mark every boss of the instance not done).
            if (!resetProfile.resetData.empty() && pInstance->Save() && *pInstance->Save())
                pInstance->SaveToDB();
        }
        // 2026-11-17 (Chromaggus plan line resetdoor): his cage door and the lever back to their spawn state (closed), so the
        // respawned boss stays in his cage until the lever is used again.
        std::string doorText;
        for (uint32 doorEntry : resetProfile.extras.resetDoors)
        {
            uint32 found = 0, closed = 0;
            auto worker = [&](GameObjectDataPair const& pair)
            {
                if (pair.second.id != doorEntry || pair.second.position.mapId != pMap->GetId())
                    return false;
                ++found;
                if (GameObject* pGo = pMap->GetGameObject(ObjectGuid(HIGHGUID_GAMEOBJECT, doorEntry, pair.first)))
                {
                    // 2026-11-17 21:2x (user: "cant even open his cage now after reset"): a used lever without an auto-close
                    // time stays GO_ACTIVATED with GO_FLAG_IN_USE, so Use() ignores it; back to usable as at spawn.
                    pGo->RemoveFlag(GAMEOBJECT_FLAGS, GO_FLAG_IN_USE);
                    pGo->SetLootState(GO_READY);
                    pGo->SetGoState(pair.second.go_state);
                    ++closed;
                }
                return false;
            };
            sObjectMgr.DoGOData(worker);
            doorText += (doorText.empty() ? "" : ", ") + std::to_string(doorEntry) + (closed ? " reset" : found ? " not loaded" : " not on this map");
        }
        // 34 (user 2026-11-21 "cant even start sapph": the bones are a one-charge trap): Sapphiron has no spawn, he is summoned. Reset
        // = he forms the way his bones do it (instance data TYPE_SAPPHIRON 13 = SPECIAL 4: summoned 22 s later, instance_naxxramas.cpp),
        // only when he is neither here nor forming already (never a second Sapphiron). Also after a kill.
        // 34 (user 2026-11-21: "after wipe he is still spawned, he is supposed to be in skeleton pieces"; no reset button): B-Reset =
        // Sapphiron gone, his bones (the birth trap, its saved spawn in this map) back, encounter NOT_STARTED. The bones form him
        // again (with their animation) when a bot comes within 80 yd (GMs never do).
        GameObject* pBones = nullptr;
        uint32 bonesDbGuid = 0;
        if (resetProfile.extras.sapph)
        {
            auto worker = [&](GameObjectDataPair const& pair)
            {
                if (pair.second.id == 181356 && pair.second.position.mapId == pMap->GetId()) // GO_SAPPHIRON_SPAWN
                {
                    bonesDbGuid = pair.first;
                    pBones = pMap->GetGameObject(ObjectGuid(HIGHGUID_GAMEOBJECT, 181356, pair.first));
                }
                return bonesDbGuid != 0;
            };
            sObjectMgr.DoGOData(worker);
        }
        if (resetProfile.extras.sapph)
        {
            InstanceData* pInstance = pMap->GetInstanceData();
            uint32 gone = 0;
            std::list<Creature*> bosses;
            pPlayer->GetCreatureListWithEntryInGrid(bosses, resetProfile.entry, 300.0f);
            for (Creature* pBoss : bosses)
                if (pBoss->IsAlive())
                {
                    pBoss->ForcedDespawn(0);
                    ++gone;
                }
            if (pInstance)
                pInstance->SetData(13, 0); // TYPE_SAPPHIRON = NOT_STARTED (also after a kill: practice again)
            bool bonesBack = false;
            // Used bones keep a 7 day respawn time (saved; after a restart they are not loaded at all): cleared, loaded again.
            if (!pBones && bonesDbGuid)
            {
                pMap->GetPersistentState()->SaveGORespawnTime(bonesDbGuid, 0);
                pBones = pMap->LoadGameObjectSpawn(bonesDbGuid);
            }
            if (pBones)
            {
                if (!pBones->isSpawned())
                    pBones->Respawn();
                bonesBack = true;
            }
            PSendSysMessage("Sapphiron reset: %s, encounter reset. %s", gone ? "he is gone" : "he was not here",
                bonesBack ? "His bones are back: Get in position walks the raid in, the bones wake him (22 s)." :
                "His bones could not be loaded here (log).");
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Profile] %s: Sapphiron reset: %u despawned, bones %s", pPlayer->GetName(), gone,
                bonesBack ? "back" : "not found");
            return true;
        }
        // 2026-11-24 (user: one Ready button after a wipe): Four Horsemen = all 4 back on their spawn spots, the same as their own
        // wipe reset (encounter FAIL: the dead ones respawn, boss_four_horsemen.cpp / instance_naxxramas.cpp), then each living one
        // respawns there at once (no walk home); their spirits and Blaumeux's Void Zones are removed.
        if (resetProfile.extras.fhm)
        {
            if (InstanceData* pInstance = pMap->GetInstanceData())
                pInstance->SetData(8, 2); // TYPE_FOUR_HORSEMEN = FAIL
            std::string bossText;
            for (uint32 entry : { 16064u, 16062u, 16063u, 16065u })
            {
                ObjectGuid const guid = sObjectMgr.GetOneCreatureByEntry(entry);
                char const* how = "no spawn on this map";
                if (Creature* pHorseman = guid.IsEmpty() ? nullptr : pMap->GetCreature(guid))
                {
                    pHorseman->ResetHomePosition();
                    if (pHorseman->IsAlive())
                        pHorseman->ForcedDespawn(0, 1);
                    else
                        pHorseman->Respawn();
                    how = "respawns";
                }
                else if (!guid.IsEmpty())
                {
                    pMap->GetPersistentState()->SaveCreatureRespawnTime(guid.GetCounter(), 0);
                    Creature* pNew = new Creature;
                    if (pNew->LoadFromDB(guid.GetCounter(), pMap, true))
                    {
                        pMap->Add(pNew);
                        how = "loaded again";
                    }
                    else
                    {
                        delete pNew;
                        how = "could not be loaded";
                    }
                }
                CreatureInfo const* pInfo = sObjectMgr.GetCreatureTemplate(entry);
                bossText += (bossText.empty() ? "" : ", ") + std::string(pInfo ? pInfo->name : "?") + " " + how;
            }
            uint32 removed = 0;
            for (uint32 entry : { 16775u, 16776u, 16777u, 16778u, 16697u }) // the 4 spirits, Void Zone
            {
                std::list<Creature*> found;
                pPlayer->GetCreatureListWithEntryInGrid(found, entry, 300.0f);
                for (Creature* pFound : found)
                {
                    pFound->ForcedDespawn();
                    ++removed;
                }
            }
            std::string const text = "Four Horsemen reset: " + bossText + "; " + std::to_string(removed) +
                " spirit(s) / Void Zone(s) removed, encounter reset.";
            SendSysMessage(text.c_str());
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Profile] %s: %s", pPlayer->GetName(), text.c_str());
            return true;
        }
        // 39 C'Thun (plan line cthun): the Eye has no spawn (C'Thun summons it). His script resets the whole fight 5 s after every
        // player left combat (boss_cthun.cpp cthunAI: EnterEvadeMode, wipeRespawnEyeTimer -> CheckRespawnEye): nothing to do here,
        // only not while he still fights (Ready waits then).
        if (resetProfile.extras.cthun)
        {
            ObjectGuid const cthunGuid = sObjectMgr.GetOneCreatureByEntry(15727);
            Creature* pCthun = cthunGuid.IsEmpty() ? nullptr : pMap->GetCreature(cthunGuid);
            bool const fighting = pCthun && pCthun->IsAlive() && pCthun->IsInCombat();
            std::string const text = fighting ? "C'Thun reset: he still fights - wait until everyone is out of combat (his script resets "
                "the fight 5 s later), then press again." : std::string("C'Thun reset: nothing to do (his script resets the fight and the "
                "Eye 5 s after a wipe); C'Thun ") + (!pCthun ? "not loaded" : pCthun->IsAlive() ? "waiting" : "dead") + ".";
            SendSysMessage(text.c_str());
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Profile] %s: %s", pPlayer->GetName(), text.c_str());
            if (fighting)
            {
                SetSentErrorMessage(true); // a guided step / Ready sees the failure
                return false;
            }
            return true;
        }
        ObjectGuid const bossGuid = sObjectMgr.GetOneCreatureByEntry(resetProfile.entry);
        CreatureData const* pData = bossGuid.IsEmpty() ? nullptr : sObjectMgr.GetCreatureData(bossGuid.GetCounter());
        if (!pData || pData->position.mapId != pMap->GetId())
        {
            PSendSysMessage("Boss %u has no spawn on this map.", resetProfile.entry);
            SetSentErrorMessage(true); // 28 stage 4: a guided step sees the failure
            return false;
        }
        char const* how;
        if (Creature* pBoss = pMap->GetCreature(bossGuid))
        {
            // 2026-11-17 (user Chromaggus: "I reset 20 times and he is still outside his cage"): his script moves his home out of
            // the cage when the door opens; the respawn uses the home. Back to the spawn spot from the world DB first.
            pBoss->ResetHomePosition();
            if (pBoss->IsAlive())
                pBoss->ForcedDespawn(0, 1);
            else
                pBoss->Respawn();
            how = "respawns";
        }
        else
        {
            pMap->GetPersistentState()->SaveCreatureRespawnTime(bossGuid.GetCounter(), 0);
            Creature* pNew = new Creature;
            if (!pNew->LoadFromDB(bossGuid.GetCounter(), pMap, true))
            {
                delete pNew;
                SendSysMessage("Boss reset failed: could not load him.");
                SetSentErrorMessage(true); // 28 stage 4: a guided step sees the failure
                return false;
            }
            pMap->Add(pNew);
            how = "loaded again";
        }
        // 2026-11-19 Twin Emperors: the twin (plan line twins) respawns too.
        if (uint32 const twin = resetProfile.extras.twinsCaster)
        {
            ObjectGuid const twinGuid = sObjectMgr.GetOneCreatureByEntry(twin);
            if (Creature* pTwin = twinGuid.IsEmpty() ? nullptr : pMap->GetCreature(twinGuid))
            {
                pTwin->ResetHomePosition();
                if (pTwin->IsAlive())
                    pTwin->ForcedDespawn(0, 1);
                else
                    pTwin->Respawn();
            }
            else if (!twinGuid.IsEmpty())
                pMap->GetPersistentState()->SaveCreatureRespawnTime(twinGuid.GetCounter(), 0);
        }
        std::string dataText;
        for (auto const& data : resetProfile.resetData)
            dataText += (dataText.empty() ? "" : ", ") + std::to_string(data.first) + "=" + std::to_string(data.second);
        char line[300];
        snprintf(line, sizeof(line), "Boss %s reset: %s on his spawn spot (%.2f %.2f %.2f facing %.2f), instance data %s%s%s.",
            resetProfile.name.c_str(), how, pData->position.x, pData->position.y, pData->position.z, pData->position.o,
            dataText.empty() ? "unchanged" : dataText.c_str(), doorText.empty() ? "" : ", doors ", doorText.c_str());
        SendSysMessage(line);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Profile] %s: %s", pPlayer->GetName(), line);
        return true;
    }

    if (word == "go")
    {
        if (!active)
        {
            SendSysMessage("No boss profile is active: come near the boss, or .partybot boss <name>.");
            SetSentErrorMessage(true);
            return false;
        }
        // 28 stage 4 (user 2026-11-16: "I watch in GM"): boss go keeps your GM mode (GM = you watch, enemies ignore you).
        if (pPlayer->IsGameMaster())
            SendSysMessage("Boss go in GM mode: you watch, enemies ignore you (.gm off to play).");
        Creature* pBoss = GetStateBoss(pPlayer, *pState);
        // 28 stage 4 (user 15:40: "Firemaw has not come within 60 yd" - he patrols): the boss of this instance, wherever he is.
        if (!pBoss)
        {
            ObjectGuid const guid = sObjectMgr.GetOneCreatureByEntry(profile.entry);
            Creature* pFound = guid.IsEmpty() ? nullptr : pPlayer->GetMap()->GetCreature(guid);
            if (pFound && pFound->IsAlive())
            {
                pState->bossGuid = pFound->GetObjectGuid();
                pBoss = pFound;
            }
        }
        if (!pBoss || !pBoss->IsAlive())
        {
            // 28 stage 4: one plain sentence why (the panel's Boss Go step shows it).
            CreatureInfo const* pInfo = sObjectMgr.GetCreatureTemplate(profile.entry);
            std::string const bossName = pInfo ? pInfo->name : "The boss";
            InstanceData* pSapphInstance = profile.extras.sapph ? pPlayer->GetMap()->GetInstanceData() : nullptr;
            if (profile.extras.sapph && pSapphInstance && pSapphInstance->GetData(13) == 4) // TYPE_SAPPHIRON SPECIAL = forming
                SendSysMessage("Sapphiron is forming from his bones (22 s after the first bot came near): press B-Go again when he stands.");
            else if (profile.extras.sapph)
                SendSysMessage("Sapphiron is not here: press B-Reset (his bones come back), then Get in position (the raid walking in wakes him).");
            else if (pBoss)
                PSendSysMessage("%s is dead: reset him first (Reset boss).", bossName.c_str());
            else
                PSendSysMessage("%s is not in this instance (dead or not loaded): press Reset boss.", bossName.c_str());
            SetSentErrorMessage(true);
            return false;
        }
        if (pBoss->IsInCombat())
        {
            PSendSysMessage("%s is already fighting.", pBoss->GetName());
            SetSentErrorMessage(true);
            return false;
        }
        pState->goSweep = false;
        // 23: raid consumables (flask; auto = Blackwing Lair only). 28 stage 4: normally already taken at Get in
        // position (buffs present = skipped); the pulling bot drops its queue when its pull starts (no potions before it).
        for (auto const& bot : GetLeaderBots(pPlayer))
            bot.second->QueueConsumes("boss go");
        // 23: healer jobs from the profile's heal line (tank: priests first; bomb: druids first; rest raid).
        {
            std::vector<std::pair<Player*, PartyBotAI*>> healers;
            for (auto const& bot : GetLeaderBots(pPlayer))
                if (bot.second->GetRole() == ROLE_HEALER)
                {
                    bot.second->SetHealJob(profile.healTank || profile.healBomb ? PB_HEAL_JOB_RAID : PB_HEAL_JOB_NONE);
                    healers.push_back(bot);
                }
            std::sort(healers.begin(), healers.end(), [](auto const& a, auto const& b) { return a.first->GetGUIDLow() < b.first->GetGUIDLow(); });
            std::set<Player*> picked;
            auto const pick = [&](uint8 count, std::initializer_list<uint8> classes, uint8 job)
            {
                std::string names;
                for (uint8 cls : classes)
                    for (auto const& healer : healers)
                        if (count && healer.first->GetClass() == cls && !picked.count(healer.first) &&
                            !healer.second->IsMeleeHealer()) // 28 stage 4: melee-side healers keep their group
                        {
                            healer.second->SetHealJob(job);
                            picked.insert(healer.first);
                            names += (names.empty() ? "" : ", ") + std::string(healer.first->GetName());
                            --count;
                        }
                return names.empty() ? std::string("none") : names;
            };
            if (profile.healTank || profile.healBomb)
            {
                std::string const tank = pick(profile.healTank, { CLASS_PRIEST, CLASS_SHAMAN, CLASS_DRUID }, PB_HEAL_JOB_TANK);
                std::string const bomb = pick(profile.healBomb, { CLASS_DRUID, CLASS_SHAMAN, CLASS_PRIEST }, PB_HEAL_JOB_BOMB);
                PSendSysMessage("Healers: tank %s; bomb %s; %u on the raid.", tank.c_str(), bomb.c_str(),
                    uint32(healers.size() - picked.size()));
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Heal] %s: healer jobs: tank %s; bomb %s; %u raid", pPlayer->GetName(),
                    tank.c_str(), bomb.c_str(), uint32(healers.size() - picked.size()));
            }
        }
        // 2026-11-19 23:2x (test: B-Teleport turned the plan on before Add Raid: "Twins seats: no group", the warlocks got no seats
        // and no sr gear): boss go assigns the twins seats again (bots added since), before the gear.
        if (profile.extras.twinsMelee)
            SendSysMessage(AssignTwinsSlots(pPlayer).c_str());
        std::string const gear = ApplyProfileGear(pPlayer, *pState); // bots added or revived since the activation
        if (!gear.empty())
            SendSysMessage(gear.c_str());

        std::string done;
        // 2026-11-18 17:2x (user, Nefarian try 4 item 1: "first trap at Boss Go"): plan line traps on: the side hunters lay their
        // Frost Traps at the spawn points now (out of combat).
        if (profile.extras.trapsLine && profile.extras.trapsOn)
        {
            for (auto const& bot : GetLeaderBots(pPlayer))
                bot.second->ArmNefTraps();
            done += "side hunters lay Frost Traps at the spawn points; ";
        }
        for (auto const& step : profile.opening)
        {
            if (step == "comestay")
            {
                for (auto const& bot : GetLeaderBots(pPlayer))
                    bot.second->OrderHoldSpot(pPlayer->GetMapId(), pPlayer->GetPositionX(), pPlayer->GetPositionY(), pPlayer->GetPositionZ());
                done += "bots come to you and stay; ";
            }
            else if (step == "stealth")
            {
                uint32 rogues = 0;
                for (auto const& bot : GetLeaderBots(pPlayer))
                    if (bot.first->GetClass() == CLASS_ROGUE)
                    {
                        bot.second->SetStealthOrder(true);
                        ++rogues;
                    }
                done += std::to_string(rogues) + " rogue(s) stealth; ";
            }
            else if (step == "sweep")
            {
                std::string const text = PartyBotAI::StartSweep(pPlayer);
                if (!text.empty() && text[0] == '!')
                {
                    if (text.find("No armed device") == std::string::npos)
                    {
                        PSendSysMessage("%sOpening stopped at the sweep: %s", done.c_str(), text.c_str() + 1);
                        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Profile] %s: boss go stopped at the sweep: %s", pPlayer->GetName(), text.c_str() + 1);
                        SetSentErrorMessage(true);
                        return false;
                    }
                    done += "no armed device to disarm; ";
                }
                else
                {
                    pState->goSweep = true;
                    pState->goStart = WorldTimer::getMSTime();
                    done += "sweep starts (" + text + "); ";
                }
            }
        }
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Profile] %s: boss go %s: %s", pPlayer->GetName(), profile.name.c_str(),
            done.empty() ? "no opening steps" : done.c_str());
        // User 2026-11-29 (rule, every boss plan): the pull starts now: priests shield the tanks (PartyBotAI::UpdatePullShield).
        if (!pState->goSweep)
            PartyBotAI::MarkBossGo(pPlayer->GetObjectGuid());
        if (pState->goSweep)
        {
            PSendSysMessage("Boss go: %sthe pull (%s) follows once the sweep is done.", done.c_str(), PullText(profile));
            return true;
        }
        // 2026-11-19 Twin Emperors: the plan's clear creatures die first (Anubisath Defenders would join the fight); step 1 = buffs
        // (Shadow Protection on all, Demon Armor on the warlock tanks), the pull follows by itself (leader update).
        if (!profile.extras.clearEntries.empty())
            if (uint32 const killed = ClearPlanCreatures(pPlayer, profile))
                done += std::to_string(killed) + " creature(s) of the clear line killed; ";
        if (profile.extras.twinsMelee)
        {
            std::string const missing = TwinsMissingBuffs(pPlayer);
            if (!missing.empty())
            {
                pState->twinsBuffStart = WorldTimer::getMSTime();
                PSendSysMessage("Boss go: %sstep 1 buffs (%s); the pull starts by itself when they are done (at most 20 s).", done.c_str(),
                    missing.c_str());
                return true;
            }
        }
        // 35 Kel'Thuzad (plan line kelthuzad, brief A1.4): no pull. The MT (tank slot 1) steps into the start trigger (spot Middle);
        // the raid waits on the Stage until the fight starts, then everyone walks to its phase 1 spot (PartyBotAI::UpdateKelThuzad).
        if (profile.extras.kt)
        {
            InstanceData* pData = pPlayer->GetMap()->GetInstanceData();
            if (pData && pData->GetData(14) != 0) // TYPE_KELTHUZAD: 0 = NOT_STARTED
            {
                SendSysMessage("Boss go: Kel'Thuzad's fight is already running. Wait for the reset (or B-Evade).");
                SetSentErrorMessage(true);
                return false;
            }
            Player* pMt = nullptr;
            for (auto const& bot : GetLeaderBots(pPlayer))
                if (bot.first->IsAlive() && bot.second->GetRole() == ROLE_TANK &&
                    PartyBotAI::GetSlotOf(bot.second->GetTankSlots(), bot.first) == PB_TANK_SLOT_MT)
                    pMt = bot.first;
            bool middle = false;
            for (PartyBotSpot const& spot : PartyBotAI::GetSpots(pPlayer->GetObjectGuid(), pPlayer->GetMapId()))
                middle = middle || spot.name == "anchor_middle";
            if (!pMt || !middle)
            {
                SendSysMessage(!pMt ? "Boss go: no living main tank bot (tank slot 1): nobody can start Kel'Thuzad." :
                    "Boss go: spot Middle is not saved (Spots step).");
                SetSentErrorMessage(true);
                return false;
            }
            PartyBotPlanSwitches switches = PartyBotAI::GetPlanSwitches(pPlayer->GetObjectGuid());
            switches.ktGo = true;
            PartyBotAI::SetPlanSwitches(pPlayer->GetObjectGuid(), switches);
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[KT] %s: B-Go: %s walks into the start trigger", pPlayer->GetName(), pMt->GetName());
            PSendSysMessage("Boss go: %s%s walks into the start trigger (Middle). Everyone else waits on the Stage until the fight starts, "
                "then walks to the middle.", done.c_str(), pMt->GetName());
            return true;
        }
        // 49 Razuvious (plan line razuvious): no generic pull. razpull priest: the first Mind Control priest walks to spot mcpull and controls
        // an understudy once his patrol is far; it taunts him. razpull mt: the MT pulls with Shield Wall (PartyBotAI::UpdateRazuvious).
        if (profile.extras.raz)
        {
            bool pullSpot = false;
            for (PartyBotSpot const& spot : PartyBotAI::GetSpots(pPlayer->GetObjectGuid(), pPlayer->GetMapId()))
                pullSpot = pullSpot || spot.name == "mcpull";
            if (!profile.extras.razPullMt && !pullSpot)
            {
                SendSysMessage("Boss go: spot mcpull is not saved (Spots step).");
                SetSentErrorMessage(true);
                return false;
            }
            PartyBotPlanSwitches switches = PartyBotAI::GetPlanSwitches(pPlayer->GetObjectGuid());
            switches.razGo = true;
            PartyBotAI::SetPlanSwitches(pPlayer->GetObjectGuid(), switches);
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Raz] %s: B-Go (%s pull)", pPlayer->GetName(), profile.extras.razPullMt ? "MT" : "priest");
            PSendSysMessage("Boss go: %s%s", done.c_str(), profile.extras.razPullMt ? "the MT pulls Razuvious with Shield Wall; the first Mind Control takes him over." :
                "the first Mind Control priest walks to spot mcpull, waits until his patrol is far and controls an understudy; it taunts him.");
            return true;
        }
        // 47 Gothik (plan line gothik): no tank pull (he stands on his balcony, 18 yd above the floor). The first live-side mage walks
        // to spot pull and casts at him; his aggro puts the whole room in combat and shuts the combat gate (PartyBotAI::UpdateGothik).
        if (profile.extras.gothik)
        {
            bool pullSpot = false;
            for (PartyBotSpot const& spot : PartyBotAI::GetSpots(pPlayer->GetObjectGuid(), pPlayer->GetMapId()))
                pullSpot = pullSpot || spot.name == "pull";
            std::string const puller = PartyBotAI::GetGothikPullerName(pPlayer->GetGroup(), pPlayer->GetObjectGuid());
            if (!pullSpot || puller.empty())
            {
                SendSysMessage(!pullSpot ? "Boss go: spot pull is not saved (Spots step)." :
                    "Boss go: no living mage on the live side: nobody can pull Gothik.");
                SetSentErrorMessage(true);
                return false;
            }
            PartyBotPlanSwitches switches = PartyBotAI::GetPlanSwitches(pPlayer->GetObjectGuid());
            switches.gothGo = true;
            PartyBotAI::SetPlanSwitches(pPlayer->GetObjectGuid(), switches);
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Gothik] %s: B-Go: %s walks to spot pull and casts at Gothik", pPlayer->GetName(), puller.c_str());
            PSendSysMessage("Boss go: %s%s walks to spot pull and casts at Gothik. Everyone else stays on its side's spot.", done.c_str(),
                puller.c_str());
            return true;
        }
        std::string reply;
        bool const ok = StartProfilePull(pPlayer, profile, pBoss, reply);
        PSendSysMessage("Boss go: %s%s", done.c_str(), reply.c_str());
        if (!ok)
            SetSentErrorMessage(true);
        return ok;
    }

    // .partybot boss [name]: activate (also reloads the file of the active one). No name: the selected
    // creature's profile on this map; a selected boss without one gets a new profile.
    std::string name = word;
    Creature* pSelected = nullptr;
    if (Unit* pUnit = GetSelectedUnit())
        pSelected = pUnit->ToCreature();
    std::vector<std::string> const names = PartyBotAI::ListBossProfiles(pPlayer->GetMapId());
    if (name.empty() && pSelected)
    {
        for (auto const& candidate : names)
        {
            PartyBotBossProfile loaded;
            std::string ignored;
            if (PartyBotAI::LoadBossProfile(pPlayer->GetMapId(), candidate, loaded, ignored) && loaded.entry == pSelected->GetEntry())
            {
                name = candidate;
                break;
            }
        }
        if (name.empty())
        {
            // New profile for the selected boss: name = its first name word, lower case (Broodlord Lashlayer -> broodlord).
            std::string first = pSelected->GetName();
            first = first.substr(0, first.find(' '));
            first.erase(std::remove_if(first.begin(), first.end(), [](char c) { return !std::isalnum(uint8(c)); }), first.end());
            std::transform(first.begin(), first.end(), first.begin(), ::tolower);
            if (first.empty() || std::find(names.begin(), names.end(), first) != names.end())
                first += std::to_string(pSelected->GetEntry());
            PartyBotBossProfile created;
            created.name = first;
            created.mapId = pPlayer->GetMapId();
            created.entry = pSelected->GetEntry();
            uint8 stop = 0, start = 0;
            if (sPlayerBotMgr.GetThreatCap(stop, start))
            {
                created.capStop = stop;
                created.capStart = start;
            }
            else
                created.threat = PB_THREAT_OFF;
            if (!PartyBotAI::WriteBossProfile(created))
            {
                SendSysMessage("Could not write the new profile file (server folder\\bosses).");
                SetSentErrorMessage(true);
                return false;
            }
            PSendSysMessage("New boss profile %s for %s (file %s), default settings. Save its spots with .partybot spot save <name>.",
                created.name.c_str(), pSelected->GetName(), PartyBotAI::GetBossProfileFile(created.mapId, created.name).c_str());
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Profile] %s: new profile %s for %s", pPlayer->GetName(), created.name.c_str(),
                CombatBotBaseAI::GetLogName(pSelected).c_str());
            name = created.name;
        }
    }
    else if (name.empty())
    {
        if (active)
        {
            char info[] = "info";
            return HandlePartyBotBossCommand(info);
        }
        std::string list;
        for (auto const& candidate : names)
            list += (list.empty() ? "" : ", ") + candidate;
        PSendSysMessage("Usage: .partybot boss [name] | go | info | off. Select a boss (or give a name) to switch its profile on. Profiles on this map: %s.",
            list.empty() ? "none" : list.c_str());
        return true;
    }
    else
    {
        // A name: exact, else the only profile starting with it.
        if (std::find(names.begin(), names.end(), name) == names.end())
        {
            std::vector<std::string> matches;
            for (auto const& candidate : names)
                if (candidate.compare(0, name.size(), name) == 0)
                    matches.push_back(candidate);
            if (matches.size() != 1)
            {
                std::string list;
                for (auto const& candidate : names)
                    list += (list.empty() ? "" : ", ") + candidate;
                PSendSysMessage("No single boss profile \"%s\" on this map. Profiles here: %s.", name.c_str(), list.empty() ? "none" : list.c_str());
                SetSentErrorMessage(true);
                return false;
            }
            name = matches.front();
        }
    }

    PartyBotBossProfile loaded;
    std::string problems;
    if (!PartyBotAI::LoadBossProfile(pPlayer->GetMapId(), name, loaded, problems))
    {
        PSendSysMessage("Could not read %s.", PartyBotAI::GetBossProfileFile(pPlayer->GetMapId(), name).c_str());
        SetSentErrorMessage(true);
        return false;
    }
    Creature* pBoss = pSelected && pSelected->GetEntry() == loaded.entry ? pSelected : FindProfileBoss(pPlayer, loaded.entry, std::max(loaded.radius, 60.0f));
    ActivateBossProfile(pPlayer, loaded, pBoss, pBoss ? "by command" : "by command; boss not near yet", problems);
    return true;
}

// ---------------------------------------------------------------------------------------------
// 28 Boss Planner (client addon BossPlanner sends these; every command answers in chat). Plans = the boss
// profile files with "planspot" lines (bosses\<map>_<name>.txt). Lines starting with "BP~" are data for the
// panel (it hides them), fields split by ~: BP~reset, BP~plan~<map>~<name>~<title>, BP~spot~<map>~<name>~<spot>~<style>~ok/missing~<label>,
// BP~state~<map>~<name>~<spot>~ok/missing, BP~done~<plan with markers shown or ->.
//   .partybot plan sync                       all plans for the panel
//   .partybot plan check <map> <name>         spots OK / MISSING, settings
//   .partybot plan save <map> <name> <spot>   save the plan spot here (spread: start / stop the run)
//   .partybot plan show <map> <name>          spot markers on / off
//   .partybot plan action <map> <name> <n>    runs the plan's n-th "action" line (boss buttons)
//   .partybot plan target|untarget <map> <name>   spot of the selected bot here (close) / deleted
//   .partybot plan class <map> <name> <class> | unclass <map> <name>   class spot here (close) / all deleted
//   .partybot plan spotgo <map> <name>        every bot to its spot now (plan must be on)
//   .partybot plan panic                      all boss orders end, plan off, bots follow
// Action lines (BP~action~<map>~<name>~<n>~<label>) come with the sync.
static std::string PlanTitle(std::string name)
{
    if (!name.empty())
        name[0] = char(std::toupper(static_cast<unsigned char>(name[0])));
    return name;
}

static std::string ToLowerText(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), ::tolower);
    return text;
}

static void PlanReply(Player* pPlayer, std::string const& text)
{
    ChatHandler(pPlayer).SendSysMessage(text.c_str());
    if (text.compare(0, 3, "BP~") != 0)
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Planner] %s: %s", pPlayer->GetName(), text.c_str());
}

// A plan spot is saved: stacked/close = a spot of that name; spread = every spot of the group with points.
static bool IsPlanSpotSaved(PartyBotPlanSpot const& planSpot, std::vector<PartyBotSpot> const& spots, std::string* styleNote)
{
    for (std::string const& name : PartyBotAI::SplitSpotGroup(planSpot.name))
    {
        auto const itr = std::find_if(spots.begin(), spots.end(), [&name](PartyBotSpot const& s) { return s.name == name; });
        if (itr == spots.end() || (planSpot.style == PB_SPOT_SPREAD && (itr->style != PB_SPOT_SPREAD || itr->points.empty())))
            return false;
        if (styleNote && planSpot.style != PB_SPOT_SPREAD && itr->style != planSpot.style)
            *styleNote += (styleNote->empty() ? "" : ", ") + name + " is saved " + (itr->style == PB_SPOT_CLOSE ? "close" : itr->style ==
                PB_SPOT_SPREAD ? "spread" : "stacked") + ", plan says " + (planSpot.style == PB_SPOT_CLOSE ? "close" : "stacked");
    }
    return true;
}

static char const* PlanStyleName(PartyBotSpotStyle style)
{
    return style == PB_SPOT_CLOSE ? "close" : style == PB_SPOT_SPREAD ? "spread" : "stacked";
}

static std::string PlanStateLine(uint32 mapId, std::string const& plan, std::string const& spot, bool saved);

static std::string FormatYards(float yards)
{
    char text[32];
    snprintf(text, sizeof(text), "%.1f yd", yards);
    return text;
}

// 28 stage 2: settings, switches and phase of one plan for the panel (BP~set / BP~switch / BP~phase lines).
// BP~set~<map>~<name>~<key>~num~<value>~<min>~<max>~<label> | ~bool~on/off~~~<label> | ~choice~<value>~<a,b,..>~~<label>
static void SendPlanSettings(Player* pLeader, PartyBotBossProfile const& plan, bool active)
{
    std::string const prefix = "BP~set~" + std::to_string(plan.mapId) + "~" + plan.name + "~";
    auto num = [&](char const* key, int32 value, int32 low, int32 high, char const* label)
    {
        PlanReply(pLeader, prefix + key + "~num~" + std::to_string(value) + "~" + std::to_string(low) + "~" + std::to_string(high) + "~" + label);
    };
    auto flag = [&](char const* key, bool on, char const* label)
    {
        PlanReply(pLeader, prefix + key + "~bool~" + (on ? "on" : "off") + "~~~" + label);
    };
    PlanReply(pLeader, "BP~setreset~" + std::to_string(plan.mapId) + "~" + plan.name);
    if (plan.pull != PB_BOSS_PULL_NONE)
        num("pull", int32(plan.pullSeconds), 1, 60, "Pull timer s");
    if (plan.pull == PB_BOSS_PULL_TANK)
        num("healwait", std::max(plan.healWaitSeconds, 0), 0, 30, "Healer wait s (0 = all)");
    num("otwait", plan.otWaitSeconds, -1, 25, "OT wait s (-1 = auto)");
    if (plan.hideAura)
    {
        // 2026-11-17 (user): the hide value per group; healers 0 = never; tank rotation stacks (0 = off).
        num("hidetank", plan.HideStacksFor(ROLE_TANK), 1, 30, "Tanks hide at");
        num("hidemelee", plan.HideStacksFor(ROLE_MELEE_DPS), 1, 30, "Melee hide at");
        num("hideranged", plan.HideStacksFor(ROLE_RANGE_DPS), 1, 30, "Ranged hide at");
        num("hidehealer", plan.hideHealerStacks, 0, 30, "Healers hide at (0 = never)");
        if (plan.tanksOnSpot)
            num("rotate", plan.rotateStacks, 0, 30, "Tank rotation at stacks (0 = off)");
    }
    if (plan.threat == PB_THREAT_CAP)
    {
        num("capstop", plan.capStop, 10, 150, "Threat stop %");
        num("capstart", plan.capStart, 0, plan.capStop, "Threat start % (= stop: below stop)");
    }
    // 2026-11-17 Chromaggus: hide before the breath per group, how early; school switch on Shimmer.
    PartyBotPlanExtras const& ex = plan.extras;
    if (!ex.hideCastSpells.empty())
    {
        num("hidecastahead", ex.hideCastAhead, 1, 10, "Hide before breath s");
        flag("hidecasttank", ex.hideCastTank, "Off-tanks hide (breath)");
        flag("hidecastmelee", ex.hideCastMelee, "Melee hide (breath)");
        flag("hidecastranged", ex.hideCastRanged, "Ranged hide (breath)");
        flag("hidecasthealer", ex.hideCastHealer, "Healers hide (breath)");
    }
    if (!ex.shimmer.empty())
        flag("shimmer", ex.shimmerOn, "School switch (Shimmer)");
    if (plan.pull == PB_BOSS_PULL_TANK && plan.pullOnSpot)
        num("dpsdelay", int32(ex.dpsDelaySeconds), 0, 60, "DPS start after s (pull)");
    // 2026-11-18 Nefarian (user: every value I may change in the panel).
    if (ex.phase2Entry)
        num("dpsdelay", int32(ex.dpsDelaySeconds), 0, 30, "DPS start after s (landing)");
    if (ex.pauseCallPct)
    {
        flag("pausecall", ex.pauseCallOn, "Nef pause");
        num("pausecallpct", int32(ex.pauseCallPct), 1, 99, "Nef pause at %");
    }
    if (ex.fearSpell)
    {
        num("fearahead", int32(ex.fearAhead), 1, 10, "Berserker Rage s before Roar");
        flag("tremor", ex.tremorOn, "Tremor Totem (Roar)");
    }
    if (ex.trapsLine)
        flag("traps", ex.trapsOn, "Nef traps");
    if (ex.sidesOn && ex.phase2Entry)
        num("mthealers", int32(ex.mtHealers), 0, 10, "MT healers");
    // 39 C'Thun (user 2026-11-26: "give me a timer i can play with to make them run in and yard spaced between").
    if (ex.cthun)
    {
        num("cthunrun", int32(ex.cthunRunS), 0, 15, "Raid rides in after s (Eye awake)");
        num("cthungap", int32(ex.cthunGapYd), 0, 30, "Yards between riders (0 = all at once)");
        // User 2026-11-26 ("give me the setting so i can adjust it as well"): the raid spot's point spacing; Save raid spot uses it.
        for (PartyBotPlanSpot const& planSpot : plan.planSpots)
            if (planSpot.style == PB_SPOT_SPREAD && planSpot.name.compare(0, 3, "mt+") == 0)
                num("cthunspread", int32(planSpot.yards + 0.5f), 8, 20, "Raid spot yards (then Save raid spot)");
    }
    // 43 Loatheb (user 2026-11-27: "every tunable value needs a UI control"): own panel section (label prefix "LOATHEB: "; short labels:
    // the panel buttons cut long ones, user screenshot 19:3x). Warlock curses: the existing Settings switch (no duplicate).
    if (ex.loatheb)
    {
        static char const* const orders[] = { "priest", "shaman", "druid" };
        PlanReply(pLeader, prefix + "lqorder~choice~" + orders[ex.lqOrder < 3 ? ex.lqOrder : 0] + "~priest,shaman,druid~~LOATHEB: Queue first");
        num("lqgap", ex.lqGapS, 1, 15, "LOATHEB: Queue gap s");
        num("lqbelow", ex.lqBelowPct, 50, 100, "LOATHEB: Queue heal below %");
        num("lqemerg", ex.lqEmergPct, 0, 60, "LOATHEB: No gap below % (0=off)");
        num("sporegroups", ex.sporeGroups, 0, 8, "LOATHEB: Spore groups (0=off)");
        flag("sporehealers", ex.sporeHealers, "LOATHEB: Spore healers");
        num("sporeahead", ex.sporeAheadS, 0, 10, "LOATHEB: Spore walk s before");
        num("sporewait", ex.sporeWaitS, 0, 15, "LOATHEB: Spore kill latest s");
        flag("shadowpot", ex.loathPot, "LOATHEB: Shadow pot");
        PlanReply(pLeader, prefix + "meleepot~choice~" + (ex.meleeNature ? "nature" : "shadow") + "~shadow,nature~~LOATHEB: Melee pot");
        num("lifepct", ex.lifePct, 10, 70, "LOATHEB: Healthstone below %");
        num("raidheal", ex.raidHealPct, 0, 60, "LOATHEB: Spare heals below % (0=off)");
        num("healdmgmana", ex.healDmgMana, 0, 80, "LOATHEB: Healer damage above mana %");
        num("bandagepct", ex.bandagePct, 0, 90, "LOATHEB: Bandage below % (0=off)");
        flag("bandagestep", ex.bandageStep, "LOATHEB: Melee step-out");
        flag("sporechase", ex.sporeChase, "LOATHEB: Spore follow");
    }
    // 44 Grobbulus (user 2026-11-28: every tunable value a panel control, as on Loatheb): own panel page (label prefix "GROBB: ").
    if (ex.grobb)
    {
        static char const* const pots[] = { "off", "pull", "cd" };
        flag("grobbmelee", ex.grobbMelee, "GROBB: Melee on him");
        flag("grobbleave", ex.grobbMtLeave, "GROBB: Melee leave MT inj");
        flag("grobbcleanse", ex.grobbCleanse, "GROBB: Cleanse at drop");
        num("grobbdrop", ex.grobbDropYd, 15, 30, "GROBB: Drop yd from all");
        num("grobbreach", ex.grobbReachYd, 15, 30, "GROBB: Cleanser within yd");
        num("grobbmargin", ex.grobbMarginYd, 0, 10, "GROBB: Cloud margin yd");
        PlanReply(pLeader, prefix + "naturepot~choice~" + pots[ex.grobbPot < 3 ? ex.grobbPot : 2] + "~off,pull,cd~~GROBB: Nature pot");
    }
    // 45 Anub'Rekhan (every tunable value a panel control): own panel page (label prefix "ANUB: ").
    if (ex.anub)
    {
        static char const* const pots[] = { "off", "pull", "cd" };
        num("anubkitedelay", ex.anubKiteDelayS, 0, 3, "ANUB: Kite delay s");
        num("anubpack", ex.anubPackYd, 0, 1, "ANUB: Pack run (1=on)");
        num("anubmeleeleave", ex.anubMeleeLeaveS, 0, 110, "ANUB: Melee leave s (0=cast)");
        num("anubmeleeback", ex.anubMeleeBackS, 0, 10, "ANUB: Melee back s");
        num("anubgap", ex.anubGapYd, 2, 10, "ANUB: Camp gap yd");
        num("anubg1", ex.anubGuardOt[0], 1, 4, "ANUB: Guard 1 tank OT");
        num("anubg2", ex.anubGuardOt[1], 1, 4, "ANUB: Guard 2 tank OT");
        num("anubg3", ex.anubGuardOt[2], 1, 4, "ANUB: Extra guard OT");
        PlanReply(pLeader, prefix + "naturepot~choice~" + pots[ex.grobbPot < 3 ? ex.grobbPot : 2] + "~off,pull,cd~~ANUB: Nature pot");
    }
    // 46 Heigan (every tunable value a panel control): own panel page (label prefix "HEIGAN: ").
    if (ex.heigan)
    {
        static char const* const pots[] = { "off", "pull", "cd" };
        num("heiganoffset", ex.heiganOffsetMs, 0, 1500, "HEIGAN: Walk after tick ms");
        PlanReply(pLeader, prefix + "heiganp1~choice~" + (ex.heiganP1 ? "all" : "melee") + "~melee,all~~HEIGAN: Phase 1 dancers");
        PlanReply(pLeader, prefix + "heiganreturn~choice~" + (ex.heiganReturn ? "platform" : "mouth") + "~mouth,platform~~HEIGAN: Teleport return");
        num("heigangap", ex.heiganGapYd, 28, 36, "HEIGAN: Mana Burn gap yd");
        if (!ex.grobb && !ex.anub)
            PlanReply(pLeader, prefix + "naturepot~choice~" + pots[ex.grobbPot < 3 ? ex.grobbPot : 2] + "~off,pull,cd~~HEIGAN: Nature pot");
    }
    // 49 Razuvious (every tunable value a panel control): own panel page (label prefix "RAZ: "). Hide timing / groups: the existing controls.
    if (ex.raz)
    {
        num("razmc1", ex.razMc1, 1, 5, "RAZ: MC priest 1");
        num("razmc2", ex.razMc2, 1, 5, "RAZ: MC priest 2");
        num("razahead", ex.razAheadS, 5, 30, "RAZ: Next MC at s left");
        num("razswap", ex.razSwapS, 2, 15, "RAZ: Swap at s left");
        num("razswappct", ex.razSwapPct, 0, 60, "RAZ: Swap below hp %");
        PlanReply(pLeader, prefix + "razpull~choice~" + (ex.razPullMt ? "mt" : "priest") + "~priest,mt~~RAZ: Pull");
    }
    // 48 Faerlina (every tunable value a panel control): own panel page (label prefix "FAERLINA: ").
    if (ex.faer)
    {
        num("faermc", ex.faerMcPriest, 1, 5, "FAERLINA: MC priest number");
        num("faerahead", ex.faerAheadS, 3, 20, "FAERLINA: MC s before Enrage");
        PlanReply(pLeader, prefix + "faerembrace~choice~" + (ex.faerEmbraceNow ? "now" : "after") + "~after,now~~FAERLINA: Embrace when");
        num("faerstop", ex.faerStopPct, 0, 90, "FAERLINA: Worship hit stop %");
    }
    // 47 Gothik (every tunable value a panel control): own panel page (label prefix "GOTHIK: ").
    if (ex.gothik)
    {
        static char const* const live[] = { "rider", "dk", "trainee" };
        static char const* const dead[] = { "trainee", "rider", "dk", "horse" };
        num("gothdeadtanks", ex.gothDeadTanks, 1, 3, "GOTHIK: Dead tanks");
        num("gothdeadheal", ex.gothDeadHeal, 2, 8, "GOTHIK: Dead healers");
        PlanReply(pLeader, prefix + "gothhunters~choice~" + (ex.gothHuntersDead ? "dead" : "live") + "~dead,live~~GOTHIK: Hunters side");
        num("gothhold", ex.gothHold, 0, 20, "GOTHIK: Ghost hold (0=off)");
        PlanReply(pLeader, prefix + "gothlive~choice~" + live[ex.gothLiveFirst < 3 ? ex.gothLiveFirst : 0] + "~rider,dk,trainee~~GOTHIK: Live first");
        PlanReply(pLeader, prefix + "gothdead~choice~" + dead[ex.gothDeadFirst < 4 ? ex.gothDeadFirst : 0] + "~trainee,rider,dk,horse~~GOTHIK: Dead first");
        num("gothdpswait", ex.gothDpsWait, 0, 10, "GOTHIK: DPS wait tp s");
    }
    // User 2026-11-27: threat auto (the plan's threat cap) or timer (no cap; damage dealers stop dpsstop s at a mechanic).
    if (plan.threat == PB_THREAT_CAP || ex.threatTimer)
    {
        PlanReply(pLeader, prefix + "threatmode~choice~" + (ex.threatTimer ? "timer" : "auto") + "~auto,timer~~Threat (auto = cap, timer = stops only)");
        num("dpsstop", int32(ex.dpsStopS), 1, 10, "DPS stop timer s (timer mode)");
    }
    // 2026-11-18 (user round 2: "low HP cooldowns at a panel %, default 20"): plan line lowhp; 0 = off.
    if (ex.lowHpPct || !ex.hideCastSpells.empty())
        num("lowhp", int32(ex.lowHpPct), 0, 50, "Low HP cooldowns at %");
    // 2026-11-17 (user): which 2 breaths this instance has (panel info line).
    std::string const infoPrefix = "BP~info~" + std::to_string(plan.mapId) + "~" + plan.name + "~";
    std::string const breaths = PartyBotAI::GetBreathText(pLeader->GetMapId() == plan.mapId ? pLeader->GetMap() : nullptr, ex);
    if (!breaths.empty())
        PlanReply(pLeader, infoPrefix + breaths);
    // 2026-11-17 (user Chromaggus: "show every assignment and number in the panel; if the raid has fewer of a class, tell me who
    // is missing"): each assignment with the bot that has the number now.
    std::vector<std::pair<Player*, PartyBotAI*>> const bots = GetLeaderBots(pLeader);
    std::string missing;
    auto const who = [&](std::string const& key) -> std::string
    {
        for (auto const& bot : bots)
            if (bot.second->GetNumberName() == key || bot.second->GetClassNumberName() == key)
                return key + " " + bot.first->GetName();
        if (key == "tank" || key == "healer" || key == "dps" || key == "hunter")
            return key;
        missing += (missing.empty() ? "" : ", ") + key;
        return key + " MISSING";
    };
    if (ex.leverEntry)
    {
        uint32 const leverRogue = ex.leverRogue ? ex.leverRogue : 1;
        PlanReply(pLeader, infoPrefix + "Lever: " + who("rogue" + std::to_string(leverRogue)) + "; MT waits on spot mtpull");
        std::string options;
        for (auto const& bot : bots)
            if (bot.first->GetClass() == CLASS_ROGUE)
                options += (options.empty() ? "" : ",") + std::to_string(bot.second->GetClassNumber());
        PlanReply(pLeader, prefix + "leverrogue~choice~" + std::to_string(leverRogue) + "~" + (options.empty() ? std::string("1") : options) +
            "~~Lever rogue");
    }
    for (auto const& job : ex.healJobs)
    {
        std::string line;
        for (auto const& name : job.second)
            line += (line.empty() ? "" : ", ") + who(name);
        std::string slot = job.first;
        std::transform(slot.begin(), slot.end(), slot.begin(), ::toupper);
        PlanReply(pLeader, infoPrefix + slot + " healers: " + line);
    }
    if (ex.loatheb) // 43 Loatheb: spore groups and heal queue slots (Info view)
        for (std::string const& line : PartyBotAI::GetLoathebAssignText(pLeader->GetGroup(), pLeader->GetObjectGuid(), ex))
            PlanReply(pLeader, infoPrefix + line);
    if (ex.anub) // 45 Anub'Rekhan: MT, pack hunter, guard tanks, route, spot gaps (Info view)
        for (std::string const& line : PartyBotAI::GetAnubAssignText(pLeader->GetGroup(), pLeader->GetObjectGuid(), ex))
            PlanReply(pLeader, infoPrefix + line);
    if (ex.heigan) // 46 Heigan: dancers, platform, cleansers, spot checks (Info view)
        for (std::string const& line : PartyBotAI::GetHeiganAssignText(pLeader->GetGroup(), pLeader->GetObjectGuid(), ex))
            PlanReply(pLeader, infoPrefix + line);
    if (ex.gothik) // 47 Gothik: who stands on which side, puller, spot checks (Info view)
        for (std::string const& line : PartyBotAI::GetGothikAssignText(pLeader->GetGroup(), pLeader->GetObjectGuid(), ex))
            PlanReply(pLeader, infoPrefix + line);
    if (ex.raz) // 49 Razuvious: Mind Control order, understudy holds, spot checks (Info view)
        for (std::string const& line : PartyBotAI::GetRazAssignText(pLeader->GetGroup(), pLeader->GetObjectGuid(), ex))
            PlanReply(pLeader, infoPrefix + line);
    if (ex.faer) // 48 Faerlina: Mind Control priest, add tanks, spot checks (Info view)
        for (std::string const& line : PartyBotAI::GetFaerAssignText(pLeader->GetGroup(), pLeader->GetObjectGuid(), ex))
            PlanReply(pLeader, infoPrefix + line);
    if (ex.grobb) // 44 Grobbulus: who hops, follows, camps, cleanses (Info view)
        for (std::string const& line : PartyBotAI::GetGrobbAssignText(pLeader->GetGroup(), pLeader->GetObjectGuid(), ex))
            PlanReply(pLeader, infoPrefix + line);
    if (!plan.healMelee.empty())
    {
        std::string line;
        for (auto const& name : plan.healMelee)
            line += (line.empty() ? "" : ", ") + who(name);
        PlanReply(pLeader, infoPrefix + "Melee healers: " + line);
    }
    for (auto const& cure : ex.cures)
        if (!cure.supplyFor.empty())
        {
            ItemPrototype const* pProto = sObjectMgr.GetItemPrototype(cure.item);
            std::string const itemName = pProto ? pProto->Name1 : std::to_string(cure.item);
            std::string line;
            for (auto const& entry : cure.supplyFor)
            {
                line += (line.empty() ? "" : ", ") + who(entry.first) + " " + std::to_string(entry.second);
                num(("sand_" + entry.first).c_str(), entry.second, 0, 20, (itemName + " " + entry.first).c_str());
            }
            PlanReply(pLeader, infoPrefix + itemName + ": " + line);
        }
    if (!missing.empty())
        PlanReply(pLeader, infoPrefix + "MISSING in the raid: " + missing);
    flag("aoe", !plan.aoeOff, "AoE spells");
    flag("pets", plan.petsOn, "Pets on adds");
    flag("curses", plan.curses, "Warlock curses");
    flag("camp", plan.camp, "Rogue camp");
    std::string options = "auto,me";
    for (auto const& bot : GetLeaderBots(pLeader))
        if (bot.second->GetRole() == ROLE_TANK)
        {
            std::string name = bot.first->GetName();
            std::transform(name.begin(), name.end(), name.begin(), ::tolower);
            options += "," + name;
        }
    if (options.find(plan.mainTank) == std::string::npos)
        options += "," + plan.mainTank;
    PlanReply(pLeader, prefix + "maintank~choice~" + plan.mainTank + "~" + options + "~~Main tank");
    PartyBotPlanSwitches const switches = active ? PartyBotAI::GetPlanSwitches(pLeader->GetObjectGuid()) : PartyBotPlanSwitches();
    std::string const sw = "BP~switch~" + std::to_string(plan.mapId) + "~" + plan.name + "~";
    PlanReply(pLeader, sw + "dpspause~" + (switches.dpsPause ? "on" : "off") + "~Pause DPS");
    PlanReply(pLeader, sw + "nuke~" + (switches.nuke ? "on" : "off") + "~Nuke");
    if (!plan.swapSpells.empty())
        PlanReply(pLeader, sw + "rotation~" + (switches.swapOff ? "off" : "on") + "~Tank rotation");
    // 28 stage 4: melee-side healers (plan line healgroup melee) with the bot that has the number now.
    if (!plan.healMelee.empty())
    {
        std::string list;
        for (auto const& number : plan.healMelee)
        {
            std::string name = "-";
            for (auto const& bot : GetLeaderBots(pLeader))
                if (bot.second->GetRole() == ROLE_HEALER &&
                    (bot.second->GetNumberName() == number || bot.second->GetClassNumberName() == number))
                    name = bot.first->GetName();
            list += (list.empty() ? "" : ",") + number + ":" + name;
        }
        PlanReply(pLeader, "BP~healers~" + std::to_string(plan.mapId) + "~" + plan.name + "~melee~" + list);
    }
    PlanReply(pLeader, "BP~setdone~" + std::to_string(plan.mapId) + "~" + plan.name);
}

// 2026-11-18: a Healer spot save empties the melee healers (PartyBotAI::SaveSpot): the panel gets the plan's settings again.
static void RefreshPlanSettingsAfterSave(Player* pLeader, uint32 mapId, std::string const& planName, std::string const& spotName)
{
    if (spotName != "healer")
        return;
    PartyBotBossProfile active, plan;
    std::string problems;
    if (PartyBotAI::GetActiveBossProfile(pLeader->GetObjectGuid(), active) && active.mapId == mapId && active.name == planName)
        SendPlanSettings(pLeader, active, true);
    else if (PartyBotAI::LoadBossProfile(mapId, planName, plan, problems))
        SendPlanSettings(pLeader, plan, false);
}

// 28 stage 4: the last guided step result per leader (ok, sentence), for the self-test.
static std::map<ObjectGuid, std::pair<bool, std::string>> s_lastStepResult;

// 28 stage 4 guided steps: what a plan step runs: "action" (an action line of the plan, same label), "raid" (Add Raid),
// "spots" (every plan spot saved), "prepare" (Get in position); "unknown" otherwise.
static std::string PlanStepKind(PartyBotBossProfile const& plan, std::string const& step, size_t* pAction = nullptr)
{
    std::string const lower = ToLowerText(step);
    for (size_t i = 0; i < plan.actions.size(); ++i)
        if (ToLowerText(plan.actions[i].first) == lower)
        {
            if (pAction)
                *pAction = i;
            return "action";
        }
    return lower == "add raid" ? "raid" : lower == "spots" ? "spots" : lower == "get in position" ? "prepare" : "unknown";
}

// 28 stage 4 (Firemaw 13:10: spot meleeheal saved on hidemelee = the melee healers never saw anyone to heal): fight spots
// that bots hold in the fight (ranged, healer, meleeheal, their numbered spots and class spots; not tanks, melee, prepare,
// pull or hide spots) must not lie on a hide spot. Returns "<label> is on <hide label>, .." ("" = none).
// The boss's eye height for hide checks. His area spells (Flame Buffet) check sight FROM HIM: his position + his model
// height to the target's position + 1 yd (Spell.cpp area targets: caster->IsWithinLOSInMap(target)). Self-test 14
// (2026-11-16 16:38): the old check from the hider's height up to him + 1 yd passed a spot he saw over (18 stacks).
// 0 = the boss is not in this map within 250 yd (sight cannot be checked).
static float PlanBossEyeHeight(Player* pPlayer, PartyBotBossProfile const& plan, bool inMap)
{
    if (!inMap)
        return 0.0f;
    Creature const* pBoss = pPlayer->FindNearestCreature(plan.entry, 250.0f, true);
    if (!pBoss)
        pBoss = pPlayer->FindNearestCreature(plan.entry, 250.0f, false);
    return pBoss ? pBoss->GetCollisionHeight() : 0.0f;
}

// Check (2026-11-16, measured spots for new bosses): per saved spot (first point of a spread) the facts the fight
// needs, from spot boss: ground under it (same floor, 3 yd), the boss sees it (his eye height -> spot + 1 yd; healers
// and ranged need that, hide spots must not), and whether it lies in his front cone (spot boss -> spot mt, 120 deg,
// 45 yd: breath, Wing Buffet) - only the holding tank (mt) belongs there. "angle" = degrees from his nose.
static std::string PlanSpotGeometry(std::vector<PartyBotSpot> const& spots, Map const* pMap, float eyeHeight)
{
    auto const find = [&spots](char const* name) { auto const itr = std::find_if(spots.begin(), spots.end(),
        [name](PartyBotSpot const& s) { return s.name == name; }); return itr == spots.end() ? nullptr : &*itr; };
    PartyBotSpot const* pBoss = find("boss");
    PartyBotSpot const* pMt = find("mt");
    if (!pMap || !pBoss)
        return "not checked (needs you in the map and spot boss saved)";
    if (eyeHeight <= 0.0f)
        return "not checked (the boss is not within 250 yd: his eye height is unknown)";
    float const front = pMt ? std::atan2(pMt->y - pBoss->y, pMt->x - pBoss->x) : 0.0f;
    std::string text;
    char buf[200];
    for (PartyBotSpot const& spot : spots)
    {
        if (spot.name == "boss")
            continue;
        float const gz = pMap->GetHeight(spot.x, spot.y, spot.z + 3.0f);
        bool const ground = gz > INVALID_HEIGHT && std::fabs(gz - spot.z) <= 3.0f;
        bool const seen = pMap->isInLineOfSight(pBoss->x, pBoss->y, pBoss->z + eyeHeight, spot.x, spot.y, spot.z + 1.0f, true);
        float const dx = spot.x - pBoss->x, dy = spot.y - pBoss->y;
        float const dist = std::sqrt(dx * dx + dy * dy);
        float const angle = std::fabs(std::remainder(std::atan2(dy, dx) - front, 2.0f * M_PI_F)) * 180.0f / M_PI_F;
        bool const cone = pMt && dist <= 45.0f && angle <= 60.0f && spot.name != "mt";
        snprintf(buf, sizeof(buf), "%s %.1f yd angle %.0f%s%s%s", spot.name.c_str(), dist, angle, ground ? "" : " NO GROUND",
            seen ? " seen" : " hidden", cone ? " IN FRONT CONE" : "");
        text += (text.empty() ? "" : "; ") + std::string(buf);
    }
    return text.empty() ? "no spots" : text;
}

// The boss's melee reach to a player (his combat reach + a player's 1.5 + the 4/3 yd melee offset, at least 5 yd);
// 0 = the boss is not in this map within 250 yd.
static float PlanBossMeleeReach(Player* pPlayer, PartyBotBossProfile const& plan, bool inMap)
{
    if (!inMap)
        return 0.0f;
    Creature const* pBoss = pPlayer->FindNearestCreature(plan.entry, 250.0f, true);
    if (!pBoss)
        pBoss = pPlayer->FindNearestCreature(plan.entry, 250.0f, false);
    return pBoss ? std::max(5.0f, pBoss->GetCombatReach() + 1.5f + 4.0f / 3.0f) : 0.0f;
}

// Check (2026-11-17, user rule: while a boss plan is on bots stay on their saved spots, no walking into range or
// sight): per saved spot whether its job works from there, problems only. Tank spots (mt, ot1..): in melee reach of
// spot boss and seen by him (taunt is melee range in 1.12). Ranged spots: within 30 yd of spot boss and seen by him.
// Healer spots: within 40 yd of every tank spot and in sight of it (heal range).
// healerOutOfSight (2026-11-17, user Firemaw: plan with a stacking aura to hide from): the healer spot must be out of the
// boss's sight from spot boss, and must see the melee spot, the melee hide spot and every tank spot.
// 37 Patchwerk (patch): Hateful Strike picks among players in his melee reach. Spots mt, ot1-ot3 and melee must be in his reach;
// the backup tanks (ot4 and up), meleeout, ranged and healer spots out of it with PB_PATCH_CHECK_MARGIN yd to spare (he may
// stand a little off spot boss, close / spread points sit around the saved point).
#define PB_PATCH_CHECK_MARGIN 5.0f
static std::string PlanSpotReach(std::vector<PartyBotSpot> const& spots, Map const* pMap, float eyeHeight, float meleeReach,
    bool healerOutOfSight = false, bool patch = false)
{
    auto const itr = std::find_if(spots.begin(), spots.end(), [](PartyBotSpot const& spot) { return spot.name == "boss"; });
    if (!pMap || itr == spots.end())
        return "not checked (needs you in the map and spot boss saved)";
    if (eyeHeight <= 0.0f || meleeReach <= 0.0f)
        return "not checked (the boss is not within 250 yd)";
    PartyBotSpot const& boss = *itr;
    auto const isTank = [](std::string const& name)
    {
        return name == "mt" || (name.size() > 2 && name.compare(0, 2, "ot") == 0 && std::isdigit(static_cast<unsigned char>(name[2])));
    };
    auto const dist2d = [](PartyBotSpot const& a, PartyBotSpot const& b) { return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y)); };
    std::string text;
    char buf[200];
    auto const add = [&text, &buf]() { text += (text.empty() ? "" : "; ") + std::string(buf); };
    for (PartyBotSpot const& spot : spots)
    {
        bool const seen = pMap->isInLineOfSight(boss.x, boss.y, boss.z + eyeHeight, spot.x, spot.y, spot.z + 1.0f, true);
        float const dist = dist2d(spot, boss);
        if (patch)
        {
            bool const backupTank = spot.name.size() > 2 && spot.name.compare(0, 2, "ot") == 0 && std::atoi(spot.name.c_str() + 2) >= 4;
            bool const mustBeOut = backupTank || spot.name == "meleeout" || spot.name.compare(0, 6, "ranged") == 0 ||
                spot.name.compare(0, 6, "healer") == 0;
            if (mustBeOut && dist < meleeReach + PB_PATCH_CHECK_MARGIN)
            {
                snprintf(buf, sizeof(buf), "%s %.1f yd from spot boss (TOO NEAR: must be %.0f+ yd, out of his melee reach)", spot.name.c_str(),
                    dist, meleeReach + PB_PATCH_CHECK_MARGIN);
                add();
            }
            if (spot.name == "melee" && dist > meleeReach)
            {
                snprintf(buf, sizeof(buf), "melee %.1f yd from spot boss (OUT OF MELEE REACH)", dist);
                add();
            }
            if (backupTank)
                continue; // a backup waits out of his reach on purpose; the tank check below would call that a fault
        }
        if (isTank(spot.name))
        {
            if (dist > meleeReach || !seen)
            {
                snprintf(buf, sizeof(buf), "%s %.1f yd from spot boss%s%s", spot.name.c_str(), dist,
                    dist > meleeReach ? " (OUT OF MELEE REACH" : "", dist > meleeReach ? (seen ? ")" : ", NOT SEEN by him)") : " (NOT SEEN by him: wall or bars)");
                add();
            }
        }
        else if (spot.name.compare(0, 6, "ranged") == 0)
        {
            if (dist > 30.0f || !seen)
            {
                snprintf(buf, sizeof(buf), "%s %.1f yd from spot boss%s%s", spot.name.c_str(), dist, dist > 30.0f ? " (OVER 30 YD)" : "",
                    seen ? "" : " (NOT SEEN by him)");
                add();
            }
        }
        else if (spot.name.compare(0, 6, "healer") == 0 || spot.name == "meleeheal")
        {
            if (healerOutOfSight && seen)
            {
                snprintf(buf, sizeof(buf), "%s SEEN by him (must be out of his sight)", spot.name.c_str());
                add();
            }
            for (PartyBotSpot const& tank : spots)
            {
                bool const melee = healerOutOfSight && (tank.name == "melee" || tank.name == "hidemelee");
                if (!isTank(tank.name) && !melee)
                    continue;
                float const toTank = dist2d(spot, tank);
                bool const sight = pMap->isInLineOfSight(spot.x, spot.y, spot.z + 1.5f, tank.x, tank.y, tank.z + 1.5f, true);
                if (toTank > 40.0f || !sight)
                {
                    snprintf(buf, sizeof(buf), "%s -> %s %.1f yd%s%s", spot.name.c_str(), tank.name.c_str(), toTank,
                        toTank > 40.0f ? " (OVER HEAL RANGE 40 YD)" : "", sight ? "" : " (NO SIGHT)");
                    add();
                }
                else if (healerOutOfSight)
                {
                    snprintf(buf, sizeof(buf), "%s sees %s (%.1f yd)", spot.name.c_str(), tank.name.c_str(), toTank);
                    add();
                }
            }
        }
    }
    snprintf(buf, sizeof(buf), "%.1f", meleeReach);
    return text.empty() ? "every tank, ranged and healer spot works from where it is (melee reach " + std::string(buf) + " yd)" :
        text + " (melee reach " + std::string(buf) + " yd)";
}

static std::string PlanSpotsOnHide(PartyBotBossProfile const& plan, std::vector<PartyBotSpot> const& spots, Map const* pMap,
    float eyeHeight)
{
    std::map<std::string, std::string> labels;
    for (PartyBotPlanSpot const& planSpot : plan.planSpots)
        for (std::string const& name : PartyBotAI::SplitSpotGroup(planSpot.name))
            labels[name] = planSpot.label;
    auto const label = [&labels](std::string const& name) { auto const itr = labels.find(name); return itr != labels.end() ? itr->second : name; };
    auto const isHide = [](std::string const& name)
        { return name == "hide" || name == "hidemelee" || name == "hideranged" || name == "hidehealer" || name == "hidemeleeheal" ||
            name.compare(0, 5, "hide_") == 0; }; // 2026-11-18: own hide spots (Hide OT1 = hide_ot1)
    // 2026-11-17: healers that never hide (hide .. healer never) may stand next to a hide spot.
    bool const healersNeverHide = plan.hideAura && !plan.hideHealerStacks;
    auto const isFree = [&isHide, healersNeverHide](std::string const& name)
    {
        if (healersNeverHide && name.compare(0, 6, "healer") == 0)
            return true;
        if (isHide(name) || name.compare(0, 4, "pre_") == 0 || name == "pull" || name == "staging" || name == "mt" || name == "boss" || name == "othold" ||
            name.compare(0, 5, "melee") == 0 && name != "meleeheal")
            return true;
        return name.size() > 2 && name.compare(0, 2, "ot") == 0 && std::isdigit(static_cast<unsigned char>(name[2]));
    };
    std::string text;
    // 28 stage 4: the tank on spot mt keeps the boss on spot boss: both must be next to each other.
    auto const bossSpot = std::find_if(spots.begin(), spots.end(), [](PartyBotSpot const& s) { return s.name == "boss"; });
    auto const mtSpot = std::find_if(spots.begin(), spots.end(), [](PartyBotSpot const& s) { return s.name == "mt"; });
    if (bossSpot != spots.end() && mtSpot != spots.end())
    {
        float const dx = bossSpot->x - mtSpot->x, dy = bossSpot->y - mtSpot->y;
        float const dist = std::sqrt(dx * dx + dy * dy);
        // 2026-11-17 (user Chromaggus: MT 9 yd from a much bigger boss refused): the limit is the boss's own melee reach
        // (his size + a player's + 4/3) minus 0.7 yd, as Firemaw's 6.7 -> 6 yd; boss not loaded: 6 yd.
        float maxDist = 6.0f;
        if (pMap && plan.entry)
        {
            ObjectGuid const guid = sObjectMgr.GetOneCreatureByEntry(plan.entry);
            if (Creature const* pBoss = guid.IsEmpty() ? nullptr : const_cast<Map*>(pMap)->GetCreature(guid))
                maxDist = std::max(6.0f, pBoss->GetCombatReach() + 1.5f + 4.0f / 3.0f - 0.7f);
        }
        if (dist > maxDist || dist < 2.0f) // Firemaw: melee reach 6.7 yd
            text = label("mt") + " is " + FormatYards(dist) + " from " + label("boss") + " (must be 2-" + FormatYards(maxDist) + ", next to him)";
    }
    for (PartyBotSpot const& hide : spots)
    {
        if (!isHide(hide.name))
            continue;
        // 28 stage 4 (self-test 14:08: "BOSS STILL IN SIGHT" on the tanks' hide spot, the tank never lost his stacks and
        // died): a hide spot must be out of sight of spot boss.
        // Self-test 14:32: the check from 2 yd height passed, but Firemaw sees from his model height: all hide spots in sight.
        // The game's rule: from the boss (his eye height) to the hider + 1 yd.
        if (pMap && bossSpot != spots.end() && eyeHeight <= 0.0f)
            text += (text.empty() ? "" : ", ") + label(hide.name) + ": sight not checked (the boss is not near you)";
        else if (pMap && bossSpot != spots.end() &&
            pMap->isInLineOfSight(bossSpot->x, bossSpot->y, bossSpot->z + eyeHeight, hide.x, hide.y, hide.z + 1.0f))
            text += (text.empty() ? "" : ", ") + label(hide.name) + " can see " + label("boss") + " (it does not hide)";
        // 2026-11-17 (user Chromaggus: "can't save spots, retarded rule"): with breath hiding (hidecast) a bot hides only for
        // the breath, so a fight spot beside a hide spot is wanted; no "is on" complaint for such plans.
        for (PartyBotSpot const& spot : spots)
        {
            if (isFree(spot.name) || !plan.extras.hideCastSpells.empty())
                continue;
            bool atHide = false;
            auto const close = [&](float x, float y, float z)
            {
                return std::fabs(z - hide.z) < 3.0f && (x - hide.x) * (x - hide.x) + (y - hide.y) * (y - hide.y) < 9.0f;
            };
            atHide = close(spot.x, spot.y, spot.z);
            for (auto const& point : spot.points)
                atHide = atHide || close(point.x, point.y, point.z);
            std::string const line = label(spot.name) + " is on " + label(hide.name) + " (bots there would hide all fight)";
            if (atHide && text.find(line) == std::string::npos)
                text += (text.empty() ? "" : ", ") + line;
        }
    }
    return text;
}

static void SendPlanSync(Player* pPlayer)
{
    ObjectGuid const leaderGuid = pPlayer->GetObjectGuid();
    PlanReply(pPlayer, "BP~reset");
    std::string summary;
    uint32 count = 0;
    PartyBotBossProfile active;
    bool const hasActive = PartyBotAI::GetActiveBossProfile(leaderGuid, active);
    auto const stateItr = s_bossStates.find(leaderGuid);
    for (auto const& entry : PartyBotAI::ListAllBossProfiles())
    {
        PartyBotBossProfile plan;
        std::string problems;
        if (!PartyBotAI::LoadBossProfile(entry.first, entry.second, plan, problems) || plan.planSpots.empty())
            continue;
        bool const isActive = hasActive && active.mapId == entry.first && active.name == entry.second;
        if (isActive)
            plan = active;
        std::vector<PartyBotSpot> const spots = PartyBotAI::GetPlanSpots(leaderGuid, entry.first, entry.second);
        std::string const prefix = std::to_string(entry.first) + "~" + entry.second + "~";
        PlanReply(pPlayer, "BP~plan~" + prefix + PlanTitle(entry.second));
        uint32 missing = 0;
        for (PartyBotPlanSpot const& planSpot : plan.planSpots)
        {
            bool const saved = IsPlanSpotSaved(planSpot, spots, nullptr);
            missing += saved ? 0 : 1;
            PlanReply(pPlayer, "BP~spot~" + prefix + planSpot.name + "~" + PlanStyleName(planSpot.style) + "~" +
                (saved ? "ok" : "missing") + "~" + planSpot.label);
        }
        // 2026-11-19 anchor plans: the computed spots (panel: teleport buttons).
        for (PartyBotPlace const& place : plan.extras.places)
        {
            bool const saved = std::any_of(spots.begin(), spots.end(), [&place](PartyBotSpot const& s) { return s.name == place.spot; });
            PlanReply(pPlayer, "BP~gospot~" + prefix + place.spot + "~" + PartyBotAI::GetSpotLabel(place.spot) + "~" + (saved ? "ok" : "missing"));
        }
        for (size_t i = 0; i < plan.actions.size(); ++i)
            PlanReply(pPlayer, "BP~action~" + prefix + std::to_string(i + 1) + "~" + plan.actions[i].first);
        for (size_t i = 0; i < plan.steps.size(); ++i)
            PlanReply(pPlayer, "BP~stepdef~" + prefix + std::to_string(i + 1) + "~" + plan.steps[i] + "~" + PlanStepKind(plan, plan.steps[i]));
        SendPlanSettings(pPlayer, plan, isActive);
        PlanReply(pPlayer, "BP~phase~" + prefix + (!isActive ? "off" : stateItr != s_bossStates.end() && !stateItr->second.prepare ? "1" : "prepare"));
        summary += (summary.empty() ? "" : ", ") + PlanTitle(entry.second) + " (" + std::to_string(plan.planSpots.size()) + " spots, " +
            std::to_string(missing) + " missing" + (isActive ? ", ON" : "") + ")";
        ++count;
    }
    auto const shown = s_planMarkers.find(leaderGuid);
    PlanReply(pPlayer, std::string("BP~done~") + (shown != s_planMarkers.end() ? shown->second.plan : "-"));
    PlanReply(pPlayer, count ? "Boss Planner: " + std::to_string(count) + " plan(s) loaded: " + summary + "." :
        "Boss Planner: no plan has planspot lines yet (files in the server's bosses folder).");
}

// 28 stage 2 quick save, waiting for the leader's aedm click (PlayerBotMgr::OrderMoveHere).
struct PlanQuickSave
{
    uint32 mapId = 0;
    std::string plan;
    std::vector<std::string> names;       // spot names (pre_ for Prepare)
    std::string shape;                    // stack | close | spread
    float yards = 0.0f;
    bool prepare = false;
    bool single = false;                  // one bot (target): spread = one point
    uint32 time = 0;
};
static std::map<ObjectGuid, PlanQuickSave> s_planQuickSaves;
#define PB_QUICK_SAVE_MS 60000

// World tick: a quick save nobody clicked for PB_QUICK_SAVE_MS ends with a chat line (no silent end).
static void UpdatePlanQuickSaves()
{
    for (auto itr = s_planQuickSaves.begin(); itr != s_planQuickSaves.end();)
    {
        if (WorldTimer::getMSTimeDiffToNow(itr->second.time) <= PB_QUICK_SAVE_MS)
        {
            ++itr;
            continue;
        }
        if (Player* pLeader = ObjectAccessor::FindPlayer(itr->first))
            PlanReply(pLeader, "Quick save " + PartyBotAI::JoinSpotGroup(itr->second.names) +
                ": no ground click within 60 s, nothing saved. Press Place marker again.");
        itr = s_planQuickSaves.erase(itr);
    }
}

// 2026-11-17 (user: "Saving a group spot must replace the target-bot spots of every bot in that group"): deletes the saved
// target-bot spots that a group spot covers: melee/ranged/healer -> melee3, healer2, ..; pre_<group> -> pre_<group>N;
// hidemelee/hideranged/hidehealer -> hide_<group>N; hide (tanks) -> hide_mt, hide_otN. Returns the deleted names.
static std::string ClearGroupTargetSpots(Player* pLeader, uint32 mapId, std::string const& planName, std::string const& groupSpot)
{
    std::string prefix;
    bool tanks = false;
    if (groupSpot == "melee" || groupSpot == "ranged" || groupSpot == "healer")
        prefix = groupSpot;
    else if (groupSpot == "pre_melee" || groupSpot == "pre_ranged" || groupSpot == "pre_healer")
        prefix = groupSpot;
    else if (groupSpot == "hidemelee" || groupSpot == "hideranged" || groupSpot == "hidehealer")
        prefix = "hide_" + groupSpot.substr(4);
    else if (groupSpot == "hide")
        tanks = true;
    else
        return "";
    PartyBotBossProfile plan;
    std::string problems;
    if (!PartyBotAI::LoadBossProfile(mapId, planName, plan, problems))
        return "";
    std::string cleared;
    for (PartyBotSpot const& spot : plan.spots)
    {
        std::string const& name = spot.name;
        bool match = false;
        if (tanks)
            match = name == "hide_mt" || (name.size() > 7 && name.compare(0, 7, "hide_ot") == 0 &&
                name.find_first_not_of("0123456789", 7) == std::string::npos);
        else
            match = name.size() > prefix.size() && name.compare(0, prefix.size(), prefix) == 0 &&
                name.find_first_not_of("0123456789", prefix.size()) == std::string::npos;
        if (match && PartyBotAI::ClearSpot(pLeader, name, planName))
            cleared += (cleared.empty() ? "" : ", ") + name;
    }
    return cleared;
}

// 2026-11-18 15:4x (user, Nefarian: "I put the raid further away and it is too far, the other way too close, I don't know what to
// do"; he cannot measure yards): after a quick save, sides / phase 2 plans say whether the saved spot is in reach.
// Side raid spot vs its side tank spot: every bot place PB_REACH_SIDE_MIN..PB_REACH_SIDE_MAX yd from the middle of the tank points
// (drake Brood Power 15 yd around a drake held there; casters 30 yd). Phase 2 Healer spot: every place within
// PB_REACH_HEAL_MAX of the MT spot (heal range 40 yd).
#define PB_REACH_SIDE_MIN 17.0f
#define PB_REACH_SIDE_MAX 33.0f
#define PB_REACH_HEAL_MAX 39.0f
#define PB_REACH_TREMOR_MAX 20.0f    // 2026-11-18 20:xx (user, try 11): the Tremor shaman within 20 yd of the MT (Tremor reaches 30 yd)
static void SpotMiddle(PartyBotSpot const& spot, float& x, float& y)
{
    x = spot.x;
    y = spot.y;
    if (spot.points.empty())
        return;
    x = y = 0.0f;
    for (PartyBotSpotPoint const& point : spot.points)
    {
        x += point.x;
        y += point.y;
    }
    x /= spot.points.size();
    y /= spot.points.size();
}

static void SpotRange(PartyBotSpot const& spot, float fx, float fy, float& nearest, float& farthest)
{
    std::vector<PartyBotSpotPoint> places = spot.points;
    if (places.empty())
        places.push_back({ spot.x, spot.y, spot.z });
    nearest = 1.0e9f;
    farthest = 0.0f;
    for (PartyBotSpotPoint const& place : places)
    {
        float const d = std::sqrt((place.x - fx) * (place.x - fx) + (place.y - fy) * (place.y - fy));
        nearest = std::min(nearest, d);
        farthest = std::max(farthest, d);
    }
}

static std::vector<std::string> DescribeSpotReach(Player* pLeader, uint32 mapId, std::string const& planName,
    std::vector<std::string> const& names)
{
    std::vector<std::string> lines;
    PartyBotBossProfile plan;
    std::string problems;
    if (!PartyBotAI::LoadBossProfile(mapId, planName, plan, problems) || (!plan.extras.sidesOn && !plan.extras.phase2Entry))
        return lines;
    std::vector<PartyBotSpot> const spots = PartyBotAI::GetPlanSpots(pLeader->GetObjectGuid(), mapId, planName);
    auto const find = [&spots](char const* name) -> PartyBotSpot const*
    {
        for (PartyBotSpot const& spot : spots)
            if (spot.name == name)
                return &spot;
        return nullptr;
    };
    auto const saved = [&names](char const* a, char const* b)
    {
        return std::find(names.begin(), names.end(), a) != names.end() || std::find(names.begin(), names.end(), b) != names.end();
    };
    char line[320];
    if (plan.extras.sidesOn)
        for (int side = 0; side < 2; ++side)
        {
            char const* const raidName = side ? "sideb" : "sidea";
            char const* const tankName = side ? "sideb_tank" : "sidea_tank";
            char const* const label = side ? "Side B" : "Side A";
            if (!saved(raidName, tankName))
                continue;
            PartyBotSpot const* pRaid = find(raidName);
            PartyBotSpot const* pTank = find(tankName);
            if (!pRaid || !pTank)
                continue;
            float tx, ty, nearest, farthest;
            SpotMiddle(*pTank, tx, ty);
            SpotRange(*pRaid, tx, ty, nearest, farthest);
            if (nearest < PB_REACH_SIDE_MIN)
                snprintf(line, sizeof(line), "%s raid: TOO CLOSE to %s tank (nearest bot %.0f yd, needs %.0f+: the drakes' Brood Power hits "
                    "them). Save %s raid again a few steps farther from the tank.", label, label, nearest, PB_REACH_SIDE_MIN, label);
            else if (farthest > PB_REACH_SIDE_MAX)
                snprintf(line, sizeof(line), "%s raid: TOO FAR from %s tank (farthest bot %.0f yd, max %.0f: casters and healers cannot "
                    "reach). Save %s raid again a few steps closer to the tank.", label, label, farthest, PB_REACH_SIDE_MAX, label);
            else
                snprintf(line, sizeof(line), "%s raid: OK, %.0f-%.0f yd from %s tank (in reach, outside Brood Power).", label, nearest,
                    farthest, label);
            lines.push_back(line);
        }
    if (plan.extras.phase2Entry && saved("healer", "mt"))
        if (PartyBotSpot const* pHealer = find("healer"))
            if (PartyBotSpot const* pMt = find("mt"))
            {
                float mx, my, nearest, farthest;
                SpotMiddle(*pMt, mx, my);
                SpotRange(*pHealer, mx, my, nearest, farthest);
                if (farthest > PB_REACH_HEAL_MAX)
                    snprintf(line, sizeof(line), "Healer: TOO FAR from MT (farthest healer %.0f yd, max %.0f: heals reach 40). Save Healer "
                        "again a few steps closer to the MT spot.", farthest, PB_REACH_HEAL_MAX);
                else
                    snprintf(line, sizeof(line), "Healer: OK, every healer within %.0f yd of the MT spot.", farthest);
                lines.push_back(line);
            }
    if (plan.extras.fearSpell && saved("tremor", "mt"))
        if (PartyBotSpot const* pTremor = find("tremor"))
            if (PartyBotSpot const* pMt = find("mt"))
            {
                float mx, my, nearest, farthest;
                SpotMiddle(*pMt, mx, my);
                SpotRange(*pTremor, mx, my, nearest, farthest);
                if (farthest > PB_REACH_TREMOR_MAX)
                    snprintf(line, sizeof(line), "Tremor shaman: TOO FAR from MT (%.0f yd, max %.0f). Save Tremor shaman again a few steps "
                        "closer to the MT spot.", farthest, PB_REACH_TREMOR_MAX);
                else
                    snprintf(line, sizeof(line), "Tremor shaman: OK, %.0f yd from the MT spot.", farthest);
                lines.push_back(line);
            }
    return lines;
}

// 2026-11-19 23:xx (user: "I only save 3 anchors ... tell me in plain words which anchor to move and roughly how far"): the
// plan's spots computed again from its anchors (after an anchor save, a layout change, Check, the Spots step). Notes yellow
// (an anchor out of range, the spot moved into it), problems red; markers shown again. true = every rule met.
static bool ReportAnchorSpots(Player* pPlayer, uint32 mapId, std::string const& planName, std::string const& prefix,
    std::string* pProblems)
{
    if (pPlayer->GetMapId() != mapId)
    {
        PlanReply(pPlayer, prefix + "spots not computed: go into the boss's map first.");
        if (pProblems)
            *pProblems = "Go into the boss's map first.";
        return false;
    }
    std::vector<std::string> notes, problems;
    uint32 placed = 0;
    bool const computed = PartyBotAI::ComputeAnchorSpots(pPlayer, planName, notes, problems, &placed);
    for (std::string const& note : notes)
        PlanReply(pPlayer, prefix + "|cffffd100" + note + "|r");
    std::string joined;
    for (std::string const& problem : problems)
    {
        PlanReply(pPlayer, prefix + "|cffff5050" + problem + "|r");
        joined += (joined.empty() ? "" : " ") + problem;
    }
    if (computed && problems.empty())
        PlanReply(pPlayer, prefix + "|cff40ff40" + std::to_string(placed) + " spots computed from the anchors, every rule met.|r");
    else if (computed)
        PlanReply(pPlayer, prefix + "|cffff5050" + std::to_string(placed) + " spots computed, " + std::to_string(problems.size()) +
            " rule(s) not met (above).|r");
    if (pProblems)
        *pProblems = joined;
    auto const shown = s_planMarkers.find(pPlayer->GetObjectGuid());
    if (computed && shown != s_planMarkers.end() && shown->second.plan == planName)
        ShowPlanMarkers(pPlayer, planName);
    return computed && problems.empty();
}

// true = the click was a quick save (no move-here order).
static bool HandlePlanQuickClick(Player* pLeader, float x, float y, float z)
{
    auto const itr = s_planQuickSaves.find(pLeader->GetObjectGuid());
    if (itr == s_planQuickSaves.end())
        return false;
    PlanQuickSave const quick = itr->second;
    s_planQuickSaves.erase(itr);
    std::string const group = PartyBotAI::JoinSpotGroup(quick.names);
    std::string const title = PlanTitle(quick.plan);
    if (pLeader->GetMapId() != quick.mapId)
    {
        PlanReply(pLeader, "Quick save " + group + ": not saved, you left " + title + "'s map.");
        return true;
    }
    Map* pMap = pLeader->GetMap();
    float cz = 0.0f;
    if (char const* why = PartyBotAI::CheckSpotPlace(pMap, x, y, z, x, y, cz))
    {
        PlanReply(pLeader, "Quick save " + group + ": not saved, the marker place is bad (" + why + ").");
        return true;
    }
    std::string text;
    if (quick.shape == "spread")
    {
        // 2026-11-21 (user, Sapphiron: "cant save spots cause no raid here and i cant add raid before saving spots"): an anchor is
        // one point that no bot stands on: saved as one point, also with no raid (any style).
        bool const anchorSpot = !quick.names.empty() && std::all_of(quick.names.begin(), quick.names.end(),
            [](std::string const& name) { return name.compare(0, 7, "anchor_") == 0; });
        uint32 count = quick.single || anchorSpot ? 1 : 0;
        if (!quick.single && !anchorSpot)
            for (auto const& bot : GetLeaderBots(pLeader))
                if (UsesAnySpot(bot.second, quick.names, quick.prepare))
                    ++count;
        // 2026-11-18 (user, Nefarian): a spot no bot stands on in any phase (boss, adds) is saved as one point; the error
        // only without bots in the raid.
        if (!count && !GetLeaderBots(pLeader).empty())
        {
            count = 1;
            text = " (no bot stands on it in any phase: one point).";
        }
        // 2026-11-23 (user, Four Horsemen, 2nd time: "cant save spots cause i dont have raid and i cant add raid until i save spots"):
        // with no raid yet, a spread save makes points for a full raid (40, nearest the marker first); the bots use the first ones.
        if (!count)
        {
            count = 40;
            text = " (no raid yet: points for a full raid, the bots take the nearest ones).";
        }
        std::string skipped;
        std::vector<PartyBotSpotPoint> const points = PartyBotAI::BuildSpreadPoints(pMap, x, y, cz, count, quick.yards, skipped);
        if (points.size() < count)
            text = " ONLY " + std::to_string(points.size()) + " of " + std::to_string(count) + " places found: the rest stand on the marker.";
        if (!PartyBotAI::SaveSpreadSpots(pLeader, quick.names, quick.yards, points, quick.plan))
        {
            PlanReply(pLeader, "Quick save " + group + ": could not write the file.");
            return true;
        }
        text = std::to_string(points.size()) + " point(s) " + FormatYards(quick.yards) + " apart around the marker." + text +
            (skipped.empty() ? "" : " Skipped places: " + skipped + ".");
    }
    else
    {
        PartyBotSpotStyle const style = quick.shape == "close" ? PB_SPOT_CLOSE : PB_SPOT_STACKED;
        for (auto const& name : quick.names)
            if (!PartyBotAI::SaveSpot(pLeader, name, x, y, cz, style, quick.plan, style == PB_SPOT_CLOSE ? quick.yards : 0.0f))
            {
                PlanReply(pLeader, "Quick save " + group + ": could not write the file.");
                return true;
            }
        text = quick.shape == "close" ? "close around the marker, " + FormatYards(quick.yards) + " apart." : "stacked on the marker.";
    }
    PlanReply(pLeader, title + ": " + group + (quick.prepare ? " (Prepare)" : "") + " saved: " + text);
    if (!quick.prepare)
        for (std::string const& reach : DescribeSpotReach(pLeader, quick.mapId, quick.plan, quick.names))
            PlanReply(pLeader, title + ": " + reach);
    if (!quick.single)
        for (std::string const& name : quick.names)
        {
            std::string const cleared = ClearGroupTargetSpots(pLeader, quick.mapId, quick.plan, name);
            if (!cleared.empty())
                PlanReply(pLeader, title + ": target-bot spots replaced by " + name + ": " + cleared + " deleted.");
        }
    // Panel buttons of the saved spots turn green.
    PartyBotBossProfile plan;
    std::string problems;
    if (PartyBotAI::LoadBossProfile(quick.mapId, quick.plan, plan, problems))
    {
        // 2026-11-19: an anchor saved: every other spot of the plan is computed again.
        if (!plan.extras.anchors.empty() && std::any_of(quick.names.begin(), quick.names.end(),
            [](std::string const& name) { return name.compare(0, 7, "anchor_") == 0; }))
            ReportAnchorSpots(pLeader, quick.mapId, quick.plan, title + ": ");
        std::vector<PartyBotSpot> const spots = PartyBotAI::GetPlanSpots(pLeader->GetObjectGuid(), quick.mapId, quick.plan);
        for (PartyBotPlanSpot const& planSpot : plan.planSpots)
            PlanReply(pLeader, PlanStateLine(quick.mapId, quick.plan, planSpot.name, IsPlanSpotSaved(planSpot, spots, nullptr)));
    }
    auto const shown = s_planMarkers.find(pLeader->GetObjectGuid());
    if (shown != s_planMarkers.end() && shown->second.plan == quick.plan)
        ShowPlanMarkers(pLeader, quick.plan);
    return true;
}

static std::string PlanStateLine(uint32 mapId, std::string const& plan, std::string const& spot, bool saved)
{
    return "BP~state~" + std::to_string(mapId) + "~" + plan + "~" + spot + "~" + (saved ? "ok" : "missing");
}

bool ChatHandler::HandlePartyBotPlanCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    ObjectGuid const leaderGuid = pPlayer->GetObjectGuid();
    std::istringstream in(args ? args : "");
    std::string action, planName, spotName;
    uint32 mapId = 0;
    in >> action;
    action = ToLowerText(action);

    if (action == "sync")
    {
        SendPlanSync(pPlayer);
        return true;
    }

    // 28 stage 2: Reload = the plan files again; the active plan takes the new file at once (no gear swap).
    if (action == "reload")
    {
        auto const stateItr = s_bossStates.find(leaderGuid);
        PartyBotBossProfile active;
        if (stateItr != s_bossStates.end() && PartyBotAI::GetActiveBossProfile(leaderGuid, active))
        {
            PartyBotBossProfile fresh;
            std::string problems;
            if (PartyBotAI::LoadBossProfile(active.mapId, active.name, fresh, problems))
            {
                PartyBotAI::SetActiveBossProfile(leaderGuid, &fresh);
                PlanReply(pPlayer, "Reload: plan " + PlanTitle(fresh.name) + " (on) takes the file as it is now." +
                    (problems.empty() ? "" : " Lines ignored: " + problems));
                if (fresh.mainTank != active.mainTank)
                    PlanReply(pPlayer, ApplyMainTank(pPlayer, fresh.mainTank));
            }
            else
                PlanReply(pPlayer, "Reload: the file of plan " + PlanTitle(active.name) + " is missing; the plan keeps its old data.");
        }
        SendPlanSync(pPlayer);
        return true;
    }

    if (action == "panic")
    {
        uint32 count = 0;
        auto const stateItr = s_bossStates.find(leaderGuid);
        bool const wasActive = stateItr != s_bossStates.end();
        if (wasActive)
        {
            // No automatic activation until you were away from him (as boss off).
            ObjectGuid bossGuid = stateItr->second.bossGuid;
            if (bossGuid.IsEmpty())
                if (Creature* pBoss = pPlayer->FindNearestCreature(stateItr->second.entry, PB_BOSS_SPOT_SEARCH, true))
                    bossGuid = pBoss->GetObjectGuid();
            if (!bossGuid.IsEmpty())
                s_bossAutoOff[leaderGuid] = bossGuid;
            count = uint32(GetLeaderBots(pPlayer).size());
            DeactivateBossProfile(pPlayer, "Panic", true); // every bot: ResetBossOrders; fight switches end
        }
        else
        {
            PartyBotAI::SetPlanSwitches(leaderGuid, PartyBotPlanSwitches());
            for (auto const& bot : GetLeaderBots(pPlayer))
            {
                bot.second->ResetBossOrders("Panic");
                ++count;
            }
        }
        PartyBotAI::StopSweep(pPlayer);
        PlanReply(pPlayer, "PANIC: all boss orders cleared, " + std::to_string(count) + " bot(s) follow you and do their normal duty." +
            (wasActive ? " The boss plan is off until you start it again or come back after leaving." : ""));
        return true;
    }

    // 28: who is who: role numbers (spots) and class numbers (class jobs) of your bots.
    if (action == "numbers")
    {
        std::map<std::string, std::vector<std::string>> byRole, byClass;
        for (auto const& bot : GetLeaderBots(pPlayer))
        {
            std::string const number = bot.second->GetNumberName();
            std::string const cls = bot.second->GetClassNumberName();
            byRole[number.empty() ? "none" : number.substr(0, number.find_first_of("0123456789"))].push_back(
                (number.empty() ? "-" : number) + " " + bot.first->GetName() + " (" + cls + ")");
        }
        if (byRole.empty())
        {
            PlanReply(pPlayer, "Numbers: no bots in your group.");
            return true;
        }
        for (auto& entry : byRole)
        {
            // By number (healer2 before healer10); tank slots: mt, ot1, ot2, ..
            auto const number = [](std::string const& text)
            {
                size_t const digit = text.find_first_of("0123456789");
                return digit == std::string::npos || digit > text.find(' ') ? 0 : std::atoi(text.c_str() + digit);
            };
            std::sort(entry.second.begin(), entry.second.end(), [&number](std::string const& a, std::string const& b)
                { return number(a) < number(b); });
            std::string line;
            for (auto const& text : entry.second)
                line += (line.empty() ? "" : ", ") + text;
            PlanReply(pPlayer, "Numbers " + entry.first + ": " + line);
        }
        // 43 Loatheb (user 2026-11-27: "show which bot is in which spore group and who heals in which queue slot"): with the plan on.
        PartyBotBossProfile activeLoatheb;
        if (PartyBotAI::GetActiveBossProfile(leaderGuid, activeLoatheb) && activeLoatheb.extras.loatheb)
            for (std::string const& text : PartyBotAI::GetLoathebAssignText(pPlayer->GetGroup(), leaderGuid, activeLoatheb.extras))
                PlanReply(pPlayer, "Loatheb " + text);
        // 44 Grobbulus: roles (MT, OT1, melee, camp, cleansers) with the plan on.
        if (PartyBotAI::GetActiveBossProfile(leaderGuid, activeLoatheb) && activeLoatheb.extras.grobb)
            for (std::string const& text : PartyBotAI::GetGrobbAssignText(pPlayer->GetGroup(), leaderGuid, activeLoatheb.extras))
                PlanReply(pPlayer, "Grobbulus " + text);
        // 45 Anub'Rekhan: MT, pack hunter, guard tanks, route length, spot gaps with the plan on.
        if (PartyBotAI::GetActiveBossProfile(leaderGuid, activeLoatheb) && activeLoatheb.extras.anub)
            for (std::string const& text : PartyBotAI::GetAnubAssignText(pPlayer->GetGroup(), leaderGuid, activeLoatheb.extras))
                PlanReply(pPlayer, "Anub " + text);
        // 46 Heigan: dancers, platform, cleansers, tick state, spot checks with the plan on.
        if (PartyBotAI::GetActiveBossProfile(leaderGuid, activeLoatheb) && activeLoatheb.extras.heigan)
            for (std::string const& text : PartyBotAI::GetHeiganAssignText(pPlayer->GetGroup(), leaderGuid, activeLoatheb.extras))
                PlanReply(pPlayer, "Heigan " + text);
        // 47 Gothik: sides, puller, ghost hold, spot checks with the plan on.
        if (PartyBotAI::GetActiveBossProfile(leaderGuid, activeLoatheb) && activeLoatheb.extras.gothik)
            for (std::string const& text : PartyBotAI::GetGothikAssignText(pPlayer->GetGroup(), leaderGuid, activeLoatheb.extras))
                PlanReply(pPlayer, "Gothik " + text);
        // 49 Razuvious: Mind Control order, understudy holds, spot checks with the plan on.
        if (PartyBotAI::GetActiveBossProfile(leaderGuid, activeLoatheb) && activeLoatheb.extras.raz)
            for (std::string const& text : PartyBotAI::GetRazAssignText(pPlayer->GetGroup(), leaderGuid, activeLoatheb.extras))
                PlanReply(pPlayer, "Razuvious " + text);
        // 48 Faerlina: Mind Control priest, add tanks, spot checks with the plan on.
        if (PartyBotAI::GetActiveBossProfile(leaderGuid, activeLoatheb) && activeLoatheb.extras.faer)
            for (std::string const& text : PartyBotAI::GetFaerAssignText(pPlayer->GetGroup(), leaderGuid, activeLoatheb.extras))
                PlanReply(pPlayer, "Faerlina " + text);
        return true;
    }

    if (!(in >> mapId >> planName))
    {
        PlanReply(pPlayer, "Use .partybot plan sync | panic | check|save|show|action|target|untarget|class|unclass|spotgo <map> <name> ..");
        return true;
    }
    planName = ToLowerText(planName);
    PartyBotBossProfile plan;
    std::string problems;
    if (!PartyBotAI::LoadBossProfile(mapId, planName, plan, problems))
    {
        PlanReply(pPlayer, "No plan " + planName + " (file " + PartyBotAI::GetBossProfileFile(mapId, planName) + " missing). Press Reload.");
        return true;
    }
    std::string const title = PlanTitle(planName);
    bool const inMap = pPlayer->GetMapId() == mapId;

    if (action == "check")
    {
        std::vector<PartyBotSpot> const spots = PartyBotAI::GetPlanSpots(leaderGuid, mapId, planName);
        std::string ok, missing, styles, others;
        for (PartyBotPlanSpot const& planSpot : plan.planSpots)
        {
            bool const saved = IsPlanSpotSaved(planSpot, spots, &styles);
            std::string text = planSpot.name;
            if (saved && planSpot.style == PB_SPOT_SPREAD)
                for (PartyBotSpot const& spot : spots)
                    if (spot.name == PartyBotAI::SplitSpotGroup(planSpot.name).front())
                        text += " (" + std::to_string(spot.points.size()) + " points)";
            std::string& list = saved ? ok : missing;
            list += (list.empty() ? "" : ", ") + text;
            PlanReply(pPlayer, PlanStateLine(mapId, planName, planSpot.name, saved));
            if (saved)
                RefreshPlanSettingsAfterSave(pPlayer, mapId, planName, planSpot.name);
        }
        for (PartyBotSpot const& spot : spots)
        {
            bool const inPlan = std::any_of(plan.planSpots.begin(), plan.planSpots.end(), [&spot](PartyBotPlanSpot const& p)
            {
                std::vector<std::string> const names = PartyBotAI::SplitSpotGroup(p.name);
                return std::find(names.begin(), names.end(), spot.name) != names.end();
            });
            bool const computedSpot = std::any_of(plan.extras.places.begin(), plan.extras.places.end(),
                [&spot](PartyBotPlace const& place) { return place.spot == spot.name; });
            if (!inPlan && !computedSpot)
                others += (others.empty() ? "" : ", ") + spot.name;
        }
        PlanReply(pPlayer, "Check " + title + ": spots OK: " + (ok.empty() ? "none" : ok) + ".");
        PlanReply(pPlayer, "Check " + title + ": spots MISSING: " + (missing.empty() ? "none" : missing) + ".");
        if (!styles.empty())
            PlanReply(pPlayer, "Check " + title + ": style differs: " + styles + " (save again to fix).");
        if (!others.empty())
            PlanReply(pPlayer, "Check " + title + ": saved but not in the plan (still used by the bots): " + others + ".");
        std::string const onHide = PlanSpotsOnHide(plan, spots, inMap ? pPlayer->GetMap() : nullptr, PlanBossEyeHeight(pPlayer, plan, inMap));
        if (!onHide.empty())
            PlanReply(pPlayer, "Check " + title + ": WRONG PLACE: " + onHide + ". Save it again.");
        if (!plan.extras.anchors.empty()) // 2026-11-19 anchor spots: computed again, rules in plain words
            ReportAnchorSpots(pPlayer, mapId, planName, "Check " + title + ": ");
        PlanReply(pPlayer, "Check " + title + ": ground: " + PlanSpotGeometry(spots, inMap ? pPlayer->GetMap() : nullptr,
            PlanBossEyeHeight(pPlayer, plan, inMap)) + ".");
        PlanReply(pPlayer, "Check " + title + ": reach: " + PlanSpotReach(spots, inMap ? pPlayer->GetMap() : nullptr,
            PlanBossEyeHeight(pPlayer, plan, inMap), PlanBossMeleeReach(pPlayer, plan, inMap), plan.hideAura != 0, plan.extras.patch) + ".");
        PlanReply(pPlayer, "Check " + title + ": settings: pull " + PullText(plan) + ", threat " + ThreatText(plan) + ", gear " +
            GearText(plan.gear) + ", curses " + (plan.curses ? "on" : "off") + ", camp " + (plan.camp ? "on" : "off") +
            ", main tank setting " + plan.mainTank + ".");
        // 28 (user, bugs 3+4): the main tank now, and every tank slot without a saved spot.
        if (Group* pGroup = pPlayer->GetGroup())
        {
            PartyBotTankSlotMap slots;
            PartyBotAI::ResolveTankSlots(pGroup, slots);
            std::string mtName = "nobody", noSpot;
            for (auto const& entry : slots)
            {
                Player* pTank = ObjectAccessor::FindPlayer(entry.first);
                std::string const slotName = ToLowerText(PartyBotAI::GetTankSlotName(entry.second));
                if (entry.second == PB_TANK_SLOT_MT)
                    mtName = pTank ? std::string(pTank->GetName()) + (pTank == pPlayer ? " (you)" : "") : "?";
                if (std::none_of(spots.begin(), spots.end(), [&slotName](PartyBotSpot const& s) { return s.name == slotName; }))
                {
                    std::string joins;
                    if (slotName.compare(0, 2, "ot") == 0)
                        for (char n = char(slotName[2] - 1); n >= '1' && joins.empty(); --n)
                            if (std::any_of(spots.begin(), spots.end(), [n](PartyBotSpot const& s) { return s.name == std::string("ot") + n; }))
                                joins = std::string("ot") + n;
                    noSpot += std::string(noSpot.empty() ? "" : "; ") + PartyBotAI::GetTankSlotName(entry.second) + " (" +
                        (pTank ? pTank->GetName() : "?") + ") has no spot" + (joins.empty() ? "" : ", joins " + joins);
                }
            }
            PlanReply(pPlayer, "Check " + title + ": main tank now: " + mtName + "." + (noSpot.empty() ? "" : " " + noSpot + "."));
            // 43 Loatheb: spore groups and heal queue (the same lines as Show numbers).
            if (plan.extras.loatheb)
                for (std::string const& text : PartyBotAI::GetLoathebAssignText(pGroup, leaderGuid, plan.extras))
                    PlanReply(pPlayer, "Check " + title + ": " + text);
            // 44 Grobbulus: the same lines as Show numbers.
            if (plan.extras.grobb)
                for (std::string const& text : PartyBotAI::GetGrobbAssignText(pGroup, leaderGuid, plan.extras))
                    PlanReply(pPlayer, "Check " + title + ": " + text);
            // 45 Anub'Rekhan: the same lines as Show numbers (route length, spot gaps from the route, heal reach).
            if (plan.extras.anub)
                for (std::string const& text : PartyBotAI::GetAnubAssignText(pGroup, leaderGuid, plan.extras))
                    PlanReply(pPlayer, "Check " + title + ": " + text);
            // 46 Heigan: the same lines as Show numbers (eruption gaps of every spot, dance walks, plat, mouth).
            if (plan.extras.heigan)
                for (std::string const& text : PartyBotAI::GetHeiganAssignText(pGroup, leaderGuid, plan.extras))
                    PlanReply(pPlayer, "Check " + title + ": " + text);
            // 47 Gothik: the same lines as Show numbers (sides, puller, spots on the right side of the gate, pull reach).
            if (plan.extras.gothik)
                for (std::string const& text : PartyBotAI::GetGothikAssignText(pGroup, leaderGuid, plan.extras))
                    PlanReply(pPlayer, "Check " + title + ": " + text);
            // 49 Razuvious: the same lines as Show numbers.
            if (plan.extras.raz)
                for (std::string const& text : PartyBotAI::GetRazAssignText(pGroup, leaderGuid, plan.extras))
                    PlanReply(pPlayer, "Check " + title + ": " + text);
            // 48 Faerlina: the same lines as Show numbers (MC priest, add tanks, spot distances).
            if (plan.extras.faer)
                for (std::string const& text : PartyBotAI::GetFaerAssignText(pGroup, leaderGuid, plan.extras))
                    PlanReply(pPlayer, "Check " + title + ": " + text);
        }
        std::string prepareSpots;
        for (PartyBotSpot const& spot : spots)
            if (spot.name.compare(0, 4, "pre_") == 0)
                prepareSpots += (prepareSpots.empty() ? "" : ", ") + spot.name;
        PlanReply(pPlayer, "Check " + title + ": prepare spots: " + (prepareSpots.empty() ? "none (Get in position uses the fight spots)" :
            prepareSpots) + ".");
        PartyBotBossProfile active;
        bool const isActive = PartyBotAI::GetActiveBossProfile(leaderGuid, active) && active.mapId == mapId && active.name == planName;
        PlanReply(pPlayer, "Check " + title + ": plan is " + (isActive ? "ON (active now)." : plan.radius > 0.0f ?
            "off (turns on near the boss)." : "off (radius 0: never turns on by itself).") +
            (inMap ? "" : " You are not in this plan's map (" + std::to_string(mapId) + ")."));
        if (!problems.empty())
            PlanReply(pPlayer, "Check " + title + ": file lines ignored: " + problems);
        return true;
    }

    if (action == "show")
    {
        auto const shown = s_planMarkers.find(leaderGuid);
        if (shown != s_planMarkers.end() && shown->second.plan == planName)
        {
            uint32 const count = uint32(shown->second.markers.size());
            RemovePlanMarkers(leaderGuid);
            PlanReply(pPlayer, "Show spots OFF: " + std::to_string(count) + " marker(s) of " + title + " removed.");
            PlanReply(pPlayer, "BP~done~-");
            return true;
        }
        if (!inMap)
        {
            PlanReply(pPlayer, "Show spots: not shown, you are not in " + title + "'s map (" + std::to_string(mapId) + ").");
            return true;
        }
        uint32 const count = ShowPlanMarkers(pPlayer, planName);
        PlanReply(pPlayer, count ? "Show spots ON: " + std::to_string(count) + " marker(s) for " + title +
            ". Click a marker to see its spot. Press Show spots again to remove them." :
            "Show spots: " + title + " has no saved spots yet, nothing to show.");
        PlanReply(pPlayer, "BP~done~" + std::string(count ? planName : "-"));
        return true;
    }

    // 28 stage 4 (user 2026-11-16: "you can save spots too"): .partybot plan findhide <map> <name> <spot> <near spot>
    // saves <spot> at the ground point nearest to <near spot> (rings of 1.5 yd, up to 30 yd, same floor) that the boss
    // cannot see from spot boss nor from 3 yd around it (his model height; he moves a little), and that is outside his
    // front cone (spot boss -> spot mt, 120 deg + 15 deg each side, 45 yd). Measured, never guessed.
    // 2026-11-17 23:0x (Chromaggus self-tests 1-3: after each Time Lapse he comes back to stand on top of the MT, up to 7 yd off
    // spot boss, and saw the ranged hide spot from there): plans with hidecast also check from spot mt and 3 yd around it.
    if (action == "findhide")
    {
        std::string target, nearName;
        in >> target >> nearName;
        target = ToLowerText(target);
        nearName = ToLowerText(nearName);
        std::vector<PartyBotSpot> const spots = PartyBotAI::GetPlanSpots(leaderGuid, mapId, planName);
        auto const find = [&spots](std::string const& name) -> PartyBotSpot const*
        {
            auto const itr = std::find_if(spots.begin(), spots.end(), [&name](PartyBotSpot const& s) { return s.name == name; });
            return itr == spots.end() ? nullptr : &*itr;
        };
        PartyBotSpot const* pBossSpot = find("boss");
        PartyBotSpot const* pMt = find("mt");
        PartyBotSpot const* pNear = find(nearName);
        if (!inMap || !pBossSpot || !pNear || target.empty())
        {
            PlanReply(pPlayer, "Find hide: not done (needs you in the boss's map, spot boss and spot " + nearName + " saved).");
            SetSentErrorMessage(true);
            return false;
        }
        Map* pMap = pPlayer->GetMap();
        float const eye = PlanBossEyeHeight(pPlayer, plan, inMap);
        if (eye <= 0.0f)
        {
            PlanReply(pPlayer, "Find hide: not done (" + title + " is not within 250 yd of you: his eye height is unknown).");
            SetSentErrorMessage(true);
            return false;
        }
        float const frontAngle = pMt ? std::atan2(pMt->y - pBossSpot->y, pMt->x - pBossSpot->x) : 0.0f;
        float const half = (60.0f + 15.0f) * M_PI_F / 180.0f;
        auto const hidden = [&](float px, float py, float pz)
        {
            static float const offsets[5][2] = { { 0.0f, 0.0f }, { 3.0f, 0.0f }, { -3.0f, 0.0f }, { 0.0f, 3.0f }, { 0.0f, -3.0f } };
            // The game's check (his area spells): from him (his eye height) to the hider + 1 yd; the hider may stand
            // 1.2 yd off the point (self-test 15:21), so the point and 4 points around it.
            static float const around[5][2] = { { 0.0f, 0.0f }, { 1.2f, 0.0f }, { -1.2f, 0.0f }, { 0.0f, 1.2f }, { 0.0f, -1.2f } };
            for (PartyBotSpot const* pFrom : { pBossSpot, plan.extras.hideCastSpells.empty() ? nullptr : pMt })
                if (pFrom)
                    for (auto const& o : offsets)
                        for (auto const& h : around)
                            if (pMap->isInLineOfSight(pFrom->x + o[0], pFrom->y + o[1], pFrom->z + eye,
                                px + h[0], py + h[1], pz + 1.0f, true))
                                return false;
            if (pMt)
            {
                float const dx = px - pBossSpot->x, dy = py - pBossSpot->y;
                float const angle = std::atan2(dy, dx);
                if (dx * dx + dy * dy <= 45.0f * 45.0f && std::fabs(std::remainder(angle - frontAngle, 2.0f * M_PI_F)) <= half)
                    return false;
            }
            return true;
        };
        for (float radius = 0.0f; radius <= 30.0f; radius += 1.5f)
            for (float step = 0.0f; step < 360.0f; step += radius > 0.0f ? 10.0f : 360.0f)
            {
                float const a = step * M_PI_F / 180.0f;
                float const px = pNear->x + radius * std::cos(a), py = pNear->y + radius * std::sin(a);
                float const pz = pMap->GetHeight(px, py, pNear->z + 3.0f);
                if (pz <= INVALID_HEIGHT || std::fabs(pz - pNear->z) > 3.0f || !hidden(px, py, pz))
                    continue;
                std::string reply;
                bool const saved = SaveSpotHere(pPlayer, target, false, px, py, pz, planName, reply);
                char text[200];
                snprintf(text, sizeof(text), "Find hide: %s at %.1f %.1f %.1f, %.1f yd from %s, out of his sight (eye %.1f yd) and front cone. ",
                    target.c_str(), px, py, pz, radius, nearName.c_str(), eye);
                PlanReply(pPlayer, std::string(text) + (saved ? "Saved." : "NOT saved: " + reply));
                if (saved)
                    PlanReply(pPlayer, PlanStateLine(mapId, planName, target, true));
                else
                    SetSentErrorMessage(true);
                return saved;
            }
        PlanReply(pPlayer, "Find hide: no hidden ground within 30 yd of " + nearName + ".");
        SetSentErrorMessage(true);
        return false;
    }

    if (action == "save")
    {
        in >> spotName;
        spotName = ToLowerText(spotName);
        auto const planSpot = std::find_if(plan.planSpots.begin(), plan.planSpots.end(),
            [&spotName](PartyBotPlanSpot const& p) { return p.name == spotName; });
        if (planSpot == plan.planSpots.end())
        {
            PlanReply(pPlayer, "Not saved: " + title + "'s plan has no spot " + spotName + ". Press Reload.");
            return true;
        }
        std::string const label = planSpot->label;
        if (!inMap)
        {
            PlanReply(pPlayer, label + " not saved: you are not in " + title + "'s map (" + std::to_string(mapId) + ").");
            return true;
        }
        if (pPlayer->IsTaxiFlying() || !pPlayer->IsAlive())
        {
            PlanReply(pPlayer, label + " not saved: you must be alive and on the ground.");
            return true;
        }
        std::string runGroup, runPlan;
        bool const recording = PartyBotAI::GetSpotRunRecording(leaderGuid, runGroup, runPlan);
        if (planSpot->style == PB_SPOT_SPREAD)
        {
            if (recording)
            {
                if (runGroup != spotName || runPlan != planName)
                {
                    PlanReply(pPlayer, label + " not started: the spread " + runGroup + (runPlan.empty() ? "" : " of " + PlanTitle(runPlan)) +
                        " is still recording. Press its button again to save it first.");
                    return true;
                }
                // 39 C'Thun (21:02 + 21:14: rings / raid wait saved with 1 point each, the button pressed again within 2-7 s): a press in
                // the first PB_PLAN_RUN_GRACE_MS of a C'Thun recording does not save it early.
                if (planName == "cthun" && s_planRunStartMs.count(leaderGuid) &&
                    WorldTimer::getMSTimeDiffToNow(s_planRunStartMs[leaderGuid]) < PB_PLAN_RUN_GRACE_MS)
                {
                    PlanReply(pPlayer, label + ": still recording - keep walking, it stops by itself (a press after 10 s saves early).");
                    return true;
                }
                std::string reply;
                int32 const saved = PartyBotAI::StopSpotRunRecording(pPlayer, reply);
                PlanReply(pPlayer, reply);
                if (saved > 0)
                {
                    for (std::string const& name : PartyBotAI::SplitSpotGroup(spotName))
                    {
                        std::string const cleared = ClearGroupTargetSpots(pPlayer, mapId, planName, name);
                        if (!cleared.empty())
                            PlanReply(pPlayer, title + ": target-bot spots replaced by " + name + ": " + cleared + " deleted.");
                    }
                    PlanReply(pPlayer, PlanStateLine(mapId, planName, spotName, true));
                    RefreshPlanSettingsAfterSave(pPlayer, mapId, planName, spotName);
                }
                return true;
            }
            std::vector<std::string> const names = PartyBotAI::SplitSpotGroup(spotName);
            uint32 needed = 0;
            for (auto const& bot : GetLeaderBots(pPlayer))
                if (UsesAnySpot(bot.second, names, false))
                    ++needed;
            // 2026-11-23 (user, 2nd time: "cant save spots cause i dont have raid and i cant add raid until i save spots"): with no
            // raid yet, the spread is saved at once as points for a full raid (40) around where you stand, nearest first.
            // 39 C'Thun (user 21:2x: "in room 1 save spot ... im gonna save 40 spots?!"): his spread spot is always saved at once around
            // where he stands (on the Eye), raid or not.
            // 45 Anub'Rekhan (user 2026-11-29 "dps and healer half moon behind anub"): the half moon is always walked, raid or not (no
            // raid yet: points for the plan's ranged + healers, 28 in raid_naxx, + 2).
            if (!needed && planName == "anubrekhan")
                needed = 30;
            if ((!needed && GetLeaderBots(pPlayer).empty()) || planName == "cthun")
            {
                std::string skipped;
                float const cx = pPlayer->GetPositionX(), cy = pPlayer->GetPositionY();
                float cz = pPlayer->GetPositionZ();
                std::vector<PartyBotSpotPoint> const points = PartyBotAI::BuildSpreadPoints(pPlayer->GetMap(), cx, cy, cz, 40,
                    planSpot->yards, skipped);
                if (points.empty() || !PartyBotAI::SaveSpreadSpots(pPlayer, names, planSpot->yards, points, planName))
                {
                    PlanReply(pPlayer, label + " not saved: no free ground around you.");
                    return true;
                }
                PlanReply(pPlayer, label + " saved: " + std::to_string(points.size()) + " points " + FormatYards(planSpot->yards) +
                    " apart around you (no raid yet: points for a full raid, the bots take the nearest ones).");
                PlanReply(pPlayer, PlanStateLine(mapId, planName, spotName, true));
                RefreshPlanSettingsAfterSave(pPlayer, mapId, planName, spotName);
                RemoveSuggestMarkerOf(leaderGuid, planName, spotName);
                return true;
            }
            if (!needed)
            {
                PlanReply(pPlayer, label + " not started: no bot in your raid stands on " + spotName + " (add the raid first).");
                return true;
            }
            Creature const* pBoss = pPlayer->FindNearestCreature(plan.entry, PB_BOSS_SPOT_SEARCH, true);
            PartyBotAI::StartSpotRunRecording(pPlayer, names, planSpot->yards, needed, pBoss, planName);
            s_planRunStartMs[leaderGuid] = WorldTimer::getMSTime() ? WorldTimer::getMSTime() : 1;
            char text[320];
            snprintf(text, sizeof(text), "%s: run now. A point drops every %.0f yd, %u points (one per bot); it stops by itself. "
                "Press the button again to save early.", label.c_str(), planSpot->yards, needed);
            PlanReply(pPlayer, text);
            return true;
        }
        if (recording)
        {
            PlanReply(pPlayer, label + " not saved: the spread " + runGroup + " is recording. Press its button again to save it first.");
            return true;
        }
        // 2026-11-28 (user: "tele me to the spot when clicking and clicking again will save the spot"): a spot with a suggested
        // point (mapinfo) - the first press puts you on it, the next press of the same button saves where you stand then.
        {
            float sx = 0.0f, sy = 0.0f, sz = 0.0f;
            auto const pending = s_suggestTeleported.find(leaderGuid);
            bool const second = pending != s_suggestTeleported.end() && pending->second == planName + "/" + spotName;
            if (!second && FindSuggestPoint(mapId, planName, spotName, sx, sy, sz))
            {
                s_suggestTeleported[leaderGuid] = planName + "/" + spotName;
                // User 2026-11-29 ("save raid just throws me under the ground falling": the mapinfo height of a suggested point was a
                // guess): you land on the floor under / over the point (within 10 yd), half a yard above it.
                float const floorZ = pPlayer->GetMap()->GetHeight(sx, sy, sz + 5.0f);
                if (floorZ > INVALID_HEIGHT + 1.0f && std::fabs(floorZ - sz) <= 10.0f)
                    sz = floorZ;
                sz += 0.5f;
                pPlayer->NearTeleportTo(sx, sy, sz, pPlayer->GetOrientation());
                PlanReply(pPlayer, label + ": you are on its marker. Press " + label + " again to save it here (or walk first, then press).");
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Planner] %s: %s -> teleported to its suggested point %.1f %.1f %.1f", pPlayer->GetName(),
                    spotName.c_str(), sx, sy, sz);
                return true;
            }
            s_suggestTeleported.erase(leaderGuid);
        }
        // 28 stage 4: a stacked/close plan spot for several groups (ranged+healer) saves each group's spot here.
        std::string reply;
        bool saved = true;
        for (std::string const& name : PartyBotAI::SplitSpotGroup(spotName))
        {
            std::string one;
            saved = SaveSpotHere(pPlayer, name, planSpot->style == PB_SPOT_CLOSE, pPlayer->GetPositionX(),
                pPlayer->GetPositionY(), pPlayer->GetPositionZ(), planName, one) && saved;
            reply += (reply.empty() ? "" : " ") + one;
        }
        PlanReply(pPlayer, saved ? label + " saved. " + reply : label + ": " + reply);
        if (saved)
        {
            for (std::string const& name : PartyBotAI::SplitSpotGroup(spotName))
            {
                std::string const cleared = ClearGroupTargetSpots(pPlayer, mapId, planName, name);
                if (!cleared.empty())
                    PlanReply(pPlayer, title + ": target-bot spots replaced by " + name + ": " + cleared + " deleted.");
            }
            PlanReply(pPlayer, PlanStateLine(mapId, planName, spotName, true));
            RefreshPlanSettingsAfterSave(pPlayer, mapId, planName, spotName);
            RemoveSuggestMarkerOf(leaderGuid, planName, spotName); // 2026-11-22: its suggested marker goes
            // 2026-11-19: an anchor saved: every other spot of the plan is computed again (markers too).
            if (!plan.extras.anchors.empty() && spotName.compare(0, 7, "anchor_") == 0)
                ReportAnchorSpots(pPlayer, mapId, planName, title + ": ");
            // Markers shown for this plan: shown again with the new place.
            auto const shown = s_planMarkers.find(leaderGuid);
            if (shown != s_planMarkers.end() && shown->second.plan == planName)
                ShowPlanMarkers(pPlayer, planName);
        }
        return true;
    }

    if (action == "action")
    {
        uint32 index = 0;
        if (!(in >> index) || index < 1 || index > plan.actions.size())
        {
            PlanReply(pPlayer, title + ": that button is not in the plan any more. Press Reload.");
            return true;
        }
        auto const& entry = plan.actions[index - 1];
        PlanReply(pPlayer, title + ": " + entry.first + ".");
        OnPlanButtonRun(pPlayer, mapId, planName, entry.first); // 2026-11-22: B-Teleport / B-Back suggested markers
        std::stringstream list(entry.second);
        for (std::string command; std::getline(list, command, ';');)
        {
            command.erase(0, command.find_first_not_of(' '));
            command.erase(command.find_last_not_of(' ') + 1);
            if (command.empty())
                continue;
            if (command[0] != '.')
                command = "." + command;
            // 39 C'Thun (self-test 23:31: "Save raid spot / wait" buttons did nothing): a spot save is the one plan command a button may run.
            // User 2026-11-27 (Gluth "Threat auto / Threat timer / Stop Ns" buttons were skipped): a setting change may run too.
            if (ToLowerText(command).compare(0, 14, ".partybot plan") == 0 && ToLowerText(command).compare(0, 19, ".partybot plan save") != 0 &&
                ToLowerText(command).compare(0, 18, ".partybot plan set") != 0)
            {
                PlanReply(pPlayer, title + ": skipped " + command + " (a plan button cannot run plan commands).");
                continue;
            }
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Planner] %s: %s \"%s\" -> %s", pPlayer->GetName(), title.c_str(), entry.first.c_str(),
                command.c_str());
            ParseCommands(command.c_str());
        }
        return true;
    }

    // 28 stage 4 guided steps: .partybot plan step <map> <name> <n> runs step n (its commands right here, in order,
    // stopping at the first that fails) and answers BP~step~<map>~<name>~<n>~ok|fail~<one sentence>.
    if (action == "step")
    {
        uint32 index = 0;
        in >> index;
        std::string const prefix = "BP~step~" + std::to_string(mapId) + "~" + planName + "~" + std::to_string(index) + "~";
        auto const answer = [&](bool ok, std::string text)
        {
            std::replace(text.begin(), text.end(), '~', '-');
            std::replace(text.begin(), text.end(), '\n', ' ');
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Planner] %s: %s step %u: %s%s", pPlayer->GetName(), title.c_str(), index,
                ok ? "done" : "NOT DONE: ", ok ? "" : text.c_str());
            s_lastStepResult[leaderGuid] = { ok, text }; // 28 stage 4: read by the self-test
            PlanReply(pPlayer, prefix + (ok ? "ok~" : "fail~") + text);
        };
        if (index < 1 || index > plan.steps.size())
        {
            answer(false, "That step is not in the plan any more: press Restart steps.");
            return true;
        }
        std::string const& step = plan.steps[index - 1];
        size_t actionIndex = 0;
        std::string const kind = PlanStepKind(plan, step, &actionIndex);
        std::vector<std::string> commands;
        if (kind == "action")
        {
            std::stringstream list(plan.actions[actionIndex].second);
            for (std::string command; std::getline(list, command, ';');)
            {
                command.erase(0, command.find_first_not_of(' '));
                command.erase(command.find_last_not_of(' ') + 1);
                if (command.empty())
                    continue;
                if (command[0] == '.')
                    command.erase(0, 1);
                if (ToLowerText(command).compare(0, 13, "partybot plan") == 0 && ToLowerText(command).compare(0, 18, "partybot plan save") != 0)
                    continue; // as the action button: no plan commands (39: a spot save is allowed)
                commands.push_back(command);
            }
        }
        else if (kind == "raid")
            commands.push_back(plan.extras.roster.empty() ? "partybot raid" : "partybot raid " + plan.extras.roster); // 2026-11-19 roster line
        else if (kind == "prepare")
            commands.push_back("partybot plan prepare " + std::to_string(mapId) + " " + planName);
        else if (kind == "spots")
        {
            std::vector<PartyBotSpot> const spots = PartyBotAI::GetPlanSpots(leaderGuid, mapId, planName);
            std::string missing;
            for (PartyBotPlanSpot const& planSpot : plan.planSpots)
                if (!IsPlanSpotSaved(planSpot, spots, nullptr))
                    missing += (missing.empty() ? "" : ", ") + planSpot.label;
            std::string const onHide = PlanSpotsOnHide(plan, spots, inMap ? pPlayer->GetMap() : nullptr, PlanBossEyeHeight(pPlayer, plan, inMap));
            // 2026-11-19 anchor plans: the anchors saved, the other spots computed again; a rule not met stops the step.
            std::string anchorProblems;
            bool const anchors = !plan.extras.anchors.empty();
            if (anchors && missing.empty())
                ReportAnchorSpots(pPlayer, mapId, planName, title + ": ", &anchorProblems);
            // 36 Four Horsemen: mark ranges, spell range, Meteor stack, Holy Wrath spacing, rest out of every mark.
            std::string const fhmProblems = plan.extras.fhm && missing.empty() ?
                PartyBotAI::CheckFhmSpots(spots, inMap ? pPlayer->GetMap() : nullptr) : std::string();
            // 2026-11-26 (user, Gluth: "I FORBID you preventing me to save spots ... never ever put this red text"): the Spots step never
            // blocks and never shows red: unsaved spots and rule remarks are a plain note (the bots without a spot use their role spot).
            if (!missing.empty() || !fhmProblems.empty() || !anchorProblems.empty())
            {
                std::string note = "Spots step done.";
                if (!missing.empty())
                    note += " Not saved (optional): " + missing + ".";
                if (!fhmProblems.empty())
                    note += " Note: " + fhmProblems + ".";
                if (!anchorProblems.empty())
                    note += " Note: " + anchorProblems;
                answer(true, note);
            }
            else if (anchors)
            {
                RemoveSuggestMarkers(leaderGuid, "Spots green"); // 2026-11-22
                answer(true, "All " + std::to_string(plan.planSpots.size()) + " anchors saved; " + std::to_string(plan.extras.places.size()) +
                    " spots computed, every rule met.");
            }
            // 2026-11-17 (user Chromaggus: "remove all of this red text"): placement remarks never block the Spots step of a
            // breath-hiding plan (Check still lists them).
            else if (!onHide.empty() && plan.extras.hideCastSpells.empty())
                answer(true, "Spots step done. Note: " + onHide + ".");
            else
            {
                RemoveSuggestMarkers(leaderGuid, "Spots green"); // 2026-11-22
                answer(true, "All " + std::to_string(plan.planSpots.size()) + " spots are saved.");
            }
            return true;
        }
        else
        {
            answer(false, "Step \"" + step + "\" is not a button of this plan (an action label, Add Raid, Spots or Get in position).");
            return true;
        }
        WorldSession* const pSession = GetSession();
        // Add Raid: bots join a moment after the command; "0 added" with bots already here (raid full) is done too.
        bool const hadBots = kind == "raid" && !GetLeaderBots(pPlayer).empty();
        for (std::string const& command : commands)
        {
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Planner] %s: %s step %u \"%s\" -> .%s", pPlayer->GetName(), title.c_str(), index,
                step.c_str(), command.c_str());
            std::vector<char> text(command.begin(), command.end());
            text.push_back(0);
            WorldSession* const outerCapture = s_captureSession;
            s_captureSession = pSession;
            s_capturedMessage.clear();
            ExecuteCommand(text.data());
            s_captureSession = outerCapture;
            if (!LastCommandOk() && !hadBots)
            {
                answer(false, s_capturedMessage.empty() ? "." + command + " did not work." : s_capturedMessage);
                return true;
            }
        }
        if (kind == "action")
            OnPlanButtonRun(pPlayer, mapId, planName, step); // 2026-11-22: B-Teleport / B-Back suggested markers
        answer(true, step + " done.");
        return true;
    }

    // 28 stage 2: settings (saved in the plan file; the active plan changes at once).
    if (action == "set")
    {
        std::string key, value;
        in >> key >> value;
        key = ToLowerText(key);
        value = ToLowerText(value);
        std::string error, shown;
        int32 const number = std::atoi(value.c_str());
        bool const isNumber = !value.empty() && value.find_first_not_of("-0123456789") == std::string::npos;
        auto range = [&](int32 low, int32 high) { if (!isNumber || number < low || number > high) error = key + " needs " +
            std::to_string(low) + " to " + std::to_string(high); return error.empty(); };
        bool const onOff = value == "on" || value == "off";
        auto edit = [&](PartyBotBossProfile& p)
        {
            if (key == "pull" && p.pull != PB_BOSS_PULL_NONE && range(1, 60)) { p.pullSeconds = uint32(number); shown = value + " s"; }
            else if (key == "healwait" && range(0, 30)) { p.healWaitSeconds = number ? number : -1; shown = number ? value + " s" : "whole timer"; }
            else if (key == "otwait" && range(-1, 25)) { p.otWaitSeconds = number; shown = number < 0 ? "auto" : value + " s"; }
            else if (key == "hide" && p.hideAura && range(1, 30)) { p.hideStacks = uint8(number); shown = value + " stacks"; }
            else if (key == "hidehealer" && p.hideAura && range(0, 30)) { p.hideHealerStacks = uint8(number); shown = number ? value + " stacks" : "never"; }
            else if (key == "hidetank" && p.hideAura && range(1, 30)) { p.hideTankStacks = uint8(number); shown = value + " stacks"; }
            else if (key == "hidemelee" && p.hideAura && range(1, 30)) { p.hideMeleeStacks = uint8(number); shown = value + " stacks"; }
            else if (key == "hideranged" && p.hideAura && range(1, 30)) { p.hideRangedStacks = uint8(number); shown = value + " stacks"; }
            else if (key == "rotate" && p.tanksOnSpot && range(0, 30)) { p.rotateStacks = uint8(number); shown = number ? value + " stacks" : "off"; }
            else if (key == "capstop" && p.threat == PB_THREAT_CAP && range(10, 150))
            {
                // 2026-11-17: start = stop ("resume below") follows the stop; a start above the new stop is lowered to it.
                if (p.capStart == p.capStop || p.capStart > uint8(number))
                    p.capStart = uint8(number);
                p.capStop = uint8(number);
                shown = value + "% (start " + std::to_string(p.capStart) + "%)";
            }
            else if (key == "capstart" && p.threat == PB_THREAT_CAP && range(0, p.capStop)) { p.capStart = uint8(number); shown = value + "%"; }
            else if ((key == "aoe" || key == "pets" || key == "curses" || key == "camp") && onOff)
            {
                bool const on = value == "on";
                (key == "aoe" ? p.aoeOff : key == "pets" ? p.petsOn : key == "curses" ? p.curses : p.camp) = key == "aoe" ? !on : on;
                shown = value;
            }
            else if (key == "maintank" && !value.empty()) { p.mainTank = value; shown = value; }
            else if (key == "hidecastahead" && !p.extras.hideCastSpells.empty() && range(1, 10)) { p.extras.hideCastAhead = uint8(number); shown = value + " s"; }
            else if ((key == "hidecasttank" || key == "hidecastmelee" || key == "hidecastranged" || key == "hidecasthealer") &&
                !p.extras.hideCastSpells.empty() && onOff)
            {
                PartyBotPlanExtras& ex = p.extras;
                (key == "hidecasttank" ? ex.hideCastTank : key == "hidecastmelee" ? ex.hideCastMelee :
                    key == "hidecastranged" ? ex.hideCastRanged : ex.hideCastHealer) = value == "on";
                shown = value;
            }
            else if (key == "shimmer" && !p.extras.shimmer.empty() && onOff) { p.extras.shimmerOn = value == "on"; shown = value; }
            else if (key == "dpsdelay" && p.pull == PB_BOSS_PULL_TANK && p.pullOnSpot && range(0, 60)) { p.extras.dpsDelaySeconds = uint32(number); shown = value + " s"; }
            else if (key == "dpsdelay" && p.extras.phase2Entry && range(0, 30)) { p.extras.dpsDelaySeconds = uint32(number); shown = value + " s"; }
            else if (key == "pausecall" && p.extras.pauseCallPct && onOff) { p.extras.pauseCallOn = value == "on"; shown = value; }
            else if (key == "pausecallpct" && p.extras.pauseCallPct && range(1, 99)) { p.extras.pauseCallPct = uint8(number); shown = value + "%"; }
            else if (key == "fearahead" && p.extras.fearSpell && range(1, 10)) { p.extras.fearAhead = uint8(number); shown = value + " s"; }
            else if (key == "tremor" && p.extras.fearSpell && onOff) { p.extras.tremorOn = value == "on"; shown = value; }
            else if (key == "traps" && p.extras.trapsLine && onOff) { p.extras.trapsOn = value == "on"; shown = value; }
            else if (key == "mthealers" && p.extras.sidesOn && p.extras.phase2Entry && range(0, 10))
            {
                p.extras.mtHealers = uint8(number);
                shown = value;
            }
            else if (key == "cthunrun" && p.extras.cthun && range(0, 15)) { p.extras.cthunRunS = uint8(number); shown = value + " s"; }
            else if (key == "cthunspread" && p.extras.cthun && range(8, 20))
            {
                for (PartyBotPlanSpot& planSpot : p.planSpots)
                    if (planSpot.style == PB_SPOT_SPREAD && planSpot.name.compare(0, 3, "mt+") == 0)
                        planSpot.yards = float(number);
                shown = value + " yd: press Save raid spot";
            }
            else if (key == "cthungap" && p.extras.cthun && range(0, 30)) { p.extras.cthunGapYd = uint8(number); shown = number ? value + " yd" : std::string("all at once"); }
            else if (key == "lowhp" && range(0, 50)) { p.extras.lowHpPct = uint8(number); shown = number ? value + "%" : std::string("off"); }
            else if (key == "threatmode" && (value == "auto" || value == "timer"))
            {
                p.extras.threatTimer = value == "timer";
                shown = value == "timer" ? "timer (no threat cap; damage dealers stop " + std::to_string(p.extras.dpsStopS) + " s at a mechanic)" :
                    std::string("auto (threat cap)");
            }
            else if (key == "dpsstop" && range(1, 10)) { p.extras.dpsStopS = uint8(number); shown = value + " s"; }
            // 43 Loatheb (panel section LOATHEB).
            else if (key == "lqorder" && p.extras.loatheb && (value == "priest" || value == "shaman" || value == "druid"))
            {
                p.extras.lqOrder = value == "priest" ? 0 : value == "shaman" ? 1 : 2;
                shown = value + " first";
            }
            else if (key == "lqgap" && p.extras.loatheb && range(1, 15)) { p.extras.lqGapS = uint8(number); shown = value + " s"; }
            else if (key == "lqbelow" && p.extras.loatheb && range(50, 100)) { p.extras.lqBelowPct = uint8(number); shown = value + "%"; }
            else if (key == "lqemerg" && p.extras.loatheb && range(0, 60)) { p.extras.lqEmergPct = uint8(number); shown = number ? value + "%" : std::string("off"); }
            else if (key == "sporegroups" && p.extras.loatheb && range(0, 8)) { p.extras.sporeGroups = uint8(number); shown = number ? value : std::string("off (anyone kills spores)"); }
            else if (key == "sporeahead" && p.extras.loatheb && range(0, 10)) { p.extras.sporeAheadS = uint8(number); shown = value + " s"; }
            else if (key == "sporewait" && p.extras.loatheb && range(0, 15)) { p.extras.sporeWaitS = uint8(number); shown = value + " s"; }
            else if (key == "lifepct" && p.extras.loatheb && range(10, 70)) { p.extras.lifePct = uint8(number); shown = value + "%"; }
            else if (key == "bandagepct" && p.extras.loatheb && range(0, 90)) { p.extras.bandagePct = uint8(number); shown = number ? value + "%" : std::string("off"); }
            else if (key == "raidheal" && p.extras.loatheb && range(0, 60)) { p.extras.raidHealPct = uint8(number); shown = number ? value + "%" : std::string("off"); }
            else if (key == "healdmgmana" && p.extras.loatheb && range(0, 80)) { p.extras.healDmgMana = uint8(number); shown = value + "%"; }
            else if ((key == "sporehealers" || key == "shadowpot" || key == "bandagestep" || key == "sporechase") && p.extras.loatheb && onOff)
            {
                (key == "sporehealers" ? p.extras.sporeHealers : key == "shadowpot" ? p.extras.loathPot :
                    key == "sporechase" ? p.extras.sporeChase : p.extras.bandageStep) = value == "on";
                shown = value;
            }
            else if (key == "meleepot" && p.extras.loatheb && (value == "shadow" || value == "nature")) { p.extras.meleeNature = value == "nature"; shown = value; }
            // 44 Grobbulus (panel page GROBB).
            else if ((key == "grobbmelee" || key == "grobbcleanse" || key == "grobbleave") && p.extras.grobb && onOff)
            {
                (key == "grobbmelee" ? p.extras.grobbMelee : key == "grobbcleanse" ? p.extras.grobbCleanse : p.extras.grobbMtLeave) = value == "on";
                shown = value;
            }
            else if (key == "grobbdrop" && p.extras.grobb && range(15, 30)) { p.extras.grobbDropYd = uint8(number); shown = value + " yd"; }
            else if (key == "grobbreach" && p.extras.grobb && range(15, 30)) { p.extras.grobbReachYd = uint8(number); shown = value + " yd"; }
            else if (key == "grobbmargin" && p.extras.grobb && range(0, 10)) { p.extras.grobbMarginYd = uint8(number); shown = value + " yd"; }
            // 45 Anub'Rekhan (panel page ANUB).
            else if (key == "anubkitedelay" && p.extras.anub && range(0, 3)) { p.extras.anubKiteDelayS = uint8(number); shown = value + " s"; }
            else if (key == "anubpack" && p.extras.anub && range(0, 1)) { p.extras.anubPackYd = uint8(number); shown = number ? std::string("on (whole run)") : std::string("off (no Pack)"); }
            else if (key == "anubmeleeleave" && p.extras.anub && range(0, 110)) { p.extras.anubMeleeLeaveS = uint8(number); shown = number ? value + " s after a swarm" : std::string("at his cast"); }
            else if (key == "anubmeleeback" && p.extras.anub && range(0, 10)) { p.extras.anubMeleeBackS = uint8(number); shown = value + " s"; }
            else if (key == "anubgap" && p.extras.anub && range(2, 10)) { p.extras.anubGapYd = uint8(number); shown = value + " yd"; }
            else if ((key == "anubg1" || key == "anubg2" || key == "anubg3") && p.extras.anub && range(1, 4))
            {
                p.extras.anubGuardOt[key[5] - '1'] = uint8(number);
                shown = "OT" + value;
            }
            // 46 Heigan (panel page HEIGAN).
            else if (key == "heiganoffset" && p.extras.heigan && range(0, 1500)) { p.extras.heiganOffsetMs = uint16(number); shown = value + " ms after a tick"; }
            else if (key == "heigangap" && p.extras.heigan && range(28, 36)) { p.extras.heiganGapYd = uint8(number); shown = value + " yd from plat"; }
            else if (key == "heiganp1" && p.extras.heigan && (value == "melee" || value == "all"))
            {
                p.extras.heiganP1 = value == "all" ? 1 : 0;
                shown = value == "all" ? std::string("everyone dances (casters in Mana Burn range!)") : std::string("tanks + melee (casters on plat)");
            }
            else if (key == "heiganreturn" && p.extras.heigan && (value == "mouth" || value == "platform"))
            {
                p.extras.heiganReturn = value == "platform" ? 1 : 0;
                shown = value == "platform" ? std::string("mouth, then plat, then the raid") : std::string("mouth, step in after a tick");
            }
            // 47 Gothik (panel page GOTHIK).
            else if (key == "gothdeadtanks" && p.extras.gothik && range(1, 3)) { p.extras.gothDeadTanks = uint8(number); shown = "OT1-OT" + value + " dead side"; }
            else if (key == "gothdeadheal" && p.extras.gothik && range(2, 8)) { p.extras.gothDeadHeal = uint8(number); shown = value + " healers dead side"; }
            else if (key == "gothhold" && p.extras.gothik && range(0, 20)) { p.extras.gothHold = uint8(number); shown = number ? "pause at " + value + " ghosts" : std::string("off"); }
            else if (key == "gothdpswait" && p.extras.gothik && range(0, 10)) { p.extras.gothDpsWait = uint8(number); shown = value + " s"; }
            else if (key == "gothhunters" && p.extras.gothik && (value == "dead" || value == "live")) { p.extras.gothHuntersDead = value == "dead"; shown = value + " side"; }
            else if (key == "gothlive" && p.extras.gothik && (value == "rider" || value == "dk" || value == "trainee"))
            {
                p.extras.gothLiveFirst = value == "rider" ? 0 : value == "dk" ? 1 : 2;
                shown = value + " first";
            }
            else if (key == "gothdead" && p.extras.gothik && (value == "trainee" || value == "rider" || value == "dk" || value == "horse"))
            {
                p.extras.gothDeadFirst = value == "trainee" ? 0 : value == "rider" ? 1 : value == "dk" ? 2 : 3;
                shown = value + " first";
            }
            // 49 Razuvious (panel page RAZUVIOUS).
            else if ((key == "razmc1" || key == "razmc2") && p.extras.raz && range(1, 5)) { (key == "razmc1" ? p.extras.razMc1 : p.extras.razMc2) = uint8(number); shown = "priest" + value; }
            else if (key == "razahead" && p.extras.raz && range(5, 30)) { p.extras.razAheadS = uint8(number); shown = value + " s before the control ends"; }
            else if (key == "razswap" && p.extras.raz && range(2, 15)) { p.extras.razSwapS = uint8(number); shown = value + " s left"; }
            else if (key == "razswappct" && p.extras.raz && range(0, 60)) { p.extras.razSwapPct = uint8(number); shown = number ? "below " + value + "%" : std::string("off"); }
            else if (key == "razpull" && p.extras.raz && (value == "priest" || value == "mt"))
            {
                p.extras.razPullMt = value == "mt" ? 1 : 0;
                shown = value == "mt" ? std::string("MT pulls with Shield Wall") : std::string("priest Mind Control pull");
            }
            // 48 Faerlina (panel page FAERLINA).
            else if (key == "faermc" && p.extras.faer && range(1, 5)) { p.extras.faerMcPriest = uint8(number); shown = "priest" + value; }
            else if (key == "faerahead" && p.extras.faer && range(3, 20)) { p.extras.faerAheadS = uint8(number); shown = value + " s before her Enrage"; }
            else if (key == "faerstop" && p.extras.faer && range(0, 90)) { p.extras.faerStopPct = uint8(number); shown = number ? "below " + value + "%" : std::string("never"); }
            else if (key == "faerembrace" && p.extras.faer && (value == "after" || value == "now"))
            {
                p.extras.faerEmbraceNow = value == "now" ? 1 : 0;
                shown = value == "now" ? std::string("at once (Enrage only 30 s later)") : std::string("after her Enrage (60 s free)");
            }
            else if (key == "naturepot" && (p.extras.grobb || p.extras.anub || p.extras.heigan) && (value == "off" || value == "pull" || value == "cd"))
            {
                p.extras.grobbPot = value == "off" ? 0 : value == "pull" ? 1 : 2;
                shown = value;
            }
            else if (key == "leverrogue" && p.extras.leverEntry && isNumber && range(1, 20))
            {
                p.extras.leverRogue = uint32(number);
                shown = "rogue" + value;
            }
            else if (key.compare(0, 5, "sand_") == 0 && range(0, 20))
            {
                bool found = false;
                for (auto& cure : p.extras.cures)
                    for (auto& entry : cure.supplyFor)
                        if ("sand_" + entry.first == key)
                        {
                            entry.second = uint8(number);
                            found = true;
                        }
                if (found)
                    shown = value;
                else
                    error = "no supply " + key.substr(5) + " in this plan";
            }
            else if (error.empty())
                error = "unknown setting " + key + " " + value + " for this plan";
        };
        PartyBotBossProfile active;
        bool const isActive = PartyBotAI::GetActiveBossProfile(leaderGuid, active) && active.mapId == mapId && active.name == planName;
        PartyBotBossProfile& target = isActive ? active : plan;
        edit(target);
        if (!error.empty())
        {
            PlanReply(pPlayer, title + ": not changed, " + error + ".");
            return true;
        }
        if (!PartyBotAI::WriteBossProfile(target))
        {
            PlanReply(pPlayer, title + ": not changed, could not write the file.");
            return true;
        }
        if (isActive)
            PartyBotAI::SetActiveBossProfile(leaderGuid, &target);
        PlanReply(pPlayer, title + ": " + key + " = " + shown + " (saved" + (isActive ? ", active now)." : ", used when the plan is on)."));
        // 43 (user 2026-11-27 acceptance: "each control changes the behaviour when clicked, verified in the log"): every change logged.
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Planner] %s: %s setting %s = %s (%s)", pPlayer->GetName(), title.c_str(), key.c_str(),
            shown.c_str(), isActive ? "active now" : "saved, plan off");
        if (key == "maintank" && isActive)
            PlanReply(pPlayer, ApplyMainTank(pPlayer, target.mainTank));
        SendPlanSettings(pPlayer, target, isActive);
        return true;
    }

    // 28 stage 2: fight switches (plan must be on; reset on Panic, wipe, kill, plan off).
    if (action == "switch")
    {
        std::string key, value;
        in >> key >> value;
        PartyBotBossProfile active;
        if (!PartyBotAI::GetActiveBossProfile(leaderGuid, active) || active.mapId != mapId || active.name != planName)
        {
            PlanReply(pPlayer, "Switch not changed: plan " + title + " is off. Press Plan on first.");
            return true;
        }
        bool const on = value == "on";
        PartyBotPlanSwitches switches = PartyBotAI::GetPlanSwitches(leaderGuid);
        std::string text;
        if (key == "dpspause")
        {
            switches.dpsPause = on;
            uint32 count = 0;
            for (auto const& bot : GetLeaderBots(pPlayer))
                if (bot.second->GetRole() == ROLE_MELEE_DPS || bot.second->GetRole() == ROLE_RANGE_DPS)
                {
                    bot.second->SetDpsPause(on);
                    ++count;
                }
            text = on ? "Pause DPS ON: " + std::to_string(count) + " damage dealer(s) hold until you switch it off." :
                "Pause DPS OFF: damage dealers attack again.";
        }
        else if (key == "nuke")
        {
            switches.nuke = on;
            text = on ? "Nuke ON: damage dealers ignore the threat cap and the hide spots." : "Nuke OFF: threat cap and hiding as the plan says.";
        }
        else if (key == "rotation" && !active.swapSpells.empty())
        {
            switches.swapOff = !on;
            text = on ? "Tank rotation ON: the next tank taunts after the boss's swap spell." : "Tank rotation OFF: no taunt swaps.";
        }
        else
        {
            PlanReply(pPlayer, "Switch " + key + " does not exist for " + title + ".");
            return true;
        }
        PartyBotAI::SetPlanSwitches(leaderGuid, switches);
        PlanReply(pPlayer, title + ": " + text);
        SendPlanSettings(pPlayer, active, true);
        return true;
    }

    // 28 stage 2: Get in position = every bot to its prepare spot (else its fight spot) and holds it.
    if (action == "prepare")
    {
        auto const stateItr = s_bossStates.find(leaderGuid);
        PartyBotBossProfile active;
        if (stateItr == s_bossStates.end() || !PartyBotAI::GetActiveBossProfile(leaderGuid, active) || active.mapId != mapId ||
            active.name != planName)
        {
            PlanReply(pPlayer, "Get in position: not done, plan " + title + " is off. Turn it on first (Plan on, or the step that does it).");
            SetSentErrorMessage(true); // 28 stage 4: a guided step sees the failure
            return false;
        }
        // 2026-11-18 21:2x: the plan's main tank again here (the raid is added after the plan went on).
        if (active.mainTank != "auto")
            PlanReply(pPlayer, ApplyMainTank(pPlayer, active.mainTank));
        // 2026-11-20 08:2x: the twins seats already here (soulstones, shadow resistance gear and the warlock tanks' Flask of the Titans
        // need them before the pull); boss go assigns them again.
        if (active.extras.twinsMelee)
            PlanReply(pPlayer, AssignTwinsSlots(pPlayer));
        // 2026-11-21 (Sapphiron try 23:10: Get in position 1 s after Add Raid sent 0 bots; they followed the user into his middle):
        // not done while the raid is still joining or empty, so the step does not move on.
        if (GetLeaderBots(pPlayer).empty() || s_raidJoinMs.count(leaderGuid))
        {
            PlanReply(pPlayer, "Get in position: not done, the bots are still joining the raid. Press it again in a few seconds.");
            SetSentErrorMessage(true);
            return false;
        }
        uint32 onPrepare = 0, onFight = 0;
        std::string without;
        for (auto const& bot : GetLeaderBots(pPlayer))
        {
            if (!bot.first->IsAlive())
                continue;
            std::string const where = bot.second->GoToPrepareSpot();
            if (where.empty())
                without += (without.empty() ? "" : ", ") + std::string(bot.first->GetName());
            else if (where.compare(0, 4, "pre_") == 0)
                ++onPrepare;
            else
                ++onFight;
        }
        stateItr->second.prepare = true;
        if (active.extras.fhm) // 36 Four Horsemen: the corner groups' parties (totems, Blood Pact); no old B-Go pending
        {
            PartyBotAI::ClearFhmPull(pPlayer->GetObjectGuid());
            PlanReply(pPlayer, ApplyFhmParties(pPlayer));
        }
        // 28 stage 4 (user: no potions or preparing at the pull): gear swap and flasks happen here, before Boss Go.
        std::string const gear = ApplyProfileGear(pPlayer, stateItr->second);
        if (!gear.empty())
            PlanReply(pPlayer, gear);
        for (auto const& bot : GetLeaderBots(pPlayer))
            if (bot.first->IsAlive())
                bot.second->QueueConsumes("get in position");
        SendPlanPhase(pPlayer, mapId, planName, "prepare");
        PlanReply(pPlayer, "Get in position: " + std::to_string(onPrepare) + " bot(s) to prepare spots, " + std::to_string(onFight) +
            " to fight spots (no prepare spot)" + (without.empty() ? "." : "; no spot at all (follow): " + without + "."));
        return true;
    }

    // 28 stage 2: quick save with the ground-click marker: the next aedm click saves the spot(s).
    if (action == "quick")
    {
        std::string group, shape, phase, where;
        float yards = 0.0f;
        in >> group >> shape >> yards >> phase >> where; // 2026-11-17 (user): where "me" = save at the leader's feet, no marker
        if (!inMap)
        {
            PlanReply(pPlayer, "Quick save: you are not in " + title + "'s map (" + std::to_string(mapId) + ").");
            return true;
        }
        PlanQuickSave quick;
        quick.mapId = mapId;
        quick.plan = planName;
        quick.shape = shape;
        quick.yards = yards;
        quick.prepare = phase == "prepare";
        bool const hidePhase = phase == "hide"; // 2026-11-17 (user): a target bot's own hide spot
        if (group == "melee" || group == "ranged" || group == "healer")
            quick.names = { group };
        else if (group == "rangedhealer")
            quick.names = { "ranged", "healer" };
        // 2026-11-17 (user: "why can't I choose close, stack, spread myself with the class and role spot saves"): any spot of the
        // plan (its button) or a class spot, saved with the shape chosen in the panel.
        else if (group != "target" && (std::string(" warrior hunter mage warlock priest shaman druid rogue ").find(" " + group + " ") != std::string::npos ||
            std::any_of(plan.planSpots.begin(), plan.planSpots.end(), [&group](PartyBotPlanSpot const& p) { return p.name == group; })))
            quick.names = PartyBotAI::SplitSpotGroup(group);
        else if (group == "target")
        {
            Player* pTarget = GetSelectedPlayer();
            PartyBotAI* pAI = pTarget && pTarget != pPlayer ? GetCommandedPartyBotAI(pTarget) : nullptr;
            if (!pAI)
            {
                PlanReply(pPlayer, "Quick save: target one of your bots first.");
                return true;
            }
            // A tank's own spot is its slot spot (mt, ot1, ..); others get a spot under their name.
            // A tank's own spot is its slot spot (mt, ot1, ..); others their role number (healer2, ..).
            quick.names = { pAI->GetNumberName() };
            if (quick.names.front().empty())
            {
                PlanReply(pPlayer, "Quick save: " + std::string(pTarget->GetName()) + " has no role number (no role or a tank without slot).");
                return true;
            }
            quick.single = true;
        }
        if (quick.names.empty() || (shape != "stack" && shape != "close" && shape != "spread") ||
            (shape == "close" && (yards < 0.5f || yards > 10.0f)) || (shape == "spread" && (yards < 1.0f || yards > 30.0f)))
        {
            PlanReply(pPlayer, "Quick save: unknown group/shape/size (" + group + " " + shape + " " + std::to_string(yards) + ").");
            return true;
        }
        if (hidePhase && !quick.single)
        {
            PlanReply(pPlayer, "Quick save Hide: only for a target bot (groups use their Hide buttons).");
            return true;
        }
        if (quick.prepare)
            for (auto& name : quick.names)
                name = "pre_" + name;
        if (hidePhase)
            for (auto& name : quick.names)
                name = "hide_" + name;
        quick.time = WorldTimer::getMSTime();
        auto const old = s_planQuickSaves.find(leaderGuid);
        if (old != s_planQuickSaves.end())
            PlanReply(pPlayer, "Quick save " + PartyBotAI::JoinSpotGroup(old->second.names) + " cancelled (not clicked), replaced by the new one.");
        s_planQuickSaves[leaderGuid] = quick;
        // 2026-11-17 17:2x (user: "make place marker able to switch to me staying on the exact spot ... mark doesn't go accurate a
        // lot of times"): the same save as a marker click, at the leader's own position.
        if (where == "me")
        {
            HandlePlanQuickClick(pPlayer, pPlayer->GetPositionX(), pPlayer->GetPositionY(), pPlayer->GetPositionZ());
            return true;
        }
        PlanReply(pPlayer, "Quick save " + PartyBotAI::JoinSpotGroup(quick.names) + " (" + shape +
            (shape == "stack" ? "" : " " + FormatYards(yards)) + (quick.prepare ? ", Prepare" : hidePhase ? ", hide" : ", fight") +
            "): click the ground with the marker now (60 s)." + (hidePhase ? " This bot hides there instead of its group's hide spot." : ""));
        return true;
    }

    // 2026-11-19 (user: "Show spots: teleport button per computed spot so I can look"): you go to a saved spot of the plan.
    if (action == "teleport")
    {
        in >> spotName;
        spotName = ToLowerText(spotName);
        std::vector<PartyBotSpot> const spots = PartyBotAI::GetPlanSpots(leaderGuid, mapId, planName);
        auto const spot = std::find_if(spots.begin(), spots.end(), [&spotName](PartyBotSpot const& s) { return s.name == spotName; });
        if (!inMap || spot == spots.end())
        {
            PlanReply(pPlayer, !inMap ? "Teleport: go into " + title + "'s map first." : "Teleport: " + PartyBotAI::GetSpotLabel(spotName) +
                " is not computed yet (save the anchors).");
            return true;
        }
        pPlayer->NearTeleportTo(spot->x, spot->y, spot->z + 0.5f, pPlayer->GetOrientation());
        PlanReply(pPlayer, "You stand on " + PartyBotAI::GetSpotLabel(spotName) + ".");
        return true;
    }

    if (action == "spotgo")
    {
        PartyBotBossProfile active;
        if (!PartyBotAI::GetActiveBossProfile(leaderGuid, active) || active.mapId != mapId || active.name != planName)
        {
            PlanReply(pPlayer, "All bots to their spots: not done, plan " + title + " is off. Press Plan on first.");
            return true;
        }
        char go[] = "go";
        return HandlePartyBotSpotCommand(go);
    }

    if (action == "target" || action == "untarget" || action == "class" || action == "unclass")
    {
        if (!inMap)
        {
            PlanReply(pPlayer, "Not done: you are not in " + title + "'s map (" + std::to_string(mapId) + ").");
            return true;
        }
        static char const* const classes[] = { "warrior", "hunter", "mage", "warlock", "priest", "shaman", "druid", "rogue" };
        if (action == "unclass")
        {
            // 28 stage 3: fight and prepare class spots (pre_<class>).
            std::string cleared;
            for (char const* cls : classes)
                for (std::string const& name : { std::string(cls), "pre_" + std::string(cls) })
                    if (PartyBotAI::ClearSpot(pPlayer, name, planName))
                        cleared += (cleared.empty() ? "" : ", ") + name;
            PlanReply(pPlayer, title + ": class spots deleted: " + (cleared.empty() ? "none were saved" : cleared) +
                ". Those bots use their role spots again.");
            return true;
        }
        std::string spot;
        if (action == "class")
        {
            in >> spot;
            spot = ToLowerText(spot);
            if (std::find_if(std::begin(classes), std::end(classes), [&spot](char const* c) { return spot == c; }) == std::end(classes))
            {
                PlanReply(pPlayer, "Class spot not saved: unknown class " + spot + ".");
                return true;
            }
        }
        else
        {
            Player* pTarget = GetSelectedPlayer();
            if (!pTarget || pTarget == pPlayer || !GetCommandedPartyBotAI(pTarget))
            {
                PlanReply(pPlayer, "Not done: target one of your bots first.");
                return true;
            }
            // 28 (user 2026-11-16): the bot's spot is saved under its role number (healer2) or tank slot, never its name.
            PartyBotAI const* pTargetAI = GetCommandedPartyBotAI(pTarget);
            spot = pTargetAI->GetNumberName();
            if (spot.empty())
            {
                PlanReply(pPlayer, "Not done: " + std::string(pTarget->GetName()) + " has no role number (no role or a tank without slot).");
                return true;
            }
            if (action == "untarget" && pTargetAI->GetRole() == ROLE_TANK)
            {
                // 2026-11-17: a tank's own hide spot (hide_ot1) is deleted; its slot spot stays (spot buttons).
                bool const cleared = PartyBotAI::ClearSpot(pPlayer, "hide_" + spot, planName);
                PlanReply(pPlayer, cleared ? title + ": hide_" + spot + " deleted; " + spot + " hides on the tanks' hide spot again." :
                    "Not deleted: " + std::string(pTarget->GetName()) + " is tank " + spot + " (no own hide spot saved); slot spots are saved with their spot buttons.");
                return true;
            }
        }
        if (action == "untarget")
        {
            // 28 stage 3: its own fight spot and its own prepare spot (pre_<name>).
            std::string cleared;
            for (std::string const& name : { spot, "pre_" + spot, "hide_" + spot })
                if (PartyBotAI::ClearSpot(pPlayer, name, planName))
                    cleared += (cleared.empty() ? "" : " and ") + name;
            PlanReply(pPlayer, cleared.empty() ? title + ": " + spot + " has no own spot (fight, prepare or hide)." :
                title + ": " + cleared + " deleted; " + spot + " uses its role spots again.");
            return true;
        }
        std::string reply;
        bool const saved = SaveSpotHere(pPlayer, spot, true, pPlayer->GetPositionX(), pPlayer->GetPositionY(), pPlayer->GetPositionZ(),
            planName, reply);
        PlanReply(pPlayer, saved ? title + ": " + reply + " This bot stands here instead of its role spot." : title + ": " + reply);
        auto const shown = s_planMarkers.find(leaderGuid);
        if (saved && shown != s_planMarkers.end() && shown->second.plan == planName)
            ShowPlanMarkers(pPlayer, planName);
        return true;
    }

    // 2026-11-18 (user: "a Melee healer button: I target a healer, click, it is a melee healer; I still save where they stand
    // and hide"): the targeted healer bot joins the plan's healgroup melee (by class number, priest2), or leaves it when it
    // is in it already. Spots are not touched (Melee heal / Hide melee spot buttons).
    if (action == "meleehealer")
    {
        Player* pTarget = GetSelectedPlayer();
        PartyBotAI const* pTargetAI = pTarget && pTarget != pPlayer ? GetCommandedPartyBotAI(pTarget) : nullptr;
        if (!pTargetAI || pTargetAI->GetRole() != ROLE_HEALER)
        {
            PlanReply(pPlayer, "Melee healer: not changed. Target one of your healer bots first.");
            return true;
        }
        std::string const classNumber = pTargetAI->GetClassNumberName(), number = pTargetAI->GetNumberName();
        PartyBotBossProfile active;
        bool const isActive = PartyBotAI::GetActiveBossProfile(leaderGuid, active) && active.mapId == mapId && active.name == planName;
        PartyBotBossProfile& target = isActive ? active : plan;
        auto& list = target.healMelee;
        size_t const before = list.size();
        list.erase(std::remove_if(list.begin(), list.end(), [&](std::string const& n) { return n == classNumber || n == number; }), list.end());
        bool const added = list.size() == before;
        if (added)
            list.push_back(classNumber);
        if (!PartyBotAI::WriteBossProfile(target))
        {
            PlanReply(pPlayer, title + ": melee healers not changed, could not write the file.");
            return true;
        }
        if (isActive)
            PartyBotAI::SetActiveBossProfile(leaderGuid, &target);
        PlanReply(pPlayer, title + ": " + pTarget->GetName() + " (" + classNumber + ") " + (added ?
            "is a melee healer now: stands on Melee heal, heals the melee, hides on Hide melee." :
            "is no melee healer any more: heals the raid from the Healer spot.") +
            " Melee healers: " + std::to_string(list.size()) + ".");
        SendPlanSettings(pPlayer, target, isActive);
        return true;
    }

    PlanReply(pPlayer, "Use .partybot plan sync | panic | check|save|show|action|target|untarget|class|unclass|meleehealer|spotgo <map> <name> ..");
    return true;
}

// .partybot models [16|112]: item looks of patch 1.6 or 1.12 for the items listed in the world table
// custom_item_model_16 (entry, patch_row = the item_template row the server uses, display_16,
// display_112). Changes that row and the loaded item data at once (kept over restarts); clients see it
// after a full client restart with the client WDB folder deleted. Stats are untouched.
bool ChatHandler::HandlePartyBotModelsCommand(char* args)
{
    std::string const arg = args ? std::string(args) : std::string();
    bool const to112 = arg.find("112") != std::string::npos;
    bool const to16 = !to112 && arg.find("16") != std::string::npos;
    std::unique_ptr<QueryResult> result(WorldDatabase.Query("SELECT `entry`, `patch_row`, `display_16`, `display_112` FROM `custom_item_model_16`"));
    if (!result)
    {
        SendSysMessage("Models: table custom_item_model_16 is missing or empty.");
        SetSentErrorMessage(true);
        return false;
    }
    uint32 total = 0, now16 = 0, changed = 0;
    do
    {
        Field* fields = result->Fetch();
        uint32 const entry = fields[0].GetUInt32();
        uint32 const patchRow = fields[1].GetUInt32();
        uint32 const display16 = fields[2].GetUInt32();
        uint32 const display112 = fields[3].GetUInt32();
        ItemPrototype const* pProto = sObjectMgr.GetItemPrototype(entry);
        if (!pProto)
            continue;
        ++total;
        if (to16 || to112)
        {
            uint32 const wanted = to16 ? display16 : display112;
            if (pProto->DisplayInfoID != wanted)
            {
                const_cast<ItemPrototype*>(pProto)->DisplayInfoID = wanted;
                WorldDatabase.PExecute("UPDATE `item_template` SET `display_id`=%u WHERE `entry`=%u AND `patch`=%u", wanted, entry, patchRow);
                ++changed;
            }
        }
        if (pProto->DisplayInfoID == display16)
            ++now16;
    } while (result->NextRow());

    if (to16 || to112)
    {
        PSendSysMessage("Models: %u of %u items changed, now %s looks. To see it: exit WoW fully, delete the WDB folder in the WoW folder, start WoW again.",
            changed, total, to16 ? "patch 1.6" : "patch 1.12");
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: models %s, %u of %u items changed", m_session->GetPlayer()->GetName(),
            to16 ? "1.6" : "1.12", changed, total);
    }
    else
        PSendSysMessage("Models: %u of %u items have the 1.6 look. Use .partybot models 16 or .partybot models 112.", now16, total);
    return true;
}

void PlayerBotMgr::SetMoveHereChoice(ObjectGuid leaderGuid, MoveHereChoice const& choice)
{
    std::lock_guard<std::mutex> guard(m_moveHereLock);
    m_moveHereChoices[leaderGuid] = choice;
}

static std::string ToLowerCopy(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return text;
}

// Called when the leader casts aedm on the ground: the chosen party bots hold the clicked spot.
void PlayerBotMgr::OrderMoveHere(Player* pLeader, float x, float y, float z)
{
    // 28 stage 2: a pending Boss Planner quick save takes the click instead.
    if (HandlePlanQuickClick(pLeader, x, y, z))
        return;
    MoveHereChoice choice;
    {
        std::lock_guard<std::mutex> guard(m_moveHereLock);
        auto itr = m_moveHereChoices.find(pLeader->GetObjectGuid());
        if (itr != m_moveHereChoices.end())
            choice = itr->second;
    }

    ChatHandler handler(pLeader->GetSession());
    Group* pGroup = pLeader->GetGroup();
    if (!pGroup)
    {
        handler.SendSysMessage("Move here: you are not in a group.");
        return;
    }

    std::string moved;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* pMember = itr->getSource();
        if (!pMember || pMember == pLeader || !pMember->IsInMap(pLeader))
            continue;
        PartyBotAI* pAI = dynamic_cast<PartyBotAI*>(pMember->AI());
        if (!pAI)
            continue;

        std::string const name = ToLowerCopy(pMember->GetName());
        bool const chosen = choice.all ||
            (choice.roleMask & (1 << pAI->GetRole())) ||
            (choice.selected && pLeader->GetSelectionGuid() == pMember->GetObjectGuid()) ||
            std::find(choice.names.begin(), choice.names.end(), name) != choice.names.end();
        if (!chosen)
            continue;

        GetCommandedPartyBotAI(pMember)->OrderHoldSpot(pLeader->GetMapId(), x, y, z);
        moved += moved.empty() ? pMember->GetName() : std::string(", ") + pMember->GetName();
    }

    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: move here (%.1f, %.1f, %.1f) map %u -> %s",
        pLeader->GetName(), x, y, z, pLeader->GetMapId(), moved.empty() ? "nobody" : moved.c_str());
    if (moved.empty())
        handler.SendSysMessage("Move here: no chosen bot in your group (see .partybot moveto).");
    else
        handler.PSendSysMessage("Move here: %s.", moved.c_str());
}

// .partybot moveto <words>: who walks to the spot of the next aedm cast. Words (spaces or commas):
// all, tank, melee, ranged, healer, target (the bot selected at cast time), or bot names.
bool ChatHandler::HandlePartyBotMoveToCommand(char* args)
{
    Player* pPlayer = GetSession()->GetPlayer();
    PlayerBotMgr::MoveHereChoice choice;
    choice.all = false;

    std::string text = args ? args : "";
    std::replace(text.begin(), text.end(), ',', ' ');
    std::istringstream words(text);
    std::string word;
    std::string summary;
    while (words >> word)
    {
        std::string const lower = ToLowerCopy(word);
        if (lower == "all")
            choice.all = true;
        else if (lower == "tank" || lower == "tanks")
            choice.roleMask |= 1 << ROLE_TANK;
        else if (lower == "melee")
            choice.roleMask |= 1 << ROLE_MELEE_DPS;
        else if (lower == "ranged" || lower == "range")
            choice.roleMask |= 1 << ROLE_RANGE_DPS;
        else if (lower == "healer" || lower == "healers")
            choice.roleMask |= 1 << ROLE_HEALER;
        else if (lower == "target")
            choice.selected = true;
        else
        {
            bool found = false;
            if (Group* pGroup = pPlayer->GetGroup())
                for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
                    if (Player* pMember = itr->getSource())
                        if (dynamic_cast<PartyBotAI*>(pMember->AI()) && ToLowerCopy(pMember->GetName()) == lower)
                            found = true;
            if (!found)
            {
                PSendSysMessage("Unknown word '%s'. Use: all, tank, melee, ranged, healer, target, or a party bot's name.",
                    word.c_str());
                SetSentErrorMessage(true);
                return false;
            }
            choice.names.push_back(lower);
        }
        summary += summary.empty() ? lower : std::string(", ") + lower;
    }

    if (summary.empty())
    {
        SendSysMessage("Usage: .partybot moveto all|tank|melee|ranged|healer|target|<bot name> (combine with spaces or commas)");
        SetSentErrorMessage(true);
        return false;
    }

    sPlayerBotMgr.SetMoveHereChoice(pPlayer->GetObjectGuid(), choice);
    PSendSysMessage("Move here: %s. Cast aedm and click the spot.", summary.c_str());
    return true;
}

bool ChatHandler::HandlePartyBotPullCommand(char* args)
{
    return HandlePartyBotPullHelper(args, false);
}

// .partybot rpull [seconds]: like pull, but the tank shoots the target and waits for it.
bool ChatHandler::HandlePartyBotRangedPullCommand(char* args)
{
    return HandlePartyBotPullHelper(args, true);
}

bool ChatHandler::HandlePartyBotPullHelper(char* args, bool ranged)
{
    Player* pPlayer = GetSession()->GetPlayer();
    Unit* pTarget = GetSelectedUnit();
    if (!pTarget || !pPlayer->IsValidAttackTarget(pTarget, true))
    {
        SendSysMessage(LANG_SELECT_CHAR_OR_CREATURE);
        SetSentErrorMessage(true);
        return false;
    }

    Group* pGroup = pPlayer->GetGroup();
    if (!pGroup)
    {
        SendSysMessage("You are not in a group.");
        SetSentErrorMessage(true);
        return false;
    }

    // B9: a pull never breaks crowd control (bots would ignore the target): say so, change nothing.
    if (pTarget->HasBreakableByDamageCrowdControlAura())
    {
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: pull %s refused (crowd-controlled, use attack)",
            pPlayer->GetName(), CombatBotBaseAI::GetLogName(pTarget).c_str());
        PSendSysMessage("%s is crowd-controlled: a pull would not break it. Use attack to break it and fight it.",
            pTarget->GetName());
        SetSentErrorMessage(true);
        return false;
    }

    // .partybot pull [seconds]: damage dealers wait this long (default 10 s).
    uint32 seconds;
    if (!ExtractUInt32(&args, seconds))
        seconds = 10;
    uint32 const duration = seconds * IN_MILLISECONDS;

    std::string tanks, paused, healerCC;
    for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        if (Player* pMember = itr->getSource())
        {
            if (pMember == pPlayer)
                continue;

            if (pMember->AI())
            {
                if (PartyBotAI* pAI = GetCommandedPartyBotAI(pMember))
                {
                    if (pAI->m_role == ROLE_MELEE_DPS || pAI->m_role == ROLE_RANGE_DPS)
                    {
                        pAI->StartPullWait(duration);
                        paused += paused.empty() ? pMember->GetName() : std::string(", ") + pMember->GetName();
                        continue;
                    }
                    else if (pAI->m_role == ROLE_TANK)
                    {
                        if (pMember->IsValidAttackTarget(pTarget))
                        {
                            pAI->OrderAttack(pTarget, false, ranged);
                            tanks += tanks.empty() ? pMember->GetName() : std::string(", ") + pMember->GetName();
                        }
                    }
                    else if (pAI->m_role == ROLE_HEALER && pAI->HasPendingCCMark())
                    {
                        // Healers never wait: they crowd-control their marks at once (19d).
                        pAI->StartHealerPullCC(duration);
                        healerCC += healerCC.empty() ? pMember->GetName() : std::string(", ") + pMember->GetName();
                    }
                }
            }
        }
    }

    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Pull] %s: %s %s, tank %s, DPS paused %u s: %s, healer CC: %s",
        pPlayer->GetName(), ranged ? "ranged pull" : "pull", CombatBotBaseAI::GetLogName(pTarget).c_str(),
        tanks.empty() ? "none" : tanks.c_str(), seconds, paused.empty() ? "none" : paused.c_str(),
        healerCC.empty() ? "none" : healerCC.c_str());
    PSendSysMessage("Tank party bots are %s %s, DPS party bots are paused for %u seconds.",
        ranged ? "shooting to pull" : "pulling", pTarget->GetName(), seconds);
    return true;
}

bool ChatHandler::HandlePartyBotUnequipCommand(char* args)
{
    Player* pTarget = GetSelectedPlayer();
    if (!pTarget)
    {
        SendSysMessage(LANG_NO_CHAR_SELECTED);
        SetSentErrorMessage(true);
        return false;
    }

    char* cId = ExtractKeyFromLink(&args, "Hitem");
    if (!cId)
        return false;

    uint32 itemId = 0;
    if (!ExtractUInt32(&cId, itemId))
        return false;

    uint32 count = pTarget->GetItemCount(itemId, false);
    if (!count)
    {
        SendSysMessage("Target does not have that item.");
        SetSentErrorMessage(true);
        return false;
    }

    if (pTarget->AI())
    {
        if (PartyBotAI* pAI = GetCommandedPartyBotAI(pTarget))
        {
            pTarget->DestroyItemCount(itemId, count, true);
            return true;
        }
    }

    SendSysMessage("Target is not a party bot.");
    SetSentErrorMessage(true);
    return false;
}

bool ChatHandler::HandlePartyBotRemoveCommand(char* args)
{
    // 23 (user 2026-11-14): .partybot remove all = every party bot of your group (was: only the selected one).
    char* word = ExtractArg(&args);
    if (word && std::string(word) == "all")
    {
        uint32 count = 0;
        Player* pPlayer = GetSession()->GetPlayer();
        if (Group* pGroup = pPlayer->GetGroup())
            for (GroupReference* itr = pGroup->GetFirstMember(); itr != nullptr; itr = itr->next())
                if (Player* pMember = itr->getSource())
                    if (pMember != pPlayer)
                        if (PartyBotAI* pAI = GetCommandedPartyBotAI(pMember))
                        {
                            pAI->botEntry->requestRemoval = true;
                            ++count;
                        }
        PSendSysMessage("%u party bot(s) removed.", count);
        sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: remove all (%u bots)", pPlayer->GetName(), count);
        return true;
    }

    // 2026-11-17 (user: prove a GM watcher cannot block a re-added bot; the self-test leader selects nothing):
    // .partybot remove <bot name | number (melee8, healer2, mt, ot1) | class number (mage3)> = that bot of your group.
    if (word)
    {
        Player* pPlayer = GetSession()->GetPlayer();
        std::string const wanted = ToLowerText(word);
        for (auto const& bot : GetLeaderBots(pPlayer))
            if (ToLowerText(bot.first->GetName()) == wanted || bot.second->GetNumberName() == wanted ||
                bot.second->GetClassNumberName() == wanted)
            {
                bot.second->botEntry->requestRemoval = true;
                PSendSysMessage("%s removed.", bot.first->GetName());
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[Order] %s: remove %s (%s)", pPlayer->GetName(), wanted.c_str(), bot.first->GetName());
                return true;
            }
        PSendSysMessage("No bot of your group is called or numbered %s.", word);
        SetSentErrorMessage(true);
        return false;
    }

    Player* pTarget = GetSelectedPlayer();
    if (!pTarget)
    {
        SendSysMessage(LANG_NO_CHAR_SELECTED);
        SetSentErrorMessage(true);
        return false;
    }

    if (pTarget->AI())
    {
        if (PartyBotAI* pAI = GetCommandedPartyBotAI(pTarget))
        {
            pAI->botEntry->requestRemoval = true;
            return true;
        }
    }

    SendSysMessage("Target is not a party bot.");
    SetSentErrorMessage(true);
    return false;
}

bool ChatHandler::HandleBattleBotAddAlteracCommand(char* args)
{
    return HandleBattleBotAddCommand(args, BATTLEGROUND_QUEUE_AV);
}

bool ChatHandler::HandleBattleBotAddArathiCommand(char* args)
{
    return HandleBattleBotAddCommand(args, BATTLEGROUND_QUEUE_AB);
}

bool ChatHandler::HandleBattleBotAddWarsongCommand(char* args)
{
    return HandleBattleBotAddCommand(args, BATTLEGROUND_QUEUE_WS);
}

bool ChatHandler::HandleBattleBotAddCommand(char* args, uint8 bg)
{
    if (!*args)
    {
        SendSysMessage("Incorrect syntax. Expected faction");
        SetSentErrorMessage(true);
        return false;
    }

    Team botTeam = HORDE;
    uint32 botLevel = sWorld.getConfig(CONFIG_UINT32_MAX_PLAYER_LEVEL);
    bool isTemporary = false;
    std::string option;
    if (char* arg1 = ExtractArg(&args))
    {
        option = arg1;
        if (option == "horde")
            botTeam = HORDE;
        else if (option == "alliance")
            botTeam = ALLIANCE;
        else
        {
            SendSysMessage("Incorrect syntax. Expected faction");
            SetSentErrorMessage(true);
            return false;
        }


        ExtractUInt32(&args, botLevel);


        if (char* tempStr = ExtractArg(&args))
        {
            if (strcmp(tempStr, "temp") == 0)
                isTemporary = true;
        }
    }

    sPlayerBotMgr.AddBattleBot(BattleGroundQueueTypeId(bg), botTeam, botLevel, isTemporary);
    return true;
}

bool ChatHandler::HandleBattleBotRemoveCommand(char* args)
{
    Player* pTarget = GetSelectedPlayer();
    if (!pTarget)
    {
        SendSysMessage(LANG_NO_CHAR_SELECTED);
        SetSentErrorMessage(true);
        return false;
    }

    if (pTarget->AI())
    {
        if (BattleBotAI* pAI = dynamic_cast<BattleBotAI*>(pTarget->AI()))
        {
            pAI->botEntry->requestRemoval = true;
            return true;
        }
    }

    SendSysMessage("Target is not a battle bot.");
    SetSentErrorMessage(true);
    return false;
}

bool ChatHandler::HandleBattleBotRemoveAllCommand(char* args)
{
    sPlayerBotMgr.DeleteBattleBots();
    SendSysMessage("Removed all battlebots.");
    return true;
}

#define SPELL_RED_GLOW 20370

void ShowBattleBotPathHelper(Map* pMap, BattleBotPath* pPath, uint32 id)
{
    for (const auto& point : *pPath)
    {
        if (Creature* pWaypoint = pMap->SummonCreature(VISUAL_WAYPOINT, point.x, point.y, point.z, 0.0f, TEMPSUMMON_TIMED_DESPAWN, 120000, true))
        {
            // Show path id as level to distinguish individual paths.
            pWaypoint->SetUInt32Value(UNIT_FIELD_LEVEL, id);

            // Mark points that have script attached.
            if (point.pFunc)
                pWaypoint->CastSpell(pWaypoint, SPELL_RED_GLOW, true);
        }
    }
}

bool ChatHandler::HandleBattleBotShowPathCommand(char* args)
{
    Player* pTarget = GetSelectedPlayer();
    if (!pTarget)
    {
        SendSysMessage(LANG_NO_CHAR_SELECTED);
        SetSentErrorMessage(true);
        return false;
    }

    if (pTarget->AI())
    {
        if (BattleBotAI* pAI = dynamic_cast<BattleBotAI*>(pTarget->AI()))
        {
            if (pAI->m_currentPath)
                ShowBattleBotPathHelper(pTarget->GetMap(), pAI->m_currentPath, 1);
            else
                SendSysMessage("Target is not following a path.");

            return true;
        }
    }

    SendSysMessage("Target is not a battle bot.");
    SetSentErrorMessage(true);
    return false;
}

bool ChatHandler::HandleBattleBotShowAllPathsCommand(char* args)
{
    Player* pPlayer = m_session->GetPlayer();
    BattleGround* pBG = pPlayer->GetBattleGround();
    if (!pBG)
    {
        SendSysMessage("You are not in a battleground.");
        return false;
    }

    std::vector<BattleBotPath*> const* pPaths;

    switch (pBG->GetTypeID())
    {
        case BATTLEGROUND_AB:
        {
            pPaths = &vPaths_AB;
            break;
        }
        case BATTLEGROUND_AV:
        {
            pPaths = &vPaths_AV;
            break;
        }
        case BATTLEGROUND_WS:
        {
            pPaths = &vPaths_WS;
            break;
        }
        default:
            return false;
    }

    uint32 id = 1;
    for (const auto& path : *pPaths)
    {
        ShowBattleBotPathHelper(pPlayer->GetMap(), path, id++);
    }

    PSendSysMessage("Showing %u paths for battleground.", id);
    return true;
}

// ---------------------------------------------------------------------------------------------
// 28 stage 4 (CLAUDE.md rule 4, user 2026-11-16): self-test of a boss plan with no player online. Trigger: a file
// selftest_request.txt in the server folder with "<leader name> <map> <plan>" (e.g. "Raidtester 469 firemaw"). The leader's
// account must be offline. The server logs the leader in as a bot (no client), runs the plan's guided steps exactly like
// the panel buttons (Boss Go repeated while the boss is not near yet), puts the leader in GM mode after Boss Go (a passive
// leader is no target), waits for the fight to end (kill, wipe or timeout), writes [SelfTest] lines + selftest_result.txt,
// removes the bots and logs the leader out. The [Fight] report of the fight is in PlayerBots.log as usual.
#define PB_SELFTEST_FILE "selftest_request.txt"
#define PB_SELFTEST_RESULT "selftest_result.txt"
#define PB_SELFTEST_GO_MS (6 * MINUTE * IN_MILLISECONDS)     // Boss Go retried this long (patrol)
#define PB_SELFTEST_PULL_MS (7 * MINUTE * IN_MILLISECONDS)   // after Boss Go: the boss must fight within this
#define PB_SELFTEST_FIGHT_MS (15 * MINUTE * IN_MILLISECONDS) // fight longer than this = timeout

enum SelfTestPhase : uint8 { PB_ST_IDLE, PB_ST_LOGIN, PB_ST_WATCHER, PB_ST_STEPS, PB_ST_PULL, PB_ST_FIGHT, PB_ST_REPORT, PB_ST_LOGOUT };

struct SelfTestState
{
    SelfTestPhase phase = PB_ST_IDLE;
    std::string leaderName, plan;
    uint32 mapId = 0;
    uint32 leaderLow = 0;
    uint32 phaseStart = 0, nextAction = 0, pollTimer = 0;
    uint32 step = 0;              // next step (1-based)
    uint32 goStart = 0;           // first Boss Go try
    uint32 fightStart = 0, quietSince = 0;
    uint32 botsAtStart = 0, minAlive = 0;
    ObjectGuid bossGuid;            // found alive once, then followed (dead = kill)
    std::vector<std::string> setup; // request lines 2..: commands run as the leader before the steps (e.g. findhide)
    // 2026-11-18 21:0x (Nefarian self-test: the encounter starts on Nefarius' gossip option, which the leader cannot click): request
    // lines "aftergo <command>" run as the leader right after the last step (Boss Go), e.g. "aftergo .instance setdata 6045 1".
    std::vector<std::string> afterGo;
    // 2026-11-17 (user watches self-tests as GM "Watcher"): request line "watcher <name>" logs that character in too
    // (its account must be offline), puts it in GM mode, invisible, into the leader's raid copy (.goname) before the
    // steps, and logs it out at the end. Proves a GM watcher changes nothing.
    std::string watcherName;
    uint32 watcherLow = 0;
    bool watcherSent = false;
    // 37 (2026-11-25, Patchwerk acceptance "boss info + Check pass" before any fight): request line "checkonly" runs only the
    // setup commands (e.g. .partybot boss info, .partybot plan check ..), then ends: no plan steps, no Boss Go, no fight.
    bool checkOnly = false;
    std::vector<std::string> lines; // result lines
};
static SelfTestState s_selfTest;

static void SelfTestLine(std::string const& text)
{
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[SelfTest] %s", text.c_str());
    s_selfTest.lines.push_back(text);
}

static void SelfTestEnd(char const* result)
{
    SelfTestLine(std::string("RESULT: ") + result);
    s_selfTest.phase = PB_ST_REPORT;
    s_selfTest.phaseStart = WorldTimer::getMSTime();
}

// "40 players, 1 GM" in the leader's map (self-test step lines: who is in the raid copy).
static std::string SelfTestMapCount(Player* pLeader)
{
    // 39 (C'Thun self-test 22:33:59 crash: GetMap assertion right after a far teleport, the leader was between maps).
    if (!pLeader->FindMap() || pLeader->IsBeingTeleported())
        return "between maps (teleport)";
    uint32 const all = pLeader->GetMap()->GetPlayers().getSize();
    uint32 const gms = all - pLeader->GetMap()->GetPlayersCountExceptGMs();
    return std::to_string(all) + " players, " + std::to_string(gms) + " GM" + (gms == 1 ? "" : "s");
}

static bool SelfTestCommand(Player* pLeader, std::string const& command)
{
    ChatHandler handler(pLeader->GetSession());
    bool const ok = handler.ExecuteCommandNow(command.c_str());
    sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[SelfTest] %s -> %s", command.c_str(), ok ? "ok" : "failed");
    return ok;
}

static void UpdateSelfTest(uint32 diff)
{
    SelfTestState& st = s_selfTest;
    st.pollTimer += diff;
    if (st.pollTimer < 500)
        return;
    st.pollTimer = 0;
    uint32 const now = WorldTimer::getMSTime();

    if (st.phase == PB_ST_IDLE)
    {
        FILE* pFile = fopen(PB_SELFTEST_FILE, "r");
        if (!pFile)
            return;
        char line[256] = {};
        if (!fgets(line, sizeof(line), pFile))
            line[0] = 0;
        std::vector<std::string> setup, afterGo;
        std::string watcherName;
        bool checkOnly = false;
        for (char more[256] = {}; fgets(more, sizeof(more), pFile);)
        {
            std::string command = more;
            command.erase(command.find_last_not_of("\r\n ") + 1);
            if (ToLowerText(command) == "checkonly")
                checkOnly = true;
            else if (!command.empty() && command[0] == '.')
                setup.push_back(command);
            else if (ToLowerText(command).compare(0, 8, "aftergo ") == 0)
                afterGo.push_back(command.substr(8));
            else if (ToLowerText(command).compare(0, 8, "watcher ") == 0)
                watcherName = command.substr(8);
        }
        fclose(pFile);
        remove(PB_SELFTEST_FILE);
        std::istringstream in(line);
        st = SelfTestState();
        st.setup = setup;
        st.afterGo = afterGo;
        st.watcherName = watcherName;
        st.checkOnly = checkOnly;
        in >> st.leaderName >> st.mapId >> st.plan;
        st.plan = ToLowerText(st.plan);
        SelfTestLine("request: leader " + st.leaderName + ", plan " + std::to_string(st.mapId) + " " + st.plan);
        ObjectGuid const guid = sObjectMgr.GetPlayerGuidByName(st.leaderName);
        PartyBotBossProfile profile;
        std::string problems;
        if (guid.IsEmpty())
            return SelfTestEnd("no character with that name");
        if (!PartyBotAI::LoadBossProfile(st.mapId, st.plan, profile, problems) || profile.steps.empty())
            return SelfTestEnd("plan missing or without step lines");
        st.leaderLow = guid.GetCounter();
        if (!sPlayerBotMgr.AddBot(st.leaderLow, false, new PlayerBotAI()))
            return SelfTestEnd("leader could not log in (is its account online? log out first)");
        st.phase = PB_ST_LOGIN;
        st.phaseStart = now;
        return;
    }

    // Only our bot session counts as the leader: a player who logs in with that account takes the character over
    // (13:38 test: the runner then sent its cleanup commands to the real player).
    Player* pLeader = ObjectAccessor::FindPlayerNotInWorld(ObjectGuid(HIGHGUID_PLAYER, st.leaderLow));
    bool const takenOver = pLeader && pLeader->GetSession() && !pLeader->GetSession()->GetBot();
    if (pLeader && (!pLeader->IsInWorld() || takenOver))
        pLeader = nullptr;
    if (takenOver && st.phase != PB_ST_REPORT && st.phase != PB_ST_LOGOUT)
    {
        SelfTestLine("a player logged in with the leader's account: test stopped (log out during a self-test)");
        st.leaderLow = 0; // never touch the player's session
        return SelfTestEnd("STOPPED: the leader's account was logged in by a player");
    }

    switch (st.phase)
    {
        case PB_ST_LOGIN:
            if (pLeader && !pLeader->IsBeingTeleported())
            {
                SelfTestLine("leader " + st.leaderName + " is in the world (map " + std::to_string(pLeader->GetMapId()) + ")");
                for (auto const& command : st.setup)
                    SelfTestLine("setup " + command + ": " + (SelfTestCommand(pLeader, command) ? "ok" : "FAILED"));
                if (st.checkOnly)
                    return SelfTestEnd("check only: setup commands done (no steps, no fight)");
                st.phase = PB_ST_STEPS;
                st.step = 1;
                st.nextAction = now + 3000;
                if (!st.watcherName.empty())
                {
                    ObjectGuid const watcherGuid = sObjectMgr.GetPlayerGuidByName(st.watcherName);
                    if (watcherGuid.IsEmpty())
                        return SelfTestEnd(("no watcher character " + st.watcherName).c_str());
                    if (!sPlayerBotMgr.AddBot(watcherGuid.GetCounter(), false, new PlayerBotAI()))
                        return SelfTestEnd("watcher could not log in (is its account online? log out first)");
                    st.watcherLow = watcherGuid.GetCounter();
                    st.phase = PB_ST_WATCHER;
                    st.phaseStart = now;
                }
            }
            else if (WorldTimer::getMSTimeDiff(st.phaseStart, now) > 60000)
                SelfTestEnd("leader did not get into the world within 60 s");
            return;
        case PB_ST_WATCHER:
        {
            if (!pLeader)
                return SelfTestEnd("leader left the world while the watcher logged in");
            Player* pWatcher = ObjectAccessor::FindPlayerNotInWorld(ObjectGuid(HIGHGUID_PLAYER, st.watcherLow));
            if (pWatcher && pWatcher->GetSession() && !pWatcher->GetSession()->GetBot())
            {
                st.watcherLow = 0; // never touch the player's session
                return SelfTestEnd("STOPPED: the watcher's account was logged in by a player");
            }
            if (WorldTimer::getMSTimeDiff(st.phaseStart, now) > 60000)
                return SelfTestEnd("watcher did not reach the leader's raid copy within 60 s");
            if (!pWatcher || !pWatcher->IsInWorld() || pWatcher->IsBeingTeleported())
                return;
            if (!st.watcherSent)
            {
                st.watcherSent = true;
                for (char const* command : { ".gm on", ".gm visible off" })
                    SelfTestCommand(pWatcher, command);
                SelfTestCommand(pWatcher, ".goname " + st.leaderName);
                return;
            }
            if (pWatcher->GetMap() != pLeader->GetMap())
                return;
            SelfTestLine("watcher " + st.watcherName + " is in the leader's raid copy (instance " +
                std::to_string(pLeader->GetInstanceId()) + ", " + (pWatcher->IsGameMaster() ? "GM" : "NOT GM") + ", " +
                (pWatcher->IsGMVisible() ? "VISIBLE" : "invisible") + "): " + SelfTestMapCount(pLeader));
            st.phase = PB_ST_STEPS;
            st.nextAction = now + 3000;
            return;
        }
        case PB_ST_STEPS:
        {
            if (!pLeader)
                return SelfTestEnd("leader left the world during the steps");
            if (int32(st.nextAction - now) > 0 || pLeader->IsBeingTeleported())
                return; // not yet (getMSTimeDiff is unsigned both ways: no use for "in the future")
            PartyBotBossProfile profile;
            std::string problems;
            if (!PartyBotAI::LoadBossProfile(st.mapId, st.plan, profile, problems) || st.step > profile.steps.size())
                return SelfTestEnd("plan changed during the test");
            std::string const label = profile.steps[st.step - 1];
            std::string const kind = PlanStepKind(profile, label);
            s_lastStepResult.erase(pLeader->GetObjectGuid());
            SelfTestCommand(pLeader, ".partybot plan step " + std::to_string(st.mapId) + " " + st.plan + " " + std::to_string(st.step));
            auto const result = s_lastStepResult.find(pLeader->GetObjectGuid());
            bool const ok = result != s_lastStepResult.end() && result->second.first;
            std::string const text = result != s_lastStepResult.end() ? result->second.second : "no answer";
            bool const last = st.step == profile.steps.size();
            // 39 (C'Thun self-test 22:33:59): a step that teleports to another map runs its next command before the leader landed
            // ("No single boss profile on this map"); the same step again once it is there (as the user's second press did).
            if (!ok && (pLeader->IsBeingTeleported() || !pLeader->FindMap() || pLeader->GetMapId() != st.mapId) &&
                WorldTimer::getMSTimeDiff(st.phaseStart, now) < 60000)
            {
                SelfTestLine("step " + std::to_string(st.step) + " " + label + ": NOT DONE while teleporting - again once landed");
                st.nextAction = now + 3000;
                return;
            }
            if (!ok && last)
            {
                // Boss Go: repeated while the boss has not come near (patrol).
                if (!st.goStart)
                    st.goStart = now;
                if (WorldTimer::getMSTimeDiff(st.goStart, now) > PB_SELFTEST_GO_MS)
                    return SelfTestEnd(("step " + label + " never worked: " + text).c_str());
                st.nextAction = now + 3000;
                return;
            }
            SelfTestLine("step " + std::to_string(st.step) + " " + label + ": " + (ok ? "done" : "NOT DONE (" + text + ")") +
                " [" + SelfTestMapCount(pLeader) + "]");
            if (!ok && kind != "spots")
                return SelfTestEnd(("step " + label + " failed: " + text).c_str());
            if (!ok)
                SelfTestLine("FINDING: Spots step refused; the test goes on with the spots as saved");
            if (last)
            {
                for (auto const& command : st.afterGo)
                    SelfTestCommand(pLeader, command);
                SelfTestCommand(pLeader, ".gm on"); // the passive leader is no target
                st.phase = PB_ST_PULL;
                st.phaseStart = now;
                st.botsAtStart = uint32(GetLeaderBots(pLeader).size());
                st.minAlive = st.botsAtStart;
                return;
            }
            ++st.step;
            st.nextAction = now + (kind == "raid" ? 10000 : kind == "prepare" ? 15000 : kind == "action" ? 4000 : 2000);
            return;
        }
        case PB_ST_PULL:
        case PB_ST_FIGHT:
        {
            if (!pLeader)
                return SelfTestEnd("leader left the world during the fight");
            PartyBotBossProfile profile;
            std::string problems;
            PartyBotAI::LoadBossProfile(st.mapId, st.plan, profile, problems);
            // 14:06 self-test: FindNearestCreature(.., false) finds dead ones only: the fight start was never seen.
            Creature* pBoss = !st.bossGuid.IsEmpty() ? pLeader->GetMap()->GetCreature(st.bossGuid) :
                pLeader->FindNearestCreature(profile.entry, 250.0f, true);
            if (pBoss && st.bossGuid.IsEmpty())
                st.bossGuid = pBoss->GetObjectGuid();
            uint32 alive = 0;
            for (auto const& bot : GetLeaderBots(pLeader))
                if (bot.first->IsAlive())
                    ++alive;
            st.minAlive = std::min(st.minAlive, alive);
            if (st.phase == PB_ST_PULL)
            {
                if (pBoss && pBoss->IsInCombat())
                {
                    st.phase = PB_ST_FIGHT;
                    st.fightStart = now;
                    SelfTestLine("pull: the boss fights " + std::to_string(WorldTimer::getMSTimeDiff(st.phaseStart, now) / 1000) +
                        " s after Boss Go, on " + (pBoss->GetVictim() ? pBoss->GetVictim()->GetName() : "nobody"));
                }
                else if (WorldTimer::getMSTimeDiff(st.phaseStart, now) > PB_SELFTEST_PULL_MS)
                    SelfTestEnd("no pull within 7 min after Boss Go");
                return;
            }
            uint32 const fightSec = WorldTimer::getMSTimeDiff(st.fightStart, now) / 1000;
            // 2026-11-18 21:3x (Nefarian self-test 2 "KILL in 268 s, 1 of 39 alive": Nefarius despawns on a wipe too): with a phase 2
            // boss in the plan the kill is his corpse; the plan boss gone without it = wipe.
            if ((!pBoss || !pBoss->IsAlive()) && profile.extras.phase2Entry &&
                !pLeader->FindNearestCreature(profile.extras.phase2Entry, 250.0f, false))
                return SelfTestEnd(("WIPE after " + std::to_string(fightSec) + " s (" + std::to_string(alive) +
                    " bots alive, plan boss gone, no " + std::to_string(profile.extras.phase2Entry) + " corpse)").c_str());
            if (!pBoss || !pBoss->IsAlive())
            {
                char text[160];
                snprintf(text, sizeof(text), "KILL in %u s, %u of %u bots alive at the end (lowest %u)", fightSec, alive, st.botsAtStart, st.minAlive);
                return SelfTestEnd(text);
            }
            if (!alive)
                return SelfTestEnd(("WIPE after " + std::to_string(fightSec) + " s (all bots dead), boss at " +
                    std::to_string(uint32(pBoss->GetHealthPercent())) + "%").c_str());
            if (!pBoss->IsInCombat())
            {
                if (!st.quietSince)
                    st.quietSince = now;
                else if (WorldTimer::getMSTimeDiff(st.quietSince, now) > 10000)
                    return SelfTestEnd(("RESET after " + std::to_string(fightSec) + " s (boss left the fight), " +
                        std::to_string(alive) + " bots alive").c_str());
            }
            else
                st.quietSince = 0;
            if (fightSec * IN_MILLISECONDS > PB_SELFTEST_FIGHT_MS)
                SelfTestEnd(("TIMEOUT after " + std::to_string(fightSec) + " s, boss at " + std::to_string(uint32(pBoss->GetHealthPercent())) + "%").c_str());
            return;
        }
        case PB_ST_REPORT:
            // The [Fight] report prints 5 s after the fight; then clean up.
            if (WorldTimer::getMSTimeDiff(st.phaseStart, now) < 8000)
                return;
            if (pLeader)
            {
                SelfTestCommand(pLeader, ".partybot remove all");
                SelfTestCommand(pLeader, ".partybot boss off");
                SelfTestCommand(pLeader, ".gm off");
            }
            if (FILE* pOut = fopen(PB_SELFTEST_RESULT, "w"))
            {
                for (auto const& text : st.lines)
                    fprintf(pOut, "%s\n", text.c_str());
                fclose(pOut);
            }
            st.phase = PB_ST_LOGOUT;
            st.phaseStart = now;
            return;
        case PB_ST_LOGOUT:
            if (WorldTimer::getMSTimeDiff(st.phaseStart, now) < 3000)
                return;
            if (st.leaderLow)
                sPlayerBotMgr.DeleteBot(st.leaderLow);
            if (st.watcherLow)
            {
                sPlayerBotMgr.DeleteBot(st.watcherLow);
                sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[SelfTest] watcher logged out");
            }
            sLog.Out(LOG_PLAYERBOTS, LOG_LVL_BASIC, "[SelfTest] finished, leader logged out");
            st = SelfTestState();
            return;
        default:
            return;
    }
}
