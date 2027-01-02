/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "AICompanionCompose.h"
#include "AICompanionNames.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <iterator>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <utility>

namespace AICompanion
{
namespace
{
constexpr std::size_t RowBudget = 8;    // plain rows an answer shows of the lists the model picked from
constexpr std::size_t LeadBrings = 3;   // entries a header written alone brings; rows that make a list a list
constexpr std::size_t MaxNoteWords = 6; // of the model's own words behind a row, as ExpandRows cuts them
constexpr std::size_t MinQuoteBytes = 12; // a verdict row's first part shorter than this is no quote of it
constexpr std::size_t MaxLeadWords = 25; // a longer line in front of the list is the model thinking aloud
constexpr std::size_t Top = 0;          // the mention of a row the server shows first, before any line of the model
constexpr char PlaceStandIn = '\x02';   // stands where a row's place words stood while its names are made links
constexpr std::string_view ReasoningEnd = "</think>";

std::string_view Trimmed(std::string_view text)
{
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
        text.remove_prefix(1);

    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
        text.remove_suffix(1);

    return text;
}

std::string Lowered(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

std::vector<std::string_view> LinesOf(std::string_view text)
{
    std::vector<std::string_view> lines;
    for (std::size_t start = 0; start < text.size();)
    {
        std::size_t const end = std::min(text.find('\n', start), text.size());
        lines.push_back(text.substr(start, end - start));
        start = end + 1;
    }

    return lines;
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

std::size_t WordCount(std::string_view text)
{
    std::size_t words = 0;
    bool inWord = false;
    for (char const c : text)
    {
        bool const space = std::isspace(static_cast<unsigned char>(c)) != 0;
        if (!space && !inWord)
            ++words;

        inWord = !space;
    }

    return words;
}

// Whether no sentence ends inside the line: it is one sentence, or less.
bool OneSentence(std::string_view line)
{
    line = Trimmed(line);
    for (std::size_t i = 0; i + 1 < line.size(); ++i)
        if ((line[i] == '.' || line[i] == '!' || line[i] == '?') && line[i + 1] == ' ')
            return false;

    return true;
}

// A styled part without what would end its marker early.
std::string CleanPart(std::string_view text)
{
    std::string out;
    for (char const c : text)
        if (c != '[' && c != ']')
            out += c;

    return out;
}

// A linked text with its styled parts as their words, for when the server gives no better reading of it.
std::string StyledAsWords(std::string const& linked)
{
    std::string out;
    for (std::size_t i = 0; i < linked.size();)
    {
        std::size_t const close = linked.compare(i, 2, "[[") == 0 ? linked.find("]]", i) : std::string::npos;
        if (close == std::string::npos)
        {
            out += linked[i++];
            continue;
        }

        std::string_view const body = std::string_view(linked).substr(i + 2, close - i - 2);
        std::string_view const kind = body.substr(0, body.find(':'));
        if (kind == "tip")
            out += TipWords(body.substr(std::min(kind.size() + 1, body.size())));
        else if (kind == "dim" || kind == "good" || kind == "warn" || kind == "bad" || kind == "skill")
            out.append(body.substr(std::min(kind.size() + 1, body.size())));
        else
            out.append(linked, i, close + 2 - i);

        i = close + 2;
    }

    return out;
}

// A row code left in a finished line: "R" and a digit with no letter or digit in front.
bool HoldsCode(std::string_view line)
{
    for (std::size_t i = 0; i + 1 < line.size(); ++i)
        if (line[i] == 'R' && std::isdigit(static_cast<unsigned char>(line[i + 1]))
            && (i == 0 || !std::isalnum(static_cast<unsigned char>(line[i - 1]))))
            return true;

    return false;
}

// With what the entries are, where their lookup says it (RowBook::NoteEntries).
std::string CountLine(std::size_t hidden, RowBook const& rows, std::uint16_t lookup)
{
    std::string const what = lookup ? rows.Lookups()[lookup - 1].Entries : std::string();
    return "(" + std::to_string(hidden) + " more not shown" + (what.empty() ? what : ", " + what) + ")";
}

// The same under one of several lists with a head of its own ("[boss] drops these."), saying whose it counts: two
// bosses that share a loot table left the same "(23 more not shown)" twice in one answer.
std::string CountLineOf(std::string const& link, std::size_t hidden)
{
    return "(of " + link + ": " + std::to_string(hidden) + " more not shown)";
}

// The count of the lists an answer shows no row of: they have no row of their own to stand under, so one
// line at the end of the rows says them together, and says that it is not about the list above it.
std::string OtherListsLine(std::size_t hidden, std::size_t lists)
{
    std::string const where = lists == 1 ? "another list" : std::to_string(lists) + " other lists";
    return "(in " + where + ": " + std::to_string(hidden) + " more not shown)";
}

bool Leads(RowKind kind)
{
    return kind == RowKind::Verdict || kind == RowKind::No;
}

// The names the waypoints of a row carry ("[[loc:15:46.1:57.1:>994 yd SE;Tabetha's Farm]]" has "Tabetha's Farm"). A
// waypoint is not drawn, so a row writes the name of its place out again as plain words.
std::vector<std::string_view> WaypointLabels(std::string_view row)
{
    std::vector<std::string_view> labels;
    for (std::size_t at = row.find("[[loc:"); at != std::string_view::npos; at = row.find("[[loc:", at + 2))
    {
        std::size_t const close = row.find("]]", at);
        if (close == std::string_view::npos)
            break;

        std::string_view const body = row.substr(at, close - at);
        std::size_t const way = body.find(":>");
        std::size_t const name = way == std::string_view::npos ? way : body.find(';', way);
        if (name != std::string_view::npos && name + 1 < body.size())
            labels.push_back(body.substr(name + 1));
    }

    return labels;
}

// A row with its names made links by `link`, but for the words it writes its own place in. Those name the place of
// its waypoint and no other thing: linked by name they read "takes the quest in [Tabetha]'s Farm" and "[Razorfen
// Kraul]: ..., entrance in [Razorfen Kraul]". While the links are made a stand-in that no name matches holds
// their place.
std::string LinkRow(std::string const& row, std::function<std::string(std::string const&)> const& link)
{
    if (!link)
        return row;

    std::vector<std::string_view> const places = WaypointLabels(row);
    auto const inWord = [](char c)
    {
        return std::isalnum(static_cast<unsigned char>(c)) || static_cast<unsigned char>(c) >= 0x80;
    };

    std::string masked;
    std::vector<std::string_view> taken; // the place words taken out, in the order they stood
    for (std::size_t i = 0; i < row.size() && !places.empty();)
    {
        if (row.compare(i, 2, "[[") == 0)
        {
            std::size_t const close = row.find("]]", i);
            std::size_t const end = close == std::string::npos ? row.size() : close + 2;
            masked.append(row, i, end - i);
            i = end;
            continue;
        }

        std::string_view place;
        if (i == 0 || !inWord(row[i - 1]))
            for (std::string_view const label : places)
                if (label.size() > place.size() && row.compare(i, label.size(), label) == 0
                    && (i + label.size() == row.size() || !inWord(row[i + label.size()])))
                    place = label;

        if (place.empty())
        {
            masked += row[i++];
            continue;
        }

        taken.push_back(place);
        masked += PlaceStandIn;
        i += place.size();
    }

    if (taken.empty())
        return link(row);

    // A stand-in is neither a name nor a marker, so the linking passes it on; were one lost all the same, the row
    // is linked as it is.
    std::string const linked = link(masked);
    if (static_cast<std::size_t>(std::count(linked.begin(), linked.end(), PlaceStandIn)) != taken.size())
        return link(row);

    std::string out;
    std::size_t next = 0;
    for (char const c : linked)
        if (c == PlaceStandIn)
            out.append(taken[next++]);
        else
            out += c;

    return out;
}

// A line of the model's own.
struct OwnText
{
    std::string Written;       // as the model wrote it (a note without the codes it stood behind)
    std::size_t After = 0;     // the row the model listed last before it; 0: none
    std::size_t Line = 0;
    std::size_t Listed = 0;    // how many rows the model had brought in when it wrote the line: a range in it
                               // is read against those
    // The rows whose codes it stood behind, as the note of a row shown already ("R1: only for Paladin" under
    // the row R1). Such a line begins in lower case, and it is a gloss of those rows, not the answer's opening.
    std::vector<std::size_t> About;
    std::vector<std::size_t> Names; // the rows whose codes stand in its words, in the order written
    bool        Blank = false;
};

// A row the answer shows.
struct Want
{
    std::size_t Mention = Top; // the line of the model's text it is shown for; what the server adds takes the
                               // mention of what it was added for
    bool        Entry = false;   // the model listed it by its code on a line of its own
    bool        Brought = false; // added so a verdict or header stands over something: the budget leaves it
    bool        Whole = false;   // of a list shown whole: outside the budget
    bool        Due = false;     // can be acted on now (RowBook::Due): the budget counts it and leaves it
    std::string Note;            // the model's words behind its code
    std::size_t Listed = 0;      // as OwnText::Listed, for the note
};

// The block of rows that stand together: a list, or the rows of one lookup that are in no list.
using BlockKey = std::pair<std::uint32_t, std::uint32_t>;

struct Block
{
    std::size_t              Mention = 0;
    std::size_t              Low = 0; // its lowest handle
    std::vector<std::size_t> Rows;
};

// Whether the player asked for a list whole: the lookup of `row` was then called with "all", which the row book keeps
// among that lookup's arguments.
bool AskedWhole(RowBook const& rows, std::size_t row)
{
    std::uint16_t const lookup = rows.LookupOf(row);
    if (!lookup || lookup > rows.Lookups().size())
        return false;

    nlohmann::json const call = nlohmann::json::parse(rows.Lookups()[lookup - 1].Arguments, nullptr, false);
    return call.is_object() && call.contains("all") && call["all"].is_boolean() && call["all"].get<bool>();
}

// How many entries of a list shown whole an answer shows. More when the player asked for the list whole.
std::size_t WholeCap(RowBook const& rows, std::size_t row)
{
    return AskedWhole(rows, row) ? MaxAskedEntries : MaxPinnedEntries;
}

// Whether an entry is about a thing that a verdict links: the verdict names it as the one to take ("Go for
// [[item:7001]] first."). Links by an id only: a place or a styled part names no entry.
bool LinksThingOf(std::string_view verdict, std::string_view entry)
{
    for (std::size_t at = verdict.find("[["); at != std::string_view::npos; at = verdict.find("[[", at + 2))
    {
        std::size_t const colon = verdict.find(':', at);
        std::size_t const close = verdict.find("]]", at);
        if (close == std::string_view::npos || colon >= close || verdict.compare(at, colon - at, "[[money") == 0)
            continue;

        std::string_view const id = verdict.substr(colon + 1, close - colon - 1);
        if (!id.empty() && id.find_first_not_of("0123456789") == std::string_view::npos
            && entry.find(verdict.substr(at, close + 2 - at)) != std::string_view::npos)
            return true;
    }

    return false;
}

// Whether the kind of a marker is a part of a row's words and no thing of its own: a styled part, or the name of a
// profession, which is a link for its tooltip alone.
bool IsStyle(std::string_view kind)
{
    return kind == "dim" || kind == "good" || kind == "warn" || kind == "bad" || kind == "money"
        || kind == "skill" || kind == "tip";
}

// Whether every entry of a list opens with the same thing and ties it to another one of one kind ("[item] is dropped
// by [npc]"): the others are what is listed. From four on; two or three such rows are facts about the first thing.
bool TiesThings(RowBook const& rows, std::vector<std::size_t> const& members)
{
    std::string subject, kind;
    std::set<std::string> seen;
    for (std::size_t const member : members)
    {
        std::string const* const row = rows.Find(member);
        if (!row)
            continue;

        std::size_t const close = row->compare(0, 2, "[[") == 0 ? row->find("]]") : std::string::npos;
        if (close == std::string::npos || (!subject.empty() && row->compare(0, close, subject) != 0))
            return false;

        subject = row->substr(0, close);
        // The next link that is no place and no styled part.
        std::string other, otherKind;
        for (std::size_t at = row->find("[[", close); at != std::string::npos && other.empty();
             at = row->find("[[", at + 2))
        {
            std::size_t const end = row->find("]]", at);
            std::size_t const colon = row->find(':', at);
            if (end == std::string::npos || colon >= end)
                return false;

            otherKind = row->substr(at + 2, colon - at - 2);
            if (otherKind != "loc" && !IsStyle(otherKind))
                other = row->substr(at, end - at);
        }

        if (other.empty() || (!kind.empty() && otherKind != kind) || !seen.insert(other).second)
            return false;

        kind = otherKind;
    }

    return seen.size() > LeadBrings;
}

// Whether the entries of a list are different things of one kind, each opening with its own link (the vendors that
// sell an item): what is left out of those is more of the same. The rows about one item, which open with that item
// or with words, are facts about it.
bool ListsThings(RowBook const& rows, std::vector<std::size_t> const& members)
{
    std::string kind;
    std::set<std::string> seen;
    for (std::size_t const member : members)
    {
        std::string const* const row = rows.Find(member);
        if (!row)
            continue;

        std::size_t const close = row->compare(0, 2, "[[") == 0 ? row->find("]]") : std::string::npos;
        std::size_t const colon = row->find(':');
        if (close == std::string::npos || colon >= close)
            return false;

        std::string const own = row->substr(2, colon - 2);
        if (IsStyle(own) || (!kind.empty() && own != kind) || !seen.insert(row->substr(0, close)).second)
            return false;

        kind = own;
    }

    return !kind.empty();
}

// The link a row opens with, without its closing brackets ("[[npc:5820"); empty for one that opens with words, and for
// a styled part, which is no thing.
std::string OpeningThing(std::string const& row)
{
    std::size_t const close = row.compare(0, 2, "[[") == 0 ? row.find("]]") : std::string::npos;
    std::size_t const colon = row.find(':');
    return close == std::string::npos || colon >= close || IsStyle(row.substr(2, colon - 2)) ? std::string()
                                                                                            : row.substr(0, close);
}

// The kind of thing such a link is of ("npc").
std::string KindOfThing(std::string const& link)
{
    return link.empty() ? std::string() : link.substr(2, link.find(':') - 2);
}

// Whether the entries of a list are who or what has one and the same thing: each opens with a link of its own and names
// that thing next ("[npc] in <Undercity> sells [item]").
bool HoldsOneThing(RowBook const& rows, std::vector<std::size_t> const& members)
{
    std::string held;
    for (std::size_t const member : members)
    {
        std::string const* const row = rows.Find(member);
        if (!row)
            continue;

        std::string const own = OpeningThing(*row);
        std::string next;
        for (std::size_t at = own.empty() ? own.npos : row->find("[[", own.size()); at != std::string::npos
             && next.empty(); at = row->find("[[", at + 2))
            if (std::string const link = OpeningThing(row->substr(at)); KindOfThing(link) != "loc")
                next = link;

        if (next.empty() || next == own || (!held.empty() && next != held))
            return false;

        held = next;
    }

    return !held.empty() && ListsThings(rows, members);
}

// In a list of several kinds of things (a portal, then the wings of the dungeon behind it) what an answer leaves out of
// a kind it shows two or more of, where each is a thing of its own.
std::size_t LeftOfKinds(RowBook const& rows, std::vector<std::size_t> const& shown,
    std::vector<std::size_t> const& leftOut)
{
    struct Kind
    {
        std::set<std::string> Things;
        std::size_t           Rows = 0;
        std::size_t           Shown = 0;
    };
    std::map<std::string, Kind> kinds;
    for (std::vector<std::size_t> const* const part : { &shown, &leftOut })
        for (std::size_t const row : *part)
        {
            std::string const link = OpeningThing(*rows.Find(row));
            Kind& kind = kinds[KindOfThing(link)];
            kind.Things.insert(link);
            ++kind.Rows;
            kind.Shown += part == &shown ? 1 : 0;
        }

    std::size_t left = 0;
    for (auto const& [name, kind] : kinds)
        if (!name.empty() && kind.Shown >= 2 && kind.Things.size() == kind.Rows)
            left += kind.Rows - kind.Shown;

    return left;
}

// Whether the one entry an answer shows of a list is what the answer is about: its only row (of `rowsShown`), or the
// thing its words name (`words`: the model's own lines, links made).
bool IsSubject(RowBook const& rows, std::vector<std::size_t> const& shown, std::size_t rowsShown,
    std::string_view words)
{
    return shown.size() == 1 && (rowsShown == 1 || LinksThingOf(words, *rows.Find(shown.front())));
}

// What the count line of a list says when an answer shows the entries `shown` and leaves out those of `leftOut`, which
// have a row; 0: it gets none. `leads`: the verdicts over the list the answer shows. `cut`: the budget took entries
// of it. `subject`: one entry is shown, and it is what the answer is about.
std::size_t CountOf(RowBook const& rows, std::uint16_t id, std::vector<std::size_t> const& shown,
    std::vector<std::size_t> const& leftOut, std::vector<std::size_t> const& leads, bool cut, bool subject)
{
    // A count always says all the answer does not show of its list: the entries left out and those the lookup held
    // back. A list the composer cut itself is counted whatever else holds.
    RowBook::List const& list = rows.Lists()[id - 1];
    std::size_t const hidden = list.Hidden + leftOut.size();
    // Whether the answer shows the list as a list: all the lookup kept of it, a good part, or the verdict that stands
    // over it. One or two rows without a verdict are a pick.
    bool const asList = leftOut.empty() || shown.size() >= 3 || !leads.empty();
    if (cut || (list.Counted && asList))
        return hidden;

    if (!list.Spec.Countable || shown.empty())
        return 0;

    // Who has one thing (its vendors, the creatures that drop it) is counted beside a single one of them too: alone
    // that one read as the only one there is.
    if (HoldsOneThing(rows, list.Members) || TiesThings(rows, list.Members))
        return hidden;

    // A list of different things is counted whatever its length once two of them are shown: with no word about the
    // rest, two herbs of three read as all there are. An entry the lookup took out of the list to open the answer with
    // is one of them; a verdict on a thing that is still in the list (a spell over its ranks) says what they are of.
    if (ListsThings(rows, list.Members))
    {
        std::set<std::string> entries;
        for (std::size_t const member : list.Members)
            if (std::string const* const row = rows.Find(member))
                entries.insert(OpeningThing(*row));

        bool const opened = std::any_of(leads.begin(), leads.end(), [&](std::size_t lead)
        {
            std::string const link = OpeningThing(*rows.Find(lead));
            return KindOfThing(link) == KindOfThing(*entries.begin()) && !entries.count(link);
        });
        if (shown.size() + (opened ? 1 : 0) >= 2)
            return hidden;

        // One of a long list, beside other rows, read as the only one there is (1 of 36 quests to pick up). (One picked
        // from names, to look it up, is what the answer is about.)
        bool const names = list.Lookup && rows.Lookups()[list.Lookup - 1].Names;
        return list.Counted && !subject && !names ? hidden : 0;
    }

    return LeftOfKinds(rows, shown, leftOut);
}

// The link that opens the head of a list, for a count line that has to say whose it is: with two or more such lists
// counted in one answer. Empty for a list without such a head, and for 0 (no list).
std::string HeadLink(RowBook const& rows, std::uint16_t list)
{
    std::size_t const head = list ? rows.Lists()[list - 1].Head : 0;
    std::string const* const text = head ? rows.Find(head) : nullptr;
    std::size_t const close = text && text->compare(0, 2, "[[") == 0 ? text->find("]]") : std::string::npos;
    if (close == std::string::npos || IsStyle(text->substr(2, text->find(':') - 2)))
        return {};

    return text->substr(0, close + 2);
}

// The name of a thing in normal form; a leading "the" does not count, as it counts in no name.
std::string ThingName(std::string_view words)
{
    std::string name = NormalName(words);
    return name.compare(0, 4, "the ") == 0 ? name.substr(4) : name;
}

bool DigitAt(std::string_view text, std::size_t at)
{
    return at < text.size() && std::isdigit(static_cast<unsigned char>(text[at]));
}

// Whether the comma at `at` only parts the thousands of a number ("6,000").
bool PartsThousands(std::string_view text, std::size_t at)
{
    return text[at] == ',' && at && DigitAt(text, at - 1) && DigitAt(text, at + 1) && DigitAt(text, at + 2)
        && DigitAt(text, at + 3) && !DigitAt(text, at + 4);
}

// The numbers of a text without links, each as one: "6,000" is 6000, and "40.9" stays whole. With `bare` none that
// carries its unit ("28%", "30g").
std::vector<std::string> NumbersIn(std::string_view text, bool bare = false)
{
    std::vector<std::string> out;
    for (std::size_t i = 0; i < text.size();)
    {
        if (!DigitAt(text, i))
        {
            ++i;
            continue;
        }

        std::string number;
        bool decimal = false;
        while (DigitAt(text, i))
        {
            number += text[i++];
            if (decimal || i >= text.size())
                continue;

            decimal = text[i] == '.' && DigitAt(text, i + 1);
            if (decimal)
                number += text[i++];
            else if (PartsThousands(text, i))
                ++i;
        }

        if (bare && i < text.size() && (text[i] == '%' || std::isalpha(static_cast<unsigned char>(text[i]))))
            continue;

        out.push_back(std::move(number));
    }

    return out;
}

// What stands in front of the player beside a sentence of the model's (the shown rows), with what the lookup said of
// just those rows. A fact of the sentence is new when it is not held here.
struct Held
{
    std::string           Words = "|"; // in normal form, parted where a link stood
    std::set<std::string> Things;      // the names of the things linked, whole
    std::set<std::string> Targets;     // "item:123"
    std::set<std::string> Zones;       // of the places linked, by their ids
    std::set<std::string> Numbers;
    bool                  Level = false; // a verdict was worked out for the asker's level
};

// Takes in a text with links: a row, or with `entry` the line of a lookup result behind one, which names a thing as
// "npc:77 Umi Thorson". Of what only the entry names, a place is held (where the linked thing is), a person, an item
// or a quest is not: "the recipe drops from [npc]" is an answer no row gives.
void Hold(Held& held, std::string_view text, bool entry, ComposeHooks const& hooks,
    std::function<std::string(std::string const&)> const& plain)
{
    static constexpr std::array<std::string_view, 6> kinds = { "item", "quest", "npc", "object", "spell", "dungeon" };
    std::string words;
    auto const part = [&]()
    {
        // Only the levels of an entry are taken for held (see ComposeAnswer), and a chance or a price is none.
        for (std::string const& number : NumbersIn(words, entry))
        {
            held.Numbers.insert(number);
            // "33.2 damage per second" is 33 in a sentence.
            if (number.find('.') != std::string::npos)
                held.Numbers.insert(std::to_string(std::lround(std::strtod(number.c_str(), nullptr))));
        }

        held.Words += " " + NormalName(words) + " |";
        words.clear();
    };
    auto const thing = [&](std::string const& target)
    {
        part();
        std::string name = plain("[[" + target + "]]");
        if (name.size() > 2 && name.front() == '[' && name[1] != '[')
            name = name.substr(1, name.size() - 2);

        if (!entry || target.compare(0, 8, "dungeon:") == 0)
        {
            held.Targets.insert(target);
            held.Things.insert(ThingName(name));
        }

        return name;
    };
    for (std::size_t i = 0; i < text.size();)
    {
        std::size_t const close = text.compare(i, 2, "[[") == 0 ? text.find("]]", i) : std::string_view::npos;
        if (close == std::string_view::npos)
        {
            std::size_t id = i;
            for (std::string_view const kind : kinds)
                if ((!i || !std::isalnum(static_cast<unsigned char>(text[i - 1])))
                    && text.compare(i, kind.size(), kind) == 0 && text.compare(i + kind.size(), 1, ":") == 0)
                    id = i + kind.size() + 1;

            if (id == i || !DigitAt(text, id))
            {
                words += text[i++];
                continue;
            }

            while (DigitAt(text, id))
                ++id;

            // Its name behind it is that of the thing, and no name of its own.
            std::string const name = thing(std::string(text.substr(i, id - i)));
            i = id;
            if (text.compare(i, 1, " ") == 0 && text.compare(i + 1, name.size(), name) == 0)
                i += 1 + name.size();

            continue;
        }

        std::string const marker(text.substr(i, close + 2 - i));
        std::string const kind = marker.substr(2, marker.find(':') - 2);
        i = close + 2;
        if (IsStyle(kind))
        {
            words += plain(marker);
            continue;
        }

        if (kind != "loc")
        {
            thing(marker.substr(2, marker.size() - 4));
            continue;
        }

        // "loc:zone:x:y", then its label, behind the ';' of a waypoint: it says the label and its zone. A sentence
        // that writes out x and y says what the link says.
        part();
        std::size_t at = marker.find_first_of(":]", 6);
        std::string const zone = marker.substr(6, at - 6);
        for (int field = 0; field < 2 && marker[at] == ':'; ++field)
        {
            std::size_t const next = marker.find_first_of(":]", at + 1);
            held.Numbers.insert(marker.substr(at + 1, next - at - 1));
            at = next;
        }

        if (std::size_t const way = marker.rfind(';'); way != std::string::npos)
            at = way;

        if (marker[at] != ']')
            words = WithoutWalk(std::string_view(marker).substr(at + 1, marker.size() - at - 3));

        part();
        held.Zones.insert(zone);
        if (hooks.ZoneName)
            words = hooks.ZoneName(zone);

        part();
    }

    part();
}

// The line of the lookup results that carries the code of a row, without that code.
std::string_view EntryBehind(std::string_view results, std::size_t row)
{
    std::string const tag = std::string(RowTag) + "R" + std::to_string(row);
    std::size_t at = results.find(tag);
    while (at != std::string_view::npos && DigitAt(results, at + tag.size()))
        at = results.find(tag, at + 1);

    if (at == std::string_view::npos)
        return {};

    std::string_view const before = results.substr(0, at);
    std::size_t const begin = before.rfind('\n');
    return begin == std::string_view::npos ? before : before.substr(begin + 1);
}

// Whether the first thing a line of a lookup result names is an NPC, an item or a quest ("- npc:77 Umi Thorson").
bool OpensWithLevelled(std::string_view entry)
{
    std::string_view kind = entry.substr(0, entry.find(':'));
    kind.remove_prefix(std::min(kind.size(), kind.find_first_not_of(" -")));
    return kind == "npc" || kind == "item" || kind == "quest";
}

// Whether a number is one of `held`, rounded where its zeros begin: "about 1400 points" beside 1422. From a thousand
// on, and never by more than a twentieth: a skill of 300 beside one of 290 is another number.
bool Rounds(std::string const& number, std::set<std::string> const& held)
{
    std::size_t const last = number.find_last_not_of('0');
    if (number.size() < 4 || number.size() > 9 || last == std::string::npos || last + 1 == number.size()
        || number.find('.') != std::string::npos)
        return false;

    double const value = std::strtod(number.c_str(), nullptr);
    double const step = std::pow(10.0, static_cast<double>(number.size() - 1 - last));
    return std::any_of(held.begin(), held.end(), [value, step](std::string const& other)
    {
        double const exact = std::strtod(other.c_str(), nullptr);
        return std::round(exact / step) * step == value && std::abs(exact - value) * 20 <= value;
    });
}

// Whether a sentence says something that is not held: a link, a place, a number, or a name that tells something
// (ComposeHooks::Telling).
bool AddsFact(std::string_view linked, Held const& held, ComposeHooks const& hooks,
    std::function<std::string(std::string const&)> const& plain)
{
    static constexpr std::size_t MaxNameWords = 8;
    auto const says = [&held](std::string const& name)
    {
        return held.Things.count(name) || held.Words.find(" " + name + " ") != std::string::npos;
    };

    // The sentence in words, and its links.
    std::string words;
    bool facts = false; // it states a fact that is held
    for (std::size_t i = 0; i < linked.size();)
    {
        std::size_t const close = linked.compare(i, 2, "[[") == 0 ? linked.find("]]", i) : std::string_view::npos;
        if (close == std::string_view::npos)
        {
            if (!PartsThousands(linked, i))
                words += linked[i];

            ++i;
            continue;
        }

        std::string const marker(linked.substr(i, close + 2 - i));
        std::string const kind = marker.substr(2, marker.find(':') - 2);
        i = close + 2;
        if (IsStyle(kind))
        {
            words += plain(marker);
            continue;
        }

        // A zone a sentence links by its name stands at its middle, another point than the row's place in it: places
        // are held against each other by their zones.
        words += '|';
        bool const known = kind == "loc"
            ? held.Zones.count(marker.substr(6, marker.find_first_of(":]", 6) - 6))
                || says(ThingName(marker.substr(marker.find_last_of(":;") + 1)))
            : held.Targets.count(marker.substr(2, marker.size() - 4)) || says(ThingName(plain(marker)));
        if (!known)
            return true;

        facts = true;
    }

    // The asker's level and what the question gives are known to the player. Beside no other number that is held
    // they are set against one the rows lack: "Felwood is well above your level 26".
    std::vector<std::string> const given = NumbersIn(hooks.Question);
    bool numbers = false;
    bool againstUnsaid = false;
    for (std::string const& number : NumbersIn(words))
    {
        bool const level = hooks.Level && number == std::to_string(hooks.Level);
        if (held.Numbers.count(number) || (level && held.Level) || Rounds(number, held.Numbers))
            numbers = true;
        else if (level || std::find(given.begin(), given.end(), number) != given.end())
            againstUnsaid = true;
        else
            return true;
    }

    if (againstUnsaid && !numbers)
        return true;

    facts = facts || numbers;
    if (!hooks.Telling)
        return false;

    // Whether the question holds a name, other than as a part of the name of a thing the rows link.
    auto const asked = [&](std::string const& name)
    {
        std::string question = " " + NormalName(hooks.Question) + " ";
        for (std::string const& other : held.Things)
            if (other.size() > name.size())
                if (std::size_t const at = question.find(" " + other + " "); at != std::string::npos)
                    question.replace(at, other.size() + 2, " | ");

        return question.find(" " + name + " ") != std::string::npos;
    };
    // "Whirlwind" is short for the linked [Glyph of Whirlwind] in a sentence that also states a fact of the rows.
    // Without one nothing ties it to them: "The Ice Mammoth is a mount" beside [Reins of the Ice Mammoth] is about
    // another thing.
    auto const shortened = [&](std::string const& name)
    {
        return facts && std::any_of(held.Things.begin(), held.Things.end(), [&name](std::string const& other)
        {
            return (" " + other + " ").find(" " + name + " ") != std::string::npos;
        });
    };

    auto const inWord = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '\'' || c == '-'; };
    for (std::size_t i = 0; i < words.size();)
    {
        if (!inWord(words[i]))
        {
            ++i;
            continue;
        }

        std::vector<std::size_t> ends; // where each word of the run from here ends
        for (std::size_t at = i; at < words.size() && inWord(words[at]) && ends.size() < MaxNameWords; ++at)
        {
            while (at < words.size() && inWord(words[at]))
                ++at;

            ends.push_back(at);
            if (at >= words.size() || words[at] != ' ')
                break;
        }

        // The longest name that begins here: a shorter one inside it is no name of its own.
        std::size_t end = ends.front();
        for (auto last = ends.rbegin(); last != ends.rend(); ++last)
        {
            std::string const written = words.substr(i, *last - i);
            if (!hooks.Telling(written))
                continue;

            std::string const name = ThingName(written);
            if (!says(name) && !shortened(name) && !asked(name))
                return true;

            end = *last;
            break;
        }

        i = end;
    }

    return false;
}

// Whether a row can open an answer in the place of a sentence: it opens with the link of its thing and goes on in
// words ("[npc] sells ..."). A label with parts behind it ("[item]: ...", "[item] (neck).") does not read as one.
bool OpensInWords(std::string_view row)
{
    if (row.compare(0, 2, "[[") != 0 || row.back() != '.' || row.find("  ") != std::string_view::npos)
        return false;

    std::string_view const kind = row.substr(2, row.find(':') - 2);
    if (kind == "loc" || IsStyle(kind))
        return false;

    // The thing's waypoint stands between its link and the words, and what only its tooltip says.
    std::size_t at = row.find("]]");
    while (at != std::string_view::npos)
    {
        at = row.find_first_not_of(' ', at + 2);
        if (at == std::string_view::npos || (row.compare(at, 6, "[[loc:") != 0 && row.compare(at, 6, "[[tip:") != 0))
            break;

        at = row.find("]]", at);
    }

    return at != std::string_view::npos && (row[at] == ',' || std::isalpha(static_cast<unsigned char>(row[at])));
}

// Whether every part of a sentence restates a row: it states a fact (see AddsFact), and at most two of its words stand
// neither in the row nor in the question ("and grows most in [place]"). What a part says beyond that ("..., so you
// can ride it now") can be held against nothing. One that only links the row's own thing, which `own` holds, has no
// such word to spare: "[item] is a poor choice" links it too.
bool EveryPartRestates(std::string_view linked, Held const& row, Held const& own, std::string_view question,
    ComposeHooks const& hooks, std::function<std::string(std::string const&)> const& plain)
{
    static constexpr std::size_t MaxOtherWords = 2;
    std::string known = row.Words + " " + NormalName(question) + " |";
    for (std::string const& name : row.Things)
        known += " " + name + " |";

    auto const otherWords = [&](std::string_view part)
    {
        Held said;
        Hold(said, part, false, hooks, plain);
        std::size_t others = 0;
        for (std::size_t at = 0; at < said.Words.size();)
        {
            std::size_t const end = std::min(said.Words.find(' ', at), said.Words.size());
            std::string const word = said.Words.substr(at, end - at);
            at = end + 1;
            // A number is held against the row's by AddsFact.
            if (!word.empty() && word != "|" && !DigitAt(word, 0) && known.find(" " + word + " ") == std::string::npos)
                ++others;
        }

        return others;
    };
    std::size_t start = 0;
    for (std::size_t i = 0; i <= linked.size(); ++i)
    {
        // A link is one piece: its name may hold a comma.
        while (linked.compare(i, 2, "[[") == 0 && linked.find("]]", i) != std::string_view::npos)
            i = linked.find("]]", i) + 2;

        bool const parts = i + 1 < linked.size() && linked[i + 1] == ' '
            && (linked[i] == ',' || linked[i] == ';' || linked[i] == '.');
        if (i < linked.size() && !parts)
            continue;

        std::string_view const part = linked.substr(start, i - start);
        if (!Trimmed(part).empty() && (!AddsFact(part, Held(), hooks, plain)
            || otherWords(part) > (AddsFact(part, own, hooks, plain) ? MaxOtherWords : 0)))
            return false;

        start = i + 1;
    }

    return true;
}

// Whether a sentence, as Hold took it in, names a thing ("item:123"): by its link or by its name.
bool NamesThing(Held const& said, std::string const& target,
    std::function<std::string(std::string const&)> const& plain)
{
    std::string const name = ThingName(plain("[[" + target + "]]"));
    return said.Targets.count(target) || said.Things.count(name)
        || said.Words.find(" " + name + " ") != std::string::npos;
}

// Whether a sentence names some, but not all, of several things of one kind a row links: it picks among them ("rare
// gems like [a] and [b]" of the twelve an ore gives).
bool PicksAmong(std::string_view linked, Held const& row, ComposeHooks const& hooks,
    std::function<std::string(std::string const&)> const& plain)
{
    Held said;
    Hold(said, linked, false, hooks, plain);
    std::map<std::string, std::pair<std::size_t, std::size_t>> ofKind; // named, all
    for (std::string const& target : row.Targets)
    {
        auto& [named, all] = ofKind[target.substr(0, target.find(':'))];
        named += NamesThing(said, target, plain);
        ++all;
    }

    return std::any_of(ofKind.begin(), ofKind.end(), [](auto const& kind)
    {
        return kind.second.first && kind.second.first < kind.second.second;
    });
}

// The row the answer ends with so far, which the next one stands directly under; 0 where its last line is no row.
std::size_t RowAbove(std::vector<AnswerLine> const& lines)
{
    return lines.empty() || lines.back().Kind != AnswerLine::Type::Row ? 0 : lines.back().Handle;
}
}

ComposedAnswer ComposeAnswer(std::string_view finalText, RowBook const& rows, std::vector<std::size_t> const& sent,
    ComposeHooks const& hooks)
{
    ComposedAnswer answer;
    // An answer the model did not write is none: no row is shown for a text that never came.
    if (Trimmed(finalText).empty())
        return answer;

    auto const link = [&hooks](std::string const& line) { return hooks.Link ? hooks.Link(line) : line; };
    auto const linkRow = [&hooks](std::string const& row) { return LinkRow(row, hooks.Link); };
    auto const plain = [&hooks](std::string const& linked)
    {
        return hooks.Plain ? hooks.Plain(linked) : StyledAsWords(linked);
    };

    std::map<std::size_t, std::vector<std::size_t>> underOf;
    auto const under = [&](std::size_t lead) -> std::vector<std::size_t> const&
    {
        auto found = underOf.find(lead);
        if (found == underOf.end())
            found = underOf.emplace(lead, rows.Under(lead)).first;

        return found->second;
    };

    std::vector<std::size_t> const certain = rows.Certain();
    std::map<std::size_t, Want> wanted;
    std::map<std::size_t, std::size_t> named; // rows a sentence names by a link, and the line it does so on
    auto const want = [&wanted](std::size_t row, std::size_t mention) -> Want&
    {
        auto const [at, added] = wanted.try_emplace(row);
        if (added)
            at->second.Mention = mention;
        else
            at->second.Mention = std::min(at->second.Mention, mention);

        return at->second;
    };

    // Whether a row is in the answer already when a line of the model's text is read: listed before, shown
    // first by the server, or a verdict over something listed or named before.
    auto const shownSoFar = [&](std::size_t row)
    {
        if (wanted.count(row) || std::find(certain.begin(), certain.end(), row) != certain.end())
            return true;

        if (!Leads(rows.KindOf(row)))
            return false;

        std::vector<std::size_t> const& members = under(row);
        return std::any_of(members.begin(), members.end(),
            [&](std::size_t member) { return wanted.count(member) || named.count(member); });
    };

    // ------------------------------------------------------------------------------------------
    // 1. The model's text, line by line: the rows it lists, and its own words
    // ------------------------------------------------------------------------------------------
    std::vector<OwnText> texts;
    // The rows the model's text brought in, in the order it did. A range ("R10-R6") is read against them, as
    // ExpandRows reads it: after listing R10, R2 and R6 it is those three, not the rows 6 to 10 by number.
    std::vector<std::size_t> inOrder;
    std::vector<std::size_t> noted; // the rows the model wrote a note behind
    auto const bring = [&](std::size_t row, std::size_t mention) -> Want&
    {
        if (!wanted.count(row))
            inOrder.push_back(row);

        return want(row, mention);
    };
    auto const upTo = [&inOrder](std::size_t count)
    {
        return std::vector<std::size_t>(inOrder.begin(),
            inOrder.begin() + static_cast<std::ptrdiff_t>(std::min(count, inOrder.size())));
    };

    std::size_t lastListed = 0;
    std::vector<std::string_view> const lines = LinesOf(finalText);
    for (std::size_t index = 0; index < lines.size(); ++index)
    {
        std::size_t const mention = index + 1;
        std::string words(lines[index]);
        std::vector<std::size_t> about; // the rows shown already whose codes the words stood behind
        // A note behind codes is read again as a line of its own ("R1: R2 is the pick"), as often as it begins
        // with codes: each reading is shorter than the one before.
        for (std::size_t before = words.size() + 1; words.size() < before;)
        {
            before = words.size();
            CodeLine const code = ReadCodeLine(words, rows, &inOrder);
            if (code.Kind == CodeLine::Type::Blank)
            {
                if (about.empty())
                {
                    OwnText blank;
                    blank.Blank = true;
                    blank.Line = mention;
                    texts.push_back(std::move(blank));
                }

                break;
            }

            if (code.Kind == CodeLine::Type::Nothing)
                break;

            if (code.Kind == CodeLine::Type::Entry)
            {
                std::vector<std::size_t> fresh;
                for (std::size_t const row : code.Rows)
                {
                    if (!shownSoFar(row))
                        fresh.push_back(row);
                    // A row a sentence only pointed at before is listed now, by its code on a line of its own.
                    else if (auto const pointed = wanted.find(row); pointed != wanted.end())
                        pointed->second.Entry = true;
                }

                if (fresh.empty())
                {
                    // Every row of the line is in the answer already: what the model wrote behind the codes
                    // is a sentence about them ("R1: only for Paladin" under the row R1), not a second entry.
                    if (code.Note.empty())
                        break;

                    about.insert(about.end(), code.Rows.begin(), code.Rows.end());
                    words = code.Note;
                    continue;
                }

                for (std::size_t const row : fresh)
                    bring(row, mention).Entry = true;

                lastListed = fresh.back();
                if (!code.Note.empty())
                {
                    Want& how = wanted[fresh.back()];
                    how.Note = code.Note;
                    how.Listed = inOrder.size();
                    noted.push_back(fresh.back());
                }

                break;
            }

            std::size_t const listedBefore = inOrder.size();
            NamedLine const line = NameRows(words, rows, &inOrder);
            // Rows pointed at beside the words are shown; so are those a code in the words cannot name, in
            // the place of the line.
            for (std::size_t const row : line.Unnamed ? line.Rows : line.Beside)
            {
                Want& how = bring(row, mention);
                // A header that is pointed at is listed: it comes with its entries, as when its code stands
                // alone. Pointed at and then left without them, neither the sentence nor the header remained.
                if (rows.KindOf(row) == RowKind::Header)
                    how.Entry = true;
            }

            if (line.Unnamed)
            {
                answer.Notes.emplace_back("the model's sentence named a row no link can stand for: its rows are "
                                          "shown instead");
                break;
            }

            for (std::size_t const row : line.Rows)
            {
                if (std::find(line.Beside.begin(), line.Beside.end(), row) != line.Beside.end())
                    continue;

                // A verdict the sentence names is shown as the row it is; any other row is named by its link.
                if (Leads(rows.KindOf(row)))
                    bring(row, mention);
                else
                    named.try_emplace(row, mention);
            }

            OwnText text;
            text.Written = words;
            text.After = lastListed;
            text.Line = mention;
            text.Listed = listedBefore;
            text.About = about;
            text.Names = line.Rows;
            texts.push_back(std::move(text));
            break;
        }
    }

    // ------------------------------------------------------------------------------------------
    // 2. What the server adds: the rows that open the answer, whole lists, entries under a lone header
    // ------------------------------------------------------------------------------------------
    // What the player was sent already stays first, in the order sent and each row once; then the certain rows.
    std::vector<std::size_t> top;
    for (std::size_t const row : sent)
        if (rows.Find(row) && std::find(top.begin(), top.end(), row) == top.end())
            top.push_back(row);

    std::set<std::size_t> const sentRows(top.begin(), top.end());
    for (std::size_t const row : certain)
        if (rows.Find(row) && std::find(top.begin(), top.end(), row) == top.end())
            top.push_back(row);

    auto const onTop = [&top](std::size_t row) { return std::find(top.begin(), top.end(), row) != top.end(); };

    // The quests to pick up are looked up beside "where should I level next", and their "You can hand in 1 of your
    // quests" opened that answer. The verdict of the other lookup opens it, and the offer stands behind that lookup's
    // rows, where the answer shows one of these or the verdict of the offer (RowBook::NoteOffer). Where the model's
    // sentence only names one of them, that sentence is the answer and the verdict stays out.
    auto const offered = [&rows](std::size_t row)
    {
        std::uint16_t const lookup = rows.LookupOf(row);
        return lookup && rows.Lookups()[lookup - 1].Offer;
    };
    bool offersLast = false;
    std::set<std::size_t> staysOut;
    for (std::size_t const row : rows.Certain(true))
    {
        if (onTop(row) || !rows.Find(row))
            continue;

        bool opens = std::any_of(wanted.begin(), wanted.end(),
            [&](auto const& entry) { return rows.LookupOf(entry.first) == rows.LookupOf(row); });
        for (std::size_t lead = 1; !opens && lead <= rows.Size(); ++lead)
            opens = offered(lead) && Leads(rows.KindOf(lead)) && rows.Find(lead) && shownSoFar(lead);

        if (opens)
        {
            top.push_back(row);
            offersLast = true;
        }
        else
            staysOut.insert(row);
    }

    // The verdicts and headers the model listed by their own code.
    std::vector<std::size_t> listedLeads;
    for (auto const& [row, how] : wanted)
        if (how.Entry && rows.KindOf(row) != RowKind::Plain)
            listedLeads.push_back(row);

    // Entries the composer itself takes out of a list: past the cap of a whole list, past the budget.
    std::map<std::uint16_t, std::size_t> cutOf;
    auto const keyOf = [&rows](std::size_t row)
    {
        std::uint16_t const list = rows.ListOf(row);
        return list ? BlockKey(0, list) : BlockKey(1u + rows.LookupOf(row), 0);
    };

    for (std::vector<std::size_t> const& group : rows.Wholes())
    {
        // One of its codes written anywhere, or the code of a verdict that stands over it, shows it whole.
        std::size_t mention = 0;
        auto const seen = [&mention](std::size_t at) { mention = mention ? std::min(mention, at) : at; };
        for (std::size_t const row : group)
        {
            if (auto const found = wanted.find(row); found != wanted.end())
                seen(std::max<std::size_t>(found->second.Mention, 1));

            if (auto const found = named.find(row); found != named.end())
                seen(found->second);
        }

        for (std::size_t const lead : listedLeads)
            if (std::vector<std::size_t> const& members = under(lead);
                std::any_of(members.begin(), members.end(),
                    [&group](std::size_t member) { return std::binary_search(group.begin(), group.end(), member); }))
                seen(std::max<std::size_t>(wanted[lead].Mention, 1));

        if (!mention)
            continue;

        // Each list of the group is whole up to MaxPinnedEntries of it ("list every one" over four herbs, three
        // kinds of ore and nine fish is three lists, none of them long), and further when the player asked for
        // it whole (WholeCap). A row that stands on top is one of them and stays. The rows of the group that are
        // in no list (a result line with several codes gives only its last one to the list) are few and all come.
        std::size_t const cap = group.empty() ? MaxPinnedEntries : WholeCap(rows, group.front());
        std::map<std::uint16_t, std::size_t> shown;
        for (std::size_t const row : group)
            if (rows.Find(row) && onTop(row))
                ++shown[rows.ListOf(row)];

        for (std::size_t const row : group)
        {
            if (!rows.Find(row) || onTop(row))
                continue;

            std::uint16_t const list = rows.ListOf(row);
            if (!list || ++shown[list] <= cap)
                want(row, mention).Whole = true;
            else
            {
                // Past what a whole list may show: counted, not shown.
                wanted.erase(row);
                ++cutOf[list];
            }
        }
    }

    // The entries that can be acted on now open what the answer shows of their lookup: "you can hand in 2 of your 8
    // quests" stood over one of the two and quests still in progress.
    for (std::uint16_t lookup = 1; lookup <= rows.Lookups().size(); ++lookup)
    {
        std::vector<std::size_t> const due = rows.Due(lookup);
        if (due.empty())
            continue;

        auto const ofIt = [&](std::size_t row) { return rows.LookupOf(row) == lookup; };
        std::optional<std::size_t> mention;
        if (std::any_of(top.begin(), top.end(), ofIt))
            mention = Top;

        for (auto const& [row, how] : wanted)
            if (ofIt(row))
                mention = std::min(mention.value_or(how.Mention), how.Mention);

        for (auto const& [row, line] : named)
            if (ofIt(row))
                mention = std::min(mention.value_or(line), line);

        for (std::size_t const row : due)
            if (mention && !onTop(row))
                want(row, *mention).Due = true;
    }

    // A header the model wrote by its own code, with too little shown of its list ("sells 12 items" and no
    // item under it): the first entries come with it. A verdict is whole in itself and brings nothing: "its
    // loot is for later" under a boss needs no loot rows.
    for (std::size_t const lead : listedLeads)
    {
        if (rows.KindOf(lead) != RowKind::Header)
            continue;

        std::vector<std::size_t> members;
        for (std::size_t const member : under(lead))
            if (rows.Find(member))
                members.push_back(member);

        std::size_t const needed = std::min(LeadBrings, members.size());
        std::size_t have = static_cast<std::size_t>(std::count_if(members.begin(), members.end(),
            [&wanted](std::size_t member) { return wanted.count(member) != 0; }));
        std::size_t const mention = wanted[lead].Mention;
        for (std::size_t i = 0; i < members.size() && have < needed; ++i)
            if (!wanted.count(members[i]))
            {
                want(members[i], mention).Brought = true;
                ++have;
            }
    }

    // The heads of lists that are verdict rows ("[npc] drops these.", LeadPlace::Heads) promise entries. Where
    // the model listed them and no entry (another verdict beside them is none), the lists are what it meant to
    // show: each head brings the first of its entries, as many heads as the budget has rows. A head left without
    // one goes in step 3.
    auto const heads = [&rows](std::size_t row)
    {
        std::uint16_t const list = rows.ListOf(row);
        return Leads(rows.KindOf(row)) && list && rows.Lists()[list - 1].Head == row;
    };
    std::vector<std::size_t> listedHeads;
    std::copy_if(listedLeads.begin(), listedLeads.end(), std::back_inserter(listedHeads), heads);
    if (listedLeads.size() == wanted.size())
    {
        std::size_t const each = listedHeads.size() == 1 ? LeadBrings : 1;
        for (std::size_t i = 0; i < std::min(listedHeads.size(), RowBudget); ++i)
        {
            std::size_t brought = 0;
            for (std::size_t const member : under(listedHeads[i]))
                if (brought < each && rows.Find(member) && rows.KindOf(member) == RowKind::Plain)
                {
                    want(member, wanted[listedHeads[i]].Mention).Brought = true;
                    ++brought;
                }
        }
    }

    // ------------------------------------------------------------------------------------------
    // 3. Order, a text once, the budget, and where the headers and verdicts go
    // ------------------------------------------------------------------------------------------
    std::map<BlockKey, Block> blocks;
    for (auto const& [row, how] : wanted)
    {
        if (onTop(row) || Leads(rows.KindOf(row)) || !rows.Find(row))
            continue;

        Block& block = blocks[keyOf(row)];
        block.Mention = block.Rows.empty() ? how.Mention : std::min(block.Mention, how.Mention);
        block.Low = block.Rows.empty() ? row : std::min(block.Low, row);
        block.Rows.push_back(row);
    }

    std::vector<BlockKey> order;
    for (auto& [key, block] : blocks)
    {
        // A header stands in front of its entries whatever its number.
        std::stable_sort(block.Rows.begin(), block.Rows.end(), [&rows](std::size_t left, std::size_t right)
        {
            bool const headLeft = rows.KindOf(left) == RowKind::Header;
            bool const headRight = rows.KindOf(right) == RowKind::Header;
            return headLeft != headRight ? headLeft : left < right;
        });
        order.push_back(key);
    }

    // The lists of a lookup that opened them itself stand in the order the model wrote of them. Lists that
    // are the sections of a lookup's text stay in the lookup's own order, and it is the lookups that follow the
    // model: the sections are not always the lists they look like (the second match of a dungeon lookup begins
    // in the last section of the first), and in handle order such a lookup still reads as it was written.
    std::map<std::uint16_t, std::size_t> lookupMention;
    for (auto const& [key, block] : blocks)
    {
        std::uint16_t const lookup = rows.LookupOf(block.Low);
        auto const [at, added] = lookupMention.try_emplace(lookup, block.Mention);
        if (!added)
            at->second = std::min(at->second, block.Mention);
    }

    auto const ownLists = [&rows](std::size_t row)
    {
        std::uint16_t const lookup = rows.LookupOf(row);
        return lookup && rows.Lookups()[lookup - 1].OwnLists;
    };
    std::sort(order.begin(), order.end(), [&](BlockKey const& left, BlockKey const& right)
    {
        Block const& a = blocks[left];
        Block const& b = blocks[right];
        if (offersLast && offered(a.Low) != offered(b.Low))
            return offered(b.Low);

        std::size_t const mentionA = ownLists(a.Low) ? a.Mention : lookupMention[rows.LookupOf(a.Low)];
        std::size_t const mentionB = ownLists(b.Low) ? b.Mention : lookupMention[rows.LookupOf(b.Low)];
        return mentionA != mentionB ? mentionA < mentionB : a.Low < b.Low;
    });

    // A text two rows share is shown once: the later row is in the answer without a line of its own ("minimum
    // level 80" under the 10-player raid and again under the 25-player one). A verdict is read as the player
    // reads it: "You are in no group: [Azjol-Nerub] needs 5 players" for the normal dungeon and for the heroic
    // one is the same statement twice. Two entries that link two things of one name stay two entries.
    std::map<std::size_t, std::string> wordsOf;
    auto const words = [&](std::size_t row) -> std::string const&
    {
        auto found = wordsOf.find(row);
        if (found == wordsOf.end())
        {
            std::string const& text = *rows.Find(row);
            found = wordsOf.emplace(row, Leads(rows.KindOf(row)) ? plain(linkRow(text)) : text).first;
        }

        return found->second;
    };

    std::vector<std::size_t> body; // the rows under the opening ones, verdicts not yet among them
    for (BlockKey const& key : order)
        for (std::size_t const row : blocks[key].Rows)
            body.push_back(row);

    // All the rows of a lookup that opened no list are in handle order, also the ones its text puts in no section
    // (a line with several codes gives only its last one to the section).
    for (std::size_t from = 0; from < body.size();)
    {
        std::size_t to = from + 1;
        while (to < body.size() && rows.LookupOf(body[to]) == rows.LookupOf(body[from]))
            ++to;

        if (!ownLists(body[from]))
            std::sort(body.begin() + static_cast<std::ptrdiff_t>(from), body.begin() + static_cast<std::ptrdiff_t>(to));

        from = to;
    }

    // The entry the model's sentence names first is the one that answers: it leads its list, where the budget does
    // not reach it. A whole list (the steps of a way) keeps its order.
    std::size_t pick = 0;
    auto const said = std::find_if(texts.rbegin(), texts.rend(), [](OwnText const& text) { return !text.Blank; });
    if (said != texts.rend())
        for (std::size_t const row : said->Names)
            if (rows.KindOf(row) == RowKind::Plain && std::find(body.begin(), body.end(), row) != body.end())
            {
                pick = row;
                break;
            }

    // With no entry named by the sentence, the one a verdict over the list names is: another shown in full under "Go
    // for [X] first" would say two things.
    for (std::size_t lead = 1; !pick && lead <= rows.Size(); ++lead)
        if (rows.KindOf(lead) == RowKind::Verdict && rows.Find(lead))
            for (std::size_t const row : under(lead))
                if (!rows.MoreOf(row).empty() && std::find(body.begin(), body.end(), row) != body.end()
                    && LinksThingOf(*rows.Find(lead), *rows.Find(row)))
                {
                    pick = row;
                    break;
                }

    if (pick && !rows.MoreOf(pick).empty() && !wanted[pick].Whole)
    {
        auto const lead = [&](std::vector<std::size_t>& among)
        {
            auto const first = std::find_if(among.begin(), among.end(), [&](std::size_t row)
                { return rows.KindOf(row) == RowKind::Plain && keyOf(row) == keyOf(pick); });
            auto const own = std::find(first, among.end(), pick);
            if (own != among.end())
                std::rotate(first, own, own + 1);
        };
        lead(blocks[keyOf(pick)].Rows);
        lead(body);
    }

    // Whether a row says what a row seen before says, in words or as the same text: two lookups write "Your quest
    // log is empty" once as a verdict and once as an entry, and those two are read differently above. An entry under a
    // head of its own says it of that head: a recipe with the same small chance from two bosses is two statements, and
    // the boss whose rows had all been said of another one was left out without a word.
    auto const seenBefore = [&](std::set<std::string>& seen, std::size_t row)
    {
        std::uint16_t const list = rows.KindOf(row) == RowKind::Plain ? rows.ListOf(row) : 0;
        std::string const within = list && rows.Lists()[list - 1].Head ? std::to_string(list) + "\n" : std::string();
        bool const before = seen.count(within + words(row)) || seen.count(within + *rows.Find(row));
        seen.insert(within + words(row));
        seen.insert(within + *rows.Find(row));
        return before;
    };

    std::set<std::size_t> twice;
    auto const markRepeats = [&]
    {
        twice.clear();
        std::set<std::string> seenTexts;
        for (std::size_t const row : top)
            seenBefore(seenTexts, row);

        for (std::size_t const row : body)
            if (seenBefore(seenTexts, row))
                twice.insert(row);
    };

    // The budget, for the entries of lists that hold more than the answer can show: the lists a lookup cut or
    // handed over as lists. The rows of a lookup about one thing (a dungeon's requirements, the sources of an
    // item) are its full picture and stay. A list shown as a list (more than three rows) loses its tail first,
    // the longest before the others; after that the answer loses rows from its end.
    {
        auto const counted = [&](std::size_t row)
        {
            std::uint16_t const list = rows.ListOf(row);
            return rows.KindOf(row) == RowKind::Plain && list && rows.Lists()[list - 1].Counted;
        };
        // An entry on top was sent or is certain: it uses the budget and cannot be taken back. What can be acted on
        // now stays as well, and leaves room for a few of the others.
        std::size_t const due = static_cast<std::size_t>(std::count_if(wanted.begin(), wanted.end(),
            [&counted](auto const& entry) { return entry.second.Due && counted(entry.first); }));
        std::size_t const fixed = std::min(due, RowBudget - LeadBrings)
            + static_cast<std::size_t>(std::count_if(top.begin(), top.end(), counted));
        for (;;)
        {
            // Which row repeats which is read again after every cut: when the row that held a text goes, the
            // next row with that text is shown, and counted, in its place. Marked once before the budget, that
            // row stayed a repeat of a row no longer there and its text stood nowhere.
            markRepeats();
            std::map<BlockKey, std::vector<std::size_t>> open;
            std::size_t total = fixed;
            for (BlockKey const& key : order)
                for (std::size_t const row : blocks[key].Rows)
                    if (Want const& how = wanted[row];
                        counted(row) && !how.Whole && !how.Brought && !how.Due && !twice.count(row))
                    {
                        open[key].push_back(row);
                        ++total;
                    }

            if (total <= RowBudget)
                break;

            BlockKey const* from = nullptr;
            for (auto it = order.rbegin(); it != order.rend(); ++it)
                if (open[*it].size() > LeadBrings && (!from || open[*it].size() > open[*from].size()))
                    from = &*it;

            // Lists under heads of their own (the loot of each boss) then give way evenly, down to one entry each:
            // cut from the end, the last bosses of a dungeon went whole.
            if (!from)
                for (auto it = order.rbegin(); it != order.rend(); ++it)
                    if (open[*it].size() > 1 && !it->first && it->second && rows.Lists()[it->second - 1].Head
                        && (!from || open[*it].size() > open[*from].size()))
                        from = &*it;

            for (auto it = order.rbegin(); !from && it != order.rend(); ++it)
                if (!open[*it].empty())
                    from = &*it;

            if (!from)
                break;

            std::size_t const row = open[*from].back();
            std::vector<std::size_t>& shown = blocks[*from].Rows;
            shown.erase(std::remove(shown.begin(), shown.end(), row), shown.end());
            body.erase(std::remove(body.begin(), body.end(), row), body.end());
            wanted.erase(row);
            ++cutOf[static_cast<std::uint16_t>(from->second)];
        }

        // A list with nothing left stands nowhere among the rows: step 4 counts it in the closing line.
        order.erase(std::remove_if(order.begin(), order.end(),
            [&blocks](BlockKey const& key) { return blocks[key].Rows.empty(); }), order.end());
    }

    // A header is shown with its list: when enough of the list is, or when the model wrote its code. (A head
    // that is a verdict row is placed with the verdicts below.)
    for (std::size_t i = 0; i < rows.Lists().size(); ++i)
    {
        RowBook::List const& list = rows.Lists()[i];
        if (!list.Head || rows.KindOf(list.Head) != RowKind::Header || !rows.Find(list.Head) || onTop(list.Head))
            continue;

        std::size_t const shown = static_cast<std::size_t>(std::count_if(list.Members.begin(), list.Members.end(),
            [&wanted](std::size_t member) { return wanted.count(member) != 0; }));
        bool const enough = shown && shown >= std::min(LeadBrings, list.Members.size());
        auto const at = std::find(body.begin(), body.end(), list.Head);
        if (at != body.end() && !enough && !list.Members.empty())
        {
            body.erase(at);
            wanted.erase(list.Head);
        }
        else if (at == body.end() && enough)
        {
            auto const first = std::find_if(body.begin(), body.end(),
                [&list](std::size_t row)
                {
                    return std::find(list.Members.begin(), list.Members.end(), row) != list.Members.end();
                });
            if (first != body.end())
            {
                want(list.Head, wanted[*first].Mention);
                body.insert(first, list.Head);
            }
        }
    }

    // The verdicts. One about its whole lookup (RowBook::Opens) goes in front of the first shown row it stands over.
    // Any other keeps the place its lookup gave it among that lookup's rows: such a lookup
    // may write the thing's own row first and its judgement under it ("[Booty Bay], part of Stranglethorn Vale"
    // above "Level 23 is 8 below the level range"), and which of the two answers is the question's to say, not
    // the server's. A verdict with nothing shown under it (the model wrote its code alone, or only named one of
    // its rows in a sentence) stands where it was written.
    std::map<std::size_t, std::vector<std::size_t>> inFront; // a row and the verdicts that go in front of it
    std::map<std::size_t, std::vector<std::size_t>> behind;  // a row and the verdicts that go behind it
    std::vector<std::pair<std::size_t, std::size_t>> alone;   // mention, verdict
    for (std::size_t row = 1; row <= rows.Size(); ++row)
    {
        if (!Leads(rows.KindOf(row)) || !rows.Find(row) || onTop(row))
            continue;

        std::vector<std::size_t> const& members = under(row);
        auto const over = [&](std::size_t shown)
        {
            return rows.KindOf(shown) == RowKind::Plain && !twice.count(shown)
                && std::binary_search(members.begin(), members.end(), shown);
        };
        auto const first = std::find_if(body.begin(), body.end(), over);
        if (first != body.end())
        {
            want(row, wanted[*first].Mention);
            // Among the rows of its own lookup: in front of the first that the lookup wrote under it, else
            // behind the last of them.
            auto const sameLookup = [&](std::size_t shown) { return rows.LookupOf(shown) == rows.LookupOf(row); };
            auto const next = std::find_if(body.begin(), body.end(),
                [&](std::size_t shown) { return shown > row && sameLookup(shown); });
            auto const last = std::find_if(body.rbegin(), body.rend(), sameLookup);
            // One about its whole lookup: above the head of the list the first of them is in.
            if (rows.Opens(row))
            {
                std::vector<std::size_t>& leads = inFront[*first];
                leads.insert(std::find_if(leads.begin(), leads.end(),
                    [&rows](std::size_t lead) { return !rows.Opens(lead); }), row);
            }
            else if (next == body.end() && last == body.rend())
                inFront[*first].push_back(row);
            else if (next != body.end())
                inFront[*next].push_back(row);
            else
                behind[*last].push_back(row);

            continue;
        }

        if (auto const listed = wanted.find(row); listed != wanted.end())
        {
            alone.emplace_back(listed->second.Mention, row);
            continue;
        }

        std::size_t mention = 0;
        for (std::size_t const member : members)
            if (auto const found = named.find(member); found != named.end())
                mention = mention ? std::min(mention, found->second) : found->second;

        if (mention && !staysOut.count(row))
        {
            want(row, mention);
            alone.emplace_back(mention, row);
        }
    }

    // A verdict that only says what the entries under it are (the head of its list: "[npc] drops these.") promises
    // entries. With none of them shown it is left out, and another verdict of that list ("its loot is for later")
    // stands without it. Where it is the only row the answer has, it stays: the answer would have no row at all.
    {
        bool const others = !top.empty() || !body.empty()
            || std::any_of(alone.begin(), alone.end(), [&heads](auto const& lone) { return !heads(lone.second); });
        for (auto lone = alone.begin(); others && lone != alone.end();)
        {
            if (!heads(lone->second))
            {
                ++lone;
                continue;
            }

            answer.Notes.emplace_back("the heading of a list the answer shows no entry of: left out");
            wanted.erase(lone->second);
            lone = alone.erase(lone);
        }
    }

    std::vector<std::size_t> sequence = top;
    {
        std::sort(alone.begin(), alone.end());
        std::size_t next = 0;
        std::set<std::size_t> placed;
        auto const place = [&](std::size_t row)
        {
            if (auto const leads = inFront.find(row); leads != inFront.end())
                for (std::size_t const lead : leads->second)
                    if (placed.insert(lead).second)
                        sequence.push_back(lead);
        };

        for (std::size_t i = 0; i < body.size(); ++i)
        {
            std::size_t const row = body[i];
            // A verdict with nothing under it stands before the rows written after it.
            while (next < alone.size() && alone[next].first <= wanted[row].Mention
                   && (i == 0 || keyOf(body[i - 1]) != keyOf(row)))
                sequence.push_back(alone[next++].second);

            // The verdicts of a list go above its header.
            if (rows.KindOf(row) == RowKind::Header && i + 1 < body.size())
                place(body[i + 1]);

            place(row);
            sequence.push_back(row);
            if (auto const leads = behind.find(row); leads != behind.end())
                for (std::size_t const lead : leads->second)
                    if (placed.insert(lead).second)
                        sequence.push_back(lead);
        }

        while (next < alone.size())
            sequence.push_back(alone[next++].second);

        // Two verdicts that say the same are one line as well.
        std::set<std::string> seenTexts;
        for (std::size_t const row : sequence)
            if (!twice.count(row) && seenBefore(seenTexts, row))
                twice.insert(row);
    }

    // A row whose facts all stand in rows above it (RowBook::AddFacts): the entry a verdict picked and described.
    std::set<std::string> facts;
    for (std::size_t const row : sequence)
        if (!sentRows.count(row) && !twice.count(row) && rows.ToldBy(row, facts))
            twice.insert(row);
        else if (!twice.count(row))
            facts.insert(rows.FactsOf(row).begin(), rows.FactsOf(row).end());

    // A row that another one begins with, word for word ("[npc] sells [item], 1000g." and the same with "You have
    // 806g: not enough for it."), is that other row told in part: the whole of it is shown, in the place of the first
    // of the two.
    std::map<std::size_t, std::size_t> fuller;
    for (auto at = sequence.begin(); at != sequence.end(); ++at)
    {
        std::string const& part = *rows.Find(*at);
        if (twice.count(*at) || sentRows.count(*at) || part.empty() || part.back() != '.')
            continue;

        auto const tellsAll = [&](std::size_t row)
        {
            std::string const& text = *rows.Find(row);
            return !twice.count(row) && text.size() > part.size() + 1 && text.compare(0, part.size(), part) == 0
                && text[part.size()] == ' ';
        };
        if (std::any_of(sequence.begin(), at, tellsAll))
        {
            twice.insert(*at);
            continue;
        }

        auto const whole = std::find_if(at + 1, sequence.end(),
            [&](std::size_t row) { return !sentRows.count(row) && tellsAll(row); });
        if (whole != sequence.end())
        {
            fuller[*at] = *whole;
            twice.insert(*whole);
        }
    }

    // With no entry named by either, the first shown one that has more to say is the one shown in full. What
    // the player was sent already stands as it was sent.
    if (!pick)
        for (std::size_t const row : sequence)
            if (!twice.count(row) && !sentRows.count(row) && !rows.MoreOf(row).empty())
            {
                pick = row;
                break;
            }

    // The rows as they are shown. The model's words behind a code go at the end of its row, dimmed and cut to
    // a few words: not behind a row that is a whole sentence, and not when they state nothing the row does not.
    // A row of which the links leave nothing (its one link is of a thing the game does not know) has no line.
    std::map<std::size_t, std::string> shownText;
    for (auto at = sequence.begin(); at != sequence.end();)
    {
        std::size_t const row = *at;
        if (twice.count(row))
        {
            ++at;
            continue;
        }

        auto const told = fuller.find(row);
        std::size_t const source = told == fuller.end() ? row : told->second;
        std::string text = *rows.Find(source);
        if (source == pick)
            text += rows.MoreOf(source);

        if (auto const how = wanted.find(row); how != wanted.end() && !how->second.Note.empty())
        {
            std::vector<std::size_t> const before = upTo(how->second.Listed);
            std::string const said =
                WrapBareIds(FirstWords(NameRows(how->second.Note, rows, &before).Text, MaxNoteWords));
            if (text.back() == '.')
                answer.Notes.emplace_back("the model's note behind a row that is a sentence: left out");
            else if (HoldsCode(said))
                answer.Notes.emplace_back("the model's note behind a row still held a row code: left out");
            else if (RepeatsRow(link(said), text))
                answer.Notes.emplace_back("the model's note behind a row only repeated the row: left out");
            else
                text += "  " + (said.find("[[") == std::string::npos ? "[[dim:" + CleanPart(said) + "]]" : said);
        }

        text = CollapseEcho(linkRow(text));
        if (Trimmed(text).empty())
        {
            answer.Notes.emplace_back("a row came out empty when its links were made: left out");
            at = sequence.erase(at);
            continue;
        }

        shownText[row] = std::move(text);
        ++at;
    }

    // ------------------------------------------------------------------------------------------
    // 4. One count line a list
    // ------------------------------------------------------------------------------------------
    std::set<std::size_t> const inAnswer(sequence.begin(), sequence.end());
    std::map<std::uint16_t, std::size_t> lastOf; // a list and its last entry that has a line of its own
    std::vector<std::uint16_t> listsUsed;        // the lists the answer shows a row of, in the order shown
    for (std::size_t const row : sequence)
    {
        std::uint16_t const list = rows.ListOf(row);
        if (!list || rows.KindOf(row) != RowKind::Plain)
            continue;

        if (std::find(listsUsed.begin(), listsUsed.end(), list) == listsUsed.end())
            listsUsed.push_back(list);

        if (!twice.count(row))
            lastOf[list] = row;
    }

    // Two or more lists under heads of their own out of one lookup (some of a dungeon's bosses): the others of that
    // lookup are left out as well, whether the model listed a row of them or not.
    {
        std::map<std::uint16_t, std::size_t> headed;
        for (std::uint16_t const list : listsUsed)
            if (rows.Lists()[list - 1].Head)
                ++headed[rows.Lists()[list - 1].Lookup];

        for (std::size_t i = 0; i < rows.Lists().size(); ++i)
            if (RowBook::List const& list = rows.Lists()[i];
                list.Head && list.Lookup && !list.Members.empty() && headed.count(list.Lookup)
                && headed[list.Lookup] > 1
                && std::find(listsUsed.begin(), listsUsed.end(), i + 1) == listsUsed.end())
                cutOf.try_emplace(static_cast<std::uint16_t>(i + 1), 0);
    }

    // Then the lists it shows nothing of because the budget took every row the model listed of them.
    for (auto const& [list, cut] : cutOf)
        if (std::find(listsUsed.begin(), listsUsed.end(), list) == listsUsed.end())
            listsUsed.push_back(list);

    std::string written; // the model's own lines, with their links
    for (OwnText const& text : texts)
        written += link(NameRows(text.Written, rows).Text) + "\n";

    for (std::uint16_t const id : listsUsed)
    {
        RowBook::List const& list = rows.Lists()[id - 1];
        ListUse use;
        use.List = id;
        use.More = list.Hidden;
        for (std::size_t const member : list.Members)
            if (rows.Find(member))
                (inAnswer.count(member) || rows.ToldBy(member, facts) ? use.Shown : use.LeftOut).push_back(member);

        // The verdicts that stand over the list and are shown.
        std::vector<std::size_t> leads;
        std::copy_if(sequence.begin(), sequence.end(), std::back_inserter(leads), [&](std::size_t row)
        {
            if (!Leads(rows.KindOf(row)))
                return false;

            std::vector<std::size_t> const& members = under(row);
            return std::any_of(list.Members.begin(), list.Members.end(), [&members](std::size_t member)
            {
                return std::binary_search(members.begin(), members.end(), member);
            });
        });
        use.Count = CountOf(rows, id, use.Shown, use.LeftOut, leads, cutOf.count(id) != 0,
            IsSubject(rows, use.Shown, sequence.size(), written));

        answer.Lists.push_back(std::move(use));
    }

    // A lookup of which one list is counted is counted throughout: with "(8 more not shown)" under its herbs,
    // two of three kinds of ore without such a line read as all the ore there is. The lists of a lookup that
    // cut one of them are lists of one kind of thing each, so what they leave out is a number as well.
    {
        std::set<std::uint16_t> countedLookups;
        for (ListUse const& use : answer.Lists)
            if (RowBook::List const& list = rows.Lists()[use.List - 1];
                use.Count && list.Counted && list.Lookup && lastOf.count(use.List))
                countedLookups.insert(list.Lookup);

        for (ListUse& use : answer.Lists)
            if (RowBook::List const& list = rows.Lists()[use.List - 1];
                !use.Count && list.Spec.Countable && countedLookups.count(list.Lookup))
                use.Count = list.Hidden + use.LeftOut.size();
    }

    // A count of one entry that has a row takes the line that row would have: the row stands there in its place.
    for (ListUse& use : answer.Lists)
    {
        auto const last = lastOf.find(use.List);
        if (use.Count != 1 || use.LeftOut.size() != 1 || last == lastOf.end())
            continue;

        std::size_t const row = use.LeftOut.front();
        std::string text = CollapseEcho(linkRow(*rows.Find(row)));
        if (Trimmed(text).empty())
            continue;

        sequence.insert(std::find(sequence.begin(), sequence.end(), last->second) + 1, row);
        shownText[row] = std::move(text);
        last->second = row;
        use.Shown.push_back(row);
        use.LeftOut.clear();
        use.Count = 0;
    }

    // Where each count stands: directly under the last entry of its list. A list the answer shows no row of
    // has no such place; those are said together in one line under the rows, never added to another list's.
    std::map<std::size_t, std::size_t> countUnder; // the row a count line stands under, and what it says
    std::size_t elsewhere = 0;                      // what the closing line says
    std::size_t listsElsewhere = 0;
    std::vector<std::size_t> membersElsewhere;      // an entry of each of those lists
    for (ListUse& use : answer.Lists)
    {
        if (!use.Count)
            continue;

        if (auto const last = lastOf.find(use.List); last != lastOf.end())
            countUnder[last->second] = use.Count;
        else if (cutOf.count(use.List))
        {
            elsewhere += use.Count;
            ++listsElsewhere;
            membersElsewhere.push_back(rows.Lists()[use.List - 1].Members.front());
        }
        else
            use.Count = 0;
    }

    auto const headLink = [&rows](std::size_t row) { return HeadLink(rows, rows.ListOf(row)); };
    bool const several = std::count_if(countUnder.begin(), countUnder.end(),
        [&headLink](auto const& count) { return !headLink(count.first).empty(); }) > 1;

    // The closing line for the lists without a row names them where each has such a head: which bosses are left out.
    std::string headsElsewhere;
    for (std::size_t const member : membersElsewhere)
    {
        std::string const head = headLink(member);
        if (head.empty())
        {
            headsElsewhere.clear();
            break;
        }

        headsElsewhere += (headsElsewhere.empty() ? "" : ", ") + head;
    }

    if (listsElsewhere)
        answer.Notes.emplace_back("the budget left no row of " + std::to_string(listsElsewhere)
            + (listsElsewhere == 1 ? " list" : " lists") + " the model listed from: counted in one line");

    // ------------------------------------------------------------------------------------------
    // 5. The model's own lines, and its sentence
    // ------------------------------------------------------------------------------------------
    std::vector<std::size_t> shownRows;
    for (std::size_t const row : sequence)
        if (!twice.count(row))
            shownRows.push_back(row);

    for (std::size_t const row : noted)
        if (std::find(shownRows.begin(), shownRows.end(), row) == shownRows.end())
            answer.Notes.emplace_back("the model's note behind a row the answer does not show: left out");

    auto const namedText = [&](OwnText const& text)
    {
        std::vector<std::size_t> const before = upTo(text.Listed);
        std::string out = NameRows(text.Written, rows, &before).Text;
        // What stood behind a code begins in lower case.
        if (!text.About.empty() && !out.empty())
            out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));

