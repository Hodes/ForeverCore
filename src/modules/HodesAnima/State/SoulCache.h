#pragma once

#include "Define.h"

#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace HodesAnima::State {

struct SoulRelationshipData
{
    std::string player_name;
    int32 affinity_score = 0;
    std::string familiarity = "stranger";
    uint32 interactions_count = 0;
};

struct SoulGoalData
{
    std::string goal_type;
    std::string title;
    std::string target_place;
    std::string status = "queued";
};

struct SoulMemoryData
{
    std::string summary;
    std::string player_name;
    float importance = 0.5f;
    std::string tier = "episodic";
};

struct SoulSnapshotData
{
    std::string server_adapter = "forevercore";
    uint32 realm_id = 1u;
    uint64 character_guid = 0;
    std::string session_id;
    std::string soul_id;
    std::string archetype = "veterano_tranquilo";
    int32 sociability = 55;
    int32 helpfulness = 60;
    int32 patience = 60;
    int32 humor = 50;
    int32 curiosity = 50;
    uint64 revision = 0;
    uint64 binding_revision = 0;
    uint32 ttl_ms = 30000u;
    std::string party_mode = "controlled";
    std::string current_activity;
    std::vector<SoulRelationshipData> relationships;
    std::vector<SoulGoalData> goals;
    std::vector<SoulMemoryData> recent_memories;
    std::chrono::steady_clock::time_point expires_at{};
};

struct ActiveSessionInfo
{
    std::string server_adapter;
    uint32 realm_id = 1u;
    uint64 character_guid = 0;
    uint32 account_id = 0;
    bool is_pool_account = false;
    std::string bot_name;
    std::string session_id;
};

struct SoulCacheStats
{
    uint64 entries = 0;
    uint64 active_sessions = 0;
    uint64 hits = 0;
    uint64 misses = 0;
    uint64 expired = 0;
    uint64 upserts = 0;
    uint64 stale_rejected = 0;
    uint64 invalidations = 0;
};

namespace SoulCache {

std::string OpenSession(std::string const& server_adapter, uint32 realm_id, uint64 character_guid,
                        uint32 account_id, bool is_pool_account, std::string const& bot_name);

std::string CloseSession(std::string const& server_adapter, uint32 realm_id, uint64 character_guid);

bool Upsert(SoulSnapshotData const& snap);

std::shared_ptr<SoulSnapshotData const> Get(std::string const& server_adapter, uint32 realm_id, uint64 character_guid);

std::vector<ActiveSessionInfo> ListActiveSessions();

void ClearAll();

SoulCacheStats GetStats();

} // namespace SoulCache
} // namespace HodesAnima::State
