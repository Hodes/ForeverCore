// AnimaPythonRuntime.h
//
// Embedded CPython 3.12 runtime managed by a single dedicated worker thread
// (ADR-013 Increment A2/A3). Contains NO Python or pybind11 headers so callers
// stay cleanly decoupled and the module compiles with or without Python.

#pragma once

#include "Define.h"
#include <cstdint>
#include <string>

#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
#include "PlayerbotAnimaHooks.h"
#endif

namespace HodesAnima::Runtime {

struct RuntimeStats
{
    bool compiled_with_python = false;
    bool enabled = false;
    bool running = false;
    std::string mode = "off";
    uint64 generation = 0;
    uint64 scripts = 0;
    uint64 handlers = 0;
    uint64 evals = 0;
    uint64 dropped_overflow = 0;
    uint64 errors = 0;
    uint64 reloads = 0;
    uint64 reload_failures = 0;
    uint64 sessions_opened = 0;
    uint64 sessions_closed = 0;
    uint64 hits = 0;
    uint64 misses = 0;
    uint64 expired = 0;
    uint64 vetoes = 0;
    uint64 skips = 0;
    uint64 intents = 0;
    uint64 policies = 0;
    uint64 sync_timeouts = 0;
    uint64 subscribed_hooks = 0;
    uint64 world_events = 0;
    uint64 effects_queued = 0;
    uint64 plans_active = 0;
    uint64 plans_completed = 0;
    uint64 plans_failed = 0;
    uint64 plans_cancelled = 0;
    uint32 p50_us = 0;
    uint32 p95_us = 0;
    uint32 p99_us = 0;
    bool startup_probe_ok = false;
    std::string last_error;
};

void ReloadConfig();
void Start();
void Shutdown();
bool IsRunning();
RuntimeStats GetStats();

struct BotPlanData
{
    std::string plan_id;
    uint64 character_guid = 0;
    std::string bot_name;
    std::string caller_name;
    std::string caller_role;
    std::string channel;
    std::string summary;
    std::string queue_mode = "replace";
    bool depends_on_prev = false;
    uint32 queue_ttl_s = 300;
    uint32 combat_pause_timeout_s = 90;
    bool report_on_fail = true;
    bool report_on_timeout = true;
    uint32 reaction_jitter_ms = 0;
    std::string plan_json;
    std::string session_id;
};

void SubmitPlan(BotPlanData const& plan);
void CancelPlan(uint64 bot_guid, std::string const& plan_id, bool cancel_queue, std::string const& reason);
bool ControlPlan(std::string const& action, std::string const& bot_target, std::string& out_summary);

bool RequestReload(std::string& out_summary);
bool RunFixtureProbe(std::string& out_summary);
bool RunSelfTest(std::string& out_summary);

// Non-blocking reusable policy lookup for HodesAnimaMovement::ModifyJumpRate.
bool QueryMovementJumpScale(uint64 bot_guid, std::string const& bot_name, std::string const& bot_class,
                            float base_rate, bool in_instance, float& out_scale);

#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
struct PendingWorldEffect
{
    uint64 bot_guid = 0;
    Playerbot::AnimaHooks::ActionEffectData effect;
};

void ObserveSocial(Playerbot::AnimaHooks::SocialObserveEvent const& ev);
Playerbot::AnimaHooks::DecisionVerdict DecideSocial(Playerbot::AnimaHooks::SocialObserveEvent const& ev);
Playerbot::AnimaHooks::PartyRouteVerdict DecidePartyRoute(Playerbot::AnimaHooks::PartyRouteQuery const& q);
Playerbot::AnimaHooks::DecisionVerdict DecideCombatRule(Playerbot::AnimaHooks::CombatRuleQuery const& q);
bool HasActiveHook(char const* hook_name);
uint32 RequiredCapabilities(char const* hook_name);
Playerbot::AnimaHooks::TickVerdict DecideTick(Playerbot::AnimaHooks::TickQuery const& q);
void EmitWorldEvent(Playerbot::AnimaHooks::WorldEventNotice const& ev);
void DrainPendingEffects(std::vector<PendingWorldEffect>& out_effects);
void OnSessionLifecycle(uint64 bot_guid, uint32 account_id, bool is_pool_account, char const* bot_name, bool opened);
void UpdatePlayerMeta(uint64 guid, std::string const& name, bool is_bot);
void RemovePlayerMeta(uint64 guid);
void UpdateGroupHumanFlag(uint64 group_id, bool has_human);
void RemoveGroupHumanFlag(uint64 group_id);
#endif

} // namespace HodesAnima::Runtime