        return out;
    };

    if (shownRows.empty())
    {
        // No row at all: the model's words are the answer, in the order written. The line rules (a bullet in
        // front of a link, an entry of the model's own listed twice, runs of blank lines) are the old ones.
        std::string whole;
        for (OwnText const& text : texts)
            whole += (text.Blank ? std::string() : link(namedText(text))) + "\n";

        LineTidier tidier;
        std::string tidy = CollapseEcho(tidier.Apply(whole));
        while (!tidy.empty() && tidy.back() == '\n')
            tidy.pop_back();

        std::string tail = tidier.Finish();
        while (!tail.empty() && tail.back() == '\n')
            tail.pop_back();

        if (!tail.empty())
            tidy += (tidy.empty() ? "" : "\n") + tail;

        for (std::string_view const line : LinesOf(tidy))
        {
            AnswerLine own;
            own.Kind = AnswerLine::Type::Own;
            own.Text = std::string(line);
            answer.Lines.push_back(std::move(own));
        }

        // Words alone about the one thing a lookup explained (RowBook::Lookup::Subject: a spell, an item, an NPC):
        // that thing's own row stands under them, with the link to hover and the facts the words left out ("Mind
        // Flay is a Priest spell learned at level 20" stood there with no link). Only when every lookup that gave
        // rows explained one thing: after a list, words alone are the model's choice to show none of it. Not for a
        // thing the words link themselves. The row is no pick from a list: answer.Lists holds nothing for it.
        std::vector<std::size_t> subjects;
        for (RowBook::Lookup const& lookup : rows.Lookups())
        {
            if (lookup.Rows.empty())
                continue;

            if (!lookup.Subject || !rows.Find(lookup.Subject))
            {
                subjects.clear();
                break;
            }

            subjects.push_back(lookup.Subject);
        }

        for (std::size_t const row : subjects)
        {
            std::string const& text = *rows.Find(row);
            // The link the row opens with is the thing itself: words that hold it link the thing already.
            std::size_t const close = text.compare(0, 2, "[[") == 0 ? text.find("]]") : std::string::npos;
            bool const linked = close != std::string::npos && tidy.find(text.substr(0, close + 2)) != std::string::npos;
            std::string shown = CollapseEcho(linkRow(text));
            bool const standing = std::any_of(answer.Lines.begin(), answer.Lines.end(),
                [&shown](AnswerLine const& other) { return other.Text == shown; });
            if (linked || standing || Trimmed(shown).empty())
                continue;

            AnswerLine line;
            line.Kind = AnswerLine::Type::Row;
            line.Handle = row;
            line.List = rows.ListOf(row);
            line.Text = rows.Continued(std::move(shown), row, RowAbove(answer.Lines));
            answer.Lines.push_back(std::move(line));
            answer.Notes.emplace_back("the model named no row: the row of the one thing its lookup explained stands "
                                      "under its words");
        }

        return answer;
    }

