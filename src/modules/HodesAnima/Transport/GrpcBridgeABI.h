#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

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

/* level: 0=info, 1=warn, 2=error */
typedef void (*HodesGrpcLogFn)(int32_t level, char const* msg);

#ifdef __cplusplus
}
#endif
