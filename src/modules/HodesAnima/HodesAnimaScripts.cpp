#include "HodesAnimaMovement.h"

#include "Log.h"
#include "ScriptMgr.h"

#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
#include "PlayerbotMovement.h"
#endif

namespace {

class hodes_anima_world : public WorldScript
{
public:
    hodes_anima_world() : WorldScript("hodes_anima_world") { }

    void OnConfigLoad(bool /*reload*/) override
    {
        HodesAnima::Movement::ReloadConfig();
    }

    void OnWorldInitialized() override
    {
        HodesAnima::Movement::ReloadConfig();
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        Playerbot::BotMovement::RegisterRouteModifier(&HodesAnima::Movement::ApplyRouteVariation);
        Playerbot::BotMovement::RegisterJumpRateModifier(&HodesAnima::Movement::ModifyJumpRate);
        Playerbot::BotMovement::RegisterMovePauseHook(&HodesAnima::Movement::IsChatPaused);
#endif
        TC_LOG_INFO("server.loading",
            "[HodesAnima] Module initialized (Movement.Enable={}, RoadLateralMaxYards={:.2f}, JumpPersonality={}, FaceOnChat={})",
            HodesAnima::Movement::IsEnabled(),
            HodesAnima::Movement::RoadLateralMaxYards(),
            HodesAnima::Movement::IsJumpPersonalityEnabled(),
            HodesAnima::Movement::IsFaceOnChatEnabled());
    }
};

class hodes_anima_player : public PlayerScript
{
public:
    hodes_anima_player() : PlayerScript("hodes_anima_player") { }

    void OnChat(Player* player, uint32 type, uint32 /*lang*/, std::string& /*msg*/) override
    {
        HodesAnima::Movement::OnPlayerSpoke(player, type, nullptr);
    }

    void OnChat(Player* player, uint32 type, uint32 /*lang*/, std::string& /*msg*/, Player* receiver) override
    {
        HodesAnima::Movement::OnPlayerSpoke(player, type, receiver);
    }
};

} // namespace

void AddSC_hodes_anima()
{
    new hodes_anima_world();
    new hodes_anima_player();
}