    // The verdict rows the answer shows: one of them opens it, and the model's sentence is held against them.
    std::string verdicts;
    std::vector<std::size_t> verdictRows;
    for (std::size_t const row : shownRows)
        if (Leads(rows.KindOf(row)))
        {
            verdicts += *rows.Find(row) + "\n";
            verdictRows.push_back(row);
        }

    // An entry the model wrote itself is listed once: one that begins with the link a row began with, or an
    // earlier line of its own, goes. The rows are never dropped for it.
    LineTidier tidier;
    tidier.Allow(static_cast<std::size_t>(-1) / 2);
    for (std::size_t const row : shownRows)
        tidier.Apply(shownText[row] + "\n");

    // A row as the answer shows it, also one that has no line because another row shows its text.
    auto const asShown = [&](std::size_t row)
    {
        if (auto const shown = shownText.find(row); shown != shownText.end())
            return shown->second;

        return inAnswer.count(row) ? CollapseEcho(linkRow(*rows.Find(row))) : std::string();
    };

    struct Kept
    {
        OwnText const* From = nullptr;
        std::string    Named;  // codes as links, names not yet
        std::string    Linked; // as shown
    };
    std::vector<Kept> kept;
    for (OwnText const& text : texts)
    {
        if (text.Blank)
            continue;

        Kept line;
        line.From = &text;
        line.Named = namedText(text);
        std::string tidy = CollapseEcho(tidier.Apply(link(line.Named) + "\n"));
        // The line rules set a sentence apart from the rows by a blank line; where it stands is decided below.
        while (!tidy.empty() && tidy.back() == '\n')
            tidy.pop_back();

        tidy.erase(0, tidy.find_first_not_of('\n'));
        line.Linked = std::move(tidy);
        if (line.Linked.empty())
        {
            answer.Notes.emplace_back("a line of the model's own was an entry listed already: left out");
            continue;
        }

        // What stood behind the code of a row shown already is a gloss of that row. One that states facts,
        // and only facts its row states, adds nothing: "R1: needs Enchanting 320, yours is 245" under the row
        // that says so.
        if (!text.About.empty())
        {
            std::string glossed;
            for (std::size_t const row : text.About)
                glossed += asShown(row) + "\n";

            if (RepeatsRow(line.Linked, glossed))
            {
                answer.Notes.emplace_back("the model's note behind a row shown already only repeated the row: "
                                          "left out");
                continue;
            }
        }

        kept.push_back(std::move(line));
    }

    // What a line of the model's own names that nothing the model was shown for the question holds, as the note
    // that the line was left out; empty when it names nothing of that kind (ComposeHooks::Unbacked).
    auto const unbacked = [&hooks](std::string const& line, std::string const& what)
    {
        std::string names;
        if (hooks.Unbacked)
            for (std::string const& name : hooks.Unbacked(line))
                names += (names.empty() ? "" : ", ") + name;

        return names.empty() ? names : what + " named what no lookup of the question gave (" + names + "): left out";
    };

    // What the shown rows and the entries behind them hold, read once an answer has a line to hold against them.
    std::optional<Held> heldByAll;
    auto const allShown = [&]() -> Held const&
    {
        if (heldByAll)
            return *heldByAll;

        Held& held = heldByAll.emplace();
        for (std::size_t const row : shownRows)
        {
            std::string_view const behind = EntryBehind(hooks.Results, row);
            bool const verdict = Leads(rows.KindOf(row));
            Held entry;
            Hold(entry, behind, true, hooks, plain);
            held.Level = held.Level || (verdict && entry.Numbers.count(std::to_string(hooks.Level)));
            // The link of an NPC, an item or a quest shows the level its entry gives. What a verdict counted and the
            // levels of a dungeon's enemies stand nowhere the player looks: a sentence that says them adds them.
            if (verdict || !OpensWithLevelled(behind))
                entry.Numbers.clear();

            held.Words += entry.Words;
            held.Things.merge(entry.Things);
            held.Targets.merge(entry.Targets);
            held.Zones.merge(entry.Zones);
            held.Numbers.merge(entry.Numbers);
            Hold(held, asShown(row), false, hooks, plain);
        }

        return held;
    };

    // The sentence is the last line of the model's own, unless that line is an entry it wrote itself (parts two
    // spaces apart), stands in round brackets, or is a row word for word.
    bool haveSentence = false;
    bool gloss = false; // the sentence was the note behind the code of a row shown already
    std::string sentence;
    if (!kept.empty())
    {
        std::string const& last = kept.back().Named;
        haveSentence = !rows.Has(last) && last.find("  [[") == std::string::npos
            && !(last.front() == '(' && last.back() == ')');
    }

    if (haveSentence)
    {
        Kept const line = kept.back();
        kept.pop_back();
        sentence = line.Linked;
        gloss = !line.From->About.empty();

        // It quotes a verdict row the answer shows ("worn gear ok for level 23 says your gear is fine"): the
        // row stands there already, and the sentence around its words reads garbled.
        if (sentence.find("  [[") == std::string::npos && sentence.compare(0, 2, "[[") != 0)
        {
            std::string const said = Lowered(plain(sentence));
            for (std::size_t const row : verdictRows)
            {
                std::string const& text = *rows.Find(row);
                std::string const quoted = Lowered(plain(text.substr(0, text.find("  "))));
                if (quoted.size() >= MinQuoteBytes && said.find(quoted) != std::string::npos)
                {
                    answer.Notes.emplace_back("closing sentence quoted a verdict row: left out");
                    sentence.clear();
                    break;
                }
            }
        }

        // It still holds a row code: the code stands for nothing the player can see.
        if (!sentence.empty() && HoldsCode(sentence))
        {
            answer.Notes.emplace_back("the sentence still held row codes: left out");
            sentence.clear();
        }

        // A code became a link the sentence held already ("[Krunn] is [Krunn], 41 yards west").
        if (!sentence.empty() && NamedMoreThanWritten(line.From->Written, sentence, rows, true))
        {
            answer.Notes.emplace_back("a row code became a link the sentence held already: left out");
            sentence.clear();
        }

        // It names a thing the game knows that no lookup of the question gave ("Umi Thorson" as the innkeeper above
        // the row of another one): taken from memory or made up, it is not this server's answer.
        std::string const invented = sentence.empty() ? std::string() : unbacked(sentence, "the model's sentence");
        if (!invented.empty())
        {
            answer.Notes.push_back(invented);
            sentence.clear();
        }

        haveSentence = !sentence.empty();
    }

    // So is any other line of the model's own that does so.
    for (auto line = kept.begin(); line != kept.end();)
    {
        std::string const invented = unbacked(line->Linked, "a line of the model's own");
        if (invented.empty())
        {
            ++line;
            continue;
        }

        answer.Notes.push_back(invented);
        line = kept.erase(line);
    }

    // Under a verdict of the server every line of the model's own loses the parts that only restate two or more
    // numbers of the verdict rows; what it adds stays.
    // The sentence closes the answer under a verdict of the server and under rows the player was sent already.
    // So does a gloss: said of one row, it does not open an answer ("Costs 13000 honor points, not gold." above
    // the row that names who sells the thing).
    // An offer's verdict beside another lookup with rows does not answer: the sentence opens above it ("You're in
    // Everlook, which fits your level" above the quests to pick up there, for "im lost").
    bool const beside = std::any_of(rows.Lookups().begin(), rows.Lookups().end(),
        [](RowBook::Lookup const& lookup) { return !lookup.Offer && lookup.Usable && !lookup.Rows.empty(); });
    bool const answered = std::any_of(verdictRows.begin(), verdictRows.end(),
        [&](std::size_t row) { return !beside || !offered(row); });
    bool const closes = answered || !sent.empty() || gloss;
    // The only row opens the answer itself when it holds all the sentence says ("[Dreamfoil] needs Herbalism 270 and
    // grows most in Azshara" above the row that says just that). Above more rows a sentence picks one or sums them up
    // ("[npc] has the best chance"), also where all it names stands in the first of them. So it does above the one
    // row shown of a list of different things. The list of a lookup that found nothing holds the closest names: its
    // row is the thing meant, no pick.
    auto const picked = [&rows](std::size_t row)
    {
        std::uint16_t const id = rows.ListOf(row);
        if (!id)
            return false;

        RowBook::List const& list = rows.Lists()[id - 1];
        return (list.Members.size() > 1 || list.Hidden) && (!list.Lookup || rows.Lookups()[list.Lookup - 1].Usable)
            && (ListsThings(rows, list.Members) || TiesThings(rows, list.Members));
    };
    if (haveSentence && !closes && shownRows.size() == 1 && !picked(shownRows.front()))
    {
        // Without the question and the asker's level: a number of theirs, set against one of the row's, is the answer
        // ("it is for levels 51-80, so a level 21 cannot join").
        ComposeHooks alone;
        alone.Telling = hooks.Telling;
        alone.ZoneName = hooks.ZoneName;
        std::string const only = asShown(shownRows.front());
        Held held;
        Hold(held, only, false, alone, plain);
        Held own;
        Hold(own, only.substr(0, only.find("]]") + 2), false, alone, plain);
        if (OpensInWords(only) && !AddsFact(sentence, held, alone, plain)
            && EveryPartRestates(sentence, held, own, hooks.Question, alone, plain)
            && !PicksAmong(sentence, held, alone, plain))
        {
            answer.Notes.emplace_back("the model's opening sentence stated nothing the only row does not: left out");
            sentence.clear();
            haveSentence = false;
        }
    }

