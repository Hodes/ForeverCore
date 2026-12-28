#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HODES_GRPC_MAX_RELATIONS 16
#define HODES_GRPC_MAX_GOALS 4
#define HODES_GRPC_MAX_MEMORIES 6

typedef struct HodesGrpcConfigC
{
    int32_t observe_only;
    uint32_t realm_id;
    uint32_t max_queue;
    uint32_t reconnect_min_ms;
    uint32_t reconnect_max_ms;
    uint32_t heartbeat_interval_ms;
    char socket_target[256];
    char server_adapter[64];
    char contract_sha256[96];
} HodesGrpcConfigC;

typedef struct HodesGrpcStatsC
{
    int32_t connected;
    int32_t observe_only;
    int32_t server_observe_only;
    uint32_t protocol_major;
    uint32_t protocol_minor;
    uint64_t reconnects;
    uint64_t envelopes_sent;
    uint64_t envelopes_received;
    uint64_t acks_received;
    uint64_t heartbeats_ok;
    uint64_t dropped_overflow;
    uint64_t errors;
    char service_instance_id[128];
    char last_error[256];
} HodesGrpcStatsC;

typedef struct HodesSoulRelationshipC
{
    char player_name[64];
    int32_t affinity_score;
    char familiarity[24];
    uint32_t interactions_count;
} HodesSoulRelationshipC;

typedef struct HodesSoulGoalC
{
    char goal_type[24];
    char title[128];
    char target_place[80];
    char status[24];
} HodesSoulGoalC;

typedef struct HodesSoulMemoryC
{
    char summary[240];
    char player_name[64];
    float importance;
    char tier[24];
} HodesSoulMemoryC;

typedef struct HodesSoulSnapshotC
{
    char server_adapter[32];
    uint32_t realm_id;
    uint64_t character_guid;
    char session_id[64];
    char soul_id[40];
    char archetype[64];
    int32_t sociability;
    int32_t helpfulness;
    int32_t patience;
    int32_t humor;
    int32_t curiosity;
    uint64_t revision;
    uint64_t binding_revision;
    uint32_t ttl_ms;
    char party_mode[24];
    char current_activity[160];
    uint32_t relationships_count;
    HodesSoulRelationshipC relationships[HODES_GRPC_MAX_RELATIONS];
    uint32_t goals_count;
    HodesSoulGoalC goals[HODES_GRPC_MAX_GOALS];
    uint32_t recent_memories_count;
    HodesSoulMemoryC recent_memories[HODES_GRPC_MAX_MEMORIES];
} HodesSoulSnapshotC;

/* level: 0=info, 1=warn, 2=error */
typedef void (*HodesGrpcLogFn)(int32_t level, char const* msg);
typedef void (*HodesGrpcSnapshotFn)(HodesSoulSnapshotC const* snap);
typedef void (*HodesGrpcConnectedFn)();
typedef void (*HodesGrpcReplyFn)(uint64_t reply_to, char const* payload_json);
typedef void (*HodesGrpcDomainEventFn)(uint64_t character_guid, char const* event_name, char const* payload_json);
typedef void (*HodesGrpcLlmReplyFn)(char const* request_id, uint64_t character_guid, char const* reply_event,
                                    char const* choice, char const* reasoning, char const* say,
                                    int32_t ok, char const* error, char const* context_json);

typedef struct HodesBotPlanC
{
    char plan_id[64];
    uint64_t character_guid;
    char bot_name[64];
    char caller_name[64];
    char caller_role[24];
    char channel[24];
    char summary[200];
    char queue_mode[24];
    int32_t depends_on_prev;
    uint32_t queue_ttl_s;
    uint32_t combat_pause_timeout_s;
    int32_t report_on_fail;
    int32_t report_on_timeout;
    uint32_t reaction_jitter_ms;
    char const* plan_json;
    char const* session_id;
} HodesBotPlanC;

typedef void (*HodesGrpcBotPlanFn)(HodesBotPlanC const* plan);
typedef void (*HodesGrpcPlanCancelFn)(uint64_t character_guid, char const* plan_id,
                                      int32_t cancel_queue, char const* reason);

#ifdef __cplusplus
}
#endif
