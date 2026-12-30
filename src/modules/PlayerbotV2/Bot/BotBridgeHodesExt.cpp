#include "BotBridgeHodesExt.h"

#include "BotAI.h"
#include "BotBridgeFormat.h"
#include "BotRegistry.h"
#include "Quest/CompanionQuest.h"
#include "../Fleet/BotAccountMgr.h"
#include "../Services.h"

#include "Creature.h"
#include "DB2Stores.h"
#include "Group.h"
#include "Map.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "QuestDef.h"
#include "SocialMgr.h"
#include "World.h"
#include "WorldSession.h"

#include <algorithm>
#include <cctype>
#include <deque>
#include <fmt/format.h>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace Playerbot::BridgeHodesExt {

namespace {

struct RecentChatEntry
{
    std::string who;
    std::string text;
    uint32      ms = 0;
};

std::mutex g_recent_chat_mtx;
std::unordered_map<std::string, std::deque<RecentChatEntry>> g_recent_chat;

} // namespace

std::string LocalizedQuestTitle(uint32 quest_id)
{
    Quest const* qt = sObjectMgr->GetQuestTemplate(quest_id);
    if (!qt)
        return {};
    std::string title = qt->GetLogTitle();
    if (QuestTemplateLocale const* ql = sObjectMgr->GetQuestLocale(quest_id))
        ObjectMgr::GetLocaleString(ql->LogTitle, sWorld->GetDefaultDbcLocale(), title);
    return title;
}

std::string LocalizedCreatureEntryName(uint32 entry)
{
    CreatureTemplate const* ct = sObjectMgr->GetCreatureTemplate(entry);
    if (!ct)
        return {};
    std::string name = ct->Name;
    if (CreatureLocale const* cl = sObjectMgr->GetCreatureLocale(entry))
        ObjectMgr::GetLocaleString(cl->Name, sWorld->GetDefaultDbcLocale(), name);
    return name;
}

std::string LocalizedObjectName(WorldObject const* wo)
{
    if (!wo)
        return {};
    if (Unit const* u = wo->ToUnit())
    {
        if (Creature const* c = u->ToCreature())
        {
            std::string loc = c->GetNameForLocaleIdx(sWorld->GetDefaultDbcLocale());
            if (!loc.empty())
                return loc;
        }
    }
    return wo->GetName();
}

std::string FirstQuestEnderName(uint32 quest_id)
{
    auto bounds = sObjectMgr->GetCreatureQuestInvolvedRelationReverseBounds(quest_id);
    for (auto const& [qid, entry] : bounds)
    {
        (void)qid;
        std::string n = LocalizedCreatureEntryName(entry);
        if (!n.empty())
            return n;
    }
    return {};
}

bool FindNearestQuestEnderSpawn(Player const* bot, uint32 quest_id,
                                float& out_x, float& out_y, float& out_z,
                                std::string& out_name)
{
    if (!bot || !bot->GetMap())
        return false;
    std::unordered_set<uint32> entries;
    auto bounds = sObjectMgr->GetCreatureQuestInvolvedRelationReverseBounds(quest_id);
    for (auto const& [qid, entry] : bounds)
    {
        (void)qid;
        entries.insert(entry);
    }
    if (entries.empty())
        return false;

    uint32 const map_id = bot->GetMapId();
    float best_d2 = -1.0f;
    uint32 best_entry = 0;
    for (auto const& [spawn_id, data] : sObjectMgr->GetAllCreatureData())
    {
        (void)spawn_id;
        if (data.mapId != map_id || !entries.contains(data.id))
            continue;
        float const dx = data.spawnPoint.GetPositionX() - bot->GetPositionX();
        float const dy = data.spawnPoint.GetPositionY() - bot->GetPositionY();
        float const d2 = dx * dx + dy * dy;
        if (best_d2 < 0.0f || d2 < best_d2)
        {
            best_d2 = d2;
            best_entry = data.id;
            out_x = data.spawnPoint.GetPositionX();
            out_y = data.spawnPoint.GetPositionY();
            out_z = data.spawnPoint.GetPositionZ();
        }
    }
    if (best_d2 < 0.0f)
        return false;
    out_name = LocalizedCreatureEntryName(best_entry);
    if (out_name.empty())
        out_name = "quest NPC";
    return true;
}

