#include "Movement/HodesAnimaMovement.h"
#include "Runtime/AnimaPythonRuntime.h"

#include "Config.h"
#include "GameTime.h"
#include "Log.h"
#include "Map.h"
#include "Player.h"
#include "Random.h"
#include "SharedDefines.h"
#include "WorldSession.h"

#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
#include "PlayerbotMovement.h"
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace HodesAnima::Movement {

namespace {

std::atomic<bool> g_enabled{ false };
std::atomic<float> g_roadLateralMaxYards{ 0.9f };
std::atomic<float> g_strafeAmplitudeYards{ 0.65f };
std::atomic<uint32> g_minRoutePoints{ 4u };

std::atomic<bool> g_jumpPersonalityEnabled{ false };
std::atomic<uint32> g_jumpQuietPct{ 35u };
std::atomic<float> g_jumpMinScale{ 0.25f };
std::atomic<float> g_jumpMaxScale{ 1.6f };

std::atomic<bool> g_faceOnChatEnabled{ false };
std::atomic<float> g_faceOnChatMaxRange{ 18.0f };
std::atomic<uint32> g_faceOnChatSayChancePct{ 85u };
std::atomic<uint32> g_faceOnChatPauseSec{ 5u };

std::mutex g_chatPauseMutex;
std::unordered_map<uint64, uint32> g_chatPauseUntilMs;

uint64 SplitMix64(uint64 x)
{
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}

// Preferência lateral determinística por personagem em [-1.0, +1.0], quebrando filas indianas.
float BotLateralBias(uint64 guidCounter)
{
    uint64 const h = SplitMix64(guidCounter);
    double const unit = double(h & 0xFFFFULL) / 65535.0;
    return float(unit * 2.0 - 1.0);
}

void TryFaceSpeaker(Player* bot, Player* speaker, float maxRange)
{
    if (!bot || !speaker || bot == speaker || !bot->IsInWorld())
        return;

    WorldSession const* sess = bot->GetSession();
    if (!sess || !sess->IsBot())
        return;

    if (!bot->IsAlive() || bot->IsInCombat() || bot->IsInWater() || bot->IsFlying() ||
        bot->IsInFlight() || bot->GetTransport() != nullptr || bot->IsNonMeleeSpellCast(false))
        return;

    if (!bot->IsWithinDistInMap(speaker, maxRange))
        return;

    uint32 const pauseSec = g_faceOnChatPauseSec.load(std::memory_order_acquire);
    if (pauseSec > 0)
    {
        uint32 const untilMs = GameTime::GetGameTimeMS() + pauseSec * 1000u;
        std::lock_guard<std::mutex> lock(g_chatPauseMutex);
        if (g_chatPauseUntilMs.size() > 1024)
            g_chatPauseUntilMs.clear();
        g_chatPauseUntilMs[bot->GetGUID().GetCounter()] = untilMs;
    }

    bot->StopMoving();
    bot->SetFacingToObject(speaker, /*force*/ true);
    TC_LOG_INFO("playerbot.v2", "[HodesAnima][face_on_chat] {} paused {}s facing {}", bot->GetName(), pauseSec, speaker->GetName());
}

} // namespace

bool IsChatPaused(Player* p)
{
    if (!p)
        return false;

    uint64 const guid = p->GetGUID().GetCounter();
    uint32 const now = GameTime::GetGameTimeMS();

    std::lock_guard<std::mutex> lock(g_chatPauseMutex);
    auto it = g_chatPauseUntilMs.find(guid);
    if (it == g_chatPauseUntilMs.end())
        return false;

    if (!p->IsAlive() || p->IsInCombat() || now >= it->second)
    {
        g_chatPauseUntilMs.erase(it);
        return false;
    }

    return true;
}

void ReloadConfig()
{
    bool const enabled = sConfigMgr->GetBoolDefault("Playerbot.HodesAnima.Movement.Enable", false);
    float const maxYards = std::clamp(sConfigMgr->GetFloatDefault("Playerbot.HodesAnima.Movement.RoadLateralMaxYards", 0.9f), 0.0f, 4.0f);
    float const strafeAmp = std::clamp(sConfigMgr->GetFloatDefault("Playerbot.HodesAnima.Movement.StrafeAmplitudeYards", 0.65f), 0.0f, 2.0f);
    uint32 const minPts = uint32(std::max(3, sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Movement.MinRoutePoints", 4)));

    bool const jumpEnabled = sConfigMgr->GetBoolDefault("Playerbot.HodesAnima.Movement.JumpPersonality.Enable", false);
    uint32 const quietPct = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Movement.JumpQuietPct", 35), 0, 100));
    float minScale = std::clamp(sConfigMgr->GetFloatDefault("Playerbot.HodesAnima.Movement.JumpMinScale", 0.25f), 0.0f, 3.0f);
    float maxScale = std::clamp(sConfigMgr->GetFloatDefault("Playerbot.HodesAnima.Movement.JumpMaxScale", 1.6f), 0.0f, 3.0f);
    if (maxScale < minScale)
        std::swap(minScale, maxScale);

    bool const faceEnabled = sConfigMgr->GetBoolDefault("Playerbot.HodesAnima.Social.FaceOnChat.Enable", false);
    float const faceRange = std::clamp(sConfigMgr->GetFloatDefault("Playerbot.HodesAnima.Social.FaceOnChat.MaxRange", 18.0f), 2.0f, 40.0f);
    uint32 const sayChance = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Social.FaceOnChat.SayChancePct", 85), 0, 100));
    uint32 const pauseSec = uint32(std::clamp(sConfigMgr->GetIntDefault("Playerbot.HodesAnima.Social.FaceOnChat.PauseSec", 5), 0, 15));

    g_enabled.store(enabled, std::memory_order_release);
    g_roadLateralMaxYards.store(maxYards, std::memory_order_release);
    g_strafeAmplitudeYards.store(strafeAmp, std::memory_order_release);
    g_minRoutePoints.store(minPts, std::memory_order_release);

    g_jumpPersonalityEnabled.store(jumpEnabled, std::memory_order_release);
    g_jumpQuietPct.store(quietPct, std::memory_order_release);
    g_jumpMinScale.store(minScale, std::memory_order_release);
    g_jumpMaxScale.store(maxScale, std::memory_order_release);

    g_faceOnChatEnabled.store(faceEnabled, std::memory_order_release);
    g_faceOnChatMaxRange.store(faceRange, std::memory_order_release);
    g_faceOnChatSayChancePct.store(sayChance, std::memory_order_release);
    g_faceOnChatPauseSec.store(pauseSec, std::memory_order_release);
}

bool IsEnabled()
{
    return g_enabled.load(std::memory_order_acquire);
}

float RoadLateralMaxYards()
{
    return g_roadLateralMaxYards.load(std::memory_order_acquire);
}

bool IsJumpPersonalityEnabled()
{
    return g_jumpPersonalityEnabled.load(std::memory_order_acquire);
}

bool IsFaceOnChatEnabled()
{
    return g_faceOnChatEnabled.load(std::memory_order_acquire);
}

bool ApplyRouteVariation(Player* p, std::vector<G3D::Vector3>& pts, bool /*run*/)
{
    // Mantém o bot parado olhando para quem falou durante a janela de pausa (libera se entrar em combate).
    if (IsChatPaused(p))
        return false;

#ifndef HODES_ANIMA_WITH_PLAYERBOT_V2
    (void)pts;
    return true;
#else
    if (!g_enabled.load(std::memory_order_acquire))
        return true;

    float const maxYards = g_roadLateralMaxYards.load(std::memory_order_acquire);
    float const strafeAmp = g_strafeAmplitudeYards.load(std::memory_order_acquire);
    if (maxYards <= 0.05f && strafeAmp <= 0.05f)
        return true;

    if (!p || !p->IsInWorld())
        return true;

    uint32 const minPts = g_minRoutePoints.load(std::memory_order_acquire);
    if (pts.size() < minPts)
        return true;

    if (p->IsInCombat() || p->IsInWater() || p->IsFlying() || p->GetTransport() != nullptr)
        return true;

    Map const* map = p->GetMap();
    if (!map || map->Instanceable())
        return true;

    // Distância acumulada para envelope suave (zero nas pontas, pico no meio) e micro-strafe ao longo da rota.
    std::vector<float> cumDist(pts.size(), 0.0f);
    for (size_t i = 1; i < pts.size(); ++i)
        cumDist[i] = cumDist[i - 1] + std::hypot(pts[i].x - pts[i - 1].x, pts[i].y - pts[i - 1].y);
    float const totalDist = cumDist.back();
    if (totalDist < 1.0f)
        return true;

    uint64 const guid = p->GetGUID().GetCounter();
    float const bias = BotLateralBias(guid) * maxYards;
    uint64 const destHash = uint64(int64(pts.back().x * 2.0f) & 0xFFFFFFFFLL) ^ (uint64(int64(pts.back().y * 2.0f) & 0xFFFFFFFFLL) << 32);
    uint64 const routeSeed = SplitMix64(guid ^ destHash);
    float const phase = float((routeSeed & 0xFFFFULL) / 65535.0 * 2.0 * M_PI);
    float const strafeSign = (routeSeed & 0x10000ULL) ? 1.0f : -1.0f;
    float const freq = float(2.0 * M_PI / 18.0);
    float const maxTotal = maxYards + strafeAmp;

    PhaseShift const& phaseShift = p->GetPhaseShift();

    // Preserva pts.front() e pts.back() intactos; desloca apenas pontos intermediários seguros em trechos suaves.
    for (size_t i = 1; i + 1 < pts.size(); ++i)
    {
        float const prevDx = pts[i].x - pts[i - 1].x;
        float const prevDy = pts[i].y - pts[i - 1].y;
        float const nextDx = pts[i + 1].x - pts[i].x;
        float const nextDy = pts[i + 1].y - pts[i].y;
        float const prevLen = std::hypot(prevDx, prevDy);
        float const nextLen = std::hypot(nextDx, nextDy);
        if (prevLen < 1.5f || nextLen < 1.5f)
            continue;

        // Não desloca em curvas fechadas/portas (> ~32°).
        float const cosAngle = (prevDx * nextDx + prevDy * nextDy) / (prevLen * nextLen);
        if (cosAngle < 0.85f)
            continue;

        float const dx = pts[i + 1].x - pts[i - 1].x;
        float const dy = pts[i + 1].y - pts[i - 1].y;
        float const len = std::hypot(dx, dy);
        if (len < 0.5f)
            continue;

        float const t = cumDist[i] / totalDist;
        float const envelope = std::sin(float(M_PI) * t);
        float const wave = strafeSign * strafeAmp * std::sin(cumDist[i] * freq + phase);
        float const maxSafe = 0.25f * std::min(prevLen, nextLen);
        float const rawOffset = std::clamp(std::clamp(bias + wave, -maxTotal, maxTotal) * envelope, -maxSafe, maxSafe);
        if (std::fabs(rawOffset) <= 0.05f)
            continue;

        float const nx = -dy / len;
        float const ny = dx / len;

        for (float factor : { 1.0f, 0.5f })
        {
            float const offset = rawOffset * factor;
            float const cx = pts[i].x + nx * offset;
            float const cy = pts[i].y + ny * offset;

            float cz = pts[i].z;
            if (!Playerbot::BotMovement::ProbeGround(p, cx, cy, pts[i].z, cz))
                continue;

            if (std::fabs(cz - pts[i].z) > 1.0f)
                continue;

            if (!map->isInLineOfSight(phaseShift, pts[i].x, pts[i].y, pts[i].z + 1.0f, cx, cy, cz + 1.0f, LINEOFSIGHT_ALL_CHECKS, VMAP::ModelIgnoreFlags::Nothing))
                continue;

            pts[i] = G3D::Vector3(cx, cy, cz);
            break;
        }
    }

    return true;
#endif
}

float ModifyJumpRate(Player* p, float baseRate)
{
    if (!g_jumpPersonalityEnabled.load(std::memory_order_acquire) || !p || baseRate <= 0.0f)
        return baseRate;

    // ADR-013 A3: consultar política não-bloqueante do runtime Python (fallback nativo abaixo)
    bool const in_inst = p->GetMap() && p->GetMap()->Instanceable();
    if (!in_inst)
    {
        float py_scale = 1.0f;
        std::string cls_name;
        if (HodesAnima::Runtime::QueryMovementJumpScale(
                p->GetGUID().GetCounter(), p->GetName(), cls_name, baseRate, false, py_scale))
            return baseRate * std::clamp(py_scale, 0.0f, 3.0f);
    }

    uint64 const h = SplitMix64(p->GetGUID().GetCounter() ^ 0x9E3779B97F4A7C15ULL);
    uint32 const quietRoll = uint32(h % 100ULL);
    if (quietRoll < g_jumpQuietPct.load(std::memory_order_acquire))
        return 0.0f;

    float const minScale = g_jumpMinScale.load(std::memory_order_acquire);
    float const maxScale = g_jumpMaxScale.load(std::memory_order_acquire);
    double const unit = double((h >> 16) & 0xFFFFULL) / 65535.0;
    float const scale = float(minScale + (maxScale - minScale) * unit);
    return baseRate * scale;
}

void OnPlayerSpoke(Player* speaker, uint32 chatType, Player* whisperReceiver)
{
    if (!g_faceOnChatEnabled.load(std::memory_order_acquire))
        return;

    if (!speaker || !speaker->IsInWorld())
        return;

    WorldSession const* speakerSess = speaker->GetSession();
    if (!speakerSess || speakerSess->IsBot())
        return;

    Map const* map = speaker->GetMap();
    if (!map || map->Instanceable())
        return;

    float const maxRange = g_faceOnChatMaxRange.load(std::memory_order_acquire);

    if (whisperReceiver)
    {
        if (chatType == CHAT_MSG_WHISPER)
            TryFaceSpeaker(whisperReceiver, speaker, maxRange);
        return;
    }

    if (chatType != CHAT_MSG_SAY)
        return;

    uint32 const sayChancePct = g_faceOnChatSayChancePct.load(std::memory_order_acquire);
    if (sayChancePct == 0)
        return;

    Map::PlayerList const& players = map->GetPlayers();
    for (auto const& itr : players)
    {
        Player* candidate = itr.GetSource();
        if (!candidate || candidate == speaker)
            continue;
        if (!candidate->IsWithinDistInMap(speaker, 10.0f) && urand(0, 99) >= sayChancePct)
            continue;
        TryFaceSpeaker(candidate, speaker, maxRange);
    }
}

} // namespace HodesAnima::Movement
