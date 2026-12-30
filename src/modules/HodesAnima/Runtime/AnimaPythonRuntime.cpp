#include "Runtime/AnimaPythonRuntime.h"
#include "State/SoulCache.h"
#include "Transport/GrpcClient.h"

#include "Config.h"
#include "CreatureData.h"
#include "GameObjectData.h"
#include "Log.h"
#include "ObjectMgr.h"
#include "QuestDef.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "World.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef HODES_ANIMA_WITH_PYTHON
#include <pybind11/embed.h>
#include <pybind11/stl.h>
namespace py = pybind11;

namespace {
py::object BuildSoulDict(uint64 bot_guid)
{
    if (bot_guid == 0)
        return py::none();
    auto snap = HodesAnima::State::SoulCache::Get(
        HodesAnima::Transport::GetServerAdapter(),
        HodesAnima::Transport::GetRealmId(),
        bot_guid);
    if (!snap)
        return py::none();

    py::list rels;
    for (auto const& r : snap->relationships)
    {
        py::dict d;
        d["player_name"] = r.player_name;
        d["affinity_score"] = r.affinity_score;
        d["familiarity"] = r.familiarity;
        d["interactions_count"] = r.interactions_count;
        rels.append(std::move(d));
    }

    py::list goals;
    for (auto const& g : snap->goals)
    {
        py::dict d;
        d["goal_type"] = g.goal_type;
        d["title"] = g.title;
        d["target_place"] = g.target_place;
        d["status"] = g.status;
        goals.append(std::move(d));
    }

    py::list mems;
    for (auto const& m : snap->recent_memories)
    {
        py::dict d;
        d["summary"] = m.summary;
        d["player_name"] = m.player_name;
        d["importance"] = m.importance;
        d["tier"] = m.tier;
        mems.append(std::move(d));
    }

    py::dict soul;
    soul["soul_id"] = snap->soul_id;
    soul["archetype"] = snap->archetype;
    soul["sociability"] = snap->sociability;
    soul["helpfulness"] = snap->helpfulness;
    soul["patience"] = snap->patience;
    soul["humor"] = snap->humor;
    soul["curiosity"] = snap->curiosity;
    soul["revision"] = snap->revision;
    soul["relationships"] = std::move(rels);
    soul["goals"] = std::move(goals);
    soul["recent_memories"] = std::move(mems);
    return soul;
}
} // namespace
#endif

