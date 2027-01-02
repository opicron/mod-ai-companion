/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef MOD_AI_COMPANION_TOOLS_H
#define MOD_AI_COMPANION_TOOLS_H

// Read-only lookups the model can call, and the links it can ask for.
// Everything here reads game state, so world thread only unless noted.

#include "AICompanionChecks.h"
#include <cstdint>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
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
// every lookup result. With `Rows` the model answers with the codes of the display rows the lookups
// prepared; without it the model writes the whole answer and reads the lookup results without the codes.
struct AnswerStyle
{
    std::string Name;
    std::string Rules;
    std::string Reminder;
    bool        Rows = false;
    bool        Form = false; // the final answer is a call of the "answer" tool, never free text (a trial)
};

// The style called `name` from `directory` (see AICompanion.StylesDir), or the built-in style when
// the name is empty or the file cannot be used. Reads the file each time. World thread only.
AnswerStyle LoadStyle(std::string const& directory, std::string const& name);

// Worked examples for a question: the few lines of `<directory>/examples.txt` whose question is
// most like this one, each "a question => the lookup that answers it". A small model picks the
// right lookup far more reliably when it is shown the pattern than when it is only told the rule.
// Empty when there is no such file or nothing in it resembles the question. Reads the file each time.
std::string ExamplesFor(std::string const& directory);

// World position to zone map percent and back, like the core's Map2ZoneCoordinates and
// Zone2MapCoordinates, but also for Dalaran, whose bounds WorldMapArea.dbc leaves empty.
void MapToZone(float& x, float& y, std::uint32_t zoneId);
void ZoneToMap(float& x, float& y, std::uint32_t zoneId);

// What a player calls the land a point is on: the blood elf and draenei lands are stored on Outland's
// map, but nobody calls Silvermoon "Outland".
std::string LandOf(std::uint32_t map, float x, float y);

// The tool definitions sent to the model, as text and parsed.
struct ToolDefinitions
{
    std::string    Text;
    nlohmann::json Parsed;
};

// ToolDefinitionsJson(), with the compact tools switched on in the configuration standing in for the lookups they
// replace. Put together once, and again when a reload has changed those settings; a question that is being answered
// then keeps the ones it holds. Safe from any thread.
std::shared_ptr<ToolDefinitions const> ToolDefinitionsFor();

// AICompanion.ShortDefinitions: a short description for something that is no lookup or argument (it is never
// sent), and a lookup or argument without one (it keeps its full description). Empty when they match.
std::vector<std::string> ShortDefinitionProblems();

// The tool instructions with the names of the compact tools that are switched on.
std::string ToolInstructionsFor();

// The lookup a call runs as: a compact tool's call as the lookup underneath it, anything else as it is.
std::string ClassicToolName(std::string const& name, std::string const& argumentsJson);

// The one tool that looks nothing up: the model calls it to say that it answers from what it knows, where no
// lookup holds the answer. The session then marks a row answer that is put together when it is complete as general
// knowledge in the server's own words; one that goes out while it is written says it itself (MarkedByAnswer).
inline constexpr std::string_view GeneralKnowledgeTool = "general_knowledge";
// What the model reads as its result; `marked` says who marks the answer (MarkedByServer or MarkedByAnswer).
std::string GeneralKnowledgeNote(std::string_view marked);

// Runs one tool call and returns its result as text for the model. Unknown
// tools and bad arguments produce an explanatory message, never an exception.
// With `rows`, list lookups register a finished line for each entry there and tag the entry with its
// handle; of a ranked list only the first few entries are shown, and only those can be used.
// `question`: the question, given with the only lookup of its first round and with no other. The name of an item or
// an item set that it holds then stands before a longer or shorter one in the arguments (NameAsked).
std::string ExecuteTool(Player* player, std::string const& name, std::string const& argumentsJson,
    bool* usable = nullptr, RowBook* rows = nullptr, std::string_view question = {});

// The name the last ExecuteTool call found nothing under, when it missed because nothing on this server is called
// that; empty for any other result (a filter or a search that matched nothing, a bad argument). Read right after it.
std::string const& LastMissedName();

// Whether the last ExecuteTool call asked for a lookup that reads a character while none was online. Read right
// after it.
bool LastNeededCharacter();

