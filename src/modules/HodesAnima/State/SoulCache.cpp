#include "State/SoulCache.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <unordered_map>

namespace HodesAnima::State::SoulCache {

namespace {

using SteadyClock = std::chrono::steady_clock;

struct SessionKey
{
    std::string server_adapter;
    uint32 realm_id = 1u;
    uint64 character_guid = 0;

    bool operator==(SessionKey const& o) const
    {
        return realm_id == o.realm_id &&
               character_guid == o.character_guid &&
               server_adapter == o.server_adapter;
    }
};

struct SessionKeyHash
{
    size_t operator()(SessionKey const& k) const
    {
        size_t h = std::hash<std::string>{}(k.server_adapter);
        h ^= std::hash<uint32>{}(k.realm_id) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= std::hash<uint64>{}(k.character_guid) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

std::mutex g_mtx;
std::unordered_map<SessionKey, ActiveSessionInfo, SessionKeyHash> g_sessions;
std::unordered_map<SessionKey, std::shared_ptr<SoulSnapshotData const>, SessionKeyHash> g_snapshots;
std::atomic<uint64> g_session_seq{ 0 };

std::atomic<uint64> g_hits{ 0 };
std::atomic<uint64> g_misses{ 0 };
std::atomic<uint64> g_expired{ 0 };
std::atomic<uint64> g_upserts{ 0 };
std::atomic<uint64> g_stale_rejected{ 0 };
std::atomic<uint64> g_invalidations{ 0 };

} // namespace

std::string OpenSession(std::string const& server_adapter, uint32 realm_id, uint64 character_guid,
                        uint32 account_id, bool is_pool_account, std::string const& bot_name)
{
    SessionKey key{ server_adapter.empty() ? "forevercore" : server_adapter, realm_id ? realm_id : 1u, character_guid };
    uint64 const seq = g_session_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    std::string sid = "sess-" + std::to_string(character_guid) + "-" + std::to_string(seq);

    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_snapshots.erase(key) > 0)
        g_invalidations.fetch_add(1, std::memory_order_relaxed);

    ActiveSessionInfo info;
    info.server_adapter = key.server_adapter;
    info.realm_id = key.realm_id;
    info.character_guid = key.character_guid;
    info.account_id = account_id;
    info.is_pool_account = is_pool_account;
    info.bot_name = bot_name;
    info.session_id = sid;
    g_sessions[key] = std::move(info);
    return sid;
}

std::string CloseSession(std::string const& server_adapter, uint32 realm_id, uint64 character_guid)
{
    SessionKey key{ server_adapter.empty() ? "forevercore" : server_adapter, realm_id ? realm_id : 1u, character_guid };
    std::lock_guard<std::mutex> lk(g_mtx);
    std::string closed_sid;
    if (auto sit = g_sessions.find(key); sit != g_sessions.end())
    {
        closed_sid = std::move(sit->second.session_id);
        g_sessions.erase(sit);
    }
    if (g_snapshots.erase(key) > 0)
        g_invalidations.fetch_add(1, std::memory_order_relaxed);
    return closed_sid;
}

bool Upsert(SoulSnapshotData const& incoming)
{
    if (incoming.character_guid == 0 || incoming.soul_id.empty())
        return false;

    SessionKey key{ incoming.server_adapter.empty() ? "forevercore" : incoming.server_adapter,
                    incoming.realm_id ? incoming.realm_id : 1u,
                    incoming.character_guid };

    std::lock_guard<std::mutex> lk(g_mtx);
    auto sit = g_sessions.find(key);
    if (sit == g_sessions.end())
    {
        g_stale_rejected.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!incoming.session_id.empty() && incoming.session_id != sit->second.session_id)
    {
        g_stale_rejected.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    if (auto it = g_snapshots.find(key); it != g_snapshots.end() && it->second)
    {
        auto const& cur = *it->second;
        if (incoming.revision < cur.revision ||
            (incoming.revision == cur.revision && incoming.binding_revision < cur.binding_revision))
        {
            g_stale_rejected.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }

    auto copy = std::make_shared<SoulSnapshotData>(incoming);
    copy->server_adapter = key.server_adapter;
    copy->realm_id = key.realm_id;
    copy->session_id = sit->second.session_id;
    uint32 const ttl = std::clamp<uint32>(incoming.ttl_ms ? incoming.ttl_ms : 30000u, 1000u, 300000u);
    copy->expires_at = SteadyClock::now() + std::chrono::milliseconds(ttl);

    g_snapshots[key] = std::move(copy);
    g_upserts.fetch_add(1, std::memory_order_relaxed);
    return true;
}

std::shared_ptr<SoulSnapshotData const> Get(std::string const& server_adapter, uint32 realm_id, uint64 character_guid)
{
    SessionKey key{ server_adapter.empty() ? "forevercore" : server_adapter, realm_id ? realm_id : 1u, character_guid };
    auto const now = SteadyClock::now();

    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_snapshots.find(key);
    if (it == g_snapshots.end() || !it->second)
    {
        g_misses.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    if (now > it->second->expires_at)
    {
        g_snapshots.erase(it);
        g_expired.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    g_hits.fetch_add(1, std::memory_order_relaxed);
    return it->second;
}

std::vector<ActiveSessionInfo> ListActiveSessions()
{
    std::lock_guard<std::mutex> lk(g_mtx);
    std::vector<ActiveSessionInfo> out;
    out.reserve(g_sessions.size());
    for (auto const& [_, info] : g_sessions)
        out.push_back(info);
    return out;
}

void ClearAll()
{
    std::lock_guard<std::mutex> lk(g_mtx);
    g_snapshots.clear();
    g_sessions.clear();
}

SoulCacheStats GetStats()
{
    SoulCacheStats st;
    std::lock_guard<std::mutex> lk(g_mtx);
    st.entries = g_snapshots.size();
    st.active_sessions = g_sessions.size();
    st.hits = g_hits.load(std::memory_order_relaxed);
    st.misses = g_misses.load(std::memory_order_relaxed);
    st.expired = g_expired.load(std::memory_order_relaxed);
    st.upserts = g_upserts.load(std::memory_order_relaxed);
    st.stale_rejected = g_stale_rejected.load(std::memory_order_relaxed);
    st.invalidations = g_invalidations.load(std::memory_order_relaxed);
    return st;
}

} // namespace HodesAnima::State::SoulCache