namespace HodesAnima::Runtime {

namespace {

using SteadyClock = std::chrono::steady_clock;

std::string ToLowerAscii(std::string s)
{
    for (char& ch : s)
        ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

std::string TrimAscii(std::string s)
{
    auto is_sp = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!s.empty() && is_sp(static_cast<unsigned char>(s.front())))
        s.erase(s.begin());
    while (!s.empty() && is_sp(static_cast<unsigned char>(s.back())))
        s.pop_back();
    return s;
}

uint64 HashCombine(uint64 h, uint64 v)
{
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
}

uint64 HashString(std::string const& s)
{
    uint64 h = 14695981039346656037ULL;
    for (unsigned char c : s)
    {
        h ^= uint64(c);
        h *= 1099511628211ULL;
    }
    return h;
}

struct RuntimeConfig
{
    bool enabled = false;
    std::string mode = "observe";
    std::string root = "/opt/hodes-anima/python";
    std::string scripts_dir = "/opt/hodes-anima/python/scripts/behaviors";
    bool allow_all_bots = false;
    std::unordered_set<std::string> allowed_bots;
    bool hook_social_greet = false;
    bool hook_social_reply = false;
    bool hook_party_route = false;
    bool hook_movement_jump = false;
    bool hook_combat_apl = false;
    bool hook_combat_tick = false;
    bool hook_idle_tick = false;
    bool hook_group_tick = false;
    bool hook_world_events = false;
    uint32 max_queue = 256u;
    uint32 eval_warn_ms = 20u;
    uint32 proposal_ttl_ms = 2000u;
    uint32 policy_ttl_ms = 60000u;
    uint32 chat_sync_timeout_ms = 15u;
    uint32 combat_tick_ttl_ms = 400u;
    uint32 idle_tick_ttl_ms = 1500u;
    uint32 group_tick_ttl_ms = 1000u;
};

std::mutex g_cfg_mtx;
RuntimeConfig g_cfg;

bool IsBotAllowed(RuntimeConfig const& cfg, std::string const& bot_name)
{
    if (cfg.allow_all_bots)
        return true;
    if (bot_name.empty() || cfg.allowed_bots.empty())
        return false;
    return cfg.allowed_bots.count(ToLowerAscii(bot_name)) > 0;
}

std::atomic<bool> g_running{ false };
std::atomic<uint64> g_generation{ 0 };
std::atomic<uint64> g_scripts{ 0 };
std::atomic<uint64> g_handlers{ 0 };
std::atomic<uint64> g_evals{ 0 };
std::atomic<uint64> g_dropped_overflow{ 0 };
std::atomic<uint64> g_errors{ 0 };
std::atomic<uint64> g_reloads{ 0 };
std::atomic<uint64> g_reload_failures{ 0 };
std::atomic<uint64> g_sessions_opened{ 0 };
std::atomic<uint64> g_sessions_closed{ 0 };
std::atomic<uint64> g_hits{ 0 };
std::atomic<uint64> g_misses{ 0 };
std::atomic<uint64> g_expired{ 0 };
std::atomic<uint64> g_vetoes{ 0 };
std::atomic<uint64> g_skips{ 0 };
std::atomic<uint64> g_intents{ 0 };
std::atomic<uint64> g_policies{ 0 };
std::atomic<uint64> g_sync_timeouts{ 0 };
std::atomic<uint64> g_subscribed_hooks{ 0 };
std::atomic<uint64> g_world_events{ 0 };
std::atomic<uint64> g_effects_queued{ 0 };
std::atomic<bool> g_has_active_plans{ false };
std::atomic<uint64> g_plans_active{ 0 };
std::atomic<uint64> g_plans_completed{ 0 };
std::atomic<uint64> g_plans_failed{ 0 };
std::atomic<uint64> g_plans_cancelled{ 0 };
std::atomic<bool> g_startup_probe_ok{ false };

std::shared_mutex g_subs_mtx;
std::unordered_map<std::string, uint32> g_subscriptions;

std::mutex g_err_mtx;
std::string g_last_error;

void SetLastError(std::string const& err)
{
    std::lock_guard<std::mutex> lk(g_err_mtx);
    g_last_error = err;
}

std::string GetLastError()
{
    std::lock_guard<std::mutex> lk(g_err_mtx);
    return g_last_error;
}

// Ring buffer of evaluation latencies (microseconds)
std::mutex g_lat_mtx;
std::array<uint32, 256> g_lat_samples{};
size_t g_lat_pos = 0;
size_t g_lat_count = 0;

void RecordLatencyUs(uint32 us)
{
    std::lock_guard<std::mutex> lk(g_lat_mtx);
    g_lat_samples[g_lat_pos] = us;
    g_lat_pos = (g_lat_pos + 1) % g_lat_samples.size();
    if (g_lat_count < g_lat_samples.size())
        ++g_lat_count;
}

void ComputePercentiles(uint32& p50, uint32& p95, uint32& p99)
{
    std::vector<uint32> copy;
    {
        std::lock_guard<std::mutex> lk(g_lat_mtx);
        if (g_lat_count == 0)
        {
            p50 = p95 = p99 = 0;
            return;
        }
        copy.assign(g_lat_samples.begin(), g_lat_samples.begin() + g_lat_count);
    }
    std::sort(copy.begin(), copy.end());
    auto at_pct = [&](double pct) -> uint32 {
        size_t idx = size_t(pct * double(copy.size() - 1));
        return copy[std::min(idx, copy.size() - 1)];
    };
    p50 = at_pct(0.50);
    p95 = at_pct(0.95);
    p99 = at_pct(0.99);
}

#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
struct ProposalEntry
{
    Playerbot::AnimaHooks::DecisionVerdict verdict;
    uint64 generation = 0;
    SteadyClock::time_point deadline{};
};

std::mutex g_proposal_mtx;
std::unordered_map<uint64, ProposalEntry> g_proposals;
std::unordered_set<uint64> g_proposal_inflight;

struct TickProposalEntry
{
    Playerbot::AnimaHooks::TickVerdict verdict;
    uint64 generation = 0;
    SteadyClock::time_point deadline{};
};

std::mutex g_tick_mtx;
std::unordered_map<uint64, TickProposalEntry> g_tick_proposals;
std::unordered_set<uint64> g_tick_inflight;

std::mutex g_effects_mtx;
std::deque<PendingWorldEffect> g_pending_effects;

struct CachedPlayerMeta
{
    std::string name;
    bool is_bot = false;
};

std::shared_mutex g_meta_mtx;
std::unordered_map<uint64, CachedPlayerMeta> g_player_meta;
std::unordered_map<uint64, bool> g_group_has_human;

std::string LocalizedQuestTitleStatic(uint32 quest_id)
{
    if (quest_id == 0)
        return {};
    Quest const* qt = sObjectMgr->GetQuestTemplate(quest_id);
    if (!qt)
        return {};
    std::string title = qt->GetLogTitle();
    if (QuestTemplateLocale const* ql = sObjectMgr->GetQuestLocale(quest_id))
        ObjectMgr::GetLocaleString(ql->LogTitle, sWorld->GetDefaultDbcLocale(), title);
    return title;
}

std::string LocalizedCreatureNameStatic(uint32 entry)
{
    if (entry == 0)
        return {};
    CreatureTemplate const* ct = sObjectMgr->GetCreatureTemplate(entry);
    if (!ct)
        return {};
    std::string name = ct->Name;
    if (CreatureLocale const* cl = sObjectMgr->GetCreatureLocale(entry))
        ObjectMgr::GetLocaleString(cl->Name, sWorld->GetDefaultDbcLocale(), name);
    return name;
}

std::string LocalizedGameObjectNameStatic(uint32 entry)
{
    if (entry == 0)
        return {};
    GameObjectTemplate const* tmpl = sObjectMgr->GetGameObjectTemplate(entry);
    if (!tmpl)
        return {};
    std::string name = tmpl->name;
    if (GameObjectLocale const* gl = sObjectMgr->GetGameObjectLocale(entry))
        ObjectMgr::GetLocaleString(gl->Name, sWorld->GetDefaultDbcLocale(), name);
    return name;
}

std::string LocalizedSpellNameStatic(SpellInfo const* si)
{
    if (!si || !si->SpellName)
        return {};
    char const* loc = (*si->SpellName)[sWorld->GetDefaultDbcLocale()];
    if (loc && loc[0] != '\0')
        return loc;
    char const* en = (*si->SpellName)[LOCALE_enUS];
    return en ? std::string(en) : std::string{};
}

int64 GetDataInt(py::dict const& data, char const* key)
{
    if (!data.contains(key))
        return 0;
    try
    {
        return data[key].cast<int64>();
    }
    catch (...)
    {
        return 0;
    }
}

void EnrichWorldEventMetadata(Playerbot::AnimaHooks::WorldEventNotice const& ev, py::dict& data)
{
    int64 const group_id = GetDataInt(data, "group_id");
    if (group_id > 0 && !data.contains("party_has_human"))
    {
        bool has_human = false;
        {
            std::shared_lock<std::shared_mutex> lk(g_meta_mtx);
            auto it = g_group_has_human.find(uint64(group_id));
            if (it != g_group_has_human.end())
                has_human = it->second;
        }
        data["party_has_human"] = has_human ? 1 : 0;
    }

    if (ev.event_name == "world.object_seen")
    {
        uint32 const entry = uint32(GetDataInt(data, "object_entry"));
        if (entry > 0)
        {
            if (GameObjectTemplate const* tmpl = sObjectMgr->GetGameObjectTemplate(entry))
            {
                data["object_name"] = LocalizedGameObjectNameStatic(entry);
                bool const is_chest = (tmpl->type == GAMEOBJECT_TYPE_CHEST);
                data["chest_loot_id"] = int64(is_chest ? tmpl->chest.chestLoot : 0);
                data["chest_personal_loot"] = int64(is_chest ? tmpl->chest.chestPersonalLoot : 0);
                data["quest_id"] = int64(is_chest ? tmpl->chest.questID : 0);
            }
        }
    }
    else if (ev.event_name == "world.danger_spotted")
    {
        uint32 const entry = uint32(GetDataInt(data, "enemy_entry"));
        if (entry > 0)
        {
            if (CreatureTemplate const* ct = sObjectMgr->GetCreatureTemplate(entry))
            {
                data["enemy_name"] = LocalizedCreatureNameStatic(entry);
                data["classification"] = int64(ct->Classification);
            }
        }
    }
    else if (ev.event_name == "buff.received")
    {
        uint32 const spell_id = uint32(GetDataInt(data, "spell_id"));
        if (spell_id > 0)
        {
            if (SpellInfo const* si = sSpellMgr->GetSpellInfo(spell_id, DIFFICULTY_NONE))
            {
                data["spell_name"] = LocalizedSpellNameStatic(si);
                data["is_passive"] = si->IsPassive() ? 1 : 0;
            }
        }
        uint64 const caster_guid = uint64(GetDataInt(data, "caster_guid"));
        if (caster_guid > 0)
        {
            std::shared_lock<std::shared_mutex> lk(g_meta_mtx);
            auto it = g_player_meta.find(caster_guid);
            if (it != g_player_meta.end())
            {
                data["caster_name"] = it->second.name;
                data["caster_is_bot"] = it->second.is_bot ? 1 : 0;
            }
        }
    }
    else if (ev.event_name == "world.entity_encounter")
    {
        uint64 const target_guid = uint64(GetDataInt(data, "target_guid"));
        if (target_guid > 0)
        {
            std::shared_lock<std::shared_mutex> lk(g_meta_mtx);
            auto it = g_player_meta.find(target_guid);
            if (it != g_player_meta.end())
            {
                data["target_name"] = it->second.name;
                data["target_is_bot"] = it->second.is_bot ? 1 : 0;
            }
        }
    }
    else if (ev.event_name == "quest.available" || ev.event_name == "quest.turnin_available")
    {
        uint32 const quest_id = uint32(GetDataInt(data, "quest_id"));
        if (quest_id > 0)
            data["quest_title"] = LocalizedQuestTitleStatic(quest_id);
        uint32 const giver_entry = uint32(GetDataInt(data, "giver_entry"));
        if (giver_entry > 0)
            data["giver_name"] = LocalizedCreatureNameStatic(giver_entry);
    }
}
#endif

struct JumpPolicyEntry
{
    float jump_scale = 1.0f;
    uint64 generation = 0;
    SteadyClock::time_point deadline{};
};

std::mutex g_policy_mtx;
std::unordered_map<uint64, JumpPolicyEntry> g_jump_policies;
std::unordered_set<uint64> g_jump_inflight;

#ifdef HODES_ANIMA_WITH_PYTHON

struct ControlResult
{
    bool ok = false;
    std::string summary;
};

enum class TaskKind : uint8
{
    Control = 0,
    ObserveSocial = 1,
    EvalCombatProposal = 2,
    EvalGreetProposal = 3,
    EvalMovementPolicy = 4,
    EvalTickProposal = 5,
    DispatchWorldEvent = 6,
    SubmitPlan = 7,
    CancelPlan = 8,
};

struct WorkItem
{
    TaskKind kind = TaskKind::ObserveSocial;
    uint64 cache_key = 0;
    uint64 bot_guid = 0;
    std::string bot_name;
    std::string bot_class;
    float base_rate = 1.0f;
    bool in_instance = false;
    uint32 ttl_ms = 400u;
    BotPlanData plan_data;
    std::string plan_id;
    bool plan_cancel_queue = true;
    std::string plan_cancel_reason;
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
    Playerbot::AnimaHooks::SocialObserveEvent social_ev;
    Playerbot::AnimaHooks::CombatRuleQuery combat_q;
    Playerbot::AnimaHooks::TickQuery tick_q;
    Playerbot::AnimaHooks::WorldEventNotice world_ev;
#endif
    std::function<ControlResult(py::object&)> control_fn;
    std::promise<ControlResult>* promise = nullptr;
};

std::mutex g_queue_mtx;
std::condition_variable g_queue_cv;
std::deque<WorkItem> g_queue;
bool g_stopping = false;
std::thread g_worker;

#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
Playerbot::AnimaHooks::DecisionKind ParseKind(std::string const& s)
{
    if (s == "allow")  return Playerbot::AnimaHooks::DecisionKind::Allow;
    if (s == "deny")   return Playerbot::AnimaHooks::DecisionKind::Deny;
    if (s == "skip")   return Playerbot::AnimaHooks::DecisionKind::Skip;
    if (s == "intent") return Playerbot::AnimaHooks::DecisionKind::Intent;
    if (s == "policy") return Playerbot::AnimaHooks::DecisionKind::Policy;
    return Playerbot::AnimaHooks::DecisionKind::Default;
}

Playerbot::AnimaHooks::DecisionVerdict DictToVerdict(py::dict const& res)
{
    Playerbot::AnimaHooks::DecisionVerdict v;
    v.kind = ParseKind(res["kind"].cast<std::string>());
    v.reason = res["reason"].cast<std::string>();
    if (res.contains("payload") && py::isinstance<py::dict>(res["payload"]))
    {
        py::dict pl = res["payload"].cast<py::dict>();
        if (pl.contains("intent"))
            v.intent_name = pl["intent"].cast<std::string>();
        if (pl.contains("spell"))
            v.spell_name = pl["spell"].cast<std::string>();
        if (pl.contains("jump_scale"))
            v.numeric_param = pl["jump_scale"].cast<float>();
    }
    return v;
}

void StoreProposal(uint64 key, Playerbot::AnimaHooks::DecisionVerdict verdict, uint64 gen, uint32 ttl_ms)
{
    std::lock_guard<std::mutex> lk(g_proposal_mtx);
    g_proposal_inflight.erase(key);
    if (g_proposals.size() > 2048)
        g_proposals.clear();
    g_proposals[key] = ProposalEntry{
        std::move(verdict),
        gen,
        SteadyClock::now() + std::chrono::milliseconds(ttl_ms)
    };
}

uint32 CapMaskFromNames(std::vector<std::string> const& names)
{
    uint32 mask = Playerbot::AnimaHooks::Cap_None;
    for (auto const& n : names)
    {
        if (n == "combat_metrics")      mask |= Playerbot::AnimaHooks::Cap_CombatMetrics;
        else if (n == "quests")         mask |= Playerbot::AnimaHooks::Cap_Quests;
        else if (n == "inventory")      mask |= Playerbot::AnimaHooks::Cap_Inventory;
        else if (n == "nearby_units")   mask |= Playerbot::AnimaHooks::Cap_NearbyUnits;
        else if (n == "nearby_objects") mask |= Playerbot::AnimaHooks::Cap_NearbyObjects;
        else if (n == "buffs")          mask |= Playerbot::AnimaHooks::Cap_Buffs;
    }
    return mask;
}

void SyncSubscriptionsFromHost(py::object& host)
{
    std::unordered_map<std::string, uint32> next;
    try
    {
        py::dict subs = host.attr("subscriptions")().cast<py::dict>();
        for (auto item : subs)
        {
            std::string hook = py::cast<std::string>(item.first);
            std::vector<std::string> caps = py::cast<std::vector<std::string>>(item.second);
            next.emplace(std::move(hook), CapMaskFromNames(caps));
        }
    }
    catch (std::exception const& e)
    {
        TC_LOG_WARN("server.loading", "[HodesAnima][Python] Failed to sync subscriptions: {}", e.what());
        return;
    }
    uint64 const count = uint64(next.size());
    {
        std::unique_lock<std::shared_mutex> lk(g_subs_mtx);
        g_subscriptions = std::move(next);
    }
    g_subscribed_hooks.store(count, std::memory_order_release);
}

Playerbot::AnimaHooks::ActionEffectData DictToEffect(py::dict const& d)
{
    Playerbot::AnimaHooks::ActionEffectData eff;
    if (d.contains("kind"))
        eff.kind = d["kind"].cast<std::string>();
    if (!d.contains("params") || !py::isinstance<py::dict>(d["params"]))
        return eff;

    py::dict p = d["params"].cast<py::dict>();
    if (eff.kind == "queue_moment")
    {
        if (p.contains("what")) eff.str1 = p["what"].cast<std::string>();
        if (p.contains("detail")) eff.str2 = p["detail"].cast<std::string>();
        if (p.contains("example")) eff.str3 = p["example"].cast<std::string>();
        if (p.contains("fallback_without_llm")) eff.flag1 = p["fallback_without_llm"].cast<bool>();
        if (p.contains("cooldown_ms")) eff.uint2 = p["cooldown_ms"].cast<uint32>();
    }
    else if (eff.kind == "chat")
    {
        if (p.contains("channel")) eff.str1 = p["channel"].cast<std::string>();
        if (p.contains("text")) eff.str2 = p["text"].cast<std::string>();
        if (p.contains("target")) eff.str3 = p["target"].cast<std::string>();
    }
    else if (eff.kind == "emote")
    {
        if (p.contains("name")) eff.str1 = p["name"].cast<std::string>();
        if (p.contains("text")) eff.str2 = p["text"].cast<std::string>();
    }
    else if (eff.kind == "jump")
    {
        if (p.contains("forward")) eff.num1 = p["forward"].cast<float>();
    }
    else if (eff.kind == "cast_spell")
    {
        if (p.contains("role")) eff.str1 = p["role"].cast<std::string>();
        if (p.contains("target")) eff.str2 = p["target"].cast<std::string>();
        if (p.contains("spell_id")) eff.uint2 = p["spell_id"].cast<uint32>();
        if (p.contains("target_guid")) eff.uint1 = p["target_guid"].cast<uint64>();
    }
    else if (eff.kind == "use_item")
    {
        if (p.contains("item_entry")) eff.uint2 = p["item_entry"].cast<uint32>();
        if (p.contains("target_guid")) eff.uint1 = p["target_guid"].cast<uint64>();
    }
    else if (eff.kind == "stop_movement")
    {
        if (p.contains("clear_generators")) eff.flag1 = p["clear_generators"].cast<bool>();
    }
    else if (eff.kind == "follow")
    {
        if (p.contains("target_guid")) eff.uint1 = p["target_guid"].cast<uint64>();
        if (p.contains("distance_yd")) eff.num1 = p["distance_yd"].cast<float>();
        if (p.contains("angle_rad")) eff.num2 = p["angle_rad"].cast<float>();
    }
    else if (eff.kind == "start_attack")
    {
        if (p.contains("target_guid")) eff.uint1 = p["target_guid"].cast<uint64>();
    }
    else if (eff.kind == "cancel_aura")
    {
        if (p.contains("spell_id")) eff.uint2 = p["spell_id"].cast<uint32>();
    }
    else if (eff.kind == "move_to")
    {
        if (p.contains("x")) eff.num1 = p["x"].cast<float>();
        if (p.contains("y")) eff.num2 = p["y"].cast<float>();
        if (p.contains("z")) eff.num3 = p["z"].cast<float>();
        if (p.contains("run")) eff.flag1 = p["run"].cast<bool>();
    }
    else if (eff.kind == "hold_position")
    {
        if (p.contains("duration_ms")) eff.uint2 = p["duration_ms"].cast<uint32>();
    }
    else if (eff.kind == "adjust_friendship")
    {
        if (p.contains("player_name")) eff.str1 = p["player_name"].cast<std::string>();
        if (p.contains("delta"))       eff.int1 = p["delta"].cast<int32>();
        if (p.contains("note"))        eff.str2 = p["note"].cast<std::string>();
    }
    else if (eff.kind == "record_memory")
    {
        if (p.contains("summary"))     eff.str1 = p["summary"].cast<std::string>();
        if (p.contains("player_name")) eff.str2 = p["player_name"].cast<std::string>();
        if (p.contains("importance"))  eff.num1 = p["importance"].cast<float>();
        if (p.contains("tier"))        eff.str3 = p["tier"].cast<std::string>();
    }
    else if (eff.kind == "record_activity")
    {
        if (p.contains("kind"))        eff.str1 = p["kind"].cast<std::string>();
        if (p.contains("summary"))     eff.str2 = p["summary"].cast<std::string>();
        if (p.contains("scope"))       eff.str3 = p["scope"].cast<std::string>();
        if (p.contains("player_name")) eff.str4 = p["player_name"].cast<std::string>();
    }
    else if (eff.kind == "ask_llm")
    {
        if (p.contains("question"))     eff.str1 = p["question"].cast<std::string>();
        if (p.contains("reply_event"))  eff.str2 = p["reply_event"].cast<std::string>();
        if (p.contains("memory_scope")) eff.str3 = p["memory_scope"].cast<std::string>();
        if (p.contains("player_name"))  eff.str4 = p["player_name"].cast<std::string>();
        std::string csv;
        if (p.contains("choices"))
        {
            for (auto c : p["choices"])
            {
                if (!csv.empty()) csv.push_back(',');
                csv += py::cast<std::string>(c);
            }
        }
        std::string ctx_json = "{}";
        if (p.contains("context") && py::isinstance<py::dict>(p["context"]))
        {
            try
            {
                ctx_json = py::module_::import("json").attr("dumps")(p["context"]).cast<std::string>();
            }
            catch (...)
            {
                ctx_json = "{}";
            }
        }
        eff.json_payload = csv + "\x1f" + ctx_json;
    }
    else if (eff.kind == "plan_status_report")
    {
        if (p.contains("plan_id"))          eff.str1 = p["plan_id"].cast<std::string>();
        if (p.contains("bot_name"))         eff.str2 = p["bot_name"].cast<std::string>();
        if (p.contains("caller_name"))      eff.str3 = p["caller_name"].cast<std::string>();
        if (p.contains("channel"))          eff.str4 = p["channel"].cast<std::string>();
        if (p.contains("status"))           eff.json_payload = p["status"].cast<std::string>();
        if (p.contains("bot_guid"))         eff.uint1 = p["bot_guid"].cast<uint64>();
        if (p.contains("step_index"))       eff.uint2 = p["step_index"].cast<uint32>();
        if (p.contains("report_to_player")) eff.flag1 = p["report_to_player"].cast<bool>();
        // Encode step_op|reason|summary in a compact JSON-like string? Use py::module_::import("json") in caller or pack with '\x1f'
        std::string extra_op = p.contains("step_op") ? p["step_op"].cast<std::string>() : "";
        std::string extra_reason = p.contains("reason") ? p["reason"].cast<std::string>() : "";
        std::string extra_summary = p.contains("summary") ? p["summary"].cast<std::string>() : "";
        eff.json_payload = eff.json_payload + "\x1f" + extra_op + "\x1f" + extra_reason + "\x1f" + extra_summary;
    }
    else if (eff.kind == "plan_command")
    {
        if (p.contains("op"))     eff.str1 = p["op"].cast<std::string>();
        if (p.contains("target"))
        {
            if (py::isinstance<py::dict>(p["target"]))
            {
                py::dict td = p["target"].cast<py::dict>();
                if (td.contains("guid"))  eff.uint1 = td["guid"].cast<uint64>();
                if (td.contains("name"))  eff.str2 = td["name"].cast<std::string>();
                if (td.contains("entry") && eff.int1 == 0) eff.int1 = td["entry"].cast<int32>();
            }
            else
                eff.str2 = p["target"].cast<std::string>();
        }
        if (p.contains("caller_name")) eff.str4 = p["caller_name"].cast<std::string>();
        if (p.contains("radius"))      eff.num1 = p["radius"].cast<float>();
        if (p.contains("forward"))     eff.num1 = p["forward"].cast<float>();
        for (char const* key : { "mode", "stance", "formation", "spacing", "command", "value" })
            if (p.contains(key)) eff.str2 = p[key].cast<std::string>();
        if (p.contains("distance_yd")) eff.num1 = p["distance_yd"].cast<float>();
        if (p.contains("enabled")) eff.flag2 = p["enabled"].cast<bool>();
        if (p.contains("name"))     eff.str3 = p["name"].cast<std::string>();
        else if (p.contains("item_name")) eff.str3 = p["item_name"].cast<std::string>();
        if (p.contains("quest_id")) eff.uint2 = p["quest_id"].cast<uint32>();
        else if (p.contains("qty")) eff.uint2 = p["qty"].cast<uint32>();
        if (p.contains("copper"))   eff.num1 = p["copper"].cast<float>();
        if (p.contains("entry_id"))
        {
            int32 const eid = p["entry_id"].cast<int32>();
            if (eid > 0 || eff.int1 == 0)
                eff.int1 = eid;
        }
        if (p.contains("target_level")) eff.int1 = p["target_level"].cast<int32>();
        if (p.contains("target_zone"))  eff.str4 = p["target_zone"].cast<std::string>();
        if (p.contains("relocate"))     eff.flag1 = p["relocate"].cast<bool>();
        if (p.contains("operation_id") && (eff.str3.empty() || p.contains("caller_name"))) eff.str3 = p["operation_id"].cast<std::string>();
        for (char const* list_key : { "prereq_ids", "completed_quest_ids" })
        {
            if (p.contains(list_key) && py::isinstance<py::list>(p[list_key]))
            {
                std::string csv;
                for (auto item : p[list_key].cast<py::list>())
                {
                    if (!csv.empty()) csv += ",";
                    csv += std::to_string(item.cast<uint32>());
                }
                eff.json_payload = csv;
                break;
            }
        }
    }
    return eff;
}

bool TryDispatchAsyncSoulOrLlmEffect(uint64 bot_guid, std::string const& bot_name,
                                     Playerbot::AnimaHooks::ActionEffectData const& eff)
{
    static std::atomic<uint64> s_llm_seq{ 0 };
    if (eff.kind == "adjust_friendship")
    {
        HodesAnima::Transport::SendSoulMutation(
            bot_guid, "adjust_friendship", eff.str1, eff.int1, eff.str2, 0.0f, "", "", "");
        return true;
    }
    if (eff.kind == "record_memory")
    {
        HodesAnima::Transport::SendSoulMutation(
            bot_guid, "record_memory", eff.str2, 0, eff.str1, eff.num1, eff.str3, "", "");
        return true;
    }
    if (eff.kind == "record_activity")
    {
        HodesAnima::Transport::SendSoulMutation(
            bot_guid, "record_activity", eff.str4, 0, eff.str2, 0.0f, eff.str1, "", eff.str3);
        return true;
    }
    if (eff.kind == "ask_llm")
    {
        std::string const req_id = "llm-" + std::to_string(bot_guid) + "-" +
            std::to_string(s_llm_seq.fetch_add(1, std::memory_order_relaxed) + 1);
        std::string choices_csv = eff.json_payload;
        std::string ctx_json = "{}";
        if (auto const sep = eff.json_payload.find('\x1f'); sep != std::string::npos)
        {
            choices_csv = eff.json_payload.substr(0, sep);
            ctx_json = eff.json_payload.substr(sep + 1);
            if (ctx_json.empty()) ctx_json = "{}";
        }
        HodesAnima::Transport::SendLlmDecisionRequest(
            req_id, bot_guid, bot_name, eff.str1, eff.str2, eff.str3, eff.str4, choices_csv, ctx_json);
        return true;
    }
    if (eff.kind == "plan_status_report")
    {
        std::vector<std::string> parts;
        std::stringstream ss(eff.json_payload);
        std::string tok;
        while (std::getline(ss, tok, '\x1f'))
            parts.push_back(tok);
        std::string const status = parts.size() > 0 ? parts[0] : "";
        std::string const step_op = parts.size() > 1 ? parts[1] : "";
        std::string const reason = parts.size() > 2 ? parts[2] : "";
        std::string const summary = parts.size() > 3 ? parts[3] : "";
        HodesAnima::Transport::SendPlanStatusReport(
            eff.str1,
            eff.uint1 > 0 ? eff.uint1 : bot_guid,
            eff.str2.empty() ? bot_name : eff.str2,
            eff.str3,
            eff.str4,
            status,
            eff.uint2,
            step_op,
            reason,
            summary,
            eff.flag1);
        return true;
    }
    return false;
}

std::vector<Playerbot::AnimaHooks::ActionEffectData> ParseEffectsList(py::dict const& res)
{
    std::vector<Playerbot::AnimaHooks::ActionEffectData> out;
    if (!res.contains("effects") || !py::isinstance<py::list>(res["effects"]))
        return out;
    for (auto item : res["effects"].cast<py::list>())
    {
        if (py::isinstance<py::dict>(item))
            out.push_back(DictToEffect(item.cast<py::dict>()));
    }
    return out;
}

Playerbot::AnimaHooks::TickVerdict DictToTickVerdict(py::dict const& res)
{
    Playerbot::AnimaHooks::TickVerdict v;
    v.kind = ParseKind(res["kind"].cast<std::string>());
    v.reason = res["reason"].cast<std::string>();
    if (res.contains("payload") && py::isinstance<py::dict>(res["payload"]))
    {
        py::dict pl = res["payload"].cast<py::dict>();
        if (pl.contains("intent"))           v.directive = pl["intent"].cast<std::string>();
        if (pl.contains("suppress_native"))  v.suppress_native = pl["suppress_native"].cast<bool>();
        if (pl.contains("distance_yd"))      v.distance_yd = pl["distance_yd"].cast<float>();
        if (pl.contains("min_mob_clearance_yd")) v.min_clearance_yd = pl["min_mob_clearance_yd"].cast<float>();
        if (pl.contains("prefer_hub"))       v.prefer_hub = pl["prefer_hub"].cast<bool>();
        if (pl.contains("use_escape_tools")) v.use_escape_tools = pl["use_escape_tools"].cast<bool>();
        if (pl.contains("commit_ms"))        v.commit_ms = pl["commit_ms"].cast<uint32>();
        if (pl.contains("cooldown_ms"))      v.cooldown_ms = pl["cooldown_ms"].cast<uint32>();
    }
    v.effects = ParseEffectsList(res);
    return v;
}

void StoreTickProposal(uint64 key, Playerbot::AnimaHooks::TickVerdict verdict, uint64 gen, uint32 ttl_ms)
{
    std::lock_guard<std::mutex> lk(g_tick_mtx);
    g_tick_inflight.erase(key);
    if (g_tick_proposals.size() > 2048)
        g_tick_proposals.clear();
    g_tick_proposals[key] = TickProposalEntry{
        std::move(verdict),
        gen,
        SteadyClock::now() + std::chrono::milliseconds(ttl_ms)
    };
}

void QueuePendingEffect(uint64 bot_guid, Playerbot::AnimaHooks::ActionEffectData eff)
{
    if (eff.kind.empty())
        return;
    std::lock_guard<std::mutex> lk(g_effects_mtx);
    if (g_pending_effects.size() >= 512)
        g_pending_effects.pop_front();
    g_pending_effects.push_back(PendingWorldEffect{ bot_guid, std::move(eff) });
    g_effects_queued.fetch_add(1, std::memory_order_relaxed);
}
#endif

void InvalidateAllCaches()
{
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
    {
        std::lock_guard<std::mutex> lk(g_proposal_mtx);
        g_proposals.clear();
        g_proposal_inflight.clear();
    }
    {
        std::lock_guard<std::mutex> lk(g_tick_mtx);
        g_tick_proposals.clear();
        g_tick_inflight.clear();
    }
#endif
    {
        std::lock_guard<std::mutex> lk(g_policy_mtx);
        g_jump_policies.clear();
        g_jump_inflight.clear();
    }
}

void SyncStatsFromHost(py::object& host)
{
    py::dict st = host.attr("stats")().cast<py::dict>();
    g_generation.store(st["generation"].cast<uint64>(), std::memory_order_relaxed);
    g_scripts.store(st["scripts"].cast<uint64>(), std::memory_order_relaxed);
    g_handlers.store(st["handlers"].cast<uint64>(), std::memory_order_relaxed);
    g_evals.store(st["evals"].cast<uint64>(), std::memory_order_relaxed);
    g_errors.store(st["errors"].cast<uint64>(), std::memory_order_relaxed);
    g_reloads.store(st["reloads"].cast<uint64>(), std::memory_order_relaxed);
    g_reload_failures.store(st["reload_failures"].cast<uint64>(), std::memory_order_relaxed);
    SetLastError(st["last_error"].cast<std::string>());
    try
    {
        py::dict ps = host.attr("plan_stats")().cast<py::dict>();
        uint64 const active = ps["active"].cast<uint64>();
        g_plans_active.store(active, std::memory_order_relaxed);
        g_has_active_plans.store(active > 0, std::memory_order_release);
        g_plans_completed.store(ps["completed"].cast<uint64>(), std::memory_order_relaxed);
        g_plans_failed.store(ps["failed"].cast<uint64>(), std::memory_order_relaxed);
        g_plans_cancelled.store(ps["cancelled"].cast<uint64>(), std::memory_order_relaxed);
    }
    catch (...)
    {
    }
}

ControlResult EnqueueControl(std::function<ControlResult(py::object&)> fn, uint32 timeout_ms, bool is_sync_chat = false)
{
    if (!g_running.load(std::memory_order_acquire))
        return { false, "Python runtime is not running" };

    auto prom = std::make_shared<std::promise<ControlResult>>();
    auto fut = prom->get_future();
    {
        std::lock_guard<std::mutex> lk(g_queue_mtx);
        if (g_stopping)
            return { false, "Python runtime is stopping" };
        WorkItem item;
        item.kind = TaskKind::Control;
        item.control_fn = std::move(fn);
        // Capture shared_ptr safely inside lambda for timeout resilience
        auto shared_prom = prom;
        item.control_fn = [inner = std::move(item.control_fn), shared_prom](py::object& host) -> ControlResult {
            ControlResult r = inner(host);
            shared_prom->set_value(r);
            return r;
        };
        item.promise = nullptr;
        g_queue.push_front(std::move(item));
    }
    g_queue_cv.notify_one();

    if (fut.wait_for(std::chrono::milliseconds(timeout_ms)) != std::future_status::ready)
    {
        if (is_sync_chat)
            g_sync_timeouts.fetch_add(1, std::memory_order_relaxed);
        return { false, "Timed out waiting for Python runtime worker" };
    }
    return fut.get();
}

void WorkerMain(std::string root, std::string scripts_dir, std::string mode, uint32 eval_warn_ms, uint32 proposal_ttl_ms, uint32 policy_ttl_ms)
{
    try
    {
        py::scoped_interpreter guard{};
        {
            py::module_ sys = py::module_::import("sys");
            py::list sys_path = sys.attr("path").cast<py::list>();
            sys_path.insert(0, root + "/packages/anima-sdk/src");
            sys_path.insert(1, root + "/packages/anima-runtime/src");

            py::module_ host_mod = py::module_::import("anima_runtime.host");
            py::object host_cls = host_mod.attr("EmbeddedRuntimeHost");
            py::object host = host_cls(scripts_dir);

            SyncStatsFromHost(host);
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
            SyncSubscriptionsFromHost(host);
#endif

            try
            {
                py::dict probe = host.attr("run_fixture_probe")().cast<py::dict>();
                bool const probe_ok = probe["ok"].cast<bool>();
                g_startup_probe_ok.store(probe_ok, std::memory_order_release);
                SyncStatsFromHost(host);
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
            SyncSubscriptionsFromHost(host);
#endif
                TC_LOG_INFO("server.loading",
                    "[HodesAnima][Python] Embedded CPython 3.12 runtime started (mode={}, generation={}, scripts={}, handlers={}, probe={})",
                    mode,
                    g_generation.load(std::memory_order_relaxed),
                    g_scripts.load(std::memory_order_relaxed),
                    g_handlers.load(std::memory_order_relaxed),
                    probe_ok ? "PASSED" : "FAILED");
                if (!probe_ok)
                {
                    TC_LOG_ERROR("server.loading",
                        "[HodesAnima][Python] Startup fixture probe FAILED (last_error={})",
                        GetLastError());
                }
            }
            catch (py::error_already_set const& e)
            {
                g_startup_probe_ok.store(false, std::memory_order_release);
                SetLastError(e.what());
                TC_LOG_ERROR("server.loading", "[HodesAnima][Python] Startup fixture probe exception: {}", e.what());
            }

            g_running.store(true, std::memory_order_release);

            for (;;)
            {
                WorkItem item;
                {
                    std::unique_lock<std::mutex> lk(g_queue_mtx);
                    g_queue_cv.wait(lk, [] { return g_stopping || !g_queue.empty(); });
                    if (g_stopping)
                        break;
                    item = std::move(g_queue.front());
                    g_queue.pop_front();
                }

                auto const t0 = SteadyClock::now();

                if (item.kind == TaskKind::Control)
                {
                    try
                    {
                        item.control_fn(host);
                        SyncStatsFromHost(host);
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
            SyncSubscriptionsFromHost(host);
#endif
                    }
                    catch (std::exception const& e)
                    {
                        SetLastError(e.what());
                    }
                    auto const dt_us = uint32(std::chrono::duration_cast<std::chrono::microseconds>(
                        SteadyClock::now() - t0).count());
                    RecordLatencyUs(dt_us);
                    continue;
                }

                if (item.kind == TaskKind::EvalMovementPolicy)
                {
                    try
                    {
                        py::dict bot;
                        bot["guid"] = item.bot_guid;
                        bot["name"] = item.bot_name;
                        bot["bot_class"] = item.bot_class;
                        bot["in_instance"] = item.in_instance;

                        py::dict payload;
                        payload["bot"] = std::move(bot);
                        payload["soul"] = BuildSoulDict(item.bot_guid);
                        payload["base_jump_rate"] = item.base_rate;

                        py::dict res = host.attr("evaluate_movement_policy")(std::move(payload)).cast<py::dict>();
                        auto const dt_us = uint32(std::chrono::duration_cast<std::chrono::microseconds>(
                            SteadyClock::now() - t0).count());
                        RecordLatencyUs(dt_us);
                        SyncStatsFromHost(host);
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
            SyncSubscriptionsFromHost(host);
#endif

                        std::string const kind = res["kind"].cast<std::string>();
                        if (kind == "policy" && res.contains("payload") && py::isinstance<py::dict>(res["payload"]))
                        {
                            py::dict pl = res["payload"].cast<py::dict>();
                            if (pl.contains("jump_scale"))
                            {
                                float const scale = std::clamp(pl["jump_scale"].cast<float>(), 0.0f, 3.0f);
                                std::lock_guard<std::mutex> lk(g_policy_mtx);
                                g_jump_inflight.erase(item.bot_guid);
                                g_jump_policies[item.bot_guid] = JumpPolicyEntry{
                                    scale,
                                    g_generation.load(std::memory_order_relaxed),
                                    SteadyClock::now() + std::chrono::milliseconds(policy_ttl_ms)
                                };
                                g_policies.fetch_add(1, std::memory_order_relaxed);
                                continue;
                            }
                        }
                        std::lock_guard<std::mutex> lk(g_policy_mtx);
                        g_jump_inflight.erase(item.bot_guid);
                    }
                    catch (std::exception const& e)
                    {
                        std::lock_guard<std::mutex> lk(g_policy_mtx);
                        g_jump_inflight.erase(item.bot_guid);
                        g_errors.fetch_add(1, std::memory_order_relaxed);
                        SetLastError(e.what());
                    }
                    continue;
                }

#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
                if (item.kind == TaskKind::EvalTickProposal)
                {
                    try
                    {
                        auto const& q = item.tick_q;
                        py::dict bot;
                        bot["guid"] = q.bot_guid;
                        bot["name"] = q.bot_name;
                        bot["bot_class"] = q.bot_class;
                        if (!q.gender.empty())
                            bot["gender"] = q.gender;
                        bot["spec"] = q.spec;
                        bot["level"] = q.level;
                        bot["zone"] = q.zone;
                        bot["area"] = q.area;
                        bot["hp_pct"] = q.hp_pct;
                        bot["mana_pct"] = q.mana_pct;
                        bot["in_combat"] = q.in_combat;
                        bot["is_moving"] = q.is_moving;
                        bot["is_mounted"] = q.is_mounted;
                        bot["is_casting"] = q.is_casting;
                        bot["current_cast_spell_id"] = q.current_cast_spell_id;
                        bot["is_swimming"] = q.is_swimming;
                        bot["is_underwater"] = q.is_underwater;
                        bot["is_rooted"] = q.is_rooted;
                        bot["stand_state"] = q.stand_state;
                        bot["in_instance"] = q.in_instance;
                        bot["in_group"] = q.in_group;
                        bot["party_mode"] = q.party_mode;
                        bot["manual_travel"] = q.manual_travel;
                        bot["attackers_count"] = q.attackers_count;
                        bot["map_id"] = q.map_id;
                        bot["agenda_available"] = q.agenda_available;
                        bot["last_rule"] = q.last_rule;

                        py::dict metrics;
                        metrics["melee_attackers"] = q.metrics.melee_attackers;
                        metrics["nearby_hostiles_count"] = q.metrics.nearby_hostiles_count;
                        metrics["damage_immune_attackers"] = q.metrics.damage_immune_attackers;
                        metrics["max_victim_hp_pct"] = q.metrics.max_victim_hp_pct;
                        metrics["hp_loss_pct_per_sec"] = q.metrics.hp_loss_pct_per_sec;
                        metrics["time_to_die_s"] = q.metrics.time_to_die_s;
                        metrics["active_directive"] = q.metrics.active_directive;
                        metrics["directive_elapsed_ms"] = q.metrics.directive_elapsed_ms;
                        metrics["survival_item_used"] = q.metrics.survival_item_used;

                        py::dict world;
                        if (!q.quests.empty())
                        {
                            py::list ql;
                            for (auto const& qs : q.quests)
                            {
                                py::dict d;
                                d["quest_id"] = qs.quest_id;
                                d["title"] = qs.title;
                                d["completed"] = qs.completed;
                                d["progress"] = qs.progress;
                                ql.append(std::move(d));
                            }
                            world["quests"] = std::move(ql);
                        }
                        if (!q.inventory.empty())
                        {
                            py::list il;
                            for (auto const& it : q.inventory)
                            {
                                py::dict d;
                                d["entry"] = it.entry;
                                d["name"] = it.name;
                                d["count"] = it.count;
                                d["item_class"] = it.item_class;
                                il.append(std::move(d));
                            }
                            world["inventory"] = std::move(il);
                        }
                        if (!q.nearby_units.empty())
                        {
                            py::list ul;
                            for (auto const& u : q.nearby_units)
                            {
                                py::dict d;
                                d["guid"] = u.guid;
                                d["name"] = u.name;
                                d["entry"] = u.entry;
                                d["level"] = u.level;
                                d["hp_pct"] = u.hp_pct;
                                d["distance_yd"] = u.distance_yd;
                                d["is_player"] = u.is_player;
                                d["is_hostile"] = u.is_hostile;
                                d["is_friendly"] = u.is_friendly;
                                d["npc_flags"] = u.npc_flags;
                                ul.append(std::move(d));
                            }
                            world["nearby_units"] = std::move(ul);
                        }
                        if (!q.nearby_objects.empty())
                        {
                            py::list ol;
                            for (auto const& o : q.nearby_objects)
                            {
                                py::dict d;
                                d["guid"] = o.guid;
                                d["name"] = o.name;
                                d["entry"] = o.entry;
                                d["distance_yd"] = o.distance_yd;
                                ol.append(std::move(d));
                            }
                            world["nearby_objects"] = std::move(ol);
                        }
                        if (!q.buffs.empty())
                        {
                            py::list bl;
                            for (auto const& b : q.buffs)
                            {
                                py::dict d;
                                d["spell_id"] = b.spell_id;
                                d["spell_name"] = b.spell_name;
                                d["caster_guid"] = b.caster_guid;
                                d["is_positive"] = b.is_positive;
                                d["duration_ms"] = b.duration_ms;
                                d["dispel_type"] = b.dispel_type;
                                d["stacks"] = b.stacks;
                                bl.append(std::move(d));
                            }
                            world["buffs"] = std::move(bl);
                        }

                        py::dict payload;
                        payload["bot"] = std::move(bot);
                        payload["soul"] = BuildSoulDict(q.bot_guid);
                        payload["metrics"] = std::move(metrics);
                        payload["world"] = std::move(world);
                        payload["in_pvp"] = q.in_pvp;
                        py::list pos_list;
                        pos_list.append(q.pos_x);
                        pos_list.append(q.pos_y);
                        pos_list.append(q.pos_z);
                        payload["pos"] = std::move(pos_list);

                        py::dict res = host.attr("evaluate_tick")(q.hook_name, std::move(payload)).cast<py::dict>();
                        auto const dt_us = uint32(std::chrono::duration_cast<std::chrono::microseconds>(
                            SteadyClock::now() - t0).count());
                        RecordLatencyUs(dt_us);
                        SyncStatsFromHost(host);

                        auto verdict = DictToTickVerdict(res);
                        std::vector<Playerbot::AnimaHooks::ActionEffectData> local_effects;
                        for (auto& eff : verdict.effects)
                        {
                            if (TryDispatchAsyncSoulOrLlmEffect(q.bot_guid, q.bot_name, eff))
                                continue;
                            if (eff.kind == "plan_command" || eff.kind == "cast_spell" ||
                                eff.kind == "stop_attack" || eff.kind == "hold_position" ||
                                eff.kind == "emote" || eff.kind == "jump" ||
                                eff.kind == "sit" || eff.kind == "stand" ||
                                (eff.kind == "move_to" && q.hook_name == "group.tick"))
                            {
                                QueuePendingEffect(q.bot_guid, std::move(eff));
                                continue;
                            }
                            local_effects.push_back(std::move(eff));
                        }
                        verdict.effects = std::move(local_effects);
                        StoreTickProposal(item.cache_key, std::move(verdict),
                                          g_generation.load(std::memory_order_relaxed), item.ttl_ms);
                    }
                    catch (std::exception const& e)
                    {
                        std::lock_guard<std::mutex> lk(g_tick_mtx);
                        g_tick_inflight.erase(item.cache_key);
                        g_errors.fetch_add(1, std::memory_order_relaxed);
                        SetLastError(e.what());
                    }
                    continue;
                }

                if (item.kind == TaskKind::DispatchWorldEvent)
                {
                    try
                    {
                        auto const& ev = item.world_ev;
                        py::dict bot;
                        bot["guid"] = ev.bot_guid;
                        bot["name"] = ev.bot_name;
                        bot["bot_class"] = ev.bot_class;
                        bot["level"] = ev.level;
                        bot["zone"] = ev.zone;
                        bot["area"] = ev.area;
                        bot["hp_pct"] = ev.hp_pct;
                        bot["mana_pct"] = ev.mana_pct;
                        bot["in_combat"] = ev.in_combat;
                        bot["in_group"] = ev.in_group;
                        bot["in_instance"] = ev.in_instance;

                        py::dict data;
                        for (auto const& [k, val] : ev.data_str)
                            data[py::str(k)] = val;
                        for (auto const& [k, val] : ev.data_int)
                            data[py::str(k)] = val;
                        EnrichWorldEventMetadata(ev, data);

                        py::dict payload;
                        payload["bot"] = std::move(bot);
                        payload["soul"] = BuildSoulDict(ev.bot_guid);
                        payload["data"] = std::move(data);

                        py::dict res = host.attr("dispatch_event")(ev.event_name, std::move(payload)).cast<py::dict>();
                        auto const dt_us = uint32(std::chrono::duration_cast<std::chrono::microseconds>(
                            SteadyClock::now() - t0).count());
                        RecordLatencyUs(dt_us);
                        SyncStatsFromHost(host);

                        for (auto& eff : ParseEffectsList(res))
                        {
                            if (!TryDispatchAsyncSoulOrLlmEffect(ev.bot_guid, ev.bot_name, eff))
                                QueuePendingEffect(ev.bot_guid, std::move(eff));
                        }
                        if (res.contains("plan_effects") && py::isinstance<py::list>(res["plan_effects"]))
                        {
                            for (auto pe : res["plan_effects"].cast<py::list>())
                            {
                                if (!py::isinstance<py::dict>(pe))
                                    continue;
                                py::dict pd = pe.cast<py::dict>();
                                uint64 const t_guid = pd.contains("bot_guid") ? pd["bot_guid"].cast<uint64>() : ev.bot_guid;
                                auto eff = DictToEffect(pd);
                                if (!TryDispatchAsyncSoulOrLlmEffect(t_guid, "", eff))
                                    QueuePendingEffect(t_guid, std::move(eff));
                            }
                        }
                    }
                    catch (std::exception const& e)
                    {
                        g_errors.fetch_add(1, std::memory_order_relaxed);
                        SetLastError(e.what());
                    }
                    continue;
                }

                if (item.kind == TaskKind::SubmitPlan)
                {
                    try
                    {
                        auto const& pd = item.plan_data;
                        bool sessionMatches = false;
                        for (auto const& session : HodesAnima::State::SoulCache::ListActiveSessions())
                            if (session.character_guid == pd.character_guid && session.session_id == pd.session_id)
                            {
                                sessionMatches = true;
                                break;
                            }
                        if (!sessionMatches)
                            continue;
                        py::module_ json_mod = py::module_::import("json");
                        py::object parsed = json_mod.attr("loads")(pd.plan_json.empty() ? "{\"steps\":[]}" : pd.plan_json);
                        py::dict env;
                        env["plan_id"] = pd.plan_id;
                        env["character_guid"] = pd.character_guid;
                        env["bot_name"] = pd.bot_name;
                        env["caller_name"] = pd.caller_name;
                        env["caller_role"] = pd.caller_role;
                        env["channel"] = pd.channel;
                        env["summary"] = pd.summary;
                        env["queue_mode"] = pd.queue_mode;
                        env["depends_on_prev"] = pd.depends_on_prev;
                        env["queue_ttl_s"] = pd.queue_ttl_s;
                        env["combat_pause_timeout_s"] = pd.combat_pause_timeout_s;
                        env["report_on_fail"] = pd.report_on_fail;
                        env["report_on_timeout"] = pd.report_on_timeout;
                        env["reaction_jitter_ms"] = pd.reaction_jitter_ms;
                        if (py::isinstance<py::dict>(parsed) && parsed.cast<py::dict>().contains("steps"))
                            env["steps"] = parsed.cast<py::dict>()["steps"];
                        else
                            env["steps"] = py::list();

                        py::dict res = host.attr("submit_plan")(std::move(env)).cast<py::dict>();
                        SyncStatsFromHost(host);
                        for (auto& eff : ParseEffectsList(res))
                        {
                            if (!TryDispatchAsyncSoulOrLlmEffect(pd.character_guid, pd.bot_name, eff))
                                QueuePendingEffect(pd.character_guid, std::move(eff));
                        }
                    }
                    catch (std::exception const& e)
                    {
                        g_errors.fetch_add(1, std::memory_order_relaxed);
                        SetLastError(e.what());
                    }
                    continue;
                }

                if (item.kind == TaskKind::CancelPlan)
                {
                    try
                    {
                        py::dict res = host.attr("cancel_plan")(
                            item.bot_guid, item.plan_id, item.plan_cancel_queue, item.plan_cancel_reason).cast<py::dict>();
                        SyncStatsFromHost(host);
                        for (auto& eff : ParseEffectsList(res))
                        {
                            if (!TryDispatchAsyncSoulOrLlmEffect(item.bot_guid, "", eff))
                                QueuePendingEffect(item.bot_guid, std::move(eff));
                        }
                    }
                    catch (std::exception const& e)
                    {
                        g_errors.fetch_add(1, std::memory_order_relaxed);
                        SetLastError(e.what());
                    }
                    continue;
                }

                if (item.kind == TaskKind::EvalCombatProposal)
                {
                    try
                    {
                        auto const& q = item.combat_q;
                        py::dict bot;
                        bot["guid"] = q.bot_guid;
                        bot["name"] = q.bot_name;
                        bot["bot_class"] = q.bot_class;
                        if (!q.gender.empty())
                            bot["gender"] = q.gender;
                        bot["spec"] = q.spec;
                        bot["level"] = q.level;
                        bot["hp_pct"] = q.hp_pct;
                        bot["mana_pct"] = q.mana_pct;
                        bot["in_combat"] = q.in_combat;
                        bot["is_moving"] = q.is_moving;
                        bot["in_instance"] = q.in_instance;
                        bot["has_wand"] = q.has_wand;

                        py::dict payload;
                        payload["bot"] = std::move(bot);
                        payload["soul"] = BuildSoulDict(q.bot_guid);
                        payload["rule_name"] = q.rule_name;
                        payload["victim_guid"] = q.victim_guid;
                        payload["victim_distance_yd"] = q.victim_distance_yd;
                        payload["in_pvp"] = q.in_pvp;

                        py::dict res = host.attr("evaluate_combat_rule")(std::move(payload)).cast<py::dict>();
                        auto const dt_us = uint32(std::chrono::duration_cast<std::chrono::microseconds>(
                            SteadyClock::now() - t0).count());
                        RecordLatencyUs(dt_us);
                        SyncStatsFromHost(host);
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
            SyncSubscriptionsFromHost(host);
#endif

                        auto verdict = DictToVerdict(res);
                        StoreProposal(item.cache_key, std::move(verdict),
                                      g_generation.load(std::memory_order_relaxed), proposal_ttl_ms);
                    }
                    catch (std::exception const& e)
                    {
                        std::lock_guard<std::mutex> lk(g_proposal_mtx);
                        g_proposal_inflight.erase(item.cache_key);
                        g_errors.fetch_add(1, std::memory_order_relaxed);
                        SetLastError(e.what());
                    }
                    continue;
                }

                // ObserveSocial or EvalGreetProposal
                try
                {
                    auto const& ev = item.social_ev;
                    py::dict bot;
                    bot["guid"] = ev.bot_guid;
                    bot["name"] = ev.bot_name;
                    bot["bot_class"] = ev.bot_class;
                    bot["spec"] = ev.spec;
                    bot["level"] = ev.level;
                    bot["zone"] = ev.zone;
                    bot["area"] = ev.area;
                    bot["in_combat"] = ev.in_combat;
                    bot["is_afk"] = ev.is_afk;
                    bot["in_instance"] = ev.in_instance;
                    bot["in_group"] = ev.in_group;
                    bot["party_mode"] = ev.party_mode;

                    py::dict payload;
                    payload["bot"] = std::move(bot);
                    payload["soul"] = BuildSoulDict(ev.bot_guid);
                    payload["channel"] = ev.channel;
                    payload["sender_name"] = ev.sender_name;
                    payload["text"] = ev.text;
                    payload["distance_yd"] = ev.distance_yd;
                    payload["from_is_bot"] = ev.from_is_bot;

                    py::dict res = host.attr("evaluate_social")(ev.hook_name, std::move(payload)).cast<py::dict>();
                    auto const dt_us = uint32(std::chrono::duration_cast<std::chrono::microseconds>(
                        SteadyClock::now() - t0).count());
                    RecordLatencyUs(dt_us);
                    SyncStatsFromHost(host);
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
            SyncSubscriptionsFromHost(host);
#endif

                    if (item.kind == TaskKind::EvalGreetProposal)
                    {
                        auto verdict = DictToVerdict(res);
                        StoreProposal(item.cache_key, std::move(verdict),
                                      g_generation.load(std::memory_order_relaxed), proposal_ttl_ms);
                    }
                    else
                    {
                        TC_LOG_DEBUG("playerbot.v2",
                            "[HodesAnima][Python][observe] hook={} bot={} sender={} -> kind={} reason={} ({} us)",
                            ev.hook_name, ev.bot_name, ev.sender_name,
                            res["kind"].cast<std::string>(), res["reason"].cast<std::string>(), dt_us);
                    }

                    if (eval_warn_ms > 0 && dt_us > eval_warn_ms * 1000u)
                    {
                        TC_LOG_WARN("playerbot.v2",
                            "[HodesAnima][Python] Slow evaluation on hook={} bot={} ({} us)",
                            ev.hook_name, ev.bot_name, dt_us);
                    }
                }
                catch (std::exception const& e)
                {
                    if (item.kind == TaskKind::EvalGreetProposal)
                    {
                        std::lock_guard<std::mutex> lk(g_proposal_mtx);
                        g_proposal_inflight.erase(item.cache_key);
                    }
                    g_errors.fetch_add(1, std::memory_order_relaxed);
                    SetLastError(e.what());
                    TC_LOG_ERROR("playerbot.v2", "[HodesAnima][Python] Social eval error: {}", e.what());
                }
#endif
            }
            // Inner scope ends here, destroying all pybind11 handles naturally BEFORE scoped_interpreter exits.
        }
        g_running.store(false, std::memory_order_release);
        TC_LOG_INFO("server.loading", "[HodesAnima][Python] Runtime shutdown cleanly");
    }
    catch (std::exception const& e)
    {
        g_running.store(false, std::memory_order_release);
        g_startup_probe_ok.store(false, std::memory_order_release);
        SetLastError(e.what());
        TC_LOG_ERROR("server.loading", "[HodesAnima][Python] Failed to initialize embedded interpreter: {}", e.what());
    }
}

#endif // HODES_ANIMA_WITH_PYTHON

} // namespace

void ReloadConfig()
{
    RuntimeConfig next;
    next.enabled = sConfigMgr->GetBoolDefault("Playerbot.HodesAnima.Python.Enable", false);
    next.mode = ToLowerAscii(sConfigMgr->GetStringDefault("Playerbot.HodesAnima.Python.Mode", "observe"));
    next.root = sConfigMgr->GetStringDefault("Playerbot.HodesAnima.Python.Root", "/opt/hodes-anima/python");
    next.scripts_dir = sConfigMgr->GetStringDefault("Playerbot.HodesAnima.Python.ScriptsDir", "/opt/hodes-anima/python/scripts/behaviors");
    std::string const allow_csv = sConfigMgr->GetStringDefault("Playerbot.HodesAnima.Python.AllowedBots", "");
    std::stringstream ss(allow_csv);
    std::string tok;
    while (std::getline(ss, tok, ','))
    {
        tok = ToLowerAscii(TrimAscii(tok));
        if (tok == "*")
            next.allow_all_bots = true;
        else if (!tok.empty())
            next.allowed_bots.insert(std::move(tok));
    }
    next.hook_social_greet = sConfigMgr->GetBoolDefault("Playerbot.HodesAnima.Python.Hook.SocialGreet", false);
    next.hook_social_reply = sConfigMgr->GetBoolDefault("Playerbot.HodesAnima.Python.Hook.SocialReply", false);
    next.hook_party_route = sConfigMgr->GetBoolDefault("Playerbot.HodesAnima.Python.Hook.PartyRoute", false);
    next.hook_movement_jump = sConfigMgr->GetBoolDefault("Playerbot.HodesAnima.Python.Hook.MovementJump", false);
    next.hook_combat_apl = sConfigMgr->GetBoolDefault("Playerbot.HodesAnima.Python.Hook.CombatApl", false);
    next.hook_combat_tick = sConfigMgr->GetBoolDefault("Playerbot.HodesAnima.Python.Hook.CombatTick", false);
    next.hook_idle_tick = sConfigMgr->GetBoolDefault("Playerbot.HodesAnima.Python.Hook.IdleTick", false);
    next.hook_group_tick = sConfigMgr->GetBoolDefault("Playerbot.HodesAnima.Python.Hook.GroupTick", false);
    next.hook_world_events = sConfigMgr->GetBoolDefault("Playerbot.HodesAnima.Python.Hook.WorldEvents", false);
    next.max_queue = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Python.MaxQueue", 256), 16, 4096));
    next.eval_warn_ms = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Python.EvalTimeoutWarnMs", 20), 1, 5000));
    next.proposal_ttl_ms = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Python.ProposalTtlMs", 2000), 250, 10000));
    next.policy_ttl_ms = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Python.PolicyTtlMs", 60000), 5000, 300000));
    next.chat_sync_timeout_ms = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Python.ChatSyncTimeoutMs", 15), 5, 100));
    next.combat_tick_ttl_ms = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Python.CombatTickTtlMs", 400), 150, 3000));
    next.idle_tick_ttl_ms = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Python.IdleTickTtlMs", 1500), 500, 10000));
    next.group_tick_ttl_ms = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Python.GroupTickTtlMs", 1000), 300, 10000));

    std::lock_guard<std::mutex> lk(g_cfg_mtx);
    g_cfg = std::move(next);
}

void Start()
{
    ReloadConfig();
#ifdef HODES_ANIMA_WITH_PYTHON
    RuntimeConfig cfg;
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        cfg = g_cfg;
    }