    if (!verdictRows.empty())
    {
        // A sentence that states nothing the shown rows and the entries behind them do not hold restates them ("Your
        // gear is fine for level 34; the only real upgrade is [Sickle Axe] from Maraudon" under the verdict and the
        // axe's row, whose entry says where it drops). One with no fact at all can only restate the verdict. One that
        // adds a link, number, place or name stays, and is read part by part below.
        Held const& held = allShown();
        auto const addsNothing = [&](std::string const& words) { return !AddsFact(words, held, hooks, plain); };
        if (haveSentence)
        {
            if (addsNothing(sentence))
            {
                answer.Notes.emplace_back("the model's sentence stated nothing the shown rows do not: left out");
                sentence.clear();
                haveSentence = false;
            }
        }

        if (haveSentence)
        {
            std::string trimmed = TrimRepeats(sentence, verdicts);
            // What the sentence added may have stood in the part that is gone.
            if (trimmed != sentence && !trimmed.empty() && addsNothing(trimmed))
                trimmed.clear();

            if (trimmed != sentence)
                answer.Notes.emplace_back(trimmed.empty()
                    ? "the model's sentence only repeated a verdict row of the server: left out"
                    : "a part of the model's sentence repeated a verdict row of the server: left out");

            sentence = std::move(trimmed);
            haveSentence = !sentence.empty();
            // A sentence that began as the note behind a row code starts in lower case.
            if (haveSentence)
                sentence[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(sentence[0])));
        }

        for (auto line = kept.begin(); line != kept.end();)
        {
            std::string trimmed = TrimRepeats(line->Linked, verdicts);
            if (trimmed != line->Linked)
                answer.Notes.emplace_back(trimmed.empty()
                    ? "a line of the model's own only repeated a verdict row of the server: left out"
                    : "a part of a line of the model's own repeated a verdict row of the server: left out");

            if (trimmed.empty())
                line = kept.erase(line);
            else
                (line++)->Linked = std::move(trimmed);
        }
    }

    // ------------------------------------------------------------------------------------------
    // 6. The lines
    // ------------------------------------------------------------------------------------------
    auto const add = [&answer](AnswerLine::Type kind, std::string text)
    {
        AnswerLine line;
        line.Kind = kind;
        line.Text = std::move(text);
        answer.Lines.push_back(std::move(line));
    };

    if (haveSentence && !closes)
        add(AnswerLine::Type::Sentence, sentence);

    // A line of the model's own stays under the row it was written under. One written before any row stands
    // above the rows, though below what the player was sent already; one written under a row the answer does
    // not show stands below them.
    auto const anchored = [&](std::size_t row)
    {
        for (Kept const& line : kept)
            if (line.From->After == row)
                add(AnswerLine::Type::Own, line.Linked);
    };
    // The line for the lists without a row of their own closes the entries: it stands under the last entry
    // (and that entry's own count), not under a verdict row that follows the entries. With no entry shown at
    // all it stands under the last row.
    std::size_t lastEntry = shownRows.back();
    for (std::size_t const row : shownRows)
        if (rows.KindOf(row) == RowKind::Plain)
            lastEntry = row;

    bool opened = false;
    for (std::size_t const row : shownRows)
    {
        if (!opened && !sentRows.count(row))
        {
            anchored(0);
            opened = true;
        }

        AnswerLine line;
        line.Kind = AnswerLine::Type::Row;
        line.Handle = row;
        line.List = rows.ListOf(row);
        // (What the player was sent already stands as it was sent.)
        line.Text = sentRows.count(row) ? shownText[row]
                                        : rows.Continued(shownText[row], row, RowAbove(answer.Lines));
        answer.Lines.push_back(std::move(line));
        if (auto const count = countUnder.find(row); count != countUnder.end())
        {
            AnswerLine countLine;
            countLine.Kind = AnswerLine::Type::Count;
            countLine.Hidden = count->second;
            countLine.List = rows.ListOf(row);
            std::string const whose = several ? headLink(row) : std::string();
            countLine.Text = whose.empty() ? CountLine(count->second, rows, rows.LookupOf(row))
                                            : CountLineOf(whose, count->second);
            answer.Lines.push_back(std::move(countLine));
        }

        if (elsewhere && row == lastEntry)
        {
            AnswerLine countLine;
            countLine.Kind = AnswerLine::Type::Count;
            countLine.Hidden = elsewhere;
            countLine.Text = headsElsewhere.empty() ? OtherListsLine(elsewhere, listsElsewhere)
                                                    : CountLineOf(headsElsewhere, elsewhere);
            answer.Lines.push_back(std::move(countLine));
        }

        anchored(row);
    }

    if (!opened)
        anchored(0);

    for (Kept const& line : kept)
        if (line.From->After && std::find(shownRows.begin(), shownRows.end(), line.From->After) == shownRows.end())
            add(AnswerLine::Type::Own, line.Linked);

    if (haveSentence && closes)
        add(AnswerLine::Type::Sentence, sentence);

    return answer;
}

std::vector<AnswerLine> ComposeAnswer(std::string_view finalText, RowBook const& rows,
    std::vector<std::size_t> const& sent, std::function<std::string(std::string const&)> const& link)
{
    ComposeHooks hooks;
    hooks.Link = link;
    return ComposeAnswer(finalText, rows, sent, hooks).Lines;
}

ShownAnswer ComposeShown(std::string_view modelText, RowBook const& rows, ComposeHooks const& hooks,
    LeadTrimmer& lead, std::vector<std::size_t> const& sent)
{
    // Round by round, as Flush does it: what a round wrote before going off to look something up is not answer,
    // and neither is what stands in front of the first row code.
    std::string text;
    std::size_t droppedBefore = 0; // what was dropped before the last round began
    bool startedBefore = false;    // a row code had come before the last round
    for (std::size_t at = 0;;)
    {
        std::size_t const mark = modelText.find(RoundMark, at);
        std::string_view const part = modelText.substr(at, mark == std::string_view::npos ? mark : mark - at);
        if (mark == std::string_view::npos)
        {
            droppedBefore = lead.Dropped().size();
            startedBefore = !text.empty();
        }

        text += lead.Feed(part, rows);
        if (mark == std::string_view::npos)
            break;

        lead.RoundEnded();
        at = mark + RoundMark.size();
    }

    bool const startedInLast = !startedBefore && !text.empty();
    text += lead.Finish();

    // A closing reasoning tag in the middle of the text: what came before it was the model thinking aloud.
    if (std::size_t const stray = text.rfind(ReasoningEnd); stray != std::string::npos)
        text.erase(0, stray + ReasoningEnd.size());

    // The model's sentence is its last line of words, also when it wrote it in front of its list and nothing
    // behind it ("Two vendors sell it. / R1 / R2"): dropped for its place, the answer lost its only sentence.
    // Only what the last round wrote counts (what an earlier round wrote before it looked something up is no
    // answer), and only one short sentence on one line: several lines or sentences, a long line and a line
    // with a reasoning tag in it are the model thinking aloud. Whether one short line is an answer or an
    // announcement ("Let me list them.") no data tells; every line kept this way is noted, to be counted.
    ShownAnswer out;
    if (startedInLast && lead.Dropped().size() == droppedBefore + 1)
    {
        std::string const& before = lead.Dropped().back();
        bool const sentence = before.find('\n') == std::string::npos && before.find("think>") == std::string::npos
            && OneSentence(before) && WordCount(before) <= MaxLeadWords;
        bool wordsBehind = false;
        bool listBegun = false;
        for (std::string_view const line : LinesOf(text))
        {
            CodeLine const code = ReadCodeLine(line, rows);
            listBegun = listBegun || code.Kind == CodeLine::Type::Entry;
            wordsBehind = wordsBehind || (listBegun && code.Kind == CodeLine::Type::Text)
                || (listBegun && code.Kind == CodeLine::Type::Entry && !code.Note.empty());
        }

        if (sentence && !wordsBehind)
        {
            text += (text.empty() || text.back() == '\n' ? "" : "\n") + lead.TakeBack();
            out.Notes.emplace_back("a sentence written in front of the list, with nothing behind the list, is "
                                   "kept as the model's sentence");
        }
    }

    ComposedAnswer answer = ComposeAnswer(text, rows, sent, hooks);
    for (std::size_t i = 0; i < answer.Lines.size(); ++i)
    {
        out.Shown += (i ? "\n" : "") + answer.Lines[i].Text;
        if (answer.Lines[i].Kind == AnswerLine::Type::Row)
            out.Listed.push_back(answer.Lines[i].Handle);
    }

    while (!out.Shown.empty() && out.Shown.back() == '\n')
        out.Shown.pop_back();

    out.Lines = std::move(answer.Lines);
    out.Lists = std::move(answer.Lists);
    out.Notes.insert(out.Notes.end(), answer.Notes.begin(), answer.Notes.end());
    return out;
}

namespace
{
// Whether one row says all another one says: the same text, or the other's sentences inside it.
bool HoldsWhole(std::string_view text, std::string_view part)
{
    if (text == part)
        return true;

    if (part.empty() || part.back() != '.')
        return false;

    std::size_t const at = text.find(part);
    return at != std::string_view::npos && (!at || (at > 1 && text[at - 1] == ' ' && text[at - 2] == '.'))
        && (at + part.size() == text.size() || text[at + part.size()] == ' ');
}

// The verdict a lookup wrote first, above all its entries, the head of a list aside; 0 where it wrote none. Not one
// that only states what the rows shown before have (`told`).
std::size_t FirstVerdict(RowBook const& rows, RowBook::Lookup const& lookup, std::set<std::string> const& told)
{
    for (std::size_t const row : lookup.Rows)
    {
        if (rows.KindOf(row) == RowKind::Plain)
            break;

        std::uint16_t const list = rows.ListOf(row);
        if (rows.KindOf(row) == RowKind::Verdict && rows.Find(row) && !(list && rows.Lists()[list - 1].Head == row)
            && !rows.ToldBy(row, told))
            return row;
    }

    return 0;
}

// What the lookups after the first `before` conclude that answer side by side: the first verdict of each, 0 for one
// that has none. Nothing where one of them may be a guess or answers for several things.
std::vector<std::size_t> Conclusions(RowBook const& rows, std::size_t before, std::set<std::string> const& told,
    std::function<bool(RowBook::Lookup const& lookup)> const& guessed)
{
    std::vector<std::size_t> out;
    std::vector<RowBook::Lookup> const& lookups = rows.Lookups();
    for (std::size_t i = before; i < lookups.size(); ++i)
    {
        RowBook::Lookup const& lookup = lookups[i];
        if (!lookup.Usable || lookup.Offer || lookup.Rows.empty())
            continue;

        if (guessed(lookup) || lookup.Several)
            return {};

        out.push_back(FirstVerdict(rows, lookup, told));
    }

    return out;
}

// The rows that open the answer whatever the model writes, of the lookups after the first `before` (RowStream, 1).
// Where that is left to the model, `choice` has the conclusions it may open with; beside an opening row it has the same
// conclusion of each lookup that drew it.
std::vector<std::size_t> OpeningRows(RowBook const& rows, std::size_t before, std::set<std::string> const& told,
    std::vector<std::size_t>& choice)
{
    std::vector<std::size_t> out;
    std::vector<RowBook::Lookup> const& lookups = rows.Lookups();
    // The parts of one whole (NotePart), and nothing beside them: each opens with its own verdict, a "nothing here"
    // of one of them in its place among the others.
    for (std::size_t i = before; i < lookups.size() && lookups.size() > before + 1; ++i)
    {
        std::size_t const verdict = lookups[i].Usable && !lookups[i].Whole.empty()
            && lookups[i].Whole == lookups[before].Whole ? FirstVerdict(rows, lookups[i], told) : 0;
        if (!verdict)
        {
            out.clear();
            break;
        }

        out.push_back(verdict);
    }

    if (!out.empty())
        return out;

    // What is asked about is not on now (NoteNotNow): said before anything looked up beside it. Of two lookups about it
    // the one that tells more closely how to come by it says so; two different things leave it to the model.
    RowBook::Lookup const* off = nullptr;
    bool apart = false;
    for (std::size_t i = before; i < lookups.size(); ++i)
        if (lookups[i].Usable && lookups[i].NotNow)
        {
            apart = apart || (off && off->About != lookups[i].About);
            if (!off || off->Way < lookups[i].Way)
                off = &lookups[i];
        }

    if (std::size_t const verdict = off && !apart ? FirstVerdict(rows, *off, {}) : 0;
        verdict && !rows.ToldBy(verdict, told))
        return { verdict };

    // Beside a call of the same kind that missed, one that found something may be a guess at the same name: two made-up
    // names for the vendor of an emblem, and the one that exists sells flasks. The model looks again or takes it.
    auto const guessed = [&lookups, before](RowBook::Lookup const& lookup)
    {
        return std::any_of(lookups.begin() + static_cast<std::ptrdiff_t>(before), lookups.end(),
            [&lookup](RowBook::Lookup const& other)
            { return !other.Usable && !other.Kind.empty() && other.Kind == lookup.Kind; });
    };
    for (std::size_t i = before; i < lookups.size(); ++i)
        for (std::size_t const row : lookups[i].Rows)
            // What an offer concludes answers no other lookup's question: it opens only an answer of its own (below).
            if (lookups[i].Usable && !lookups[i].Several && !guessed(lookups[i]) && rows.Find(row) && rows.Standing(row)
                && !rows.ToldBy(row, told)
                && !(lookups[i].Offer && rows.KindOf(row) == RowKind::Verdict))
                out.push_back(row);

    // A "no" goes before a conclusion that only counts as one for standing alone: "can I wear it" opened with the
    // classes that can, and "you cannot" came under them.
    std::stable_partition(out.begin(), out.end(),
        [&rows](std::size_t row) { return rows.KindOf(row) == RowKind::No; });
    if (!out.empty())
        return out;

    RowBook::Lookup const* only = nullptr;
    for (bool const offers : { false, true })
        for (std::size_t i = before; i < lookups.size() && (!offers || !only); ++i)
        {
            if (!lookups[i].Usable || lookups[i].Offer != offers || lookups[i].Names || lookups[i].Rows.empty())
                continue;

            // Two that answer side by side: which of them the answer opens with is the model's to say, unless both are
            // about one thing and one tells more closely how to come by it (RowBook::NoteAbout), or all conclude the
            // same. So it is with the several things of one lookup.
            if (guessed(lookups[i]) || lookups[i].Several)
                return out;

            if (only && (only->About.empty() || only->About != lookups[i].About || only->Way == lookups[i].Way))
            {
                choice = Conclusions(rows, before, told, guessed);
                if (choice.size() > 1 && std::all_of(choice.begin(), choice.end(), [&](std::size_t row)
                        { return row && choice.front() && *rows.Find(row) == *rows.Find(choice.front()); }))
                {
                    // The one with nothing above it: a "no" that does not stand would come along with the entries.
                    auto const above = [&](std::size_t row)
                        { return row - lookups[rows.LookupOf(row) - 1].Rows.front(); };
                    return { *std::min_element(choice.begin(), choice.end(),
                        [&above](std::size_t left, std::size_t right) { return above(left) < above(right); }) };
                }

                choice.erase(std::remove(choice.begin(), choice.end(), std::size_t(0)), choice.end());
                return out;
            }

            if (!only || only->Way < lookups[i].Way)
                only = &lookups[i];
        }

    if (std::size_t const verdict = only ? FirstVerdict(rows, *only, told) : 0)
        out.push_back(verdict);

    return out;
}

// How many entries of a list may go out where its lookup has several under heads of their own (the loot of each boss
// of a dungeon): they share the budget evenly, as the first of them would else leave none for the last.
std::size_t ShareOf(RowBook const& rows, std::uint16_t id)
{
    RowBook::List const& own = rows.Lists()[id - 1];
    std::size_t const lists = !own.Head ? 1 : static_cast<std::size_t>(std::count_if(rows.Lists().begin(),
        rows.Lists().end(), [&own](RowBook::List const& list)
        { return list.Lookup == own.Lookup && list.Head && list.Counted && !list.Members.empty(); }));
    return std::max<std::size_t>(1, RowBudget / std::max<std::size_t>(1, lists));
}
}

// Puts a line into the answer, on a line of its own.
void RowStream::Say(AnswerLine line)
{
    _out += (_lines.empty() ? "" : "\n") + line.Text;
    _lines.push_back(std::move(line));
}

// Whether a row the answer shows says all this one says. Two entries under two different heads do not: a recipe with
// the same chance from two bosses is two statements.
bool RowStream::HeldByShown(std::size_t row, RowBook const& rows, StreamHooks const& hooks) const
{
    std::string const& text = *rows.Find(row);
    bool const lead = Leads(rows.KindOf(row));
    std::string const words = lead ? hooks.Plain ? hooks.Plain(text) : StyledAsWords(text) : std::string();
    std::uint16_t const list = lead ? 0 : rows.ListOf(row);
    std::uint16_t const head = list && rows.Lists()[list - 1].Head ? list : 0;
    return std::any_of(_texts.begin(), _texts.end(), [&](auto const& shown)
    {
        return shown.first == head ? HoldsWhole(shown.second, text) || (lead && shown.second == words)
                                   : shown.second != text && HoldsWhole(shown.second, text);
    });
}

// Whether this row is the entry that is shown with all its lookup keeps for one (RowBook::MoreOf): the one the opening
// words hold the code of, else the one a verdict over the list links, else the first that has more to say.
bool RowStream::InFull(std::size_t row, RowBook const& rows) const
{
    if (_full || rows.MoreOf(row).empty())
        return false;

    if (_named && !rows.MoreOf(_named).empty())
        return row == _named;

    for (std::size_t lead = 1; lead <= rows.Size(); ++lead)
    {
        if (rows.KindOf(lead) != RowKind::Verdict || !rows.Find(lead))
            continue;

        std::vector<std::size_t> const members = rows.Under(lead);
        if (std::binary_search(members.begin(), members.end(), row))
            for (std::size_t const member : members)
                if (!rows.MoreOf(member).empty() && LinksThingOf(*rows.Find(lead), *rows.Find(member)))
                    return member == row;
    }

    return true;
}

// Shows a row, unless the answer has it or what it says. Returns whether it got a line.
bool RowStream::Show(std::size_t row, RowBook const& rows, StreamHooks const& hooks)
{
    if (!rows.Find(row) || !_in.insert(row).second || HeldByShown(row, rows, hooks) || rows.ToldBy(row, _facts))
        return false;

    // Another row of its lookup may begin with all this one says and go on ("[npc] sells [item], 1000g." and the same
    // with "You have 806g: not enough for it."): that one is shown, as the shorter could not be taken back for it.
    std::string text = *rows.Find(row);
    std::size_t source = row;
    for (std::size_t other = 1; other <= rows.Size() && text.back() == '.'; ++other)
        if (std::string const* const fuller = rows.Find(other); fuller && !_in.count(other)
            && rows.LookupOf(other) == rows.LookupOf(row) && fuller->size() > text.size() + 1
            && fuller->compare(0, text.size(), text) == 0 && (*fuller)[text.size()] == ' ')
        {
            text = *fuller;
            source = other;
            _in.insert(other);
            break;
        }

    if (InFull(source, rows))
    {
        text += rows.MoreOf(source);
        _full = true;
    }

    bool const lead = Leads(rows.KindOf(row));
    std::uint16_t const list = rows.ListOf(row);
    std::uint16_t const head = !lead && list && rows.Lists()[list - 1].Head ? list : 0;
    AnswerLine line;
    line.Kind = AnswerLine::Type::Row;
    line.Handle = row;
    line.List = list;
    line.Text = CollapseEcho(LinkRow(text, hooks.Link));
    // Its links left nothing of it: its one link is of a thing the game does not know.
    if (Trimmed(line.Text).empty())
        return false;

    line.Text = rows.Continued(std::move(line.Text), row, RowAbove(_lines));

    _facts.insert(rows.FactsOf(row).begin(), rows.FactsOf(row).end());
    _texts.emplace_back(head, text);
    if (lead)
        _texts.emplace_back(0, hooks.Plain ? hooks.Plain(text) : StyledAsWords(text));

    _shown.push_back(row);
    if (source != row)
        _shown.push_back(source);

    Say(std::move(line));
    return true;
}

// The verdicts whose place is under what was shown last: all, or those the lookup wrote above the row `upTo`.
void RowStream::ShowBelow(std::size_t upTo, RowBook const& rows, StreamHooks const& hooks)
{
    std::vector<std::size_t> const below = std::exchange(_below, {});
    for (std::size_t const lead : below)
        if (!upTo || lead < upTo)
            Show(lead, rows, hooks);
        else
            _below.push_back(lead);
}

// The answer moves on from the list of the row shown last, to `next` (0: to no list, or it ends): its count line, or
// the one entry that is left of it.
void RowStream::CloseList(std::uint16_t next, RowBook const& rows, StreamHooks const& hooks)
{
    std::uint16_t const id = _block.first ? 0 : static_cast<std::uint16_t>(_block.second);
    if (!id || _counted.count(id))
        return;

    RowBook::List const& list = rows.Lists()[id - 1];
    std::vector<std::size_t> shown;
    std::vector<std::size_t> leftOut;
    for (std::size_t const member : list.Members)
        if (rows.Find(member))
            (_in.count(member) || rows.ToldBy(member, _facts) ? shown : leftOut).push_back(member);

    if (shown.empty())
        return;

    std::vector<std::size_t> leads;
    std::copy_if(_in.begin(), _in.end(), std::back_inserter(leads), [&](std::size_t row)
    {
        if (!Leads(rows.KindOf(row)))
            return false;

        std::vector<std::size_t> const under = rows.Under(row);
        return std::any_of(list.Members.begin(), list.Members.end(), [&](std::size_t member)
            { return rows.Find(member) && std::binary_search(under.begin(), under.end(), member); });
    });
    AnswerLine count;
    std::string words;
    // While the answer goes on, the row that follows is one more: the entry shown is not its only row.
    std::size_t rowLines = _over ? 0 : 1;
    for (AnswerLine const& line : _lines)
    {
        rowLines += line.Kind == AnswerLine::Type::Row ? 1 : 0;
        if (line.Kind == AnswerLine::Type::Sentence || line.Kind == AnswerLine::Type::Own)
            words += line.Text + "\n";
    }

    count.Hidden = CountOf(rows, id, shown, leftOut, leads, _cut.count(id) != 0,
        IsSubject(rows, shown, rowLines, words));
    // Where one list of a lookup is counted all are: two of three kinds of ore without a count read as all there are.
    auto const isCounted = [&](std::uint16_t other)
    {
        RowBook::List const& beside = rows.Lists()[other - 1];
        return beside.Lookup && beside.Lookup == list.Lookup && beside.Counted;
    };
    if (!count.Hidden && list.Spec.Countable && (std::any_of(_counted.begin(), _counted.end(), isCounted)
            || (next && isCounted(next) && rows.Lists()[next - 1].Hidden)))
        count.Hidden = list.Hidden + leftOut.size();

    if (!count.Hidden)
        return;

    // A count of one entry that has a row takes the line that row would have.
    if (count.Hidden == 1 && leftOut.size() == 1)
    {
        Show(leftOut.front(), rows, hooks);
        return;
    }

    // With more than one list under a head of its own the line says whose it is.
    std::string const whose = HeadLink(rows, id);
    bool const several = !HeadLink(rows, next).empty() || std::any_of(_counted.begin(), _counted.end(),
        [&rows](std::uint16_t other) { return !HeadLink(rows, other).empty(); });
    count.Kind = AnswerLine::Type::Count;
    count.List = id;
    count.Text = whose.empty() || !several ? CountLine(count.Hidden, rows, list.Lookup)
                                           : CountLineOf(whose, count.Hidden);
    _counted.insert(id);
    Say(std::move(count));
}

// The next row is of this one's list, or of its lookup where that has none: what is open of another one is closed.
void RowStream::MoveTo(std::size_t row, RowBook const& rows, StreamHooks const& hooks)
{
    std::uint16_t const list = rows.ListOf(row);
    std::uint16_t const lookup = rows.LookupOf(row);
    BlockKey const block = list ? BlockKey(0, list) : BlockKey(1u + lookup, 0);
    if (block == _block)
        return;

    std::uint16_t const last = _shown.empty() ? 0 : rows.LookupOf(_shown.back());
    // Another conclusion of the lookup that opened the answer, before any entry: the list under both is still to come,
    // though the opening row may have told of one or two of its entries.
    if (!list && last == lookup && !_block.first && std::none_of(_shown.begin(), _shown.end(), [&](std::size_t shown)
            { return rows.KindOf(shown) == RowKind::Plain && rows.ListOf(shown) == _block.second; }))
    {
        ShowBelow(row, rows, hooks);
        return;
    }

    CloseList(list, rows, hooks);
    ShowBelow(last == lookup ? row : 0, rows, hooks);
    _block = block;
}

// How many entries of a list the answer has.
std::size_t RowStream::EntriesOf(std::uint16_t list, RowBook const& rows) const
{
    return static_cast<std::size_t>(std::count_if(_in.begin(), _in.end(),
        [&](std::size_t row) { return rows.ListOf(row) == list && rows.KindOf(row) == RowKind::Plain; }));
}

void RowStream::Entry(std::size_t row, bool whole, RowBook const& rows, StreamHooks const& hooks)
{
    std::uint16_t const list = rows.ListOf(row);
    if (!rows.Find(row) || _in.count(row) || (list && _counted.count(list)))
        return;

    // The entry an opening row picked and described takes no place of another.
    if (rows.ToldBy(row, _facts))
    {
        _in.insert(row);
        return;
    }

    bool const budgeted = !whole && list && rows.Lists()[list - 1].Counted;
    if (budgeted && (_entries >= RowBudget || EntriesOf(list, rows) >= ShareOf(rows, list)))
    {
        _cut.insert(list);
        return;
    }

    if (HeldByShown(row, rows, hooks))
    {
        _in.insert(row);
        return;
    }

    MoveTo(row, rows, hooks);
    ShowBelow(row, rows, hooks);
    // The verdicts over it, one about its whole lookup before one the lookup wrote among the rows.
    for (bool const opens : { true, false })
        for (std::size_t lead = 1; lead <= rows.Size(); ++lead)
        {
            if (rows.KindOf(lead) == RowKind::Plain || rows.Opens(lead) != opens || _in.count(lead)
                || std::find(_below.begin(), _below.end(), lead) != _below.end())
                continue;

            std::vector<std::size_t> const over = rows.Under(lead);
            if (!std::binary_search(over.begin(), over.end(), row))
                continue;

            if (!opens && lead > row && rows.LookupOf(lead) == rows.LookupOf(row))
                _below.push_back(lead);
            else
                Show(lead, rows, hooks);
        }

    if (Show(row, rows, hooks) && budgeted)
        ++_entries;
}

// The entries of the row's lookup that can be acted on now (RowBook::Due), which its opening brings. Those of a list
// the budget is for use it, and leave room for a few of the others.
void RowStream::ShowDue(std::size_t row, RowBook const& rows, StreamHooks const& hooks)
{
    for (std::size_t const due : rows.Due(rows.LookupOf(row)))
    {
        if (_in.count(due))
            continue;

        Entry(due, true, rows, hooks);
        std::uint16_t const list = rows.ListOf(due);
        if (list && rows.Lists()[list - 1].Counted && _entries < RowBudget - LeadBrings)
            ++_entries;
    }
}

// Whether a row whose code the model wrote has to wait: the row that opened the answer is of another lookup, which has
// entries to show and none that the model wrote yet.
bool RowStream::Waits(std::size_t row, RowBook const& rows)
{
    if (!_opened)
        return false;

    std::vector<std::size_t> const& own = rows.Lookups()[_opened - 1].Rows;
    bool const entry = rows.KindOf(row) == RowKind::Plain;
    if (rows.LookupOf(row) == _opened)
    {
        _begun = _begun || entry;
        return false;
    }

    return !_begun && std::any_of(own.begin(), own.end(), [&](std::size_t left)
    {
        return rows.Find(left) && rows.KindOf(left) == RowKind::Plain && !rows.Aside(left) && !_in.count(left)
            && !rows.ToldBy(left, _facts);
    });
}

// The answer moves on from the lookup that opened it, or ends: the rows that waited for its entries follow.
void RowStream::Release(RowBook const& rows, StreamHooks const& hooks)
{
    _opened = 0;
    for (std::size_t const row : std::exchange(_waiting, {}))
        Pick(row, rows, hooks);
}

// What the asker has goes in front of the first row of an offer (RowStream, 2): one of the eight quests in its log and
// "7 more not shown" stood over six presents to pick up. (Not of an offer of names: nothing of those is the asker's.)
void RowStream::ShowOwn(std::size_t row, RowBook const& rows, StreamHooks const& hooks)
{
    std::vector<RowBook::Lookup> const& lookups = rows.Lookups();
    std::uint16_t const offer = rows.LookupOf(row);
    if (!offer || !lookups[offer - 1].Offer || lookups[offer - 1].Names || std::any_of(_shown.begin(), _shown.end(),
            [&rows, offer](std::size_t shown) { return rows.LookupOf(shown) == offer; }))
        return;

    for (RowBook::Lookup const& lookup : lookups)
        if (lookup.Usable && !lookup.Offer && lookup.Kind == lookups[offer - 1].Kind)
        {
            // (With what can be acted on now, which its opening brought and a list may hold outside the budget.)
            auto const has = [&] { return static_cast<std::size_t>(std::count_if(lookup.Rows.begin(), lookup.Rows.end(),
                [&](std::size_t own) { return rows.KindOf(own) == RowKind::Plain && _in.count(own); })); };
            for (std::size_t const own : lookup.Rows)
                if (rows.KindOf(own) == RowKind::Plain && std::max(_entries, has()) < RowBudget - LeadBrings)
                    Entry(own, false, rows, hooks);
        }
}

