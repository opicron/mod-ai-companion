/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "AICompanionChecks.h"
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
constexpr std::size_t MaxAnswerEntries = 12;      // backstop; lookups already limit what they show
constexpr std::size_t MaxAnnouncementBytes = 80;  // a longer line says more than "let me check"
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

bool AnnouncesLookup(std::string_view answer)
{
    static constexpr std::array<std::string_view, 16> phrases =
    {
        "let me check", "let me look", "let me search", "let me find", "let me try", "let me see",
        "let me verify", "let me pull", "i'll check", "i'll look", "i'll search", "i will check",
        "i will look", "i will search", "looking that up", "one moment"
    };

    std::string lowered = Lowered(answer);

    // The typographic apostrophe some models write.
    for (std::size_t at = lowered.find("\xE2\x80\x99"); at != std::string::npos; at = lowered.find("\xE2\x80\x99"))
        lowered.replace(at, 3, "'");

    return std::any_of(phrases.begin(), phrases.end(),
        [&lowered](std::string_view phrase) { return lowered.find(phrase) != std::string::npos; });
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

    if (AnnouncesLookup(answer))
        return "it announced a lookup without making one";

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
    if (text.size() < 2 || text[0] != 'R' || !IsDigit(text[1]))
        return false;

    length = 1;
    number = 0;
    while (length < text.size() && IsDigit(text[length]) && number < 100000)
        number = number * 10 + static_cast<std::size_t>(text[length++] - '0');

    if (length < text.size() && IsWord(text[length]))
        return false;

    return !(length + 1 < text.size() && text[length] == '-' && IsWord(text[length + 1]));
}