    if (!cfg.enabled || cfg.mode == "off")
    {
        TC_LOG_INFO("server.loading", "[HodesAnima][Python] Disabled by config (Enable={}, Mode={})", cfg.enabled, cfg.mode);
        return;
    }
    if (g_worker.joinable())
        return;

    {
        std::lock_guard<std::mutex> lk(g_queue_mtx);
        g_stopping = false;
        g_queue.clear();
    }
    g_worker = std::thread(&WorkerMain, cfg.root, cfg.scripts_dir, cfg.mode, cfg.eval_warn_ms, cfg.proposal_ttl_ms, cfg.policy_ttl_ms);
#else
    TC_LOG_INFO("server.loading", "[HodesAnima][Python] Built without BUILD_HODES_ANIMA_PYTHON (stub mode)");
#endif
}

void Shutdown()
{
#ifdef HODES_ANIMA_WITH_PYTHON
    {
        std::lock_guard<std::mutex> lk(g_queue_mtx);
        g_stopping = true;
        g_queue.clear();
    }
    InvalidateAllCaches();
    g_queue_cv.notify_all();
    if (g_worker.joinable())
        g_worker.join();
    g_running.store(false, std::memory_order_release);
#endif
}

bool IsRunning()
{
    return g_running.load(std::memory_order_acquire);
}

