// PlayerbotAnimaHooks.h
//
// Decoupled C++ hook surface for the optional HodesAnima module (ADR-013 A2).
// Contains NO Python or gRPC headers so PlayerbotV2 stays completely independent
// of any scripting/transport dependency. When HodesAnima is disabled or not
// compiled, hooks remain null and every call site is a single atomic load.

#pragma once

#include "Define.h"
#include <cstdint>
#include <string>

namespace Playerbot::AnimaHooks {

struct SocialObserveEvent
{
    uint64 bot_guid = 0;
    uint32 account_id = 0;
    bool is_pool_account = false;
    std::string bot_name;
    std::string bot_class;
    uint32 spec = 0;
    uint32 level = 1;
    std::string zone;
    std::string area;
    bool in_combat = false;
    bool is_afk = false;
    bool in_instance = false;
    bool in_group = false;
    std::string party_mode = "controlled";
    std::string hook_name = "social.should_reply";
    std::string channel;
    std::string sender_name;
    std::string text;
    float distance_yd = 0.0f;
    bool from_is_bot = false;
};

using SocialObserveFn = void(*)(SocialObserveEvent const& ev);
using SessionLifecycleFn = void(*)(uint64 bot_guid, uint32 account_id, bool is_pool_account, char const* bot_name, bool opened);

void RegisterSocialObserveHook(SocialObserveFn fn);
bool HasSocialObserveHook();
void NotifySocialObserve(SocialObserveEvent const& ev);

void RegisterSessionLifecycleHook(SessionLifecycleFn fn);
bool HasSessionLifecycleHook();
void NotifySessionLifecycle(uint64 bot_guid, uint32 account_id, bool is_pool_account, char const* bot_name, bool opened);

} // namespace Playerbot::AnimaHooks
