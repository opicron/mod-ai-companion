/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "AICompanionLlm.h"
#include "AICompanionChecks.h"
#include "Log.h"

// Other modules bundle their own cpp-httplib, possibly another version, and
// all modules link into one target. Renaming the namespace keeps the copies
// apart.
#define httplib aicompanion_httplib
#ifdef AICOMPANION_HTTPS
#define CPPHTTPLIB_OPENSSL_SUPPORT
#endif
#include "httplib.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <string_view>
#include <utility>
#include <vector>

namespace AICompanion
{
namespace
{
struct ParsedUrl
{
    bool        Valid = false;
    bool        Secure = false;
    std::string Host;
    int         Port = 80;
    std::string Path = "/";
};

ParsedUrl ParseHttpUrl(std::string const& url)
{
    ParsedUrl out;
    constexpr std::string_view plain = "http://";
    constexpr std::string_view secure = "https://";
    out.Secure = url.compare(0, secure.size(), secure) == 0;
    if (!out.Secure && url.compare(0, plain.size(), plain) != 0)
        return out;

    if (out.Secure)
        out.Port = 443;

    std::size_t const hostStart = out.Secure ? secure.size() : plain.size();
    std::size_t const pathStart = url.find('/', hostStart);
    std::string authority = url.substr(hostStart, pathStart == std::string::npos ? std::string::npos
                                                                               : pathStart - hostStart);
    if (pathStart != std::string::npos)
        out.Path = url.substr(pathStart);

    std::size_t const colon = authority.rfind(':');
    if (colon != std::string::npos)
    {
        out.Port = std::atoi(authority.c_str() + colon + 1);
        authority.resize(colon);
    }

    out.Host = authority;
    out.Valid = !out.Host.empty() && out.Port > 0 && out.Port <= 65535;
    return out;
}

// Incremental Server-Sent-Events reader for OpenAI-style streams.
class SseReader
{
public:
    explicit SseReader(StreamSink& sink) : _sink(sink) { }

    void Feed(char const* data, std::size_t length)
    {
        // Keep the start of the body: on an HTTP error it is the error text, not an event stream.
        if (_head.size() < MaxHead)
            _head.append(data, std::min(length, MaxHead - _head.size()));

        _buffer.append(data, length);
        std::size_t start = 0;
        for (;;)
        {
            std::size_t const end = _buffer.find('\n', start);
            if (end == std::string::npos)
                break;

            std::string_view line(_buffer.data() + start, end - start);
            if (!line.empty() && line.back() == '\r')
                line.remove_suffix(1);

            // An event with a field of an unexpected type is skipped, not allowed to end the answer.
            try
            {
                HandleLine(line);
            }
            catch (nlohmann::json::exception const&)
            {
            }

            start = end + 1;
        }

        _buffer.erase(0, start);
    }

    std::string& Content() { return _content; }
    std::vector<ToolCall>& ToolCalls() { return _toolCalls; }
    std::string const& Head() const { return _head; }
    std::string const& StreamError() const { return _streamError; }
    bool Truncated() const { return _truncated; }

private:
    void HandleLine(std::string_view line)
    {
        constexpr std::string_view prefix = "data:";
        if (line.compare(0, prefix.size(), prefix) != 0)
            return;

        line.remove_prefix(prefix.size());
        while (!line.empty() && line.front() == ' ')
            line.remove_prefix(1);

        if (line.empty() || line == "[DONE]")
            return;

        nlohmann::json const event = nlohmann::json::parse(line, nullptr, false);
        if (!event.is_object())
            return;

        if (auto const error = event.find("error"); error != event.end())
        {
            _streamError = error->is_object() ? error->value("message", "stream error") : "stream error";
            return;
        }

        // Sent once at the end, in an event of its own, when the request asked for it.
        if (auto const usage = event.find("usage"); usage != event.end() && usage->is_object())
        {
            _promptTokens = usage->value("prompt_tokens", 0u);
            _completionTokens = usage->value("completion_tokens", 0u);
            if (auto const details = usage->find("prompt_tokens_details"); details != usage->end()
                && details->is_object())
                _cachedTokens = details->value("cached_tokens", 0u);
        }

        auto const choices = event.find("choices");
        if (choices == event.end() || !choices->is_array() || choices->empty())
            return;

        auto const& choice = choices->front();
        if (auto const reason = choice.find("finish_reason"); reason != choice.end() && reason->is_string()
            && reason->get_ref<std::string const&>() == "length")
            _truncated = true;

        auto const delta = choice.find("delta");
        if (delta == choice.end() || !delta->is_object())
            return;

        if (auto const calls = delta->find("tool_calls"); calls != delta->end() && calls->is_array())
            for (auto const& call : *calls)
                HandleToolCallDelta(call);

        for (char const* const field : { "reasoning", "reasoning_content" })
            if (auto const reasoning = delta->find(field); reasoning != delta->end() && reasoning->is_string())
            {
                NoteOutput(!reasoning->get_ref<std::string const&>().empty());
                _reasoningBytes += static_cast<uint32_t>(reasoning->get_ref<std::string const&>().size());
            }

        auto const content = delta->find("content");
        if (content == delta->end() || !content->is_string())
            return;

        // Only "content" is read: reasoning a server sends in a field of its own never gets here.
        // Reasoning written into the content itself is taken out by the filter.
        NoteOutput(!content->get_ref<std::string const&>().empty());
        Emit(_reasoning.Feed(content->get_ref<std::string const&>()));
    }

