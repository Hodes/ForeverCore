#include "Movement/HodesAnimaMovement.h"
#include "Runtime/AnimaPythonRuntime.h"
#include "State/SoulCache.h"
#include "Transport/GrpcClient.h"

#include "Chat.h"
#include "ChatCommand.h"
#include "Log.h"
#include "RBAC.h"
#include "ScriptMgr.h"
#include "StringFormat.h"

#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
#include "PlayerbotAnimaHooks.h"
#include "PlayerbotMovement.h"
#endif

using namespace Trinity::ChatCommands;

namespace {

#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
void OnSessionLifecycleDispatch(uint64 bot_guid, uint32 account_id, bool is_pool_account,
                                char const* bot_name, bool opened)
{
    HodesAnima::Runtime::OnSessionLifecycle(bot_guid, account_id, is_pool_account, bot_name, opened);
    HodesAnima::Transport::NotifySessionLifecycle(bot_guid, account_id, is_pool_account, bot_name, opened);
}
#endif

class hodes_anima_world : public WorldScript
{
public:
    hodes_anima_world() : WorldScript("hodes_anima_world") { }

    void OnConfigLoad(bool reload) override
    {
        HodesAnima::Movement::ReloadConfig();
        HodesAnima::Runtime::ReloadConfig();
        HodesAnima::Transport::ReloadConfig();
        if (reload && HodesAnima::Runtime::IsRunning())
        {
            std::string summary;
            bool const ok = HodesAnima::Runtime::RequestReload(summary);
            TC_LOG_INFO("server.loading", "[HodesAnima][Python] Config reload -> {} ({})", ok ? "OK" : "FAIL", summary);
        }
    }

    void OnWorldInitialized() override
    {
        HodesAnima::Movement::ReloadConfig();
        HodesAnima::Runtime::ReloadConfig();
        HodesAnima::Transport::ReloadConfig();
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        Playerbot::BotMovement::RegisterRouteModifier(&HodesAnima::Movement::ApplyRouteVariation);
        Playerbot::BotMovement::RegisterJumpRateModifier(&HodesAnima::Movement::ModifyJumpRate);
        Playerbot::BotMovement::RegisterMovePauseHook(&HodesAnima::Movement::IsChatPaused);
        Playerbot::AnimaHooks::RegisterSocialObserveHook(&HodesAnima::Runtime::ObserveSocial);
        Playerbot::AnimaHooks::RegisterSocialDecisionHook(&HodesAnima::Runtime::DecideSocial);
        Playerbot::AnimaHooks::RegisterPartyRouteHook(&HodesAnima::Runtime::DecidePartyRoute);
        Playerbot::AnimaHooks::RegisterCombatRuleHook(&HodesAnima::Runtime::DecideCombatRule);
        Playerbot::AnimaHooks::RegisterSessionLifecycleHook(&OnSessionLifecycleDispatch);
        Playerbot::AnimaHooks::RegisterBridgeEventRouteHook(&HodesAnima::Transport::RouteBridgeEvent);
        Playerbot::AnimaHooks::RegisterBridgeReplyDrainHook(&HodesAnima::Transport::DrainBridgeReplies);
        Playerbot::AnimaHooks::RegisterBridgeTransportAliveHook(&HodesAnima::Transport::IsBridgeTransportAlive);
#endif
        HodesAnima::Runtime::Start();
        HodesAnima::Transport::Start();
        TC_LOG_INFO("server.loading",
            "[HodesAnima] Module initialized (Movement.Enable={}, RoadLateralMaxYards={:.2f}, JumpPersonality={}, FaceOnChat={})",
            HodesAnima::Movement::IsEnabled(),
            HodesAnima::Movement::RoadLateralMaxYards(),
            HodesAnima::Movement::IsJumpPersonalityEnabled(),
            HodesAnima::Movement::IsFaceOnChatEnabled());
    }

    void OnShutdown() override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        Playerbot::AnimaHooks::RegisterSocialObserveHook(nullptr);
        Playerbot::AnimaHooks::RegisterSocialDecisionHook(nullptr);
        Playerbot::AnimaHooks::RegisterPartyRouteHook(nullptr);
        Playerbot::AnimaHooks::RegisterCombatRuleHook(nullptr);
        Playerbot::AnimaHooks::RegisterSessionLifecycleHook(nullptr);
        Playerbot::AnimaHooks::RegisterBridgeEventRouteHook(nullptr);
        Playerbot::AnimaHooks::RegisterBridgeReplyDrainHook(nullptr);
        Playerbot::AnimaHooks::RegisterBridgeTransportAliveHook(nullptr);
#endif
        HodesAnima::Transport::Shutdown();
        HodesAnima::State::SoulCache::ClearAll();
        HodesAnima::Runtime::Shutdown();
    }
};

class hodes_anima_player : public PlayerScript
{
public:
    hodes_anima_player() : PlayerScript("hodes_anima_player") { }

    void OnChat(Player* player, uint32 type, uint32 /*lang*/, std::string& /*msg*/) override
    {
        HodesAnima::Movement::OnPlayerSpoke(player, type, nullptr);
    }

    void OnChat(Player* player, uint32 type, uint32 /*lang*/, std::string& /*msg*/, Player* receiver) override
    {
        HodesAnima::Movement::OnPlayerSpoke(player, type, receiver);
    }
};