// Reads a run of handles written as a range at the start of `text`: "R2-R4", "R2 to R4" or
// "R2 through R4", in either direction. Only a short run is one; anything longer is left to be
// read as the words it probably is.
bool ReadRange(std::string_view text, std::size_t& first, std::size_t& last, std::size_t& length)
{
    if (text.size() < 2 || text[0] != 'R' || !IsDigit(text[1]))
        return false;

    std::size_t at = 1;
    first = 0;
    while (at < text.size() && IsDigit(text[at]) && first < 100000)
        first = first * 10 + static_cast<std::size_t>(text[at++] - '0');

    bool joined = false;
    for (std::string_view const link : { std::string_view("-"), std::string_view("\xE2\x80\x93"),
             std::string_view(" - "), std::string_view(" to "), std::string_view(" through ") })
        if (!joined && StartsWith(text.substr(at), link))
        {
            at += link.size();
            joined = true;
        }

    std::size_t lastLength = 0;
    if (!joined || !ReadHandle(text.substr(at), last, lastLength) || last == first)
        return false;

    // "R10-R6" means the same entries as "R6-R10".
    if (last < first)
        std::swap(first, last);

    if (last - first >= MaxRangeHandles)
        return false;

    length = at + lastLength;
    return true;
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

// The link a row starts with, for a handle used inside a sentence; empty when it starts with text.
std::string_view RowLink(std::string const& row)
{
    if (!StartsWith(row, "[["))
        return {};

    std::size_t const close = row.find("]]");
    return close == std::string::npos ? std::string_view() : std::string_view(row).substr(0, close + 2);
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

// Handles inside ordinary text become the link of their row. A handle nobody gave out stays as it
// is: it is more likely a word ("R1 rank") than a reference.
std::string InlineHandles(std::string_view text, RowBook const& rows)
{
    std::string out;
    for (std::size_t i = 0; i < text.size();)
    {
        std::size_t number = 0;
        std::size_t length = 0;
        std::string const* row = nullptr;

        // "R2-R4 are the recipes": every handle of the range, as "R2, R3, R4", read again below.
        std::size_t last = 0;
        if ((i == 0 || !IsWord(text[i - 1])) && ReadRange(text.substr(i), number, last, length))
        {
            std::string spelled;
            for (std::size_t handle = number; handle <= last; ++handle)
                if (rows.Find(handle))
                    spelled += (spelled.empty() ? "R" : ", R") + std::to_string(handle);

            if (!spelled.empty())
            {
                out += InlineHandles(spelled, rows);
                i += length;
                continue;
            }
        }

        if ((i == 0 || !IsWord(text[i - 1])) && ReadHandle(text.substr(i), number, length))
            row = rows.Find(number);

        // A row that starts with plain words ("minimum level 35") lends those words instead: the
        // handle itself must never reach the player.
        std::string_view link = row ? RowLink(*row) : std::string_view();
        if (row && link.empty())
            if (std::string_view const words = Trimmed(std::string_view(*row).substr(0, row->find("  ")));
                words.find("[[") == std::string_view::npos)
                link = words;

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
    _rows.push_back(std::move(line));
    return std::string(RowTag) + "R" + std::to_string(_rows.size());
}

void RowBook::Hide(std::size_t number)
{
    if (number >= 1 && number <= _rows.size())
        _rows[number - 1].clear();
}

std::string const* RowBook::Find(std::size_t number) const
{
    return number >= 1 && number <= _rows.size() && !_rows[number - 1].empty() ? &_rows[number - 1] : nullptr;
}

std::string KeepTopRows(std::string const& result, std::size_t max, RowBook& rows)
{
    std::string out;
    std::size_t shown = 0;
    std::size_t hidden = 0;
    for (std::size_t start = 0; start < result.size();)
    {
        std::size_t const end = std::min(result.find('\n', start), result.size());
        std::string_view const line = std::string_view(result).substr(start, end - start);
        start = end + 1;

        std::size_t const tag = line.rfind(RowTag);
        if (tag != std::string_view::npos && ++shown > max)
        {
            // The row goes too: a handle the model was not shown must not work.
            std::size_t number = 0;
            std::size_t length = 0;
            if (ReadHandle(line.substr(tag + RowTag.size()), number, length))
                rows.Hide(number);

            ++hidden;
            continue;
        }

        out.append(line);
        out += '\n';
    }

    if (hidden)
        out += "(" + std::to_string(hidden) + " more entries rank lower and are not shown. Answer from the ones "
               "above; if the player wants others, call the lookup again with narrower arguments.)\n";

    return out;
}

bool NoteAddsSomething(std::string_view note, std::string_view rowText)
{
    static constexpr std::array<std::string_view, 22> filler =
    {
        "the", "and", "for", "from", "with", "you", "your", "this", "that", "its", "has", "have", "can", "are",
        "drop", "drops", "dropped", "best", "good", "also", "here", "there"
    };

    std::string const row = Lowered(rowText);
    std::string const lowered = Lowered(note);
    for (std::size_t i = 0; i < lowered.size();)
    {
        if (!IsWord(lowered[i]))
        {
            ++i;
            continue;
        }

        std::size_t end = i;
        while (end < lowered.size() && (IsWord(lowered[end]) || lowered[end] == '\''))
            ++end;

        std::string_view const word = std::string_view(lowered).substr(i, end - i);
        i = end;
        if (word.size() < 3 || std::find(filler.begin(), filler.end(), word) != filler.end())
            continue;

        if (row.find(word) == std::string::npos)
            return true;
    }

    return false;
}

namespace
{
// "R2, R3, R4" for a line that is nothing but a range of handles ("R2-R4", "- R2 to R4."); empty
// for any other line.
std::string SpellOutRange(std::string_view line)
{
    std::string_view const rest = StripEntryStart(line);
    std::size_t first = 0;
    std::size_t last = 0;
    std::size_t length = 0;
    if (!ReadRange(rest, first, last, length))
        return {};

    std::string_view const after = Trimmed(StripEntryEnd(rest.substr(length)));
    if (after.find_first_not_of(".,;:") != std::string_view::npos)
        return {};

    std::string out;
    for (std::size_t handle = first; handle <= last; ++handle)
        out += (out.empty() ? "R" : ", R") + std::to_string(handle);

    return out;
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

std::string ExpandRows(std::string_view text, RowBook const& rows, RowPlainText const& plain)
{
    std::string out;
    for (std::size_t start = 0; start < text.size();)
    {
        std::size_t const end = std::min(text.find('\n', start), text.size());
        bool const hasBreak = end < text.size();
        std::string_view const line = text.substr(start, end - start);
        start = end + 1;

        // "R2-R4" on a line of its own lists those entries.
        std::string const spelled = SpellOutRange(line);
        if (!spelled.empty())
        {
            std::string const listed = ExpandRows(spelled, rows, plain);
            out += listed;
            if (hasBreak && !listed.empty())
                out += '\n';

            continue;
        }

        std::string_view rest;
        std::size_t number = 0;
        std::size_t length = 0;
        bool const entry = ReadEntry(line, rest, number, length);
        if (!entry)
        {
            out += InlineHandles(line, rows);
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
            if (row)
                found.push_back(row);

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

            // The model's own words go at the end, dimmed, and only when they say something the
            // row does not: "R3: upgrade, drops in Zul'Farrak" on a row that says so adds nothing.
            if (i + 1 == found.size() && !note.empty()
                && NoteAddsSomething(note, plain ? plain(*found[i]) : *found[i]))
            {
                // An id in the note ("quest:1446") is a reference too, and a link cannot sit inside a
                // dimmed part, so such a note is shown as ordinary text.
                std::string const words = WrapBareIds(FirstWords(InlineHandles(note, rows), MaxNoteWords));
                out += "  " + (words.find("[[") == std::string::npos ? "[[dim:" + CleanPart(words) + "]]" : words);
            }

            if (i + 1 < found.size() || hasBreak)
                out += '\n';
        }
    }

    return out;
}

bool IsNarration(std::string_view paragraph)
{
    static constexpr std::array<std::string_view, 14> openings =
    {
        "let me ", "i'll ", "i will ", "i need to ", "i should ", "i have to ", "looking at ", "checking ",
        "searching ", "now i ", "first, i ", "first i ", "okay, ", "actually, "
    };
    static constexpr std::array<std::string_view, 10> anywhere =
    {
        "let me ", "the player ", "the player's ", "i need to ", "i should ", "the tool ", "the lookup ",
        "the user ", "the question ", "tool call"
    };

    std::string lowered = Lowered(Trimmed(paragraph));
    for (std::size_t at = lowered.find("\xE2\x80\x99"); at != std::string::npos; at = lowered.find("\xE2\x80\x99"))
        lowered.replace(at, 3, "'");

    // A closing offer is said to the player.
    for (std::size_t at = lowered.find("let me know"); at != std::string::npos; at = lowered.find("let me know"))
        lowered.replace(at, 11, "tell me");

    return std::any_of(openings.begin(), openings.end(),
               [&lowered](std::string_view phrase) { return StartsWith(lowered, phrase); })
        || std::any_of(anywhere.begin(), anywhere.end(),
               [&lowered](std::string_view phrase) { return lowered.find(phrase) != std::string::npos; });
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
        std::string const spelled = SpellOutRange(line);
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
                if (reference && words <= MaxOwnEntryWords && !IsNarration(lead))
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

std::string LeadTrimmer::Finish()
{
    if (_started)
        return {};

    // No entry came: the answer is prose. Narration in front of it goes, paragraph by paragraph.
    _started = true;
    std::string_view rest = _kept;
    for (;;)
    {
        std::size_t const gap = rest.find("\n\n");
        if (gap == std::string_view::npos || IsBlank(rest.substr(gap)) || !IsNarration(rest.substr(0, gap)))
            break;

        Drop(rest.substr(0, gap));
        rest = rest.substr(rest.find_first_not_of('\n', gap));
    }

    std::string out(rest);
    _kept.clear();
    return out;
}

// ---------------------------------------------------------------------------------------------
// Rules for the text of an answer
// ---------------------------------------------------------------------------------------------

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
        std::size_t const close = StartsWith(trimmed, "[[") ? MarkerEnd(trimmed, 0) : std::string_view::npos;
        std::string_view const after = close == std::string_view::npos ? std::string_view()
                                                                      : Trimmed(trimmed.substr(close + 2));
        if (close != std::string_view::npos && (after.empty() || after.front() == '-' || StartsWith(after, "[[")))
        {
            std::string key(trimmed.substr(0, close + 2));
            if (std::find(_seen.begin(), _seen.end(), key) != _seen.end())
                continue;

            _seen.push_back(std::move(key));
            if (++_entries > MaxAnswerEntries)
            {
                ++_dropped;
                continue;
            }
        }
        else if (trimmed.size() <= MaxAnnouncementBytes && AnnouncesLookup(trimmed))
            // "Let me check that." between lookups is not part of an answer.
            continue;

        _blank = 0;
        _started = true;
        out.append(line);
        out += '\n';
    }

    return out;
}

std::string LineTidier::Finish()
{
    std::size_t const dropped = _dropped;
    _dropped = 0;
    return dropped ? "(" + std::to_string(dropped) + " more not shown)\n" : std::string();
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
    expect(AnnouncesLookup("Let me check your bags."), "an announced lookup is noticed");
    expect(AnnouncesLookup("I\xE2\x80\x99ll look that up."), "a typographic apostrophe is handled");
    expect(!AnnouncesLookup("You are level 40. Let me know if you need more."), "a closing line is not a lookup");
    expect(UnbackedAnswerProblem("You are level 40.", shown).empty(), "a plain answer passes");
    expect(!UnbackedAnswerProblem("Buy [[item:999]].", shown).empty(), "a made-up link fails");
    expect(!UnbackedAnswerProblem("One moment.", shown).empty(), "an announcement fails");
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
        == "Two vendors.\n[[npc:1]] - 80 yd N\n[[item:2]] - upgrade\nDone.",
        "handles become rows, and a note that adds nothing is dropped");
    expect(ExpandRows("R2: needs a group of five players or more people", book)
        == "[[item:2]] - upgrade  [[dim:needs a group of five players]]", "a note that adds something is kept, short");
    expect(ExpandRows("- R1\n1. R2\n**R3**\n[[R1]]\nR2.", book)
        == "[[npc:1]] - 80 yd N\n[[item:2]] - upgrade\n[[quest:3]] - [[npc:9]] - 12 yd S\n[[npc:1]] - 80 yd N\n"
           "[[item:2]] - upgrade", "decorated handles become rows");
    expect(ExpandRows("R1, R2", book) == "[[npc:1]] - 80 yd N\n[[item:2]] - upgrade",
        "two handles on a line become two rows");
    expect(ExpandRows("R1 and R2: both fine", book)
        == "[[npc:1]] - 80 yd N\n[[item:2]] - upgrade  [[dim:both fine]]", "handles joined by 'and' keep the note");
    expect(ExpandRows("R1: better than R2", book) == "[[npc:1]] - 80 yd N  better than [[item:2]]",
        "a handle inside a note becomes a link");
    expect(ExpandRows("R2: already on quest:1446", book) == "[[item:2]] - upgrade  already on [[quest:1446]]",
        "an id in a note becomes a link");
    expect(!NoteAddsSomething("upgrade, Zul'Farrak drops", "Spellshock Leggings upgrade Zul'Farrak")
        && !NoteAddsSomething("the best", "x") && NoteAddsSomething("needs a group", "Kilt level 50"),
        "a note is judged by whether its words are new");
    expect(ExpandRows("R2: Upgrade from the dungeon", book, [](std::string const& row) { return row + " dungeon"; })
        == "[[item:2]] - upgrade", "the note is compared with the row as the player reads it");
    expect(ExpandRows("R2 is the best pick.", book) == "[[item:2]] is the best pick.",
        "a handle that starts a sentence becomes a link");
    expect(ExpandRows("Take [[R2]] or (R3).", book) == "Take [[item:2]] or ([[quest:3]]).",
        "handles in a sentence become links");
    expect(ExpandRows("Intro\nR9: nice\nEnd", book) == "Intro\nEnd", "a handle nobody gave out takes its line");
    expect(ExpandRows("R2-D2 is a pet.\nUse R1 rank 4 of R77.", book)
        == "R2-D2 is a pet.\nUse [[npc:1]] rank 4 of R77.",
        "words that look like handles stay");
    expect(ExpandRows("R4 here", book) == "plain text row here", "a row without a link lends its words");
    expect(ExpandRows("R1\n", book) == "[[npc:1]] - 80 yd N\n", "the line break after a row is kept");
    expect(ExpandRows("R1-R3 are close.", book) == "[[npc:1]], [[item:2]], [[quest:3]] are close.",
        "a range in a sentence becomes its links");
    expect(ExpandRows("R1-R2\nDone.", book) == "[[npc:1]] - 80 yd N\n[[item:2]] - upgrade\nDone.",
        "a range on its own line becomes its rows");
    expect(ExpandRows("R2 to R3.", book) == "[[item:2]] - upgrade\n[[quest:3]] - [[npc:9]] - 12 yd S",
        "a range in words works too");
    expect(ExpandRows("R1-R90 stays", book) == "R1-R90 stays", "a range that is none stays");
    expect(ExpandRows("R3-R2 are both fine.", book) == "[[item:2]], [[quest:3]] are both fine.",
        "a range written downwards works too");
    expect(ExpandRows("R1\nR2\nR1 and R2 are the nearest.", book)
        == "[[npc:1]] - 80 yd N\n[[item:2]] - upgrade\n[[npc:1]] and [[item:2]] are the nearest.",
        "a sentence that starts with two handles stays a sentence");

    RowBook ranked;
    std::string listing = "Header\n";
    for (int i = 1; i <= 5; ++i)
        listing += "- entry " + std::to_string(i) + ranked.Add("row " + std::to_string(i)) + "\n";

    std::string const kept = KeepTopRows(listing, 3, ranked);
    expect(kept.find("entry 3") != std::string::npos && kept.find("entry 4") == std::string::npos
        && kept.find("(2 more entries") != std::string::npos, "only the top entries are shown");
    expect(ranked.Find(3) && !ranked.Find(4) && !ranked.Find(5), "rows that were not shown cannot be used");
    expect(ExpandRows("R4", ranked).empty(), "a withdrawn handle shows nothing");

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
    expect(tidy("Let me check that.\nAnswer.\n") == "Answer.\n", "a short announcement is dropped");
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
        expect(cut.find("[[item:12]]") != std::string::npos && cut.find("[[item:13]]") == std::string::npos
            && cut.find("(2 more not shown)") != std::string::npos, "the backstop says what it left out");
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

    // What the model says before its answer is dropped, and remembered.
    expect(IsNarration("Let me check the quests.") && IsNarration("The player is in Booty Bay.")
        && !IsNarration("Yes, it is an upgrade. Let me know if you want more."), "narration is told from an answer");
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
        expect(prose.Finish() == "Yes. It scores higher.\n" && prose.Dropped().size() == 1,
            "narration before a prose answer is dropped");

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
    return failures;
}
}
