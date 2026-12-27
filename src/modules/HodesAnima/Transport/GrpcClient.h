#pragma once

#include "Define.h"

#include <string>

namespace HodesAnima::Transport {

struct GrpcStats
{
    bool compiled_with_grpc = false;
    bool enabled = false;
    bool connected = false;
    bool observe_only = true;
    std::string target;
    uint32 protocol_major = 1u;
    uint32 protocol_minor = 0u;
    std::string service_instance_id;
    uint64 reconnects = 0;
    uint64 envelopes_sent = 0;
    uint64 envelopes_received = 0;
    uint64 acks_received = 0;
    uint64 heartbeats_ok = 0;
    uint64 dropped_overflow = 0;
    uint64 errors = 0;
    std::string last_error;
};

void ReloadConfig();
void Start();
void Shutdown();
bool IsConnected();
GrpcStats GetStats();
std::string GetServerAdapter();
uint32 GetRealmId();

void NotifySessionLifecycle(uint64 bot_guid, uint32 account_id, bool is_pool_account,
                            char const* bot_name, bool opened);

bool SendProbeSnapshot(uint64 bot_guid, std::string const& bot_name, std::string& out_summary);

} // namespace HodesAnima::Transport
