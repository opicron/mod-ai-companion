/* SPDX-License-Identifier: GPL-2.0-or-later */

#include <set>
#include "AICompanionChecks.h"
#include "AICompanionCompose.h"
#include "AICompanionNames.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <initializer_list>
#include <nlohmann/json.hpp>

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

// A line of a lookup result that states a verdict the server worked out.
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
        { "chat_template_kwargs", "stream_options", "temperature", "max_tokens" };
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
    // Right behind a primer of the same start another one has nothing to add.
    bool const send = wants && !_sending && (_asked || !_worked || !same);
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

// The link a row is about, for a handle used inside a sentence; empty when it starts with text.
// A row starts with its subject: where that thing stands (a waypoint) comes right after it.
bool IsStyleMarker(std::string_view marker)
{
    return StartsWith(marker, "[[dim:") || StartsWith(marker, "[[good:") || StartsWith(marker, "[[warn:")
        || StartsWith(marker, "[[bad:") || StartsWith(marker, "[[money:");
}

// A waypoint ("[[loc:405:21.6:74.0:>211 yd SW;Shadowprey Village]]") says where the thing in front of it
// stands. It is drawn as nothing (the addon makes it the click of the link before it), so in a sentence it
// names nothing: "R2 is the flight to Orgrimmar" read "is the flight to Orgrimmar".
bool IsWaypoint(std::string_view marker)
{
    std::string_view const body = marker.substr(0, marker.find("]]"));
    return StartsWith(body, "[[loc:") && body.find(":>") != std::string_view::npos;
}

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
// "Cooking" of "Cooking (yours: 165): ..."), which names the row in a sentence: a faction or a profession is no
// link, and a sentence that named such a row by its code was lost. Empty for a row that holds a link, opens
// with none, or opens with more than a name.
std::string_view RowLabel(std::string const& row)
{
    for (std::size_t at = row.find("[["); at != std::string::npos; at = row.find("[[", at + 2))
    {
        std::string_view const marker = std::string_view(row).substr(at);
        if (!(StartsWith(marker, "[[dim:") || StartsWith(marker, "[[good:") || StartsWith(marker, "[[warn:")
              || StartsWith(marker, "[[bad:") || StartsWith(marker, "[[money:")))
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
                    !(StartsWith(marker, "[[dim:") || StartsWith(marker, "[[good:") || StartsWith(marker, "[[warn:")
                        || StartsWith(marker, "[[bad:") || StartsWith(marker, "[[money:")))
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
                bool const style = StartsWith(marker, "[[dim:") || StartsWith(marker, "[[good:")
                    || StartsWith(marker, "[[warn:") || StartsWith(marker, "[[bad:") || StartsWith(marker, "[[money:");
                if (!style && !(realLinks && IsWaypoint(marker)))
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

        out += link;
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

std::string RowBook::Add(std::string line, RowKind kind)
{
    _rows.push_back(std::move(line));
    std::size_t const number = _rows.size();
    // Kinds and lists are kept only once something was said about them: a book that is given plain rows and
    // nothing else stays as small as it was.
    if (kind != RowKind::Plain || _openLookup || !_kinds.empty())
    {
        GrowMeta();
        _kinds[number - 1] = kind;
        _lookupOf[number - 1] = _openLookup;
        _listOf[number - 1] = _openList;
        if (_openList && kind == RowKind::Plain)
            _lists[_openList - 1].Members.push_back(number);
        else if (_openList && kind == RowKind::Header)
            _lists[_openList - 1].Head = number;
    }

    return std::string(RowTag) + "R" + std::to_string(number);
}

void RowBook::AddMore(std::size_t number, std::string more)
{
    if (number >= 1 && number <= _rows.size() && !more.empty())
        _more[number] = std::move(more);
}

std::string const& RowBook::MoreOf(std::size_t number) const
{
    static std::string const none;
    auto const found = _more.find(number);
    return found == _more.end() || !Find(number) ? none : found->second;
}

void RowBook::DropPart(std::size_t from, std::string_view part)
{
    std::string const piece = "  " + std::string(part);
    // In a row written as a sentence the part stands behind a comma: ", [part]." or ", [part], more".
    std::string const clause = ", " + std::string(part);
    for (std::size_t i = from; i < _rows.size(); ++i)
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
        std::size_t const tag = line.rfind(RowTag);
        if (tag == std::string_view::npos)
        {
            if (!line.empty() && line.back() == ':' && (!sections.back().Leads.empty() || !sections.back().Others.empty()))
                sections.emplace_back();

            continue;
        }

        std::size_t number = 0;
        std::size_t length = 0;
        if (!ReadHandle(line.substr(tag + RowTag.size()), number, length) || !Find(number))
            continue;

        // A verdict that says no to the question goes first whatever else is shown.
        if (IsVerdictLine(line) && line.find("(this says no; the server shows it first)") != std::string_view::npos)
        {
            _leads.push_back({ number, {}, true, true });
            continue;
        }

        (IsVerdictLine(line) ? sections.back().Leads : sections.back().Others).push_back(number);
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

namespace
{
// Whether a lookup result says somewhere that its entries, or those of one of its lists, are the whole answer.
bool SaysWhole(std::string_view result)
{
    return std::any_of(WholeMarks.begin(), WholeMarks.end(),
        [result](std::string_view mark) { return result.find(mark) != std::string_view::npos; });
}
}

void RowBook::NotePinned(std::string_view result)
{
    if (!SaysWhole(result))
        return;

    // Said in the heading of a list ("Items that need Revered ... show every one:"), it covers that
    // list only: what follows under another heading (the kills that give standing) is not part of it.
    std::size_t from = 0;
    std::size_t to = result.size();
    for (std::string_view const phrase : WholeMarks)
    {
        std::size_t const at = result.find(phrase);
        if (at == std::string_view::npos)
            continue;

        std::size_t const lineEnd = std::min(result.find('\n', at), result.size());
        std::string_view const line = Trimmed(result.substr(at, lineEnd - at));
        if (line.empty() || line.back() != ':')
            break;

        from = lineEnd;
        for (std::size_t start = lineEnd + 1; start < result.size();)
        {
            std::size_t const end = std::min(result.find('\n', start), result.size());
            std::string_view const next = Trimmed(result.substr(start, end - start));
            if (!next.empty() && next.back() == ':' && next.find(RowTag) == std::string_view::npos)
            {
                to = start;
                break;
            }

            start = end + 1;
        }

        break;
    }

    std::vector<std::size_t> group;
    for (std::size_t tag = result.find(RowTag, from); tag != std::string_view::npos && tag < to;
         tag = result.find(RowTag, tag + 1))
    {
        std::size_t number = 0;
        std::size_t length = 0;
        if (ReadHandle(result.substr(tag + RowTag.size()), number, length) && Find(number)
            && std::find(group.begin(), group.end(), number) == group.end())
            group.push_back(number);
    }

    if (group.size() > 1)
        _pinned.push_back(std::move(group));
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

    if (_kinds.empty())
        return;

    // What was registered about a row moves with it: its kind, its lookup, its list.
    GrowMeta();
    std::map<std::size_t, std::size_t> renumbered; // the old number of a row and its new one
    for (std::size_t i = 0; i < order.size(); ++i)
        if (order[i] > from && order[i] <= _rows.size() && from + i < _rows.size())
            renumbered.emplace(order[i], from + i + 1);

    std::vector<RowKind> const kinds = _kinds;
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

namespace
{
// How many entries a lookup says it did not write of the list above this line: "- (14 more not listed)", with a
// remark behind a semicolon in some. 0 for any other line, also for one that counts entries of another kind ("- (3
// more not listed, no way to the item ...)").
std::size_t UnlistedOn(std::string_view line)
{
    constexpr std::string_view Open = "- (";
    constexpr std::string_view Unlisted = " more not listed";
    line = Trimmed(line);
    if (!StartsWith(line, Open))
        return 0;

    line.remove_prefix(Open.size());
    std::size_t const digits = std::min(line.find_first_not_of("0123456789"), line.size());
    std::size_t const end = digits + Unlisted.size();
    if (!digits || digits > 6 || line.compare(digits, Unlisted.size(), Unlisted) != 0 || end >= line.size()
        || (line[end] != ')' && line[end] != ';'))
        return 0;

    return std::stoul(std::string(line.substr(0, digits)));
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

        std::size_t number = 0;
        std::size_t length = 0;
        if (!IsVerdictLine(line) && ReadHandle(line.substr(tag + RowTag.size()), number, length))
            kept.push_back(number);
    }

    close();
}

// Two parts of the note KeepTopRows writes under a list it cut, by which CodelessView knows the note again: what
// follows the number of entries left without a code, and what follows the number of entries not kept at all.
constexpr char const* CutNote = " of the entries above have no handle";
constexpr char const* UnlistedNote = " more are not listed.";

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

    std::size_t sections = 0;
    bool counted = false;
    for (std::size_t start = 0; start < result.size();)
    {
        std::size_t const end = std::min(result.find('\n', start), result.size());
        std::string_view const line = std::string_view(result).substr(start, end - start);
        start = end + 1;
        if (opensSection(line))
            counted = false;
        else if (!counted && line.find(RowTag) != std::string_view::npos && !IsVerdictLine(line))
        {
            counted = true;
            ++sections;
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
        }

        std::size_t const tag = line.rfind(RowTag);
        // A verdict's row is no entry of the list: it is never cut and takes no place among the top ones
        // (the verdicts of a rare list stand after forty rares).
        if (tag != std::string_view::npos && IsVerdictLine(line))
        {
            out.append(line);
            out += '\n';
            continue;
        }

        if (tag != std::string_view::npos && ++shown > max)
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
        out += "(" + std::to_string(std::min(hidden, MaxHiddenLinesKept)) + CutNote
            + (ranked && sections <= 1 ? ": they rank lower" : "")
            + ". Only entries with a handle can be shown as entries; the others may be counted or named in the sentence."
            + (hidden > MaxHiddenLinesKept ? " " + std::to_string(hidden - MaxHiddenLinesKept) + UnlistedNote
                                           : std::string())
            + ")\n";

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
            digits(body.substr(colon + 1));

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
    if (kind == "dim" || kind == "good" || kind == "warn" || kind == "bad" || kind == "money")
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
        _adopted.resize(_rows.size(), false);
        _lookupOf.resize(_rows.size(), 0);
        _listOf.resize(_rows.size(), 0);
    }
}

RowKind RowBook::KindOf(std::size_t row) const
{
    return row >= 1 && row <= _kinds.size() ? _kinds[row - 1] : RowKind::Plain;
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

void RowBook::NoteReadFirst(std::size_t entries)
{
    if (_openLookup)
        _lookups[_openLookup - 1].ReadFirst = entries;
}

void RowBook::NoteOffer()
{
    if (_openLookup)
        _lookups[_openLookup - 1].Offer = true;
}

std::string RowBook::EndLookup(std::string result, bool usable)
{
    if (!_openLookup)
        BeginLookup({}, {});

    _lookups[_openLookup - 1].Usable = usable;
    AdoptMarkers(result);
    CloseLookup();
    return result;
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

std::size_t RowBook::AdoptMarkers(std::string_view result)
{
    // A result handed over outside any lookup (a recording made before lookups were announced) is a lookup
    // of its own.
    if (!_openLookup)
    {
        BeginLookup({}, {});
        std::size_t const adopted = AdoptMarkers(result);
        CloseLookup();
        return adopted;
    }

    GrowMeta();
    std::uint16_t const number = _openLookup;
    std::size_t const before = _lookups[number - 1].Adopted.Sum();
    bool const ownLists = _lookups[number - 1].OwnLists;

    // The rows of each section (a line without a handle that ends in a colon opens one, as NoteLeads and
    // KeepTopRows read it) and the verdict rows that stand in it.
    struct Section
    {
        std::vector<std::size_t> Leads;
        std::vector<std::size_t> Others;
        std::size_t              Head = 0; // the verdict row marked as the head of its entries
        std::size_t              Unlisted = 0; // entries its lookup says it did not write (UnlistedOn)
        bool                     Headed = false;
    };
    std::vector<Section> sections(1);
    std::vector<std::size_t> all;                    // the plain rows, in the order of the text
    std::vector<std::size_t> nos;
    std::map<std::size_t, std::size_t> plainBefore;  // a verdict row and how many plain rows stand above its line
    for (std::size_t start = 0; start < result.size();)
    {
        std::size_t const end = std::min(result.find('\n', start), result.size());
        std::string_view const line = Trimmed(result.substr(start, end - start));
        start = end + 1;
        std::size_t const tag = line.rfind(RowTag);
        if (tag == std::string_view::npos)
        {
            if (!line.empty() && line.back() == ':')
            {
                if (!sections.back().Leads.empty() || !sections.back().Others.empty())
                    sections.emplace_back();

                sections.back().Headed = true;
            }
            else
                sections.back().Unlisted += UnlistedOn(line);

            continue;
        }

        // Every row the text names is a row of this lookup, also where a replay loaded the rows beforehand.
        for (std::size_t const handle : HandlesOnLine(line))
            if (Find(handle))
                _lookupOf[handle - 1] = number;

        // As the readers before it, the line's last handle is the entry's own.
        std::size_t row = 0;
        std::size_t length = 0;
        if (!ReadHandle(line.substr(tag + RowTag.size()), row, length) || !Find(row))
            continue;

        // The marker counts only where a line begins with it, and only for a row whose lookup did not say
        // what it is.
        if (IsVerdictLine(line) && _kinds[row - 1] == RowKind::Plain)
        {
            bool const no = line.find(SaysNoMark) != std::string_view::npos;
            _kinds[row - 1] = no ? RowKind::No : RowKind::Verdict;
            _adopted[row - 1] = true;
            ++(no ? _lookups[number - 1].Adopted.Nos : _lookups[number - 1].Adopted.Verdicts);
            if (std::uint16_t const list = _listOf[row - 1])
            {
                std::vector<std::size_t>& members = _lists[list - 1].Members;
                members.erase(std::remove(members.begin(), members.end(), row), members.end());
            }
        }

        switch (_kinds[row - 1])
        {
            case RowKind::No:
                nos.push_back(row);
                break;
            case RowKind::Verdict:
                sections.back().Leads.push_back(row);
                plainBefore[row] = all.size();
                if (line.find(HeadMark) != std::string_view::npos)
                    sections.back().Head = row;

                break;
            case RowKind::Header:
                break;
            case RowKind::Plain:
                sections.back().Others.push_back(row);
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

    // A result that says its entries are the whole answer: said in the heading of a list it covers that
    // list, said anywhere else every entry of the result (the phrase may stand above its entries or below
    // them). Verdict rows are no entries: they come with the rows they stand over.
    if (!ownLists && SaysWhole(result))
    {
        std::size_t from = 0;
        std::size_t to = result.size();
        for (std::string_view const phrase : WholeMarks)
        {
            std::size_t const at = result.find(phrase);
            if (at == std::string_view::npos)
                continue;

            std::size_t const lineEnd = std::min(result.find('\n', at), result.size());
            std::string_view const line = Trimmed(result.substr(at, lineEnd - at));
            if (line.empty() || line.back() != ':')
                break;

            from = lineEnd;
            for (std::size_t start = lineEnd + 1; start < result.size();)
            {
                std::size_t const end = std::min(result.find('\n', start), result.size());
                std::string_view const next = Trimmed(result.substr(start, end - start));
                if (!next.empty() && next.back() == ':' && next.find(RowTag) == std::string_view::npos)
                {
                    to = start;
                    break;
                }

                start = end + 1;
            }

            break;
        }

        std::vector<std::size_t> group;
        std::size_t named = 0;
        for (std::size_t tag = result.find(RowTag, from); tag != std::string_view::npos && tag < to;
             tag = result.find(RowTag, tag + 1))
        {
            std::size_t row = 0;
            std::size_t length = 0;
            if (!ReadHandle(result.substr(tag + RowTag.size()), row, length) || !Find(row))
                continue;

            ++named;
            if (_kinds[row - 1] == RowKind::Plain && std::find(group.begin(), group.end(), row) == group.end())
                group.push_back(row);
        }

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
            ++_lookups[number - 1].Adopted.Wholes;
        }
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
    return _lookups[number - 1].Adopted.Sum() - before;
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
    // whatever the answer shows, it shows something of that lookup or nothing at all. Verdicts adopted from
    // marker text are left out: among them are lines that only head a list ("this is the stock of ...").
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
            if (!Find(row) || KindOf(row) != RowKind::Verdict || Adopted(row) || LookupOf(row) != only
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
    for (std::size_t row = 1; row <= _rows.size(); ++row)
        kinds += letters[static_cast<std::size_t>(KindOf(row))];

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
            { "scored", lookup.Scored }, { "nearest", lookup.Nearest },
            { "adopted", { { "verdicts", lookup.Adopted.Verdicts }, { "nos", lookup.Adopted.Nos },
                           { "wholes", lookup.Adopted.Wholes }, { "sections", lookup.Adopted.Sections } } } });
        if (lookup.ReadFirst)
            lookups.back()["read_first"] = *lookup.ReadFirst;

        if (lookup.Offer)
            lookups.back()["offer"] = true;
    }

    nlohmann::json lists = nlohmann::json::array();
    for (List const& list : _lists)
        lists.push_back({ { "lookup", list.Lookup }, { "head", list.Head }, { "members", list.Members },
            { "hidden", list.Hidden }, { "counted", list.Counted }, { "whole", list.Spec.Whole },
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

    return { { "v", 1 }, { "kinds", kinds }, { "adopted", adopted }, { "lookup_of", lookupOf },
        { "list_of", listOf }, { "lookups", lookups }, { "lists", lists }, { "wholes", _wholes }, { "over", over },
        { "pinned", _pinned }, { "leads", leads }, { "cuts", cuts },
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
            if (field(entry, "read_first"))
                lookup.ReadFirst = number(entry, "read_first");

            lookup.Offer = flag(entry, "offer", false);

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
    std::string_view rest = _kept;

    // The same answer written twice, a draft and then the answer ("The defense cap is 540... / The defense cap
    // for tanking is 540..."): of two paragraphs in a row that share most of their words, the later one stays.
    auto const wordsOf = [](std::string_view text)
    {
        std::set<std::string> words;
        std::string word;
        for (std::size_t i = 0; i <= text.size(); ++i)
        {
            char const c = i < text.size() ? text[i] : ' ';
            if (std::isalnum(static_cast<unsigned char>(c)))
                word += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            else
            {
                if (word.size() >= 4)
                    words.insert(word);

                word.clear();
            }
        }

        return words;
    };

    std::string out;
    for (;;)
    {
        std::size_t const gap = rest.find("\n\n");
        if (gap == std::string_view::npos)
            break;

        std::size_t const nextStart = rest.find_first_not_of('\n', gap);
        if (nextStart == std::string_view::npos)
            break;

        std::string_view const first = rest.substr(0, gap);
        std::size_t const nextEnd = std::min(rest.find("\n\n", nextStart), rest.size());
        std::string_view const second = rest.substr(nextStart, nextEnd - nextStart);
        std::set<std::string> const a = wordsOf(first);
        std::set<std::string> const b = wordsOf(second);
        std::size_t const shared = static_cast<std::size_t>(std::count_if(a.begin(), a.end(),
            [&b](std::string const& word) { return b.count(word) != 0; }));
        // Rows are not prose: a paragraph with an entry in it is never taken for a draft.
        bool const prose = first.find("[[") == std::string_view::npos && second.find("[[") == std::string_view::npos;
        if (prose && a.size() >= 6 && b.size() >= 6 && shared * 10 >= std::min(a.size(), b.size()) * 6)
        {
            Drop(first);
            rest = rest.substr(nextStart);
            continue;
        }

        out += std::string(rest.substr(0, nextStart));
        rest = rest.substr(nextStart);
    }

    out += std::string(rest);
    _kept.clear();
    return out;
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
            // A waypoint, "loc:440:51.2:28.7:>193 yd SW;Gadgetzan": the distance as plain words,
            // and the place after it when it has a map position.
            std::string_view const rest = body.substr(colon + 2);
            out += "[[dim:" + std::string(Trimmed(rest.substr(0, rest.find(';')))) + "]]";
            if (body.substr(0, colon).find(":0:0") == std::string_view::npos)
                out += "  [[" + std::string(body.substr(0, colon)) + "]]";
        }
        else
            out += "[[dim:" + std::string(Trimmed(body.substr(colon + 1))) + "]]  [["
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
    static constexpr std::array<std::string_view, 13> kinds =
        { "item", "quest", "npc", "dungeon", "object", "spell", "member", "loc", "dim", "good", "warn", "bad",
          "money" };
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
// ("loc:440:51.0:29.3:>2706 yd S;Gadgetzan") says how far the place is, then the name of the area.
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
    place.Label = Trimmed(body.substr(yEnd + 1));
    if (StartsWith(place.Label, ">"))
    {
        place.Waypoint = true;
        std::size_t const area = place.Label.find(';');
        place.Label = area == std::string_view::npos ? std::string_view() : Trimmed(place.Label.substr(area + 1));
    }

    return true;
}

// A row for a reader that sees no links: a place the row labels stands in it by its name, in the square
// brackets a row's plain words put around a link ("[[loc:15:42.9:72.4:Mudsprocket]]" reads "[Mudsprocket]").
// A waypoint is what a click on the row's own link does and stays for `plain` to drop; in a row that links
// no such thing it is the place itself.
std::string NamedPlaces(std::string const& row)
{
    bool linksThing = false;
    for (char const* thing : { "[[npc:", "[[object:", "[[dungeon:", "[[quest:" })
        linksThing = linksThing || row.find(thing) != std::string::npos;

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
        if (ReadPlace(std::string_view(row).substr(i + 2, close - i - 2), place) && !place.Label.empty()
            && !(place.Waypoint && (linksThing || !place.OnMap)))
        {
            // A waypoint is written right behind the word before it.
            if (place.Waypoint && !out.empty() && out.back() != ' ')
                out += ' ';

            out += "[" + std::string(place.Label) + "]";
        }
        else
            out.append(row, i, close + 2 - i);

        i = close + 2;
    }

    return out;
}

// How a result KeepTopRows cut is given to a model that writes the whole answer itself.
struct ListRead
{
    bool                  Single = false;    // the result is one list, not sections
    bool                  Nearest = false;   // it holds the nearest few of many (RowBook::NoteNearest)
    bool                  PicksOnly = false; // no list of it is given further than its last entry with a row
    std::set<std::size_t> Unread;            // where the lines begin that are left out
    std::size_t           UnreadEntries = 0; // how many of those are entries
    std::size_t           Plain = 0;         // the entries without a row that a list cut so holds all the same
};

// The most entries a cut list, or a section of a result, may have for the model to read those without a row too. In
// 475 recorded answers the lists of up to 21 (flight points, the quests of a zone, the herbs and ores of one) were
// retold well; of 26 to 46 creatures or quests every one was given a line, and no such answer was good.
constexpr std::size_t MaxWholeListRead = 24;

std::size_t ThingIdLength(std::string_view text, std::size_t at);
bool HoldsName(std::string_view text, std::vector<std::string> const& linked, std::string const& name,
    std::string_view results = {});

// `named`: whether the question names something a line links. Such an entry is read, however far down it stands.
ListRead ReadList(std::string_view result, RowBook const& rows, std::function<bool(std::string_view line)> const& named)
{
    ListRead read;
    std::size_t const note = result.find(CutNote);
    if (note == std::string_view::npos)
        return read;

    struct Section
    {
        std::vector<std::size_t> Picks;  // the rows of its entries
        std::vector<std::size_t> Behind; // where the lines of the entries behind the last of those begin
    };
    std::vector<Section> sections(1);
    std::vector<std::size_t> entries; // where each entry of the result begins
    bool const ranked = result.substr(note, result.find('\n', note) - note).find("they rank lower")
        != std::string_view::npos;
    auto const lineAt = [result](std::size_t start)
        { return result.substr(start, std::min(result.find('\n', start), result.size()) - start); };
    for (std::size_t start = 0; start < note; start += lineAt(start).size() + 1)
    {
        std::string_view const line = Trimmed(lineAt(start));
        std::size_t const tag = line.rfind(RowTag);
        std::size_t number = 0;
        std::size_t length = 0;
        if (tag != std::string_view::npos && !IsVerdictLine(line)
            && ReadHandle(line.substr(tag + RowTag.size()), number, length))
        {
            sections.back().Picks.push_back(number);
            sections.back().Behind.clear();
            entries.push_back(start);
        }
        // Sections as KeepTopRows reads them. It ranks one list only, whatever headings stand in that.
        else if (!ranked && tag == std::string_view::npos && line.ends_with(':'))
            sections.emplace_back();
        else if (StartsWith(line, "- "))
        {
            sections.back().Behind.push_back(start);
            entries.push_back(start);
        }
    }

    auto const first = std::find_if(sections.begin(), sections.end(),
        [](Section const& section) { return !section.Picks.empty(); });
    if (first == sections.end())
        return read;

    // What the server counted of a section: the lists it noted, and the entries those hide.
    auto const countOf = [&rows](Section const& section, std::size_t& lists)
    {
        std::size_t hidden = 0;
        for (RowBook::Cut const& cut : rows.Cuts())
            if (std::find_first_of(cut.Kept.begin(), cut.Kept.end(), section.Picks.begin(), section.Picks.end())
                != cut.Kept.end())
            {
                ++lists;
                hidden += cut.Hidden;
            }

        return hidden;
    };
    std::size_t lists = 0;
    countOf(*first, lists);
    std::size_t const number = rows.LookupOf(first->Picks.front());
    RowBook::Lookup const* const lookup = number && number <= rows.Lookups().size() ? &rows.Lookups()[number - 1]
                                                                                   : nullptr;
    read.Single = lists <= 1 && ranked;
    read.Nearest = read.Single && lookup && lookup->Nearest;
    // A list that says it is the whole answer, or was asked for whole, is read whole.
    if (SaysWhole(result) || (ranked && !read.Single))
        return read;

    bool const inTurn = lookup && lookup->ReadFirst;
    // Behind here a list in turn is read by its rows.
    std::size_t const later = !inTurn ? 0 : *lookup->ReadFirst < entries.size() ? entries[*lookup->ReadFirst] : note;
    bool cut = false;
    bool whole = false; // a list that goes on behind its picks is given whole
    for (Section const& section : sections)
    {
        std::size_t noted = 0;
        std::size_t const size = section.Picks.size() + std::max(countOf(section, noted), section.Behind.size());
        if (section.Picks.empty() || (!read.Nearest && !inTurn && size <= MaxWholeListRead))
        {
            whole = whole || !section.Behind.empty();
            continue;
        }

        cut = true;
        // The entries the question names. When those make a long list again, it names what the list is about (the
        // worn item every line is compared with), and no entry of it.
        std::set<std::size_t> asked;
        for (std::size_t const start : section.Behind)
            if (!read.Nearest && named && named(lineAt(start)))
                asked.insert(start);

        if (section.Picks.size() + asked.size() > MaxWholeListRead)
            asked.clear();

        for (std::size_t const start : section.Behind)
            if (start < later || asked.contains(start))
                ++read.Plain;
            else
            {
                read.Unread.insert(start);
                // (The line that says how many the lookup did not write is no entry.)
                read.UnreadEntries += StartsWith(Trimmed(lineAt(start)), "- (") ? 0 : 1;
            }
    }

    read.PicksOnly = cut && !whole;
    return read;
}

// The note KeepTopRows writes under a list it cut, for a reader that sees no codes: the server's count of the
// entries. `picked` is how many entries of the result have a row, and so open with the row's words. `counted` is
// how many more the server counts behind those, the number a row answer shows as "(N more not shown)": a lookup
// that wrote only the first of its entries counts more of them than its text has lines. 0 when the server kept
// no count: the lines are counted then. Of one list only the count that is true of all of it is given, never what
// a part of it comes to: the model passed the parts on ("34 more", with 58 left). How many an answer leaves out the
// server writes itself (CountLists).
std::string CountNote(std::string const& note, std::size_t picked, std::size_t counted, ListRead const& read)
{
    if (read.Nearest)
        return "(The " + std::to_string(picked) + " above are the nearest and the answer: say nothing of how many more "
               "there are.)";

    std::string const total = "(Counted by the server: " + std::to_string(picked + counted) + " entries in all; ";
    std::string const rest = " How many more there are than you give, the server writes under your answer: do not "
                             "write that number.)";
    if (read.PicksOnly)
        return (counted ? total + "the " : std::string("(The ")) + std::to_string(picked + read.Plain)
            + " above are the server's picks for the player and all that the answer lists."
            + (counted ? rest : std::string(" The others rank lower: write no number of them.)"));

    if (read.Single && counted)
        return total + std::to_string(picked) + " of them open with the server's line for the player, the others are "
            "plain lines, which rank lower." + rest;

    auto const numberBefore = [&note](std::size_t end)
    {
        std::size_t number = 0;
        std::size_t digits = end;
        while (digits && IsDigit(note[digits - 1]))
            --digits;

        for (; digits < end; ++digits)
            number = number * 10 + static_cast<std::size_t>(note[digits] - '0');

        return number;
    };

    std::size_t const plainLines = numberBefore(note.find(CutNote));
    std::size_t const given = plainLines - std::min(plainLines, read.UnreadEntries);
    std::size_t const unlisted = note.find(UnlistedNote) == std::string::npos ? 0
                                                                              : numberBefore(note.find(UnlistedNote));
    std::size_t const more = counted ? counted : plainLines + unlisted;
    // A plain line past the count is an entry of another kind, which a lookup lists behind the ones it counts.
    std::size_t const above = std::min(given, more);
    return "(Counted by the server: " + std::to_string(picked + more) + " entries in all; "
        + std::to_string(picked) + " of them open with the server's line for the player, " + std::to_string(above)
        + " more are plain lines" + (note.find("they rank lower") != std::string::npos ? ", which rank lower" : "")
        + (more > above ? ", and " + std::to_string(more - above) + " are not listed here" : std::string()) + "."
        + (read.Unread.empty() ? std::string(")") : rest);
}

// The row of an entry in front of the entry's own line: "<the row in plain words>. Also: <the line>". The
// line keeps its indent and its bullet, a verdict line its opening words up to the colon.
std::string WithRowWords(std::string const& line, std::string const& shows)
{
    std::size_t text = std::min(line.find_first_not_of(' '), line.size());
    std::string out;
    if (IsVerdictLine(line))
    {
        std::size_t const colon = line.find(':', text + VerdictPrefix.size());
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

    std::string_view const own = Trimmed(std::string_view(line).substr(text));
    return own.empty() ? out : out + " Also: " + std::string(own);
}
}

std::string CodelessView(std::string_view result, RowBook const* rows,
    std::function<std::string(std::string const& row)> const& plain, std::string_view question,
    LinkNameOf const& nameOf)
{
    // Whether the question holds the name of a thing that a line links: the game's names, no other word is read.
    std::string const asked = Lowered(question);
    auto const named = [&asked, &nameOf](std::string_view line)
    {
        std::string const linked = WrapBareIds(std::string(line));
        for (std::size_t at = linked.find("[["); nameOf && at != std::string::npos; at = linked.find("[[", at + 2))
            if (std::size_t const length = ThingIdLength(linked, at + 2);
                length && HoldsName(asked, {}, Lowered(nameOf(std::string_view(linked).substr(at + 2, length)))))
                return true;

        return false;
    };
    ListRead const read = rows ? ReadList(result, *rows, named) : ListRead();
    // The row an entry's line carries the code of: as the readers before it, the last code on the line.
    auto const rowOf = [rows](std::string_view line, std::size_t& number) -> std::string const*
    {
        std::size_t const tag = line.rfind(RowTag);
        std::size_t length = 0;
        return rows && tag != std::string_view::npos && ReadHandle(line.substr(tag + RowTag.size()), number, length)
            ? rows->Find(number) : nullptr;
    };

    std::string out;
    std::vector<std::size_t> picked; // the entries with a row above the present line, since the last count
    for (std::size_t start = 0; start < result.size();)
    {
        std::size_t const end = std::min(result.find('\n', start), result.size());
        std::string line(result.substr(start, end - start));
        bool const lineBreak = end < result.size();
        // An entry behind the picks of a long list, or the line that says how many the lookup did not write.
        bool const unread = read.Unread.contains(start);
        start = end + 1;
        if (unread)
            continue;

        // Beside the rows' words the note stays, as the server's count: the model then need not count entries.
        if (rows && line.find(CutNote) != std::string::npos)
        {
            // What the server itself counted behind those entries, where it kept a count of their lists.
            std::size_t counted = 0;
            for (RowBook::Cut const& cut : rows->Cuts())
                if (std::find_first_of(cut.Kept.begin(), cut.Kept.end(), picked.begin(), picked.end())
                    != cut.Kept.end())
                    counted += cut.Hidden;

            out += CountNote(line, picked.size(), counted, read);
            picked.clear();
            if (lineBreak)
                out += '\n';

            continue;
        }

        // The row as the player reads it, its parts set apart.
        std::string shows;
        std::size_t number = 0;
        if (std::string const* row = rowOf(line, number))
        {
            if (!IsVerdictLine(line))
                picked.push_back(number);

            shows = plain ? std::string(Trimmed(plain(NamedPlaces(*row)))) : std::string();
            for (std::size_t at = shows.find("  "); at != std::string::npos; at = shows.find("  ", at + 3))
                shows.replace(at, 2, " | ");
        }

        // The note under a cut list speaks of codes. What it says beside that is how many entries the text
        // does not hold; when it holds them all, nothing.
        if (line.find(CutNote) != std::string::npos)
        {
            std::size_t const unlisted = line.find(UnlistedNote);
            if (unlisted == std::string::npos)
                continue;

            std::size_t digits = unlisted;
            while (digits && IsDigit(line[digits - 1]))
                --digits;

            line = "(" + line.substr(digits, unlisted - digits) + UnlistedNote + ")";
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
        if (std::size_t const no = line.find(SaysNoMark); no != std::string::npos)
            line.erase(no, SaysNoMark.size() + (line.compare(no + SaysNoMark.size(), 1, " ") == 0 ? 1 : 0));

        if (!shows.empty())
            line = WithRowWords(line, shows);

        out += line;
        if (lineBreak)
            out += '\n';
    }

    return out;
}

namespace
{
// How long the unit of a distance is that starts at `at`, right behind the number: " yards" as a lookup's text has
// it, " yd" as a row has it, and " away" behind either where the distance is said that way. 0 when none starts there.
std::size_t YardsLength(std::string_view text, std::size_t at)
{
    constexpr std::string_view away = " away";
    for (std::string_view const unit : { std::string_view(" yards"), std::string_view(" yd") })
    {
        std::size_t end = at + unit.size();
        if (text.compare(at, unit.size(), unit) != 0 || (end < text.size() && IsWord(text[end])))
            continue;

        if (text.compare(end, away.size(), away) == 0
            && (end + away.size() >= text.size() || !IsWord(text[end + away.size()])))
            end += away.size();

        return end - at;
    }

    return 0;
}
}

std::string WithoutDistances(std::string_view text)
{
    constexpr std::string_view about = "about ";
    std::string out;
    for (std::size_t i = 0; i < text.size();)
    {
        // A marker stays as it is: what a place link carries is for the player's click, not for the model's words.
        if (std::size_t const close = text.compare(i, 2, "[[") == 0 ? MarkerEnd(text, i) : std::string_view::npos;
            close != std::string_view::npos)
        {
            out.append(text, i, close + 2 - i);
            i = close + 2;
            continue;
        }

        // A number is taken whole, so that its later digits are never read as a number of their own.
        std::size_t digits = i;
        while (digits < text.size() && IsDigit(text[digits]))
            ++digits;

        bool const ownWord = i == 0 || (!IsWord(text[i - 1]) && text[i - 1] != '.');
        std::size_t const unit = digits > i && ownWord ? YardsLength(text, digits) : 0;
        if (!unit)
        {
            std::size_t const end = std::max(digits, i + 1);
            out.append(text, i, end - i);
            i = end;
            continue;
        }

        if (out.size() >= about.size() && out.compare(out.size() - about.size(), about.size(), about) == 0
            && (out.size() == about.size() || !IsWord(out[out.size() - about.size() - 1])))
            out.resize(out.size() - about.size());

        i = digits + unit;
        // Words follow in the same clause ("957 yards north-west of X"): they stay, the direction among them.
        if (i + 1 < text.size() && text[i] == ' ' && IsWord(text[i + 1]))
        {
            ++i;
            continue;
        }

        // The distance ended its clause (", 2706 yards away; the rest is on foot"): what joined it on goes too.
        while (!out.empty() && out.back() == ' ')
            out.pop_back();

        if (!out.empty() && out.back() == ',')
            out.pop_back();
    }

    return out;
}

std::string DistancesInWords(std::string_view text, std::function<std::string(float yards)> const& words)
{
    constexpr std::string_view about = "about ";
    constexpr std::array<std::string_view, 4> directions = { "north", "south", "east", "west" };
    std::string out;
    for (std::size_t i = 0; i < text.size();)
    {
        std::size_t const close = text.compare(i, 2, "[[") == 0 ? MarkerEnd(text, i) : std::string_view::npos;
        std::size_t digits = i;
        while (digits < text.size() && IsDigit(text[digits]))
            ++digits;

        // Taken whole where it is no distance, so that no part of it is read as one.
        std::size_t end = close != std::string_view::npos ? close + 2 : std::max(digits, i + 1);
        std::string said;
        bool const approximate = std::string_view(out).ends_with(about);
        if (std::size_t const unit = digits > i && digits - i < 7
                && (approximate || std::string_view(out).ends_with(", ")) ? YardsLength(text, digits) : 0)
        {
            std::size_t const after = digits + unit;
            bool const direction = std::any_of(directions.begin(), directions.end(), [&](std::string_view name)
                { return after < text.size() && text[after] == ' ' && StartsWith(text.substr(after + 1), name); });
            if (direction || text.substr(digits, unit).ends_with(" away"))
            {
                said = words(std::stof(std::string(text.substr(i, digits - i)))) + (direction ? " to the" : "");
                end = after;
            }
        }

        if (!said.empty() && approximate)
            out.resize(out.size() - about.size());

        out += said.empty() ? std::string(text.substr(i, end - i)) : said;
        i = end;
    }

    return out;
}

namespace
{
// The words that go with a figure of how far off a thing is or of where it is on the map. They never say that there
// is one (its shape does), only how much of the sentence goes with it and whether what is left is one.
constexpr std::array<std::string_view, 16> DegreeWords = { "about", "around", "roughly", "approximately", "nearly",
    "almost", "just", "only", "some", "over", "under", "another", "barely", "a mere", "less than", "more than" };
constexpr std::array<std::string_view, 9> WayEnds = { " in a straight line", " as the crow flies", " on foot",
    " from where you stand", " from where you are", " from you", " from here", " from there", " from it" };
constexpr std::array<std::string_view, 10> StandWords = { "is", "are", "was", "stands", "lies", "sits", "located",
    "found", "'s", "'re" };
constexpr std::array<std::string_view, 8> PlaceWords = { " in ", " at ", " on ", " near ", " inside ", " outside ",
    " behind ", " by " };
constexpr std::array<std::string_view, 24> Directions = { "north-east", "north-west", "south-east", "south-west",
    "northeast", "northwest", "southeast", "southwest", "north east", "north west", "south east", "south west",
    "north", "south", "east", "west", "NE", "NW", "SE", "SW", "N", "S", "E", "W" };

// The word of `words` that stands in front of `end` (behind a space, or an apostrophe of its own); 0: none, else its
// length.
template <std::size_t Count>
std::size_t WordBefore(std::string_view text, std::size_t end, std::array<std::string_view, Count> const& words)
{
    std::string const before = Lowered(text.substr(0, end));
    for (std::string_view const word : words)
        if (std::string_view(before).ends_with(word)
            && (before.size() == word.size() || word[0] == '\'' || !IsWord(before[before.size() - word.size() - 1])))
            return word.size();

    return 0;
}

// The direction that starts at `at`, as its length; 0: none.
std::size_t DirectionLength(std::string_view text, std::size_t at)
{
    for (std::string_view const name : Directions)
        if (at < text.size() && StartsWith(text.substr(at), name)
            && (at + name.size() == text.size() || !IsWord(text[at + name.size()])))
            return name.size();

    return 0;
}

// Where a direction starts behind the unit that ends at `at` (" north", " to the north"); npos: none does.
std::size_t DirectionBehind(std::string_view text, std::size_t at)
{
    for (std::string_view const joint : { std::string_view(" to the "), std::string_view(" ") })
        if (text.compare(at, joint.size(), joint) == 0 && DirectionLength(text, at + joint.size()))
            return at + joint.size();

    return std::string_view::npos;
}

// A figure in a sentence: a number of yards with its unit and "away" behind it, or a point on the map ("40.9, 62.7").
struct WayFigure
{
    std::size_t From = 0;
    std::size_t To = 0;
    bool        Point = false;
};

// Whether a text states `number` yards as how far off a thing is (`far`), or as another length: a spell's range.
bool StatesYards(std::string_view text, std::string const& number, bool far)
{
    for (std::size_t at = text.find(number); at != std::string_view::npos; at = text.find(number, at + 1))
    {
        std::size_t const end = at + number.size();
        std::size_t const unit = (at && (IsWord(text[at - 1]) || text[at - 1] == '.')) ? 0 : YardsLength(text, end);
        if (unit && far == (text.substr(end, unit).ends_with(" away")
            || DirectionBehind(text, end + unit) != std::string_view::npos))
            return true;
    }

    return false;
}

// The next such figure from `at` on. With "away" or a direction behind it, it is none only where the lookups give the
// number as another length alone; without, it is one only where they give it as a distance alone.
bool NextWay(std::string_view text, std::size_t at, std::string_view given, WayFigure& way)
{
    auto const digits = [&text](std::size_t from)
    {
        while (from < text.size() && IsDigit(text[from]))
            ++from;

        return from;
    };
    // The end of a number with a decimal ("40.9"), as the points of a map are written; 0: none starts there.
    auto const decimal = [&](std::size_t from) -> std::size_t
    {
        std::size_t const dot = digits(from);
        std::size_t const end = dot < text.size() && text[dot] == '.' ? digits(dot + 1) : dot;
        return dot > from && dot - from <= 3 && end > dot + 1 && (end == text.size() || !IsWord(text[end])) ? end : 0;
    };
    while (at < text.size())
    {
        std::size_t const close = text.compare(at, 2, "[[") == 0 ? MarkerEnd(text, at) : std::string_view::npos;
        if (close != std::string_view::npos || !IsDigit(text[at]) || (at && (IsWord(text[at - 1])
            || text[at - 1] == '.')))
        {
            at = close != std::string_view::npos ? close + 2 : std::max(digits(at), at + 1);
            continue;
        }

        way.From = at;
        std::size_t end = digits(at);
        std::string number(text.substr(at, end - at));
        // "6,000": the comma parts the thousands.
        while (end < text.size() && text[end] == ',' && digits(end + 1) == end + 4)
        {
            number += text.substr(end + 1, 3);
            end += 4;
        }

        std::size_t const unit = YardsLength(text, end);
        way.Point = false;
        way.To = end + unit;
        if (unit)
        {
            bool const said = text.substr(end, unit).ends_with(" away")
                || DirectionBehind(text, way.To) != std::string_view::npos
                || text.compare(way.To, 6, " from ") == 0;
            bool const far = StatesYards(given, number, true);
            bool const length = StatesYards(given, number, false);
            if (said ? far || !length : far && !length)
                return true;
        }
        else if (std::size_t const first = decimal(at); first && text.compare(first, 1, ",") == 0)
        {
            // "1.5, 2.5 or 3 sec" has the shape as well: a point is one a place link of the lookups holds, or stands
            // behind "at" or alone in brackets.
            std::size_t const next = first + (text.compare(first, 2, ", ") == 0 ? 2 : 1);
            way.To = decimal(next);
            if (way.To)
            {
                std::string const point = ":" + std::string(text.substr(at, first - at)) + ":"
                    + std::string(text.substr(next, way.To - next));
                bool const alone = at && text[at - 1] == '(' && text.compare(way.To, 1, ")") == 0;
                way.Point = alone || given.find(point) != std::string_view::npos
                    || (at && WordBefore(text, at - 1, std::array<std::string_view, 1>{ "at" }));
                if (way.Point)
                    return true;
            }
        }

        at = std::max(end, at + 1);
    }

    return false;
}

// Takes a figure out of a sentence, with the words that belong to it. False, and the sentence stays as it is, where the
// rest would not read as one ("its middle is about 4011 yards away").
bool CutWay(std::string& text, WayFigure const& way)
{
    std::size_t from = way.From;
    while (from && text[from - 1] == ' ')
    {
        std::size_t const degree = WordBefore(text, from - 1, DegreeWords);
        if (!degree)
            break;

        from -= degree + 1;
    }

    // "at 40.9, 62.7", "at (40.9, 62.7)", "at 366 yards": the word goes with the figure.
    std::size_t to = way.To;
    bool const boxed = way.Point && from && text[from - 1] == '(' && text.compare(to, 1, ")") == 0;
    std::size_t const front = boxed ? from - 1 : from;
    bool const pinned = front >= 3 && Lowered(text.substr(front - 3, 3)) == "at "
        && (front == 3 || !IsWord(text[front - 4]));
    if (pinned)
    {
        from = front - 3;
        to += boxed ? 1 : 0;
    }

    // "957 yards north-west of [place]" stays the direction it is; any other goes with the figure.
    std::size_t const direction = way.Point ? std::string::npos : DirectionBehind(text, to);
    std::size_t const directed = direction == std::string::npos ? 0 : DirectionLength(text, direction);
    bool const related = directed && text.compare(direction + directed, 4, " of ") == 0;
    if (directed && !related)
        to = direction + directed;

    for (std::string_view const end : WayEnds)
        if (!way.Point && !related && text.compare(to, end.size(), end) == 0
            && (to + end.size() == text.size() || !IsWord(text[to + end.size()])))
            to += end.size();

    // What stands in front of it, and what behind.
    std::string const before = text.substr(0, from);
    std::string const behind = text.substr(to);
    auto const opens = [&before](std::string_view with) { return std::string_view(before).ends_with(with); };
    bool const start = before.empty();
    bool const bracket = opens("(");
    std::size_t const joint = opens(" - ") ? 3 : opens(" \xE2\x80\x94 ") || opens(" \xE2\x80\x93 ") ? 5
        : opens(", ") || opens("; ") ? 2 : 0;
    bool const stands = !start && before.back() == ' ' && WordBefore(before, before.size() - 1, StandWords);
    // A name in front ("in [place] at 40.9, 62.7"); a word in lower case may need what follows it ("is located at").
    char const last = before.size() > 1 && before.back() == ' ' ? before[before.size() - 2] : ' ';
    std::size_t const word = last == ' ' ? 0 : before.find_last_of(' ', before.size() - 2) + 1;
    bool const name = last == ']' || last == ')'
        || (word && IsWord(last) && std::isupper(static_cast<unsigned char>(before[word])));
    bool const ends = behind.empty() || std::string_view(".!?;,:)").find(behind.front()) != std::string_view::npos
        || StartsWith(behind, " - ") || StartsWith(behind, " \xE2\x80") || StartsWith(behind, " [[loc:");
    bool const place = std::any_of(PlaceWords.begin(), PlaceWords.end(), [&behind](std::string_view preposition)
    {
        if (!StartsWith(behind, preposition) || behind.size() <= preposition.size())
            return false;

        std::string_view const what = std::string_view(behind).substr(preposition.size());
        return std::isupper(static_cast<unsigned char>(what[0])) || StartsWith(what, "[[") || StartsWith(what, "the ");
    });
    bool const joined = StartsWith(behind, " and ") || StartsWith(behind, " but ");

    std::string out;
    if (related)
    {
        if (!start && !bracket && !joint && !stands && !name)
            return false;

        out = before + text.substr(way.To + 1);
    }
    else if (place && (start || bracket || joint || stands || name))
        out = before + behind.substr(1);
    else if (stands && directed > 2 && (ends || joined))
        out = before + "to the " + text.substr(direction, directed) + behind;
    else if (stands)
        return false;
    else if (name || (pinned && !way.Point && !start && !bracket && !joint && (ends || joined)))
        out = before.substr(0, before.size() - 1) + behind; // "[npc] is nearest at 366 yards."
    else if (bracket && StartsWith(behind, ")") && before.size() > 1
        && !WordBefore(before, before.size() - 2, StandWords))
    {
        out = before.substr(0, before.size() - 1);
        while (!out.empty() && out.back() == ' ')
            out.pop_back();

        out += behind.substr(1);
    }
    else if ((bracket || start) && StartsWith(behind, ", "))
        out = before + behind.substr(2);
    else if (joint && (ends || joined))
    {
        out = before.substr(0, before.size() - joint);
        // Between two commas behind the thing a sentence is about ("[npc], 45 yards east, offers"), both go.
        std::size_t const clause = out.rfind("; ") == std::string::npos ? 0 : out.rfind("; ") + 2;
        bool verb = false;
        for (std::size_t at = clause; at <= out.size() && !verb; ++at)
            verb = (at == out.size() || out[at] == ' ') && WordBefore(out, at, StandWords);

        bool const both = !verb && StartsWith(behind, ", ") && behind.size() > 2
            && std::islower(static_cast<unsigned char>(behind[2]));
        out += behind.substr(both ? 1 : 0);
    }
    else
        return false;

    if (start && !out.empty())
        out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));

    text = std::move(out);
    return true;
}
}

std::string WithoutWays(std::string_view line, std::string_view given,
    std::function<bool(std::string const& sentence)> const& told)
{
    // Beside lookups that gave neither a place nor a way to one (a spell's) no figure is taken for one: "it needs a
    // target at least 8 yards away".
    if (!given.empty() && given.find("[[loc:") == std::string_view::npos
        && given.find(" yards away") == std::string_view::npos)
        return std::string(line);

    std::string out;
    bool changed = false;
    for (std::size_t start = 0; start < line.size();)
    {
        // One sentence at a time; a full stop inside a link's marker ends none.
        std::size_t end = start;
        for (; end < line.size(); ++end)
            if (std::size_t const close = line.compare(end, 2, "[[") == 0 ? MarkerEnd(line, end)
                    : std::string_view::npos; close != std::string_view::npos)
                end = close + 1;
            else if ((line[end] == '.' || line[end] == '!' || line[end] == '?') && line.compare(end + 1, 1, " ") == 0)
            {
                ++end;
                break;
            }

        std::string sentence(line.substr(start, end - start));
        start = std::min(line.find_first_not_of(' ', end), line.size());
        bool left = false; // it still states one
        WayFigure way;
        for (std::size_t at = 0; NextWay(sentence, at, given, way);)
        {
            bool const cut = CutWay(sentence, way);
            changed = changed || cut;
            left = left || !cut;
            at = cut ? 0 : way.To;
        }

        if (left && told(sentence))
            changed = true;
        else
            out += (out.empty() ? "" : " ") + sentence;
    }

    return changed ? out : std::string(line);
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
constexpr std::size_t MaxLabelBytes = 38;     // of a place link: with zone and coordinates it has to fit in a marker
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
        if (matched > length)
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

std::size_t LongestNameWords(std::map<std::string, std::string> const& names)
{
    std::size_t longest = 0;
    for (auto const& entry : names)
        longest = std::max(longest,
            static_cast<std::size_t>(std::count(entry.first.begin(), entry.first.end(), ' ')) + 1);

    return longest;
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
                                                                      : Trimmed(subject.substr(close + 2));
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

LineTidier::Start LineTidier::Starts(std::string_view begun) const
{
    std::string_view trimmed = Trimmed(begun);
    if (trimmed.empty() || trimmed == "-" || trimmed == "*" || trimmed == "[")
        return Start::Open;

    // A bullet goes when a link follows it.
    if (trimmed.size() > 2 && (trimmed[0] == '-' || trimmed[0] == '*') && trimmed[1] == ' ')
    {
        std::string_view const rest = Trimmed(trimmed.substr(2));
        if (rest == "[")
            return Start::Open;

        if (StartsWith(rest, "[["))
            trimmed = rest;
    }

    if (StartsWith(trimmed, "[["))
    {
        std::size_t const close = MarkerEnd(trimmed, 0);
        if (close == std::string_view::npos && trimmed.size() <= MaxMarkerBytes)
            return Start::Open;

        // What stands behind the first link says whether the line is an entry (see Apply).
        std::string_view const after = close == std::string_view::npos ? trimmed : Trimmed(trimmed.substr(close + 2));
        if (after.empty() || after == "[")
            return Start::Open;

        if (close != std::string_view::npos && (after.front() == '-' || StartsWith(after, "[[")))
        {
            // An entry that opens with a place is known by its whole line.
            if (StartsWith(trimmed, "[[loc:"))
                return Start::Open;

            if (std::find(_seen.begin(), _seen.end(), std::string(trimmed.substr(0, close + 2))) != _seen.end()
                || _entries >= _max)
                return Start::Dropped;
        }
    }

    // The same line as the one before it is said once: open while this one may still become that line. And
    // after an entry a sentence is set apart by a blank line, a row is not: which it is, the whole line says.
    if ((!_lastLine.empty() && StartsWith(_lastLine, trimmed)) || (_lastRow && _blank == 0))
        return Start::Open;

    return Start::Shown;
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
// A list of the lookups an answer was written from, as far as it matters for how many of its entries are left out.
struct CountedList
{
    std::vector<std::vector<std::string>> Entries;   // the links by which an answer names each
    std::size_t                           Picks = 0; // how many of them, the first ones, have a row
    std::size_t                           Total = 0; // 0: how many there are is not said (the nearest few)
};

// The links by which an answer names an entry: the entry's own, or for a line that does not open with one (a flight
// point) the first in it and its place. None for a line without a link (a faction, a profession): that its name
// stands in an answer does not tell that it is listed there.
std::vector<std::string> EntryLinks(std::string_view line)
{
    line = Trimmed(line);
    if (StartsWith(line, "- "))
        line = Trimmed(line.substr(2));

    std::vector<std::string> links;
    if (std::size_t const own = ThingIdLength(line, 0))
        return { "[[" + std::string(line.substr(0, own)) };

    for (std::size_t at = 0; at < line.size() && links.empty(); ++at)
        if (std::size_t const length = at && !IsWord(line[at - 1]) ? ThingIdLength(line, at) : 0)
            links.push_back("[[" + std::string(line.substr(at, length)));

    if (std::size_t const at = line.find("[[loc:"); at != std::string_view::npos)
        if (std::size_t const close = MarkerEnd(line, at); close != std::string_view::npos)
            links.push_back("[[" + std::string(LinkTarget(line.substr(at + 2, close - at - 2))));

    return links;
}

// The lists of the lookups that hold more than the model was given rows for: the ones a lookup counted, each of its
// sections by itself (herbs, ore), and the ones that are the nearest few of many.
std::vector<CountedList> CountedLists(std::string_view results, RowBook const& rows)
{
    // By lookup and the first row of the list's cut, 0 for the nearest few: in the order the model read them.
    std::map<std::pair<std::size_t, std::size_t>, CountedList> byCut;
    std::string verdicts;
    CountedList* open = nullptr;
    for (std::size_t start = 0; start < results.size();)
    {
        std::size_t const end = std::min(results.find('\n', start), results.size());
        std::string_view const line = Trimmed(results.substr(start, end - start));
        start = end + 1;
        std::size_t const tag = line.rfind(RowTag);
        std::size_t number = 0;
        std::size_t length = 0;
        if (IsVerdictLine(line))
        {
            verdicts += WrapBareIds(std::string(line)) + "\n";
            continue;
        }

        if (tag == std::string_view::npos || !ReadHandle(line.substr(tag + RowTag.size()), number, length))
        {
            // An entry without a row, as far as the count goes: behind it stand entries of another kind (the known
            // flight points). The one a verdict names opens the list and is not counted in it.
            if (open && StartsWith(line, "- ") && !StartsWith(line, "- (")
                && (!open->Total || open->Entries.size() < open->Total))
            {
                std::vector<std::string> links = EntryLinks(line);
                if (links.empty() || verdicts.find(links.front() + "]]") == std::string::npos)
                    open->Entries.push_back(std::move(links));
            }
            else if (line.empty() || line.back() == ':')
                open = nullptr;

            continue;
        }

        std::size_t const lookup = rows.LookupOf(number);
        bool const nearest = lookup && lookup <= rows.Lookups().size() && rows.Lookups()[lookup - 1].Nearest;
        auto const cut = std::find_if(rows.Cuts().begin(), rows.Cuts().end(), [number](RowBook::Cut const& one)
            { return one.Hidden && std::find(one.Kept.begin(), one.Kept.end(), number) != one.Kept.end(); });
        // A list the lookup gave whole.
        if (!nearest && cut == rows.Cuts().end())
        {
            open = nullptr;
            continue;
        }

        open = &byCut[{ lookup, nearest ? 0 : cut->Kept.front() }];
        open->Total = nearest ? 0 : cut->Kept.size() + cut->Hidden;
        open->Entries.push_back(EntryLinks(line));
        ++open->Picks;
    }

    // What two sections of a lookup both hold (an item that several bosses drop) does not tell which of them an
    // answer shows: the sections of that lookup are counted as one list.
    std::map<std::pair<std::size_t, std::string>, std::size_t> sectionOf; // by lookup and link
    std::set<std::size_t> shared;
    for (auto const& [cut, list] : byCut)
        for (std::vector<std::string> const& links : list.Entries)
            if (!links.empty() && sectionOf.try_emplace({ cut.first, links.front() }, cut.second).first->second
                    != cut.second)
                shared.insert(cut.first);

    std::vector<CountedList> lists;
    std::map<std::size_t, std::size_t> together; // by lookup: where its one list stands in `lists`
    for (auto& [cut, list] : byCut)
    {
        auto const known = shared.count(cut.first) ? together.try_emplace(cut.first, lists.size())
                                                   : std::pair(together.end(), true);
        if (known.second)
        {
            lists.push_back(std::move(list));
            continue;
        }

        CountedList& all = lists[known.first->second];
        auto const plain = list.Entries.begin() + static_cast<std::ptrdiff_t>(list.Picks);
        all.Entries.insert(all.Entries.begin() + static_cast<std::ptrdiff_t>(all.Picks), list.Entries.begin(), plain);
        all.Entries.insert(all.Entries.end(), plain, list.Entries.end());
        all.Picks += list.Picks;
        all.Total += list.Total;
    }

    return lists;
}

// Whether a text holds one of these links ("[[npc:12", "[[loc:440:51.0:29.3"), whatever name it is given.
bool HoldsLink(std::string_view text, std::vector<std::string> const& links)
{
    return std::any_of(links.begin(), links.end(), [text](std::string const& link)
    {
        for (std::size_t at = text.find(link); at != std::string_view::npos; at = text.find(link, at + 1))
            if (std::size_t const end = at + link.size(); end < text.size() && (text[end] == ']' || text[end] == ':'))
                return true;

        return false;
    });
}

// What the links of a text show: the names of its things, and those its place links carry.
std::vector<std::string> LinkedNames(std::string_view text, LinkNameOf const& nameOf)
{
    std::vector<std::string> names;
    for (std::size_t at = text.find("[["); at != std::string_view::npos; at = text.find("[[", at + 2))
    {
        std::size_t const close = MarkerEnd(text, at);
        if (close == std::string_view::npos)
            continue;

        std::string_view const body = text.substr(at + 2, close - at - 2);
        PlaceMarker place;
        if (ReadPlace(body, place))
            names.emplace_back(place.Label);
        else if (nameOf && ThingIdLength(body, 0))
            names.push_back(nameOf(LinkTarget(body)));
    }

    return names;
}

// A name as an answer writes it: as it is, in the plural that is no "s" more ("Dire Wolves", "Harpies", "Sea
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

// Whether the word in front of `at` ends the name of a place: a lookup's text has that in round brackets behind its
// zone ("Zangarmarsh (Telredor)"). The name behind it is then one of its own ("at Telredor The Dead Mire").
bool FollowsPlace(std::string_view text, std::size_t at, std::string_view results)
{
    if (at < 2 || text[at - 1] != ' ')
        return false;

    std::size_t start = at - 1;
    while (start && (IsWord(text[start - 1]) || text[start - 1] == '\'' || text[start - 1] == '-'))
        --start;

    return start + 1 < at
        && results.find(std::string(text.substr(start, at - 1 - start)) + ")") != std::string_view::npos;
}

// Whether a text names a thing without its link: in plain words (a short name, or a quest called as a place is,
// gets none), or by the link of another thing of that name (the item a quest asks for, or the place). `linked`:
// what the links of the text show. `results`: the texts of the lookups, for the places in them.
bool HoldsName(std::string_view text, std::vector<std::string> const& linked, std::string const& name,
    std::string_view results)
{
    if (name.empty())
        return false;

    if (std::any_of(linked.begin(), linked.end(),
            [&name](std::string const& other) { return other == name || other + "s" == name; }))
        return true;

    std::vector<std::string> const forms = NameForms(name);
    for (std::size_t at = 0; at < text.size(); ++at)
    {
        if (std::size_t const close = text.compare(at, 2, "[[") == 0 ? MarkerEnd(text, at) : std::string_view::npos;
            close != std::string_view::npos)
        {
            at = close + 1;
            continue;
        }

        if (at && IsWord(text[at - 1]))
            continue;

        // Not a part of a longer name, at either end.
        for (std::string const& form : forms)
        {
            std::size_t const length = NameLengthAt(text, at, form, true);
            std::size_t const next = at + length + 1;
            if (length && (!IsTailOfLongerName(text, at) || FollowsPlace(text, at, results))
                && !(next < text.size() && text[next - 1] == ' '
                    && std::isupper(static_cast<unsigned char>(text[next]))))
                return true;
        }
    }

    return false;
}

// Whether a text links a thing: no place, no styled word.
bool LinksThing(std::string_view text)
{
    return std::any_of(ThingKinds.begin(), ThingKinds.end(), [text](std::string_view kind)
        { return text.find("[[" + std::string(kind) + ":") != std::string_view::npos; });
}

// The numbers a text states in its words: none of an id, of a place or of money.
std::vector<std::string> NumbersInWords(std::string const& text)
{
    std::string const linked = WrapBareIds(text);
    std::string words;
    for (std::size_t i = 0; i < linked.size();)
    {
        std::size_t const close = linked.compare(i, 2, "[[") == 0 ? MarkerEnd(linked, i) : std::string::npos;
        if (close == std::string::npos)
        {
            words += linked[i++];
            continue;
        }

        words += ' ';
        i = close + 2;
    }

    return StatedNumbers(words);
}

// Where the parts of a line end that can go without the others: behind "; " and ". ", outside brackets and links.
std::vector<std::size_t> PartEnds(std::string_view line)
{
    std::vector<std::size_t> ends;
    int depth = 0;
    for (std::size_t i = 0; i < line.size(); ++i)
    {
        if (std::size_t const close = line.compare(i, 2, "[[") == 0 ? MarkerEnd(line, i) : std::string_view::npos;
            close != std::string_view::npos)
            i = close + 1;
        else if (line[i] == '(')
            ++depth;
        else if (line[i] == ')' && depth)
            --depth;
        else if (!depth && (line[i] == ';' || line[i] == '.') && i + 1 < line.size() && line[i + 1] == ' ')
            ends.push_back(i + 2);
    }

    ends.push_back(line.size());
    return ends;
}
}

ListCounts CountLists(std::string_view shown, std::string_view results, RowBook const& rows, std::string_view read,
    LinkNameOf const& nameOf)
{
    struct Part
    {
        std::size_t              Line = 0;
        std::string              Text;
        bool                     Blank = false; // an empty line of the answer
        std::vector<std::string> Linked = {};   // what its links show
    };
    std::vector<Part> parts;
    std::size_t lineCount = 0;
    for (std::size_t start = 0; start < shown.size(); ++lineCount)
    {
        std::size_t const end = std::min(shown.find('\n', start), shown.size());
        std::string_view const line = shown.substr(start, end - start);
        std::size_t from = 0;
        for (std::size_t const to : PartEnds(line))
        {
            std::string_view const part = line.substr(from, to - from);
            parts.push_back({ lineCount, std::string(part), line.empty(), LinkedNames(part, nameOf) });
            from = to;
        }

        start = end + 1;
    }

    ListCounts out;
    out.Text = std::string(shown);
    std::map<std::size_t, std::size_t> more; // by line: how many entries of the lists that end there are left out
    std::vector<std::string> counts;         // what may be said of those lists: all there are, and those left out
    std::size_t closing = 0;                 // the first part behind every entry that is named
    std::set<std::string> counted;           // the links of the entries named so far
    for (CountedList const& list : CountedLists(results, rows))
    {
        std::size_t picks = 0;
        std::size_t named = 0;
        std::size_t last = 0;
        bool own = false; // it holds a named entry that no list before it holds
        // The part that names each entry last, by its link or its name. A part names one entry of a name: of two
        // quests that are called alike an answer names both where it writes the name twice.
        std::vector<std::size_t> namedIn(list.Entries.size(), parts.size());
        std::set<std::pair<std::string, std::size_t>> taken; // by name and part
        for (bool const linked : { true, false })
            for (std::size_t i = 0; i < list.Entries.size(); ++i)
            {
                std::vector<std::string> const& links = list.Entries[i];
                auto const holdsLink = [&links](Part const& part) { return HoldsLink(part.Text, links); };
                if (std::any_of(parts.begin(), parts.end(), holdsLink) != linked)
                    continue;

                std::string const name = nameOf && !links.empty() && ThingIdLength(links.front(), 2)
                    ? nameOf(std::string_view(links.front()).substr(2)) : std::string();
                for (std::size_t part = parts.size(); part-- > 0 && namedIn[i] == parts.size();)
                    if (holdsLink(parts[part]) || (!taken.contains({ name, part })
                            && HoldsName(parts[part].Text, parts[part].Linked, name, results)))
                    {
                        namedIn[i] = part;
                        taken.emplace(name, part);
                    }
            }

        for (std::size_t i = 0; i < list.Entries.size(); ++i)
        {
            std::vector<std::string> const& links = list.Entries[i];
            if (namedIn[i] == parts.size())
                continue;

            ++named;
            own = (!links.empty() && counted.insert(links.front()).second) || own;
            picks += i < list.Picks ? 1 : 0;
            last = std::max(last, namedIn[i]);
        }

        // One or two entries are a pick, not a list, as in a row answer (RowBook::CountsBehind). A list asked for
        // twice, or inside a longer one, is counted once.
        if (!own || !picks || (picks < 3 && picks < list.Picks))
            continue;

        closing = std::max(closing, last + 1);
        if (!list.Total)
            continue;

        counts.push_back(std::to_string(list.Total));
        if (list.Total > named)
        {
            counts.push_back(std::to_string(list.Total - named));
            more[parts[last].Line] += list.Total - named;
        }
    }

    if (!closing)
        return out;

    // Behind the entries a number that is neither such a count nor anything the model read is a count it made up
    // ("There are 14 flight masters in all", of 19): that part goes, unless it links a thing it may be about. No
    // words are read for it.
    std::vector<std::string> const held = NumbersInWords(std::string(read));
    std::vector<std::string> said;
    for (std::size_t at = closing; at < parts.size(); ++at)
    {
        std::vector<std::string> const numbers = NumbersInWords(parts[at].Text);
        if (LinksThing(parts[at].Text) || std::all_of(numbers.begin(), numbers.end(), [&](std::string const& number)
            { return std::find(counts.begin(), counts.end(), number) != counts.end()
                  || std::find(held.begin(), held.end(), number) != held.end(); }))
        {
            said.insert(said.end(), numbers.begin(), numbers.end());
            continue;
        }

        out.Dropped.emplace_back(Trimmed(parts[at].Text));
        parts[at].Text.clear();
        // What is left of the line is a sentence again: "X; Y." without Y ends in a full stop, without X in "Y."
        if (at && parts[at - 1].Line == parts[at].Line && parts[at - 1].Text.ends_with("; "))
            parts[at - 1].Text.replace(parts[at - 1].Text.size() - 2, 2, ". ");

        if (at + 1 < parts.size() && parts[at + 1].Line == parts[at].Line && !parts[at + 1].Text.empty())
            parts[at + 1].Text[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(parts[at + 1].Text[0])));
    }

    std::string text;
    std::size_t at = 0;
    for (std::size_t line = 0; line < lineCount; ++line)
    {
        std::string whole;
        std::size_t const first = at;
        for (; at < parts.size() && parts[at].Line == line; ++at)
            whole += parts[at].Text;

        while (!whole.empty() && whole.back() == ' ')
            whole.pop_back();

        // A line that went whole leaves no empty one, and the empty lines around it become one.
        if (whole.empty() && (!parts[first].Blank || text.empty() || text.ends_with("\n\n")))
            continue;

        text += whole + "\n";
        // The model may have said the number itself.
        if (auto const left = more.find(line); left != more.end()
            && std::find(said.begin(), said.end(), std::to_string(left->second)) == said.end())
        {
            out.Left += left->second;
            out.Lines.push_back("(" + std::to_string(left->second) + " more not shown)");
            text += out.Lines.back() + "\n";
        }
    }

    while (!text.empty() && text.back() == '\n')
        text.pop_back();

    out.Text = std::move(text);
    return out;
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
    expect(RejectedParameter(R"({"error":{"message":"Incorrect API key provided","param":null}})").empty(),
        "an authentication error rejects no field");
    expect(RejectedParameter("max_tokens is too large: 9000 exceeds the limit").empty(),
        "a value that is merely too large is not an unsupported field");

    // Priming the model server's prompt cache: what is sent, and when.
    {
        nlohmann::json const question = nlohmann::json::parse(R"({"model":"m","stream":true,"max_tokens":700,)"
            R"("temperature":0.5,"chat_template_kwargs":{"enable_thinking":true},"tool_choice":"required",)"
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

        PrimerGate failed;
        failed.Begin(at);
        failed.Claim(false, false);
        failed.End(at, false);
        failed.SendIdle();
        failed.Sent(false);
        failed.Begin(at);
        expect(failed.Claim(true, true), "a primer that failed primed nothing");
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
        headed.NotePinned(list);
        expect(headed.Pinned().size() == 1 && headed.Pinned().front().size() == 2,
            "a list pinned in its heading does not take in the list under the next heading");
    }

    {
        RowBook pinned;
        std::string const list = "These are all of them: show every one:\n- a" + pinned.Add("[[item:1]]") + "\n- b"
            + pinned.Add("[[item:2]]") + "\n- c" + pinned.Add("[[item:3]]") + "\n";
        pinned.NotePinned(list);
        std::vector<bool> done;
        std::size_t filled = 0;
        expect(FillPinned("R2\nR2 is the cheapest.\n", pinned, done, &filled) == "R1\nR2\nR3\nR2 is the cheapest.\n"
            && filled == 3, "one entry of a pinned list brings the whole list, a sentence stays");
        expect(FillPinned("R3: nice\nDone.\n", pinned, done) == "Done.\n", "a pinned list is shown once");
        std::vector<bool> ranged;
        expect(FillPinned("R1-R3\n", pinned, ranged) == "R1\nR2\nR3\n"
            && FillPinned("R2 to R3\n", pinned, ranged).empty(), "a range of a pinned list counts as its entries");
        RowBook plain;
        plain.NotePinned("Nearest first:\n- a" + plain.Add("[[item:1]]") + "\n- b" + plain.Add("[[item:2]]") + "\n");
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
        NoteWholeLists(list + "- (14 more not listed)\n", sold);
        expect(sold.HiddenBehind({ 1, 2, 3 }) == 16, "what the lookup itself did not list is counted too");

        RowBook led;
        std::string const judged = "Verdict (worked out by the server): fine." + led.Add("[[good:fine]]") + "\n- a"
            + led.Add("[[item:1]]") + "\n- b" + led.Add("[[item:2]]") + "\n";
        led.NoteLeads(judged);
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
        skills.NoteLeads(gather);
        std::vector<bool> skillLeads;
        expect(FillPinned("R3\nR2\n", skills, skillLeads) == "R3\nR1\nR2\n",
            "a verdict row stands over the rows of its own section only");

        RowBook zone;
        zone.NoteLeads("Mining:\nVerdict (worked out by the server): nothing for Mining here."
            + zone.Add("[[warn:nothing for Mining in this zone]]") + "\n", "find gathering");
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
        for (int i = 1; i <= 5; ++i)
            bosses += "  - drop " + std::to_string(boss) + "." + std::to_string(i)
                + sectioned.Add("row " + std::to_string(boss) + "." + std::to_string(i)) + "\n";
    }

    std::string const perBoss = KeepTopRows(bosses, 6, sectioned);
    expect(perBoss.find("drop 1.4" + std::string(RowTag)) != std::string::npos
        && perBoss.find("drop 1.5" + std::string(RowTag)) == std::string::npos && perBoss.find("drop 1.5\n") != std::string::npos
        && perBoss.find("drop 3.4" + std::string(RowTag)) != std::string::npos
        && perBoss.find("drop 3.5" + std::string(RowTag)) == std::string::npos,
        "three sections share twice the limit: four entries with a code each, the fifth as text");
    expect(perBoss.find("(3 of the entries above have no handle") != std::string::npos,
        "the note counts what every section lost");
    expect(sectioned.Find(14) && !sectioned.Find(15), "rows cut from a later section cannot be used");
    expect(sectioned.HiddenBehind({ 1, 2, 3, 4 }) == 1 && sectioned.HiddenBehind({ 1, 2, 3, 4, 6, 7, 8, 9 }) == 2,
        "each section is counted on its own");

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
    expect(CodelessView("- zone 1 ^pick:is listed first\n- zone 2\n")
        == "- zone 1 - Verdict (worked out by the server): this entry is listed first\n- zone 2\n",
        "a remark on an entry that has no code is said the same way");
    expect(CodelessView("Verdict (worked out by the server): (this says no; the server shows it first) no flight "
        "master stands here. || handle R4\n") == "Verdict (worked out by the server): no flight master stands here.\n",
        "without codes a verdict that says no is not said to be shown by the server");
    expect(CodelessView("- a || handle R1 and - b || handle R2\nR2-D2 || handle Rx\n")
        == "- a and - b\nR2-D2 || handle Rx\n", "every code on a line goes; what is no code stays");
    {
        // The note is taken from KeepTopRows itself, so the two cannot drift apart.
        RowBook cut;
        std::string list;
        for (int i = 1; i <= 40; ++i)
            list += "- item:" + std::to_string(i) + cut.Add("[[item:" + std::to_string(i) + "]]") + "\n";

        std::string const kept = KeepTopRows(list, 6, cut);
        std::string const plain = CodelessView(kept);
        expect(kept.find(CutNote) != std::string::npos && plain.find("handle") == std::string::npos
            && plain.find("- item:36\n(4 more are not listed.)\n") != std::string::npos
            && plain.find("- item:37") == std::string::npos,
            "without codes the note under a cut list says only how many entries are not listed");

        RowBook few;
        std::string eight;
        for (int i = 1; i <= 8; ++i)
            eight += "- item:" + std::to_string(i) + few.Add("[[item:" + std::to_string(i) + "]]") + "\n";

        expect(CodelessView(KeepTopRows(eight, 6, few))
            == "- item:1\n- item:2\n- item:3\n- item:4\n- item:5\n- item:6\n- item:7\n- item:8\n",
            "without codes a cut list that still holds every entry has no note");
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

        expect(DistancesInWords("- quest:6541: hand it in to npc:8582 Kadrak, 3654 yards away || handle R2\nThe "
                "nearest one, 1030 yards north-east; its middle is about 4454 yards away, within 30 yards, 40 yards "
                "away [[loc:1:2.0:3.0:>99 yd N;X, 5 yards away]]",
                [](float yards) { return std::string(yards < 2000.0f ? "near" : "far"); })
            == "- quest:6541: hand it in to npc:8582 Kadrak, far || handle R2\nThe nearest one, near to the "
               "north-east; its middle is far, within 30 yards, near [[loc:1:2.0:3.0:>99 yd N;X, 5 yards away]]",
            "how far off a thing is reads in words; a range and a marker stay as they are");

        // The model's own words without distances and map points.
        auto const without = [](std::string_view line, std::string_view given = {}, bool rowsTell = false)
            { return WithoutWays(line, given, [rowsTell](std::string const&) { return rowsTell; }); };
        expect(without("The nearest is [[npc:4221]] in Darnassus, just 1457 yards away.")
                == "The nearest is [[npc:4221]] in Darnassus."
            && without("Your nearest quest is [[quest:9648]], about 6,000 yards away; pick up [[quest:9581]].")
                == "Your nearest quest is [[quest:9648]]; pick up [[quest:9581]]."
            && without("It needs Herbalism 270; the nearest is at Draco'dar, about 6247 yards north.")
                == "It needs Herbalism 270; the nearest is at Draco'dar."
            && without("The nearest is Eral in Shattrath (410 yards away).") == "The nearest is Eral in Shattrath."
            && without("[[npc:7]], 45 yards east, offers [[quest:1]]; [[npc:8]] is 9 yards north of it.")
                == "[[npc:7]] offers [[quest:1]]; [[npc:8]] is north of it.",
            "a distance goes out of a sentence with the words and commas that belong to it");
        expect(without("Tukk is only 111 yards away in Shadowprey Village, where you stand.")
                == "Tukk is in Shadowprey Village, where you stand."
            && without("The nearest is [[quest:6142]], just 119 yards away on the [[npc:11562]].")
                == "The nearest is [[quest:6142]], on the [[npc:11562]]."
            && without("The anvil is 96 yards south.") == "The anvil is to the south."
            && without("About 40 yards north, [[npc:7]] sells it.") == "[[npc:7]] sells it."
            && without("One stands in Ratchet, 9 yards east [[loc:17:60.7:39.7]].")
                == "One stands in Ratchet [[loc:17:60.7:39.7]].",
            "where the distance stood in the middle the rest closes up around it");
        expect(without("[[npc:29506]] is in Dalaran at 44.5, 28.2.") == "[[npc:29506]] is in Dalaran."
            && without("You're in Booty Bay, at 27.1, 77.4 in Stranglethorn Vale.")
                == "You're in Booty Bay, in Stranglethorn Vale."
            && without("It is in Tanaris (51.0, 29.3) [[loc:440:51.0:29.3]].")
                == "It is in Tanaris [[loc:440:51.0:29.3]]."
            && without("[[npc:7]] stands in Ratchet at (40.9, 62.7).") == "[[npc:7]] stands in Ratchet."
            && without("Its coordinates are (40.9, 62.7).") == "Its coordinates are (40.9, 62.7).",
            "the bare numbers of a map point go too, a place link stays");
        std::string_view const both = "npc:7 X, 40 yards north [[loc:17:60.7:39.7]]; npc:8 Y, 60 yards south; it hits "
            "all within 40 yards";
        expect(without("[[npc:8]] is nearest at 60 yards.", both) == "[[npc:8]] is nearest."
            && without("[[npc:8]] is at 60 yards.", both) == "[[npc:8]] is at 60 yards."
            && without("[[npc:7]] hits all within 40 yards.", both, true) == "[[npc:7]] hits all within 40 yards."
            && without("[[npc:7]] is 40 yards away in Ratchet.", both) == "[[npc:7]] is in Ratchet.",
            "a number given as a distance and as another length is a distance only where the words say so");
        expect(without("Its middle is about 4011 yards away. Go there.")
                == "Its middle is about 4011 yards away. Go there."
            && without("Its middle is about 4011 yards away. Go there.", {}, true) == "Go there."
            && without("The inn is located at 40.9, 62.7.") == "The inn is located at 40.9, 62.7."
            && without("The inn is located at 40.9, 62.7.", {}, true).empty(),
            "a sentence that is none without its figure is left out when the rows tell the rest, and else stays");
        for (std::string_view const other : { "It has a 30 yard range.", "It hits all within 8 yards.",
                 "Stay up to 35 yards away.", "Ranks come at levels 20, 40 and 60.", "It lasts 1.5, 2.5 or 3 sec.",
                 "[[npc:7]] [[loc:1:2.0:3.0:>99 yd N;X]] waits." })
            expect(without(other, "in Ratchet [[loc:17:60.7:39.7]]; range 35 yd. Hits within 8 yards.", true) == other,
                "a spell's range, levels and what a marker holds are no way to a place");
        expect(without("It needs a target at least 8 yards away.", "range 35 yd", true)
                == "It needs a target at least 8 yards away.",
            "beside lookups that gave no place no figure is a way to one");

        // How long a list is that an answer of the model's own shows a part of.
        {
            RowBook book;
            book.BeginLookup("find creatures", "{}");
            std::string text = "Verdict (worked out by the server): of the 19 kinds, npc:99 Wolf fits best."
                + book.Add("[[npc:99]] fits best", RowKind::Verdict) + "\n";
            for (int i = 1; i <= 12; ++i)
                text += "- npc:" + std::to_string(i) + " Beast - level 1" + std::to_string(i % 10)
                    + book.Add("[[npc:" + std::to_string(i) + "]]") + "\n";

            text = book.EndLookup(KeepTopRows(text, 6, book, true, 18), true) + "\n";
            std::string const four = "[[npc:99]] fits best.\n\n[[npc:1]] is near.\n\n[[npc:2]] is near.\n\n"
                "[[npc:3]] is near; [[npc:4]] too.";
            auto const counted = [&](std::string const& closing)
                { return CountLists(four + closing, text, book, "You are level 20.\n" + text); };
            expect(counted("").Text == four + "\n(14 more not shown)" && counted("").Lines.size() == 1,
                "the server says under the entries how many of the list the answer leaves out");
            expect(counted("\n\n14 more kinds are not listed.").Text == four + "\n\n14 more kinds are not listed.",
                "not where the answer ends by saying that number itself");
            expect(counted("\n\nThere are 18 kinds in all; 34 more are not listed.").Text
                    == four + "\n(14 more not shown)\n\nThere are 18 kinds in all."
                && counted("\n\nIn all, 34 kinds are here; the rest are far off. You are level 20.").Text
                    == four + "\n(14 more not shown)\n\nThe rest are far off. You are level 20."
                && counted("\n\n34 more are not listed.\n\nYou are level 20.").Text
                    == four + "\n(14 more not shown)\n\nYou are level 20."
                && counted(" 34 more are not listed.").Text == four + "\n(14 more not shown)",
                "a closing part with a number that nothing holds is left out, the rest of its line stays");
            LinkNameOf const nameOf = [](std::string_view target)
                { return target == "npc:5" || target == "item:7" ? std::string("Roc") : std::string(target); };
            expect(CountLists(four + "\n\nRoc is far off.", text, book, text, nameOf).Lines
                        == std::vector<std::string>{ "(13 more not shown)" }
                    && CountLists(four + "\n\n[[item:7]] is far off.", text, book, text, nameOf).Lines
                        == std::vector<std::string>{ "(13 more not shown)" }
                    && CountLists(four + "\n\nThe Great Roc and Rocs Egg are far off.", text, book, text, nameOf).Lines
                        == std::vector<std::string>{ "(14 more not shown)" },
                "an entry named without its link counts as named, a longer name that holds its name does not");
            LinkNameOf const alike = [](std::string_view target)
            {
                return std::string(target == "npc:4" || target == "npc:5" ? "Sentry" : target == "npc:6" ? "Dire Wolf"
                    : target == "npc:7" ? "Slay, Not Spare" : target);
            };
            auto const leftOf = [&](std::string const& closing, std::string const& places = {})
                { return CountLists(four + closing, places + text, book, text, alike).Left; };
            expect(leftOf("") == 14 && leftOf("\n\nAnother [[npc:4]] is here.") == 13,
                "of two entries of one name an answer names both only where it writes the name twice");
            expect(leftOf("\n\nDire Wolves are far off, and so is Slay Not Spare.") == 12
                    && leftOf("\n\nAt Honor Hold Dire Wolves are seen.") == 14
                    && leftOf("\n\nAt Honor Hold Dire Wolves are seen.", "- Hellfire Peninsula (Honor Hold)\n") == 13,
                "a name counts in its plural, without its comma, and behind the name of a place");
            std::string const pick = "[[npc:1]] is near.\n\nThere are 34 more.";
            expect(CountLists(pick, text, book, text).Text == pick,
                "one entry of a list is a pick: nothing is counted and nothing held against it");
        }
        {
            RowBook book;
            book.BeginLookup("nearby", "{}");
            std::string text;
            for (int i = 1; i <= 14; ++i)
                text += "- npc:" + std::to_string(i) + " Guard" + book.Add("[[npc:" + std::to_string(i) + "]]") + "\n";

            book.NoteNearest();
            text = book.EndLookup(KeepTopRows(text, 6, book, true, 0, false), true) + "\n";
            std::string const three = "[[npc:1]] is nearest.\n[[npc:2]] is next.\n[[npc:3]] is next.";
            expect(CountLists(three + "\nThere are 21 in all.", text, book, text).Text == three
                && CountLists(three, text, book, text).Text == three,
                "of the nearest few no count is given, and one the model made up is left out");
        }

        // A lookup in sections, a list each.
        {
            auto const linesOf = [](int firstOre)
            {
                RowBook book;
                book.BeginLookup("find gathering", "{}");
                std::string text = "Herbs:\n";
                for (int i = 1; i <= 8; ++i)
                    text += "- object:" + std::to_string(i) + book.Add("[[object:" + std::to_string(i) + "]]") + "\n";

                text += "Ore:\n";
                for (int i = firstOre; i < firstOre + 9; ++i)
                    text += "- object:" + std::to_string(i) + book.Add("[[object:" + std::to_string(i) + "]]") + "\n";

                text = book.EndLookup(KeepTopRows(text, 6, book), true) + "\n";
                std::string const ore = "[[object:" + std::to_string(firstOre) + "]], [[object:"
                    + std::to_string(firstOre + 1) + "]], [[object:" + std::to_string(firstOre + 2) + "]]";
                return CountLists("[[object:1]], [[object:2]], [[object:3]], [[object:4]].\n" + ore + ".", text, book,
                    text).Lines;
            };
            expect(linesOf(21) == std::vector<std::string>{ "(4 more not shown)", "(6 more not shown)" }
                && linesOf(8) == std::vector<std::string>{ "(9 more not shown)" },
                "each section has its count, unless two of them hold the same entry: then all have one");
        }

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
        {
            LineTidier lines;
            lines.Apply("[[item:1]] - 35%\nIt is north.\n");
            expect(lines.Starts("[[item:1]] - 35") == LineTidier::Start::Dropped
                && lines.Starts("[[item:2]] - 20") == LineTidier::Start::Shown
                && lines.Starts("- [[item:1]] is the best of") == LineTidier::Start::Shown
                && lines.Starts("[[item:2]]") == LineTidier::Start::Open
                && lines.Starts("- ") == LineTidier::Start::Open
                && lines.Starts("[[loc:1:2.0:3.0:Booty Bay]] - 5 items") == LineTidier::Start::Open,
                "a line that is still being written: an entry listed before is left out, one not settled yet waits");
            expect(lines.Starts("It is nor") == LineTidier::Start::Open
                && lines.Starts("It is south") == LineTidier::Start::Shown,
                "a line that may become the line before it waits for its end");

            std::string eight;
            for (int i = 2; i <= 8; ++i)
                eight += "[[item:" + std::to_string(i) + "]] - x\n";

            lines.Apply(eight);
            bool const cut = lines.Starts("[[item:9]] - x") == LineTidier::Start::Dropped;
            lines.Allow(12);
            expect(cut && lines.Starts("[[item:9]] - x") == LineTidier::Start::Shown,
                "an entry past the backstop is left out; a list the lookup calls whole is let through");
            // What Starts lets through of a line that is being written is what Apply shows of the whole line.
            bool agree = true;
            std::size_t let = 0;
            for (char const* whole : { "[[item:1]] - again", "[[item:20]] - 20%", "- [[item:3]] is the best of these",
                     "It is north.", "It is north of here.", "  indented text", "* [[item:4]]", "- plain bullet text",
                     "[[loc:1:2.0:3.0:Booty Bay]] - 5 items", "[[item:50]]  [[dim:35%]]" })
            {
                std::string const text = whole;
                std::string const shown = LineTidier().Apply(text + "\n");
                for (std::size_t length = 1; length <= text.size(); ++length)
                {
                    std::string begun = LineTidier().Apply(text.substr(0, length) + "\n");
                    while (!begun.empty() && begun.back() == '\n')
                        begun.pop_back();

                    if (lines.Starts(begun) != LineTidier::Start::Shown)
                        continue;

                    ++let;
                    LineTidier later = lines;
                    agree = agree && later.Apply(text + "\n") == shown && StartsWith(shown, begun);
                }
            }

            expect(agree && let > 40,
                "a line that went on while it was being written is shown as it stands when it is whole");
            lines.Apply("[[npc:1]]\n");
            expect(lines.Starts("He is the closest") == LineTidier::Start::Open,
                "after a row the next line waits: a sentence gets a blank line in front of it");
        }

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
                    // As PlainAnswer: a link in single brackets, a waypoint not at all.
                    std::string const body = row.substr(i + 2, close - i - 2);
                    out += body.find(":>") == std::string::npos ? "[" + body + "]" : std::string();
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
            + route.Add("[[npc:11868]] [[loc:1637:81.7:19.5:>1139 yd SE;Orgrimmar]]will not train you") + "\n";
        way += "- a line without a row\n";
        expect(CodelessView(way, &route, plain)
            == "These entries are the whole answer: show all of them, in this order.\n"
               "- Fly to [Mudsprocket]: 2 flights, [money:1260]. Also: fly to Mudsprocket (2 flights, about 0g 12s "
               "60c)\n"
               "  - [warn:not discovered]: then on foot to [Gadgetzan]. Also: then on foot to Gadgetzan: 2706 yards "
               "south\n"
               "Verdict (worked out by the server): [npc:11868] will not train you. Also: npc:11868 will not teach "
               "it.\n"
               "- a line without a row\n",
            "the model that writes alone reads each entry as the row in plain words, then the entry's own line");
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
            expect(read.find("- [item:6]. Also: item:6\n(Counted by the server: 40 entries in all; the 6 above are the "
                             "server's picks for the player and all that the answer lists.") != std::string::npos
                && read.find("item:7") == std::string::npos && read.find("handle") == std::string::npos,
                "of a long list the model reads the picks and how many entries there are, not every entry");

            // Twelve lines of a list the lookup says has `total` entries: the first twelve of 93 recipes, or
            // eleven flight points to find and one of another kind behind them.
            expect(readOf(12, 93).find("(Counted by the server: 93 entries in all; the 6 above") != std::string::npos
                && readOf(12, 93).find("item:7") == std::string::npos
                && readOf(12, 11).find("- [item:6]. Also: item:6\n- item:7\n") != std::string::npos
                && readOf(12, 11).find("- item:12\n(Counted by the server: 11 entries in all; 6 of them open with the "
                                       "server's line for the player, the others are plain lines") != std::string::npos,
                "the count is the one the server kept for the list; a short list is read whole");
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
            expect(parts.find("- quest:9\nStill in progress:\n- [quest:10].") != std::string::npos
                && parts.find("- [quest:15]. Also: quest:15\n(Counted by the server: 39 entries in all; 12 of them "
                              "open with the server's line for the player, 3 more are plain lines, and 24 are not "
                              "listed here. How many more") != std::string::npos,
                "of a result in sections only the long ones are read by their picks");
            std::string const log = readOf(8, 10, 8);
            expect(log.find("- quest:7\n- quest:8\nStill in progress:\n") != std::string::npos
                && log.find("- [quest:14]. Also: quest:14\n(Counted by the server: 18 entries in all; the 14 above are")
                    != std::string::npos,
                "of a quest log every quest to hand in is read, and of the others those with a row");
            expect(readOf(8, 10, 8, {}, "where do i go for triage?").find("- [quest:14]. Also: quest:14\n- quest:15\n("
                                                                          "Counted by the server: 18 entries in all; "
                                                                          "the 15 above are") != std::string::npos,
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
            expect(read.find("- [item:6]. Also: item:6 against item:99\n(Counted by the server: 30 entries in all; the "
                             "6 above are") != std::string::npos,
                "a name on every line of a long list is no entry of it");
        }
    }

    // A route as the model reads it that writes alone: without its distances.
    expect(WithoutDistances("The discovered point closest to it is Mudsprocket, Dustwallow Marsh, 2706 yards away; "
               "the rest is on foot.\nVerdict (worked out by the server): No flight shortens the way: it is 18267 "
               "yards south on foot.\n- then on foot to the door of dungeon:24 Zul'Farrak, entered at Tanaris "
               "[[loc:440:38.7:19.5]], 957 yards north-west of that flight point.\n")
        == "The discovered point closest to it is Mudsprocket, Dustwallow Marsh; the rest is on foot.\nVerdict "
           "(worked out by the server): No flight shortens the way: it is south on foot.\n- then on foot to the door "
           "of dungeon:24 Zul'Farrak, entered at Tanaris [[loc:440:38.7:19.5]], north-west of that flight point.\n",
        "a route is read without its yards: the direction stays, a distance that ends its clause goes whole");
    expect(WithoutDistances("Azshara itself begins about 600 yards north of where the character stands. Walk 300 "
               "yards to the flight master at Grom'gol. (Without that it is 5000 yards east on foot.) The flight "
               "master 80 yards away at Booty Bay is not discovered, 40 yards away. On foot, 118 yd west | 400 yd "
               "to its flight master first")
        == "Azshara itself begins north of where the character stands. Walk to the flight master at Grom'gol. "
           "(Without that it is east on foot.) The flight master at Booty Bay is not discovered. On foot, west | to "
           "its flight master first",
        "a distance goes however the route says it: with \"about\", with \"away\", as a row's short form");
    expect(WithoutDistances("[[loc:440:51.0:29.3:>18312 yd S;Gadgetzan]] 2 flights, 12s 60c, level 47-54, R12 yards, "
               "3.5 yards, 30 yardsticks")
        == "[[loc:440:51.0:29.3:>18312 yd S;Gadgetzan]] 2 flights, 12s 60c, level 47-54, R12 yards, 3.5 yards, 30 "
           "yardsticks",
        "a waypoint's label and a number that is no count of yards stay as they are");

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
        adopted.EndLookup(text, true);
        expect(adopted.KindOf(1) == RowKind::Verdict && adopted.Adopted(1) && adopted.KindOf(2) == RowKind::Plain
            && adopted.KindOf(3) == RowKind::No && !adopted.Adopted(3) && adopted.Standing(3)
            && adopted.Certain() == std::vector<std::size_t>{ 3 }
            && adopted.Lookups().front().Adopted.Verdicts == 1 && adopted.Lookups().front().Adopted.Nos == 0,
            "a marker counts at the start of a line and for a row still plain; a registered \"no\" leads without it");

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
