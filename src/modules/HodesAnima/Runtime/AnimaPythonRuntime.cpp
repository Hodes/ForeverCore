#include "Runtime/AnimaPythonRuntime.h"
#include "State/SoulCache.h"
#include "Transport/GrpcClient.h"

#include "Config.h"
#include "Log.h"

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
    uint32 max_queue = 256u;
    uint32 eval_warn_ms = 20u;
    uint32 proposal_ttl_ms = 2000u;
    uint32 policy_ttl_ms = 60000u;
    uint32 chat_sync_timeout_ms = 15u;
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
std::atomic<bool> g_startup_probe_ok{ false };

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
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
    Playerbot::AnimaHooks::SocialObserveEvent social_ev;
    Playerbot::AnimaHooks::CombatRuleQuery combat_q;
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
#endif

void InvalidateAllCaches()
{
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
    {
        std::lock_guard<std::mutex> lk(g_proposal_mtx);
        g_proposals.clear();
        g_proposal_inflight.clear();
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

            try
            {
                py::dict probe = host.attr("run_fixture_probe")().cast<py::dict>();
                bool const probe_ok = probe["ok"].cast<bool>();
                g_startup_probe_ok.store(probe_ok, std::memory_order_release);
                SyncStatsFromHost(host);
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
                if (item.kind == TaskKind::EvalCombatProposal)
                {
                    try
                    {
                        auto const& q = item.combat_q;
                        py::dict bot;
                        bot["guid"] = q.bot_guid;
                        bot["name"] = q.bot_name;
                        bot["bot_class"] = q.bot_class;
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
    next.max_queue = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Python.MaxQueue", 256), 16, 4096));
    next.eval_warn_ms = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Python.EvalTimeoutWarnMs", 20), 1, 5000));
    next.proposal_ttl_ms = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Python.ProposalTtlMs", 2000), 250, 10000));
    next.policy_ttl_ms = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Python.PolicyTtlMs", 60000), 5000, 300000));
    next.chat_sync_timeout_ms = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Python.ChatSyncTimeoutMs", 15), 5, 100));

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

void OnSessionLifecycle(uint64 bot_guid, uint32 account_id, bool is_pool_account, char const* bot_name, bool opened)
{
    if (opened)
        g_sessions_opened.fetch_add(1, std::memory_order_relaxed);
    else
    {
        g_sessions_closed.fetch_add(1, std::memory_order_relaxed);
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
#endif

} // namespace HodesAnima::Runtime