    // Remembers when the first piece the model generated arrived. A server may open the stream with an
    // empty piece that names the role alone: that is no output yet.
    void NoteOutput(bool any)
    {
        if (any && _firstOutput == std::chrono::steady_clock::time_point{})
            _firstOutput = std::chrono::steady_clock::now();
    }

    void Emit(std::string const& text)
    {
        if (text.empty())
            return;

        _content += text;
        std::lock_guard<std::mutex> guard(_sink.Mutex);
        (_sink.Hold ? _sink.Held : _sink.Pending) += text;
    }

public:
    // The stream is over: let out what the reasoning filter was still keeping back.
    void Finish() { Emit(_reasoning.Finish()); }

    uint32_t PromptTokens() const { return _promptTokens; }
    uint32_t CachedTokens() const { return _cachedTokens; }
    uint32_t CompletionTokens() const { return _completionTokens; }
    uint32_t ReasoningBytes() const { return _reasoningBytes; }

    // Milliseconds from `since` to the first piece the model generated; zero when none arrived.
    double FirstOutputMs(std::chrono::steady_clock::time_point since) const
    {
        return _firstOutput == std::chrono::steady_clock::time_point{} ? 0.0
            : std::chrono::duration<double, std::milli>(_firstOutput - since).count();
    }

private:

    // A call arrives as fragments sharing an index: id and name once, arguments piecewise.
    void HandleToolCallDelta(nlohmann::json const& call)
    {
        if (!call.is_object())
            return;

        NoteOutput(true);
        std::size_t const index = call.value("index", std::size_t(0));
        if (index >= MaxToolCalls)
            return;

        if (_toolCalls.size() <= index)
            _toolCalls.resize(index + 1);

        ToolCall& target = _toolCalls[index];
        if (auto const id = call.find("id"); id != call.end() && id->is_string())
            target.Id = id->get<std::string>();

        auto const function = call.find("function");
        if (function == call.end() || !function->is_object())
            return;

        if (auto const name = function->find("name"); name != function->end() && name->is_string())
            target.Name += name->get<std::string>();

        if (auto const arguments = function->find("arguments"); arguments != function->end()
            && arguments->is_string())
            target.Arguments += arguments->get<std::string>();
    }

    static constexpr std::size_t MaxHead = 800;
    static constexpr std::size_t MaxToolCalls = 8;