RuntimeStats GetStats()
{
    RuntimeStats st;
#ifdef HODES_ANIMA_WITH_PYTHON
    st.compiled_with_python = true;
#else
    st.compiled_with_python = false;
#endif
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        st.enabled = g_cfg.enabled;
        st.mode = g_cfg.mode;
    }
    st.running = g_running.load(std::memory_order_acquire);
    st.generation = g_generation.load(std::memory_order_relaxed);
    st.scripts = g_scripts.load(std::memory_order_relaxed);
    st.handlers = g_handlers.load(std::memory_order_relaxed);
    st.evals = g_evals.load(std::memory_order_relaxed);
    st.dropped_overflow = g_dropped_overflow.load(std::memory_order_relaxed);
    st.errors = g_errors.load(std::memory_order_relaxed);
    st.reloads = g_reloads.load(std::memory_order_relaxed);
    st.reload_failures = g_reload_failures.load(std::memory_order_relaxed);
    st.sessions_opened = g_sessions_opened.load(std::memory_order_relaxed);
    st.sessions_closed = g_sessions_closed.load(std::memory_order_relaxed);
    st.hits = g_hits.load(std::memory_order_relaxed);
    st.misses = g_misses.load(std::memory_order_relaxed);
    st.expired = g_expired.load(std::memory_order_relaxed);
    st.vetoes = g_vetoes.load(std::memory_order_relaxed);
    st.skips = g_skips.load(std::memory_order_relaxed);
    st.intents = g_intents.load(std::memory_order_relaxed);
    st.policies = g_policies.load(std::memory_order_relaxed);
    st.sync_timeouts = g_sync_timeouts.load(std::memory_order_relaxed);
    st.subscribed_hooks = g_subscribed_hooks.load(std::memory_order_relaxed);
    st.world_events = g_world_events.load(std::memory_order_relaxed);
    st.effects_queued = g_effects_queued.load(std::memory_order_relaxed);
    st.plans_active = g_plans_active.load(std::memory_order_relaxed);
    st.plans_completed = g_plans_completed.load(std::memory_order_relaxed);
    st.plans_failed = g_plans_failed.load(std::memory_order_relaxed);
    st.plans_cancelled = g_plans_cancelled.load(std::memory_order_relaxed);
    ComputePercentiles(st.p50_us, st.p95_us, st.p99_us);
    st.startup_probe_ok = g_startup_probe_ok.load(std::memory_order_relaxed);
    st.last_error = GetLastError();
    return st;
}

