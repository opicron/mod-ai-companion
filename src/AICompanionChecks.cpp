/* SPDX-License-Identifier: GPL-2.0-or-later */

#include <set>
#include "AICompanionChecks.h"
#include "AICompanionCompose.h"
#include "AICompanionNames.h"
#include "AICompanionProtocol.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <initializer_list>
#include <nlohmann/json.hpp>
#include <numeric>
#include <type_traits>

namespace AICompanion
{
namespace
{
constexpr std::size_t MaxMarkerBytes = 200;
constexpr std::size_t MaxHiddenLinesKept = 30;    // entries past the cut that stay in a lookup result as text without a code
constexpr std::size_t MaxNoteWords = 6;           // of the model's own words after a row
constexpr std::size_t MaxRangeHandles = 12;        // "R2-R40" is not a list anyone meant to show
constexpr std::size_t MaxOwnEntryWords = 12;      // a longer line before the list is a sentence, not an entry

bool IsWord(char c)
{
    return std::isalnum(static_cast<unsigned char>(c)) || static_cast<unsigned char>(c) >= 0x80;
}

std::string_view Trimmed(std::string_view text)
{
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
        text.remove_prefix(1);

    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
        text.remove_suffix(1);

    return text;
}

// A line of a recorded result that states a verdict the server worked out (RowBook::AdoptMarkers). A lookup that runs
// registers the row of such a line as one: there RowBook::KindOf says it.
bool IsVerdictLine(std::string_view line)
{
    return Trimmed(line).substr(0, VerdictPrefix.size()) == VerdictPrefix;
}

bool StartsWith(std::string_view text, std::string_view prefix)
{
    return text.compare(0, prefix.size(), prefix) == 0;
}

bool IsDigit(char c)
{
    return std::isdigit(static_cast<unsigned char>(c)) != 0;
}

// Whether `shown` contains `reference` ("item:123") as a whole: not as the start of "item:1234".
bool ContainsReference(std::string_view shown, std::string_view reference)
{
    for (std::size_t at = shown.find(reference); at != std::string_view::npos; at = shown.find(reference, at + 1))
    {
        std::size_t const end = at + reference.size();
        if (end >= shown.size() || !IsDigit(shown[end]))
            return true;
    }

    return false;
}

bool IsNumber(std::string_view text)
{
    return !text.empty() && std::all_of(text.begin(), text.end(), IsDigit);
}

std::string Lowered(std::string_view text)
{
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

bool IsBlank(std::string_view text)
{
    return std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isspace(c) != 0; });
}

constexpr std::string_view ThinkOpen = "<think>";
constexpr std::string_view ThinkClose = "</think>";

// An argument the model left empty is treated as not given.
bool IsAbsent(nlohmann::json const& value)
{
    return value.is_null() || (value.is_string() && value.get_ref<std::string const&>().empty());
}
}

std::vector<std::string> UnbackedMarkers(std::string_view rawAnswer, std::string_view shown)
{
    static constexpr std::array<std::string_view, 7> kinds =
        { "item", "quest", "npc", "dungeon", "object", "spell", "loc" };

    // An id written without brackets is turned into a link later, so it counts here too.
    std::string const answer = WrapBareIds(std::string(rawAnswer));
    std::vector<std::string> out;
    for (std::size_t at = answer.find("[["); at != std::string::npos; at = answer.find("[[", at + 2))
    {
        std::size_t const close = answer.find("]]", at);
        if (close == std::string::npos)
            break;

        std::string_view const body = std::string_view(answer).substr(at + 2, close - at - 2);
        std::size_t const colon = body.find(':');
        if (colon == std::string_view::npos)
            continue;

        // As the link resolver reads it: any letter case, spaces around the parts.
        std::string const kind = Lowered(Trimmed(body.substr(0, colon)));
        std::string_view const target = Trimmed(body.substr(colon + 1));
        if (std::find(kinds.begin(), kinds.end(), kind) == kinds.end())
            continue;

        // A marker with a name instead of an id is resolved by name later; only ids can be made up.
        if (kind != "loc" && !IsNumber(target))
            continue;

        std::string const reference = kind + ":" + std::string(target);
        if (ContainsReference(shown, reference) || std::find(out.begin(), out.end(), reference) != out.end())
            continue;

        out.push_back(reference);
    }

    return out;
}

std::string UnbackedAnswerProblem(std::string_view answer, std::string_view shown)
{
    std::vector<std::string> const invented = UnbackedMarkers(answer, shown);
    if (!invented.empty())
    {
        std::string out = "it linked things no lookup returned (";
        for (std::size_t i = 0; i < std::min<std::size_t>(invented.size(), 5); ++i)
            out += (i ? ", " : "") + invented[i];

        return out + ")";
    }

    return {};
}

std::string ReasoningFilter::Feed(std::string_view piece)
{
    if (_state == State::Answer)
        return std::string(piece);

    _kept += piece;
    for (;;)
    {
        if (_state == State::Inside)
        {
            std::size_t const close = _kept.find(ThinkClose);
            if (close == std::string::npos)
            {
                // Keep only what could be the start of the closing tag.
                if (_kept.size() > ThinkClose.size())
                    _kept.erase(0, _kept.size() - ThinkClose.size());

                return {};
            }

            _kept.erase(0, close + ThinkClose.size());
            _state = State::Start;
            continue;
        }

        // At the start: skip blank space, then see whether a tag follows.
        std::size_t const first = _kept.find_first_not_of(" \t\r\n");
        if (first == std::string::npos)
            return {};

        std::string_view const rest = std::string_view(_kept).substr(first);
        if (rest.compare(0, ThinkOpen.size(), ThinkOpen) == 0)
        {
            _kept.erase(0, first + ThinkOpen.size());
            _state = State::Inside;
            continue;
        }

        if (rest.compare(0, ThinkClose.size(), ThinkClose) == 0)
        {
            _kept.erase(0, first + ThinkClose.size());
            continue;
        }

        // Still possibly the beginning of a tag: wait for more.
        if (ThinkOpen.compare(0, rest.size(), rest) == 0 || ThinkClose.compare(0, rest.size(), rest) == 0)
            return {};

        _state = State::Answer;
        std::string out = std::move(_kept);
        _kept.clear();
        return out;
    }
}

std::string ReasoningFilter::Finish()
{
    // Reasoning that never ended is not an answer; a half-written tag at the very start is text.
    std::string out = _state == State::Start && !IsBlank(_kept) ? std::move(_kept) : std::string();
    _kept.clear();
    _state = State::Answer;
    return out;
}

bool IsTransientStatus(int status)
{
    return status == 0 || status == 408 || status == 409 || status == 429 || (status >= 500 && status <= 599);
}

std::string RejectedParameter(std::string_view errorBody)
{
    static constexpr std::array<std::string_view, 4> fields =
        { "reasoning_effort", "stream_options", "temperature", "max_tokens" };
    static constexpr std::array<std::string_view, 10> rejections =
    {
        "unsupported", "not supported", "does not support", "unrecognized", "unknown parameter", "unknown field",
        "extra inputs", "extra fields", "not permitted", "is not allowed"
    };

    // A structured error names the field outright.
    nlohmann::json const parsed = nlohmann::json::parse(errorBody, nullptr, false);
    if (parsed.is_object())
        if (auto const error = parsed.find("error"); error != parsed.end() && error->is_object())
            if (auto const param = error->find("param"); param != error->end() && param->is_string())
                for (std::string_view const field : fields)
                    if (param->get_ref<std::string const&>() == field)
                        return std::string(field);

    // Otherwise the text has to both name the field and say it is not accepted. A rejection of
    // max_tokens usually mentions its replacement too, so the plain name is looked for last.
    std::string const text = Lowered(errorBody);
    if (std::none_of(rejections.begin(), rejections.end(),
            [&text](std::string_view phrase) { return text.find(phrase) != std::string::npos; }))
        return {};

    for (std::string_view const field : fields)
        if (text.find(field) != std::string::npos)
            return std::string(field);

    return {};
}

nlohmann::json PrimerRequest(nlohmann::json request)
{
    nlohmann::json start = std::move(request["messages"][0]);
    request["messages"] = nlohmann::json::array({ std::move(start), { { "role", "user" }, { "content", "." } } });
    request["max_tokens"] = 1;
    // No part of the prompt, and one token is no whole call where a call is required.
    request.erase("tool_choice");
    return request;
}

PrimerGate::Time::duration PrimerGate::Begin(Time now)
{
    return _questions++ || _ended == Time{} ? Time::duration::zero() : now - _ended;
}

bool PrimerGate::Claim(bool wants, bool same)
{
    // Right behind a primer of the same start another one has nothing to add. While the model server fails, a primer
    // would only add its own wait to the question's.
    bool const send = wants && !_sending && !_failed && (_asked || !_worked || !same);
    _asked = true;
    _sending = _sending || send;
    return send;
}

void PrimerGate::End(Time now, bool failed)
{
    --_questions;
    _ended = now;
    _failed = failed;
}

std::optional<PrimerGate::Time> PrimerGate::Due(bool queued, std::chrono::seconds idle) const
{
    if (queued || _questions || _sending || !_asked || _failed || idle == std::chrono::seconds::zero())
        return std::nullopt;

    return _ended + idle;
}

void PrimerGate::SendIdle()
{
    _sending = true;
    _asked = false;
}

void PrimerGate::Sent(bool worked)
{
    _sending = false;
    _worked = worked;
}

std::size_t FillerTokens(PromptShape const& last, PromptShape const& next, std::size_t block)
{
    // A block with fewer tokens than this behind it, the marks a chat template closes the question with, is not found
    // again by a later request (measured: never with four or fewer, always with five).
    constexpr double TurnTokens = 5.0;
    // Tokens are counted from bytes here, by the rate of the whole request: a block that ends this close to the
    // first difference may be past it.
    constexpr double Doubt = 8.0;
    // Room for a question so many bytes longer than this one.
    constexpr double SpareBytes = 160.0;

    std::size_t const bytes = last.StartBytes + last.Rest.size();
    if (!block || !bytes || last.Tokens <= last.Filler + TurnTokens)
        return 0;

    double const size = static_cast<double>(block);
    double const perByte = static_cast<double>(last.Tokens - last.Filler) / static_cast<double>(bytes);
    double const end = last.Tokens - TurnTokens;
    std::size_t const same = static_cast<std::size_t>(
        std::mismatch(last.Rest.begin(), last.Rest.end(), next.Rest.begin(), next.Rest.end()).first
        - last.Rest.begin());
    if (last.Start == next.Start && last.StartBytes == next.StartBytes
        && std::floor(end / size) * size + Doubt <= end - perByte * static_cast<double>(last.Rest.size() - same))
        return last.Filler;

    // Where the changing lines of the new request would begin inside a block with the filler as it was, and between
    // which two places they have to: a little behind the start of the block, for the doubt in the count, and far
    // enough from its end for the lines and the question.
    double at = std::fmod(end - perByte * static_cast<double>(last.Rest.size())
        + perByte * (static_cast<double>(next.StartBytes) - static_cast<double>(last.StartBytes)), size);
    if (at < 0.0)
        at += size;

    double const low = size / 16.0;
    double const high = std::max(low,
        size - low - perByte * (static_cast<double>(next.Rest.size()) + SpareBytes));
    if (at >= low && at <= high)
        return last.Filler;

    double const moved = static_cast<double>(last.Filler) + size + (low + high) / 2.0 - at;
    return static_cast<std::size_t>(std::lround(moved)) % block;
}

std::string FillerLine(std::size_t tokens)
{
    if (!tokens)
        return {};

    std::string line = "=";
    for (std::size_t i = 1; i < tokens; ++i)
        line += " =";

    return line + "\n";
}

namespace
{
// About how many tokens a text comes to, from what it is made of: an answer full of links has a third more of them to
// the byte than the whole request. Letters count one for each five begun, digits one for each three, marks in a row
// one, a line break one (measured on 2,948 recorded requests: 9 tokens off over a whole character state).
double RoughTokens(std::string_view text)
{
    constexpr std::size_t AnyNumber = 1000;
    auto const each = [](char c) -> std::size_t
    {
        return IsDigit(c) ? 3 : IsWord(c) ? 5 : c == '\n' ? 1 : c == ' ' ? 0 : AnyNumber;
    };

    std::size_t tokens = 0;
    for (std::size_t at = 0; at < text.size();)
    {
        std::size_t const start = at;
        std::size_t const size = each(text[start]);
        while (at < text.size() && each(text[at]) == size)
            ++at;

        tokens += size ? (at - start + size - 1) / size : 0;
    }

    return static_cast<double>(tokens);
}
}

std::size_t TurnFiller(PromptShape const& last, PromptShape const& next, std::size_t block)
{
    // As in FillerTokens: the marks that close the question, and how far from either end of a block the front may end.
    constexpr double TurnTokens = 5.0;
    double const size = static_cast<double>(block);
    double const low = size / 16.0;
    double const room = size - RoughTokens(next.Rest);
    if (!block || !last.Tokens || room < 2.0 * low)
        return 0;

    // Where the front of the new request ends: the last one's end, less what stood behind the part both share, and
    // the new part, a turn as a rule.
    std::string const before = last.Front + FillerLine(last.Filler);
    std::size_t const same = static_cast<std::size_t>(
        std::mismatch(before.begin(), before.end(), next.Front.begin(), next.Front.end()).first - before.begin());
    double at = std::fmod(last.Tokens - TurnTokens - RoughTokens(last.Rest)
        - RoughTokens(std::string_view(before).substr(same))
        + RoughTokens(std::string_view(next.Front).substr(same)), size);
    if (at < 0.0)
        at += size;

    if (at >= low && at <= room - low)
        return 0;

    return static_cast<std::size_t>(std::lround(size + room / 2.0 - at)) % block;
}

nlohmann::json QuestionMessages(QuestionParts const& parts, bool inQuestion, std::size_t* front)
{
    nlohmann::json messages = nlohmann::json::array();
    messages.push_back({ { "role", "system" }, { "content", parts.Rules } });
    // The character state travels with the question. Only this one copy is ever sent: the history keeps the bare
    // questions, so the request does not grow with it. In the system prompt it lost against the model's own earlier
    // answers: asked "what about now?" after a bot joined, it repeated the old group instead of reading the new state.
    std::string asked = "Character state right now (fresh with this message; it replaces whatever earlier messages "
                        "said about the character, group, gear, quests or location):\n";
    std::size_t changes = asked.size() + parts.Settled;
    if (!inQuestion || parts.Earlier.empty())
    {
        for (EarlierTurn const& turn : parts.Earlier)
        {
            messages.push_back({ { "role", "user" }, { "content", turn.Question } });
            messages.push_back({ { "role", "assistant" }, { "content", turn.Answer } });
        }

        asked += parts.State;
        // Next to the question, where it is read: under the earlier answer the model passed it by and answered "show
        // all" with a list of quests.
        if (!parts.Earlier.empty() && !parts.Earlier.back().Lookups.empty())
            asked += "\nThe lookups behind your previous answer: " + parts.Earlier.back().Lookups
                   + "\nA question that only continues it (\"show all\", \"more\", \"the rest\", \"and for horde?\", "
                     "\"which is closest\") is about those: call the same lookup again, with \"all\": true for the "
                     "whole list where it has that argument, or with the one thing changed.\n";
    }
    else
    {
        // What the next question changes stands last, and is short: the time, what the conversation is about, the
        // question. All the rest only grows, each turn behind the ones before it, with the lookups of its answer.
        std::string_view const state = parts.State;
        std::size_t const clock = std::clamp(parts.Clock, parts.Settled, state.size());
        asked.append(state.substr(0, parts.Settled));
        asked += FillerLine(parts.Earlier.front().Filler);
        asked.append(state.substr(parts.Settled, clock - parts.Settled));
        asked += "\nEarlier in this conversation, the oldest exchange first. These answers may be out of date: how "
                 "things are now is said by the character state above and by a new lookup. A question that only "
                 "continues the last exchange (\"show all\", \"more\", \"the rest\", \"and for horde?\", \"which is "
                 "closest\") is about the lookups behind its answer: call the same lookup again, with \"all\": true "
                 "for the whole list where it has that argument, or with the one thing changed.\n";
        for (EarlierTurn const& turn : parts.Earlier)
        {
            if (&turn != &parts.Earlier.front())
                asked += FillerLine(turn.Filler);

            asked += "The player asked: " + turn.Question + "\nYou answered: " + turn.Answer + "\n";
            if (!turn.Lookups.empty())
                asked += "The lookups behind that answer, to call again for a question that only continues it: "
                       + turn.Lookups + "\n";
        }

        changes = asked.size();
        asked += "That was the earlier part. Now:\n";
        asked.append(state.substr(clock));
    }

    if (!parts.About.empty())
        asked += "\n" + parts.About + "\n";

    asked += inQuestion && !parts.Earlier.empty() ? "\nThe question to answer now: " : "\nQuestion: ";
    asked += parts.Question;
    if (front)
        *front = changes;

    messages.push_back({ { "role", "user" }, { "content", std::move(asked) } });
    return messages;
}

nlohmann::json MessagesAfter(nlohmann::json sent, std::string const& answer, std::string const& note)
{
    if (!answer.empty())
        sent.push_back({ { "role", "assistant" }, { "content", answer } });

    if (!sent.empty() && sent.back().value("role", std::string()) == "user")
        sent.back()["content"] = sent.back()["content"].get<std::string>() + "\n\n" + note;
    else
        sent.push_back({ { "role", "user" }, { "content", note } });

    return sent;
}

std::string ArgumentProblem(nlohmann::json const& parameters, nlohmann::json const& arguments)
{
    if (!arguments.is_object())
        return "The arguments were not a JSON object.";

    auto const properties = parameters.find("properties");
    if (properties == parameters.end() || !properties->is_object())
        return {};

    for (auto const& [key, value] : arguments.items())
    {
        auto const declared = properties->find(key);
        if (declared == properties->end())
        {
            std::string known;
            for (auto const& [name, unused] : properties->items())
                known += (known.empty() ? "" : ", ") + name;

            return "This tool has no argument \"" + key + "\". Its arguments are: "
                + (known.empty() ? std::string("none") : known) + ".";
        }

        if (IsAbsent(value))
            continue;

        std::string const type = declared->value("type", std::string());
        bool const numericText = value.is_string() && IsNumber(value.get_ref<std::string const&>());
        if (type == "integer" && !value.is_number_integer() && !numericText)
            return "Argument \"" + key + "\" must be a whole number.";

        if (type == "boolean" && !value.is_boolean()
            && !(value.is_string() && (value == "true" || value == "false")))
            return "Argument \"" + key + "\" must be true or false.";

        if (type == "string" && !value.is_string() && !value.is_number_integer())
            return "Argument \"" + key + "\" must be text.";

        auto const allowed = declared->find("enum");
        if (allowed == declared->end() || !allowed->is_array() || !value.is_string())
            continue;

        std::string const given = Lowered(value.get_ref<std::string const&>());
        std::string options;
        bool found = false;
        for (auto const& option : *allowed)
        {
            if (!option.is_string())
                continue;

            found = found || Lowered(option.get_ref<std::string const&>()) == given;
            options += (options.empty() ? "" : ", ") + option.get_ref<std::string const&>();
        }

        if (!found)
            return "Argument \"" + key + "\" cannot be \"" + value.get_ref<std::string const&>()
                + "\". Allowed: " + options + ".";
    }

    if (auto const required = parameters.find("required"); required != parameters.end() && required->is_array())
        for (auto const& name : *required)
            if (name.is_string())
            {
                auto const given = arguments.find(name.get_ref<std::string const&>());
                if (given == arguments.end() || IsAbsent(*given))
                    return "Argument \"" + name.get_ref<std::string const&>() + "\" is required.";
            }

    return {};
}

std::vector<std::string> ToolSchemaProblems(nlohmann::json const& definitions)
{
    std::vector<std::string> out;
    if (!definitions.is_array() || definitions.empty())
        return { "the tool definitions are not a JSON list" };

    std::vector<std::string> names;
    for (auto const& tool : definitions)
    {
        auto const function = tool.find("function");
        if (!tool.is_object() || function == tool.end() || !function->is_object()
            || !function->value("name", std::string()).size())
        {
            out.emplace_back("a tool has no name");
            continue;
        }

        std::string const name = function->value("name", std::string());
        if (std::find(names.begin(), names.end(), name) != names.end())
            out.push_back("tool " + name + " is defined twice");

        names.push_back(name);
        if (function->value("description", std::string()).empty())
            out.push_back("tool " + name + " has no description");

        auto const parameters = function->find("parameters");
        if (parameters == function->end() || !parameters->is_object()
            || parameters->value("type", std::string()) != "object" || !parameters->contains("properties"))
        {
            out.push_back("tool " + name + " has no parameters object");
            continue;
        }

        // Some providers refuse a schema that starts with a combination.
        for (char const* const combiner : { "anyOf", "oneOf", "allOf" })
            if (parameters->contains(combiner))
                out.push_back("tool " + name + " uses " + combiner + " at the top of its parameters");

        if (auto const required = parameters->find("required"); required != parameters->end())
            for (auto const& field : *required)
                if (!field.is_string() || !(*parameters)["properties"].contains(field.get<std::string>()))
                    out.push_back("tool " + name + " requires an argument it does not declare");
    }

    return out;
}

// ---------------------------------------------------------------------------------------------
// Rows
// ---------------------------------------------------------------------------------------------

namespace
{
// Reads a handle at the start of `text`: "R" and digits standing alone. "R2-D2" and "R2D2" are
// words, not handles.
bool ReadHandle(std::string_view text, std::size_t& number, std::size_t& length)
{
    // Models now and then write the code in lower case.
    if (text.size() < 2 || (text[0] != 'R' && text[0] != 'r') || !IsDigit(text[1]))
        return false;

    length = 1;
    number = 0;
    while (length < text.size() && IsDigit(text[length]) && number < 100000)
        number = number * 10 + static_cast<std::size_t>(text[length++] - '0');

    if (length < text.size() && IsWord(text[length]))
        return false;

    return !(length + 1 < text.size() && text[length] == '-' && IsWord(text[length + 1]));
}

// Reads handles joined into one word at the start of `text`, as they were written: a pair
// ("R2-R4", "R2 to R4", "R4 through R2") or three and more joined by dashes ("R10-R8-R6"). What
// they stand for is worked out by RunMembers.
// `anyCase`: "r2-r4" is read as well, as ReadHandle reads "r2" (the composer; ExpandRows keeps to "R").
bool ReadRange(std::string_view text, std::vector<std::size_t>& handles, std::size_t& length, bool anyCase = false)
{
    handles.clear();
    std::size_t at = 0;
    bool spelled = false; // joined by "to" or "through", which only a pair can be
    auto const letter = [anyCase](char c) { return c == 'R' || (anyCase && c == 'r'); };
    for (;;)
    {
        if (at + 1 >= text.size() || !letter(text[at]) || !IsDigit(text[at + 1]))
            return false;

        std::size_t number = 0;
        for (++at; at < text.size() && IsDigit(text[at]) && number < 100000; ++at)
            number = number * 10 + static_cast<std::size_t>(text[at] - '0');

        handles.push_back(number);
        std::size_t next = 0;
        for (std::string_view const link : { std::string_view("-"), std::string_view("\xE2\x80\x93"),
                 std::string_view(" - "), std::string_view(" to "), std::string_view(" through ") })
        {
            std::size_t const after = at + link.size();
            if (!next && StartsWith(text.substr(at), link) && after + 1 < text.size() && letter(text[after])
                && IsDigit(text[after + 1]))
            {
                next = after;
                spelled = spelled || link == " to " || link == " through ";
            }
        }

        if (!next)
            break;

        at = next;
    }

    // "R2D2" and "R2-R4-D2" are words.
    if ((at < text.size() && IsWord(text[at]))
        || (at + 1 < text.size() && text[at] == '-' && IsWord(text[at + 1])))
        return false;

    if (handles.size() < 2 || (handles.size() > 2 && spelled))
        return false;

    if (handles.size() == 2 && handles[0] == handles[1])
        return false;

    length = at;
    return true;
}

// The entries a joined run of handles stands for, among the rows that exist. Three or more are
// just those. Two are a range, and a model means by it what it has in front of it:
// - both ends are entries of its own list: the entries it listed from the one to the other, in
//   that order. After listing R10, R8 and R6, "R10-R6" is those three, not R7 and R9.
// - otherwise it points into the lookup's list, whose handles count up in the order shown: every
//   row from the one to the other.
// `tooLong` is set when that would be more rows than a sentence can carry; the result is then
// only the two ends.
std::vector<std::size_t> RunMembers(std::vector<std::size_t> const& written, RowBook const& rows,
    std::vector<std::size_t> const* listed, bool& tooLong)
{
    tooLong = false;
    std::vector<std::size_t> out;
    auto const add = [&](std::size_t handle)
    {
        if (rows.Find(handle) && std::find(out.begin(), out.end(), handle) == out.end())
            out.push_back(handle);
    };

    if (written.size() != 2)
    {
        for (std::size_t const handle : written)
            add(handle);

        return out;
    }

    // An end that is no row makes it something else than a range ("R1-R90" in a text about ranks).
    if (!rows.Find(written[0]) || !rows.Find(written[1]))
        return out;

    if (listed)
    {
        auto const from = std::find(listed->begin(), listed->end(), written[0]);
        auto const to = std::find(listed->begin(), listed->end(), written[1]);
        if (from != listed->end() && to != listed->end())
        {
            for (auto at = std::min(from, to); at <= std::max(from, to); ++at)
                add(*at);

            return out;
        }
    }

    std::size_t const first = std::min(written[0], written[1]);
    std::size_t const last = std::max(written[0], written[1]);
    if (last - first >= MaxRangeHandles)
    {
        tooLong = true;
        add(first);
        add(last);
        return out;
    }

    for (std::size_t handle = first; handle <= last; ++handle)
        add(handle);

    return out;
}

// Removes what models put in front of a list entry: a bullet, a list number, emphasis, brackets.
std::string_view StripEntryStart(std::string_view text)
{
    for (bool changed = true; changed;)
    {
        changed = false;
        text = Trimmed(text);
        for (std::string_view const mark : { std::string_view("- "), std::string_view("* "),
                 std::string_view("\xE2\x80\xA2 "), std::string_view("**"), std::string_view("`"),
                 std::string_view("[["), std::string_view("[") })
            if (StartsWith(text, mark))
            {
                text.remove_prefix(mark.size());
                changed = true;
            }

        // "1. " and "2) "
        std::size_t digits = 0;
        while (digits < text.size() && IsDigit(text[digits]))
            ++digits;

        if (digits && digits + 1 < text.size() && (text[digits] == '.' || text[digits] == ')')
            && text[digits + 1] == ' ')
        {
            text.remove_prefix(digits + 2);
            changed = true;
        }
    }

    return text;
}

// Removes what closes that decoration after a handle.
std::string_view StripEntryEnd(std::string_view text)
{
    for (bool changed = true; changed;)
    {
        changed = false;
        for (std::string_view const mark : { std::string_view("**"), std::string_view("`"), std::string_view("]]"),
                 std::string_view("]") })
            if (StartsWith(text, mark))
            {
                text.remove_prefix(mark.size());
                changed = true;
            }
    }

    return text;
}

// Whether a marker is a part of a row's words and no thing of its own: a styled part, an amount of money, the name of
// a profession ("[[skill:Cooking]]"), which is a link for its tooltip alone, or what a tooltip says ("[[tip:(skill
// 300)]]"), which the model reads and the player does not.
bool IsStyleMarker(std::string_view marker)
{
    return StartsWith(marker, "[[dim:") || StartsWith(marker, "[[good:") || StartsWith(marker, "[[warn:")
        || StartsWith(marker, "[[bad:") || StartsWith(marker, "[[money:") || StartsWith(marker, "[[skill:")
        || StartsWith(marker, "[[tip:");
}

// A waypoint ("[[loc:405:21.6:74.0:>211 yd SW;Shadowprey Village]]") says where the thing in front of it
// stands. It is drawn as nothing (the addon makes it the click of the link before it), so in a sentence it
// names nothing: "R2 is the flight to Orgrimmar" read "is the flight to Orgrimmar".
bool IsWaypoint(std::string_view marker)
{
    std::string_view const body = marker.substr(0, marker.find("]]"));
    return StartsWith(body, "[[loc:") && body.find(":>") != std::string_view::npos;
}

// What follows a link, without what only its tooltip says ("[[tip:(level 44)]]").
std::string_view BehindTip(std::string_view text)
{
    text = Trimmed(text);
    return StartsWith(text, "[[tip:") ? Trimmed(text.substr(std::min(text.find("]]"), text.size() - 2) + 2)) : text;
}

// The link a row is about, for a handle used inside a sentence; empty when it starts with text.
// A row starts with its subject: where that thing stands (a waypoint) comes right after it.
// `realLinks` (the composer): a row that opens with styled parts is about the link that follows them directly
// ("[[warn:from level 18]]  [[quest:5]]" is the quest). With words in between ("[[warn:Flight master not
// discovered yet]]: walk to the one at ...") the row is a statement, and a link further on in it is not what
// it is about: named by that link, "R1 is the one to discover first" read "[Ratchet] is the one to discover
// first". The styled part then stands for the row, as without `realLinks`. A waypoint is no link to name by.
std::string_view RowLink(std::string const& row, bool realLinks = false)
{
    std::string_view const subject = row;
    if (!StartsWith(subject, "[["))
        return {};

    std::size_t const close = subject.find("]]");
    if (close == std::string_view::npos)
        return {};

    if (realLinks && IsWaypoint(subject))
        return {};

    if (realLinks && IsStyleMarker(subject))
        for (std::size_t at = close + 2;;)
        {
            while (at < subject.size() && subject[at] == ' ')
                ++at;

            std::string_view const next = subject.substr(std::min(at, subject.size()));
            std::size_t const end = next.find("]]");
            if (!StartsWith(next, "[[") || end == std::string_view::npos)
                break;

            if (!IsStyleMarker(next))
            {
                if (IsWaypoint(next))
                    break;

                return next.substr(0, end + 2);
            }

            at += end + 2;
        }

    return subject.substr(0, close + 2);
}

// At most `count` words of `text`.
std::string FirstWords(std::string_view text, std::size_t count)
{
    std::size_t end = 0;
    for (std::size_t words = 0; words < count && end < text.size(); ++words)
    {
        end = text.find_first_not_of(' ', end);
        if (end == std::string_view::npos)
            return std::string(text);

        end = std::min(text.find(' ', end), text.size());
    }

    return std::string(Trimmed(text.substr(0, end)));
}

// Text that can stand inside a styled part: no brackets, which would end the marker early.
std::string CleanPart(std::string_view text)
{
    std::string out;
    for (char const c : text)
        if (c != '[' && c != ']')
            out += c;

    return out;
}

// The plain label a row without links opens with ("Argent Dawn" of "Argent Dawn: Friendly, 4750 to Honored.",
// "Cooking" of "Cooking (yours: 165): ..."), which names the row in a sentence: a faction is no link, and a sentence that named such a row by its code was lost. Empty for a row that holds a link, opens
// with none, or opens with more than a name.
std::string_view RowLabel(std::string const& row)
{
    for (std::size_t at = row.find("[["); at != std::string::npos; at = row.find("[[", at + 2))
    {
        std::string_view const marker = std::string_view(row).substr(at);
        if (!IsStyleMarker(marker))
            return {};
    }

    constexpr std::size_t MaxLabelBytes = 32;
    std::size_t const end = std::min(row.find(": "), row.find(" ("));
    if (end == std::string::npos || !end || end > MaxLabelBytes)
        return {};

    std::string_view const label = std::string_view(row).substr(0, end);
    return label.find("[[") == std::string_view::npos ? label : std::string_view();
}

// Handles inside ordinary text become the link of their row. A handle nobody gave out stays as it
// is: it is more likely a word ("R1 rank") than a reference.
std::string InlineHandles(std::string_view text, RowBook const& rows,
    std::vector<std::size_t> const* listed = nullptr, bool realLinks = false)
{
    std::string out;
    for (std::size_t i = 0; i < text.size();)
    {
        std::size_t number = 0;
        std::size_t length = 0;
        std::string const* row = nullptr;

        // "R2-R4 are the recipes": the entries the range stands for, as "R2, R3, R4", read again.
        std::vector<std::size_t> run;
        if ((i == 0 || !IsWord(text[i - 1])) && ReadRange(text.substr(i), run, length, realLinks))
        {
            // A range too long to spell out is named by its two ends.
            bool tooLong = false;
            std::string members;
            for (std::size_t const handle : RunMembers(run, rows, listed, tooLong))
                members += (members.empty() ? "" : tooLong ? " to " : ", ")
                    + InlineHandles("R" + std::to_string(handle), rows, nullptr, realLinks);

            if (!members.empty())
            {
                out += members;
                i += length;
                continue;
            }
        }

        if ((i == 0 || !IsWord(text[i - 1])) && ReadHandle(text.substr(i), number, length))
            row = rows.Find(number);

        // A row that starts with plain words ("minimum level 35") lends those words instead: the
        // handle itself must never reach the player.
        // A verdict is a statement, not a thing: no link inside it names it ("[Azjol-Nerub] is the verdict").
        std::string_view link = row ? RowLink(*row, realLinks && rows.KindOf(number) == RowKind::Plain)
                                    : std::string_view();
        if (row && link.empty())
            link = RowLabel(*row);

        // A row that is a whole sentence about several things ("Made with Inscription (skill 235): 1 [Ink],
        // 1 [Parchment].", "The recipe is taught by the profession's trainers at skill 235."): none of its
        // links is what the row is about, and its words are a sentence, not a name. In the model's sentence
        // its code reads as "this" (the whole row there gave "[Ink] is the crafted glyph; The recipe is taught
        // by... is where its recipe is learned").
        if (row && link.empty() && !StartsWith(*row, "[[") && !row->empty() && row->back() == '.')
        {
            std::size_t links = 0;
            for (std::size_t at = row->find("[["); at != std::string::npos; at = row->find("[[", at + 2))
                if (std::string_view const marker = std::string_view(*row).substr(at);
                    !IsStyleMarker(marker))
                    ++links;

            // "Off hand: [Claw of Celebras] (+318) drops from [Celebras]." is about its first link.
            std::size_t const first = row->find("[[");
            bool const labelled = first != std::string::npos && first >= 2 && first < 24 && row->compare(first - 2, 2, ": ") == 0;
            if (links != 1 && !labelled)
                link = "this";
        }

        // A row that starts with what to do ("Walk to", "Fly from", "to"): the place or the thing it names
        // stands for it in a sentence. Its first words gave "Walk to is nearest" and "to is one flight".
        // With `realLinks` a waypoint does not: it is drawn as nothing, and the sentence lost its subject.
        if (row && link.empty())
            for (std::size_t at = row->find("[["); at != std::string::npos; at = row->find("[[", at + 2))
            {
                std::size_t const close = row->find("]]", at);
                if (close == std::string::npos)
                    break;

                std::string_view const marker = std::string_view(*row).substr(at, close + 2 - at);
                if (!IsStyleMarker(marker) && !(realLinks && IsWaypoint(marker)))
                {
                    link = marker;
                    break;
                }
            }

        if (row && link.empty())
            if (std::string_view const words = Trimmed(std::string_view(*row).substr(0, row->find("  ")));
                words.find("[[") == std::string_view::npos)
                link = words;

        // A verdict row begins with a tag ("[[dim:for the Alliance]]"): in a sentence its words stand for
        // it, not the tag itself.
        for (std::string_view const style : { std::string_view("[[dim:"), std::string_view("[[good:"),
                                              std::string_view("[[warn:"), std::string_view("[[bad:") })
            if (StartsWith(link, style) && link.size() > style.size() + 2)
                link = link.substr(style.size(), link.size() - style.size() - 2);

        if (link.empty())
        {
            out += text[i++];
            continue;
        }

        // "[[R3]]" and "**R3**": the decoration goes with the handle.
        for (std::string_view const mark : { std::string_view("[["), std::string_view("**"), std::string_view("[") })
            if (out.size() >= mark.size() && out.compare(out.size() - mark.size(), mark.size(), mark) == 0)
            {
                out.erase(out.size() - mark.size());
                break;
            }

        // (Without the length of the row's walk: in a sentence that does not say where the walk starts it would read as
        // how far the place is.)
        out += WithoutWalks(link);
        i += length;
        i += text.size() - i - StripEntryEnd(text.substr(i)).size();
    }

    return out;
}
}

std::string RowBook::Add(std::string line)
{
    return Add(std::move(line), RowKind::Plain);
}

std::string RowBook::Add(std::string line, RowKind kind, LeadPlace place)
{
    _rows.push_back(std::move(line));
    std::size_t const number = _rows.size();
    // Kinds and lists are kept only once something was said about them: a book that is given plain rows and
    // nothing else stays as small as it was.
    if (kind != RowKind::Plain || _openLookup || !_kinds.empty())
    {
        GrowMeta();
        _kinds[number - 1] = kind;
        _places[number - 1] = place;
        _lookupOf[number - 1] = _openLookup;
        _listOf[number - 1] = _openList;
        if (_openList && kind == RowKind::Plain)
            _lists[_openList - 1].Members.push_back(number);
        else if (_openList && kind == RowKind::Header)
            _lists[_openList - 1].Head = number;
    }

    return std::string(RowTag) + "R" + std::to_string(number);
}

void RowBook::Conclude(std::size_t row, RowKind kind, LeadPlace place)
{
    if (!Find(row))
        return;

    GrowMeta();
    _kinds[row - 1] = kind;
    _places[row - 1] = place;
    // It is no entry of its list any more.
    if (std::uint16_t const list = _listOf[row - 1])
        std::erase(_lists[list - 1].Members, row);
}

void RowBook::AddLevels(std::size_t row, std::uint32_t low, std::uint32_t high)
{
    if (row >= 1 && row <= _rows.size())
        _levels[row] = { low, std::max(low, high) };
}

std::pair<std::uint32_t, std::uint32_t> RowBook::LevelsOf(std::size_t row) const
{
    auto const found = _levels.find(row);
    return found == _levels.end() ? std::pair<std::uint32_t, std::uint32_t>() : found->second;
}

void RowBook::AddFacts(std::size_t row, std::vector<std::string> const& facts)
{
    if (row >= 1 && row <= _rows.size() && !facts.empty())
        _facts[row].insert(facts.begin(), facts.end());
}

std::set<std::string> const& RowBook::FactsOf(std::size_t row) const
{
    static std::set<std::string> const none;
    auto const found = _facts.find(row);
    return found == _facts.end() || !Find(row) ? none : found->second;
}

bool RowBook::ToldBy(std::size_t row, std::set<std::string> const& told) const
{
    std::set<std::string> const& facts = FactsOf(row);
    return !facts.empty() && std::includes(told.begin(), told.end(), facts.begin(), facts.end());
}

void RowBook::AddOpening(std::size_t row, Opening opening)
{
    if (row >= 1 && row <= _rows.size() && !opening.Thing.empty())
        _openings[row] = std::move(opening);
}

std::string RowBook::Continued(std::string text, std::size_t row, std::size_t above) const
{
    auto const own = _openings.find(row);
    auto const before = _openings.find(above);
    if (own == _openings.end() || before == _openings.end() || !Find(row)
        || own->second.Thing != before->second.Thing)
        return text;

    // The waypoint on its link goes with the link only where the row above has the same one. (A link the game does not
    // know is taken out of the text: then nothing stands there to take the place of.)
    std::string const opens = Find(row)->substr(0, own->second.Bytes);
    std::size_t const at = opens.find("[[loc:");
    std::string const way = at == std::string::npos ? std::string() : opens.substr(at, opens.find("]]", at) + 2 - at);
    if (opens.empty() || text.size() <= opens.size() || text.compare(0, opens.size(), opens) != 0
        || !Find(above) || Find(above)->find(way) == std::string::npos)
        return text;

    return own->second.Instead + text.substr(opens.size());
}

std::string RowBook::ThingOf(std::size_t row) const
{
    std::string const* const text = Find(row);
    if (!text)
        return {};

    if (std::size_t const close = text->find("]]"); StartsWith(*text, "[[loc:") && close != std::string::npos
        && text->find(":>") > close)
        return text->substr(0, close + 2);

    auto const known = _openings.find(row);
    return known == _openings.end() ? std::string() : known->second.Thing;
}

void RowBook::AddNamed(std::size_t row, std::vector<std::string> things)
{
    if (row >= 1 && row <= _rows.size() && !things.empty())
        _named[row] = std::move(things);
}

std::vector<std::string> const& RowBook::NamedIn(std::size_t row) const
{
    static std::vector<std::string> const none;
    auto const found = _named.find(row);
    return found == _named.end() || !Find(row) ? none : found->second;
}

void RowBook::AddTag(std::size_t row, std::string part, std::string said)
{
    if (row >= 1 && row <= _rows.size() && !part.empty())
        _tags[row] = { std::move(part), std::move(said) };
}

// What every entry of a list of the lookup that is over has (AddTag) is said once, in the row over the list.
void RowBook::SettleTags()
{
    for (std::size_t at = 0; at < _lists.size() && !_tags.empty(); ++at)
    {
        std::vector<std::size_t> const& members = _lists[at].Members;
        auto const first = members.size() < 2 || _lists[at].Lookup != _openLookup ? _tags.end()
                                                                                 : _tags.find(members.front());
        if (first == _tags.end() || !std::all_of(members.begin(), members.end(), [&](std::size_t row)
                { return _tags.count(row) && _tags.at(row) == first->second; }))
            continue;

        // The conclusion written in the list itself, else the nearest one above it.
        std::uint16_t const list = static_cast<std::uint16_t>(at + 1);
        std::size_t head = 0;
        for (auto const& [lead, over] : _over)
            if (LookupOf(lead) == _openLookup && Find(lead)
                && std::includes(over.begin(), over.end(), members.begin(), members.end())
                && (!head || ListOf(lead) == list || (ListOf(head) != list && lead < members.front())))
                head = lead;

        if (!head)
            continue;

        for (std::size_t const row : members)
            DropPart(row - 1, first->second.first, 1);

        _rows[head - 1] += first->second.second;
    }

    _tags.clear();
}

void RowBook::AddMore(std::size_t number, std::string more)
{
    if (number >= 1 && number <= _rows.size() && !more.empty())
        _more[number] = std::move(more);
}

void RowBook::Extend(std::size_t number, std::string const& sentence)
{
    if (Find(number) && !sentence.empty())
        _rows[number - 1] += " " + sentence;
}

std::string const& RowBook::MoreOf(std::size_t number) const
{
    static std::string const none;
    auto const found = _more.find(number);
    return found == _more.end() || !Find(number) ? none : found->second;
}

void RowBook::DropPart(std::size_t from, std::string_view part, std::size_t rows)
{
    std::string const piece = "  " + std::string(part);
    // In a row written as a sentence the part stands behind a comma: ", [part]." or ", [part], more".
    std::string const clause = ", " + std::string(part);
    // Or it is a sentence of its own: "... 5 to 10 players a side. [part]."
    std::string const sentence = ". " + std::string(part) + ".";
    for (std::size_t i = from; i < _rows.size() && i - from < rows; ++i)
    {
        for (std::size_t at = _rows[i].find(piece); at != std::string::npos; at = _rows[i].find(piece, at))
            if (at + piece.size() == _rows[i].size() || _rows[i].compare(at + piece.size(), 2, "  ") == 0)
                _rows[i].erase(at, piece.size());
            else
                ++at;

        for (std::size_t at = _rows[i].find(clause); at != std::string::npos; at = _rows[i].find(clause, at))
            if (at + clause.size() == _rows[i].size() || _rows[i][at + clause.size()] == '.'
                || _rows[i][at + clause.size()] == ',' || _rows[i][at + clause.size()] == ' ')
                _rows[i].erase(at, clause.size());
            else
                ++at;

        for (std::size_t at = _rows[i].find(sentence); at != std::string::npos; at = _rows[i].find(sentence, at))
            _rows[i].erase(at, sentence.size() - 1);
    }
}

bool RowBook::Has(std::string_view line) const
{
    while (!line.empty() && (line.back() == ' ' || line.back() == '\n'))
        line.remove_suffix(1);

    if (line.empty())
        return false;

    return std::any_of(_rows.begin(), _rows.end(), [line](std::string const& row) { return row == line; });
}

void RowBook::Hide(std::size_t number)
{
    if (number >= 1 && number <= _rows.size())
        _rows[number - 1].clear();

    // A withdrawn row is no entry of its list any more.
    if (std::uint16_t const list = ListOf(number))
    {
        std::vector<std::size_t>& members = _lists[list - 1].Members;
        members.erase(std::remove(members.begin(), members.end(), number), members.end());
        if (_lists[list - 1].Head == number)
            _lists[list - 1].Head = 0;
    }
}

std::string CollapseEcho(std::string_view text)
{
    std::string out(text);
    for (std::size_t open = out.find(" ("); open != std::string::npos; open = out.find(" (", open + 1))
    {
        std::size_t const close = out.find(')', open);
        if (close == std::string::npos)
            break;

        std::string const inner = out.substr(open + 2, close - open - 2);
        if (inner.size() >= 4 && inner.find('\n') == std::string::npos && open >= inner.size()
            && out.compare(open - inner.size(), inner.size(), inner) == 0)
            out.erase(open, close + 1 - open);
    }

    return out;
}

std::string SortHandleRuns(std::string_view text)
{
    // A line that is one handle and nothing else.
    auto const bare = [](std::string_view line, std::size_t& number)
    {
        line = Trimmed(line);
        std::size_t length = 0;
        return ReadHandle(line, number, length) && length == line.size();
    };

    std::vector<std::string_view> lines;
    for (std::size_t start = 0; start <= text.size();)
    {
        std::size_t const end = std::min(text.find('\n', start), text.size());
        lines.push_back(text.substr(start, end - start));
        start = end + 1;
    }

    for (std::size_t i = 0; i < lines.size();)
    {
        std::size_t number = 0;
        std::size_t run = i;
        while (run < lines.size() && bare(lines[run], number))
            ++run;

        if (run - i >= 2)
            std::stable_sort(lines.begin() + i, lines.begin() + run, [&](std::string_view left, std::string_view right)
            {
                std::size_t a = 0;
                std::size_t b = 0;
                bare(left, a);
                bare(right, b);
                return a < b;
            });

        i = std::max(run, i + 1);
    }

    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i)
        out += std::string(i ? "\n" : "") + std::string(lines[i]);

    return out;
}

std::string const* RowBook::Find(std::size_t number) const
{
    if (number < 1 || number > _rows.size() || _rows[number - 1].empty())
        return nullptr;

    return number <= _held.size() && _held[number - 1] ? nullptr : &_rows[number - 1];
}

void RowBook::HoldAll()
{
    _held.assign(_rows.size(), true);
}

void RowBook::ReleaseIn(std::string_view result)
{
    for (std::size_t tag = result.find(RowTag); tag != std::string_view::npos; tag = result.find(RowTag, tag + 1))
    {
        std::size_t number = 0;
        std::size_t length = 0;
        if (ReadHandle(result.substr(tag + RowTag.size()), number, length) && number >= 1 && number <= _held.size())
            _held[number - 1] = false;
    }
}

void RowBook::NoteCut(std::vector<std::size_t> kept, std::size_t hidden)
{
    _cuts.push_back({ std::move(kept), hidden });
    // The cut belongs to a list of the lookup that is running: EndLookup finds which.
    if (_openLookup)
        _openCuts.push_back(_cuts.size() - 1);
}

std::size_t RowBook::HiddenBehind(std::vector<std::size_t> const& listed) const
{
    std::size_t hidden = 0;
    for (Cut const& cut : _cuts)
    {
        std::size_t const shown = static_cast<std::size_t>(std::count_if(cut.Kept.begin(), cut.Kept.end(),
            [&listed](std::size_t number) { return std::find(listed.begin(), listed.end(), number) != listed.end(); }));
        // Three of nine trainer places shown with no word that six more exist read as the whole list.
        if (!cut.Kept.empty() && (shown == cut.Kept.size() || shown >= 3))
            hidden += cut.Hidden + (cut.Kept.size() - shown);
    }

    return hidden;
}

std::size_t RowBook::ListsBehind(std::vector<std::size_t> const& listed) const
{
    std::size_t lists = 0;
    for (Cut const& cut : _cuts)
    {
        std::size_t const shown = static_cast<std::size_t>(std::count_if(cut.Kept.begin(), cut.Kept.end(),
            [&listed](std::size_t number) { return std::find(listed.begin(), listed.end(), number) != listed.end(); }));
        if (!cut.Kept.empty() && (shown == cut.Kept.size() || shown >= 3) && cut.Hidden + (cut.Kept.size() - shown) > 0)
            ++lists;
    }

    return lists;
}

std::vector<std::pair<std::size_t, std::vector<std::size_t>>> RowBook::CountsBehind(
    std::vector<std::size_t> const& listed) const
{
    std::vector<std::pair<std::size_t, std::vector<std::size_t>>> out;
    for (Cut const& cut : _cuts)
    {
        std::vector<std::size_t> shown;
        for (std::size_t const number : cut.Kept)
            if (std::find(listed.begin(), listed.end(), number) != listed.end())
                shown.push_back(number);

        std::size_t const hidden = cut.Hidden + (cut.Kept.size() - shown.size());
        if (!cut.Kept.empty() && (shown.size() == cut.Kept.size() || shown.size() >= 3) && hidden > 0)
            out.emplace_back(hidden, std::move(shown));
    }

    return out;
}

void RowBook::NoteLeads(std::string_view result, std::string const& lookup)
{
    // The rows of each section (opened by a line without a handle that ends in a colon), and the verdict
    // rows found in it.
    struct Section
    {
        std::vector<std::size_t> Leads;
        std::vector<std::size_t> Others;
    };
    std::vector<Section> sections(1);
    for (std::size_t start = 0; start < result.size();)
    {
        std::size_t const end = std::min(result.find('\n', start), result.size());
        std::string_view const line = Trimmed(result.substr(start, end - start));
        start = end + 1;
        if (line.find(RowTag) == std::string_view::npos)
        {
            if (!line.empty() && line.back() == ':' && (!sections.back().Leads.empty() || !sections.back().Others.empty()))
                sections.emplace_back();

            continue;
        }

        std::size_t const number = RowOnLine(line);
        if (!Find(number))
            continue;

        // A verdict that says no to the question goes first whatever else is shown.
        if (KindOf(number) == RowKind::No)
        {
            _leads.push_back({ number, {}, true, true });
            continue;
        }

        (KindOf(number) == RowKind::Verdict ? sections.back().Leads : sections.back().Others).push_back(number);
    }

    // A verdict stands over the rows of its own section when it has any ("Mining not learned" over the
    // ore, not over the herbs); a verdict alone in its section, or a result without sections, over them all.
    std::vector<std::size_t> all;
    for (Section const& section : sections)
        all.insert(all.end(), section.Others.begin(), section.Others.end());

    // A result that is nothing but a verdict: over the rows the same kind of lookup gave before, and
    // those it gives later in this question. Without a lookup named it is the answer already.
    if (all.empty())
    {
        if (!lookup.empty())
            for (Section const& section : sections)
                for (std::size_t const lead : section.Leads)
                {
                    _aloneLeads[lookup].push_back(_leads.size());
                    _leads.push_back({ lead, _lookupRows[lookup], true });
                }

        return;
    }

    for (Section const& section : sections)
        for (std::size_t const lead : section.Leads)
            _leads.push_back({ lead, section.Others.empty() ? all : section.Others, false });

    if (!lookup.empty())
    {
        for (std::size_t const at : _aloneLeads[lookup])
            _leads[at].Members.insert(_leads[at].Members.end(), all.begin(), all.end());

        _lookupRows[lookup].insert(_lookupRows[lookup].end(), all.begin(), all.end());
    }
}

RowBook::CutLine const* RowBook::CutLineAt(std::string_view line) const
{
    auto const found = std::find_if(_cutLines.begin(), _cutLines.end(),
        [line](CutLine const& cut) { return cut.Text == line; });
    return found == _cutLines.end() ? nullptr : &*found;
}

std::string FillPinned(std::string_view text, RowBook const& rows, std::vector<bool>& done, std::size_t* filled)
{
    std::vector<std::vector<std::size_t>> const& groups = rows.Pinned();
    std::vector<RowBook::Lead> const& leads = rows.Leads();
    if (groups.empty() && leads.empty())
        return std::string(text);

    // The verdict rows are tracked after the pinned groups.
    done.resize(groups.size() + leads.size(), false);
    // A verdict that is all its lookup found goes first, before anything the model wrote: as a row the
    // model had to choose, "nothing in this city is worth fighting" was left out and only zones were shown.
    std::string front;
    for (std::size_t l = 0; l < leads.size(); ++l)
        if (leads[l].Alone && !done[groups.size() + l] && rows.Find(leads[l].Row))
        {
            done[groups.size() + l] = true;
            front += "R" + std::to_string(leads[l].Row) + "\n";
            if (filled)
                ++*filled;
        }

    auto const groupOf = [&groups](std::size_t number) -> std::size_t
    {
        for (std::size_t g = 0; g < groups.size(); ++g)
            if (std::find(groups[g].begin(), groups[g].end(), number) != groups[g].end())
                return g;

        return groups.size();
    };

    std::string out = front;
    for (std::size_t start = 0; start < text.size();)
    {
        std::size_t const end = std::min(text.find('\n', start), text.size());
        std::string_view const line = text.substr(start, end - start);
        bool const hadBreak = end < text.size();
        start = end + 1;

        // An entry line: a handle at its start (after a bullet, a number, "**" or "[["), followed by
        // nothing, by a colon and a note, or by more handles. "R4 is the best pick." is a sentence.
        std::string_view rest = line;
        while (!rest.empty() && (rest.front() == ' ' || rest.front() == '-' || rest.front() == '*' || rest.front() == '['
                                 || rest.front() == '.' || std::isdigit(static_cast<unsigned char>(rest.front()))))
            rest.remove_prefix(1);

        std::size_t number = 0;
        std::size_t length = 0;
        bool entry = ReadHandle(rest, number, length);
        // "R2-R13" is turned down by ReadHandle (it guards against "R2-D2"): read here as a handle
        // followed by a dash and another handle.
        if (!entry && rest.size() > 3 && (rest[0] == 'R' || rest[0] == 'r') && IsDigit(rest[1]))
        {
            std::size_t digits = 1;
            std::size_t first = 0;
            while (digits < rest.size() && IsDigit(rest[digits]) && first < 100000)
                first = first * 10 + static_cast<std::size_t>(rest[digits++] - '0');

            std::size_t second = 0;
            std::size_t secondLength = 0;
            if (digits < rest.size() && rest[digits] == '-' && ReadHandle(rest.substr(digits + 1), second, secondLength))
            {
                entry = true;
                number = first;
                length = digits;
            }
        }

        if (entry)
        {
            std::string_view after = rest.substr(length);
            // "R2-R13", "R2 to R13", "R2 through R13": a range of entries is an entry line too.
            auto const skip = [&after]
            {
                while (!after.empty() && (after.front() == '*' || after.front() == ']' || after.front() == '.'
                                          || after.front() == ' ' || after.front() == ',' || after.front() == '-'))
                    after.remove_prefix(1);
            };
            skip();
            for (std::string_view const word : { std::string_view("to "), std::string_view("through "),
                                                 std::string_view("and ") })
                if (after.substr(0, word.size()) == word)
                {
                    after.remove_prefix(word.size());
                    skip();
                }

            std::size_t next = 0;
            std::size_t nextLength = 0;
            entry = after.empty() || after.front() == ':' || ReadHandle(after, next, nextLength);
        }

        // A row of a lookup whose verdict has a row of its own: the verdict goes in front, once.
        bool verdictAgain = false;
        if (entry)
            for (std::size_t l = 0; l < leads.size(); ++l)
            {
                // The verdict row written a second time, with a note ("R1: these serve the Horde; R2 is in
                // Undercity"): it is shown already, so the note stands as the sentence it is. As an entry
                // with a note it was shown twice and its note cut short.
                if (done[groups.size() + l] && number == leads[l].Row)
                    verdictAgain = true;

                if (done[groups.size() + l])
                    continue;

                if (number == leads[l].Row)
                    done[groups.size() + l] = true;
                else if (std::find(leads[l].Members.begin(), leads[l].Members.end(), number) != leads[l].Members.end()
                         && rows.Find(leads[l].Row))
                {
                    done[groups.size() + l] = true;
                    out += "R" + std::to_string(leads[l].Row) + "\n";
                    if (filled)
                        ++*filled;
                }
            }

        if (verdictAgain)
        {
            // What follows the verdict's handle, past any further verdict handles ("R1 and R7: you have learned
            // neither"): those rows are shown already, and as words in the note they read "and Herbalism not
            // learned: you have not learned Herbalism".
            std::string_view note = rest.substr(length);
            for (;;)
            {
                while (!note.empty() && (note.front() == ':' || note.front() == ' ' || note.front() == ',' || note.front() == ';'
                                         || note.front() == '-' || note.front() == '*' || note.front() == ']' || note.front() == '.'))
                    note.remove_prefix(1);

                std::string_view next = note;
                if (StartsWith(next, "and "))
                    next.remove_prefix(4);

                std::size_t other = 0;
                std::size_t otherLength = 0;
                if (!ReadHandle(next, other, otherLength)
                    || std::none_of(leads.begin(), leads.end(), [other](RowBook::Lead const& lead) { return lead.Row == other; }))
                    break;

                note = next.substr(otherLength);
            }

            if (!note.empty())
            {
                out.append(note);
                if (hadBreak)
                    out += '\n';
            }

            continue;
        }

        std::size_t const group = entry ? groupOf(number) : groups.size();
        if (group == groups.size())
        {
            out.append(line);
            if (hadBreak)
                out += '\n';

            continue;
        }

        if (done[group])
            continue; // the group is shown already: this line is one of its entries again

        done[group] = true;
        std::size_t shown = 0;
        for (std::size_t const member : groups[group])
            if (rows.Find(member))
            {
                out += "R" + std::to_string(member) + "\n";
                ++shown;
            }

        if (filled)
            *filled = std::max(*filled, shown);
    }

    return out;
}

void RowBook::Reorder(std::size_t from, std::vector<std::size_t> const& order)
{
    std::vector<std::string> moved;
    for (std::size_t const number : order)
        moved.push_back(number > from && number <= _rows.size() ? std::move(_rows[number - 1]) : std::string());

    // Rows the lookup registered but did not show cannot be referred to: they stay, withdrawn.
    for (std::size_t i = from; i < _rows.size(); ++i)
        _rows[i] = i - from < moved.size() ? std::move(moved[i - from]) : std::string();

    std::map<std::size_t, std::string> more(_more.begin(), _more.upper_bound(from));
    for (std::size_t i = 0; i < order.size(); ++i)
        if (auto const found = _more.find(order[i]); found != _more.end() && order[i] > from)
            more.emplace(from + i + 1, std::move(found->second));

    _more = std::move(more);

    std::map<std::size_t, std::pair<std::uint32_t, std::uint32_t>> levels(_levels.begin(), _levels.upper_bound(from));
    for (std::size_t i = 0; i < order.size(); ++i)
        if (auto const found = _levels.find(order[i]); found != _levels.end() && order[i] > from)
            levels.emplace(from + i + 1, found->second);

    _levels = std::move(levels);

    std::map<std::size_t, std::set<std::string>> facts(_facts.begin(), _facts.upper_bound(from));
    for (std::size_t i = 0; i < order.size(); ++i)
        if (auto const found = _facts.find(order[i]); found != _facts.end() && order[i] > from)
            facts.emplace(from + i + 1, std::move(found->second));

    _facts = std::move(facts);

    auto const moveKeys = [from, &order](auto& byRow)
    {
        std::remove_reference_t<decltype(byRow)> moved(byRow.begin(), byRow.upper_bound(from));
        for (std::size_t i = 0; i < order.size(); ++i)
            if (auto const found = byRow.find(order[i]); found != byRow.end() && order[i] > from)
                moved.emplace(from + i + 1, std::move(found->second));

        byRow = std::move(moved);
    };
    moveKeys(_openings);
    moveKeys(_named);
    moveKeys(_tags);

    if (_kinds.empty())
        return;

    // What was registered about a row moves with it: its kind, its lookup, its list.
    GrowMeta();
    std::map<std::size_t, std::size_t> renumbered; // the old number of a row and its new one
    for (std::size_t i = 0; i < order.size(); ++i)
        if (order[i] > from && order[i] <= _rows.size() && from + i < _rows.size())
            renumbered.emplace(order[i], from + i + 1);

    std::vector<RowKind> const kinds = _kinds;
    std::vector<LeadPlace> const places = _places;
    std::vector<bool> const adopted = _adopted;
    std::vector<std::uint16_t> const lookupOf = _lookupOf;
    std::vector<std::uint16_t> const listOf = _listOf;
    for (std::size_t i = from; i < _rows.size(); ++i)
    {
        _kinds[i] = RowKind::Plain;
        _adopted[i] = false;
        _listOf[i] = 0;
    }

    for (auto const& [before, after] : renumbered)
    {
        _kinds[after - 1] = kinds[before - 1];
        _places[after - 1] = places[before - 1];
        _adopted[after - 1] = adopted[before - 1];
        _lookupOf[after - 1] = lookupOf[before - 1];
        _listOf[after - 1] = listOf[before - 1];
    }

    auto const renumber = [&renumbered, from](std::vector<std::size_t>& numbers)
    {
        std::vector<std::size_t> out;
        for (std::size_t const number : numbers)
            if (number <= from)
                out.push_back(number);
            else if (auto const found = renumbered.find(number); found != renumbered.end())
                out.push_back(found->second);

        std::sort(out.begin(), out.end());
        numbers = std::move(out);
    };

    for (List& list : _lists)
    {
        renumber(list.Members);
        if (list.Head > from)
        {
            auto const found = renumbered.find(list.Head);
            list.Head = found == renumbered.end() ? 0 : found->second;
        }
    }

    // A cut noted while the lookup ran (NoteWholeLists inside explain npc) holds the numbers its rows had then: a
    // trainer registers its spell rows before the verdict row it shows above them.
    for (Cut& cut : _cuts)
        renumber(cut.Kept);
}

std::string NumberRowsAsShown(std::string const& result, std::size_t from, RowBook& rows)
{
    std::vector<std::size_t> order; // the old number of each new handle, counted from `from` + 1
    std::string out;
    for (std::size_t at = 0; at < result.size();)
    {
        std::size_t const tag = result.find(RowTag, at);
        std::size_t number = 0;
        std::size_t length = 0;
        if (tag == std::string::npos
            || !ReadHandle(std::string_view(result).substr(tag + RowTag.size()), number, length) || number <= from)
        {
            std::size_t const end = tag == std::string::npos ? result.size() : tag + RowTag.size();
            out.append(result, at, end - at);
            at = end;
            continue;
        }

        auto const known = std::find(order.begin(), order.end(), number);
        std::size_t const position = static_cast<std::size_t>(known - order.begin());
        if (known == order.end())
            order.push_back(number);

        out.append(result, at, tag + RowTag.size() - at);
        out += "R" + std::to_string(from + position + 1);
        at = tag + RowTag.size() + length;
    }

    rows.Reorder(from, order);
    return out;
}

std::size_t RowOnLine(std::string_view line)
{
    std::size_t const tag = line.rfind(RowTag);
    std::size_t number = 0;
    std::size_t length = 0;
    return tag != std::string_view::npos && ReadHandle(line.substr(tag + RowTag.size()), number, length) ? number : 0;
}

std::string WithoutRowBookChars(std::string text)
{
    std::erase_if(text, [](char c) { return RowBookChars.find(c) != std::string_view::npos; });
    return text;
}

namespace
{
// How many entries a lookup says it did not write of the list above this line: the number behind MoreChar. 0 for any
// other line, also for one that counts entries of another kind ("- (3 more not listed, no way to the item ...)").
std::size_t UnlistedOn(std::string_view line)
{
    std::size_t at = line.find(MoreChar);
    std::size_t number = 0;
    for (at = at == std::string_view::npos ? line.size() : at + 1; at < line.size() && IsDigit(line[at]); ++at)
        number = number * 10 + static_cast<std::size_t>(line[at] - '0');

    return number;
}

// The same line as a reader has it, "- (14 more not listed)", with a remark behind a semicolon in some: where its
// number stands and where the words behind that end. Nothing for any other line.
std::pair<std::size_t, std::size_t> UnlistedWords(std::string_view line)
{
    constexpr std::string_view More = "- (";
    constexpr std::string_view Unlisted = " more not listed";
    std::size_t const open = line.find_first_not_of(' ');
    if (open == std::string_view::npos || line.compare(open, More.size(), More) != 0)
        return {};

    std::size_t const digits = open + More.size();
    std::size_t const stop = std::min(line.find_first_not_of("0123456789", digits), line.size());
    std::size_t const behind = stop + Unlisted.size();
    bool const says = stop > digits && line.compare(stop, Unlisted.size(), Unlisted) == 0 && behind < line.size()
        && (line[behind] == ')' || line[behind] == ';');
    return says ? std::pair(digits, behind) : std::pair<std::size_t, std::size_t>();
}

// Whether a lookup says somewhere that its entries, or those of one of its lists, are the whole answer.
bool SaysWhole(std::string_view result)
{
    return result.find(AnswerChar) != std::string_view::npos || result.find(ListChar) != std::string_view::npos;
}
}

void NoteWholeLists(std::string_view result, RowBook& rows)
{
    std::vector<std::size_t> kept;
    std::size_t unlisted = 0;
    auto const close = [&]
    {
        if (kept.size() >= 4 || (unlisted && !kept.empty()))
            rows.NoteCut(kept, unlisted);

        kept.clear();
        unlisted = 0;
    };

    for (std::size_t start = 0; start < result.size();)
    {
        std::size_t const end = std::min(result.find('\n', start), result.size());
        std::string_view const line = Trimmed(result.substr(start, end - start));
        start = end + 1;
        std::size_t const tag = line.rfind(RowTag);
        if (tag == std::string_view::npos)
        {
            // A line without an entry that ends in a colon opens the next section.
            if (!line.empty() && line.back() == ':')
                close();
            else if (std::size_t const count = UnlistedOn(line))
                unlisted = count;

            continue;
        }

        if (std::size_t const number = RowOnLine(line); number && rows.KindOf(number) == RowKind::Plain)
            kept.push_back(number);
    }

    close();
}

// Two parts of the note KeepTopRows writes under a list it cut (RowBook::CutLine): what follows the number of entries
// left without a code, and what follows the number of entries not kept at all.
constexpr char const* CutNote = " of the entries above have no handle";
constexpr char const* UnlistedNote = " more are not listed.";
constexpr char const* RankLower = ": they rank lower";

std::string KeepTopRows(std::string const& result, std::size_t max, RowBook& rows, bool ranked, std::size_t total,
    bool countable)
{
    // A section is opened by a line without a handle that ends in a colon; only sections that
    // hold entries count.
    auto const opensSection = [](std::string_view line)
    {
        line = Trimmed(line);
        return !line.empty() && line.back() == ':' && line.find(RowTag) == std::string_view::npos;
    };

    // A verdict's row is no entry of the list.
    auto const concludes = [&rows](std::string_view line)
    {
        return rows.KindOf(RowOnLine(line)) != RowKind::Plain;
    };

    // By part of the result, the one in front of the first heading included: its entries, those it says are not
    // written among them.
    std::vector<std::size_t> held(1, 0);
    std::size_t sections = 0;
    bool counted = false;
    for (std::size_t start = 0; start < result.size();)
    {
        std::size_t const end = std::min(result.find('\n', start), result.size());
        std::string_view const line = std::string_view(result).substr(start, end - start);
        start = end + 1;
        if (opensSection(line))
        {
            counted = false;
            held.push_back(0);
        }
        else if (line.find(RowTag) == std::string_view::npos)
            held.back() += UnlistedOn(line);
        else if (!concludes(line))
        {
            ++held.back();
            sections += counted ? 0 : 1;
            counted = true;
        }
    }

    // One list keeps `max`; several share twice that, at least two each.
    if (sections > 1)
        max = std::max<std::size_t>(2, std::min(max, 2 * max / sections));

    // A result that says its entries are shown whole keeps a code on every one of them, as far as a group
    // shown whole may reach: "show every one of the entries below" over seven entries of which six had a
    // code sent the model into writing codes in a loop until its tokens ran out.
    if (SaysWhole(result))
        max = std::max(max, MaxPinnedEntries);

    // The entries at the front that can be acted on now keep theirs as well: they open the answer (RowBook::Due).
    std::size_t const due = std::min(rows.DueHere(), MaxPinnedEntries);
    // Of a list with one entry more than is kept that one stays too: "(1 more not shown)" takes the line it would have.
    std::size_t part = 0;
    auto const most = [&]
    {
        std::size_t const all = total && sections <= 1 ? std::max(total, held[part]) : held[part];
        return all == max + 1 ? all : max;
    };
    std::size_t entries = 0;
    std::string out;
    std::size_t shown = 0;
    std::size_t hidden = 0;
    std::size_t hiddenHere = 0; // in the section being read
    std::size_t unlistedHere = 0; // entries of it the lookup itself did not write
    std::vector<std::size_t> kept;

    // Each section is a list of its own: an answer that shows all of one says how many more that
    // one has, not what the other sections hold.
    auto const closeSection = [&]()
    {
        // The lookup's own total counts what it did not list at all and leaves out entries of
        // another kind at the end of the list (the known flight points after the missing ones).
        std::size_t const more = total && sections <= 1 ? (total > kept.size() ? total - kept.size() : 0)
                                                        : hiddenHere + unlistedHere;
        if (countable && more && (hiddenHere || (unlistedHere && !kept.empty())))
            rows.NoteCut(kept, more);
        // A list short enough to keep whole: an answer that shows a good part of it and not all still says
        // how many it left out (five of eight quests in the log, with no word about the other three).
        else if (countable && !hiddenHere && kept.size() >= 4)
            rows.NoteCut(kept, more);

        kept.clear();
        hiddenHere = 0;
        unlistedHere = 0;
    };

    for (std::size_t start = 0; start < result.size();)
    {
        std::size_t const end = std::min(result.find('\n', start), result.size());
        std::string_view const line = std::string_view(result).substr(start, end - start);
        start = end + 1;
        if (opensSection(line))
        {
            closeSection();
            shown = 0;
            ++part;
        }

        std::size_t const tag = line.rfind(RowTag);
        // The row of a verdict is never cut and takes no place among the top ones (the verdicts of a rare list stand
        // after forty rares).
        if (tag != std::string_view::npos && concludes(line))
        {
            out.append(line);
            out += '\n';
            continue;
        }

        entries += tag != std::string_view::npos ? 1 : 0;
        if (tag != std::string_view::npos && ++shown > most() && entries > due)
        {
            // The row goes too: a handle the model was not shown must not work.
            std::size_t number = 0;
            std::size_t length = 0;
            if (ReadHandle(line.substr(tag + RowTag.size()), number, length))
                rows.Hide(number);

            // The entry stays as text, without its code: it cannot be shown as an entry, but the
            // model can still say that it exists, count it, or name it in a sentence. Dropping the
            // text made a raid's loot look like two items a boss.
            if (hidden < MaxHiddenLinesKept)
            {
                out.append(line.substr(0, tag));
                out += '\n';
            }

            ++hidden;
            ++hiddenHere;
            continue;
        }

        if (tag != std::string_view::npos)
        {
            std::size_t number = 0;
            std::size_t length = 0;
            if (ReadHandle(line.substr(tag + RowTag.size()), number, length))
                kept.push_back(number);
        }
        else
            unlistedHere += UnlistedOn(line);

        out.append(line);
        out += '\n';
    }

    closeSection();

    if (hidden)
    {
        RowBook::CutLine note;
        note.Plain = std::min(hidden, MaxHiddenLinesKept);
        note.Unlisted = hidden - note.Plain;
        note.Ranked = ranked && sections <= 1;
        note.Text = "(" + std::to_string(note.Plain) + CutNote + (note.Ranked ? RankLower : "")
            + ". Only entries with a handle can be shown as entries; the others may be counted or named in the sentence."
            + (note.Unlisted ? " " + std::to_string(note.Unlisted) + UnlistedNote : std::string()) + ")";
        out += note.Text + "\n";
        rows.NoteCutLine(std::move(note));
    }

    return out;
}

namespace
{
// "R2, R3, R4" for a line that is nothing but a range of handles ("R2-R4", "- R2 to R4."); empty
// for any other line, and when the range stands for no row.
std::string SpellOutRange(std::string_view line, RowBook const& rows, std::vector<std::size_t> const* listed,
    bool anyCase = false)
{
    std::string_view const rest = StripEntryStart(line);
    std::vector<std::size_t> run;
    std::size_t length = 0;
    if (!ReadRange(rest, run, length, anyCase))
        return {};

    std::string_view const after = Trimmed(StripEntryEnd(rest.substr(length)));
    if (after.find_first_not_of(".,;:") != std::string_view::npos)
        return {};

    bool tooLong = false;
    std::string out;
    for (std::size_t const handle : RunMembers(run, rows, listed, tooLong))
        out += (out.empty() ? "R" : ", R") + std::to_string(handle);

    return tooLong ? std::string() : out;
}

// Is the line an entry: a handle, possibly decorated, then nothing, a separator or more handles?
// `rest` receives the line from its first handle on, `number` and `length` describe that handle.
bool ReadEntry(std::string_view line, std::string_view& rest, std::size_t& number, std::size_t& length)
{
    rest = StripEntryStart(line);
    if (!ReadHandle(rest, number, length))
        return false;

    // Past any further handles ("R1, R2 and R3"), to what follows the last one.
    std::string_view tail = rest.substr(length);
    for (;;)
    {
        tail = Trimmed(StripEntryEnd(tail));
        std::string_view next = tail;
        while (!next.empty() && (next.front() == ',' || next.front() == ';'))
            next = Trimmed(next.substr(1));

        if (StartsWith(next, "and "))
            next = Trimmed(next.substr(4));

        next = StripEntryStart(next);
        std::size_t nextNumber = 0;
        std::size_t nextLength = 0;
        if (!ReadHandle(next, nextNumber, nextLength))
            break;

        tail = next.substr(nextLength);
    }

    // "R1 and R2" and "R2: best" are entries; "R1 and the vendor next to it" and "R2 and R3 are the
    // nearest" are sentences, whose handles become links where they stand.
    return tail.empty() || std::string_view(":-,.;").find(tail.front()) != std::string_view::npos;
}
}

std::vector<std::string> Facts(std::string_view linked)
{
    static constexpr std::array<std::string_view, 7> things =
        { "item", "quest", "npc", "object", "spell", "dungeon", "member" };
    std::vector<std::string> facts;
    auto const add = [&facts](std::string fact)
    {
        if (!fact.empty() && std::find(facts.begin(), facts.end(), fact) == facts.end())
            facts.push_back(std::move(fact));
    };
    auto const digits = [&add](std::string_view text)
    {
        for (std::size_t i = 0; i < text.size();)
        {
            if (!IsDigit(text[i]))
            {
                ++i;
                continue;
            }

            std::size_t end = i;
            while (end < text.size() && IsDigit(text[end]))
                ++end;

            add(std::string(text.substr(i, end - i)));
            i = end;
        }
    };

    for (std::size_t i = 0; i < linked.size();)
    {
        std::size_t const open = linked.find("[[", i);
        digits(linked.substr(i, open == std::string_view::npos ? open : open - i));
        if (open == std::string_view::npos)
            break;

        std::size_t const close = linked.find("]]", open);
        if (close == std::string_view::npos)
        {
            digits(linked.substr(open));
            break;
        }

        std::string_view const body = linked.substr(open + 2, close - open - 2);
        std::size_t const colon = body.find(':');
        std::string_view const kind = body.substr(0, colon);
        if (colon != std::string_view::npos && std::find(things.begin(), things.end(), kind) != things.end())
        {
            // A thing: its kind and id are one fact.
            std::size_t end = colon + 1;
            while (end < body.size() && IsDigit(body[end]))
                ++end;

            add(std::string(body.substr(0, end)));
        }
        else if (colon != std::string_view::npos)
            digits(kind == "loc" ? WithoutWalk(body.substr(colon + 1)) : body.substr(colon + 1));

        i = close + 2;
    }

    return facts;
}

bool RepeatsRow(std::string_view sentence, std::string_view row)
{
    std::vector<std::string> const said = Facts(sentence);
    if (said.empty())
        return false;

    std::vector<std::string> const shown = Facts(row);
    return std::all_of(said.begin(), said.end(), [&shown](std::string const& fact)
    {
        return std::find(shown.begin(), shown.end(), fact) != shown.end();
    });
}

// What a link is of, from the inside of its marker: "item:123" for a thing, "loc:zone:x:y" for a place (what
// follows is a name or a distance); empty for a styled part, which is no link.
std::string_view LinkTarget(std::string_view body)
{
    std::string_view const kind = body.substr(0, body.find(':'));
    if (kind == "dim" || kind == "good" || kind == "warn" || kind == "bad" || kind == "money" || kind == "skill"
        || kind == "tip")
        return {};

    std::size_t colons = kind == "loc" ? 4 : 2;
    std::size_t end = 0;
    while (colons && end < body.size())
    {
        end = body.find(':', end);
        if (end == std::string_view::npos)
            break;

        ++end;
        --colons;
    }

    return !colons && end != std::string_view::npos && end > 0 ? body.substr(0, end - 1) : body;
}

// The targets of the links in a text, in order.
std::vector<std::string_view> LinkTargets(std::string_view text)
{
    std::vector<std::string_view> targets;
    for (std::size_t at = text.find("[["); at != std::string_view::npos; at = text.find("[[", at + 2))
    {
        std::size_t const close = text.find("]]", at);
        if (close == std::string_view::npos)
            break;

        if (std::string_view const target = LinkTarget(text.substr(at + 2, close - at - 2)); !target.empty())
            targets.push_back(target);
    }

    return targets;
}

bool NamesTwice(std::string_view sentence)
{
    std::vector<std::string_view> const targets = LinkTargets(sentence);
    for (std::size_t i = 0; i < targets.size(); ++i)
        if (std::find(targets.begin(), targets.begin() + static_cast<std::ptrdiff_t>(i), targets[i])
            != targets.begin() + static_cast<std::ptrdiff_t>(i))
            return true;

    return false;
}

std::string TrimRepeats(std::string_view sentence, std::string_view verdictRows)
{
    std::vector<std::string> const shown = Facts(verdictRows);
    // The parts, each with the separator that stands in front of it.
    std::vector<std::pair<std::string_view, std::string_view>> parts;
    std::string_view separator;
    std::size_t start = 0;
    int depth = 0;
    for (std::size_t i = 0; i < sentence.size(); ++i)
    {
        char const c = sentence[i];
        if (c == '(')
            ++depth;
        else if (c == ')' && depth)
            --depth;
        else if (c == '[' && i + 1 < sentence.size() && sentence[i + 1] == '[')
        {
            // A link is one piece: its name may hold a comma.
            std::size_t const close = sentence.find("]]", i);
            if (close == std::string_view::npos)
                break;

            i = close + 1;
        }
        else if (!depth && (c == ';' || c == '.' || c == ',') && i + 1 < sentence.size() && sentence[i + 1] == ' ')
        {
            parts.emplace_back(separator, sentence.substr(start, i - start));
            separator = sentence.substr(i, 2);
            start = i + 2;
            ++i;
        }
    }

    parts.emplace_back(separator, sentence.substr(start));
    std::string out;
    bool dropped = false;
    for (auto const& [before, part] : parts)
    {
        std::vector<std::string> const said = Facts(part);
        auto const numbers = std::count_if(said.begin(), said.end(), [](std::string const& fact)
        {
            return !fact.empty()
                && std::all_of(fact.begin(), fact.end(), [](unsigned char c) { return std::isdigit(c); });
        });
        // One number may be there by chance (the asker's level 40 and "a 40-player raid"): two are a restatement.
        if (numbers >= 2 && std::all_of(said.begin(), said.end(), [&shown](std::string const& fact)
            {
                return std::find(shown.begin(), shown.end(), fact) != shown.end();
            }))
        {
            dropped = true;
            continue;
        }

        if (!Trimmed(part).empty())
            out += (out.empty() ? std::string() : std::string(before)) + std::string(part);
    }

    if (!dropped)
        return std::string(sentence);

    while (!out.empty() && (out.back() == ' ' || out.back() == ',' || out.back() == ';' || out.back() == ':'))
        out.pop_back();

    if (out.empty())
        return out;

    out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    if (out.back() != '.' && out.back() != '!' && out.back() != '?')
        out += '.';

    return out;
}

bool NamedMoreThanWritten(std::string_view written, std::string_view linked, RowBook const& rows)
{
    return NamedMoreThanWritten(written, linked, rows, false);
}

bool NamedMoreThanWritten(std::string_view written, std::string_view linked, RowBook const& rows, bool realLinks)
{
    std::map<std::size_t, std::size_t> codes; // how often each code stands in what the model wrote
    for (std::size_t i = 0; i < written.size();)
    {
        std::size_t handle = 0;
        std::size_t length = 0;
        if ((i == 0 || !IsWord(written[i - 1])) && ReadHandle(written.substr(i), handle, length) && rows.Find(handle))
        {
            ++codes[handle];
            i += std::max<std::size_t>(length, 1);
        }
        else
            ++i;
    }

    std::vector<std::string_view> const targets = LinkTargets(linked);
    for (auto const& [handle, count] : codes)
    {
        std::string const name = InlineHandles("R" + std::to_string(handle), rows, nullptr, realLinks);
        std::vector<std::string_view> const own = LinkTargets(name);
        if (name.compare(0, 2, "[[") != 0 || own.empty())
            continue;

        if (static_cast<std::size_t>(std::count(targets.begin(), targets.end(), own.front())) > count)
            return true;
    }

    return false;
}

std::string ExpandRows(std::string_view text, RowBook const& rows, std::vector<std::size_t>* listed)
{
    // Without a memory of its own the caller's answer is this one piece.
    std::vector<std::size_t> here;
    std::vector<std::size_t>& shown = listed ? *listed : here;
    std::string out;
    for (std::size_t start = 0; start < text.size();)
    {
        std::size_t const end = std::min(text.find('\n', start), text.size());
        bool const hasBreak = end < text.size();
        std::string_view const line = text.substr(start, end - start);
        start = end + 1;

        // "R2-R4" on a line of its own lists those entries.
        std::string const spelled = SpellOutRange(line, rows, &shown);
        if (!spelled.empty())
        {
            std::string const expanded = ExpandRows(spelled, rows, &shown);
            out += expanded;
            if (hasBreak && !expanded.empty())
                out += '\n';

            continue;
        }

        std::string_view rest;
        std::size_t number = 0;
        std::size_t length = 0;
        bool const entry = ReadEntry(line, rest, number, length);
        if (!entry)
        {
            // What is left of a code when the model's tokens ran out in the middle of one ("R"), or a code
            // written with a doubled letter ("RR1"): nothing for the player to read.
            if (std::string_view const bare = Trimmed(line); !bare.empty() && bare.front() == 'R'
                && bare.find_first_not_of("R0123456789") == std::string_view::npos)
                continue;

            // A code inside the model's sentence stands for its row's subject, the link the row begins with
            // ("[Darkshore] fits level 11; [Arathi Highlands] is too high"). A row that no link can stand for (a
            // sentence about several things, one that begins with plain words) cannot be named in passing ("this
            // goes from Stormwind...", "is nearest; is the long walk"): the rows the sentence points at are shown
            // in its place. Every row written as a sentence was treated so, and seven sentences in ten that named
            // a row were lost, most of them the opening of the answer.
            {
                std::string pointed;
                bool unnameable = false;
                for (std::size_t i = 0; i < line.size();)
                {
                    std::size_t handle = 0;
                    std::size_t handleLength = 0;
                    if ((i == 0 || !IsWord(line[i - 1])) && ReadHandle(line.substr(i), handle, handleLength))
                    {
                        if (std::string const* row = rows.Find(handle))
                        {
                            pointed += "R" + std::to_string(handle) + "\n";
                            // What the code would become in the sentence: a link names the row, words do not.
                            unnameable = unnameable
                                || (RowLabel(*row).empty()
                                    && InlineHandles("R" + std::to_string(handle), rows).compare(0, 2, "[[") != 0);
                        }

                        i += std::max<std::size_t>(handleLength, 1);
                    }
                    else
                        ++i;
                }

                if (unnameable)
                {
                    std::string expanded = ExpandRows(pointed, rows, &shown);
                    while (!expanded.empty() && expanded.back() == '\n')
                        expanded.pop_back();

                    out += expanded;
                    if (hasBreak && !expanded.empty())
                        out += '\n';

                    continue;
                }
            }

            out += InlineHandles(line, rows, &shown);
            if (hasBreak)
                out += '\n';

            continue;
        }

        // One or more handles ("R3, R5"), then an optional note of the model's own.
        std::vector<std::string const*> found;
        bool unknown = false;
        for (;;)
        {
            std::string const* row = rows.Find(number);
            unknown = unknown || !row;
            // An entry is shown once: listed a second time (with a remark of the model's behind it), the row
            // stood twice in the answer, the second with a cut-off tail ("For you: cannot use  it is mail, which
            // a mage").
            if (row && std::find(shown.begin(), shown.end(), number) == shown.end())
            {
                found.push_back(row);
                shown.push_back(number);
            }

            rest = StripEntryEnd(rest.substr(length));
            std::string_view next = Trimmed(rest);
            while (!next.empty() && (next.front() == ',' || next.front() == ';'))
                next = Trimmed(next.substr(1));

            if (StartsWith(next, "and "))
                next = Trimmed(next.substr(4));

            next = StripEntryStart(next);
            if (!ReadHandle(next, number, length))
                break;

            rest = next;
        }

        // A handle nobody gave out takes its line with it; nothing sensible can be shown for it.
        if (found.empty())
            continue;

        std::string_view note = Trimmed(rest);
        while (!note.empty() && std::string_view(":-,.;").find(note.front()) != std::string_view::npos)
            note = Trimmed(note.substr(1));

        if (std::none_of(note.begin(), note.end(), IsWord))
            note = {};

        for (std::size_t i = 0; i < found.size(); ++i)
        {
            out += *found[i];

            // The model's own words go at the end, dimmed.
            // Not behind a row that is a whole sentence: the note stood there cut off after a few words ("For
            // you: cannot use.  it is mail, which a mage"), and the row then also stood twice.
            if (i + 1 == found.size() && !note.empty() && (found[i]->empty() || found[i]->back() != '.'))
            {
                // An id in the note ("quest:1446") is a reference too, and a link cannot sit inside a
                // dimmed part, so such a note is shown as ordinary text.
                std::string const words = WrapBareIds(FirstWords(InlineHandles(note, rows, &shown), MaxNoteWords));
                out += "  " + (words.find("[[") == std::string::npos ? "[[dim:" + CleanPart(words) + "]]" : words);
            }

            if (i + 1 < found.size() || hasBreak)
                out += '\n';
        }
    }

    return out;
}

// ---------------------------------------------------------------------------------------------
// What the rows are, as data
// ---------------------------------------------------------------------------------------------

namespace
{
constexpr std::string_view SaysNoMark = "(this says no; the server shows it first)";
constexpr std::size_t MinCountedEntries = 4; // a list of fewer that nothing was cut from is not counted

// Whether two calls of one kind of lookup are about the same place: the same "zone" argument, or none in
// both. A retry of a lookup in another zone answers another question than the first call did.
bool SamePlace(std::string const& left, std::string const& right)
{
    auto const zone = [](std::string const& arguments)
    {
        nlohmann::json const parsed = nlohmann::json::parse(arguments, nullptr, false);
        if (!parsed.is_object())
            return std::string();

        auto const found = parsed.find("zone");
        return found != parsed.end() && found->is_string() ? Lowered(found->get_ref<std::string const&>())
                                                           : std::string();
    };

    return zone(left) == zone(right);
}

// The handles a line of a lookup result carries, in the order they stand on it.
std::vector<std::size_t> HandlesOnLine(std::string_view line)
{
    std::vector<std::size_t> handles;
    for (std::size_t tag = line.find(RowTag); tag != std::string_view::npos; tag = line.find(RowTag, tag + 1))
    {
        std::size_t number = 0;
        std::size_t length = 0;
        if (ReadHandle(line.substr(tag + RowTag.size()), number, length))
            handles.push_back(number);
    }

    return handles;
}
}

void RowBook::GrowMeta()
{
    if (_kinds.size() < _rows.size())
    {
        _kinds.resize(_rows.size(), RowKind::Plain);
        _places.resize(_rows.size(), LeadPlace::Opens);
        _adopted.resize(_rows.size(), false);
        _lookupOf.resize(_rows.size(), 0);
        _listOf.resize(_rows.size(), 0);
    }
}

RowKind RowBook::KindOf(std::size_t row) const
{
    return row >= 1 && row <= _kinds.size() ? _kinds[row - 1] : RowKind::Plain;
}

bool RowBook::Opens(std::size_t row) const
{
    return KindOf(row) != RowKind::Plain && _places[row - 1] == LeadPlace::Opens;
}

bool RowBook::Adopted(std::size_t row) const
{
    return row >= 1 && row <= _adopted.size() && _adopted[row - 1];
}

std::uint16_t RowBook::LookupOf(std::size_t row) const
{
    return row >= 1 && row <= _lookupOf.size() ? _lookupOf[row - 1] : 0;
}

std::uint16_t RowBook::ListOf(std::size_t row) const
{
    return row >= 1 && row <= _listOf.size() ? _listOf[row - 1] : 0;
}

std::uint16_t RowBook::BeginLookup(std::string kind, std::string arguments)
{
    if (_openLookup)
        CloseLookup();

    GrowMeta();
    Lookup lookup;
    lookup.Kind = std::move(kind);
    lookup.Arguments = std::move(arguments);
    _lookups.push_back(std::move(lookup));
    _openLookup = static_cast<std::uint16_t>(_lookups.size());
    _openList = 0;
    _openCuts.clear();
    _openSubject.clear();
    return _openLookup;
}

std::uint16_t RowBook::BeginList(ListSpec spec)
{
    // A list is of a lookup: one opened outside any is of a lookup of its own.
    if (!_openLookup)
        BeginLookup({}, {});

    List list;
    list.Spec = std::move(spec);
    list.Lookup = _openLookup;
    _lists.push_back(std::move(list));
    _lookups[_openLookup - 1].OwnLists = true;
    _openList = static_cast<std::uint16_t>(_lists.size());
    return _openList;
}

void RowBook::NoteSubject(std::string link)
{
    // Kept as the words the row opens with, not as a number: a lookup may still put its rows in another order.
    if (_openLookup)
        _openSubject = std::move(link);
}

void RowBook::NoteScored()
{
    if (_openLookup)
        _lookups[_openLookup - 1].Scored = true;
}

void RowBook::NoteNearest()
{
    if (_openLookup)
        _lookups[_openLookup - 1].Nearest = true;
}

void RowBook::NoteCountOf(std::size_t part, std::string says)
{
    if (!_openLookup)
        return;

    _lookups[_openLookup - 1].CountOf = part;
    _lookups[_openLookup - 1].CountSays = std::move(says);
}

void RowBook::NoteEntries(std::string what)
{
    if (_openLookup)
        _lookups[_openLookup - 1].Entries = std::move(what);
}

void RowBook::NoteOrder(std::string first)
{
    if (_openLookup)
        _lookups[_openLookup - 1].Order = std::move(first);
}

void RowBook::NoteReadFirst(std::size_t entries)
{
    if (_openLookup)
        _lookups[_openLookup - 1].ReadFirst = entries;
}

std::vector<std::size_t> RowBook::Due(std::uint16_t lookup) const
{
    std::vector<std::size_t> due;
    if (!lookup || lookup > _lookups.size())
        return due;

    std::size_t const entries = std::min(_lookups[lookup - 1].ReadFirst.value_or(0), MaxPinnedEntries);
    for (std::size_t const row : _lookups[lookup - 1].Rows)
        if (due.size() < entries && Find(row) && KindOf(row) == RowKind::Plain)
            due.push_back(row);

    return due;
}

void RowBook::NoteOffer(bool names)
{
    if (!_openLookup)
        return;

    _lookups[_openLookup - 1].Offer = true;
    _lookups[_openLookup - 1].Names = names;
}

void RowBook::NotePart(std::string whole)
{
    if (_openLookup)
        _lookups[_openLookup - 1].Whole = std::move(whole);
}

void RowBook::NoteAbout(std::string thing, std::uint8_t way)
{
    if (!_openLookup)
        return;

    _lookups[_openLookup - 1].About = std::move(thing);
    _lookups[_openLookup - 1].Way = way;
}

void RowBook::NoteSeveral()
{
    if (_openLookup)
        _lookups[_openLookup - 1].Several = true;
}

void RowBook::NoteNotNow()
{
    if (_openLookup)
        _lookups[_openLookup - 1].NotNow = true;
}

std::string RowBook::EndLookup(std::string result, bool usable)
{
    if (!_openLookup)
        BeginLookup({}, {});

    _lookups[_openLookup - 1].Usable = usable;
    ReadParts(result);
    CloseLookup();
    return WithoutRowBookChars(std::move(result));
}

void RowBook::CloseLookup()
{
    if (!_openLookup)
        return;

    GrowMeta();
    Lookup& lookup = _lookups[_openLookup - 1];
    for (List& list : _lists)
    {
        if (list.Lookup != _openLookup || !lookup.OwnLists)
            continue;

        // A list the lookup opened itself: what it said about it is all there is to know.
        std::sort(list.Members.begin(), list.Members.end());
        if (list.Spec.Total > list.Members.size())
            list.Hidden = std::max(list.Hidden, list.Spec.Total - list.Members.size());

        // As KeepTopRows and NoteWholeLists note it for the lists read from text: a list is counted when the
        // lookup held entries back, or when it is long enough that showing a part of it leaves something out
        // worth saying. Two requirement rows of a dungeon are facts about one thing, not a list to count.
        list.Counted = list.Counted
            || (list.Spec.Countable && (list.Hidden > 0 || list.Members.size() >= MinCountedEntries));
        if (list.Spec.Whole && !list.Members.empty())
            _wholes.push_back(list.Members);
    }

    SettleTags();
    lookup.Rows.clear();
    for (std::size_t row = 1; row <= _rows.size(); ++row)
        if (_lookupOf[row - 1] == _openLookup && !_rows[row - 1].empty())
            lookup.Rows.push_back(row);

    // The row of the one thing the lookup explains: the first that opens the way the lookup said (NoteSubject).
    if (!_openSubject.empty())
        for (std::size_t const row : lookup.Rows)
            if (_rows[row - 1].compare(0, _openSubject.size(), _openSubject) == 0)
            {
                lookup.Subject = row;
                break;
            }

    _openLookup = 0;
    _openList = 0;
    _openCuts.clear();
    _openSubject.clear();
}

std::string RowBook::AdoptMarkers(std::string_view result)
{
    // An aside is known by its words up to the character, and so is a list that is whole.
    static constexpr std::array<std::string_view, 4> said = { WholeInOrder, WholeEvery, WholeAll, AsideMark };
    Adoption none;
    Adoption& adopted = _openLookup ? _lookups[_openLookup - 1].Adopted : none;
    auto const numberBefore = [](std::string_view line, std::size_t end)
    {
        std::size_t const last = line.find_last_not_of("0123456789", end ? end - 1 : 0);
        std::string const digits(line.substr(last == std::string_view::npos ? 0 : last + 1, end));
        return static_cast<std::size_t>(std::strtoul(digits.c_str(), nullptr, 10));
    };

    GrowMeta();
    std::string out;
    for (std::size_t start = 0; start < result.size();)
    {
        std::size_t const end = std::min(result.find('\n', start), result.size());
        std::string line(result.substr(start, end - start));
        start = end + 1;
        if (std::size_t const row = RowOnLine(line); IsVerdictLine(line) && Find(row) && KindOf(row) == RowKind::Plain)
        {
            bool const no = line.find(SaysNoMark) != std::string::npos;
            Conclude(row, no ? RowKind::No : RowKind::Verdict,
                line.find(HeadMark) != std::string::npos ? LeadPlace::Heads : LeadPlace::Among);
            _adopted[row - 1] = true;
            ++(no ? adopted.Nos : adopted.Verdicts);
        }

        for (std::string_view const mark : said)
        {
            std::string_view const words = mark.substr(0, mark.size() - 1);
            for (std::size_t at = line.find(words); at != std::string::npos; at = line.find(words, at + 1))
                if (std::size_t const behind = at + words.size(); behind >= line.size() || line[behind] != mark.back())
                {
                    line.insert(behind, 1, mark.back());
                    adopted.Wholes += mark.back() == AsideChar ? 0 : 1;
                }
        }

        if (std::size_t const digits = UnlistedWords(line).first)
            line.insert(digits, 1, MoreChar);

        if (std::size_t const plain = line.find(CutNote); plain != std::string::npos && !CutLineAt(line))
        {
            std::size_t const unlisted = line.find(UnlistedNote);
            NoteCutLine({ line, numberBefore(line, plain),
                unlisted == std::string::npos ? 0 : numberBefore(line, unlisted),
                line.compare(plain + std::string_view(CutNote).size(), std::string_view(RankLower).size(), RankLower)
                    == 0 });
        }

        out += line;
        if (end < result.size())
            out += '\n';
    }

    return out;
}

// What the finished text of a lookup says by its layout: which rows are its rows, which of them stand under one heading
// and so make a list, and what each conclusion stands over.
void RowBook::ReadParts(std::string_view result)
{
    GrowMeta();
    std::uint16_t const number = _openLookup;
    bool const ownLists = _lookups[number - 1].OwnLists;

    // The rows of each section (a line without a handle that ends in a colon opens one, as NoteLeads and
    // KeepTopRows read it) and the verdict rows that stand in it.
    struct Section
    {
        std::vector<std::size_t> Leads;
        std::vector<std::size_t> Others;
        std::size_t              Head = 0; // the verdict row marked as the head of its entries
        std::size_t              Unlisted = 0; // entries its lookup says it did not write (UnlistedOn)
        bool                     Last = false; // it says so under the last of its entries
        std::size_t              Taken = 0;    // entries taken out of it to open the answer (TakenChar)
        bool                     Headed = false;
    };
    std::vector<Section> sections(1);
    std::vector<std::size_t> all;                    // the plain rows, in the order of the text
    std::vector<std::size_t> nos;
    std::map<std::size_t, std::size_t> plainBefore;  // a verdict row and how many plain rows stand above its line
    bool aside = false;
    for (std::size_t start = 0; start < result.size();)
    {
        std::size_t const end = std::min(result.find('\n', start), result.size());
        std::string_view const line = Trimmed(result.substr(start, end - start));
        start = end + 1;
        if (line.find(RowTag) == std::string_view::npos)
        {
            if (!line.empty() && line.back() == ':')
            {
                if (!sections.back().Leads.empty() || !sections.back().Others.empty())
                    sections.emplace_back();

                sections.back().Headed = true;
                aside = line.find(AsideChar) != std::string_view::npos;
            }
            else if (std::size_t const unlisted = UnlistedOn(line))
            {
                sections.back().Unlisted += unlisted;
                sections.back().Last = true;
            }

            continue;
        }

        // Every row the text names is a row of this lookup, also where a replay loaded the rows beforehand.
        for (std::size_t const handle : HandlesOnLine(line))
            if (Find(handle))
                _lookupOf[handle - 1] = number;

        // As the readers before it, the line's last handle is the entry's own.
        std::size_t const row = RowOnLine(line);
        if (!Find(row))
            continue;

        if (aside)
            _asides.insert(row);

        switch (_kinds[row - 1])
        {
            case RowKind::No:
                nos.push_back(row);
                break;
            case RowKind::Verdict:
                sections.back().Leads.push_back(row);
                sections.back().Taken += static_cast<std::size_t>(std::count(line.begin(), line.end(), TakenChar));
                plainBefore[row] = all.size();
                if (_places[row - 1] == LeadPlace::Heads)
                    sections.back().Head = row;

                break;
            case RowKind::Header:
                break;
            case RowKind::Plain:
                sections.back().Others.push_back(row);
                sections.back().Last = false;
                sections.back().Taken += static_cast<std::size_t>(std::count(line.begin(), line.end(), TakenChar));
                all.push_back(row);
                break;
        }
    }

    // Each section with entries is a list, unless the lookup opened its lists itself.
    if (!ownLists)
        for (Section const& section : sections)
        {
            if (section.Others.empty())
                continue;

            List list;
            list.Lookup = number;
            list.Head = section.Head;
            list.Members = section.Others;
            // Held back, and no more than that: whether the list is counted against the budget is for the cuts below.
            list.Hidden = section.Unlisted;
            list.Unwritten = section.Last;
            list.Taken = section.Taken;
            std::sort(list.Members.begin(), list.Members.end());
            _lists.push_back(std::move(list));
            std::uint16_t const id = static_cast<std::uint16_t>(_lists.size());
            for (std::size_t const row : section.Others)
                _listOf[row - 1] = id;

            for (std::size_t const row : section.Leads)
                _listOf[row - 1] = id;

            if (section.Headed)
                ++_lookups[number - 1].Adopted.Sections;
        }

    // What each verdict stands over: the entries of its own section ("Mining not learned" over the ore, not
    // over the herbs). One whose section has none stands in front of what it is about: over the rows that
    // follow it when rows stand above it too (the stock line of an NPC, under that NPC's own row and its
    // quests), else over all of them.
    for (Section const& section : sections)
        for (std::size_t const lead : section.Leads)
        {
            std::vector<std::size_t> over;
            if (ownLists)
            {
                std::uint16_t const list = _listOf[lead - 1];
                over = list && !_lists[list - 1].Members.empty() ? _lists[list - 1].Members : all;
            }
            else if (!section.Others.empty())
                over = section.Others;
            else if (std::size_t const above = plainBefore[lead]; above && above < all.size())
                over.assign(all.begin() + static_cast<std::ptrdiff_t>(above), all.end());
            else
                over = all;

            std::sort(over.begin(), over.end());
            _over[lead] = std::move(over);
        }

    // A "no" is about the whole lookup.
    for (std::size_t const no : nos)
    {
        std::vector<std::size_t> over = all;
        std::sort(over.begin(), over.end());
        _over[no] = std::move(over);
    }

    // Which of the entries are the whole answer. Said of the answer (AnswerChar) that alone counts, else what is said
    // of the lists. In the heading of a list it covers that list, up to the next heading, and each list that says it
    // is a group of its own; anywhere else it covers every entry of the result (the words may stand above its entries
    // or below them). The rows of conclusions are no entries: they come with the rows they stand over.
    _lookups[number - 1].SaysWhole = SaysWhole(result);
    char const said = result.find(AnswerChar) != std::string_view::npos ? AnswerChar : ListChar;
    for (std::size_t at = ownLists ? std::string_view::npos : result.find(said), first = at;
         at != std::string_view::npos; at = result.find(said, at + 1))
    {
        std::size_t from = std::min(result.find('\n', at), result.size());
        std::size_t to = result.size();
        bool const heading = Trimmed(result.substr(at, from - at)).back() == ':';
        if (heading)
            for (std::size_t start = from + 1; start < result.size() && to == result.size();)
            {
                std::size_t const end = std::min(result.find('\n', start), result.size());
                std::string_view const next = Trimmed(result.substr(start, end - start));
                if (!next.empty() && next.back() == ':' && next.find(RowTag) == std::string_view::npos)
                    to = start;

                start = end + 1;
            }
        // Under a heading that said it before, a sentence says it of the same list.
        else if (at != first)
            continue;
        else
            from = 0;

        std::vector<std::size_t> group;
        std::size_t named = 0;
        for (std::size_t const row : HandlesOnLine(result.substr(from, to - from)))
        {
            if (!Find(row))
                continue;

            ++named;
            if (_kinds[row - 1] == RowKind::Plain && std::find(group.begin(), group.end(), row) == group.end())
                group.push_back(row);
        }

        if (group.size() > 1)
            _pinned.push_back(group);

        if (named > 1 && !group.empty())
        {
            std::sort(group.begin(), group.end());
            for (List& list : _lists)
                if (list.Lookup == number && !list.Members.empty()
                    && std::all_of(list.Members.begin(), list.Members.end(), [&group](std::size_t row)
                       {
                           return std::binary_search(group.begin(), group.end(), row);
                       }))
                    list.Spec.Whole = true;

            _wholes.push_back(std::move(group));
        }

        if (!heading || said == AnswerChar)
            break;
    }

    // The cuts noted while the lookup ran: each is of the list that holds its entries.
    for (std::size_t const at : _openCuts)
    {
        Cut const& cut = _cuts[at];
        std::uint16_t best = 0;
        std::size_t shared = 0;
        for (std::size_t i = 0; i < _lists.size(); ++i)
        {
            if (_lists[i].Lookup != number)
                continue;

            std::vector<std::size_t> const& members = _lists[i].Members;
            std::size_t const common = static_cast<std::size_t>(std::count_if(cut.Kept.begin(), cut.Kept.end(),
                [&members](std::size_t row)
                {
                    return std::find(members.begin(), members.end(), row) != members.end();
                }));
            if (common > shared)
            {
                shared = common;
                best = static_cast<std::uint16_t>(i + 1);
            }
        }

        if (!best)
        {
            // Entries the text does not show under any heading: the cut itself is the list.
            List list;
            list.Lookup = number;
            for (std::size_t const row : cut.Kept)
                if (Find(row) && _kinds[row - 1] == RowKind::Plain && !_listOf[row - 1])
                    list.Members.push_back(row);

            if (list.Members.empty())
                continue;

            std::sort(list.Members.begin(), list.Members.end());
            _lists.push_back(std::move(list));
            best = static_cast<std::uint16_t>(_lists.size());
            for (std::size_t const row : _lists[best - 1].Members)
                _listOf[row - 1] = best;
        }

        // Two cuts noted for one list are one count, as the old assembly added them up under one row.
        List& list = _lists[best - 1];
        list.Hidden = list.Counted ? list.Hidden + cut.Hidden : std::max(list.Hidden, cut.Hidden);
        list.Counted = true;
    }

    _openCuts.clear();
}

bool RowBook::HasPlainRows(std::uint16_t lookup) const
{
    for (std::size_t row = 1; row <= _rows.size(); ++row)
        if (LookupOf(row) == lookup && KindOf(row) == RowKind::Plain && !_rows[row - 1].empty())
            return true;

    return false;
}

bool RowBook::IsNoLike(std::size_t row) const
{
    if (row < 1 || row > _rows.size() || _rows[row - 1].empty())
        return false;

    if (KindOf(row) == RowKind::No)
        return true;

    // A verdict that is all its lookup returned ("nothing here is near your level") is the answer of that
    // lookup, and it says that nothing was found.
    return KindOf(row) == RowKind::Verdict && LookupOf(row) && !HasPlainRows(LookupOf(row));
}

bool RowBook::Standing(std::size_t noRow) const
{
    if (!IsNoLike(noRow))
        return false;

    // A "no" beside rows of its own ("your log is empty; the ones below can be picked up here") speaks of those
    // rows: any later lookup that found something moved the answer on. A "no" that is all its lookup returned
    // ("no flight helps", "nothing here is near your level") is that lookup's whole answer: only the same kind
    // of lookup, asked again and finding something, takes its place.
    std::uint16_t const own = LookupOf(noRow);
    bool const alone = own && !HasPlainRows(own);
    // A verdict that names the one thing it found ("There is one innkeeper in Booty Bay: [npc]") was the way to that
    // thing once a later lookup has rows that open with it: what it sells is the answer then.
    bool const found = alone && KindOf(noRow) == RowKind::Verdict;
    for (std::size_t row = 1; row <= _rows.size() && found; ++row)
    {
        std::string const& text = _rows[row - 1];
        std::size_t const close = text.compare(0, 2, "[[") == 0 ? text.find("]]") : std::string::npos;
        if (LookupOf(row) > own && close != std::string::npos
            && _rows[noRow - 1].find(text.substr(0, close + 2)) != std::string::npos)
            return false;
    }

    for (std::size_t later = static_cast<std::size_t>(own) + 1; later <= _lookups.size(); ++later)
    {
        if (alone && (_lookups[later - 1].Kind.empty() || _lookups[later - 1].Kind != _lookups[own - 1].Kind))
            continue;

        if (HasPlainRows(static_cast<std::uint16_t>(later)))
            return false;
    }

    return true;
}

std::vector<std::size_t> RowBook::Certain(bool pastOffers) const
{
    std::vector<std::size_t> out;
    for (std::size_t row = 1; row <= _rows.size(); ++row)
        if (Standing(row) && Find(row))
            out.push_back(row);

    // The verdicts a lookup registered for the whole of itself, when it is the only lookup that gave rows:
    // whatever the answer shows, it shows something of that lookup or nothing at all. The others are left out:
    // among them are lines that only head a list ("this is the stock of ...").
    std::uint16_t only = 0;
    bool several = false;
    for (std::size_t row = 1; row <= _rows.size(); ++row)
        if (Find(row) && LookupOf(row) && !(pastOffers && _lookups[LookupOf(row) - 1].Offer))
        {
            several = several || (only && only != LookupOf(row));
            only = LookupOf(row);
        }

    if (only && !several)
        for (std::size_t row = 1; row <= _rows.size(); ++row)
        {
            if (!Find(row) || KindOf(row) != RowKind::Verdict || !Opens(row) || LookupOf(row) != only
                || std::find(out.begin(), out.end(), row) != out.end())
                continue;

            std::uint16_t const list = ListOf(row);
            if (!list || _lists[list - 1].Members.empty())
                out.push_back(row);
        }

    return out;
}

std::vector<std::size_t> RowBook::Under(std::size_t lead) const
{
    std::vector<std::size_t> out;
    RowKind const kind = KindOf(lead);
    if (kind == RowKind::Plain || lead < 1 || lead > _rows.size() || _rows[lead - 1].empty())
        return out;

    std::uint16_t const list = ListOf(lead);
    std::uint16_t const lookup = LookupOf(lead);
    if (kind == RowKind::Header)
        return list ? _lists[list - 1].Members : out;

    if (auto const stored = _over.find(lead); stored != _over.end())
        out = stored->second;
    else if (list && !_lists[list - 1].Members.empty() && kind != RowKind::No)
        out = _lists[list - 1].Members;
    else
        for (std::size_t row = 1; row <= _rows.size(); ++row)
            if (LookupOf(row) == lookup && KindOf(row) == RowKind::Plain)
                out.push_back(row);

    // A verdict that is all its lookup returned: over the rows the same kind of lookup gave elsewhere in
    // the question, about the same place (ore and herbs of one zone are two halves of one answer).
    if (lookup && !HasPlainRows(lookup))
        for (std::size_t other = 1; other <= _lookups.size(); ++other)
        {
            if (other == lookup || _lookups[other - 1].Kind.empty()
                || _lookups[other - 1].Kind != _lookups[lookup - 1].Kind
                || !SamePlace(_lookups[other - 1].Arguments, _lookups[lookup - 1].Arguments))
                continue;

            for (std::size_t row = 1; row <= _rows.size(); ++row)
                if (LookupOf(row) == other && KindOf(row) == RowKind::Plain)
                    out.push_back(row);
        }

    out.erase(std::remove_if(out.begin(), out.end(), [this](std::size_t row)
        {
            return row < 1 || row > _rows.size() || _rows[row - 1].empty();
        }), out.end());
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

nlohmann::json RowBook::Meta() const
{
    static constexpr std::string_view letters = "PVNH";
    std::string kinds;
    nlohmann::json opens = nlohmann::json::array();
    for (std::size_t row = 1; row <= _rows.size(); ++row)
    {
        kinds += letters[static_cast<std::size_t>(KindOf(row))];
        if (Opens(row))
            opens.push_back(row);
    }

    nlohmann::json adopted = nlohmann::json::array();
    nlohmann::json lookupOf = nlohmann::json::array();
    nlohmann::json listOf = nlohmann::json::array();
    for (std::size_t row = 1; row <= _rows.size(); ++row)
    {
        if (Adopted(row))
            adopted.push_back(row);

        lookupOf.push_back(LookupOf(row));
        listOf.push_back(ListOf(row));
    }

    nlohmann::json lookups = nlohmann::json::array();
    for (Lookup const& lookup : _lookups)
    {
        lookups.push_back({ { "kind", lookup.Kind }, { "arguments", lookup.Arguments }, { "usable", lookup.Usable },
            { "own_lists", lookup.OwnLists }, { "rows", lookup.Rows }, { "subject", lookup.Subject },
            { "scored", lookup.Scored }, { "nearest", lookup.Nearest }, { "says_whole", lookup.SaysWhole },
            { "adopted", { { "verdicts", lookup.Adopted.Verdicts }, { "nos", lookup.Adopted.Nos },
                           { "wholes", lookup.Adopted.Wholes }, { "sections", lookup.Adopted.Sections } } } });
        if (lookup.CountOf)
        {
            lookups.back()["count_of"] = lookup.CountOf;
            lookups.back()["count_says"] = lookup.CountSays;
        }

        if (!lookup.Entries.empty())
            lookups.back()["entries"] = lookup.Entries;

        if (!lookup.Order.empty())
            lookups.back()["order"] = lookup.Order;

        if (lookup.ReadFirst)
            lookups.back()["read_first"] = *lookup.ReadFirst;

        if (lookup.Offer)
            lookups.back()["offer"] = true;

        if (lookup.Names)
            lookups.back()["names"] = true;

        if (!lookup.Whole.empty())
            lookups.back()["part_of"] = lookup.Whole;

        if (lookup.Several)
            lookups.back()["several"] = true;

        if (lookup.NotNow)
            lookups.back()["not_now"] = true;

        if (!lookup.About.empty())
        {
            lookups.back()["about"] = lookup.About;
            lookups.back()["way"] = lookup.Way;
        }
    }

    nlohmann::json lists = nlohmann::json::array();
    for (List const& list : _lists)
        lists.push_back({ { "lookup", list.Lookup }, { "head", list.Head }, { "members", list.Members },
            { "hidden", list.Hidden }, { "unwritten", list.Unwritten }, { "counted", list.Counted },
            { "whole", list.Spec.Whole }, { "taken", list.Taken },
            { "ranked", list.Spec.Ranked }, { "countable", list.Spec.Countable }, { "total", list.Spec.Total },
            { "of", list.Spec.Of } });

    nlohmann::json over = nlohmann::json::array();
    for (auto const& [lead, rows] : _over)
        over.push_back({ { "row", lead }, { "over", rows } });

    // What the old assembly reads, so a recorded question can be put through it again as it stood.
    nlohmann::json leads = nlohmann::json::array();
    for (Lead const& lead : _leads)
        leads.push_back({ { "row", lead.Row }, { "members", lead.Members }, { "alone", lead.Alone },
            { "no", lead.No } });

    nlohmann::json cuts = nlohmann::json::array();
    for (Cut const& cut : _cuts)
        cuts.push_back({ { "kept", cut.Kept }, { "hidden", cut.Hidden } });

    nlohmann::json more = nlohmann::json::array();
    for (auto const& [row, words] : _more)
        more.push_back({ { "row", row }, { "text", words } });

    nlohmann::json notes = nlohmann::json::array();
    for (CutLine const& line : _cutLines)
        notes.push_back({ { "text", line.Text }, { "plain", line.Plain }, { "unlisted", line.Unlisted },
            { "ranked", line.Ranked } });

    nlohmann::json levels = nlohmann::json::array();
    for (auto const& [row, level] : _levels)
        levels.push_back({ { "row", row }, { "low", level.first }, { "high", level.second } });

    nlohmann::json facts = nlohmann::json::array();
    for (auto const& [row, stated] : _facts)
        facts.push_back({ { "row", row }, { "facts", stated } });

    nlohmann::json openings = nlohmann::json::array();
    for (auto const& [row, opening] : _openings)
        openings.push_back({ { "row", row }, { "thing", opening.Thing }, { "bytes", opening.Bytes },
            { "instead", opening.Instead } });

    nlohmann::json named = nlohmann::json::array();
    for (auto const& [row, things] : _named)
        named.push_back({ { "row", row }, { "things", things } });

    return { { "v", 1 }, { "kinds", kinds }, { "opens", opens }, { "adopted", adopted }, { "asides", _asides },
        { "cut_lines", notes }, { "levels", levels }, { "facts", facts }, { "openings", openings },
        { "named", named },
        { "lookup_of", lookupOf }, { "list_of", listOf }, { "lookups", lookups }, { "lists", lists },
        { "wholes", _wholes }, { "over", over }, { "pinned", _pinned }, { "leads", leads }, { "cuts", cuts },
        { "more", more } };
}

void RowBook::LoadMeta(nlohmann::json const& meta)
{
    if (!meta.is_object())
        return;

    // Every value is read with its type checked and held against the rows the book has; the book is changed
    // only at the end. A record written by another build, or by hand, loads as far as it makes sense: it
    // never throws half way and never leaves a number that is no row, list or lookup.
    auto const field = [](nlohmann::json const& from, char const* key) -> nlohmann::json const*
    {
        if (!from.is_object())
            return nullptr;

        auto const found = from.find(key);
        return found == from.end() ? nullptr : &*found;
    };
    auto const number = [&field](nlohmann::json const& from, char const* key) -> std::size_t
    {
        nlohmann::json const* const value = field(from, key);
        return value && value->is_number_unsigned() ? value->get<std::size_t>() : 0;
    };
    auto const flag = [&field](nlohmann::json const& from, char const* key, bool otherwise)
    {
        nlohmann::json const* const value = field(from, key);
        return value && value->is_boolean() ? value->get<bool>() : otherwise;
    };
    auto const text = [&field](nlohmann::json const& from, char const* key)
    {
        nlohmann::json const* const value = field(from, key);
        return value && value->is_string() ? value->get<std::string>() : std::string();
    };
    // Numbers as they stand in the record, for what the old assembly reads in the order written.
    auto const numbers = [](nlohmann::json const* from)
    {
        std::vector<std::size_t> out;
        if (from && from->is_array())
            for (auto const& value : *from)
                if (value.is_number_unsigned())
                    out.push_back(value.get<std::size_t>());

        return out;
    };
    // Rows of the book, each once, in handle order: what the composer searches.
    auto const rowsOf = [&numbers, this](nlohmann::json const* from)
    {
        std::vector<std::size_t> out = numbers(from);
        out.erase(std::remove_if(out.begin(), out.end(),
            [this](std::size_t row) { return row < 1 || row > _rows.size(); }), out.end());
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    };
    // One number a row, by its place in the array.
    auto const byRow = [&field, &meta, this](char const* key)
    {
        std::vector<std::uint16_t> out(_rows.size(), 0);
        nlohmann::json const* const from = field(meta, key);
        if (from && from->is_array())
            for (std::size_t i = 0; i < out.size() && i < from->size(); ++i)
                if (nlohmann::json const& value = (*from)[i];
                    value.is_number_unsigned() && value.get<std::size_t>() <= UINT16_MAX)
                    out[i] = static_cast<std::uint16_t>(value.get<std::size_t>());

        return out;
    };

    static constexpr std::string_view letters = "PVNH";
    std::string const written = text(meta, "kinds");
    std::vector<RowKind> kinds(_rows.size(), RowKind::Plain);
    for (std::size_t i = 0; i < kinds.size() && i < written.size(); ++i)
        if (std::size_t const kind = letters.find(written[i]); kind != std::string_view::npos)
            kinds[i] = static_cast<RowKind>(kind);

    std::vector<bool> adopted(_rows.size(), false);
    for (std::size_t const row : rowsOf(field(meta, "adopted")))
        adopted[row - 1] = true;

    // A record without "opens" was made when only the conclusions not read from the text opened an answer.
    std::vector<LeadPlace> places(_rows.size(), LeadPlace::Among);
    std::vector<std::size_t> opening = rowsOf(field(meta, "opens"));
    for (std::size_t row = 1; !field(meta, "opens") && row <= _rows.size(); ++row)
        if (!adopted[row - 1])
            opening.push_back(row);

    for (std::size_t const row : opening)
        places[row - 1] = LeadPlace::Opens;

    // A lookup or a list that is no object keeps its place, so the numbers behind it still fit.
    std::vector<Lookup> lookups;
    if (nlohmann::json const* const from = field(meta, "lookups"); from && from->is_array())
        for (auto const& entry : *from)
        {
            Lookup lookup;
            lookup.Kind = text(entry, "kind");
            lookup.Arguments = text(entry, "arguments");
            lookup.Usable = flag(entry, "usable", true);
            lookup.OwnLists = flag(entry, "own_lists", false);
            lookup.Rows = rowsOf(field(entry, "rows"));
            if (std::size_t const subject = number(entry, "subject"); subject <= _rows.size())
                lookup.Subject = subject;

            lookup.Scored = flag(entry, "scored", false);
            lookup.Nearest = flag(entry, "nearest", false);
            lookup.SaysWhole = flag(entry, "says_whole", false);
            lookup.CountOf = number(entry, "count_of");
            lookup.CountSays = text(entry, "count_says");
            lookup.Entries = text(entry, "entries");
            lookup.Order = text(entry, "order");
            if (field(entry, "read_first"))
                lookup.ReadFirst = number(entry, "read_first");

            lookup.Offer = flag(entry, "offer", false);
            lookup.Names = flag(entry, "names", false);
            if (nlohmann::json const* const whole = field(entry, "part_of"); whole && whole->is_string())
                lookup.Whole = whole->get<std::string>();

            lookup.Several = flag(entry, "several", false);
            lookup.NotNow = flag(entry, "not_now", false);

            if (nlohmann::json const* const about = field(entry, "about"); about && about->is_string())
            {
                lookup.About = about->get<std::string>();
                lookup.Way = static_cast<std::uint8_t>(number(entry, "way"));
            }

            if (nlohmann::json const* const counts = field(entry, "adopted"))
            {
                lookup.Adopted.Verdicts = number(*counts, "verdicts");
                lookup.Adopted.Nos = number(*counts, "nos");
                lookup.Adopted.Wholes = number(*counts, "wholes");
                lookup.Adopted.Sections = number(*counts, "sections");
            }

            lookups.push_back(std::move(lookup));
        }

    std::vector<List> lists;
    if (nlohmann::json const* const from = field(meta, "lists"); from && from->is_array())
        for (auto const& entry : *from)
        {
            List list;
            if (std::size_t const lookup = number(entry, "lookup"); lookup <= lookups.size())
                list.Lookup = static_cast<std::uint16_t>(lookup);

            if (std::size_t const head = number(entry, "head"); head <= _rows.size())
                list.Head = head;

            list.Members = rowsOf(field(entry, "members"));
            list.Hidden = number(entry, "hidden");
            list.Unwritten = flag(entry, "unwritten", false);
            list.Taken = number(entry, "taken");
            list.Counted = flag(entry, "counted", false);
            list.Spec.Whole = flag(entry, "whole", false);
            list.Spec.Ranked = flag(entry, "ranked", false);
            list.Spec.Countable = flag(entry, "countable", true);
            list.Spec.Total = number(entry, "total");
            list.Spec.Of = text(entry, "of");
            lists.push_back(std::move(list));
        }

    // A row that names a lookup or a list the record does not hold is in none.
    std::vector<std::uint16_t> lookupOf = byRow("lookup_of");
    std::vector<std::uint16_t> listOf = byRow("list_of");
    for (std::size_t i = 0; i < _rows.size(); ++i)
    {
        if (lookupOf[i] > lookups.size())
            lookupOf[i] = 0;

        if (listOf[i] > lists.size())
            listOf[i] = 0;
    }

    std::vector<std::vector<std::size_t>> wholes;
    if (nlohmann::json const* const from = field(meta, "wholes"); from && from->is_array())
        for (auto const& group : *from)
            if (std::vector<std::size_t> rows = rowsOf(&group); !rows.empty())
                wholes.push_back(std::move(rows));

    std::map<std::size_t, std::vector<std::size_t>> over;
    if (nlohmann::json const* const from = field(meta, "over"); from && from->is_array())
        for (auto const& entry : *from)
            if (std::size_t const row = number(entry, "row"); row >= 1 && row <= _rows.size())
                over[row] = rowsOf(field(entry, "over"));

    std::vector<std::vector<std::size_t>> pinned;
    if (nlohmann::json const* const from = field(meta, "pinned"); from && from->is_array())
        for (auto const& group : *from)
            pinned.push_back(numbers(&group));

    std::vector<Lead> leads;
    if (nlohmann::json const* const from = field(meta, "leads"); from && from->is_array())
        for (auto const& entry : *from)
            if (entry.is_object())
                leads.push_back({ number(entry, "row"), numbers(field(entry, "members")),
                    flag(entry, "alone", false), flag(entry, "no", false) });

    std::vector<Cut> cuts;
    if (nlohmann::json const* const from = field(meta, "cuts"); from && from->is_array())
        for (auto const& entry : *from)
            if (entry.is_object())
                cuts.push_back({ numbers(field(entry, "kept")), number(entry, "hidden") });

    std::map<std::size_t, std::string> more;
    if (nlohmann::json const* const from = field(meta, "more"); from && from->is_array())
        for (auto const& entry : *from)
            if (std::size_t const row = number(entry, "row"); row >= 1 && row <= _rows.size())
                more[row] = text(entry, "text");

    std::vector<CutLine> cutLines;
    if (nlohmann::json const* const from = field(meta, "cut_lines"); from && from->is_array())
        for (auto const& entry : *from)
            cutLines.push_back({ text(entry, "text"), number(entry, "plain"), number(entry, "unlisted"),
                flag(entry, "ranked", false) });

    _facts.clear();
    if (nlohmann::json const* const from = field(meta, "facts"); from && from->is_array())
        for (auto const& entry : *from)
            if (nlohmann::json const* const stated = field(entry, "facts"); stated && stated->is_array())
            {
                std::vector<std::string> names;
                for (auto const& name : *stated)
                    if (name.is_string())
                        names.push_back(name.get<std::string>());

                AddFacts(number(entry, "row"), names);
            }

    _openings.clear();
    if (nlohmann::json const* const from = field(meta, "openings"); from && from->is_array())
        for (auto const& entry : *from)
            AddOpening(number(entry, "row"), { text(entry, "thing"), number(entry, "bytes"), text(entry, "instead") });

    _named.clear();
    if (nlohmann::json const* const from = field(meta, "named"); from && from->is_array())
        for (auto const& entry : *from)
            if (nlohmann::json const* const things = field(entry, "things"); things && things->is_array())
            {
                std::vector<std::string> links;
                for (auto const& link : *things)
                    if (link.is_string())
                        links.push_back(link.get<std::string>());

                AddNamed(number(entry, "row"), std::move(links));
            }

    std::vector<std::size_t> const asides = rowsOf(field(meta, "asides"));
    _levels.clear();
    if (nlohmann::json const* const from = field(meta, "levels"); from && from->is_array())
        for (auto const& entry : *from)
            AddLevels(number(entry, "row"), static_cast<std::uint32_t>(number(entry, "low")),
                static_cast<std::uint32_t>(number(entry, "high")));

    _cutLines = std::move(cutLines);
    _asides = std::set<std::size_t>(asides.begin(), asides.end());
    _places = std::move(places);
    _more = std::move(more);
    _kinds = std::move(kinds);
    _adopted = std::move(adopted);
    _lookupOf = std::move(lookupOf);
    _listOf = std::move(listOf);
    _lookups = std::move(lookups);
    _lists = std::move(lists);
    _wholes = std::move(wholes);
    _over = std::move(over);
    _pinned = std::move(pinned);
    _leads = std::move(leads);
    _cuts = std::move(cuts);
    _openLookup = 0;
    _openList = 0;
    _openCuts.clear();
    _openSubject.clear();
}

// ---------------------------------------------------------------------------------------------
// The model's text read line by line
// ---------------------------------------------------------------------------------------------

CodeLine ReadCodeLine(std::string_view line, RowBook const& rows, std::vector<std::size_t> const* listed)
{
    CodeLine out;
    if (IsBlank(line))
    {
        out.Kind = CodeLine::Type::Blank;
        return out;
    }

    // "R2-R4" on a line of its own lists those entries.
    std::string const spelled = SpellOutRange(line, rows, listed, true);
    std::string_view rest;
    std::size_t number = 0;
    std::size_t length = 0;
    if (!ReadEntry(spelled.empty() ? line : std::string_view(spelled), rest, number, length))
    {
        // What is left of a code when the model's tokens ran out in the middle of one ("R"), or a code written
        // with a doubled letter ("RR1").
        if (std::string_view const bare = Trimmed(line);
            bare.front() == 'R' && bare.find_first_not_of("R0123456789") == std::string_view::npos)
            out.Kind = CodeLine::Type::Nothing;

        return out;
    }

    // One or more codes ("R3, R5 and R6"), then what the model wrote behind them.
    for (;;)
    {
        if (rows.Find(number) && std::find(out.Rows.begin(), out.Rows.end(), number) == out.Rows.end())
            out.Rows.push_back(number);

        rest = StripEntryEnd(rest.substr(length));
        std::string_view next = Trimmed(rest);
        while (!next.empty() && (next.front() == ',' || next.front() == ';'))
            next = Trimmed(next.substr(1));

        if (StartsWith(next, "and "))
            next = Trimmed(next.substr(4));

        next = StripEntryStart(next);
        if (!ReadHandle(next, number, length))
            break;

        rest = next;
    }

    // A code nobody gave out takes its line with it.
    if (out.Rows.empty())
    {
        out.Kind = CodeLine::Type::Nothing;
        return out;
    }

    std::string_view note = Trimmed(rest);
    while (!note.empty() && std::string_view(":-,.;").find(note.front()) != std::string_view::npos)
        note = Trimmed(note.substr(1));

    if (std::any_of(note.begin(), note.end(), IsWord))
        out.Note = std::string(note);

    out.Kind = CodeLine::Type::Entry;
    return out;
}

NamedLine NameRows(std::string_view line, RowBook const& rows, std::vector<std::size_t> const* listed)
{
    NamedLine out;
    // Whether a row can be named inside a sentence: by the link it is about, or by the label it opens with.
    auto const nameable = [&rows](std::size_t handle)
    {
        std::string const* row = rows.Find(handle);
        return row && (!RowLabel(*row).empty()
            || InlineHandles("R" + std::to_string(handle), rows, nullptr, true).compare(0, 2, "[[") == 0);
    };
    auto const point = [&out](std::size_t handle)
    {
        if (std::find(out.Rows.begin(), out.Rows.end(), handle) == out.Rows.end())
            out.Rows.push_back(handle);
    };

    // First the codes that stand beside the words and not in them: in round brackets on their own ("... needs
    // 200 (R8)") or as a label ("R5: you lack Mining"). Where no link can name the row, such a pointer goes and
    // the sentence stays whole; in the running words the same code would take the sentence with it.
    std::string text;
    for (std::size_t i = 0; i < line.size();)
    {
        if (line[i] == '(')
        {
            std::vector<std::size_t> cited;
            std::size_t at = i + 1;
            bool closed = false;
            for (;;)
            {
                std::size_t number = 0;
                std::size_t length = 0;
                if (!ReadHandle(line.substr(at), number, length) || !rows.Find(number))
                    break;

                cited.push_back(number);
                at += length;
                if (at < line.size() && line[at] == ')')
                {
                    closed = true;
                    break;
                }

                std::string_view const after = line.substr(std::min(at, line.size()));
                std::size_t skip = 0;
                for (std::string_view const joint : { std::string_view(", and "), std::string_view(", "),
                                                      std::string_view(" and "), std::string_view("; ") })
                    if (!skip && StartsWith(after, joint))
                        skip = joint.size();

                if (!skip)
                    break;

                at += skip;
            }

            if (closed && std::none_of(cited.begin(), cited.end(), nameable))
            {
                for (std::size_t const number : cited)
                {
                    point(number);
                    out.Beside.push_back(number);
                }

                if (!text.empty() && text.back() == ' ')
                    text.pop_back();

                i = at + 1;
                continue;
            }
        }

        std::size_t number = 0;
        std::size_t length = 0;
        if ((i == 0 || !IsWord(line[i - 1])) && ReadHandle(line.substr(i), number, length) && rows.Find(number)
            && i + length < line.size() && line[i + length] == ':' && !nameable(number))
        {
            point(number);
            out.Beside.push_back(number);
            std::size_t next = i + length + 1;
            while (next < line.size() && line[next] == ' ')
                ++next;

            // What stood behind the label now begins the sentence.
            std::string_view const before = Trimmed(text);
            if (next < line.size() && (before.empty() || before.back() == '.' || before.back() == '!'
                    || before.back() == '?'))
                text += static_cast<char>(std::toupper(static_cast<unsigned char>(line[next++])));

            i = next;
            continue;
        }

        text += line[i++];
    }

    // Then the codes in the words themselves.
    for (std::size_t i = 0; i < text.size();)
    {
        bool const wordStart = i == 0 || !IsWord(text[i - 1]);
        std::vector<std::size_t> run;
        std::size_t number = 0;
        std::size_t length = 0;
        if (wordStart && ReadRange(std::string_view(text).substr(i), run, length, true))
        {
            bool tooLong = false;
            std::vector<std::size_t> const members = RunMembers(run, rows, listed, tooLong);
            if (!members.empty())
            {
                for (std::size_t const member : members)
                {
                    point(member);
                    out.Unnamed = out.Unnamed || !nameable(member);
                }

                i += length;
                continue;
            }
        }

        if (wordStart && ReadHandle(std::string_view(text).substr(i), number, length))
        {
            if (rows.Find(number))
            {
                point(number);
                out.Unnamed = out.Unnamed || !nameable(number);
            }

            i += std::max<std::size_t>(length, 1);
            continue;
        }

        ++i;
    }

    out.Text = InlineHandles(text, rows, listed, true);
    return out;
}

std::string WithoutCodes(std::string_view text, RowBook const& rows, bool whole)
{
    std::string out;
    for (std::size_t start = 0; start < text.size();)
    {
        std::size_t const end = std::min(text.find('\n', start), text.size());
        std::string_view const line = text.substr(start, end - start);
        start = end + 1;
        CodeLine const read = ReadCodeLine(line, rows);
        bool const codesAlone = read.Kind == CodeLine::Type::Entry && read.Note.empty();
        if (read.Kind == CodeLine::Type::Nothing || (codesAlone && !whole))
            continue;

        if (codesAlone)
        {
            std::string entries;
            for (std::size_t const row : read.Rows)
                entries += (entries.empty() ? "" : "\n") + WithoutWalks(*rows.Find(row));

            out += entries;
        }
        else
        {
            // The code of a row that nothing names (its one link is a waypoint, which is drawn as nothing) is still
            // there: "this", as for a row that is a sentence about several things (InlineHandles).
            std::string const named = NameRows(line, rows).Text;
            for (std::size_t i = 0; i < named.size();)
            {
                std::size_t number = 0;
                std::size_t length = 0;
                bool const left = (i == 0 || !IsWord(named[i - 1]))
                    && ReadHandle(std::string_view(named).substr(i), number, length) && rows.Find(number);
                out += left ? std::string("this") : std::string(1, named[i]);
                i += left ? length : 1;
            }
        }

        if (end < text.size())
            out += '\n';
    }

    return out;
}

void LeadTrimmer::Drop(std::string_view text)
{
    if (!IsBlank(text))
        _dropped.emplace_back(Trimmed(text));
}

std::string LeadTrimmer::Feed(std::string_view lines, RowBook const& rows)
{
    if (_started)
        return std::string(lines);

    _kept += lines;
    std::string own; // entries the model wrote itself in front of the first handle
    for (std::size_t start = 0; start < _kept.size();)
    {
        std::size_t const end = std::min(_kept.find('\n', start), _kept.size());
        std::string_view const line = std::string_view(_kept).substr(start, end - start);
        std::string_view rest;
        std::size_t number = 0;
        std::size_t length = 0;
        std::string const spelled = SpellOutRange(line, rows, nullptr);
        if (ReadEntry(spelled.empty() ? line : std::string_view(spelled), rest, number, length) && rows.Find(number))
        {
            // Only now is it certain that the lines before were not the answer.
            std::string_view const before = std::string_view(_kept).substr(0, start);
            for (std::size_t at = 0; at < before.size();)
            {
                std::size_t const stop = std::min(before.find('\n', at), before.size());
                std::string_view const lead = before.substr(at, stop - at);
                at = stop + 1;

                std::size_t const words = static_cast<std::size_t>(std::count(lead.begin(), lead.end(), ' ')) + 1;
                bool const reference = lead.find("[[") != std::string_view::npos
                    || WrapBareIds(std::string(lead)) != lead;
                if (reference && words <= MaxOwnEntryWords)
                    own += std::string(lead) + "\n";
                else
                    Drop(lead);
            }

            std::string out = own + _kept.substr(start);
            _kept.clear();
            _started = true;
            return out;
        }

        start = end + 1;
    }

    return {};
}

std::string LeadTrimmer::TakeBack()
{
    if (_dropped.empty())
        return {};

    std::string last = std::move(_dropped.back());
    _dropped.pop_back();
    return last;
}

void LeadTrimmer::RoundEnded()
{
    if (_started)
        return;

    if (!IsBlank(_kept))
        Drop(_kept);

    _kept.clear();
}

std::string LeadTrimmer::Finish()
{
    if (_started)
        return {};

    // No entry came: the answer is prose. Narration is no longer told by its wording ("let me", "the player"):
    // that is the model's to leave out.
    _started = true;
    return std::exchange(_kept, {});
}

// ---------------------------------------------------------------------------------------------
// Turning a name in the answer into a link: which thing was meant
// ---------------------------------------------------------------------------------------------

std::size_t NameLengthAt(std::string_view text, std::size_t at, std::string_view name, bool plural)
{
    if (name.empty() || text.compare(at, name.size(), name) != 0)
        return 0;

    std::size_t const end = at + name.size();
    if (end == text.size() || !IsWord(text[end]))
        return name.size();

    // One "s" more than the name has, and then the word is over.
    if (plural && text[end] == 's' && name.back() != 's' && (end + 1 == text.size() || !IsWord(text[end + 1])))
        return name.size() + 1;

    return 0;
}

bool IsTailOfLongerName(std::string_view text, std::size_t at)
{
    // "...Uncracked Scarab Shells": one space, and a word right before it.
    if (at < 3 || text[at - 1] != ' ' || !IsWord(text[at - 2]))
        return false;

    std::size_t start = at - 1;
    while (start && (IsWord(text[start - 1]) || text[start - 1] == '\'' || text[start - 1] == '-'))
        --start;

    // A capitalised word of more than one letter...
    if (at - 1 - start < 2 || !std::isupper(static_cast<unsigned char>(text[start])))
        return false;

    // ...that does not merely open the sentence or the line ("Complete Scarab Shells first").
    std::size_t before = start;
    while (before && text[before - 1] == ' ')
        --before;

    return before && std::string_view(".!?:;\n-*(\"").find(text[before - 1]) == std::string_view::npos;
}

std::string_view ChooseLinkTarget(std::string_view text, std::size_t /*begin*/, std::size_t end,
    std::string_view targets, std::string_view shown)
{
    std::vector<std::string_view> candidates;
    for (std::size_t start = 0; start <= targets.size();)
    {
        std::size_t const stop = std::min(targets.find('|', start), targets.size());
        if (stop > start)
            candidates.push_back(targets.substr(start, stop - start));

        start = stop + 1;
    }

    if (candidates.size() < 2)
        return candidates.empty() ? targets : candidates.front();

    // 1. "Name (item:8548)", "Name [[item:8548]]", "Name - item:8548": the model said which.
    std::string_view after = Trimmed(text.substr(std::min(end, text.size())));
    for (bool changed = true; changed;)
    {
        changed = false;
        for (std::string_view const mark : { std::string_view("("), std::string_view("-"), std::string_view(":"),
                 std::string_view("[["), std::string_view(" ") })
            if (StartsWith(after, mark))
            {
                after.remove_prefix(mark.size());
                changed = true;
            }
    }

    for (std::string_view const candidate : candidates)
        if (StartsWith(after, candidate) && (after.size() == candidate.size() || !IsDigit(after[candidate.size()])))
            return candidate;

    // 2. The one the answer has linked before: shown the item's rows, a name the model wrote went to the quest
    // because the quest was seen first. Not an id later in the same text: "The Mailbox is near; object:176404
    // (Mailbox) is not" speaks of two. The words around the name ("turn in", "drops") are not read.
    for (std::string_view const candidate : candidates)
        if (ContainsReference(shown, candidate))
            return candidate;

    // 3. Whichever the model was shown first.
    return candidates.front();
}

// ---------------------------------------------------------------------------------------------
// Rules for the text of an answer
// ---------------------------------------------------------------------------------------------

std::string_view WithoutWalk(std::string_view place)
{
    std::size_t const walk = place.find('>');
    return !walk || walk == std::string_view::npos || place[walk - 1] == ':' ? place : place.substr(0, walk);
}

std::string WithoutWalks(std::string_view text)
{
    std::string out;
    std::size_t done = 0;
    for (std::size_t at = text.find("[[loc:"); at != std::string_view::npos; at = text.find("[[loc:", at + 2))
    {
        std::size_t const close = MarkerEnd(text, at);
        if (close == std::string_view::npos)
            continue;

        out.append(text.substr(done, at - done)).append(WithoutWalk(text.substr(at, close - at)));
        done = close;
    }

    return out.append(text.substr(done));
}

std::string UnlabelPlaces(std::string_view text)
{
    std::string out;
    for (std::size_t i = 0; i < text.size();)
    {
        std::size_t const close = text.compare(i, 6, "[[loc:") == 0 ? text.find("]]", i) : std::string_view::npos;
        if (close == std::string_view::npos)
        {
            out += text[i++];
            continue;
        }

        // loc:<zone>:<x>:<y>[:<label>]
        std::string_view const body = text.substr(i + 2, close - i - 2);
        std::size_t colon = 0;
        for (int field = 0; field < 4 && colon != std::string_view::npos; ++field)
            colon = body.find(':', colon + 1);

        if (colon == std::string_view::npos)
            out.append(text.substr(i, close + 2 - i));
        else if (body.size() > colon + 1 && body[colon + 1] == '>')
        {
            // A waypoint, "loc:440:51.2:28.7:>193 yd SW;Gadgetzan": the plain place link, or the place's name when it
            // has no map position. How far off it is belongs in a tooltip alone, which such an addon has not.
            std::string_view const rest = body.substr(colon + 2);
            out += body.substr(0, colon).find(":0:0") == std::string_view::npos
                ? "[[" + std::string(body.substr(0, colon)) + "]]"
                : "[[dim:" + std::string(Trimmed(rest.substr(rest.find(';') + 1))) + "]]";
        }
        else
            out += "[[dim:" + std::string(Trimmed(WithoutWalk(body.substr(colon + 1)))) + "]]  [["
                + std::string(body.substr(0, colon)) + "]]";

        i = close + 2;
    }

    return out;
}

std::size_t MarkerEnd(std::string_view text, std::size_t at)
{
    std::size_t const close = text.find("]]", at + 2);
    if (close == std::string_view::npos || close - at > MaxMarkerBytes)
        return std::string_view::npos;

    return text.substr(at, close - at).find('\n') == std::string_view::npos ? close : std::string_view::npos;
}

std::string UnknownMarkerText(std::string_view marker)
{
    static constexpr std::array<std::string_view, 15> kinds =
        { "item", "quest", "npc", "dungeon", "object", "spell", "member", "loc", "dim", "good", "warn", "bad",
          "money", "skill", "tip" };
    std::string_view const body = marker.substr(2, marker.size() - 4);
    std::size_t const colon = body.find(':');
    if (colon == std::string_view::npos)
    {
        std::string_view const text = Trimmed(body);
        return std::string(text.empty() ? std::string_view(" ") : text);
    }

    if (std::find(kinds.begin(), kinds.end(), Lowered(Trimmed(body.substr(0, colon)))) != kinds.end())
        return {};

    std::string_view const text = Trimmed(body.substr(colon + 1));
    return std::string(text.empty() ? std::string_view(" ") : text);
}

std::string WrapBareIds(std::string const& text)
{
    static constexpr std::array<std::string_view, 6> kinds = { "item", "quest", "npc", "dungeon", "object", "spell" };
    std::string out;
    for (std::size_t i = 0; i < text.size();)
    {
        if (text.compare(i, 2, "[[") == 0)
        {
            std::size_t const close = MarkerEnd(text, i);
            std::size_t const end = close == std::string::npos ? i + 2 : close + 2;
            out.append(text, i, end - i);
            i = end;
            continue;
        }

        // Not after "[[": that is a marker the model did not finish, not a bare id.
        bool wrapped = false;
        if ((i == 0 || !IsWord(text[i - 1])) && !(i >= 2 && text.compare(i - 2, 2, "[[") == 0))
            for (std::string_view const kind : kinds)
            {
                if (text.compare(i, kind.size(), kind) != 0 || i + kind.size() >= text.size()
                    || text[i + kind.size()] != ':')
                    continue;

                std::size_t end = i + kind.size() + 1;
                while (end < text.size() && IsDigit(text[end]))
                    ++end;

                if (end == i + kind.size() + 1)
                    continue;

                out += "[[" + text.substr(i, end - i) + "]]";
                i = end;
                wrapped = true;
                break;
            }

        if (!wrapped)
            out += text[i++];
    }

    return out;
}

namespace
{
// A place marker's parts: "loc:<zone>:<x>:<y>", and behind that the name a row gives the place. A waypoint
// ("loc:440:51.0:29.3:>2706 yd S;Gadgetzan") says how far the place is, then the name of the area. The length of a
// walk behind the name (WithoutWalk) is no part of it.
struct PlaceMarker
{
    std::string_view Spot;  // "loc:440:51.0:29.3"
    std::string_view Label; // the name; empty when the marker gives none
    bool Labelled = false;  // something stands behind the coordinates
    bool Waypoint = false;
    bool OnMap = false;     // inside a dungeon a waypoint has no place on a zone map: 0, 0
};

bool ReadPlace(std::string_view body, PlaceMarker& place)
{
    place = PlaceMarker();
    if (!StartsWith(body, "loc:"))
        return false;

    std::size_t const zoneEnd = body.find(':', 4);
    std::size_t const xEnd = zoneEnd == std::string_view::npos ? zoneEnd : body.find(':', zoneEnd + 1);
    if (xEnd == std::string_view::npos)
        return false;

    std::size_t const yEnd = body.find(':', xEnd + 1);
    std::string_view const x = body.substr(zoneEnd + 1, xEnd - zoneEnd - 1);
    std::string_view const y = body.substr(xEnd + 1, yEnd == std::string_view::npos ? yEnd : yEnd - xEnd - 1);
    auto const number = [](std::string_view text)
    {
        return !text.empty() && text.find_first_not_of("0123456789.") == std::string_view::npos;
    };

    if (!IsNumber(body.substr(4, zoneEnd - 4)) || !number(x) || !number(y))
        return false;

    place.Spot = body.substr(0, yEnd);
    place.OnMap = x.find_first_of("123456789") != std::string_view::npos
        || y.find_first_of("123456789") != std::string_view::npos;
    if (yEnd == std::string_view::npos)
        return true;

    place.Labelled = true;
    place.Label = Trimmed(WithoutWalk(body.substr(yEnd + 1)));
    if (StartsWith(place.Label, ">"))
    {
        place.Waypoint = true;
        std::size_t const area = place.Label.find(';');
        place.Label = area == std::string_view::npos ? std::string_view() : Trimmed(place.Label.substr(area + 1));
    }

    return true;
}

constexpr std::size_t MaxLabelBytes = 38;     // of a place link: with zone and coordinates it has to fit in a marker

// The places a row names, by their spot ("loc:440:51.4:28.7"), each with the name its marker carries.
using SpotNames = std::map<std::string, std::string>;

constexpr char PlaceMark = '\x01'; // stands on either side of a spot while a row is turned into plain words

// Where `name` stands last in the words of a row, whole and outside of its links; npos when nowhere.
std::size_t LastNamed(std::string_view row, std::string_view name)
{
    for (std::size_t at = name.empty() ? std::string_view::npos : row.rfind(name); at != std::string_view::npos;
         at = at ? row.rfind(name, at - 1) : std::string_view::npos)
    {
        std::size_t const end = at + name.size();
        std::size_t const open = row.rfind("[[", at);
        std::size_t const close = open == std::string_view::npos ? open : row.find("]]", open);
        if ((close == std::string_view::npos || close < at) && !(at && IsWord(row[at - 1]))
            && !(end < row.size() && IsWord(row[end])))
            return at;
    }

    return std::string_view::npos;
}

// A row for a reader that sees no links: a place stands in it once, by its spot between two marks, which
// WithMarkers makes the place's marker. A waypoint is what a click on the row's own link does and stays for
// `plain` to drop: the words of the row that name its place ("Tanaris (Gadgetzan)", or "Gadgetzan" alone, as the
// lookup writes them from the same point) become the marker. In a row that links no such thing it is the place
// itself. `told` gets the places and the names they have here.
std::string NamedPlaces(std::string const& row, LinkNameOf const& nameOf, SpotNames& told)
{
    bool linksThing = false;
    for (char const* thing : { "[[npc:", "[[object:", "[[dungeon:", "[[quest:" })
        linksThing = linksThing || row.find(thing) != std::string::npos;

    auto const marked = [](std::string_view spot) { return PlaceMark + std::string(spot) + PlaceMark; };
    std::vector<PlaceMarker> ways; // the waypoints of the things the row links
    std::string out;
    for (std::size_t i = 0; i < row.size();)
    {
        std::size_t const close = row.compare(i, 6, "[[loc:") == 0 ? MarkerEnd(row, i) : std::string::npos;
        if (close == std::string::npos)
        {
            out += row[i++];
            continue;
        }

        PlaceMarker place;
        bool const named = ReadPlace(std::string_view(row).substr(i + 2, close - i - 2), place) && !place.Label.empty();
        if (named && !(place.Waypoint && (linksThing || !place.OnMap)))
        {
            // A waypoint is written right behind the word before it.
            if (place.Waypoint && !out.empty() && out.back() != ' ')
                out += ' ';

            told.emplace(place.Spot, place.Label);
            out += marked(place.Spot);
        }
        else
        {
            out.append(row, i, close + 2 - i);
            if (named && place.OnMap)
                ways.push_back(place);
        }

        i = close + 2;
    }

    for (PlaceMarker const& way : ways)
    {
        if (told.contains(std::string(way.Spot)))
            continue;

        std::string const part(way.Label);
        std::string const zone = nameOf ? nameOf(way.Spot) : std::string();
        // (A zone's own name can be cut in the waypoint.)
        for (std::string const& name : { zone.empty() ? zone : zone + " (" + part + ")",
                 StartsWith(zone, part) ? zone : std::string(), part })
            if (std::size_t const at = LastNamed(out, name); at != std::string::npos)
            {
                // Too long for a marker: the zone carries it, and its part stays behind it in words.
                std::string const& label = name.size() > MaxLabelBytes && !zone.empty() ? zone : name;
                out.replace(at, label.size(), marked(way.Spot));
                told.emplace(way.Spot, label);
                break;
            }
    }

    return out;
}

// The spots NamedPlaces marked in a row, now in plain words, as markers: "[[loc:440:51.4:28.7:Tanaris (Gadgetzan)]]".
std::string WithMarkers(std::string words, SpotNames const& told)
{
    for (auto const& [spot, name] : told)
    {
        std::string const marked = PlaceMark + spot + PlaceMark;
        std::string const marker = "[[" + spot + ":" + name + "]]";
        for (std::size_t at = words.find(marked); at != std::string::npos; at = words.find(marked, at + marker.size()))
            words.replace(at, marked.size(), marker);
    }

    return words;
}

// How a result with cut lists is given to a model that writes the whole answer itself.
struct ListRead
{
    std::set<std::size_t>              Unread; // where the lines begin that are left out
    std::map<std::size_t, std::string> Counts; // the server's word under a cut list, by where the line begins in
                                               // front of which it goes
};

std::size_t ThingIdLength(std::string_view text, std::size_t at);
bool HoldsName(std::string_view text, std::string const& name);

// How many entries a list has, for the model that writes the whole answer itself. Never how many were left out: that
// number is right only for an answer that names every entry above it ("14 more", with 3 of 44 sellers named).
std::string InAll(std::size_t total)
{
    return std::string("(Counted by the server: there ") + (total == 1 ? "is " : "are ") + std::to_string(total)
        + " in all";
}

// The same with what it counts, for a part of a result: by the first words of its heading ("Not yet (soonest first):").
// "17 in all in this list" under the quests in progress was told as the number of the whole log, which has 21. In words
// that can be told: of 'under "More vendors"' the player read "under that heading".
std::string InAllOf(std::size_t total, std::string_view heading)
{
    if (heading.empty())
        return InAll(total) + " in this list";

    std::size_t end = heading.size() - 1;
    for (std::string_view const mark : { " (", ", ", "; ", ": " })
        end = std::min(end, heading.find(mark));

    return InAll(total) + ": " + std::string(heading.substr(0, end));
}

// Whether the server's conclusions say with this number how many things there are: "17 quests", "4 of the 17 quests",
// in a row also "[[good:17 quests]]". It is no count in "(0/17)", "npc:17" or "17%".
bool SaysCount(std::string_view concluded, std::string const& number)
{
    for (std::size_t at = concluded.find(number); at != std::string_view::npos; at = concluded.find(number, at + 1))
    {
        std::string_view const front = concluded.substr(0, at);
        bool opens = front.empty();
        for (std::string_view const mark : { " ", "(", "\n", "[[dim:", "[[good:", "[[warn:", "[[bad:" })
            opens = opens || front.ends_with(mark);

        std::string_view behind = concluded.substr(at + number.size());
        if (StartsWith(behind, "]]"))
            behind.remove_prefix(2);

        if (opens && behind.size() > 1 && behind[0] == ' ' && behind[1] >= 'a' && behind[1] <= 'z')
            return true;
    }

    return false;
}

// The server's word under a list or section of which that model reads the first `above` entries only. (It names no
// server and no picks: "these are the ones the server picks for you" was told to the player.) `total` is how
// many entries there are, 0 when the server kept no count, and `counted` that in words, empty where a conclusion has
// said it. Of the nearest few of many no number is given. Picks that are a part of the list are said to be one, with
// the whole number and what sets them apart: under "there are 23 in all" six glyphs were told as "the ones that fit you
// now", and six herbs under "10 kinds of herb" as the herbs of the zone.
std::string CutCount(std::size_t above, std::size_t total, std::string const& counted, RowBook::Lookup const* lookup)
{
    if (lookup && lookup->Nearest)
        return "(The " + std::to_string(above) + " above are the nearest and the answer: say nothing of how many more "
            "there are.)";

    std::string const picks = std::to_string(above) + " above are all that the answer lists";
    if (!total)
        return "(The " + picks + ". The others rank lower: write no number of them.)";

    if (above >= total)
        return (counted.empty() ? "(The " : counted + "; the ") + picks + ".)";

    // (Counted by a part of what the lookup lists, `total` is not the number of all there are.)
    std::string const whole = lookup && lookup->CountOf && total == lookup->CountOf ? "all there are"
                                                                                     : "the " + std::to_string(total);
    return (counted.empty() ? "(The " : counted + "; the ") + picks + ", but not all there are. Say so once, in the "
        "line in front of them: they are " + (lookup && !lookup->Order.empty() ? lookup->Order : "only some")
        + " of " + whole + ". Never call them the ones that fit.)";
}

// What is read of a list or section the lookup cut, however short it is: its entries with a row. Given the others too,
// the model retold them all, one a line (21 flight points, 35 factions). `named`: whether the question names the thing
// of a line. Such an entry is read, however far down it stands.
ListRead ReadList(std::string_view result, RowBook const& rows, std::function<bool(std::string_view line)> const& named)
{
    ListRead read;
    struct Section
    {
        std::vector<std::size_t> Picks;      // the rows of its entries
        std::vector<std::size_t> Rowless;    // where its lines between those begin that have no row
        std::size_t              Named = 0;  // how many of those the question names
        std::vector<std::size_t> Behind;     // where the lines of the entries behind the last of those begin
        std::size_t              Indent = 0; // of its first entry
        bool                     Even = true; // its entries are one list with a line each: bullets of one indent
        bool                     Closed = false; // a line of it says how many entries are not written
        std::size_t              End = 0;    // where the line behind it begins
        std::size_t              Lists = 0;  // how many lists of it the server counted
        std::size_t              Hidden = 0; // the entries those have beyond the ones with a row
        std::size_t              Unwritten = 0; // the entries its own line says are not written
        std::string_view         Heading;    // the line that opens it
    };
    std::vector<Section> sections(1);
    std::vector<std::size_t> entries; // where each entry of the result begins
    std::string concluded; // the conclusions, each with its row
    auto const lineAt = [result](std::size_t start)
        { return result.substr(start, std::min(result.find('\n', start), result.size()) - start); };
    // The list ends at the note of KeepTopRows. Without one the lookup may have cut it itself (the reputations).
    RowBook::CutLine const* note = nullptr;
    std::size_t stop = 0;
    for (; stop < result.size() && !note; stop += note ? 0 : lineAt(stop).size() + 1)
        note = rows.CutLineAt(lineAt(stop));

    bool const cutHere = note != nullptr;
    bool const ranked = cutHere && note->Ranked;
    stop = std::min(stop, result.size());
    for (std::size_t start = 0; start < stop; start += lineAt(start).size() + 1)
    {
        std::string_view const line = Trimmed(lineAt(start));
        std::size_t const tag = line.rfind(RowTag);
        std::size_t const number = RowOnLine(line);
        std::size_t const unlisted = UnlistedWords(line).first;
        bool const pick = number && rows.KindOf(number) == RowKind::Plain;
        if (!pick && IsVerdictLine(line))
        {
            std::string const* const row = rows.Find(number);
            concluded += std::string(line.substr(0, tag)) + "\n" + (row ? *row : std::string()) + "\n";
        }

        if (Section& section = sections.back(); pick || (StartsWith(line, "- ") && !unlisted))
        {
            std::size_t const indent = lineAt(start).find_first_not_of(' ');
            if (section.Picks.empty() && section.Behind.empty())
                section.Indent = indent;

            section.Even = section.Even && StartsWith(line, "- ") && indent == section.Indent
                && !(pick && section.Closed);
        }

        sections.back().Closed = sections.back().Closed || unlisted;
        sections.back().Unwritten += unlisted ? std::strtoul(line.data() + unlisted, nullptr, 10) : 0;
        if (pick)
        {
            sections.back().Picks.push_back(number);
            sections.back().Named += named && named(line) ? 1 : 0;
            sections.back().Rowless.insert(sections.back().Rowless.end(), sections.back().Behind.begin(),
                sections.back().Behind.end());
            sections.back().Behind.clear();
            entries.push_back(start);
        }
        // Sections as KeepTopRows reads them.
        else if (tag == std::string_view::npos && line.ends_with(':'))
        {
            sections.back().End = start;
            sections.emplace_back().Heading = line;
        }
        else if (StartsWith(line, "- "))
        {
            sections.back().Behind.push_back(start);
            entries.push_back(start);
        }
    }

    sections.back().End = stop;
    // A part without a row is read whole, and its own line on what is not written gives the whole number too: "(6 more
    // not listed)" under six of twelve vendors was told as "six more vendors".
    for (Section const& section : sections)
        for (std::size_t i = 0; section.Picks.empty() && section.Even && i < section.Behind.size(); ++i)
            if (std::string const line(lineAt(section.Behind[i])); std::size_t const digits = UnlistedWords(line).first)
            {
                std::size_t const total = i + std::strtoul(line.c_str() + digits, nullptr, 10);
                read.Unread.insert(section.Behind[i]);
                read.Counts.emplace(section.Behind[i], (SaysCount(concluded, std::to_string(total))
                    ? "(Not all of them are written here" : InAllOf(total, section.Heading))
                    + line.substr(UnlistedWords(line).second));
            }

    std::erase_if(sections, [](Section const& section) { return section.Picks.empty(); });
    bool counted = false;
    for (Section& section : sections)
    {
        for (RowBook::Cut const& cut : rows.Cuts())
            if (std::find_first_of(cut.Kept.begin(), cut.Kept.end(), section.Picks.begin(), section.Picks.end())
                != cut.Kept.end())
            {
                ++section.Lists;
                section.Hidden += cut.Hidden;
            }

        counted = counted || section.Lists;
    }

    // Two counted lists under one ranking: which of them an entry is of is not said.
    if (sections.empty() || (ranked && sections.front().Lists > 1))
        return read;

    std::size_t const number = rows.LookupOf(sections.front().Picks.front());
    RowBook::Lookup const* const lookup = number && number <= rows.Lookups().size() ? &rows.Lookups()[number - 1]
                                                                                   : nullptr;
    // How many entries of a list a conclusion opens the answer with in their place, which the lookup's own count leaves
    // out: "of the 13 kinds here npc:708 fits best" stands over 12 others, and "there are 12 in all" was no number of
    // the answer. They were taken out of the list, or kept a line there without a row.
    auto const opening = [&](Section const& section)
    {
        auto const picked = [&](std::size_t start)
        {
            std::string_view const line = Trimmed(lineAt(start)).substr(2);
            std::size_t const length = ThingIdLength(line, 0);
            return length && lookup && std::any_of(lookup->Rows.begin(), lookup->Rows.end(), [&](std::size_t row)
            {
                std::string const* const text = rows.KindOf(row) == RowKind::Verdict ? rows.Find(row) : nullptr;
                if (!text || !StartsWith(*text, "[[" + std::string(line.substr(0, length)) + "]]"))
                    return false;

                std::vector<std::size_t> const under = rows.Under(row);
                return std::find(under.begin(), under.end(), section.Picks.front()) != under.end();
            });
        };
        bool const kept = std::any_of(section.Rowless.begin(), section.Rowless.end(), picked)
            || std::any_of(section.Behind.begin(), section.Behind.end(), picked);
        std::uint16_t const list = rows.ListOf(section.Picks.front());
        return (list ? rows.Lists()[list - 1].Taken : 0) + (kept ? 1 : 0);
    };
    // The number with what it counts. Nothing where a conclusion has it: the answer opens with that, and had the number
    // twice. One in a heading is no such case, the player reads none. Where the lookup said what it counts, its own
    // words stand for it (RowBook::NoteCountOf).
    auto const inWords = [&concluded, lookup](Section const& section, std::size_t total)
    {
        if (lookup && lookup->CountOf && total == lookup->CountOf)
            return lookup->CountSays.empty() ? std::string()
                                             : "(Counted by the server: there are " + lookup->CountSays;

        return SaysCount(concluded, std::to_string(total)) ? std::string() : InAllOf(total, section.Heading);
    };
    // Up to here a list in turn is read whole.
    std::size_t const later = !lookup || !lookup->ReadFirst ? 0
        : *lookup->ReadFirst < entries.size() ? entries[*lookup->ReadFirst] : stop;
    for (Section const& section : sections)
    {
        // The lookup's own line under the entries says how many it did not write: the whole number stands in its place.
        if (std::uint16_t const list = rows.ListOf(section.Picks.front());
            !cutHere && list && rows.Lists()[list - 1].Unwritten)
        {
            std::vector<std::size_t> rowless = section.Rowless;
            rowless.insert(rowless.end(), section.Behind.begin(), section.Behind.end());
            for (std::size_t i = 0; i < rowless.size(); ++i)
            {
                std::string const line(lineAt(rowless[i]));
                auto const [digits, behind] = UnlistedWords(line);
                if (!digits)
                    continue;

                read.Unread.insert(rowless[i]);
                // Things with several lines each, or two lists in one: the lines above are no number of entries.
                if (!section.Even)
                    continue;

                std::size_t const above = section.Picks.size() + i;
                std::size_t const total = above + rows.Lists()[list - 1].Taken
                    + std::strtoul(line.c_str() + digits, nullptr, 10);
                std::string const said = inWords(section, total);
                read.Counts.emplace(rowless[i], lookup && lookup->Nearest ? CutCount(above, total, said, lookup)
                    : (said.empty() ? "(Not all of them are written here" : said) + line.substr(behind));
            }

            continue;
        }

        // A list that is the whole answer, or was asked for whole, is read whole.
        if (lookup && lookup->SaysWhole)
            continue;

        // Entries without a row where the server counted none left out are no part of a cut list. (Of a result it kept
        // no count of at all, one of mixed kinds, KeepTopRows says that it cut it.)
        if (!section.Hidden && (counted || !cutHere || section.Behind.empty()))
            continue;

        // The entries the question names. When those are all the picks, or more than there are picks, it names what the
        // list is about (the worn item every line is compared with), and no entry of it.
        std::set<std::size_t> asked;
        for (std::size_t const start : section.Behind)
            if (named && section.Named < section.Picks.size() && named(lineAt(start)))
                asked.insert(start);

        if (asked.size() > section.Picks.size())
            asked.clear();

        std::size_t above = section.Picks.size();
        for (std::size_t const start : section.Behind)
            if (start < later || asked.contains(start))
                ++above;
            else
                read.Unread.insert(start);

        // A line of the lookup's own on entries it did not write that the server left out of its count.
        std::uint16_t const list = rows.ListOf(section.Picks.front());
        std::size_t const unwritten = section.Even && list && !rows.Lists()[list - 1].Unwritten ? section.Unwritten : 0;
        std::size_t const total = section.Hidden ? section.Picks.size() + section.Hidden + unwritten + opening(section)
                                                 : 0;
        read.Counts.emplace(section.End, CutCount(above, total, inWords(section, total), lookup));
    }

    return read;
}

// The note KeepTopRows writes under a list it cut, for that model where it reads the list whole all the same: the
// server's count of the entries. `picked` is how many entries of the result have a row, and so open with the row's
// words. `counted` is how many more the server counts behind those; 0 when it kept no count: the lines are counted
// then. How many of them are plain lines is not said: the model passed the parts on ("34 more", with 58 left).
std::string CountNote(RowBook::CutLine const& note, std::size_t picked, std::size_t counted)
{
    std::size_t const more = counted ? counted : note.Plain + note.Unlisted;
    return InAll(picked + more) + "; " + std::to_string(picked) + " of them open with the server's line for the "
        "player, the others are plain lines" + (note.Ranked ? ", which rank lower.)" : ".)");
}

// The sentences of a conclusion's own line that the row's words in front of it do not have word for word: both end with
// " You have none.", and a model that reads the two was told it twice.
std::string NewSentences(std::string_view own, std::string_view shows)
{
    std::string out;
    for (std::size_t from = 0; from < own.size();)
    {
        std::size_t const stop = own.find(". ", from);
        std::size_t const end = stop == std::string_view::npos ? own.size() : stop + 1;
        std::string_view const sentence = own.substr(from, end - from);
        std::size_t const at = sentence.back() == '.' ? shows.find(sentence) : std::string_view::npos;
        std::size_t const behind = at == std::string_view::npos ? at : at + sentence.size();
        if (at == std::string_view::npos || (at && shows[at - 1] != ' ')
            || (behind < shows.size() && shows[behind] != ' '))
            out += (out.empty() ? "" : " ") + std::string(sentence);

        from = end + 1;
    }

    return out;
}

// A text with each marker of a place as that place's name alone.
std::string PlacesByName(std::string_view text)
{
    std::string out;
    for (std::size_t i = 0; i < text.size();)
    {
        std::size_t const close = text.compare(i, 6, "[[loc:") == 0 ? MarkerEnd(text, i) : std::string_view::npos;
        PlaceMarker place;
        if (close == std::string_view::npos || !ReadPlace(text.substr(i + 2, close - i - 2), place)
            || place.Label.empty())
        {
            out += text[i++];
            continue;
        }

        out += place.Label;
        i = close + 2;
    }

    return out;
}

// The row of an entry in front of the entry's own line: "<the row in plain words>. Also: <the line>". The
// line keeps its indent and its bullet, that of a conclusion (`concludes`) its opening words up to the colon. A line
// that opens with the row's very words, as a sentence, adds only what follows them, and one that is the row with its
// places by name adds nothing.
std::string WithRowWords(std::string const& line, std::string const& shows, bool concludes)
{
    std::size_t text = std::min(line.find_first_not_of(' '), line.size());
    std::string out;
    if (concludes)
    {
        std::size_t const colon = line.find(':', std::min(text + VerdictPrefix.size(), line.size()));
        text = colon == std::string::npos ? line.size() : colon + 1;
        out = line.substr(0, text) + (colon == std::string::npos ? ": " : " ");
    }
    else
    {
        if (line.compare(text, 2, "- ") == 0)
            text += 2;

        out = line.substr(0, text);
    }

    out += shows;
    if (std::string_view(".!?:").find(shows.back()) == std::string_view::npos)
        out += '.';

    std::string_view own = Trimmed(std::string_view(line).substr(text));
    bool const sentence = std::string_view(".!?").find(shows.back()) != std::string_view::npos;
    if (own == shows || (sentence && StartsWith(own, shows)))
        own = Trimmed(own.substr(shows.size()));
    else if (own == PlacesByName(shows))
        own = {};

    std::string const more = concludes ? NewSentences(own, shows) : std::string(own);
    return more.empty() ? out : out + " Also: " + more;
}

// A place's name as the label of its marker. Of one too long for that the shorter half stays: the part of the zone,
// or the zone when its part has the long name (as PlaceTextLink does for a row).
std::string PlaceLabel(std::string_view name)
{
    std::size_t const open = name.find(" (");
    if (name.size() > MaxLabelBytes && open != std::string_view::npos && name.back() == ')')
    {
        std::string_view const part = name.substr(open + 2, name.size() - open - 3);
        name = part.size() <= open ? part : name.substr(0, open);
    }

    std::string label;
    for (char const c : name.substr(0, MaxLabelBytes))
        if (std::string_view(":[]^|\n").find(c) == std::string_view::npos)
            label += c;

    return label;
}

// A line with the name of each place inside its marker: "Loch Modan (Thelsamar) [[loc:38:35.0:46.6]]" is
// "[[loc:38:35.0:46.6:Loch Modan (Thelsamar)]]". With the two apart the model put words between them, and the player
// read bare coordinates. `nameEnds`: how many bytes at the end of a text are a place's name; where none stands in front
// of a marker, that gets the name `nameOf` has for it, its zone's. A place the row's words in front of the line have
// (`told`) is left out where it stands apart, set off by a comma or a dash; elsewhere it has the name it has there.
// Given twice, by two names, the model wrote both ("in Gadgetzan at Tanaris (Gadgetzan)").
std::string NamedMarkers(std::string_view line, LinkNameOf const& nameOf,
    std::function<std::size_t(std::string_view text)> const& nameEnds, SpotNames const& told)
{
    std::string out;
    for (std::size_t i = 0; i < line.size();)
    {
        std::size_t const close = line.compare(i, 6, "[[loc:") == 0 ? MarkerEnd(line, i) : std::string_view::npos;
        PlaceMarker place;
        bool const marker = close != std::string_view::npos
            && ReadPlace(line.substr(i + 2, close - i - 2), place);
        auto const said = marker ? told.find(std::string(place.Spot)) : told.end();
        if (!marker || (said == told.end() && (place.Labelled || !nameEnds)))
        {
            out += line[i++];
            continue;
        }

        std::size_t const end = out.find_last_not_of(' ') + 1;
        std::string_view const front = std::string_view(out).substr(0, end);
        std::size_t length = place.Labelled || !nameEnds ? 0 : std::min(nameEnds(front), end);
        if (said != told.end() && !place.Labelled && front.ends_with(said->second))
            length = std::max(length, said->second.size());

        i = close + 2;
        if (said != told.end())
        {
            std::string_view const before = length ? front.substr(0, end - length) : std::string_view(out);
            std::string_view const rest = line.substr(i);
            std::size_t const mark = before.ends_with(", ") ? 2 : before.ends_with(" - ") ? 3 : 0;
            // (Not one of several with a number each: "Ashenvale [[loc:...]] (12), Felwood [[loc:...]] (4)".)
            if (mark && !Trimmed(before.substr(0, before.size() - mark)).empty()
                && (rest.empty() || std::string_view(",;.|)").find(rest.front()) != std::string_view::npos
                    || StartsWith(rest, " - ")))
            {
                out.resize(before.size() - mark);
                continue;
            }
        }

        std::string const label = said != told.end() ? said->second
            : PlaceLabel(length ? out.substr(end - length, length) : nameOf ? nameOf(place.Spot) : std::string());
        if (length && !label.empty())
            out.resize(end - length);

        out += "[[" + std::string(place.Spot) + (label.empty() ? "" : ":" + label) + "]]";
    }

    return out;
}

// An entry in the text CodelessView makes of a result: where its line begins and ends, how long the row's words are
// that open it (0: none), and its row (0: it has none).
struct ViewEntry
{
    std::size_t At = 0;
    std::size_t End = 0;
    std::size_t Words = 0;
    std::size_t Row = 0;
};

// What tells a place apart, by whichever of its names a marker has: "33 Booty Bay", of "Stranglethorn Vale (Booty
// Bay)" too.
std::string PlaceKey(PlaceMarker const& place)
{
    std::string_view name = place.Label;
    if (std::size_t const open = name.rfind(" ("); open != std::string_view::npos && name.back() == ')')
        name = name.substr(open + 2, name.size() - open - 3);

    return std::string(place.Spot.substr(4, place.Spot.find(':', 4) - 4)) + " " + std::string(name);
}

// An entry apart from its place, for the entries that stand under that place's name.
struct EntryPlace
{
    std::string Key;          // PlaceKey; empty when it names no place, two, or one it is not in ("go to M")
    std::string Marker;
    std::string Rest;         // the entry without it: "[A] in M sells it" is "[A] sells it"
    std::size_t Words = 0;    // how long the words of its row are in Rest
    std::string Holder;       // who has or gives the entry's thing there, as the entry names it: "[B]" of "[A] is sold
                              // by [B] in M"
    std::size_t HolderAt = 0; // where that stands in Rest
    std::string Name;         // what its row opens with, "[A]"
    std::string Said;         // what the row says of that, " sells it": entries of one place that say the same are one.
                              // Empty when the row opens with no name or says nothing of it
    std::string Who;          // Holder, or where it has none what it says: entries of one place go together by this
};

// A sentence under its place's name that has lost " in M" behind a verb: "[A] repairs" says what it did. A part that
// only said where the thing is goes with the place ("[A] is level 44-45, found"), unless the sentence goes on behind it
// ("stands there and brings out [B]"); how much of it is in that place is nothing without a word for it ("most
// there"). All of these are words the server's own rows have. `rest`: what stands behind the place.
void LeavePlace(std::string& out, std::string_view rest)
{
    static constexpr std::array<std::string_view, 4> bound = { "most", "most often", "best found", "it stands" };
    static constexpr std::array<std::string_view, 9> whereabouts = { "is", "stands", "and stands", "found", "is found",
        "entered", "entrance", "its entrance is", "these wings are entered" };
    std::size_t from = out.find_last_of(",;]") + 1; // 0 where the sentence has none of them
    // (Nor does it begin with what the tooltip of its name says: TipWords.)
    if (Trimmed(std::string_view(out).substr(from)).starts_with("(tooltip: "))
        from = std::min(out.find(')', from), out.size() - 1) + 1;

    std::string_view const part = Trimmed(std::string_view(out).substr(from));
    if (std::any_of(bound.begin(), bound.end(), [part](std::string_view words) { return part.ends_with(words); }))
        out += " there";
    else if (from && std::find(whereabouts.begin(), whereabouts.end(), part) != whereabouts.end())
    {
        if (rest.empty() || std::string_view(".,;").find(rest.front()) != std::string_view::npos)
            out.resize(std::string_view("])").find(out[from - 1]) != std::string_view::npos ? from : from - 1);
        else if (!StartsWith(rest, " on ")) // "its entrance is on Kalimdor"
            out += " there";
    }
}

// `words`: how long the words of its row are, which say where it is for a player. The places that only its own line
// behind them has stay there ("also sold at").
EntryPlace PlaceOfEntry(std::string_view entry, std::size_t words)
{
    EntryPlace of;
    bool named = false; // the row's words name the place
    bool passed = false; // those words are read
    std::string& out = of.Rest;
    for (std::size_t i = 0; i < entry.size();)
    {
        if (!passed && i >= words)
        {
            of.Words = out.size();
            passed = true;
        }

        std::size_t const close = entry.compare(i, 6, "[[loc:") == 0 ? MarkerEnd(entry, i) : std::string_view::npos;
        if (close == std::string_view::npos)
        {
            out += entry[i++];
            continue;
        }

        PlaceMarker place;
        bool const known = ReadPlace(entry.substr(i + 2, close - i - 2), place) && !place.Label.empty();
        std::string_view const marker = entry.substr(i, close + 2 - i);
        bool const first = known && of.Key.empty();
        bool const extra = named && i >= words;
        if (first)
        {
            of.Key = PlaceKey(place);
            of.Marker = std::string(marker);
            named = i < words;
        }
        else if (!known || PlaceKey(place) != of.Key)
        {
            if (!extra)
                return {};

            out += marker;
            i = close + 2;
            continue;
        }

        i = close + 2;
        std::string_view const rest = entry.substr(i);
        if (out.ends_with(" in "))
        {
            out.resize(out.size() - 4);
            std::size_t const open = out.ends_with(']') ? out.rfind('[') : std::string::npos;
            std::size_t const before = open == std::string::npos || !open ? open : out.rfind(']', open);
            // Not the entry's own thing, and not the second of two ("[A] and [B]").
            constexpr std::size_t both = std::string_view("] and ").size();
            if (first && before != std::string::npos && before < open && open - before > both)
            {
                of.Holder = out.substr(open);
                of.HolderAt = open;
            }

            if (out.ends_with(','))
                out.pop_back();
            else if (!out.ends_with(']') && !out.ends_with(')'))
                LeavePlace(out, rest);
        }
        // (Not one of several with a number each: of "N (14), M (8)" the 8 would be left with N.)
        else if (out.ends_with(", ") && (rest.empty()
            || std::string_view(",;.|)").find(rest.front()) != std::string_view::npos || StartsWith(rest, " - ")
            || (StartsWith(rest, " (") && rest.find_first_not_of("0123456789", 2) != rest.find(')'))))
            out.resize(out.size() - 2);
        else if (extra)
            out += marker;
        else
            return {};
    }

    if (!passed)
        of.Words = out.size();

    return of.Key.empty() ? EntryPlace() : of;
}

// The entry's own line behind the row's words (from `from` on) without who has or gives its thing, where a heading has
// said that: "quest:153 Red Leather Bandanas (level 15) from npc:878 Scout Galiaan, close by" goes without the part
// that holds the id. Only a part of its own, up to a comma, a dash or the end, and not the first of several. `holder`:
// the name in square brackets.
void DropHolder(std::string& line, std::size_t from, std::string_view holder)
{
    std::string const name = " " + std::string(holder.substr(1, holder.size() - 2));
    for (std::size_t at = line.find(name, from); at != std::string::npos; at = line.find(name, at + 1))
    {
        std::size_t const id = line.rfind(' ', at - 1) + 1;
        std::size_t const end = at + name.size();
        if (id <= from || ThingIdLength(line, id) != at - id
            || (end < line.size() && line[end] != ',' && line.compare(end, 3, " - ") != 0)
            || (end + 2 < line.size() && ThingIdLength(line, end + 2)))
            continue;

        std::size_t const mark = line.find_last_of("),", id);
        std::size_t const dash = line.rfind(" - ", id);
        std::size_t begin = mark == std::string::npos ? 0 : mark + (line[mark] == ')' ? 1 : 0);
        begin = std::max(begin, dash == std::string::npos ? 0 : dash);
        if (begin > from)
            line.erase(begin, end - begin);

        return;
    }
}

// What a row says of its entry in a marked part of its own, a styled one or an amount of money, as it stands there:
// behind a comma (", [[money:2000]] for 5", ", [[bad:other faction]]") or in round brackets right behind the entry's
// thing (" ([[dim:level 15]])"). None that links something.
std::vector<std::string> MarkedParts(std::string_view row)
{
    std::vector<std::string> parts;
    auto const keep = [&parts](std::string_view part, std::size_t front)
    {
        for (std::string_view const kind : { "[[money:", "[[dim:", "[[good:", "[[warn:", "[[bad:" })
            if (StartsWith(part.substr(front), kind) && part.find("[[", front + 2) == std::string_view::npos)
                parts.emplace_back(part);
    };

    std::size_t from = std::string_view::npos; // the comma of the part that is being read
    std::size_t depth = 0;
    bool opened = false; // the entry's thing has been read
    for (std::size_t i = 0; i < row.size(); ++i)
    {
        if (std::size_t const close = row.compare(i, 2, "[[") == 0 ? row.find("]]", i) : std::string_view::npos;
            close != std::string_view::npos)
        {
            std::size_t const next = row.find_first_not_of(' ', close + 2);
            if (std::size_t const end = opened || next == std::string_view::npos || row.compare(next, 3, "([[") != 0
                    ? std::string_view::npos : row.find("]])", next); end != std::string_view::npos)
                keep(" " + std::string(row.substr(next, end + 3 - next)), 2);

            // (A waypoint stands between the thing and what follows it, and what only its tooltip says.)
            opened = opened || next == std::string_view::npos
                || (row.compare(next, 6, "[[loc:") != 0 && row.compare(next, 6, "[[tip:") != 0);
            i = close + 1;
            continue;
        }

        depth += row[i] == '(' ? 1 : 0;
        depth -= row[i] == ')' && depth ? 1 : 0;
        if (depth || std::string_view(",;.").find(row[i]) == std::string_view::npos
            || (i + 1 < row.size() && row[i + 1] != ' '))
            continue;

        if (from != std::string_view::npos)
            keep(row.substr(from, i - from), 2);

        from = row[i] == ',' ? i : std::string_view::npos;
    }

    if (from != std::string_view::npos)
        keep(row.substr(from), 2);

    return parts;
}

// Entries that differ in nothing but the name their rows open with, as one: "- Each of [A], [B] and [C] repairs. Also:
// npc:1 A; npc:2 B; npc:3 C". Each of `lines` is its bullet, the name `names` has for it, `said` bytes that are the
// same in all of them, and its own line. With "each" the sentence holds as the rows have it, whatever its verbs. What
// the own lines have alike behind the names ("(vendor, repairs)") is said once as well.
std::string AsOneEntry(std::vector<std::string> const& lines, std::vector<std::string> const& names, std::size_t said)
{
    std::string_view const also = " Also: ";
    std::string sentence = lines.front().substr(2 + names.front().size(), said);
    // A remark in brackets on the thing ("(level 39)") is read of the name in front of it: every name has it.
    std::size_t const close = StartsWith(sentence, " (") ? sentence.find(')') : std::string::npos;
    std::string const remark = close == std::string::npos ? std::string() : sentence.substr(0, close + 1);
    sentence.erase(0, remark.size());
    std::string out = StartsWith(sentence, " ") ? "- Each of " : "- ";
    std::vector<std::string_view> own;   // what stands behind "Also:"
    std::vector<std::string_view> facts; // that behind the id, the name and the title
    for (std::size_t i = 0; i < lines.size(); ++i)
    {
        out += (!i ? "" : i + 1 == lines.size() ? " and " : ", ") + names[i] + remark;
        std::string_view line = std::string_view(lines[i]).substr(2 + names[i].size() + said);
        std::size_t const at = line.find(also);
        if (at == std::string_view::npos)
            continue;

        line = line.substr(at + also.size());
        std::string_view const name = std::string_view(names[i]).substr(1, names[i].size() - 2);
        std::size_t const named = line.find(name);
        std::size_t end = named == std::string_view::npos ? line.size() : named + name.size();
        if (line.compare(end, 2, " <") == 0)
            end = std::min(line.find('>', end), line.size() - 1) + 1;

        own.push_back(line);
        facts.push_back(line.substr(end));
    }

    bool const alike = own.size() == lines.size() && !facts.front().empty()
        && std::count(facts.begin(), facts.end(), facts.front()) == static_cast<std::ptrdiff_t>(facts.size());
    std::string more;
    for (std::string_view const line : own)
        more += (more.empty() ? "" : "; ")
            + std::string(alike ? line.substr(0, line.size() - facts.front().size()) : line);

    if (alike)
        more += "; each of them: "
            + std::string(facts.front().substr(std::min(facts.front().find_first_not_of(" ,-"), facts.front().size())));

    // "[A] and [B], each of them Mage Trainer."
    out += StartsWith(sentence, ", ") ? ", each of them" + sentence.substr(1) : sentence;
    if (std::string_view(".!?").find(out.back()) == std::string_view::npos)
        out += '.';

    return more.empty() ? out : out + std::string(also) + more;
}

// Row codes for a reader: "R1, R3 to R6".
std::string CodeList(std::vector<std::size_t> const& rows)
{
    std::string out;
    for (std::size_t i = 0; i < rows.size();)
    {
        std::size_t last = i;
        while (last + 1 < rows.size() && rows[last + 1] == rows[last] + 1)
            ++last;

        if (last == i + 1)
            last = i;

        out += (i ? ", R" : "R") + std::to_string(rows[i]) + (last > i ? " to R" + std::to_string(rows[last]) : "");
        i = last + 1;
    }

    return out;
}

constexpr std::string_view TheSame = "the same"; // in an entry, for who has its thing where a line above names them

// A view with what the entries of a list share said once: the place they are in, who has their things there, and the
// marked parts of their rows (a price, a level, a side). What holds for every entry of a list stands in one line above
// them, a place that only some of them share above those, and in none of these entries. A model that read it in every
// line wrote it in every line, and said of all what it saw in most. Amounts of money that differ are given as a span.
// Entries of one place are put together, unless the order of their list says something of its own, and those whose rows
// differ in nothing but the name are one entry: given five lines "[A] repairs" it wrote five. `shared`: what they share
// by row codes, for a model that has read the entries as they stood.
std::string SayOnce(std::string_view view, std::vector<ViewEntry> const& entries, RowBook const& rows,
    std::function<std::string(std::string const& row)> const& plain, std::string* shared)
{
    std::string out;
    std::size_t done = 0; // how much of the view has gone into `out`
    std::map<std::string, std::string> named; // the places named so far, each with its first marker
    auto const pass = [&](std::size_t to)
    {
        for (std::size_t at = view.find("[[loc:", done); at < to; at = view.find("[[loc:", at + 1))
        {
            PlaceMarker place;
            std::size_t const close = MarkerEnd(view, at);
            if (close != std::string_view::npos && ReadPlace(view.substr(at + 2, close - at - 2), place)
                && !place.Label.empty())
                named.emplace(PlaceKey(place), view.substr(at, close + 2 - at));
        }

        out.append(view.substr(done, to - done));
        done = to;
    };
    auto const indentAt = [view](std::size_t at)
        { return std::min(view.find_first_not_of(' ', at), view.size()) - at; };

    for (std::size_t first = 0, last = 0; first < entries.size(); first = last)
    {
        std::size_t const indent = indentAt(entries[first].At);
        for (last = first + 1; last < entries.size() && entries[last].At == entries[last - 1].End + 1
                 && indentAt(entries[last].At) == indent;)
            ++last;

        // An entry with lines of its own under it keeps its place in front of them.
        if (last > first + 1 && entries[last - 1].End + 1 < view.size() && view[entries[last - 1].End + 1] != '\n'
            && indentAt(entries[last - 1].End + 1) > indent)
            --last;

        std::size_t const count = last - first;
        if (count < 2)
            continue;

        std::vector<std::string> lines;
        std::vector<std::vector<std::string>> marked; // by entry
        std::vector<std::size_t> words;
        bool haveRows = static_cast<bool>(plain);
        for (std::size_t i = first; i < last; ++i)
        {
            lines.emplace_back(view.substr(entries[i].At, entries[i].End - entries[i].At));
            words.push_back(entries[i].Words);
            std::string const* const row = rows.Find(entries[i].Row);
            marked.push_back(row ? MarkedParts(*row) : std::vector<std::string>());
            haveRows = haveRows && row && entries[i].Words;
        }

        // The marked parts every row has.
        std::vector<std::string> same;
        for (std::string const& part : haveRows ? marked.front() : std::vector<std::string>())
        {
            std::string const text = plain(part);
            bool const bracket = part.front() == ' ';
            std::vector<std::size_t> found; // where it stands in each entry
            for (std::size_t i = 0; i < count; ++i)
            {
                std::string_view const own = std::string_view(lines[i]).substr(0, words[i]);
                std::size_t at = own.find(text);
                while (at != std::string_view::npos && !bracket && at + text.size() < own.size()
                    && std::string_view(",;.").find(own[at + text.size()]) == std::string_view::npos)
                    at = own.find(text, at + 1);

                if (at != std::string_view::npos
                    && std::find(marked[i].begin(), marked[i].end(), part) != marked[i].end())
                    found.push_back(at);
            }

            if (found.size() < count)
                continue;

            for (std::size_t i = 0; i < count; ++i)
            {
                lines[i].erase(found[i], text.size());
                words[i] -= text.size();
            }

            same.push_back(text.substr(2, text.size() - (bracket ? 3 : 2)));
        }

        // One amount of money in each, of the same number of things, and not the same amount.
        std::string span;
        std::string_view const money = ", [[money:";
        std::uint64_t least = 0;
        std::uint64_t most = 0;
        std::string_view behind;
        bool amounts = haveRows;
        for (std::size_t i = 0; i < count && amounts; ++i)
        {
            auto const isMoney = [money](std::string const& part) { return StartsWith(part, money); };
            auto const part = std::find_if(marked[i].begin(), marked[i].end(), isMoney);
            amounts = part != marked[i].end() && std::count_if(marked[i].begin(), marked[i].end(), isMoney) == 1;
            if (!amounts)
                break;

            std::uint64_t const copper = std::strtoull(part->c_str() + money.size(), nullptr, 10);
            std::string_view const rest = std::string_view(*part).substr(part->find("]]") + 2);
            amounts = !i || rest == behind;
            behind = rest;
            least = i ? std::min(least, copper) : copper;
            most = i ? std::max(most, copper) : copper;
        }

        if (amounts && least < most)
            span = plain("[[money:" + std::to_string(least) + "]]") + " to "
                + plain("[[money:" + std::to_string(most) + "]]") + std::string(behind);

        // The entries by their place, and those of one place by who has their things there, or else by what they say:
        // each where the first of them stands, or only where they stand together anyway.
        std::size_t rowed = 0;
        for (std::size_t i = first; i < last && !rowed; ++i)
            rowed = entries[i].Row;

        std::size_t const number = rows.LookupOf(rowed);
        RowBook::Lookup const* const lookup = number && number <= rows.Lookups().size() ? &rows.Lookups()[number - 1]
                                                                                       : nullptr;
        bool const ordered = !lookup || lookup->Scored || lookup->Nearest || lookup->ReadFirst || lookup->SaysWhole;
        bool moved = false;
        std::vector<EntryPlace> places;
        for (std::size_t i = 0; i < count; ++i)
        {
            EntryPlace place = PlaceOfEntry(lines[i], words[i]);
            // A conclusion on the entry's own line is of that one entry, and two things of one name are told apart.
            std::string const* const row = plain ? rows.Find(entries[first + i].Row) : nullptr;
            std::size_t const name = indent + 2;
            if (row && StartsWith(*row, "[[") && ThingIdLength(*row, 2)
                && lines[i].find(VerdictPrefix) == std::string::npos)
                place.Name = plain(row->substr(0, row->find("]]") + 2));

            if (!place.Name.empty() && name + place.Name.size() < place.Words
                && place.Rest.compare(name, place.Name.size(), place.Name) == 0
                && std::none_of(places.begin(), places.end(),
                    [&place](EntryPlace const& other) { return other.Name == place.Name; }))
                place.Said = place.Rest.substr(name + place.Name.size(), place.Words - name - place.Name.size());

            place.Who = place.Holder.empty() ? place.Said : place.Holder;
            places.push_back(std::move(place));
        }

        using Group = std::vector<std::size_t>;
        auto const apart = [&](Group const& from, std::string EntryPlace::* by)
        {
            std::vector<Group> groups;
            for (std::size_t const i : from)
            {
                auto const same = [&](Group const& group)
                    { return !(places[i].*by).empty() && places[group.front()].*by == places[i].*by; };
                auto const group = std::find_if(ordered && !groups.empty() ? std::prev(groups.end()) : groups.begin(),
                    groups.end(), same);
                if (group == groups.end())
                    groups.push_back({ i });
                else
                {
                    moved = moved || std::next(group) != groups.end();
                    group->push_back(i);
                }
            }

            return groups;
        };
        Group every(count);
        std::iota(every.begin(), every.end(), std::size_t(0));
        std::vector<Group> const byPlace = apart(every, &EntryPlace::Key);
        std::vector<std::vector<Group>> byHolder;
        for (Group const& group : byPlace)
            byHolder.push_back(apart(group, &EntryPlace::Who));

        bool const all = byPlace.size() == 1;
        if (same.empty() && span.empty() && byPlace.size() == count)
            continue;

        pass(entries[first].At);
        std::string const margin(indent, ' ');
        std::string const total = std::to_string(count);
        // The same for a model that knows the entries by their codes; nothing of fewer than two.
        auto const note = [&](Group const& group, std::string const& said)
        {
            std::vector<std::size_t> codes;
            for (std::size_t const i : group)
                if (entries[first + i].Row)
                    codes.push_back(entries[first + i].Row);

            std::sort(codes.begin(), codes.end());
            if (shared && codes.size() > 1)
                *shared += "- " + CodeList(codes) + said + "\n";
        };
        // "in [[loc:...:Booty Bay]]", or "[Tanak] in [[loc:...]]" when he has the things of all the entries there.
        auto const where = [&](std::size_t g)
        {
            EntryPlace const& head = places[byPlace[g].front()];
            return (byHolder[g].size() == 1 && !head.Holder.empty() ? head.Holder + " in " : std::string("in "))
                + named.emplace(head.Key, head.Marker).first->second;
        };
        if (all)
            same.insert(same.begin(), where(0));

        if (!same.empty())
        {
            std::string said;
            for (std::string const& one : same)
                said += (said.empty() ? "" : "; ") + one;

            out += margin + "(Counted by the server, the same for each of the " + total + " below: " + said + ".)\n";
            note(every, ", the same for each: " + said);
        }

        if (!span.empty())
        {
            out += margin + "(Counted by the server, not the same for the " + total + " below: " + span + ".)\n";
            note(every, ", not the same for all: " + span);
        }

        std::string listed;
        for (std::size_t g = 0; g < byPlace.size(); ++g)
        {
            bool const placed = byPlace[g].size() > 1;
            std::string under = margin;
            if (placed && !all)
            {
                std::string head = where(g);
                note(byPlace[g], ": " + head);
                if (StartsWith(head, "in "))
                    head[0] = 'I';

                listed += margin + head + ":\n";
                under += "  ";
            }

            for (Group const& group : byHolder[g])
            {
                std::string const& holder = places[group.front()].Holder;
                bool const held = placed && group.size() > 1 && !holder.empty();
                bool const headed = held && byHolder[g].size() > 1;
                if (headed)
                {
                    listed += under + holder + ":\n";
                    note(group, ": " + holder);
                }

                for (Group const& alike : apart(group, &EntryPlace::Said))
                {
                    std::vector<std::string> told;
                    std::vector<std::string> names;
                    std::size_t said = places[alike.front()].Said.size();
                    for (std::size_t const i : alike)
                    {
                        std::string line = placed ? places[i].Rest : lines[i];
                        if (held)
                        {
                            DropHolder(line, std::max(places[i].Words, places[i].HolderAt + holder.size()), holder);
                            line.replace(places[i].HolderAt, holder.size(), TheSame);
                        }

                        told.push_back(line.substr(indent));
                        names.push_back(places[i].Name);
                    }

                    if (held && places[alike.front()].HolderAt < places[alike.front()].Words)
                        said += TheSame.size() - holder.size();

                    listed += under + (headed ? "  " : "")
                        + (told.size() > 1 ? AsOneEntry(told, names, said) : told.front()) + "\n";
                }
            }
        }

        if (moved)
            out += margin + "(The entries below are put together by what they share, no longer in the order named "
                            "above.)\n";

        listed.pop_back(); // the last line's break stands in the view behind it
        out += listed;
        done = entries[last - 1].End;
    }

    pass(view.size());
    return out;
}
}

std::string CodelessView(std::string_view result, RowBook const* rows,
    std::function<std::string(std::string const& row)> const& plain, std::string_view question,
    LinkNameOf const& nameOf, std::function<std::size_t(std::string_view text)> const& nameEnds, std::string* shared)
{
    // Whether the question holds the name of a thing that a line links, or the name an entry without a link opens with
    // (a faction): the game's names, no other word is read.
    std::string const asked = Lowered(question);
    auto const named = [&asked, &nameOf](std::string_view line)
    {
        std::string const linked = WrapBareIds(std::string(line));
        if (std::size_t const colon = line.find(": "); linked.find("[[") == std::string::npos && StartsWith(line, "- ")
            && colon != std::string_view::npos)
            return HoldsName(asked, Lowered(line.substr(2, colon - 2)));

        for (std::size_t at = linked.find("[["); nameOf && at != std::string::npos; at = linked.find("[[", at + 2))
            if (std::size_t const length = ThingIdLength(linked, at + 2);
                length && HoldsName(asked, Lowered(nameOf(std::string_view(linked).substr(at + 2, length)))))
                return true;

        return false;
    };
    ListRead const read = rows ? ReadList(result, *rows, named) : ListRead();
    std::string out;
    std::vector<ViewEntry> entries;
    std::vector<std::size_t> picked; // the entries with a row above the present line, since the last count
    std::vector<std::string> concluded; // the rows of the conclusions above it, in plain words
    for (std::size_t start = 0; start < result.size();)
    {
        std::size_t const end = std::min(result.find('\n', start), result.size());
        std::string line(result.substr(start, end - start));
        bool const lineBreak = end < result.size();
        if (auto const count = read.Counts.find(start); count != read.Counts.end())
            out += count->second + "\n";

        // An entry behind the picks of a cut list, or the line that says how many the lookup did not write.
        bool const unread = read.Unread.contains(start);
        start = end + 1;
        // The note of KeepTopRows has been said list by list.
        RowBook::CutLine const* const note = rows ? rows->CutLineAt(line) : nullptr;
        if (unread || (!read.Counts.empty() && note))
            continue;

        // Beside the rows' words the note stays, as the server's count: the model then need not count entries.
        if (note)
        {
            // What the server itself counted behind those entries, where it kept a count of their lists.
            std::size_t counted = 0;
            for (RowBook::Cut const& cut : rows->Cuts())
                if (std::find_first_of(cut.Kept.begin(), cut.Kept.end(), picked.begin(), picked.end())
                    != cut.Kept.end())
                    counted += cut.Hidden;

            out += CountNote(*note, picked.size(), counted);
            picked.clear();
            if (lineBreak)
                out += '\n';

            continue;
        }

        // The row as the player reads it, its parts set apart.
        std::string shows;
        SpotNames told; // the places it names
        RowKind kind = RowKind::Plain;
        std::size_t rowNumber = 0;
        if (std::string const* row = rows ? rows->Find(RowOnLine(line)) : nullptr)
        {
            rowNumber = RowOnLine(line);
            kind = rows->KindOf(rowNumber);
            if (kind == RowKind::Plain)
                picked.push_back(rowNumber);

            shows = plain ? std::string(Trimmed(plain(NamedPlaces(*row, nameOf, told)))) : std::string();
            for (std::size_t at = shows.find("  "); at != std::string::npos; at = shows.find("  ", at + 3))
                shows.replace(at, 2, " | ");

            // A conclusion that begins with all a conclusion above it says ("[X] stands in Y." and "[X] stands in Y. He
            // teaches ...", of which a player is shown the longer one) has here what it adds.
            if (kind != RowKind::Plain && !shows.empty())
            {
                std::size_t said = 0;
                for (std::string const& above : concluded)
                    if (above.back() == '.' && StartsWith(shows, above + " "))
                        said = std::max(said, above.size() + 1);

                concluded.push_back(shows);
                shows.erase(0, said);
            }
        }

        // The server's conclusion about this one entry: beside rows it becomes a verdict line with the entry's
        // code, here it is said on the entry's own line.
        if (std::size_t const pick = line.find(PickMark); pick != std::string::npos)
        {
            std::size_t const stop = std::min(line.find(RowTag, pick), line.size());
            std::string_view const why = Trimmed(std::string_view(line).substr(pick + PickMark.size(),
                stop - pick - PickMark.size()));
            line.replace(pick, stop - pick, " - " + std::string(VerdictPrefix) + ": this entry " + std::string(why));
        }

        for (std::size_t tag = line.find(RowTag); tag != std::string::npos; tag = line.find(RowTag, tag))
        {
            std::size_t number = 0;
            std::size_t length = 0;
            if (ReadHandle(std::string_view(line).substr(tag + RowTag.size()), number, length))
                line.erase(tag, RowTag.size() + length);
            else
                tag += RowTag.size();
        }

        // No row is shown in front of such an answer: the model has to say the no itself.
        if (std::size_t const no = kind == RowKind::No ? line.find(SaysNoMark) : std::string::npos;
            no != std::string::npos)
            line.erase(no, SaysNoMark.size() + (line.compare(no + SaysNoMark.size(), 1, " ") == 0 ? 1 : 0));

        line = NamedMarkers(line, nameOf, nameEnds, told);
        std::size_t const at = out.size();
        std::size_t words = 0;
        if (!shows.empty())
        {
            shows = WithMarkers(std::move(shows), told);
            line = WithRowWords(line, shows, kind != RowKind::Plain);
            words = line.find(shows) + shows.size();
        }

        out += line;
        if (kind == RowKind::Plain && StartsWith(Trimmed(line), "- "))
            entries.push_back({ at, out.size(), words, rowNumber });

        if (lineBreak)
            out += '\n';
    }

    if (auto const count = read.Counts.find(result.size()); count != read.Counts.end())
        out += (out.empty() || out.back() == '\n' ? "" : "\n") + count->second + "\n";

    return rows ? SayOnce(out, entries, *rows, plain, shared) : out;
}

std::string CutAtLine(std::string text, std::size_t maxBytes)
{
    if (text.size() <= maxBytes)
        return text;

    std::size_t const line = text.rfind('\n', maxBytes);
    if (line != std::string::npos)
    {
        text.resize(line + 1);
        return text;
    }

    // One enormous line: at least do not end inside a UTF-8 sequence.
    std::size_t cut = maxBytes;
    while (cut && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80)
        --cut;

    text.resize(cut);
    return text;
}

// ---------------------------------------------------------------------------------------------
// The link list of a question: an answer the model wrote alone is run through it
// ---------------------------------------------------------------------------------------------

namespace
{
constexpr std::size_t MaxTargetsBytes = 400;  // the things kept under one name of a link list: about twenty
constexpr std::size_t MinPlaceNameBytes = 4;  // a shorter label of a place is too likely an ordinary word
constexpr std::uint64_t MaxCopper = 0x7FFFFFFF;
constexpr std::array<std::string_view, 6> ThingKinds = { "item", "quest", "npc", "dungeon", "object", "spell" };

// How long the kind and id of a thing are that start at `at` ("object:176404"); 0 when none does.
std::size_t ThingIdLength(std::string_view text, std::size_t at)
{
    for (std::string_view const kind : ThingKinds)
    {
        if (text.compare(at, kind.size(), kind) != 0 || at + kind.size() >= text.size()
            || text[at + kind.size()] != ':')
            continue;

        std::size_t end = at + kind.size() + 1;
        while (end < text.size() && IsDigit(text[end]))
            ++end;

        return end > at + kind.size() + 1 ? end - at : 0;
    }

    return 0;
}

// Whether the things of one name ("quest:2768|item:8548") include `target`.
bool HoldsTarget(std::string_view targets, std::string_view target)
{
    for (std::size_t start = 0; start <= targets.size();)
    {
        std::size_t const stop = std::min(targets.find('|', start), targets.size());
        if (targets.substr(start, stop - start) == target)
            return true;

        start = stop + 1;
    }

    return false;
}

// The longest name of the list that stands at `at` as whole words, and how much of the text it takes: one
// letter more for a plural "s" the name lacks, except for a quest, a place and a character, which are matched
// as written. With `own`, only a name of that thing counts.
std::map<std::string, std::string>::const_iterator ListedNameAt(std::string_view text, std::size_t at,
    std::map<std::string, std::string> const& names, std::size_t& length, std::string_view own = {})
{
    auto best = names.end();
    length = 0;
    if (at >= text.size())
        return best;

    // The names that open with this letter stand together in the list.
    for (auto name = names.lower_bound(std::string(1, text[at])); name != names.end() && name->first[0] == text[at];
         ++name)
    {
        if (!own.empty() && !HoldsTarget(name->second, own))
            continue;

        bool const plural = !StartsWith(name->second, "quest:") && !StartsWith(name->second, "member:")
            && !StartsWith(name->second, "loc:");
        std::size_t const matched = NameLengthAt(text, at, name->first, plural);
        // Of two that take as much of the text the one written so: "Bloodscalp Ears" is that quest, and no plural of
        // the item Bloodscalp Ear.
        if (matched > length || (matched && matched == length && matched == name->first.size()))
        {
            best = name;
            length = matched;
        }
    }

    return best;
}

// How much of a listed name that stands in the text the link of `target` shows. A thing is listed under its name,
// and under a label with a bracket as well where several share the name ("Fireball (Rank 3)" beside "Fireball"),
// so that the rank that is written is the rank linked. The link shows the name alone: the bracket stays in the
// text, as a row has it, or two ranks of one spell read the same.
std::size_t LinkedLength(std::map<std::string, std::string>::const_iterator name, std::size_t length,
    std::map<std::string, std::string> const& names, std::string_view target)
{
    std::size_t const open = name->first.rfind(" (");
    if (open == std::string::npos || name->first.back() != ')')
        return length;

    auto const alone = names.find(name->first.substr(0, open));
    return alone != names.end() && HoldsTarget(alone->second, target) ? open : length;
}

// A thing's own name behind its id ("object:176404 Mailbox", also "- Mailbox", ": Mailbox", "(Mailbox)" and in
// quotes): where the text goes on behind it, or npos when its name does not stand there. `plain` is set when
// the name opens a bracket or quotes that say more ("(Mailbox, 40 yards north)"): it is that thing's name all
// the same, and is not linked as another thing of the same name.
std::size_t PastOwnName(std::string_view text, std::size_t from, std::string_view target,
    std::map<std::string, std::string> const& names, bool& plain)
{
    plain = false;
    std::size_t at = std::min(text.find_first_not_of(' ', from), text.size());
    char const opener = at < text.size() && std::string_view("(\"-:").find(text[at]) != std::string_view::npos
        ? text[at] : '\0';
    if (opener)
        at = std::min(text.find_first_not_of(' ', at + 1), text.size());

    std::size_t length = 0;
    auto const name = ListedNameAt(text, at, names, length, target);
    if (name == names.end())
        return std::string_view::npos;

    if (opener != '(' && opener != '"')
        return at + LinkedLength(name, length, names, target);

    std::size_t const end = at + length;
    if (end < text.size() && text[end] == (opener == '(' ? ')' : '"'))
        return end + 1;

    plain = true;
    return end;
}

// Where the text goes on behind a place marker without a name ("[[loc:440:51.0:29.3]]") that follows `from`
// after spaces only; npos when none stands there. `spot` receives what the marker holds.
std::size_t PastBarePlace(std::string_view text, std::size_t from, std::string_view& spot)
{
    std::size_t const at = text.find_first_not_of(' ', from);
    if (at == std::string_view::npos || text.compare(at, 6, "[[loc:") != 0)
        return std::string_view::npos;

    std::size_t const close = MarkerEnd(text, at);
    PlaceMarker place;
    if (close == std::string_view::npos || !ReadPlace(text.substr(at + 2, close - at - 2), place) || place.Labelled)
        return std::string_view::npos;

    spot = place.Spot;
    return close + 2;
}

// How long an amount of money written coin by coin is that starts at `at` ("0g 12s 60c", "2g 40s", "12s 60c"),
// and what it comes to in copper. 0 when none starts there, for nothing at all ("0g 0s 0c"), and for one coin
// alone: "30s" may be seconds.
std::size_t MoneyLength(std::string_view text, std::size_t at, std::uint64_t& copper)
{
    constexpr std::string_view coins = "gsc";
    constexpr std::array<std::uint64_t, 3> worth = { 10000, 100, 1 };
    copper = 0;
    std::size_t parts = 0;
    std::size_t end = at;
    for (std::size_t from = at, next = 0; next < coins.size();)
    {
        std::size_t digits = from;
        std::uint64_t amount = 0;
        while (digits < text.size() && IsDigit(text[digits]) && digits - from < 7)
            amount = amount * 10 + static_cast<std::uint64_t>(text[digits++] - '0');

        // The coin's letter ends its word, and the coins stand in their order.
        std::size_t const coin = digits > from && digits < text.size() ? coins.find(text[digits], next)
                                                                       : std::string_view::npos;
        if (coin == std::string_view::npos || (digits + 1 < text.size() && IsWord(text[digits + 1])))
            break;

        copper += amount * worth[coin];
        ++parts;
        end = digits + 1;
        next = coin + 1;
        if (end >= text.size() || text[end] != ' ')
            break;

        from = end + 1;
    }

    return parts >= 2 && copper && copper <= MaxCopper ? end - at : 0;
}
}

void AddLinkName(std::map<std::string, std::string>& names, std::string const& name, std::string_view target)
{
    if (name.empty() || target.empty())
        return;

    auto const [known, added] = names.emplace(name, target);
    if (!added && known->second.size() < MaxTargetsBytes && !HoldsTarget(known->second, target))
        known->second += (known->second.empty() ? "" : "|") + std::string(target);
}

void MergeLinkNames(std::map<std::string, std::string>& names, std::map<std::string, std::string> const& more)
{
    for (auto const& [name, targets] : more)
        for (std::size_t start = 0; start <= targets.size();)
        {
            std::size_t const stop = std::min(targets.find('|', start), targets.size());
            AddLinkName(names, name, std::string_view(targets).substr(start, stop - start));
            start = stop + 1;
        }
}

void CollectLinkTargets(std::string_view text, LinkNameOf const& nameOf, std::map<std::string, std::string>& names,
    std::size_t max)
{
    auto const add = [&names, max](std::string const& name, std::string_view target)
    {
        // A "|" would be read as the end of the thing, a bracket as the end of its marker.
        if (name.find_first_of("[]|\n") == std::string::npos && (names.size() < max || names.count(name)))
            AddLinkName(names, name, target);
    };

    // Kind by kind, as CollectLinkNames reads a text: the thing a name stands for first is the same for both.
    for (std::string_view const kind : ThingKinds)
        for (std::size_t at = text.find(kind); at != std::string_view::npos; at = text.find(kind, at + 1))
            if (std::size_t const length = at && IsWord(text[at - 1]) ? 0 : ThingIdLength(text, at))
                add(nameOf(text.substr(at, length)), text.substr(at, length));

    // The places a row labels. A place called "Zone (Sub-zone)" is found under the sub-zone's name as well.
    for (std::size_t at = text.find("[[loc:"); at != std::string_view::npos; at = text.find("[[loc:", at + 2))
    {
        std::size_t const close = MarkerEnd(text, at);
        PlaceMarker place;
        if (close == std::string_view::npos || !ReadPlace(text.substr(at + 2, close - at - 2), place)
            || !place.OnMap || place.Label.size() < MinPlaceNameBytes)
            continue;

        std::string const label(place.Label);
        add(label, std::string(place.Spot) + ":" + label);
        if (std::size_t const open = label.find(" ("); open != std::string::npos && label.back() == ')'
            && label.size() - open - 3 >= MinPlaceNameBytes)
        {
            std::string const inner = label.substr(open + 2, label.size() - open - 3);
            add(inner, std::string(place.Spot) + ":" + inner);
        }
    }

    // The professions a row names as links: their marker holds the name itself.
    constexpr std::string_view skillMark = "[[skill:";
    for (std::size_t at = text.find(skillMark); at != std::string_view::npos; at = text.find(skillMark, at + 2))
        if (std::size_t const close = MarkerEnd(text, at);
            close != std::string_view::npos && close > at + skillMark.size())
            add(std::string(text.substr(at + skillMark.size(), close - at - skillMark.size())),
                text.substr(at + 2, close - at - 2));
}

void CollectRowLinks(std::string_view result, RowBook const& rows, LinkNameOf const& nameOf,
    std::map<std::string, std::string>& names, std::size_t max)
{
    for (std::size_t tag = result.find(RowTag); tag != std::string_view::npos; tag = result.find(RowTag, tag + 1))
    {
        std::size_t number = 0;
        std::size_t length = 0;
        if (!ReadHandle(result.substr(tag + RowTag.size()), number, length))
            continue;

        if (std::string const* row = rows.Find(number))
            CollectLinkTargets(*row, nameOf, names, max);
    }
}

AnswerHeads HeadsOf(RowBook const& rows, std::size_t opening, std::vector<std::size_t> const& shown)
{
    constexpr std::size_t MaxEntriesNamed = 8;
    AnswerHeads heads;
    // The first link of a thing in a row, or of a place.
    auto const linkIn = [](std::string_view row, bool place)
    {
        for (std::size_t at = row.find("[["); at != std::string_view::npos; at = row.find("[[", at + 2))
        {
            std::size_t const close = row.find("]]", at);
            if (close == std::string_view::npos)
                break;

            std::string_view const link = row.substr(at, close + 2 - at);
            if (!IsStyleMarker(link) && StartsWith(link, "[[loc:") == place)
                return std::string(link);
        }

        return std::string();
    };
    // The lookup of a row that is a step of the way to a place or to a dungeon's door, else null.
    auto const wayOf = [&rows](std::size_t row) -> RowBook::Lookup const*
    {
        std::uint16_t const lookup = rows.LookupOf(row);
        RowBook::Lookup const* const of = lookup ? &rows.Lookups()[lookup - 1] : nullptr;
        return of && of->Way == 2 && (StartsWith(of->About, "area ") || StartsWith(of->About, "map ")) ? of : nullptr;
    };
    if (RowBook::Lookup const* const way = wayOf(opening); way && StartsWith(way->About, "area "))
        heads.Goal = static_cast<std::uint32_t>(std::strtoul(way->About.c_str() + 5, nullptr, 10));
    else if (way)
        for (std::size_t const row : way->Rows)
            if (std::size_t const at = rows.Find(row) ? rows.Find(row)->find("[[dungeon:") : std::string::npos;
                heads.Thing.empty() && at != std::string::npos)
                heads.Thing = linkIn(std::string_view(*rows.Find(row)).substr(at), false);

    if (std::string const* const text = rows.Find(opening); text && !heads.Goal && heads.Thing.empty())
    {
        heads.Thing = rows.ThingOf(opening);
        for (bool const place : { false, true })
            if (heads.Thing.empty())
                heads.Thing = linkIn(*text, place);
    }

    if (StartsWith(heads.Thing, "[[loc:"))
        heads.Place = std::exchange(heads.Thing, {});

    // Where the thing stands: the place right behind its link in one of the rows, else the one a row about it names,
    // else the one the opening row names (not that of a way: the land it leads over).
    std::vector<std::size_t> about{ opening };
    about.insert(about.end(), shown.begin(), shown.end());
    for (std::size_t const row : about)
        if (std::string const* const text = rows.Find(row); text && !heads.Thing.empty() && heads.Place.empty())
            if (std::size_t const at = text->find(heads.Thing); at != std::string::npos)
                if (std::string_view const rest = BehindTip(std::string_view(*text).substr(at + heads.Thing.size()));
                    StartsWith(rest, "[[loc:"))
                    heads.Place = linkIn(rest, true);

    for (std::size_t const row : about)
        if (!heads.Thing.empty() && heads.Place.empty() && rows.ThingOf(row) == heads.Thing)
            heads.Place = linkIn(*rows.Find(row), true);

    if (std::string const* const text = rows.Find(opening);
        text && !heads.Thing.empty() && heads.Place.empty() && !wayOf(opening))
        heads.Place = linkIn(*text, true);

    // The thing an entry is about; empty for any other row.
    auto const entryOf = [&](std::size_t row)
    {
        return rows.KindOf(row) == RowKind::Plain && !wayOf(row) ? rows.ThingOf(row) : std::string();
    };
    std::uint16_t lookup = 0; // of the first entry
    for (std::size_t const row : shown)
    {
        // The entries a conclusion names in place of their own rows stand where it does, in front of the others.
        std::vector<std::string> things = rows.NamedIn(row);
        things.push_back(entryOf(row));
        for (std::string& thing : things)
            if (!thing.empty() && heads.Entries.size() < MaxEntriesNamed
                && std::find(heads.Entries.begin(), heads.Entries.end(), thing) == heads.Entries.end())
            {
                lookup = heads.Entries.empty() ? rows.LookupOf(row) : lookup;
                heads.Entries.push_back(std::move(thing));
            }
    }

    // The one the opening row picks is the first of its list: its own row stays away where the opening row has said it
    // all (RowBook::ToldBy), and the nearest of several NPCs or objects has none.
    std::string const& pick = heads.Thing.empty() ? heads.Place : heads.Thing;
    std::string const kind = pick.substr(0, pick.find(':'));
    if (pick.empty() || heads.Entries.empty() || !StartsWith(heads.Entries.front(), kind + ":")
        || std::find(heads.Entries.begin(), heads.Entries.end(), pick) != heads.Entries.end())
        return heads;

    bool first = kind == "[[npc" || kind == "[[object";
    for (std::size_t row = 1; row <= rows.Size() && !first; ++row)
        first = lookup && rows.LookupOf(row) == lookup && entryOf(row) == pick;

    if (first)
        heads.Entries.insert(heads.Entries.begin(), pick);

    return heads;
}

std::size_t LongestNameWords(std::map<std::string, std::string> const& names)
{
    std::size_t longest = 0;
    for (auto const& entry : names)
        longest = std::max(longest,
            static_cast<std::size_t>(std::count(entry.first.begin(), entry.first.end(), ' ')) + 1);

    return longest;
}

namespace
{
// Takes the name of a place off the end of `out` where its own marker, which shows that name, comes right behind:
// "Icecrown [[loc:210:76.4:19.2:Icecrown (Silver Covenant Pavilion)]]". The name may be a link by now.
void DropNameInFront(std::string& out, PlaceMarker const& place)
{
    std::size_t const end = out.find_last_not_of(' ') + 1;
    std::string_view const before = std::string_view(out).substr(0, end);
    std::size_t const open = before.ends_with("]]") ? before.rfind("[[loc:") : std::string_view::npos;
    PlaceMarker linked;
    if (open != std::string_view::npos && MarkerEnd(before, open) == end - 2
        && ReadPlace(before.substr(open + 2, end - open - 4), linked))
    {
        // The label itself, or the zone in front of its part.
        bool const said = !linked.Label.empty() && StartsWith(place.Label, linked.Label)
            && (place.Label.size() == linked.Label.size() || place.Label.compare(linked.Label.size(), 2, " (") == 0);
        if (said || linked.Spot == place.Spot)
            out.erase(open);

        return;
    }

    for (std::string_view const name : { place.Label, place.Label.substr(0, place.Label.find(" (")) })
        if (before.ends_with(name) && (end == name.size() || !IsWord(before[end - name.size() - 1])))
        {
            out.erase(end - name.size());
            return;
        }
}
}

std::string LinkListed(std::string_view text, std::map<std::string, std::string> const& names)
{
    std::string out;
    for (std::size_t i = 0; i < text.size();)
    {
        bool const wordStart = i == 0 || !IsWord(text[i - 1]);

        // The kind and id of a thing, in a marker or bare: with the thing's own name behind it the two are
        // one link.
        std::string_view id;
        std::size_t idEnd = 0;
        if (text.compare(i, 2, "[[") == 0)
        {
            std::size_t const close = MarkerEnd(text, i);
            std::string_view const body = close == std::string_view::npos ? std::string_view()
                                                                          : text.substr(i + 2, close - i - 2);
            if (body.empty() || ThingIdLength(body, 0) != body.size())
            {
                // Any other marker is copied as it stands; brackets that do not close are just text.
                std::size_t const end = close == std::string_view::npos ? i + 2 : close + 2;
                if (PlaceMarker place; ReadPlace(body, place) && !place.Waypoint && !place.Label.empty())
                    DropNameInFront(out, place);

                out.append(text.substr(i, end - i));
                i = end;
                continue;
            }

            id = body;
            idEnd = close + 2;
        }
        else if (wordStart && !(i >= 2 && text.compare(i - 2, 2, "[[") == 0))
        {
            id = text.substr(i, ThingIdLength(text, i));
            idEnd = i + id.size();
        }

        if (!id.empty())
        {
            bool plain = false;
            std::size_t const past = PastOwnName(text, idEnd, id, names, plain);
            if (past != std::string_view::npos && !plain)
            {
                out += "[[" + std::string(id) + "]]";
                i = past;
                continue;
            }

            // "(Mailbox, 4105 yards north)": the link shows the name, the bracket keeps what it says beyond it.
            // Left in, the name goes later as a repeat of its link and takes the "(" with it: a ")" alone is left.
            if (plain && text[text.find_first_not_of(' ', idEnd)] == '(')
            {
                out += "[[" + std::string(id) + "]] (";
                i = std::min(text.find_first_not_of(", ", past), text.size());
                continue;
            }

            std::size_t const end = past == std::string_view::npos ? idEnd : past;
            out.append(text.substr(i, end - i));
            i = end;
            continue;
        }

        // "1,200g 5s": the digits behind a comma or a point are the end of a number, not an amount of their own.
        if (wordStart && IsDigit(text[i])
            && !(i >= 2 && (text[i - 1] == ',' || text[i - 1] == '.') && IsDigit(text[i - 2])))
        {
            std::uint64_t copper = 0;
            if (std::size_t const length = MoneyLength(text, i, copper))
            {
                out += "[[money:" + std::to_string(copper) + "]]";
                i += length;
                continue;
            }
        }

        std::size_t length = 0;
        auto const name = wordStart ? ListedNameAt(text, i, names, length) : names.end();

        // A name that is only the tail of a longer one the model wrote is not that thing.
        if (name == names.end() || IsTailOfLongerName(text, i))
        {
            out += text[i++];
            continue;
        }

        // A name listed without a link (CollectDungeonNames) stays as written.
        if (name->second.empty())
        {
            out.append(text.substr(i, length));
            i += length;
            continue;
        }

        // "Tanaris (Gadgetzan) [[loc:440:51.0:29.3]]" is how a lookup writes a place: the name in the bracket in
        // front of a marker belongs to the name of that marker's place and stays as written. So does a name with
        // a bracket of its own that ends such a bracket: as a marker it would be taken for the place's name.
        std::size_t end = i + length;
        std::string_view spot;
        if (end < text.size() && text[end] == ')'
            && ((i && text[i - 1] == '(') || name->first.find(" (") != std::string::npos)
            && PastBarePlace(text, end + 1, spot) != std::string_view::npos)
        {
            out.append(text.substr(i, length));
            i = end;
            continue;
        }

        // Which of the things of that name is meant. Of a label with a bracket ("Fireball (Rank 3)") the link
        // shows the name alone: the bracket stays.
        std::string link(ChooseLinkTarget(text, i, end, name->second));
        length = LinkedLength(name, length, names, link);
        end = i + length;

        // "[Bows]", as a row's plain words write a link: the brackets go. A single "[" in front goes without its
        // partner too: it would run into the brackets of the marker.
        bool const opened = i && text[i - 1] == '[' && !(i >= 2 && text[i - 2] == '[');
        bool const bracketed = opened && end < text.size() && text[end] == ']'
            && !(end + 1 < text.size() && text[end + 1] == ']');
        std::size_t const behind = end + (bracketed ? 1 : 0);

        // "[Fireball] (Rank 3)", as a row's plain words write it: of the things of the name, the first one that
        // is listed under that label.
        if (std::size_t const close = text.compare(behind, 2, " (") == 0 ? text.find_first_of(")\n", behind)
                                                                         : std::string_view::npos;
            close != std::string_view::npos && text[close] == ')')
        {
            auto const labelled = names.find(name->first + std::string(text.substr(behind, close + 1 - behind)));
            std::string_view const first = labelled == names.end() ? std::string_view()
                : std::string_view(labelled->second).substr(0, labelled->second.find('|'));
            if (!first.empty() && HoldsTarget(name->second, first))
                link = std::string(first);
        }

        // A place's name in front of a capitalised word only begins a longer name: "Orgrimmar Grunt" is no
        // mention of the city.
        if (StartsWith(link, "loc:") && end + 2 < text.size() && text[end] == ' '
            && std::isupper(static_cast<unsigned char>(text[end + 1]))
            && std::islower(static_cast<unsigned char>(text[end + 2])))
        {
            out.append(text.substr(i, length));
            i = end;
            continue;
        }

        std::size_t next = behind;
        if (StartsWith(link, "loc:"))
        {
            // A place's name in front of a marker, with or without a bracket of its own behind it ("Tanaris
            // (Gadgetzan)"): the marker's place, under the name as it is written.
            std::size_t labelEnd = end;
            if (!bracketed && text.compare(end, 2, " (") == 0)
                if (std::size_t const close = text.find_first_of(")[\n", end); close != std::string_view::npos
                    && text[close] == ')')
                    labelEnd = close + 1;

            std::size_t past = PastBarePlace(text, labelEnd == end ? behind : labelEnd, spot);
            if (past == std::string_view::npos && labelEnd != end)
            {
                labelEnd = end;
                past = PastBarePlace(text, behind, spot);
            }

            if (past != std::string_view::npos)
            {
                link = std::string(spot) + ":";
                for (char const c : text.substr(i, std::min(labelEnd - i, MaxLabelBytes)))
                    if (c != ':' && c != '[' && c != ']' && c != '^' && c != '|')
                        link += c;

                next = past;
            }
        }

        if (opened && !out.empty() && out.back() == '[')
            out.pop_back();

        out += "[[" + link + "]]";
        i = next;
    }

    return out;
}

void CollectTargets(std::string_view text, TargetSet& targets)
{
    for (std::string_view const kind : ThingKinds)
        for (std::size_t at = text.find(kind); at != std::string_view::npos; at = text.find(kind, at + 1))
            if (std::size_t const length = at && IsWord(text[at - 1]) ? 0 : ThingIdLength(text, at))
                targets.emplace(text.substr(at, length));

    for (std::size_t at = text.find("[[loc:"); at != std::string_view::npos; at = text.find("[[loc:", at + 2))
    {
        std::size_t const close = MarkerEnd(text, at);
        PlaceMarker place;
        if (close != std::string_view::npos && ReadPlace(text.substr(at + 2, close - at - 2), place))
            targets.emplace(place.Spot);
    }
}

std::string GivenLinks(std::string_view text, TargetSet const& given)
{
    // An id written without brackets is turned into a link later, so it counts here too.
    std::string const marked = WrapBareIds(std::string(text));
    std::string out;
    for (std::size_t i = 0; i < marked.size();)
    {
        std::size_t const close = marked.compare(i, 2, "[[") == 0 ? MarkerEnd(marked, i) : std::string::npos;
        if (close == std::string::npos)
        {
            out += marked[i++];
            continue;
        }

        // As the link resolver reads it: any letter case, spaces around the parts.
        std::string_view const body = std::string_view(marked).substr(i + 2, close - i - 2);
        std::size_t const colon = std::min(body.find(':'), body.size());
        std::string const kind = Lowered(Trimmed(body.substr(0, colon)));
        std::string const written = kind + ":" + std::string(Trimmed(body.substr(std::min(colon + 1, body.size()))));
        PlaceMarker place;
        bool const isPlace = ReadPlace(written, place);
        std::string_view const target = isPlace ? place.Spot
                                                : std::string_view(written).substr(0, ThingIdLength(written, 0));
        if (target.empty() || given.count(target))
            out.append(marked, i, close + 2 - i);
        else if (!isPlace)
            out += kind + " " + std::string(target.substr(kind.size() + 1));
        else if (!place.Label.empty())
            out += place.Label;
        else
        {
            // "loc:440:51.0:29.3" is "51.0, 29.3": the zone in it may be the part that is wrong.
            std::size_t const y = target.rfind(':');
            std::size_t const x = target.rfind(':', y - 1);
            out += std::string(target.substr(x + 1, y - x - 1)) + ", " + std::string(target.substr(y + 1));
        }

        i = close + 2;
    }

    return out;
}

std::size_t OpenMarkerStart(std::string_view text)
{
    for (std::size_t at = text.find("[["); at != std::string_view::npos;)
    {
        std::size_t const close = MarkerEnd(text, at);
        if (close != std::string_view::npos)
        {
            at = text.find("[[", close + 2);
            continue;
        }

        // Not closed: it still may be, unless its line is over or it is longer than a marker can be.
        if (text.find('\n', at) == std::string_view::npos && text.size() - at <= MaxMarkerBytes)
            return at;

        at = text.find("[[", at + 2);
    }

    return !text.empty() && text.back() == '[' ? text.size() - 1 : text.size();
}

std::size_t SettledLength(std::string_view line, std::size_t words, std::vector<std::string> const& longNames)
{
    // A name with more words than are held back, begun at the end of the line: all that follows its beginning is
    // one word that is still being written, together with the word the name begins in.
    if (std::size_t const begun = UnfinishedNameStart(line, longNames); begun < line.size())
        return SettledLength(std::string(line.substr(0, begun)) + "x", words);

    // Where each word starts. A marker belongs to the word it stands in, the spaces inside it included, and so
    // does what stands in round brackets: "Icecrown Citadel (Putricide's Laboratory of Alchemical Horrors and
    // Fun) [[loc:...]]" is a place and its marker, however many words the bracket holds.
    std::vector<std::size_t> starts;
    bool finished = true; // the last word has a space behind it
    std::size_t open = 0; // round brackets that are open
    for (std::size_t at = 0; at < line.size();)
    {
        if ((line[at] == ' ' && !open) || line[at] == '\n')
        {
            finished = true;
            open = 0;
            ++at;
            continue;
        }

        if (finished)
            starts.push_back(at);

        finished = false;
        std::size_t const close = line.compare(at, 2, "[[") == 0 ? MarkerEnd(line, at) : std::string_view::npos;
        if (close == std::string_view::npos && line[at] == '(')
            ++open;
        else if (close == std::string_view::npos && line[at] == ')' && open)
            --open;

        at = close == std::string_view::npos ? at + 1 : close + 2;
    }

    // The word still being written is held with the finished ones in front of it.
    std::size_t const held = words + (finished ? 0 : 1);
    return starts.size() > held ? starts[starts.size() - held] : 0;
}

std::size_t UnfinishedNameStart(std::string_view line, std::vector<std::string> const& names)
{
    std::size_t start = line.size();
    for (std::string const& name : names)
        for (std::size_t length = std::min(line.size(), name.empty() ? 0 : name.size() - 1); length; --length)
        {
            // The longest beginning of the name that the line ends in. What stands in front of it is not asked:
            // in the line with its links made a word may stand there that was a marker when the name was matched.
            std::size_t const at = line.size() - length;
            if (line.compare(at, length, name, 0, length) != 0)
                continue;

            start = std::min(start, at);
            break;
        }

    return start;
}

std::string LineTidier::Apply(std::string_view text)
{
    std::string out;
    for (std::size_t start = 0; start < text.size();)
    {
        std::size_t const end = std::min(text.find('\n', start), text.size());
        std::string_view line = text.substr(start, end - start);
        start = end + 1;

        std::string_view trimmed = Trimmed(line);
        if (trimmed.empty())
        {
            if (++_blank <= 1 && _started)
                out += '\n';

            continue;
        }

        // "- [[item:1]] ..." and "* [[item:1]] ..." are entries with a bullet nobody asked for.
        if (trimmed.size() > 2 && (trimmed[0] == '-' || trimmed[0] == '*') && trimmed[1] == ' '
            && StartsWith(Trimmed(trimmed.substr(2)), "[["))
            line = trimmed = Trimmed(trimmed.substr(2));

        // An entry is a line that starts with a link followed by nothing, by " - " or by another
        // marker (a row). A sentence that merely begins with a link ("[[item:5]] is the best of
        // these.") is not one.
        std::string_view const subject = trimmed;
        std::size_t const close = StartsWith(subject, "[[") ? MarkerEnd(subject, 0) : std::string_view::npos;
        std::string_view const after = close == std::string_view::npos ? std::string_view()
                                                                      : BehindTip(subject.substr(close + 2));
        if (close != std::string_view::npos && (after.empty() || after.front() == '-' || StartsWith(after, "[[")))
        {
            // An entry is known by its first link. A place link in front says where, not what: several
            // things at one vendor's spot (the items of one quartermaster) start with the same one, and
            // all but the first were dropped as "listed twice". Such a row is known by its whole line.
            std::string key(StartsWith(subject, "[[loc:") ? subject : subject.substr(0, close + 2));
            if (std::find(_seen.begin(), _seen.end(), key) != _seen.end())
                continue;

            _seen.push_back(std::move(key));
            if (++_entries > _max)
            {
                ++_dropped;
                continue;
            }
        }

        // The same sentence twice in a row is said once.
        if (std::string_view(_lastLine) == trimmed)
            continue;

        // The closing sentence stands apart from the entries by one blank line, whether or not the
        // model wrote one: the panel draws that as a small gap.
        bool const row = trimmed.find("  [[") != std::string_view::npos
            || (StartsWith(trimmed, "[[") && MarkerEnd(trimmed, 0) + 2 == trimmed.size());
        if (!row && _lastRow && _blank == 0)
            out += '\n';

        _lastRow = row;
        _lastLine = std::string(trimmed);
        _blank = 0;
        _started = true;
        out.append(line);
        out += '\n';
    }

    return out;
}

std::string LineTidier::Finish(std::size_t more)
{
    std::size_t const dropped = _dropped + more;
    _dropped = 0;
    return dropped ? "(" + std::to_string(dropped) + " more not shown)\n" : std::string();
}

namespace
{
// The numbers a text states, a thousands comma left out ("21,660" is 21660). A patch number ("3.3.5a") is none.
std::vector<std::string> StatedNumbers(std::string_view text)
{
    std::vector<std::string> numbers;
    for (std::size_t i = 0; i < text.size();)
    {
        if (!IsDigit(text[i]))
        {
            ++i;
            continue;
        }

        std::string number;
        std::size_t points = 0;
        bool const inWord = i && IsWord(text[i - 1]);
        for (; i < text.size(); ++i)
        {
            bool const digitNext = i + 1 < text.size() && IsDigit(text[i + 1]);
            if (IsDigit(text[i]))
                number += text[i];
            else if (text[i] == '.' && digitNext)
            {
                number += '.';
                ++points;
            }
            else if (text[i] != ',' || i + 3 >= text.size() || !digitNext || !IsDigit(text[i + 2])
                || !IsDigit(text[i + 3]) || (i + 4 < text.size() && IsDigit(text[i + 4])))
                break;
        }

        if (!inWord && points < 2)
            numbers.push_back(std::move(number));
    }

    return numbers;
}

// The names a text writes: runs of words that begin with a capital. The first word of a sentence has its capital
// anyway and says nothing; what follows it in the run does.
std::vector<std::string> WrittenNames(std::string_view text)
{
    constexpr std::size_t MinNameBytes = 4;
    auto const inWord = [&text](std::size_t at)
    {
        return at < text.size() && (IsWord(text[at]) || text[at] == '\'' || text[at] == '-');
    };
    auto const capital = [&text](std::size_t at)
    {
        return at < text.size() && std::isupper(static_cast<unsigned char>(text[at]));
    };

    std::vector<std::string> names;
    for (std::size_t i = 0; i < text.size();)
    {
        if (!inWord(i))
        {
            ++i;
            continue;
        }

        std::size_t end = i;
        while (inWord(end))
            ++end;

        if (!capital(i))
        {
            i = end;
            continue;
        }

        // The mark of a list entry ("- Ask ...") and an opening quote or bracket stand in front of a sentence.
        std::size_t const before = i ? text.find_last_not_of(" -*\"(", i - 1) : std::string_view::npos;
        bool const opens = before == std::string_view::npos
            || std::string_view(".!?\n").find(text[before]) != std::string_view::npos;
        std::size_t const start = opens ? end + 1 : i;
        while (end < text.size() && text[end] == ' ' && capital(end + 1))
            for (++end; inWord(end);)
                ++end;

        i = end;
        if (start >= end)
            continue;

        std::string name(text.substr(start, end - start));
        if (name.size() > 2 && name.compare(name.size() - 2, 2, "'s") == 0)
            name.resize(name.size() - 2);

        // One letter and an apostrophe is no name of its own ("I'll").
        if (name.size() >= MinNameBytes && (name[1] != '\'' || name.find(' ') != std::string::npos))
            names.push_back(std::move(name));
    }

    return names;
}
}

bool FromMemory(std::string_view answer, std::string_view given, std::string_view question)
{
    if (answer.find("[[") != std::string_view::npos)
        return false;

    std::vector<std::string> const held = StatedNumbers(given);
    std::vector<std::string> const asked = StatedNumbers(question);
    bool own = false;
    for (std::string const& number : StatedNumbers(answer))
    {
        if (std::find(asked.begin(), asked.end(), number) != asked.end())
            continue;

        if (std::find(held.begin(), held.end(), number) != held.end())
            return false;

        own = true;
    }

    std::string const known = Lowered(std::string(given) + "\n" + std::string(question));
    for (std::string const& name : WrittenNames(answer))
        own = own || known.find(Lowered(name)) == std::string::npos;

    return own;
}

namespace
{
// A name as a question writes it: as it is, in the plural that is no "s" more ("Dire Wolves", "Harpies", "Sea
// Witches", "Watchmen"), and without the comma it holds ("Waste Not Want Not").
std::vector<std::string> NameForms(std::string const& name)
{
    std::vector<std::string> forms = { name };
    auto const ending = [&name, &forms](std::size_t off, char const* on)
        { forms.push_back(name.substr(0, name.size() - off) + on); };
    if (name.ends_with("man"))
        ending(2, "en");
    else if (name.ends_with("f"))
        ending(1, "ves");
    else if (name.ends_with("y"))
        ending(1, "ies");
    else if (name.ends_with("s") || name.ends_with("x") || name.ends_with("ch") || name.ends_with("sh"))
        ending(0, "es");

    if (name.find(',') != std::string::npos)
    {
        forms.push_back(name);
        std::erase(forms.back(), ',');
    }

    return forms;
}

// Whether a text names a thing, in words of its own.
bool HoldsName(std::string_view text, std::string const& name)
{
    if (name.empty())
        return false;

    std::vector<std::string> const forms = NameForms(name);
    for (std::size_t at = 0; at < text.size(); ++at)
    {
        if (at && IsWord(text[at - 1]))
            continue;

        // Not a part of a longer name, at either end.
        for (std::string const& form : forms)
        {
            std::size_t const length = NameLengthAt(text, at, form, true);
            std::size_t const next = at + length + 1;
            if (length && !IsTailOfLongerName(text, at) && !(next < text.size() && text[next - 1] == ' '
                    && std::isupper(static_cast<unsigned char>(text[next]))))
                return true;
        }
    }

    return false;
}
}

std::string TipWords(std::string_view text)
{
    if (text.starts_with('(') && text.ends_with(')'))
        text = text.substr(1, text.size() - 2);

    return " (tooltip: " + std::string(text) + ")";
}

std::string DeltaProblem(std::string_view piece)
{
    if (piece.size() > DeltaBudget)
        return "is too long";

    // The text between the links, each link as one sign.
    std::string plain;
    for (std::size_t at = 0; at < piece.size(); ++at)
    {
        if (piece[at] != '\\')
        {
            plain += piece[at];
            continue;
        }

        char const code = at + 1 < piece.size() ? piece[at + 1] : '\0';
        if (code == 'L')
        {
            std::size_t const end = piece.find("\\E", at + 2);
            if (end == std::string_view::npos
                || piece.substr(at + 2, end - at - 2).find("\\L") != std::string_view::npos)
                return "ends inside a link";

            at = end;
        }
        else if (code != 'n' && code != '\\')
            return "holds half an escape";

        plain += '|';
        ++at;
    }

    return plain.find("[[") != std::string::npos || plain.find(":>") != std::string::npos ? "shows a marker as text"
                                                                                          : std::string();
}

namespace
{
// An answer on its way to the addon: whatever the bits it arrives in, every message holds whole links only, and all
// of them together read the same.
void DeltaSelfTests(std::function<void(bool holds, char const* what)> const& expect)
{
    // Tokens as long as ResolveLink makes them (names of up to 80 bytes and more fields behind).
    auto const resolve = [](std::string_view marker)
    {
        return marker.find(':') == std::string_view::npos ? std::string()
            : "\\L" + std::string(marker) + "^" + std::string(marker.size() % 3 * 70 + 20, 'x') + "\\E";
    };
    auto const sent = [&](std::string const& answer, std::size_t bytes, bool& whole)
    {
        std::string outbox;
        std::string all;
        for (std::size_t at = 0; at < answer.size() || !outbox.empty(); at += bytes)
        {
            outbox += at < answer.size() ? answer.substr(at, bytes) : std::string();
            std::size_t offset = 0;
            for (std::string const& piece : DeltaPieces(outbox, offset, 4, at + bytes >= answer.size(), resolve))
            {
                whole = whole && DeltaProblem(piece).empty();
                all += piece;
            }

            outbox.erase(0, offset);
            if (!offset && at + bytes >= answer.size())
                break; // nothing taken of the last of it: a fault, not a loop
        }

        return all;
    };

    // A line with every kind of link, and the last step of a way: it ends on a waypoint with no link in front of it.
    std::string const answer = "The way is long \xE2\x80\x94 C:\\ and [a] list:\n"
        "- [[npc:7564]] [[loc:440:51.8:28.7:>193 yd SW;Gadgetzan]]sells [[item:4470]] for [[money:1250]], "
        "[[dim:a few at a time]]; [[quest:2605]] asks for it, [[object:142117]] holds it, [[spell:2550]] makes it, "
        "[[dungeon:24]] drops it, [[member:Anna]] has it, at [[loc:440:51.0:29.3:Gadgetzan]].\n"
        "- [[warn:not discovered]]: then on foot to[[loc:440:51.0:29.3:>2706 yd S;Gadgetzan]]";
    bool whole = true;
    std::string const once = sent(answer, answer.size(), whole);
    expect(whole && once.size() > 5 * DeltaBudget && once.find("S;Gadgetzan^") != std::string::npos
        && once.ends_with("x\\E"),
        "every message of an answer holds whole links, the waypoint it ends on included");

    bool same = true;
    for (std::size_t bytes = 1; bytes < 90; ++bytes)
        same = same && sent(answer, bytes, whole) == once;

    expect(whole && same, "an answer that arrives in bits goes out in whole links too, and reads the same");
    expect(!DeltaProblem("to \\Lp440^51.0^29.3^Tanaris^>2706 yd S;Gad").empty() && !DeltaProblem("a\\").empty()
        && !DeltaProblem("\\Lpa\\Li1^2^b\\E").empty() && !DeltaProblem("[[loc:440:51.0:29.3").empty()
        && !DeltaProblem(std::string(DeltaBudget + 1, 'a')).empty() && DeltaProblem("a\\n\\Li1^2^b\\E [c]").empty(),
        "a cut link, half an escape, a marker as text and a text too long for a message are faults");
}
}

std::vector<std::string> RunSelfTests(std::size_t& passed)
{
    std::vector<std::string> failures;
    passed = 0;
    auto const expect = [&](bool holds, char const* what)
    {
        if (holds)
            ++passed;
        else
            failures.emplace_back(what);
    };

    std::string_view const shown = "Gear: item:1234 Staff. npc:77 Bob at [[loc:12:40.5:60.1]]. quest:9 Done.";
    expect(UnbackedMarkers("Take [[item:1234]] to [[npc:77]].", shown).empty(), "shown ids are backed");
    expect(UnbackedMarkers("Take [[item:123]].", shown).size() == 1, "a prefix of a shown id is not backed");
    expect(UnbackedMarkers("Take [[item:12345]].", shown).size() == 1, "a longer id is not backed");
    expect(UnbackedMarkers("[[item:5]] and [[item:5]]", shown).size() == 1, "a made-up id is reported once");
    expect(UnbackedMarkers("Go to [[loc:12:40.5:60.1]].", shown).empty(), "a copied location is backed");
    expect(UnbackedMarkers("Go to [[loc:12:41.0:60.1]].", shown).size() == 1, "a changed location is not backed");
    expect(UnbackedMarkers("Ask [[member:Anna]] or [[dungeon:Zul'Farrak]].", shown).empty(),
        "names and members are not ids");
    expect(UnbackedMarkers("Broken [[item:12", shown).empty(), "an unfinished marker is ignored");
    expect(UnbackedMarkers("[[quest:9]]", shown).empty(), "an id at the end of a sentence is backed");
    expect(UnbackedAnswerProblem("You are level 40.", shown).empty(), "a plain answer passes");
    expect(!UnbackedAnswerProblem("Buy [[item:999]].", shown).empty(), "a made-up link fails");
    // Reasoning is stripped at the start only, also when the tags arrive in pieces.
    auto const filtered = [](std::initializer_list<std::string_view> pieces)
    {
        ReasoningFilter filter;
        std::string out;
        for (std::string_view const piece : pieces)
            out += filter.Feed(piece);

        return out + filter.Finish();
    };

    expect(filtered({ "Hello there." }) == "Hello there.", "plain text passes the reasoning filter");
    expect(filtered({ "<think>hmm</think>Answer." }) == "Answer.", "a think block is removed");
    expect(filtered({ "\n<thi", "nk>a<b ", "c</thi", "nk>\n\nAns", "wer." }) == "\n\nAnswer.",
        "a think block split over pieces is removed");
    expect(filtered({ "<think>a</think><think>b</think>Yes" }) == "Yes", "repeated think blocks are removed");
    expect(filtered({ "</think>Yes" }) == "Yes", "a stray closing tag is removed");
    expect(filtered({ "<think>never ends" }).empty(), "reasoning that never ends leaves no answer");
    expect(filtered({ "Use <think> literally." }) == "Use <think> literally.", "a tag inside the answer stays");
    expect(filtered({ "<thin" }) == "<thin", "a half tag at the end is text");
    expect(filtered({ "<b>bold</b>" }) == "<b>bold</b>", "another tag is text");

    expect(IsTransientStatus(0) && IsTransientStatus(429) && IsTransientStatus(503), "transient statuses");
    expect(!IsTransientStatus(400) && !IsTransientStatus(401) && !IsTransientStatus(404), "permanent statuses");

    expect(RejectedParameter(R"({"error":{"message":"Unsupported parameter: 'max_tokens' is not supported with "
        R"(this model. Use 'max_completion_tokens' instead.","param":"max_tokens"}})") == "max_tokens",
        "a structured rejection names the field");
    expect(RejectedParameter("Unsupported value: 'temperature' does not support 0.5 with this model")
        == "temperature", "a rejected temperature is recognised in text");
    expect(RejectedParameter("Extra inputs are not permitted: stream_options") == "stream_options",
        "a rejected stream_options is recognised");
    expect(RejectedParameter("Unknown field: reasoning_effort") == "reasoning_effort",
        "a rejected reasoning_effort is recognised");
    expect(RejectedParameter(R"({"error":{"message":"Incorrect API key provided","param":null}})").empty(),
        "an authentication error rejects no field");
    expect(RejectedParameter("max_tokens is too large: 9000 exceeds the limit").empty(),
        "a value that is merely too large is not an unsupported field");

    // The messages an answer is sent in (AICompanionProtocol.h).
    DeltaSelfTests(expect);

    // Priming the model server's prompt cache: what is sent, and when.
    {
        nlohmann::json const question = nlohmann::json::parse(R"({"model":"m","stream":true,"max_tokens":700,)"
            R"("temperature":0.5,"reasoning_effort":"low","tool_choice":"required",)"
            R"("tools":[{"type":"function","function":{"name":"find"}}],"messages":[)"
            R"({"role":"system","content":"rules"},{"role":"user","content":"earlier"},)"
            R"({"role":"assistant","content":"answer"},{"role":"user","content":"state and question"}]})");
        nlohmann::json const primer = PrimerRequest(question);
        bool same = primer.size() + 1 == question.size() && !primer.contains("tool_choice");
        for (auto const& [name, value] : primer.items())
            same = same && (name == "messages" || name == "max_tokens" || value.dump() == question[name].dump());

        // The messages as they are sent: the same bytes up to where the text of the first user turn begins.
        std::string const sent = primer["messages"].dump();
        std::size_t const start = sent.find("\".\"");
        expect(same && primer["max_tokens"] == 1 && primer["messages"].size() == 2 && start != std::string::npos
            && sent.substr(0, start + 1) == question["messages"].dump().substr(0, start + 1),
            "the primer is the start of the question's own request, byte for byte");

        using std::chrono::seconds;
        PrimerGate::Time const at{ seconds(1000) };
        PrimerGate gate;
        expect(!gate.Due(false, seconds(2)), "no primer in idle time before anything was asked");
        expect(gate.Begin(at) == seconds(0) && !gate.Claim(false, false) && !gate.Due(false, seconds(2)),
            "no primer while a question is answered");
        gate.End(at + seconds(5), false);
        expect(gate.Due(false, seconds(2)) == at + seconds(7), "the primer is due a while after the answer");
        expect(!gate.Due(true, seconds(2)) && !gate.Due(false, seconds(0)),
            "no primer while a question is queued, and none when it is switched off");
        gate.SendIdle();
        expect(gate.Sending() && !gate.Due(false, seconds(2)) && !gate.Claim(true, true),
            "one primer at a time: a question that comes meanwhile sends none of its own");

        PrimerGate idle;
        idle.Begin(at);
        idle.Claim(false, false);
        idle.End(at, false);
        idle.SendIdle();
        idle.Sent(true);
        expect(!idle.Sending() && !idle.Due(false, seconds(2)), "a primer is not repeated while nothing is asked");
        expect(idle.Begin(at + seconds(60)) == seconds(60) && !idle.Claim(true, true),
            "a question behind a primer of its start sends none, however long after it");
        idle.Begin(at + seconds(61));
        idle.End(at + seconds(62), false);
        expect(!idle.Due(false, seconds(2)), "another question is still being answered");
        idle.End(at + seconds(70), false);
        expect(idle.Due(false, seconds(2)) == at + seconds(72), "the time runs from the end of the last question");
        idle.Begin(at + seconds(71));
        idle.End(at + seconds(71), false);
        expect(idle.Due(false, seconds(2)) == at + seconds(73), "a question dropped unasked leaves the primer due");

        PrimerGate own;
        own.Begin(at);
        expect(own.Claim(true, false) && own.Sending(), "a question sends its own primer when asked to");
        own.Begin(at);
        expect(!own.Claim(true, true), "a second question does not while the first one's runs");
        own.Sent(true);
        own.Begin(at);
        expect(own.Claim(true, true), "a later question primes again once others have asked");
        own.Sent(true);
        own.End(at, false);
        own.End(at, false);
        own.End(at, true);
        expect(!own.Due(false, seconds(2)), "no primer after the model server failed a question");
        own.Begin(at);
        expect(!own.Claim(true, true), "nor one of the next question's own, which would wait for it");
        own.End(at, false);
        own.Begin(at);
        expect(own.Claim(true, true), "it primes again once a question was answered");

        PrimerGate failed;
        failed.Begin(at);
        failed.Claim(false, false);
        failed.End(at, false);
        failed.SendIdle();
        failed.Sent(false);
        failed.Begin(at);
        expect(failed.Claim(true, true), "a primer that failed primed nothing");
    }

    // The filler that keeps the model server's cache within reach (AICompanion.CacheBlockTokens).
    {
        std::string const lines = "Experience: 240 of 28900 (28660 to go to level 26); rested bonus 21675 experience\n"
            "Hearthstone: none carried; no item or spell of the character takes it to its inn\n"
            "Map: Kalimdor (open world)\nLocation: Orgrimmar at 49.3, 70.2 (this is where the player is right now)\n"
            "Server time: 12:58, Thursday\n";
        std::string const inn = "\nQuestion: where is the nearest inn";
        std::string const herbs = "\nQuestion: which herbs can i pick around here with my skill of 125, and where";
        // One quarter of a token a byte: 24,900 tokens in front of the filler.
        PromptShape const next{ 1, 99600, lines + herbs, 0, 0 };
        auto const counted = [&](std::string const& rest, std::size_t filler, uint32_t tokens)
        {
            return PromptShape{ 1, 99600, rest, filler, tokens };
        };
        // As many tokens as `rest` has, by the same rate.
        auto const behind = [](std::string const& rest) { return static_cast<uint32_t>(rest.size() / 4); };

        expect(!FillerTokens(PromptShape{}, next, 256), "no filler before the model server has counted anything");
        expect(!FillerTokens(counted(lines + inn, 0, 25000), next, 0), "no filler when it is switched off");

        // Whatever the length of the unchanging part, after one filler at most the next questions find the block, also
        // when experience, place and time have changed, and it is not touched again.
        std::string moved = lines;
        moved.replace(moved.find("240"), 3, "975");
        bool reached = true;
        bool kept = true;
        std::size_t placed = 0;
        for (uint32_t front = 24900; front < 24900 + 256; ++front)
        {
            // The rate is that of the whole request, so the text grows with the count.
            PromptShape first{ 1, front * 4u, lines + inn, 0, front + behind(lines + inn) };
            PromptShape const second{ 1, front * 4u, lines + herbs, 0, 0 };
            std::size_t const filler = FillerTokens(first, second, 256);
            uint32_t const settled = front + static_cast<uint32_t>(filler);
            placed += filler > 0;
            kept = kept && filler < 256;
            // Without a filler the question behind it shares the block up to its own words; with one, up to the lines.
            uint32_t const block = (settled + behind(lines + inn) - 5) / 256 * 256;
            reached = reached && block <= (filler ? settled : settled + behind(lines) + 3);

            PromptShape const again{ 1, front * 4u, lines + herbs, filler, settled + behind(lines + herbs) };
            for (std::string const& rest : { lines + inn, moved + inn, moved + herbs })
                kept = kept && (!filler || FillerTokens(again, { 1, front * 4u, rest, 0, 0 }, 256) == filler);
        }
        expect(placed > 0 && placed < 128, "only a request whose last block ends in the question gets a filler");
        expect(reached, "with the filler the last whole block ends in front of what changes");
        expect(kept, "a filler is shorter than a block and stays while the state in front of it stays");

        // A block ends at 25,088, nine tokens before the end of this request.
        PromptShape const crossing = counted(lines + inn, 0, 25088 + 9);
        std::size_t const filler = FillerTokens(crossing, next, 256);
        expect(filler > 0, "a block that ends in the question's words calls for a filler");
        PromptShape longer = next;
        longer.Start = 2;
        longer.StartBytes += 40;
        PromptShape const settled = counted(lines + inn, filler, crossing.Tokens + static_cast<uint32_t>(filler));
        expect(FillerTokens(settled, longer, 256) == filler, "a small change of the state leaves the filler alone");
        longer.StartBytes += 4 * 150;
        std::size_t const other = FillerTokens(settled, longer, 256);
        expect(other != filler && other < 256, "a state that grew by more than the room there is gets another one");

        std::string const line = FillerLine(3);
        expect(FillerLine(0).empty() && line == "= = =\n", "the filler is a line of marks, one for each token");
    }

    // The messages of a question behind its conversation, in both shapes (AICompanion.HistoryInQuestion).
    {
        QuestionParts asked;
        asked.Rules = "rules";
        std::string const settled = "Name: Thog\nLevel: 26\n";
        std::string const place = "Experience: 240 of 28900\nLocation: Orgrimmar at 49.3, 70.2\n";
        std::string const clock = "Server time: 12:58, Thursday\n";
        asked.State = settled + place + clock;
        asked.Settled = settled.size();
        asked.Clock = asked.Settled + place.size();
        asked.Question = "where is the nearest inn";
        auto const roles = [](nlohmann::json const& messages)
        {
            std::string out;
            for (auto const& message : messages)
                out += message["role"].get<std::string>() + " ";

            return out;
        };
        auto const last = [](nlohmann::json const& messages) { return messages.back()["content"].get<std::string>(); };

        std::string const intro = "Character state right now (fresh with this message; it replaces whatever earlier "
            "messages said about the character, group, gear, quests or location):\n";
        std::size_t front = 0;
        nlohmann::json const alone = QuestionMessages(asked, true, &front);
        expect(alone == QuestionMessages(asked, false) && roles(alone) == "system user "
            && last(alone) == intro + asked.State + "\nQuestion: where is the nearest inn"
            && front == intro.size() + settled.size(), "a question without a conversation has one shape");

        asked.Earlier = { { "where is the nearest inn", "[[npc:6929]] is the innkeeper in Orgrimmar.",
                              "nearby {\"service\":\"innkeeper\"}", 2 },
                          { "who sells arrows", "[[npc:3313]] sells them.", "", 3 } };
        asked.About = "The latest answer that linked something was about npc:3313 Trak'gen.";
        asked.Question = "show all";
        nlohmann::json const apart = QuestionMessages(asked, false);
        expect(roles(apart) == "system user assistant user assistant user "
            && apart[1]["content"] == asked.Earlier[0].Question && apart[4]["content"] == asked.Earlier[1].Answer
            && last(apart) == intro + asked.State + "\n" + asked.About + "\n\nQuestion: show all",
            "the earlier turns as messages of their own, in front of the state");
        asked.Earlier[1].Lookups = "find {\"kind\":\"vendors\"}";
        expect(last(QuestionMessages(asked, false)) == intro + asked.State
            + "\nThe lookups behind your previous answer: find {\"kind\":\"vendors\"}\nA question that only continues "
              "it (\"show all\", \"more\", \"the rest\", \"and for horde?\", \"which is closest\") is about those: "
              "call the same lookup again, with \"all\": true for the whole list where it has that argument, or with "
              "the one thing changed.\n\n" + asked.About + "\n\nQuestion: show all",
            "the lookups behind the last answer stand next to the question");

        nlohmann::json within = QuestionMessages(asked, true, &front);
        std::string const text = last(within);
        expect(roles(within) == roles(alone)
            && PrimerRequest({ { "messages", within } }) == PrimerRequest({ { "messages", alone } }),
            "inside a conversation the messages are those of a question alone");
        nlohmann::json plain = alone;
        for (nlohmann::json* const messages : { &within, &plain })
            messages->insert(messages->end(), { { { "role", "assistant" }, { "content", "" } },
                                                { { "role", "tool" }, { "content", "found" } } });

        expect(roles(within) == roles(plain) && roles(within) == "system user assistant tool ",
            "and so are those of the call behind a lookup");

        // Everything of the conversation is in it, in its order, and the question last.
        std::size_t at = 0;
        bool ordered = true;
        for (std::string const& part : { intro + settled + FillerLine(2) + place + "\nEarlier in this conversation",
                "The player asked: " + asked.Earlier[0].Question + "\nYou answered: " + asked.Earlier[0].Answer + "\n",
                asked.Earlier[0].Lookups + "\n" + FillerLine(3) + "The player asked: " + asked.Earlier[1].Question,
                asked.Earlier[1].Answer, asked.Earlier[1].Lookups + "\n",
                "That was the earlier part. Now:\n" + clock, asked.About + "\n",
                std::string("\nThe question to answer now: show all") })
        {
            at = text.find(part, at);
            ordered = ordered && at != std::string::npos;
        }

        expect(ordered && text.ends_with("now: show all") && text.find(clock) == text.rfind(clock),
            "the state, the earlier turns, the time and the question, each once");
        expect(UnbackedMarkers("[[npc:6929]] [[npc:3313]]", text).empty(), "what the answers linked is found in it");

        // Turn by turn: the next request starts with all of this one up to its filler, and the last whole block of this
        // one ends in there, wherever in a block the count stands. The later questions of a conversation go by it.
        bool grows = true;
        bool reached = true;
        for (uint32_t rules = 24000; rules < 24000 + 256; ++rules)
        {
            QuestionParts talk = asked;
            talk.Earlier.clear();
            PromptShape before;
            for (std::size_t turn = 0; turn < 4; ++turn)
            {
                talk.State.replace(talk.Clock + 13, 5, "13:0" + std::to_string(turn));
                std::string const whole = last(QuestionMessages(talk, true, &front));
                PromptShape next{ 1, front, whole.substr(front), 0, 0, whole.substr(0, front), turn > 0 };
                if (turn)
                {
                    std::string const kept = before.Front + FillerLine(before.Filler);
                    grows = grows && next.Front.compare(0, kept.size(), kept) == 0;
                    next.Filler = TurnFiller(before, next, 256);
                }

                // The five marks behind the question that the count holds as well.
                uint32_t const end = rules + static_cast<uint32_t>(RoughTokens(next.Front) + next.Filler);
                next.Tokens = end + static_cast<uint32_t>(RoughTokens(next.Rest)) + 5;
                reached = reached && (!turn || ((next.Tokens - 5) / 256 * 256 <= end && next.Filler < 256));
                before = next;
                talk.Earlier.push_back({ "who sells arrows", "[[npc:3313]] sells them.", "find {}", next.Filler });
            }
        }

        expect(grows, "a turn is added behind what the request before it began with");
        expect(reached, "with the filler of its turn a request keeps its last whole block in front of what changes");
        PromptShape const counted{ 1, 0, "short", 0, 24000, "front", false };
        PromptShape const wordy{ 1, 0, std::string(2000, 'a'), 0, 0, "front and a turn", true };
        expect(!TurnFiller(PromptShape{}, wordy, 256) && !TurnFiller(counted, wordy, 0)
            && !TurnFiller(counted, wordy, 256), "no filler without a count, when it is off, or where none can help");
    }

    nlohmann::json const schema = nlohmann::json::parse(R"({"type":"object","properties":{)"
        R"("zone":{"type":"string"},"level":{"type":"integer"},"all":{"type":"boolean"},)"
        R"("kind":{"type":"string","enum":["herbs","ore"]}},"required":["zone"]})");
    auto const problem = [&schema](char const* arguments)
    {
        return ArgumentProblem(schema, nlohmann::json::parse(arguments, nullptr, false));
    };

    expect(problem(R"({"zone":"Elwynn Forest","level":20,"all":true,"kind":"ore"})").empty(), "good arguments pass");
    expect(problem(R"({"zone":"Elwynn Forest","level":"20","kind":"Ore","all":"true"})").empty(),
        "numbers as text and other letter case pass");
    expect(problem(R"({"zone":"Elwynn Forest","kind":"","level":null})").empty(), "empty values count as left out");
    expect(!problem(R"({"zone":"Elwynn Forest","area":"x"})").empty(), "an undeclared argument is refused");
    expect(!problem(R"({"zone":"Elwynn Forest","kind":"gems"})").empty(), "a value outside the list is refused");
    expect(!problem(R"({"zone":"Elwynn Forest","level":"many"})").empty(), "text for a number is refused");
    expect(!problem(R"({"level":20})").empty() && !problem(R"({"zone":""})").empty(),
        "a missing required argument is refused");
    expect(!problem("[1]").empty() && !problem("{broken").empty(), "arguments that are no object are refused");

    expect(ToolSchemaProblems(nlohmann::json::parse(R"([{"type":"function","function":{"name":"a",)"
        R"("description":"d","parameters":{"type":"object","properties":{"x":{"type":"string"}},)"
        R"("required":["x"]}}}])")).empty(), "a sound tool definition passes");
    expect(!ToolSchemaProblems(nlohmann::json::parse(R"([{"type":"function","function":{"name":"a",)"
        R"("description":"d","parameters":{"type":"object","properties":{},"required":["x"]}}}])")).empty(),
        "a required argument that is not declared is reported");
    // Rows and handles.
    RowBook book;
    expect(book.Add("[[npc:1]] - 80 yd N") == " || handle R1", "the first row gets handle R1");
    book.Add("[[item:2]] - upgrade");
    book.Add("[[quest:3]] - [[npc:9]] - 12 yd S");
    book.Add("plain text row");
    expect(ExpandRows("Two vendors.\nR1\nR2: best\nDone.", book)
        == "Two vendors.\n[[npc:1]] - 80 yd N\n[[item:2]] - upgrade  [[dim:best]]\nDone.",
        "handles become rows, and the model's note stays behind its row");
    expect(ExpandRows("R2: needs a group of five players or more people", book)
        == "[[item:2]] - upgrade  [[dim:needs a group of five players]]", "a note that adds something is kept, short");
    expect(ExpandRows("- R1\n1. R2\n**R3**\n[[R4]]\nR1.", book)
        == "[[npc:1]] - 80 yd N\n[[item:2]] - upgrade\n[[quest:3]] - [[npc:9]] - 12 yd S\nplain text row\n",
        "decorated handles become rows, and a row listed a second time is not shown again");
    expect(ExpandRows("R1, R2", book) == "[[npc:1]] - 80 yd N\n[[item:2]] - upgrade",
        "two handles on a line become two rows");
    expect(ExpandRows("R1 and R2: both fine", book)
        == "[[npc:1]] - 80 yd N\n[[item:2]] - upgrade  [[dim:both fine]]", "handles joined by 'and' keep the note");
    expect(ExpandRows("R1: better than R2", book) == "[[npc:1]] - 80 yd N  better than [[item:2]]",
        "a handle inside a note becomes a link");
    expect(ExpandRows("R2: already on quest:1446", book) == "[[item:2]] - upgrade  already on [[quest:1446]]",
        "an id in a note becomes a link");
    expect(RepeatsRow("You cannot use [[item:7]].", "You [[bad:cannot use]] [[item:7]].")
        && !RepeatsRow("It costs 12000 honor at [[npc:9]].", "You [[bad:cannot use]] [[item:7]].")
        && !RepeatsRow("Your class cannot wear cloth sets of others.", "You [[bad:cannot use]] [[item:7]]."),
        "a sentence repeats a row only when all its links and numbers are in the row");
    {
        std::vector<std::uint32_t> const asked = NameSlices("health potion");
        float const healing = SliceScore(NameSlices("Healing Potion"), asked);
        float const minor = SliceScore(NameSlices("Minor Healing Potion"), asked);
        expect(healing > 0.7f && healing - minor >= 0.1f && minor > SliceScore(NameSlices("Mana Potion"), asked)
            && SliceScore(NameSlices("Sha'tar"), NameSlices("shatar")) == 1.0f
            && SliceScore(NameSlices("Copper Bar"), asked) < 0.25f,
            "a name is close by the three-letter slices it shares with what was asked");
    }
    expect(NamesTwice("[[npc:1]] is [[npc:1]], 41 yards west.")
        && NamesTwice("[[loc:1:2.0:3.0:Stormwind]] or [[loc:1:2.0:3.0:>5 yd N;Stormwind]]")
        && !NamesTwice("[[item:1]] and [[item:12]] fit; [[good:fine]], [[good:fine]].")
        && !NamesTwice("[[dungeon:10]] is the normal version, [[dungeon:11]] the heroic."),
        "a sentence that links one thing twice is told from one that links two things");
    expect(TrimRepeats("[[dungeon:225]] needs no key, but at level 26 you are far below its level 66 minimum entry.",
               "Level 26 is 40 below the level 66 that [[dungeon:225]] asks for.") == "[[dungeon:225]] needs no key."
        && TrimRepeats("It is a 40-player raid.", "Level 40 is below [[dungeon:1]].") == "It is a 40-player raid."
        && TrimRepeats("You are level 26 and 40 below 66.", "Level 26 is 40 below the level 66.").empty()
        && TrimRepeats("Not running now. Its items (masks, sweets, level 80 necklaces) come in 42 days, for 14 days.",
               "Not running: it starts in 42 days and lasts 14 days.")
            == "Not running now. Its items (masks, sweets, level 80 necklaces) come in 42 days, for 14 days.",
        "a part of a sentence that restates two numbers of a verdict row goes, the rest stays");
    {
        RowBook twice;
        twice.Add("[[item:5]] (back cloth).");
        twice.Add("[[item:5]] is dropped by [[npc:9]].");
        twice.Add("[[npc:7]] takes the quest.");
        expect(NamedMoreThanWritten("R1 is a cloak; R2 is its source.",
                   "[[item:5]] is a cloak; [[item:5]] is its source.", twice)
            && NamedMoreThanWritten("R3 is Clerk Daltry.", "[[npc:7]] is [[npc:7]].", twice)
            && !NamedMoreThanWritten("R3 is nearest; R3 is an elite.", "[[npc:7]] is nearest; [[npc:7]] is an elite.",
                   twice)
            && !NamedMoreThanWritten("R1 comes from R3.", "[[item:5]] comes from [[npc:7]].", twice),
            "a code that became a link the sentence holds more often than the code was written is found");
    }
    expect(ExpandRows("R2 is the best pick.", book) == "[[item:2]] is the best pick.",
        "a handle that starts a sentence becomes a link");
    expect(ExpandRows("Take [[R2]] or (R3).", book) == "Take [[item:2]] or ([[quest:3]]).",
        "handles in a sentence become links");
    expect(ExpandRows("Intro\nR9: nice\nEnd", book) == "Intro\nEnd", "a handle nobody gave out takes its line");
    expect(ExpandRows("R2-D2 is a pet.\nUse R1 rank 4 of R77.", book)
        == "R2-D2 is a pet.\nUse [[npc:1]] rank 4 of R77.",
        "words that look like handles stay");
    expect(ExpandRows("R4 here", book) == "plain text row", "a row without a link is shown in place of the sentence");
    expect(WithoutCodes("Two things.\nR1 sells R2 for 5s.\n- R3\nR9\nR2, R4\nThe R2-D2.", book, true)
        == "Two things.\n[[npc:1]] sells [[item:2]] for 5s.\n[[quest:3]] - [[npc:9]] - 12 yd S\n"
           "[[item:2]] - upgrade\nplain text row\nThe R2-D2."
        && WithoutCodes("R1", book, false).empty() && WithoutCodes("R1 sells", book, false) == "[[npc:1]] sells"
        && WithoutCodes("No code.\n", book, true) == "No code.\n",
        "an answer the model writes alone shows no row code");
    {
        RowBook unnamed;
        unnamed.Add("The quest asks for \"Capture It\" [[loc:1:2.0:3.0:>5 yd N;Town]]in Town.");
        expect(WithoutCodes("Go on with R1 then.", unnamed, true) == "Go on with this then.",
            "nor the code of a row that nothing names");
    }
    {
        nlohmann::json const sent = nlohmann::json::parse(R"([{"role":"user","content":"q"},)"
            R"({"role":"tool","tool_call_id":"1","content":"t"}])");
        nlohmann::json const after = MessagesAfter(sent, "R1", "again");
        expect(after.size() == 4 && after[0] == sent[0] && after[1] == sent[1] && after[2]["role"] == "assistant"
            && after[3]["role"] == "user" && MessagesAfter(sent, "", "again").size() == 3
            && MessagesAfter(nlohmann::json::array({ sent[0] }), "", "again")[0]["content"] == "q\n\nagain",
            "the second answer's request goes on behind the row answer's, never with two user turns in a row");
    }
    {
        RowBook sentences;
        sentences.Add("[[loc:148:50.0:50.0:Darkshore]] is for levels 11-19.");
        sentences.Add("The recipe is taught by [[npc:5]] and by [[npc:6]].");
        expect(ExpandRows("R1 fits level 11.", sentences) == "[[loc:148:50.0:50.0:Darkshore]] fits level 11."
            && ExpandRows("R2 is where it is learned.", sentences)
                == "The recipe is taught by [[npc:5]] and by [[npc:6]].",
            "a sentence row is named by the link it begins with; one about several things is shown instead");
        sentences.Add("Argent Dawn: Friendly, 4750 to Honored.");
        sentences.Add("Cooking ([[dim:yours: 165]]): 77 of its 169 recipes make something you can use now.");
        expect(ExpandRows("R3 is closest; R4 feeds you.", sentences) == "Argent Dawn is closest; Cooking feeds you.",
            "a row without a link is named by the label it opens with");
        sentences.Add("[[skill:First Aid]]: you can use 3 of the 9 things it makes up to skill 225.");
        expect(ExpandRows("R5 heals you.", sentences) == "[[skill:First Aid]] heals you.",
            "a row that opens with a profession is named by it");
        sentences.Add("[[spell:20034]][[tip:(skill 300)]] takes 4 [[item:16204]].");
        expect(ExpandRows("R6 is for you.", sentences) == "[[spell:20034]] is for you."
            && UnknownMarkerText("[[tip:(skill 300)]]").empty(),
            "what a tooltip says is no part of a row's name and no unknown marker");
        expect(TipWords("(skill 300)") == " (tooltip: skill 300)" && TipWords("x") == " (tooltip: x)",
            "what a tooltip says is told to the model as that");
        std::map<std::string, std::string> skills;
        CollectLinkTargets(*sentences.Find(5), [](std::string_view) { return std::string(); }, skills, 10);
        expect(skills.size() == 1 && LinkListed("Raise First Aid to 225, Firstly.", skills)
                == "Raise [[skill:First Aid]] to 225, Firstly."
            && UnknownMarkerText("[[skill:First Aid]]").empty(),
            "a profession a row links is a link in an answer the model writes alone");
    }
    expect(ExpandRows("R1\n", book) == "[[npc:1]] - 80 yd N\n", "the line break after a row is kept");
    {
        LineTidier samePlace;
        expect(samePlace.Apply("[[loc:85:83.3:68.1:The Bulwark]]  [[item:1]]\n[[loc:85:83.3:68.1:The Bulwark]]  [[item:2]]\n"
                               "[[loc:85:83.3:68.1:The Bulwark]]  [[item:1]]\n")
            == "[[loc:85:83.3:68.1:The Bulwark]]  [[item:1]]\n[[loc:85:83.3:68.1:The Bulwark]]  [[item:2]]\n",
            "two things at one place are two entries, the same row twice is one");
    }
    {
        RowBook headed;
        std::string list = "Rewards (2). These are all of them: show every one:\n";
        list += "- a" + headed.Add("[[item:1]]") + "\n- b" + headed.Add("[[item:2]]") + "\n";
        list += "Kills that give standing:\n- c" + headed.Add("[[npc:3]]") + "\n";
        headed.EndLookup(headed.AdoptMarkers(list), true);
        expect(headed.Pinned().size() == 1 && headed.Pinned().front().size() == 2,
            "a list pinned in its heading does not take in the list under the next heading");
    }

    {
        RowBook pinned;
        std::string const list = "These are all of them: show every one:\n- a" + pinned.Add("[[item:1]]") + "\n- b"
            + pinned.Add("[[item:2]]") + "\n- c" + pinned.Add("[[item:3]]") + "\n";
        pinned.EndLookup(pinned.AdoptMarkers(list), true);
        std::vector<bool> done;
        std::size_t filled = 0;
        expect(FillPinned("R2\nR2 is the cheapest.\n", pinned, done, &filled) == "R1\nR2\nR3\nR2 is the cheapest.\n"
            && filled == 3, "one entry of a pinned list brings the whole list, a sentence stays");
        expect(FillPinned("R3: nice\nDone.\n", pinned, done) == "Done.\n", "a pinned list is shown once");
        std::vector<bool> ranged;
        expect(FillPinned("R1-R3\n", pinned, ranged) == "R1\nR2\nR3\n"
            && FillPinned("R2 to R3\n", pinned, ranged).empty(), "a range of a pinned list counts as its entries");
        RowBook plain;
        plain.EndLookup("Nearest first:\n- a" + plain.Add("[[item:1]]") + "\n- b" + plain.Add("[[item:2]]") + "\n",
            true);
        std::vector<bool> none;
        expect(FillPinned("R2\n", plain, none) == "R2\n", "a list that is not pinned is left as the model wrote it");
    }
    expect(ExpandRows("R1-R3 are close.", book) == "[[npc:1]], [[item:2]], [[quest:3]] are close.",
        "a range in a sentence becomes its links");
    expect(ExpandRows("R1-R2\nDone.", book) == "[[npc:1]] - 80 yd N\n[[item:2]] - upgrade\nDone.",
        "a range on its own line becomes its rows");
    expect(ExpandRows("R2 to R3.", book) == "[[item:2]] - upgrade\n[[quest:3]] - [[npc:9]] - 12 yd S",
        "a range in words works too");
    expect(ExpandRows("R1-R90 stays", book) == "R1-R90 stays", "a range that is none stays");
    expect(ExpandRows("R3-R2 are both fine.", book) == "[[item:2]], [[quest:3]] are both fine.",
        "a range written downwards works too");
    // Ranges as the model really wrote them (taken from recorded answers), each with the entries
    // it had listed before and what it meant by the range.
    {
        RowBook many;
        for (int i = 1; i <= 36; ++i)
            many.Add("[[item:" + std::to_string(i) + "]]");

        auto const meant = [&many](std::vector<std::size_t> listed, char const* written)
        {
            return ExpandRows(written, many, &listed);
        };

        expect(meant({ 31, 32, 33, 34, 35, 36 }, "R31 through R36 are low.")
            == "[[item:31]], [[item:32]], [[item:33]], [[item:34]], [[item:35]], [[item:36]] are low.",
            "real case: a range over six entries listed in a row");
        expect(meant({ 10, 8, 6, 2 }, "R10-R6 are the Revered recipes; R2 is the trinket.")
            == "[[item:10]], [[item:8]], [[item:6]] are the Revered recipes; [[item:2]] is the trinket.",
            "real case: a range over listed entries skips rows in between that were not listed");
        expect(meant({ 10, 8, 6, 2 }, "R10-R8-R6 are the Revered recipes.")
            == "[[item:10]], [[item:8]], [[item:6]] are the Revered recipes.", "real case: three joined by dashes");
        expect(meant({}, "the level 40-42 ones (R1-R5) give little.")
            == "the level 40-42 ones ([[item:1]], [[item:2]], [[item:3]], [[item:4]], [[item:5]]) give little.",
            "real case: a range before anything was listed is every row between its ends");
        expect(meant({ 2, 3, 4 }, "(R4-R2)") == "([[item:2]], [[item:3]], [[item:4]])",
            "a range written downwards gives the entries in the order they were listed");
        expect(meant({ 3, 1, 2, 7 }, "R3-R2 fit.") == "[[item:3]], [[item:1]], [[item:2]] fit.",
            "between two listed ends counts by place in the list, not by number");
        expect(meant({ 1, 2, 3 }, "R1 through R9 cost 5g.")
            == "[[item:1]], [[item:2]], [[item:3]], [[item:4]], [[item:5]], [[item:6]], [[item:7]], [[item:8]], "
               "[[item:9]] cost 5g.", "an end that was not listed points into the lookup: every row between");
        expect(meant({ 1, 2 }, "R1 through R30 cost 5g.") == "[[item:1]] to [[item:30]] cost 5g.",
            "a range too long to spell out is named by its ends, never shown as codes");
    }

    // A lookup's handles count up in the order its lines are shown.
    {
        RowBook shuffled;
        shuffled.Add("[[item:1]]");
        std::string const result = "- a" + shuffled.Add("[[item:20]]") + "\n" + "x";
        std::string const hidden = shuffled.Add("[[item:30]]");
        std::string const text = "- c" + shuffled.Add("[[item:40]]") + "\n- a || handle R2\n";
        expect(NumberRowsAsShown(text, 1, shuffled) == "- c || handle R2\n- a || handle R3\n"
            && *shuffled.Find(2) == "[[item:40]]" && *shuffled.Find(3) == "[[item:20]]" && !shuffled.Find(4)
            && *shuffled.Find(1) == "[[item:1]]" && !result.empty() && !hidden.empty(),
            "handles are renumbered in the order shown; an unshown row is withdrawn; earlier rows stay");
    }

    expect(ExpandRows("R3\nR1\nR3-R1 are far.", book)
        == "[[quest:3]] - [[npc:9]] - 12 yd S\n[[npc:1]] - 80 yd N\n[[quest:3]], [[npc:1]] are far.",
        "a range means the listed entries between its ends, not rows that were never shown");
    {
        std::vector<std::size_t> listed;
        ExpandRows("R1\nR3\n", book, &listed);
        expect(ExpandRows("R1 through R3 are far.", book, &listed) == "[[npc:1]], [[quest:3]] are far.",
            "the entries listed in an earlier piece of the answer count");
    }

    expect(ExpandRows("R3-R1-R2 are close.", book) == "[[quest:3]], [[npc:1]], [[item:2]] are close.",
        "three handles joined by dashes are those three, not a range");
    expect(ExpandRows("R1 - 80 yards away", book) == "[[npc:1]] - 80 yd N  [[dim:80 yards away]]"
        || ExpandRows("R1 - 80 yards away", book).find("[[npc:1]]") == 0, "a dash after a handle is no range");
    expect(ExpandRows("R1\nR2\nR1 and R2 are the nearest.", book)
        == "[[npc:1]] - 80 yd N\n[[item:2]] - upgrade\n[[npc:1]] and [[item:2]] are the nearest.",
        "a sentence that starts with two handles stays a sentence");

    RowBook ranked;
    std::string listing = "Header\n";
    for (int i = 1; i <= 5; ++i)
        listing += "- entry " + std::to_string(i) + ranked.Add("row " + std::to_string(i)) + "\n";

    std::string const kept = KeepTopRows(listing, 3, ranked);
    expect(kept.find("entry 3" + std::string(RowTag)) != std::string::npos
        && kept.find("entry 4\n") != std::string::npos && kept.find("entry 4" + std::string(RowTag)) == std::string::npos
        && kept.find("(2 of the entries above have no handle") != std::string::npos,
        "only the top entries keep their code; the rest stay as text");
    expect(ranked.Find(3) && !ranked.Find(4) && !ranked.Find(5), "rows that were not shown cannot be used");
    expect(ranked.HiddenBehind({ 1, 2, 3 }) == 2 && ranked.HiddenBehind({ 1, 3 }) == 0,
        "a cut list shown whole says how many more exist; a pick from it does not");
    expect(ExpandRows("R4", ranked).empty(), "a withdrawn handle shows nothing");
    {
        RowBook stated;
        std::string list;
        for (int i = 1; i <= 5; ++i)
            list += "- entry " + std::to_string(i) + stated.Add("row " + std::to_string(i)) + "\n";
        KeepTopRows(list, 3, stated, true, 40);
        expect(stated.HiddenBehind({ 1, 2, 3 }) == 37, "the lookup's own total decides how many more exist");

        expect(stated.HiddenBehind({ 1 }) == 0, "one entry of a cut list is a pick: no count");
        RowBook part;
        list.clear();
        for (int i = 1; i <= 9; ++i)
            list += "- entry " + std::to_string(i) + part.Add("row " + std::to_string(i)) + "\n";
        KeepTopRows(list, 6, part);
        expect(part.HiddenBehind({ 1, 2, 3 }) == 6 && part.HiddenBehind({ 1, 2 }) == 0,
            "three of a cut list's entries shown: the rest is counted, kept or not");

        RowBook stock;
        list.clear();
        for (int i = 1; i <= 8; ++i)
            list += "- ware " + std::to_string(i) + stock.Add("row " + std::to_string(i)) + "\n";
        NoteWholeLists(list, stock);
        expect(stock.HiddenBehind({ 1, 2, 3, 4 }) == 4 && stock.HiddenBehind({ 1, 2, 3, 4, 5, 6, 7, 8 }) == 0
            && stock.HiddenBehind({ 2 }) == 0, "a whole list shown in part says how many it left out");
        RowBook sold;
        list.clear();
        for (int i = 1; i <= 5; ++i)
            list += "- vendor " + std::to_string(i) + sold.Add("row " + std::to_string(i)) + "\n";
        NoteWholeLists(sold.AdoptMarkers(list + "- (14 more not listed)\n"), sold);
        expect(sold.HiddenBehind({ 1, 2, 3 }) == 16, "what the lookup itself did not list is counted too");

        RowBook led;
        std::string const judged = "Verdict (worked out by the server): fine." + led.Add("[[good:fine]]") + "\n- a"
            + led.Add("[[item:1]]") + "\n- b" + led.Add("[[item:2]]") + "\n";
        led.NoteLeads(led.AdoptMarkers(judged));
        std::vector<bool> shownLeads;
        expect(FillPinned("R3\nR2\n", led, shownLeads) == "R1\nR3\nR2\n", "a verdict row goes in front of its lookup's rows");
        std::vector<bool> ownLead;
        expect(FillPinned("R1\nR2\n", led, ownLead) == "R1\nR2\n", "a verdict row the model showed is not added again");
        std::vector<bool> twice;
        expect(FillPinned("R1\nR2\nR1: fine, R2 is the pick.\n", led, twice) == "R1\nR2\nfine, R2 is the pick.\n",
            "a verdict row written again with a note leaves the note as a sentence");
        std::vector<bool> both;
        expect(FillPinned("R1\nR2\nR1 and R1: neither is learned.\n", led, both) == "R1\nR2\nneither is learned.\n",
            "further verdict handles in front of that note are dropped with it");

        RowBook skills;
        std::string const gather = "Mining (does not have it):\nVerdict (worked out by the server): not learned."
            + skills.Add("[[warn:Mining not learned]]") + "\n- ore" + skills.Add("[[object:1]]")
            + "\nHerbalism (has skill 50):\n- herb" + skills.Add("[[object:2]]") + "\n";
        skills.NoteLeads(skills.AdoptMarkers(gather));
        std::vector<bool> skillLeads;
        expect(FillPinned("R3\nR2\n", skills, skillLeads) == "R3\nR1\nR2\n",
            "a verdict row stands over the rows of its own section only");

        RowBook zone;
        zone.NoteLeads("Mining:\nVerdict (worked out by the server): nothing for Mining here."
            + zone.Add("[[warn:nothing for Mining in this zone]]", RowKind::Verdict, LeadPlace::Among) + "\n",
            "find gathering");
        zone.NoteLeads("Herbalism:\n- herb" + zone.Add("[[object:2]]") + "\n", "find gathering");
        std::vector<bool> zoneLeads;
        expect(FillPinned("R2\n", zone, zoneLeads) == "R1\nR2\n",
            "a result that is only a verdict goes with the rows of the same kind of lookup");

        RowBook way;
        way.Add("Walk to  [[loc:1:2:3:Stormwind City]]  [[warn:flight master not discovered]]");
        way.Add("minimum level 35  [[dim:or higher]]");
        expect(ExpandRows("R1 is nearest.", way) == "[[loc:1:2:3:Stormwind City]] is nearest."
            && ExpandRows("It needs R2.", way) == "minimum level 35  [[dim:or higher]]",
            "a row that starts with an action is named by its place; one with no link is shown whole");

        RowBook mixed;
        list.clear();
        for (int i = 1; i <= 5; ++i)
            list += "- entry " + std::to_string(i) + mixed.Add("row " + std::to_string(i)) + "\n";
        KeepTopRows(list, 3, mixed, true, 0, false);
        expect(mixed.HiddenBehind({ 1, 2, 3 }) == 0, "a cut list of mixed kinds gets no count");
    }

    // A result in sections keeps the first entries of each, not only those of the first section.
    RowBook sectioned;
    std::string bosses;
    for (int boss = 1; boss <= 3; ++boss)
    {
        bosses += "- boss " + std::to_string(boss) + ":\n";
        for (int i = 1; i <= 6; ++i)
            bosses += "  - drop " + std::to_string(boss) + "." + std::to_string(i)
                + sectioned.Add("row " + std::to_string(boss) + "." + std::to_string(i)) + "\n";
    }

    std::string const perBoss = KeepTopRows(bosses, 6, sectioned);
    expect(perBoss.find("drop 1.4" + std::string(RowTag)) != std::string::npos
        && perBoss.find("drop 1.5" + std::string(RowTag)) == std::string::npos && perBoss.find("drop 1.5\n") != std::string::npos
        && perBoss.find("drop 3.4" + std::string(RowTag)) != std::string::npos
        && perBoss.find("drop 3.5" + std::string(RowTag)) == std::string::npos,
        "three sections share twice the limit: four entries with a code each, the others as text");
    expect(perBoss.find("(6 of the entries above have no handle") != std::string::npos,
        "the note counts what every section lost");
    expect(sectioned.Find(16) && !sectioned.Find(17), "rows cut from a later section cannot be used");
    expect(sectioned.HiddenBehind({ 1, 2, 3, 4 }) == 2 && sectioned.HiddenBehind({ 1, 2, 3, 4, 7, 8, 9, 10 }) == 4,
        "each section is counted on its own");

    // One entry more than a list keeps is kept as well, unless the lookup knows of others behind it.
    {
        auto const kept = [](std::size_t entries, std::size_t total, std::string const& behind)
        {
            RowBook book;
            std::string list;
            for (std::size_t i = 1; i <= entries; ++i)
                list += "- entry" + book.Add("row " + std::to_string(i)) + "\n";

            KeepTopRows(list + behind, 6, book, true, total);
            std::size_t rows = 0;
            for (std::size_t i = 1; i <= entries; ++i)
                rows += book.Find(i) ? 1 : 0;

            return rows;
        };
        expect(kept(7, 0, {}) == 7 && kept(8, 0, {}) == 6 && kept(7, 9, {}) == 6
            && kept(7, 0, std::string("- (") + MoreChar + "2 more not listed)\n") == 6,
            "a list keeps the one entry it would else count");
    }

    // A replay holds its recorded rows back until a result that carries them is handed out.
    RowBook recorded;
    std::string const first = "- a" + recorded.Add("row a");
    std::string const second = "- b" + recorded.Add("row b");
    recorded.HoldAll();
    expect(!recorded.Find(1) && !recorded.Find(2), "held rows cannot be used");
    recorded.ReleaseIn(second);
    expect(!recorded.Find(1) && recorded.Find(2), "a row works once its lookup result is handed out");
    expect(ExpandRows("r2", recorded) == "row b", "a handle in lower case is still a handle");

    // Line rules.
    auto const tidy = [](std::string_view text)
    {
        LineTidier tidier;
        return tidier.Apply(text) + tidier.Finish();
    };

    expect(tidy("A.\n- [[item:1]] - x\n[[item:1]] - again\n[[item:2]] - y\n") == "A.\n[[item:1]] - x\n[[item:2]] - y\n",
        "bullets go and an entry is listed once");
    expect(tidy("[[item:1]] - x\n[[item:1]] is the best of these.\n")
        == "[[item:1]] - x\n[[item:1]] is the best of these.\n",
        "a sentence that starts with a listed link is kept");
    expect(tidy("One moment please: the vendor is at the gate and sells arrows, bullets and three kinds of food "
                "for a few copper each.\n").size() > 40, "a long line with facts is kept");
    expect(tidy("\n\nA\n\n\n\nB\n") == "A\n\nB\n", "blank lines are collapsed");
    expect(tidy("[[npc:1]]  [[dim:repairs]]  [[dim:80 yd N]]\n[[npc:1]]  [[dim:repairs]]\n")
        == "[[npc:1]]  [[dim:repairs]]  [[dim:80 yd N]]\n", "a row of styled parts is an entry too");
    {
        std::string many;
        for (int i = 1; i <= 14; ++i)
            many += "[[item:" + std::to_string(i) + "]] - x\n";

        std::string const cut = tidy(many);
        expect(cut.find("[[item:8]]") != std::string::npos && cut.find("[[item:9]]") == std::string::npos
            && cut.find("(6 more not shown)") != std::string::npos, "the backstop says what it left out");

        expect(CollapseEcho("The Bravery (The Bravery) is the direct boat.") == "The Bravery is the direct boat.",
            "a name followed by itself in brackets is said once");
        expect(CollapseEcho("Scarabs (level 44) and more (see above)") == "Scarabs (level 44) and more (see above)",
            "other brackets stay");
        expect(tidy("It is north.\nIt is north.\n") == "It is north.\n", "a sentence written twice is shown once");
        expect(tidy("[[npc:1]]  [[dim:repairs]]\n[[npc:2]]  [[dim:repairs]]\n[[npc:1]] is closest.\n")
            == "[[npc:1]]  [[dim:repairs]]\n[[npc:2]]  [[dim:repairs]]\n\n[[npc:1]] is closest.\n",
            "the closing sentence is set apart from the entries by a blank line");

        // Rows written one handle a line come out in the order the lookup listed them.
        expect(SortHandleRuns("R5\nR2\nR9\nR2 is closest.") == "R2\nR5\nR9\nR2 is closest.",
            "a run of handle lines is put in handle order");
        expect(SortHandleRuns("R5: a note\nR2\nDone.") == "R5: a note\nR2\nDone.",
            "a handle with a note keeps its place");
    }

    // Markers.
    expect(MarkerEnd("[[item:5]] x", 0) == 8, "a marker closes on its line");
    expect(MarkerEnd("Use [[ to open\nBuy [[item:5]]", 4) == std::string_view::npos,
        "an unclosed bracket does not reach into the next line");
    expect(UnknownMarkerText("[[zone:Tanaris]]") == "Tanaris" && UnknownMarkerText("[[Tanaris]]") == "Tanaris"
        && UnknownMarkerText("[[item:5]]").empty() && UnknownMarkerText("[[Item: 5]]").empty()
        && UnknownMarkerText("[[dim:80 yd N]]").empty() && UnknownMarkerText("[[money:26000]]").empty(),
        "unknown kinds of marker become text, known ones stay");
    expect(WrapBareIds("see quest:123 and [[item:5]], npc:x, myitem:9")
        == "see [[quest:123]] and [[item:5]], npc:x, myitem:9",
        "bare ids become markers");
    expect(WrapBareIds("a [[ b\nitem:7") == "a [[ b\n[[item:7]]", "an unclosed bracket does not hide a later id");
    expect(CutAtLine("line one\nline two || handle R12\n", 30) == "line one\n", "a result is cut at a line break");
    expect(CutAtLine("short", 30) == "short", "a short result is left alone");

    // A lookup result as a style without rows reads it.
    expect(CodelessView("Shops (2); show every one: || handle R1\n- npc:5 Ann, Stormwind [[loc:1519:60.1:70.2]]"
        " || handle R12\n  sells bread\n\n- npc:6 Bob || handle R13") == "Shops (2); show every one:\n- npc:5 Ann, "
        "Stormwind [[loc:1519:60.1:70.2]]\n  sells bread\n\n- npc:6 Bob",
        "without codes a lookup result keeps its text, its lines and its place markers");
    expect(CodelessView("- item:7 Ring: score 8 ^pick:has the highest gain (+8) || handle R2\n")
        == "- item:7 Ring: score 8 - Verdict (worked out by the server): this entry has the highest gain (+8)\n",
        "without codes the server's remark on an entry is said on its line");
    {
        RowBook one;
        std::string const tag = one.Add("3 more sell it in [[loc:14:44.8:17.5:Durotar]] and 2 more zones.");
        expect(CodelessView("- 3 more sell it in Durotar and 2 more zones." + tag + "\n", &one,
                   [](std::string const& row) { return row; })
                == "- 3 more sell it in [[loc:14:44.8:17.5:Durotar]] and 2 more zones.\n",
            "an entry whose own line is its row with the places by name is read once");
    }
    expect(CodelessView("- zone 1 ^pick:is listed first\n- zone 2\n")
        == "- zone 1 - Verdict (worked out by the server): this entry is listed first\n- zone 2\n",
        "a remark on an entry that has no code is said the same way");
    {
        RowBook refused;
        std::string const no = refused.Add("[[warn:No flight master stands here]].", RowKind::No, LeadPlace::Among);
        expect(CodelessView("Verdict (worked out by the server): (this says no; the server shows it first) no flight "
            "master stands here." + no + "\n", &refused)
            == "Verdict (worked out by the server): no flight master stands here.\n",
            "without codes a verdict that says no is not said to be shown by the server");
    }
    expect(CodelessView("- a || handle R1 and - b || handle R2\nR2-D2 || handle Rx\n")
        == "- a and - b\nR2-D2 || handle Rx\n", "every code on a line goes; what is no code stays");
    {
        // The note is taken from KeepTopRows itself, so the two cannot drift apart.
        RowBook cut;
        std::string list;
        for (int i = 1; i <= 40; ++i)
            list += "- item:" + std::to_string(i) + cut.Add("[[item:" + std::to_string(i) + "]]") + "\n";

        std::string const kept = KeepTopRows(list, 6, cut);
        std::size_t const note = kept.find(CutNote);
        std::size_t const line = kept.rfind('\n', note) + 1;
        RowBook::CutLine const* const said = cut.CutLineAt(
            std::string_view(kept).substr(line, kept.find('\n', line) - line));
        RowBook recorded;
        recorded.AdoptMarkers(kept);
        RowBook::CutLine const* const read = said ? recorded.CutLineAt(said->Text) : nullptr;
        expect(said && said->Plain == 30 && said->Unlisted == 4 && said->Ranked && read && read->Plain == 30
            && read->Unlisted == 4 && read->Ranked && !cut.CutLineAt("- item:1"),
            "the note under a cut list is kept with its numbers, and read again from a recording");
    }

    // Names that become links: plurals, fragments of longer names, and a name two things share.
    expect(NameLengthAt("5 Uncracked Scarab Shells to", 2, "Uncracked Scarab Shell", true) == 23
        && NameLengthAt("5 Uncracked Scarab Shells to", 2, "Uncracked Scarab Shell", false) == 0
        && NameLengthAt("the Scarab Shellsy", 4, "Scarab Shell", true) == 0
        && NameLengthAt("a Scarab Shell.", 2, "Scarab Shell", true) == 12, "a plural the name lacks still matches");
    expect(IsTailOfLongerName("bring 5 Uncracked Scarab Shells", 18)
        && !IsTailOfLongerName("the Scarab Shells quest", 4) && !IsTailOfLongerName("Scarab Shells", 0)
        && !IsTailOfLongerName("Done. Complete Scarab Shells first", 15)
        && !IsTailOfLongerName("Quest: Scarab Shells", 7), "the tail of a longer name is told from a name");
    {
        std::string_view const both = "quest:2768|item:8548";
        auto const chosen = [both](std::string_view text)
        {
            std::size_t const at = text.find("Divino-matic Rod");
            return ChooseLinkTarget(text, at, at + 16, both);
        };

        expect(chosen("You need the Divino-matic Rod (item:8548), which drops there.") == "item:8548"
            && chosen("Divino-matic Rod [[quest:2768]] is next.") == "quest:2768",
            "an id written after the name decides between a quest and an item");
        expect(chosen("Divino-matic Rod is one of them.") == "quest:2768"
            && ChooseLinkTarget("Divino-matic Rod", 0, 16, "item:8548") == "item:8548",
            "without a sign the first seen is taken; a single target is itself");
        expect(ChooseLinkTarget("Divino-matic Rod drops.", 0, 16, both, "[[item:8548]] drops there.\n") == "item:8548"
            && ChooseLinkTarget("Divino-matic Rod drops.", 0, 16, both, "[[item:85480]]\n") == "quest:2768",
            "of a name's things the one the answer links already is taken");
    }

    expect(UnlabelPlaces("[[npc:1]]  [[loc:440:58.9:53.0:The Noxious Lair]]  x [[loc:1:2.0:3.0]]")
        == "[[npc:1]]  [[dim:The Noxious Lair]]  [[loc:440:58.9:53.0]]  x [[loc:1:2.0:3.0]]",
        "a labelled place becomes a name and a plain place link for an older addon");
    expect(UnlabelPlaces("go to [[loc:440:58.9:53.0:Gadgetzan>193 yd SW]].")
            == "go to [[dim:Gadgetzan]]  [[loc:440:58.9:53.0]]."
        && WithoutWalks("[[npc:1]] [[loc:1:2.0:3.0:>5 yd N;Town]]is in [[loc:440:58.9:53.0:Gadgetzan>9 yd SW]], a > b")
            == "[[npc:1]] [[loc:1:2.0:3.0:>5 yd N;Town]]is in [[loc:440:58.9:53.0:Gadgetzan]], a > b"
        && WithoutWalk("Gadgetzan>193 yd SW") == "Gadgetzan" && WithoutWalk(">5 yd N;Town") == ">5 yd N;Town",
        "the length of a walk behind a place's name is read by the link's tooltip alone");
    expect(UnlabelPlaces("[[npc:1]] [[loc:440:58.9:53.0:>193 yd SW;Gadgetzan]]sells it; [[loc:717:0:0:>9 yd N;Gate]]")
        == "[[npc:1]] [[loc:440:58.9:53.0]]sells it; [[dim:Gate]]",
        "a waypoint becomes a plain place link or a name, without its distance");

    // The link list of a question, and an answer the model wrote alone run through it.
    {
        auto const nameOf = [](std::string_view target)
        {
            static constexpr std::array<std::pair<std::string_view, std::string_view>, 13> shown = { {
                { "spell:264", "Bows" }, { "spell:1180", "Daggers" }, { "spell:15590", "Fist Weapons" },
                { "spell:196", "One-Handed Axes" }, { "spell:2567", "Thrown" }, { "spell:197", "Two-Handed Axes" },
                { "spell:1", "Axes" }, { "object:142117", "Mailbox" }, { "object:176404", "Mailbox" },
                { "object:195219", "Mailbox" }, { "item:6289", "Raw Longjaw Mud Snapper" },
                { "item:1", "Mud Snapper" }, { "npc:2535", "Maury \"Club Foot\" Wilkins" } } };
            for (auto const& [link, name] : shown)
                if (link == target)
                    return std::string(name);

            return std::string();
        };

        // The rows of two recorded questions ("where is the nearest mailbox", "what can sayoc teach me"), and
        // some more: the spells and the places stand in no lookup text.
        RowBook rows;
        std::string result = "The mailboxes nearest to the player (3 listed, closest first):\n";
        result += "- object:142117 Mailbox, 3483 yards west, Ashenvale (Astranaar) [[loc:331:36.3:50.2]]"
            + rows.Add("[[object:142117]] [[loc:331:36.3:50.2:>3483 yd W;Astranaar]]is in Astranaar.") + "\n";
        result += "- object:176404 Mailbox, 4105 yards north, Winterspring (Everlook) [[loc:618:61.3:38.6]]"
            + rows.Add("[[object:176404]] [[loc:618:61.3:38.6:>4105 yd N;Everlook]]is in Everlook.") + "\n";
        result += "- object:195219 Mailbox, 5319 yards north\n";
        for (char const* spell : { "264", "1180", "15590", "196", "2567", "197", "1" })
            result += "- level 0: a weapon skill - 0g 10s 0c"
                + rows.Add("[[spell:" + std::string(spell) + "]] costs [[money:1000]].") + "\n";

        result += "- item:6289 Raw Longjaw Mud Snapper and item:1 Mud Snapper, from npc:2535 Maury \"Club Foot\" "
                  "Wilkins"
            + rows.Add("[[item:6289]] drops from [[npc:2535]] in [[loc:33:35.2:51.3:Stranglethorn Vale (Ruins of "
                       "Jubuwal)]].") + "\n";
        result += "- the cell"
            + rows.Add("[[dungeon:34]] [[loc:717:0.0:0.0:>80 yd N;The Stockade]]is this way.") + "\n";

        std::map<std::string, std::string> list;
        CollectLinkTargets(result, nameOf, list, 100);
        CollectRowLinks(result, rows, nameOf, list, 100);
        auto const linkOf = [&list](char const* name)
        {
            auto const found = list.find(name);
            return found == list.end() ? std::string() : found->second;
        };

        expect(linkOf("Bows") == "spell:264" && linkOf("Two-Handed Axes") == "spell:197" && linkOf("Axes") == "spell:1"
            && linkOf("Astranaar") == "loc:331:36.3:50.2:Astranaar"
            && linkOf("Everlook") == "loc:618:61.3:38.6:Everlook",
            "the link list holds what the rows link: a spell and a place stand in no lookup text");
        expect(linkOf("Mailbox") == "object:142117|object:176404|object:195219",
            "every thing of one name is listed, the first seen first");
        expect(linkOf("Stranglethorn Vale (Ruins of Jubuwal)")
                == "loc:33:35.2:51.3:Stranglethorn Vale (Ruins of Jubuwal)"
            && linkOf("Ruins of Jubuwal") == "loc:33:35.2:51.3:Ruins of Jubuwal" && linkOf("The Stockade").empty()
            && list.size() == 15,
            "a place is listed under its label and its sub-zone; a waypoint off the map and a nameless thing are not");
        expect(LongestNameWords(list) == 5, "the longest name of the list is counted in words");
        {
            std::map<std::string, std::string> full = { { "Bows", "spell:264" } };
            CollectLinkTargets("item:6289 and object:176404", nameOf, full, 1);
            std::map<std::string, std::string> known = { { "Mailbox", "object:999" } };
            MergeLinkNames(known, list);
            expect(full.size() == 1 && known["Mailbox"] == "object:999|object:142117|object:176404|object:195219"
                && known.size() == list.size(),
                "a full list takes no new name; merged lists keep the thing a name stood for first");
        }

        expect(LinkListed("You catch Raw Longjaw Mud Snapper and a Mud Snapper here.", list)
            == "You catch [[item:6289]] and a [[item:1]] here.",
            "the longest name wins: Raw Longjaw Mud Snapper before Mud Snapper");
        expect(LinkListed("He teaches Two-Handed Axes, Axes and Bows; Bowstrings and Elbows are no skills.", list)
            == "He teaches [[spell:197]], [[spell:1]] and [[spell:264]]; Bowstrings and Elbows are no skills.",
            "Two-Handed Axes before Axes, and only whole words are names");
        expect(LinkListed("- Bows\n- Daggers\n- Fist Weapons\n- One-Handed Axes\n- Thrown\n- Two-Handed Axes", list)
            == "- [[spell:264]]\n- [[spell:1180]]\n- [[spell:15590]]\n- [[spell:196]]\n- [[spell:2567]]\n"
               "- [[spell:197]]",
            "the six weapon skills a trainer's rows link become links");
        expect(LinkListed("- object:176404 Mailbox in Winterspring", list) == "- [[object:176404]] in Winterspring"
            && LinkListed("[[object:176404]] - Mailbox, object:195219 (Mailbox)", list)
                == "[[object:176404]], [[object:195219]]",
            "a name behind its own kind and id is one link, not a link and the name again");
        expect(LinkListed("The Mailbox is near; object:176404 (Mailbox, 4105 yards north) is not.", list)
            == "The [[object:142117]] is near; [[object:176404]] (4105 yards north) is not."
            && LinkListed("[[object:176404]] (Mailbox near the inn), object:195219 \"Mailbox there\"", list)
                == "[[object:176404]] (near the inn), object:195219 \"Mailbox there\"",
            "a name alone is the first thing seen under it; in a bracket that says more it is its id's link");
        expect(LinkListed("[[dim:Bows only]] at [[loc:1:2.0:3.0:Mud Snapper Cove]], [[Item: 5]]", list)
            == "[[dim:Bows only]] at [[loc:1:2.0:3.0:Mud Snapper Cove]], [[Item: 5]]",
            "nothing inside a marker is touched");
        expect(LinkListed("[Bows] costs 10s, [Maury \"Club Foot\" Wilkins] has it, [Thrown and more.", list)
            == "[[spell:264]] costs 10s, [[npc:2535]] has it, [[spell:2567]] and more.",
            "a name in the square brackets of a row's plain words is the link alone");
        {
            // The ranks of a spell share its name; each is listed under its label with the rank as well. Two
            // classes may have a spell of one name and rank ("Dual Wield Specialization (Rank 2)").
            std::map<std::string, std::string> ranks;
            for (char const* spell : { "spell:133", "spell:143", "spell:999" })
                AddLinkName(ranks, "Fireball", spell);

            AddLinkName(ranks, "Fireball (Rank 2)", "spell:143");
            AddLinkName(ranks, "Fireball (Rank 2)", "spell:999");
            expect(LinkListed("Fireball (Rank 2) costs 1s, [Fireball] (Rank 2) too; Fireball alone, Fireball (Rank 9).",
                       ranks)
                == "[[spell:143]] (Rank 2) costs 1s, [[spell:143]] (Rank 2) too; [[spell:133]] alone, [[spell:133]] "
                   "(Rank 9)."
                && LinkListed("- spell:999 Fireball (Rank 2) - a trainer spell, level 12", ranks)
                    == "- [[spell:999]] (Rank 2) - a trainer spell, level 12",
                "a spell written with its rank is the link of that rank, and the rank stays in the text");
        }
        expect(LinkListed("It is in Astranaar [[loc:331:36.3:50.2]], not at Ruins of Jubuwal.", list)
            == "It is in [[loc:331:36.3:50.2:Astranaar]], not at [[loc:33:35.2:51.3:Ruins of Jubuwal]]."
            && LinkListed("in Ashenvale (Astranaar) [[loc:331:36.3:50.2]]", list)
                == "in Ashenvale (Astranaar) [[loc:331:36.3:50.2]]"
            && LinkListed("Stranglethorn Vale (Ruins of Jubuwal) [[loc:33:40.0:58.2]]", list)
                == "[[loc:33:40.0:58.2:Stranglethorn Vale (Ruins of Jubuwal)]]",
            "a place's name is its link; in front of a marker it is that marker's label");
        expect(LinkListed("An Astranaar Sentinel guards Astranaar.", list)
            == "An Astranaar Sentinel guards [[loc:331:36.3:50.2:Astranaar]].",
            "a place's name that only begins a longer name is no mention of the place");
        expect(LinkListed("2 flights, about 0g 12s 60c, or 0g 10s 0c each; 5s, a 30s wait, 0g 0s 0c and 1,200g 5s "
                          "stay.", list)
            == "2 flights, about [[money:1260]], or [[money:1000]] each; 5s, a 30s wait, 0g 0s 0c and 1,200g 5s stay.",
            "money written coin by coin is shown as a row shows money; one coin alone is left as written");

        // A link leads only to what the model was given, told by the id.
        TargetSet given;
        CollectTargets("Gear: item:1234 Staff. - quest:9 Done, [[npc:77]] at [[loc:405:29.2:61.2:>8 yd S;Maraudon]]; "
                       "subitem:55 [[loc:12:40.5:60.1]]", given);
        expect(given == TargetSet({ "item:1234", "quest:9", "npc:77", "loc:405:29.2:61.2", "loc:12:40.5:60.1" }),
            "what a text gives is read by kind and id, a place by its zone and coordinates");
        expect(GivenLinks("Take [[item:1234]] or item:1234 to [[ NPC: 77 ]] at [[loc:12:40.5:60.1:The Inn]].", given)
            == "Take [[item:1234]] or [[item:1234]] to [[ NPC: 77 ]] at [[loc:12:40.5:60.1:The Inn]].",
            "a link to a thing or a place the model was given stays");
        expect(GivenLinks("Take [[item:123]], item:12345 and [[Quest: 90]] to [[npc:7]].", given)
            == "Take item 123, item 12345 and quest 90 to npc 7.",
            "an id nobody gave is no link, and neither is one that only begins like a given one");
        expect(GivenLinks("The portal is at [[loc:47:29.2:61.2]] in Desolace, behind [[loc:12:41.0:60.1:The Inn]].",
                       given)
            == "The portal is at 29.2, 61.2 in Desolace, behind The Inn.",
            "a place with a zone or a coordinate nobody gave is no link");
        expect(GivenLinks("[[member:Anna]] has [[money:1260]] in [[dungeon:Zul'Farrak]], [[item:??]] [[a]] [[ b", given)
            == "[[member:Anna]] has [[money:1260]] in [[dungeon:Zul'Farrak]], [[item:??]] [[a]] [[ b",
            "a marker without an id is left as it stands");

        // A name listed without a link is matched like any other and stays plain words.
        std::map<std::string, std::string> const factions = { { "Gnomeregan", "dungeon:14" },
            { "Gnomeregan Exiles", "" } };
        expect(LinkListed("+250 with Gnomeregan Exiles from Gnomeregan.", factions)
            == "+250 with Gnomeregan Exiles from [[dungeon:14]].", "a listed name without a link keeps its words");
        std::map<std::string, std::string> towns = { { "Booty Bay", "" } };
        MergeLinkNames(towns, { { "Booty Bay", "loc:33:27.6:76.7:Booty Bay" } });
        expect(towns["Booty Bay"] == "loc:33:27.6:76.7:Booty Bay", "a name listed without a link takes a later one");

        std::string_view const state = "Level: 47\nHolidays running now: Winter Veil\nHearthstone is set to: "
            "Ironforge\nExperience: 21660 to go\nWeapon skills: Maces 235/235";
        expect(FromMemory("The Deeprun Tram runs between Stormwind City and Ironforge.", state, "where does it go")
            && FromMemory("Dual talent specialization costs 1000 gold in patch 3.3.5a.", state, "how much is it")
            && !FromMemory("You need 21,660 experience to reach level 48.", state, "how much xp do i need")
            && !FromMemory("Winter Veil is running now.", state, "what holiday is on")
            && !FromMemory("Your quest log is empty. Use the map.", state, "which quest is closest")
            && !FromMemory("Your log is empty. If you like, I'll list some:\n- Take one.", state, "which is closest")
            && !FromMemory("[[npc:5688]], in Gallows' End Tavern.", state, "who is the innkeeper")
            && !FromMemory("No enchant is known for a rogue at 80.", state, "what enchants for a rogue at 80"),
            "an answer without a lookup is from memory when it states what the character state does not hold");

        // What is held back while a line is still being written.
        expect(SettledLength("You catch Raw Longjaw Mud", 4) == 0
            && SettledLength("You catch Raw Longjaw Mud Snapper here", 4) == std::string("You catch ").size()
            && SettledLength("one two three ", 1) == std::string("one two ").size(),
            "as many finished words as the longest name has stay back, and the word being written");
        expect(SettledLength("see [[loc:1:2.0:3.0:The Noxious Lair]] and go on now", 2)
                == std::string("see [[loc:1:2.0:3.0:The Noxious Lair]] and ").size()
            && SettledLength("see [[loc:1:2.0:3.0:The Noxious Lair]] now", 2) == 0,
            "a marker counts with the word it stands in and is never cut");
        expect(SettledLength("boss at Icecrown Citadel (Putricide's Laboratory of Alchemical Horrors and", 2)
                == std::string("boss at ").size()
            && SettledLength("boss at Icecrown Citadel (Putricide's Laboratory) and", 2)
                == std::string("boss at Icecrown ").size(),
            "what stands in round brackets counts with the word it opens in: a place's name stays with its marker");
        expect(OpenMarkerStart("go to [[loc:440:38") == 6 && OpenMarkerStart("go to [") == 6
            && OpenMarkerStart("go to [[loc:440:38.7:19.5]] now") == 31 && OpenMarkerStart("a [[ b\nBuy") == 10,
            "a marker that is not closed yet is held back, one that never closes is text");
        expect(UnfinishedNameStart("then The Culling of", { "The Culling of Stratholme" }) == 5
            && UnfinishedNameStart("then The Culling of Stratholme is", { "The Culling of Stratholme" }) == 33
            && UnfinishedNameStart("then the culling", { "The Culling of Stratholme" }) == 16
            && SettledLength("go there and then The Culling of", 1, { "The Culling of Stratholme" })
                == std::string("go there and ").size()
            && SettledLength("* The Culling of", 1, { "The Culling of Stratholme" }) == 0
            && SettledLength("the Mailbox[The Culling of Strat", 1, { "The Culling of Stratholme" }) == 0,
            "a line that ends in the beginning of a long name stays back from the word that name begins in");
        // A lookup result as the model reads it that writes the whole answer: the rows' words without codes.
        auto const plain = [](std::string const& row)
        {
            std::string out;
            for (std::size_t i = 0; i < row.size();)
            {
                std::size_t const close = row.compare(i, 2, "[[") == 0 ? row.find("]]", i) : std::string::npos;
                if (close == std::string::npos)
                    out += row[i++];
                else
                {
                    // As PlainAnswer: a link in single brackets, a waypoint not at all, a tooltip's words as such.
                    std::string const body = row.substr(i + 2, close - i - 2);
                    out += body.starts_with("tip:") ? TipWords(body.substr(4))
                        : body.find(":>") == std::string::npos ? "[" + body + "]" : std::string();
                    i = close + 2;
                }
            }

            return out;
        };

        RowBook route;
        std::string way = "These entries are the whole answer: show all of them, in this order.\n";
        way += "- fly to Mudsprocket (2 flights, about 0g 12s 60c)"
            + route.Add("Fly to [[loc:15:42.9:72.4:Mudsprocket]]: 2 flights, [[money:1260]].") + "\n";
        way += "  - then on foot to Gadgetzan: 2706 yards south"
            + route.Add("[[warn:not discovered]]: then on foot to[[loc:440:51.0:29.3:>2706 yd S;Gadgetzan]]") + "\n";
        way += "Verdict (worked out by the server): (this says no; the server shows it first) npc:11868 will not "
               "teach it."
            + route.Add("[[npc:11868]] [[loc:1637:81.7:19.5:>1139 yd SE;Orgrimmar]]will not train you", RowKind::No,
                LeadPlace::Among)
            + "\n";
        way += "- a line without a row\n";
        expect(CodelessView(way, &route, plain)
            == "These entries are the whole answer: show all of them, in this order.\n"
               "- Fly to [[loc:15:42.9:72.4:Mudsprocket]]: 2 flights, [money:1260]. Also: fly to Mudsprocket (2 "
               "flights, about 0g 12s 60c)\n"
               "  - [warn:not discovered]: then on foot to [[loc:440:51.0:29.3:Gadgetzan]]. Also: then on foot to "
               "Gadgetzan: 2706 yards south\n"
               "Verdict (worked out by the server): [npc:11868] will not train you. Also: npc:11868 will not teach "
               "it.\n"
               "- a line without a row\n",
            "the model that writes alone reads each entry as the row in plain words, then the entry's own line");
        {
            RowBook walk;
            std::string const entry = "- the way is on foot"
                + walk.Add("Go on foot south to [[loc:440:51.0:29.3:Gadgetzan>2706 yd S]].") + "\n";
            std::map<std::string, std::string> linked;
            CollectRowLinks(entry, walk, [](std::string_view) { return std::string(); }, linked, 9);
            expect(CodelessView(entry, &walk, plain)
                    == "- Go on foot south to [[loc:440:51.0:29.3:Gadgetzan]]. Also: the way is on foot\n"
                && linked.size() == 1 && linked["Gadgetzan"] == "loc:440:51.0:29.3:Gadgetzan",
                "the model that writes alone is given no length of a walk, in no text and in no link");
            expect(ExpandRows("R1 is the last step.", walk) == "[[loc:440:51.0:29.3:Gadgetzan]] is the last step."
                && ExpandRows("R1", walk) == *walk.Find(1),
                "a sentence links the place of a walking step without the length of the walk, the step itself with it");
        }
        {
            RowBook book;
            std::string const text = "- First Aid: you can make [item:1]. (17 recipes)"
                + book.Add("First Aid: you can make [[item:1]].") + "\n- Cooking: you can make [item:2]."
                + book.Add("Cooking: you can make [[item:2]].") + "\n- Mining of item:3"
                + book.Add("Mining") + "\n";
            expect(CodelessView(text, &book, plain)
                    == "- First Aid: you can make [item:1]. Also: (17 recipes)\n- Cooking: you can make [item:2].\n"
                       "- Mining. Also: Mining of item:3\n",
                "a line that opens with the sentence of its row is read once by the model that writes alone");
        }
        {
            RowBook book;
            std::string const verdict = "Verdict (worked out by the server): ";
            std::string const text = verdict + "npc:5 Ann, a trainer"
                + book.Add("[[npc:5]], Trainer, stands in Y.", RowKind::Verdict) + "\n" + verdict + "not for you"
                + book.Add("[[npc:5]], Trainer, stands in Y. She teaches 6 spells.", RowKind::Verdict) + "\n";
            expect(CodelessView(text, &book, plain)
                    == verdict + "[npc:5], Trainer, stands in Y. Also: npc:5 Ann, a trainer\n" + verdict
                       + "She teaches 6 spells. Also: not for you\n",
                "a conclusion that goes on from one above it is read as what it adds");
        }
        {
            RowBook book;
            std::string const verdict = "Verdict (worked out by the server): ";
            std::string const text = verdict + "item:9 Coin buys 19 things. From level 74. You have none. Go to npc:5."
                + book.Add("[[item:9]] buys 19 things. From level 74. You have none.", RowKind::Verdict) + "\n";
            expect(CodelessView(text, &book, plain)
                    == verdict + "[item:9] buys 19 things. From level 74. You have none. Also: item:9 Coin buys 19 "
                       "things. Go to npc:5.\n",
                "a sentence that a conclusion's row and its own line both have is read once");
        }
        {
            // A place carries its name in its marker: the longest name in front, else the zone's.
            auto const nameEnds = [](std::string_view text) -> std::size_t
            {
                for (std::string_view const name : { "Icecrown (Silver Covenant Pavilion)", "Ratchet, The Barrens",
                         "Isle of Quel'Danas (Sunwell Plateau of the Sun)", "The Barrens", "Tanaris (Gadgetzan)",
                         "Tanaris (Zul'Farrak)", "Westfall (Sentinel Hill)", "Darkshore", "Twilight Shore",
                         "Stranglethorn Vale (The Cape of Stranglethorn)", "Stormwind City" })
                    if (text.ends_with(name))
                        return name.size();

                return 0;
            };
            LinkNameOf const zoneOf = [](std::string_view target)
            {
                return std::string(StartsWith(target, "loc:16:") ? "Azshara"
                    : StartsWith(target, "loc:440:") ? "Tanaris" : StartsWith(target, "loc:40:") ? "Westfall"
                    : StartsWith(target, "loc:33:") ? "Stranglethorn Vale"
                    : StartsWith(target, "loc:1519:") ? "Stormwind City" : "");
            };
            auto const read = [&](std::string_view line)
                { return CodelessView(line, nullptr, {}, {}, zoneOf, nameEnds); };
            expect(read("- npc:7 Ann, Icecrown (Silver Covenant Pavilion) [[loc:210:76.4:19.2]] - sells it")
                    == "- npc:7 Ann, [[loc:210:76.4:19.2:Icecrown (Silver Covenant Pavilion)]] - sells it"
                && read("from Ratchet, The Barrens [[loc:17:63.8:38.8]] to The Barrens [[loc:17:50.0:50.0:Middle]]")
                    == "from [[loc:17:63.8:38.8:Ratchet, The Barrens]] to The Barrens [[loc:17:50.0:50.0:Middle]]"
                && read("in Isle of Quel'Danas (Sunwell Plateau of the Sun) [[loc:4080:44.0:45.0]]")
                    == "in [[loc:4080:44.0:45.0:Isle of Quel'Danas]]"
                && read("it stands at [[loc:16:20.6:62.1]], or [[loc:9:1.0:2.0]]")
                    == "it stands at [[loc:16:20.6:62.1:Azshara]], or [[loc:9:1.0:2.0]]",
                "the model that writes alone reads a place's name inside its marker");
            // An entry with a row names its place once, in the row's words.
            auto const entry = [&](std::string const& row, std::string const& own)
            {
                RowBook one;
                return CodelessView(own + one.Add(row) + "\n", &one, plain, {}, zoneOf, nameEnds);
            };
            expect(entry("[[object:5]] [[loc:440:51.4:28.7:>80 yd SW;Gadgetzan]]is the nearest anvil, in Tanaris "
                         "(Gadgetzan).", "- object:5 Anvil, close by, Tanaris (Gadgetzan) [[loc:440:51.4:28.7]]")
                    == "- [object:5] is the nearest anvil, in [[loc:440:51.4:28.7:Tanaris (Gadgetzan)]]. Also: "
                       "object:5 Anvil, close by\n"
                && entry("Sentinel Hill in Westfall is to the south, with [[npc:523]][[loc:40:56.6:52.7:>1756 yd "
                         "S;Sentinel Hill]].", "- Sentinel Hill, Westfall (flight master npc:523 Thor) - Westfall "
                         "(Sentinel Hill) [[loc:40:56.6:52.7]], some way off to the south")
                    == "- [[loc:40:56.6:52.7:Sentinel Hill]] in Westfall is to the south, with [npc:523]. Also: "
                       "Sentinel Hill, Westfall (flight master npc:523 Thor), some way off to the south\n"
                && entry("[[dungeon:24]] [[loc:440:38.7:19.5:>3897 yd SE;Zul'Farrak]]has its entrance in "
                         "[[loc:440:38.7:19.5:Tanaris]].", "- dungeon:24 Zul'Farrak; entrance: Tanaris (Zul'Farrak) "
                         "[[loc:440:38.7:19.5]], far off")
                    == "- [dungeon:24] has its entrance in [[loc:440:38.7:19.5:Tanaris]]. Also: dungeon:24 Zul'Farrak; "
                       "entrance: [[loc:440:38.7:19.5:Tanaris]], far off\n",
                "a place stands once in an entry: as the marker with the name the row gives it");
            expect(entry("[[quest:606]] [[loc:33:32.4:58.0:>4724 yd S;The Cape of Stranglethorn]]is in Stranglethorn "
                         "Vale (The Cape of Stranglethorn).", "- quest:606 Scaring Shaky")
                    == "- [quest:606] is in [[loc:33:32.4:58.0:Stranglethorn Vale]] (The Cape of Stranglethorn). Also: "
                       "quest:606 Scaring Shaky\n"
                && entry("[[npc:9]][[loc:1519:65.4:74.0:>75 yd N;Stormwind City]], Stormwind City Guard, stands in "
                         "Stormwind City.", "- npc:9 Ann")
                    == "- [npc:9], Stormwind City Guard, stands in [[loc:1519:65.4:74.0:Stormwind City]]. Also: npc:9 "
                       "Ann\n"
                && entry("[[object:7]] is found most in [[loc:148:37.7:61.0:Twilight Shore]].", "- object:7 Mageroyal, "
                         "most in Darkshore [[loc:148:54.1:20.9]] (14), Twilight Shore [[loc:148:37.7:61.0]] (8)")
                    == "- [object:7] is found most in [[loc:148:37.7:61.0:Twilight Shore]]. Also: object:7 Mageroyal, "
                       "most in [[loc:148:54.1:20.9:Darkshore]] (14), [[loc:148:37.7:61.0:Twilight Shore]] (8)\n"
                && entry("[[npc:8]] [[loc:440:51.4:28.7:>80 yd SW;Gadgetzan]]will not train you.", "- npc:8 Bob, "
                         "Tanaris (Gadgetzan) [[loc:440:51.4:28.7]]")
                    == "- [npc:8] will not train you. Also: npc:8 Bob, [[loc:440:51.4:28.7:Tanaris (Gadgetzan)]]\n",
                "a name too long for its marker, a title that holds it, a list of places and a row that names none");
            std::map<std::string, std::string> const places = { { "Icecrown", "loc:210:50.0:50.0:Icecrown" },
                { "Grom'gol", "loc:33:32.5:29.3:Grom'gol" } };
            expect(LinkListed("in Icecrown [[loc:210:76.4:19.2:Icecrown (Silver Covenant Pavilion)]].", places)
                    == "in [[loc:210:76.4:19.2:Icecrown (Silver Covenant Pavilion)]]."
                && LinkListed("Grom'gol [[loc:33:32.5:29.3:Stranglethorn Vale]]", places)
                    == "[[loc:33:32.5:29.3:Stranglethorn Vale]]"
                && LinkListed("Icecrown and Tanaris [[loc:440:1.0:2.0:Tanaris]]", places)
                    == "[[loc:210:50.0:50.0:Icecrown]] and [[loc:440:1.0:2.0:Tanaris]]"
                && LinkListed("Icecrown [[loc:440:1.0:2.0:Tanaris]]", places)
                    == "[[loc:210:50.0:50.0:Icecrown]] [[loc:440:1.0:2.0:Tanaris]]",
                "a place's name in front of its own marker is said once");
            expect(LinkListed("Bloodscalp Ears asks for a Bloodscalp Ear.", { { "Bloodscalp Ear", "item:1519" },
                       { "Bloodscalp Ears", "quest:189" } }) == "[[quest:189]] asks for a [[item:1519]].",
                "a name written in full is no plural of a shorter one");
        }
        {
            // What the entries of a list share is said once above them. `shared` gets it by row codes.
            auto const readOf = [&plain](std::vector<std::string> const& entries, bool scored, std::string& shared)
            {
                RowBook list;
                list.BeginLookup("nearby", "{}");
                std::string text = "Found:\n";
                for (std::size_t i = 0; i < entries.size(); ++i)
                    text += "- entry " + std::to_string(i + 1) + list.Add(entries[i]) + "\n";

                if (scored)
                    list.NoteScored();

                text = list.EndLookup(text, true);
                std::vector<std::string> const before = list.All();
                std::string const read = CodelessView(text, &list, plain, {}, {}, {}, &shared);
                return list.All() == before ? read : std::string();
            };
            std::string shared;
            expect(readOf({ "[[npc:1]] repairs in [[loc:33:28.3:75.5:Booty Bay]].",
                       "[[npc:2]], Smith, stands in [[loc:33:27.5:77.5:Stranglethorn Vale (Booty Bay)]]." }, false,
                       shared)
                    == "Found:\n(Counted by the server, the same for each of the 2 below: in "
                       "[[loc:33:28.3:75.5:Booty Bay]].)\n- [npc:1] repairs. Also: entry 1\n"
                       "- [npc:2], Smith. Also: entry 2\n"
                && shared == "- R1, R2, the same for each: in [[loc:33:28.3:75.5:Booty Bay]]\n",
                "a place all the entries are in is said once above them, whichever of its names they have");

            std::vector<std::string> const mixed = { "[[quest:1]] comes from [[npc:1]] in [[loc:40:54.0:53.0:Hill]].",
                "[[quest:2]] comes from [[npc:2]] in [[loc:40:56.0:31.2:Farm]].",
                "[[quest:3]] comes from [[npc:3]] in [[loc:40:56.4:47.6:Westfall (Hill)]]." };
            shared.clear();
            expect(readOf(mixed, false, shared)
                    == "Found:\n(The entries below are put together by what they share, no longer in the order named "
                       "above.)\n"
                       "In [[loc:40:54.0:53.0:Hill]]:\n"
                       "  - [quest:1] comes from [npc:1]. Also: entry 1\n"
                       "  - [quest:3] comes from [npc:3]. Also: entry 3\n"
                       "- [quest:2] comes from [npc:2] in [[loc:40:56.0:31.2:Farm]]. Also: entry 2\n"
                && shared == "- R1, R3: in [[loc:40:54.0:53.0:Hill]]\n",
                "entries of one place are put together under its name, where the first of them stands");
            shared.clear();
            expect(readOf(mixed, true, shared).find("- [quest:2] comes from [npc:2] in [[loc:40:56.0:31.2:Farm]]. "
                       "Also: entry 2\n- [quest:3] comes from [npc:3] in [[loc:") != std::string::npos
                && shared.empty(),
                "a list ranked by score keeps its order");

            std::vector<std::string> const alike = { "[[npc:1]] repairs in [[loc:33:28.3:75.5:Bay]].",
                "[[npc:2]] repairs in [[loc:33:35.8:10.7:Camp]].",
                "[[npc:3]], Smith, stands in [[loc:33:28.3:75.5:Bay]].",
                "[[npc:4]] repairs in [[loc:33:28.3:75.5:Bay]].",
                "[[npc:5]], Smith, stands in [[loc:33:28.3:75.5:Bay]].",
                "[[npc:6]] repairs in [[loc:33:28.3:75.5:Bay]]." };
            expect(readOf(alike, false, shared)
                    == "Found:\n(The entries below are put together by what they share, no longer in the order named "
                       "above.)\nIn [[loc:33:28.3:75.5:Bay]]:\n"
                       "  - Each of [npc:1], [npc:4] and [npc:6] repairs. Also: entry 1; entry 4; entry 6\n"
                       "  - [npc:3] and [npc:5], each of them Smith. Also: entry 3; entry 5\n"
                       "- [npc:2] repairs in [[loc:33:35.8:10.7:Camp]]. Also: entry 2\n"
                && readOf(alike, true, shared).find("Each of") == std::string::npos,
                "entries of one place that differ in nothing but the name are one entry, in a ranked list only next to "
                "each other");
            expect(readOf({ "[[quest:1]] ([[dim:level 5]]) comes from [[npc:1]] in [[loc:1:1.0:1.0:Town]].",
                       "[[quest:2]] ([[dim:level 5]]) comes from [[npc:1]] in [[loc:1:1.0:1.0:Town]].",
                       "[[quest:3]] ([[dim:level 6]]) comes from [[npc:1]] in [[loc:1:1.0:1.0:Town]]." }, false, shared)
                        .ends_with("- Each of [quest:1] ([dim:level 5]) and [quest:2] ([dim:level 5]) comes from the "
                                   "same. Also: entry 1; entry 2\n- [quest:3] ([dim:level 6]) comes from the same. "
                                   "Also: entry 3\n"),
                "a level stays with each name of several entries that became one");
            expect(readOf({ "[[npc:1]] is a boss in [[dungeon:9]], entered in [[loc:1:1.0:1.0:Town]].",
                       "[[object:2]] stands in [[loc:1:1.0:1.0:Town]] and brings out [[npc:3]]." }, false, shared)
                        .ends_with(".)\n- [npc:1] is a boss in [dungeon:9]. Also: entry 1\n- [object:2] stands there "
                                   "and brings out [npc:3]. Also: entry 2\n"),
                "a door under its place's name is not told again, and a sentence that goes on behind it is whole");
            expect(readOf({ "[[npc:1]] is [[dim:level 4]], found in [[loc:1:1.0:1.0:Town]].",
                       "[[object:2]] is rare; about 7 up at once, most in [[loc:1:1.0:1.0:Town]].",
                       "[[dungeon:3]] is old; its entrance is in [[loc:1:1.0:1.0:Town]] on Kalimdor.",
                       "[[dungeon:4]] is new; its entrance is in [[loc:1:1.0:1.0:Town]]." }, false, shared)
                        .ends_with(".)\n- [npc:1] is [dim:level 4]. Also: entry 1\n- [object:2] is rare; about 7 up "
                                   "at once, most there. Also: entry 2\n- [dungeon:3] is old; its entrance is on "
                                   "Kalimdor. Also: entry 3\n- [dungeon:4] is new. Also: entry 4\n"),
                "under its place's name an entry says nothing of where it is, and keeps how much of it is there");

            expect(readOf({ "[[npc:1]][[tip:(level 4)]] is found in [[loc:1:1.0:1.0:Town]].",
                       "[[npc:2]][[tip:(level 9)]] is a rare; it stands in [[loc:1:1.0:1.0:Town]]." }, false, shared)
                        .ends_with(".)\n- [npc:1] (tooltip: level 4). Also: entry 1\n- [npc:2] (tooltip: level 9) is a "
                                   "rare; it stands there. Also: entry 2\n"),
                "what the tooltip of a name says stays with it when the place is told above");

            shared.clear();
            expect(readOf({ "[[npc:1]][[tip:(level 4)]] ([[dim:elite]]) gives 5 a kill, in Town.",
                       "[[npc:2]][[tip:(level 9)]] ([[dim:elite]]) gives 7 a kill, in Town." }, false, shared)
                        .find("the same for each of the 2 below: [dim:elite].)\n- [npc:1] (tooltip: level 4) "
                              "gives 5 a kill")
                    != std::string::npos,
                "a remark that every name of a list has behind what its tooltip says is told once");

            shared.clear();
            expect(readOf({ "[[item:1]] is sold by [[npc:1]] in [[loc:1:1.0:1.0:Town]], [[money:5]], [[bad:other "
                       "faction]].", "[[item:2]] is sold by [[npc:1]] in [[loc:1:1.0:1.0:Town]], [[money:7]], "
                       "[[bad:other faction]]." }, false, shared)
                    == "Found:\n(Counted by the server, the same for each of the 2 below: [npc:1] in "
                       "[[loc:1:1.0:1.0:Town]]; [bad:other faction].)\n(Counted by the server, not the same for the 2 "
                       "below: [money:5] to [money:7].)\n- [item:1] is sold by the same, [money:5]. Also: entry 1\n"
                       "- [item:2] is sold by the same, [money:7]. Also: entry 2\n"
                && shared == "- R1, R2, the same for each: [npc:1] in [[loc:1:1.0:1.0:Town]]; [bad:other faction]\n"
                             "- R1, R2, not the same for all: [money:5] to [money:7]\n",
                "one seller and a side are said once, and a price that differs as a span");

            {
                // (`plain` gives a thing its id for a name.)
                RowBook list;
                list.BeginLookup("find", "{}");
                std::string text = "Found:\n- quest:1 (level 5) from npc:1 npc:1, close by";
                text += list.Add("[[quest:1]] comes from [[npc:1]] in [[loc:1:1.0:1.0:Town]].");
                text += "\n- quest:2 - needs [[loc:1:3.0:3.0:Hill]] (14), [[loc:1:2.0:2.0:Town]] (8), sold by npc:1 "
                        "npc:1, 5c";
                text += list.Add("[[quest:2]] comes from [[npc:1]] in [[loc:1:2.0:2.0:Town]].") + "\n";
                text = list.EndLookup(text, true);
                expect(CodelessView(text, &list, plain)
                        == "Found:\n(Counted by the server, the same for each of the 2 below: [npc:1] in "
                           "[[loc:1:1.0:1.0:Town]].)\n- Each of [quest:1] and [quest:2] comes from the same. Also: "
                           "quest:1 (level 5), close by; quest:2 - needs [[loc:1:3.0:3.0:Hill]] (14), "
                           "[[loc:1:2.0:2.0:Town]] (8), 5c\n",
                    "who has the things of all is in no entry's own line, and a place with a number keeps it");
            }
            {
                RowBook list;
                list.BeginLookup("find", "{}");
                std::string text = "Found:\n";
                for (std::string const id : { "item:1", "item:2" })
                    text += "- " + id + " from npc:1 npc:1" + list.Add("[[" + id + "]] is sold by [[npc:1]] in "
                        "[[loc:1:1.0:1.0:Town]] every day, while open.") + "\n";

                text = list.EndLookup(text, true);
                expect(CodelessView(text, &list, plain).ends_with(".)\n- Each of [item:1] and [item:2] is sold by the "
                        "same every day, while open. Also: item:1; item:2; each of them: from npc:1 npc:1\n"),
                    "what the own lines of entries that became one have alike is said once, and the row's words behind "
                    "who has the thing stay");
            }

            shared.clear();
            expect(readOf({ "[[npc:1]] sells [[item:1]], [[money:20]] for 5.",
                       "[[npc:2]] sells [[item:2]], [[money:20]] for 1." }, false, shared)
                    == "Found:\n- [npc:1] sells [item:1], [money:20] for 5. Also: entry 1\n"
                       "- [npc:2] sells [item:2], [money:20] for 1. Also: entry 2\n"
                && readOf({ "Go to [[loc:1:1.0:1.0:Town]].", "Fly from [[loc:1:1.0:1.0:Town]]." }, false, shared)
                    == "Found:\n- Go to [[loc:1:1.0:1.0:Town]]. Also: entry 1\n"
                       "- Fly from [[loc:1:1.0:1.0:Town]]. Also: entry 2\n"
                && shared.empty(),
                "nothing is said of prices for another number of things, nor of a place that is no entry's own");
        }
        // The server's word under a cut list, or under the part of a result with that heading.
        auto const under = [](int total, int above, std::string const& part = {})
        {
            return "\n(Counted by the server: there are " + std::to_string(total)
                + " in all" + (part.empty() ? " in this list" : ": " + part) + "; the "
                + std::to_string(above) + " above are all that the answer lists" + (above < total
                    ? ", but not all there are. Say so once, in the line in front of them: they are only some of the "
                        + std::to_string(total) + ". Never call them the ones that fit.)\n" : ".)\n");
        };
        {
            // A list of `lines` entries, of which the lookup says there are `total`, cut to six with a row.
            auto const readOf = [&plain](int lines, std::size_t total, bool countable = true, bool nearest = false)
            {
                RowBook cut;
                cut.BeginLookup("find items", "{}");
                std::string many;
                for (int i = 1; i <= lines; ++i)
                    many += "- item:" + std::to_string(i) + cut.Add("[[item:" + std::to_string(i) + "]]") + "\n";

                if (nearest)
                    cut.NoteNearest();

                many = KeepTopRows(many, 6, cut, true, total, countable);
                return CodelessView(cut.EndLookup(many, true), &cut, plain);
            };
            std::string const read = readOf(40, 0);
            expect(read.ends_with("- [item:6]. Also: item:6" + under(40, 6))
                && read.find("item:7") == std::string::npos && read.find("handle") == std::string::npos,
                "of a cut list the model reads the picks and how many there are, not every entry");

            // Twelve lines of a list the lookup says has `total` entries: the first twelve of 93 recipes, or
            // eleven flight points to find and one of another kind behind them.
            expect(readOf(12, 93).ends_with("Also: item:6" + under(93, 6))
                && readOf(12, 11).ends_with("Also: item:6" + under(11, 6))
                && readOf(8, 0).ends_with("Also: item:6" + under(8, 6)),
                "the count is the one the server kept for the list, however short that is");
            expect(readOf(12, 0, false).ends_with("- [item:6]. Also: item:6\n(The 6 above are all that the answer "
                                                  "lists. The others rank lower: write no number of them.)\n"),
                "a list of mixed kinds is read by its picks, without a number");
            expect(readOf(14, 0, false, true).find("- [item:6]. Also: item:6\n(The 6 above are the nearest and the "
                                                   "answer:") != std::string::npos
                && readOf(14, 0, false, true).find("item:7") == std::string::npos
                && readOf(14, 0, false, true).find("14") == std::string::npos,
                "of the nearest few the model reads those alone, and no number of the lines there were");
        }
        {
            // A result in two sections of `first` and `second` entries; `due`: of a quest log, how many are ready.
            auto const readOf = [&plain](int first, int second, int due, std::string const& asked = {},
                std::string const& question = {})
            {
                RowBook cut;
                cut.BeginLookup("find quests", "{}");
                std::string text = "Ready to hand in:\n";
                for (int i = 1; i <= first + second; ++i)
                    text += (i == first + 1 ? "Still in progress:\n- quest:" : "- quest:") + std::to_string(i)
                        + cut.Add("[[quest:" + std::to_string(i) + "]]") + "\n";

                if (due >= 0)
                    cut.NoteReadFirst(static_cast<std::size_t>(due));

                text = cut.EndLookup(KeepTopRows(text, 6, cut) + asked, true);
                LinkNameOf const nameOf = [](std::string_view target)
                    { return target == "quest:15" ? std::string("Triage") : std::string(target); };
                std::string const read = CodelessView(text, &cut, plain, question, nameOf);
                // A recorded question is read the same.
                RowBook again;
                again.Load(cut.All());
                again.LoadMeta(cut.Meta());
                return CodelessView(text, &again, plain, question, nameOf) == read ? read : std::string();
            };
            std::string const parts = readOf(9, 30, -1);
            expect(parts.find("Also: quest:6" + under(9, 6, "Ready to hand in")
                        + "Still in progress:\n- [quest:10].") != std::string::npos
                && parts.ends_with("Also: quest:15" + under(30, 6, "Still in progress")),
                "of a result in sections each is read by its picks, with its own count under it");
            std::string const log = readOf(16, 10, 16);
            expect(log.find("Also: quest:14\n- quest:15\n- quest:16" + under(16, 16, "Ready to hand in")
                        + "Still in progress:\n") != std::string::npos
                && log.ends_with("Also: quest:22" + under(10, 6, "Still in progress"))
                && readOf(8, 10, 8).find("Also: quest:8\nStill in progress:\n") != std::string::npos,
                "of a quest log every quest to hand in is read, up to fourteen with a row, and of the others those "
                "with a row");
            expect(readOf(8, 10, 8, {}, "where do i go for triage?").ends_with("Also: quest:14\n- quest:15"
                    + under(10, 7, "Still in progress")),
                "an entry the question names is read wherever it stands");
            expect(readOf(8, 10, 8, std::string("These entries are the whole list: ") + WholeInOrder + ".\n")
                        .find("- quest:18\n") != std::string::npos,
                "a list that is called whole is read whole");
        }
        {
            RowBook cut;
            cut.BeginLookup("find items", "{}");
            std::string text;
            for (int i = 1; i <= 30; ++i)
                text += "- item:" + std::to_string(i) + " against item:99"
                    + cut.Add("[[item:" + std::to_string(i) + "]]") + "\n";

            text = cut.EndLookup(KeepTopRows(text, 6, cut), true);
            std::string const read = CodelessView(text, &cut, plain, "what beats my umbral wand?",
                [](std::string_view target) { return std::string(target == "item:99" ? "Umbral Wand" : target); });
            expect(read.ends_with("Also: item:6 against item:99" + under(30, 6)),
                "a name on every line of a list is no entry of it");
        }
        {
            // The entry a conclusion picks stands in none of the lines of the list under it, or in the first of them.
            auto const readOf = [&plain](int picked, std::size_t part = 0)
            {
                RowBook cut;
                cut.BeginLookup("find creatures", "{}");
                std::string const pick = "npc:" + std::to_string(picked);
                std::string text = std::string(VerdictPrefix) + ": of all kinds here " + pick + " fits best"
                    + cut.Add("[[" + pick + "]] fits best.", RowKind::Verdict, LeadPlace::Among) + "\n";
                for (int i = 1; i <= 13; ++i)
                    text += "- npc:" + std::to_string(i)
                        + (i == picked ? std::string() : cut.Add("[[npc:" + std::to_string(i) + "]]")) + "\n";

                if (part)
                    cut.NoteCountOf(part, "40 kinds in all here, 13 of them near its level");

                text = cut.EndLookup(KeepTopRows(text, 6, cut, true, 12), true);
                RowBook recorded;
                recorded.Load(cut.All());
                recorded.LoadMeta(cut.Meta());
                std::string const read = CodelessView(text, &cut, plain);
                return CodelessView(text, &recorded, plain) == read ? read : std::string();
            };
            expect(readOf(3).ends_with("Also: npc:7" + under(13, 6))
                && readOf(13).ends_with("Also: npc:6" + under(13, 6))
                && readOf(20).ends_with("Also: npc:6" + under(12, 6)),
                "an entry that opens the answer and has no row of its own in the list is counted with it");
            expect(readOf(3, 13).ends_with("Also: npc:7\n(Counted by the server: there are 40 kinds in all here, 13 of "
                                           "them near its level; the 6 above are all that the answer "
                                           "lists, but not all there are. Say so once, in the line "
                                           "in front of them: they are only some of all there are. Never call them the "
                                           "ones that fit.)\n")
                && readOf(3, 9).ends_with("Also: npc:7" + under(13, 6)),
                "a list counted by a part of what it holds gives the whole number, and the part as one");
        }
        {
            // A list its lookup cut and counted itself, with no note under it, of entries that link nothing.
            RowBook cut;
            cut.BeginLookup("me", "{}");
            std::string text = "The reputations, the closest to its next rank first:\n";
            std::vector<std::size_t> kept;
            std::array<char const*, 5> const names = { "Everlook", "Booty Bay", "Ratchet", "Alliance", "Gnomeregan" };
            for (std::size_t i = 0; i < names.size(); ++i)
            {
                text += "- " + std::string(names[i]) + ": Neutral" + (i < 2 ? cut.Add(names[i]) : "") + "\n";
                if (i < 2)
                    kept.push_back(cut.Size());
            }

            cut.NoteCut(kept, 3);
            text = cut.EndLookup(text, true);
            std::string const read = CodelessView(text, &cut, plain, "am i close to friendly with anybody?");
            expect(read.ends_with("Also: Booty Bay: Neutral" + under(5, 2, "The reputations")),
                "a list its lookup cut itself is read by its picks too");
            expect(CodelessView(text, &cut, plain, "how far am i with ratchet?")
                        .ends_with("- Ratchet: Neutral" + under(5, 3, "The reputations")),
                "an entry without a link is known by its name");
        }
        {
            // Every entry the lookup wrote has a row, and it counted more than it wrote.
            RowBook cut;
            cut.BeginLookup("nearby", "{}");
            std::string text = "Vendors, nearest first:\n";
            for (int i = 1; i <= 4; ++i)
                text += "- npc:" + std::to_string(i) + cut.Add("[[npc:" + std::to_string(i) + "]]") + "\n";

            std::string const said = "- (3 more not listed)\n";
            RowBook written = cut;
            RowBook kinds = cut;
            kinds.NoteCountOf(7, "7 kinds in all");
            NoteWholeLists(cut.AdoptMarkers(text + said), cut);
            std::string const silent = cut.EndLookup(text, true);
            NoteWholeLists(written.AdoptMarkers(text + said), written);
            std::string const told = written.EndLookup(written.AdoptMarkers(text + said), true);
            NoteWholeLists(kinds.AdoptMarkers(text + said), kinds);
            expect(CodelessView(kinds.EndLookup(kinds.AdoptMarkers(text + said), true), &kinds, plain)
                    .ends_with("Also: npc:4\n(Counted by the server: there are 7 kinds in all)\n"),
                "under a list its lookup cut itself stand the words the lookup gave for the number");
            expect(CodelessView(silent, &cut, plain).ends_with(under(7, 4, "Vendors"))
                && told == text + said && CodelessView(told, &written, plain)
                    .ends_with("Also: npc:4\n(Counted by the server: there are 7 in all: Vendors)\n"),
                "of a list its lookup did not write whole the model reads how many there are, once");

            // The entry that opens the answer was taken out of the list (TakenChar).
            RowBook taken;
            taken.BeginLookup("explain sources", "{}");
            std::string const opener = std::string(VerdictPrefix) + ": npc:9 sells it"
                + taken.Add("[[npc:9]] sells it.", RowKind::Verdict, LeadPlace::Among) + "\nSold by:\n- npc:1"
                + TakenChar + taken.Add("[[npc:1]]") + "\n- npc:2" + taken.Add("[[npc:2]]") + "\n";
            NoteWholeLists(taken.AdoptMarkers(opener + said), taken);
            std::string const rest = taken.EndLookup(taken.AdoptMarkers(opener + said), true);
            RowBook recorded;
            recorded.Load(taken.All());
            recorded.LoadMeta(taken.Meta());
            expect(rest.find(TakenChar) == std::string::npos
                && CodelessView(rest, &recorded, plain)
                    .ends_with("Also: npc:2\n(Counted by the server: there are 6 in all: Sold by)\n"),
                "the entry that was taken out of a list to open the answer is counted with the list");

            // The same where the first entry is written as the conclusion; no number of things that have several lines
            // each, or of two lists in one.
            auto const counted = [&](std::string const& first, std::string const& between)
            {
                RowBook one;
                one.BeginLookup("explain item", "{}");
                std::string listed = "What it holds:\n" + first
                    + one.Add("[[item:1]] is the likeliest.", RowKind::Verdict, LeadPlace::Among);
                for (int i = 2; i <= 4; ++i)
                    listed += (i == 3 ? between : std::string()) + "\n- item:" + std::to_string(i)
                        + one.Add("[[item:" + std::to_string(i) + "]]");

                listed = one.AdoptMarkers(listed + "\n" + said);
                NoteWholeLists(listed, one);
                std::string const read = CodelessView(one.EndLookup(listed, true), &one, plain);
                return read.substr(read.find("item:4\n") + 7);
            };
            std::string const verdict = std::string(VerdictPrefix) + ": item:1 is the likeliest";
            auto const held = [](int total)
            {
                return "(Counted by the server: there are " + std::to_string(total)
                    + " in all: What it holds)\n";
            };
            expect(counted(verdict + TakenChar, {}) == held(7) && counted(verdict, {}) == held(6)
                && counted(verdict, "\n  - its lock").empty() && counted(verdict, "\n- (2 more not listed)").empty(),
                "a conclusion in the place of an entry is counted, and a list that cannot be counted has no number");
        }
        {
            // Ten entries under a conclusion and a heading, and behind them a part without a row. `more`: how many the
            // lookup says it did not write, in words that are not for the row book.
            auto const readOf = [&plain](std::string const& concludes, std::string const& heading, int more = 0,
                std::size_t part = 0, std::string const& order = {})
            {
                RowBook cut;
                cut.BeginLookup("route", "{}");
                if (part)
                    cut.NoteCountOf(part, {});

                cut.NoteOrder(order);
                std::string text = std::string(VerdictPrefix) + ": " + concludes
                    + cut.Add(concludes, RowKind::Verdict, LeadPlace::Among) + "\n" + heading;
                for (int i = 1; i <= 10; ++i)
                    text += "- npc:" + std::to_string(i) + cut.Add("[[npc:" + std::to_string(i) + "]]") + "\n";

                text += more ? "- (" + std::to_string(more) + " more not listed; narrow it)\n" : "";
                std::string const read = CodelessView(cut.EndLookup(KeepTopRows(text + "Boats:\n- The Zephyr\n", 6,
                    cut), true), &cut, plain);
                std::size_t const from = read.find("Also: npc:6\n") + 12;
                return read.substr(from, read.find("Boats:\n- The Zephyr\n") - from);
            };
            std::string const some = "(The 6 above are all that the answer lists, but not all there are. Say so once, "
                "in the line in front of them: they are ";
            std::string const never = ". Never call them the ones that fit.)\n";
            std::string const picks = some + "only some of the 10" + never;
            expect(readOf("you lack 10 of the 14", "") == picks && readOf("10 kinds grow here", "Herbs:\n") == picks
                && "\n" + readOf("you lack some", "Missing (10, near):\n") == under(10, 6, "Missing"),
                "a number that a conclusion has is not said again under the list, one of its heading is");
            expect(readOf("take [[good:10 kinds]] now", "") == picks && readOf("[[good:10]] of these", "") == picks
                && readOf("you lack some", "", 5, 15) == some + "only some of all there are" + never
                && readOf("10 kinds grow here", "Herbs:\n", 0, 0, "the most common")
                    == some + "the most common of the 10" + never,
                "nor one in a coloured part of its row, nor one the lookup says needs no words");
            expect("\n" + readOf("npc:10 is level 10, 10% and (0/10)", "Missing at 10:\n")
                    == under(10, 6, "Missing at 10"),
                "a number of something else is no count of the list");
            expect("\n" + readOf("you lack some", "", 5) == under(15, 6),
                "the entries the lookup did not write are counted, and a part behind the list is read after its count");

            // A part whose entries have no row, cut by its lookup.
            RowBook bare;
            bare.BeginLookup("vendors", "{}");
            std::string const listed = "Vendors:\n- npc:1" + bare.Add("[[npc:1]]")
                + "\nNot now (two):\n- npc:2\n- npc:3\n";
            expect(CodelessView(bare.EndLookup(listed + "- (6 more not listed)\n", true), &bare, plain)
                    .ends_with("- npc:3\n(Counted by the server: there are 8 in all: Not now)\n"),
                "under a part without a row the whole number stands in the place of the rest");
        }
    }

    // What the model says before its answer is dropped, and remembered.
    {
        LeadTrimmer lead;
        std::string out = lead.Feed("The tool only showed six.\n\n", book);
        expect(out.empty(), "text before the answer is kept back");
        out = lead.Feed("[[npc:7]] in Booty Bay\nR2\nR2 is best.\n", book);
        expect(out == "[[npc:7]] in Booty Bay\nR2\nR2 is best.\n" && lead.Dropped().size() == 1,
            "the list starts the answer; an entry the model wrote itself stays");
        expect(lead.Feed("more\n", book) == "more\n" && lead.Finish().empty(), "after that nothing is held");

        LeadTrimmer prose;
        prose.Feed("Let me compare them.\n\nYes. It scores higher.\n", book);
        expect(prose.Finish() == "Let me compare them.\n\nYes. It scores higher.\n" && prose.Dropped().empty(),
            "a prose answer is not judged by its wording");

        LeadTrimmer draft;
        draft.Feed("The defense cap for tanking raid bosses stands at 540 defense.\n", book);
        draft.RoundEnded();
        std::string const answer = "The defense cap for tanking raid bosses is 540.\n\nThe defense cap for tanking "
            "raid bosses is 540 at level 80.\n";
        draft.Feed(answer, book);
        expect(draft.Finish() == answer && draft.Dropped().size() == 1,
            "a draft is what stands before the end of a round; two paragraphs with the same words both stay");

        LeadTrimmer only;
        only.Feed("Let me check that.", book);
        expect(only.Finish() == "Let me check that." && only.Dropped().empty(), "the last paragraph always stays");

        LeadTrimmer unknown;
        unknown.Feed("Hello.\nR99\n", book);
        expect(unknown.Finish() == "Hello.\nR99\n", "a handle nobody gave out does not start a list");
    }

    expect(UnbackedMarkers("[[Item:999]] [[item: 998]] item:997", shown).size() == 3,
        "made-up ids are found however they are written");
    expect(UnbackedMarkers("[[Item: 1234]]", shown).empty(), "a shown id passes however it is written");

    // What a row is, kept as data.
    {
        RowBook kinds;
        kinds.BeginLookup("explain item", "{}");
        std::string const first = kinds.Add("[[item:1]]");
        std::string const verdict = kinds.Add("A Warrior [[good:can]] use [[item:1]].", RowKind::Verdict);
        std::string const second = kinds.Add("[[item:3]]");
        // The lookup shows the verdict first and its entries in another order than it registered them.
        std::string text = "For the class asked about: can use." + verdict + "\n";
        text += "- c" + second + "\n";
        text += "- a" + first + "\n";
        std::string const shownText = NumberRowsAsShown(text, 0, kinds);
        kinds.EndLookup(shownText, true);
        expect(kinds.KindOf(1) == RowKind::Verdict && kinds.KindOf(2) == RowKind::Plain
            && kinds.KindOf(3) == RowKind::Plain && !kinds.Adopted(1) && *kinds.Find(2) == "[[item:3]]"
            && kinds.Under(1) == std::vector<std::size_t>({ 2, 3 }) && kinds.Lookups().front().Adopted.Sum() == 0,
            "a verdict keeps its kind when the rows are renumbered in the order shown");

        RowBook adopted;
        adopted.BeginLookup("nearby", "{}");
        std::string const lead = adopted.Add("[[good:fine]]");
        std::string const entry = adopted.Add("[[item:2]]");
        std::string const no = adopted.Add("[[bad:nothing here]]", RowKind::No);
        text = "Verdict (worked out by the server): fine." + lead + "\n";
        text += "- a, which is no Verdict (worked out by the server) of its own" + entry + "\n";
        text += "Pasted into a sentence: Verdict (worked out by the server): (this says no; the server shows it "
                "first) nothing." + no + "\n";
        adopted.EndLookup(adopted.AdoptMarkers(text), true);
        expect(adopted.KindOf(1) == RowKind::Verdict && adopted.Adopted(1) && adopted.KindOf(2) == RowKind::Plain
            && adopted.KindOf(3) == RowKind::No && !adopted.Adopted(3) && adopted.Standing(3)
            && adopted.Certain() == std::vector<std::size_t>{ 3 }
            && adopted.Lookups().front().Adopted.Verdicts == 1 && adopted.Lookups().front().Adopted.Nos == 0,
            "in a recording a marker counts at the start of a line and for a row still plain; a registered \"no\" "
            "leads without it");

        // The same rows, registered by the lookup: nothing is read from its words.
        RowBook said;
        said.BeginLookup("nearby", "{}");
        std::string way = "Verdict (worked out by the server): two ways."
            + said.Add("There are two ways.", RowKind::Verdict, LeadPlace::Among) + "\nThe way ("
            + std::string(WholeInOrder) + "):\n- a" + said.Add("[[npc:1]]") + "\n- b" + said.Add("[[npc:2]]")
            + "\nBeside it (" + std::string(AsideMark) + "):\n- c" + said.Add("[[npc:3]]") + "\n- (" + MoreChar
            + "4 more not listed)\n";
        way = said.EndLookup(way, true);
        RowBook read;
        read.Load(said.All());
        read.BeginLookup("nearby", "{}");
        read.EndLookup(read.AdoptMarkers(way), true);
        expect(way.find_first_of(RowBookChars) == std::string::npos && said.Lookups().front().Adopted.Verdicts == 0
            && said.Lookups().front().Adopted.Wholes == 0 && said.Lookups().front().SaysWhole
            && said.KindOf(1) == RowKind::Verdict && !said.Opens(1) && said.Aside(4) && !said.Aside(3)
            && said.Wholes() == std::vector<std::vector<std::size_t>>({ { 2, 3 } })
            && said.Lists().back().Hidden == 4 && said.Lists().back().Unwritten,
            "what a lookup says of its rows and lists is kept as data, and its text is given out without the marks");
        nlohmann::json live = said.Meta();
        nlohmann::json replayed = read.Meta();
        for (nlohmann::json* const meta : { &live, &replayed })
        {
            meta->erase("adopted");
            (*meta)["lookups"][0].erase("adopted");
        }

        expect(live == replayed, "a recording of that lookup is read as the same rows and lists");

        // A sentence that says it covers every entry, and of several headings each its own list.
        RowBook lists;
        lists.EndLookup("Pieces; " + std::string(WholeEvery) + ":\n- a" + lists.Add("[[item:1]]") + "\n- b"
            + lists.Add("[[item:2]]") + "\nOthers:\n- c" + lists.Add("[[item:3]]") + "\nSockets; "
            + std::string(WholeEvery) + ":\n- d" + lists.Add("[[item:4]]") + "\n- e" + lists.Add("[[item:5]]") + "\n",
            true);
        RowBook sentence;
        sentence.EndLookup("Found two." + sentence.Add("Two.", RowKind::Verdict, LeadPlace::Among) + "\n- a"
            + sentence.Add("[[item:1]]") + "\nOthers:\n- b" + sentence.Add("[[item:2]]") + "\nOf these "
            + std::string(WholeEvery) + ".\n", true);
        expect(lists.Wholes() == std::vector<std::vector<std::size_t>>({ { 1, 2 }, { 4, 5 } })
            && sentence.Wholes() == std::vector<std::vector<std::size_t>>({ { 2, 3 } })
            && sentence.Pinned() == sentence.Wholes(),
            "each list whose heading says so is whole, a sentence says it of every entry, and no conclusion is one");

        RowBook hidden;
        hidden.BeginLookup("find items", "{}");
        hidden.BeginList({});
        hidden.Add("[[item:1]]");
        hidden.Add("[[item:2]]");
        hidden.Hide(2);
        hidden.EndLookup({}, true);
        expect(hidden.Lists().size() == 1 && hidden.Lists().front().Members == std::vector<std::size_t>{ 1 }
            && hidden.ListOf(1) == 1 && hidden.LookupOf(1) == 1 && hidden.Lookups().front().Rows.size() == 1,
            "a withdrawn row is no entry of its list any more");
    }

    // What an answer was about, for the next question: the rows of four recorded answers.
    {
        auto const brief = [](AnswerHeads const& heads)
        {
            std::string out = std::to_string(heads.Goal) + "|" + heads.Thing + "|" + heads.Place + "|";
            for (std::string const& entry : heads.Entries)
                out += entry;

            return out;
        };
        RowBook log;
        log.BeginLookup("find quests", "{}");
        log.Add("None is ready. You are in [[loc:267:62.7:19.2:Tarren Mill]]; next is [[quest:7321]].",
            RowKind::Verdict);
        log.Add("[[quest:7321]][[loc:267:68.1:19.2:>171 yd E;Hillsbrad]]: loot [[item:3712]] from [[npc:2408]].");
        log.Add("[[quest:567]]: kill [[npc:2451]] in [[loc:267:35.9:46.6:Hillsbrad Fields]].");
        log.AddOpening(1, { "[[quest:7321]]", 0, {} });
        log.AddOpening(2, { "[[quest:7321]]", 0, {} });
        log.AddOpening(3, { "[[quest:567]]", 0, {} });
        log.EndLookup({}, true);
        expect(brief(HeadsOf(log, 1, { 1, 2, 3 }))
                == "0|[[quest:7321]]|[[loc:267:68.1:19.2:>171 yd E;Hillsbrad]]|[[quest:7321]][[quest:567]]"
            && brief(HeadsOf(log, 0, { 3, 2 })) == "0|||[[quest:567]][[quest:7321]]",
            "a quest log is about the quest it names, and lists its quests, not what they ask for");

        RowBook flights;
        flights.BeginLookup("route", "{}");
        flights.Add("From [[loc:1519:71.0:72.9:Stormwind]] the flights lead to 2 flight points.", RowKind::Verdict);
        flights.Add("[[loc:33:27.5:77.7:Booty Bay]] is not discovered yet: talk to [[npc:2859]] there first.");
        flights.Add("[[loc:10:77.6:44.4:Darkshire]] is not discovered yet: talk to [[npc:2409]] there first.");
        flights.AddOpening(2, { "[[npc:2859]]", 0, {} });
        flights.AddOpening(3, { "[[npc:2409]]", 0, {} });
        flights.EndLookup({}, true);
        expect(brief(HeadsOf(flights, 1, { 1, 2, 3 })) == "0||[[loc:1519:71.0:72.9:Stormwind]]|"
                "[[loc:33:27.5:77.7:Booty Bay]][[loc:10:77.6:44.4:Darkshire]]",
            "a row that opens with a place is about that place, not about who stands there");

        RowBook near;
        near.BeginLookup("nearby", "{}");
        near.Add("[[npc:352]][[loc:1519:71.0:72.5:>632 yd W;Stormwind City]] stands nearest.", RowKind::Verdict);
        near.Add("[[npc:523]] stands in Westfall.");
        near.AddOpening(1, { "[[npc:352]]", 0, {} });
        near.AddOpening(2, { "[[npc:523]]", 0, {} });
        near.EndLookup({}, true);
        expect(brief(HeadsOf(near, 1, { 1, 2 })) == "0|[[npc:352]]|[[loc:1519:71.0:72.5:>632 yd W;Stormwind City]]|"
                "[[npc:352]][[npc:523]]",
            "the nearest that opens a list of NPCs is the first of them");

        near.Extend(2, "Where you stand with it: [[warn:needs level 77]].");
        near.Extend(9, "Nothing.");
        expect(near.Size() == 2 && *near.Find(1) == "[[npc:352]][[loc:1519:71.0:72.5:>632 yd W;Stormwind City]] stands "
                "nearest." && *near.Find(2) == "[[npc:523]] stands in Westfall. Where you stand with it: [[warn:needs "
                "level 77]].",
            "a sentence on what bars the character goes behind the row it is about, and nowhere else");

        // The dungeon a list opens with has an entry, which the opening row has said already; so has the zone to go to.
        RowBook picks;
        picks.BeginLookup("explain dungeon", "{}");
        picks.Add("[[dungeon:8]] fits level 20 best.", RowKind::Verdict);
        for (std::string const id : { "8", "6", "1" })
        {
            picks.Add("[[dungeon:" + id + "]] is a dungeon for 5 players.");
            picks.AddOpening(picks.Size(), { "[[dungeon:" + id + "]]", 0, {} });
        }

        picks.EndLookup({}, true);
        picks.BeginLookup("explain zone", "{}");
        picks.Add("Go to [[loc:44:50.0:50.0:Redridge]].", RowKind::Verdict);
        picks.Add("[[loc:44:50.0:50.0:Redridge]] is for levels 16-25.");
        picks.Add("[[loc:11:50.0:50.0:Wetlands]] is for levels 20-30.");
        picks.EndLookup({}, true);
        expect(brief(HeadsOf(picks, 1, { 1, 3, 4 })) == "0|[[dungeon:8]]||[[dungeon:8]][[dungeon:6]][[dungeon:1]]"
            && brief(HeadsOf(picks, 5, { 5, 7 }))
                == "0||[[loc:44:50.0:50.0:Redridge]]|[[loc:44:50.0:50.0:Redridge]][[loc:11:50.0:50.0:Wetlands]]"
            && brief(HeadsOf(picks, 1, { 1, 7 })) == "0|[[dungeon:8]]||[[loc:11:50.0:50.0:Wetlands]]",
            "the pick an opening row describes is the first of its list, though its own entry stays away");

        RowBook drops;
        drops.BeginLookup("explain loot", "{}");
        drops.Add("[[item:5202]] has a chance of 30%.");
        drops.Add("[[npc:639]] in [[dungeon:6]] drops [[item:5193]] and 2 more.", RowKind::Verdict);
        drops.Add("[[item:5191]] has a chance of 20%.");
        drops.AddOpening(1, { "[[item:5202]]", 0, {} });
        drops.AddOpening(2, { "[[npc:639]]", 0, {} });
        drops.AddOpening(3, { "[[item:5191]]", 0, {} });
        drops.AddNamed(2, { "[[item:5193]]" });
        drops.Reorder(0, { 2, 1, 3 });
        drops.EndLookup({}, true);
        RowBook dropsAgain;
        dropsAgain.Load(drops.All());
        dropsAgain.LoadMeta(drops.Meta());
        expect(brief(HeadsOf(drops, 1, { 1, 2, 3 }))
                == "0|[[npc:639]]||[[item:5193]][[item:5202]][[item:5191]]"
            && brief(HeadsOf(dropsAgain, 1, { 1, 3 })) == "0|[[npc:639]]||[[item:5193]][[item:5191]]"
            && brief(HeadsOf(drops, 2, { 2, 3 })) == "0|[[item:5202]]||[[item:5202]][[item:5191]]",
            "an entry that only the opening row names is the first of what the answer listed");

        RowBook way;
        way.BeginLookup("route", "{}");
        way.NoteAbout("area 405", 2);
        way.Add("It is a long walk over [[loc:406:65.5:32.4:Stonetalon Mountains]]: go on foot to"
            "[[loc:405:73.5:9.0:>2930 yd SW;Desolace]]", RowKind::Verdict);
        way.Add("From [[loc:1657:29.1:41.2:Darnassus]] take the ship.");
        way.EndLookup({}, true);
        RowBook door;
        door.BeginLookup("route", "{}");
        door.NoteAbout("map 36", 2);
        door.Add("It is a long walk over [[loc:12:25.6:52.4:Elwynn Forest]].", RowKind::Verdict);
        door.Add("[[dungeon:6]] is entered in [[loc:40:38.0:77.5:Westfall]].");
        door.AddOpening(2, { "[[dungeon:6]]", 0, {} });
        door.EndLookup({}, true);
        expect(brief(HeadsOf(way, 1, { 1, 2 })) == "405|||"
            && brief(HeadsOf(door, 1, { 1, 2 })) == "0|[[dungeon:6]]|[[loc:40:38.0:77.5:Westfall]]|",
            "a way is about where it leads, not about the land it leads over, and its steps are no list");
    }

    expect(RepeatsRow("Lunar Festival starts in 42 days and lasts 14 days.",
               "Not running: it starts in 42 days and lasts 14 days.")
        && !RepeatsRow("It costs 2200 points.", "Not running: it starts in 42 days and lasts 14 days.")
        && !RepeatsRow("Its vendors stand in every capital.", "Not running: it starts in 42 days and lasts 14 days."),
        "a sentence repeats a row when it states facts and every one of them is in the row");

    // Putting an answer together (AICompanionCompose.cpp).
    ComposeSelfTests(expect);

    // Finding a thing by its name (AICompanionNames.cpp).
    std::size_t namesPassed = 0;
    for (std::string& failure : RunNameSelfTests(namesPassed))
        failures.push_back(std::move(failure));

    passed += namesPassed;
    return failures;
}
}