std::string TruncateUtf8(std::string const& s, std::size_t max_bytes)
{
    if (s.size() <= max_bytes)
        return s;
    std::size_t n = max_bytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80)
        --n;
    return s.substr(0, n);
}

std::string ScopeKeyFor(Player const* bot, std::string const& channel)
{
    if (!bot)
        return {};
    if (channel == "general")
        return "ch:" + std::to_string(uint32(bot->GetTeam())) + ":1:" + std::to_string(bot->GetZoneId());
    if (channel == "trade")
        return "ch:" + std::to_string(uint32(bot->GetTeam())) + ":2:0";
    if (channel == "lfg")
        return "ch:" + std::to_string(uint32(bot->GetTeam())) + ":lfg:0";
    if (channel == "guild")
        return bot->GetGuildId() ? ("guild:" + std::to_string(bot->GetGuildId())) : std::string();
    if (channel == "party" || channel == "raid")
        return bot->GetGroup() ? ("grp:" + std::to_string(bot->GetGroup()->GetGUID().GetCounter())) : std::string();
    if (channel == "say" || channel == "yell")
        return "say:" + std::to_string(bot->GetMapId()) + ":" + std::to_string(bot->GetAreaId() ? bot->GetAreaId() : bot->GetZoneId());
    return {};
}

void NoteRecentChat(std::string const& scope_key, std::string const& who,
                    std::string const& text, uint32 now_ms)
{
    std::lock_guard<std::mutex> lk(g_recent_chat_mtx);
    if (g_recent_chat.size() > 512)
        g_recent_chat.clear();
    std::deque<RecentChatEntry>& q = g_recent_chat[scope_key];
    q.push_back(RecentChatEntry{ who, TruncateUtf8(text, 140), now_ms });
    while (q.size() > 8)
        q.pop_front();
}

std::string BuildRecentChatJson(std::string const& scope_key, uint32 now_ms,
                                std::string const& exclude_who,
                                std::string const& exclude_text)
{
    if (scope_key.empty())
        return {};
    std::lock_guard<std::mutex> lk(g_recent_chat_mtx);
    auto it = g_recent_chat.find(scope_key);
    if (it == g_recent_chat.end() || it->second.empty())
        return {};
    std::string excl = TruncateUtf8(exclude_text, 140);
    std::string out = "[";
    int added = 0;
    for (RecentChatEntry const& e : it->second)
    {
        if (now_ms - e.ms > 300000u)
            continue;
        if (!exclude_who.empty() && e.who == exclude_who && e.text == excl && now_ms - e.ms < 5000u)
            continue;
        if (added > 0)
            out += ",";
        uint32 const age_s = (now_ms >= e.ms) ? ((now_ms - e.ms) / 1000u) : 0u;
        out += "{\"who\":\"" + Bridge::JsonEscape(e.who) + "\",\"text\":\"" + Bridge::JsonEscape(e.text) + "\",\"age_s\":" + std::to_string(age_s) + "}";
        ++added;
    }
    out += "]";
    return added > 0 ? out : std::string();
}