// A row whose code the model wrote.
void RowStream::Pick(std::size_t row, RowBook const& rows, StreamHooks const& hooks)
{
    if (std::find(_listed.begin(), _listed.end(), row) == _listed.end())
        _listed.push_back(row);

    // Lookups that conclude the same mostly list the same: an entry the one that opened has in the same words is its.
    if (_agreed && rows.LookupOf(row) != _agreed && rows.Find(row))
        for (std::size_t const own : rows.Lookups()[_agreed - 1].Rows)
            if (std::string const* const text = rows.Find(own); text && *text == *rows.Find(row))
            {
                row = own;
                break;
            }

    if (Waits(row, rows))
    {
        _waiting.push_back(row);
        // More of them than an answer shows of a list: it has moved on, and nothing is held until its text ends.
        if (_waiting.size() > RowBudget)
            Release(rows, hooks);

        return;
    }

    if (_opened && rows.LookupOf(row) != _opened)
        Release(rows, hooks);

    ShowOwn(row, rows, hooks);
    bool const entry = rows.KindOf(row) == RowKind::Plain;
    if (std::uint16_t const list = entry ? 0 : rows.ListOf(row); list && rows.Lists()[list - 1].Head == row)
    {
        // It only says what the entries under it are: it goes out in front of the first of them (Entry).
        _heads.push_back(row);
        return;
    }

    if (!entry && !_in.count(row))
    {
        _below.erase(std::remove(_below.begin(), _below.end(), row), _below.end());
        MoveTo(row, rows, hooks);
        Show(row, rows, hooks);
    }

    ShowDue(row, rows, hooks);

    // One code of a list shown whole brings it all, also the code of a verdict that stands over it.
    std::vector<std::size_t> const about = entry ? std::vector<std::size_t>{ row } : rows.Under(row);
    bool grouped = false;
    for (std::vector<std::size_t> const& group : rows.Wholes())
    {
        if (std::none_of(about.begin(), about.end(),
                [&group](std::size_t one) { return std::binary_search(group.begin(), group.end(), one); }))
            continue;

        grouped = true;
        for (std::size_t const member : group)
        {
            std::uint16_t const list = rows.ListOf(member);
            if (!list || EntriesOf(list, rows) < WholeCap(rows, member))
                Entry(member, true, rows, hooks);
            else if (!_in.count(member))
                _cut.insert(list);
        }
    }

    if (entry && !grouped)
        Entry(row, false, rows, hooks);
}

std::string RowStream::Open(RowBook const& rows, std::size_t before, StreamHooks const& hooks, bool knows)
{
    _out.clear();
    _choice.clear();
    std::vector<std::size_t> const opening = OpeningRows(rows, before, _facts, _choice);
    if (knows)
    {
        if (!opening.empty())
            _choice = opening;

        return {};
    }

    for (std::size_t const row : opening)
        if (!_in.count(row))
        {
            MoveTo(row, rows, hooks);
            Show(row, rows, hooks);
            ShowDue(row, rows, hooks);
        }

    // Of several parts of one whole each has opened: their entries follow as the model writes them. So do those of a
    // round that nothing opens: what an earlier one opened with only led to it.
    _begun = false;
    _opened = !opening.empty() && std::all_of(opening.begin(), opening.end(), [&](std::size_t row)
        { return rows.LookupOf(row) == rows.LookupOf(opening.front()); }) ? rows.LookupOf(opening.front()) : 0;
    _agreed = _choice.empty() ? 0 : _opened;

    return std::exchange(_out, {});
}

void RowStream::Finish(RowBook const& rows, StreamHooks const& hooks)
{
    // Heads of lists and no entry: the lists are what the answer is, and each brings the first of its entries.
    if (std::none_of(_shown.begin(), _shown.end(), [&rows](std::size_t row)
            { return rows.KindOf(row) == RowKind::Plain; }))
        for (std::size_t const head : _heads)
        {
            std::vector<std::size_t> const members = rows.Under(head);
            for (std::size_t i = 0; i < std::min(_heads.size() == 1 ? LeadBrings : 1, members.size()); ++i)
                Entry(members[i], false, rows, hooks);
        }

    CloseList(0, rows, hooks);
    ShowBelow(0, rows, hooks);
    if (_shown.empty())
    {
        // Words alone about the one thing the lookups explained: its own row stands under them, whatever they say.
        std::vector<std::size_t> subjects;
        for (RowBook::Lookup const& lookup : rows.Lookups())
            if (!lookup.Rows.empty())
                subjects.push_back(lookup.Subject);

        if (std::all_of(subjects.begin(), subjects.end(), [&rows](std::size_t row) { return rows.Find(row); }))
            for (std::size_t const row : subjects)
                Show(row, rows, hooks);

        return;
    }

    // The lists that got no row for the budget, and with two or more lists under heads of their own (some of a
    // dungeon's bosses) the others of that lookup: one line, which names them where each has such a head.
    std::set<std::uint16_t> used;
    std::map<std::uint16_t, std::size_t> headed;
    for (std::size_t const row : _in)
        if (std::uint16_t const list = rows.KindOf(row) == RowKind::Plain ? rows.ListOf(row) : 0;
            list && used.insert(list).second && rows.Lists()[list - 1].Head)
            ++headed[rows.Lists()[list - 1].Lookup];

    AnswerLine others;
    std::size_t lists = 0;
    bool named = true;
    std::string heads;
    for (std::size_t i = 0; i < rows.Lists().size(); ++i)
    {
        std::uint16_t const id = static_cast<std::uint16_t>(i + 1);
        RowBook::List const& list = rows.Lists()[i];
        auto const siblings = headed.find(list.Lookup);
        if (used.count(id) || list.Members.empty()
            || (!_cut.count(id) && !(list.Head && siblings != headed.end() && siblings->second > 1)))
            continue;

        std::string const head = HeadLink(rows, id);
        named = named && !head.empty();
        heads += (heads.empty() ? "" : ", ") + head;
        others.Hidden += list.Hidden + static_cast<std::size_t>(std::count_if(list.Members.begin(), list.Members.end(),
            [&rows](std::size_t member) { return rows.Find(member) != nullptr; }));
        ++lists;
    }

    if (others.Hidden)
    {
        others.Kind = AnswerLine::Type::Count;
        others.Text = named ? CountLineOf(heads, others.Hidden) : OtherListsLine(others.Hidden, lists);
        Say(std::move(others));
    }
}

std::string RowStream::Next(std::string& raw, bool over, RowBook const& rows, StreamHooks const& hooks)
{
    _out.clear();
    while (!raw.empty())
    {
        std::size_t const end = raw.find('\n');
        bool const whole = over || end != std::string::npos;
        std::string const line = raw.substr(0, end);
        if (whole && line == RoundMark.substr(0, RoundMark.size() - 1))
        {
            _inWords = false;
            raw.erase(0, end == std::string::npos ? end : end + 1);
            continue;
        }

        // A line of which words have gone out is words, whatever it comes to.
        CodeLine const code = _inWords ? CodeLine{} : ReadCodeLine(line, rows, &_listed);
        bool const words = code.Kind == CodeLine::Type::Text;
        NamedLine named;
        if (words && _shown.empty())
            named = NameRows(line, rows, &_listed);

        // Of a line that is still being written only opening words go out: one that may be codes so far waits, and so
        // does one that holds the code of a row no link can name.
        if (!whole && (!words || !_shown.empty() || (named.Unnamed && !_inWords)))
            break;

        if (words && _shown.empty() && (!named.Unnamed || _inWords))
        {
            std::string const part = hooks.Words ? hooks.Words(named.Text, whole) : whole ? named.Text : std::string();
            if (!part.empty())
            {
                if (_inWords)
                {
                    _out += part;
                    _lines.back().Text += part;
                }
                else
                {
                    AnswerLine own;
                    own.Kind = _lines.empty() ? AnswerLine::Type::Sentence : AnswerLine::Type::Own;
                    own.Text = part;
                    // A paragraph of the model's stays one.
                    if (_blank && !_lines.empty())
                        _out += '\n';

                    Say(std::move(own));
                }

                _inWords = true;
                _blank = false;
            }
        }

        if (!whole)
            break;

        raw.erase(0, end == std::string::npos ? end : end + 1);
        _inWords = false;
        if (words && _shown.empty())
        {
            for (std::size_t const row : named.Rows)
                if (!_named && rows.KindOf(row) == RowKind::Plain)
                    _named = row;

            // The rows its codes point at and no link can name are shown under it.
            for (std::size_t const row : named.Unnamed ? named.Rows : named.Beside)
                Pick(row, rows, hooks);
        }
        else if (words)
            _unshown.push_back(line);
        else if (code.Kind == CodeLine::Type::Blank)
            _blank = true;

        for (std::size_t const row : code.Rows)
            Pick(row, rows, hooks);

        if (!code.Note.empty())
            _unshown.push_back(code.Note);
    }

    if (over && !_over)
    {
        Release(rows, hooks);
        _over = true;
        Finish(rows, hooks);
    }

    return std::exchange(_out, {});
}

std::string RowStream::Told(RowBook const& rows) const
{
    std::string codes;
    for (std::size_t const row : _shown)
        codes += (codes.empty() ? "R" : ", R") + std::to_string(row);

    bool more = false;
    for (std::size_t row = 1; row <= rows.Size() && !more; ++row)
        more = rows.Find(row) && !_in.count(row);

    // Where nothing is left to show the model still has to write something, as an empty reply reads as a failed call.
    if (!_shown.empty() && more)
        return "The player already sees " + codes + ". When you have what you need, write only the codes of the other "
            "entries that belong to the answer, one per line: no words are shown any more. When no other entry "
            "belongs to it, write \"done\" and nothing else.";

    if (!_shown.empty())
        return "The player already sees " + codes + ", and there is no other entry. When you have what you need, write "
            "\"done\" and nothing else: no words are shown any more.";

    // Asked for a sentence, the model told what the conclusion it put under it says.
    std::string conclusions;
    for (std::size_t const row : _choice)
        conclusions += (conclusions.empty() ? "R" : ", R") + std::to_string(row);

    if (!conclusions.empty())
        return "The player sees nothing yet and waits for your first code. What the server concludes is in "
            + conclusions + ". When you have what you need, begin with the code of the conclusion that answers the "
              "question, then write the codes of the other entries that belong to the answer, one per line, and no "
              "sentence about what an entry says: the player would read it twice. Only for a part of the question "
              "that no entry answers, write one opening sentence in front of the codes, with that part alone.";

    if (more)
        return "The player sees no entry yet. When you have what you need and one entry answers the question by "
            "itself, write only codes, one per line, that one first. Otherwise write one opening sentence that "
            "answers the question, then the codes of the entries to show, one per line, and nothing behind them.";

    return "No entry has a code: when you have what you need, your words alone are the answer, in one or two short "
        "sentences.";
}

namespace
{
// An answer in a few characters, for the checks below: "R1 R2 (5) own S".
std::string Brief(ComposedAnswer const& answer)
{
    std::string out;
    for (AnswerLine const& line : answer.Lines)
    {
        if (!out.empty())
            out += ' ';

        switch (line.Kind)
        {
            case AnswerLine::Type::Row:
                out += "R" + std::to_string(line.Handle);
                break;
            case AnswerLine::Type::Count:
                out += "(" + std::to_string(line.Hidden) + ")";
                break;
            case AnswerLine::Type::Own:
                out += "own";
                break;
            case AnswerLine::Type::Sentence:
                out += "S";
                break;
        }
    }

    return out;
}

// The text of the answer's sentence; empty when it has none.
std::string SentenceOf(ComposedAnswer const& answer)
{
    for (AnswerLine const& line : answer.Lines)
        if (line.Kind == AnswerLine::Type::Sentence)
            return line.Text;

    return {};
}

// A lookup result line as a lookup writes it: the text for the model, then the tag of the row.
std::string Entry(RowBook& book, std::string const& text, std::string const& row)
{
    std::string const tag = book.Add(row);
    return text + tag + "\n";
}
}