bool RequestReload(std::string& out_summary)
{
#ifdef HODES_ANIMA_WITH_PYTHON
    std::string scripts_dir;
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        scripts_dir = g_cfg.scripts_dir;
    }
    auto res = EnqueueControl([scripts_dir](py::object& host) -> ControlResult {
        py::dict r = host.attr("reload")(scripts_dir).cast<py::dict>();
        bool const ok = r["ok"].cast<bool>();
        uint64 const gen = r["generation"].cast<uint64>();
        uint64 const scripts = r["scripts"].cast<uint64>();
        uint64 const handlers = r["handlers"].cast<uint64>();
        std::string const err = r["error"].cast<std::string>();
        if (ok)
        {
            InvalidateAllCaches();
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
            SyncSubscriptionsFromHost(host);
#endif
            return { true, "Reload OK: generation=" + std::to_string(gen) + " scripts=" + std::to_string(scripts) + " handlers=" + std::to_string(handlers) };
        }
        return { false, "Reload FAILED (kept generation=" + std::to_string(gen) + "): " + err };
    }, 3000u);
    out_summary = std::move(res.summary);
    return res.ok;
#else
    out_summary = "Built without BUILD_HODES_ANIMA_PYTHON";
    return false;
#endif
}

bool RunFixtureProbe(std::string& out_summary)
{
#ifdef HODES_ANIMA_WITH_PYTHON
    auto res = EnqueueControl([](py::object& host) -> ControlResult {
        py::dict r = host.attr("run_fixture_probe")().cast<py::dict>();
        bool const ok = r["ok"].cast<bool>();
        uint64 const gen = r["generation"].cast<uint64>();
        return { ok, std::string(ok ? "Fixture probe PASSED" : "Fixture probe FAILED") + " (generation=" + std::to_string(gen) + ")" };
    }, 3000u);
    out_summary = std::move(res.summary);
    return res.ok;
#else
    out_summary = "Built without BUILD_HODES_ANIMA_PYTHON";
    return false;
#endif
}