void FillBotExtras(Bridge::Event& e, Player* p, uint32& quest_id)
{
    if (WorldSession const* sess = p->GetSession())
    {
        uint32 const acct = sess->GetAccountId();
        e.numbers.emplace_back("account", int64(acct));
        e.fields.emplace_back("account_kind", acct > 0 ? (Services::Accounts().is_pool_account(acct) ? "pool" : "human") : "unknown");
    }
    else
        e.fields.emplace_back("account_kind", "unknown");

    e.fields.emplace_back("gender", p->GetGender() == GENDER_FEMALE ? "female" : "male");

    e.numbers.emplace_back("hp_pct", int64(std::clamp(int(p->GetHealthPct()), 0, 100)));
    int64 mana_pct = -1;
    if (p->GetMaxPower(POWER_MANA) > 0)
        mana_pct = int64(std::clamp(int(uint64(p->GetPower(POWER_MANA)) * 100u / uint64(p->GetMaxPower(POWER_MANA))), 0, 100));
    e.numbers.emplace_back("mana_pct", mana_pct);
    e.numbers.emplace_back("in_combat", p->IsInCombat() ? 1 : 0);

    if (BotAI* ai = Services::Registry().ai(p->GetGUID().GetCounter()))
    {
        bool const in_inst = p->GetMap() && p->GetMap()->Instanceable();
        char const* mode = "controlled";
        if (p->GetGroup() && !in_inst && !ai->dungeon_active())
        {
            auto const raw = ai->raw_party_mode();
            if (raw == BotAI::PartyMode::FreeOpenWorld)
                mode = "free";
            else if (raw == BotAI::PartyMode::Orbit)
                mode = "orbit";
        }
        e.fields.emplace_back("party_mode", mode);
        auto const stance = ai->owner_stance();
        e.fields.emplace_back("stance", stance == BotAI::OwnerStance::NoFight ? "passive" :
            stance == BotAI::OwnerStance::Aggressive ? "aggressive" : "defensive");
        e.numbers.emplace_back("follow_distance_yd", int64(ai->follow_distance() > 0.f ? ai->follow_distance() : 5.f));
        e.numbers.emplace_back("aoe_enabled", !ai->aoe_denied());
        e.numbers.emplace_back("gather_enabled", ai->gather_ordered());
        e.fields.emplace_back("spacing", FormationSpacingName(ai->formation_spacing()));
        e.numbers.emplace_back("formation_id", int64(ai->formation_type()));
        e.numbers.emplace_back("traveling", ai->manual_travel().set ? 1 : 0);
    }

    std::string quests_json = "[";
    int q_count = 0;
    for (uint16 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
    {
        uint32 const q = p->GetQuestSlotQuestId(slot);
        if (!q)
            continue;
        QuestStatus const st = p->GetQuestStatus(q);
        if (st != QUEST_STATUS_INCOMPLETE && st != QUEST_STATUS_COMPLETE)
            continue;
        if (!quest_id && st == QUEST_STATUS_INCOMPLETE)
            quest_id = q;
        if (q_count < 5)
        {
            Quest const* qt = sObjectMgr->GetQuestTemplate(q);
            if (qt)
            {
                std::string prog;
                for (auto const& obj : qt->Objectives)
                {
                    if (obj.Flags & (QUEST_OBJECTIVE_FLAG_HIDDEN | QUEST_OBJECTIVE_FLAG_PART_OF_PROGRESS_BAR))
                        continue;
                    if (obj.IsStoringValue() && obj.Amount > 0)
                    {
                        int32 const cur = p->GetQuestObjectiveData(obj);
                        if (!prog.empty()) prog += ", ";
                        prog += std::to_string(cur) + "/" + std::to_string(obj.Amount);
                    }
                }
                if (q_count > 0) quests_json += ",";
                std::string const qtitle = LocalizedQuestTitle(q);
                std::string const ender = FirstQuestEnderName(q);
                quests_json += "{\"id\":" + std::to_string(q) + ",\"name\":\"" + Bridge::JsonEscape(qtitle) + "\",\"done\":" +
                               (st == QUEST_STATUS_COMPLETE ? "1" : "0") + ",\"prog\":\"" + Bridge::JsonEscape(prog) + "\"";
                if (!ender.empty())
                    quests_json += ",\"ender\":\"" + Bridge::JsonEscape(ender) + "\"";
                quests_json += "}";
                ++q_count;
            }
        }
    }
    quests_json += "]";
    if (q_count > 0)
        e.raw.emplace_back("quests", std::move(quests_json));
}

bool HasRealPlayerWithin(Player const* bot, float range)
{
    if (!bot || !bot->IsInWorld() || !bot->GetMap())
        return false;
    Map::PlayerList const& players = bot->GetMap()->GetPlayers();
    for (auto const& itr : players)
    {
        Player const* p = itr.GetSource();
        if (!p || p == bot || !p->IsInWorld())
            continue;
        WorldSession const* sess = p->GetSession();
        if (!sess || sess->IsBot())
            continue;
        if (bot->IsWithinDistInMap(p, range))
            return true;
    }
    return false;
}

Player* FindNearestRealPlayer(Player const* bot, float range)
{
    if (!bot || !bot->IsInWorld() || !bot->GetMap())
        return nullptr;
    Player* best = nullptr;
    float best_dist = range + 1.0f;
    Map::PlayerList const& players = bot->GetMap()->GetPlayers();
    for (auto const& itr : players)
    {
        Player* p = itr.GetSource();
        if (!p || p == bot || !p->IsInWorld())
            continue;
        WorldSession const* sess = p->GetSession();
        if (!sess || sess->IsBot())
            continue;
        if (!bot->IsWithinDistInMap(p, range))
            continue;
        float const d = bot->GetDistance(p);
        if (d < best_dist)
        {
            best_dist = d;
            best = p;
        }
    }
    return best;
}

bool HasRealChannelListener(uint32 team, uint8 channel_id, uint32 zone_id)
{
    for (auto const& [account, session] : sWorld->GetAllSessions())
    {
        (void)account;
        if (!session || session->IsBot())
            continue;
        Player const* p = session->GetPlayer();
        if (!p || !p->IsInWorld())
            continue;
        if (uint32(p->GetTeam()) != team)
            continue;
        if (channel_id == 2)
        {
            AreaTableEntry const* z = sAreaTableStore.LookupEntry(p->GetZoneId());
            if (z && z->GetFlags().HasFlag(AreaFlags::AllowTradeChannel))
                return true;
        }
        else if (p->GetZoneId() == zone_id)
            return true;
    }
    return false;
}

void StartManualTravel(Player* bot, Player* speaker, BotAI* ai,
                       uint32 dest_map, float x, float y, float z, bool no_wait)
{
    ai->exit_manual();
    ai->set_owner_follow_order(false);
    if (bot->GetGroup())
        ai->set_party_mode(BotAI::PartyMode::FreeOpenWorld, true);
    ai->set_manual_travel(dest_map, x, y, z, no_wait);
    if (speaker)
        ai->set_last_owner_name(speaker->GetName());
}

bool TryLongDistanceFollow(Player* bot, Player* who, BotAI* ai,
                           std::string& detail, bool& out_clear_leash)
{
    out_clear_leash = false;
    if (!who || !bot->GetMap() || bot->GetMap()->Instanceable() || who->GetMap() != bot->GetMap())
        return false;
    if (bot->GetDistance(who) <= 50.0f)
        return false;
    out_clear_leash = true;
    StartManualTravel(bot, who, ai, who->GetMapId(), who->GetPositionX(), who->GetPositionY(), who->GetPositionZ(), false);
    detail = "walking over to follow " + who->GetName();
    return true;
}

std::string RunPartyFree(Player* bot, BotAI* ai, std::string& detail, bool& out_clear_leash)
{
    out_clear_leash = false;
    if (!bot->GetMap() || bot->GetMap()->Instanceable())
        return "in a dungeon, raid or battleground I stay in controlled formation";
    out_clear_leash = true;
    ai->set_party_mode(BotAI::PartyMode::FreeOpenWorld, true);
    ai->set_owner_follow_order(false);
    ai->exit_manual();
    if (ai->manual_travel().set)
        ai->set_travel_wait_bypassed(true);
    detail = "free open-world party mode";
    return {};
}

std::string RunPartyOrbit(Player* bot, BotAI* ai, std::string& detail, bool& out_clear_leash)
{
    out_clear_leash = false;
    if (!bot->GetMap() || bot->GetMap()->Instanceable())
        return "in a dungeon, raid or battleground I stay in controlled formation";
    out_clear_leash = true;
    ai->set_party_mode(BotAI::PartyMode::Orbit, true);
    ai->clear_manual_travel();
    ai->exit_manual();
    ai->set_owner_follow_order(false);
    detail = "orbiting nearby";
    return {};
}

std::string RunTravelTo(Player* bot, Player* speaker, BotAI* ai,
                        Bridge::Action const& a, Player* target_who,
                        std::string const& target_missing_err,
                        bool found_local_place, float lx, float ly, float lz,
                        std::string const& local_where,
                        std::string& detail, bool& out_clear_leash)
{
    out_clear_leash = false;
    if (!bot->GetMap() || bot->GetMap()->Instanceable())
        return "not in a dungeon, raid or battleground (the bots' own logic leads there)";

    uint32 dest_map = bot->GetMapId();
    float x = 0.0f, y = 0.0f, z = bot->GetPositionZ();
    if (a.has_point)
    {
        dest_map = a.has_map ? a.map_id : bot->GetMapId();
        x = a.x;
        y = a.y;
        if (a.has_z)
            z = a.z;
        else if (dest_map == bot->GetMapId())
        {
            float const gz = bot->GetMap()->GetHeight(bot->GetPhaseShift(), x, y, MAX_HEIGHT, true, 500.0f);
            if (gz > INVALID_HEIGHT)
                z = gz;
        }
        detail = !a.place.empty() ? ("travelling to " + a.place) : fmt::format("travelling to ({:.0f}, {:.0f})", x, y);
    }
    else if (!a.place.empty())
    {
        if (found_local_place)
        {
            x = lx;
            y = ly;
            z = lz;
            detail = "travelling to " + local_where;
        }
        else
        {
            GameTele const* gt = sObjectMgr->GetGameTele(a.place);
            if (!gt)
            {
                std::string needle = a.place;
                std::transform(needle.begin(), needle.end(), needle.begin(), [](unsigned char c) { return char(std::tolower(c)); });
                for (auto const& [tid, tele] : sObjectMgr->GetGameTeleMap())
                {
                    (void)tid;
                    std::string tname = tele.name;
                    std::transform(tname.begin(), tname.end(), tname.begin(), [](unsigned char c) { return char(std::tolower(c)); });
                    if (tname.find(needle) != std::string::npos)
                    {
                        if (!gt || (tele.mapId == bot->GetMapId() && gt->mapId != bot->GetMapId()))
                            gt = &tele;
                    }
                }
            }
            if (!gt)
                return "I don't know where " + a.place + " is";
            dest_map = gt->mapId;
            x = gt->position_x;
            y = gt->position_y;
            z = gt->position_z;
            detail = "travelling to " + gt->name;
        }
    }
    else
    {
        if (!target_who)
            return target_missing_err;
        if (target_who->GetMap() != bot->GetMap())
            return "they are on a different continent right now";
        target_who->GetPosition(x, y, z);
        detail = "travelling to " + target_who->GetName();
    }

    out_clear_leash = true;
    StartManualTravel(bot, speaker, ai, dest_map, x, y, z, a.no_wait);
    return {};
}

bool TryTurnInWalk(BotId id, Player* bot, Player* speaker, BotAI* ai,
                   uint32 quest_id, uint32 now_ms,
                   std::string& detail, bool& out_clear_leash)
{
    out_clear_leash = false;
    if (!bot->GetMap() || bot->GetMap()->Instanceable())
        return false;

    uint32 target_qid = 0;
    if (quest_id && bot->GetQuestStatus(quest_id) == QUEST_STATUS_COMPLETE)
        target_qid = quest_id;
    else
    {
        for (uint16 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
        {
            uint32 const q = bot->GetQuestSlotQuestId(slot);
            if (q && bot->GetQuestStatus(q) == QUEST_STATUS_COMPLETE)
            {
                target_qid = q;
                break;
            }
        }
    }

    float ex = 0.0f, ey = 0.0f, ez = 0.0f;
    std::string ename;
    if (!target_qid || !FindNearestQuestEnderSpawn(bot, target_qid, ex, ey, ez, ename))
        return false;

    out_clear_leash = true;
    StartManualTravel(bot, speaker, ai, bot->GetMapId(), ex, ey, ez, false);
    CompanionQuest::ArmLatch(id, CompanionQuest::Latch::TurnInAll, now_ms, 180000u);
    detail = "walking to " + ename + " to turn in " + LocalizedQuestTitle(target_qid);
    return true;
}

std::string CheckInviteGroup(Player* bot, Player* speaker, std::string& detail)
{
    if (!speaker)
        return "nobody asked for an invite";
    if (speaker->GetGUID() == bot->GetGUID())
        return "I can't invite myself";
    if (bot->GetTeam() != speaker->GetTeam())
        return "we are of different factions";
    if (speaker->GetGroup() || speaker->GetGroupInvite())
        return "you are already in a group or have a pending invite";
    if (speaker->GetSocial() && speaker->GetSocial()->HasIgnore(bot->GetGUID(), bot->GetSession()->GetAccountGUID()))
        return "you have me ignored";
    if (Group* g = bot->GetGroup())
    {
        if (g->IsFull())
            return "my group is already full";
        if (!g->IsLeader(bot->GetGUID()) && !g->IsAssistant(bot->GetGUID()))
            return "I'm not the leader of my group";
    }
    detail = "invited " + speaker->GetName() + " to group";
    return {};
}

} // namespace Playerbot::BridgeHodesExt
