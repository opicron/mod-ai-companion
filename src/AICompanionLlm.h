/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef MOD_AI_COMPANION_LLM_H
#define MOD_AI_COMPANION_LLM_H

#include "AICompanionConfig.h"

#include <atomic>
#include <mutex>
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
    std::atomic<bool> Cancel{ false };
};

struct ToolCall
{
    std::string Id;
    std::string Name;
    std::string Arguments; // JSON text as the model produced it
    std::string Result;    // filled in by the world thread
};

struct StreamResult
{
    std::string           Error;     // non-empty when the request failed
    std::string           Content;   // all text generated in this round
    std::vector<ToolCall> ToolCalls; // calls the model wants answered before it continues
};

// Sends `body` (an OpenAI chat-completions request with "stream": true) and
// feeds content deltas into `sink` as they arrive. Blocks until the stream
// ends, fails or sink.Cancel is set. Does not set sink.Done: a round that ends
// in tool calls is not the end of the reply. Worker threads only.
StreamResult StreamChat(Config const& config, std::string const& body, StreamSink& sink);
}

#endif