bool RunSelfTest(std::string& out_summary)
{
#ifdef HODES_ANIMA_WITH_PYTHON
    auto res = EnqueueControl([](py::object& host) -> ControlResult {
        py::dict r = host.attr("run_selftest")().cast<py::dict>();
        bool const ok = r["ok"].cast<bool>();
        bool const probe_ok = r["probe_ok"].cast<bool>();
        bool const valid_ok = r["valid_reload_ok"].cast<bool>();
        bool const broken_rej = r["broken_reload_rejected"].cast<bool>();
        uint64 const gen = r["generation"].cast<uint64>();
        std::string msg = std::string(ok ? "SelfTest PASSED" : "SelfTest FAILED")
            + " (probe=" + (probe_ok ? "ok" : "fail")
            + ", valid_reload=" + (valid_ok ? "ok" : "fail")
            + ", broken_rejected=" + (broken_rej ? "ok" : "fail")
            + ", generation=" + std::to_string(gen) + ")";
        return { ok, std::move(msg) };
    }, 3000u);
    out_summary = std::move(res.summary);
    return res.ok;
#else
    out_summary = "Built without BUILD_HODES_ANIMA_PYTHON";
    return false;
#endif
}

bool QueryMovementJumpScale(uint64 bot_guid, std::string const& bot_name, std::string const& bot_class,
                            float base_rate, bool in_instance, float& out_scale)
{
#ifdef HODES_ANIMA_WITH_PYTHON
    if (in_instance || !g_running.load(std::memory_order_acquire))
        return false;

    RuntimeConfig cfg;
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        if (g_cfg.mode != "active" || !g_cfg.hook_movement_jump || !IsBotAllowed(g_cfg, bot_name))
            return false;
        cfg.max_queue = g_cfg.max_queue;
    }

    uint64 const cur_gen = g_generation.load(std::memory_order_relaxed);
    auto const now = SteadyClock::now();
    {
        std::lock_guard<std::mutex> lk(g_policy_mtx);
        if (auto it = g_jump_policies.find(bot_guid); it != g_jump_policies.end())
        {
            if (it->second.generation == cur_gen && now <= it->second.deadline)
            {
                out_scale = it->second.jump_scale;
                g_hits.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            g_jump_policies.erase(it);
            g_expired.fetch_add(1, std::memory_order_relaxed);
        }
        g_misses.fetch_add(1, std::memory_order_relaxed);
        if (!g_jump_inflight.insert(bot_guid).second)
            return false;
    }

    {
        std::lock_guard<std::mutex> lk(g_queue_mtx);
        if (g_stopping || g_queue.size() >= cfg.max_queue)
        {
            if (g_queue.size() >= cfg.max_queue)
                g_dropped_overflow.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> plk(g_policy_mtx);
            g_jump_inflight.erase(bot_guid);
            return false;
        }
        WorkItem item;
        item.kind = TaskKind::EvalMovementPolicy;
        item.bot_guid = bot_guid;
        item.bot_name = bot_name;
        item.bot_class = bot_class;
        item.base_rate = base_rate;
        item.in_instance = in_instance;
        g_queue.push_back(std::move(item));
    }
    g_queue_cv.notify_one();
    return false;
#else
    (void)bot_guid; (void)bot_name; (void)bot_class; (void)base_rate; (void)in_instance; (void)out_scale;
    return false;
#endif
}

