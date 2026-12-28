#pragma once

#include "Define.h"

#include <string>
#include <vector>

namespace HodesAnima::Transport {

struct GrpcStats
{
    bool compiled_with_grpc = false;
    bool enabled = false;
    bool connected = false;
    bool observe_only = true;
    bool server_observe_only = true;
    std::string transport_mode = "observe";
    std::string target;
    uint32 protocol_major = 1u;
    uint32 protocol_minor = 3u;
    std::string service_instance_id;
    uint64 reconnects = 0;
    uint64 envelopes_sent = 0;
    uint64 envelopes_received = 0;
    uint64 acks_received = 0;
    uint64 heartbeats_ok = 0;
    uint64 dropped_overflow = 0;
    uint64 errors = 0;
    uint64 bridge_events_routed = 0;
    uint64 bridge_events_shadow = 0;
    uint64 bridge_replies_received = 0;
    uint64 soul_mutations_sent = 0;
    uint64 domain_events_received = 0;
    uint64 llm_requests_sent = 0;
    uint64 llm_replies_received = 0;
    uint64 plans_received = 0;
    uint64 plan_cancels_received = 0;
    uint64 plan_reports_sent = 0;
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

bool RouteBridgeEvent(uint64 event_id, std::string const& event_type, std::string const& category,
                      std::string const& payload_json);
void DrainBridgeReplies(std::vector<std::string>& out_lines);
bool IsBridgeTransportAlive();

bool SendSoulMutation(uint64 bot_guid, std::string const& mutation_type, std::string const& player_name,
                      int32 delta, std::string const& summary, float importance,
                      std::string const& tier, std::string const& zone, std::string const& channel);
bool SendLlmDecisionRequest(std::string const& request_id, uint64 bot_guid, std::string const& bot_name,
                            std::string const& question, std::string const& reply_event,
                            std::string const& memory_scope, std::string const& player_name,
                            std::string const& choices_csv, std::string const& context_json);

bool SendPlanStatusReport(std::string const& plan_id, uint64 bot_guid, std::string const& bot_name,
                          std::string const& caller_name, std::string const& channel,
                          std::string const& status, uint32 step_index, std::string const& step_op,
                          std::string const& reason, std::string const& summary, bool report_to_player);

} // namespace HodesAnima::Transport