// Who takes a finished quest and where they are, as "npc:9238 Quentin in Thousand Needles ...": of several
// the nearest that deals with `player`; empty when the data does not say. World thread only.
std::string QuestTurnIn(Player* player, uint32_t questId);

// "Holidays running now: ..." for the head of the character sheet. `coming` gets "Holidays next to start: ...",
// a line for the end of the sheet (it counts down by the day); it is left as it was when no holiday is near.
std::string WorldEventsLine(std::string& coming);
std::string DurabilityLine(Player* player);
std::string ProficiencyLine(Player* player);

// "Home city: Ironforge" - the capital of the character's side nearest to where its race starts.
// Worked out from the game's data, so "my capital" is not left to the model's memory.
std::string HomeCityLine(Player* player);

// "Hearthstone: item:6948 Hearthstone is ready to use", or how long its cooldown still runs: every way home the
// character carries (an item or a spell of its own), for the end of the character sheet. World thread only.
std::string HomeWayLine(Player* player);

// "Pet: ..." - the pet the character has out: its family and level and, for a hunter's pet, its happiness and
// unspent pet talent points; empty with no pet out. For the end of the character sheet.
std::string PetLine(Player* player);

// "Profession cooldowns running: ..." - the profession spells the character knows (a transmute, Mooncloth) that
// still wait out a cooldown, with how long; empty when it knows none with a cooldown. For the end of the sheet.
std::string ProfessionCooldownsLine(Player* player);

// Exact names of things the model has been shown, mapped to marker bodies such as "item:49623".
using LinkNames = std::map<std::string, std::string>;

// Adds the name of every item:ID, quest:ID and npc:ID mentioned in `text` (the
// character state or a tool result). The first id seen for a name keeps it.
void CollectLinkNames(std::string_view text, LinkNames& names);

// Adds every dungeon and raid name, so a dungeon mentioned by name becomes a link even when no
// lookup has given the model its id (an item source says "Zul'Farrak", not "dungeon:24"). The factions of several
// words are listed too, with an empty marker: such a name stays as written ("Gnomeregan Exiles").
void CollectDungeonNames(LinkNames& names);

// A holiday that a lookup of the question was about and a quest of the same name (Pilgrim's Bounty): that name stays
// as written, with no link. The rows and the texts name the quest by its id.
void KeepHolidayNames(LinkNames& names, RowBook const& rows);

// For an answer the model writes alone: adds what a lookup result links to the link list of its question, each
// thing under the name its link shows. That is every id the text names and everything the rows link that the
// result gives a code: spells and places among them, which stand in no text. Every thing of a name is kept,
// the first seen first (see LinkListed in AICompanionChecks.h). A row answer is never linked from this list.
void CollectAnswerLinks(std::string_view result, RowBook const& rows, LinkNames& names);

// What a finished answer (as shown, links kept) was about. Of an answer of rows that is what its opening row registered
// as its subject (HeadsOf), and Entries are what it listed; of words it is everything they link, the first of it in
// front. A thing is "npc:8019 Fyldren Moonfeather (level 65)" (the level of an NPC only), a place its name. Without
// Things it was about Place itself: the area the first thing stands in (Standing), else the one shown with it.
// Away: that area lies in another zone than the character stood in then.
struct AnswerLinks
{
    std::vector<std::string> Things;
    std::vector<std::string> Entries;
    uint32_t                 Place = 0;
    bool                     Standing = false;
    bool                     Away = false;
};

// Read when the answer is shown, from the spawns nearest the character then. `listed`: the rows it shows, in that
// order, none for an answer of words alone; `wordsFirst`: words of the model's stand in front of them. World thread
// only.
AnswerLinks ReadAnswer(Player* player, std::string_view shown, RowBook const& rows,
    std::vector<std::size_t> const& listed, bool wordsFirst);

// What the conversation has been about, as one line for the state of the next question: its answers (`answers`,
// oldest first) are read back from the latest that links something for as long as they stay in one zone, with what
// each was about, what the latest listed and that place. A follow-up's "there" and "near it" had nothing to go by,
// and "who is the innkeeper" three answers into Everlook went to the innkeeper nearest the character. Empty when
// nothing is linked. World thread only.
std::string AnswerSubject(Player* player, std::vector<AnswerLinks> const& answers);