#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
void ObserveSocial(Playerbot::AnimaHooks::SocialObserveEvent const& ev)
{
#ifdef HODES_ANIMA_WITH_PYTHON
    if (!g_running.load(std::memory_order_acquire))
        return;

    uint32 max_queue = 256u;
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        if (g_cfg.mode != "observe")
            return;
        max_queue = g_cfg.max_queue;
    }

    {
        std::lock_guard<std::mutex> lk(g_queue_mtx);
        if (g_stopping)
            return;
        if (g_queue.size() >= max_queue)
        {
            g_dropped_overflow.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        WorkItem item;
        item.kind = TaskKind::ObserveSocial;
        item.social_ev = ev;
        g_queue.push_back(std::move(item));
    }
    g_queue_cv.notify_one();
#else
    (void)ev;
#endif
}

Playerbot::AnimaHooks::DecisionVerdict DecideSocial(Playerbot::AnimaHooks::SocialObserveEvent const& ev)
{
    Playerbot::AnimaHooks::DecisionVerdict def;
#ifdef HODES_ANIMA_WITH_PYTHON
    if (ev.in_instance || !g_running.load(std::memory_order_acquire))
        return def;

    RuntimeConfig cfg;
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        if (g_cfg.mode != "active" || !IsBotAllowed(g_cfg, ev.bot_name))
            return def;
        if (ev.hook_name == "social.should_greet" && !g_cfg.hook_social_greet)
            return def;
        if (ev.hook_name == "social.should_reply" && !g_cfg.hook_social_reply)
            return def;
        cfg = g_cfg;
    }

    // Non-blocking ProposalCache path for greetings
    if (ev.hook_name == "social.should_greet")
    {
        uint64 key = HashCombine(ev.bot_guid, HashString(ev.hook_name));
        key = HashCombine(key, HashString(ev.sender_name));
        uint64 const cur_gen = g_generation.load(std::memory_order_relaxed);
        auto const now = SteadyClock::now();
        {
            std::lock_guard<std::mutex> lk(g_proposal_mtx);
            if (auto it = g_proposals.find(key); it != g_proposals.end())
            {
                auto entry = std::move(it->second);
                g_proposals.erase(it);
                if (entry.generation == cur_gen && now <= entry.deadline)
                {
                    g_hits.fetch_add(1, std::memory_order_relaxed);
                    if (entry.verdict.kind == Playerbot::AnimaHooks::DecisionKind::Deny)
                        g_vetoes.fetch_add(1, std::memory_order_relaxed);
                    return entry.verdict;
                }
                g_expired.fetch_add(1, std::memory_order_relaxed);
            }
            g_misses.fetch_add(1, std::memory_order_relaxed);
            if (!g_proposal_inflight.insert(key).second)
                return def;
        }
        {
            std::lock_guard<std::mutex> lk(g_queue_mtx);
            if (g_stopping || g_queue.size() >= cfg.max_queue)
            {
                if (g_queue.size() >= cfg.max_queue)
                    g_dropped_overflow.fetch_add(1, std::memory_order_relaxed);
                std::lock_guard<std::mutex> plk(g_proposal_mtx);
                g_proposal_inflight.erase(key);
                return def;
            }
            WorkItem item;
            item.kind = TaskKind::EvalGreetProposal;
            item.cache_key = key;
            item.social_ev = ev;
            g_queue.push_back(std::move(item));
        }
        g_queue_cv.notify_one();
        return def;
    }

    // Low-frequency human chat path: priority sync query bounded by ChatSyncTimeoutMs
    Playerbot::AnimaHooks::DecisionVerdict out;
    auto res = EnqueueControl([ev, &out](py::object& host) -> ControlResult {
        py::dict bot;
        bot["guid"] = ev.bot_guid;
        bot["name"] = ev.bot_name;
        bot["bot_class"] = ev.bot_class;
        bot["spec"] = ev.spec;
        bot["level"] = ev.level;
        bot["zone"] = ev.zone;
        bot["area"] = ev.area;
        bot["in_combat"] = ev.in_combat;
        bot["is_afk"] = ev.is_afk;
        bot["in_instance"] = ev.in_instance;
        bot["in_group"] = ev.in_group;
        bot["party_mode"] = ev.party_mode;

        py::dict payload;
        payload["bot"] = std::move(bot);
        payload["soul"] = BuildSoulDict(ev.bot_guid);
        payload["channel"] = ev.channel;
        payload["sender_name"] = ev.sender_name;
        payload["text"] = ev.text;
        payload["distance_yd"] = ev.distance_yd;
        payload["from_is_bot"] = ev.from_is_bot;

        py::dict r = host.attr("evaluate_social")(ev.hook_name, std::move(payload)).cast<py::dict>();
        out = DictToVerdict(r);
        return { true, out.reason };
    }, cfg.chat_sync_timeout_ms, /*is_sync_chat=*/true);

    if (!res.ok)
        return def;
    if (out.kind == Playerbot::AnimaHooks::DecisionKind::Deny)
        g_vetoes.fetch_add(1, std::memory_order_relaxed);
    return out;
#else
    (void)ev;
    return def;
#endif
}

Playerbot::AnimaHooks::PartyRouteVerdict DecidePartyRoute(Playerbot::AnimaHooks::PartyRouteQuery const& q)
{
    Playerbot::AnimaHooks::PartyRouteVerdict def;
#ifdef HODES_ANIMA_WITH_PYTHON
    if (q.in_instance || q.party_bot_names.empty() || !g_running.load(std::memory_order_acquire))
        return def;

    RuntimeConfig cfg;
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        if (g_cfg.mode != "active" || !g_cfg.hook_party_route)
            return def;
        cfg = g_cfg;
    }

    Playerbot::AnimaHooks::PartyRouteVerdict out;
    auto res = EnqueueControl([q, &out](py::object& host) -> ControlResult {
        py::dict bot;
        bot["guid"] = 0;
        bot["name"] = q.party_bot_names.front();
        bot["in_group"] = true;
        bot["in_instance"] = q.in_instance;
        bot["party_mode"] = "free";

        py::dict payload;
        payload["bot"] = std::move(bot);
        payload["soul"] = py::none();
        payload["sender_name"] = q.sender_name;
        payload["text"] = q.text;
        payload["party_bot_names"] = q.party_bot_names;
        payload["mentioned_bots"] = q.mentioned_bots;
        payload["channel"] = "party";

        py::dict r = host.attr("evaluate_party_route")(std::move(payload)).cast<py::dict>();
        out.kind = ParseKind(r["kind"].cast<std::string>());
        if (out.kind == Playerbot::AnimaHooks::DecisionKind::Policy &&
            r.contains("payload") && py::isinstance<py::dict>(r["payload"]))
        {
            py::dict pl = r["payload"].cast<py::dict>();
            if (pl.contains("target_bots"))
                out.target_bots = pl["target_bots"].cast<std::vector<std::string>>();
            if (pl.contains("reply_budget"))
                out.reply_budget = std::max<uint32>(1u, pl["reply_budget"].cast<uint32>());
            if (pl.contains("action_mode"))
                out.action_mode = pl["action_mode"].cast<std::string>();
        }
        return { true, out.action_mode };
    }, cfg.chat_sync_timeout_ms, /*is_sync_chat=*/true);

    if (!res.ok)
        return def;
    if (out.kind == Playerbot::AnimaHooks::DecisionKind::Policy)
        g_policies.fetch_add(1, std::memory_order_relaxed);
    return out;
#else
    (void)q;
    return def;
#endif
}

Playerbot::AnimaHooks::DecisionVerdict DecideCombatRule(Playerbot::AnimaHooks::CombatRuleQuery const& q)
{
    Playerbot::AnimaHooks::DecisionVerdict def;
#ifdef HODES_ANIMA_WITH_PYTHON
    if (q.in_instance || q.in_pvp || !g_running.load(std::memory_order_acquire))
        return def;

    RuntimeConfig cfg;
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        if (g_cfg.mode != "active" || !g_cfg.hook_combat_apl || !IsBotAllowed(g_cfg, q.bot_name))
            return def;
        cfg = g_cfg;
    }

    int32 const mana_bucket = std::clamp(q.mana_pct / 5, 0, 20);
    uint64 key = HashCombine(q.bot_guid, HashString(q.rule_name));
    key = HashCombine(key, q.victim_guid);
    key = HashCombine(key, uint64(mana_bucket) | (q.is_moving ? (1ULL << 8) : 0ULL));

    uint64 const cur_gen = g_generation.load(std::memory_order_relaxed);
    auto const now = SteadyClock::now();
    {
        std::lock_guard<std::mutex> lk(g_proposal_mtx);
        if (auto it = g_proposals.find(key); it != g_proposals.end())
        {
            auto entry = std::move(it->second);
            g_proposals.erase(it);
            if (entry.generation == cur_gen && now <= entry.deadline)
            {
                g_hits.fetch_add(1, std::memory_order_relaxed);
                if (entry.verdict.kind == Playerbot::AnimaHooks::DecisionKind::Skip)
                    g_skips.fetch_add(1, std::memory_order_relaxed);
                else if (entry.verdict.kind == Playerbot::AnimaHooks::DecisionKind::Intent)
                    g_intents.fetch_add(1, std::memory_order_relaxed);
                return entry.verdict;
            }
            g_expired.fetch_add(1, std::memory_order_relaxed);
        }
        g_misses.fetch_add(1, std::memory_order_relaxed);
        if (!g_proposal_inflight.insert(key).second)
            return def;
    }

    {
        std::lock_guard<std::mutex> lk(g_queue_mtx);
        if (g_stopping || g_queue.size() >= cfg.max_queue)
        {
            if (g_queue.size() >= cfg.max_queue)
                g_dropped_overflow.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> plk(g_proposal_mtx);
            g_proposal_inflight.erase(key);
            return def;
        }
        WorkItem item;
        item.kind = TaskKind::EvalCombatProposal;
        item.cache_key = key;
        item.combat_q = q;
        g_queue.push_back(std::move(item));
    }
    g_queue_cv.notify_one();
    return def;
#else
    (void)q;
    return def;
#endif
}

bool HasActiveHook(char const* hook_name)
{
#ifdef HODES_ANIMA_WITH_PYTHON
    if (!hook_name || !*hook_name)
        return false;
    if (!g_running.load(std::memory_order_acquire))
        return false;
    if (g_has_active_plans.load(std::memory_order_acquire))
    {
        if (std::strcmp(hook_name, "idle.tick") == 0 ||
            std::strcmp(hook_name, "group.tick") == 0 ||
            std::strcmp(hook_name, "life.resurrected") == 0 ||
            std::strcmp(hook_name, "life.died") == 0 ||
            std::strcmp(hook_name, "combat.enter") == 0 ||
            std::strcmp(hook_name, "combat.leave") == 0 ||
            std::strcmp(hook_name, "quest.completed") == 0 ||
            std::strcmp(hook_name, "group.member_joined") == 0 ||
            std::strcmp(hook_name, "social.chat_received") == 0 ||
            std::strcmp(hook_name, "spell.cast") == 0 ||
            std::strcmp(hook_name, "plan.llm_decision") == 0 ||
            std::strcmp(hook_name, "plan.memory_recalled") == 0 ||
            std::strcmp(hook_name, "plan.replan_result") == 0 ||
            std::strcmp(hook_name, "idle.antics_plan") == 0 ||
            std::strcmp(hook_name, "plan.control_result") == 0 ||
            std::strcmp(hook_name, "world.loot_item") == 0)
            return true;
    }
    if (g_subscribed_hooks.load(std::memory_order_acquire) == 0)
        return false;
    std::shared_lock<std::shared_mutex> lk(g_subs_mtx);
    return g_subscriptions.find(hook_name) != g_subscriptions.end();
#else
    (void)hook_name;
    return false;
#endif
}