void ComposeSelfTests(std::function<void(bool holds, char const* what)> const& expect)
{
    ComposeHooks const hooks;
    auto const brief = [&hooks](std::string_view text, RowBook const& book)
    {
        return Brief(ComposeAnswer(text, book, {}, hooks));
    };

    // A "no" is forced only while it stands.
    {
        RowBook retried;
        retried.BeginLookup("find gathering", R"({"zone":"Elwynn Forest"})");
        retried.Add("[[warn:nothing for Mining in this zone]]", RowKind::No);
        retried.EndLookup({}, true);
        retried.BeginLookup("find gathering", R"({"zone":"Westfall"})");
        std::string veins = Entry(retried, "- vein", "[[object:2]]");
        veins += Entry(retried, "- vein", "[[object:3]]");
        retried.EndLookup(retried.AdoptMarkers(veins), true);
        expect(!retried.Standing(1) && brief("R2\n", retried) == "R2",
            "a \"no\" answered by the same lookup asked again elsewhere is not shown");

        RowBook later;
        later.BeginLookup("find items", "{}");
        std::string items = Entry(later, "- a", "[[item:1]]");
        items += Entry(later, "- b", "[[item:2]]");
        later.EndLookup(later.AdoptMarkers(items), true);
        later.BeginLookup("nearby", "{}");
        later.Add("[[bad:no vendor on this continent]]", RowKind::No);
        later.EndLookup({}, true);
        expect(later.Standing(3) && brief("R1\n", later) == "R3 R1", "a \"no\" of the last lookup goes first");

        RowBook same;
        same.BeginLookup("find quests", "{}");
        same.Add("[[bad:Your quest log is empty]]", RowKind::No);
        std::string quests = Entry(same, "- q", "[[quest:2]]");
        same.EndLookup(same.AdoptMarkers(quests), true);
        expect(brief("R2\n", same) == "R1 R2", "a \"no\" beside rows of its own lookup goes first");
        same.BeginLookup("explain quest", "{}");
        std::string asked = Entry(same, "- q", "[[quest:3]]");
        same.EndLookup(same.AdoptMarkers(asked), true);
        expect(!same.Standing(1) && same.Certain().empty() && brief("R3\n", same) == "R3"
            && brief("R2\n", same) == "R1 R2",
            "a \"no\" beside rows of its own stops standing when a later lookup finds rows; it stays with its rows");

        RowBook other;
        other.BeginLookup("route", "{}");
        other.Add("[[warn:no flight helps]]", RowKind::Verdict);
        other.EndLookup({}, true);
        other.BeginLookup("explain zone", "{}");
        std::string zone = Entry(other, "- z", "[[loc:16:50.0:50.0:Azshara]] is for levels 44-55.");
        other.EndLookup(other.AdoptMarkers(zone), true);
        expect(other.Standing(1) && brief("R2\n", other) == "R1 R2",
            "a verdict that is all its lookup returned stands while only another kind of lookup finds rows");

        RowBook found;
        found.BeginLookup("find nearby", "{}");
        found.Add("There is one innkeeper in [[loc:33:27.0:77.3:Booty Bay]]: [[npc:7]].", RowKind::Verdict);
        found.EndLookup({}, true);
        expect(found.Standing(1) && brief("It is there.\n", found) == "R1",
            "a verdict that names the one thing found opens the answer while nothing more was looked up");
        found.BeginLookup("explain npc", "{}");
        std::string sold = Entry(found, "Verdict (worked out by the server): its stock.",
            "[[npc:7]]  [[dim:sells 1 item]]");
        sold += Entry(found, "- a", "[[item:1]]");
        found.EndLookup(found.AdoptMarkers(sold), true);
        expect(!found.Standing(1) && brief("R3\n", found) == "R2 R3" && brief("R1\nR3\n", found) == "R1 R2 R3",
            "once a later lookup is about that very thing, it is shown only when the model picks it");

        RowBook halves;
        halves.BeginLookup("find gathering", R"({"zone":"Elwynn Forest","node":"ore"})");
        halves.Add("[[warn:nothing for Mining in this zone]]", RowKind::Verdict);
        halves.EndLookup({}, true);
        halves.BeginLookup("find gathering", R"({"zone":"Elwynn Forest","node":"herbs"})");
        std::string herbs = Entry(halves, "- herb", "[[object:2]]");
        halves.EndLookup(halves.AdoptMarkers(herbs), true);
        expect(!halves.Standing(1) && halves.Under(1) == std::vector<std::size_t>{ 2 }
            && brief("R2\n", halves) == "R1 R2",
            "a verdict alone in its result goes with the rows of the same kind of lookup about the same place");
    }

    // Headers: shown with their list, and a header written alone brings the first entries.
    {
        RowBook gather;
        gather.BeginLookup("find gathering", "{}");
        gather.BeginList({});
        gather.Add("Herbs of the zone", RowKind::Header);
        for (int i = 2; i <= 5; ++i)
            gather.Add("[[object:" + std::to_string(i) + "]]");

        ListSpec ore;
        ore.Total = 8;
        gather.BeginList(ore);
        gather.Add("Ore of the zone", RowKind::Header);
        for (int i = 7; i <= 10; ++i)
            gather.Add("[[object:" + std::to_string(i) + "]]");

        gather.EndLookup({}, true);
        ComposedAnswer const answer = ComposeAnswer("R1\nR2\nR3\nR4\nR5\nR6\n", gather, {}, hooks);
        expect(Brief(answer) == "R1 R2 R3 R4 R5 R6 R7 R8 R9 (5)" && answer.Lists.size() == 2
            && answer.Lists[1].Shown == std::vector<std::size_t>({ 7, 8, 9 })
            && answer.Lists[1].LeftOut == std::vector<std::size_t>{ 10 } && answer.Lists[1].More == 4
            && answer.Lists[1].Count == 5 && answer.Lists[0].Count == 0,
            "a header written alone brings three entries of its list and the count of the rest");

        RowBook stock;
        stock.BeginLookup("npc_offers", "{}");
        stock.BeginList({});
        stock.Add("[[npc:9]] sells 8 items", RowKind::Header);
        for (int i = 2; i <= 9; ++i)
            stock.Add("[[item:" + std::to_string(i) + "]]");

        stock.EndLookup({}, true);
        expect(brief("R4\n", stock) == "R4" && brief("R1\n", stock) == "R1 R2 R3 R4 (5)"
            && brief("R5\nR3\nR4\n", stock) == "R1 R3 R4 R5 (5)",
            "one entry is a pick without its header; the header alone, or three entries, show the list as a list");
    }

    // Counts and the budget.
    {
        RowBook two;
        two.BeginLookup("find quests", "{}");
        ListSpec first;
        first.Total = 16;
        two.BeginList(first);
        two.Add("[[npc:1]]  [[dim:sells arrows]]");
        two.Add("[[npc:1]]  [[dim:repairs]]");
        for (int i = 3; i <= 6; ++i)
            two.Add("[[npc:" + std::to_string(i) + "]]");

        ListSpec second;
        second.Total = 9;
        two.BeginList(second);
        for (int i = 7; i <= 12; ++i)
            two.Add("[[quest:" + std::to_string(i) + "]]");

        two.EndLookup({}, true);
        std::string all;
        for (int i = 1; i <= 12; ++i)
            all += "R" + std::to_string(i) + "\n";

        expect(brief(all, two) == "R1 R2 R3 R4 (12) R7 R8 R9 R10 (5)",
            "two cut lists share the budget: one count under each, two rows about one NPC both stay");

        RowBook ranked;
        ranked.BeginLookup("find items", "{}");
        std::string listing = "Header\n";
        for (int i = 1; i <= 5; ++i)
            listing += Entry(ranked, "- entry " + std::to_string(i), "row " + std::to_string(i));

        ranked.EndLookup(KeepTopRows(ranked.AdoptMarkers(listing), 3, ranked), true);
        expect(brief("R1\nR2\nR3\n", ranked) == "R1 R2 R3 (2)" && brief("R1\nR3\n", ranked) == "R1 R3"
            && brief("R4\n", ranked).empty(),
            "a cut list shown whole says how many more exist; a pick from it does not; a withdrawn row shows nothing");

        RowBook part;
        part.BeginLookup("find items", "{}");
        listing.clear();
        for (int i = 1; i <= 9; ++i)
            listing += Entry(part, "- entry " + std::to_string(i), "row " + std::to_string(i));

        part.EndLookup(KeepTopRows(part.AdoptMarkers(listing), 6, part), true);
        expect(brief("R1\nR2\nR3\n", part) == "R1 R2 R3 (6)" && brief("R1\nR2\n", part) == "R1 R2",
            "three of a cut list's entries shown: the rest is counted, kept or not");

        RowBook mixed;
        mixed.BeginLookup("find nearby", "{}");
        listing.clear();
        for (int i = 1; i <= 5; ++i)
            listing += Entry(mixed, "- entry " + std::to_string(i), "row " + std::to_string(i));

        mixed.EndLookup(KeepTopRows(mixed.AdoptMarkers(listing), 3, mixed, true, 0, false), true);
        expect(brief("R1\nR2\nR3\n", mixed) == "R1 R2 R3", "a cut list of mixed kinds gets no count");

        RowBook near;
        near.BeginLookup("find nearby", "{}");
        listing.clear();
        for (int i = 1; i <= 5; ++i)
            listing += Entry(near, "- npc " + std::to_string(i), "[[npc:" + std::to_string(i) + "]] repairs.");

        near.NoteNearest();
        near.EndLookup(KeepTopRows(near.AdoptMarkers(listing + "- (7 more not listed)\n"), 4, near), true);
        expect(brief("R1\nR2\nR3\n", near) == "R1 R2 R3 (9)" && brief("R1\n", near) == "R1",
            "of the nearest few of many the count is how many more there are, not how many more were written");

        RowBook facts;
        facts.BeginLookup("explain dungeon", "{}");
        listing.clear();
        for (int i = 1; i <= 11; ++i)
            listing += Entry(facts, "- fact " + std::to_string(i), "fact " + std::to_string(i));

        facts.EndLookup(facts.AdoptMarkers(listing), true);
        all.clear();
        for (int i = 1; i <= 11; ++i)
            all += "R" + std::to_string(i) + "\n";

        expect(ComposeAnswer(all, facts, {}, hooks).Lines.size() == 11,
            "the rows of a lookup about one thing are outside the budget");

        RowBook dungeon;
        dungeon.BeginLookup("explain dungeon", "{}");
        dungeon.BeginList({});
        dungeon.Add("minimum level 80");
        dungeon.Add("average item level 180");
        dungeon.BeginList({});
        for (int i = 1; i <= 5; ++i)
            dungeon.Add("[[npc:" + std::to_string(i) + "]]  [[dim:boss]]");

        dungeon.EndLookup({}, true);
        expect(!dungeon.Lists()[0].Counted && dungeon.Lists()[1].Counted && brief("R1\n", dungeon) == "R1"
            && brief("R3\nR4\nR5\n", dungeon) == "R3 R4 R5 (2)",
            "a list a lookup opens is counted from four entries on; two requirement rows are facts");

        RowBook picks;
        picks.BeginLookup("loot_table", "{}");
        listing.clear();
        for (int boss = 1; boss <= 6; ++boss)
        {
            listing += "- boss " + std::to_string(boss) + ":\n";
            for (int i = 1; i <= 5; ++i)
                listing += Entry(picks, "  - drop", "drop " + std::to_string(boss) + "." + std::to_string(i));
        }

        picks.EndLookup(KeepTopRows(picks.AdoptMarkers(listing), 6, picks), true);
        // Each boss keeps two of its five drops: rows 1-2, 6-7, 11-12, 16-17, 21-22, 26-27.
        ComposedAnswer const cut =
            ComposeAnswer("R1\nR2\nR6\nR7\nR11\nR12\nR16\nR17\nR21\nR22\nR26\nR27\n", picks, {}, hooks);
        expect(Brief(cut) == "R1 R2 (3) R6 R7 (3) R11 R12 (3) R16 R17 (3) (10)"
            && cut.Lines.back().Text == "(in 2 other lists: 10 more not shown)" && cut.Lines.back().List == 0
            && cut.Lists.size() == 6 && cut.Lists[3].Count == 3 && cut.Lists[4].Shown.empty()
            && cut.Lists[4].LeftOut == std::vector<std::size_t>({ 21, 22 }) && cut.Lists[4].More == 3
            && cut.Lists[4].Count == 5 && cut.Lists[5].Count == 5,
            "rows past the budget go from the end of the answer; the lists left without a row are counted in one "
            "line of their own, each with its data, and never under another list's number");

        // "[item] is dropped by [npc]" on every row: the creatures are the list, and what the lookup itself did not
        // write of them counts too. The rows are outside the budget, as every row about one thing.
        RowBook sources;
        sources.BeginLookup("explain item", "{}");
        listing = "Dropped by (16 creatures):\n";
        for (int i = 1; i <= 9; ++i)
            listing += Entry(sources, "- npc " + std::to_string(i), "[[item:7]] is dropped by [[npc:"
                + std::to_string(i) + "]] [[loc:3:1.0:2.0:>9 yd N]]([[dim:level 9]]), [[dim:1%]].");

        sources.EndLookup(sources.AdoptMarkers(listing + "- (7 more not listed)\n"), true);
        expect(brief("R1\nR2\nR3\n", sources) == "R1 R2 R3 (13)" && brief("R1\n", sources) == "R1 (15)"
            && brief("R1\nR2\nR3\nR4\nR5\nR6\nR7\nR8\nR9\n", sources) == "R1 R2 R3 R4 R5 R6 R7 R8 R9 (7)"
            && !sources.Lists()[0].Counted,
            "the sources of one item are a list: shown and counted come to all there are");

        // The sellers of one item, the first of them as the verdict that opens the answer.
        RowBook sellers;
        sellers.BeginLookup("explain item", "{}");
        listing = Entry(sellers, "Verdict (worked out by the server): sold by npc 1", "[[npc:1]] in Ratchet sells "
            "[[item:7]].") + "Sold by (6 vendors):\n";
        for (int i = 2; i <= 4; ++i)
            listing += Entry(sellers, "- npc " + std::to_string(i), "[[npc:" + std::to_string(i)
                + "]] [[loc:3:1.0:2.0:>9 yd N;Ratchet]]in Ratchet sells [[item:7]].");

        sellers.EndLookup(sellers.AdoptMarkers(listing + "- (2 more not listed)\n"), true);
        expect(brief("R1\nR2\n", sellers) == "R1 R2 (4)" && brief("R1\n", sellers) == "R1",
            "one of those who have a thing is counted beside the others, the one the verdict names as one shown");

        // The ranks of a spell under the verdict on the spell, which names the first of them.
        RowBook ranks;
        ranks.BeginLookup("explain spell", "{}");
        listing = Entry(ranks, "Verdict (worked out by the server): spell 1", "[[spell:1]] costs 9% of base mana.");
        for (int i = 1; i <= 3; ++i)
            listing += Entry(ranks, "- rank " + std::to_string(i), "[[spell:" + std::to_string(i) + "]] is a rank.");

        ranks.EndLookup(ranks.AdoptMarkers(listing), true);
        expect(brief("R2\n", ranks) == "R1 R2" && brief("R3\n", ranks) == "R1 R3"
            && brief("R2\nR3\n", ranks) == "R1 R2 R3 R4",
            "a verdict on a thing that stands in the list too is no entry beside a lone one");

        // Lines about different things under one heading: a portal, then the wings behind it.
        RowBook wings;
        wings.BeginLookup("explain dungeon", "{}");
        listing = Entry(wings, "A portal", "[[object:1]] leads into it.");
        for (int i = 1; i <= 3; ++i)
            listing += Entry(wings, "- wing " + std::to_string(i), "[[dungeon:" + std::to_string(i) + "]] is a wing.");

        wings.EndLookup(wings.AdoptMarkers(listing), true);
        expect(brief("R1\nR2\nR3\n", wings) == "R1 R2 R3 R4" && brief("R1\nR2\n", wings) == "R1 R2",
            "in a list of several kinds of things the rest of the kind shown is counted, a rest of one shown");

        RowBook gated;
        gated.BeginLookup("me", "{}");
        listing = "Quests that give standing:\n"
            + Entry(gated, "Verdict (worked out by the server): 30 quests.", "30 quests give standing.");
        for (int i = 1; i <= 3; ++i)
            listing += Entry(gated, "- quest " + std::to_string(i), "[[quest:" + std::to_string(i) + "]] gives 5.");

        gated.EndLookup(gated.AdoptMarkers(listing + "- (27 more not listed; the first by level)\n"), true);
        expect(brief("R1\nR2\nR3\nR4\n", gated) == "R1 R2 R3 R4 (27)" && brief("R2\nR3\n", gated) == "R1 R2 R3 (28)",
            "a list its lookup cut without a word to the row book counts what the lookup says it left out");

        RowBook bosses;
        bosses.BeginLookup("explain loot", "{}");
        listing.clear();
        for (int boss = 1; boss <= 2; ++boss)
        {
            std::string const id = std::to_string(boss);
            listing += "- npc:" + id + ":\n" + Entry(bosses, "Verdict (worked out by the server): the entries are the "
                "loot of npc:" + id + "; show this entry first.", "[[npc:" + id + "]] drops these.");
            for (int i = 1; i <= 5; ++i)
                listing += Entry(bosses, "  - drop", "[[item:" + id + std::to_string(i) + "]]");

            listing += "  - (4 more not listed; repeat the lookup with all true for the rest)\n";
        }

        bosses.EndLookup(KeepTopRows(bosses.AdoptMarkers(listing), 3, bosses), true);
        ComposedAnswer const both = ComposeAnswer("R1\nR2\nR3\nR7\nR8\nR9\n", bosses, {}, hooks);
        ComposedAnswer const only = ComposeAnswer("R1\nR2\nR3\n", bosses, {}, hooks);
        expect(both.Lines.size() == 8 && both.Lines[3].Text == "(of [[npc:1]]: 7 more not shown)"
            && both.Lines[7].Text == "(of [[npc:2]]: 7 more not shown)" && only.Lines.size() == 4
            && only.Lines[3].Text == "(7 more not shown)",
            "two bosses with as much more to drop each: every count line says whose it is, one alone does not");

        RowBook slots;
        slots.BeginLookup("me", "{}");
        slots.NoteEntries("other gear slots");
        listing = Entry(slots, "Verdict (worked out by the server): behind in 3 slots.", "You are behind in 3 slots.");
        for (int i = 1; i <= 8; ++i)
            listing += Entry(slots, "- item:" + std::to_string(i), "[[item:" + std::to_string(i) + "]] beats yours.");

        slots.EndLookup(KeepTopRows(slots.AdoptMarkers(listing), 3, slots), true);
        ComposedAnswer const gear = ComposeAnswer("R1\nR2\nR3\nR4\n", slots, {}, hooks);
        expect(gear.Lines.size() == 5 && gear.Lines.back().Text == "(5 more not shown, other gear slots)",
            "a count line says what it counts where the lookup told what its entries are");
    }

    // Verdicts adopted from marker text.
    {
        RowBook led;
        led.BeginLookup("me upgrades", "{}");
        std::string judged = Entry(led, "Verdict (worked out by the server): fine.", "[[good:fine]]");
        judged += Entry(led, "- a", "[[item:1]]");
        judged += Entry(led, "- b", "[[item:2]]");
        led.EndLookup(led.AdoptMarkers(judged), true);
        expect(led.KindOf(1) == RowKind::Verdict && led.Adopted(1) && led.Lookups().front().Adopted.Verdicts == 1
            && brief("R3\nR2\n", led) == "R1 R2 R3" && brief("R1\nR2\n", led) == "R1 R2",
            "a verdict row goes with its lookup's rows and is not added again when the model showed it");
        ComposedAnswer const again = ComposeAnswer("R1\nR2\nR1: fine, R3 is the pick.\n", led, {}, hooks);
        expect(Brief(again) == "R1 R2 S" && SentenceOf(again) == "Fine, [[item:2]] is the pick.",
            "a verdict row written again with a note leaves the note as the closing sentence");

        RowBook skills;
        skills.BeginLookup("find gathering", "{}");
        std::string gather = "Mining (does not have it):\n";
        gather += Entry(skills, "Verdict (worked out by the server): not learned.", "[[warn:Mining not learned]]");
        gather += Entry(skills, "- ore", "[[object:1]]");
        gather += "Herbalism (has skill 50):\n";
        gather += Entry(skills, "- herb", "[[object:2]]");
        skills.EndLookup(skills.AdoptMarkers(gather), true);
        expect(skills.Under(1) == std::vector<std::size_t>{ 2 } && brief("R3\n", skills) == "R3"
            && brief("R3\nR2\n", skills) == "R1 R2 R3" && skills.Lookups().front().Adopted.Sections == 2,
            "a verdict row stands over the rows of its own section only");

        RowBook stock;
        stock.BeginLookup("explain npc", "{}");
        std::string npc = Entry(stock, "npc:9 Innkeeper", "[[npc:9]]  [[dim:innkeeper]]");
        npc += "What it sells:\n";
        npc += Entry(stock, "Verdict (worked out by the server): this is the stock of npc:9, 2 items.",
            "[[npc:9]]  [[dim:sells 2 items]]");
        npc += "Sells 2 items:\n";
        npc += Entry(stock, "- a", "[[item:1]]");
        npc += Entry(stock, "- b", "[[item:2]]");
        stock.EndLookup(stock.AdoptMarkers(npc), true);
        expect(stock.Under(2) == std::vector<std::size_t>({ 3, 4 }) && brief("R1\n", stock) == "R1"
            && brief("R4\n", stock) == "R2 R4" && stock.Certain().empty(),
            "a verdict line between the lists of a result stands over what follows it, not over what stands above");

        RowBook placed;
        placed.BeginLookup("explain zone", "{}");
        std::string zone = Entry(placed, "- zone",
            "[[loc:33:27.6:76.7:Booty Bay]]  [[dim:part of Stranglethorn Vale]]");
        zone += Entry(placed, "Verdict (worked out by the server) for level 23: below.",
            "Level 23 is [[warn:8 below]].");
        placed.EndLookup(placed.AdoptMarkers(zone), true);
        expect(brief("R1\n", placed) == "R1 R2", "an adopted verdict keeps the place its lookup gave it");

        RowBook registered;
        registered.BeginLookup("explain zone", "{}");
        registered.BeginList({});
        registered.Add("[[loc:33:27.6:76.7:Booty Bay]]  [[dim:part of Stranglethorn Vale]]");
        registered.Add("Level 23 is [[warn:8 below]].", RowKind::Verdict);
        registered.EndLookup({}, true);
        expect(brief("R1\n", registered) == "R2 R1" && registered.Certain().empty(),
            "a verdict its lookup registered inside a list goes in front of the first shown row of that list");

        RowBook whole;
        whole.BeginLookup("explain zone", "{}");
        whole.Add("Level 23 is [[warn:8 below]].", RowKind::Verdict);
        whole.BeginList({});
        whole.Add("[[loc:33:27.6:76.7:Booty Bay]]  [[dim:part of Stranglethorn Vale]]");
        whole.EndLookup({}, true);
        expect(whole.Certain() == std::vector<std::size_t>{ 1 } && brief("It takes 3 more levels.\n", whole) == "R1 S",
            "a verdict registered for the whole of the only lookup opens the answer whatever the model writes");

        RowBook loot;
        loot.BeginLookup("explain npc", "{}");
        std::string drops = Entry(loot, "npc:9 Hero, level 80", "[[npc:9]] is level 80.");
        drops += "What it drops:\n";
        drops += Entry(loot, "Verdict (worked out by the server): the entries are Hero's loot; show this entry first.",
            "[[npc:9]] (level 80) drops these.");
        drops += Entry(loot, "Verdict (worked out by the server): its loot is for later; say that first.",
            "[[warn:level 80, 34 above you]]  [[dim:its loot is for later]]");
        drops += Entry(loot, "  - item:1", "[[item:1]]  [[dim:1%]]");
        drops += Entry(loot, "  - item:2", "[[item:2]]  [[dim:2%]]");
        loot.EndLookup(loot.AdoptMarkers(drops), true);
        ComposedAnswer const bare = ComposeAnswer("R1\nR3\nR2\n", loot, {}, hooks);
        expect(loot.KindOf(2) == RowKind::Verdict && loot.Lists()[1].Head == 2 && Brief(bare) == "R1 R3"
            && bare.Notes.size() == 1 && brief("R2\nR5\n", loot) == "R2 R3 R5"
            && brief("R4\nR5\n", loot) == "R2 R3 R4 R5" && brief("R2\n", loot) == "R2 R3 R4 R5",
            "the head of a list read from marker text is left out when the answer shows no entry of the list, and a "
            "verdict of that list stands without it; with an entry it is shown, and as the only row it brings some");

        RowBook bosses;
        bosses.BeginLookup("explain loot", "{}");
        std::string lists;
        for (std::string const boss : { "8", "9" })
        {
            lists += "- npc:" + boss + ":\n" + Entry(bosses, "Verdict (worked out by the server): the entries are the "
                "loot of npc:" + boss + "; show this entry first.", "[[npc:" + boss + "]] drops these.");
            lists += Entry(bosses, "  - item", "[[item:" + boss + "1]]");
            lists += Entry(bosses, "  - item", "[[item:" + boss + "2]]");
        }

        // Registered last, as a lookup does that judges its lists together, and written over them.
        lists = "Verdict (worked out by the server): no upgrade."
            + bosses.Add("[[warn:Nothing]] here is an upgrade.", RowKind::Verdict) + "\n" + lists;
        bosses.EndLookup(bosses.AdoptMarkers(lists), true);
        expect(brief("R1\nR4\n", bosses) == "R7 R1 R2 R4 R5" && brief("R7\nR1\nR4\n", bosses) == "R7 R1 R2 R4 R5"
            && brief("R1\nR5\n", bosses) == "R7 R4 R5",
            "heads each bring the first of their entries, under the verdict over all of them, also when that is listed "
            "too; beside an entry the model listed, a head without one goes");

        bosses.BeginLookup("explain dungeon", "{}");
        bosses.EndLookup(Entry(bosses, "- dungeon:1", "[[dungeon:1]]"), true);
        expect(brief("R1\nR4\n", bosses) == "R7 R1 R2 R4 R5",
            "a verdict over a whole lookup stands above the heads of its lists beside another lookup as well");

        // Ten bosses with three entries each, the first of them the same from every boss.
        RowBook raid;
        raid.BeginLookup("explain loot", "{}");
        std::string all;
        std::string every;
        for (int boss = 1; boss <= 10; ++boss)
        {
            std::string const id = std::to_string(boss);
            all += "- npc:" + id + ":\n" + Entry(raid, "Verdict (worked out by the server): the entries are the loot "
                "of npc:" + id + "; show this entry first.", "[[npc:" + id + "]] drops these.");
            all += Entry(raid, "  - item", "[[item:7]]  [[dim:0.13%]]");
            all += Entry(raid, "  - item", "[[item:" + id + "1]]");
            all += Entry(raid, "  - item", "[[item:" + id + "2]]");
            raid.NoteCut({ raid.Size() - 2, raid.Size() - 1, raid.Size() }, 0);
            every += "R" + std::to_string(raid.Size() - 2) + "\nR" + std::to_string(raid.Size() - 1) + "\n";
        }

        raid.EndLookup(raid.AdoptMarkers(all), true);
        ComposedAnswer const each = ComposeAnswer(every, raid, {}, hooks);
        ComposedAnswer const some = ComposeAnswer("R2\nR3\nR6\n", raid, {}, hooks);
        expect(Brief(each).compare(0, 24, "R1 R2 (2) R5 R6 (2) R9 R") == 0
            && each.Lines.back().Text == "(of [[npc:9]], [[npc:10]]: 6 more not shown)"
            && some.Lines.back().Text.compare(0, 15, "(of [[npc:3]], ") == 0,
            "the lists of several heads give way evenly, an entry each of them has is shown under each, and those "
            "with no row are named");
    }

    // An offer beside another lookup.
    {
        RowBook next;
        next.BeginLookup("find quests", "{}");
        next.NoteOffer();
        std::string quests = Entry(next, "Verdict (worked out by the server): one to hand in.", "You can hand in one.");
        quests += Entry(next, "- quest:2", "[[quest:2]]");
        quests += Entry(next, "- quest:3", "[[quest:3]]");
        next.EndLookup(next.AdoptMarkers(quests), true);
        expect(brief("R2\n", next) == "R1 R2", "the verdict of an offer opens an answer that rests on it alone");

        RowBook placed = next;
        placed.BeginLookup("explain zone", "{}");
        placed.EndLookup(Entry(placed, "- zone", "[[loc:618:50.0:50.0:Winterspring]] is for levels 54-60."), true);
        expect(brief("R2\nYou are in Everlook, near [[npc:7]].\n", placed) == "S R1 R2",
            "beside another lookup the sentence opens above the verdict of an offer");

        next.BeginLookup("explain zone", R"({"level":18})");
        next.Add("Stay in [[loc:17:50.0:50.0:The Barrens]].", RowKind::Verdict);
        next.EndLookup("Zones:\n" + Entry(next, "- zone", "[[loc:17:50.0:50.0:The Barrens]] is for levels 11-25."),
            true);
        nlohmann::json const meta = next.Meta();
        RowBook again;
        again.Load(next.All());
        again.LoadMeta(meta);
        expect(brief("R1\nR2\n", next) == "R4 R1 R2" && brief("R2\nR5\n", next) == "R4 R5 R1 R2"
            && brief("R2\nR5\n", again) == "R4 R5 R1 R2",
            "the verdict of the other lookup opens in front of an offer, whose rows go behind it");

        RowBook open;
        open.BeginLookup("find quests", "{}");
        open.NoteOffer();
        open.EndLookup(Entry(open, "- quest:2", "[[quest:2]]"), true);
        open.BeginLookup("explain zone", R"({"level":18})");
        open.Add("Stay in [[loc:17:50.0:50.0:The Barrens]].", RowKind::Verdict);
        open.EndLookup("Zones:\n" + Entry(open, "- zone", "[[loc:10:50.0:50.0:Duskwood]] is for levels 21-30."), true);
        expect(brief("R1\nR3 is next, near [[npc:7]].\n", open) == "S R1" && brief("R1\nR3\n", open) == "R2 R3 R1",
            "an offer without a verdict leaves the opening to the sentence until a row of the other lookup is shown");
    }

    // What the model writes itself.
    {
        RowBook book;
        book.BeginLookup("nearby", "{}");
        std::string result = Entry(book, "- npc:1", "[[npc:1]]  [[dim:repairs]]");
        result += Entry(book, "- npc:1", "[[npc:1]]  [[dim:sells arrows]]");
        result += Entry(book, "- level", "minimum level 35  [[dim:or higher]]");
        result += Entry(book, "- quest", "[[warn:from level 18]]  [[quest:5]]");
        book.EndLookup(book.AdoptMarkers(result), true);

        ComposedAnswer const top = ComposeAnswer("R1\nR2\n[[npc:1]] - again\nR2 is closest.\n", book, {}, hooks);
        expect(Brief(top) == "S R1 R2" && SentenceOf(top) == "[[npc:1]] is closest.",
            "with no verdict shown the sentence opens the answer; an entry of the model's own listed already goes");

        ComposedAnswer const cited = ComposeAnswer("R3\nIt needs level 35 (R3).\n", book, {}, hooks);
        expect(Brief(cited) == "S R3" && SentenceOf(cited) == "It needs level 35.",
            "a code in round brackets that no link can name goes, the sentence stays");

        ComposedAnswer const label = ComposeAnswer("R3\nR3: needed for the heroic one.\n", book, {}, hooks);
        expect(Brief(label) == "R3 S" && SentenceOf(label) == "Needed for the heroic one.",
            "the note behind the code of a row shown already is the model's sentence, and closes the answer");

        ComposedAnswer const unnamed = ComposeAnswer("R1\nR3 is what you lack.\n", book, {}, hooks);
        expect(Brief(unnamed) == "R1 R3" && unnamed.Notes.size() == 1,
            "a code in running words that no link can name: its row is shown in place of the sentence, with a note");

        ComposedAnswer const styled = ComposeAnswer("R1\nStart with R4.\n", book, {}, hooks);
        expect(SentenceOf(styled) == "Start with [[quest:5]].",
            "a row that opens with a styled part is named by its link");

        expect(brief("r2-r4\n", book) == "R2 R3 R4", "a range in lower case lists its rows");

        ComposedAnswer const prose = ComposeAnswer("First.\n\nSecond.\n", book, {}, hooks);
        expect(prose.Lines.size() == 3 && prose.Lines[0].Text == "First." && prose.Lines[2].Text == "Second.",
            "an answer without rows keeps its lines in the order written");

        ComposedAnswer const early = ComposeAnswer("R2\nIt is north.\n", book, { 1 }, hooks);
        expect(Brief(early) == "R1 R2 S", "rows sent early stay first and the sentence closes the answer");

        RowBook same;
        same.BeginLookup("explain dungeon", "{}");
        std::string twice = Entry(same, "- a", "minimum level 80  [[bad:too low]]");
        twice += Entry(same, "- b", "[[dungeon:2]]: raid, 25 players");
        twice += Entry(same, "- c", "minimum level 80  [[bad:too low]]");
        same.EndLookup(same.AdoptMarkers(twice), true);
        expect(brief("R1\nR2\nR3\n", same) == "R1 R2", "a text two rows share is shown once");

        RowBook priced;
        priced.BeginLookup("explain item", "{}");
        priced.Add("[[npc:9]] sells [[item:1]], [[money:100]].", RowKind::Verdict);
        std::string sold = Entry(priced, "- bag", "[[item:1]] is a bag.");
        sold += Entry(priced, "- price", "[[npc:9]] sells [[item:1]], [[money:100]]. You have [[money:5]].");
        priced.EndLookup(priced.AdoptMarkers(sold), true);
        ComposedAnswer const once = ComposeAnswer("R1\nR2\nR3\n", priced, {}, hooks);
        expect(Brief(once) == "R1 R2" && once.Lines[0].Text.find("You have") != std::string::npos
            && brief("R1\nR2\n", priced) == "R1 R2",
            "of two rows of which one begins with the other the longer is shown, in the place of the first");

        RowBook log;
        log.BeginLookup("find quests", "{}");
        std::string offered = Entry(log, "- q", "[[quest:2]]");
        offered += Entry(log, "- empty", "[[bad:Your quest log is empty]]: you have no quests.");
        log.EndLookup(log.AdoptMarkers(offered), true);
        log.BeginLookup("find quests", R"({"in_log":true})");
        log.Add("[[bad:Your quest log is empty]]: you have no quests.", RowKind::No);
        log.EndLookup({}, true);
        expect(brief("R1\nR2\n", log) == "R3 R1",
            "a verdict and an entry of two lookups with the same text are shown once");
    }

    // The sentence under a verdict of the server.
    {
        RowBook book;
        book.BeginLookup("explain dungeon", "{}");
        std::string result = Entry(book, "Verdict (worked out by the server): too low.",
            "Level 26 is 40 below the level 66 that [[dungeon:225]] asks for.");
        result += Entry(book, "- dungeon", "[[dungeon:225]]: dungeon, 5 players");
        book.EndLookup(book.AdoptMarkers(result), true);

        ComposedAnswer const trimmed = ComposeAnswer(
            "R2\nAlso level 26 against 66 here.\n"
            "[[dungeon:225]] needs no key and drops [[item:9]], but at level 26 you are far below its level 66 "
            "minimum.\n",
            book, {}, hooks);
        expect(Brief(trimmed) == "R1 R2 S"
            && SentenceOf(trimmed) == "[[dungeon:225]] needs no key and drops [[item:9]]." && trimmed.Notes.size() == 2,
            "under a verdict the sentence closes the answer without the part that restates two of its numbers; a "
            "line above it that only restates them goes");

        ComposedAnswer const quoted = ComposeAnswer(
            "R2\nlevel 26 is 40 below the level 66 that [[dungeon:225]] asks for. So wait.\n", book, {}, hooks);
        expect(Brief(quoted) == "R1 R2" && quoted.Notes.size() == 1, "a sentence that quotes a shown verdict row goes");

        ComposedAnswer const coded = ComposeAnswer("R2\nSee R77 for more.\n", book, {}, hooks);
        expect(Brief(coded) == "R1 R2", "a sentence that still holds a row code goes");

        RowBook near;
        near.BeginLookup("find nearby", "{}");
        std::string found = Entry(near, "Verdict (worked out by the server): the nearest.",
            "[[npc:7]] [[loc:1:2.0:3.0:>49 yd W;Town]], Flight Master, stands nearest, in Town.");
        found += Entry(near, "- other", "[[npc:8]] stands in Village.");
        found += Entry(near, "- third", "[[npc:9]] stands in Hamlet.");
        found += Entry(near, "- fourth", "[[npc:10]] stands in Harbor.");
        near.EndLookup(near.AdoptMarkers(found), true);
        ComposedAnswer const restated = ComposeAnswer(
            "R2\n[[npc:7]] is the nearest, close by in [[loc:1:50.0:50.0:Zone]].\n", near, {}, hooks);
        ComposedAnswer const listed = ComposeAnswer("R2\n[[npc:7]] is nearer than [[npc:8]].\n", near, {}, hooks);
        ComposedAnswer const more = ComposeAnswer("R2\n[[npc:7]] is nearer than [[npc:9]].\n", near, {}, hooks);
        ComposedAnswer const away = ComposeAnswer("R2\n[[npc:7]] also visits [[loc:5:50.0:50.0:Coast]].\n", near, {},
            hooks);

        RowBook off;
        off.BeginLookup("explain holiday", "{}");
        std::string told = Entry(off, "Verdict (worked out by the server): off.",
            "Love is in the Air is [[warn:not running now]] (it starts in 42 days); it lasts 14 days.");
        told += Entry(off, "- quest", "[[quest:5]] gives [[item:6]].");
        off.EndLookup(off.AdoptMarkers(told), true);
        ComposedAnswer const again = ComposeAnswer(
            "R2\nLove is in the Air is not running; it starts in 42 days and lasts 14 days.\n", off, {}, hooks);
        expect(Brief(restated) == "R1 R2 (2)" && restated.Notes.size() == 1 && Brief(listed) == "R1 R2 (2)"
            && SentenceOf(more) == "[[npc:7]] is nearer than [[npc:9]]." && Brief(away) == "R1 R2 (2) S"
            && Brief(again) == "R1 R2",
            "a sentence that names only things, numbers and places of the shown rows goes; one that names a row "
            "the answer does not show, or a place in another zone, stays");

        RowBook gear;
        gear.BeginLookup("me upgrades", "{}");
        std::string judged = Entry(gear, "Verdict (worked out by the server): fine.",
            "Your gear is [[good:fine]] for level 34.");
        judged += Entry(gear, "- one-hand", "One-hand: [[item:1602]] ([[good:+10]]) drops from [[npc:2287]].");
        gear.EndLookup(gear.AdoptMarkers(judged), true);
        ComposedAnswer const upgrade = ComposeAnswer(
            "R1\nR2\nYour gear is fine for level 34; the only real upgrade is R2, a rare drop.\n", gear, {}, hooks);
        ComposedAnswer const words = ComposeAnswer("R1\nR2\nThe axe is the one to get.\n", gear, {}, hooks);
        ComposedAnswer const added = ComposeAnswer("R1\nR2\nIt drops for 1 in 300 kills.\n", gear, {}, hooks);
        expect(Brief(upgrade) == "R1 R2" && upgrade.Notes.size() == 1 && Brief(words) == "R1 R2"
            && SentenceOf(added) == "It drops for 1 in 300 kills.",
            "under a verdict a sentence whose facts stand in the verdict and another shown row goes, and so does one "
            "with no link, number or place at all; one with a number of its own stays");
    }

    // A list its lookup calls whole.
    {
        RowBook route;
        route.BeginLookup("route", "{}");
        std::string result = "The way, show every one:\n";
        for (int i = 1; i <= 16; ++i)
            result += Entry(route, "- step", "step " + std::to_string(i));

        route.EndLookup(route.AdoptMarkers(result), true);
        ComposedAnswer const whole = ComposeAnswer("R3\n", route, {}, hooks);
        expect(whole.Lines.size() == MaxPinnedEntries + 1 && whole.Lines.front().Handle == 1
            && whole.Lines.back().Kind == AnswerLine::Type::Count && whole.Lines.back().Hidden == 2
            && route.Lookups().front().Adopted.Wholes == 1,
            "one code of a whole list shows the list, up to fourteen rows, and counts the rest");

        RowBook asked;
        asked.BeginLookup("find quests", R"({"kind":"quests","all":true})");
        std::string quests;
        for (int i = 1; i <= 16; ++i)
            quests += Entry(asked, "- quest", "quest " + std::to_string(i));

        quests += "These entries are the whole list asked for: show all of them, in this order.\n";
        asked.EndLookup(asked.AdoptMarkers(quests), true);
        ComposedAnswer const every = ComposeAnswer("R3\n", asked, {}, hooks);
        expect(every.Lines.size() == 16 && every.Lines.back().Kind == AnswerLine::Type::Row
            && every.Lines.back().Handle == 16,
            "a whole list of a lookup called with all is shown past fourteen rows");

        RowBook phrase;
        phrase.BeginLookup("nearby", "{}");
        std::string places = Entry(phrase,
            "Verdict (worked out by the server): 3 places; show every one of the entries below.", "[[dim:3 places]]");
        places += Entry(phrase, "- a", "[[npc:1]]");
        places += Entry(phrase, "- b", "[[npc:2]]");
        places += Entry(phrase, "- c", "[[npc:3]]");
        phrase.EndLookup(phrase.AdoptMarkers(places), true);
        expect(phrase.Wholes().size() == 1 && phrase.Wholes().front() == std::vector<std::size_t>({ 2, 3, 4 })
            && brief("R3\n", phrase) == "R1 R2 R3 R4",
            "a whole list named on a verdict line does not take the verdict row for an entry");
    }

    // The one entry shown in full.
    {
        RowBook book;
        book.BeginLookup("nearby", "{}");
        std::string result;
        for (int i = 1; i <= 10; ++i)
        {
            result += Entry(book, "- v", "[[npc:" + std::to_string(i) + "]] sells it.");
            if (i != 4)
                book.AddMore(static_cast<std::size_t>(i), " More on " + std::to_string(i) + ".");
        }

        NoteWholeLists(book.AdoptMarkers(result), book);
        book.EndLookup(book.AdoptMarkers(result), true);
        auto const texts = [&](std::string_view text)
        {
            std::string out;
            for (AnswerLine const& line : ComposeAnswer(text, book, {}, hooks).Lines)
                if (line.Kind == AnswerLine::Type::Row)
                    out += line.Text + "|";

            return out;
        };
        expect(texts("R1\nR2\nR3\n") == "[[npc:1]] sells it. More on 1.|[[npc:2]] sells it.|[[npc:3]] sells it.|",
            "without a sentence the first entry is shown in full, the others stay short");
        expect(texts("R1\nR2\nR3\nR3 is the one to go to.\n")
                == "[[npc:3]] sells it. More on 3.|[[npc:1]] sells it.|[[npc:2]] sells it.|",
            "the entry the sentence names leads its list and is the one shown in full");
        expect(texts("R1\nR4\nR4 is the one to go to.\n") == "[[npc:1]] sells it.|[[npc:4]] sells it.|",
            "a named entry with nothing more to say hands its place to no other entry");
        expect(brief("R1-R10\nR10 is the one to go to.\n", book) == "S R10 R1 R2 R3 R4 R5 R6 R7 (2)",
            "the budget does not take the entry the sentence names");

        RowBook judged;
        judged.BeginLookup("find items", "{}");
        judged.Add("Go for [[npc:2]] first.", RowKind::Verdict);
        std::string gear;
        for (int i = 1; i <= 3; ++i)
        {
            gear += Entry(judged, "- v", "Head: [[npc:" + std::to_string(i) + "]].");
            judged.AddMore(static_cast<std::size_t>(i + 1), " More.");
        }

        judged.EndLookup(judged.AdoptMarkers(gear), true);
        expect(brief("R2\nR3\nR4\n", judged) == "R1 R3 R2 R4"
            && ComposeAnswer("R2\nR3\nR4\n", judged, {}, hooks).Lines[1].Text == "Head: [[npc:2]]. More.",
            "without a sentence the entry the verdict names leads and is shown in full");
        expect(ComposeAnswer("R2\nR3\nR4\nR4 is the one.\n", judged, {}, hooks).Lines[1].Handle == 4,
            "the entry the sentence names goes before the one the verdict names");

        RowBook sold;
        sold.BeginLookup("explain item", "{}");
        std::string const seller = "[[npc:1]] sells [[item:7]], 70g.";
        std::string sale = Entry(sold, "  Money: enough", seller + " You have 90g: enough for it.");
        sale += "Sold by (1 vendors):\n" + Entry(sold, "- npc:1", seller);
        sale += "Used in:\n" + Entry(sold, "- quest:3", "[[quest:3]] asks for it.");
        sold.EndLookup(sold.AdoptMarkers(sale), true);
        expect(brief("R1\nR2\nR3\n", sold) == "R1 R3" && brief("R2\nR1\n", sold) == "R1"
            && brief("R2\nR3\n", sold) == "R2 R3",
            "a row that another shown one begins with is told by that one, whichever of the two comes first");

        RowBook moved = book;
        moved.Reorder(0, { 3, 1, 2 });
        expect(moved.MoreOf(1) == " More on 3." && moved.MoreOf(3) == " More on 2." && moved.MoreOf(5).empty(),
            "what a row has more to say moves with the row");

        RowBook whole;
        whole.BeginLookup("route", "{}");
        std::string way = std::string("The way, ") + WholeInOrder + ":\n";
        for (int i = 1; i <= 3; ++i)
        {
            way += Entry(whole, "- step", "step [[npc:" + std::to_string(i) + "]].");
            whole.AddMore(static_cast<std::size_t>(i), " More.");
        }

        whole.EndLookup(whole.AdoptMarkers(way), true);
        expect(brief("R1\nR3 is the last step.\n", whole) == "S R1 R2 R3", "a whole list keeps its order");
    }

    // The rows that open the answer whatever the model writes.
    {
        RowBook book;
        book.BeginLookup("find quests", "{}");
        book.Add("[[bad:Your quest log is empty]]", RowKind::No);
        std::string result = Entry(book, "- q", "[[quest:2]]");
        result += Entry(book, "- q", "[[quest:3]]");
        book.EndLookup(book.AdoptMarkers(result), true);
        bool opens = book.Certain() == std::vector<std::size_t>{ 1 };
        for (char const* const text : { "R2\n", "R3\nR2\n", "Some words.\n", "R2 is fine.\n", "R1\nR3\n" })
        {
            ComposedAnswer const answer = ComposeAnswer(text, book, {}, hooks);
            opens = opens && !answer.Lines.empty() && answer.Lines.front().Kind == AnswerLine::Type::Row
                && answer.Lines.front().Handle == 1;
        }

        expect(opens, "whatever the model writes, the answer starts with the rows that are certain");
        book.BeginLookup("explain quest", "{}");
        std::string later = Entry(book, "- q", "[[quest:4]]");
        book.EndLookup(book.AdoptMarkers(later), true);
        expect(book.Certain().empty(), "after a later lookup adds rows the \"no\" row is no longer certain");

        // Written out and read back, the book answers the same.
        RowBook restored;
        restored.Load(book.All());
        book.AddMore(2, " More.");
        restored.LoadMeta(nlohmann::json::parse(book.Meta().dump()));
        expect(restored.Meta() == book.Meta() && restored.MoreOf(2) == " More."
            && brief("R4\nR2\n", restored) == brief("R4\nR2\n", book)
            && restored.KindOf(1) == RowKind::No && restored.Lookups().size() == 2,
            "a row book written as row_meta and loaded again is the same book");
    }

    // The words a row writes its own place in.
    {
        // As Linkify does it: a known name outside the markers becomes its link.
        ComposeHooks naming;
        naming.Link = [](std::string const& line)
        {
            constexpr std::string_view name = "Tabetha";
            std::string out;
            for (std::size_t i = 0; i < line.size();)
            {
                if (line.compare(i, 2, "[[") == 0)
                {
                    std::size_t const end = std::min(line.find("]]", i), line.size() - 2) + 2;
                    out.append(line, i, end - i);
                    i = end;
                }
                else if (line.compare(i, name.size(), name) == 0)
                {
                    out += "[[npc:6546]]";
                    i += name.size();
                }
                else
                    out += line[i++];
            }

            return out;
        };

        RowBook book;
        book.BeginLookup("explain quest", "{}");
        std::string const taker =
            "[[npc:6546]] [[loc:15:46.1:57.1:>994 yd SE;Tabetha's Farm]]takes the quest in Tabetha's Farm.";
        std::string result = Entry(book, "- taker", taker);
        result += Entry(book, "- text", "Bring the wand to Tabetha, west of Tabetha's Farm.");
        book.EndLookup(book.AdoptMarkers(result), true);
        ComposedAnswer const answer = ComposeAnswer("R1\nR2\n", book, {}, naming);
        expect(answer.Lines.size() == 2 && answer.Lines[0].Text == taker
            && answer.Lines[1].Text == "Bring the wand to [[npc:6546]], west of [[npc:6546]]'s Farm.",
            "the words a row writes its own place in (the name its waypoint carries) are not linked by name; a row "
            "without that waypoint is linked as before");
    }

    // Words alone about the one thing a lookup explained.
    {
        RowBook spell;
        spell.BeginLookup("explain spell", "{}");
        spell.NoteSubject("[[spell:");
        std::string ranks = Entry(spell, "Verdict (worked out by the server): spell:15407 Mind Flay.",
            "[[spell:15407]] ([[dim:channeled]]): Assault the target's mind.");
        ranks += Entry(spell, "- rank 2", "[[spell:17311]]: Priest spell, level 28.");
        spell.EndLookup(spell.AdoptMarkers(ranks), true);
        RowBook restored;
        restored.Load(spell.All());
        restored.LoadMeta(nlohmann::json::parse(spell.Meta().dump()));
        expect(spell.Lookups().front().Subject == 1 && restored.Lookups().front().Subject == 1
            && brief("It is a Priest spell.\nIts first rank comes at level 20.\n", spell) == "own own R1"
            && brief("[[spell:15407]] comes at level 20.\n", spell) == "own" && brief("R2\n", spell) == "R1 R2",
            "words alone about the one thing a lookup explained get that thing's row under them, unless they link "
            "it; a row the model lists is shown as before");

        spell.BeginLookup("find items", "{}");
        spell.EndLookup(Entry(spell, "- a", "[[item:1]]"), true);
        expect(brief("It is a Priest spell.\n", spell) == "own",
            "beside a lookup that gave a list, words alone show no row");
    }

    // A line of the model's own that names what no lookup of the question gave.
    {
        ComposeHooks held;
        held.Unbacked = [](std::string const& line)
        {
            return line.find("Umi Thorson") == std::string::npos ? std::vector<std::string>()
                                                                 : std::vector<std::string>{ "Umi Thorson" };
        };

        RowBook book;
        book.BeginLookup("find npcs", "{}");
        book.EndLookup(Entry(book, "- npc:6791", "[[npc:6791]] is the innkeeper in Ratchet."), true);
        ComposedAnswer const left = ComposeAnswer("R1\nUmi Thorson is the innkeeper.\n", book, {}, held);
        bool const noted = std::any_of(left.Notes.begin(), left.Notes.end(),
            [](std::string const& note) { return note.find("(Umi Thorson)") != std::string::npos; });
        expect(Brief(left) == "R1" && noted && brief("R1\nUmi Thorson is the innkeeper.\n", book) == "S R1"
            && Brief(ComposeAnswer("R1\nUmi Thorson sells food.\nIt is the nearest inn.\n", book, {}, held)) == "S R1"
            && Brief(ComposeAnswer("Umi Thorson is the innkeeper.\n", book, {}, held)) == "own",
            "beside rows, a line of the model's own that names what no lookup gave is left out with a note; the "
            "rows stay, and words alone are not held against the lookups");
    }

    // The model's sentence under a verdict stays when it holds a name of the game's data the shown rows lack.
    {
        ComposeHooks naming;
        naming.Telling = [](std::string const& words)
        {
            static std::set<std::string> const names = { "Mining", "Blacksmithing", "Azuremyst Isle", "paladin",
                "Ice Mammoth", "Wrath of the Lich King", "Ashenvale", "Engineering" };
            return names.count(words) != 0;
        };
        naming.Plain = [](std::string const& linked)
        {
            return linked == "[[item:44080]]" ? std::string("[Reins of the Ice Mammoth]") : StyledAsWords(linked);
        };
        naming.ZoneName = [](std::string const& zone) { return zone == "331" ? "Ashenvale" : ""; };
        auto const under = [&naming](std::string const& verdict, std::string const& row, std::string const& sentence)
        {
            RowBook book;
            book.BeginLookup("explain", "{}");
            book.Add(verdict, RowKind::Verdict);
            book.EndLookup(Entry(book, "- entry", row), true);
            return Brief(ComposeAnswer("R1\nR2\n\n" + sentence + "\n", book, {}, naming));
        };

        expect(under("Engineering gives the most: 96 of its 304 recipes.", "Cooking: 51 of its 169 recipes.",
                "Mining is a gathering profession; it feeds Blacksmithing and Engineering.") == "R1 R2 S",
            "a sentence about a profession no shown row names stays");
        expect(under("This is the way for a Horde character.", "From here go to Orgrimmar.",
                "Yes, it is open to both sides and lies on Azuremyst Isle.") == "R1 R2 S",
            "a sentence that names a zone no shown row names stays");
        expect(under("The closest set is Redemption Armor.", "Redemption Plate has 5 pieces up to level 80.",
                "The set you mean is Redemption Plate, a level 80 paladin set.") == "R1 R2 S",
            "a sentence that names the class no shown row names stays");
        expect(under("[[item:44080]] is not listed; it binds to who picks it up.", "[[npc:15683]] is an auctioneer.",
                "The Ice Mammoth binds on pickup; you buy it from a vendor.") == "R1 R2 S",
            "a name that is only a part of a linked thing's name is another thing");
        expect(under("[[npc:3963]] is the nearest hunter trainer.", "[[npc:5501]] is another.",
                "Monks don't exist in Wrath of the Lich King; the nearest is [[npc:3963]].") == "R1 R2 S",
            "a sentence that names an expansion stays, also when all it links is shown");
        expect(under("[[npc:3963]] [[loc:331:50.1:67.9:>30 yd N;Silverwind Refuge]]is nearest.",
                "It teaches Engineering.",
                "The nearest is [[npc:3963]] in Ashenvale, for Engineering.") == "R1 R2"
            && under("Engineering gives the most: 96 of 304.", "Cooking: 51 of 169.",
                "Engineering is best.") == "R1 R2",
            "names the shown rows hold, a place's zone among them, are nothing new");
    }

    // The same with what the lookup said behind the shown rows, the question and the asker's level.
    {
        ComposeHooks known;
        known.Telling = [](std::string const& words)
        {
            static std::set<std::string> const names = { "Mining", "Blacksmithing", "Azuremyst Isle", "paladin",
                "Ice Mammoth", "Wrath of the Lich King", "Engineering", "Sen'jin Village", "Maraudon", "Whirlwind",
                "Shield Wall", "Felwood", "Geen" };
            return names.count(words) != 0;
        };
        known.Plain = [](std::string const& linked)
        {
            static std::map<std::string, std::string> const names = {
                { "[[item:44080]]", "[Reins of the Ice Mammoth]" }, { "[[item:43432]]", "[Glyph of Whirlwind]" },
                { "[[item:45797]]", "[Glyph of Shield Wall]" }, { "[[npc:10369]]", "[Trayexir]" },
                { "[[npc:31910]]", "[Geen]" }, { "[[dungeon:26]]", "[Maraudon]" }, { "[[money:7500000]]", "750g" } };
            auto const name = names.find(linked);
            return name == names.end() ? StyledAsWords(linked) : name->second;
        };
        // Two shown rows, a verdict and an entry, each with the line of the lookup it stands for.
        struct Case
        {
            std::string Question, Verdict, VerdictLine, Row, RowLine;
        };
        auto const beside = [&known](Case const& told, std::uint32_t level, std::string const& sentence)
        {
            RowBook book;
            book.BeginLookup("explain", "{}");
            std::string result = told.VerdictLine + book.Add(told.Verdict, RowKind::Verdict) + "\n";
            result += told.RowLine + book.Add(told.Row) + "\n";
            ComposeHooks asked = known;
            asked.Results = book.EndLookup(book.AdoptMarkers(result), true);
            asked.Question = told.Question;
            asked.Level = level;
            return Brief(ComposeAnswer("R1\nR2\n\n" + sentence + "\n", book, {}, asked));
        };

        Case const gear = { "what should i upgrade first",
            "Your gear is behind in two-hand. Go for [[item:2493]] first; it is sold by [[npc:10369]].",
            "Verdict (worked out by the server) for level 34: behind in 1 slot; item:2493 Wooden Mallet | from: "
            "npc:10369 Trayexir, Durotar (Sen'jin Village) [[loc:14:56.5:73.1]], some way off",
            "Off hand: [[item:17752]] drops from [[npc:12236]].",
            "- item:17752 Satyr's Lash | from: npc:12236 Lord Vyletongue, level 47 elite, Maraudon - 28% chance" };
        expect(beside(gear, 34, "Go for [[item:2493]] from [[npc:10369]] in Sen'jin Village first.") == "R1 R2"
            && beside(gear, 34, "[[item:17752]] from [[npc:12236]] in [[dungeon:26]] comes next.") == "R1 R2",
            "where a linked person stands, as its entry says it, is no reason to keep a sentence");
        expect(beside(gear, 34, "Your gear is fine for level 34 except the two-hand.") == "R1 R2",
            "the asker's level, which the verdict was worked out for, is nothing new");
        expect(beside({ "where is trayexir", "[[npc:10369]] stands in [[loc:14:56.5:73.1:Sen'jin Village]].", "Verdict",
                "He repairs.", "- repairs" }, 34, "[[npc:10369]] is at 56.5, 73.1.") == "R1 R2",
            "a place's own coordinates are no reason to keep a sentence");
        expect(beside({ "what glyphs should a warrior take", "This list is for a level 36 Warrior.", "Verdict",
                "[[item:43432]] and [[item:45797]] are crafted.", "- glyphs" }, 20,
                "For a level 36 Warrior the top ones are Whirlwind and Shield Wall.") == "R1 R2",
            "a short name of a linked thing is that thing in a sentence that states a fact of the rows");
        expect(beside({ "what reputations am i close to leveling", "Ogri'la is the closest: 1350 points to Honored.",
                "Verdict", "The Sunreavers: 1422 to Honored.", "- The Sunreavers" }, 27,
                "The closest are Ogri'la and The Sunreavers, both about 1400 points from Honored.") == "R1 R2",
            "a number that only rounds one of the rows is that number");
        expect(beside({ "who gives the quest", "[[npc:25809]] gives [[quest:11892]].", "Verdict",
                "[[quest:11892]] is level 72, elite.", "- quest:11892 The Assassination" }, 10,
                "It is a level 72 elite quest, far above your level 10.") == "R1 R2"
            && beside({ "can i afford it", "You have [[money:7500000]].", "Verdict", "It costs 750g.", "- price" }, 10,
                "You have 750g.") == "R1 R2",
            "a level of the rows set against the asker's own is nothing new, nor is money written as its coins");

        expect(beside({ "should i learn mining", "Engineering gives the most: 96 of its 304 recipes.",
                "Verdict (worked out by the server): Engineering gives the most", "Cooking: 51 of its 169 recipes.",
                "- Cooking: 169 recipes" }, 11,
                "Mining is a gathering profession; it feeds Blacksmithing and Engineering.") == "R1 R2 S",
            "with the entries at hand a sentence about a profession no row names still stays");
        expect(beside({ "can a horde player go into the exodar", "This is the way for a Horde character.",
                "Verdict (worked out by the server): the way for a Horde character, from Thunder Bluff", "Go on foot.",
                "- on foot" }, 11, "Yes, it is open to both sides and lies on Azuremyst Isle.") == "R1 R2 S",
            "with the entries at hand a sentence that names a zone none of them names still stays");
        expect(beside({ "where do i get the set redemption plate", "The closest set is Redemption Armor.",
                "Verdict (worked out by the server): the closest name is Redemption Armor",
                "Redemption Plate has 5 pieces up to level 80.", "- Redemption Plate (5 pieces, up to level 80)" }, 7,
                "The set you mean is Redemption Plate, a level 80 paladin set.") == "R1 R2 S",
            "with the entries at hand a sentence that names a class none of them names still stays");
        expect(beside({ "can i afford reins of the ice mammoth", "[[item:44080]] is not listed.",
                "Verdict (worked out by the server): item:44080 Reins of the Ice Mammoth is not listed",
                "[[npc:15683]] is an auctioneer.", "npc:15683 Auctioneer Naxxremis, Undercity" }, 7,
                "The Ice Mammoth is a bind-on-pickup mount; you buy it from a vendor.") == "R1 R2 S",
            "a part of a linked thing's name is another thing, also where the question holds the whole name");
        expect(beside({ "where does a monk train", "[[npc:3963]] is the nearest hunter trainer.",
                "Verdict (worked out by the server): the nearest is npc:3963 Danlaar Nightstride",
                "[[npc:5501]] is another.", "- npc:5501 Kaerbrus" }, 39,
                "Monks don't exist in Wrath of the Lich King; the nearest is [[npc:3963]].") == "R1 R2 S",
            "with the entries at hand a sentence that names an expansion still stays");

        expect(beside({ "what quests can i pick up", "None of the 62 quests can be taken now, the first at level 29.",
                "Verdict (worked out by the server): 40 need a higher level (at least 29), 22 are for the other side",
                "[[quest:1387]] needs level 30.", "- quest:1387 Centaur Bounty (level 31)" }, 11,
                "The earliest needs level 29, and 22 are Horde-only.") == "R1 R2 S",
            "what a verdict counted and its row does not say stays");
        expect(beside({ "how much is it", "You cannot use [[item:44110]].", "Verdict", "[[item:44110]] costs 30 gold.",
                "- item:44110 Sharkjaw Cap, sold by npc:31910 Geen" }, 73,
                "It costs 30 gold from Geen.") == "R1 R2 S",
            "a person only the entry names is something new");
        expect(beside({ "can i mine it", "Your skill is 290.", "Verdict", "It needs 275.", "- ore" }, 60,
                "The next one asks for 300.") == "R1 R2 S",
            "a skill near one of the rows is another number, not that one rounded");
        expect(beside(gear, 34, "[[item:17752]] drops from [[npc:12236]] 28% of the time.") == "R1 R2 S",
            "a chance only the entry gives is something new");
        expect(beside({ "how do i get there", "It is a part of Felwood.", "Verdict", "Go on foot.", "- on foot" }, 26,
                "It lies in Felwood, well above your level 26.") == "R1 R2 S",
            "the asker's level alone is set against a level the rows do not say");

        // The opening sentence, above rows without a verdict.
        auto const above = [&known](std::vector<std::string> const& entries, std::string const& sentence,
            std::size_t shown = 0, bool usable = true)
        {
            RowBook book;
            book.BeginLookup("explain", "{}");
            std::string result;
            std::string codes;
            for (std::size_t i = 0; i < entries.size(); ++i)
            {
                result += Entry(book, "- entry", entries[i]);
                if (!shown || i < shown)
                    codes += "R" + std::to_string(i + 1) + "\n";
            }

            ComposeHooks asked = known;
            asked.Results = book.EndLookup(book.AdoptMarkers(result), usable);
            asked.Question = "where is the weapon master trayexir for a level 21";
            asked.Level = 73;
            return Brief(ComposeAnswer(codes + "\n" + sentence + "\n", book, {}, asked));
        };
        std::string const trainer = "[[npc:10369]], Weapon Master, is an NPC in [[loc:14:40.9:62.7:Sen'jin Village]].";
        std::string const said = "The weapon master is [[npc:10369]], in Sen'jin Village at 40.9, 62.7.";
        std::string const other = "[[npc:31910]], Bag Vendor, is an NPC in [[loc:3711:27.1:59.9]].";
        expect(above({ trainer }, said) == "R1" && above({ trainer, other }, said, 1, false) == "R1"
            && above({ "[[npc:10369]] needs Mining 270; most are in [[loc:14:40.9:62.7:Sen'jin Village]]." },
                "[[npc:10369]] needs Mining 270 and grows most in Sen'jin Village.") == "R1",
            "the only row opens the answer when it holds all the sentence says, also the one meant of closest names");
        expect(above({ trainer, other }, said, 1) == "S R1",
            "above the one row shown of a list of different things the sentence says which it is");
        expect(above({ "[[npc:10369]] is level 27, in [[loc:14:40.9:62.7:Sen'jin Village]]." },
                "[[npc:10369]] is level 27, far below your level 73.") == "S R1"
            && above({ "[[npc:10369]] takes levels 51-80." }, "[[npc:10369]] takes levels 51-80, not level 21.")
                == "S R1",
            "the asker's level or a number of the question, set against one of the only row's, stays");
        expect(above({ trainer }, "[[npc:10369]] is a poor choice, in Sen'jin Village.") == "S R1"
            && above({ trainer }, "[[npc:10369]] in Sen'jin Village has nothing for you yet.") == "S R1",
            "an opening sentence that says of the only row's thing what the row does not stays");
        expect(above({ trainer }, "[[npc:10369]] is in Sen'jin Village; he teaches Mining.") == "S R1"
            && above({ trainer }, "[[npc:10369]] is in Sen'jin Village; none of it is within your reach.") == "S R1"
            && above({ trainer }, "Yes, there is one.") == "S R1",
            "an opening sentence with a new fact, or with a part that states none, stays");
        expect(above({ "[[item:1]] is dropped by [[npc:10369]], 6%.", "[[item:1]] is dropped by [[npc:31910]], 4%." },
                "[[npc:10369]] has the best chance for [[item:1]] at 6%.") == "S R1 R2"
            && above({ "[[item:1]] is made into [[item:2]] (29%), [[item:3]] (3%), [[item:4]] (3%)." },
                "[[item:1]] gives [[item:3]] and [[item:4]] at 3% each.") == "S R1",
            "an opening sentence that picks from several rows, or from the things one row names, stays");
        expect(above({ "[[npc:10369]]  [[dim:level 27]]" }, "[[npc:10369]] is level 27.") == "S R1"
            && above({ "[[item:45797]]: [[warn:needs Engineering 270]]." }, "[[item:45797]] needs Engineering 270.")
                == "S R1" && above({ "Felwood: Neutral 0/3000." }, "You are Neutral 0/3000 with Felwood.") == "S R1",
            "above a row that does not read as a sentence the model's one stays");
    }

    // A list of different things says what it leaves out from two shown entries on; facts about one thing do not.
    {
        auto const list = [&brief](std::string const& second, std::string_view text)
        {
            RowBook book;
            book.BeginLookup("find gathering", "{}");
            book.BeginList({});
            book.Add("[[object:1]] needs Herbalism 1.");
            book.Add(second);
            book.Add("[[object:3]] needs Herbalism 15.");
            book.Add("[[object:4]] needs Herbalism 50.");
            book.EndLookup({}, true);
            return brief(text, book);
        };

        expect(list("[[object:2]] needs Herbalism 1.", "R1\nR2\n") == "R1 R2 (2)"
            && list("[[object:2]] needs Herbalism 1.", "R1\nR2\nR3\n") == "R1 R2 R3 R4"
            && list("[[object:2]] needs Herbalism 1.", "R1\n") == "R1"
            && list("[[object:1]] is a herb.", "R1\nR2\n") == "R1 R2",
            "two of four different things are counted and the last one of them is shown; a single pick and facts about "
            "one thing are not");

    }

    // From the model's text of every round to the shown text.
    {
        RowBook book;
        book.BeginLookup("nearby", "{}");
        std::string result = Entry(book, "- npc:1", "[[npc:1]]  [[dim:repairs]]");
        result += Entry(book, "- npc:2", "[[npc:2]]  [[dim:sells arrows]]");
        book.EndLookup(book.AdoptMarkers(result), true);

        LeadTrimmer before;
        std::string text(RoundMark);
        text += "Two vendors sell it.\nR1\nR2\n";
        ShownAnswer const kept = ComposeShown(text, book, hooks, before);
        expect(kept.Shown == "Two vendors sell it.\n[[npc:1]]  [[dim:repairs]]\n[[npc:2]]  [[dim:sells arrows]]"
            && before.Dropped().empty() && kept.Listed == std::vector<std::size_t>({ 1, 2 }),
            "a sentence written before the list is the model's sentence when none follows the list");

        LeadTrimmer behind;
        text = std::string(RoundMark) + "Let me list them.\nR1\nR2\nBoth are close.\n";
        ShownAnswer const dropped = ComposeShown(text, book, hooks, behind);
        expect(dropped.Shown == "Both are close.\n[[npc:1]]  [[dim:repairs]]\n[[npc:2]]  [[dim:sells arrows]]"
            && behind.Dropped().size() == 1,
            "with a sentence behind the list, what stands before the list is dropped as before");

        LeadTrimmer rounds;
        text = std::string(RoundMark) + "I will look for vendors.\n" + std::string(RoundMark) + "R2\n";
        ShownAnswer const second = ComposeShown(text, book, hooks, rounds);
        expect(second.Shown == "[[npc:2]]  [[dim:sells arrows]]" && rounds.Dropped().size() == 1,
            "what a round wrote before it went on to lookups is not the model's sentence");
    }

    // An answer that goes out while it is written (RowStream).
    {
        // What a player has after the lookups of one round and the model's text, which arrives letter by letter: the
        // lines as Brief writes them. Every step adds to what was sent before it, so the parts are the whole answer.
        bool parts = true;
        auto const stream = [&parts](std::string const& text, RowBook const& book, StreamHooks const& with,
            RowStream& answer, std::size_t before)
        {
            std::string sent = answer.Open(book, before, with);
            std::string waiting;
            for (char const letter : text)
            {
                waiting += letter;
                sent += answer.Next(waiting, false, book, with);
            }

            sent += answer.Next(waiting, true, book, with);
            std::string lines;
            ComposedAnswer all;
            for (AnswerLine const& line : answer.Lines())
            {
                lines += (lines.empty() ? "" : "\n") + line.Text;
                all.Lines.push_back(line);
            }

            // A blank line between two paragraphs of the model's is part of no line.
            if (std::size_t const blank = sent.find("\n\n"); blank != std::string::npos)
                sent.erase(blank, 1);

            parts = parts && sent == lines && waiting.empty();
            return Brief(all);
        };
        auto const streamed = [&stream](std::string const& text, RowBook const& book, std::size_t before = 0)
        {
            RowStream answer;
            return stream(text, book, {}, answer, before);
        };
        auto const early = [](RowBook const& book, std::size_t before = 0)
        {
            RowStream answer;
            answer.Open(book, before, {});
            return answer.Shown();
        };
        using Handles = std::vector<std::size_t>;
        std::string const verdict = "Verdict (worked out by the server): ";

        RowBook vendors;
        vendors.BeginLookup("nearby", "{}");
        std::string result = Entry(vendors, verdict + "the nearest.", "[[npc:1]] is the nearest of 7 vendors.");
        for (int i = 2; i <= 5; ++i)
            result += Entry(vendors, "- vendor", "[[npc:" + std::to_string(i) + "]] sells arrows.");

        vendors.NoteCut({ 2, 3, 4, 5 }, 3);
        vendors.EndLookup(vendors.AdoptMarkers(result), true);
        RowStream told;
        std::string const none = told.Told(vendors);
        std::string const first = told.Open(vendors, 0, {});
        expect(first == "[[npc:1]] is the nearest of 7 vendors." && told.Shown() == Handles{ 1 }
            && none.rfind("The player sees no entry yet", 0) == 0
            && told.Told(vendors).rfind("The player already sees R1. ", 0) == 0,
            "the verdict of the only lookup goes out before the model writes, and the model is told so");
        expect(streamed("R2\nR3\nR4\nThe first is best.", vendors) == "R1 R2 R3 R4 (4)"
            && streamed("Go to the first.\nR1\nR3\n", vendors) == "R1 R3 (6)" && streamed("done", vendors) == "R1",
            "with a row sent only codes are read, and the count stands under the list");

        // What opens an answer is what no later lookup changes and no other lookup answers beside.
        RowBook missed;
        missed.BeginLookup("explain item", "{}");
        result = Entry(missed, verdict + "closest.", "Closest name: [[item:1]].");
        result += Entry(missed, "- a", "[[item:1]] is a sword.");
        missed.EndLookup(missed.AdoptMarkers(result), false);
        RowBook beside;
        for (int i = 0; i < 2; ++i)
        {
            beside.BeginLookup(i ? "find quests" : "explain zone", "{}");
            std::string const id = std::to_string(i + 1);
            result = Entry(beside, verdict + "it fits.", "[[quest:" + id + "]] fits your level.");
            result += Entry(beside, "- a", "[[npc:" + id + "]] stands there.");
            beside.EndLookup(beside.AdoptMarkers(result), true);
        }

        RowBook offer = beside;
        offer.BeginLookup("find quests", "{}");
        offer.NoteOffer();
        offer.EndLookup(offer.AdoptMarkers(Entry(offer, verdict + "to pick up.", "You can pick up [[quest:9]].")),
            true);
        // Two things of one name, to look one of them up: what the next lookup finds is the answer.
        RowBook named;
        named.BeginLookup("explain any", "{}");
        result = Entry(named, verdict + "two things.", "Malas is the name of 2 different things.");
        result += Entry(named, "- a", "[[quest:1]] is a quest.");
        result += Entry(named, "- b", "[[npc:1]] is an NPC.");
        named.NoteOffer(true);
        named.EndLookup(named.AdoptMarkers(result), true);
        expect(early(named).empty() && streamed("R3\n", named) == "R1 R3",
            "a lookup that only offers names opens nothing early, and its verdict comes with an entry of it");
        named.BeginLookup("explain quest", "{}");
        named.EndLookup(named.AdoptMarkers(Entry(named, verdict + "it fits.", "[[quest:1]] fits your level.")), true);
        expect(early(named, 1) == Handles{ 4 }, "the lookup of one of the names offered opens the answer");
        RowBook refused;
        refused.BeginLookup("explain item", "{}");
        result = Entry(refused, verdict + "it is good.", "[[item:1]] is a good sword.");
        refused.Add("You [[bad:cannot use]] [[item:1]].", RowKind::No);
        result += Entry(refused, "- a", "[[item:1]] is sold by [[npc:1]].");
        refused.EndLookup(refused.AdoptMarkers(result), true);
        RowBook below;
        below.BeginLookup("explain zone", "{}");
        result = Entry(below, "- z", "[[loc:33:27.0:77.3:Booty Bay]] is a harbour.");
        result += Entry(below, verdict + "too low.", "Level 23 is 8 below its range.");
        below.EndLookup(below.AdoptMarkers(result), true);
        expect(early(missed).empty() && early(beside).empty() && early(beside, 1) == Handles{ 3 }
            && early(offer, 1) == Handles{ 3 } && early(refused) == Handles{ 2 } && early(below).empty(),
            "no row goes out early of a lookup that missed, of two that answer side by side, or from under an entry");
        expect(streamed("R1\n", below) == "R1 R2" && streamed("R4\nR2\n", beside) == "R3 R4 R1 R2",
            "a verdict goes in front of the rows it stands over, or keeps its place under them");

        // Two guesses at a name in one round, of which one missed; the same pair in two rounds.
        RowBook guesses;
        for (bool const hit : { false, true })
        {
            guesses.BeginLookup("explain npc", "{}");
            std::string const id = hit ? "2" : "1";
            result = Entry(guesses, verdict + "it is there.", "[[npc:" + id + "]] stands in Town " + id + ".");
            guesses.EndLookup(guesses.AdoptMarkers(result + Entry(guesses, "- a", "[[npc:" + id + "]] sells.")), hit);
        }

        expect(early(guesses).empty() && early(guesses, 1) == Handles{ 3 } && streamed("R4\n", guesses) == "R3 R4",
            "beside a call of its kind that missed a lookup opens nothing until the model takes it");

        // A conclusion the rows before have said stays away, and the next one of its lookup opens in its place.
        RowBook part;
        RowStream twice;
        for (bool const route : { false, true })
        {
            if (route)
                twice.Open(part, 0, {});

            part.BeginLookup(route ? "route" : "explain zone", "{}");
            result = Entry(part, verdict + "a part.", route ? "The Vale is a part of Tirisfal."
                                                            : "The Vale is a part of Tirisfal, for levels 1-11.");
            part.AddFacts(part.Size(), { "where it lies" });
            if (!route)
                part.AddFacts(part.Size(), { "its levels" });
            else
                result += Entry(part, verdict + "two steps.", "The way takes 2 steps.");

            result += Entry(part, "- a", route ? "First take the ship." : "Nobody stands there.");
            part.EndLookup(part.AdoptMarkers(result), true);
        }

        twice.Open(part, 1, {});
        std::string codes = "R2\nR5\n";
        twice.Next(codes, true, part, {});
        expect(twice.Shown() == Handles({ 1, 4, 5, 2 }),
            "where a place lies is said once, and a row of the lookup before stands behind the way");

        // The same with a place the question put in another zone: each of the two lookups says no to that.
        RowBook wrong;
        RowStream once;
        for (bool const route : { false, true })
        {
            if (route)
                once.Open(wrong, 0, {});

            wrong.BeginLookup(route ? "route" : "explain zone", "{}");
            result = "- no" + wrong.Add(route ? "Tuurem is in Terokkar, not in Dun Morogh."
                : "Tuurem is in Terokkar, for levels 62-65, not in Dun Morogh.", RowKind::No, LeadPlace::Among) + "\n";
            wrong.AddFacts(wrong.Size(), { "where it lies, not there" });
            if (!route)
                wrong.AddFacts(wrong.Size(), { "its levels" });
            else
                result += Entry(wrong, verdict + "two steps.", "The way takes 2 steps.")
                    + Entry(wrong, "- a", "First take the ship.");

            wrong.EndLookup(wrong.AdoptMarkers(result), true);
        }

        once.Open(wrong, 1, {});
        expect(once.Shown() == Handles({ 1, 3 }), "a no the rows before have said leaves the opening to the next row");

        // The quests to pick up beside the zone to go to: the zones first, whichever the model wrote first.
        RowBook zones;
        for (bool const offers : { true, false })
        {
            zones.BeginLookup(offers ? "find quests" : "explain zone", "{}");
            result = Entry(zones, verdict + "so it is.", offers ? "You can pick up 9 quests." : "Go to Redridge.");
            for (int i = 1; i <= 2; ++i)
                result += Entry(zones, "- a", (offers ? "[[quest:" : "[[npc:") + std::to_string(i) + "]] is one.");

            if (offers)
                zones.NoteOffer();

            zones.EndLookup(zones.AdoptMarkers(result), true);
        }

        expect(early(zones) == Handles{ 4 } && streamed("R1\nR2\nR3\nR5\nR6\n", zones) == "R4 R5 R6 R1 R2 R3"
            && streamed("R5\nR2\nR6\n", zones) == "R4 R5 R1 R2 R6" && streamed("R2\n", zones) == "R4 R1 R2",
            "the entries of the lookup that opened the answer stand under its row, those of another one behind them");

        // Nine codes of another lookup, and the model still writing: they go out, none waits for the end of its text.
        RowBook beyond;
        for (bool const offers : { true, false })
        {
            beyond.BeginLookup(offers ? "find quests" : "explain zone", "{}");
            result = Entry(beyond, verdict + "so it is.", offers ? "You can pick up 9 quests." : "Go to Redridge.");
            for (int i = 1; i <= (offers ? 9 : 1); ++i)
                result += Entry(beyond, "- a", (offers ? "[[quest:" : "[[npc:") + std::to_string(i) + "]] is one.");

            if (offers)
                beyond.NoteOffer();

            beyond.EndLookup(beyond.AdoptMarkers(result), true);
        }

        RowStream writing;
        writing.Open(beyond, 0, {});
        codes = "R2\nR3\nR4\nR5\nR6\nR7\nR8\nR9\n";
        writing.Next(codes, false, beyond, {});
        bool const held = writing.Shown() == Handles{ 11 };
        codes = "R10\n";
        writing.Next(codes, false, beyond, {});
        expect(held && writing.Shown().size() > 2, "rows of another lookup wait for a list's worth of codes at most");

        // The herbs of a zone and its ore, asked side by side: each opens, the entries follow; not those of two zones.
        auto const halves = [&](std::string const& other)
        {
            RowBook book;
            for (int i = 0; i < 2; ++i)
            {
                book.BeginLookup("find gathering", "{}");
                book.NotePart(i ? other : "gathering 14");
                std::string const id = std::to_string(i + 1);
                std::string text = Entry(book, verdict + "it has.", "Durotar has " + id + " kinds of node.");
                text += Entry(book, "- a", "[[object:" + id + "]] needs skill 1.");
                book.EndLookup(book.AdoptMarkers(text), true);
            }

            return book;
        };
        expect(early(halves("gathering 14")) == Handles{ 1, 3 } && early(halves("gathering 17")).empty()
            && streamed("R2\nR4\n", halves("gathering 14")) == "R1 R3 R2 R4",
            "two parts of one whole each open the answer, two wholes leave the opening to the model");

        // Two items in one lookup, the second one not for the asker: which can be used is for the model to open with.
        auto const twoItems = [&](bool several)
        {
            RowBook book;
            book.BeginLookup("explain item", "{}");
            if (several)
                book.NoteSeveral();

            std::string text = "=== A ===\n" + Entry(book, verdict + "it is so.", "[[item:1]] is a cloak.")
                + Entry(book, "- a", "[[item:1]] can be used by every class.") + "=== B ===\n"
                + "Verdict (worked out by the server): (this says no; the server shows it first) not for it."
                + book.Add("You cannot use [[item:2]].", RowKind::No) + "\n"
                + Entry(book, "- b", "[[item:2]] can be used by Rogue.");
            book.EndLookup(book.AdoptMarkers(text), true);
            RowBook loaded;
            loaded.Load(book.All());
            loaded.LoadMeta(book.Meta());
            return loaded;
        };
        expect(early(twoItems(true)).empty() && !early(twoItems(false)).empty(),
            "no row of a lookup that answers for several things opens the answer");

        // "Where do I go for the Lunar Festival", which does not run now, with the zone it is held in looked up too,
        // and with its items beside its quests: that it is off opens the answer, and is said once.
        auto const festival = [&](bool zone, bool off)
        {
            RowBook book;
            for (int i = 0; i < 2; ++i)
            {
                bool const place = zone && i;
                book.BeginLookup(place ? "explain zone" : i ? "find quests" : "find items", "{}");
                book.NoteAbout(place ? "area 493" : "holiday 7", place ? 0 : std::uint8_t(i));
                std::string text = Entry(book, verdict + "so it is.", place ? "Moonglade is for levels 37-48."
                    : i ? "It is not running now; it lasts 21 days." : "It is not running now.");
                if (!place)
                {
                    book.AddFacts(book.Size(), { "holiday 7 is not running" });
                    if (off)
                        book.NoteNotNow();

                    text += Entry(book, verdict + "a vendor.", "Its vendor " + std::to_string(i) + " stands there.")
                        + Entry(book, "- a", "[[quest:" + std::to_string(i + 1) + "]] is one.");
                }

                book.EndLookup(book.AdoptMarkers(text), true);
            }

            RowBook loaded;
            loaded.Load(book.All());
            loaded.LoadMeta(book.Meta());
            return loaded;
        };
        expect(early(festival(true, true)) == Handles{ 1 } && early(festival(true, false)) == Handles{ 4 }
            && early(festival(false, true)) == Handles{ 4 }
            && streamed("R1\nR2\nR6\n", festival(false, true)).find("R1") == std::string::npos,
            "what is not on now opens the answer whatever stands beside it, and is said once");

        // "Can I wear it": the classes that can, and that the asker cannot, both alone in their lookup.
        RowBook wear;
        wear.BeginLookup("explain item", "{}");
        std::string worn = Entry(wear, verdict + "by class.", "[[item:1]] can be used by Warrior.");
        worn += "Verdict (worked out by the server): (this says no; the server shows it first) not for it."
            + wear.Add("You cannot use [[item:1]].", RowKind::No) + "\n";
        wear.EndLookup(wear.AdoptMarkers(worn), true);
        expect(early(wear) == Handles{ 2, 1 }, "a no goes before a verdict that stands alone beside it");

        // Where a thing is sold and what it is, asked side by side: the first opens, in whichever order they came.
        auto const sides = [&](std::string const& other, std::uint8_t first, std::uint8_t second)
        {
            RowBook book;
            for (int i = 0; i < 2; ++i)
            {
                book.BeginLookup(i ? "nearby" : "explain item", "{}");
                book.NoteAbout(i ? other : "item 1", i ? second : first);
                std::string text = Entry(book, verdict + "it is so.", "Verdict " + std::to_string(i + 1) + ".");
                text += Entry(book, "- a", "[[npc:" + std::to_string(i + 1) + "]] has it.");
                book.EndLookup(book.AdoptMarkers(text), true);
            }

            RowBook loaded;
            loaded.Load(book.All());
            loaded.LoadMeta(book.Meta());
            return loaded;
        };
        expect(early(sides("item 1", 0, 2)) == Handles{ 3 } && early(sides("item 1", 3, 2)) == Handles{ 1 }
            && early(sides("item 1", 0, 0)).empty() && early(sides("item 2", 0, 2)).empty(),
            "of two lookups about one thing the one that tells how to come by it opens, else the model's words");

        // Two that answer side by side: what both conclude opens; of two conclusions the model writes the code of one.
        auto const twoLists = [&](std::string const& second, bool no = false)
        {
            RowBook book;
            for (int i = 0; i < 2; ++i)
            {
                book.BeginLookup(i && !no ? "nearby" : "find recipes", i ? R"({"skill":325})" : "{}");
                std::string text = i || !no ? std::string()
                    : "- no" + book.Add("You have not learned it.", RowKind::No) + "\n";
                text += Entry(book, verdict + "it is so.", i ? second : "3 recipes still give points.");
                for (int entry = 1; entry <= 2; ++entry)
                    text += Entry(book, "- a", "[[item:" + std::to_string(entry) + "]] gives " + (i ? "one." : "two."));

                book.EndLookup(book.AdoptMarkers(text), true);
            }

            return book;
        };
        RowBook const agree = twoLists("3 recipes still give points.");
        expect(early(agree) == Handles{ 1 } && streamed("Three do.\nR4\nR5\nR6\n", agree) == "R1 R5 R6"
            && early(twoLists("")).empty() && early(twoLists("3 recipes still give points.", true)) == Handles{ 5 },
            "what two lookups side by side both conclude opens the answer, once");
        RowBook const differ = twoLists("The trainer is [[npc:1]].");
        RowStream choice;
        bool const nothing = choice.Open(differ, 0, {}).empty();
        expect(nothing && choice.Told(differ).find(" R1, R4. ") != std::string::npos
            && streamed("R4\nR5\n", differ) == "R4 R5" && streamed("Neither.\nR2\n", differ) == "S R1 R2",
            "of two different conclusions the model is asked for the code of one, and its words are still shown");
        // A second conclusion of the lookup that opened, whose row told of the first entry: the list is still to come.
        RowBook second;
        second.BeginLookup("nearby", "{}");
        std::string kinds = Entry(second, verdict + "the nearest.", "[[npc:1]] is the nearest of 7.");
        second.AddFacts(second.Size(), { "npc 1" });
        kinds += "- no" + second.Add("You are in no group.", RowKind::No, LeadPlace::Among) + "\n";
        for (int i = 1; i <= 4; ++i)
        {
            kinds += Entry(second, "- a", "[[npc:" + std::to_string(i) + "]] is one.");
            if (i == 1)
                second.AddFacts(second.Size(), { "npc 1" });
        }

        second.NoteCut({ 3, 4, 5, 6 }, 3);
        second.EndLookup(second.AdoptMarkers(kinds), true);
        RowStream group;
        std::string written = "R1\nR2\nR4\nR5\n";
        group.Next(written, true, second, {});
        expect(group.Shown() == Handles({ 1, 2, 4, 5 }),
            "another conclusion under the opening row does not close the list whose first entry that row told");
        RowStream knows;
        expect(knows.Open(vendors, 0, {}, true).empty() && knows.Shown().empty()
            && knows.Told(vendors).find(" R1. ") != std::string::npos,
            "a model that answers from what it knows is shown the conclusion, and no row goes out before it writes");

        // An empty log that opens with what there is to pick up, and that list itself: said once, in either order.
        for (bool const logFirst : { true, false })
        {
            std::string const offered = "You can pick up 4 quests. The nearest: [[quest:1]] comes from [[npc:1]].";
            RowBook book;
            for (bool const log : { logFirst, !logFirst })
            {
                book.BeginLookup("find quests", log ? R"({"in_log":true})" : "{}");
                std::string text = verdict + "it is so." + book.Add((log ? "[[bad:Your quest log is empty]]. " : "")
                    + offered, RowKind::Verdict) + "\n";
                book.AddFacts(book.Size(), { "how many", "quest 1" });
                if (log)
                    book.AddFacts(book.Size(), { "empty log" });

                for (int i = 1; !log && i <= 4; ++i)
                {
                    std::string const id = std::to_string(i);
                    text += Entry(book, "- a", "[[quest:" + id + "]] comes from [[npc:" + id + "]].");
                    if (i == 1)
                        book.AddFacts(book.Size(), { "quest 1" });
                }

                if (!log)
                    book.NoteOffer();

                book.EndLookup(text, true);
            }

            expect(logFirst ? early(book) == Handles{ 1 } && streamed("R3\nR4\n", book) == "R1 R4 (2)"
                            : early(book) == Handles{ 6 } && streamed("R2\nR3\n", book) == "R6 R3 (2)",
                "an empty log and the quests to pick up open with one row, and the quest it names is not listed again");
        }

        // The log looked at a round after the list opened the answer: that it is empty is still to be said.
        {
            RowBook book;
            RowStream answer;
            for (bool const log : { false, true })
            {
                std::size_t const before = book.Lookups().size();
                book.BeginLookup("find quests", log ? R"({"in_log":true})" : "{}");
                std::string const row = std::string(log ? "[[bad:Your quest log is empty]]. " : "")
                    + "You can pick up 4 quests.";
                std::string const text = verdict + "it is so." + book.Add(row, RowKind::Verdict) + "\n";
                book.AddFacts(book.Size(), { "how many" });
                if (log)
                    book.AddFacts(book.Size(), { "empty log" });
                else
                    book.NoteOffer();

                book.EndLookup(text, true);
                answer.Open(book, before, {});
            }

            expect(answer.Shown() == Handles{ 1, 2 }, "an empty log is said also after the quests to pick up");
        }

        // The quests in the log and those to pick up: the log's own first, also those the model passed over, with room
        // for three of the others.
        for (std::size_t const quests : { std::size_t(4), std::size_t(8) })
        {
            RowBook book;
            for (bool const log : { true, false })
            {
                book.BeginLookup("find quests", log ? R"({"in_log":true})" : "{}");
                std::string text = Entry(book, verdict + "it is so.", log ? "None is ready." : "You can pick up 6.");
                std::vector<std::size_t> entries;
                for (std::size_t i = 1; i <= (log ? quests : 6); ++i)
                {
                    text += Entry(book, "- a", "[[quest:" + std::to_string(log ? i : 10 + i) + "]] is one.");
                    entries.push_back(book.Size());
                }

                book.NoteCut(entries, 0);
                if (!log)
                    book.NoteOffer();

                book.EndLookup(book.AdoptMarkers(text), true);
            }

            expect(quests == 4 ? streamed("R2\nR7\nR8\nR9\nR10\nR11\n", book) == "R1 R2 R3 R4 R5 R6 R7 R8 R9 R10 (2)"
                        && streamed("R2\n", book) == "R1 R2 (3)"
                    : streamed("R2\nR11\nR12\nR13\nR14\n", book) == "R1 R2 R3 R4 R5 R6 (3) R10 R11 R12 R13 (3)"
                        && streamed("R11\n", book) == "R1 R2 R3 R4 R5 R6 (3) R10 R11 (5)",
                "the quests in the log go in front of those to pick up, with room for three of these");
        }

        // One of a long list beside other rows: the rest is said, unless the words name that one.
        {
            RowBook picked;
            for (int i = 0; i < 2; ++i)
            {
                picked.BeginLookup(i ? "find quests" : "find creatures", "{}");
                picked.BeginList({});
                for (int j = 1; j <= 5; ++j)
                    picked.Add((i ? "[[quest:" : "[[npc:") + std::to_string(j) + "]] is one.");

                picked.EndLookup({}, true);
            }

            expect(streamed("R1\nR2\nR6\n", picked) == "R1 R2 (3) R6 (4)" && streamed("R6\n", picked) == "R6"
                && streamed("R6\nR1\nR2\n", picked) == "R6 (4) R1 R2 (3)"
                && streamed("Take [[quest:1]].\nR1\nR2\nR6\n", picked) == "S R1 R2 (3) R6"
                && Brief(ComposeAnswer("R1\nR2\nR6\n", picked, {}, ComposeHooks())) == "R1 R2 (3) R6 (4)",
                "one entry of a long list beside other rows gets its count, the thing the words name does not");
        }

        // The entry an opening row picked and told in full stays away under it, and is no entry left out.
        {
            RowBook picked;
            picked.BeginLookup("explain dungeon", "{}");
            std::string text = verdict + "the best fit." + picked.Add("[[dungeon:1]] fits best: level 10-12, in Town.",
                RowKind::Verdict) + "\n";
            picked.AddFacts(picked.Size(), { "1 levels", "1 entrance" });
            for (int i = 1; i <= 4; ++i)
            {
                std::string const id = std::to_string(i);
                text += Entry(picked, "- dungeon " + id, "[[dungeon:" + id + "]] is a dungeon of level 10-12.");
                picked.AddFacts(picked.Size(), { id + " levels", id + " entrance" });
            }

            picked.EndLookup(text, true);
            RowBook loaded;
            loaded.Load(picked.All());
            loaded.LoadMeta(picked.Meta());
            for (RowBook const* const book : { &std::as_const(picked), &std::as_const(loaded) })
                expect(streamed("R2\nR3\nR4\nR5\n", *book) == "R1 R3 R4 R5"
                    && streamed("R3\nR4\n", *book) == "R1 R3 R4 R5" && streamed("R2\n", *book) == "R1"
                    && Brief(ComposeAnswer("R2\nR3\nR4\n", *book, {}, ComposeHooks())) == "R1 R3 R4 R5",
                    "a row whose facts stand in the row that opens is not shown, and a single one left out is");
        }

        // The opening words: while they are written, and only in front of the first row.
        {
            StreamHooks with;
            std::string seen;
            with.Words = [&seen](std::string const& line, bool whole)
            {
                // Two letters stay back until the line is complete.
                std::string const now = line.substr(0, whole ? line.size() : line.size() - std::min<std::size_t>(2,
                    line.size()));
                std::string part = now.substr(std::min(seen.size(), now.size()));
                seen = whole ? std::string() : now;
                return part;
            };
            RowStream answer;
            std::string raw = "Two of th";
            std::string const start = answer.Next(raw, false, beside, with);
            raw += "em do.\nR2";
            std::string const line = answer.Next(raw, false, beside, with);
            raw += "\nNeither repairs.\nR4: far away\n";
            std::string const rest = answer.Next(raw, true, beside, with);
            expect(start == "Two of " && line == "them do." && rest == "\n[[quest:1]] fits your "
                "level.\n[[npc:1]] stands there.\n[[quest:2]] fits your level.\n[[npc:2]] stands there."
                && answer.Unshown() == std::vector<std::string>({ "Neither repairs.", "far away" }),
                "the opening words go out as they are written, words behind a row do not");
        }

        // The numbers of the lists: under each when the answer moves on, and nothing of a list behind its count.
        RowBook lists;
        lists.BeginLookup("find gathering", "{}");
        result = "Herbs:\n";
        for (int i = 1; i <= 6; ++i)
            result += Entry(lists, "- herb", "[[object:" + std::to_string(i) + "]] is a herb.");

        result += "Ore:\n";
        for (int i = 7; i <= 12; ++i)
            result += Entry(lists, "- ore", "[[object:" + std::to_string(i) + "]] is an ore.");

        lists.NoteCut({ 1, 2, 3, 4, 5, 6 }, 4);
        lists.NoteCut({ 7, 8, 9, 10, 11, 12 }, 2);
        lists.EndLookup(lists.AdoptMarkers(result), true);
        expect(streamed("R1\nR2\nR3\nR7\nR8\nR4\nR9\n", lists) == "R1 R2 R3 (7) R7 R8 R9 (5)",
            "each list is counted when the answer moves on, and an entry the count speaks of does not follow it");
        expect(streamed("R1\nR2\nR3\nR4\nR5\nR6\nR7\nR8\nR9\nR10\n", lists) == "R1 R2 R3 R4 R5 R6 (4) R7 R8 (6)"
            && streamed("R1, R2, R3 and R4\nR2\nR5-R6\nR7\n", lists) == "R1 R2 R3 R4 R5 R6 (4) R7 (7)",
            "the budget takes what is written past it, and the count says it");

        // The loot of each boss: even shares, and the bosses left out are named at the end.
        RowBook loot;
        loot.BeginLookup("explain loot", "{}");
        result.clear();
        std::string every;
        for (int boss = 0; boss < 10; ++boss)
        {
            result += "Boss " + std::to_string(boss) + ":\n";
            std::string const id = std::to_string(boss + 1);
            result += Entry(loot, verdict + std::string(HeadMark), "[[npc:" + id + "]] drops these.");
            Handles kept;
            for (int item = 0; item < 2; ++item)
            {
                result += Entry(loot, "- item", "[[item:" + id + std::to_string(item) + "]] is a drop.");
                kept.push_back(loot.Size());
                every += "R" + std::to_string(loot.Size()) + "\n";
            }

            loot.NoteCut(kept, 5);
        }

        loot.EndLookup(loot.AdoptMarkers(result), true);
        RowStream bosses;
        std::string const shown = stream(every, loot, {}, bosses, 0);
        expect(early(loot).empty() && shown.rfind("R1 R2 (6) R4 R5 (6", 0) == 0
            && bosses.Lines()[2].Text == "(of [[npc:1]]: 6 more not shown)"
            && bosses.Lines().back().Text == "(of [[npc:9]], [[npc:10]]: 14 more not shown)",
            "lists under heads of their own share the budget, and those left out are named in one line");
        expect(streamed("R1\n", loot) == "R1 R2 (6)" && streamed("R1\nR4\nR5\n", loot) == "R4 R5 (6)",
            "a head brings its first entry when nothing else is an entry, else it stays out without one");

        // Rows that say the same, and a list shown whole.
        RowBook same;
        same.BeginLookup("explain item", "{}");
        result = Entry(same, "- a", "[[npc:1]] sells [[item:1]].");
        result += Entry(same, "- b", "[[npc:1]] sells [[item:1]]. You have enough.");
        result += Entry(same, "- c", "You have enough.");
        result += Entry(same, "- d", "[[npc:2]] sells [[item:1]].");
        same.EndLookup(same.AdoptMarkers(result), true);
        RowStream fuller;
        expect(stream("R1\nR2\nR3\nR4\n", same, {}, fuller, 0) == "R1 R4"
            && fuller.Lines()[0].Text == "[[npc:1]] sells [[item:1]]. You have enough."
            && fuller.Told(same).rfind("The player already sees R1, R2, R4, and there", 0) == 0,
            "a row another one holds whole is not shown beside it, and the fuller of two goes out at once");

        RowBook way;
        way.BeginLookup("route", "{}");
        result = Entry(way, verdict + "two steps.", "The way takes 2 steps.");
        result += "The steps, " + std::string(WholeInOrder) + ":\n";
        result += Entry(way, "- a", "First take the ship.");
        result += Entry(way, "- b", "Then ride north.");
        way.EndLookup(way.AdoptMarkers(result), true);
        expect(early(way) == Handles{ 1 } && streamed("R3\n", way) == "R1 R2 R3" && streamed("R1\n", way) == "R1 R2 R3"
            && streamed("done\n", way) == "R1",
            "one code of a list shown whole, or the code of its verdict, brings all of it in order");

        // A quest log of which `ready` of ten can be handed in: those come with the verdict over the list.
        auto const quests = [&verdict](std::size_t ready)
        {
            RowBook log;
            log.BeginLookup("find quests", R"({"in_log":true})");
            std::string text = Entry(log, verdict + "some can be handed in.", "You can hand in some.")
                + "Ready to hand in:\n";
            for (std::size_t i = 0; i < 10; ++i)
                text += (i == ready ? "Still in progress:\n" : "")
                    + Entry(log, "- quest", "[[quest:" + std::to_string(i + 1) + "]] is one.");

            log.NoteReadFirst(ready);
            log.EndLookup(KeepTopRows(log.AdoptMarkers(text), 6, log), true);
            return log;
        };
        RowBook const log = quests(2);
        expect(brief("R3\nR4\nR5\n", log) == "R1 R2 R3 R4 R5 (6)" && brief("R1\n", log) == "R1 R2 R3"
            && brief("R6 is the nearest.\n", log) == "R1 R2 R3 S" && early(log) == Handles({ 1, 2, 3 })
            && streamed("R4\nR5\n", log) == "R1 R2 R3 R4 R5 (6)",
            "every quest to hand in is shown with the verdict that counts them, whichever the model wrote");
        RowBook const many = quests(7);
        expect(brief("R9\nR10\nR11\n", many) == "R1 R2 R3 R4 R5 R6 R7 R8 R9 R10 R11"
            && streamed("R9\nR10\nR11\n", many) == "R1 R2 R3 R4 R5 R6 R7 R8 R9 R10 R11",
            "seven of them are not cut and leave room for three of the others");

        RowBook spell;
        spell.BeginLookup("explain spell", "{}");
        spell.NoteSubject("[[spell:1]]");
        spell.EndLookup(Entry(spell, "- s", "[[spell:1]] is learned at level 20."), true);
        expect(streamed("It is a Priest spell.", spell) == "S R1" && streamed("[[spell:1]] is one.", spell) == "S R1"
            && streamed("One.\n\nTwo.", RowBook()) == "S own",
            "words alone bring the row of the one thing explained, whatever the words are");

        // Rows on one thing, one under the other: numbered anew as after a lookup, and read back from a record.
        RowBook thing;
        thing.BeginLookup("explain item", "{}");
        thing.Add("[[item:1]] set bonus: armor.");
        thing.Add("[[item:1]] requires level 70.");
        thing.Add("You cannot use [[item:1]].");
        thing.Add("[[npc:1]] sells [[item:1]].");
        thing.Add("[[item:1]] is cloth.");
        thing.AddOpening(1, { "[[item:1]]", 20, "Its set bonus" });
        thing.AddOpening(2, { "[[item:1]]", 10, "It" });
        thing.AddOpening(3, { "[[item:1]]", 0, {} });
        thing.AddOpening(4, { "[[npc:1]]", 0, {} });
        thing.AddOpening(5, { "[[item:1]]", 10, "It" });
        thing.Reorder(0, { 3, 2, 1, 4, 5 });
        thing.EndLookup({}, true);
        RowBook read;
        read.Load(thing.All());
        read.LoadMeta(thing.Meta());
        auto const both = [&stream](std::string const& text, RowBook const& book)
        {
            RowStream answer;
            stream(text, book, {}, answer, 0);
            std::string sent;
            for (AnswerLine const& line : answer.Lines())
                sent += line.Text + "\n";

            std::string whole;
            for (AnswerLine const& line : ComposeAnswer(text, book, {}, ComposeHooks()).Lines)
                whole += line.Text + "\n";

            return sent == whole ? sent : "stream: " + sent + "whole: " + whole;
        };
        for (RowBook const* const book : { &std::as_const(thing), &std::as_const(read) })
            expect(both("R1\nR2\nR3\nR4\nR5\n", *book) == "You cannot use [[item:1]].\nIt requires level 70.\n"
                    "Its set bonus: armor.\n[[npc:1]] sells [[item:1]].\n[[item:1]] is cloth.\n"
                && both("R3\nR5\n", *book) == "[[item:1]] set bonus: armor.\nIt is cloth.\n"
                && both("R2\n", *book) == "[[item:1]] requires level 70.\n",
                "a row under one about the same thing does not open with its link again, alone or elsewhere it does");

        RowBook there;
        there.BeginLookup("explain npc", "{}");
        there.Add("[[npc:1]] [[loc:1:2.0:3.0:>9 yd N;Ratchet]]stands in Ratchet.");
        there.Add("[[npc:1]] [[loc:1:2.0:3.0:>9 yd N;Ratchet]]teaches.");
        there.Add("[[npc:1]] repairs.");
        there.AddOpening(1, { "[[npc:1]]", 43, "He " });
        there.AddOpening(2, { "[[npc:1]]", 43, "He " });
        there.AddOpening(3, { "[[npc:1]]", 9, "He" });
        there.EndLookup({}, true);
        expect(both("R1\nR2\nR3\n", there) == *there.Find(1) + "\nHe teaches.\nHe repairs.\n"
            && both("R2\n", there) == *there.Find(2) + "\n",
            "the waypoint on a link goes with it where the row above has the same one");

        // What every entry of a list has is said by the row over it.
        auto const waiting = [&verdict](std::string const& last)
        {
            RowBook quests;
            quests.BeginLookup("me", "{}");
            std::string text = Entry(quests, verdict + "none is open.", "None is open.");
            for (std::string const& level : { std::string("level 68"), last })
            {
                std::string const part = "[[warn:needs " + level + "]]";
                text += Entry(quests, "- quest", "[[quest:" + std::to_string(quests.Size()) + "]] is given here, "
                    + part + ".");
                quests.AddTag(quests.Size(), part, " Each " + part + ".");
            }

            quests.EndLookup(quests.AdoptMarkers(text), true);
            return *quests.Find(1) + "|" + *quests.Find(2) + "|" + *quests.Find(3);
        };
        expect(waiting("level 68") == "None is open. Each [[warn:needs level 68]].|[[quest:1]] is given here."
                "|[[quest:2]] is given here."
            && waiting("level 70") == "None is open.|[[quest:1]] is given here, [[warn:needs level 68]]."
                "|[[quest:2]] is given here, [[warn:needs level 70]].",
            "a tag all entries of a list have stands once, in the row over them; two different ones stay");
        expect(parts, "what went out step by step is the whole answer");
    }
}
}
