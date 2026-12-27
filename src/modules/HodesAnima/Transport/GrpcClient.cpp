#include "Transport/GrpcClient.h"
#include "Transport/GrpcBridgeABI.h"
#include "State/SoulCache.h"

#include "Config.h"
#include "Log.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>

#ifdef HODES_ANIMA_WITH_GRPC
#include <dlfcn.h>
#endif

#ifndef HODES_ANIMA_PROTO_SHA256
#define HODES_ANIMA_PROTO_SHA256 "unknown"
#endif

namespace HodesAnima::Transport {

namespace {

struct TransportConfig
{
    bool enabled = false;
    bool observe_only = true;
    std::string socket = "unix:///run/hodes-anima/anima.sock";
    std::string server_adapter = "forevercore";
    uint32 realm_id = 1u;
    uint32 max_queue = 256u;
    uint32 reconnect_min_ms = 1000u;
    uint32 reconnect_max_ms = 15000u;
    uint32 heartbeat_interval_ms = 15000u;
};

std::mutex g_cfg_mtx;
TransportConfig g_cfg;

void CopyCString(char* dst, size_t dst_size, std::string const& src)
{
    if (!dst || dst_size == 0)
        return;
    size_t const n = std::min(dst_size - 1, src.size());
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

HodesGrpcConfigC ToCConfig(TransportConfig const& cfg)
{
    HodesGrpcConfigC c;
    std::memset(&c, 0, sizeof(c));
    c.observe_only = cfg.observe_only ? 1 : 0;
    c.realm_id = cfg.realm_id;
    c.max_queue = cfg.max_queue;
    c.reconnect_min_ms = cfg.reconnect_min_ms;
    c.reconnect_max_ms = cfg.reconnect_max_ms;
    c.heartbeat_interval_ms = cfg.heartbeat_interval_ms;
    CopyCString(c.socket_target, sizeof(c.socket_target), cfg.socket);
    CopyCString(c.server_adapter, sizeof(c.server_adapter), cfg.server_adapter);
    CopyCString(c.contract_sha256, sizeof(c.contract_sha256), HODES_ANIMA_PROTO_SHA256);
    return c;
}

#ifdef HODES_ANIMA_WITH_GRPC

using FnStart = void (*)(HodesGrpcConfigC const*, HodesGrpcLogFn, HodesGrpcSnapshotFn, HodesGrpcConnectedFn);
using FnShutdown = void (*)();
using FnIsConnected = int32_t (*)();
using FnGetStats = void (*)(HodesGrpcStatsC*);
using FnNotifySession = void (*)(uint64_t, uint32_t, int32_t, char const*, char const*, int32_t);
using FnProbeSnapshot = int32_t (*)(HodesGrpcConfigC const*, uint64_t, char const*, char*, uint32_t);

struct PluginApi
{
    void* handle = nullptr;
    FnStart start = nullptr;
    FnShutdown shutdown = nullptr;
    FnIsConnected is_connected = nullptr;
    FnGetStats get_stats = nullptr;
    FnNotifySession notify_session = nullptr;
    FnProbeSnapshot probe_snapshot = nullptr;
    bool loaded = false;
    bool load_attempted = false;
    std::string load_error;
};

std::mutex g_api_mtx;
PluginApi g_api;

void LogBridgeCallback(int32_t level, char const* msg)
{
    if (!msg)
        return;
    if (level >= 2)
        TC_LOG_ERROR("server.loading", "{}", msg);
    else if (level == 1)
        TC_LOG_WARN("server.loading", "{}", msg);
    else
        TC_LOG_INFO("server.loading", "{}", msg);
}

void SnapshotBridgeCallback(HodesSoulSnapshotC const* c)
{
    if (!c)
        return;
    State::SoulSnapshotData snap;
    snap.server_adapter = c->server_adapter;
    snap.realm_id = c->realm_id;
    snap.character_guid = c->character_guid;
    snap.session_id = c->session_id;
    snap.soul_id = c->soul_id;
    snap.archetype = c->archetype;
    snap.sociability = c->sociability;
    snap.helpfulness = c->helpfulness;
    snap.patience = c->patience;
    snap.humor = c->humor;
    snap.curiosity = c->curiosity;
    snap.revision = c->revision;
    snap.binding_revision = c->binding_revision;
    snap.ttl_ms = c->ttl_ms;
    snap.party_mode = c->party_mode;
    snap.current_activity = c->current_activity;
    snap.relationships.reserve(c->relationships_count);
    for (uint32_t i = 0; i < c->relationships_count && i < HODES_GRPC_MAX_RELATIONS; ++i)
    {
        State::SoulRelationshipData r;
        r.player_name = c->relationships[i].player_name;
        r.affinity_score = c->relationships[i].affinity_score;
        r.familiarity = c->relationships[i].familiarity;
        r.interactions_count = c->relationships[i].interactions_count;
        snap.relationships.push_back(std::move(r));
    }
    snap.goals.reserve(c->goals_count);
    for (uint32_t i = 0; i < c->goals_count && i < HODES_GRPC_MAX_GOALS; ++i)
    {
        State::SoulGoalData g;
        g.goal_type = c->goals[i].goal_type;
        g.title = c->goals[i].title;
        g.target_place = c->goals[i].target_place;
        g.status = c->goals[i].status;
        snap.goals.push_back(std::move(g));
    }
    State::SoulCache::Upsert(snap);
}

void ConnectedBridgeCallback()
{
    if (!g_api.loaded || !g_api.notify_session)
        return;
    // Reconcile active sessions after gRPC reconnect so SoulCache stays fresh.
    auto const sessions = State::SoulCache::ListActiveSessions();
    for (auto const& s : sessions)
        g_api.notify_session(s.character_guid, s.account_id, s.is_pool_account ? 1 : 0,
                             s.bot_name.c_str(), s.session_id.c_str(), 1);
}

bool EnsurePluginLoaded()
{
    std::lock_guard<std::mutex> lk(g_api_mtx);
    if (g_api.loaded)
        return true;
    if (g_api.load_attempted)
        return false;
    g_api.load_attempted = true;

    void* h = dlopen("libhodes_anima_grpc.so", RTLD_NOW | RTLD_LOCAL);
    if (!h)
        h = dlopen("/opt/forever/lib/libhodes_anima_grpc.so", RTLD_NOW | RTLD_LOCAL);
    if (!h)
    {
        char const* err = dlerror();
        g_api.load_error = err ? err : "dlopen(libhodes_anima_grpc.so) failed";
        TC_LOG_WARN("server.loading", "[HodesAnima][gRPC] Plugin load failed (degrading cleanly): {}", g_api.load_error);
        return false;
    }

    auto sym = [h](char const* name) -> void* { return dlsym(h, name); };
    g_api.handle = h;
    g_api.start = reinterpret_cast<FnStart>(sym("hodes_grpc_start"));
    g_api.shutdown = reinterpret_cast<FnShutdown>(sym("hodes_grpc_shutdown"));
    g_api.is_connected = reinterpret_cast<FnIsConnected>(sym("hodes_grpc_is_connected"));
    g_api.get_stats = reinterpret_cast<FnGetStats>(sym("hodes_grpc_get_stats"));
    g_api.notify_session = reinterpret_cast<FnNotifySession>(sym("hodes_grpc_notify_session"));
    g_api.probe_snapshot = reinterpret_cast<FnProbeSnapshot>(sym("hodes_grpc_probe_snapshot"));

    if (!g_api.start || !g_api.shutdown || !g_api.is_connected ||
        !g_api.get_stats || !g_api.notify_session || !g_api.probe_snapshot)
    {
        g_api.load_error = "missing exported symbol(s) in libhodes_anima_grpc.so";
        TC_LOG_WARN("server.loading", "[HodesAnima][gRPC] {}", g_api.load_error);
        return false;
    }

    g_api.loaded = true;
    return true;
}

#endif // HODES_ANIMA_WITH_GRPC

} // namespace

void ReloadConfig()
{
    TransportConfig next;
    next.enabled = sConfigMgr->GetBoolDefault("Playerbot.HodesAnima.Grpc.Enable", false);
    next.observe_only = sConfigMgr->GetBoolDefault("Playerbot.HodesAnima.Grpc.ObserveOnly", true);
    next.socket = sConfigMgr->GetStringDefault("Playerbot.HodesAnima.Grpc.Socket", "unix:///run/hodes-anima/anima.sock");
    next.server_adapter = sConfigMgr->GetStringDefault("Playerbot.HodesAnima.Grpc.ServerAdapter", "forevercore");
    next.realm_id = uint32(std::max<int32>(1, sConfigMgr->GetIntDefault("RealmID", 1)));
    next.max_queue = uint32(std::clamp<int32>(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Grpc.MaxQueue", 256), 16, 4096));
    next.reconnect_min_ms = uint32(std::clamp<int32>(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Grpc.ReconnectMinMs", 1000), 200, 30000));
    next.reconnect_max_ms = uint32(std::clamp<int32>(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Grpc.ReconnectMaxMs", 15000), 1000, 60000));
    next.heartbeat_interval_ms = uint32(std::clamp<int32>(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Grpc.HeartbeatIntervalMs", 15000), 1000, 120000));

    std::lock_guard<std::mutex> lk(g_cfg_mtx);
    g_cfg = std::move(next);
}

void Start()
{
#ifdef HODES_ANIMA_WITH_GRPC
    ReloadConfig();
    TransportConfig cfg;
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        cfg = g_cfg;
    }
    if (!cfg.enabled)
    {
        TC_LOG_INFO("server.loading", "[HodesAnima][gRPC] Disabled by config (Playerbot.HodesAnima.Grpc.Enable=0)");
        return;
    }
    if (!EnsurePluginLoaded())
        return;
    HodesGrpcConfigC const c_cfg = ToCConfig(cfg);
    g_api.start(&c_cfg, &LogBridgeCallback, &SnapshotBridgeCallback, &ConnectedBridgeCallback);
#endif
}

void Shutdown()
{
#ifdef HODES_ANIMA_WITH_GRPC
    // Stop worker thread and cancel streams cleanly; intentionally avoid dlclose() on libgrpc++.
    std::lock_guard<std::mutex> lk(g_api_mtx);
    if (g_api.loaded && g_api.shutdown)
        g_api.shutdown();
#endif
}

bool IsConnected()
{
#ifdef HODES_ANIMA_WITH_GRPC
    if (!g_api.loaded || !g_api.is_connected)
        return false;
    return g_api.is_connected() != 0;
#else
    return false;
#endif
}

GrpcStats GetStats()
{
    GrpcStats st;
#ifdef HODES_ANIMA_WITH_GRPC
    st.compiled_with_grpc = true;
#else
    st.compiled_with_grpc = false;
#endif
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        st.enabled = g_cfg.enabled;
        st.observe_only = g_cfg.observe_only;
        st.target = g_cfg.socket;
    }
#ifdef HODES_ANIMA_WITH_GRPC
    if (g_api.loaded && g_api.get_stats)
    {
        HodesGrpcStatsC c;
        g_api.get_stats(&c);
        st.connected = (c.connected != 0);
        st.observe_only = (c.observe_only != 0);
        st.protocol_major = c.protocol_major;
        st.protocol_minor = c.protocol_minor;
        st.reconnects = c.reconnects;
        st.envelopes_sent = c.envelopes_sent;
        st.envelopes_received = c.envelopes_received;
        st.acks_received = c.acks_received;
        st.heartbeats_ok = c.heartbeats_ok;
        st.dropped_overflow = c.dropped_overflow;
        st.errors = c.errors;
        st.service_instance_id = c.service_instance_id;
        st.last_error = c.last_error;
    }
    else if (!g_api.load_error.empty())
    {
        st.last_error = g_api.load_error;
    }
#endif
    return st;
}

void NotifySessionLifecycle(uint64 bot_guid, uint32 account_id, bool is_pool_account,
                            char const* bot_name, bool opened)
{
    std::string adapter;
    uint32 realm_id = 1u;
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        adapter = g_cfg.server_adapter;
        realm_id = g_cfg.realm_id;
    }

    std::string sid;
    if (opened)
        sid = State::SoulCache::OpenSession(adapter, realm_id, bot_guid, account_id, is_pool_account, bot_name ? bot_name : "");
    else
        sid = State::SoulCache::CloseSession(adapter, realm_id, bot_guid);

#ifdef HODES_ANIMA_WITH_GRPC
    if (!g_api.loaded || !g_api.notify_session)
        return;
    g_api.notify_session(bot_guid, account_id, is_pool_account ? 1 : 0, bot_name, sid.c_str(), opened ? 1 : 0);
#else
    (void)sid;
#endif
}

std::string GetServerAdapter()
{
    std::lock_guard<std::mutex> lk(g_cfg_mtx);
    return g_cfg.server_adapter;
}

uint32 GetRealmId()
{
    std::lock_guard<std::mutex> lk(g_cfg_mtx);
    return g_cfg.realm_id;
}

bool SendProbeSnapshot(uint64 bot_guid, std::string const& bot_name, std::string& out_summary)
{
#ifdef HODES_ANIMA_WITH_GRPC
    if (!EnsurePluginLoaded())
    {
        out_summary = "gRPC plugin unavailable: " + g_api.load_error;
        return false;
    }
    TransportConfig cfg;
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        cfg = g_cfg;
    }
    HodesGrpcConfigC const c_cfg = ToCConfig(cfg);
    char buf[512]{};
    int32_t const ok = g_api.probe_snapshot(&c_cfg, bot_guid, bot_name.c_str(), buf, uint32_t(sizeof(buf)));
    out_summary = buf;
    return ok != 0;
#else
    (void)bot_guid; (void)bot_name;
    out_summary = "Built without BUILD_HODES_ANIMA_GRPC";
    return false;
#endif
}

} // namespace HodesAnima::Transport