class hodes_anima_commandscript : public CommandScript
{
public:
    hodes_anima_commandscript() : CommandScript("hodes_anima_commandscript") { }

    std::span<ChatCommandBuilder const> GetCommands() const override
    {
        static ChatCommandTable subTable =
        {
            { "status",     HandleStatus,    rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
            { "reload",     HandleReload,    rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
            { "probe",      HandleProbe,     rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
            { "selftest",   HandleSelfTest,  rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
            { "grpc-probe", HandleGrpcProbe, rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
        };
        static ChatCommandTable rootTable =
        {
            { "hodesanima", subTable },
        };
        return rootTable;
    }

    static bool HandleStatus(ChatHandler* handler)
    {
        auto const st = HodesAnima::Runtime::GetStats();
        handler->SendSysMessage(Trinity::StringFormat(
            "[HodesAnima] python_built={} enabled={} running={} mode={} gen={} scripts={} handlers={} evals={} dropped={} errors={} reloads={} reload_fails={} probe={} sessions={}/{}",
            st.compiled_with_python ? 1 : 0,
            st.enabled ? 1 : 0,
            st.running ? 1 : 0,
            st.mode,
            st.generation,
            st.scripts,
            st.handlers,
            st.evals,
            st.dropped_overflow,
            st.errors,
            st.reloads,
            st.reload_failures,
            st.startup_probe_ok ? "ok" : "fail",
            st.sessions_opened,
            st.sessions_closed));
        handler->SendSysMessage(Trinity::StringFormat(
            "[HodesAnima] cache(hit/miss/exp)={}/{}/{} actions(veto/skip/intent/policy)={}/{}/{}/{} timeouts={} lat_us(p50/p95/p99)={}/{}/{}",
            st.hits,
            st.misses,
            st.expired,
            st.vetoes,
            st.skips,
            st.intents,
            st.policies,
            st.sync_timeouts,
            st.p50_us,
            st.p95_us,
            st.p99_us));
        if (!st.last_error.empty())
            handler->SendSysMessage(Trinity::StringFormat("[HodesAnima] last_error: {}", st.last_error));

        auto const gst = HodesAnima::Transport::GetStats();
        handler->SendSysMessage(Trinity::StringFormat(
            "[HodesAnima][gRPC] built={} enabled={} connected={} mode={} srv_obs={} target={} proto=v{}.{} service={} sent/recv/ack/hb={}/{}/{}/{} ev(routed/shadow)={}/{} replies={} reconnects={} dropped={} errors={}",
            gst.compiled_with_grpc ? 1 : 0,
            gst.enabled ? 1 : 0,
            gst.connected ? 1 : 0,
            gst.transport_mode,
            gst.server_observe_only ? 1 : 0,
            gst.target,
            gst.protocol_major,
            gst.protocol_minor,
            gst.service_instance_id.empty() ? "-" : gst.service_instance_id,
            gst.envelopes_sent,
            gst.envelopes_received,
            gst.acks_received,
            gst.heartbeats_ok,
            gst.bridge_events_routed,
            gst.bridge_events_shadow,
            gst.bridge_replies_received,
            gst.reconnects,
            gst.dropped_overflow,
            gst.errors));
        if (!gst.last_error.empty())
            handler->SendSysMessage(Trinity::StringFormat("[HodesAnima][gRPC] last_error: {}", gst.last_error));

        auto const sst = HodesAnima::State::SoulCache::GetStats();
        handler->SendSysMessage(Trinity::StringFormat(
            "[HodesAnima][SoulCache] entries={} sessions={} hits={} misses={} exp={} upserts={} stale_rej={} inv={}",
            sst.entries,
            sst.active_sessions,
            sst.hits,
            sst.misses,
            sst.expired,
            sst.upserts,
            sst.stale_rejected,
            sst.invalidations));
        return true;
    }

    static bool HandleGrpcProbe(ChatHandler* handler)
    {
        std::string summary;
        bool const ok = HodesAnima::Transport::SendProbeSnapshot(1u, "ProbeBot", summary);
        handler->SendSysMessage(Trinity::StringFormat("[HodesAnima] {}", summary));
        return ok;
    }

    static bool HandleReload(ChatHandler* handler)
    {
        std::string summary;
        bool const ok = HodesAnima::Runtime::RequestReload(summary);
        handler->SendSysMessage(Trinity::StringFormat("[HodesAnima] {}", summary));
        return ok;
    }

    static bool HandleProbe(ChatHandler* handler)
    {
        std::string summary;
        bool const ok = HodesAnima::Runtime::RunFixtureProbe(summary);
        handler->SendSysMessage(Trinity::StringFormat("[HodesAnima] {}", summary));
        return ok;
    }

    static bool HandleSelfTest(ChatHandler* handler)
    {
        std::string summary;
        bool const ok = HodesAnima::Runtime::RunSelfTest(summary);
        handler->SendSysMessage(Trinity::StringFormat("[HodesAnima] {}", summary));
        return ok;
    }
};

} // namespace

void AddSC_hodes_anima()
{
    new hodes_anima_world();
    new hodes_anima_player();
    new hodes_anima_commandscript();
}
