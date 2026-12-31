/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef MOD_AI_COMPANION_LLM_H
#define MOD_AI_COMPANION_LLM_H

#include "AICompanionConfig.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace AICompanion
{
// Where a streaming reply lands. The worker thread appends, the world thread
// drains; neither touches game objects through it.
struct StreamSink
{
    std::mutex        Mutex;
    std::string       Pending;      // generated text not yet picked up
    std::string       Error;        // non-empty when the request failed
    bool              Done = false; // no more text will arrive

    // While Hold is set, new text goes to Held instead of Pending: the worker wants to check it
    // before the player sees any of it.
    bool        Hold = false;
    std::string Held;
    std::atomic<bool> Cancel{ false };

    // Set while a request is open: closes its connection. Cancel is noticed with the next piece only, and a
    // server still reading a long prompt sends none for seconds. Guarded by Mutex.
    std::function<void()> Interrupt;
};

struct ToolCall
{
    std::string Id;
    std::string Name;
    std::string Arguments; // JSON text as the model produced it
    std::string Result;    // filled in by the world thread
    std::string View;      // the result as the model reads it, when it differs (see ModelView)
    std::string Alone;     // the result as the model reads it that writes a test question's second answer alone
    bool        Usable = true; // false when the lookup could not be carried out (unknown name, bad arguments)
    bool        Offers = false; // it missed and still registered rows: the names it offers in place of the one asked
    std::string MissedName; // it missed because nothing has this name (LastMissedName); empty otherwise
    // AICompanion.StreamRows, on the last call of a round: what the player sees of the answer already and so what is
    // left to write (RowStream::Told), and whether that is a row at least.
    std::string Told;
    bool        SeesRows = false;
};

struct StreamResult
{
    std::string           Error;     // non-empty when the request failed
    std::string           Content;   // all text generated in this round
    std::vector<ToolCall> ToolCalls; // calls the model wants answered before it continues
    bool                  Truncated = false; // the model stopped because it ran out of tokens

    // For a failed request: the HTTP status (0 when there was no response), whether trying again
    // can help, and how long the server asked to wait, in seconds.
    int    Status = 0;
    bool   Transient = false;
    uint32_t RetryAfter = 0;

    // The stream was stopped because the time allowed for the whole question ran out. What had
    // arrived is in Content; a half-received lookup request is dropped.
    bool TimedOut = false;

    // Token counts as the server reported them; zero when it reports none.
    uint32_t PromptTokens = 0;
    uint32_t CachedTokens = 0;
    uint32_t CompletionTokens = 0;

    // How much reasoning the model sent in a field of its own, in bytes. It is not kept or shown;
    // the number tells whether the model reasoned at all.
    uint32_t ReasoningBytes = 0;

    // Milliseconds from the start of the call to the first piece the model generated (reasoning, text
    // or a lookup request): what the server spent on the prompt, apart from writing the reply. Zero
    // when nothing arrived.
    double FirstTokenMs = 0.0;
};

// Sends `body` (an OpenAI chat-completions request with "stream": true) and
// feeds content deltas into `sink` as they arrive, with a model's reasoning
// removed. Blocks until the stream ends, fails, sink.Cancel is set or
// `timeoutSeconds` pass without data. Does not set sink.Done: a round that ends
// in tool calls is not the end of the reply.
//
// A request field the server rejects as unsupported (temperature, max_tokens,
// stream_options) is dropped or renamed and the request sent again; the
// correction is remembered for that endpoint and model. Worker threads only: each keeps its connection to the
// server open for its next call.
// `timeoutSeconds` bounds the silence between two pieces; `totalSeconds` bounds the whole call,
// however steadily data keeps arriving; `connectSeconds` bounds the wait for the connection.
StreamResult StreamChat(Config const& config, nlohmann::json body, StreamSink& sink, uint32_t timeoutSeconds,
    uint32_t totalSeconds, uint32_t connectSeconds = 10);
}

#endif