    StreamSink& _sink;
    std::string _buffer;
    std::string _head;
    std::string _streamError;
    bool        _truncated = false;
    uint32_t    _promptTokens = 0;
    uint32_t    _cachedTokens = 0;
    uint32_t    _completionTokens = 0;
    uint32_t    _reasoningBytes = 0;
    std::chrono::steady_clock::time_point _firstOutput{};
    ReasoningFilter _reasoning;
    std::string _content;
    std::vector<ToolCall> _toolCalls;
};

// Request fields an endpoint turned out not to accept, per endpoint and model. Learned from its
// own error replies and kept until the server restarts.
struct Corrections
{
    bool NoTemperature = false;
    bool CompletionTokens = false; // wants max_completion_tokens instead of max_tokens
    bool NoStreamOptions = false;
    bool NoTemplateArguments = false; // no chat_template_kwargs, so no switch for reasoning
};

std::mutex CorrectionsMutex;
std::map<std::string, Corrections> CorrectionsByModel;

Corrections CorrectionsFor(std::string const& key)
{
    std::lock_guard<std::mutex> guard(CorrectionsMutex);
    return CorrectionsByModel[key];
}

// Records that `field` is not accepted. Returns false when that was already known, in which case
// sending again would not change anything.
bool LearnRejection(std::string const& key, std::string const& field)
{
    std::lock_guard<std::mutex> guard(CorrectionsMutex);
    Corrections& known = CorrectionsByModel[key];
    bool& flag = field == "temperature" ? known.NoTemperature
               : field == "max_tokens" ? known.CompletionTokens
               : field == "chat_template_kwargs" ? known.NoTemplateArguments : known.NoStreamOptions;
    if (flag)
        return false;

    flag = true;
    return true;
}

void Apply(Corrections const& corrections, nlohmann::json& body)
{
    if (corrections.NoTemperature)
        body.erase("temperature");

    if (corrections.CompletionTokens && body.contains("max_tokens"))
    {
        body["max_completion_tokens"] = body["max_tokens"];
        body.erase("max_tokens");
    }

    if (corrections.NoStreamOptions)
        body.erase("stream_options");

    if (corrections.NoTemplateArguments)
        body.erase("chat_template_kwargs");
}

// A connection that stood idle for longer than this is not used again: something on the way may have dropped it
// without a word, and the request would wait for its whole timeout.
constexpr std::chrono::seconds MaxIdleConnection{ 30 };
// A request that goes out just as the server closes the connection fails at once; one that fails later than this was
// being worked on.
constexpr std::chrono::seconds MaxStaleReply{ 1 };

// The connection of one worker to the model server, kept open from one call to the next.
struct ModelConnection
{
    std::string Origin; // the scheme, host and port it goes to
    std::unique_ptr<httplib::Client> Client;
    std::chrono::steady_clock::time_point Used{}; // when the last request on it was over
};

// The calling worker's client for the model server at `origin`. A connection it still holds is good for another
// request: between two requests a server sends nothing, so anything waiting there is its end.
httplib::Client& ClientFor(ModelConnection& connection, std::string const& origin)
{
    if (!connection.Client || connection.Origin != origin)
    {
        connection.Client = std::make_unique<httplib::Client>(origin);
        connection.Client->set_keep_alive(true);
        // Head and body go out in two writes: without this the end of the body may be held back until the server
        // has confirmed what went before it.
        connection.Client->set_tcp_nodelay(true);
        connection.Origin = origin;
    }

    httplib::Client& client = *connection.Client;
    if (client.is_socket_open() && (std::chrono::steady_clock::now() - connection.Used > MaxIdleConnection
            || httplib::detail::select_read(client.socket(), 0, 0) != 0))
        client.stop();

    return client;
}
}

StreamResult StreamChat(Config const& config, nlohmann::json body, StreamSink& sink, uint32_t timeoutSeconds,
    uint32_t totalSeconds, uint32_t connectSeconds)
{
    auto const began = std::chrono::steady_clock::now();
    auto const stopAt = began + std::chrono::seconds(totalSeconds);
    StreamResult out;
    ParsedUrl const url = ParseHttpUrl(config.url);
    if (!url.Valid)
    {
        out.Status = 400;
        out.Error = "bad AICompanion.Url (it must start with http:// or https://)";
        return out;
    }

#ifndef AICOMPANION_HTTPS
    if (url.Secure)
    {
        out.Status = 400;
        out.Error = "AICompanion.Url is https:// but the server was built without OpenSSL support";
        return out;
    }
#endif

    // Token counts arrive in a last event when asked for.
    body["stream_options"] = { { "include_usage", true } };

    std::string const correctionsKey = config.url + "\n" + config.model;
    httplib::Headers headers = { { "Accept", "text/event-stream" } };
    if (!config.apiKey.empty())
        headers.emplace("Authorization", "Bearer " + config.apiKey);

    // Each worker thread has its own, so no lock is needed; Interrupt, the one use from another thread, is a call
    // the client allows from there, and it is taken back before this function returns.
    thread_local ModelConnection connection;

    // One request, sent again for each field the server turns out to reject (three exist), and once when the server
    // had just closed the connection kept from the call before.
    for (uint32_t attempt = 0;;)
    {
        nlohmann::json request = body;
        Apply(CorrectionsFor(correctionsKey), request);

        httplib::Client& client = ClientFor(connection,
            (url.Secure ? "https://" : "http://") + url.Host + ":" + std::to_string(url.Port));
        bool const kept = client.is_socket_open();
        client.set_connection_timeout(std::min<time_t>(timeoutSeconds, connectSeconds));
        client.set_read_timeout(timeoutSeconds);
        client.set_write_timeout(timeoutSeconds);

        // Takes the way to interrupt the request back: the client's next request is another one.
        struct OpenRequest
        {
            StreamSink& Sink;
            ~OpenRequest()
            {
                std::lock_guard<std::mutex> guard(Sink.Mutex);
                Sink.Interrupt = nullptr;
            }
        } const opened{ sink };
        {
            std::lock_guard<std::mutex> guard(sink.Mutex);
            sink.Interrupt = [&client] { client.stop(); };
        }

        if (sink.Cancel.load())
            return out;

        SseReader reader(sink);
        bool timedOut = false;
        auto const sent = std::chrono::steady_clock::now();

        // Player text is not guaranteed to be valid UTF-8; replace rather than throw.
        httplib::Result const result = client.Post(url.Path, headers,
            request.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json",
            [&](char const* data, std::size_t length)
            {
                if (sink.Cancel.load())
                    return false;

                reader.Feed(data, length);
                if (std::chrono::steady_clock::now() < stopAt)
                    return true;

                timedOut = true;
                return false;
            });

        connection.Used = std::chrono::steady_clock::now();
        if (sink.Cancel.load())
            return out;

        // Nothing of a reply came: the server had closed the kept connection when the request reached it. That says
        // nothing about the server, so it is no failed call: the request goes out again at once on a new connection
        // (a failed one is closed, so this happens once).
        if (!result && kept && !timedOut && reader.Head().empty() && connection.Used - sent < MaxStaleReply)
            continue;

        if (timedOut)
        {
            reader.Finish();
            out.TimedOut = true;
            out.Content = std::move(reader.Content());
            out.PromptTokens = reader.PromptTokens();
            out.CachedTokens = reader.CachedTokens();
            out.CompletionTokens = reader.CompletionTokens();
            out.ReasoningBytes = reader.ReasoningBytes();
            out.FirstTokenMs = reader.FirstOutputMs(began);
            return out;
        }

        out.Status = result ? result->status : 0;
        if (result && (result->status == 400 || result->status == 422) && attempt < 4)
        {
            std::string const field = RejectedParameter(reader.Head());
            if (!field.empty() && LearnRejection(correctionsKey, field))
            {
                ++attempt;
                LOG_WARN("module.aicompanion", "mod-ai-companion: model {} does not accept \"{}\"; sending "
                    "requests without it from now on", config.model, field);
                continue;
            }
        }

        if (!result)
            out.Error = "LLM unreachable: " + httplib::to_string(result.error());
        else if (result->status != 200)
        {
            out.Error = "LLM returned HTTP " + std::to_string(result->status) + ": " + reader.Head();
            out.RetryAfter = static_cast<uint32_t>(std::strtoul(result->get_header_value("Retry-After").c_str(),
                nullptr, 10));
        }
        else if (!reader.StreamError().empty())
            out.Error = "LLM error: " + reader.StreamError();

        reader.Finish();
        out.Content = std::move(reader.Content());
        out.Truncated = reader.Truncated();
        out.PromptTokens = reader.PromptTokens();
        out.CachedTokens = reader.CachedTokens();
        out.CompletionTokens = reader.CompletionTokens();
        out.ReasoningBytes = reader.ReasoningBytes();
        out.FirstTokenMs = reader.FirstOutputMs(began);
        for (ToolCall& call : reader.ToolCalls())
            if (!call.Name.empty())
                out.ToolCalls.push_back(std::move(call));

        // An error event inside a 200 stream (an overloaded server, a full prompt cache) can pass as well. Whether
        // the player has seen a part of the answer already, and it is too late for that, is the caller's to say.
        out.Transient = !out.Error.empty() && (!result || result->status == 200 || IsTransientStatus(out.Status));
        return out;
    }
}
}
