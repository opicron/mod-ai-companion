/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "AICompanionLlm.h"

// Other modules bundle their own cpp-httplib, possibly another version, and
// all modules link into one target. Renaming the namespace keeps the copies
// apart.
#define httplib aicompanion_httplib
#ifdef AICOMPANION_HTTPS
#define CPPHTTPLIB_OPENSSL_SUPPORT
#endif
#include "httplib.h"

#include <algorithm>
#include <cstdlib>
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

            HandleLine(line);
            start = end + 1;
        }

        _buffer.erase(0, start);
    }

    std::string& Content() { return _content; }
    std::vector<ToolCall>& ToolCalls() { return _toolCalls; }
    std::string const& Head() const { return _head; }
    std::string const& StreamError() const { return _streamError; }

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

        auto const choices = event.find("choices");
        if (choices == event.end() || !choices->is_array() || choices->empty())
            return;

        auto const& choice = choices->front();
        auto const delta = choice.find("delta");
        if (delta == choice.end() || !delta->is_object())
            return;

        if (auto const calls = delta->find("tool_calls"); calls != delta->end() && calls->is_array())
            for (auto const& call : *calls)
                HandleToolCallDelta(call);

        auto const content = delta->find("content");
        if (content == delta->end() || !content->is_string())
            return;

        std::string const& text = content->get_ref<std::string const&>();
        if (text.empty())
            return;

        _content += text;
        std::lock_guard<std::mutex> guard(_sink.Mutex);
        _sink.Pending += text;
    }

    // A call arrives as fragments sharing an index: id and name once, arguments piecewise.
    void HandleToolCallDelta(nlohmann::json const& call)
    {
        if (!call.is_object())
            return;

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

    static constexpr std::size_t MaxHead = 300;
    static constexpr std::size_t MaxToolCalls = 8;

    StreamSink& _sink;
    std::string _buffer;
    std::string _head;
    std::string _streamError;
    std::string _content;
    std::vector<ToolCall> _toolCalls;
};

}

StreamResult StreamChat(Config const& config, std::string const& body, StreamSink& sink)
{
    StreamResult out;
    ParsedUrl const url = ParseHttpUrl(config.url);
    if (!url.Valid)
    {
        out.Error = "bad AICompanion.Url (it must start with http:// or https://)";
        return out;
    }

#ifndef AICOMPANION_HTTPS
    if (url.Secure)
    {
        out.Error = "AICompanion.Url is https:// but the server was built without OpenSSL support";
        return out;
    }
#endif

    httplib::Client client((url.Secure ? "https://" : "http://") + url.Host + ":" + std::to_string(url.Port));
    client.set_connection_timeout(std::min<time_t>(config.timeoutSeconds, 10));
    client.set_read_timeout(config.timeoutSeconds);
    client.set_write_timeout(config.timeoutSeconds);

    SseReader reader(sink);
    httplib::Headers headers = { { "Accept", "text/event-stream" } };
    if (!config.apiKey.empty())
        headers.emplace("Authorization", "Bearer " + config.apiKey);

    httplib::Result const result = client.Post(url.Path, headers, body, "application/json",
        [&](char const* data, std::size_t length)
        {
            if (sink.Cancel.load())
                return false;

            reader.Feed(data, length);
            return true;
        });

    if (sink.Cancel.load())
        return out;

    if (!result)
        out.Error = "LLM unreachable: " + httplib::to_string(result.error());
    else if (result->status != 200)
        out.Error = "LLM returned HTTP " + std::to_string(result->status) + ": " + reader.Head();
    else if (!reader.StreamError().empty())
        out.Error = "LLM error: " + reader.StreamError();

    out.Content = std::move(reader.Content());
    for (ToolCall& call : reader.ToolCalls())
        if (!call.Name.empty())
            out.ToolCalls.push_back(std::move(call));

    return out;
}
}
