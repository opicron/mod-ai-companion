/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef MOD_AI_COMPANION_CONFIG_H
#define MOD_AI_COMPANION_CONFIG_H

#include <cstdint>
#include <string>
#include <string_view>

namespace AICompanion
{
struct Config
{
    bool        enabled = true;
    std::string url;
    std::string model;
    std::string apiKey;
    uint32_t    maxTokens = 700;
    float       temperature = 0.5f;
    uint32_t    timeoutSeconds = 30;
    uint32_t    deadlineSeconds = 120;
    uint32_t    retries = 2;
    bool        thinking = false;
    bool        thinkingFirstCallOnly = false; // reason only before the first model call of a question
    uint32_t    thinkingTokens = 1500;
    std::string thinkingEffort = "low";        // reasoning_effort sent where the model is to reason
    bool        primeCache = false; // send the unchanging start of the request on its own before a question
    uint32_t    primeIdleSeconds = 0; // send it once when no question followed an answer for so long; 0: never
    uint32_t    cacheBlockTokens = 0; // the model server's cache block, for the filler (FillerTokens); 0: no filler
    uint32_t    workers = 2;
    uint32_t    maxQueue = 8;
    uint32_t    flushIntervalMs = 200;
    uint32_t    historyTurns = 6;
    bool        historyInQuestion = false; // the earlier turns go as text into the question's message
    uint32_t    cooldownSeconds = 2;
    uint32_t    maxRequestChars = 1000;
    std::string systemPrompt;
    std::string guidesDir;
    std::string stylesDir;
    std::string style;
    bool        answerByModel = false; // AICompanion.Answer "model": the model writes the whole answer (style "prose")
    bool        answerBoth = false;    // AICompanion.Answer "both": rows, then the model-written answer under them
    bool        secondContinues = false; // that second answer goes on behind the row answer, in the same conversation
    std::string compactTools; // experiment: compact tools that stand in for several lookups ("me,route")
    bool        shortDefinitions = false; // the lookups offered with their short descriptions (ToolDefinitionsFor)
    bool        compose = true; // a complete rows answer is put together by the composer (AICompanionCompose.h)
    bool        streamRows = false; // a rows answer goes out while the model writes it (RowStream), style "rows-stream"
    std::string evalFile;
    bool        evalAlsoModel = false; // a console question answered with rows gets a model-written answer as well
    bool        travelEnabled = false;
    uint32_t    travelMinSecurity = 2;
    bool        debug = false;
};

// Puts one of the values of AICompanion.Answer ("rows", "model", "both") into `config`. False, and nothing changed, for
// any other. It decides which calls a question makes: only "both" makes one for a second answer.
bool SetAnswer(Config& config, std::string_view answer);

// The value `config` holds.
char const* AnswerName(Config const& config);

// "https://host:port" of a URL: what may be written to a log.
std::string UrlOrigin(std::string const& url);

// Reads worldserver config. World thread only.
void LoadConfig();

// Returns a copy, so worker threads never observe a reload half-way.
Config GetConfig();
}

#endif
