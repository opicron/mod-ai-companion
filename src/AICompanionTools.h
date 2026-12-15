/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef MOD_AI_COMPANION_TOOLS_H
#define MOD_AI_COMPANION_TOOLS_H

// Read-only lookups the model can call, and the links it can ask for.
// Everything here reads game state, so world thread only unless noted.

#include <cstdint>
#include <map>
#include <string>
#include <unordered_set>
#include <vector>
#include <string_view>

class Player;

namespace AICompanion
{
// JSON array of tool definitions for the "tools" field of a chat request.
// Constant text; safe from any thread.
std::string const& ToolDefinitionsJson();

// Builds the item-source index from the world database, so the first question
// does not pay for it. World thread, after the world has loaded.
void PreloadToolData();

// Prompt text explaining the tools and the [[kind:id]] link markers. Safe from any thread.
char const* ToolInstructions();

// Loads every .md and .txt file in `directory` as a guide the model can open
// with the read_guide tool; the file name without extension is the guide's
// name and its first line the description. Replaces the guides loaded before;
// an empty name unloads them. World thread only.
void LoadGuides(std::string const& directory);

// Prompt text listing the loaded guides, empty when there are none. World thread only.
std::string GuideIndex();

// How answers are to be written. `Rules` goes at the end of the system prompt, `Reminder` after
// every lookup result; `Rows` asks the list lookups for ready-made display rows.
struct AnswerStyle
{
    std::string Name;
    std::string Rules;
    std::string Reminder;
    bool        Rows = false;
};

// The style called `name` from `directory` (see AICompanion.StylesDir), or the built-in style when
// the name is empty or the file cannot be used. Reads the file each time. World thread only.
AnswerStyle LoadStyle(std::string const& directory, std::string const& name);

// Makes the list lookups add (or stop adding) a display row to each entry. World thread only.
void SetDisplayRows(bool enabled);

// Runs one tool call and returns its result as text for the model. Unknown
// tools and bad arguments produce an explanatory message, never an exception.
// With `rows`, list lookups register a finished line for each entry there and tag the entry with its
// handle ("R3", counted over the whole question); only the first few entries of a lookup are shown.
std::string ExecuteTool(Player* player, std::string const& name, std::string const& argumentsJson,
    bool* usable = nullptr, std::vector<std::string>* rows = nullptr);

// Replaces the handles in a piece of the model's answer (complete lines) with their finished lines.
std::string ExpandRows(std::string_view text, std::vector<std::string> const& rows);

// Exact names of things the model has been shown, mapped to marker bodies such as "item:49623".
using LinkNames = std::map<std::string, std::string>;

// Adds the name of every item:ID, quest:ID and npc:ID mentioned in `text` (the
// character state or a tool result). The first id seen for a name keeps it.
void CollectLinkNames(std::string_view text, LinkNames& names);

// Adds every dungeon and raid name, so a dungeon mentioned by name becomes a link even when no
// lookup has given the model its id (an item source says "Zul'Farrak", not "dungeon:24").
void CollectDungeonNames(LinkNames& names);

// Prepares streamed model text for sending: plain mentions of known names become
// [[kind:id]] markers and a link written next to its own name is reduced to one
// link. Unless `final`, stops at the last line or sentence end; `consumed` is how
// much of `raw` the result covers. Reads the world data to check markers: world thread only.
// Keeps what the line rules need to remember across the pieces of one answer as it is streamed:
// which entries were listed already and how many.
class LineTidier
{
public:
    std::string Apply(std::string_view text);

private:
    std::unordered_set<std::string> _seen;
    std::size_t _entries = 0;
    std::size_t _blank = 0;
    bool        _started = false;
};

// With `tidier`, `raw` must be complete lines of an answer that is still arriving (pass final = true
// for each piece); without it, final = true means `raw` is the whole answer.
std::string Linkify(std::string_view raw, LinkNames const& names, bool final, std::size_t& consumed,
    LineTidier* tidier = nullptr);

// A finished answer as plain text, each link shown as "[Name]": what the player reads. For the
// evaluation record and for tests.
std::string PlainAnswer(std::string_view linked);

// Where a travel link leads.
struct TravelTarget
{
    bool        Found = false;
    uint32_t    Map = 0;
    float       X = 0.0f;
    float       Y = 0.0f;
    float       Z = 0.0f;
    float       Orientation = 0.0f;
    std::string Label; // for the confirmation shown to the player
    std::string Debug; // how the height was chosen, for the server log
};

// Resolves a travel request to a position outside any instance. `kind` is
// "npc" (creature entry: the spawn nearest to the player), "quest" (quest id:
// whoever the player has to see next for it) or "dungeon" (Dungeon Finder id:
// the instance entrance). World thread only.
TravelTarget FindTravelTarget(Player* player, std::string_view kind, uint32_t id);

// Same for a point on a zone map, as guide addons give it: `zone` is an area id
// or an English zone name, the coordinates are map percentages (0-100). The
// height comes from the nearest creature spawn when one is close, so a point in
// a city lands on the city floor and not on the terrain beneath it.
TravelTarget FindZoneTravelTarget(std::string_view zone, float xPercent, float yPercent);

// Turns the body of a [[...]] marker, such as "item:49623", into a wire link
// token (see AICompanionProtocol.h). Returns an empty string when the marker
// is malformed or names something that does not exist.
std::string ResolveLink(std::string_view marker);
}

#endif
