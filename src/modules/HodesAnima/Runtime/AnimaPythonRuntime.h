// AnimaPythonRuntime.h
//
// Embedded CPython 3.12 runtime managed by a single dedicated worker thread
// (ADR-013 Increment A2). Contains NO Python or pybind11 headers so callers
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
    bool startup_probe_ok = false;
    std::string last_error;
};

void ReloadConfig();
void Start();
void Shutdown();
bool IsRunning();
RuntimeStats GetStats();

bool RequestReload(std::string& out_summary);
bool RunFixtureProbe(std::string& out_summary);
bool RunSelfTest(std::string& out_summary);

#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
void ObserveSocial(Playerbot::AnimaHooks::SocialObserveEvent const& ev);
void OnSessionLifecycle(uint64 bot_guid, uint32 account_id, bool is_pool_account, char const* bot_name, bool opened);
#endif

} // namespace HodesAnima::Runtime
