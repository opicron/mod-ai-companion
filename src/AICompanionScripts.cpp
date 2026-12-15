/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "AICompanionConfig.h"
#include "AICompanionProtocol.h"
#include "AICompanionSession.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"

#include <string>
#include <string_view>

namespace
{
class AICompanionWorldScript final : public WorldScript
{
public:
    AICompanionWorldScript() : WorldScript("AICompanionWorldScript",
        {WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_STARTUP, WORLDHOOK_ON_UPDATE, WORLDHOOK_ON_SHUTDOWN}) { }

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        AICompanion::LoadConfig();
    }

    void OnStartup() override
    {
        AICompanion::Start();
    }

    void OnUpdate(uint32 diff) override
    {
        AICompanion::Update(diff);
    }

    void OnShutdown() override
    {
        AICompanion::Stop();
    }
};

class AICompanionPlayerScript final : public PlayerScript
{
public:
    AICompanionPlayerScript() : PlayerScript("AICompanionPlayerScript",
        {PLAYERHOOK_CAN_PLAYER_USE_PRIVATE_CHAT, PLAYERHOOK_ON_LOGOUT}) { }

    // The addon whispers itself with our prefix; such messages are consumed here and never delivered.
    bool OnPlayerCanUseChat(Player* player, uint32 type, uint32 language, std::string& message,
        Player* receiver) override
    {
        if (language != LANG_ADDON || message.compare(0, AICompanion::EnvelopeLength, AICompanion::Envelope) != 0)
            return true;

        if (player && receiver == player && type == CHAT_MSG_WHISPER)
            AICompanion::HandleMessage(player, std::string_view(message).substr(AICompanion::EnvelopeLength));

        return false;
    }

    void OnPlayerLogout(Player* player) override
    {
        AICompanion::OnLogout(player);
    }
};
}

void AddSC_ai_companion()
{
    new AICompanionWorldScript();
    new AICompanionPlayerScript();
}
