#include "Transport/GrpcBridgeABI.h"
#include "anima.grpc.pb.h"

#include <grpcpp/grpcpp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>

#ifdef _WIN32
#define HODES_API extern "C" __declspec(dllexport)
#else
#define HODES_API extern "C" __attribute__((visibility("default")))
#endif

namespace {

constexpr uint32_t kProtocolMajor = 1u;
constexpr uint32_t kProtocolMinor = 3u;

struct PluginConfig
{
    bool observe_only = true;
    uint32_t realm_id = 1u;
    uint32_t max_queue = 256u;
    uint32_t reconnect_min_ms = 1000u;
    uint32_t reconnect_max_ms = 15000u;
    uint32_t heartbeat_interval_ms = 15000u;
    std::string socket_target = "unix:///run/hodes-anima/anima.sock";
    std::string server_adapter = "forevercore";
    std::string contract_sha256 = "unknown";
};

std::mutex g_cfg_mtx;
PluginConfig g_cfg;
HodesGrpcLogFn g_log_fn = nullptr;
HodesGrpcSnapshotFn g_snap_fn = nullptr;
HodesGrpcConnectedFn g_connected_fn = nullptr;
HodesGrpcReplyFn g_reply_fn = nullptr;
HodesGrpcDomainEventFn g_domain_event_fn = nullptr;
HodesGrpcLlmReplyFn g_llm_reply_fn = nullptr;
HodesGrpcBotPlanFn g_bot_plan_fn = nullptr;
HodesGrpcPlanCancelFn g_plan_cancel_fn = nullptr;

std::atomic<bool> g_connected{ false };
std::atomic<bool> g_server_observe_only{ true };
std::atomic<bool> g_started{ false };
std::atomic<bool> g_stop{ false };
std::atomic<uint64_t> g_reconnects{ 0 };
std::atomic<uint64_t> g_sent{ 0 };
std::atomic<uint64_t> g_received{ 0 };
std::atomic<uint64_t> g_acks{ 0 };
std::atomic<uint64_t> g_heartbeats_ok{ 0 };
std::atomic<uint64_t> g_dropped{ 0 };
std::atomic<uint64_t> g_errors{ 0 };
std::atomic<uint64_t> g_seq{ 0 };

std::mutex g_meta_mtx;
std::string g_service_instance_id;
std::string g_last_error;

std::mutex g_queue_mtx;
std::condition_variable g_queue_cv;
std::deque<hodes::anima::v1::WorldEnvelope> g_outbox;
std::thread g_worker;

std::mutex g_ctx_mtx;
grpc::ClientContext* g_active_ctx = nullptr;

void CopyStr(char* dst, size_t dst_size, std::string const& src)
{
    if (!dst || dst_size == 0)
        return;
    size_t const n = std::min(dst_size - 1, src.size());
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

void EmitLog(int32_t level, std::string const& msg)
{
    if (g_log_fn)
        g_log_fn(level, msg.c_str());
}

void SetLastError(std::string const& err)
{
    std::lock_guard<std::mutex> lk(g_meta_mtx);
    g_last_error = err;
}

int64_t NowUnixMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string MakeInstanceId()
{
    static std::string const id = [] {
        std::random_device rd;
        std::mt19937_64 gen(rd());
        std::ostringstream oss;
        oss << "ws-" << std::hex << gen();
        return oss.str();
    }();
    return id;
}

std::string NextMessageId()
{
    uint64_t const seq = g_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    return MakeInstanceId() + "-" + std::to_string(seq);
}

PluginConfig FromC(HodesGrpcConfigC const* c)
{
    PluginConfig cfg;
    if (!c)
        return cfg;
    cfg.observe_only = (c->observe_only != 0);
    cfg.realm_id = c->realm_id ? c->realm_id : 1u;
    cfg.max_queue = std::clamp<uint32_t>(c->max_queue ? c->max_queue : 256u, 16u, 4096u);
    cfg.reconnect_min_ms = std::clamp<uint32_t>(c->reconnect_min_ms ? c->reconnect_min_ms : 1000u, 200u, 30000u);
    cfg.reconnect_max_ms = std::clamp<uint32_t>(c->reconnect_max_ms ? c->reconnect_max_ms : 15000u, 1000u, 60000u);
    cfg.heartbeat_interval_ms = std::clamp<uint32_t>(c->heartbeat_interval_ms ? c->heartbeat_interval_ms : 15000u, 1000u, 120000u);
    if (c->socket_target[0] != '\0')
        cfg.socket_target = c->socket_target;
    if (c->server_adapter[0] != '\0')
        cfg.server_adapter = c->server_adapter;
    if (c->contract_sha256[0] != '\0')
        cfg.contract_sha256 = c->contract_sha256;
    return cfg;
}

void RunWorker()
{
    std::random_device rd;
    std::mt19937 rng(rd());
    uint32_t backoff_ms = 1000u;

    while (!g_stop.load(std::memory_order_acquire))
    {
        PluginConfig cfg;
        {
            std::lock_guard<std::mutex> lk(g_cfg_mtx);
            cfg = g_cfg;
        }
        backoff_ms = std::clamp(backoff_ms, cfg.reconnect_min_ms, cfg.reconnect_max_ms);

        auto channel = grpc::CreateChannel(cfg.socket_target, grpc::InsecureChannelCredentials());
        auto stub = hodes::anima::v1::AnimaGateway::NewStub(channel);

        grpc::ClientContext ctx;
        {
            std::lock_guard<std::mutex> lk(g_ctx_mtx);
            g_active_ctx = &ctx;
        }

        auto stream = stub->Connect(&ctx);
        if (!stream)
        {
            {
                std::lock_guard<std::mutex> lk(g_ctx_mtx);
                g_active_ctx = nullptr;
            }
            g_errors.fetch_add(1, std::memory_order_relaxed);
            SetLastError("Failed to open gRPC Connect stream");
        }
        else
        {
            hodes::anima::v1::WorldEnvelope hello_env;
            auto* hdr = hello_env.mutable_header();
            hdr->set_protocol_major(kProtocolMajor);
            hdr->set_protocol_minor(kProtocolMinor);
            hdr->set_instance_id(MakeInstanceId());
            hdr->set_message_id(NextMessageId());
            hdr->set_sent_at_unix_ms(NowUnixMs());

            auto* hello = hello_env.mutable_hello();
            hello->set_protocol_major(kProtocolMajor);
            hello->set_protocol_minor(kProtocolMinor);
            hello->set_server_adapter(cfg.server_adapter);
            hello->set_realm_id(cfg.realm_id);
            hello->set_instance_id(MakeInstanceId());
            hello->set_contract_sha256(cfg.contract_sha256);
            hello->set_observe_only(cfg.observe_only);
            hello->add_capabilities("session_lifecycle");
            hello->add_capabilities("soul_snapshot_v1");

            bool handshake_ok = false;
            uint32_t hb_interval_ms = cfg.heartbeat_interval_ms;

            if (stream->Write(hello_env))
            {
                g_sent.fetch_add(1, std::memory_order_relaxed);
                hodes::anima::v1::ServiceEnvelope reply;
                if (stream->Read(&reply))
                {
                    g_received.fetch_add(1, std::memory_order_relaxed);
                    if (reply.has_welcome() && reply.welcome().accepted())
                    {
                        handshake_ok = true;
                        if (reply.welcome().heartbeat_interval_ms() >= 1000u)
                            hb_interval_ms = reply.welcome().heartbeat_interval_ms();
                        {
                            std::lock_guard<std::mutex> lk(g_meta_mtx);
                            g_service_instance_id = reply.welcome().service_instance_id();
                            g_last_error.clear();
                        }
                        g_server_observe_only.store(reply.welcome().observe_only(), std::memory_order_release);
                        g_connected.store(true, std::memory_order_release);
                        backoff_ms = cfg.reconnect_min_ms;
                        std::ostringstream oss;
                        oss << "[HodesAnima][gRPC] Connected to " << cfg.socket_target
                            << " (welcome accepted, service=" << reply.welcome().service_instance_id()
                            << ", observe_only=" << (reply.welcome().observe_only() ? 1 : 0)
                            << ", proto=v" << reply.welcome().protocol_major()
                            << "." << reply.welcome().protocol_minor() << ")";
                        EmitLog(0, oss.str());
                        if (g_connected_fn)
                            g_connected_fn();
                    }
                    else
                    {
                        std::string const reason = reply.has_welcome()
                            ? reply.welcome().reject_reason()
                            : "unexpected first frame (expected Welcome)";
                        g_errors.fetch_add(1, std::memory_order_relaxed);
                        SetLastError("Handshake rejected: " + reason);
                        EmitLog(1, "[HodesAnima][gRPC] Handshake rejected: " + reason);
                    }
                }
                else
                {
                    SetLastError("Stream closed before Welcome");
                }
            }
            else
            {
                SetLastError("Failed to send Hello (bridge offline?)");
            }

            if (handshake_ok)
            {
                std::atomic<bool> reader_done{ false };
                std::thread reader([&stream, &reader_done]() {
                    hodes::anima::v1::ServiceEnvelope env;
                    while (stream->Read(&env))
                    {
                        g_received.fetch_add(1, std::memory_order_relaxed);
                        if (env.has_ack())
                            g_acks.fetch_add(1, std::memory_order_relaxed);
                        else if (env.has_heartbeat())
                            g_heartbeats_ok.fetch_add(1, std::memory_order_relaxed);
                        else if (env.has_soul_snapshot() && g_snap_fn)
                        {
                            auto const& ss = env.soul_snapshot();
                            HodesSoulSnapshotC c_snap{};
                            CopyStr(c_snap.server_adapter, sizeof(c_snap.server_adapter), ss.identity().server_adapter());
                            c_snap.realm_id = ss.identity().realm_id();
                            c_snap.character_guid = ss.identity().character_guid();
                            CopyStr(c_snap.session_id, sizeof(c_snap.session_id), ss.identity().session_id());
                            CopyStr(c_snap.soul_id, sizeof(c_snap.soul_id), ss.soul_id());
                            CopyStr(c_snap.archetype, sizeof(c_snap.archetype), ss.archetype());
                            c_snap.sociability = ss.sociability();
                            c_snap.helpfulness = ss.helpfulness();
                            c_snap.patience = ss.patience();
                            c_snap.humor = ss.humor();
                            c_snap.curiosity = ss.curiosity();
                            c_snap.revision = ss.revision();
                            c_snap.binding_revision = ss.binding_revision();
                            c_snap.ttl_ms = ss.ttl_ms();
                            CopyStr(c_snap.party_mode, sizeof(c_snap.party_mode), ss.party_mode());
                            CopyStr(c_snap.current_activity, sizeof(c_snap.current_activity), ss.current_activity());
                            uint32_t const nrel = std::min<uint32_t>(uint32_t(ss.relationships_size()), HODES_GRPC_MAX_RELATIONS);
                            c_snap.relationships_count = nrel;
                            for (uint32_t i = 0; i < nrel; ++i)
                            {
                                auto const& r = ss.relationships(int(i));
                                CopyStr(c_snap.relationships[i].player_name, sizeof(c_snap.relationships[i].player_name), r.player_name());
                                c_snap.relationships[i].affinity_score = r.affinity_score();
                                CopyStr(c_snap.relationships[i].familiarity, sizeof(c_snap.relationships[i].familiarity), r.familiarity());
                                c_snap.relationships[i].interactions_count = r.interactions_count();
                            }
                            uint32_t const ngoal = std::min<uint32_t>(uint32_t(ss.goals_size()), HODES_GRPC_MAX_GOALS);
                            c_snap.goals_count = ngoal;
                            for (uint32_t i = 0; i < ngoal; ++i)
                            {
                                auto const& g = ss.goals(int(i));
                                CopyStr(c_snap.goals[i].goal_type, sizeof(c_snap.goals[i].goal_type), g.goal_type());
                                CopyStr(c_snap.goals[i].title, sizeof(c_snap.goals[i].title), g.title());
                                CopyStr(c_snap.goals[i].target_place, sizeof(c_snap.goals[i].target_place), g.target_place());
                                CopyStr(c_snap.goals[i].status, sizeof(c_snap.goals[i].status), g.status());
                            }
                            uint32_t const nmem = std::min<uint32_t>(uint32_t(ss.recent_memories_size()), HODES_GRPC_MAX_MEMORIES);
                            c_snap.recent_memories_count = nmem;
                            for (uint32_t i = 0; i < nmem; ++i)
                            {
                                auto const& m = ss.recent_memories(int(i));
                                CopyStr(c_snap.recent_memories[i].summary, sizeof(c_snap.recent_memories[i].summary), m.summary());
                                CopyStr(c_snap.recent_memories[i].player_name, sizeof(c_snap.recent_memories[i].player_name), m.player_name());
                                c_snap.recent_memories[i].importance = m.importance();
                                CopyStr(c_snap.recent_memories[i].tier, sizeof(c_snap.recent_memories[i].tier), m.tier());
                            }
                            g_snap_fn(&c_snap);
                        }
                        else if (env.has_bridge_reply() && g_reply_fn)
                            g_reply_fn(env.bridge_reply().reply_to(), env.bridge_reply().payload_json().c_str());
                        else if (env.has_domain_event() && g_domain_event_fn)
                        {
                            auto const& de = env.domain_event();
                            g_domain_event_fn(de.character_guid(), de.event_name().c_str(), de.payload_json().c_str());
                        }
                        else if (env.has_llm_decision_reply() && g_llm_reply_fn)
                        {
                            auto const& lr = env.llm_decision_reply();
                            g_llm_reply_fn(lr.request_id().c_str(), lr.character_guid(), lr.reply_event().c_str(),
                                           lr.choice().c_str(), lr.reasoning().c_str(), lr.say().c_str(),
                                           lr.ok() ? 1 : 0, lr.error().c_str(), lr.context_json().c_str());
                        }
                        else if (env.has_bot_plan() && g_bot_plan_fn)
                        {
                            auto const& bp = env.bot_plan();
                            HodesBotPlanC c_plan{};
                            CopyStr(c_plan.plan_id, sizeof(c_plan.plan_id), bp.plan_id());
                            c_plan.character_guid = bp.character_guid();
                            CopyStr(c_plan.bot_name, sizeof(c_plan.bot_name), bp.bot_name());
                            CopyStr(c_plan.caller_name, sizeof(c_plan.caller_name), bp.caller_name());
                            CopyStr(c_plan.caller_role, sizeof(c_plan.caller_role), bp.caller_role());
                            CopyStr(c_plan.channel, sizeof(c_plan.channel), bp.channel());
                            CopyStr(c_plan.summary, sizeof(c_plan.summary), bp.summary());
                            CopyStr(c_plan.queue_mode, sizeof(c_plan.queue_mode), bp.queue_mode());
                            c_plan.depends_on_prev = bp.depends_on_prev() ? 1 : 0;
                            c_plan.queue_ttl_s = bp.queue_ttl_s();
                            c_plan.combat_pause_timeout_s = bp.combat_pause_timeout_s();
                            c_plan.report_on_fail = bp.report_on_fail() ? 1 : 0;
                            c_plan.report_on_timeout = bp.report_on_timeout() ? 1 : 0;
                            c_plan.reaction_jitter_ms = bp.reaction_jitter_ms();
                            c_plan.plan_json = bp.plan_json().c_str();
                            c_plan.session_id = env.header().identity().session_id().c_str();
                            g_bot_plan_fn(&c_plan);
                        }
                        else if (env.has_plan_cancel() && g_plan_cancel_fn)
                        {
                            auto const& pc = env.plan_cancel();
                            g_plan_cancel_fn(pc.character_guid(), pc.plan_id().c_str(),
                                             pc.cancel_queue() ? 1 : 0, pc.reason().c_str());
                        }
                        else if (env.has_error())
                        {
                            g_errors.fetch_add(1, std::memory_order_relaxed);
                            SetLastError(env.error().message());
                        }
                    }
                    reader_done.store(true, std::memory_order_release);
                    g_queue_cv.notify_all();
                });

                auto next_hb = std::chrono::steady_clock::now() + std::chrono::milliseconds(hb_interval_ms);
                while (!g_stop.load(std::memory_order_acquire) && !reader_done.load(std::memory_order_acquire))
                {
                    hodes::anima::v1::WorldEnvelope item;
                    bool has_item = false;
                    {
                        std::unique_lock<std::mutex> lk(g_queue_mtx);
                        g_queue_cv.wait_until(lk, next_hb, [&] {
                            return g_stop.load(std::memory_order_acquire) ||
                                   reader_done.load(std::memory_order_acquire) ||
                                   !g_outbox.empty();
                        });
                        if (!g_outbox.empty())
                        {
                            item = std::move(g_outbox.front());
                            g_outbox.pop_front();
                            has_item = true;
                        }
                    }

                    if (g_stop.load(std::memory_order_acquire) || reader_done.load(std::memory_order_acquire))
                        break;

                    if (!has_item && std::chrono::steady_clock::now() >= next_hb)
                    {
                        auto* h = item.mutable_header();
                        h->set_protocol_major(kProtocolMajor);
                        h->set_protocol_minor(kProtocolMinor);
                        h->set_instance_id(MakeInstanceId());
                        h->set_message_id(NextMessageId());
                        h->set_sent_at_unix_ms(NowUnixMs());
                        auto* hb = item.mutable_heartbeat();
                        hb->set_sent_at_unix_ms(NowUnixMs());
                        hb->set_active_sessions(0);
                        hb->set_queue_depth(0);
                        has_item = true;
                        next_hb = std::chrono::steady_clock::now() + std::chrono::milliseconds(hb_interval_ms);
                    }

                    if (has_item)
                    {
                        if (!stream->Write(item))
                            break;
                        g_sent.fetch_add(1, std::memory_order_relaxed);
                    }
                }

                stream->WritesDone();
                if (g_stop.load(std::memory_order_acquire))
                    ctx.TryCancel();
                if (reader.joinable())
                    reader.join();
                (void)stream->Finish();
                g_connected.store(false, std::memory_order_release);
                if (!g_stop.load(std::memory_order_acquire))
                    EmitLog(1, "[HodesAnima][gRPC] Disconnected from " + cfg.socket_target + "; will reconnect");
            }
            else
            {
                ctx.TryCancel();
                (void)stream->Finish();
            }

            {
                std::lock_guard<std::mutex> lk(g_ctx_mtx);
                g_active_ctx = nullptr;
            }
        }

        if (g_stop.load(std::memory_order_acquire))
            break;

        g_reconnects.fetch_add(1, std::memory_order_relaxed);
        std::uniform_int_distribution<uint32_t> jitter_dist(0u, std::max<uint32_t>(1u, backoff_ms / 4u));
        uint32_t const sleep_ms = std::min(cfg.reconnect_max_ms, backoff_ms + jitter_dist(rng));
        {
            std::unique_lock<std::mutex> lk(g_queue_mtx);
            g_queue_cv.wait_for(lk, std::chrono::milliseconds(sleep_ms), [&] {
                return g_stop.load(std::memory_order_acquire);
            });
        }
        backoff_ms = std::min(cfg.reconnect_max_ms, backoff_ms * 2u);
    }

    g_connected.store(false, std::memory_order_release);
}

} // namespace

HODES_API void hodes_grpc_start(HodesGrpcConfigC const* cfg, HodesGrpcLogFn log_fn,
                                HodesGrpcSnapshotFn snap_fn, HodesGrpcConnectedFn connected_fn,
                                HodesGrpcReplyFn reply_fn)
{
    try
    {
        g_log_fn = log_fn;
        g_snap_fn = snap_fn;
        g_connected_fn = connected_fn;
        g_reply_fn = reply_fn;
        {
            std::lock_guard<std::mutex> lk(g_cfg_mtx);
            g_cfg = FromC(cfg);
        }
        bool expected = false;
        if (!g_started.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
            return;
        g_stop.store(false, std::memory_order_release);
        g_worker = std::thread(RunWorker);
    }
    catch (...)
    {
        g_errors.fetch_add(1, std::memory_order_relaxed);
    }
}

HODES_API void hodes_grpc_shutdown()
{
    try
    {
        if (!g_started.exchange(false, std::memory_order_acq_rel))
            return;
        g_stop.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(g_ctx_mtx);
            if (g_active_ctx != nullptr)
                g_active_ctx->TryCancel();
        }
        g_queue_cv.notify_all();
        if (g_worker.joinable())
            g_worker.join();
        {
            std::lock_guard<std::mutex> lk(g_queue_mtx);
            g_outbox.clear();
        }
        g_connected.store(false, std::memory_order_release);
        EmitLog(0, "[HodesAnima][gRPC] Client shutdown cleanly");
    }
    catch (...)
    {
    }
}

HODES_API int32_t hodes_grpc_is_connected()
{
    return g_connected.load(std::memory_order_acquire) ? 1 : 0;
}

HODES_API void hodes_grpc_get_stats(HodesGrpcStatsC* out)
{
    if (!out)
        return;
    std::memset(out, 0, sizeof(*out));
    try
    {
        out->connected = g_connected.load(std::memory_order_acquire) ? 1 : 0;
        out->server_observe_only = g_server_observe_only.load(std::memory_order_acquire) ? 1 : 0;
        {
            std::lock_guard<std::mutex> lk(g_cfg_mtx);
            out->observe_only = g_cfg.observe_only ? 1 : 0;
        }
        out->protocol_major = kProtocolMajor;
        out->protocol_minor = kProtocolMinor;
        out->reconnects = g_reconnects.load(std::memory_order_relaxed);
        out->envelopes_sent = g_sent.load(std::memory_order_relaxed);
        out->envelopes_received = g_received.load(std::memory_order_relaxed);
        out->acks_received = g_acks.load(std::memory_order_relaxed);
        out->heartbeats_ok = g_heartbeats_ok.load(std::memory_order_relaxed);
        out->dropped_overflow = g_dropped.load(std::memory_order_relaxed);
        out->errors = g_errors.load(std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(g_meta_mtx);
            CopyStr(out->service_instance_id, sizeof(out->service_instance_id), g_service_instance_id);
            CopyStr(out->last_error, sizeof(out->last_error), g_last_error);
        }
    }
    catch (...)
    {
    }
}

HODES_API void hodes_grpc_notify_session(uint64_t bot_guid, uint32_t account_id,
                                         int32_t is_pool_account, char const* bot_name,
                                         char const* session_id, int32_t opened)
{
    try
    {
        if (!g_started.load(std::memory_order_acquire) || g_stop.load(std::memory_order_acquire))
            return;

        PluginConfig cfg;
        {
            std::lock_guard<std::mutex> lk(g_cfg_mtx);
            cfg.server_adapter = g_cfg.server_adapter;
            cfg.realm_id = g_cfg.realm_id;
            cfg.max_queue = g_cfg.max_queue;
        }

        hodes::anima::v1::WorldEnvelope env;
        auto* hdr = env.mutable_header();
        hdr->set_protocol_major(kProtocolMajor);
        hdr->set_protocol_minor(kProtocolMinor);
        hdr->set_instance_id(MakeInstanceId());
        hdr->set_message_id(NextMessageId());
        hdr->set_sent_at_unix_ms(NowUnixMs());

        auto* id = hdr->mutable_identity();
        id->set_server_adapter(cfg.server_adapter);
        id->set_realm_id(cfg.realm_id);
        id->set_character_guid(bot_guid);
        id->set_account_id(account_id);
        id->set_account_kind(is_pool_account
            ? hodes::anima::v1::ACCOUNT_KIND_POOL
            : (account_id > 0 ? hodes::anima::v1::ACCOUNT_KIND_HUMAN : hodes::anima::v1::ACCOUNT_KIND_UNKNOWN));
        id->set_character_name(bot_name ? bot_name : "");
        if (session_id && session_id[0] != '\0')
            id->set_session_id(session_id);

        if (opened)
            env.mutable_session_opened();
        else
            env.mutable_session_closed()->set_reason("logout");

        {
            std::lock_guard<std::mutex> lk(g_queue_mtx);
            if (g_outbox.size() >= cfg.max_queue)
            {
                g_dropped.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            g_outbox.push_back(std::move(env));
        }
        g_queue_cv.notify_one();
    }
    catch (...)
    {
        g_errors.fetch_add(1, std::memory_order_relaxed);
    }
}

HODES_API int32_t hodes_grpc_probe_snapshot(HodesGrpcConfigC const* c_cfg, uint64_t bot_guid,
                                            char const* bot_name, char* out_buf, uint32_t out_buf_size)
{
    try
    {
        PluginConfig cfg = FromC(c_cfg);
        auto const t0 = std::chrono::steady_clock::now();
        auto channel = grpc::CreateChannel(cfg.socket_target, grpc::InsecureChannelCredentials());
        auto stub = hodes::anima::v1::AnimaGateway::NewStub(channel);

        grpc::ClientContext ctx;
        ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));

        hodes::anima::v1::SnapshotRequest req;
        auto* id = req.mutable_identity();
        id->set_server_adapter(cfg.server_adapter);
        id->set_realm_id(cfg.realm_id);
        id->set_character_guid(bot_guid);
        id->set_character_name(bot_name ? bot_name : "");

        hodes::anima::v1::SoulSnapshot resp;
        auto const status = stub->GetSoulSnapshot(&ctx, req, &resp);
        auto const ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();

        if (!status.ok())
        {
            CopyStr(out_buf, out_buf_size,
                "gRPC probe FAILED: " + status.error_message() + " (" + std::to_string(ms) + "ms)");
            return 0;
        }
        std::string msg = "gRPC probe OK: archetype=" + resp.archetype() +
                          " soul_id=" + (resp.soul_id().empty() ? "-" : resp.soul_id()) +
                          " rev=" + std::to_string(resp.revision()) +
                          " (" + std::to_string(ms) + "ms)";
        CopyStr(out_buf, out_buf_size, msg);
        return 1;
    }
    catch (std::exception const& ex)
    {
        CopyStr(out_buf, out_buf_size, std::string("gRPC probe EXCEPTION: ") + ex.what());
        return 0;
    }
    catch (...)
    {
        CopyStr(out_buf, out_buf_size, "gRPC probe EXCEPTION: unknown");
        return 0;
    }
}

