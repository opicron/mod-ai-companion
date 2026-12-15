/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "AICompanionConfig.h"

#include "AICompanionTools.h"
#include "Config.h"
#include "Log.h"

#include <algorithm>
#include <mutex>

namespace AICompanion
{
namespace
{
std::mutex g_configMutex;
Config     g_config;

char const* const DefaultSystemPrompt =
    "You are an in-game advisor for World of Warcraft: Wrath of the Lich King, patch 3.3.5a. "
    "Help the player with quests, dungeons, talents, gear and professions. Use the character "
    "state below. If you are not sure about a specific item, quest or number, say so instead "
    "of guessing. You cannot perform actions in the game, only advise. Reply in plain text "
    "without markdown. Be concise.";
}

void LoadConfig()
{
    Config c;
    c.enabled         = sConfigMgr->GetOption<bool>("AICompanion.Enable", true);
    c.url             = sConfigMgr->GetOption<std::string>("AICompanion.Url",
                            "http://127.0.0.1:8000/v1/chat/completions");
    c.model           = sConfigMgr->GetOption<std::string>("AICompanion.Model", "local-model");
    c.apiKey          = sConfigMgr->GetOption<std::string>("AICompanion.ApiKey", "");
    c.maxTokens       = sConfigMgr->GetOption<uint32>("AICompanion.MaxTokens", 700);
    c.temperature     = sConfigMgr->GetOption<float>("AICompanion.Temperature", 0.5f);
    c.timeoutSeconds  = sConfigMgr->GetOption<uint32>("AICompanion.TimeoutSeconds", 30);
    c.workers         = sConfigMgr->GetOption<uint32>("AICompanion.Workers", 2);
    c.maxQueue        = sConfigMgr->GetOption<uint32>("AICompanion.MaxQueue", 8);
    c.flushIntervalMs = sConfigMgr->GetOption<uint32>("AICompanion.FlushIntervalMs", 200);
    c.historyTurns    = sConfigMgr->GetOption<uint32>("AICompanion.HistoryTurns", 6);
    c.cooldownSeconds = sConfigMgr->GetOption<uint32>("AICompanion.CooldownSeconds", 2);
    c.maxRequestChars = sConfigMgr->GetOption<uint32>("AICompanion.MaxRequestChars", 1000);
    c.systemPrompt    = sConfigMgr->GetOption<std::string>("AICompanion.SystemPrompt", DefaultSystemPrompt);
    c.guidesDir       = sConfigMgr->GetOption<std::string>("AICompanion.GuidesDir", "");
    c.stylesDir       = sConfigMgr->GetOption<std::string>("AICompanion.StylesDir", "");
    c.style           = sConfigMgr->GetOption<std::string>("AICompanion.Style", "");
    c.evalFile        = sConfigMgr->GetOption<std::string>("AICompanion.EvalFile", "");
    c.travelEnabled   = sConfigMgr->GetOption<bool>("AICompanion.Travel.Enable", false);
    c.travelMinSecurity = sConfigMgr->GetOption<uint32>("AICompanion.Travel.MinSecurity", 2);
    c.debug           = sConfigMgr->GetOption<bool>("AICompanion.Debug", false);

    c.maxTokens       = std::clamp<uint32_t>(c.maxTokens, 16, 8192);
    c.timeoutSeconds  = std::clamp<uint32_t>(c.timeoutSeconds, 3, 600);
    c.workers         = std::clamp<uint32_t>(c.workers, 1, 16);
    c.flushIntervalMs = std::clamp<uint32_t>(c.flushIntervalMs, 50, 2000);
    c.historyTurns    = std::min<uint32_t>(c.historyTurns, 50);
    c.maxRequestChars = std::clamp<uint32_t>(c.maxRequestChars, 50, 4000);
    if (c.systemPrompt.empty())
        c.systemPrompt = DefaultSystemPrompt;

    LOG_INFO("server.loading", "mod-ai-companion: {} (url {}, model {})",
        c.enabled ? "enabled" : "disabled", c.url, c.model);
    LoadGuides(c.guidesDir);

    std::lock_guard<std::mutex> guard(g_configMutex);
    g_config = std::move(c);
}

Config GetConfig()
{
    std::lock_guard<std::mutex> guard(g_configMutex);
    return g_config;
}
}
