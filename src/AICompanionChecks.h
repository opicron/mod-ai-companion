/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef MOD_AI_COMPANION_CHECKS_H
#define MOD_AI_COMPANION_CHECKS_H

#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

// Checks on what the model wrote. Plain string work with no game state, so they can run on a
// worker thread and be tested without a world.
namespace AICompanion
{
// The [[kind:id]] and [[loc:zone:x:y]] markers in `answer` whose target does not occur anywhere in
// `shown` (the character state, the lookup results and the earlier conversation): ids the model
// made up. Returned without the brackets, each once.
std::vector<std::string> UnbackedMarkers(std::string_view answer, std::string_view shown);

// Whether the text promises a lookup ("Let me check...") instead of giving an answer.
bool AnnouncesLookup(std::string_view answer);

// Why an answer given without any lookup should not be shown, or empty when it is fine.
std::string UnbackedAnswerProblem(std::string_view answer, std::string_view shown);

// Removes a model's reasoning from the start of a streamed answer: one or more <think>...</think>
// blocks, and a closing tag left over on its own. Text after the answer has begun is never touched.
class ReasoningFilter
{
public:
    // Takes the next piece of the stream and returns what may be shown.
    std::string Feed(std::string_view piece);

    // Call when the stream ends: returns text that was kept back while it could still be a tag.
    std::string Finish();

private:
    enum class State { Start, Inside, Answer };

    State       _state = State::Start;
    std::string _kept;
};

// Whether an HTTP status (0 for "no response at all") is worth trying again: timeouts, rate
// limits and server-side failures, as opposed to a request the server will never accept.
bool IsTransientStatus(int status);

// The request field an HTTP 400/422 error body rejects as unsupported, one of "temperature",
// "max_tokens", "stream_options" or "chat_template_kwargs", or empty when the error is about
// something else.
std::string RejectedParameter(std::string_view errorBody);

// What is wrong with a tool call's arguments according to that tool's "parameters" schema, written
// for the model, or empty when they are acceptable. Lenient where the tools are: a number may come
// as text, and an empty value counts as left out.
std::string ArgumentProblem(nlohmann::json const& parameters, nlohmann::json const& arguments);

// Mistakes in the tool definitions themselves (a required field that is not declared, a tool
// without a name, ...). Empty when they are sound.
std::vector<std::string> ToolSchemaProblems(nlohmann::json const& definitions);

// Runs the built-in checks of the functions above. Returns one line per failure; `passed` receives
// the number of checks that held.
std::vector<std::string> RunSelfTests(std::size_t& passed);
}

#endif