HODES_API int32_t hodes_grpc_send_bridge_event(uint64_t event_id, char const* event_type,
                                               char const* category, char const* payload_json,
                                               int32_t shadow)
{
    try
    {
        if (!g_started.load(std::memory_order_acquire) || g_stop.load(std::memory_order_acquire) ||
            !g_connected.load(std::memory_order_acquire))
            return 0;

        PluginConfig cfg;
        {
            std::lock_guard<std::mutex> lk(g_cfg_mtx);
            cfg.server_adapter = g_cfg.server_adapter;
            cfg.realm_id = g_cfg.realm_id;
            cfg.max_queue = g_cfg.max_queue;
        }

        hodes::anima::v1::WorldEnvelope env;
        auto* hdr = env.mutable_header();
        hdr->set_protocol_major(kProtocolMajor);
        hdr->set_protocol_minor(kProtocolMinor);
        hdr->set_instance_id(MakeInstanceId());
        hdr->set_message_id(MakeInstanceId() + "-ev-" + std::to_string(event_id) + "-" + std::to_string(g_seq.fetch_add(1, std::memory_order_relaxed) + 1));
        hdr->set_sent_at_unix_ms(NowUnixMs());
        hdr->mutable_identity()->set_server_adapter(cfg.server_adapter);
        hdr->mutable_identity()->set_realm_id(cfg.realm_id);

        auto* be = env.mutable_bridge_event();
        be->set_event_id(event_id);
        be->set_event_type(event_type ? event_type : "");
        be->set_category(category ? category : "");
        be->set_payload_json(payload_json ? payload_json : "{}");
        be->set_shadow(shadow != 0);

        {
            std::lock_guard<std::mutex> lk(g_queue_mtx);
            if (g_outbox.size() >= cfg.max_queue)
            {
                g_dropped.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
            g_outbox.push_back(std::move(env));
        }
        g_queue_cv.notify_one();
        return 1;
    }
    catch (...)
    {
        g_errors.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
}

HODES_API void hodes_grpc_set_domain_event_callback(HodesGrpcDomainEventFn fn)
{
    g_domain_event_fn = fn;
}

HODES_API void hodes_grpc_set_llm_reply_callback(HodesGrpcLlmReplyFn fn)
{
    g_llm_reply_fn = fn;
}

HODES_API void hodes_grpc_set_bot_plan_callback(HodesGrpcBotPlanFn fn)
{
    g_bot_plan_fn = fn;
}

HODES_API void hodes_grpc_set_plan_cancel_callback(HodesGrpcPlanCancelFn fn)
{
    g_plan_cancel_fn = fn;
}

HODES_API int32_t hodes_grpc_send_plan_status_report_session(char const* plan_id, uint64_t guid,
                                                     char const* bot_name, char const* caller_name,
                                                     char const* channel, char const* status,
                                                     uint32_t step_index, char const* step_op,
                                                     char const* reason, char const* summary,
                                                     int32_t report_to_player, char const* session_id)
{
    try
    {
        if (!g_started.load(std::memory_order_acquire) || g_stop.load(std::memory_order_acquire) ||
            !g_connected.load(std::memory_order_acquire))
            return 0;

        PluginConfig cfg;
        {
            std::lock_guard<std::mutex> lk(g_cfg_mtx);
            cfg.server_adapter = g_cfg.server_adapter;
            cfg.realm_id = g_cfg.realm_id;
            cfg.max_queue = g_cfg.max_queue;
        }

        hodes::anima::v1::WorldEnvelope env;
        auto* hdr = env.mutable_header();
        hdr->set_protocol_major(kProtocolMajor);
        hdr->set_protocol_minor(kProtocolMinor);
        hdr->set_instance_id(MakeInstanceId());
        hdr->set_message_id(NextMessageId());
        hdr->set_sent_at_unix_ms(NowUnixMs());
        hdr->mutable_identity()->set_server_adapter(cfg.server_adapter);
        hdr->mutable_identity()->set_realm_id(cfg.realm_id);
        hdr->mutable_identity()->set_character_guid(guid);
        hdr->mutable_identity()->set_session_id(session_id ? session_id : "");

        auto* rep = env.mutable_plan_status_report();
        rep->set_plan_id(plan_id ? plan_id : "");
        rep->set_character_guid(guid);
        rep->set_bot_name(bot_name ? bot_name : "");
        rep->set_caller_name(caller_name ? caller_name : "");
        rep->set_channel(channel ? channel : "party");
        rep->set_status(status ? status : "");
        rep->set_step_index(step_index);
        rep->set_step_op(step_op ? step_op : "");
        rep->set_reason(reason ? reason : "");
        rep->set_summary(summary ? summary : "");
        rep->set_report_to_player(report_to_player != 0);

        {
            std::lock_guard<std::mutex> lk(g_queue_mtx);
            if (g_outbox.size() >= cfg.max_queue)
            {
                g_dropped.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
            g_outbox.push_back(std::move(env));
        }
        g_queue_cv.notify_one();
        return 1;
    }
    catch (...)
    {
        g_errors.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
}

HODES_API int32_t hodes_grpc_send_soul_mutation(uint64_t guid, char const* mutation_type,
                                                char const* player_name, int32_t delta,
                                                char const* summary, float importance,
                                                char const* tier, char const* zone,
                                                char const* channel)
{
    try
    {
        if (!g_started.load(std::memory_order_acquire) || g_stop.load(std::memory_order_acquire) ||
            !g_connected.load(std::memory_order_acquire))
            return 0;

        PluginConfig cfg;
        {
            std::lock_guard<std::mutex> lk(g_cfg_mtx);
            cfg.server_adapter = g_cfg.server_adapter;
            cfg.realm_id = g_cfg.realm_id;
            cfg.max_queue = g_cfg.max_queue;
        }

        hodes::anima::v1::WorldEnvelope env;
        auto* hdr = env.mutable_header();
        hdr->set_protocol_major(kProtocolMajor);
        hdr->set_protocol_minor(kProtocolMinor);
        hdr->set_instance_id(MakeInstanceId());
        hdr->set_message_id(NextMessageId());
        hdr->set_sent_at_unix_ms(NowUnixMs());
        hdr->mutable_identity()->set_server_adapter(cfg.server_adapter);
        hdr->mutable_identity()->set_realm_id(cfg.realm_id);
        hdr->mutable_identity()->set_character_guid(guid);

        auto* sm = env.mutable_soul_mutation();
        sm->set_mutation_type(mutation_type ? mutation_type : "");
        sm->set_character_guid(guid);
        sm->set_player_name(player_name ? player_name : "");
        sm->set_delta(delta);
        sm->set_summary(summary ? summary : "");
        sm->set_importance(importance);
        sm->set_tier(tier ? tier : "");
        sm->set_zone(zone ? zone : "");
        sm->set_channel(channel ? channel : "");

        {
            std::lock_guard<std::mutex> lk(g_queue_mtx);
            if (g_outbox.size() >= cfg.max_queue)
            {
                g_dropped.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
            g_outbox.push_back(std::move(env));
        }
        g_queue_cv.notify_one();
        return 1;
    }
    catch (...)
    {
        g_errors.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
}

HODES_API int32_t hodes_grpc_send_llm_decision_request(char const* request_id, uint64_t guid,
                                                       char const* bot_name, char const* question,
                                                       char const* reply_event, char const* memory_scope,
                                                       char const* player_name, char const* choices_csv,
                                                       char const* context_json)
{
    try
    {
        if (!g_started.load(std::memory_order_acquire) || g_stop.load(std::memory_order_acquire) ||
            !g_connected.load(std::memory_order_acquire))
            return 0;

        PluginConfig cfg;
        {
            std::lock_guard<std::mutex> lk(g_cfg_mtx);
            cfg.server_adapter = g_cfg.server_adapter;
            cfg.realm_id = g_cfg.realm_id;
            cfg.max_queue = g_cfg.max_queue;
        }

        hodes::anima::v1::WorldEnvelope env;
        auto* hdr = env.mutable_header();
        hdr->set_protocol_major(kProtocolMajor);
        hdr->set_protocol_minor(kProtocolMinor);
        hdr->set_instance_id(MakeInstanceId());
        hdr->set_message_id(NextMessageId());
        hdr->set_sent_at_unix_ms(NowUnixMs());
        hdr->mutable_identity()->set_server_adapter(cfg.server_adapter);
        hdr->mutable_identity()->set_realm_id(cfg.realm_id);
        hdr->mutable_identity()->set_character_guid(guid);

        auto* req = env.mutable_llm_decision_request();
        req->set_request_id(request_id ? request_id : "");
        req->set_character_guid(guid);
        req->set_bot_name(bot_name ? bot_name : "");
        req->set_question(question ? question : "");
        req->set_reply_event(reply_event ? reply_event : "");
        req->set_memory_scope(memory_scope ? memory_scope : "both");
        req->set_player_name(player_name ? player_name : "");
        req->set_context_json(context_json ? context_json : "{}");
        if (choices_csv && choices_csv[0] != '\0')
        {
            std::istringstream iss(choices_csv);
            std::string tok;
            while (std::getline(iss, tok, ','))
                if (!tok.empty())
                    req->add_choices(tok);
        }

        {
            std::lock_guard<std::mutex> lk(g_queue_mtx);
            if (g_outbox.size() >= cfg.max_queue)
            {
                g_dropped.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
            g_outbox.push_back(std::move(env));
        }
        g_queue_cv.notify_one();
        return 1;
    }
    catch (...)
    {
        g_errors.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
}
