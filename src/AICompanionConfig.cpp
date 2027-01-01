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

std::string UrlOrigin(std::string const& url)
{
    std::size_t const scheme = url.find("://");
    if (scheme == std::string::npos)
        return "(not a URL)";

    std::size_t const hostStart = scheme + 3;
    std::size_t const pathStart = url.find('/', hostStart);
    std::string host = url.substr(hostStart, pathStart == std::string::npos ? std::string::npos
                                                                            : pathStart - hostStart);
    if (std::size_t const at = host.rfind('@'); at != std::string::npos)
        host.erase(0, at + 1);

    return url.substr(0, hostStart) + host;
}

bool SetAnswer(Config& config, std::string_view answer)
{
    if (answer != "rows" && answer != "model" && answer != "both")
        return false;

    config.answerByModel = answer == "model";
    config.answerBoth = answer == "both";
    return true;
}

char const* AnswerName(Config const& config)
{
    return config.answerByModel ? "model" : config.answerBoth ? "both" : "rows";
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
    c.temperature     = sConfigMgr->GetOption<float>("AICompanion.Temperature", 0.0f);
    c.timeoutSeconds  = sConfigMgr->GetOption<uint32>("AICompanion.TimeoutSeconds", 30);
    c.deadlineSeconds = sConfigMgr->GetOption<uint32>("AICompanion.RequestDeadlineSeconds", 120);
    c.retries         = sConfigMgr->GetOption<uint32>("AICompanion.Retries", 2);
    c.thinking        = sConfigMgr->GetOption<bool>("AICompanion.Thinking", false);
    c.thinkingFirstCallOnly = sConfigMgr->GetOption<bool>("AICompanion.ThinkingFirstCallOnly", false);
    c.thinkingTokens  = sConfigMgr->GetOption<uint32>("AICompanion.ThinkingTokens", 1500);
    c.thinkingEffort  = sConfigMgr->GetOption<std::string>("AICompanion.ThinkingEffort", "low");
    c.primeCache      = sConfigMgr->GetOption<bool>("AICompanion.PrimeCache", false);
    c.primeIdleSeconds = sConfigMgr->GetOption<uint32>("AICompanion.PrimeCacheIdleSeconds", 0);
    c.cacheBlockTokens = sConfigMgr->GetOption<uint32>("AICompanion.CacheBlockTokens", 0);
    c.workers         = sConfigMgr->GetOption<uint32>("AICompanion.Workers", 2);
    c.maxQueue        = sConfigMgr->GetOption<uint32>("AICompanion.MaxQueue", 8);
    c.flushIntervalMs = sConfigMgr->GetOption<uint32>("AICompanion.FlushIntervalMs", 200);
    c.historyTurns    = sConfigMgr->GetOption<uint32>("AICompanion.HistoryTurns", 6);
    c.historyInQuestion = sConfigMgr->GetOption<bool>("AICompanion.HistoryInQuestion", false);
    c.cooldownSeconds = sConfigMgr->GetOption<uint32>("AICompanion.CooldownSeconds", 2);
    c.maxRequestChars = sConfigMgr->GetOption<uint32>("AICompanion.MaxRequestChars", 1000);
    c.systemPrompt    = sConfigMgr->GetOption<std::string>("AICompanion.SystemPrompt", DefaultSystemPrompt);
    c.guidesDir       = sConfigMgr->GetOption<std::string>("AICompanion.GuidesDir", "");
    c.stylesDir       = sConfigMgr->GetOption<std::string>("AICompanion.StylesDir", "");
    c.style           = sConfigMgr->GetOption<std::string>("AICompanion.Style", "");
    std::string const answer = sConfigMgr->GetOption<std::string>("AICompanion.Answer", "rows");
    c.secondContinues = sConfigMgr->GetOption<bool>("AICompanion.SecondAnswerContinues", false);
    c.compactTools    = sConfigMgr->GetOption<std::string>("AICompanion.CompactTools", "me,route,nearby,find,explain");
    c.shortDefinitions = sConfigMgr->GetOption<bool>("AICompanion.ShortDefinitions", false);
    c.compose         = sConfigMgr->GetOption<bool>("AICompanion.Compose", true);
    c.streamRows      = sConfigMgr->GetOption<bool>("AICompanion.StreamRows", false);
    c.evalFile        = sConfigMgr->GetOption<std::string>("AICompanion.EvalFile", "");
    c.evalAlsoModel   = sConfigMgr->GetOption<bool>("AICompanion.EvalAlsoModel", false);
    c.travelEnabled   = sConfigMgr->GetOption<bool>("AICompanion.Travel.Enable", false);
    c.travelMinSecurity = sConfigMgr->GetOption<uint32>("AICompanion.Travel.MinSecurity", 2);
    c.debug           = sConfigMgr->GetOption<bool>("AICompanion.Debug", false);

    c.maxTokens       = std::clamp<uint32_t>(c.maxTokens, 16, 8192);
    c.timeoutSeconds  = std::clamp<uint32_t>(c.timeoutSeconds, 3, 600);
    c.deadlineSeconds = std::clamp<uint32_t>(c.deadlineSeconds, 10, 3600);
    c.retries         = std::min<uint32_t>(c.retries, 5);
    c.thinkingTokens  = std::min<uint32_t>(c.thinkingTokens, 16000);
    c.primeIdleSeconds = std::min<uint32_t>(c.primeIdleSeconds, 3600);
    c.cacheBlockTokens = std::min<uint32_t>(c.cacheBlockTokens, 2048);
    c.workers         = std::clamp<uint32_t>(c.workers, 1, 16);
    c.flushIntervalMs = std::clamp<uint32_t>(c.flushIntervalMs, 50, 2000);
    c.historyTurns    = std::min<uint32_t>(c.historyTurns, 50);
    c.maxRequestChars = std::clamp<uint32_t>(c.maxRequestChars, 50, 4000);
    if (c.systemPrompt.empty())
        c.systemPrompt = DefaultSystemPrompt;

    // Any other value is a typing mistake: it is said here, once for each load, and counts as "rows".
    if (!SetAnswer(c, answer))
        LOG_ERROR("module.aicompanion", "mod-ai-companion: AICompanion.Answer is \"{}\", which is none of \"rows\", "
            "\"model\" and \"both\"; answers are written as rows", answer);

    // Only where the endpoint is: a gateway URL can carry a key in its path or before an "@".
    LOG_INFO("server.loading", "mod-ai-companion: {} (endpoint {}, model {})",
        c.enabled ? "enabled" : "disabled", UrlOrigin(c.url), c.model);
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
