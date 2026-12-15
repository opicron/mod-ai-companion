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

std::vector<std::string> UnbackedMarkers(std::string_view answer, std::string_view shown)
{
    static constexpr std::array<std::string_view, 7> kinds =
        { "item", "quest", "npc", "dungeon", "object", "spell", "loc" };
    std::vector<std::string> out;
    for (std::size_t at = answer.find("[["); at != std::string_view::npos; at = answer.find("[[", at + 2))
    {
        std::size_t const close = answer.find("]]", at);
        if (close == std::string_view::npos)
            break;

        std::string_view const body = answer.substr(at + 2, close - at - 2);
        std::size_t const colon = body.find(':');
        if (colon == std::string_view::npos
            || std::find(kinds.begin(), kinds.end(), body.substr(0, colon)) == kinds.end())
            continue;

        // A marker with a name instead of an id is resolved by name later; only ids can be made up.
        std::string_view const target = body.substr(colon + 1);
        if (body.substr(0, colon) != "loc" && !IsNumber(target))
            continue;

        if (ContainsReference(shown, body) || std::find(out.begin(), out.end(), body) != out.end())
            continue;

        out.emplace_back(body);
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
    return failures;
}
}
