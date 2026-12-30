/* SPDX-License-Identifier: GPL-2.0-or-later */

// Console commands for testing the companion without a game client:
//   .aicompanion ask <character> <style> <question...>
//       <style> is the name of a style file; "default" is what a player's question gets (AICompanion.Answer, then
//       AICompanion.Style), "prose" an answer the model writes alone, whatever AICompanion.Answer says.
//   .aicompanion reset <character>
// Usable from the worldserver console and over SOAP.

#include "AICompanionChecks.h"
#include "AICompanionConfig.h"
#include "AICompanionSession.h"
#include "Chat.h"
#include "Config.h"
#include "ChatCommand.h"
#include "CommandScript.h"
#include "ObjectAccessor.h"
#include "Player.h"

#include <string>

using namespace Acore::ChatCommands;

namespace
{
class AICompanionCommandScript final : public CommandScript
{
public:
    AICompanionCommandScript() : CommandScript("AICompanionCommandScript") { }

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable companionTable =
        {
            { "ask",      HandleAsk,      SEC_ADMINISTRATOR, Console::Yes },
            { "reset",    HandleReset,    SEC_ADMINISTRATOR, Console::Yes },
            { "tool",     HandleTool,     SEC_ADMINISTRATOR, Console::Yes },
            { "selftest", HandleSelfTest, SEC_ADMINISTRATOR, Console::Yes },
            { "reload",   HandleReload,   SEC_ADMINISTRATOR, Console::Yes },
            { "replay",   HandleReplay,   SEC_ADMINISTRATOR, Console::Yes },
            { "record",   HandleRecord,   SEC_ADMINISTRATOR, Console::Yes }
        };

        static ChatCommandTable commandTable =
        {
            { "aicompanion", companionTable }
        };

        return commandTable;
    }

    static bool HandleAsk(ChatHandler* handler, std::string character, std::string style, Tail question)
    {
        Player* player = ObjectAccessor::FindPlayerByName(character);
        if (!player)
        {
            handler->SendErrorMessage("{} is not online.", character);
            return false;
        }

        if (question.empty())
        {
            handler->SendErrorMessage("Usage: .aicompanion ask <character> <style> <question>");
            return false;
        }

        handler->SendSysMessage(AICompanion::AskFromConsole(player, style, std::string(question)));
        return true;
    }

    // .aicompanion tool <character> <tool> [arguments as JSON]: the raw result of one lookup.
    // .aicompanion replay <style> <line> [path]: ask a recorded question again, with nobody online.
    static bool HandleReplay(ChatHandler* handler, std::string style, uint32 line, Tail path)
    {
        handler->SendSysMessage(AICompanion::ReplayFromConsole(style, line, std::string(path)));
        return true;
    }

    // .aicompanion record <character> <tool> [arguments]: save one lookup to the replay library.
    static bool HandleRecord(ChatHandler* handler, std::string character, std::string tool, Tail arguments)
    {
        Player* player = ObjectAccessor::FindPlayerByName(character);
        if (!player)
        {
            handler->SendErrorMessage("{} is not online.", character);
            return false;
        }

        handler->SendSysMessage(AICompanion::RecordFromConsole(player, tool, std::string(arguments)));
        return true;
    }

    // "-" as the character runs a lookup about the world with nobody online.
    static bool HandleTool(ChatHandler* handler, std::string character, std::string tool, Tail arguments)
    {
        Player* player = character == "-" ? nullptr : ObjectAccessor::FindPlayerByName(character);
        if (!player && character != "-")
        {
            handler->SendErrorMessage("{} is not online. Use - as the character for a lookup about the world.",
                character);
            return false;
        }

        handler->SendSysMessage(AICompanion::ToolFromConsole(player, tool, std::string(arguments)));
        return true;
    }

    // .aicompanion reload: read the config files again and apply the module's settings, then say
    // what is now in force, so a change that did not arrive is seen at once.
    static bool HandleReload(ChatHandler* handler)
    {
        sConfigMgr->Reload();
        AICompanion::LoadConfig();
        AICompanion::Config const config = AICompanion::GetConfig();
        handler->PSendSysMessage("AI companion settings reloaded: answer \"{}\", style \"{}\", temperature {}, "
            "thinking {}, model {}, EvalAlsoModel {}.",
            config.answerByModel ? "model" : config.answerBoth ? "both" : "rows", config.style,
            config.temperature, config.thinking ? "on" : "off", config.model, config.evalAlsoModel ? "on" : "off");
        return true;
    }

    static bool HandleSelfTest(ChatHandler* handler)
    {
        std::size_t passed = 0;
        for (std::string const& failure : AICompanion::RunSelfTests(passed))
            handler->PSendSysMessage("FAILED: {}", failure);

        handler->PSendSysMessage("{} checks passed.", passed);
        return true;
    }

    static bool HandleReset(ChatHandler* handler, std::string character)
    {
        Player* player = ObjectAccessor::FindPlayerByName(character);
        if (!player)
        {
            handler->SendErrorMessage("{} is not online.", character);
            return false;
        }

        AICompanion::ResetFromConsole(player);
        handler->SendSysMessage("Conversation cleared.");
        return true;
    }
};
}

void AddSC_ai_companion_commands()
{
    new AICompanionCommandScript();
}
