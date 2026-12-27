#include "Runtime/AnimaPythonRuntime.h"

#include "Config.h"
#include "Log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <thread>

#ifdef HODES_ANIMA_WITH_PYTHON
#include <pybind11/embed.h>
#include <pybind11/stl.h>
namespace py = pybind11;
#endif

namespace HodesAnima::Runtime {

namespace {

std::mutex g_cfg_mtx;
bool g_cfg_enabled = false;
std::string g_cfg_mode = "observe";
std::string g_cfg_root = "/opt/hodes-anima/python";
std::string g_cfg_scripts_dir = "/opt/hodes-anima/python/scripts/behaviors";
uint32 g_cfg_max_queue = 256u;
uint32 g_cfg_eval_warn_ms = 20u;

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

#ifdef HODES_ANIMA_WITH_PYTHON

struct ControlResult
{
    bool ok = false;
    std::string summary;
};

struct WorkItem
{
    bool is_control = false;
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
    Playerbot::AnimaHooks::SocialObserveEvent social_ev;
#endif
    std::function<ControlResult(py::object&)> control_fn;
    std::promise<ControlResult>* promise = nullptr;
};

std::mutex g_queue_mtx;
std::condition_variable g_queue_cv;
std::deque<WorkItem> g_queue;
bool g_stopping = false;
std::thread g_worker;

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

ControlResult EnqueueControl(std::function<ControlResult(py::object&)> fn, uint32 timeout_ms = 3000u)
{
    if (!g_running.load(std::memory_order_acquire))
        return { false, "Python runtime is not running" };

    std::promise<ControlResult> prom;
    auto fut = prom.get_future();
    {
        std::lock_guard<std::mutex> lk(g_queue_mtx);
        if (g_stopping)
            return { false, "Python runtime is stopping" };
        WorkItem item;
        item.is_control = true;
        item.control_fn = std::move(fn);
        item.promise = &prom;
        g_queue.push_front(std::move(item));
    }
    g_queue_cv.notify_one();

    if (fut.wait_for(std::chrono::milliseconds(timeout_ms)) != std::future_status::ready)
        return { false, "Timed out waiting for Python runtime worker" };
    return fut.get();
}

void WorkerMain(std::string root, std::string scripts_dir, std::string mode, uint32 eval_warn_ms)
{
    try
    {
        py::scoped_interpreter guard{};
        {
            // Every py::object MUST be destroyed in this inner scope BEFORE guard exits.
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

                if (item.is_control)
                {
                    ControlResult res;
                    try
                    {
                        res = item.control_fn(host);
                        SyncStatsFromHost(host);
                    }
                    catch (std::exception const& e)
                    {
                        res = { false, e.what() };
                        SetLastError(e.what());
                    }
                    if (item.promise)
                        item.promise->set_value(std::move(res));
                    continue;
                }

#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
                auto const t0 = std::chrono::steady_clock::now();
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
                    payload["soul"] = py::none();
                    payload["channel"] = ev.channel;
                    payload["sender_name"] = ev.sender_name;
                    payload["text"] = ev.text;
                    payload["distance_yd"] = ev.distance_yd;
                    payload["from_is_bot"] = ev.from_is_bot;

                    py::dict res = host.attr("evaluate_social")(ev.hook_name, std::move(payload)).cast<py::dict>();
                    auto const dt_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0).count();
                    SyncStatsFromHost(host);

                    std::string const kind = res["kind"].cast<std::string>();
                    std::string const reason = res["reason"].cast<std::string>();
                    std::string const winner = res["winner_id"].cast<std::string>();
                    bool const fallback = res["fallback_to_native"].cast<bool>();
                    TC_LOG_DEBUG("playerbot.v2",
                        "[HodesAnima][Python][observe] hook={} bot={} sender={} -> kind={} reason={} winner={} fallback={} ({} ms)",
                        ev.hook_name, ev.bot_name, ev.sender_name, kind, reason, winner, fallback, dt_ms);
                    if (eval_warn_ms > 0 && dt_ms > int64(eval_warn_ms))
                    {
                        TC_LOG_WARN("playerbot.v2",
                            "[HodesAnima][Python] Slow evaluation on hook={} bot={} ({} ms > {} ms)",
                            ev.hook_name, ev.bot_name, dt_ms, eval_warn_ms);
                    }
                }
                catch (py::error_already_set const& e)
                {
                    g_errors.fetch_add(1, std::memory_order_relaxed);
                    SetLastError(e.what());
                    TC_LOG_ERROR("playerbot.v2", "[HodesAnima][Python] Observe error: {}", e.what());
                }
#endif
            }