// Prepares streamed model text for sending: plain mentions of known names become
// [[kind:id]] markers and a link written next to its own name is reduced to one
// link. Unless `final`, stops at the last line or sentence end; `consumed` is how
// much of `raw` the result covers. Reads the world data to check markers: world thread only.
// With `tidier`, `raw` must be complete lines of an answer that is still arriving (pass final = true
// for each piece); without it, final = true means `raw` is the whole answer. `shown` is what the answer has shown
// before: of the things of one name, the one it links already is meant (ChooseLinkTarget). `lineRules` false: the
// links are made and no line is touched (an answer the model writes alone).
std::string Linkify(std::string_view raw, LinkNames const& names, bool final, std::size_t& consumed,
    LineTidier* tidier = nullptr, std::string_view shown = {}, bool lineRules = true);

// What a line of the model's own (links made) names that the game knows and that `given` does not hold. `given`
// is what the model was shown for the question: the results and rows of its lookups, the character state, the
// question and the conversation before it. A thing is a link of an NPC, item, quest or dungeon, a place link, or
// the exact name of an NPC, item, quest, dungeon or place written as words that begin and end with a capital; a
// name that a skill, class, race, talent tree or item stat carries is that. It is held when its name stands in
// `given`, as words or as what a link there shows, so two things of one name pass for each other; a name that
// opens a sentence also when its rest from a later word with a capital does. Each is given as the line writes it.
// World thread only.
std::vector<std::string> UnbackedNames(std::string_view line, std::string_view given);

// Whether words of an answer are, as a whole, a name that is news to the asker when no row beside them holds it: a
// class or race that neither the question nor the asker's character state names, a profession, thing or place that
// the character state does not name (a thing or place written with a capital), or an expansion. `question` and
// `character` are in normal form with a space at either end. World thread only.
bool IsTellingName(std::string_view words, std::string_view question, std::string_view character);

// A finished answer as plain text, each link shown as "[Name]": what the player reads. For the
// evaluation record and for tests.
std::string PlainAnswer(std::string_view linked);

// The name of a thing by its link ("quest:9793" gives "The Dead Mire"); empty when there is none.
std::string ThingNameOf(std::string_view target);

// How many bytes at the end of a text are the name of a place, as a lookup writes it in front of its marker: a flight
// point by its whole name ("Ratchet, The Barrens"), a ship, a zone with a part of it in brackets, or either alone. 0:
// none.
std::size_t PlaceNameLength(std::string_view text);

// A lookup result as the model reads it. Every entry that has a row ("... || handle R3") becomes
// "R3 shows: <the row in plain words>. Also: <the entry's other facts>", so the model sees exactly
// what the player gets for a handle. Under the list the server states what the rows say about
// distance, and for `tool`s that list things by level how each compares with `characterLevel`
// (0: unknown): comparisons a model gets wrong when it has to work them out. World thread only.
std::string ModelView(std::string const& result, RowBook const& rows, std::string_view tool, unsigned int characterLevel);

// A text with every link as the name it shows and no brackets: "The [[loc:17:51.5:30.4:Crossroads]]" is "The
// Crossroads".
std::string LinksAsNames(std::string_view linked);

// The same text with styled parts and money written as plain words and every link marker kept: what
// is sent to an addon that does not know styled parts yet (protocol 1).
std::string PlainStyles(std::string_view linked);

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
// is malformed or names something that does not exist. With `levels` (an addon of protocol 4) a node's link
// carries the skill it needs and a dungeon's link its levels. With `asker` (an addon of protocol 5) an NPC's link
// carries how it stands to that character now, a quest's link the level it is taken from and how far the character
// is with it. With `walks` (protocol 6) the link of a place a walk leads to carries how far (WithoutWalk). The link of
// a profession ("skill:Cooking") carries what `asker` has in it. With `recipes` (protocol 9) the link of a recipe, an
// enchant or a thing a profession makes carries the skill that takes, and what stands in the text about it
// ("tip:(skill 300)") is nothing to draw. With `takes` (protocol 10) the link of such an item also carries the
// ingredients, and those in the text ("tip:takes:<spell>") are nothing to draw either. World thread only.
std::string ResolveLink(std::string_view marker, bool levels = false, Player* asker = nullptr, bool walks = false,
    bool recipes = false, bool takes = false);

// The same of a profession for an addon without profession links (before protocol 8): its name, and behind it
// "(yours: 75)" when the player has it. Empty for any other marker.
std::string ProfessionAsWords(std::string_view marker, Player* player);
}

#endif
