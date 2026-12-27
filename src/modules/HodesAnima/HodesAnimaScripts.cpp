#include "Movement/HodesAnimaMovement.h"
#include "Runtime/AnimaPythonRuntime.h"

#include "Chat.h"
#include "ChatCommand.h"
#include "Log.h"
#include "RBAC.h"
#include "ScriptMgr.h"

#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
#include "PlayerbotAnimaHooks.h"
#include "PlayerbotMovement.h"
#endif

using namespace Trinity::ChatCommands;

namespace {

class hodes_anima_world : public WorldScript
{
public:
    hodes_anima_world() : WorldScript("hodes_anima_world") { }

    void OnConfigLoad(bool reload) override
    {
        HodesAnima::Movement::ReloadConfig();
        HodesAnima::Runtime::ReloadConfig();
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
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        Playerbot::BotMovement::RegisterRouteModifier(&HodesAnima::Movement::ApplyRouteVariation);
        Playerbot::BotMovement::RegisterJumpRateModifier(&HodesAnima::Movement::ModifyJumpRate);
        Playerbot::BotMovement::RegisterMovePauseHook(&HodesAnima::Movement::IsChatPaused);
        Playerbot::AnimaHooks::RegisterSocialObserveHook(&HodesAnima::Runtime::ObserveSocial);
        Playerbot::AnimaHooks::RegisterSocialDecisionHook(&HodesAnima::Runtime::DecideSocial);
        Playerbot::AnimaHooks::RegisterPartyRouteHook(&HodesAnima::Runtime::DecidePartyRoute);
        Playerbot::AnimaHooks::RegisterCombatRuleHook(&HodesAnima::Runtime::DecideCombatRule);
        Playerbot::AnimaHooks::RegisterSessionLifecycleHook(&HodesAnima::Runtime::OnSessionLifecycle);
#endif
        HodesAnima::Runtime::Start();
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
#endif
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
            { "status",   HandleStatus,   rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
            { "reload",   HandleReload,   rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
            { "probe",    HandleProbe,    rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
            { "selftest", HandleSelfTest, rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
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
        handler->PSendSysMessage(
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
            st.sessions_closed);
        handler->PSendSysMessage(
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
            st.p99_us);
        if (!st.last_error.empty())
            handler->PSendSysMessage("[HodesAnima] last_error: {}", st.last_error);
        return true;
    }

    static bool HandleReload(ChatHandler* handler)
    {
        std::string summary;
        bool const ok = HodesAnima::Runtime::RequestReload(summary);
        handler->PSendSysMessage("[HodesAnima] {}", summary);
        return ok;
    }

    static bool HandleProbe(ChatHandler* handler)
    {
        std::string summary;
        bool const ok = HodesAnima::Runtime::RunFixtureProbe(summary);
        handler->PSendSysMessage("[HodesAnima] {}", summary);
        return ok;
    }

    static bool HandleSelfTest(ChatHandler* handler)
    {
        std::string summary;
        bool const ok = HodesAnima::Runtime::RunSelfTest(summary);
        handler->PSendSysMessage("[HodesAnima] {}", summary);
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