uint32 RequiredCapabilities(char const* hook_name)
{
#ifdef HODES_ANIMA_WITH_PYTHON
    if (!hook_name || !*hook_name)
        return Playerbot::AnimaHooks::Cap_None;
    if (!g_running.load(std::memory_order_acquire))
        return Playerbot::AnimaHooks::Cap_None;
    uint32 extra = Playerbot::AnimaHooks::Cap_None;
    if (g_has_active_plans.load(std::memory_order_acquire))
    {
        if (std::strcmp(hook_name, "idle.tick") == 0 || std::strcmp(hook_name, "group.tick") == 0)
            extra = Playerbot::AnimaHooks::Cap_NearbyUnits |
                    Playerbot::AnimaHooks::Cap_NearbyObjects |
                    Playerbot::AnimaHooks::Cap_Quests |
                    Playerbot::AnimaHooks::Cap_Inventory |
                    Playerbot::AnimaHooks::Cap_Buffs;
    }
    if (g_subscribed_hooks.load(std::memory_order_acquire) == 0)
        return extra;
    std::shared_lock<std::shared_mutex> lk(g_subs_mtx);
    if (auto it = g_subscriptions.find(hook_name); it != g_subscriptions.end())
        return it->second | extra;
    return extra;
#else
    (void)hook_name;
    return Playerbot::AnimaHooks::Cap_None;
#endif
}

void SubmitPlan(BotPlanData const& plan)
{
#ifdef HODES_ANIMA_WITH_PYTHON
    if (!g_running.load(std::memory_order_acquire) || plan.character_guid == 0)
        return;
    {
        std::lock_guard<std::mutex> lk(g_queue_mtx);
        if (g_stopping)
            return;
        WorkItem item;
        item.kind = TaskKind::SubmitPlan;
        item.bot_guid = plan.character_guid;
        item.plan_data = plan;
        g_queue.push_back(std::move(item));
    }
    g_queue_cv.notify_one();
#else
    (void)plan;
#endif
}

void CancelPlan(uint64 bot_guid, std::string const& plan_id, bool cancel_queue, std::string const& reason)
{
#ifdef HODES_ANIMA_WITH_PYTHON
    if (!g_running.load(std::memory_order_acquire) || bot_guid == 0)
        return;
    {
        std::lock_guard<std::mutex> lk(g_queue_mtx);
        if (g_stopping)
            return;
        WorkItem item;
        item.kind = TaskKind::CancelPlan;
        item.bot_guid = bot_guid;
        item.plan_id = plan_id;
        item.plan_cancel_queue = cancel_queue;
        item.plan_cancel_reason = reason;
        g_queue.push_back(std::move(item));
    }
    g_queue_cv.notify_one();
#else
    (void)bot_guid; (void)plan_id; (void)cancel_queue; (void)reason;
#endif
}

bool ControlPlan(std::string const& action, std::string const& bot_target, std::string& out_summary)
{
#ifdef HODES_ANIMA_WITH_PYTHON
    auto res = EnqueueControl([action, bot_target](py::object& host) -> ControlResult {
        py::dict r = host.attr("control_plan")(action, bot_target).cast<py::dict>();
        bool const ok = r["ok"].cast<bool>();
        if (!ok)
            return { false, r.contains("error") ? r["error"].cast<std::string>() : "error" };
        if (action == "status")
        {
            std::ostringstream oss;
            oss << "plans(active/ok/fail/cancel)="
                << r["active_count"].cast<uint64>() << "/"
                << r["completed"].cast<uint64>() << "/"
                << r["failed"].cast<uint64>() << "/"
                << r["cancelled"].cast<uint64>();
            for (auto item : r["plans"].cast<py::list>())
            {
                py::dict pd = item.cast<py::dict>();
                oss << " | " << pd["bot_name"].cast<std::string>()
                    << " step=" << pd["step_index"].cast<uint32>() << "/" << pd["steps_total"].cast<uint32>()
                    << " wait=" << (pd["waiting_kind"].cast<std::string>().empty() ? "-" : pd["waiting_kind"].cast<std::string>())
                    << " q=" << pd["queued"].cast<uint32>()
                    << " (" << pd["summary"].cast<std::string>() << ")";
            }
            return { true, oss.str() };
        }
        if (r.contains("plan_effects") && py::isinstance<py::list>(r["plan_effects"]))
        {
            for (auto pe : r["plan_effects"].cast<py::list>())
            {
                py::dict pd = pe.cast<py::dict>();
                uint64 const t_guid = pd.contains("bot_guid") ? pd["bot_guid"].cast<uint64>() : 0;
                auto eff = DictToEffect(pd);
                if (!TryDispatchAsyncSoulOrLlmEffect(t_guid, "", eff))
                    QueuePendingEffect(t_guid, std::move(eff));
            }
        }
        return { true, "plan " + action + " OK (affected=" + std::to_string(r["affected"].cast<uint32>()) + ")" };
    }, 3000u);
    out_summary = std::move(res.summary);
    return res.ok;
#else
    (void)action; (void)bot_target;
    out_summary = "Built without BUILD_HODES_ANIMA_PYTHON";
    return false;
#endif
}

Playerbot::AnimaHooks::TickVerdict DecideTick(Playerbot::AnimaHooks::TickQuery const& q)
{
    Playerbot::AnimaHooks::TickVerdict def;
#ifdef HODES_ANIMA_WITH_PYTHON
    if (!HasActiveHook(q.hook_name.c_str()))
        return def;

    RuntimeConfig cfg;
    uint32 ttl_ms = 400u;
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        if (g_cfg.mode != "active" || !IsBotAllowed(g_cfg, q.bot_name))
            return def;
        if (q.hook_name == "combat.tick")
        {
            if (!g_cfg.hook_combat_tick) return def;
            ttl_ms = g_cfg.combat_tick_ttl_ms;
        }
        else if (q.hook_name == "idle.tick")
        {
            if (!g_cfg.hook_idle_tick) return def;
            ttl_ms = g_cfg.idle_tick_ttl_ms;
        }
        else if (q.hook_name == "group.tick")
        {
            if (!g_cfg.hook_group_tick) return def;
            ttl_ms = g_cfg.group_tick_ttl_ms;
        }
        cfg = g_cfg;
    }

    uint64 const key = HashCombine(q.bot_guid, HashString(q.hook_name));
    uint64 const cur_gen = g_generation.load(std::memory_order_relaxed);
    auto const now = SteadyClock::now();
    {
        std::lock_guard<std::mutex> lk(g_tick_mtx);
        if (auto it = g_tick_proposals.find(key); it != g_tick_proposals.end())
        {
            auto entry = std::move(it->second);
            g_tick_proposals.erase(it);
            if (entry.generation == cur_gen && now <= entry.deadline)
            {
                g_hits.fetch_add(1, std::memory_order_relaxed);
                if (entry.verdict.kind == Playerbot::AnimaHooks::DecisionKind::Intent)
                    g_intents.fetch_add(1, std::memory_order_relaxed);
                return entry.verdict;
            }
            g_expired.fetch_add(1, std::memory_order_relaxed);
        }
        g_misses.fetch_add(1, std::memory_order_relaxed);
        if (!g_tick_inflight.insert(key).second)
            return def;
    }

    {
        std::lock_guard<std::mutex> lk(g_queue_mtx);
        if (g_stopping || g_queue.size() >= cfg.max_queue)
        {
            if (g_queue.size() >= cfg.max_queue)
                g_dropped_overflow.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> tlk(g_tick_mtx);
            g_tick_inflight.erase(key);
            return def;
        }
        WorkItem item;
        item.kind = TaskKind::EvalTickProposal;
        item.cache_key = key;
        item.ttl_ms = ttl_ms;
        item.tick_q = q;
        g_queue.push_back(std::move(item));
    }
    g_queue_cv.notify_one();
    return def;
#else
    (void)q;
    return def;
#endif
}

void EmitWorldEvent(Playerbot::AnimaHooks::WorldEventNotice const& ev)
{
#ifdef HODES_ANIMA_WITH_PYTHON
    if (!HasActiveHook(ev.event_name.c_str()))
        return;

    RuntimeConfig cfg;
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        if (!g_cfg.enabled || g_cfg.mode != "active" || !g_cfg.hook_world_events)
            return;
        bool const bypass_bot_filter = g_has_active_plans.load(std::memory_order_acquire) &&
            (ev.event_name == "life.resurrected" ||
             ev.event_name == "social.chat_received" ||
             ev.event_name == "group.member_joined" ||
             ev.event_name == "spell.cast" ||
             ev.event_name == "quest.completed" ||
             ev.event_name == "plan.llm_decision" || ev.event_name == "plan.control_result");
        if (!bypass_bot_filter && !IsBotAllowed(g_cfg, ev.bot_name))
            return;
        cfg = g_cfg;
    }

    {
        std::lock_guard<std::mutex> lk(g_queue_mtx);
        if (g_stopping || g_queue.size() >= cfg.max_queue)
        {
            if (g_queue.size() >= cfg.max_queue)
                g_dropped_overflow.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        WorkItem item;
        item.kind = TaskKind::DispatchWorldEvent;
        item.world_ev = ev;
        g_queue.push_back(std::move(item));
    }
    g_world_events.fetch_add(1, std::memory_order_relaxed);
    g_queue_cv.notify_one();
#else
    (void)ev;
#endif
}

void DrainPendingEffects(std::vector<PendingWorldEffect>& out_effects)
{
    out_effects.clear();
    std::lock_guard<std::mutex> lk(g_effects_mtx);
    while (!g_pending_effects.empty())
    {
        out_effects.push_back(std::move(g_pending_effects.front()));
        g_pending_effects.pop_front();
    }
}

void OnSessionLifecycle(uint64 bot_guid, uint32 account_id, bool is_pool_account, char const* bot_name, bool opened)
{
    if (opened)
        g_sessions_opened.fetch_add(1, std::memory_order_relaxed);
    else
    {
        g_sessions_closed.fetch_add(1, std::memory_order_relaxed);
        CancelPlan(bot_guid, "", true, "session_closed");
        {
            std::lock_guard<std::mutex> lk(g_effects_mtx);
            g_pending_effects.erase(std::remove_if(g_pending_effects.begin(), g_pending_effects.end(),
                [bot_guid](PendingWorldEffect const& effect) { return effect.bot_guid == bot_guid; }),
                g_pending_effects.end());
        }
        std::lock_guard<std::mutex> lk(g_policy_mtx);
        g_jump_policies.erase(bot_guid);
        g_jump_inflight.erase(bot_guid);
    }
    TC_LOG_DEBUG("playerbot.v2",
        "[HodesAnima][Session] {} bot={} guid={} account={} kind={}",
        opened ? "OPEN" : "CLOSE",
        bot_name ? bot_name : "?",
        bot_guid,
        account_id,
        is_pool_account ? "pool" : (account_id > 0 ? "human" : "unknown"));
}

void UpdatePlayerMeta(uint64 guid, std::string const& name, bool is_bot)
{
    if (guid == 0 || name.empty())
        return;
    std::unique_lock<std::shared_mutex> lk(g_meta_mtx);
    if (g_player_meta.size() > 16384)
        g_player_meta.clear();
    g_player_meta[guid] = CachedPlayerMeta{ name, is_bot };
}

void RemovePlayerMeta(uint64 guid)
{
    if (guid == 0)
        return;
    std::unique_lock<std::shared_mutex> lk(g_meta_mtx);
    g_player_meta.erase(guid);
}

void UpdateGroupHumanFlag(uint64 group_id, bool has_human)
{
    if (group_id == 0)
        return;
    std::unique_lock<std::shared_mutex> lk(g_meta_mtx);
    if (g_group_has_human.size() > 4096)
        g_group_has_human.clear();
    g_group_has_human[group_id] = has_human;
}

void RemoveGroupHumanFlag(uint64 group_id)
{
    if (group_id == 0)
        return;
    std::unique_lock<std::shared_mutex> lk(g_meta_mtx);
    g_group_has_human.erase(group_id);
}
#endif

} // namespace HodesAnima::Runtime
