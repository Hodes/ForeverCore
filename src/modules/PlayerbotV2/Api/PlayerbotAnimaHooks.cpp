#include "PlayerbotAnimaHooks.h"

#include <atomic>

namespace Playerbot::AnimaHooks {

namespace {
std::atomic<SocialObserveFn> g_socialObserveHook{ nullptr };
std::atomic<SessionLifecycleFn> g_sessionLifecycleHook{ nullptr };
}

void RegisterSocialObserveHook(SocialObserveFn fn)
{
    g_socialObserveHook.store(fn, std::memory_order_release);
}

bool HasSocialObserveHook()
{
    return g_socialObserveHook.load(std::memory_order_acquire) != nullptr;
}

void NotifySocialObserve(SocialObserveEvent const& ev)
{
    if (SocialObserveFn fn = g_socialObserveHook.load(std::memory_order_acquire))
        fn(ev);
}

void RegisterSessionLifecycleHook(SessionLifecycleFn fn)
{
    g_sessionLifecycleHook.store(fn, std::memory_order_release);
}

bool HasSessionLifecycleHook()
{
    return g_sessionLifecycleHook.load(std::memory_order_acquire) != nullptr;
}

void NotifySessionLifecycle(uint64 bot_guid, uint32 account_id, bool is_pool_account, char const* bot_name, bool opened)
{
    if (SessionLifecycleFn fn = g_sessionLifecycleHook.load(std::memory_order_acquire))
        fn(bot_guid, account_id, is_pool_account, bot_name, opened);
}

} // namespace Playerbot::AnimaHooks