            // Inner scope ends here, destroying all py::object / py::module_ / py::list
            // instances naturally BEFORE scoped_interpreter teardown.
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
    bool const enabled = sConfigMgr->GetBoolDefault("Playerbot.HodesAnima.Python.Enable", false);
    std::string const mode = sConfigMgr->GetStringDefault("Playerbot.HodesAnima.Python.Mode", "observe");
    std::string const root = sConfigMgr->GetStringDefault("Playerbot.HodesAnima.Python.Root", "/opt/hodes-anima/python");
    std::string const scripts_dir = sConfigMgr->GetStringDefault("Playerbot.HodesAnima.Python.ScriptsDir", "/opt/hodes-anima/python/scripts/behaviors");
    uint32 const max_queue = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Python.MaxQueue", 256), 16, 4096));
    uint32 const warn_ms = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Python.EvalTimeoutWarnMs", 20), 1, 5000));

    std::lock_guard<std::mutex> lk(g_cfg_mtx);
    g_cfg_enabled = enabled;
    g_cfg_mode = mode;
    g_cfg_root = root;
    g_cfg_scripts_dir = scripts_dir;
    g_cfg_max_queue = max_queue;
    g_cfg_eval_warn_ms = warn_ms;
}

void Start()
{
    ReloadConfig();
#ifdef HODES_ANIMA_WITH_PYTHON
    bool enabled = false;
    std::string mode, root, scripts_dir;
    uint32 warn_ms = 20u;
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        enabled = g_cfg_enabled;
        mode = g_cfg_mode;
        root = g_cfg_root;
        scripts_dir = g_cfg_scripts_dir;
        warn_ms = g_cfg_eval_warn_ms;
    }

    if (!enabled || mode == "off")
    {
        TC_LOG_INFO("server.loading", "[HodesAnima][Python] Disabled by config (Enable={}, Mode={})", enabled, mode);
        return;
    }
    if (g_worker.joinable())
        return;

    {
        std::lock_guard<std::mutex> lk(g_queue_mtx);
        g_stopping = false;
        g_queue.clear();
    }
    g_worker = std::thread(&WorkerMain, std::move(root), std::move(scripts_dir), std::move(mode), warn_ms);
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
        // Fulfill any pending control promises so callers never hang
        while (!g_queue.empty())
        {
            WorkItem item = std::move(g_queue.front());
            g_queue.pop_front();
            if (item.is_control && item.promise)
                item.promise->set_value({ false, "Shutting down" });
        }
    }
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
        st.enabled = g_cfg_enabled;
        st.mode = g_cfg_mode;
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
        scripts_dir = g_cfg_scripts_dir;
    }
    auto res = EnqueueControl([scripts_dir](py::object& host) -> ControlResult {
        py::dict r = host.attr("reload")(scripts_dir).cast<py::dict>();
        bool const ok = r["ok"].cast<bool>();
        uint64 const gen = r["generation"].cast<uint64>();
        uint64 const scripts = r["scripts"].cast<uint64>();
        uint64 const handlers = r["handlers"].cast<uint64>();
        std::string const err = r["error"].cast<std::string>();
        if (ok)
            return { true, "Reload OK: generation=" + std::to_string(gen) + " scripts=" + std::to_string(scripts) + " handlers=" + std::to_string(handlers) };
        return { false, "Reload FAILED (kept generation=" + std::to_string(gen) + "): " + err };
    });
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
    });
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
    });
    out_summary = std::move(res.summary);
    return res.ok;
#else
    out_summary = "Built without BUILD_HODES_ANIMA_PYTHON";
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
        max_queue = g_cfg_max_queue;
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
        item.is_control = false;
        item.social_ev = ev;
        g_queue.push_back(std::move(item));
    }
    g_queue_cv.notify_one();
#else
    (void)ev;
#endif
}

void OnSessionLifecycle(uint64 bot_guid, uint32 account_id, bool is_pool_account, char const* bot_name, bool opened)
{
    if (opened)
        g_sessions_opened.fetch_add(1, std::memory_order_relaxed);
    else
        g_sessions_closed.fetch_add(1, std::memory_order_relaxed);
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
