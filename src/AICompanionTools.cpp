/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "AICompanionTools.h"
#include "AICompanionChecks.h"
#include "AICompanionConfig.h"
#include "AICompanionLootLinks.h"
#include "PoolMgr.h"

#include "AICompanionSnapshot.h"
#include "Bag.h"
#include "ConditionMgr.h"
#include "Config.h"
#include <numeric>
#include "CreatureData.h"
#include "DBCStores.h"
#include "DatabaseEnv.h"
#include "Formulas.h"
#include "GameEventMgr.h"
#include "GameTime.h"
#include "GameObject.h"
#include "Group.h"
#include "Item.h"
#include "ItemTemplate.h"
#include "Log.h"
#include "BattlegroundMgr.h"
#include "MapMgr.h"
#include "DisableMgr.h"
#include "LFGMgr.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "QuestDef.h"
#include "ReputationMgr.h"
#include "SharedDefines.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StringFormat.h"
#include "Trainer.h"
#include "TransportMgr.h"
#include "UnitDefines.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <nlohmann/json.hpp>
#include <span>
#include <limits>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// mod-playerbots is optional. With it, items can be scored for the player's class and spec with the
// weights the bots use, and group members can be told apart as bots.
#if defined(__has_include)
#  if __has_include("StatsWeightCalculator.h") && __has_include("PlayerbotMgr.h")
#    include "PlayerbotMgr.h"
#    include "StatsWeightCalculator.h"
#    define AICOMPANION_HAVE_PLAYERBOTS 1
#  endif
#endif

namespace AICompanion
{
// Dalaran's world map area has no bounds in WorldMapArea.dbc: the client draws it from
// DungeonMap.dbc (map 571, floor 1, the city), which the core does not load. These are that row's
// bounds, in the order the core's WorldMapArea conversion uses them.
constexpr uint32 DalaranZoneId = 4395;
constexpr float DalaranTop = 6066.67f;    // world X at the top edge
constexpr float DalaranBottom = 5513.33f; // world X at the bottom edge
constexpr float DalaranLeft = 1052.51f;   // world Y at the left edge
constexpr float DalaranRight = 222.495f;  // world Y at the right edge

void MapToZone(float& x, float& y, uint32 zoneId)
{
    if (zoneId != DalaranZoneId)
    {
        Map2ZoneCoordinates(x, y, zoneId);
        return;
    }

    float const zoneX = (y - DalaranLeft) / ((DalaranRight - DalaranLeft) / 100.0f);
    y = (x - DalaranTop) / ((DalaranBottom - DalaranTop) / 100.0f);
    x = zoneX;
}

void ZoneToMap(float& x, float& y, uint32 zoneId)
{
    if (zoneId != DalaranZoneId)
    {
        Zone2MapCoordinates(x, y, zoneId);
        return;
    }

    float const worldY = x * ((DalaranRight - DalaranLeft) / 100.0f) + DalaranLeft;
    x = y * ((DalaranBottom - DalaranTop) / 100.0f) + DalaranTop;
    y = worldY;
}

namespace
{
constexpr std::size_t MaxScoredItems = 3000;
constexpr uint32 NoRequirementItemLevelMargin = 5;  // item levels above the character level still in reach
constexpr std::size_t MaxQuestsListed = 40;
constexpr std::size_t MaxLootListed = 60;
constexpr std::size_t MaxBossLootListed = 25;
constexpr std::size_t MaxStockListed = 150;
constexpr std::size_t MaxRecipesListed = 150;
constexpr std::size_t MaxSearchResults = 8;
constexpr std::size_t MaxInventoryLines = 150;
constexpr std::size_t MaxFoundItems = 250;
constexpr std::size_t MaxSourcesListed = 30;
constexpr std::size_t MaxLinkNames = 3000;
constexpr std::size_t MinLinkNameBytes = 5;
constexpr std::size_t MaxHeldBytes = 400;
constexpr std::size_t MaxGuideBytes = 200000;
constexpr std::size_t MaxDetailedDungeons = 4;
constexpr std::size_t MaxNearbyListed = 15;
constexpr float TravelLift = 0.5f;          // land a little above the stored floor, not in it
constexpr float TravelSnapDistance = 60.0f; // how far a spawn may be to lend its height to a map point
constexpr float FloorScanRange = 300.0f;    // floors are looked for this far above and below the terrain
constexpr float FloorScanStep = 40.0f;      // must stay below the core's 50 yard height search
constexpr float FloorStepBelow = 3.0f;      // how far under a found surface the next search starts
constexpr float FloorHeadroom = 4.0f;       // a surface this far above the reference height still counts as floor
constexpr float TravelFarHintDistance = 200.0f; // a spawn this far still tells the walking height
constexpr float FarHintTolerance = 10.0f;       // a far spawn within this of a level confirms that level
constexpr float RaisedStructureGap = 20.0f;     // a surface this far above the terrain is a structure, not a roof
constexpr float FloorSearchStep = 5.0f;     // ring spacing when looking around a point that has no floor
constexpr float FloorSearchBelow = 12.0f;   // how far below walking height a nearby surface may be
constexpr uint32 FloorSearchDirections = 12;
constexpr uint32 MaxFloorQueries = 80;
constexpr std::size_t WorldDropCreatures = 100;
constexpr std::size_t WorldDropExamples = 10;
constexpr std::size_t MaxSpawnsListed = 3;
constexpr std::size_t MaxQuestTextBytes = 500;
constexpr uint32 ClassSpellsAhead = 6;      // levels past the character's own that class_spells previews
constexpr std::size_t MaxSpellsListed = 80;
constexpr std::size_t MaxFlightPointsListed = 40;
constexpr std::size_t MaxReputationRewards = 40;
constexpr std::size_t MaxReputationKills = 12;
constexpr std::size_t MaxReputationQuests = 10;
constexpr std::size_t MaxRaresListed = 40;
constexpr std::size_t MaxChainStages = 40;
constexpr std::size_t MaxZoneCreatures = 60;
constexpr std::size_t MaxFishListed = 15;
constexpr std::size_t MaxSourceHints = 8;   // item rows of find_items that also say where the item comes from
constexpr std::size_t MaxSourceHintBytes = 170;
constexpr std::size_t MaxQueriesPerLookup = 6; // things one lookup may name, separated by ";"
constexpr std::size_t MaxRowsPerLookup = 6; // entries with a handle that one ranked lookup shows the model
constexpr std::size_t MinRepeatedNameBytes = 3;
constexpr std::size_t MaxRareDrops = 3;
constexpr uint32 MaxDroppersOfOwnLoot = 5;      // an item more creatures than this drop is not a rare's own
constexpr std::size_t MaxPlaceLabelBytes = 38;  // with the zone and coordinates it has to fit in a marker
constexpr std::size_t MaxStyledPartBytes = 54; // a styled part with its brackets fits in a marker (64 bytes)
constexpr float ShipStopRange = 800.0f;     // a dock or zeppelin tower is this close to its town's flight point
constexpr float FlightMasterRange = 60.0f;  // a flight master stands this close to their flight point

// Set per request by the session code: list lookups then end each entry with a row already laid
// out the way it should be shown, for styles that tell the model to copy rows instead of writing them.
// Where the lookups of the current tool call register finished answer lines ("rows"). Null when the
// answer style does not use them. World thread only.
RowBook* ActiveRows = nullptr;

// What the current lookup says about its list, for the "(N more not shown)" line: how many entries of
// the kind asked about exist (0: not stated), and whether the list holds only that kind. World thread only.
std::size_t ListTotal = 0;
std::size_t LookupFirstRow = 0;   // how many rows the book held when the present lookup began
bool ListMixed = false;

// The character the current tool call is for (null for a lookup about the world): rows place
// things from where it stands. World thread only.
Player* ActivePlayer = nullptr;
// The question being answered, lower case (see SetQuestionText).
std::string QuestionText;

// Set while item_sources builds its answer. The same source lists are also read as text by other
// lookups (a one-line source hint for an item); their entries get rows only for item_sources.
bool SourceRowsWanted = false;
// find_nearby was given for_level: what is sold is for someone else, whatever the asker's level is.
bool OtherLevelStated = false;

// Registers a finished line for an entry and returns the tag that tells the model its handle. The
// model shows the entry by writing the handle; the server puts the line in its place, so the link,
// the place and the facts on it are never retyped by the model.
// What the server concludes about an entry ("the biggest gain", "its enemies are at the character's
// level"), written on the entry's line in front of its row. The model's view turns these into one
// "Verdict" line with the entry's code, so the closing sentence is copied, not composed.
std::string Pick(std::string_view why)
{
    // Written whether or not entries are being collected, so a test that reads the plain result
    // can check the remark against the numbers on the same line.
    return " ^pick:" + std::string(why);
}

// Where a remark goes in a finished line: in front of the entry's code, or at the end of the line.
std::size_t PickSpot(std::string const& line)
{
    std::size_t const tag = line.rfind(RowTag);
    if (tag != std::string::npos)
        return tag;

    return !line.empty() && line.back() == '\n' ? line.size() - 1 : line.size();
}

std::string AreaName(uint32 areaId);

std::string DisplayRow(std::string const& row)
{
    if (!ActiveRows)
        return {};

    return ActiveRows->Add(row);
}

std::string_view Trim(std::string_view text);
bool IsPlaceholderName(std::string const& lowered);
uint32 UIntArgument(nlohmann::json const& arguments, char const* key, uint32 fallback);
bool HostileToSide(uint32 factionTemplate, bool alliance);
bool HasAnySource(uint32 itemId);
uint32 Landmass(uint32 map, float x, float y);
bool OnPlayersLand(Player* player, uint32 map, float x, float y);
std::string SpellLabel(uint32 spellId);
std::string RidingLine(Player* player);
bool InEnemyCapital(Player* player, uint32 entry);
std::string GearNote(Player* player, ItemTemplate const& proto, std::string& part, bool& upgrade);
AreaTableEntry const* HomeCity(Player* player);
std::string LandName(uint32 map, float x, float y);
std::string ClassKindsLines(uint8 cls, uint32 level);
std::string RoleLabel(CreatureTemplate const& creature, std::string const& role);
std::string CleanName(std::string_view name, std::size_t maxBytes);
bool SideArgument(Player* player, nlohmann::json const& arguments, bool& stated);

// A row says only what the reader needs. The normal, good state is not written out: an item on
// an upgrade list is an upgrade, a group member without a remark is fine, a flight point without
// one is known. Only what differs gets a word.
//
// The parts of a row. A row is the thing's link followed by a few parts, always in the order "where",
// "what it is" or "who", "the answer". A second link in a row says what it is to the first ("from",
// "sold by", "drops from", "hand in to"): bare, it was read as anything from a seller to a target.
std::string Styled(std::string_view kind, std::string_view text)
{
    std::string clean;
    for (char const c : text)
        if (c != '[' && c != ']' && c != '\n' && c != '\r' && c != '^')
            clean += c;

    // A marker longer than the wire format takes is sent as its raw brackets, so a part that is
    // too long is cut at a word.
    std::string_view trimmed = Trim(clean);
    if (trimmed.size() > MaxStyledPartBytes)
    {
        trimmed = trimmed.substr(0, MaxStyledPartBytes);
        if (std::size_t const space = trimmed.rfind(' '); space != std::string_view::npos && space > 0)
            trimmed = Trim(trimmed.substr(0, space));
    }

    return trimmed.empty() ? std::string() : Acore::StringFormat("[[{}:{}]]", kind, trimmed);
}

std::string Dim(std::string_view text) { return Styled("dim", text); }   // what it is, where, counts
std::string Good(std::string_view text) { return Styled("good", text); } // upgrade, known, done, fine
std::string Warn(std::string_view text) { return Styled("warn", text); } // in progress, for later
std::string Bad(std::string_view text) { return Styled("bad", text); }   // cannot use, missing, too low

// An amount of money, drawn as coins. Nothing for zero.
std::string Coins(uint32 copper)
{
    return copper ? Acore::StringFormat("[[money:{}]]", copper) : std::string();
}

std::string AreaName(uint32 areaId);

std::string Parts(std::initializer_list<std::string> parts)
{
    std::vector<std::string> list;
    for (std::string const& part : parts)
        if (!part.empty())
            list.push_back(part);

    // A waypoint is handed in as the first part: where the thing the row is about stands. It goes
    // right after that thing's link, so that every row starts with its subject and the waypoint
    // is what a click on that link does. A row that has no such link (a boat, a flight point by
    // name) turns the waypoint into a place link that shows the place's name.
    auto const single = [](std::string const& part)
    {
        return part.size() > 4 && part.compare(0, 2, "[[") == 0 && part.find("]]") == part.size() - 2;
    };

    if (!list.empty() && single(list[0]) && list[0].compare(0, 6, "[[loc:") == 0
        && list[0].find(":>") != std::string::npos)
    {
        bool const entity = list.size() > 1 && single(list[1])
            && (list[1].compare(0, 6, "[[npc:") == 0 || list[1].compare(0, 8, "[[quest:") == 0
                || list[1].compare(0, 9, "[[object:") == 0 || list[1].compare(0, 10, "[[dungeon:") == 0);
        if (entity)
        {
            std::swap(list[0], list[1]);
            // The waypoint is not drawn, so a row of the link alone says nothing about where: three forges
            // read "[Forge]", "[Forge]", "[Forge]" and a flight point was a bare flight master's name. The
            // place's name (not the distance, which stays in the tooltip) is written out for a row that has
            // nothing else, and for every object, whose names are all alike.
            std::string const& way = list[1];
            std::size_t const area = way.find(';', way.find(":>"));
            std::string const label = area == std::string::npos ? std::string() : way.substr(area + 1, way.size() - area - 3);
            if (!label.empty() && (list.size() == 2 || list[0].compare(0, 9, "[[object:") == 0))
                list.insert(list.begin() + 2, Dim("in " + label));
            // An NPC with one remark ("[Sranda]  repairs", "[Gargok]  Warsong Gulch Battlemaster"): the place
            // goes behind it. The "nearest" rows named who and what, never where.
            else if (!label.empty() && list.size() == 3 && list[0].compare(0, 6, "[[npc:") == 0
                && list[2].find("[[loc:") == std::string::npos)
                list.push_back(Dim("in " + label));
        }
        else
        {
            // "[[loc:440:51.2:28.7:>193 yd SW;Gadgetzan]]" -> "[[loc:440:51.2:28.7:Gadgetzan]]"
            std::string const& way = list[0];
            std::size_t const mark = way.find(":>");
            std::size_t const area = way.find(';', mark);
            std::string label = area == std::string::npos ? std::string() : way.substr(area + 1, way.size() - area - 3);
            if (label.empty())
                label = AreaName(static_cast<uint32>(std::atoi(way.c_str() + 6)));

            bool const onMap = way.compare(way.find(':', 6), 5, ":0:0:") != 0;
            list[0] = onMap ? way.substr(0, mark) + ":" + label + "]]" : Dim(way.substr(mark + 2, area - mark - 2));
        }
    }

    std::string out;
    for (std::string const& part : list)
        out += (out.empty() ? "" : "  ") + part;

    return out;
}

// A row that reads as a sentence: its subject (a link), then words that say what the rest is to it
// ("[Nergal] sells [Roasted Quail], 40s for 5."). Rows of loose parts left the reader to work out how
// the parts relate. The waypoint of the subject goes right behind its link, as in Parts; the client
// hides it and drops the spaces after it, so the space stands in front of it.
std::string SentenceRow(std::string const& way, std::string const& subject, std::string rest)
{
    while (!rest.empty() && rest.back() == ' ')
        rest.pop_back();

    if (rest.empty())
        return subject + (way.empty() ? std::string() : " " + way);

    bool const joined = rest.front() == ':' || rest.front() == ',' || rest.front() == '.';
    std::string out = subject + (joined ? way + rest : " " + way + rest);
    if (!out.empty() && out.back() != '.' && out.back() != '?' && out.back() != '!')
        out += '.';

    return out;
}

// A row of parts read as one sentence: single spaces between the parts and a full stop ("From Orgrimmar
// take The Thundercaller to <Tirisfal Glades>."). For rows whose parts already carry their own words.
std::string Flow(std::string row)
{
    for (std::size_t at = row.find("  "); at != std::string::npos; at = row.find("  ", at))
        row.erase(at, 1);

    // A waypoint with no link of its own is drawn by the client as a place link at the END of the line: a
    // full stop written behind it came out in front of the place ("on foot to .  <Stormwind Harbor>").
    std::size_t const last = row.rfind("[[");
    bool const endsOnWaypoint = last != std::string::npos && row.compare(last, 6, "[[loc:") == 0
        && row.find(":>", last) != std::string::npos && row.find("]]", last) == row.size() - 2;
    if (!row.empty() && row.back() != '.' && !endsOnWaypoint)
        row += '.';

    // The client puts two spaces in front of the place it draws at the end: the one written here would be a third.
    if (endsOnWaypoint && last > 0 && row[last - 1] == ' ')
        row.erase(last - 1, 1);

    return row;
}

// " in <place>" for a sentence row, from the "where" part of a row; a bare distance goes in brackets.
std::string InPlace(std::string const& where)
{
    if (where.empty())
        return {};

    return where.find(" yd ") != std::string::npos ? " (" + where + ")" : " in " + where;
}

// A part added behind a sentence row's words: ", [part]". Nothing for an empty part.
std::string AndPart(std::string const& part)
{
    return part.empty() ? std::string() : ", " + part;
}

// The verdict of an item comparison as a row part.
std::string VerdictPart(std::string_view verdict)
{
    if (verdict == "upgrade" || verdict == "fills an empty slot")
        return Good(verdict == "upgrade" ? "upgrade" : "empty slot");

    if (verdict == "cannot be used")
        return Bad("cannot use");

    if (verdict.compare(0, 9, "for later") == 0)
        return Warn("for later");

    if (verdict == "needs weapon training")
        return Warn("needs training");

    return Dim(verdict == "already worn" ? "worn" : verdict);
}

// Of "quest giver, vendor, innkeeper" the one worth a row: the most specific, which is listed last.
std::string MainRole(std::string const& roles)
{
    std::size_t const comma = roles.rfind(", ");
    return comma == std::string::npos ? roles : roles.substr(comma + 2);
}

// Set when a lookup could not be carried out as asked: an unknown name or id, bad arguments. Such
// a result is no evidence for an answer. A search that ran and found nothing is different: that is
// a fact about the world and is returned without this. World thread only, like the tools.
bool LastLookupMissed = false;
// The nearest-NPC search looked everywhere and found nobody: an answer in itself (not a miss), but a
// caller that only tried it as a fallback has to know it found nothing.
bool LastNearbyFoundNone = false;

std::string Miss(std::string text)
{
    LastLookupMissed = true;
    return text;
}

std::string IdMiss(std::string_view kind, uint32 id)
{
    return Miss(Acore::StringFormat("No {} has id {}. Ids are never guessed: search by name instead.", kind, id));
}

// The reply to a name that matches nothing: says the search was complete, and what to do next.
std::string NameMiss(std::string_view kind, std::string_view query)
{
    return Miss(Acore::StringFormat("No {} name contains \"{}\". Every {} on this server was searched, so the "
        "spelling differs or it does not exist here: try one distinctive word of the name, once. If that finds "
        "nothing either, tell the player in one sentence that it is not in this server's data and stop: add nothing "
        "about it from memory, and do not make up an id.",
        kind, query, kind));
}

std::string ToLower(std::string_view text)
{
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string_view Trim(std::string_view text)
{
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
        text.remove_prefix(1);

    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
        text.remove_suffix(1);

    return text;
}

bool ParseId(std::string_view text, uint32& id)
{
    auto const result = std::from_chars(text.data(), text.data() + text.size(), id);
    return result.ec == std::errc() && result.ptr == text.data() + text.size() && id > 0;
}

// Accepts a bare number or the "item:123" / "quest:123" / "npc:123" form the model sees in results.
bool ParseIdQuery(std::string_view query, uint32& id)
{
    std::size_t const colon = query.find(':');
    if (colon != std::string_view::npos)
        query.remove_prefix(colon + 1);

    return ParseId(Trim(query), id);
}

// True when every space-separated word of `words` occurs somewhere in `text`.
bool ContainsAllWords(std::string_view text, std::string_view words)
{
    bool any = false;
    while (!words.empty())
    {
        std::size_t const space = words.find(' ');
        std::string_view const word = words.substr(0, space);
        words.remove_prefix(space == std::string_view::npos ? words.size() : space + 1);
        if (word.empty())
            continue;

        if (text.find(word) == std::string_view::npos)
            return false;

        any = true;
    }

    return any;
}

// Whether an NPC answers to the words asked for: by its name and title, and a profession trainer also
// by the profession it teaches, read from its trainer data. Mumman <Cook> in the Exodar teaches Cooking
// and has no "cooking" in his title, so the nearest cooking trainer was one 1172 yards away.
bool NpcNamed(CreatureTemplate const& creature, std::string_view words, std::string_view role)
{
    if (ContainsAllWords(ToLower(creature.Name + " " + creature.SubName), words))
        return true;

    if (role != "profession trainer")
        return false;

    Trainer::Trainer const* trainer = sObjectMgr->GetTrainer(creature.Entry);
    // Riding and flying are taught by a mount trainer whatever the title says (Hira Snowdawn <Cold Weather
    // Flying Trainer> in Dalaran).
    if (trainer && trainer->GetTrainerType() == Trainer::Type::Mount && words == "riding")
        return true;

    if (!trainer || trainer->GetTrainerType() != Trainer::Type::Tradeskill)
        return false;

    for (Trainer::Spell const& spell : trainer->GetSpells())
        if (SkillLineEntry const* skill = spell.ReqSkillLine ? sSkillLineStore.LookupEntry(spell.ReqSkillLine) : nullptr;
            skill && skill->name[LOCALE_enUS] && ToLower(skill->name[LOCALE_enUS]) == words)
            return true;

    return false;
}

struct Guide
{
    std::string Summary;
    std::string Text;
};

// Only touched on the world thread: loaded with the config, read while building prompts and serving tools.
std::map<std::string, Guide> Guides;

std::string ReadGuide(std::string_view name)
{
    if (Guides.empty())
        return "No guides are installed on this server.";

    auto const found = Guides.find(ToLower(Trim(name)));
    if (found != Guides.end())
        return found->second.Text;

    std::string names;
    for (auto const& [guideName, guide] : Guides)
        names += (names.empty() ? "" : ", ") + guideName;

    return Miss(Acore::StringFormat("There is no guide named \"{}\". Available guides: {}.", name, names));
}

bool IsWordChar(char c)
{
    return std::isalnum(static_cast<unsigned char>(c)) || static_cast<unsigned char>(c) >= 0x80;
}

// Where streamed text can be cut so that no name or repeated link straddles the cut:
// after a line or a sentence. Text that has neither for too long is cut at a space.
std::size_t SafeCut(std::string_view raw)
{
    std::size_t cut = 0;
    if (std::size_t const line = raw.rfind('\n'); line != std::string_view::npos)
        cut = line + 1;

    for (char const* stop : { ". ", "! ", "? " })
        if (std::size_t const sentence = raw.rfind(stop); sentence != std::string_view::npos)
            cut = std::max(cut, sentence + 2);

    if (raw.size() - cut > MaxHeldBytes)
    {
        std::size_t const space = raw.rfind(' ');
        cut = space != std::string_view::npos && space + 1 > cut ? space + 1 : raw.size();
    }

    return cut;
}

// Lower is better: exact name, then prefix, then substring, then all words in any order;
// ties go to the shorter name.
struct NameMatch
{
    uint32      Id = 0;
    int         Rank = 0;
    std::size_t Length = 0;

    bool operator<(NameMatch const& other) const
    {
        if (Rank != other.Rank)
            return Rank < other.Rank;

        if (Length != other.Length)
            return Length < other.Length;

        return Id < other.Id;
    }
};

bool MatchName(std::string const& name, std::string const& loweredQuery, uint32 id, std::vector<NameMatch>& out)
{
    if (name.empty())
        return false;

    std::string const lowered = ToLower(name);
    std::size_t const position = lowered.find(loweredQuery);
    if (position == std::string::npos)
    {
        // "jordan staff" should still find "Staff of Jordan".
        if (!ContainsAllWords(lowered, loweredQuery))
            return false;

        out.push_back({ id, 3, lowered.size() });
        return true;
    }

    int const rank = lowered.size() == loweredQuery.size() ? 0 : position == 0 ? 1 : 2;
    out.push_back({ id, rank, lowered.size() });
    return true;
}

void KeepBest(std::vector<NameMatch>& matches, std::size_t& total)
{
    total = matches.size();
    std::sort(matches.begin(), matches.end());
    if (matches.size() > MaxSearchResults)
        matches.resize(MaxSearchResults);
}

std::string Money(uint32 copper)
{
    return Acore::StringFormat("{}g {}s {}c", copper / GOLD, (copper % GOLD) / SILVER, copper % SILVER);
}

char const* QualityName(uint32 quality)
{
    switch (quality)
    {
        case ITEM_QUALITY_POOR:      return "poor";
        case ITEM_QUALITY_NORMAL:    return "common";
        case ITEM_QUALITY_UNCOMMON:  return "uncommon";
        case ITEM_QUALITY_RARE:      return "rare";
        case ITEM_QUALITY_EPIC:      return "epic";
        case ITEM_QUALITY_LEGENDARY: return "legendary";
        case ITEM_QUALITY_HEIRLOOM:  return "heirloom";
        default:                     return "artifact";
    }
}

char const* InventoryTypeName(uint32 type)
{
    switch (type)
    {
        case INVTYPE_HEAD:           return "Head";
        case INVTYPE_NECK:           return "Neck";
        case INVTYPE_SHOULDERS:      return "Shoulder";
        case INVTYPE_BODY:           return "Shirt";
        case INVTYPE_CHEST:
        case INVTYPE_ROBE:           return "Chest";
        case INVTYPE_WAIST:          return "Waist";
        case INVTYPE_LEGS:           return "Legs";
        case INVTYPE_FEET:           return "Feet";
        case INVTYPE_WRISTS:         return "Wrist";
        case INVTYPE_HANDS:          return "Hands";
        case INVTYPE_FINGER:         return "Finger";
        case INVTYPE_TRINKET:        return "Trinket";
        case INVTYPE_WEAPON:         return "One-Hand";
        case INVTYPE_SHIELD:         return "Off Hand";
        case INVTYPE_RANGED:
        case INVTYPE_RANGEDRIGHT:    return "Ranged";
        case INVTYPE_CLOAK:          return "Back";
        case INVTYPE_2HWEAPON:       return "Two-Hand";
        case INVTYPE_BAG:            return "Bag";
        case INVTYPE_TABARD:         return "Tabard";
        case INVTYPE_WEAPONMAINHAND: return "Main Hand";
        case INVTYPE_WEAPONOFFHAND:  return "Off Hand";
        case INVTYPE_HOLDABLE:       return "Held In Off-hand";
        case INVTYPE_AMMO:           return "Ammo";
        case INVTYPE_THROWN:         return "Thrown";
        case INVTYPE_QUIVER:         return "Quiver";
        case INVTYPE_RELIC:          return "Relic";
        default:                     return "";
    }
}

char const* WeaponTypeName(uint32 subclass)
{
    switch (subclass)
    {
        case ITEM_SUBCLASS_WEAPON_AXE:
        case ITEM_SUBCLASS_WEAPON_AXE2:         return "Axe";
        case ITEM_SUBCLASS_WEAPON_BOW:          return "Bow";
        case ITEM_SUBCLASS_WEAPON_GUN:          return "Gun";
        case ITEM_SUBCLASS_WEAPON_MACE:
        case ITEM_SUBCLASS_WEAPON_MACE2:        return "Mace";
        case ITEM_SUBCLASS_WEAPON_POLEARM:      return "Polearm";
        case ITEM_SUBCLASS_WEAPON_SWORD:
        case ITEM_SUBCLASS_WEAPON_SWORD2:       return "Sword";
        case ITEM_SUBCLASS_WEAPON_STAFF:        return "Staff";
        case ITEM_SUBCLASS_WEAPON_FIST:         return "Fist Weapon";
        case ITEM_SUBCLASS_WEAPON_DAGGER:       return "Dagger";
        case ITEM_SUBCLASS_WEAPON_THROWN:       return "Thrown";
        case ITEM_SUBCLASS_WEAPON_CROSSBOW:     return "Crossbow";
        case ITEM_SUBCLASS_WEAPON_WAND:         return "Wand";
        case ITEM_SUBCLASS_WEAPON_FISHING_POLE: return "Fishing Pole";
        default:                                return "Weapon";
    }
}

char const* ArmorTypeName(uint32 subclass)
{
    switch (subclass)
    {
        case ITEM_SUBCLASS_ARMOR_CLOTH:   return "Cloth";
        case ITEM_SUBCLASS_ARMOR_LEATHER: return "Leather";
        case ITEM_SUBCLASS_ARMOR_MAIL:    return "Mail";
        case ITEM_SUBCLASS_ARMOR_PLATE:   return "Plate";
        case ITEM_SUBCLASS_ARMOR_BUCKLER:
        case ITEM_SUBCLASS_ARMOR_SHIELD:  return "Shield";
        case ITEM_SUBCLASS_ARMOR_LIBRAM:  return "Libram";
        case ITEM_SUBCLASS_ARMOR_IDOL:    return "Idol";
        case ITEM_SUBCLASS_ARMOR_TOTEM:   return "Totem";
        case ITEM_SUBCLASS_ARMOR_SIGIL:   return "Sigil";
        default:                          return "";
    }
}

char const* ItemClassName(uint32 itemClass)
{
    switch (itemClass)
    {
        case ITEM_CLASS_CONSUMABLE:  return "Consumable";
        case ITEM_CLASS_CONTAINER:   return "Container";
        case ITEM_CLASS_GEM:         return "Gem";
        case ITEM_CLASS_REAGENT:     return "Reagent";
        case ITEM_CLASS_PROJECTILE:  return "Projectile";
        case ITEM_CLASS_TRADE_GOODS: return "Trade Goods";
        case ITEM_CLASS_RECIPE:      return "Recipe";
        case ITEM_CLASS_QUIVER:      return "Quiver";
        case ITEM_CLASS_QUEST:       return "Quest Item";
        case ITEM_CLASS_KEY:         return "Key";
        case ITEM_CLASS_GLYPH:       return "Glyph";
        default:                     return "Miscellaneous";
    }
}

char const* StatName(uint32 stat)
{
    switch (stat)
    {
        case ITEM_MOD_MANA:                     return "Mana";
        case ITEM_MOD_HEALTH:                   return "Health";
        case ITEM_MOD_AGILITY:                  return "Agility";
        case ITEM_MOD_STRENGTH:                 return "Strength";
        case ITEM_MOD_INTELLECT:                return "Intellect";
        case ITEM_MOD_SPIRIT:                   return "Spirit";
        case ITEM_MOD_STAMINA:                  return "Stamina";
        case ITEM_MOD_DEFENSE_SKILL_RATING:     return "Defense Rating";
        case ITEM_MOD_DODGE_RATING:             return "Dodge Rating";
        case ITEM_MOD_PARRY_RATING:             return "Parry Rating";
        case ITEM_MOD_BLOCK_RATING:             return "Block Rating";
        case ITEM_MOD_HIT_MELEE_RATING:
        case ITEM_MOD_HIT_RANGED_RATING:
        case ITEM_MOD_HIT_SPELL_RATING:
        case ITEM_MOD_HIT_RATING:               return "Hit Rating";
        case ITEM_MOD_CRIT_MELEE_RATING:
        case ITEM_MOD_CRIT_RANGED_RATING:
        case ITEM_MOD_CRIT_SPELL_RATING:
        case ITEM_MOD_CRIT_RATING:              return "Critical Strike Rating";
        case ITEM_MOD_HASTE_MELEE_RATING:
        case ITEM_MOD_HASTE_RANGED_RATING:
        case ITEM_MOD_HASTE_SPELL_RATING:
        case ITEM_MOD_HASTE_RATING:             return "Haste Rating";
        case ITEM_MOD_RESILIENCE_RATING:        return "Resilience Rating";
        case ITEM_MOD_EXPERTISE_RATING:         return "Expertise Rating";
        case ITEM_MOD_ATTACK_POWER:             return "Attack Power";
        case ITEM_MOD_RANGED_ATTACK_POWER:      return "Ranged Attack Power";
        case ITEM_MOD_MANA_REGENERATION:        return "Mana per 5 sec";
        case ITEM_MOD_ARMOR_PENETRATION_RATING: return "Armor Penetration Rating";
        case ITEM_MOD_SPELL_POWER:              return "Spell Power";
        case ITEM_MOD_HEALTH_REGEN:             return "Health per 5 sec";
        case ITEM_MOD_SPELL_PENETRATION:        return "Spell Penetration";
        case ITEM_MOD_BLOCK_VALUE:              return "Block Value";
        default:                                return "Other Stat";
    }
}

std::string ItemTypeText(ItemTemplate const& proto)
{
    std::string out;
    char const* const slot = InventoryTypeName(proto.InventoryType);
    char const* const kind = proto.Class == ITEM_CLASS_WEAPON ? WeaponTypeName(proto.SubClass)
        : proto.Class == ITEM_CLASS_ARMOR ? ArmorTypeName(proto.SubClass) : ItemClassName(proto.Class);
    if (*slot)
        out = slot;

    if (*kind && out != kind)
    {
        if (!out.empty())
            out += ' ';

        out += kind;
    }

    return out;
}

// One short line: enough to recognise the item in a list.
std::string ItemBrief(ItemTemplate const& proto)
{
    std::string out = Acore::StringFormat("item:{} {} ({}, item level {}", proto.ItemId, proto.Name1,
        QualityName(proto.Quality), proto.ItemLevel);
    std::string const type = ItemTypeText(proto);
    if (!type.empty())
        out += ", " + type;

    if (proto.RequiredLevel > 1)
        out += Acore::StringFormat(", requires level {}", proto.RequiredLevel);

    return out + ")";
}

std::string ItemStatsText(ItemTemplate const& proto)
{
    std::string stats;
    for (uint32 i = 0; i < std::min<uint32>(proto.StatsCount, MAX_ITEM_PROTO_STATS); ++i)
    {
        if (!proto.ItemStat[i].ItemStatValue)
            continue;

        if (!stats.empty())
            stats += ", ";

        stats += Acore::StringFormat("{:+} {}", proto.ItemStat[i].ItemStatValue,
            StatName(proto.ItemStat[i].ItemStatType));
    }

    return stats;
}

// Zero for anything that is not a weapon with damage.
float WeaponDps(ItemTemplate const& proto)
{
    if (proto.Class != ITEM_CLASS_WEAPON || !proto.Delay || proto.Damage[0].DamageMax <= 0.0f)
        return 0.0f;

    return (proto.Damage[0].DamageMin + proto.Damage[0].DamageMax) / 2.0f / (proto.Delay / 1000.0f);
}

// Everything the tooltip would say that matters for advice.
std::string const& ObjectLocation(uint32 entry);
std::string NpcRef(uint32 entry);
std::string ItemRef(uint32 entry);
std::string WornComparison(Player* player, ItemTemplate const& proto);

// What using an item does and, above all, where it has to be used: many quest items only work at
// one object in the world (an altar, a forge, a brazier), which the item's use-spell names.
std::string ItemUse(ItemTemplate const& proto)
{
    std::string out;
    for (_Spell const& use : proto.Spells)
    {
        SpellInfo const* spell = use.SpellId > 0 && use.SpellTrigger == ITEM_SPELLTRIGGER_ON_USE
            ? sSpellMgr->GetSpellInfo(use.SpellId) : nullptr;
        if (!spell)
            continue;

        if (spell->RequiresSpellFocus)
        {
            // The objects that count as that place.
            std::string places;
            std::size_t found = 0;
            for (auto const& [entry, object] : *sObjectMgr->GetGameObjectTemplates())
                if (object.type == GAMEOBJECT_TYPE_SPELL_FOCUS && object.spellFocus.focusId == spell->RequiresSpellFocus
                    && !object.name.empty() && ++found <= MaxSpawnsListed)
                {
                    std::string const& location = ObjectLocation(entry);
                    places += Acore::StringFormat("{}object:{} {}{}", places.empty() ? "" : "; ", entry, object.name,
                        location.empty() ? std::string(" (not placed in the open world)") : ", " + location);
                }

            out += places.empty()
                ? std::string("  use: only works at a special object, which this database does not name\n")
                : Acore::StringFormat("  use: only works when standing at {}{}\n", places,
                      found > MaxSpawnsListed ? Acore::StringFormat(" (and {} more)", found - MaxSpawnsListed)
                                              : std::string());
        }

        for (SpellEffectInfo const& effect : spell->Effects)
        {
            if ((effect.Effect == SPELL_EFFECT_CREATE_ITEM || effect.Effect == SPELL_EFFECT_CREATE_ITEM_2)
                && effect.ItemType)
                out += "  using it creates: " + ItemRef(effect.ItemType) + "\n";
            else if (effect.Effect == SPELL_EFFECT_SUMMON && effect.MiscValue > 0
                && sObjectMgr->GetCreatureTemplate(effect.MiscValue))
                out += "  using it summons: " + NpcRef(effect.MiscValue) + "\n";
        }
    }

    if (proto.StartQuest)
        if (Quest const* quest = sObjectMgr->GetQuestTemplate(proto.StartQuest))
            out += Acore::StringFormat("  starts the quest: quest:{} {}\n", proto.StartQuest, quest->GetTitle());

    return out;
}

std::string ItemBreakdown(ItemTemplate const& proto);
std::string ItemUsedFor(ItemTemplate const& proto);
std::string ItemSetText(ItemTemplate const& proto);

std::unordered_map<uint32, std::vector<uint32>> const& VendorsByItem();
char const* RankName(uint32 rank);
std::string GatheredFrom(uint32 itemId);

std::string ItemDetails(ItemTemplate const& proto, Player* player)
{
    // The item's own facts as its entry: what it is, the level it needs and what it costs. The entry used to
    // carry only the asker's upgrade verdict, so "what level do I need to wear X" and "how much is X" got a row
    // that said "not an upgrade" and nothing else.
    std::string facts = ToLower(ItemTypeText(proto));
    if (proto.RequiredLevel > 1)
        facts += Acore::StringFormat("{}requires level {}", facts.empty() ? "" : ", ", proto.RequiredLevel);

    std::string price;
    if (auto const sold = VendorsByItem().find(proto.ItemId);
        sold != VendorsByItem().end() && !sold->second.empty() && proto.BuyPrice)
        price = Acore::StringFormat(", costs {}{} at a vendor", Coins(proto.BuyPrice),
            proto.BuyCount > 1 ? Acore::StringFormat(" for {}", proto.BuyCount) : std::string());

    std::string out = ItemBrief(proto)
        + DisplayRow(Acore::StringFormat("[[item:{}]]{}{}.", proto.ItemId, facts.empty() ? std::string() : " (" + facts + ")", price))
        + "\n";
    std::string const stats = ItemStatsText(proto);
    if (!stats.empty())
        out += "  stats: " + stats + "\n";

    if (proto.Armor)
        out += Acore::StringFormat("  armor: {}\n", proto.Armor);

    if (float const dps = WeaponDps(proto); dps > 0.0f)
        out += Acore::StringFormat("  damage: {:.0f}-{:.0f}, speed {:.2f}, {:.1f} dps\n", proto.Damage[0].DamageMin,
            proto.Damage[0].DamageMax, proto.Delay / 1000.0f, dps);

    switch (proto.Bonding)
    {
        case BIND_WHEN_PICKED_UP: out += "  binds when picked up\n"; break;
        case BIND_WHEN_EQUIPPED:  out += "  binds when equipped\n"; break;
        case BIND_WHEN_USE:       out += "  binds when used\n"; break;
        case BIND_QUEST_ITEM:     out += "  quest item\n"; break;
        default:                  break;
    }

    if (!proto.Description.empty())
        out += "  description: " + proto.Description + "\n";

    out += GatheredFrom(proto.ItemId);
    out += ItemUse(proto);
    out += ItemSetText(proto);
    out += ItemBreakdown(proto);
    out += ItemUsedFor(proto);
    // What it costs to buy, when a vendor sells it for money: with only the price a vendor PAYS for it in
    // the text, "can I afford the Grand Ice Mammoth" was answered with 2500g for a 10000g mount.
    if (auto const sold = VendorsByItem().find(proto.ItemId);
        sold != VendorsByItem().end() && !sold->second.empty() && proto.BuyPrice)
    {
        out += Acore::StringFormat("  price to BUY it from a vendor: {}{} (before reputation discounts)\n", Money(proto.BuyPrice),
            proto.BuyCount > 1 ? Acore::StringFormat(" for {}", proto.BuyCount) : std::string());
        // Whether the asker has the money, worked out here: the model compared 577g with 5000g and wrote
        // "more than enough".
        if (player)
        {
            uint32 const has = player->GetMoney();
            bool const can = has >= proto.BuyPrice;
            std::string const row = can
                ? Acore::StringFormat("You have {}: {} for it.", Coins(has), Good("enough"))
                : Acore::StringFormat("You have {}: {} for it, short by {}.", Coins(has ? has : 1), Warn("not enough"),
                      Coins(proto.BuyPrice - has));
            // A verdict that opens the answer only when the money is short: "enough" on every cheap vendor item
            // would stand in front of answers that did not ask.
            out += Acore::StringFormat("  {}the character has {} and {} afford it{}.{}\n",
                can ? "Money: " : "Verdict (worked out by the server): ", Money(has), can ? "CAN" : "CANNOT",
                can ? std::string() : " (short by " + Money(proto.BuyPrice - has) + ")", DisplayRow(row));
        }
    }

    // The classes an item is limited to (a glyph is for one class): "who can use Glyph of Dispel Magic" got the
    // recipe and no class.
    if (static_cast<int32>(proto.AllowableClass) != -1)
    {
        std::string only;
        std::size_t all = 0;
        for (uint32 cls = 1; cls < sChrClassesStore.GetNumRows(); ++cls)
            if (ChrClassesEntry const* entry = sChrClassesStore.LookupEntry(cls); entry && entry->name[LOCALE_enUS] && *entry->name[LOCALE_enUS])
            {
                ++all;
                if (proto.AllowableClass & (1u << (cls - 1)))
                    only += (only.empty() ? "" : ", ") + std::string(entry->name[LOCALE_enUS]);
            }

        if (!only.empty() && static_cast<std::size_t>(std::count(only.begin(), only.end(), ',')) + 1 < all)
            out += "  ONLY FOR THE CLASS: " + only + "\n";
    }

    // A standing the item itself asks for (a pattern sold only at Exalted): in the vendor row alone it was
    // missed, and the answer said "no reputation needed".
    if (proto.RequiredReputationFaction)
        if (FactionEntry const* faction = sFactionStore.LookupEntry(proto.RequiredReputationFaction);
            faction && faction->name[LOCALE_enUS])
            out += Acore::StringFormat("  REQUIRES REPUTATION to buy or use it: {} with {}\n",
                RankName(proto.RequiredReputationRank), faction->name[LOCALE_enUS]);

    out += proto.SellPrice ? "  what a vendor PAYS when the player sells it: " + Money(proto.SellPrice) + "\n"
                           : "  cannot be sold to vendors\n";

    uint32 const carried = player ? player->GetItemCount(proto.ItemId, false) : 0;
    uint32 const withBank = player ? player->GetItemCount(proto.ItemId, true) : 0;
    if (withBank)
        out += Acore::StringFormat("  the player has {} (equipped or in bags) and {} in the bank\n",
            carried, withBank - carried);

    return out;
}

// A holiday named in a question ("winter veil toys", "hallows end masks"): the world events that
// make it up ("Winter Veil" and "Winter Veil: Gifts"), its name, and the words that are left.
// Apostrophes and punctuation do not count.
struct HolidayMatch
{
    std::vector<uint16> Events;
    std::string         Name;
    std::string         Rest;
};

std::string HolidayWords(std::string_view text)
{
    std::string out;
    for (char const c : ToLower(text))
        if (c != '\'')
            out += std::isalnum(static_cast<unsigned char>(c)) ? c : ' ';

    return out;
}

// "Winter Veil: Gifts" and "Brewfest Building (Ironforge)" belong to the holiday before the colon
// or bracket.
std::string HolidayBase(std::string const& description)
{
    return std::string(Trim(HolidayWords(description.substr(0, description.find_first_of(":(")))));
}

HolidayMatch FindHoliday(std::string_view text)
{
    HolidayMatch out;
    std::string const words = " " + HolidayWords(text) + " ";
    GameEventMgr::GameEventDataMap const& events = sGameEventMgr->GetEventMap();
    std::string best;
    for (std::size_t id = 1; id < events.size(); ++id)
        if (std::string const base = HolidayBase(events[id].Description);
            base.size() > best.size() && words.find(" " + base + " ") != std::string::npos)
            best = base;

    if (best.empty())
        return out;

    for (std::size_t id = 1; id < events.size(); ++id)
        if (HolidayBase(events[id].Description) == best)
        {
            out.Events.push_back(static_cast<uint16>(id));
            if (out.Name.empty())
                out.Name = std::string(Trim(events[id].Description.substr(0, events[id].Description.find_first_of(":("))));
        }

    std::string rest = words;
    rest.replace(rest.find(" " + best + " "), best.size() + 2, " ");
    // What is left that only says "its things": the holiday's items are the answer.
    std::string kept;
    for (std::string_view left = rest; !left.empty();)
    {
        std::size_t const space = left.find(' ');
        std::string_view const word = left.substr(0, space);
        left.remove_prefix(space == std::string_view::npos ? left.size() : space + 1);
        static std::unordered_set<std::string_view> const generic = { "item", "items", "reward", "rewards", "thing",
            "things", "stuff", "loot", "gear", "the", "of", "for", "from", "during", "what", "which", "all", "any",
            "event", "holiday", "festival" };
        if (!word.empty() && !generic.count(word))
            kept += (kept.empty() ? "" : " ") + std::string(word);
    }

    out.Rest = kept;
    return out;
}

uint32 SpecialCost(uint32 vendor, uint32 item);
bool ClassUsesAs(uint8 cls, uint32 level, ItemTemplate const& proto);
std::string ShortSource(ItemTemplate const& proto, Player* player, bool phrase);

// An item set by its own name ("Blessed Battlegear of Undead Slaying"): its pieces, each with where it comes
// from. No piece carries the set's name, so the item search found nothing and said so.
std::string ItemSetByName(Player* player, std::string const& query)
{
    // "the X set", "set X": the word is the question's, not the name's.
    std::string wanted = ToLower(query);
    for (char const* lead : { "the ", "set ", "item set " })
        if (wanted.rfind(lead, 0) == 0)
            wanted.erase(0, std::char_traits<char>::length(lead));

    for (char const* tail : { " set", " armor set", " item set" })
        if (wanted.size() > std::char_traits<char>::length(tail)
            && wanted.compare(wanted.size() - std::char_traits<char>::length(tail), std::string::npos, tail) == 0)
            wanted.erase(wanted.size() - std::char_traits<char>::length(tail));

    if (wanted.size() < 3)
        return {};

    std::string out;
    std::size_t sets = 0;
    for (uint32 id = 0; id < sItemSetStore.GetNumRows() && sets < 2; ++id)
    {
        ItemSetEntry const* set = sItemSetStore.LookupEntry(id);
        if (!set || !set->name[LOCALE_enUS] || !*set->name[LOCALE_enUS])
            continue;

        std::string const name = ToLower(set->name[LOCALE_enUS]);
        if (name != wanted && !ContainsAllWords(name, wanted))
            continue;

        std::string pieces;
        std::size_t count = 0;
        uint32 level = 0;
        for (uint32 const itemId : set->itemId)
        {
            ItemTemplate const* proto = itemId ? sObjectMgr->GetItemTemplate(itemId) : nullptr;
            if (!proto)
                continue;

            ++count;
            level = std::max(level, proto->RequiredLevel);
            std::string const source = ShortSource(*proto, player, true);
            pieces += Acore::StringFormat("- item:{} {} (requires level {})", proto->ItemId, proto->Name1, proto->RequiredLevel)
                + DisplayRow(Acore::StringFormat("[[item:{}]] {}.", proto->ItemId, source)) + "\n";
        }

        if (!count)
            continue;

        ++sets;
        std::string const head = Acore::StringFormat("The set {} has {} pieces; the highest needs level {}.",
            set->name[LOCALE_enUS], count, level);
        out += Acore::StringFormat("Item set \"{}\" ({} pieces, the highest needs level {}); show every one:{}\n",
            set->name[LOCALE_enUS], count, level, DisplayRow(head)) + pieces;
    }

    return out;
}

// What honor points or arena points buy: they are no item, so the item lookup had nothing ("what can I buy
// with honor" was answered from memory three rounds running). From the vendors' own price lists: how many
// items, the price range, and the ones the asker's class can use at its level, the highest level first.
std::string PointsGoods(Player* player, bool arena)
{
    struct Good
    {
        ItemTemplate const* Item = nullptr;
        uint32 Vendor = 0;
        uint32 Price = 0;
    };

    std::vector<Good> goods;
    std::set<uint32> vendors;
    uint32 lowest = 0, highest = 0;
    for (auto const& [itemId, sellers] : VendorsByItem())
    {
        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemId);
        if (!proto)
            continue;

        for (uint32 const vendor : sellers)
        {
            ItemExtendedCostEntry const* cost = sItemExtendedCostStore.LookupEntry(SpecialCost(vendor, itemId));
            uint32 const price = !cost ? 0 : arena ? cost->reqarenapoints : cost->reqhonorpoints;
            // Honor alone for the honor list: what also asks for arena points belongs to the arena list.
            if (!price || (!arena && cost->reqarenapoints))
                continue;

            vendors.insert(vendor);
            lowest = lowest ? std::min(lowest, price) : price;
            highest = std::max(highest, price);
            if (std::none_of(goods.begin(), goods.end(), [proto](Good const& good) { return good.Item == proto; }))
                goods.push_back({ proto, vendor, price });
        }
    }

    char const* const name = arena ? "arena points" : "honor points";
    if (goods.empty())
        return Miss(Acore::StringFormat("No vendor on this server sells anything for {}.", name));

    // For the asker: what its class can use and its level allows, the highest level requirement first.
    std::vector<Good> mine;
    for (Good const& good : goods)
    {
        bool const wearable = good.Item->Class == ITEM_CLASS_WEAPON || good.Item->Class == ITEM_CLASS_ARMOR;
        bool const allowed = static_cast<int32>(good.Item->AllowableClass) == -1
            || (good.Item->AllowableClass & (1u << (player->getClass() - 1)));
        if (allowed && good.Item->RequiredLevel <= player->GetLevel()
            && (!wearable || ClassUsesAs(player->getClass(), player->GetLevel(), *good.Item)))
            mine.push_back(good);
    }

    std::sort(mine.begin(), mine.end(), [](Good const& a, Good const& b)
    {
        return a.Item->RequiredLevel != b.Item->RequiredLevel ? a.Item->RequiredLevel > b.Item->RequiredLevel
                                                              : a.Price > b.Price;
    });
    constexpr std::size_t MaxPointsGoods = 8;
    std::string const verdict = Acore::StringFormat("{} items are sold for {} ({} to {} points) by {} vendors; {} of them "
        "your class can use at your level.", goods.size(), name, lowest, highest, vendors.size(), mine.size());
    std::string out = "Verdict (worked out by the server): " + verdict + DisplayRow(verdict) + "\n";
    if (mine.empty())
        return out + "None of them is for this character's class and level yet.\n";

    out += Acore::StringFormat("The ones for this character, the highest level first{}:\n",
        mine.size() > MaxPointsGoods ? Acore::StringFormat(" (the first {})", MaxPointsGoods) : std::string());
    ListTotal = mine.size();
    for (std::size_t i = 0; i < std::min(mine.size(), MaxPointsGoods); ++i)
        out += Acore::StringFormat("- item:{} {} (requires level {}): {} {} at npc:{}", mine[i].Item->ItemId, mine[i].Item->Name1,
                mine[i].Item->RequiredLevel, mine[i].Price, name, mine[i].Vendor)
            + DisplayRow(Acore::StringFormat("[[item:{}]] costs {} {} at [[npc:{}]].", mine[i].Item->ItemId, mine[i].Price, name,
                  mine[i].Vendor)) + "\n";

    return out;
}

std::string LookupItem(Player* player, std::string_view query)
{
    // Honor and arena points are no items: what they buy.
    if (std::string const asked = ToLower(std::string(Trim(query)));
        player && (asked == "honor" || asked == "honor points" || asked == "honor point" || asked == "honour points"
            || asked == "arena points" || asked == "arena point"))
        return PointsGoods(player, asked.compare(0, 5, "arena") == 0);

    uint32 id = 0;
    if (ParseIdQuery(query, id))
    {
        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(id);
        return proto ? ItemDetails(*proto, player) + WornComparison(player, *proto) : IdMiss("item", id);
    }

    std::string const lowered = ToLower(query);
    if (lowered.size() < 3)
        return Miss("Give at least three characters of the item name.");

    std::vector<NameMatch> matches;
    for (auto const& [entry, proto] : *sObjectMgr->GetItemTemplateStore())
        if (!IsPlaceholderName(ToLower(proto.Name1)))
            MatchName(proto.Name1, lowered, entry, matches);

    if (matches.empty())
    {
        // "Winter veil toy": no item is called so, but the holiday has items.
        if (HolidayMatch const holiday = FindHoliday(query); !holiday.Events.empty())
            return Miss(Acore::StringFormat("No item name contains \"{}\": {} is a holiday, not part of an item's "
                "name. Call find_items with holiday \"{}\"{} to list its items.", query, holiday.Name, holiday.Name,
                holiday.Rest.empty() ? std::string() : " and name \"" + holiday.Rest + "\""));

        // Not an item: perhaps a set of items.
        if (std::string const set = ItemSetByName(player, lowered); !set.empty())
            return set;

        return NameMiss("item", query);
    }

    std::size_t total = 0;
    KeepBest(matches, total);
    std::string out = total > matches.size()
        ? Acore::StringFormat("{} items match; the {} with the closest name:\n", total, matches.size()) : std::string();
    for (NameMatch const& match : matches)
        if (ItemTemplate const* proto = sObjectMgr->GetItemTemplate(match.Id))
            out += matches.size() <= 3 ? ItemDetails(*proto, player) + WornComparison(player, *proto)
                                       : ItemBrief(*proto) + "\n";

    return out;
}

void CountItem(Item const* item, std::map<uint32, uint32>& counts)
{
    if (item)
        counts[item->GetEntry()] += item->GetCount();
}

void CountSlots(Player* player, uint8 slotBegin, uint8 slotEnd, std::map<uint32, uint32>& counts)
{
    for (uint8 slot = slotBegin; slot < slotEnd; ++slot)
        CountItem(player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot), counts);
}

void CountBags(Player* player, uint8 bagBegin, uint8 bagEnd, std::map<uint32, uint32>& counts)
{
    for (uint8 bagSlot = bagBegin; bagSlot < bagEnd; ++bagSlot)
    {
        Bag const* bag = player->GetBagByPos(bagSlot);
        if (!bag)
            continue;

        for (uint32 slot = 0; slot < bag->GetBagSize(); ++slot)
            CountItem(bag->GetItemByPos(static_cast<uint8>(slot)), counts);
    }
}

std::string DescribeContainer(char const* title, std::map<uint32, uint32> const& counts, std::string const& filter,
    std::size_t& lines)
{
    std::string out;
    for (auto const& [entry, count] : counts)
    {
        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(entry);
        if (!proto || (!filter.empty() && ToLower(proto->Name1).find(filter) == std::string::npos))
            continue;

        if (lines >= MaxInventoryLines)
        {
            out += "- (more items not listed; use the name argument)\n";
            break;
        }

        out += Acore::StringFormat("- {}x {}{}\n", count, ItemBrief(*proto),
            DisplayRow(Parts({ Acore::StringFormat("[[item:{}]]", entry), Dim(Acore::StringFormat("{}x", count)),
                Coins(proto->SellPrice * count) })));
        ++lines;
    }

    return Acore::StringFormat("{}:\n{}", title, out.empty() ? "- nothing\n" : out);
}

std::string SellCandidates(Player* player);

std::string ListInventory(Player* player, std::string_view location, std::string_view filterText)
{
    std::string const where = ToLower(Trim(location));
    std::string const filter = ToLower(Trim(filterText));
    bool const bags = where != "bank";
    bool const bank = where != "bags";
    std::size_t lines = 0;
    std::string out;

    if (bags)
    {
        std::map<uint32, uint32> counts;
        CountSlots(player, INVENTORY_SLOT_ITEM_START, INVENTORY_SLOT_ITEM_END, counts);
        CountBags(player, INVENTORY_SLOT_BAG_START, INVENTORY_SLOT_BAG_END, counts);
        out += Acore::StringFormat("Free bag slots: {}\n", player->GetFreeInventorySpace());
        out += DescribeContainer("Bags", counts, filter, lines);
    }

    if (bank)
    {
        std::map<uint32, uint32> counts;
        CountSlots(player, BANK_SLOT_ITEM_START, BANK_SLOT_ITEM_END, counts);
        CountBags(player, BANK_SLOT_BAG_START, BANK_SLOT_BAG_END, counts);
        out += DescribeContainer("Bank", counts, filter, lines);
    }

    return out;
}

// Spawns that exist only while a world event runs (a holiday's quest givers, vendors and
// decorations), or only while it does not: spawn id -> event id, negative for the latter. Read
// once from the event tables.
std::unordered_map<uint32, int16> LoadEventSpawns(char const* table)
{
    std::unordered_map<uint32, int16> out;
    if (QueryResult result = WorldDatabase.Query("SELECT guid, eventEntry FROM {}", table))
        do
        {
            Field* fields = result->Fetch();
            out[fields[0].Get<uint32>()] = fields[1].Get<int16>();
        } while (result->NextRow());

    return out;
}

bool SpawnPresent(std::unordered_map<uint32, int16> const& events, uint32 spawnId)
{
    auto const found = events.find(spawnId);
    if (found == events.end())
        return true;

    bool const running = sGameEventMgr->IsActiveEvent(static_cast<uint16>(std::abs(found->second)));
    return found->second > 0 ? running : !running;
}

// Whether a creature or object spawn is in the world now, as far as world events decide that.
std::unordered_map<uint32, int16> const& CreatureEventSpawns()
{
    static std::unordered_map<uint32, int16> const events = LoadEventSpawns("game_event_creature");
    return events;
}

std::unordered_map<uint32, int16> const& ObjectEventSpawns()
{
    static std::unordered_map<uint32, int16> const events = LoadEventSpawns("game_event_gameobject");
    return events;
}

bool CreatureSpawnPresent(uint32 spawnId)
{
    return SpawnPresent(CreatureEventSpawns(), spawnId);
}

bool ObjectSpawnPresent(uint32 spawnId)
{
    return SpawnPresent(ObjectEventSpawns(), spawnId);
}

// A quest of a world event (a holiday) can be taken only while that event runs. The game's own
// "can take quest" does not look at this: the quest giver is simply not there.
bool QuestEventRunning(Quest const& quest)
{
    uint16 const event = quest.GetEventIdForQuest();
    return !event || sGameEventMgr->IsActiveEvent(event);
}

// A world event that is not running, for telling the player why something is not there:
// "Lunar Festival (not running now; it starts in 38 days)". Empty for an event that runs.
std::string EventName(uint16 event)
{
    GameEventMgr::GameEventDataMap const& events = sGameEventMgr->GetEventMap();
    return event && event < events.size() && !events[event].Description.empty() ? events[event].Description
                                                                                 : std::string("a world event");
}

// Seconds until an event that is not running starts again; 0 when that cannot be told.
time_t EventStartsIn(GameEventData const& data)
{
    time_t const now = GameTime::GetGameTime().count();
    if (data.Start > now)
        return data.Start - now;

    if (data.Occurence && (!data.End || now < data.End))
        return time_t(data.Occurence) * MINUTE - ((now - data.Start) % (time_t(data.Occurence) * MINUTE));

    return 0;
}

std::string EventWhen(uint16 event)
{
    GameEventMgr::GameEventDataMap const& events = sGameEventMgr->GetEventMap();
    if (!event || event >= events.size() || sGameEventMgr->IsActiveEvent(event))
        return {};

    // The start is worked out from the event's own dates: the event manager's "next check" is a
    // polling delay, capped, and not the start for every kind of event.
    time_t const seconds = EventStartsIn(events[event]);
    std::string const start = !seconds ? std::string()
        : seconds < 2 * DAY ? Acore::StringFormat("; it starts in {} hours", std::max<time_t>(1, seconds / HOUR))
                            : Acore::StringFormat("; it starts in {} days", seconds / DAY);
    return EventName(event) + " (not running now" + start + ")";
}

// The world event that keeps a creature or an object out of the world right now: one of its spawns
// belongs to an event that is not running. Worked out when a lookup about that very thing finds
// none of it present, from what the server already holds (its spawn list and the event tables read
// for CreatureSpawnPresent): a pass over the spawns, no query. A query that fails aborts the whole
// server, so nothing here asks the database by column names.
uint16 EventKeepingAway(bool creature, uint32 entry)
{
    auto const waiting = [](std::unordered_map<uint32, int16> const& events, uint32 spawnId) -> uint16
    {
        auto const found = events.find(spawnId);
        return found != events.end() && found->second > 0
            && !sGameEventMgr->IsActiveEvent(static_cast<uint16>(found->second)) ? static_cast<uint16>(found->second) : 0;
    };

    if (creature)
    {
        for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
            if (data.id == entry || data.id2 == entry || data.id3 == entry)
                if (uint16 const event = waiting(CreatureEventSpawns(), spawnId))
                    return event;
    }
    else
        for (auto const& [spawnId, data] : sObjectMgr->GetAllGOData())
            if (data.id == entry)
                if (uint16 const event = waiting(ObjectEventSpawns(), spawnId))
                    return event;

    return 0;
}

std::string AreaName(uint32 areaId)
{
    AreaTableEntry const* area = sAreaTableStore.LookupEntry(areaId);
    return area && area->area_name[LOCALE_enUS] ? area->area_name[LOCALE_enUS] : "";
}

// A place by name, written the same way in every lookup: "Tanaris (Gadgetzan)", the zone alone when
// the spot has no part of its own, the map's name where there is no zone (inside an instance).
std::string PlaceName(uint32 mapId, uint32 zoneId, uint32 areaId)
{
    std::string place = AreaName(zoneId);
    if (place.empty())
    {
        MapEntry const* map = sMapStore.LookupEntry(mapId);
        return map && map->name[LOCALE_enUS] ? map->name[LOCALE_enUS] : "unknown map";
    }

    std::string const area = AreaName(areaId);
    if (!area.empty() && area != place)
        place += " (" + area + ")";

    return place;
}

// " [[loc:440:51.2:28.6]]": the position as the zone map shows it (zone id, x, y), or nothing for
// places without a zone map.
std::string ZoneCoordinates(uint32 zoneId, float x, float y)
{
    if (!zoneId)
        return {};

    float const worldX = x;
    MapToZone(x, y, zoneId);
    if (x == worldX || x < 0.0f || x > 100.0f || y < 0.0f || y > 100.0f)
        return {};

    // Written as the marker the model is asked to copy, so the place becomes a link the player can click.
    return Acore::StringFormat(" [[loc:{}:{:.1f}:{:.1f}]]", zoneId, x, y);
}

// The same text for a tooltip: " [[loc:47:37.2:71.5]]" becomes " 37.2, 71.5".
std::string PlainLocation(std::string text)
{
    constexpr std::string_view open = " [[loc:";
    for (std::size_t at = text.find(open); at != std::string::npos; at = text.find(open, at))
    {
        std::size_t const close = text.find("]]", at);
        std::size_t const zoneEnd = text.find(':', at + open.size());
        if (close == std::string::npos || zoneEnd == std::string::npos || zoneEnd > close)
            break;

        std::string coordinates = text.substr(zoneEnd + 1, close - zoneEnd - 1);
        std::size_t const separator = coordinates.find(':');
        if (separator != std::string::npos)
            coordinates.replace(separator, 1, ", ");

        text.replace(at, close + 2 - at, " " + coordinates);
    }

    return text;
}

// The dungeon or raid whose encounters include killing this creature, by name; empty when none
// does. Built once from the encounter lists of every instance map.
std::string EncounterDungeon(uint32 entry)
{
    static std::unordered_map<uint32, std::string> const byBoss = []
    {
        std::unordered_map<uint32, std::string> out;
        for (uint32 i = 0; i < sMapStore.GetNumRows(); ++i)
        {
            MapEntry const* map = sMapStore.LookupEntry(i);
            if (!map || !map->Instanceable() || !map->name[LOCALE_enUS])
                continue;

            for (uint32 difficulty = 0; difficulty < MAX_DIFFICULTY; ++difficulty)
                if (DungeonEncounterList const* encounters =
                        sObjectMgr->GetDungeonEncounterList(map->MapID, Difficulty(difficulty)))
                    for (DungeonEncounter const* encounter : *encounters)
                        if (encounter->creditType == ENCOUNTER_CREDIT_KILL_CREATURE)
                            out.emplace(encounter->creditEntry, map->name[LOCALE_enUS]);
        }

        return out;
    }();

    auto const found = byBoss.find(entry);
    return found == byBoss.end() ? std::string() : found->second;
}

// Whether a creature stands somewhere in the world (defined with the spawn index further down).
bool HasSpawn(uint32 entry);

// The creatures whose kill counts as a kill of another one: a quest often asks for an invisible
// stand-in ("Kill Credit: ...") and the creatures to fight are the ones that give credit for it.
std::vector<uint32> const& KillCreditGivers(uint32 entry)
{
    static std::unordered_map<uint32, std::vector<uint32>> const givers = []
    {
        std::unordered_map<uint32, std::vector<uint32>> out;
        for (auto const& [id, creature] : *sObjectMgr->GetCreatureTemplates())
            for (uint32 const credit : creature.KillCredit)
                if (credit && credit != id)
                    out[credit].push_back(id);

        for (auto& [credit, list] : out)
            std::sort(list.begin(), list.end());

        return out;
    }();
    static std::vector<uint32> const none;
    auto const found = givers.find(entry);
    return found == givers.end() ? none : found->second;
}

// Who brings a creature out that has no spawn of its own: the creatures (positive) and objects
// (negative) whose script summons it. Read once from the scripts table.
std::vector<int32> const& Summoners(uint32 entry)
{
    static std::unordered_map<uint32, std::vector<int32>> const summoners = []
    {
        std::unordered_map<uint32, std::vector<int32>> out;
        QueryResult result = WorldDatabase.Query("SELECT source_type, entryorguid, action_param1 FROM smart_scripts "
            "WHERE action_type = 12 AND source_type IN (0, 1)");
        if (!result)
            return out;

        do
        {
            Field* fields = result->Fetch();
            bool const object = fields[0].Get<uint32>() == 1;
            int32 source = fields[1].Get<int32>();
            uint32 const summoned = fields[2].Get<uint32>();
            // A negative source is one spawn, not a kind of creature or object.
            if (source < 0)
            {
                if (object)
                {
                    GameObjectData const* data = sObjectMgr->GetGameObjectData(static_cast<uint32>(-source));
                    source = data ? static_cast<int32>(data->id) : 0;
                }
                else
                {
                    CreatureData const* data = sObjectMgr->GetCreatureData(static_cast<uint32>(-source));
                    source = data ? static_cast<int32>(data->id) : 0;
                }
            }

            if (!source || !summoned || (!object && static_cast<uint32>(source) == summoned))
                continue;

            std::vector<int32>& list = out[summoned];
            int32 const key = object ? -source : source;
            if (std::find(list.begin(), list.end(), key) == list.end())
                list.push_back(key);
        } while (result->NextRow());

        return out;
    }();
    static std::vector<int32> const none;
    auto const found = summoners.find(entry);
    return found == summoners.end() ? none : found->second;
}

// Where a creature spawns, e.g. "Tanaris (Gadgetzan) 51.2, 28.6"; empty when it has no static spawn.
// Cached: spawn data does not change while the server runs, and the scan is long.
std::string const& NpcLocation(uint32 entry)
{
    static std::unordered_map<uint32, std::string> cache;
    auto const cached = cache.find(entry);
    if (cached != cache.end())
        return cached->second;

    std::vector<std::string> places;
    std::vector<std::string> seen;
    std::size_t spawns = 0;
    for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
    {
        if (data.id != entry && data.id2 != entry && data.id3 != entry)
            continue;

        ++spawns;
        if (places.size() >= MaxSpawnsListed)
            continue;

        uint32 zoneId = 0;
        uint32 areaId = 0;
        sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, data.mapid, data.posX, data.posY, data.posZ);
        std::string place = PlaceName(data.mapid, zoneId, areaId);

        // One entry per named place, with the map coordinates of its first spawn.
        if (std::find(seen.begin(), seen.end(), place) != seen.end())
            continue;

        seen.push_back(place);
        places.push_back(place + ZoneCoordinates(zoneId, data.posX, data.posY));
    }

    std::string text;
    for (std::string const& place : places)
        text += (text.empty() ? "" : "; ") + place;

    if (spawns > MaxSpawnsListed)
        text += Acore::StringFormat(" ({} spawns in total)", spawns);

    // A boss that a dungeon's script brings in has no spawn of its own, but the dungeon's list of
    // encounters names it: that is where it is.
    if (text.empty())
        if (std::string const dungeon = EncounterDungeon(entry); !dungeon.empty())
            text = dungeon + " (inside the dungeon; a boss that appears during the run, so it has no map position)";

    // Still nowhere: it is a stand-in that other creatures give credit for, or something a creature
    // or an object brings out. Where those are is where to go. (One step only: no chains.)
    static bool nested = false;
    if (text.empty() && !nested)
    {
        nested = true;
        for (uint32 const giver : KillCreditGivers(entry))
            if (std::string const there = NpcLocation(giver); !there.empty())
            {
                CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(giver);
                text = Acore::StringFormat("{} (it has no spawn of its own: killing npc:{} {} there counts for it)",
                    there, giver, creature ? creature->Name : std::string());
                break;
            }

        if (text.empty())
            for (int32 const summoner : Summoners(entry))
            {
                std::string const there = summoner > 0 ? NpcLocation(static_cast<uint32>(summoner))
                                                       : ObjectLocation(static_cast<uint32>(-summoner));
                if (there.empty())
                    continue;

                CreatureTemplate const* creature = summoner > 0 ? sObjectMgr->GetCreatureTemplate(summoner) : nullptr;
                GameObjectTemplate const* object = summoner < 0 ? sObjectMgr->GetGameObjectTemplate(-summoner) : nullptr;
                text = Acore::StringFormat("{} (it has no spawn of its own: {}:{} {} there brings it out)", there,
                    summoner > 0 ? "npc" : "object", std::abs(summoner),
                    creature ? creature->Name : object ? object->name : std::string());
                break;
            }

        nested = false;
    }

    return cache.emplace(entry, std::move(text)).first->second;
}

std::string NpcRoles(uint32 flags)
{
    static std::pair<uint32, char const*> const roles[] =
    {
        { UNIT_NPC_FLAG_QUESTGIVER, "quest giver" },
        { UNIT_NPC_FLAG_VENDOR_MASK | UNIT_NPC_FLAG_VENDOR_FOOD, "vendor" },
        { UNIT_NPC_FLAG_REPAIR, "repairs" },
        { UNIT_NPC_FLAG_TRAINER_CLASS, "class trainer" },
        { UNIT_NPC_FLAG_TRAINER_PROFESSION, "profession trainer" },
        { UNIT_NPC_FLAG_FLIGHTMASTER, "flight master" },
        { UNIT_NPC_FLAG_INNKEEPER, "innkeeper" },
        { UNIT_NPC_FLAG_BANKER, "banker" },
        { UNIT_NPC_FLAG_AUCTIONEER, "auctioneer" },
        { UNIT_NPC_FLAG_STABLEMASTER, "stable master" },
        { UNIT_NPC_FLAG_BATTLEMASTER, "battlemaster" }
    };

    std::string out;
    for (auto const& [mask, name] : roles)
        if (flags & mask)
            out += (out.empty() ? "" : ", ") + std::string(name);

    return out;
}

std::string LevelText(CreatureTemplate const& creature)
{
    std::string out = creature.minlevel == creature.maxlevel ? std::to_string(creature.minlevel)
        : Acore::StringFormat("{}-{}", creature.minlevel, creature.maxlevel);
    switch (creature.rank)
    {
        case CREATURE_ELITE_ELITE:     return out + " elite";
        case CREATURE_ELITE_RAREELITE: return out + " rare elite";
        case CREATURE_ELITE_WORLDBOSS: return out + " boss";
        case CREATURE_ELITE_RARE:      return out + " rare";
        default:                       return out;
    }
}

// Where a creature is, as the two place parts of a row: the waypoint that goes in front (its
// nearest spawn on the character's map) or, for one on another map, the place that goes after the
// link. Both empty when it has no spawn in the open world.
struct RowPlace
{
    std::string Way;
    std::string Where;
    float       Distance = 1.0e9f; // to the nearest spawn on the character's map
};
RowPlace CreaturePlace(uint32 entry);
bool HasSpawn(uint32 creatureEntry);
RowPlace ObjectPlace(uint32 entry);

// The first NPC a quest relation (who gives, who takes) names for a quest, or 0.
template <class Relations>
uint32 FirstQuestNpc(Relations const* relations, uint32 questId)
{
    for (auto const& [creature, quest] : *relations)
        if (quest == questId)
            return creature;

    return 0;
}

std::string ClassNameOf(uint8 classId);

// Who a class or faction quest is for: " (only for: Mage)", " (Horde only)".
std::string QuestFor(Quest const& quest)
{
    std::string classes;
    if (uint32 const mask = quest.GetRequiredClasses())
        for (uint8 id = 1; id < MAX_CLASSES; ++id)
            if (mask & (1u << (id - 1)))
                if (std::string const name = ClassNameOf(id); !name.empty())
                    classes += (classes.empty() ? "" : ", ") + name;

    std::string side;
    if (uint32 const races = quest.GetAllowableRaces())
    {
        // Race masks of the two sides. A quest for some races of one side names them.
        std::string names;
        for (uint8 id = 1; id <= RACE_DRAENEI; ++id)
            if (races & (1u << (id - 1)))
                if (ChrRacesEntry const* race = sChrRacesStore.LookupEntry(id); race && race->name[LOCALE_enUS])
                    names += (names.empty() ? "" : ", ") + std::string(race->name[LOCALE_enUS]);

        side = !(races & 1101u) ? ((races & 690u) == 690u ? "Horde only" : "only for these races: " + names)
             : !(races & 690u) ? ((races & 1101u) == 1101u ? "Alliance only" : "only for these races: " + names)
             : "";
    }

    if (classes.empty() && side.empty())
        return {};

    return " (" + (classes.empty() ? side : "only for: " + classes + (side.empty() ? "" : ", " + side)) + ")";
}

// Where the character stands with a quest, in the one set of words every lookup uses: "done",
// "in the log, ready to hand in", "in the log, in progress", "in the log, failed", "can be picked
// up now", "not for this character's race or class", "not yet: ...".
std::string StageStatus(Player* player, Quest const& quest, bool& done, bool& open);

// Where a character stands with a quest, worked out from the game's data. Everything that shows or
// ranks a quest decides on this, never on the sentence StageStatus writes for the model.
enum class QuestStage : uint8
{
    Done, Ready, InProgress, Failed, EventAway, Available, WrongClass, NeedsLevel, NeedsEarlier, Other
};
QuestStage StageOf(Player* player, Quest const& quest);
// The item a quest starts from when nobody gives it (the Mages Deck starts "Mages Deck"), and whether
// the character lacks it: such a quest cannot be picked up without the item in the bags.
uint32 QuestStartItem(uint32 questId);
bool LacksStartItem(Player* player, uint32 questId);
inline bool InLog(QuestStage stage)
{
    return stage == QuestStage::Ready || stage == QuestStage::InProgress || stage == QuestStage::Failed;
}

// The one row part for a quest's stage.
std::string StagePart(QuestStage stage, Quest const& quest);

// Why a quest is not for the character, in a row: its side, its race or its class.
inline std::string NotForPart(Player* player, Quest const& quest)
{
    if (player && !player->SatisfyQuestRace(&quest, false))
    {
        uint32 const races = quest.GetAllowableRaces();
        bool const otherSide = player->GetTeamId() == TEAM_ALLIANCE ? !(races & 1101u) : !(races & 690u);
        return Bad(otherSide ? (player->GetTeamId() == TEAM_ALLIANCE ? "Horde only" : "Alliance only")
                             : "not for your race");
    }

    std::string classes;
    if (uint32 const mask = quest.GetRequiredClasses())
        for (uint8 id = 1; id < MAX_CLASSES; ++id)
            if (mask & (1u << (id - 1)))
                if (std::string const name = ClassNameOf(id); !name.empty())
                    classes += (classes.empty() ? "" : ", ") + name;

    return Bad(classes.empty() ? std::string("cannot take") : classes + " only");
}

// A quest's level for this character, or "scales" for one that follows the character's level.
std::string QuestLevelText(Player* player, Quest const& quest);

// True when the character has finished a quest that follows this one in its chain.
bool LaterStageDone(Player* player, uint32 questId);

// The row for the NPC who gives or takes a quest: "[>]  [npc]  gives the quest".
std::string QuestNpcRow(uint32 npc, char const* role);

std::string NpcDetails(CreatureTemplate const& creature, bool row = false)
{
    std::string out = Acore::StringFormat("npc:{} {}", creature.Entry, creature.Name);
    if (!creature.SubName.empty())
        out += " <" + creature.SubName + ">";

    out += ", level " + LevelText(creature);
    std::string const roles = NpcRoles(creature.npcflag);
    if (!roles.empty())
        out += ", " + roles;

    std::string const& location = NpcLocation(creature.Entry);

    // Asked about by name and not in the world now: a holiday's NPC says so, with the holiday and
    // when it starts, instead of looking like someone who can be walked up to.
    // (No spawn present in the open world: neither a waypoint nor a place comes back for it.)
    RowPlace const place = row ? CreaturePlace(creature.Entry) : RowPlace();
    uint16 const away = row && place.Way.empty() && place.Where.empty() ? EventKeepingAway(true, creature.Entry) : 0;
    if (away)
        out += Acore::StringFormat(", NOT in the world now: only during {}{}", EventWhen(away),
            location.empty() ? std::string() : "; then found in " + location);
    else
        out += location.empty() ? ", no fixed spawn (summoned or scripted)" : ", found in " + location;

    // Only a lookup about the NPC itself shows it as an entry; elsewhere this text is a heading.
    if (row)
        out += DisplayRow(Parts({ place.Way, Acore::StringFormat("[[npc:{}]]", creature.Entry),
            Dim(roles.empty() ? "level " + LevelText(creature) : MainRole(roles)), place.Where,
            away ? Warn(EventName(away) + ", not running") : std::string() }));

    return out + "\n";
}

bool IsPlaceholderNpc(std::string const& name);
bool IsPlaceholderName(std::string const& lowered);

std::string LookupNpc(std::string_view query)
{
    uint32 id = 0;
    if (ParseIdQuery(query, id))
    {
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(id);
        return creature ? NpcDetails(*creature, true) : IdMiss("NPC", id);
    }

    std::string const lowered = ToLower(query);
    if (lowered.size() < 3)
        return Miss("Give at least three characters of the NPC name.");

    std::vector<NameMatch> matches;
    // By name first; what an NPC is called under its name ("Weapon Master", "Riding Trainer") counts
    // when no name matches. Developer placeholders ("[UNUSED] ...") are not NPCs a player can meet.
    std::vector<NameMatch> titled;
    for (auto const& [entry, creature] : *sObjectMgr->GetCreatureTemplates())
    {
        if (IsPlaceholderNpc(creature.Name))
            continue;

        MatchName(creature.Name, lowered, entry, matches);
        if (creature.SubName.empty())
            continue;

        // Only one that stands somewhere: a title is shared by many unused templates.
        std::size_t const before = titled.size();
        MatchName(creature.SubName, lowered, entry, titled);
        if (titled.size() > before)
            if (!HasSpawn(entry))
                titled.pop_back();
    }

    // "Weapon Master" is both a title and part of other names: both count.
    for (NameMatch const& match : titled)
        if (std::none_of(matches.begin(), matches.end(), [&match](NameMatch const& m) { return m.Id == match.Id; }))
            matches.push_back(match);

    if (matches.empty())
        return NameMiss("NPC", query);

    std::size_t total = 0;
    KeepBest(matches, total);
    std::string out = total > matches.size()
        ? Acore::StringFormat("{} NPCs match; the {} with the closest name:\n", total, matches.size()) : std::string();
    for (NameMatch const& match : matches)
        if (CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(match.Id))
            out += NpcDetails(*creature, true);

    return out;
}

// Developer and script helpers that are spawned in the world but are not NPCs a player deals with.
bool IsPlaceholderNpc(std::string const& name)
{
    std::string const lowered = ToLower(name);
    for (char const* marker : { "[dnd]", "(dnd)", "[ph]", "[unused]", "[not used]", "dnd ", " trigger", " bunny", " credit",
                                 "practice dummy" })
        if (lowered.find(marker) != std::string::npos)
            return true;

    return false;
}

// "north-east" and so on, from the player to a point. In this game +x is north and +y is west.
char const* CompassDirection(float dx, float dy)
{
    static char const* const names[] = { "north", "north-west", "west", "south-west", "south", "south-east",
                                         "east", "north-east" };
    float const angle = std::atan2(dy, dx); // 0 = north, counter-clockwise towards west
    int const sector = static_cast<int>(std::floor(angle / (M_PI / 4.0) + 0.5));
    return names[(sector % 8 + 8) % 8];
}

// A level or level range set against the character's own, in words: " (2 below the character)",
// " (the same as the character)", " (1 to 3 above the character)". A model asked "which are above
// my level" gets this wrong when it has to compare the numbers itself.
std::string LevelVersus(Player* player, uint32 low, uint32 high)
{
    if (!player || !low)
        return {};

    uint32 const own = player->GetLevel();
    high = std::max(low, high);
    if (low > own)
        return low == high ? Acore::StringFormat(" ({} above the character)", low - own)
                           : Acore::StringFormat(" ({} to {} above the character)", low - own, high - own);
    if (high < own)
        return low == high ? Acore::StringFormat(" ({} below the character)", own - high)
                           : Acore::StringFormat(" ({} to {} below the character)", own - high, own - low);
    return low == high ? " (the same as the character)" : " (the character is inside this range)";
}

std::string StringArgument(nlohmann::json const& arguments, char const* key);
bool BoolArgument(nlohmann::json const& arguments, char const* key);

struct SpawnPoint;
std::string Where(Player* player, SpawnPoint const& point);
std::string PlaceTextLink(std::string const& place);
std::string Waypoint(Player* player, SpawnPoint const& point);
std::string NearbyPlace(uint32 zoneId, uint32 areaId, float x, float y, float distance, char const* direction,
    std::string const& part = {});
std::string LabelledPlace(uint32 zoneId, float x, float y, std::string_view label);
bool IsOpenWorldMap(uint32 mapId);
std::string PointText(Player* player, uint32 map, float x, float y, float z);
std::string PointWaypoint(Player* player, uint32 map, float x, float y, float z);
std::string PointWhere(Player* player, uint32 map, float x, float y, float z);
std::string PlaceLink(SpawnPoint const& point);
std::string PlaceLinkAt(uint32 map, float x, float y, float z);


// The tag of a row for an entry of a source list, or nothing when the list is only read as text.
std::string SourceRow(std::string const& row);

// "north-west" -> "NW", for rows.
char const* ShortDirection(std::string_view direction)
{
    static std::pair<std::string_view, char const*> const shortNames[] =
    {
        { "north-west", "NW" }, { "north-east", "NE" }, { "south-west", "SW" }, { "south-east", "SE" },
        { "north", "N" }, { "south", "S" }, { "west", "W" }, { "east", "E" }
    };

    for (auto const& [word, letters] : shortNames)
        if (direction == word)
            return letters;

    return "";
}

bool InOtherSideTown(Player* player, GameObjectData const& object);
// Whether a point lies in a zone made for far higher levels than this one (Thorium Point, level 43 and
// up, for a level 4 in Coldridge Valley): "nearest" in a straight line goes over mountains to it.
bool FarAboveLevel(uint32 map, float x, float y, float z, uint32 level);
bool InOtherSideTown(Player* player, uint32 map, float x, float y, float z, bool camps = false);

// The spell focus objects a player can ask for by kind: "where is a forge" is no NPC.
constexpr uint32 FocusAnvil = 1;
constexpr uint32 FocusForge = 3;
constexpr uint32 FocusCookingFire = 4;

// The nearest mailboxes, or with focus the nearest spell focus objects of that kind (a forge, an
// anvil, a cooking fire). They are game objects, which the search for NPCs cannot see. With a zone
// (and a town in it) named: the ones in that place, wherever the character stands.
std::string NearestMailboxes(Player* player, AreaTableEntry const* inZone = nullptr,
    AreaTableEntry const* inTown = nullptr, uint32 focus = 0)
{
    std::string const kind = focus == FocusForge ? "forge" : focus == FocusAnvil ? "anvil"
        : focus == FocusCookingFire ? "cooking fire" : "mailbox";
    std::string const kinds = focus ? kind + "s" : "mailboxes";
    constexpr std::size_t MaxMailboxesListed = 3;
    std::vector<std::pair<float, GameObjectData const*>> boxes;
    for (auto const& [spawnId, data] : sObjectMgr->GetAllGOData())
    {
        if (inZone ? data.mapid != inZone->mapid : !OnPlayersLand(player, data.mapid, data.posX, data.posY))
            continue;

        GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(data.id);
        if (!object || (focus ? object->type != GAMEOBJECT_TYPE_SPELL_FOCUS || object->spellFocus.focusId != focus
                              : object->type != GAMEOBJECT_TYPE_MAILBOX))
            continue;

        if (inZone)
        {
            uint32 zoneId = 0;
            uint32 areaId = 0;
            sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, data.mapid, data.posX, data.posY, data.posZ);
            AreaTableEntry const* area = sAreaTableStore.LookupEntry(areaId);
            if (zoneId != inZone->ID
                || (inTown && areaId != inTown->ID && !(area && area->zone == inTown->ID)))
                continue;
        }

        // Measured from the character when it is on that map; otherwise only the place is said.
        float const distance = OnPlayersLand(player, data.mapid, data.posX, data.posY)
            ? player->GetDistance(data.posX, data.posY, data.posZ) : 0.0f;
        boxes.push_back({ distance, &data });
    }

    std::sort(boxes.begin(), boxes.end(),
        [](auto const& left, auto const& right) { return left.first < right.first; });
    // Those in a zone made for far higher levels after the rest (a forge at Thorium Point for a level 4).
    std::stable_partition(boxes.begin(), boxes.end(), [player](auto const& box)
    {
        return !FarAboveLevel(box.second->mapid, box.second->posX, box.second->posY, box.second->posZ,
            player->GetLevel());
    });

    // One per part of a zone, and none in the other faction's towns.
    uint32 const hostileTeam = player->GetTeamId() == TEAM_ALLIANCE ? AREATEAM_HORDE : AREATEAM_ALLY;
    std::vector<uint32> areas;
    std::string lines;
    for (auto const& [distance, data] : boxes)
    {
        if (areas.size() >= MaxMailboxesListed)
            break;

        uint32 zoneId = 0;
        uint32 areaId = 0;
        sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, data->mapid, data->posX, data->posY, data->posZ);
        AreaTableEntry const* zone = sAreaTableStore.LookupEntry(zoneId);
        AreaTableEntry const* subzone = sAreaTableStore.LookupEntry(areaId);
        if ((zone && zone->team == hostileTeam) || (subzone && subzone->team == hostileTeam)
            || std::find(areas.begin(), areas.end(), areaId) != areas.end() || InOtherSideTown(player, *data))
            continue;

        areas.push_back(areaId);
        GameObjectTemplate const* const object = sObjectMgr->GetGameObjectTemplate(data->id);
        std::string const place = PlaceName(data->mapid, zoneId, areaId);

        if (!OnPlayersLand(player, data->mapid, data->posX, data->posY))
        {
            // Elsewhere in the world: where it is, no distance from the character.
            lines += Acore::StringFormat("- object:{} {}, {}{}{}\n", data->id, object->name, place,
                ZoneCoordinates(zoneId, data->posX, data->posY),
                DisplayRow(Parts({ Acore::StringFormat("[[object:{}]]", data->id),
                    place + ZoneCoordinates(zoneId, data->posX, data->posY),
                    ToLower(object->name) == ToLower(kind) ? std::string() : Dim(kind) })));
            continue;
        }

        char const* const direction =
            CompassDirection(data->posX - player->GetPositionX(), data->posY - player->GetPositionY());
        lines += Acore::StringFormat("- object:{} {}, {:.0f} yards {}, {}{}{}\n", data->id, object->name, distance, direction,
            place, ZoneCoordinates(zoneId, data->posX, data->posY),
            DisplayRow(Parts({ NearbyPlace(zoneId, areaId, data->posX, data->posY, distance, direction),
                Acore::StringFormat("[[object:{}]]", data->id),
                ToLower(object->name) == ToLower(kind) ? std::string() : Dim(kind),
                AreaName(zoneId).empty()
                    ? Dim(Acore::StringFormat("{:.0f} yd {}", distance, ShortDirection(direction))) : std::string() })));
    }

    if (lines.empty())
    {
        if (inZone)
            return Miss(Acore::StringFormat("Verdict (worked out by the server): no {} the character can use is "
                "placed in {}; every one there was checked, so do not name one from memory. Say that.", kind,
                (inTown ? inTown : inZone)->area_name[LOCALE_enUS]));

        return Acore::StringFormat("No {} the character can use is placed on this continent or map; every one on it "
                                   "was checked, so do not name one from memory.", kind);
    }

    if (inZone)
        return Acore::StringFormat("The {} in {} ({} listed):\n", kinds,
            (inTown ? inTown : inZone)->area_name[LOCALE_enUS], areas.size()) + lines;

    return Acore::StringFormat("The {} nearest to the player's current position ({} listed, closest first; one in a zone made for far "
        "higher levels than the character's comes last, though it may be nearer in a straight line):\n",
        kinds, areas.size()) + lines;
}

std::unordered_map<uint32, std::vector<uint32>> const& VendorsByItem();

// The vendors nearest to the player that sell an item whose name has all the words asked for
// ("water", "arrow", "fishing pole"): checked against what each vendor really stocks, so "who
// sells X near me" is not answered with a vendor that merely sounds right.
std::string FindNearby(Player* player, nlohmann::json const& arguments);

// Whether an item is what "sells" asks for. A word that names a kind of goods is matched on what
// the item is: "water" is anything to drink (Morning Glory Dew has no "water" in its name), "mount"
// is a mount, not Mountain Silversage. Anything else is matched on the words of the item's name.
bool SoldMatches(ItemTemplate const& proto, std::string const& words)
{
    std::string const name = ToLower(proto.Name1);
    if (name.empty() || IsPlaceholderName(name))
        return false;

    auto const is = [&words](std::initializer_list<char const*> kinds)
    {
        return std::any_of(kinds.begin(), kinds.end(), [&words](char const* kind) { return words == kind; });
    };
    auto const used = [&proto](uint32 category)
    {
        return proto.Class == ITEM_CLASS_CONSUMABLE && std::any_of(std::begin(proto.Spells), std::end(proto.Spells),
            [category](auto const& use) { return use.SpellId > 0 && use.SpellCategory == category; });
    };

    // Something to drink for mana: wine and ale share the drinks' category, but only make drunk
    // (a Bottle of Pinot Noir was listed as water).
    if (is({ "water", "drink", "drinks" }))
        return used(59) && std::none_of(std::begin(proto.Spells), std::end(proto.Spells), [](auto const& use)
        {
            SpellInfo const* spell = use.SpellId > 0 ? sSpellMgr->GetSpellInfo(use.SpellId) : nullptr;
            return spell && spell->HasEffect(SPELL_EFFECT_INEBRIATE);
        });

    if (is({ "food" }))
        return used(11);

    if (is({ "ammo", "ammunition" }))
        return proto.Class == ITEM_CLASS_PROJECTILE;

    if (is({ "mount", "mounts" }))
        return proto.Class == ITEM_CLASS_MISC && proto.SubClass == ITEM_SUBCLASS_JUNK_MOUNT;

    if (is({ "bag", "bags" }))
        return proto.Class == ITEM_CLASS_CONTAINER && proto.SubClass == 0;

    if (is({ "wand", "wands" }))
        return proto.Class == ITEM_CLASS_WEAPON && proto.SubClass == ITEM_SUBCLASS_WEAPON_WAND;

    if (is({ "potion", "potions" }))
        return proto.Class == ITEM_CLASS_CONSUMABLE && proto.SubClass == ITEM_SUBCLASS_POTION;

    if (is({ "bandage", "bandages" }))
        return proto.Class == ITEM_CLASS_CONSUMABLE && proto.SubClass == ITEM_SUBCLASS_BANDAGE;

    if (!ContainsAllWords(name, words))
        return false;

    // "Recipe: Mega Mammoth Meal" is not what someone asking for a meal wants to buy.
    // The words then have to be about the recipe itself ("recipe", "pattern", "plans").
    std::size_t const colon = name.find(':');
    return proto.Class != ITEM_CLASS_RECIPE || colon == std::string::npos
        || name.compare(0, colon, words.substr(0, std::min(words.size(), colon))) == 0
        || words.find(name.substr(0, colon)) != std::string::npos;
}

// What was asked for with the plural endings taken off its words: "toys" gives "toy", "boxes" gives
// "boxe" and "box". Words of three letters or fewer stay as they are. Only forms that differ from
// the request, so the list is empty for "toy". Tried when the words as asked match nothing: items
// are named in the singular ("Toy Train Set").
std::vector<std::string> SingularForms(std::string const& words)
{
    std::vector<std::string> forms;
    for (std::string_view const ending : { std::string_view("s"), std::string_view("es") })
    {
        std::string form;
        std::string_view rest = words;
        while (!rest.empty())
        {
            std::size_t const space = rest.find(' ');
            std::string_view word = rest.substr(0, space);
            rest.remove_prefix(space == std::string_view::npos ? rest.size() : space + 1);
            if (word.size() > 3 && word.substr(word.size() - ending.size()) == ending)
                word.remove_suffix(ending.size());

            if (!word.empty())
                form += (form.empty() ? "" : " ") + std::string(word);
        }

        if (form != words && std::find(forms.begin(), forms.end(), form) == forms.end())
            forms.push_back(form);
    }

    return forms;
}

// What a vendor asks for an item when it is not (only) gold: the id of its extended cost, or 0.
uint32 SpecialCost(uint32 vendor, uint32 item)
{
    if (VendorItemData const* stock = sObjectMgr->GetNpcVendorItemList(vendor))
        for (VendorItem const* sold : stock->m_items)
            if (sold && sold->item == item)
                return sold->ExtendedCost;

    return 0;
}

bool SpecialCurrency(uint32 vendor, uint32 item)
{
    return SpecialCost(vendor, item) != 0;
}

// An extended cost in words: "2805 honor points", "25x Emblem of Heroism". Named, so that nobody
// has to guess which currency "a special currency" is.
std::string CurrencyText(uint32 extendedCost)
{
    ItemExtendedCostEntry const* cost = sItemExtendedCostStore.LookupEntry(extendedCost);
    if (!cost)
        return "a special currency";

    std::string out;
    auto const add = [&out](std::string const& part) { out += (out.empty() ? "" : " and ") + part; };
    if (cost->reqhonorpoints)
        add(Acore::StringFormat("{} honor points", cost->reqhonorpoints));

    if (cost->reqarenapoints)
        add(Acore::StringFormat("{} arena points", cost->reqarenapoints));

    for (uint32 i = 0; i < MAX_ITEM_EXTENDED_COST_REQUIREMENTS; ++i)
        if (ItemTemplate const* token = cost->reqitem[i] ? sObjectMgr->GetItemTemplate(cost->reqitem[i]) : nullptr)
            add(Acore::StringFormat("{}x {}", cost->reqitemcount[i], token->Name1));

    return out.empty() ? std::string("a special currency") : out;
}

// ---------------------------------------------------------------------------------------------
// Conditions: what the server asks before a drop falls or a vendor sells
// ---------------------------------------------------------------------------------------------

// The server's conditions table gates single loot rows and single vendor items: only for one side,
// only with a profession, only after a quest, only while an event runs. Without them "X drops Y"
// and "Z sells it" are said to characters for whom it is not true. Read once; the core keeps the
// loot ones where a module cannot reach them.
struct GateIndex
{
    std::deque<Condition> Store;
    std::map<std::tuple<uint32, uint32, int32>, ConditionList> By; // what is gated (kind, group, entry) -> its conditions
};

GateIndex& AllGates()
{
    static GateIndex index = []
    {
        GateIndex out;
        QueryResult result = WorldDatabase.Query("SELECT SourceTypeOrReferenceId, SourceGroup, SourceEntry, ElseGroup, "
            "ConditionTypeOrReference, ConditionValue1, ConditionValue2, ConditionValue3, NegativeCondition "
            "FROM conditions WHERE SourceTypeOrReferenceId IN (1, 2, 3, 4, 5, 7, 8, 9, 10, 11, 23) "
            "AND ConditionTypeOrReference > 0");
        if (!result)
            return out;

        do
        {
            Field* fields = result->Fetch();
            Condition condition;
            condition.SourceType = ConditionSourceType(fields[0].Get<int32>());
            condition.SourceGroup = fields[1].Get<uint32>();
            condition.SourceEntry = fields[2].Get<int32>();
            condition.ElseGroup = fields[3].Get<uint32>();
            condition.ConditionType = ConditionTypes(fields[4].Get<int32>());
            condition.ConditionValue1 = fields[5].Get<uint32>();
            condition.ConditionValue2 = fields[6].Get<uint32>();
            condition.ConditionValue3 = fields[7].Get<uint32>();
            condition.NegativeCondition = fields[8].Get<bool>();
            out.Store.push_back(condition);
            out.By[{ static_cast<uint32>(condition.SourceType), condition.SourceGroup, condition.SourceEntry }]
                .push_back(&out.Store.back());
        } while (result->NextRow());

        return out;
    }();
    return index;
}

// One condition as words that follow "only": "for the Horde", "with Mining 150", "during Winter Veil".
std::string GateWord(Condition const& condition)
{
    uint32 const one = condition.ConditionValue1;
    uint32 const two = condition.ConditionValue2;
    bool negative = condition.NegativeCondition;
    auto const maskNames = [](uint32 mask, uint32 count, auto&& nameOf)
    {
        std::string names;
        for (uint32 id = 1; id <= count; ++id)
            if (mask & (1u << (id - 1)))
                if (std::string const name = nameOf(id); !name.empty())
                    names += (names.empty() ? "" : ", ") + name;

        return names;
    };

    std::string words;
    switch (condition.ConditionType)
    {
        case CONDITION_TEAM:
            // "Not the Alliance" is the Horde: said as the side it is for.
            words = ((one == ALLIANCE) != negative) ? "for the Alliance" : "for the Horde";
            negative = false;
            break;
        case CONDITION_SKILL:
            if (SkillLineEntry const* skill = sSkillLineStore.LookupEntry(one))
                words = Acore::StringFormat("with {} {}", skill->name[LOCALE_enUS] ? skill->name[LOCALE_enUS] : "a skill",
                    std::max<uint32>(two, 1));
            break;
        case CONDITION_AURA:
        case CONDITION_SPELL:
            if (SpellInfo const* spell = sSpellMgr->GetSpellInfo(one))
                words = Acore::StringFormat(condition.ConditionType == CONDITION_AURA ? "under the effect \"{}\""
                                                                                      : "knowing the spell \"{}\"",
                    spell->SpellName[LOCALE_enUS] ? spell->SpellName[LOCALE_enUS] : "of a spell");
            break;
        case CONDITION_ITEM:
        case CONDITION_ITEM_EQUIPPED:
            if (ItemTemplate const* item = sObjectMgr->GetItemTemplate(one))
                words = Acore::StringFormat("{} item:{} {}",
                    condition.ConditionType == CONDITION_ITEM ? "while carrying" : "while wearing", one, item->Name1);
            break;
        case CONDITION_QUESTREWARDED:
        case CONDITION_QUESTTAKEN:
        case CONDITION_QUEST_COMPLETE:
        case CONDITION_QUEST_NONE:
        case CONDITION_QUESTSTATE:
            if (Quest const* quest = sObjectMgr->GetQuestTemplate(one))
                words = Acore::StringFormat(
                    condition.ConditionType == CONDITION_QUESTREWARDED ? "after quest:{} {} is handed in"
                    : condition.ConditionType == CONDITION_QUESTTAKEN ? "while quest:{} {} is in the log"
                    : condition.ConditionType == CONDITION_QUEST_COMPLETE ? "while quest:{} {} is ready to hand in"
                    : condition.ConditionType == CONDITION_QUEST_NONE ? "before quest:{} {} is ever taken"
                                                                      : "at a certain stage of quest:{} {}",
                    one, quest->GetTitle());
            break;
        case CONDITION_ACTIVE_EVENT:
        {
            GameEventMgr::GameEventDataMap const& events = sGameEventMgr->GetEventMap();
            if (one < events.size() && !events[one].Description.empty())
                words = "during the event \"" + events[one].Description + "\"";
            break;
        }
        case CONDITION_REPUTATION_RANK:
            if (FactionEntry const* faction = sFactionStore.LookupEntry(one))
            {
                static char const* const ranks[] = { "Hated", "Hostile", "Unfriendly", "Neutral", "Friendly", "Honored",
                                                     "Revered", "Exalted" };
                uint32 lowest = 0;
                while (lowest < 7 && !(two & (1u << lowest)))
                    ++lowest;

                words = Acore::StringFormat("at {} or better with {}", ranks[lowest],
                    faction->name[LOCALE_enUS] ? faction->name[LOCALE_enUS] : "a faction");
            }
            break;
        case CONDITION_CLASS:
            words = "for " + maskNames(one, MAX_CLASSES - 1, [](uint32 id)
            {
                ChrClassesEntry const* entry = sChrClassesStore.LookupEntry(id);
                return entry && entry->name[LOCALE_enUS] ? std::string(entry->name[LOCALE_enUS]) : std::string();
            });
            break;
        case CONDITION_RACE:
            words = "for " + maskNames(one, 11, [](uint32 id)
            {
                ChrRacesEntry const* entry = sChrRacesStore.LookupEntry(id);
                return entry && entry->name[LOCALE_enUS] ? std::string(entry->name[LOCALE_enUS]) : std::string();
            });
            break;
        case CONDITION_LEVEL:
            words = Acore::StringFormat("at level {}{}", one,
                two == 1 ? " and above (not counting it)" : two == 2 ? " and below (not counting it)"
                : two == 3 ? " or above" : two == 4 ? " or below" : "");
            break;
        default:
            break;
    }

    if (words.empty() || words == "for ")
        return "under a special condition";

    return (negative ? "unless " : "only ") + words;
}

struct Gate
{
    std::string Text;     // empty: nothing is asked
    bool        Unmet = false; // the asking character does not pass (false when nobody is asking)
};

// The gate on one loot row or one vendor item. Conditions of one group all have to hold; any one
// group is enough.
Gate GateOf(uint32 kind, uint32 group, int32 entry)
{
    GateIndex& index = AllGates();
    auto const found = index.By.find({ kind, group, entry });
    if (found == index.By.end())
        return {};

    std::map<uint32, std::string> groups;
    for (Condition const* condition : found->second)
    {
        std::string& words = groups[condition->ElseGroup];
        std::string const word = GateWord(*condition);
        if (words.find(word) == std::string::npos)
            words += (words.empty() ? "" : " and ") + word;
    }

    Gate gate;
    for (auto const& [id, words] : groups)
        gate.Text += (gate.Text.empty() ? "" : "; or ") + words;

    gate.Unmet = ActivePlayer && !sConditionMgr->IsObjectMeetToConditions(ActivePlayer, found->second);
    return gate;
}

Gate VendorGate(uint32 vendor, uint32 item)
{
    return GateOf(CONDITION_SOURCE_TYPE_NPC_VENDOR, vendor, static_cast<int32>(item));
}

// Two gates that both have to be passed (a row that points at a shared table, and the row in it).
Gate BothGates(Gate const& first, Gate const& second)
{
    if (first.Text.empty() || second.Text.empty())
        return first.Text.empty() ? second : first;

    return { first.Text == second.Text ? first.Text : first.Text + " and " + second.Text, first.Unmet || second.Unmet };
}

std::string GateNote(Gate const& gate)
{
    return gate.Text.empty() ? std::string()
        : ", " + gate.Text + (gate.Unmet ? " (the character does not meet this)" : "");
}

char const* RankName(uint32 rank);
std::string StandingText(Player* player, FactionEntry const* faction);

// Whether a faction belongs to the side the character is not on (its cities, its battleground
// forces, its Northrend expedition): the character cannot gain standing with it.
bool OpposingSideFaction(FactionEntry const* faction, Player* player)
{
    bool const alliance = player->GetTeamId() == TEAM_ALLIANCE;
    for (int depth = 0; faction && depth < 4; ++depth)
    {
        uint32 const id = faction->ID;
        if (alliance ? id == 67 || id == 892 || id == 1052 : id == 469 || id == 891 || id == 1037)
            return true;

        faction = faction->team ? sFactionStore.LookupEntry(faction->team) : nullptr;
    }

    return false;
}

// What stands between the character and an NPC's service because of the NPC's faction.
struct NpcBar
{
    bool        OtherSide = false; // of the opposing side: nothing the character does opens it
    uint32      NeedsFaction = 0;  // the faction the character has to reach Neutral with first
    std::string Text;              // for the entry, after a comma; empty when the NPC serves
    std::string RowPart;

    bool Barred() const { return OtherSide || NeedsFaction; }
    // To sort by: those that serve, then those that want a standing, then the other side.
    uint32 Order() const { return OtherSide ? 2 : NeedsFaction ? 1 : 0; }
};

// The core's own rule for who an NPC deals with. A faction the character can have a reputation with
// is judged on the character's rank with it: Neutral or better is served, whatever the faction's
// template says (Timbermaw Hold is hostile to everybody on paper; the Scryers are not, yet turn an
// Aldor away). Any other faction is judged on its template. `deal` is what the NPC would do for the
// character: "sell to", "serve", "teach". Nobody asking: nothing is barred.
// BarOf for one NPC, which also knows where it stands. Defined after the spawn lists.
NpcBar NpcBarOf(uint32 entry, Player* player, std::string_view deal = "sell to");

NpcBar BarOf(uint32 factionTemplate, Player* player, std::string_view deal = "sell to")
{
    NpcBar bar;
    FactionTemplateEntry const* faction = sFactionTemplateStore.LookupEntry(factionTemplate);
    FactionTemplateEntry const* own = player ? player->GetFactionTemplateEntry() : nullptr;
    if (!faction || !own)
        return bar;

    FactionEntry const* group = sFactionStore.LookupEntry(faction->faction);
    if (group && group->CanHaveReputation())
    {
        ReputationMgr const& reputation = player->GetReputationMgr();
        // An aura can force a rank (a disguise): the core asks that first.
        ReputationRank const* forced = reputation.GetForcedRankIfAny(faction);
        // The other side's cities first, whatever the standing says: a player never gets past Hated with
        // them, but random bots are given Exalted with every city and were sent to Kargath's vendors.
        bar.OtherSide = !forced && OpposingSideFaction(group, player);
        if (!bar.OtherSide && (forced ? *forced : reputation.GetRank(group)) >= REP_NEUTRAL)
            return bar;

        if (!bar.OtherSide)
        {
            std::string const name = group->name[LOCALE_enUS] ? group->name[LOCALE_enUS] : "its faction";
            bar.NeedsFaction = group->ID;
            bar.Text = Acore::StringFormat("needs Neutral with {} before it {} (the character is {})", name,
                deal == "sell to" ? "trades" : deal == "teach" ? "teaches" : "serves", StandingText(player, group));
            bar.RowPart = Warn("needs Neutral with " + name);
        }
    }
    else
        bar.OtherSide = faction->IsHostileTo(*own);

    if (bar.OtherSide)
    {
        bar.Text = Acore::StringFormat("of the other faction: it will not {} the character", deal);
        bar.RowPart = Bad("other faction");
    }

    return bar;
}

// ", needs Neutral with ..." for an entry; nothing when the NPC serves.
std::string BarNote(NpcBar const& bar)
{
    return bar.Text.empty() ? std::string() : ", " + bar.Text;
}

// The price is for a stack the vendor sells together: water and food come five at a time, so "40s"
// read as the price of one Morning Glory Dew.
std::string PriceText(uint32 vendor, ItemTemplate const& proto)
{
    uint32 const cost = SpecialCost(vendor, proto.ItemId);
    std::string const stack = proto.BuyCount > 1 ? Acore::StringFormat(" for {}", proto.BuyCount) : std::string();
    return cost ? CurrencyText(cost) + " (not gold)" + stack : Money(proto.BuyPrice) + stack;
}

std::string PricePart(uint32 vendor, ItemTemplate const& proto)
{
    uint32 const cost = SpecialCost(vendor, proto.ItemId);
    std::string const stack = proto.BuyCount > 1 ? Dim(Acore::StringFormat("per {}", proto.BuyCount)) : std::string();
    return Parts({ cost ? Dim(CurrencyText(cost)) : Coins(proto.BuyPrice), stack });
}

// The price inside a sentence row: "40s for 5".
std::string PricePhrase(uint32 vendor, ItemTemplate const& proto)
{
    uint32 const cost = SpecialCost(vendor, proto.ItemId);
    return (cost ? Dim(CurrencyText(cost)) : Coins(proto.BuyPrice))
        + (proto.BuyCount > 1 ? Acore::StringFormat(" for {}", proto.BuyCount) : std::string());
}

// A quest to pick up as a sentence: "[Mazen's Behest] (level 41) from [Mazen Mac'Nadir] in <place>, <remarks>."
std::string OfferRow(std::string const& way, uint32 questId, bool object, uint32 giver, std::string const& where,
    std::string const& level, std::initializer_list<std::string> remarks)
{
    std::string rest = (level.empty() ? std::string() : "(" + level + ") ")
        + Acore::StringFormat("from [[{}:{}]]", object ? "object" : "npc", giver) + InPlace(where);
    for (std::string const& remark : remarks)
        rest += AndPart(remark);

    return SentenceRow(way, Acore::StringFormat("[[quest:{}]]", questId), rest);
}

// "[Nergal] in <place> sells [Roasted Quail], 40s for 5, <remarks>."
std::string SellerRow(std::string const& way, uint32 vendor, std::string const& where, ItemTemplate const& item,
    std::string const& gearPart, std::string const& barPart)
{
    std::string const price = PricePhrase(vendor, item);
    return SentenceRow(way, Acore::StringFormat("[[npc:{}]]", vendor),
        Acore::StringFormat("{}sells [[item:{}]]{}{}{}", where.empty() ? std::string() : InPlace(where).substr(1) + " ",
            item.ItemId, AndPart(price), AndPart(gearPart), AndPart(barPart)));
}

bool ClassUsesAs(uint8 cls, uint32 level, ItemTemplate const& proto);
std::unordered_map<uint32, float> ScoreItems(Player* player, std::vector<ItemTemplate const*> const& items);

// Whether an NPC stands in a capital city (its first spawn). Defined after the spawn lists.
bool StandsInCapital(uint32 entry);
// Whether players cannot see an NPC without something special: it carries an invisibility aura (the
// ghosts of Caer Darrow, seen only with a quest trinket, were listed as a repairer and a baker).
bool HiddenFromPlayers(uint32 entry);
// Whether every spawn of an NPC lies in a zone made for far higher levels (see FarAboveLevel).
bool NpcFarAboveLevel(uint32 entry, uint32 level);

std::string SellersNearby(Player* player, std::string const& words, uint32 level, bool singular = false)
{
    // "Where can I buy a better weapon": no word of an item's name, but every kind of weapon the
    // character's class wields, sold for gold. The lines then say whether one beats what it holds.
    bool const anyWeapon = words == "weapon" || words == "weapons" || words == "a weapon" || words == "better weapon"
        || words == "a better weapon";
    // An item named in full ("who sells Deadly Gladiator's Mail Armor"): that item and no other whose name
    // holds the same words (the vendors of the mail gauntlets were given for the mail armor).
    ItemTemplate const* exact = nullptr;
    if (!anyWeapon)
    {
        std::string const wanted = ToLower(words);
        for (auto const& [itemId, vendors] : VendorsByItem())
            if (ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemId); proto && ToLower(proto->Name1) == wanted)
            {
                exact = proto;
                break;
            }
    }

    auto const matches = [&](ItemTemplate const& proto)
    {
        if (exact)
            return &proto == exact;

        // Tools (a Mining Pick is an axe in the data) are no weapon to buy.
        return anyWeapon ? proto.Class == ITEM_CLASS_WEAPON && proto.SubClass != ITEM_SUBCLASS_WEAPON_FISHING_POLE
                               && !proto.TotemCategory && proto.RequiredLevel <= level && ClassUsesAs(player->getClass(), level, proto)
                         : SoldMatches(proto, words);
    };

    constexpr std::size_t MaxSellersListed = 6;
    struct Seller
    {
        float                   Distance = 1.0e9f;
        ItemTemplate const*     Item = nullptr; // the matching item this vendor sells that suits the level best
        std::size_t             Matching = 0;
    };

    std::map<uint32, Seller> sellers;
    std::size_t items = 0;
    ItemTemplate const* otherSide = nullptr; // a matching item that only the other faction's vendors were seen selling
    // Any weapon: a vendor is named with the weapon it sells that scores best for the character, so
    // "not an upgrade" on its line means nothing it sells is one.
    std::unordered_map<uint32, float> scores;
    if (anyWeapon)
    {
        std::vector<ItemTemplate const*> weapons;
        for (auto const& [itemId, vendors] : VendorsByItem())
            if (ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemId); proto && matches(*proto))
                weapons.push_back(proto);

        scores = ScoreItems(player, weapons);
    }

    for (auto const& [itemId, vendors] : VendorsByItem())
    {
        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemId);
        if (!proto || !matches(*proto))
            continue;

        bool sold = false;
        for (uint32 const entry : vendors)
        {
            CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
            if (!creature || (anyWeapon && SpecialCost(entry, itemId)))
                continue;

            // Stock the vendor keeps back from this character (an event that is not running, a
            // standing it lacks) is not something to send it for.
            if (VendorGate(entry, itemId).Unmet)
                continue;

            // A vendor that wants a standing first stays in: it is listed after the others, marked.
            if (NpcBarOf(creature->Entry, player).OtherSide)
            {
                otherSide = proto;
                continue;
            }

            // Gear with no level requirement in the data but made for far higher levels (Inuuro's Blade,
            // item level 115, "requires level 0") is not for this level: item level tells what it is for.
            if ((proto->Class == ITEM_CLASS_WEAPON || proto->Class == ITEM_CLASS_ARMOR) && proto->RequiredLevel <= 1
                && proto->ItemLevel > level + NoRequirementItemLevelMargin)
                continue;

            if (!sold)
                ++items;

            sold = true;

            Seller& seller = sellers[entry];
            ++seller.Matching;

            // The best the character can use: the highest level requirement it meets.
            bool const usable = proto->RequiredLevel <= level;
            bool const better = !seller.Item
                || (anyWeapon ? scores[proto->ItemId] > scores[seller.Item->ItemId]
                              : usable && (seller.Item->RequiredLevel > level
                                    || proto->RequiredLevel > seller.Item->RequiredLevel));
            if (better)
                seller.Item = proto;
        }
    }

    // "Cooking supplies", "reagent": not an item, but what a vendor is called.
    if (!items)
    {
        nlohmann::json byName = { { "role", "vendor" }, { "name", words }, { "keep_role", true } };
        LastNearbyFoundNone = false;
        std::string const named = FindNearby(player, byName);
        // A vendor called so was found: that is the answer. "Nobody anywhere" is not; the plural
        // endings are tried first ("arrows" found no vendor, "arrow" is sold by thirty).
        if (!LastLookupMissed && !LastNearbyFoundNone)
            return named;

        if (singular || SingularForms(words).empty())
        {
            // Only vendors called so, and none of them on this continent: said as what it is, not as
            // a generic "no matching NPC".
            // None called so anywhere either: that is the plain "nobody sells it" below.
            if (!LastLookupMissed && !LastNearbyFoundNone)
                return named;

            if (!LastLookupMissed && named.find("spawned anywhere") == std::string::npos)
                return Acore::StringFormat("No vendor sells an item with \"{}\" in its name. Vendors with those words "
                    "in their name or title, none of them on the character's continent:\n", words) + named;
        }

        LastLookupMissed = false;
        if (otherSide)
            return Acore::StringFormat("item:{} {} is sold only by vendors of the other faction, who will not trade "
                "with this character. Say that; item_sources lists its other sources.\n", otherSide->ItemId,
                otherSide->Name1);
    }

    // Nothing sold or called so: once more with the plural endings off ("toys" is sold as "Toy Train
    // Set"). Only after the words as asked found nothing, so what matched before still matches.
    if (!items && !singular)
        for (std::string const& form : SingularForms(words))
        {
            LastNearbyFoundNone = false;
            std::string const again = SellersNearby(player, form, level, true);
            if (!LastLookupMissed && !LastNearbyFoundNone)
                return again;

            LastLookupMissed = false;
        }

    if (!items)
        return Miss(Acore::StringFormat("No vendor on this server sells an item with \"{}\" in its name. It may be "
            "crafted, dropped or a quest reward: look the item up with lookup_item and item_sources, and do not "
            "name a vendor from memory.", words));

    auto const barOf = [player](uint32 entry)
    {
        return NpcBarOf(entry, player);
    };
    std::vector<std::pair<float, uint32>> nearest;
    for (auto& [entry, seller] : sellers)
    {
        seller.Distance = CreaturePlace(entry).Distance;
        // A neutral vendor standing inside the other side's capital (a Smokywood stall in Orgrimmar
        // for a night elf) is no place to shop: left out.
        // For someone else the asker's continent means nothing: a level 20 rogue was sent to Shattrath
        // because the asker stood in Outland. Every vendor with a known place counts then.
        if ((seller.Distance < 1.0e8f || (OtherLevelStated && !NpcLocation(entry).empty()))
            && !InEnemyCapital(player, entry))
            nearest.push_back({ seller.Distance, entry });
    }

    // And for someone else a vendor whose matching item needs a higher level than the one asked about
    // is no answer while others sell one that fits (Instant Poison VI, level 60, "for level 20").
    if (OtherLevelStated && std::any_of(nearest.begin(), nearest.end(), [&](std::pair<float, uint32> const& entry)
            { return sellers[entry.second].Item->RequiredLevel <= level; }))
        nearest.erase(std::remove_if(nearest.begin(), nearest.end(), [&](std::pair<float, uint32> const& entry)
            { return sellers[entry.second].Item->RequiredLevel > level; }), nearest.end());

    if (nearest.empty())
    {
        // Not on this continent: the vendors that do sell it, with where they are.
        std::string out = Acore::StringFormat("{} vendors sell an item with \"{}\" in its name, but none of them "
            "stands on the continent the character is on. Where some of them are:\n", sellers.size(), words);
        std::size_t listed = 0;
        for (auto const& [entry, seller] : sellers)
        {
            CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
            std::string const& location = NpcLocation(entry);
            if (!creature || location.empty() || ++listed > MaxSellersListed)
                continue;

            RowPlace const place = CreaturePlace(entry);
            NpcBar const bar = barOf(entry);
            out += Acore::StringFormat("- npc:{} {}, {} - sells item:{} {} for {}{}{}\n", entry, creature->Name,
                location, seller.Item->ItemId, seller.Item->Name1, PriceText(entry, *seller.Item), BarNote(bar),
                DisplayRow(SellerRow({}, entry, place.Where, *seller.Item, {}, bar.RowPart)));
        }

        return out + "None of these is on the character's continent. Say that, then name the first.\n";
    }

    std::sort(nearest.begin(), nearest.end());
    // Asked for someone else ("a level 20 rogue asks where to buy poison"): the asker's distance means
    // nothing to that player, and Cenarion Hold in Silithus came first. A city of the side, where any
    // player of it passes, goes in front.
    if (OtherLevelStated)
        std::stable_partition(nearest.begin(), nearest.end(),
            [](std::pair<float, uint32> const& entry) { return StandsInCapital(entry.second); });

    // A vendor whose matching item the character can use comes before a nearer one whose item is
    // for level 80.
    std::stable_partition(nearest.begin(), nearest.end(), [&](std::pair<float, uint32> const& entry)
    {
        return sellers[entry.second].Item->RequiredLevel <= level;
    });
    // And one whose best matching item is made for a far lower level (a level 1 Candy Cane for a level
    // 45) comes after those that sell something for the level.
    std::stable_partition(nearest.begin(), nearest.end(), [&](std::pair<float, uint32> const& entry)
    {
        uint32 const need = sellers[entry.second].Item->RequiredLevel;
        return need <= level && need + 15 >= level;
    });
    // One in a zone made for far higher levels than the level asked about comes after the rest.
    std::stable_partition(nearest.begin(), nearest.end(),
        [level](std::pair<float, uint32> const& entry) { return !NpcFarAboveLevel(entry.second, level); });

    // One that will not trade until the character has a standing with its faction comes after all
    // that trade now.
    std::stable_partition(nearest.begin(), nearest.end(), [&](std::pair<float, uint32> const& entry)
    {
        return !barOf(entry.second).NeedsFaction;
    });
    // Every seller on this continent has only what the character cannot use yet (a level 80 wand
    // for a level 50 priest): the ones elsewhere that sell something for it now.
    bool const usableHere = std::any_of(nearest.begin(), nearest.end(), [&](std::pair<float, uint32> const& entry)
    {
        return sellers[entry.second].Item->RequiredLevel <= level;
    });
    std::string elsewhere;
    if (!usableHere)
    {
        std::size_t listed = 0;
        for (auto const& [entry, seller] : sellers)
        {
            CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
            std::string const& location = NpcLocation(entry);
            if (!creature || seller.Distance < 1.0e8f || location.empty()
                || seller.Item->RequiredLevel > level || listed >= 3)
                continue;

            ++listed;
            RowPlace const place = CreaturePlace(entry);
            NpcBar const bar = barOf(entry);
            elsewhere += Acore::StringFormat("- npc:{} {}, {} - sells item:{} {} (requires level {}) for {}{}{}\n",
                entry, creature->Name, location, seller.Item->ItemId, seller.Item->Name1, seller.Item->RequiredLevel,
                PriceText(entry, *seller.Item), BarNote(bar),
                DisplayRow(SellerRow({}, entry, place.Where, *seller.Item, {}, bar.RowPart)));
        }

    }

    // The order said as it is: for someone else the cities come first (see above), so "nearest first"
    // was false and the model took a vendor 16000 yards off over one 85 yards away as "nearest".
    ListMixed = !OtherLevelStated; // nearest first: the closest few are the answer
    std::string const header = Acore::StringFormat("Vendors{} that sell \"{}\", {} ({} found; "
        "each line names the matching item that suits level {} best{}):\n",
        OtherLevelStated ? "" : " on this continent", words,
        !OtherLevelStated ? "nearest first (one in a zone made for far higher levels comes last)"
            : "those in a city first (where any player of the side passes), then the nearest to the asker; no "
              "distance is given, since the asker's means nothing to the player asked about: call none of them "
              "\"nearest\"",
        nearest.size(), level,
        !OtherLevelStated ? ", the character's own" : ", the level asked about: NOT the asker's own");
    std::string local;
    bool anyGear = false;
    bool anyUpgrade = false;
    for (std::size_t i = 0; i < std::min(nearest.size(), MaxSellersListed); ++i)
    {
        uint32 const entry = nearest[i].second;
        Seller const& seller = sellers[entry];
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
        RowPlace const place = CreaturePlace(entry);
        std::string const& location = NpcLocation(entry);
        // Something to wear or wield: whether it beats what the character has, so "where can I buy a
        // better weapon" is answered and not just "who sells weapons". Only for the asker's own level.
        std::string gearPart;
        bool upgrade = false;
        std::string const gearNote = !OtherLevelStated ? GearNote(player, *seller.Item, gearPart, upgrade)
                                                                 : std::string();
        anyGear = anyGear || !gearNote.empty();
        anyUpgrade = anyUpgrade || upgrade;
        NpcBar const bar = barOf(entry);
        // For someone else the asker's distance is left out, in the text and in the row: said to mean
        // nothing, it was shown all the same ("5275 yd E" for a level 20 rogue).
        local += Acore::StringFormat("- npc:{} {}{}, {}{} - sells item:{} {} (requires level {}) for "
            "{}{}{}{}{}\n", entry, creature->Name, creature->SubName.empty() ? "" : " <" + creature->SubName + ">",
            OtherLevelStated ? std::string() : Acore::StringFormat("{:.0f} yards away, ", seller.Distance), location, seller.Item->ItemId, seller.Item->Name1, seller.Item->RequiredLevel,
            PriceText(entry, *seller.Item),
            seller.Matching > 1 ? Acore::StringFormat(", and {} more matching items", seller.Matching - 1)
                                : std::string(),
            gearNote, BarNote(bar),
            // The NPC first, then where: the same order whoever it is asked for.
            DisplayRow(SellerRow(OtherLevelStated ? std::string() : place.Way, entry,
                OtherLevelStated ? PlaceTextLink(location) : std::string(), *seller.Item, gearPart, bar.RowPart)));
    }

    // The ones to show come first: their entries are then the ones offered.
    if (!usableHere && !elsewhere.empty())
        return Acore::StringFormat("Every vendor on this continent that sells \"{}\" has only items that need a "
            "higher level than the character has. On other continents these sell one it can use now; show these and "
            "say they are on another continent:\n", words) + elsewhere
            + "The nearer ones, with items for a higher level only:\n" + local;

    // The verdict before the list: its row then comes first in the answer, where it is read.
    std::string out = header;
    if (anyGear && !anyUpgrade && ActiveRows)
        ActiveRows->DropPart(LookupFirstRow, Dim("not an upgrade"));   // the verdict row says it for all of them

    if (anyGear && !anyUpgrade)
        out += "Verdict (worked out by the server): none of the items these vendors sell is an upgrade over what the "
               "character wears (each line says how it compares). Say that."
            + DisplayRow(Warn("None of these is an upgrade for you") + ".") + "\n";

    out += local;

    if (!usableHere)
        out += "Every item listed needs a higher level than the character has, and no vendor anywhere sells one for "
               "its level. Say that.\n";

    return out;
}

// NPCs offering a service, nearest to the player first.
AreaTableEntry const* FindZone(std::string_view text);
bool MayBeInZone(uint32 zoneId, float x, float y);

// "Who sells arrows in Stormwind", "a mage trainer in Ironforge": the NPCs that stand in a named
// zone or city, on any continent and of either faction, instead of the ones nearest to the player.
// With `zoneOnly`, nothing is returned when none stands there, for a caller that has more to try.
// Whether a spawn stands in a town that is a part of a zone (Booty Bay in Stranglethorn Vale): in
// that area itself, or close to its middle (an inn or a shop in a town is often an area of its own).
bool InTown(AreaTableEntry const& town, CreatureData const& data);
AreaTableEntry const* FindArea(std::string_view text);

std::string NearbyInZone(Player* player, AreaTableEntry const& zone, std::string const& role, std::string const& name,
    std::string const& sells, uint32 level, bool zoneOnly = false, AreaTableEntry const* town = nullptr)
{
    constexpr std::size_t MaxListed = 8;
    // What each vendor sells that matches, when something to buy was named.
    std::unordered_map<uint32, ItemTemplate const*> stock;
    if (!sells.empty())
        for (auto const& [itemId, vendors] : VendorsByItem())
        {
            ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemId);
            if (!proto || !SoldMatches(*proto, sells))
                continue;

            for (uint32 const entry : vendors)
            {
                // Stock the vendor keeps back from this character (an event that is not running, a
                // standing it lacks) is not something to send it for.
                if (VendorGate(entry, itemId).Unmet)
                    continue;

                ItemTemplate const*& best = stock[entry];
                bool const usable = proto->RequiredLevel <= level;
                if (!best || (usable && (best->RequiredLevel > level || proto->RequiredLevel > best->RequiredLevel)))
                    best = proto;
            }
        }

    std::map<uint32, CreatureData const*> found;
    for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
    {
        if (data.mapid != zone.mapid || found.count(data.id) || !MayBeInZone(zone.ID, data.posX, data.posY)
            || !CreatureSpawnPresent(spawnId))
            continue;

        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(data.id);
        if (!creature || !creature->npcflag || IsPlaceholderNpc(creature->Name) || HiddenFromPlayers(data.id))
            continue;

        if (!sells.empty() ? !stock.count(data.id)
                           : (!role.empty() && ToLower(NpcRoles(creature->npcflag)).find(role) == std::string::npos))
            continue;

        if (role == "class trainer" && name.empty() && sells.empty())
        {
            Trainer::Trainer const* trainer = sObjectMgr->GetTrainer(data.id);
            if (!trainer || !trainer->IsTrainerValidForPlayer(player))
                continue;
        }

        if (!name.empty() && !NpcNamed(*creature, name, role))
            continue;

        if (sMapMgr->GetZoneId(PHASEMASK_NORMAL, data.mapid, data.posX, data.posY, data.posZ) != zone.ID)
            continue;

        if (town && !InTown(*town, data))
            continue;

        found[data.id] = &data;
    }

    std::string const zoneName = town && town->area_name[LOCALE_enUS]
        ? Acore::StringFormat("{} ({})", town->area_name[LOCALE_enUS], zone.area_name[LOCALE_enUS])
        : std::string(zone.area_name[LOCALE_enUS]);
    if (found.empty() && zoneOnly)
        return {};

    // Nothing with those words is sold here. "Cooking supplies" is not an item but what a vendor is
    // called: the vendors here with the words in their name or title. Then both again with the plural
    // endings off ("toys": the Toy Train Set, the Toymaker). Vendors only, here and in the wider
    // search below, which is asked for what is sold: on a name alone "toy" found Father Inigo Montoy.
    if (found.empty() && !sells.empty() && name.empty())
    {
        std::vector<std::string> forms = SingularForms(sells);
        forms.insert(forms.begin(), sells);
        for (std::string const& form : forms)
        {
            if (form != sells)
                if (std::string const here = NearbyInZone(player, zone, role, {}, form, level, true); !here.empty())
                    return here;

            if (std::string const here = NearbyInZone(player, zone, "vendor", form, {}, level, true); !here.empty())
                return here;
        }
    }

    if (found.empty())
    {
        // None in the place asked for: the nearest ones anywhere, and say so.
        nlohmann::json wider = nlohmann::json::object();
        if (!role.empty())
            wider["role"] = role;

        if (!name.empty())
            wider["name"] = name;

        if (!sells.empty())
            wider["sells"] = sells;

        std::string const rest = FindNearby(player, wider);
        bool const missed = LastLookupMissed;
        LastLookupMissed = false;
        // Named for what was asked: "no vendor in Gadgetzan sells X", not a matching NPC.
        std::string const none = sells.empty()
            ? Acore::StringFormat("No matching NPC stands in {}", zoneName)
            : Acore::StringFormat("No vendor in {} sells an item with \"{}\" in its name", zoneName, sells);
        return none + "; every spawn there was checked, so do not name one there from memory. "
            + (missed ? (sells.empty() ? std::string("None was found anywhere else either.") : rest)
                      : "Say that, then give these, found without the place:\n" + rest);
    }

    // Those that serve the character first, then those that want a standing with their faction, then
    // the other side's.
    std::vector<std::pair<NpcBar, CreatureData const*>> listed;
    for (auto const& [entry, data] : found)
        listed.emplace_back(NpcBarOf(entry, player, "serve"), data);

    // Of those that serve it, the character's own side's people before those who serve everyone: in
    // Dalaran the Alliance's own innkeeper came fourth, behind neutral assistants, and only the first
    // rows get shown.
    bool const alliance = player->GetTeamId() == TEAM_ALLIANCE;
    auto const ownSide = [alliance](CreatureData const* data)
    {
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(data->id);
        return creature && HostileToSide(creature->faction, !alliance) && !HostileToSide(creature->faction, alliance);
    };
    std::stable_sort(listed.begin(), listed.end(), [&ownSide](auto const& a, auto const& b)
    {
        if (a.first.Order() != b.first.Order())
            return a.first.Order() < b.first.Order();

        return ownSide(a.second) && !ownSide(b.second);
    });
    std::string out = Acore::StringFormat("In {} ({} found{}):\n", zoneName, listed.size(),
        listed.size() > MaxListed ? Acore::StringFormat(", the first {}", MaxListed) : std::string());
    for (std::size_t i = 0; i < std::min(listed.size(), MaxListed); ++i)
    {
        CreatureData const& data = *listed[i].second;
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(data.id);
        uint32 zoneId = 0;
        uint32 areaId = 0;
        sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, data.mapid, data.posX, data.posY, data.posZ);
        std::string const place = PlaceName(data.mapid, zoneId, areaId);
        ItemTemplate const* item = sells.empty() ? nullptr : stock[data.id];
        out += Acore::StringFormat("- npc:{} {}{} ({}), {}{}{}{}{}\n", data.id, creature->Name,
            creature->SubName.empty() ? "" : " <" + creature->SubName + ">", NpcRoles(creature->npcflag), place,
            ZoneCoordinates(zoneId, data.posX, data.posY),
            item ? Acore::StringFormat(" - sells item:{} {} for {}{}", item->ItemId, item->Name1,
                       PriceText(data.id, *item), GateNote(VendorGate(data.id, item->ItemId)))
                 : std::string(),
            BarNote(listed[i].first),
            // Name, place, what it is: the order of the "nearest" rows (the title stood before the place here).
            item ? DisplayRow(SellerRow({}, data.id, LabelledPlace(zoneId, data.posX, data.posY, place), *item, {},
                       listed[i].first.RowPart))
                 : DisplayRow(Parts({ Acore::StringFormat("[[npc:{}]]", data.id),
                       LabelledPlace(zoneId, data.posX, data.posY, place), Dim(RoleLabel(*creature, role)),
                       listed[i].first.RowPart })));
    }

    return out;
}

// What a row calls an NPC: its own title when it has one ("Alchemy Trainer", "Bow Merchant"), which
// tells five profession trainers apart; otherwise the service asked for.
std::string RoleLabel(CreatureTemplate const& creature, std::string const& role)
{
    // The service asked for when the title does not say it: a Bowyer listed under "where can I repair"
    // repairs, and a Cook listed among profession trainers trains.
    if (role == "repairs")
        return "repairs";

    if (!creature.SubName.empty())
        return role == "profession trainer" && ToLower(creature.SubName).find("trainer") == std::string::npos
            ? CleanName(creature.SubName, 30) + ", trainer" : CleanName(creature.SubName, 40);

    return role.empty() ? MainRole(NpcRoles(creature.npcflag)) : role;
}

// The race a riding trainer teaches ("Night Elf"), empty for any other NPC and for a trainer of no
// one race (Honor Hold). Its name and title do not show it and the trainer data holds no race: the
// trainer belongs to a city's faction (Darnassus), and the one race that starts with the highest
// standing there is the race whose city it is.
std::string RidingTrainerRace(uint32 entry)
{
    Trainer::Trainer const* trainer = sObjectMgr->GetTrainer(entry);
    CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
    FactionTemplateEntry const* own = creature ? sFactionTemplateStore.LookupEntry(creature->faction) : nullptr;
    FactionEntry const* city = own ? sFactionStore.LookupEntry(own->faction) : nullptr;
    if (!trainer || trainer->GetTrainerType() != Trainer::Type::Mount || !city)
        return {};

    // The trainers of Outland and Northrend teach flying to everyone of their side: no race's own
    // (Hargen Bronzewing at Honor Hold was "the riding trainer of the Human race").
    constexpr uint32 ExpertRiding = 34090;
    for (Trainer::Spell const& spell : trainer->GetSpells())
        if (spell.SpellId == ExpertRiding)
            return {};

    uint32 races = 0;
    int32 highest = 0;
    for (uint32 i = 0; i < 4; ++i)
        if (city->BaseRepRaceMask[i] && city->BaseRepValue[i] > highest)
        {
            highest = city->BaseRepValue[i];
            races = city->BaseRepRaceMask[i];
        }

    // Exactly one race: more than one means it is nobody's home in particular.
    if (!races || (races & (races - 1)))
        return {};

    uint32 id = 1;
    while (!(races & (1u << (id - 1))))
        ++id;

    ChrRacesEntry const* race = sChrRacesStore.LookupEntry(id);
    return race && race->name[LOCALE_enUS] ? std::string(race->name[LOCALE_enUS]) : std::string();
}

// The spell focus a find_nearby role stands for ("forge"), 0 for an NPC role.
uint32 ObjectFocus(std::string const& role)
{
    return role == "forge" ? FocusForge : role == "anvil" ? FocusAnvil : role == "cooking fire" ? FocusCookingFire : 0;
}

std::string RaceClassLines(std::string const& raceQuery, std::string const& classQuery);
std::string FindNearbyOf(Player* player, nlohmann::json const& arguments);

std::string FindNearby(Player* player, nlohmann::json const& arguments)
{
    // A class trainer asked for with a race ("where does a troll druid train"): a race that cannot be that class
    // has no trainer to go to, and that is the answer. The trainers of the class were listed for it.
    if (std::string const race = ToLower(Trim(StringArgument(arguments, "race"))); !race.empty()
        && ToLower(Trim(StringArgument(arguments, "role"))) == "class trainer")
    {
        std::string const cls = ToLower(Trim(StringArgument(arguments, "name")));
        std::string const lines = RaceClassLines(race, cls);
        if (lines.find(" cannot be a ") != std::string::npos)
            return "Verdict (worked out by the server): that race cannot be that class in this game version, so no "
                   "trainer exists for it. Say that first; show the entries.\n" + lines;
    }

    return FindNearbyOf(player, arguments);
}

std::string FindNearbyOf(Player* player, nlohmann::json const& arguments)
{
    std::string const role = ToLower(Trim(StringArgument(arguments, "role")));
    std::string const name = ToLower(Trim(StringArgument(arguments, "name")));
    // A level the question states ("a level 20 rogue asks where to buy poison"): what is sold is
    // picked for that level, not the asker's.
    uint32 const level = UIntArgument(arguments, "for_level", player->GetLevel());
    // A level the question states is someone else's, also when it happens to be the asker's own
    // ("a level 20 rogue asks", asked by a level 20).
    OtherLevelStated = !StringArgument(arguments, "for_level").empty();

    // A riding trainer: what the character has and what comes next goes in front, so the answer is
    // not just a trainer that has nothing to teach it yet.
    if (name.find("riding") != std::string::npos && StringArgument(arguments, "for_faction").empty()
        && !BoolArgument(arguments, "riding_said"))
    {
        nlohmann::json again = arguments;
        again["riding_said"] = true;
        return RidingLine(player) + FindNearby(player, again);
    }

    // "Who trains my professions": a profession trainer with no profession named is asked once for
    // each profession the character has, and the nearest of each is the answer. Left to the model it
    // was one call for each (sometimes for professions the character lacks) or one list of any trainers.
    if (role == "profession trainer" && name.empty() && StringArgument(arguments, "zone").empty()
        && StringArgument(arguments, "for_faction").empty() && StringArgument(arguments, "sells").empty())
    {
        std::string lines;
        std::string none;
        uint32 count = 0;
        for (auto const& [skillId, status] : player->GetSkillStatusMap())
        {
            SkillLineEntry const* skill = sSkillLineStore.LookupEntry(skillId);
            // The crafts and gathering skills only: the secondary category also holds riding and the
            // racial skill line.
            if (status.uState == SKILL_DELETED || !IsProfessionSkill(skillId) || !skill || !skill->name[LOCALE_enUS]
                || !*skill->name[LOCALE_enUS])
                continue;

            ++count;
            nlohmann::json one = arguments;
            one["name"] = ToLower(skill->name[LOCALE_enUS]);
            std::string const found = FindNearby(player, one);
            // Its first entry is the nearest trainer of that profession.
            std::size_t const at = found.find("\n- npc:");
            if (at == std::string::npos)
            {
                none += (none.empty() ? "" : ", ") + std::string(skill->name[LOCALE_enUS]);
                continue;
            }

            std::size_t const end = found.find('\n', at + 1);
            lines += found.substr(at + 1, end == std::string::npos ? end : end - at);
            if (lines.back() != '\n')
                lines += '\n';
        }

        if (count)
        {
            LastLookupMissed = lines.empty();
            return Acore::StringFormat("The nearest trainer for each of the {} professions the character has (one "
                "entry for each profession, in the order of its profession list). Show every entry: each is another "
                "profession, and the character has no other professions.\n", count) + lines
                + (none.empty() ? std::string()
                                : Acore::StringFormat("Facts (worked out by the server): no trainer on this continent "
                                      "was found for {}.\n", none));
        }
    }

    if (std::string const zoneText(Trim(StringArgument(arguments, "zone"))); !zoneText.empty())
    {
        AreaTableEntry const* zone = FindZone(zoneText);
        if (!zone)
            return Miss(Acore::StringFormat("No zone or city is called \"{}\". Use the English name, or leave zone "
                                            "out to search around the character.", zoneText));

        // "The mailbox in Booty Bay": the mailboxes of that place, not the ones nearest the character.
        if (role == "mailbox" || ObjectFocus(role))
        {
            AreaTableEntry const* const town = FindArea(zoneText);
            return NearestMailboxes(player, zone,
                town && town->zone == zone->ID && town->area_name[LOCALE_enUS] ? town : nullptr, ObjectFocus(role));
        }

        // A town inside a zone was named ("in Booty Bay"): the ones in the town. When none is there,
        // that is said, with the ones in the rest of the zone: an answer for the whole zone under the
        // town's name sent the model looking elsewhere.
        std::string const sells = ToLower(Trim(StringArgument(arguments, "sells")));
        AreaTableEntry const* const named = FindArea(zoneText);
        if (named && named->zone == zone->ID && named->area_name[LOCALE_enUS])
        {
            if (std::string const inTown = NearbyInZone(player, *zone, role, name, sells, level, true, named);
                !inTown.empty())
                return inTown;

            std::string const rest = NearbyInZone(player, *zone, role, name, sells, level, true);
            return Acore::StringFormat("Verdict (worked out by the server): {} {} itself{}; every "
                "spawn there was checked, so do not name one there from memory. Say that.{}\n",
                sells.empty() ? "no matching NPC stands in" : "no vendor in", named->area_name[LOCALE_enUS],
                sells.empty() ? std::string() : Acore::StringFormat(" sells an item with \"{}\" in its name", sells),
                rest.empty() ? Acore::StringFormat(" None is in the rest of {} either.", zone->area_name[LOCALE_enUS])
                             : Acore::StringFormat(" These are in the rest of {}:", zone->area_name[LOCALE_enUS]))
                + rest;
        }

        return NearbyInZone(player, *zone, role, name, sells, level);
    }
    if (role == "mailbox" || ObjectFocus(role))
        return NearestMailboxes(player, nullptr, nullptr, ObjectFocus(role));

    if (std::string const sells = ToLower(Trim(StringArgument(arguments, "sells"))); !sells.empty())
        return sells.size() < 3 ? Miss("Give at least three characters of what is to be bought.")
                                : SellersNearby(player, sells, level);

    // What was asked for, whoever and wherever it is: the service, the name, a trainer of the
    // character's own class.
    auto const suits = [&](CreatureData const& data) -> CreatureTemplate const*
    {
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(data.id);
        if (!creature || !creature->npcflag)
            return nullptr;

        if (!role.empty() && ToLower(NpcRoles(creature->npcflag)).find(role) == std::string::npos)
            return nullptr;

        // Invisible helpers such as "[DND] TAR Pedestal" carry vendor and repair flags too.
        if (IsPlaceholderNpc(creature->Name) || HiddenFromPlayers(data.id))
            return nullptr;

        // "Class trainer" means one for this character, since a rogue trainer is no use to a priest,
        // unless the question named a class: then the name words ("rogue") have done the selecting.
        if (role == "class trainer" && name.empty())
        {
            Trainer::Trainer const* trainer = sObjectMgr->GetTrainer(data.id);
            if (!trainer || trainer->GetTrainerType() != Trainer::Type::Class
                || trainer->GetTrainerRequirement() != player->getClass())
                return nullptr;
        }

        // A class trainer asked for by class name ("priest"): its trainer data says the class, the
        // title alone also matched pet and portal trainers.
        if (role == "class trainer" && !name.empty())
        {
            Trainer::Trainer const* trainer = sObjectMgr->GetTrainer(data.id);
            if (!trainer || trainer->GetTrainerType() != Trainer::Type::Class)
                return nullptr;

            // The class named decides, whatever the NPC is called.
            for (uint8 cls = 1; cls < sChrClassesStore.GetNumRows(); ++cls)
                if (ToLower(ClassNameOf(cls)) == name)
                    return trainer->GetTrainerRequirement() == cls ? creature : nullptr;
        }

        if (!name.empty() && !NpcNamed(*creature, name, role))
            return nullptr;

        return creature;
    };

    // Asked about a side ("where does a horde priest train"): the matching NPCs that serve that side,
    // wherever they are, one place after another with the busiest first. Not measured from the asker.
    if (bool sideStated = false; SideArgument(player, arguments, sideStated), sideStated)
    {
        bool const forAlliance = SideArgument(player, arguments, sideStated);
        struct Spot
        {
            CreatureData const* Data = nullptr;
            std::size_t         Count = 0;
        };

        std::map<uint32, Spot> zones; // zone -> one of them and how many stand there
        std::unordered_set<uint32> counted;
        for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
        {
            if (!IsOpenWorldMap(data.mapid) || counted.count(data.id) || !CreatureSpawnPresent(spawnId))
                continue;

            CreatureTemplate const* creature = suits(data);
            FactionTemplateEntry const* faction = creature ? sFactionTemplateStore.LookupEntry(creature->faction) : nullptr;
            if (!creature || HostileToSide(creature->faction, forAlliance)
                || (faction && !(faction->friendlyMask & (forAlliance ? FACTION_MASK_ALLIANCE : FACTION_MASK_HORDE))
                    && !(faction->ourMask & (forAlliance ? FACTION_MASK_ALLIANCE : FACTION_MASK_HORDE))))
                continue;

            counted.insert(data.id);
            uint32 const zoneId = sMapMgr->GetZoneId(PHASEMASK_NORMAL, data.mapid, data.posX, data.posY, data.posZ);
            Spot& spot = zones[zoneId];
            if (!spot.Data)
                spot.Data = &data;

            ++spot.Count;
        }

        char const* const side = forAlliance ? "Alliance" : "Horde";
        if (zones.empty())
            return Acore::StringFormat("Verdict (worked out by the server): no such NPC serving the {} is spawned in the "
                "open world. Say that; do not name one from memory.\n", side);

        std::vector<std::pair<uint32, Spot>> sorted(zones.begin(), zones.end());
        std::stable_sort(sorted.begin(), sorted.end(),
            [](auto const& a, auto const& b) { return a.second.Count > b.second.Count; });
        // The whole list is the answer, except where each place serves one race (riding trainers): asked about
        // one race, only its entry is. (Shown whole, "where do night elves learn riding" listed six places.)
        bool const byRace = std::any_of(sorted.begin(), sorted.end(),
            [](auto const& spot) { return !RidingTrainerRace(spot.second.Data->id).empty(); });
        std::string out = Acore::StringFormat("NPCs of this kind that serve the {}, in {} places (one NPC named for each "
            "place; several places have the same number of them, so call none \"the most\"). This was asked about a SIDE, not about the asker: no "
            "distance from the asker is given and \"nearest\" does not apply{}\n", side, sorted.size(),
            byRace ? "." : "; show every one of the entries below.");
        // A whole statement: as "for the Horde" alone it became the subject of the model's sentence.
        out += Acore::StringFormat("Verdict (worked out by the server): NPCs of this kind that serve the {} stand in {} "
            "places, the place with the most first; the list is not sorted by distance from the asker.{}\n", side,
            sorted.size(), DisplayRow(Parts({ Dim(Acore::StringFormat("for the {}: {} places", side, sorted.size())) })));
        for (std::size_t i = 0; i < std::min<std::size_t>(sorted.size(), 10); ++i)
        {
            CreatureData const& data = *sorted[i].second.Data;
            CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(data.id);
            uint32 zoneId = 0;
            uint32 areaId = 0;
            sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, data.mapid, data.posX, data.posY, data.posZ);
            std::string const place = PlaceName(data.mapid, zoneId, areaId);
            std::string const race = RidingTrainerRace(data.id);
            out += Acore::StringFormat("- npc:{} {}{}, {}{}{}{}{}\n", data.id, creature->Name,
                creature->SubName.empty() ? "" : " <" + creature->SubName + ">", place,
                ZoneCoordinates(zoneId, data.posX, data.posY),
                sorted[i].second.Count > 1 ? Acore::StringFormat(" ({} of them stand there)", sorted[i].second.Count)
                                           : std::string(),
                race.empty() ? std::string()
                             : Acore::StringFormat("; the riding trainer of the {} race: when the question names a "
                                   "race, this is the entry for it", race),
                DisplayRow(Parts({ Acore::StringFormat("[[npc:{}]]", data.id),
                    LabelledPlace(zoneId, data.posX, data.posY, place),
                    Dim(creature->SubName.empty() ? (role.empty() ? MainRole(NpcRoles(creature->npcflag)) : role)
                                                  : creature->SubName),
                    race.empty() ? std::string() : Dim("for " + race) })));
        }

        return out;
    }

    // Nearest spawn of each matching creature.
    std::map<uint32, std::pair<float, CreatureData const*>> nearest;
    for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
    {
        if (Landmass(data.mapid, data.posX, data.posY)
                != Landmass(player->GetMapId(), player->GetPositionX(), player->GetPositionY())
            || !CreatureSpawnPresent(spawnId))
            continue;

        CreatureTemplate const* creature = suits(data);
        if (!creature)
            continue;

        // The other side's NPCs are no use. One that wants a standing with its faction first stays
        // in: it is listed after the others, marked.
        if (NpcBarOf(creature->Entry, player, "serve").OtherSide)
            continue;

        // One that stands in the other faction's city or home zone cannot be reached either. Left out
        // here, so that with no other on this land the ones elsewhere are named: an Alliance warlock in
        // Tanaris got "1 found" and under it only "none outside the other faction's territory".
        {
            uint32 zoneId = 0;
            uint32 areaId = 0;
            sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, data.mapid, data.posX, data.posY, data.posZ);
            AreaTableEntry const* zone = sAreaTableStore.LookupEntry(zoneId);
            AreaTableEntry const* subzone = sAreaTableStore.LookupEntry(areaId);
            uint32 const enemy = player->GetTeamId() == TEAM_ALLIANCE ? AREATEAM_HORDE : AREATEAM_ALLY;
            if ((zone && zone->team == enemy) || (subzone && subzone->team == enemy))
                continue;
        }

        float const distance = player->GetDistance(data.posX, data.posY, data.posZ);
        auto const found = nearest.find(data.id);
        if (found == nearest.end() || distance < found->second.first)
            nearest[data.id] = { distance, &data };
    }

    // A service that does not go with the name ("class trainer" for a weapon master): the name alone.
    if (nearest.empty() && !role.empty() && !name.empty() && !BoolArgument(arguments, "keep_role"))
    {
        nlohmann::json byName = arguments;
        byName.erase("role");
        return FindNearby(player, byName);
    }

    if (nearest.empty())
    {
        // None within reach: where there is one all the same, on another continent or with the
        // other faction, so that the answer is "not here, but there" and not "there is none".
        constexpr std::size_t MaxElsewhereListed = 8;
        struct Far
        {
            CreatureData const* Data;
            NpcBar              Bar;
        };

        std::map<uint32, Far> elsewhere;
        for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
        {
            if (elsewhere.count(data.id) || !IsOpenWorldMap(data.mapid) || !CreatureSpawnPresent(spawnId))
                continue;

            CreatureTemplate const* creature = suits(data);
            if (!creature)
                continue;

            elsewhere[data.id] = { &data, NpcBarOf(creature->Entry, player, "serve") };
        }

        if (elsewhere.empty())
        {
            LastNearbyFoundNone = true;
            return "No matching NPC is spawned anywhere in the open world; every spawn was checked, so do not name "
                   "one from memory.";
        }

        std::vector<Far> far;
        for (auto const& [entry, spot] : elsewhere)
            far.push_back(spot);

        // The character's own side first, and of those the one in its home city: with none on this
        // continent that is where it would go.
        AreaTableEntry const* const home = HomeCity(player);
        auto const inHome = [home](Far const& spot)
        {
            return home && sMapMgr->GetZoneId(PHASEMASK_NORMAL, spot.Data->mapid, spot.Data->posX, spot.Data->posY,
                       spot.Data->posZ) == home->ID;
        };
        std::stable_sort(far.begin(), far.end(), [&inHome](Far const& a, Far const& b)
        {
            return a.Bar.Order() != b.Bar.Order() ? a.Bar.Order() < b.Bar.Order() : inHome(a) && !inHome(b);
        });
        std::string out = Acore::StringFormat("No matching NPC stands on the continent the character is on. These "
            "exist elsewhere ({} found, those that serve the character first; no distance from here):\n", far.size());
        ListMixed = true; // the first listed is the answer: no count of the others
        for (std::size_t i = 0; i < std::min(far.size(), MaxElsewhereListed); ++i)
        {
            CreatureData const& data = *far[i].Data;
            CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(data.id);
            uint32 zoneId = 0;
            uint32 areaId = 0;
            sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, data.mapid, data.posX, data.posY, data.posZ);
            std::string const place = PlaceName(data.mapid, zoneId, areaId);
            out += Acore::StringFormat("- npc:{} {}{} ({}), {}{}{}{}\n", data.id, creature->Name,
                creature->SubName.empty() ? "" : " <" + creature->SubName + ">", NpcRoles(creature->npcflag), place,
                ZoneCoordinates(zoneId, data.posX, data.posY),
                BarNote(far[i].Bar),
                DisplayRow(Parts({ Acore::StringFormat("[[npc:{}]]", data.id),
                    LabelledPlace(zoneId, data.posX, data.posY, place),
                    Dim(RoleLabel(*creature, role)),
                    far[i].Bar.RowPart })));
        }

        return out + Acore::StringFormat("Verdict (worked out by the server): none of these is on the continent the "
            "character is on{}. Say that.\n",
            !far.empty() && !far.front().Bar.Barred() && inHome(far.front())
                ? "; the first listed is in its home city, " + std::string(home->area_name[LOCALE_enUS]) : std::string());
    }

    std::vector<std::pair<float, CreatureData const*>> sorted;
    for (auto const& [entry, spawn] : nearest)
        sorted.push_back(spawn);

    std::sort(sorted.begin(), sorted.end(),
        [](auto const& left, auto const& right) { return left.first < right.first; });
    // One that will not deal with the character until it has a standing with its faction comes after
    // all that do.
    auto const barOf = [player](CreatureData const* data)
    {
        return NpcBarOf(data->id, player, "serve");
    };
    std::stable_partition(sorted.begin(), sorted.end(),
        [&barOf](auto const& spawn) { return !barOf(spawn.second).NeedsFaction; });
    // Those in a zone made for far higher levels after the rest: the nearest in a straight line can be
    // behind mountains in such a zone.
    std::stable_partition(sorted.begin(), sorted.end(), [player](auto const& spawn)
    {
        return !FarAboveLevel(spawn.second->mapid, spawn.second->posX, spawn.second->posY, spawn.second->posZ,
            player->GetLevel());
    });

    std::string out = Acore::StringFormat("Nearest to the player's current position ({} found, closest first; one in "
        "a zone made for far higher levels than the character's comes last, though it may be nearer in a straight "
        "line):\n", sorted.size());
    // A "nearest" list answers with the closest few: how many more of the kind exist further away is no
    // part of it ("12 more not shown" under where to repair, counted from the lines printed).
    ListMixed = true;
    // The other faction's cities and home zones hold NPCs that are friendly on paper (a generic
    // "Priest Trainer" in Undercity) but cannot be reached; leave those places out.
    uint32 const hostileTeam = player->GetTeamId() == TEAM_ALLIANCE ? AREATEAM_HORDE : AREATEAM_ALLY;
    std::size_t listed = 0;
    std::size_t hostile = 0;
    std::vector<std::string> namesListed;
    for (std::size_t i = 0; i < sorted.size() && listed < MaxNearbyListed; ++i)
    {
        CreatureData const& data = *sorted[i].second;
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(data.id);
        uint32 zoneId = 0;
        uint32 areaId = 0;
        sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, data.mapid, data.posX, data.posY, data.posZ);
        AreaTableEntry const* zone = sAreaTableStore.LookupEntry(zoneId);
        AreaTableEntry const* subzone = sAreaTableStore.LookupEntry(areaId);
        if ((zone && zone->team == hostileTeam) || (subzone && subzone->team == hostileTeam))
        {
            // Bounded: a search that only matches the enemy capital should not walk the whole map.
            if (++hostile > MaxNearbyListed * 4)
                break;

            continue;
        }

        // Several creatures can carry one name (a vendor with a copy for each season): the nearest
        // one stands for them all.
        if (std::find(namesListed.begin(), namesListed.end(), creature->Name) != namesListed.end())
            continue;

        namesListed.push_back(creature->Name);
        ++listed;
        std::string const place = PlaceName(data.mapid, zoneId, areaId);

        char const* const direction =
            CompassDirection(data.posX - player->GetPositionX(), data.posY - player->GetPositionY());
        std::string const coordinates = ZoneCoordinates(zoneId, data.posX, data.posY);
        NpcBar const bar = barOf(&data);
        out += Acore::StringFormat("- npc:{} {}{} ({}), {:.0f} yards {}, {}{}{}{}\n", data.id, creature->Name,
            creature->SubName.empty() ? "" : " <" + creature->SubName + ">", NpcRoles(creature->npcflag),
            sorted[i].first, direction, place, coordinates, BarNote(bar),
            DisplayRow(Parts({ NearbyPlace(zoneId, areaId, data.posX, data.posY, sorted[i].first, direction),
                Acore::StringFormat("[[npc:{}]]", data.id),
                Dim(RoleLabel(*creature, role)),
                zoneId ? std::string()
                       : Dim(Acore::StringFormat("{:.0f} yd {}", sorted[i].first, ShortDirection(direction))),
                bar.RowPart })));
    }

    if (!listed)
        out += "- none outside the other faction's territory\n";

    return out;
}

std::string NpcRef(uint32 entry)
{
    CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
    return creature ? Acore::StringFormat("npc:{} {}", entry, creature->Name) : Acore::StringFormat("npc:{}", entry);
}

std::string ItemRef(uint32 entry)
{
    ItemTemplate const* proto = sObjectMgr->GetItemTemplate(entry);
    return proto ? Acore::StringFormat("item:{} {}", entry, proto->Name1) : Acore::StringFormat("item:{}", entry);
}

// Where a game object is placed, e.g. "The Hinterlands (Shadra'Alor) 33.1, 72.4"; empty when it has
// no static spawn. Cached like NpcLocation.
std::string const& ObjectLocation(uint32 entry)
{
    static std::unordered_map<uint32, std::string> cache;
    auto const cached = cache.find(entry);
    if (cached != cache.end())
        return cached->second;

    std::vector<std::string> seen;
    std::string text;
    for (auto const& [spawnId, data] : sObjectMgr->GetAllGOData())
    {
        if (data.id != entry || seen.size() >= MaxSpawnsListed)
            continue;

        uint32 zoneId = 0;
        uint32 areaId = 0;
        sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, data.mapid, data.posX, data.posY, data.posZ);
        std::string place = PlaceName(data.mapid, zoneId, areaId);

        if (std::find(seen.begin(), seen.end(), place) != seen.end())
            continue;

        seen.push_back(place);
        text += (text.empty() ? "" : "; ") + place + ZoneCoordinates(zoneId, data.posX, data.posY);
    }

    return cache.emplace(entry, std::move(text)).first->second;
}

std::string NearestObjectText(Player* player, uint32 entry);

// A game object by name or id: altars, chests, books, forges and other things a quest sends the
// player to. Many have no visible model (a spot to use an item at), so the position matters.
std::string NodeFacts(uint32 entry);

std::string LookupObject(std::string_view query)
{
    auto const describe = [](GameObjectTemplate const& object)
    {
        std::string const& location = ObjectLocation(object.entry);
        RowPlace const place = ObjectPlace(object.entry);
        uint16 const away = place.Way.empty() && place.Where.empty() ? EventKeepingAway(false, object.entry) : 0;
        return Acore::StringFormat("object:{} {}{}, {}{}{}\n", object.entry, object.name,
            object.displayId ? "" : " (no visible model: it marks a spot, for example where an item is used)",
            away ? "NOT in the world now: only during " + EventWhen(away) + (location.empty() ? "" : "; then ")
                 : std::string(),
            location.empty() ? std::string(away ? "" : "not placed in the open world (summoned, or it has no spawn)")
                             : "found in " + location + NearestObjectText(ActivePlayer, object.entry),
            DisplayRow(Parts({ place.Way, Acore::StringFormat("[[object:{}]]", object.entry), place.Where,
                away ? Warn(EventName(away) + ", not running") : std::string() })))
            // A herb or an ore: the skill it asks for and where most of it grows. "Where do I find Mageroyal"
            // came back as the nearest node and three sample places, with no skill.
            + NodeFacts(object.entry);
    };

    uint32 id = 0;
    if (ParseIdQuery(query, id))
    {
        GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(id);
        return object ? describe(*object) : IdMiss("object", id);
    }

    std::string const lowered = ToLower(query);
    if (lowered.size() < 3)
        return Miss("Give at least three characters of the object's name.");

    // Not the developers' leftovers: "Doodad_Meetingstone01", "Meeting Stone - PT" in Development Land.
    std::vector<NameMatch> matches;
    for (auto const& [entry, object] : *sObjectMgr->GetGameObjectTemplates())
        if (std::string const lowerName = ToLower(object.name); !IsPlaceholderName(lowerName)
            && lowerName.find("doodad") == std::string::npos
            && ObjectLocation(entry).find("Development Land") == std::string::npos)
            MatchName(object.name, lowered, entry, matches);

    // Hundreds of objects are called "Forge" or "Meeting Stone". Of those with one name, the one
    // nearest to the character stands for all; one that is placed beats one that is not.
    {
        std::map<std::string, std::pair<float, NameMatch>> byName;
        for (NameMatch const& match : matches)
        {
            GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(match.Id);
            float const distance = ObjectPlace(match.Id).Distance
                + (ObjectLocation(match.Id).empty() ? 1.0e9f : 0.0f);
            auto const [slot, added] = byName.try_emplace(ToLower(object->name), distance, match);
            if (!added && distance < slot->second.first)
                slot->second = { distance, match };
        }

        // With one that is placed in the world, those that are not (summoned, scripted) are left out.
        bool const anyPlaced = std::any_of(byName.begin(), byName.end(),
            [](auto const& entry) { return entry.second.first < 1.5e9f; });
        matches.clear();
        for (auto const& [name, best] : byName)
            if (!anyPlaced || best.first < 1.5e9f)
                matches.push_back(best.second);
    }

    if (matches.empty())
        return Miss(Acore::StringFormat("No object name contains \"{}\". Names in the data can be spelled oddly "
                                   "(\"Alter\" for \"Altar\"); try one distinctive word.", query));

    std::size_t total = 0;
    KeepBest(matches, total);
    std::string out = total > matches.size()
        ? Acore::StringFormat("{} objects match; the {} with the closest name:\n", total, matches.size()) : std::string();
    for (NameMatch const& match : matches)
        if (GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(match.Id))
            out += describe(*object);

    return out;
}

// Game objects on a quest relation map: many quests start or end at a book, a corpse or a crate.
std::string QuestObjects(QuestRelations const* relations, uint32 questId)
{
    std::string out;
    std::size_t listed = 0;
    for (auto const& [objectEntry, quest] : *relations)
    {
        if (quest != questId)
            continue;

        GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(objectEntry);
        if (!object || ++listed > 3)
            continue;

        std::string const& location = ObjectLocation(objectEntry);
        out += Acore::StringFormat("{}the object \"{}\" (not an NPC){}", out.empty() ? "" : ", ", object->name,
            location.empty() ? "" : " in " + location);
    }

    return out;
}

std::string JoinSources(std::string const& npcs, std::string const& objects)
{
    return npcs.empty() ? objects : objects.empty() ? npcs : npcs + ", " + objects;
}

// NPCs on the creature side of a quest relation map (starters or enders).
std::string QuestNpcs(QuestRelations const* relations, uint32 questId, bool withPlace = false)
{
    std::string out;
    std::size_t listed = 0;
    for (auto const& [creature, quest] : *relations)
    {
        if (quest != questId)
            continue;

        if (++listed > 3)
            break;

        // The first one with where it stands: "hand it in" needs the place in the text too.
        std::string const& location = NpcLocation(creature);
        out += (out.empty() ? "" : ", ") + NpcRef(creature)
            + (withPlace && listed == 1 && !location.empty() ? " in " + location : std::string());
    }

    return out;
}

std::string Shorten(std::string const& text)
{
    return text.size() <= MaxQuestTextBytes ? text : text.substr(0, MaxQuestTextBytes) + "...";
}

std::unordered_map<uint32, std::vector<uint32>> const& QuestFollowers();
std::unordered_map<uint32, std::vector<uint32>> const& QuestPredecessors();

std::string QuestItemWhere(uint32 itemId);
RowPlace ObjectPlace(uint32 entry);

// Where a quest's item comes from, as row parts: "drops from [npc] <place>". The first creature, object or
// vendor QuestItemWhere names; nothing when the item is handed over or made during the quest.
std::string QuestItemSourceParts(uint32 itemId)
{
    std::string const where = QuestItemWhere(itemId);
    struct Kind { char const* Text; char const* Label; };
    for (Kind const kind : { Kind{ "dropped by", "drops from" }, Kind{ "looted from", "loot from" }, Kind{ "old by", "sold by" } })
    {
        std::size_t const at = where.find(kind.Text);
        if (at == std::string::npos)
            continue;

        for (std::string_view const prefix : { std::string_view("npc:"), std::string_view("object:") })
        {
            std::size_t const reference = where.find(prefix, at);
            uint32 entry = 0;
            if (reference == std::string::npos || !ParseId(std::string_view(where).substr(reference + prefix.size(),
                    where.find_first_not_of("0123456789", reference + prefix.size()) - reference - prefix.size()), entry)
                || !entry)
                continue;

            RowPlace const place = prefix[0] == 'n' ? CreaturePlace(entry) : ObjectPlace(entry);
            return Parts({ Dim(kind.Label), Acore::StringFormat("[[{}{}]]", prefix, entry), place.Way, place.Where });
        }
    }

    return {};
}

std::string QuestDetails(Quest const& quest, Player* player)
{
    uint32 const id = quest.GetQuestId();
    // Without a character (a lookup made from the console with nobody online) only the quest's own
    // data is known.
    std::string status = "unknown: no character is online for this lookup";
    bool finished = false;
    std::string verdict;
    if (player)
    {
        bool open = false;
        status = StageStatus(player, quest, finished, open);
        verdict = StagePart(StageOf(player, quest), quest);
        if (player->GetQuestStatus(id) == QUEST_STATUS_COMPLETE && !finished)
            status += "; hand it in at the place under \"turned in to\"";
    }

    // The quest's own entry says where the character stands with it. Its parts (what it asks for and where
    // that is, who gives and takes it, what it pays) have entries of their own, also for a finished quest:
    // "tell me all about <a quest already done>" came back as the one row "done" and nothing else.
    // Whether it can be done again: "is X a daily" was answered "not a daily" from a text that did not say.
    char const* const repeats = quest.IsDaily() ? "a daily quest" : quest.IsWeekly() ? "a weekly quest"
        : quest.IsRepeatable() ? "a repeatable quest" : "";
    std::string out = Acore::StringFormat("quest:{} {} (level {}, requires level {}{}){}\n", id, quest.GetTitle(),
        QuestLevelText(player, quest), quest.GetMinLevel(),
        *repeats ? std::string(", ") + repeats : std::string(", done once: not a daily or repeatable quest"),
        DisplayRow(Parts({ Acore::StringFormat("[[quest:{}]]", id), Dim("level " + QuestLevelText(player, quest)),
            *repeats ? Dim(repeats + 2) : std::string(), verdict })));

    out += Acore::StringFormat("  player status: {}\n", status);
    if (!quest.GetObjectives().empty())
    {
        // The quest's own words as an entry: what to do, in the game's text.
        std::string plain;
        for (char const c : Shorten(quest.GetObjectives()))
            plain += c == '[' || c == ']' || c == '|' || c == '^' || static_cast<unsigned char>(c) < 0x20 ? ' ' : c;

        out += "  objectives: " + Shorten(quest.GetObjectives()) + DisplayRow(Parts({ plain })) + "\n";
    }

    for (uint32 i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
    {
        int32 const target = quest.RequiredNpcOrGo[i];
        if (!target || !quest.RequiredNpcOrGoCount[i])
            continue;

        // Each objective comes with where it is, so "where do I find them" is answered from data.
        if (target > 0)
        {
            std::string const& location = NpcLocation(target);
            // The arrow of the row points at the creature to fight when the target itself is a
            // stand-in with no spawn.
            uint32 pointAt = static_cast<uint32>(target);
            if (!HasSpawn(pointAt))
            {
                for (uint32 const giver : KillCreditGivers(pointAt))
                    if (HasSpawn(giver))
                    {
                        pointAt = giver;
                        break;
                    }

                if (pointAt == static_cast<uint32>(target))
                    for (int32 const summoner : Summoners(pointAt))
                        if (summoner > 0 && HasSpawn(static_cast<uint32>(summoner)))
                        {
                            pointAt = static_cast<uint32>(summoner);
                            break;
                        }
            }

            RowPlace const place = CreaturePlace(pointAt);
            out += Acore::StringFormat("  needs: {}x {} - {}{}\n", quest.RequiredNpcOrGoCount[i], NpcRef(target),
                location.empty() ? std::string("no fixed spawn: summoned during the quest, or inside an instance")
                                 : "found in " + location,
                DisplayRow(Parts({ place.Way, Acore::StringFormat("[[npc:{}]]", pointAt),
                    Dim(Acore::StringFormat("{}x for the quest", quest.RequiredNpcOrGoCount[i])), place.Where })));
        }
        else if (GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(-target))
        {
            std::string const& location = ObjectLocation(-target);
            RowPlace const place = ObjectPlace(static_cast<uint32>(-target));
            out += Acore::StringFormat("  needs: {}x object:{} {} - {}{}\n", quest.RequiredNpcOrGoCount[i], -target,
                object->name, location.empty() ? std::string("not placed in the open world") : "found in " + location,
                DisplayRow(Parts({ place.Way, Acore::StringFormat("[[object:{}]]", -target),
                    Dim(Acore::StringFormat("{}x for the quest", quest.RequiredNpcOrGoCount[i])), place.Where })));
        }
    }

    for (uint32 i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; ++i)
        if (quest.RequiredItemId[i] && quest.RequiredItemCount[i])
        {
            // The item with where it comes from: "[item]  1x for the quest" alone left out who drops it.
            std::string const source = QuestItemSourceParts(quest.RequiredItemId[i]);
            out += Acore::StringFormat("  needs: {}x {} - {}{}\n", quest.RequiredItemCount[i],
                ItemRef(quest.RequiredItemId[i]), QuestItemWhere(quest.RequiredItemId[i]),
                DisplayRow(Parts({ Acore::StringFormat("[[item:{}]]", quest.RequiredItemId[i]),
                    Dim(Acore::StringFormat(source.empty() ? "{}x for the quest" : "{}x", quest.RequiredItemCount[i])),
                    source })));
        }

    // An item handed over when the quest is accepted is usually the tool for it: say where it is used.
    if (uint32 const given = quest.GetSrcItemId())
        if (ItemTemplate const* proto = sObjectMgr->GetItemTemplate(given))
            out += Acore::StringFormat("  given when accepted: {}\n{}", ItemRef(given), ItemUse(*proto));

    // One NPC that both gives and takes the quest gets one entry, not two that look the same.
    uint32 const firstGiver = FirstQuestNpc(sObjectMgr->GetCreatureQuestRelationMap(), id);
    uint32 const firstTaker = FirstQuestNpc(sObjectMgr->GetCreatureQuestInvolvedRelationMap(), id);
    std::string const starters = JoinSources(QuestNpcs(sObjectMgr->GetCreatureQuestRelationMap(), id, true),
        QuestObjects(sObjectMgr->GetGOQuestRelationMap(), id));
    if (!starters.empty())
        out += "  given by: " + starters
            + QuestNpcRow(firstGiver, firstGiver == firstTaker ? "gives and takes the quest" : "gives the quest")
            + "\n";

    std::string const enders = JoinSources(QuestNpcs(sObjectMgr->GetCreatureQuestInvolvedRelationMap(), id, true),
        QuestObjects(sObjectMgr->GetGOQuestInvolvedRelationMap(), id));
    out += "  turned in to: " + (enders.empty() ? std::string("unknown, not in the database; do not guess") : enders)
        + (firstGiver == firstTaker && !starters.empty() ? std::string()
               : QuestNpcRow(firstTaker, "takes the quest"))
        + "\n";

    for (uint32 i = 0; i < QUEST_REWARDS_COUNT; ++i)
        if (quest.RewardItemId[i])
            out += "  reward: " + ItemRef(quest.RewardItemId[i]) + "\n";

    for (uint32 i = 0; i < QUEST_REWARD_CHOICES_COUNT; ++i)
        if (quest.RewardChoiceItemId[i])
            out += "  reward choice: " + ItemRef(quest.RewardChoiceItemId[i]) + "\n";

    int32 const money = quest.GetRewOrReqMoney(player ? player->GetLevel() : uint8(quest.GetMinLevel()));
    if (money > 0)
        out += "  reward money: " + Money(static_cast<uint32>(money)) + "\n";

    // What it pays, as entries: the items every taker gets with the money, and the ones to choose from.
    {
        std::string fixed;
        std::string choices;
        for (uint32 i = 0; i < QUEST_REWARDS_COUNT; ++i)
            if (quest.RewardItemId[i])
                fixed += Acore::StringFormat("{}[[item:{}]]", fixed.empty() ? "" : "  ", quest.RewardItemId[i]);

        for (uint32 i = 0; i < QUEST_REWARD_CHOICES_COUNT; ++i)
            if (quest.RewardChoiceItemId[i])
                choices += Acore::StringFormat("{}[[item:{}]]", choices.empty() ? "" : "  ", quest.RewardChoiceItemId[i]);

        if (!fixed.empty() || money > 0)
            out += "  (the reward that every taker gets, as one entry)"
                + DisplayRow(Parts({ Dim("reward"), fixed, money > 0 ? Coins(static_cast<uint32>(money)) : std::string() })) + "\n";

        if (!choices.empty())
            out += "  (the rewards to choose one from, as one entry)"
                + DisplayRow(Parts({ Dim("reward, choose one"), choices })) + "\n";
    }

    if (uint32 const next = quest.GetNextQuestInChain())
        if (Quest const* following = sObjectMgr->GetQuestTemplate(next))
            out += Acore::StringFormat("  next in chain: quest:{} {}\n", next, following->GetTitle());

    // What gates it beyond "the one before": a quest that has to be in the log, a set of
    // alternatives of which one is done, a group that has to be done as a whole, a lead-in.
    if (int32 const before = quest.GetPrevQuestId(); before < 0)
        if (Quest const* other = sObjectMgr->GetQuestTemplate(static_cast<uint32>(-before)))
            out += Acore::StringFormat("  only offered while quest:{} {} is in the log (accepted, not yet handed in)\n",
                -before, other->GetTitle());

    if (int32 const group = quest.GetExclusiveGroup())
    {
        std::string others;
        std::size_t count = 0;
        auto const bounds = sObjectMgr->mExclusiveQuestGroups.equal_range(group);
        for (auto member = bounds.first; member != bounds.second; ++member)
            if (Quest const* other = member->second != id ? sObjectMgr->GetQuestTemplate(member->second) : nullptr)
                if (++count <= 6)
                    others += Acore::StringFormat("{}quest:{} {}", others.empty() ? "" : ", ", member->second,
                        other->GetTitle());

        if (count)
            out += Acore::StringFormat(group > 0 ? "  one of a set of alternatives: only one of them can be done, and "
                                                   "taking one closes the others: {}{}\n"
                                                 : "  one of a group that all have to be done before what follows "
                                                   "them opens: {}{}\n", others,
                count > 6 ? Acore::StringFormat(", and {} more", count - 6) : std::string());
    }

    if (uint32 const leadsTo = quest.GetBreadcrumbForQuestId())
        if (Quest const* other = sObjectMgr->GetQuestTemplate(leadsTo))
            out += Acore::StringFormat("  an optional lead-in to quest:{} {}: it is no longer offered once that one "
                                       "is taken or done\n", leadsTo, other->GetTitle());

    if (QuestFollowers().count(id) || QuestPredecessors().count(id))
        out += "  part of a chain: call quest_chain with this id for every stage in order and the character's "
               "progress through it\n";

    return out;
}

// What follows the details of the one quest a question is about: its entries are the answer as a whole (the
// player asked about this quest and wants all of it), and the sentence after them is kept (the session leaves
// a sentence out when no conclusion of the server stands behind it; this line is that backing).
constexpr char const* WholeQuestNote = "Explain (the server's data on this one quest): the entries above are the "
    "whole quest: show all of them, in this order. Add one sentence with what the entries do not say: "
    "what to do first, a level or chain warning, something useful from the lines that have no handle.\n";

std::string LookupQuest(Player* player, std::string_view query)
{
    uint32 id = 0;
    if (ParseIdQuery(query, id))
    {
        Quest const* quest = sObjectMgr->GetQuestTemplate(id);
        return quest ? QuestDetails(*quest, player) + WholeQuestNote : IdMiss("quest", id);
    }

    std::string const lowered = ToLower(query);
    if (lowered.size() < 3)
        return Miss("Give at least three characters of the quest title.");

    std::vector<NameMatch> matches;
    for (auto const& [questId, quest] : sObjectMgr->GetQuestTemplates())
        if (!IsPlaceholderName(ToLower(quest->GetTitle())))
            MatchName(quest->GetTitle(), lowered, questId, matches);

    if (matches.empty())
        return NameMiss("quest", query);

    // Several quests with the very same title are one quest in a version for each class, race or side ("An
    // Earnest Proposition" exists eighteen times): the one this character can take is the one meant. Shown the
    // first of them, a Horde player was sent to Ironforge for another class's reward.
    {
        std::vector<Quest const*> same;
        for (auto const& [questId, quest] : sObjectMgr->GetQuestTemplates())
            if (ToLower(quest->GetTitle()) == lowered)
                same.push_back(quest);

        if (same.size() > 1 && player)
        {
            // They may also be the steps of one chain under one title ("Goblin Sponsorship", five steps): then
            // the step the character is at is meant, the first it has not handed in. In id order, which is the
            // order of the steps.
            std::sort(same.begin(), same.end(),
                [](Quest const* a, Quest const* b) { return a->GetQuestId() < b->GetQuestId(); });
            Quest const* own = nullptr;
            Quest const* fitting = nullptr;
            for (Quest const* quest : same)
                if (player->SatisfyQuestClass(quest, false) && player->SatisfyQuestRace(quest, false))
                {
                    fitting = fitting ? fitting : quest;
                    if (!own && !player->GetQuestRewardStatus(quest->GetQuestId()))
                        own = quest;
                }

            own = own ? own : fitting;
            if (own)
                return Acore::StringFormat("{} quests have this exact title: versions for a class, race or side, or the "
                           "steps of one chain. The one for this character, the first it has not done (quest:{}):\n",
                           same.size(), own->GetQuestId())
                    + QuestDetails(*own, player) + WholeQuestNote;
        }
    }

    std::size_t total = 0;
    KeepBest(matches, total);
    std::string out = total > matches.size()
        ? Acore::StringFormat("{} quests match; the {} with the closest name:\n", total, matches.size()) : std::string();
    for (NameMatch const& match : matches)
        if (Quest const* quest = sObjectMgr->GetQuestTemplate(match.Id))
            out += QuestDetails(*quest, player);

    return matches.size() == 1 ? out + WholeQuestNote : out;
}

// Names go inside a wire token and then inside a client hyperlink: strip what would break either.
std::string CleanName(std::string_view name, std::size_t maxBytes)
{
    std::string out;
    for (char c : name)
    {
        if (out.size() >= maxBytes)
            break;

        if (static_cast<unsigned char>(c) >= 0x20 && c != '\\' && c != '^' && c != '|' && c != '[' && c != ']')
            out += c;
    }

    return out;
}

std::string StringArgument(nlohmann::json const& arguments, char const* key)
{
    auto const found = arguments.find(key);
    if (found == arguments.end())
        return {};

    if (found->is_string())
        return found->get<std::string>();

    return found->is_number_integer() ? std::to_string(found->get<long long>()) : std::string();
}

char const* DungeonTypeName(LFGDungeonEntry const& dungeon)
{
    switch (dungeon.TypeID)
    {
        case 1:  return "dungeon, 5 players";
        case 5:  return "heroic dungeon, 5 players";
        case 2:
        {
            // The size the map is set up for: the first difficulty of an old raid is 40 or 20
            // players, of a Burning Crusade raid 25 or 10.
            MapDifficulty const* setup = GetMapDifficultyData(dungeon.MapID, Difficulty(dungeon.Difficulty));
            bool const heroic = dungeon.Difficulty >= 2;
            switch (setup ? setup->maxPlayers : 0)
            {
                case 40: return "raid, 40 players";
                case 20: return "raid, 20 players";
                case 25: return heroic ? "heroic raid, 25 players" : "raid, 25 players";
                case 10: return heroic ? "heroic raid, 10 players" : "raid, 10 players";
                default: break;
            }

            switch (dungeon.Difficulty)
            {
                case 0:  return "raid, 10 players";
                case 1:  return "raid, 25 players";
                case 2:  return "heroic raid, 10 players";
                default: return "heroic raid, 25 players";
            }
        }
        default: return nullptr; // random-dungeon and holiday entries are not places
    }
}

// Creature entries spawned in each instance map, with the difficulties (spawn mask) they appear in.
// Built once: spawn data does not change while the server runs.
std::unordered_map<uint32, std::map<uint32, uint8>> const& InstanceSpawns()
{
    static std::unordered_map<uint32, std::map<uint32, uint8>> const spawns = []
    {
        std::unordered_map<uint32, std::map<uint32, uint8>> out;
        for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
        {
            MapEntry const* map = sMapStore.LookupEntry(data.mapid);
            if (!map || !map->IsDungeon())
                continue;

            for (uint32 const entry : { data.id, data.id2, data.id3 })
                if (entry)
                    out[data.mapid][entry] |= data.spawnMask;
        }

        return out;
    }();
    return spawns;
}

// The template a spawn uses on the given difficulty (heroic and 25-player versions are separate templates).
CreatureTemplate const* TemplateForDifficulty(uint32 entry, uint32 difficulty)
{
    CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
    if (creature && difficulty > 0 && difficulty < MAX_DIFFICULTY && creature->DifficultyEntry[difficulty - 1])
        if (CreatureTemplate const* harder = sObjectMgr->GetCreatureTemplate(creature->DifficultyEntry[difficulty - 1]))
            return harder;

    return creature;
}

bool InstanceMobRange(uint32 mapId, uint32 difficulty, uint32& low, uint32& high);

// "level 44-47", from what is actually spawned inside; empty when the map has no ordinary spawns.
std::string InstanceMobLevels(uint32 mapId, uint32 difficulty)
{
    uint32 lowest = 0;
    uint32 highest = 0;
    if (!InstanceMobRange(mapId, difficulty, lowest, highest))
        return {};

    return lowest == highest ? Acore::StringFormat("level {}", lowest)
                             : Acore::StringFormat("level {}-{}", lowest, highest);
}

bool InstanceMobRange(uint32 mapId, uint32 difficulty, uint32& lowest, uint32& highest)
{
    auto const spawns = InstanceSpawns().find(mapId);
    if (spawns == InstanceSpawns().end())
        return false;

    // What a group fights in an instance is elite. Quest givers, prisoners, pets and scripted helpers
    // are not, and their levels (often far off) would stretch the range into something meaningless.
    // Instances without elites fall back to everything that can be fought.
    std::vector<uint32> lows, highs, eliteLows, eliteHighs;
    for (auto const& [entry, mask] : spawns->second)
    {
        CreatureTemplate const* creature = (mask & (1 << difficulty)) ? TemplateForDifficulty(entry, difficulty)
                                                                        : nullptr;
        // Bosses are listed on their own; critters and invisible triggers say nothing about difficulty.
        if (!creature || creature->rank == CREATURE_ELITE_WORLDBOSS || creature->type == CREATURE_TYPE_CRITTER
            || (creature->flags_extra & CREATURE_FLAG_EXTRA_TRIGGER) || creature->maxlevel <= 1)
            continue;

        lows.push_back(creature->minlevel);
        highs.push_back(creature->maxlevel);
        if (creature->rank == CREATURE_ELITE_ELITE || creature->rank == CREATURE_ELITE_RAREELITE)
        {
            eliteLows.push_back(creature->minlevel);
            eliteHighs.push_back(creature->maxlevel);
        }
    }

    if (!eliteHighs.empty())
    {
        lows = eliteLows;
        highs = eliteHighs;
    }

    if (highs.empty())
        return false;

    // One in twenty kinds at either end is left out: a single level 80 event creature among a
    // hundred level 50 ones (Blackrock Depths) says nothing about the place.
    std::sort(lows.begin(), lows.end());
    std::sort(highs.begin(), highs.end());
    std::size_t const skip = lows.size() / 20;
    lowest = lows[skip];
    highest = std::max(lowest, highs[highs.size() - 1 - skip]);

    return true;
}

// Zone the instance is entered from, e.g. "Tanaris (Zul'Farrak)"; empty when no entrance trigger is known.
std::string InstanceEntrance(uint32 mapId, uint32* map = nullptr, float* x = nullptr, float* y = nullptr, float* z = nullptr,
    bool openWorldOnly = true)
{
    for (auto const& [triggerId, teleport] : sObjectMgr->GetAllAreaTriggerTeleports())
    {
        if (teleport.target_mapId != mapId)
            continue;

        AreaTrigger const* trigger = sObjectMgr->GetAreaTrigger(triggerId);
        if (!trigger || trigger->map == mapId)
            continue;

        // A door in the open world first, not the one inside a neighbouring instance (Lower Blackrock
        // Spire is also entered from Blackwing Lair's side).
        MapEntry const* doorMapEntry = sMapStore.LookupEntry(trigger->map);
        if (openWorldOnly && (!doorMapEntry || doorMapEntry->Instanceable()))
            continue;

        uint32 zoneId = 0;
        uint32 areaId = 0;
        sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, trigger->map, trigger->x, trigger->y, trigger->z);
        // The area found at the door says which zone it belongs to; at a border the terrain can name the
        // neighbour (the Razorfen Downs door came out as Dustwallow Marsh, its area is in The Barrens).
        if (AreaTableEntry const* area = sAreaTableStore.LookupEntry(areaId); area && area->zone && area->zone != zoneId)
            zoneId = area->zone;

        // And the open-world area named after the instance, when the game has one, is where its door is.
        if (MapEntry const* instance = sMapStore.LookupEntry(mapId); instance && instance->name[LOCALE_enUS])
            for (uint32 id = 0; id < sAreaTableStore.GetNumRows(); ++id)
                if (AreaTableEntry const* area = sAreaTableStore.LookupEntry(id);
                    area && area->mapid == trigger->map && area->zone && area->area_name[LOCALE_enUS]
                    && std::string_view(area->area_name[LOCALE_enUS]) == instance->name[LOCALE_enUS])
                {
                    zoneId = area->zone;
                    areaId = area->ID;
                    break;
                }

        std::string place = PlaceName(trigger->map, zoneId, areaId);
        if (place == "unknown map")
            place.clear();

        if (!place.empty())
        {
            if (map)
            {
                *map = trigger->map;
                *x = trigger->x;
                *y = trigger->y;
                *z = trigger->z;
            }

            return place;
        }
    }

    // No door in the open world (Molten Core is entered from inside Blackrock Depths): any door.
    return openWorldOnly ? InstanceEntrance(mapId, map, x, y, z, false) : std::string();
}

// Letters and digits only, lowercase: "Stormwind City" and "StormwindCity" compare equal.
std::string Squash(std::string_view text)
{
    std::string out;
    for (char c : text)
        if (std::isalnum(static_cast<unsigned char>(c)))
            out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    return out;
}

// The core's hand-placed teleport point for a zone, matched by name: "Stormwind City" is listed as
// "Stormwind", "The Hinterlands" as "Hinterlands".
GameTele const* ZoneArrivalPoint(std::string const& zoneName, uint32 mapId)
{
    std::string const full = Squash(zoneName);
    std::string shortened = full;
    if (shortened.compare(0, 3, "the") == 0)
        shortened.erase(0, 3);

    if (shortened.size() > 4 && shortened.compare(shortened.size() - 4, 4, "city") == 0)
        shortened.erase(shortened.size() - 4);

    GameTele const* fallback = nullptr;
    for (auto const& [id, tele] : sObjectMgr->GetGameTeleMap())
    {
        if (tele.mapId != mapId)
            continue;

        std::string const name = Squash(tele.name);
        if (name == full)
            return &tele;

        if (name == shortened)
            fallback = &tele;
    }

    return fallback;
}

// The spot outside an instance where its portal is: where leaving the instance puts you, or
// failing that the trigger that leads in.
bool InstanceEntrancePosition(uint32 mapId, TravelTarget& out)
{
    if (AreaTriggerTeleport const* exit = sObjectMgr->GetGoBackTrigger(mapId))
        if (exit->target_mapId != mapId)
        {
            out.Map = exit->target_mapId;
            out.X = exit->target_X;
            out.Y = exit->target_Y;
            out.Z = exit->target_Z;
            out.Orientation = exit->target_Orientation;
            return true;
        }

    for (auto const& [triggerId, teleport] : sObjectMgr->GetAllAreaTriggerTeleports())
    {
        if (teleport.target_mapId != mapId)
            continue;

        AreaTrigger const* trigger = sObjectMgr->GetAreaTrigger(triggerId);
        if (!trigger || trigger->map == mapId)
            continue;

        out.Map = trigger->map;
        out.X = trigger->x;
        out.Y = trigger->y;
        out.Z = trigger->z;
        out.Orientation = trigger->orientation;
        return true;
    }

    return false;
}

// The spawn of a creature closest to the player; a spawn inside an instance resolves to that
// instance's entrance.
bool NearestSpawn(Player* player, uint32 entry, TravelTarget& out)
{
    CreatureData const* best = nullptr;
    float bestDistance = 0.0f;
    bool bestSameMap = false;
    bool bestInstanced = true;
    for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
    {
        if (data.id != entry && data.id2 != entry && data.id3 != entry)
            continue;

        MapEntry const* map = sMapStore.LookupEntry(data.mapid);
        bool const instanced = !map || map->Instanceable();
        bool const sameMap = !instanced && OnPlayersLand(player, data.mapid, data.posX, data.posY);
        float const distance = sameMap ? player->GetDistance(data.posX, data.posY, data.posZ) : 0.0f;

        // Open world beats instances, the player's own map beats other maps, then the shortest way.
        bool const better = !best || (bestInstanced && !instanced) || (!bestSameMap && sameMap)
            || (bestSameMap && sameMap && distance < bestDistance);
        if (!better || (instanced && !bestInstanced))
            continue;

        best = &data;
        bestDistance = distance;
        bestSameMap = sameMap;
        bestInstanced = instanced;
    }

    if (!best)
        return false;

    if (bestInstanced)
        return InstanceEntrancePosition(best->mapid, out);

    out.Map = best->mapid;
    out.X = best->posX;
    out.Y = best->posY;
    out.Z = best->posZ + TravelLift;
    out.Orientation = best->orientation;
    return true;
}

// The placement of a game object closest to the player, outside instances, at its stored height.
bool NearestObjectSpawn(Player* player, uint32 entry, TravelTarget& out)
{
    GameObjectData const* best = nullptr;
    float bestDistance = 0.0f;
    for (auto const& [spawnId, data] : sObjectMgr->GetAllGOData())
    {
        MapEntry const* map = sMapStore.LookupEntry(data.mapid);
        if (data.id != entry || !map || map->Instanceable())
            continue;

        bool const sameMap = OnPlayersLand(player, data.mapid, data.posX, data.posY);
        float const distance = sameMap ? player->GetDistance(data.posX, data.posY, data.posZ) : 1.0e9f;
        if (!best || distance < bestDistance)
        {
            best = &data;
            bestDistance = distance;
        }
    }

    if (!best)
        return false;

    out.Map = best->mapid;
    out.X = best->posX;
    out.Y = best->posY;
    out.Z = best->posZ + TravelLift;
    out.Orientation = best->orientation;
    return true;
}

uint32 FirstQuestNpc(QuestRelations const* relations, uint32 questId)
{
    for (auto const& [creature, quest] : *relations)
        if (quest == questId)
            return creature;

    return 0;
}

std::string InstanceBosses(uint32 mapId, uint32 difficulty, bool rows = true)
{
    DungeonEncounterList const* encounters = sObjectMgr->GetDungeonEncounterList(mapId, Difficulty(difficulty));
    if (!encounters)
        return {};

    std::string out;
    for (DungeonEncounter const* encounter : *encounters)
    {
        CreatureTemplate const* boss = encounter->creditType == ENCOUNTER_CREDIT_KILL_CREATURE
            ? TemplateForDifficulty(encounter->creditEntry, difficulty) : nullptr;
        if (boss)
            out += Acore::StringFormat("    - npc:{} {}, level {}{}\n", encounter->creditEntry,
                sObjectMgr->GetCreatureTemplate(encounter->creditEntry)->Name, LevelText(*boss),
                rows ? DisplayRow(Parts({ Acore::StringFormat("[[npc:{}]]", encounter->creditEntry),
                           Dim("boss, level " + LevelText(*boss)) }))
                     : std::string());
        else if (encounter->dbcEntry && encounter->dbcEntry->encounterName[LOCALE_enUS])
            out += Acore::StringFormat("    - {}\n", encounter->dbcEntry->encounterName[LOCALE_enUS]);
    }

    return out;
}

// What this server demands before letting the player in; empty when there is no rule.
std::string InstanceRequirements(Player* player, uint32 mapId, uint32 difficulty)
{
    DungeonProgressionRequirements const* rules = sObjectMgr->GetAccessRequirement(mapId, Difficulty(difficulty));
    if (!rules)
        return {};

    std::string out;
    // Each requirement is an entry of its own, so "what do I need to enter" is answered with these.
    if (rules->levelMin)
        out += Acore::StringFormat("    - minimum level {}{}\n", rules->levelMin,
            DisplayRow(Parts({ Acore::StringFormat("minimum level {}", rules->levelMin),
                player->GetLevel() >= rules->levelMin ? Good("met")
                    : Bad(Acore::StringFormat("too low: you are {}", player->GetLevel())) })));

    if (rules->levelMax)
        out += Acore::StringFormat("    - maximum level {}{}\n", rules->levelMax,
            DisplayRow(Parts({ Acore::StringFormat("maximum level {}", rules->levelMax),
                player->GetLevel() <= rules->levelMax ? Good("met")
                    : Bad(Acore::StringFormat("too high: you are {}", player->GetLevel())) })));

    if (rules->reqItemLevel)
        out += Acore::StringFormat("    - average item level {} or higher{}\n", rules->reqItemLevel,
            DisplayRow(Parts({ Acore::StringFormat("average item level {}", rules->reqItemLevel), Dim("or higher") })));

    auto const applies = [player](ProgressionRequirement const* rule)
    {
        return rule && (rule->faction == TEAM_NEUTRAL || rule->faction == player->GetTeamId());
    };

    for (ProgressionRequirement const* rule : rules->items)
        if (applies(rule))
            out += Acore::StringFormat("    - must carry {}{}{}\n", ItemRef(rule->id),
                rule->checkLeaderOnly ? " (group leader only)" : "",
                DisplayRow(Parts({ Acore::StringFormat("[[item:{}]]", rule->id),
                    Dim(rule->checkLeaderOnly ? "group leader must carry it" : "must be carried") })));

    for (ProgressionRequirement const* rule : rules->quests)
        if (applies(rule))
        {
            Quest const* quest = sObjectMgr->GetQuestTemplate(rule->id);
            out += Acore::StringFormat("    - must have completed quest:{} {}{}{}\n", rule->id,
                quest ? quest->GetTitle() : "", rule->checkLeaderOnly ? " (group leader only)" : "",
                DisplayRow(Parts({ Acore::StringFormat("[[quest:{}]]", rule->id),
                    Dim(rule->checkLeaderOnly ? "group leader must have done it" : "must be completed"),
                    player->GetQuestRewardStatus(rule->id) ? Good("done") : std::string() })));
        }

    for (ProgressionRequirement const* rule : rules->achievements)
        if (applies(rule))
        {
            AchievementEntry const* achievement = sAchievementStore.LookupEntry(rule->id);
            out += Acore::StringFormat("    - must have the achievement \"{}\"{}\n",
                achievement && achievement->name[LOCALE_enUS] ? achievement->name[LOCALE_enUS] : "unknown",
                rule->checkLeaderOnly ? " (group leader only)" : "");
        }

    return out;
}

// Whether the player's group, as it is right now, fits a dungeon: one line per member, what is
// missing, and a verdict. Worked out here because a model left to judge this tends to say "yes".
std::string GroupCheck(Player* player, LFGDungeonEntry const& dungeon)
{
    uint32 const needed = dungeon.TypeID != 2 ? 5 : (dungeon.Difficulty == 0 || dungeon.Difficulty == 2) ? 10 : 25;

    // The level to measure the group against: the strongest boss, else the level the place is tuned for.
    uint32 bossLevel = 0;
    if (DungeonEncounterList const* encounters =
            sObjectMgr->GetDungeonEncounterList(dungeon.MapID, Difficulty(dungeon.Difficulty)))
        for (DungeonEncounter const* encounter : *encounters)
            if (encounter->creditType == ENCOUNTER_CREDIT_KILL_CREATURE)
                if (CreatureTemplate const* boss = TemplateForDifficulty(encounter->creditEntry, dungeon.Difficulty))
                    bossLevel = std::max<uint32>(bossLevel, boss->minlevel);

    if (!bossLevel)
        bossLevel = dungeon.TargetLevelMax ? dungeon.TargetLevelMax : dungeon.MaxLevel;

    std::vector<GroupMember> members = GroupMembers(player);
    if (members.empty())
    {
        // Alone: the player is the whole group.
        GroupMember self;
        self.Name = player->GetName();
        self.Level = player->GetLevel();
        self.Online = true;
        self.IsSelf = true;
        members.push_back(std::move(self));
    }

    std::string out = Acore::StringFormat("  group check (needs {} players with a tank and a healer; bosses are level "
                                          "{}):\n", needed, bossLevel);
    std::string tanks;
    std::string maybeTanks;
    std::string healers;
    std::vector<std::string> problems;
    std::vector<std::string> notes; // worth saying, but not a reason to call the group unready
    uint32 offline = 0;
    for (GroupMember const& member : members)
    {
        // Talents and, for a bot, the mode it is in: the mode is what it does, the talents how well.
        std::string role = member.Spec.empty() ? std::string("no talents spent")
            : "talents: " + member.Spec + ", " + member.TalentRole;
        if (member.Bot)
            role += "; bot mode: " + member.BotRole;

        bool const tankTalents = member.TalentRole == "tank" || member.TalentRole == "tank or melee damage";
        if (!member.Online)
        {
            ++offline;
            role = "offline, role unknown";
        }
        else if (member.Role.empty())
            role = member.IsSelf && members.size() == 1 ? "see the character state"
                                                        : "no talents spent, role unknown";
        else if (member.Bot && member.BotRole == "tank" && !tankTalents)
            notes.push_back(member.Name + " is in tank mode with " + member.Spec + " talents: it will tank, but a "
                "tank spec holds up better");
        else if (member.Bot && member.BotRole != "tank" && member.TalentRole == "tank")
            notes.push_back(member.Name + " has tank talents but is not in tank mode");
        else if (member.Bot && member.BotRole == "healer" && member.TalentRole != "healer")
            notes.push_back(member.Name + " is in healer mode with " + member.Spec + " talents");
        else if (member.Bot && member.BotRole != "healer" && member.TalentRole == "healer")
            notes.push_back(member.Name + " has healer talents but is not in healer mode");

        std::string level = "level is fine";
        if (member.Level + 3 < bossLevel)
        {
            level = Acore::StringFormat("{} levels below the bosses", bossLevel - member.Level);
            problems.push_back(Acore::StringFormat("{} is {} levels below the bosses", member.Name,
                bossLevel - member.Level));
        }

        out += Acore::StringFormat("    - {}: level {} {} ({}) - {}{}\n", member.Name, member.Level, member.Class, role,
            level, DisplayRow(Parts({ Acore::StringFormat("[[member:{}]]", member.Name),
                Dim(Acore::StringFormat("{} {}", member.Level, member.Class)),
                !member.Online ? Bad("offline") : Dim(member.Bot && !member.BotRole.empty() ? member.BotRole : member.Role),
                level == "level is fine" ? std::string() : Warn(level) })));
        if (member.Role == "tank")
            tanks += (tanks.empty() ? "" : ", ") + member.Name;
        else if (member.Role == "tank or melee damage")
            maybeTanks += (maybeTanks.empty() ? "" : ", ") + member.Name;
        else if (member.Role == "healer")
            healers += (healers.empty() ? "" : ", ") + member.Name;
    }

    if (members.size() < needed)
        problems.insert(problems.begin(), Acore::StringFormat("only {} of {} players, {} more needed",
            members.size(), needed, needed - members.size()));

    if (offline)
        problems.push_back(
            Acore::StringFormat("{} member(s) offline, so their role and gear cannot be judged", offline));

    if (tanks.empty())
        problems.push_back(maybeTanks.empty() ? std::string("no tank")
            : "no confirmed tank (" + maybeTanks + " could tank, depending on how they play)");

    if (healers.empty())
        problems.push_back("no healer");

    out += Acore::StringFormat("    tank: {}; healer: {}\n", tanks.empty() ? "none confirmed" : tanks,
        healers.empty() ? "none" : healers);
    for (std::string const& note : notes)
        out += "    note: " + note + "\n";

    // How to report it is said here, where the verdict is, and not in every prompt.
    static constexpr std::string_view howToReport =
        "    (Report this verdict in friendly, plain words, for example \"almost there, you need one more "
        "player\"; show each member once and say what is missing. Never say yes when the verdict is \"not quite "
        "yet\", and never judge the group by the player alone.)\n";
    if (problems.empty())
        return out + "    verdict: good to go - full group, tank and healer present, levels fine\n"
            + std::string(howToReport);

    out += "    verdict: not quite yet -";
    for (std::size_t i = 0; i < problems.size(); ++i)
        out += (i ? "; " : " ") + problems[i];

    return out + "\n" + std::string(howToReport);
}

// The battlegrounds with the levels the game lets in, from the client's list and the bracket data: by name
// ("what level for Isle of Conquest" was answered "not in this server's data") or all of them.
std::string Battlegrounds(std::string const& name, uint32 forLevel = 0)
{
    std::string out;
    for (uint32 i = 0; i < sBattlemasterListStore.GetNumRows(); ++i)
    {
        BattlemasterListEntry const* entry = sBattlemasterListStore.LookupEntry(i);
        // One map each: the entry with several maps is the "random battleground" queue, not a battleground.
        if (!entry || entry->type != 3 || !entry->name[LOCALE_enUS] || !*entry->name[LOCALE_enUS] || entry->mapid[0] < 0
            || entry->mapid[1] >= 0)
            continue;

        if (!name.empty() && !ContainsAllWords(ToLower(entry->name[LOCALE_enUS]), name))
            continue;

        uint32 low = 0, high = 0;
        for (uint32 level = 1; level <= sWorld->getIntConfig(CONFIG_MAX_PLAYER_LEVEL); ++level)
            if (GetBattlegroundBracketByLevel(static_cast<uint32>(entry->mapid[0]), level))
            {
                low = low ? low : level;
                high = level;
            }

        if (!low)
            continue;

        // How many play on each side, from the server's battleground table.
        BattlegroundTemplate const* setup = sBattlegroundMgr->GetBattlegroundTemplateByTypeId(static_cast<BattlegroundTypeId>(entry->id));
        std::string const teams = setup && setup->MaxPlayersPerTeam
            ? Acore::StringFormat(", {} to {} players a side", setup->MinPlayersPerTeam, setup->MaxPlayersPerTeam) : std::string();
        // With a level asked about every battleground stays in the list, each with its verdict: one that the
        // level cannot join yet was left out, and "can a 51 do Eye of the Storm" lost its "from level 61".
        std::string const verdict = !forLevel ? std::string()
            : forLevel < low ? " " + Warn(Acore::StringFormat("Level {} cannot join yet", forLevel)) + "."
            : forLevel > high ? std::string()
            : " " + Good(Acore::StringFormat("Level {} can join", forLevel)) + ".";
        out += Acore::StringFormat("- {}: a battleground for level {} to {}{}{}{}\n", entry->name[LOCALE_enUS], low, high, teams,
            !forLevel ? "" : forLevel < low ? "; the level asked about CANNOT join yet" : "; the level asked about CAN join",
            DisplayRow(Acore::StringFormat("{} is a battleground for levels {}-{}{}.{}", entry->name[LOCALE_enUS], low, high,
                teams, verdict)));
    }

    return out;
}

std::string LookupDungeonOf(Player* player, nlohmann::json const& arguments);
uint32 LevelInQuestion();

// Whether the asker is in a group goes with every dungeon answer: "what dungeon should my group run" was
// answered for the asker alone, with no word on the group, round after round.
std::string LookupDungeon(Player* player, nlohmann::json const& arguments)
{
    std::string out = LookupDungeonOf(player, arguments);
    if (LastLookupMissed || BoolArgument(arguments, "group_check") || BoolArgument(arguments, "battlegrounds"))
        return out;

    if (Group const* group = player->GetGroup())
        out += Acore::StringFormat("\nThe asker is in a group of {}. For a question about \"my group\" or \"we\", call "
            "again with group_check true: that judges every member.\n", group->GetMembersCount());
    else
        out += "\nThe asker is in NO group. For a question about \"my group\" or \"we\": say that it has no group, "
               "then answer for the asker alone. The entry to show in that case only:" + DisplayRow("You are in no group, so this is for you alone.")
            + "\n";

    return out;
}

std::string LookupDungeonOf(Player* player, nlohmann::json const& arguments)
{
    std::string const name = ToLower(Trim(StringArgument(arguments, "name")));
    if (BoolArgument(arguments, "battlegrounds"))
    {
        // With a level: only the ones that level can join.
        uint32 forLevel = 0;
        ParseId(Trim(StringArgument(arguments, "level")), forLevel);
        if (std::string const all = Battlegrounds({}, forLevel); !all.empty())
            return (forLevel ? Acore::StringFormat("The battlegrounds of this game version, each with whether level {} can "
                                   "join it", forLevel)
                             : std::string("The battlegrounds of this game version and the levels that can join each"))
                + " (a battleground is joined through its queue or at a battlemaster, not walked into; nearby with "
                  "role battlemaster finds one):\n" + all
                + "These entries are the whole list: show all of them, in this order.\n";

        if (forLevel)
            return Acore::StringFormat("Verdict (worked out by the server): no battleground can be joined at level {}.{}\n",
                forLevel, DisplayRow(Acore::StringFormat("No battleground can be joined at level {}.", forLevel)));
    }

    if (!name.empty())
        if (std::string const found = Battlegrounds(name); !found.empty())
            return "This is a battleground, not a dungeon (it is joined through its queue, not walked into):\n" + found;

    uint32 level = 0;
    ParseId(Trim(StringArgument(arguments, "level")), level);

    std::string const only = ToLower(std::string(Trim(StringArgument(arguments, "only"))));
    // Sorted by the level the place is tuned for, then by name.
    std::map<std::pair<uint32, std::string>, LFGDungeonEntry const*> matches;
    for (uint32 i = 0; i < sLFGDungeonStore.GetNumRows(); ++i)
    {
        LFGDungeonEntry const* dungeon = sLFGDungeonStore.LookupEntry(i);
        if (!dungeon || !dungeon->Name[LOCALE_enUS] || !DungeonTypeName(*dungeon))
            continue;

        // Only raids, only heroics or only plain dungeons, when the question asks for one kind ("which raid first
        // at 80" got the 5-player dungeons, which come first in the list).
        if ((only == "raids" && dungeon->TypeID != 2) || (only == "heroics" && dungeon->TypeID != 5)
            || (only == "dungeons" && dungeon->TypeID != 1))
            continue;

        std::string const dungeonName = dungeon->Name[LOCALE_enUS];
        // Also by the name of its map: the Dungeon Finder's "The Black Morass" is the map "Opening of the Dark
        // Portal", and a question that used the map's name got "cannot find".
        if (!name.empty() && !ContainsAllWords(ToLower(dungeonName), name))
        {
            MapEntry const* map = sMapStore.LookupEntry(dungeon->MapID);
            if (!map || !map->name[LOCALE_enUS] || !ContainsAllWords(ToLower(map->name[LOCALE_enUS]), name))
                continue;
        }

        // A dungeon asked for by name is answered whatever the level.
        if (level && name.empty() && (level < dungeon->MinLevel || level > dungeon->MaxLevel))
            continue;

        // A holiday boss (Coren Direbrew, The Crown Chemical Co.) is no pick while its holiday is not
        // on: it stood second in the list for level 80 with Brewfest 270 days away. Asked for by name
        // it is still answered.
        if (name.empty() && (dungeon->Flags & lfg::LFG_FLAG_SEASONAL) && !sLFGMgr->IsSeasonActive(dungeon->ID))
            continue;

        // For a level asked about, the dungeons made for that level come before raids whose wide
        // range merely includes it.
        uint32 const order = level ? static_cast<uint32>(std::abs(static_cast<int32>(dungeon->TargetLevel)
                                                                  - static_cast<int32>(level)))
                                   : dungeon->TargetLevel;
        matches[{ order, dungeonName + DungeonTypeName(*dungeon) }] = dungeon;
    }

    // An entrance on the other side's home ground (the Stockade in Stormwind for an orc).
    auto const enemyGround = [player](uint32 mapId) -> std::string
    {
        uint32 doorMap = 0;
        float x = 0.0f, y = 0.0f, z = 0.0f;
        if (InstanceEntrance(mapId, &doorMap, &x, &y, &z).empty())
            return {};

        AreaTableEntry const* zone = sAreaTableStore.LookupEntry(sMapMgr->GetZoneId(PHASEMASK_NORMAL, doorMap, x, y, z));
        // Only a capital city of the other side: its guards make the door hard to reach. A dungeon in
        // a zone that merely leans to the other side (Razorfen Kraul, the Deadmines) is run by both.
        bool const hostile = zone && (zone->flags & (AREA_FLAG_CAPITAL | AREA_FLAG_SLAVE_CAPITAL))
            && zone->team == (player->GetTeamId() == TEAM_ALLIANCE ? AREATEAM_HORDE : AREATEAM_ALLY);
        return hostile && zone->area_name[LOCALE_enUS] ? std::string(zone->area_name[LOCALE_enUS]) : std::string();
    };

    if (matches.empty() && level && name.empty())
    {
        // Below (or above) every dungeon: the first one that comes, with its level.
        // Of those that open first, the one whose door is nearest to the character (Ragefire Chasm
        // for a troll in Durotar, not the Wailing Caverns just because its id is lower).
        LFGDungeonEntry const* first = nullptr;
        float firstAway = 0.0f;
        for (uint32 i = 0; i < sLFGDungeonStore.GetNumRows(); ++i)
        {
            LFGDungeonEntry const* dungeon = sLFGDungeonStore.LookupEntry(i);
            // One inside a city of the other side is not "the first" for this character (Ragefire
            // Chasm in Orgrimmar for a night elf); a holiday boss out of season is none either.
            if (!dungeon || !dungeon->Name[LOCALE_enUS] || dungeon->TypeID != 1 || dungeon->MinLevel <= level
                || !enemyGround(dungeon->MapID).empty()
                || ((dungeon->Flags & lfg::LFG_FLAG_SEASONAL) && !sLFGMgr->IsSeasonActive(dungeon->ID)))
                continue;

            uint32 doorMap = 0;
            float x = 0.0f, y = 0.0f, z = 0.0f;
            float const away = !InstanceEntrance(dungeon->MapID, &doorMap, &x, &y, &z).empty() && doorMap == player->GetMapId()
                ? player->GetDistance(x, y, z) : 1.0e9f;
            if (!first || dungeon->MinLevel < first->MinLevel || (dungeon->MinLevel == first->MinLevel && away < firstAway))
            {
                first = dungeon;
                firstAway = away;
            }
        }

        return first
            ? Acore::StringFormat("Verdict (worked out by the server): no dungeon is open to level {} yet. The first is "
                  "dungeon:{} {}, which the Dungeon Finder allows from level {}. Say that.{}\n", level, first->ID,
                  first->Name[LOCALE_enUS], first->MinLevel,
                  // The verdict as a sentence: the row "[Wailing Caverns]  from level 15" alone never said that
                  // nothing is open yet.
                  DisplayRow(Acore::StringFormat("{} at level {}; the first is [[dungeon:{}]], from level {}.",
                      Warn("No dungeon is open yet"), level, first->ID, first->MinLevel)))
            : Acore::StringFormat("No dungeon is made for level {}.", level);
    }

    if (matches.empty())
        return Miss("No dungeon or raid matches. Try part of the name, or a level on its own.");

    // Bosses and entry rules only for a dungeon asked for by name: a list by level compares dungeons.
    bool const detailed = matches.size() <= MaxDetailedDungeons && !name.empty();
    std::string out = Acore::StringFormat(
        "{} match(es), {}. The player is level {}. "
        "\"Enemies\" is the level of what is actually spawned inside on this server and is the best guide: a "
        "group should be at or just below those levels, with a tank and a healer for 5-player dungeons. Wings "
        "of one instance share a map, so they show the same enemy levels.{}\n",
        matches.size(), level ? "the ones made for that level first" : "lowest level first", player->GetLevel(),
        detailed ? "" : " Ask again with a name for bosses and entry requirements.");
    // Asked by level: the 5-player dungeon whose enemies are at that level, the nearest to the middle
    // of their range. The server says which, since "fits your level" was guessed from the wrong range.

    // Wings of one instance (Scarlet Monastery, Maraudon) share a map, so the enemies spawned inside
    // are those of all its wings: for a wing the Dungeon Finder's own range tells what it is for.
    // (Counted by name: one dungeon listed twice under the same name is not two wings.)
    std::unordered_map<uint32, std::unordered_set<std::string>> wingsOnMap;
    for (uint32 i = 0; i < sLFGDungeonStore.GetNumRows(); ++i)
        if (LFGDungeonEntry const* entry = sLFGDungeonStore.LookupEntry(i);
            // A holiday boss's own entry (The Crown Chemical Co. in Shadowfang Keep) is no wing of the place.
            entry && entry->TypeID == 1 && entry->Name[LOCALE_enUS] && !(entry->Flags & lfg::LFG_FLAG_SEASONAL))
            wingsOnMap[entry->MapID].insert(entry->Name[LOCALE_enUS]);

    auto const isWing = [&wingsOnMap](LFGDungeonEntry const* dungeon) { return wingsOnMap[dungeon->MapID].size() > 1; };

    uint32 const fitLevel = level ? level : player->GetLevel();
    bool const asOtherFit = level && name.empty() && level != player->GetLevel();
    std::size_t fitTies = 0; // how many fit equally well: with several, none is singled out
    std::vector<LFGDungeonEntry const*> tied; // those, by name in the verdict
    LFGDungeonEntry const* fit = nullptr;
    uint32 fitLow = 0, fitHigh = 0;
    float fitOff = 0.0f;
    if (name.empty())
        for (auto const& [key, dungeon] : matches)
        {
            uint32 low = 0, high = 0;
            if (dungeon->TypeID != 1 || !InstanceMobRange(dungeon->MapID, dungeon->Difficulty, low, high)
                || !enemyGround(dungeon->MapID).empty())
                continue;

            if (isWing(dungeon))
            {
                low = dungeon->MinLevel;
                high = dungeon->MaxLevel;
                if (fitLevel < low || fitLevel > high)
                    continue;
            }
            else if (fitLevel + 2 < low || fitLevel > high)
                continue;

            // How well it fits: for a dungeon with enemy levels of its own, the distance from the level
            // to the middle of them; for a wing, to the level the Dungeon Finder aims it at, counted a
            // little worse since that says less. For the asker's own level a far door also counts.
            uint32 doorMap = 0;
            float doorX = 0.0f, doorY = 0.0f, doorZ = 0.0f;
            float const away = asOtherFit || InstanceEntrance(dungeon->MapID, &doorMap, &doorX, &doorY, &doorZ).empty()
                ? 0.0f
                : doorMap == player->GetMapId() ? std::min(player->GetDistance(doorX, doorY, doorZ) / 10000.0f, 1.5f) : 1.5f;
            float const off = (isWing(dungeon)
                ? std::fabs(static_cast<float>(dungeon->TargetLevel) - fitLevel) + 1.5f
                : std::fabs((low + high) / 2.0f - fitLevel)) + away;
            fitTies = !fit || off < fitOff ? 1 : off == fitOff ? fitTies + 1 : fitTies;
            if (!fit || off < fitOff)
                tied = { dungeon };
            else if (off == fitOff)
                tied.push_back(dungeon);

            if (!fit || off < fitOff)
            {
                fit = dungeon;
                fitOff = off;
                fitLow = low;
                fitHigh = high;
            }
        }

    // Asked for another level than the asker's ("a dungeon for a level 30 group"): about someone
    // else, so nothing is measured from the asker and its side is not assumed.
    bool const asOther = level && name.empty() && level != player->GetLevel();
    Player* const asker = asOther ? nullptr : player;
    // Whom the list is for, as a row of the server's: left to the model's sentence it was said in one answer of two.
    if (asOther)
        out += Acore::StringFormat("Verdict (worked out by the server): this was asked for level {}, which is not the "
            "asker's own level: it is about SOMEONE ELSE. No distance from the asker is given.{}\n", level,
            DisplayRow(Acore::StringFormat("These dungeons suit a level {} group.", level)));

    // The one that fits first, then the other 5-player dungeons, raids last: a "party" cannot do a
    // raid, and only the first entries can be shown.
    std::vector<std::pair<int, std::string>> blocks;
    if (fitTies > 1)
    {
        // Named, with their codes: "two fit equally" without names left the model to crown one itself.
        std::string names;
        for (LFGDungeonEntry const* dungeon : tied)
            names += Acore::StringFormat("{}dungeon:{} {}", names.empty() ? "" : ", ", dungeon->ID,
                dungeon->Name[LOCALE_enUS] ? dungeon->Name[LOCALE_enUS] : "");

        out += Acore::StringFormat("Verdict (worked out by the server): {} of these 5-player dungeons fit level {} equally "
            "(same Dungeon Finder range or enemy levels): {}. None stands out, any of them is right; say that and do "
            "not call one of them the best or the nearest.{}\n", fitTies, fitLevel, names,
            // The row names them, as far as it has room: "2 dungeons fit equally" over five rows said which to nobody.
            DisplayRow(Parts({ Good(Acore::StringFormat("{} dungeons fit level {} equally", fitTies, fitLevel)),
                [&tied]
                {
                    std::string links;
                    if (tied.size() <= 3)
                        for (LFGDungeonEntry const* dungeon : tied)
                            links += Acore::StringFormat("{}[[dungeon:{}]]", links.empty() ? "" : "  ", dungeon->ID);

                    return links;
                }(),
                Dim("any of them is right") })));
        fit = nullptr;
    }

    for (auto const& [key, dungeon] : matches)
    {
        std::size_t const blockStart = out.size();
        // One dungeon asked about by name: how the level asked about (or the asker's) stands to it, said by
        // the server. "Is Blackfathom Deeps good for a 27" got its level rows and no yes or no.
        if (!name.empty() && matches.size() <= 4)
        {
            // The level the question itself names wins over the asker's own when the model passed none on.
            uint32 const judged = level ? level : LevelInQuestion() ? LevelInQuestion() : player->GetLevel();
            bool const below = judged < dungeon->MinLevel;
            bool const above = judged > dungeon->MaxLevel;
            // The level the door itself asks for, when the server sets one: "can I do Shadowfang Keep" is yes from
            // that level on, whatever the Dungeon Finder's range, and the row with it was left out of answers.
            DungeonProgressionRequirements const* const door =
                sObjectMgr->GetAccessRequirement(dungeon->MapID, Difficulty(dungeon->Difficulty));
            std::string const entry = !door || !door->levelMin ? std::string()
                : judged >= door->levelMin ? Acore::StringFormat(" It can be entered: the door asks for level {}.", door->levelMin)
                                           : Acore::StringFormat(" It CANNOT be entered yet: the door asks for level {}.", door->levelMin);
            out += Acore::StringFormat("Verdict (worked out by the server) for level {}: it is {} the Dungeon Finder range "
                "{}-{} of this dungeon.{}{}\n", judged, below ? "BELOW" : above ? "ABOVE" : "inside", dungeon->MinLevel,
                dungeon->MaxLevel, entry,
                // Which version it is for, when it is not the plain 5-player one: a second verdict "(80-83)" under
                // the first read as a contradiction until it said "heroic".
                DisplayRow(Acore::StringFormat("Level {} is {} the Dungeon Finder range of [[dungeon:{}]]{} ({}-{}).", judged,
                    below ? Warn(Acore::StringFormat("{} below", dungeon->MinLevel - judged))
                        : above ? Warn(Acore::StringFormat("{} above", judged - dungeon->MaxLevel)) : Good("inside"),
                    dungeon->ID, dungeon->TypeID == 1 ? std::string() : Acore::StringFormat(", {}", DungeonTypeName(*dungeon)),
                    dungeon->MinLevel, dungeon->MaxLevel)
                    + (!door || !door->levelMin ? std::string()
                        : judged >= door->levelMin
                            ? Acore::StringFormat(" It {} (from level {}).", Good("can be entered"), door->levelMin)
                            : Acore::StringFormat(" It {}: the door asks for level {}.", Bad("cannot be entered yet"), door->levelMin))));
        }

        out += Acore::StringFormat("- dungeon:{} {} ({}): Dungeon Finder allows level {}-{}", dungeon->ID,
            dungeon->Name[LOCALE_enUS], DungeonTypeName(*dungeon), dungeon->MinLevel, dungeon->MaxLevel);
        std::string const mobs = InstanceMobLevels(dungeon->MapID, dungeon->Difficulty);
        if (!mobs.empty())
            out += "; enemies " + mobs + (isWing(dungeon) ? " over all wings of the instance" : "");

        // Where one walks in: the zone, the spot on the map, and how far it is when it is on the
        // character's continent.
        uint32 doorMap = 0;
        float doorX = 0.0f, doorY = 0.0f, doorZ = 0.0f;
        std::string const entrance = InstanceEntrance(dungeon->MapID, &doorMap, &doorX, &doorY, &doorZ);
        if (!entrance.empty())
            out += "; entrance: " + PointText(asker, doorMap, doorX, doorY, doorZ);

        // Also for a group of another level: no side was stated, so the asker's side is meant (the
        // Stockade was given to a Horde asker's level 30 group).
        std::string const enemy = enemyGround(dungeon->MapID);
        if (!enemy.empty())
            out += Acore::StringFormat("; its entrance is inside {}, a city of the other faction: hard to reach for "
                                       "{}", enemy, asOther ? "the asker's side" : "this character");

        if (dungeon == fit)
            out += Pick(isWing(dungeon)
                ? Acore::StringFormat("is the wing the Dungeon Finder gives to level {}-{}, which holds level {} (the "
                      "enemy levels listed are those of the whole instance, not of this wing)", fitLow, fitHigh, fitLevel)
                : Acore::StringFormat("has enemies of level {}-{}, at or just above level {}", fitLow, fitHigh, fitLevel));

        // The same order in every row: the dungeon, where its door is, then its levels. (The place stood
        // after the levels for a door on another continent and before them for one on the character's.)
        // As a sentence, the levels first: "[Razorfen Downs]: enemies level 34-37, Dungeon Finder 32-42, in <The Barrens>."
        out += DisplayRow(SentenceRow(entrance.empty() ? std::string() : PointWaypoint(asker, doorMap, doorX, doorY, doorZ),
            Acore::StringFormat("[[dungeon:{}]]", dungeon->ID),
            // What it is when it is not a plain 5-player dungeon ("raid, 25 players", "heroic dungeon, 5 players"):
            // "is Magtheridon's Lair 10 or 25" was left unanswered by a row without it.
            // Also for the plain kind: "is Halls of Lightning a raid" needs "dungeon, 5 players" in the row.
            Acore::StringFormat(": {}, ", DungeonTypeName(*dungeon))
                + (mobs.empty() || isWing(dungeon) ? std::string() : "enemies " + mobs + ", ")
                + (dungeon->MinLevel == dungeon->MaxLevel ? Acore::StringFormat("Dungeon Finder {}", dungeon->MinLevel)
                    : Acore::StringFormat("Dungeon Finder {}-{}", dungeon->MinLevel, dungeon->MaxLevel))
                + (entrance.empty() ? std::string()
                    : [&]{ std::string const where = asOther ? PlaceLinkAt(doorMap, doorX, doorY, doorZ)
                                                             : PointWhere(player, doorMap, doorX, doorY, doorZ);
                           if (!where.empty())
                               return "," + InPlace(where);

                           // On the asker's continent the place is the waypoint behind the link, which is not
                           // drawn: its name is written out ("where is the entrance" had no place in the row).
                           std::string const way = PointWaypoint(asker, doorMap, doorX, doorY, doorZ);
                           std::size_t const area = way.find(';', way.find(":>"));
                           return area == std::string::npos || way.size() < area + 4 ? std::string()
                               : ", entrance in " + way.substr(area + 1, way.size() - area - 3); }())
                + AndPart(enemy.empty() ? std::string() : Bad("in enemy city"))));
        out += '\n';
        int const rank = !(level && name.empty()) ? 1 : dungeon == fit ? 0 : dungeon->TypeID == 1 ? 1 : 2;
        if (!detailed)
        {
            blocks.emplace_back(rank, out.substr(blockStart));
            out.resize(blockStart);
            continue;
        }

        // Asked whether the group can do it, the entries are the group's members: the bosses are
        // listed for the model to read, not as entries that would crowd the members out.
        std::string const bosses = InstanceBosses(dungeon->MapID, dungeon->Difficulty,
            !BoolArgument(arguments, "group_check"));
        if (!bosses.empty())
            out += "  bosses:\n" + bosses;

        // The group is judged only when that was the question: its member lines would otherwise
        // turn "what do I need to enter" into a list of the party.
        out += BoolArgument(arguments, "group_check") ? GroupCheck(player, *dungeon)
            : std::string("  group check: not included. When the question is whether the player's group, party or "
                          "bots can do this instance, call lookup_dungeon again with group_check true.\n");
        std::string const requirements = InstanceRequirements(player, dungeon->MapID, dungeon->Difficulty);
        out += requirements.empty() ? "  entry requirements: none set on this server\n"
                                    : "  entry requirements:\n" + requirements;
        blocks.emplace_back(rank, out.substr(blockStart));
        out.resize(blockStart);
    }

    std::stable_sort(blocks.begin(), blocks.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
    for (auto const& [rank, block] : blocks)
        out += block;

    if (name.empty() && !fit && fitTies <= 1)
        out += Acore::StringFormat("Verdict (worked out by the server): none of these 5-player dungeons has enemies "
            "at level {}; compare the enemy levels and say that.{}\n", fitLevel,
            DisplayRow(Parts({ Warn(Acore::StringFormat("none of these has enemies at level {}", fitLevel)) })));

    return out;
}

// "Two-Hand", "two_hand" and "two hand" all compare equal.
std::string Normalize(std::string_view text)
{
    std::string out = ToLower(Trim(text));
    std::replace(out.begin(), out.end(), '_', ' ');
    std::replace(out.begin(), out.end(), '-', ' ');
    return out;
}

uint32 UIntArgument(nlohmann::json const& arguments, char const* key, uint32 fallback)
{
    uint32 value = 0;
    // "dungeon:123" and "npc:123" are how results write an id, so they are read as one.
    return ParseIdQuery(Trim(StringArgument(arguments, key)), value) ? value : fallback;
}

bool BoolArgument(nlohmann::json const& arguments, char const* key)
{
    auto const found = arguments.find(key);
    if (found == arguments.end())
        return false;

    return found->is_boolean() ? found->get<bool>() : found->is_string() && found->get<std::string>() == "true";
}

char const* CategoryName(uint32 itemClass)
{
    return itemClass == ITEM_CLASS_WEAPON ? "Weapon" : itemClass == ITEM_CLASS_ARMOR ? "Armor"
        : ItemClassName(itemClass);
}

// The item table is full of developer leftovers that no player can obtain.
bool IsPlaceholderName(std::string const& lowered)
{
    // Names the developers left in the data for things no player meets: test and retired items,
    // what creatures hold, quests never finished ("<NYI>", "<UNUSED>").
    for (char const* marker : { "deprecated", "(old)", "monster - ", "[ph]", "npc equip", "unused", "(test)", " test ",
                                 "qatest", "<nyi>", "<txt>", "<test>", "(dnd)", " dnd" })
        if (lowered.find(marker) != std::string::npos)
            return true;

    for (char const* start : { "test ", "dep ", "qa ", "qr ", "old " })
        if (lowered.compare(0, std::strlen(start), start) == 0)
            return true;

    return false;
}

bool HasStatNamed(ItemTemplate const& proto, std::string const& normalizedStat)
{
    for (uint32 i = 0; i < std::min<uint32>(proto.StatsCount, MAX_ITEM_PROTO_STATS); ++i)
        if (proto.ItemStat[i].ItemStatValue > 0
            && Normalize(StatName(proto.ItemStat[i].ItemStatType)) == normalizedStat)
            return true;

    return false;
}

bool IsBot([[maybe_unused]] Player* player)
{
#ifdef AICOMPANION_HAVE_PLAYERBOTS
    return sPlayerbotsMgr.GetPlayerbotAI(player) != nullptr;
#else
    return false;
#endif
}

// Scores items for one character with the stat weights mod-playerbots uses for that class and spec.
class ItemScorer
{
public:
#ifdef AICOMPANION_HAVE_PLAYERBOTS
    explicit ItemScorer(Player* player) : _calculator(player)
    {
        // An item is judged on its own: no set bonuses, no "already at the hit cap".
        _calculator.SetItemSetBonus(false);
        _calculator.SetOverflowPenalty(false);
    }

    static bool Available() { return true; }
    // Never below zero: the calculator weighs some stats against a spec (a caster neck came out -67 for a
    // fury warrior), and a negative score read as a bug. Nothing is worth less than an empty slot.
    float Score(ItemTemplate const& proto) { return std::max(0.0f, _calculator.CalculateItem(proto.ItemId)); }
    // An item the character holds, with the random stats it rolled ("of the Eagle"): without them
    // a worn green scored nothing and everything looked like an upgrade.
    float Score(Item const& item)
    {
        return std::max(0.0f, _calculator.CalculateItem(item.GetEntry(), item.GetItemRandomPropertyId()));
    }

private:
    StatsWeightCalculator _calculator;
#else
    explicit ItemScorer(Player* /*player*/) { }

    static bool Available() { return false; }
    float Score(ItemTemplate const& /*proto*/) { return 0.0f; }
    float Score(Item const& /*item*/) { return 0.0f; }
#endif
};


// The scores of several items for the character, from one calculator.
std::unordered_map<uint32, float> ScoreItems(Player* player, std::vector<ItemTemplate const*> const& items)
{
    std::unordered_map<uint32, float> scores;
    ItemScorer scorer(player);
    for (ItemTemplate const* item : items)
        scores[item->ItemId] = scorer.Score(*item);

    return scores;
}

// Equipment slots an item of this inventory type can go into; empty for things that are not worn.
std::vector<uint8> EquipSlotsFor(uint32 inventoryType)
{
    switch (inventoryType)
    {
        case INVTYPE_HEAD:           return { EQUIPMENT_SLOT_HEAD };
        case INVTYPE_NECK:           return { EQUIPMENT_SLOT_NECK };
        case INVTYPE_SHOULDERS:      return { EQUIPMENT_SLOT_SHOULDERS };
        case INVTYPE_CHEST:
        case INVTYPE_ROBE:           return { EQUIPMENT_SLOT_CHEST };
        case INVTYPE_WAIST:          return { EQUIPMENT_SLOT_WAIST };
        case INVTYPE_LEGS:           return { EQUIPMENT_SLOT_LEGS };
        case INVTYPE_FEET:           return { EQUIPMENT_SLOT_FEET };
        case INVTYPE_WRISTS:         return { EQUIPMENT_SLOT_WRISTS };
        case INVTYPE_HANDS:          return { EQUIPMENT_SLOT_HANDS };
        case INVTYPE_FINGER:         return { EQUIPMENT_SLOT_FINGER1, EQUIPMENT_SLOT_FINGER2 };
        case INVTYPE_TRINKET:        return { EQUIPMENT_SLOT_TRINKET1, EQUIPMENT_SLOT_TRINKET2 };
        case INVTYPE_CLOAK:          return { EQUIPMENT_SLOT_BACK };
        case INVTYPE_WEAPON:
        case INVTYPE_WEAPONMAINHAND:
        case INVTYPE_2HWEAPON:       return { EQUIPMENT_SLOT_MAINHAND };
        case INVTYPE_SHIELD:
        case INVTYPE_WEAPONOFFHAND:
        case INVTYPE_HOLDABLE:       return { EQUIPMENT_SLOT_OFFHAND };
        case INVTYPE_RANGED:
        case INVTYPE_RANGEDRIGHT:
        case INVTYPE_THROWN:
        case INVTYPE_RELIC:          return { EQUIPMENT_SLOT_RANGED };
        default:                     return {};
    }
}

// " | upgrade for you ...": how a wearable item compares with what the player has in its slot.
// Empty for things that are not worn or when no scoring is available.
// Whether the character's class wears this kind of armor or wields this kind of weapon at its
// level. By class, not by the skills the character happens to have: a game master's character has
// every skill, and "usable" that offers a priest mail leggings is wrong for everyone else too.
bool ClassUsesAs(uint8 cls, uint32 level, ItemTemplate const& proto);

// The class an item set is made for, 0 when it is for anyone. A tier piece such as the Plagueheart
// Robe carries no class limit of its own in the item data; its set bonuses do: they change spells
// of one class, and that is the spell family of the bonus.
uint8 ItemSetClass(uint32 setId)
{
    static std::unordered_map<uint32, uint8> known;
    if (auto const found = known.find(setId); found != known.end())
        return found->second;

    uint8 cls = 0;
    if (ItemSetEntry const* set = sItemSetStore.LookupEntry(setId))
        for (uint32 const spellId : set->spells)
        {
            SpellInfo const* bonus = spellId ? sSpellMgr->GetSpellInfo(spellId) : nullptr;
            if (!bonus)
                continue;

            switch (bonus->SpellFamilyName)
            {
                case SPELLFAMILY_MAGE:        cls = CLASS_MAGE; break;
                case SPELLFAMILY_WARRIOR:     cls = CLASS_WARRIOR; break;
                case SPELLFAMILY_WARLOCK:     cls = CLASS_WARLOCK; break;
                case SPELLFAMILY_PRIEST:      cls = CLASS_PRIEST; break;
                case SPELLFAMILY_DRUID:       cls = CLASS_DRUID; break;
                case SPELLFAMILY_ROGUE:       cls = CLASS_ROGUE; break;
                case SPELLFAMILY_HUNTER:      cls = CLASS_HUNTER; break;
                case SPELLFAMILY_PALADIN:     cls = CLASS_PALADIN; break;
                case SPELLFAMILY_SHAMAN:      cls = CLASS_SHAMAN; break;
                case SPELLFAMILY_DEATHKNIGHT: cls = CLASS_DEATH_KNIGHT; break;
                default: break;
            }

            if (cls)
                break;
        }

    known[setId] = cls;
    return cls;
}

bool ClassUses(Player const* player, ItemTemplate const& proto, bool trained = true)
{
    // What the game shows in red: the character lacks the skill for this kind of armor or weapon.
    // (The core's own "can use" test does not look at that; it only checks restrictions on the item.)
    // With `trained` false only the class counts: what it could use once it has learned the skill.
    if (uint32 const skill = proto.GetSkill(); trained && skill && !player->GetSkillValue(skill))
        return false;

    return ClassUsesAs(player->getClass(), player->GetLevel(), proto);
}

// The kinds of armor and weapon a class can ever use at a level, for any character of that class:
// also the one a question is about when it is not the asker ("for a level 60 mage").
bool ClassUsesAs(uint8 cls, uint32 level, ItemTemplate const& proto)
{
    // A piece of another class's set: wearable by the armor kind, but made for that class.
    if (uint8 const made = proto.ItemSet ? ItemSetClass(proto.ItemSet) : 0; made && made != cls)
        return false;

    bool const forty = level >= 40;
    auto const any = [cls](std::initializer_list<uint8> classes)
    {
        return std::find(classes.begin(), classes.end(), cls) != classes.end();
    };

    if (proto.Class == ITEM_CLASS_ARMOR)
        switch (proto.SubClass)
        {
            case ITEM_SUBCLASS_ARMOR_LEATHER:
                return any({ CLASS_WARRIOR, CLASS_PALADIN, CLASS_HUNTER, CLASS_ROGUE, CLASS_DEATH_KNIGHT, CLASS_SHAMAN,
                             CLASS_DRUID });
            case ITEM_SUBCLASS_ARMOR_MAIL:
                return any({ CLASS_WARRIOR, CLASS_PALADIN, CLASS_DEATH_KNIGHT })
                    || (forty && any({ CLASS_HUNTER, CLASS_SHAMAN }));
            case ITEM_SUBCLASS_ARMOR_PLATE:
                return cls == CLASS_DEATH_KNIGHT || (forty && any({ CLASS_WARRIOR, CLASS_PALADIN }));
            case ITEM_SUBCLASS_ARMOR_SHIELD:
                return any({ CLASS_WARRIOR, CLASS_PALADIN, CLASS_SHAMAN });
            default:
                return true;
        }

    if (proto.Class == ITEM_CLASS_WEAPON)
        switch (proto.SubClass)
        {
            case ITEM_SUBCLASS_WEAPON_AXE:
                return any({ CLASS_WARRIOR, CLASS_PALADIN, CLASS_HUNTER, CLASS_ROGUE, CLASS_DEATH_KNIGHT, CLASS_SHAMAN });
            case ITEM_SUBCLASS_WEAPON_AXE2:
                return any({ CLASS_WARRIOR, CLASS_PALADIN, CLASS_HUNTER, CLASS_DEATH_KNIGHT, CLASS_SHAMAN });
            case ITEM_SUBCLASS_WEAPON_BOW:
            case ITEM_SUBCLASS_WEAPON_GUN:
            case ITEM_SUBCLASS_WEAPON_CROSSBOW:
            case ITEM_SUBCLASS_WEAPON_THROWN:
                return any({ CLASS_WARRIOR, CLASS_HUNTER, CLASS_ROGUE });
            case ITEM_SUBCLASS_WEAPON_MACE:
                return any({ CLASS_WARRIOR, CLASS_PALADIN, CLASS_ROGUE, CLASS_PRIEST, CLASS_DEATH_KNIGHT, CLASS_SHAMAN,
                             CLASS_DRUID });
            case ITEM_SUBCLASS_WEAPON_MACE2:
                return any({ CLASS_WARRIOR, CLASS_PALADIN, CLASS_DEATH_KNIGHT, CLASS_SHAMAN, CLASS_DRUID });
            case ITEM_SUBCLASS_WEAPON_POLEARM:
                return any({ CLASS_WARRIOR, CLASS_PALADIN, CLASS_HUNTER, CLASS_DEATH_KNIGHT, CLASS_DRUID });
            case ITEM_SUBCLASS_WEAPON_SWORD:
                return any({ CLASS_WARRIOR, CLASS_PALADIN, CLASS_HUNTER, CLASS_ROGUE, CLASS_DEATH_KNIGHT, CLASS_MAGE,
                             CLASS_WARLOCK });
            case ITEM_SUBCLASS_WEAPON_SWORD2:
                return any({ CLASS_WARRIOR, CLASS_PALADIN, CLASS_HUNTER, CLASS_DEATH_KNIGHT });
            case ITEM_SUBCLASS_WEAPON_STAFF:
                return any({ CLASS_WARRIOR, CLASS_HUNTER, CLASS_PRIEST, CLASS_SHAMAN, CLASS_MAGE, CLASS_WARLOCK,
                             CLASS_DRUID });
            case ITEM_SUBCLASS_WEAPON_FIST:
                return any({ CLASS_WARRIOR, CLASS_HUNTER, CLASS_ROGUE, CLASS_SHAMAN, CLASS_DRUID });
            case ITEM_SUBCLASS_WEAPON_DAGGER:
                return any({ CLASS_WARRIOR, CLASS_HUNTER, CLASS_ROGUE, CLASS_PRIEST, CLASS_SHAMAN, CLASS_MAGE,
                             CLASS_WARLOCK, CLASS_DRUID });
            case ITEM_SUBCLASS_WEAPON_WAND:
                return any({ CLASS_PRIEST, CLASS_MAGE, CLASS_WARLOCK });
            default:
                return true;
        }

    return true;
}

// How an item compares for the character, decided here from the game's data. Rows and decisions
// (keep or sell, "already owns") use this value, never the sentence UpgradeNote writes.
enum class ItemVerdict : uint8 { None, Upgrade, NotUpgrade, EmptySlot, LevelLow, Untrained, CannotUse, Worn };

std::string UpgradeNote(Player* player, ItemScorer& scorer, ItemTemplate const& proto, ItemVerdict* judged = nullptr,
    float* gain = nullptr)
{
    if (gain)
        *gain = 0.0f;

    ItemVerdict unused = ItemVerdict::None;
    ItemVerdict& verdict = judged ? *judged : unused;
    verdict = ItemVerdict::None;
    std::vector<uint8> const slots = EquipSlotsFor(proto.InventoryType);
    if (!ItemScorer::Available() || slots.empty())
        return {};

    InventoryResult const usable = player->CanUseItem(&proto);
    if (!ClassUses(player, proto) || (usable != EQUIP_ERR_OK && usable != EQUIP_ERR_CANT_EQUIP_LEVEL_I))
    {
        // Mail for a hunter or shaman, plate for a warrior or paladin: not yet, rather than never.
        uint8 const cls = player->getClass();
        bool const later = proto.Class == ITEM_CLASS_ARMOR && player->GetLevel() < 40
            && ((proto.SubClass == ITEM_SUBCLASS_ARMOR_MAIL && (cls == CLASS_HUNTER || cls == CLASS_SHAMAN))
                || (proto.SubClass == ITEM_SUBCLASS_ARMOR_PLATE && (cls == CLASS_WARRIOR || cls == CLASS_PALADIN)));
        if (later)
        {
            verdict = ItemVerdict::LevelLow;
            return " | level too low to wear it yet: this class wears that kind of armor from level 40";
        }

        // Why not: the class never can, the skill is not trained yet, or the item is tied to others.
        verdict = ItemVerdict::CannotUse;
        if (!ClassUses(player, proto, false))
            return " | this character cannot use it: its class cannot use this kind of " +
                std::string(proto.Class == ITEM_CLASS_WEAPON ? "weapon" : "armor") + " at any level";

        if (!ClassUses(player, proto))
            verdict = ItemVerdict::Untrained;

        return ClassUses(player, proto)
            ? " | this character cannot use it: the item is restricted to other classes or races"
            : " | this character cannot use it yet: its class can learn this weapon skill from a weapon master, "
              "but the character has not trained it";
    }

    // With two slots (rings, trinkets) the item would replace the weaker of the two.
    Item const* worst = nullptr;
    float worstScore = 0.0f;
    for (uint8 const slot : slots)
    {
        Item const* equipped = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        if (!equipped)
        {
            // The off hand is empty because a two-hand weapon is worn: nothing can be held there with it.
            Item const* mainHand = slot == EQUIPMENT_SLOT_OFFHAND
                ? player->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_MAINHAND) : nullptr;
            if (mainHand && mainHand->GetTemplate()->InventoryType == INVTYPE_2HWEAPON)
            {
                verdict = ItemVerdict::NotUpgrade;
                return " | not an upgrade: it goes in the off hand, which cannot be used with the two-hand weapon "
                       "the character wears (" + ItemRef(mainHand->GetEntry()) + ")";
            }

            // Too high a level to wear: "for later", whatever the slot holds now.
            if (usable == EQUIP_ERR_CANT_EQUIP_LEVEL_I)
            {
                verdict = ItemVerdict::LevelLow;
                return Acore::StringFormat(" | level too low to wear it yet (requires level {}); the slot it goes in is "
                                           "empty now", proto.RequiredLevel);
            }

            verdict = ItemVerdict::EmptySlot;
            if (gain)
                *gain = scorer.Score(proto);

            return " | fills a slot that is empty now";
        }

        if (equipped->GetEntry() == proto.ItemId)
        {
            verdict = ItemVerdict::Worn;
            return " | this is what the character wears";
        }

        float const score = scorer.Score(*equipped);
        if (!worst || score < worstScore)
        {
            worst = equipped;
            worstScore = score;
        }
    }

    float const score = scorer.Score(proto);
    char const* const random = proto.RandomProperty || proto.RandomSuffix ? ", its random stats not counted" : "";
    // A two-hand weapon held instead of a one-hand weapon and an off-hand item replaces both.
    Item const* const offHeld = proto.InventoryType == INVTYPE_2HWEAPON
        && worst && worst->GetTemplate()->InventoryType != INVTYPE_2HWEAPON
        ? player->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND) : nullptr;
    if (offHeld)
        worstScore += scorer.Score(*offHeld);
    // Better by more than a rounding: "score 0 against 0" is not an upgrade.
    bool const better = score > worstScore * 1.02f && score - worstScore >= 0.5f;
    if (gain)
        *gain = score - worstScore;

    // "For later" only for what would be better once it can be worn: an item that needs a higher
    // level and still scores below what is worn is simply not an upgrade.
    verdict = !better ? ItemVerdict::NotUpgrade
            : usable == EQUIP_ERR_CANT_EQUIP_LEVEL_I ? ItemVerdict::LevelLow : ItemVerdict::Upgrade;
    // Low scores (a level 3 character's gear) with a decimal: "score 3 against 2, not an upgrade" read
    // as a contradiction when it was 2.6 against 2.4.
    auto const shown = [](float value)
    {
        return value < 20.0f ? Acore::StringFormat("{:.1f}", value) : Acore::StringFormat("{:.0f}", value);
    };
    std::string const wornText = offHeld
        ? ItemRef(worst->GetEntry()) + " and the off-hand " + ItemRef(offHeld->GetEntry()) + " together"
        : ItemRef(worst->GetEntry());
    if (usable == EQUIP_ERR_CANT_EQUIP_LEVEL_I && better)
        return Acore::StringFormat(" | level too low to wear it yet; score {} against {} for the worn {}{}",
            shown(score), shown(worstScore), wornText, random);

    if (better)
        return Acore::StringFormat(" | UPGRADE: score {} against {} for the worn {}{}", shown(score),
            shown(worstScore), wornText, random);

    return Acore::StringFormat(" | not an upgrade: score {} against {} for the worn {}{}{}", shown(score),
        shown(worstScore), wornText, random,
        score > worstScore ? " (a gain too small to be worth buying)" : "");
}

// What in the bags can go to a vendor, the surest first: junk, gear the character cannot use, gear
// that is worse than what it wears. "What should I sell" is about what is not needed, which the
// price alone does not say. Quest items, consumables and trade goods are not judged, and anything
// that is an upgrade is named as something to keep.
std::string SellCandidates(Player* player);

// The few words of an UpgradeNote that belong in a display row.
char const* ShortVerdict(ItemVerdict verdict)
{
    switch (verdict)
    {
        case ItemVerdict::Upgrade:    return "upgrade";
        case ItemVerdict::NotUpgrade: return "not an upgrade";
        case ItemVerdict::EmptySlot:  return "fills an empty slot";
        case ItemVerdict::LevelLow:   return "for later, level too low now";
        case ItemVerdict::Untrained:  return "needs weapon training";
        case ItemVerdict::CannotUse:  return "cannot be used";
        case ItemVerdict::Worn:       return "already worn";
        default:                      return "";
    }
}

// How a piece of gear compares with what the character wears, for lookups that list items sold:
// the note for the model, the row part, and whether it is an upgrade. Empty for things not worn.
std::string GearNote(Player* player, ItemTemplate const& proto, std::string& part, bool& upgrade)
{
    if (EquipSlotsFor(proto.InventoryType).empty() || !ItemScorer::Available())
        return {};

    ItemScorer scorer(player);
    ItemVerdict judged = ItemVerdict::None;
    std::string note = UpgradeNote(player, scorer, proto, &judged);
    part = VerdictPart(ShortVerdict(judged));
    upgrade = judged == ItemVerdict::Upgrade || judged == ItemVerdict::EmptySlot;
    return note;
}

std::string SellCandidates(Player* player)
{
    std::map<uint32, uint32> counts;
    CountSlots(player, INVENTORY_SLOT_ITEM_START, INVENTORY_SLOT_ITEM_END, counts);
    CountBags(player, INVENTORY_SLOT_BAG_START, INVENTORY_SLOT_BAG_END, counts);

    struct Candidate
    {
        int         Order; // 0 junk, 1 cannot use, 2 not an upgrade
        uint32      Value;
        std::string Line;
    };

    ItemScorer scorer(player);
    std::vector<Candidate> candidates;
    std::string keep;
    std::size_t notJudged = 0;
    for (auto const& [entry, count] : counts)
    {
        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(entry);
        if (!proto)
            continue;

        // Never offered for sale: what a quest needs, and what no vendor pays for.
        if (proto->Class == ITEM_CLASS_QUEST || proto->StartQuest || proto->Bonding == BIND_QUEST_ITEM
            || !proto->SellPrice)
        {
            ++notJudged;
            continue;
        }

        // A tool a craft or gathering skill needs (Mining Pick, Blacksmith Hammer, Arclight Spanner):
        // judged as a weapon it is "not an upgrade", yet the profession cannot work without it.
        if (proto->TotemCategory)
        {
            keep += Acore::StringFormat("- KEEP {}: a profession tool; crafting or gathering needs it, so do not "
                "sell it while the character has that profession\n", ItemRef(entry));
            continue;
        }

        int order = -1;
        char const* reason = "";
        if (proto->Quality == ITEM_QUALITY_POOR)
        {
            order = 0;
            reason = "junk";
        }
        else if (!EquipSlotsFor(proto->InventoryType).empty() && ItemScorer::Available())
        {
            ItemVerdict judged = ItemVerdict::None;
            UpgradeNote(player, scorer, *proto, &judged);
            std::string const verdict = ShortVerdict(judged);
            if (judged == ItemVerdict::CannotUse)
            {
                order = 1;
                reason = "cannot use";
            }
            else if (judged == ItemVerdict::NotUpgrade)
            {
                order = 2;
                reason = "not an upgrade";
            }
            else if (judged == ItemVerdict::Upgrade || judged == ItemVerdict::EmptySlot)
                keep += Acore::StringFormat("- KEEP {}: it is better than what the character wears; equip it\n",
                    ItemRef(entry));
        }

        if (order < 0)
        {
            ++notJudged;
            continue;
        }

        uint32 const value = proto->SellPrice * count;
        candidates.push_back({ order, value, Acore::StringFormat("- {}x {} - {}, sells for {}{}\n", count,
            ItemRef(entry), reason, Money(value),
            DisplayRow(Parts({ Acore::StringFormat("[[item:{}]]", entry), Dim(reason), Coins(value) }))) });
    }

    if (candidates.empty())
        return Acore::StringFormat("Nothing in the bags is plainly for sale: no junk, and no gear that the character "
            "cannot use or that is worse than what it wears. {} other items (quest items, consumables, trade goods) "
            "were not judged; do not call any of them unneeded.\n{}", notJudged, keep);

    std::stable_sort(candidates.begin(), candidates.end(), [](Candidate const& a, Candidate const& b)
    {
        return a.Order != b.Order ? a.Order < b.Order : a.Value > b.Value;
    });

    std::string out = Acore::StringFormat("In the bags and safe to sell, the surest first (junk, then gear the "
        "character cannot use, then gear worse than what it wears; {} entries). {} other items (quest items, "
        "consumables, trade goods) were not judged: say nothing about whether they are needed.\n",
        candidates.size(), notJudged);
    for (Candidate const& candidate : candidates)
        out += candidate.Line;

    return out + keep;
}

// One list line: the brief, then whatever distinguishes the item from its neighbours.
std::string ItemRow(ItemTemplate const& proto)
{
    std::string out = "- " + ItemBrief(proto);
    std::string const stats = ItemStatsText(proto);
    if (!stats.empty())
        out += " | " + stats;

    if (proto.Armor)
        out += Acore::StringFormat(" | {} armor", proto.Armor);

    if (float const dps = WeaponDps(proto); dps > 0.0f)
        out += Acore::StringFormat(" | {:.1f} dps, speed {:.2f}", dps, proto.Delay / 1000.0f);

    if (proto.RandomProperty || proto.RandomSuffix)
        out += " | plus random stats (\"of the ...\" suffix)";

    if (proto.Bonding == BIND_WHEN_PICKED_UP)
        out += " | binds when picked up";
    else if (proto.Bonding == BIND_WHEN_EQUIPPED)
        out += " | binds when equipped";

    return out + "\n";
}

std::string SourceHint(ItemTemplate const& proto, Player* player);
std::string ShortSource(ItemTemplate const& proto, Player* player, bool phrase = false);
std::string Capitalized(std::string text);

// Whether this character can get an item now, read from the data itself (not from the text the
// lookups write about it): a vendor sells it, a recipe makes it, a creature or chest drops it, or
// a quest the character can still take rewards it.
bool ObtainableNow(Player* player, ItemTemplate const& proto);
bool OnlyFromOthersQuests(Player* player, ItemTemplate const& proto);
std::pair<std::string, std::string> UpgradeCaveat(Player* player, ItemTemplate const& proto);

// The character's gear as a whole: for every slot, the best item within reach that beats what is
// worn there, the biggest gain first. One pass over the items, so "what should I upgrade" is not
// eight searches, and what the character already wears never shows up as an answer.
std::string GearUpgrades(Player* player)
{
    if (!ItemScorer::Available())
        return "Gear cannot be scored on this server, so upgrades cannot be compared.";

    constexpr uint32 LevelWindow = 8;        // required levels this far below the character's still count
    constexpr std::size_t MaxTriedPerSlot = 4; // candidates looked at for one that can be obtained
    uint32 const level = player->GetLevel();
    ItemScorer scorer(player);

    // What is worn, by equipment slot. Two rings or trinkets: a new one replaces the weaker.
    struct Worn
    {
        float  Score = 0.0f;
        uint32 Item = 0;
    };

    auto const wornIn = [&](std::vector<uint8> const& slots)
    {
        Worn worst;
        bool first = true;
        for (uint8 const slot : slots)
        {
            Item const* equipped = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
            Worn const here = equipped ? Worn{ scorer.Score(*equipped), equipped->GetEntry() } : Worn{};
            if (first || here.Score < worst.Score)
                worst = here;

            first = false;
        }

        return worst;
    };

    struct Candidate
    {
        float               Score;
        ItemTemplate const* Item;
        float               OffHand = 0.0f; // a two-hand weapon also gives up what the off hand holds: its score
    };

    Item const* const mainHand = player->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_MAINHAND);
    bool const twoHander = mainHand && mainHand->GetTemplate()->InventoryType == INVTYPE_2HWEAPON;
    // Held with a one-hand weapon: a staff replaces both, so what the off hand holds counts against it
    // (Staff of Jordan "+8" over a one-hand blade, with an off-hand crystal left out of the sum).
    Item const* const offHand = player->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND);
    float const offHandScore = !twoHander && offHand ? scorer.Score(*offHand) : 0.0f;

    // Candidates by the first equipment slot of their kind.
    std::map<uint8, std::vector<Candidate>> bySlot;
    for (auto const& [entry, proto] : *sObjectMgr->GetItemTemplateStore())
    {
        // Below level 20 plain white items are what there is to wear; later only green and better count.
        if (proto.Quality < (level < 20 ? ITEM_QUALITY_NORMAL : ITEM_QUALITY_UNCOMMON) || proto.Quality > ITEM_QUALITY_EPIC
            || proto.RequiredLevel > level)
            continue;

        // Near the character's level only: what is far below it is no upgrade, and scoring is not free.
        if (proto.RequiredLevel ? proto.RequiredLevel + LevelWindow < level
                                : proto.ItemLevel > level + NoRequirementItemLevelMargin || proto.ItemLevel + LevelWindow < level)
            continue;

        std::vector<uint8> const slots = EquipSlotsFor(proto.InventoryType);
        if (slots.empty() || IsPlaceholderName(ToLower(proto.Name1)) || !ClassUses(player, proto)
            || player->CanUseItem(&proto) != EQUIP_ERR_OK)
            continue;

        // The off hand is not an empty slot while a two-hand weapon is held: nothing goes there.
        if (twoHander && slots.front() == EQUIPMENT_SLOT_OFFHAND)
            continue;

        bool const both = proto.InventoryType == INVTYPE_2HWEAPON && offHandScore > 0.0f;
        bySlot[slots.front()].push_back({ scorer.Score(proto) - (both ? offHandScore : 0.0f), &proto,
            both ? offHandScore : 0.0f });
    }

    struct Upgrade
    {
        float       Gain;
        std::string Line;
        bool        Hard = false; // made with a profession the character lacks, or a world drop only
        float       Worn = 0.0f;  // score of what is worn in that slot
        std::string Slot;
        bool        Empty = false; // nothing is worn in that slot
    };

    std::vector<Upgrade> upgrades;
    for (auto& [slot, candidates] : bySlot)
    {
        std::sort(candidates.begin(), candidates.end(), [](Candidate const& a, Candidate const& b)
        {
            return a.Score != b.Score ? a.Score > b.Score : a.Item->Armor > b.Item->Armor;
        });

        Worn const worn = wornIn(EquipSlotsFor(candidates.front().Item->InventoryType));
        std::size_t tried = 0;
        for (Candidate const& candidate : candidates)
        {
            // The better of two rings or trinkets is worn already: it is no upgrade for the other slot.
            if (player->HasItemOrGemWithIdEquipped(candidate.Item->ItemId, 1))
                continue;

            // An empty armor slot at a low level: any piece of armor is better than nothing, though a
            // plain one scores no points.
            bool const fillsEmpty = !worn.Item && level < 20 && candidate.Item->Class == ITEM_CLASS_ARMOR
                && candidate.Item->Armor > 0 && candidate.Item->InventoryType != INVTYPE_SHIELD;
            // Better by more than a rounding: "score 57 against 57" is no upgrade.
            // Rounded the same ("score 11 against 11") is no upgrade either.
            // Less than a whole point is none ("score 0 against 0 for an empty slot" was 0.5: Arena Master).
            if (((std::lround(candidate.Score) <= std::lround(worn.Score) || candidate.Score - worn.Score < 1.0f)
                    && !fillsEmpty)
                || candidate.Item->ItemId == worn.Item
                || ++tried > MaxTriedPerSlot)
                break;

            // Only what can be obtained now: an item nothing drops, sells, rewards or makes is no
            // advice, and neither is the reward of a quest the character cannot take or has done.
            if (!ObtainableNow(player, *candidate.Item))
                continue;

            std::string const source = SourceHint(*candidate.Item, player);

            ItemTemplate const& proto = *candidate.Item;
            auto [caveat, caveatPart] = UpgradeCaveat(player, proto);
            // Already in the bags or the bank: nothing to go and get, only to put on.
            bool const owned = player->GetItemCount(proto.ItemId, true) > 0;
            if (owned)
            {
                caveat.clear();
                caveatPart = Good("in your bags: equip it");
            }

            upgrades.push_back({ candidate.Score - worn.Score,
                Acore::StringFormat("- {} for the {} slot: {} | from: {}{}{}\n",
                    ItemRef(proto.ItemId), InventoryTypeName(proto.InventoryType),
                    fillsEmpty && candidate.Score < worn.Score + 0.5f
                        ? std::string("the slot is empty and this is plain armor to fill it (no stats to score)")
                        : candidate.OffHand > 0.0f && offHand
                            ? Acore::StringFormat("score {:.0f} against {:.0f} for the worn {} and the off-hand {} "
                                  "together (held with both hands, it replaces both)", candidate.Score + candidate.OffHand,
                                  worn.Score + candidate.OffHand,
                                  worn.Item ? ItemRef(worn.Item) : std::string("(empty main hand)"),
                                  ItemRef(offHand->GetEntry()))
                        : Acore::StringFormat("score {:.0f} against {:.0f} for {}", candidate.Score, worn.Score,
                              worn.Item ? "the worn " + ItemRef(worn.Item) : std::string("an empty slot")),
                    source,
                    owned ? std::string(" | the character already OWNS it (bags or bank): it only has to equip it")
                          : caveat.empty() ? std::string() : " | BUT " + caveat,
                    // The gain in the row: it was only in the model's sentence, when there was one.
                    // As a sentence, the slot first: "Off hand: [Claw of Celebras] (+318) drops from [Celebras]."
                    DisplayRow(SentenceRow({}, Capitalized(ToLower(InventoryTypeName(proto.InventoryType))),
                        Acore::StringFormat(": [[item:{}]]{}{}", proto.ItemId,
                            candidate.Score - worn.Score >= 0.5f
                                ? " (" + Good(Acore::StringFormat("+{:.0f}", candidate.Score - worn.Score)) + ")" : std::string(),
                            // The source stays beside a warning ("drops from [Dun Garok Rifleman], rare drop, 3%"):
                            // with the warning alone the row did not say where the item comes from.
                            [&]
                            {
                                std::string const from = ShortSource(proto, player, true);
                                return caveatPart.empty() || from.find("[[warn:") != std::string::npos ? " " + from
                                    : from.find("[[") != std::string::npos ? " " + from + AndPart(caveatPart)
                                    : AndPart(caveatPart);
                            }())))),
                !caveat.empty(), worn.Score, ToLower(InventoryTypeName(proto.InventoryType)), !worn.Item });
            break;
        }
    }

    if (upgrades.empty())
    {
        // Armor slots left empty are said here too, as an entry: with no upgrade at all the answer was
        // "the gear is fine" for a character with no helm and no shoulders.
        std::string nothingWorn;
        for (auto const& [slot, slotName] : { std::pair{ EQUIPMENT_SLOT_HEAD, "head" },
                 std::pair{ EQUIPMENT_SLOT_SHOULDERS, "shoulder" }, std::pair{ EQUIPMENT_SLOT_CHEST, "chest" },
                 std::pair{ EQUIPMENT_SLOT_WAIST, "waist" }, std::pair{ EQUIPMENT_SLOT_LEGS, "legs" },
                 std::pair{ EQUIPMENT_SLOT_FEET, "feet" }, std::pair{ EQUIPMENT_SLOT_WRISTS, "wrist" },
                 std::pair{ EQUIPMENT_SLOT_HANDS, "hands" }, std::pair{ EQUIPMENT_SLOT_BACK, "back" } })
            if (!player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                nothingWorn += (nothingWorn.empty() ? "" : ", ") + std::string(slotName);

        // The verdict as the opening sentence, as for a character that has upgrades to get: this case had only
        // an old-style row on a line that was no verdict, so the answer opened with the model's own sentence.
        return Acore::StringFormat("Nothing within the character's level ({}) that can be obtained beats what it "
            "wears in any slot.\n", level)
            + (nothingWorn.empty()
                ? Acore::StringFormat("Verdict (worked out by the server) on whether the gear is ok for level {}: yes, "
                      "nothing it can get beats what it wears.{}\n", level,
                      DisplayRow(Acore::StringFormat("Your gear is {} for level {}: nothing you can get beats what you wear.",
                          Good("fine"), level)))
                : Acore::StringFormat("Verdict (worked out by the server): the worn pieces are fine, but nothing is "
                      "worn in {} and nothing was found to fill it at this level: do not call the gear complete.{}\n",
                      nothingWorn,
                      DisplayRow(Acore::StringFormat("Your worn gear is {} for level {}. {}, with nothing found to fill it "
                          "at this level: {}.", Good("fine"), level, Warn("Empty"), nothingWorn))));
    }

    std::sort(upgrades.begin(), upgrades.end(), [](Upgrade const& a, Upgrade const& b) { return a.Gain > b.Gain; });
    std::string out = Acore::StringFormat("The best obtainable upgrade for each gear slot that has one, the biggest "
        "gain first ({} slots; scores are for this character's class and spec, items up to its level {}). A slot "
        "that is not listed has nothing better. What is worn is in the character state.\n", upgrades.size(), level);
    // "Is my gear ok": a slot is clearly behind when an item within reach beats the worn one by more
    // than a quarter of its score (or the slot is empty). A clear gain that is hard to get is said
    // apart: the gear is not "fine", but there is nothing easy to do about it. Only when no slot
    // has a clear gain are the gains called small.
    std::string behind;
    std::string hardOnly;
    std::string empty;
    std::size_t behindCount = 0;
    for (Upgrade const& upgrade : upgrades)
    {
        // An empty trinket, ring, neck, off-hand or ranged slot is normal while levelling: only armor
        // and the weapon count as behind when empty.
        bool const accessory = upgrade.Slot == "trinket" || upgrade.Slot == "finger" || upgrade.Slot == "neck"
            || upgrade.Slot == "held in off-hand" || upgrade.Slot == "ranged" || upgrade.Slot == "relic"
            || upgrade.Slot == "thrown";
        if (accessory && upgrade.Worn < 0.5f)
            continue;

        if (upgrade.Empty)
            empty += (empty.empty() ? "" : ", ") + upgrade.Slot;

        if (upgrade.Gain < 6.0f || upgrade.Gain <= upgrade.Worn * 0.25f)
            continue;

        if (upgrade.Hard)
            hardOnly += (hardOnly.empty() ? "" : ", ") + upgrade.Slot;
        else
        {
            behind += (behind.empty() ? "" : ", ") + upgrade.Slot;
            ++behindCount;
        }
    }

    // The neck, rings and trinkets left empty are said too, apart: normal while levelling, but "only the
    // head is empty" was false when they were empty as well.
    std::string accessories;
    auto const emptyCount = [player](std::initializer_list<uint8> slots)
    {
        return std::count_if(slots.begin(), slots.end(),
            [player](uint8 slot) { return !player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot); });
    };
    for (auto const& [count, one, two] : { std::tuple{ emptyCount({ EQUIPMENT_SLOT_NECK }), "neck", "neck" },
             std::tuple{ emptyCount({ EQUIPMENT_SLOT_FINGER1, EQUIPMENT_SLOT_FINGER2 }), "one ring slot", "both ring slots" },
             std::tuple{ emptyCount({ EQUIPMENT_SLOT_TRINKET1, EQUIPMENT_SLOT_TRINKET2 }), "one trinket slot",
                 "both trinket slots" } })
        if (count)
            accessories += (accessories.empty() ? "" : ", ") + std::string(count == 1 ? one : two);

    // An armor slot left empty for which nothing better was found is said as well: "Head: empty" stood
    // in the character state while the verdict named only the neck and the rings.
    std::string bare;
    for (auto const& [slot, name, alias] : { std::tuple{ EQUIPMENT_SLOT_HEAD, "head", "head" },
             std::tuple{ EQUIPMENT_SLOT_SHOULDERS, "shoulder", "shoulder" }, std::tuple{ EQUIPMENT_SLOT_CHEST, "chest", "robe" },
             std::tuple{ EQUIPMENT_SLOT_WAIST, "waist", "waist" }, std::tuple{ EQUIPMENT_SLOT_LEGS, "legs", "legs" },
             std::tuple{ EQUIPMENT_SLOT_FEET, "feet", "feet" }, std::tuple{ EQUIPMENT_SLOT_WRISTS, "wrist", "wrist" },
             std::tuple{ EQUIPMENT_SLOT_HANDS, "hands", "hands" }, std::tuple{ EQUIPMENT_SLOT_BACK, "back", "cloak" } })
        if (std::string const listed = ToLower(empty); !player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot)
            && listed.find(name) == std::string::npos && listed.find(alias) == std::string::npos)
            bare += (bare.empty() ? "" : ", ") + std::string(name);

    // Every empty slot in one statement: said in two places ("Nothing is worn in: head; say that. Also empty:
    // neck, both trinket slots"), the answer became "only your head slot is empty".
    std::string const accessoryNote = (accessories.empty() ? std::string()
        : Acore::StringFormat(" Empty as well: {} (common while levelling; not counted as behind).", accessories))
        + (bare.empty() ? std::string()
            : Acore::StringFormat(" Empty as well, with nothing found to fill it at this level: {} (the entries say it: show them).", bare));
    std::string const emptyNote = (empty.empty() ? std::string()
        : Acore::StringFormat(" Empty slots (all of the ones named in this paragraph are empty; never say only one "
              "is): nothing is worn in {}.", empty)) + accessoryNote;
    std::string const hardNote = hardOnly.empty() ? std::string()
        : Acore::StringFormat(" For {} the clearly better item is hard to get (its BUT says why).", hardOnly);
    // The verdict as a row. A row part is short, so a long list of slots is said as a count; and a slot with
    // nothing in it is part of the verdict: "gear ok" over an empty head slot told the player all was well.
    auto const slots = [](std::string const& list, char const* lead)
    {
        std::size_t const count = static_cast<std::size_t>(std::count(list.begin(), list.end(), ',')) + 1;
        return count <= 3 ? lead + list : Acore::StringFormat("{}{} slots", lead, count);
    };
    std::string const nothingWorn = !empty.empty() ? empty : bare;
    // The one to go for first, in the verdict row: on a line of its own it was left to the model's sentence,
    // which is not shown under a verdict row.
    std::string firstPick;
    if (upgrades.size() >= 2)
    {
        std::size_t pick = upgrades.size();
        // Only among the first rows: those are the ones an answer shows ("go for X first" named a row that the
        // answer had cut), and only an item whose line names where it comes from.
        for (std::size_t i = 0; i < std::min<std::size_t>(upgrades.size(), 5) && pick == upgrades.size(); ++i)
            if (!upgrades[i].Hard && upgrades[i].Gain >= 0.5f && upgrades[i].Line.find("no vendor, quest, recipe or creature drop is listed") == std::string::npos)
                pick = i;

        if (pick < upgrades.size())
            if (std::size_t const at = upgrades[pick].Line.find("item:"); at != std::string::npos)
                if (uint32 const id = static_cast<uint32>(std::atoi(upgrades[pick].Line.c_str() + at + 5)))
                    firstPick = Acore::StringFormat(" Go for [[item:{}]] first.", id);
    }

    // Slots that are empty with nothing found for them are said here, once: the verdict row and a second
    // row ("! nothing worn in: head" and "! empty: head  nothing found") said the same thing twice.
    bool const bareInVerdict = empty.empty() && !bare.empty();
    std::string const wornPart = nothingWorn.empty() ? std::string()
        : bareInVerdict ? " " + Warn("Empty") + ", with nothing found to fill it at this level: " + slots(bare, "") + "."
                        : " " + Warn("Empty") + ": " + slots(nothingWorn, "") + ".";
    out += behindCount
        ? Acore::StringFormat("Verdict (worked out by the server) on whether the gear is ok for level {}: it is clearly "
              "behind in {} slot{} ({}), where an item it can get scores clearly better (by 6 or more and over a "
              "quarter); the other slots are fine.{}{}{}\n", level, behindCount, behindCount == 1 ? "" : "s", behind,
              hardNote, emptyNote, DisplayRow("Your gear is " + Warn("behind") + " in " + slots(behind, "") + "." + wornPart + firstPick))
        : !hardOnly.empty() || !empty.empty()
        ? Acore::StringFormat("Verdict (worked out by the server) on whether the gear is ok for level {}: no slot is "
              "behind something easy to get.{}{} Give a gain by its number; call none of the entries easy, small or the "
              "only gain.{}\n", level, hardNote, emptyNote,
              DisplayRow(Acore::StringFormat("Your {}gear is {} for level {}: no slot is behind something easy to get.",
                  nothingWorn.empty() ? "" : "worn ", Good("fine"), level) + wornPart + firstPick))
        : Acore::StringFormat("Verdict (worked out by the server) on whether the gear is ok for level {}: yes, no slot is "
              "clearly behind; the gains listed are small.{}{}\n", level, accessoryNote,
              DisplayRow(Acore::StringFormat("Your {}gear is {} for level {}: no slot is clearly behind.",
                  nothingWorn.empty() ? "" : "worn ", Good("fine"), level) + wornPart + firstPick));
    // The empty slots nothing was found for get an entry of their own: as a sentence in the verdict
    // ("say that") they were left out of every answer of a round.
    if (!bare.empty() && !bareInVerdict)
        out += Acore::StringFormat("- nothing is worn in {} and nothing was found to fill it at this level: an entry "
            "to show with the answer{}\n", bare,
            DisplayRow(Warn("Empty") + ", with nothing found to fill it at this level: " + bare + "."));

    // The first line is the biggest gain: said by the server, so it is not guessed from the rows.
    bool easySaid = false;
    for (std::size_t i = 0; i < upgrades.size(); ++i)
    {
        std::string line = upgrades[i].Line;
        if (i == 0 && upgrades[i].Gain >= 0.5f)
            line.insert(PickSpot(line), Pick(Acore::StringFormat("has the highest score gain of all slots (+{:.0f}){}",
                upgrades[i].Gain, upgrades[i].Hard ? ", but see its BUT: it is hard to get" : "")));

        // When the biggest gain is hard to get, the biggest that is not is named too: otherwise the
        // model picked a "practical" one itself, and picked badly.
        if (i > 0 && upgrades[0].Hard && !upgrades[i].Hard && !easySaid && upgrades[i].Gain >= 0.5f)
        {
            easySaid = true;
            line.insert(PickSpot(line), Pick(Acore::StringFormat("is the one to go for first: the highest gain (+{:.0f}) "
                "among the entries with no BUT. Say \"the one to go for first\"; do not call it easy, best or the only "
                "one", upgrades[i].Gain)));
        }


        out += line;
    }

    return out;
}

// Whether an item belongs to one of these events: sold by its vendors, given by its quests, found in
// its objects or in what those give, or marked with its holiday. Built once, after the loot index.
bool InHoliday(std::vector<uint16> const& events, uint32 itemId);

// A level the question states about someone or something: "for a 20", "at 41", "level 15", "lvl 60", "im 31".
// One level only: with none, or with two different ones ("at 41, Desolace or Duskwood for a 30"), nothing.
// A number that counts something else ("for 20 gold", "25 players") is no level.
uint32 LevelInQuestion()
{
    std::string const& text = QuestionText;
    uint32 found = 0;
    auto const wordBefore = [&text](std::size_t at)
    {
        std::size_t end = at;
        while (end > 0 && text[end - 1] == ' ')
            --end;

        std::size_t begin = end;
        while (begin > 0 && (std::isalpha(static_cast<unsigned char>(text[begin - 1])) || text[begin - 1] == '\''))
            --begin;

        return text.substr(begin, end - begin);
    };
    auto const wordAfter = [&text](std::size_t at)
    {
        std::size_t begin = at;
        while (begin < text.size() && text[begin] == ' ')
            ++begin;

        std::size_t end = begin;
        while (end < text.size() && (std::isalpha(static_cast<unsigned char>(text[end])) || text[end] == '%'))
            ++end;

        return text.substr(begin, end - begin);
    };

    for (std::size_t i = 0; i < text.size(); ++i)
    {
        if (!std::isdigit(static_cast<unsigned char>(text[i])) || (i > 0 && std::isalnum(static_cast<unsigned char>(text[i - 1]))))
            continue;

        std::size_t end = i;
        uint32 number = 0;
        while (end < text.size() && std::isdigit(static_cast<unsigned char>(text[end])) && number < 1000)
            number = number * 10 + static_cast<uint32>(text[end++] - '0');

        std::string const before = wordBefore(i);
        std::string const after = wordAfter(end);
        bool const lead = before == "level" || before == "lvl" || before == "lv" || before == "a" || before == "at"
            || before == "im" || before == "i'm" || before == "am";
        bool const counts = after == "gold" || after == "g" || after == "silver" || after == "s" || after == "yards"
            || after == "yd" || after == "players" || after == "man" || after == "points" || after == "slot"
            || after == "slots" || after == "%" || after == "minutes" || after == "days" || after == "honor"
            || after == "emblems" || after == "mana" || after == "hp";
        if (lead && !counts && number >= 1 && number <= 83 && (end >= text.size() || !std::isalnum(static_cast<unsigned char>(text[end]))))
        {
            if (found && found != number)
                return 0;

            found = number;
        }

        i = end;
    }

    return found;
}

std::string FindItems(Player* player, nlohmann::json const& arguments)
{
    if (BoolArgument(arguments, "upgrades"))
        return GearUpgrades(player);

    std::string const category = Normalize(StringArgument(arguments, "category"));
    std::string const slot = Normalize(StringArgument(arguments, "slot"));
    std::string const type = Normalize(StringArgument(arguments, "type"));
    std::string const stat = Normalize(StringArgument(arguments, "stat"));
    std::string name = Normalize(StringArgument(arguments, "name"));
    std::string const qualityText = Normalize(StringArgument(arguments, "min_quality"));

    // "Food", "water", "ammo", "bags": no item is called so. These are kinds of goods that vendors sell, and
    // the vendor search knows them by what they are and picks the best for a level. Asked here, "food for a
    // level 73" ended in six name searches and "could not find".
    if (slot.empty() && type.empty() && stat.empty() && StringArgument(arguments, "holiday").empty())
        for (char const* kind : { "food", "water", "drink", "drinks", "ammo", "ammunition", "bag", "bags" })
            if (name == kind)
            {
                uint32 const stated = UIntArgument(arguments, "for_level", UIntArgument(arguments, "max_level", LevelInQuestion()));
                OtherLevelStated = stated != 0 && stated != player->GetLevel();
                std::string const sold = SellersNearby(player, name, stated ? stated : player->GetLevel());
                OtherLevelStated = false;
                return Acore::StringFormat("\"{}\" is a kind of goods that vendors sell, not an item's name. The vendors "
                    "with the best one for level {}:\n", name, stated ? stated : player->GetLevel()) + sold;
            }

    // A holiday's items ("winter veil toys"): given as holiday, or left in the name, where no item
    // name holds it.
    std::string const holidayText = Trim(StringArgument(arguments, "holiday")).empty()
        ? name : std::string(Trim(StringArgument(arguments, "holiday")));
    HolidayMatch const holiday = holidayText.empty() ? HolidayMatch() : FindHoliday(holidayText);
    if (!StringArgument(arguments, "holiday").empty())
    {
        if (holiday.Events.empty())
            return Miss(Acore::StringFormat("No holiday or world event is called \"{}\". Use its English name, "
                                            "for example Winter Veil, Hallow's End or Brewfest.", holidayText));

        if (holidayText != name && !name.empty())
            name = Normalize(FindHoliday(name).Events.empty() ? name : FindHoliday(name).Rest);
        else
            name = holiday.Rest;
    }
    else if (!holiday.Events.empty())
        name = holiday.Rest;

    if (category.empty() && slot.empty() && type.empty() && holiday.Events.empty())
        return Miss("Give at least one of category, slot, type or holiday.");

    bool const usableOnly = BoolArgument(arguments, "usable_by_player");
    uint32 const minLevel = UIntArgument(arguments, "min_level", 0);
    uint32 const maxLevel = UIntArgument(arguments, "max_level", usableOnly ? player->GetLevel() : 255);
    uint32 minQuality = 0;
    for (uint32 quality = ITEM_QUALITY_POOR; quality <= ITEM_QUALITY_HEIRLOOM; ++quality)
        if (qualityText == QualityName(quality))
            minQuality = quality;

    // Asked about someone else ("for a level 60 mage"): the class and level stated decide what
    // fits, not the asker's. Nothing is scored (scores exist only for the asker's own class and
    // spec) and nothing is compared with what the asker wears.
    std::string const forClass = ToLower(Trim(StringArgument(arguments, "for_class")));
    uint32 const forLevel = UIntArgument(arguments, "for_level", 0);
    if (!forClass.empty() || forLevel)
    {
        uint8 cls = 0;
        for (uint8 candidate = 1; candidate < MAX_CLASSES; ++candidate)
            if (ToLower(ClassNameOf(candidate)) == forClass)
                cls = candidate;

        if (!forClass.empty() && !cls)
            return Miss(Acore::StringFormat("\"{}\" is not a class. Use warrior, paladin, hunter, rogue, priest, "
                "death knight, shaman, mage, warlock or druid.", forClass));

        bool sideStated = false;
        bool const forAlliance = SideArgument(player, arguments, sideStated);
        uint32 const cap = forLevel ? forLevel : UIntArgument(arguments, "max_level", 80);
        uint32 const floor = UIntArgument(arguments, "min_level", cap > 12 ? cap - 12 : 0);
        std::vector<ItemTemplate const*> fits;
        for (auto const& [entry, proto] : *sObjectMgr->GetItemTemplateStore())
        {
            if (proto.RequiredLevel > cap || proto.Quality < std::max<uint32>(minQuality, ITEM_QUALITY_UNCOMMON)
                || proto.Quality > ITEM_QUALITY_EPIC)
                continue;

            // The level an item is meant for: its requirement, or its item level when it has none
            // (a quest reward from far above would otherwise pass).
            if (proto.RequiredLevel > 1 ? proto.RequiredLevel < floor
                                        : proto.ItemLevel > cap + NoRequirementItemLevelMargin || proto.ItemLevel + 12 < cap)
                continue;

            if (!category.empty() && category != Normalize(CategoryName(proto.Class)))
                continue;

            if (!slot.empty() && slot != Normalize(InventoryTypeName(proto.InventoryType)))
                continue;

            if (!type.empty() && type != Normalize(proto.Class == ITEM_CLASS_WEAPON ? WeaponTypeName(proto.SubClass)
                                                   : proto.Class == ITEM_CLASS_ARMOR ? ArmorTypeName(proto.SubClass) : ""))
                continue;

            if (!stat.empty() && !HasStatNamed(proto, stat))
                continue;

            std::string const loweredName = ToLower(proto.Name1);
            if (loweredName.empty() || IsPlaceholderName(loweredName)
                || (!name.empty() && !ContainsAllWords(loweredName, name)))
                continue;

            // Something a player can get: an item nothing sells, drops, rewards or makes (a developers'
            // "90 Epic Frost Robes") is left out.
            if (!HasAnySource(proto.ItemId))
                continue;

            if (cls && (!ClassUsesAs(cls, cap, proto)
                        || (static_cast<int32>(proto.AllowableClass) != -1 && !(proto.AllowableClass & (1u << (cls - 1))))))
                continue;

            // An item only one side can have (a battleground reward with a twin for the other side):
            // the side the question states, else the asker's own.
            if (proto.HasFlag2(forAlliance ? ITEM_FLAG2_FACTION_HORDE : ITEM_FLAG2_FACTION_ALLIANCE))
                continue;

            fits.push_back(&proto);
        }

        std::string const who = Acore::StringFormat("a level {} {}", cap, cls ? ClassNameOf(cls) : std::string("character"));
        if (fits.empty())
            return Miss(Acore::StringFormat("No item of that kind fits {} (required level {} to {}). Say that; check "
                "the slot and type, or widen with min_level.", who, floor, cap));

        // Item level with a rare counted four levels up and an epic eight: a blue with stats is taken
        // over a green one item level higher.
        auto const worth = [](ItemTemplate const* item)
        {
            return item->ItemLevel + 4 * (std::max<uint32>(item->Quality, ITEM_QUALITY_UNCOMMON) - ITEM_QUALITY_UNCOMMON);
        };
        // Whether the item gives anything that class fights with: a mage's chest with only stamina and
        // frost resistance (Glacial Vest) is no "best" for a mage, whatever its item level. Stamina alone
        // does not count; an effect on equip (old items carry spell power that way) does.
        auto const servesClass = [cls](ItemTemplate const* item)
        {
            if (!cls)
                return true;

            bool const caster = cls == CLASS_MAGE || cls == CLASS_WARLOCK || cls == CLASS_PRIEST;
            bool const melee = cls == CLASS_WARRIOR || cls == CLASS_ROGUE || cls == CLASS_DEATH_KNIGHT;
            // What an effect on equip gives: spell power and spell crit or hit for casters, attack power
            // and physical crit or hit for fighters. Defense or a resistance (Glacial Vest) does not count.
            for (auto const& use : item->Spells)
            {
                SpellInfo const* spell = use.SpellId > 0 && use.SpellTrigger == ITEM_SPELLTRIGGER_ON_EQUIP
                    ? sSpellMgr->GetSpellInfo(use.SpellId) : nullptr;
                if (!spell)
                    continue;

                for (SpellEffectInfo const& effect : spell->Effects)
                    switch (effect.ApplyAuraName)
                    {
                        case SPELL_AURA_MOD_DAMAGE_DONE: case SPELL_AURA_MOD_HEALING_DONE:
                        case SPELL_AURA_MOD_SPELL_CRIT_CHANCE: case SPELL_AURA_MOD_SPELL_HIT_CHANCE:
                        case SPELL_AURA_MOD_POWER_REGEN:
                            if (!melee)
                                return true;
                            break;
                        case SPELL_AURA_MOD_ATTACK_POWER: case SPELL_AURA_MOD_RANGED_ATTACK_POWER:
                        case SPELL_AURA_MOD_WEAPON_CRIT_PERCENT: case SPELL_AURA_MOD_CRIT_PCT: case SPELL_AURA_MOD_HIT_CHANCE:
                            if (!caster)
                                return true;
                            break;
                        case SPELL_AURA_MOD_RATING:
                            // Hit, crit and haste ratings (melee, ranged, spell), not defense, dodge or parry.
                            if (effect.MiscValue & ((1 << CR_HIT_MELEE) | (1 << CR_HIT_RANGED) | (1 << CR_HIT_SPELL)
                                    | (1 << CR_CRIT_MELEE) | (1 << CR_CRIT_RANGED) | (1 << CR_CRIT_SPELL)
                                    | (1 << CR_HASTE_MELEE) | (1 << CR_HASTE_RANGED) | (1 << CR_HASTE_SPELL)))
                                return true;
                            break;
                        default:
                            break;
                    }
            }

            for (uint32 i = 0; i < std::min<uint32>(item->StatsCount, MAX_ITEM_PROTO_STATS); ++i)
            {
                if (!item->ItemStat[i].ItemStatValue)
                    continue;

                switch (item->ItemStat[i].ItemStatType)
                {
                    case ITEM_MOD_STAMINA: case ITEM_MOD_HEALTH: case ITEM_MOD_HEALTH_REGEN: case ITEM_MOD_RESILIENCE_RATING:
                        break;
                    case ITEM_MOD_INTELLECT: case ITEM_MOD_SPIRIT: case ITEM_MOD_SPELL_POWER: case ITEM_MOD_MANA:
                    case ITEM_MOD_SPELL_DAMAGE_DONE: case ITEM_MOD_SPELL_HEALING_DONE: case ITEM_MOD_MANA_REGENERATION:
                    case ITEM_MOD_HIT_SPELL_RATING: case ITEM_MOD_CRIT_SPELL_RATING: case ITEM_MOD_HASTE_SPELL_RATING:
                    case ITEM_MOD_SPELL_PENETRATION:
                        if (!melee)
                            return true;
                        break;
                    case ITEM_MOD_HIT_RATING: case ITEM_MOD_CRIT_RATING: case ITEM_MOD_HASTE_RATING:
                        return true;
                    default: // strength, agility, attack power, melee and ranged ratings, defense
                        if (!caster)
                            return true;
                        break;
                }
            }

            return false;
        };
        // Gear made to resist one kind of damage (Glacial Vest: frost resistance and stamina) is worn for
        // the fights that deal it, not as the best piece: by item level alone it stood second for a mage.
        auto const resists = [](ItemTemplate const* item)
        {
            return item->HolyRes + item->FireRes + item->NatureRes + item->FrostRes + item->ShadowRes + item->ArcaneRes
                >= 10;
        };
        std::sort(fits.begin(), fits.end(), [&](ItemTemplate const* left, ItemTemplate const* right)
        {
            if (servesClass(left) != servesClass(right))
                return servesClass(left);

            if (resists(left) != resists(right))
                return resists(right);

            if (worth(left) != worth(right))
                return worth(left) > worth(right);

            return left->ItemId < right->ItemId;
        });
        std::string out = Acore::StringFormat("{} items fit {} (required level {} to {}; its class can use this kind and "
            "the item is not limited to other classes). This was asked about SOMEONE ELSE than the asker: the list is "
            "by item level, highest first; it is NOT scored for a spec and NOT compared with the asker's own gear, so "
            "do not say \"upgrade\" or \"for later\". Items only the {} can have are left out{}.\n",
            fits.size(), who, floor, cap, forAlliance ? "Horde" : "Alliance",
            sideStated ? "" : " (no side was stated, so the asker's own side is taken)");
        out.replace(out.find("by item level, highest first"), 28, cls
            ? "by item level and quality, highest first, resistance gear and items with no stat that class uses after "
              "the rest"
            : "by item level and quality, highest first, resistance gear after the rest");
        // Whom the list is for, as a row: "say whom it is for" was skipped whenever the model wrote no sentence.
        out += Acore::StringFormat("Verdict (worked out by the server): this list is for {}, not for the asker.{}\n", who,
            DisplayRow(Parts({ Dim("for " + std::string(who)) })));
        constexpr std::size_t MaxFitsListed = 24;
        ListTotal = fits.size();
        if (fits.size() > MaxFitsListed)
            out += Acore::StringFormat("Only the first {} are listed.\n", MaxFitsListed);

        for (std::size_t i = 0; i < std::min(fits.size(), MaxFitsListed); ++i)
        {
            std::string row = ItemRow(*fits[i]);
            row.pop_back();
            out += row + (resists(fits[i]) ? " | resistance gear: for fights that deal that kind of damage, not a "
                                             "general pick" : "")
                + (i < MaxSourceHints ? " | from: " + SourceHint(*fits[i], player) : std::string())
                + (i == 0 ? Pick(Acore::StringFormat("has the highest item level of these for {}: say \"highest item level\", it is not scored as the best", who)) : std::string())
                // "[Enigma Robes] (level 60) is a reward of [Enigma Robes]."
                + DisplayRow(SentenceRow({}, Acore::StringFormat("[[item:{}]]", fits[i]->ItemId),
                      (fits[i]->RequiredLevel ? "(" + Dim(Acore::StringFormat("level {}", fits[i]->RequiredLevel)) + ") " : std::string())
                      + (ActiveRows && i < MaxSourceHints ? ShortSource(*fits[i], player, true) : std::string())))
                + "\n";
        }

        return out;
    }

    std::vector<ItemTemplate const*> found;
    auto const collect = [&](bool usable, uint32 levelCap)
    {
    found.clear();
    for (auto const& [entry, proto] : *sObjectMgr->GetItemTemplateStore())
    {
        if (proto.RequiredLevel < minLevel || proto.RequiredLevel > levelCap || proto.Quality < minQuality)
            continue;

        // Many quest rewards carry no level requirement, yet come from quests far above the player.
        // Item level tracks the content an item is from, so use it to leave those out.
        if (usable && proto.RequiredLevel <= 1 && proto.ItemLevel > levelCap + NoRequirementItemLevelMargin)
            continue;

        if (!category.empty() && category != Normalize(CategoryName(proto.Class)))
            continue;

        if (!slot.empty() && slot != Normalize(InventoryTypeName(proto.InventoryType)))
            continue;

        if (!type.empty() && type != Normalize(proto.Class == ITEM_CLASS_WEAPON ? WeaponTypeName(proto.SubClass)
                                               : proto.Class == ITEM_CLASS_ARMOR ? ArmorTypeName(proto.SubClass) : ""))
            continue;

        if (!stat.empty() && !HasStatNamed(proto, stat))
            continue;

        if (!holiday.Events.empty() && !InHoliday(holiday.Events, entry))
            continue;

        std::string const loweredName = ToLower(proto.Name1);
        if (loweredName.empty() || IsPlaceholderName(loweredName)
            || (!name.empty() && !ContainsAllWords(loweredName, name)))
            continue;

        if (usable)
        {
            // Level is the caller's to choose through min_level / max_level.
            // A weapon the class can learn but has not trained yet still counts: it says so.
            InventoryResult const result = player->CanUseItem(&proto);
            if (!ClassUses(player, proto, false)
                || (result != EQUIP_ERR_OK && result != EQUIP_ERR_CANT_EQUIP_LEVEL_I && ClassUses(player, proto))
                || OnlyFromOthersQuests(player, proto))
                continue;
        }

        found.push_back(&proto);
    }
    };

    // For the character first. When nothing it can use matches, what exists is listed all the
    // same, each with the reason it is not for the character: "none" is not an answer.
    collect(usableOnly, maxLevel);
    bool later = false;   // nothing at the character's level: what its class gets at a higher one
    bool widened = false; // nothing its class can ever use: what exists
    if (found.empty() && usableOnly && StringArgument(arguments, "max_level").empty())
    {
        collect(true, 255u);
        later = !found.empty();
    }

    if (found.empty() && usableOnly)
    {
        collect(false, StringArgument(arguments, "max_level").empty() ? 255u : maxLevel);
        widened = !found.empty();
    }

    // A holiday's "toys": the plural off, then no word at all, said as such. Its items are few
    // enough to list, and an item name rarely says "toy".
    std::string holidayNote;
    if (found.empty() && !holiday.Events.empty() && !name.empty())
    {
        std::string const asked = name;
        for (std::string const& form : SingularForms(asked))
        {
            name = form;
            collect(usableOnly, maxLevel);
            if (!found.empty())
                break;
        }

        if (found.empty())
        {
            name.clear();
            collect(usableOnly, maxLevel);
            holidayNote = Acore::StringFormat("; no item of it has \"{}\" in its name, so these are all its items: "
                "pick the ones that fit the question by what each is and does, and say the others are not", asked);
        }
    }

    std::string filters;
    if (!holiday.Events.empty())
        filters = "holiday=" + (sGameEventMgr->IsActiveEvent(holiday.Events.front())
            ? holiday.Name + " (running now)" : EventWhen(holiday.Events.front()));

    for (char const* key : { "category", "slot", "type", "stat", "min_quality", "min_level", "max_level" })
    {
        std::string const value = StringArgument(arguments, key);
        if (!value.empty())
            filters += Acore::StringFormat("{}{}={}", filters.empty() ? "" : ", ", key, value);
    }

    if (!name.empty())
        filters += Acore::StringFormat("{}name={}", filters.empty() ? "" : ", ", name);

    filters += holidayNote;

    if (later)
        filters += Acore::StringFormat(", for this character's class; NONE of these can be worn at its level {}: nothing "
            "that matches exists at or below it, so every one listed is for a later level. Say that first", maxLevel);
    else if (widened)
        filters += ", NOT usable by this character: nothing it can use matches, so these are what exists for others. "
                   "Say that first";
    else if (usableOnly)
        filters += Acore::StringFormat(", usable by this character, required level up to {}", maxLevel);

    if (found.empty())
        return Miss(Acore::StringFormat("No items match ({}). Check the filter values or drop one of them.", filters));

    // For the player's own gear, "best" means best for their class and spec, not highest item level.
    ItemScorer scorer(player);
    bool const scored = usableOnly && ItemScorer::Available() && found.size() <= MaxScoredItems;
    std::unordered_map<uint32, float> scores;
    if (scored)
        for (ItemTemplate const* proto : found)
            scores[proto->ItemId] = scorer.Score(*proto);

    // All of a holiday's items, asked for some kind ("toys") no name says: each gets a kind read from the
    // data, so the model can pick, and the pets and things to use come first. Only the first entries are
    // shown. Food and drink by what eating does (spell category 11 food, 59 drink): holiday eggnog and
    // cider are filed as plain consumables.
    bool const holidayAll = !holidayNote.empty();
    auto const kindOf = [](ItemTemplate const* item) -> std::pair<int, char const*>
    {
        bool usable = false;
        bool teaches = false;
        for (auto const& use : item->Spells)
        {
            if (use.SpellId <= 0)
                continue;

            if (use.SpellCategory == 11 || use.SpellCategory == 59)
                return { 3, "food or drink" };

            if (use.SpellTrigger == ITEM_SPELLTRIGGER_ON_USE)
                usable = true;

            if (SpellInfo const* spell = sSpellMgr->GetSpellInfo(use.SpellId))
                for (SpellEffectInfo const& effect : spell->Effects)
                    if (effect.Effect == SPELL_EFFECT_LEARN_SPELL)
                        teaches = true;
        }

        if (item->Class == ITEM_CLASS_RECIPE)
            return { 4, "recipe" };

        if (teaches)
            return item->Class == ITEM_CLASS_MISC && item->SubClass == ITEM_SUBCLASS_JUNK_MOUNT
                ? std::pair<int, char const*>{ 0, "mount" } : std::pair<int, char const*>{ 0, "companion pet" };

        // Something to wear (a mask, winter clothes) has no use spell and is no material.
        if (item->Class == ITEM_CLASS_ARMOR || item->Class == ITEM_CLASS_WEAPON)
            return { 1, "something to wear" };

        if (item->HasFlag(ITEM_FLAG_HAS_LOOT))
            return { 2, "gift that opens" };

        if (item->Class == ITEM_CLASS_REAGENT || item->Class == ITEM_CLASS_TRADE_GOODS || !usable)
            return { 5, "material" };

        if (item->Class == ITEM_CLASS_MISC || item->Class == ITEM_CLASS_CONSUMABLE)
            return { 1, "toy or item to use" };

        return { 6, "other" };
    };
    auto const plaything = [&kindOf](ItemTemplate const* item) { return kindOf(item).first; };
    // Items made for one race ("Flimsy Male Troll Mask"): the asker's own race, then its gender, first.
    // Twenty masks in item order showed a troll gnome and dwarf masks.
    std::string ownRace;
    if (ChrRacesEntry const* race = sChrRacesStore.LookupEntry(player->getRace()); race && race->name[LOCALE_enUS])
        ownRace = ToLower(race->name[LOCALE_enUS]);

    std::string const ownGender = player->getGender() == GENDER_FEMALE ? "female" : "male";
    auto const raceFit = [&](ItemTemplate const* item)
    {
        if (ownRace.empty())
            return 0;

        std::string const name = " " + ToLower(item->Name1) + " ";
        if (name.find(" " + ownRace + " ") == std::string::npos)
            return 0;

        return name.find(" " + ownGender + " ") != std::string::npos ? 2 : 1;
    };
    std::sort(found.begin(), found.end(), [&](ItemTemplate const* left, ItemTemplate const* right)
    {
        if (!holiday.Events.empty() && raceFit(left) != raceFit(right))
            return raceFit(left) > raceFit(right);

        if (holidayAll && plaything(left) != plaything(right))
            return plaything(left) < plaything(right);

        if (holidayAll && left->Quality != right->Quality)
            return left->Quality > right->Quality;

        if (scored && scores[left->ItemId] != scores[right->ItemId])
            return scores[left->ItemId] > scores[right->ItemId];

        if (left->ItemLevel != right->ItemLevel)
            return left->ItemLevel > right->ItemLevel;

        if (left->Quality != right->Quality)
            return left->Quality > right->Quality;

        return left->ItemId < right->ItemId;
    });

    std::string out = Acore::StringFormat("{} items match ({}), best first ({}).\n", found.size(), filters,
        scored ? "by score for this character's class and spec; each line says how it compares with what is worn"
               : "by item level, then quality");
    ListTotal = found.size();
    if (found.size() > MaxFoundItems)
        out += Acore::StringFormat("Only the top {} are listed; add filters (level range, min_quality, stat, type) "
                                   "to see others.\n", MaxFoundItems);

    // Every item of the holiday, not only the kind asked about: how many of that kind the cut hides is not known.
    // The pets and the things to use come first in it and are what a question about toys means: they are counted.
    ListMixed = holidayAll;
    if (holidayAll)
        if (std::size_t const playthings = std::count_if(found.begin(), found.end(),
                [&](ItemTemplate const* item) { return plaything(item) <= 1; }))
        {
            ListTotal = playthings;
            ListMixed = false;
        }
    // A holiday that is not running: said by the server in a row of its own. In the filter echo ("holiday=Hallow's
    // End (not running now; it starts in 295 days)") it never reached the player.
    if (!holiday.Events.empty() && !sGameEventMgr->IsActiveEvent(holiday.Events.front()))
    {
        std::string const when = EventWhen(holiday.Events.front());
        std::size_t const starts = when.find("it starts in ");
        std::string const start = starts == std::string::npos ? std::string()
            : " (" + when.substr(starts, when.size() - starts - 1) + ")";
        out += Acore::StringFormat("Verdict (worked out by the server): {} is not running now{}; what its vendors sell "
            "and its quests give cannot be got until it runs.{}\n", holiday.Name, start,
            DisplayRow(Warn(holiday.Name + " is not running now") + start + "."));
    }

    if (holidayAll)
        out += "Each line ends with the item's kind, read from the game's data: companion pet, mount, something to wear, toy or item to use, "
               "gift that opens, food or drink, recipe, material. For \"toys\" the answer is the companion pets and "
               "the toys or items to use, which come first; food, recipes, materials and gifts are not toys.\n";

    out += Acore::StringFormat("Line format: item:ID name (quality, item level, slot and type, level requirement) | "
        "stats | armor or dps | notes{}. For every source of an item, call item_sources with its id.\n",
        scored ? Acore::StringFormat(" | from: where the first {} come from (the first entry of each kind of source; "
                     "enough to say where to get it)", MaxSourceHints) : std::string());
    for (std::size_t i = 0; i < std::min(found.size(), MaxFoundItems); ++i)
    {
        std::string row = ItemRow(*found[i]);
        row.pop_back();
        ItemVerdict judged = ItemVerdict::None;
        std::string note = scored ? UpgradeNote(player, scorer, *found[i], &judged) : std::string();
        char const* const verdict = ShortVerdict(judged);
        if (scored && i < MaxSourceHints)
            note += " | from: " + SourceHint(*found[i], player);

        // Owning it and wearing it are different things, and neither is "has the quest for it".
        if (uint32 const owned = scored ? player->GetItemCount(found[i]->ItemId, true) : 0;
            owned && judged != ItemVerdict::Worn)
            note += " | the character already OWNS this item (bags or bank) and only has to equip it";

        // The list is sorted best first, so "upgrade" on every row says nothing. A row only carries
        // a verdict when it is something else: for later, cannot use, already worn.
        std::string const kind = holidayAll ? kindOf(found[i]).second : "";
        if (!kind.empty())
            note += " | kind: " + kind;

        out += row + note + DisplayRow(Parts({ Acore::StringFormat("[[item:{}]]", found[i]->ItemId),
            ActiveRows && scored && i < MaxSourceHints ? ShortSource(*found[i], player) : std::string(),
            kind.empty() ? std::string() : Dim(kind),
            std::string_view(verdict) == "upgrade" ? std::string() : VerdictPart(verdict) })) + "\n";
    }

    if (widened || later)
        out += later ? "None of these can be worn by the character yet: they are for a later level.\n"
                     : "None of these can be worn or used by the character (its class or its skills): no item it can "
                       "use matched, so these are what exists. Say that, with the reason.\n";

    return out;
}

enum LootKind : uint8
{
    LOOT_KIND_CREATURE,
    LOOT_KIND_SKINNING,
    LOOT_KIND_PICKPOCKET,
    LOOT_KIND_GAMEOBJECT,
    LOOT_KIND_ITEM,
    LOOT_KIND_FISHING,
    LOOT_KIND_REFERENCE,
    LOOT_KIND_DISENCHANT,  // keyed by an item's disenchant id
    LOOT_KIND_PROSPECTING, // keyed by the ore
    LOOT_KIND_MILLING,     // keyed by the herb
    MAX_LOOT_KIND
};

constexpr char const* LootTables[MAX_LOOT_KIND] = {
    "creature_loot_template", "skinning_loot_template", "pickpocketing_loot_template", "gameobject_loot_template",
    "item_loot_template", "fishing_loot_template", "reference_loot_template", "disenchant_loot_template",
    "prospecting_loot_template", "milling_loot_template"
};

struct LootRow
{
    uint32 Entry = 0;
    float  Chance = 0.0f;
    bool   Quest = false;
};

using LootRows = std::unordered_map<uint32, std::vector<LootRow>>;

// One row of a loot table read forwards: an item, or a reference to a shared table.
struct LootContent
{
    uint32 Item = 0;
    uint32 Reference = 0;
    float  Chance = 0.0f;
    bool   Quest = false;
    uint32 Group = 0; // rows of one group: one of them is picked
    uint32 Min = 1;
    uint32 Max = 1;
};

// The core keeps loot templates private, so "what drops this item" needs its own reverse index.
struct SourceIndex
{
    LootRows ByItem[MAX_LOOT_KIND];      // item id -> rows of that table holding the item directly
    LootRows ByReference[MAX_LOOT_KIND]; // reference id -> rows of that table pointing at the reference
    std::unordered_map<uint32, std::vector<uint32>> Owners[LOOT_KIND_GAMEOBJECT + 1]; // loot id -> template entries
    std::unordered_multimap<uint32, uint32> CraftedBy; // item id -> spell id
    std::unordered_map<uint32, std::vector<LootContent>> Contents[MAX_LOOT_KIND]; // loot id -> what it holds
};

SourceIndex BuildSourceIndex()
{
    SourceIndex index;
    for (uint8 kind = 0; kind < MAX_LOOT_KIND; ++kind)
    {
        QueryResult result = WorldDatabase.Query("SELECT Entry, Item, Reference, Chance, QuestRequired, GroupId, "
            "MinCount, MaxCount FROM {}", LootTables[kind]);
        if (!result)
            continue;

        do
        {
            Field* fields = result->Fetch();
            LootRow const row{ fields[0].Get<uint32>(), std::fabs(fields[3].Get<float>()), fields[4].Get<bool>() };
            int32 const reference = fields[2].Get<int32>();
            if (reference)
                index.ByReference[kind][static_cast<uint32>(std::abs(reference))].push_back(row);
            else
                index.ByItem[kind][fields[1].Get<uint32>()].push_back(row);

            index.Contents[kind][row.Entry].push_back({ reference ? 0 : fields[1].Get<uint32>(),
                static_cast<uint32>(std::abs(reference)), row.Chance, row.Quest, fields[5].Get<uint32>(),
                fields[6].Get<uint32>(), fields[7].Get<uint32>() });
        } while (result->NextRow());
    }

    for (auto const& [entry, creature] : *sObjectMgr->GetCreatureTemplates())
    {
        if (creature.lootid)
            index.Owners[LOOT_KIND_CREATURE][creature.lootid].push_back(entry);

        if (creature.SkinLootId)
            index.Owners[LOOT_KIND_SKINNING][creature.SkinLootId].push_back(entry);

        if (creature.pickpocketLootId)
            index.Owners[LOOT_KIND_PICKPOCKET][creature.pickpocketLootId].push_back(entry);
    }

    for (auto const& [entry, object] : *sObjectMgr->GetGameObjectTemplates())
        if (uint32 const lootId = object.GetLootId())
            index.Owners[LOOT_KIND_GAMEOBJECT][lootId].push_back(entry);

    for (uint32 spellId = 1; spellId < sSpellMgr->GetSpellInfoStoreSize(); ++spellId)
        if (SpellInfo const* spell = sSpellMgr->GetSpellInfo(spellId))
            for (SpellEffectInfo const& effect : spell->Effects)
                if ((effect.Effect == SPELL_EFFECT_CREATE_ITEM || effect.Effect == SPELL_EFFECT_CREATE_ITEM_2)
                    && effect.ItemType)
                    index.CraftedBy.emplace(effect.ItemType, spellId);

    return index;
}

SourceIndex const& Sources()
{
    static SourceIndex const index = BuildSourceIndex();
    return index;
}

// The items of each world event, for InHoliday.
std::unordered_map<uint16, std::unordered_set<uint32>> BuildHolidayItems()
{
    std::unordered_map<uint16, std::unordered_set<uint32>> out;
    SourceIndex const& index = Sources();
    std::function<void(std::unordered_set<uint32>&, uint8, uint32, uint32)> addLoot =
        [&](std::unordered_set<uint32>& items, uint8 kind, uint32 lootId, uint32 depth)
    {
        auto const found = index.Contents[kind].find(lootId);
        if (found == index.Contents[kind].end() || depth > 4)
            return;

        for (LootContent const& content : found->second)
            if (content.Reference)
                addLoot(items, LOOT_KIND_REFERENCE, content.Reference, depth + 1);
            else if (content.Item && !content.Quest)
                items.insert(content.Item);
    };

    auto const addQuest = [](std::unordered_set<uint32>& items, Quest const& quest)
    {
        for (uint32 const item : quest.RewardItemId)
            if (item)
                items.insert(item);

        for (uint32 const item : quest.RewardChoiceItemId)
            if (item)
                items.insert(item);
    };

    for (auto const& [spawnId, event] : CreatureEventSpawns())
    {
        CreatureData const* data = event > 0 ? sObjectMgr->GetCreatureData(spawnId) : nullptr;
        if (!data)
            continue;

        std::unordered_set<uint32>& items = out[static_cast<uint16>(event)];
        if (VendorItemData const* stock = sObjectMgr->GetNpcVendorItemList(data->id))
            for (VendorItem const* sold : stock->m_items)
                if (sold)
                    items.insert(sold->item);

        auto const [first, last] = sObjectMgr->GetCreatureQuestRelationBounds(data->id);
        for (auto relation = first; relation != last; ++relation)
            if (Quest const* quest = sObjectMgr->GetQuestTemplate(relation->second))
                addQuest(items, *quest);
    }

    for (auto const& [spawnId, event] : ObjectEventSpawns())
    {
        GameObjectData const* data = event > 0 ? sObjectMgr->GetGameObjectData(spawnId) : nullptr;
        GameObjectTemplate const* object = data ? sObjectMgr->GetGameObjectTemplate(data->id) : nullptr;
        if (!object)
            continue;

        std::unordered_set<uint32>& items = out[static_cast<uint16>(event)];
        if (uint32 const lootId = object->GetLootId())
            addLoot(items, LOOT_KIND_GAMEOBJECT, lootId, 0);

        auto const [first, last] = sObjectMgr->GetGOQuestRelationBounds(data->id);
        for (auto relation = first; relation != last; ++relation)
            if (Quest const* quest = sObjectMgr->GetQuestTemplate(relation->second))
                addQuest(items, *quest);
    }

    for (auto const& [questId, quest] : sObjectMgr->GetQuestTemplates())
        if (uint16 const event = quest->GetEventIdForQuest())
            addQuest(out[event], *quest);

    // Stock a vendor carries only during an event.
    if (QueryResult result = WorldDatabase.Query("SELECT eventEntry, item FROM game_event_npc_vendor"))
        do
        {
            Field* fields = result->Fetch();
            if (int16 const event = fields[0].Get<int16>(); event > 0)
                out[static_cast<uint16>(event)].insert(fields[1].Get<uint32>());
        } while (result->NextRow());

    // Items marked with a holiday.
    GameEventMgr::GameEventDataMap const& events = sGameEventMgr->GetEventMap();
    for (auto const& [entry, proto] : *sObjectMgr->GetItemTemplateStore())
        if (proto.HolidayId)
            for (std::size_t id = 1; id < events.size(); ++id)
                if (static_cast<uint32>(events[id].HolidayId) == proto.HolidayId)
                    out[static_cast<uint16>(id)].insert(entry);

    // What those give when opened: a present, a gift box (twice, for a box in a box).
    for (auto& [event, items] : out)
        for (int pass = 0; pass < 2; ++pass)
        {
            std::vector<uint32> const now(items.begin(), items.end());
            for (uint32 const item : now)
                addLoot(items, LOOT_KIND_ITEM, item, 0);
        }

    return out;
}

bool InHoliday(std::vector<uint16> const& events, uint32 itemId)
{
    static std::unordered_map<uint16, std::unordered_set<uint32>> const items = BuildHolidayItems();
    for (uint16 const event : events)
        if (auto const found = items.find(event); found != items.end() && found->second.count(itemId))
            return true;

    return false;
}

// Every reference loot table that yields the item, directly or through other references.
std::vector<uint32> ReferencesContaining(SourceIndex const& index, uint32 itemId)
{
    std::vector<uint32> out;
    auto const add = [&out](LootRows const& rows, uint32 key)
    {
        auto const found = rows.find(key);
        if (found == rows.end())
            return;

        for (LootRow const& row : found->second)
            if (std::find(out.begin(), out.end(), row.Entry) == out.end())
                out.push_back(row.Entry);
    };

    add(index.ByItem[LOOT_KIND_REFERENCE], itemId);
    for (std::size_t i = 0; i < out.size(); ++i)
    {
        uint32 const reference = out[i];
        add(index.ByReference[LOOT_KIND_REFERENCE], reference);
    }

    return out;
}

// The chance of one row of a loot table, in percent. The data leaves a row at 0 when it is one of a
// group that share what the rows with a chance leave over: one item of a group is picked.
float RowChance(std::vector<LootContent> const& rows, LootContent const& row)
{
    if (row.Chance > 0.0f || !row.Group)
        return row.Chance;

    float stated = 0.0f;
    uint32 open = 0;
    for (LootContent const& other : rows)
        if (other.Group == row.Group)
        {
            stated += other.Chance;
            open += other.Chance <= 0.0f;
        }

    return open ? std::max(0.0f, 100.0f - stated) / open : 0.0f;
}

// A row that points at a shared table rolls that table MaxCount times: the chance that at least one
// of the rolls gives a thing that has `inner` percent in one roll.
float RolledChance(LootContent const& row, float chance, float inner)
{
    float const once = chance * inner / 100.0f;
    return row.Max <= 1 ? once
        : chance * (1.0f - std::pow(1.0f - std::min(inner, 100.0f) / 100.0f, static_cast<float>(row.Max)));
}

// What one roll of a loot table yields: item -> chance in percent, shared tables followed through.
// A reference table's yield is kept: many creatures point at the same few.
std::map<uint32, float> const& ReferenceYield(SourceIndex const& index, uint32 reference, uint32 depth = 0);

std::map<uint32, float> LootYield(SourceIndex const& index, LootKind kind, uint32 lootId, uint32 depth = 0)
{
    std::map<uint32, float> yield;
    auto const found = index.Contents[kind].find(lootId);
    if (found == index.Contents[kind].end() || depth > 4)
        return yield;

    for (LootContent const& row : found->second)
    {
        float const chance = RowChance(found->second, row);
        if (!row.Reference)
            yield[row.Item] += chance;
        else
            for (auto const& [item, inner] : ReferenceYield(index, row.Reference, depth + 1))
                yield[item] += RolledChance(row, chance, inner);
    }

    return yield;
}

std::map<uint32, float> const& ReferenceYield(SourceIndex const& index, uint32 reference, uint32 depth)
{
    static std::unordered_map<uint32, std::map<uint32, float>> known;
    if (auto const found = known.find(reference); found != known.end())
        return found->second;

    std::map<uint32, float> yield = LootYield(index, LOOT_KIND_REFERENCE, reference, depth);
    return known.emplace(reference, std::move(yield)).first->second;
}

// The chance that one roll of this loot gives the item, whatever way it gets there.
float ItemChance(SourceIndex const& index, LootKind kind, uint32 lootId, uint32 itemId)
{
    auto const found = index.Contents[kind].find(lootId);
    if (found == index.Contents[kind].end())
        return 0.0f;

    float total = 0.0f;
    for (LootContent const& row : found->second)
    {
        if (!row.Reference && row.Item != itemId)
            continue;

        float const chance = RowChance(found->second, row);
        if (!row.Reference)
            total += chance;
        else if (auto const& inner = ReferenceYield(index, row.Reference); inner.count(itemId))
            total += RolledChance(row, chance, inner.at(itemId));
    }

    return std::min(total, 100.0f);
}

struct Drop
{
    float Chance = 0.0f;
    bool  Quest = false;
    bool  Shared = false; // reached through a reference table; Chance is then the chance to roll that table
    float Real = 0.0f;    // the item's own chance, worked out through groups and shared tables; 0: not known
    std::string Gate;     // what the server asks before it falls ("only for the Horde"); empty: nothing
    bool  Unmet = false;  // the asking character does not pass that

    // Best first: what the character can get before what it cannot, direct drops before shared
    // tables, then by chance.
    bool operator<(Drop const& other) const
    {
        return Unmet != other.Unmet ? !Unmet : Shared != other.Shared ? !Shared : (Real > 0.0f ? Real : Chance) > (other.Real > 0.0f ? other.Real : other.Chance);
    }
};

// What the conditions table calls each loot table.
uint32 LootGateKind(LootKind kind)
{
    switch (kind)
    {
        case LOOT_KIND_CREATURE:    return CONDITION_SOURCE_TYPE_CREATURE_LOOT_TEMPLATE;
        case LOOT_KIND_SKINNING:    return CONDITION_SOURCE_TYPE_SKINNING_LOOT_TEMPLATE;
        case LOOT_KIND_PICKPOCKET:  return CONDITION_SOURCE_TYPE_PICKPOCKETING_LOOT_TEMPLATE;
        case LOOT_KIND_GAMEOBJECT:  return CONDITION_SOURCE_TYPE_GAMEOBJECT_LOOT_TEMPLATE;
        case LOOT_KIND_ITEM:        return CONDITION_SOURCE_TYPE_ITEM_LOOT_TEMPLATE;
        case LOOT_KIND_FISHING:     return CONDITION_SOURCE_TYPE_FISHING_LOOT_TEMPLATE;
        case LOOT_KIND_DISENCHANT:  return CONDITION_SOURCE_TYPE_DISENCHANT_LOOT_TEMPLATE;
        case LOOT_KIND_PROSPECTING: return CONDITION_SOURCE_TYPE_PROSPECTING_LOOT_TEMPLATE;
        case LOOT_KIND_MILLING:     return CONDITION_SOURCE_TYPE_MILLING_LOOT_TEMPLATE;
        default:                    return CONDITION_SOURCE_TYPE_REFERENCE_LOOT_TEMPLATE;
    }
}

// Loot id (of the given table) -> how that loot yields the item.
std::map<uint32, Drop> CollectDrops(SourceIndex const& index, LootKind kind, uint32 itemId,
    std::vector<uint32> const& references)
{
    std::map<uint32, Drop> drops;
    if (auto const found = index.ByItem[kind].find(itemId); found != index.ByItem[kind].end())
        for (LootRow const& row : found->second)
        {
            Gate const gate = GateOf(LootGateKind(kind), row.Entry, static_cast<int32>(itemId));
            drops.emplace(row.Entry, Drop{ row.Chance, row.Quest, false,
                row.Chance > 0.0f ? 0.0f : ItemChance(index, kind, row.Entry, itemId), gate.Text, gate.Unmet });
        }

    for (uint32 const reference : references)
        if (auto const found = index.ByReference[kind].find(reference); found != index.ByReference[kind].end())
            for (LootRow const& row : found->second)
            {
                // The row that points at the shared table can be gated, and so can the item's row in it.
                Gate const gate = BothGates(GateOf(LootGateKind(kind), row.Entry, static_cast<int32>(reference)),
                    GateOf(CONDITION_SOURCE_TYPE_REFERENCE_LOOT_TEMPLATE, reference, static_cast<int32>(itemId)));
                drops.emplace(row.Entry, Drop{ row.Chance, row.Quest, true, ItemChance(index, kind, row.Entry, itemId),
                    gate.Text, gate.Unmet });
            }

    return drops;
}

std::string ChanceText(Drop const& drop)
{
    // The item's own chance when it could be worked out. The words "shared loot table" and "loot group"
    // stay: they say why the number is small, and the checks of test runs look for them.
    std::string out = drop.Real > 0.0f
        ? Acore::StringFormat(drop.Shared ? "about {:.3g}% chance (its share of a shared loot table)"
                                          : "about {:.3g}% chance (equal share of a loot group)", drop.Real)
        : drop.Shared
        ? (drop.Chance >= 0.05f
              ? Acore::StringFormat("one of several items in a shared loot table that is rolled {:.3g}% of the time, "
                                    "so its own chance is a small part of that", drop.Chance)
              : std::string("one of many items in a shared loot table that is rarely rolled: a very small chance"))
        : drop.Chance > 0.0f ? Acore::StringFormat("{:.3g}% chance", drop.Chance)
        : std::string("equal share of a loot group");
    if (drop.Quest)
        out += ", only while on the quest that needs it";

    if (!drop.Gate.empty())
        out += ", " + drop.Gate + (drop.Unmet ? " (the character does not meet this)" : "");

    return out;
}

std::string MoreLine(std::size_t total)
{
    return total > MaxSourcesListed ? Acore::StringFormat("- ({} more not listed)\n", total - MaxSourcesListed)
                                    : std::string();
}

std::string CreatureSources(SourceIndex const& index, LootKind kind, char const* title, uint32 itemId,
    std::vector<uint32> const& references)
{
    std::vector<std::pair<Drop, CreatureTemplate const*>> sources;
    uint32 lowest = 255;
    uint32 highest = 0;
    for (auto const& [lootId, drop] : CollectDrops(index, kind, itemId, references))
    {
        auto const owners = index.Owners[kind].find(lootId);
        if (owners == index.Owners[kind].end())
            continue;

        for (uint32 const entry : owners->second)
            if (CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry))
            {
                sources.emplace_back(drop, creature);
                lowest = std::min<uint32>(lowest, creature->minlevel);
                highest = std::max<uint32>(highest, creature->maxlevel);
            }
    }

    if (sources.empty())
        return {};

    std::sort(sources.begin(), sources.end(), [](auto const& left, auto const& right)
    {
        return left.first < right.first || (!(right.first < left.first) && left.second->Entry < right.second->Entry);
    });

    bool const worldDrop = sources.size() > WorldDropCreatures;
    // Of the many creatures of a world drop, the ones worth naming can be found and fought: they
    // have a place in the world and are not the character's own guards.
    if (worldDrop)
        std::stable_partition(sources.begin(), sources.end(), [](auto const& source)
        {
            FactionTemplateEntry const* faction = sFactionTemplateStore.LookupEntry(source.second->faction);
            FactionTemplateEntry const* own = ActivePlayer ? ActivePlayer->GetFactionTemplateEntry() : nullptr;
            return HasSpawn(source.second->Entry) && !(faction && own && faction->IsFriendlyTo(*own))
                && source.second->rank == CREATURE_ELITE_NORMAL
                && (!ActivePlayer || source.second->maxlevel <= ActivePlayer->GetLevel() + 3);
        });

    std::size_t const listed = std::min(sources.size(), worldDrop ? WorldDropExamples : MaxSourcesListed);
    std::string out = Acore::StringFormat("{} ({} creatures):\n", title, sources.size());
    if (worldDrop)
        out += Acore::StringFormat("- This is a world drop: {} different creatures of level {}-{} can yield it, so "
                                   "no single one is worth farming. The {} best, those the character can find and fight at its level "
                                   "first:\n", sources.size(), lowest, highest,
                                   listed);

    for (std::size_t i = 0; i < listed; ++i)
    {
        CreatureTemplate const& creature = *sources[i].second;
        std::string const& location = NpcLocation(creature.Entry);
        RowPlace const place = CreaturePlace(creature.Entry);
        Drop const& drop = sources[i].first;
        out += Acore::StringFormat("- npc:{} {}, level {}, {} - {}{}\n", creature.Entry, creature.Name,
            LevelText(creature), location.empty() ? "no fixed spawn" : location, ChanceText(drop),
            // The source as a sentence that names the item too: "[Dark Warder's Pauldrons] is dropped by [Warder
            // Stilgiss] (level 54 rare elite) in <Blackrock Depths>, 25%." A row of the creature alone did not say
            // what it was a source of.
            SourceRow(Acore::StringFormat("[[item:{}]] is {} [[npc:{}]] {}({}){}{}.", itemId, ToLower(std::string(title)),
                creature.Entry, place.Way, Dim("level " + LevelText(creature)), InPlace(place.Where),
                AndPart(drop.Shared ? Dim("low chance, shared roll")
                    : drop.Chance > 0.0f ? Dim(Acore::StringFormat("{:.3g}%", drop.Chance)) : std::string()))));
    }

    if (!worldDrop)
        out += MoreLine(sources.size());

    return out;
}

// For sources that are not creatures: `describe` names the owner of a loot id.
template <typename Describe>
std::string OtherSources(SourceIndex const& index, LootKind kind, char const* title, uint32 itemId,
    std::vector<uint32> const& references, Describe&& describe)
{
    // Many chests share a name; keep the best drop per name.
    std::map<std::string, Drop> byName;
    for (auto const& [lootId, drop] : CollectDrops(index, kind, itemId, references))
        for (std::string& name : describe(lootId))
        {
            auto const [position, inserted] = byName.emplace(std::move(name), drop);
            if (!inserted && drop < position->second)
                position->second = drop;
        }

    if (byName.empty())
        return {};

    std::vector<std::pair<Drop, std::string>> sources;
    for (auto const& [name, drop] : byName)
        sources.emplace_back(drop, name);

    std::stable_sort(sources.begin(), sources.end(),
        [](auto const& left, auto const& right) { return left.first < right.first; });

    std::string out = Acore::StringFormat("{}:\n", title);
    for (std::size_t i = 0; i < std::min(sources.size(), MaxSourcesListed); ++i)
        out += Acore::StringFormat("- {} - {}\n", sources[i].second, ChanceText(sources[i].first));

    return out + MoreLine(sources.size());
}

// Which vendors sell an item, and which quests hand it out: looked up for every row of an item
// list, so both are indexed once instead of scanning every creature and quest each time.
std::unordered_map<uint32, std::vector<uint32>> const& VendorsByItem()
{
    static std::unordered_map<uint32, std::vector<uint32>> const index = []
    {
        std::unordered_map<uint32, std::vector<uint32>> out;
        for (auto const& [entry, creature] : *sObjectMgr->GetCreatureTemplates())
            if (VendorItemData const* stock = HiddenFromPlayers(entry) ? nullptr : sObjectMgr->GetNpcVendorItemList(entry))
                for (VendorItem const* item : stock->m_items)
                    out[item->item].push_back(entry);

        for (auto& [item, vendors] : out)
        {
            std::sort(vendors.begin(), vendors.end());
            vendors.erase(std::unique(vendors.begin(), vendors.end()), vendors.end());
        }

        return out;
    }();
    return index;
}

bool SpawnedAnywhere(uint32 entry);
bool ObjectGivesQuest(uint32 questId);

std::unordered_map<uint32, std::vector<uint32>> const& QuestsByItem()
{
    static std::unordered_map<uint32, std::vector<uint32>> const index = []
    {
        std::unordered_map<uint32, std::vector<uint32>> out;
        auto const add = [&out](uint32 item, uint32 quest)
        {
            if (item && (out[item].empty() || out[item].back() != quest))
                out[item].push_back(quest);
        };

        std::vector<uint32> ids;
        std::unordered_set<uint32> fromQuests; // items some quest hands out
        for (auto const& [questId, quest] : sObjectMgr->GetQuestTemplates())
        {
            ids.push_back(questId);
            fromQuests.insert(quest->GetSrcItemId());
            for (uint32 const item : quest->RewardItemId)
                fromQuests.insert(item);

            for (uint32 const item : quest->RewardChoiceItemId)
                fromQuests.insert(item);
        }

        // Whether an item a quest asks for can be got at all: sold, made, dropped by something that
        // still stands somewhere, found in an object or a container, or handed out by a quest. The old
        // Naxxramas quests (Frostfire Robe, Glacial Vest) ask for drops of creatures no longer spawned,
        // and their rewards were offered as obtainable.
        SourceIndex const& index = Sources();
        auto const obtainable = [&](uint32 item)
        {
            if (!item || fromQuests.count(item) || VendorsByItem().count(item) || index.CraftedBy.count(item))
                return true;

            std::vector<uint32> const references = ReferencesContaining(index, item);
            for (LootKind const kind : { LOOT_KIND_GAMEOBJECT, LOOT_KIND_ITEM, LOOT_KIND_FISHING, LOOT_KIND_SKINNING,
                                         LOOT_KIND_PICKPOCKET, LOOT_KIND_DISENCHANT, LOOT_KIND_PROSPECTING,
                                         LOOT_KIND_MILLING })
                if (!CollectDrops(index, kind, item, references).empty())
                    return true;

            // Not obtainable only when it is known to drop from creatures and none of them is in the world:
            // neither spawned nor summoned by a script. An item with no source in the data at all (handed
            // over in a script or a gossip) is not called unobtainable.
            bool drops = false;
            for (auto const& [lootId, drop] : CollectDrops(index, LOOT_KIND_CREATURE, item, references))
                if (auto const owners = index.Owners[LOOT_KIND_CREATURE].find(lootId);
                    owners != index.Owners[LOOT_KIND_CREATURE].end())
                {
                    drops = true;
                    if (std::any_of(owners->second.begin(), owners->second.end(),
                            [](uint32 entry) { return SpawnedAnywhere(entry) || !Summoners(entry).empty(); }))
                        return true;
                }

            return !drops;
        };

        std::unordered_set<uint32> creatureGiven;
        for (auto const& [creature, quest] : *sObjectMgr->GetCreatureQuestRelationMap())
            creatureGiven.insert(quest);

        std::sort(ids.begin(), ids.end());
        for (uint32 const questId : ids)
        {
            Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
            // A quest the server has switched off (the old Naxxramas armor quests: Frostfire Robe) gives
            // nothing: the disables table says so, whatever its items drop from.
            if (DisableMgr::IsDisabledFor(DISABLE_TYPE_QUEST, questId, nullptr))
                continue;

            // Nothing gives it, neither a creature nor an object nor an item: a leftover of the game's
            // makers ("DESTROY THIS QUEST!"), whose reward nobody can get.
            if (!creatureGiven.count(questId) && !ObjectGivesQuest(questId) && !QuestStartItem(questId))
                continue;

            bool doable = true;
            for (uint32 const item : quest->RequiredItemId)
                if (item && item != quest->GetSrcItemId() && !obtainable(item))
                    doable = false;

            if (!doable)
                continue;

            // An item that starts a quest is "handed out" by quests in the data too (the Arena Master
            // trinket, given on accepting both Arena Master quests): it is found elsewhere, not from them.
            ItemTemplate const* srcItem = sObjectMgr->GetItemTemplate(quest->GetSrcItemId());
            if (!srcItem || !srcItem->StartQuest)
                add(quest->GetSrcItemId(), questId);
            for (uint32 i = 0; i < QUEST_REWARD_CHOICES_COUNT; ++i)
                add(quest->RewardChoiceItemId[i], questId);

            for (uint32 i = 0; i < QUEST_REWARDS_COUNT; ++i)
                add(quest->RewardItemId[i], questId);
        }

        return out;
    }();
    return index;
}

std::string VendorSources(ItemTemplate const& proto)
{
    std::string out;
    std::size_t total = 0;
    auto const vendors = VendorsByItem().find(proto.ItemId);
    if (vendors == VendorsByItem().end())
        return {};

    // Nearest first, so the vendors within reach are the ones listed.
    struct Seller
    {
        float             Distance;
        uint32            Entry;
        VendorItem const* Item;
        NpcBar            Bar = {};        // why the vendor will not trade with the character, if so
        Gate              Asked = {};      // what the vendor asks before it sells this item
    };

    std::vector<Seller> sellers;
    for (uint32 const entry : vendors->second)
    {
        VendorItemData const* stock = sObjectMgr->GetNpcVendorItemList(entry);
        if (!sObjectMgr->GetCreatureTemplate(entry) || !stock)
            continue;

        auto const sold = std::find_if(stock->m_items.begin(), stock->m_items.end(),
            [&proto](VendorItem const* item) { return item->item == proto.ItemId; });
        if (sold == stock->m_items.end())
            continue;

        sellers.push_back({ CreaturePlace(entry).Distance, entry, *sold,
                            NpcBarOf(entry, ActivePlayer),
                            VendorGate(entry, proto.ItemId) });
    }

    // Those that trade with the character first, then those that want a standing with their faction,
    // then the other side's; within each the ones that sell it to this character, then nearest first.
    std::stable_sort(sellers.begin(), sellers.end(), [](Seller const& left, Seller const& right)
    {
        return left.Bar.Order() != right.Bar.Order() ? left.Bar.Order() < right.Bar.Order()
            : left.Asked.Unmet != right.Asked.Unmet ? !left.Asked.Unmet : left.Distance < right.Distance;
    });
    total = sellers.size();
    for (std::size_t i = 0; i < std::min(sellers.size(), MaxSourcesListed); ++i)
    {
        uint32 const entry = sellers[i].Entry;
        CreatureTemplate const& creature = *sObjectMgr->GetCreatureTemplate(entry);
        VendorItem const* const sold = sellers[i].Item;
        std::string const& location = NpcLocation(entry);
        RowPlace const place = CreaturePlace(entry);
        out += Acore::StringFormat("- npc:{} {}{}, {}{} - {}{}{}\n", entry, creature.Name,
            creature.SubName.empty() ? "" : " <" + creature.SubName + ">",
            location.empty() ? "no fixed spawn" : location,
            place.Distance < 1.0e8f ? Acore::StringFormat(", {:.0f} yards away", place.Distance) : std::string(),
            sold->ExtendedCost ? "costs " + CurrencyText(sold->ExtendedCost) + ", not just gold"
                               : Money(proto.BuyPrice),
            std::string(sold->maxcount ? ", limited stock" : "")
                + BarNote(sellers[i].Bar) + GateNote(sellers[i].Asked),
            // As the vendor sentence, which names the item: "[Rarc]  39c  in The Den" did not say what he sells.
            SourceRow(SellerRow(place.Way, entry, place.Where, proto, {}, sellers[i].Bar.RowPart)));
    }

    return total ? Acore::StringFormat("Sold by ({} vendors{}):\n", total, ActivePlayer ? ", nearest first" : "") + out
                       + MoreLine(total)
                 : std::string();
}

// With a player, each quest also says where the character stands on it, so "has the quest" is not
// mistaken for "has the item", and a reward of a finished quest is not offered again.
// An item that comes only from quests of other classes or races: a warlock's Plagueheart Robe carries
// no class limit itself, but only a warlock can get it.
bool OnlyFromOthersQuests(Player* player, ItemTemplate const& proto)
{
    auto const quests = QuestsByItem().find(proto.ItemId);
    if (quests == QuestsByItem().end() || quests->second.empty())
        return false;

    for (uint32 const questId : quests->second)
    {
        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (quest && player->SatisfyQuestClass(quest, false) && player->SatisfyQuestRace(quest, false))
            return false;
    }

    SourceIndex const& index = Sources();
    if (VendorsByItem().count(proto.ItemId) || index.CraftedBy.count(proto.ItemId))
        return false;

    std::vector<uint32> const references = ReferencesContaining(index, proto.ItemId);
    for (LootKind const kind : { LOOT_KIND_CREATURE, LOOT_KIND_GAMEOBJECT })
        for (auto const& [lootId, drop] : CollectDrops(index, kind, proto.ItemId, references))
            if (index.Owners[kind].count(lootId))
                return false;

    return true;
}

// Whether anything sells, rewards, makes or drops the item.
bool HasAnySource(uint32 itemId)
{
    SourceIndex const& index = Sources();
    if (VendorsByItem().count(itemId) || QuestsByItem().count(itemId) || index.CraftedBy.count(itemId))
        return true;

    std::vector<uint32> const references = ReferencesContaining(index, itemId);
    for (LootKind const kind : { LOOT_KIND_CREATURE, LOOT_KIND_GAMEOBJECT })
        for (auto const& [lootId, drop] : CollectDrops(index, kind, itemId, references))
            if (index.Owners[kind].count(lootId))
                return true;

    return false;
}

// What stands between the character and an item it could otherwise get: it is only made by a
// profession the character has not learned, or it only falls as a world drop nobody can farm.
// The sentence for the model and the row part; both empty when a vendor, a quest or a creature of
// its own gives it.
uint32 RecipeSkill(SkillLineAbilityEntry const& ability);

// A chance as the player reads it: "0.02%", "0.50%", "12%"; "under 0.01%" when smaller than that.
std::string ChanceText(float percent)
{
    if (percent < 0.005f)
        return "under 0.01%";

    return percent < 1.0f ? Acore::StringFormat("{:.2f}%", percent) : Acore::StringFormat("{:.0f}%", percent);
}

// Whether a creature stands anywhere, dungeons and raids included: CreatureSpawns() holds the open
// world only, and called the bosses of Razorfen Kraul "nowhere in the world".
bool SpawnedAnywhere(uint32 entry)
{
    static std::unordered_set<uint32> const spawned = []
    {
        std::unordered_set<uint32> out;
        for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
        {
            out.insert(data.id);
            // A heroic or 25-player version ("The Lich King (3)") is the same spawn in that mode: it has
            // no spawn of its own, and the drops of ICC's bosses read as "no creature in the world".
            if (CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(data.id))
                for (uint32 const version : creature->DifficultyEntry)
                    if (version)
                        out.insert(version);
        }

        return out;
    }();
    return spawned.count(entry) > 0;
}

std::pair<std::string, std::string> UpgradeCaveat(Player* player, ItemTemplate const& proto)
{
    if (auto const vendors = VendorsByItem().find(proto.ItemId); vendors != VendorsByItem().end())
    {
        // Sold, but only for honor, emblems or tokens (an heirloom in Dalaran): not something a
        // levelling character just buys.
        bool const anyForGold = std::any_of(vendors->second.begin(), vendors->second.end(),
            [&proto](uint32 vendor) { return !SpecialCurrency(vendor, proto.ItemId); });
        std::string const currency = CurrencyText(SpecialCost(*vendors->second.begin(), proto.ItemId));
        return anyForGold ? std::pair<std::string, std::string>{}
            : std::pair<std::string, std::string>{ "it is sold only for " + currency + ", not for gold",
                  Warn("costs " + currency) };
    }

    if (auto const quests = QuestsByItem().find(proto.ItemId); quests != QuestsByItem().end())
        for (uint32 const questId : quests->second)
            if (Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
                quest && player->SatisfyQuestClass(quest, false) && player->SatisfyQuestRace(quest, false)
                && !player->GetQuestRewardStatus(questId))
                return {};

    SourceIndex const& index = Sources();
    std::size_t droppers = 0;
    std::size_t spawned = 0;  // droppers that stand somewhere in the world
    uint32 anyDropper = 0;    // one of them, to name
    float best = 0.0f;        // the best chance per kill or opening, in percent, of a source within reach
    bool fromObject = false;  // that best chance is an object's
    std::vector<uint32> const references = ReferencesContaining(index, proto.ItemId);
    for (auto const& [lootId, drop] : CollectDrops(index, LOOT_KIND_CREATURE, proto.ItemId, references))
        if (auto const owners = index.Owners[LOOT_KIND_CREATURE].find(lootId); owners != index.Owners[LOOT_KIND_CREATURE].end())
        {
            droppers += owners->second.size();
            spawned += std::count_if(owners->second.begin(), owners->second.end(), SpawnedAnywhere);
            if (!anyDropper && !owners->second.empty())
                anyDropper = owners->second.front();
            // Only a creature the character could fight counts for the chance: the Green Winter Hat is a
            // sure drop of a level 81 boss, which says nothing to a level 6.
            if (std::any_of(owners->second.begin(), owners->second.end(), [player](uint32 entry)
                {
                    CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
                    return creature && creature->minlevel <= player->GetLevel() + 5;
                }))
                best = std::max(best, drop.Real > 0.0f ? drop.Real : drop.Chance);
        }

    // Objects (chests, footlockers) count as a drop too, rare ones marked as such.
    std::size_t objects = 0;
    for (auto const& [lootId, drop] : CollectDrops(index, LOOT_KIND_GAMEOBJECT, proto.ItemId, references))
        if (index.Owners[LOOT_KIND_GAMEOBJECT].count(lootId))
        {
            ++objects;
            if (float const chance = drop.Real > 0.0f ? drop.Real : drop.Chance; chance > best)
            {
                best = chance;
                fromObject = true;
            }
        }

    if (!droppers && objects && best < 1.0f)
        return { "a rare find: at best " + ChanceText(best) + " from an object",
                 Warn("rare find, " + ChanceText(best)) };

    // Made by the character's own profession, but not at its skill yet: Philosopher's Stone for an
    // alchemist at 200 needs 225.
    std::string needed;
    std::string tooLow;
    auto const [begin, end] = index.CraftedBy.equal_range(proto.ItemId);
    for (auto spell = begin; spell != end; ++spell)
    {
        SkillLineAbilityMapBounds const abilities = sSpellMgr->GetSkillLineAbilityMapBounds(spell->second);
        for (auto ability = abilities.first; ability != abilities.second; ++ability)
        {
            SkillLineEntry const* skill = sSkillLineStore.LookupEntry(ability->second->SkillLine);
            std::string const skillName = skill && skill->name[LOCALE_enUS] ? skill->name[LOCALE_enUS] : "its profession";
            if (player->HasSkill(ability->second->SkillLine))
            {
                uint32 const rank = RecipeSkill(*ability->second);
                uint16 const value = player->GetSkillValue(ability->second->SkillLine);
                if (player->HasSpell(spell->second) || value >= rank)
                    return {};

                if (tooLow.empty())
                    tooLow = Acore::StringFormat("{} {} (the character has {})", skillName, rank, value);

                continue;
            }

            if (needed.empty())
                needed = skillName;
        }
    }

    // A drop of one kill in twenty or better is something to go for. Below that it is a poor bet and
    // gets the "rare drop" remark: a 3% helm from enemies four levels up made the head slot "clearly
    // behind something easy to get".
    if (droppers && droppers <= WorldDropCreatures && spawned && best >= 5.0f)
        return {};

    if (!tooLow.empty())
        return { "it is made with " + tooLow + ": the character cannot make it yet",
                 Warn("needs " + tooLow.substr(0, tooLow.find(" (the"))) };

    if (!needed.empty())
        return { Acore::StringFormat("it is made with {}, which the character has not learned: it has to be bought "
                                     "or made by someone else", needed),
                 Warn("made with " + needed) };

    // A drop, but a poor bet: from nothing that stands in the world, or one kill in a hundred or worse.
    // No dropper has a place of its own. That is not "no source": a boss a fight or an event brings out
    // has none either (Shadowpriest Sezz'ziz in Zul'Farrak, whose Bad Mojo Mask was "no source in the
    // world"), and the data does not tell the two apart. Said as what is known, with the creature's name.
    if (droppers && droppers <= WorldDropCreatures && !spawned)
    {
        CreatureTemplate const* dropper = sObjectMgr->GetCreatureTemplate(anyDropper);
        std::string const name = dropper ? CleanName(dropper->Name, 50) : std::string("its creature");
        return { Acore::StringFormat("it drops from {}, which has no fixed place in the world: it only appears during "
                                     "a fight or an event (a summoned boss), if at all", name),
                 Warn("summoned boss: " + name) };
    }

    if (droppers && best <= 0.0f)
        return { "only creatures far above the character's level drop it", Warn("drops far above your level") };

    if (droppers && droppers <= WorldDropCreatures)
        return { "a rare drop: at best " + ChanceText(best) + (fromObject ? " from an object" : " per kill"),
                 Warn("rare drop, " + ChanceText(best)) };

    if (droppers > WorldDropCreatures)
        return { "it only falls as a world drop from hundreds of creatures: there is no place to farm it",
                 Warn("world drop only") };

    return {};
}

// Whether some NPC that gives the quest will deal with the character: Bashal'Aran (an Alliance quest open
// to every race in the data) was offered as an upgrade to a Horde character. A quest no NPC gives (an
// object, an item) passes.
uint32 QuestStartItem(uint32 questId)
{
    static std::unordered_map<uint32, uint32> const starts = []
    {
        std::unordered_map<uint32, uint32> out;
        for (auto const& [entry, item] : *sObjectMgr->GetItemTemplateStore())
            if (item.StartQuest)
                out.emplace(item.StartQuest, entry);

        // Only quests nobody gives: one with a giver as well can be taken from the giver.
        for (auto const& [giver, quest] : *sObjectMgr->GetCreatureQuestRelationMap())
            out.erase(quest);

        for (auto const& [giver, quest] : *sObjectMgr->GetGOQuestRelationMap())
            out.erase(quest);

        return out;
    }();
    auto const found = starts.find(questId);
    return found == starts.end() ? 0 : found->second;
}

bool LacksStartItem(Player* player, uint32 questId)
{
    uint32 const item = QuestStartItem(questId);
    return item && player && !player->HasItemCount(item, 1, true);
}

bool ObjectGivesQuest(uint32 questId)
{
    static std::unordered_set<uint32> const given = []
    {
        std::unordered_set<uint32> out;
        for (auto const& [object, quest] : *sObjectMgr->GetGOQuestRelationMap())
            out.insert(quest);

        return out;
    }();
    return given.count(questId) != 0;
}

bool QuestGiverServes(Player* player, uint32 questId)
{
    if (LacksStartItem(player, questId))
        return false;

    static std::unordered_map<uint32, std::vector<uint32>> const givers = []
    {
        std::unordered_map<uint32, std::vector<uint32>> out;
        for (auto const& [creature, quest] : *sObjectMgr->GetCreatureQuestRelationMap())
            out[quest].push_back(creature);

        return out;
    }();

    // Given by no creature: an object or an item has to give it. A quest nothing gives is a leftover of
    // the game's makers ("DESTROY THIS QUEST!" was offered as one to pick up now).
    auto const found = givers.find(questId);
    if (found == givers.end())
        return QuestStartItem(questId) || ObjectGivesQuest(questId);

    // ... and stands somewhere now: the Darkmoon Faire's people are away between fairs, and the Mages
    // Deck reward was "can be picked up now". Every spawn of a giver, dungeons included, with the event
    // it belongs to.
    static std::unordered_map<uint32, std::vector<uint32>> const spawnsOf = []
    {
        std::unordered_map<uint32, std::vector<uint32>> out;
        for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
            out[data.id].push_back(spawnId);

        return out;
    }();

    return std::any_of(found->second.begin(), found->second.end(), [player](uint32 entry)
    {
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
        auto const spawns = spawnsOf.find(entry);
        // A giver with no spawn at all is summoned or scripted: not judged here.
        bool const present = spawns == spawnsOf.end()
            || std::any_of(spawns->second.begin(), spawns->second.end(), CreatureSpawnPresent);
        return creature && present && !NpcBarOf(creature->Entry, player).OtherSide;
    });
}

bool ObtainableNow(Player* player, ItemTemplate const& proto)
{
    // Sold by a vendor that stands in the world now: a holiday stall out of season does not count.
    if (auto const vendors = VendorsByItem().find(proto.ItemId); vendors != VendorsByItem().end())
        // ... and that deals with the character: Throat Piercers sold only in Tranquillien was "easy to
        // get" for an Alliance character.
        if (std::any_of(vendors->second.begin(), vendors->second.end(), [&proto, player](uint32 vendor)
            {
                return HasSpawn(vendor) && !VendorGate(vendor, proto.ItemId).Unmet
                    && !NpcBarOf(vendor, player).OtherSide;
            }))
            return true;

    // Made by a profession: a spell that belongs to no profession (a developers' "Summon Smithing
    // Hammer") makes nothing a player can get.
    SourceIndex const& index = Sources();
    {
        auto const [begin, end] = index.CraftedBy.equal_range(proto.ItemId);
        for (auto spell = begin; spell != end; ++spell)
        {
            SkillLineAbilityMapBounds const abilities = sSpellMgr->GetSkillLineAbilityMapBounds(spell->second);
            if (abilities.first != abilities.second)
                return true;
        }
    }

    // Dropped: by something the character could fight now. A boss thirty levels above it is not a
    // source for a level 6.
    std::vector<uint32> const references = ReferencesContaining(index, proto.ItemId);
    // Found in an object, however rarely: UpgradeCaveat marks a rare one (Trelane's Footlocker, 0.02%).
    for (auto const& [lootId, drop] : CollectDrops(index, LOOT_KIND_GAMEOBJECT, proto.ItemId, references))
        if (index.Owners[LOOT_KIND_GAMEOBJECT].count(lootId))
            return true;

    for (auto const& [lootId, drop] : CollectDrops(index, LOOT_KIND_CREATURE, proto.ItemId, references))
        if (auto const owners = index.Owners[LOOT_KIND_CREATURE].find(lootId); owners != index.Owners[LOOT_KIND_CREATURE].end())
            for (uint32 const entry : owners->second)
                if (CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
                    creature && creature->minlevel <= player->GetLevel() + 5)
                    return true;

    // A quest reward counts when the quest is for this class and race, its event runs, the
    // character is high enough for it and has not already had it.
    auto const quests = QuestsByItem().find(proto.ItemId);
    if (quests != QuestsByItem().end())
        for (uint32 const questId : quests->second)
        {
            Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
            if (quest && player->SatisfyQuestClass(quest, false) && player->SatisfyQuestRace(quest, false)
                && QuestEventRunning(*quest) && quest->GetMinLevel() <= player->GetLevel()
                && (quest->IsRepeatable() || !player->GetQuestRewardStatus(questId)) && QuestGiverServes(player, questId))
                return true;
        }

    return false;
}

std::string QuestSources(uint32 itemId, Player* player = nullptr)
{
    std::string out;
    std::vector<std::pair<int, std::string>> ranked;
    std::size_t total = 0;
    auto const quests = QuestsByItem().find(itemId);
    if (quests == QuestsByItem().end())
        return {};

    for (uint32 const questId : quests->second)
    {
        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!quest)
            continue;

        char const* how = quest->GetSrcItemId() == itemId ? "handed to you when you accept the quest" : nullptr;
        for (uint32 i = 0; i < QUEST_REWARD_CHOICES_COUNT; ++i)
            if (quest->RewardChoiceItemId[i] == itemId)
                how = "one of the rewards you choose from";

        for (uint32 i = 0; i < QUEST_REWARDS_COUNT; ++i)
            if (quest->RewardItemId[i] == itemId)
                how = "guaranteed reward";

        if (!how || ++total > MaxSourcesListed)
            continue;

        std::string status;
        if (player)
        {
            bool done = false;
            bool open = false;
            std::string const stage = StageStatus(player, *quest, done, open);
            status = "; the character's status: " + stage
                + (done && !quest->IsRepeatable() ? ", so this reward can no longer be had from it"
                   : InLog(StageOf(player, *quest)) ? "; the item is not owned until the quest is handed in"
                   : "");
        }

        QuestStage const at = player ? StageOf(player, *quest) : QuestStage::Other;

        std::string const verdict = !player ? std::string()
            : at == QuestStage::Done ? Dim("done") : InLog(at) ? Warn("in progress") : StagePart(at, *quest);
        // A quest the character can still do comes first, one it has done after that, and a quest of
        // another class or race last: it is named, with the reason, but it is no way to the item.
        int const rank = !player ? 0 : at == QuestStage::WrongClass ? 2 : at == QuestStage::Done ? 1 : 0;
        ranked.emplace_back(rank, Acore::StringFormat("- quest:{} {} (level {}, requires level {}) - {}{}{}\n", questId,
            quest->GetTitle(), QuestLevelText(player, *quest), quest->GetMinLevel(), how, status,
            SourceRow(Parts({ Acore::StringFormat("[[quest:{}]]", questId), Dim("quest reward"), verdict }))));
    }

    std::stable_sort(ranked.begin(), ranked.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
    for (auto const& [rank, line] : ranked)
        out += line;

    return total ? Acore::StringFormat("From quests ({}):\n", total) + out + MoreLine(total) : std::string();
}

std::string LearnedFrom(uint32 spellId);
uint32 RecipeSkill(SkillLineAbilityEntry const& ability);
struct TaughtBy;
TaughtBy const& SpellTeachers();
std::string RecipeOriginRow(uint32 spellId);

// What a recipe takes, as links for a row: "2 [Sungrass], 2 [Khadgar's Whisker], 1 [Crystal Vial]".
std::string ReagentLinks(SpellInfo const& info)
{
    std::string out;
    for (std::size_t i = 0; i < MAX_SPELL_REAGENTS; ++i)
        if (info.Reagent[i] > 0 && info.ReagentCount[i] && sObjectMgr->GetItemTemplate(info.Reagent[i]))
            out += Acore::StringFormat("{}{} [[item:{}]]", out.empty() ? "" : ", ", info.ReagentCount[i], info.Reagent[i]);

    return out;
}

std::string CraftSources(SourceIndex const& index, uint32 itemId)
{
    std::string out;
    auto const [begin, end] = index.CraftedBy.equal_range(itemId);
    for (auto spell = begin; spell != end; ++spell)
    {
        SpellInfo const* info = sSpellMgr->GetSpellInfo(spell->second);
        if (!info || !info->SpellName[LOCALE_enUS])
            continue;

        std::string skillName;
        uint32 skillNeeded = 0;
        SkillLineAbilityMapBounds const abilities = sSpellMgr->GetSkillLineAbilityMapBounds(spell->second);
        for (auto ability = abilities.first; ability != abilities.second && skillName.empty(); ++ability)
            if (SkillLineEntry const* skill = sSkillLineStore.LookupEntry(ability->second->SkillLine))
                if (skill->name[LOCALE_enUS])
                {
                    skillName = skill->name[LOCALE_enUS];
                    skillNeeded = RecipeSkill(*ability->second);
                }

        std::string reagents;
        for (std::size_t i = 0; i < MAX_SPELL_REAGENTS; ++i)
            if (info->Reagent[i] > 0 && info->ReagentCount[i])
                if (ItemTemplate const* reagent = sObjectMgr->GetItemTemplate(info->Reagent[i]))
                    reagents += Acore::StringFormat("{}{} item:{} {}", reagents.empty() ? "" : ", ",
                        info->ReagentCount[i], reagent->ItemId, reagent->Name1);

        std::string const learned = LearnedFrom(spell->second);
        // The recipe as an entry, every ingredient a link: as text only, "how do I make it" was answered with
        // ingredient names and nothing to hover over.
        std::string const links = ReagentLinks(*info);
        out += Acore::StringFormat("- spell \"{}\"{}{}{}{}\n", info->SpellName[LOCALE_enUS],
            skillName.empty() ? "" : " (" + skillName + ")", reagents.empty() ? "" : "; it takes " + reagents,
            learned.empty() ? std::string() : ". The recipe is " + learned,
            links.empty() ? std::string()
                : SourceRow(Acore::StringFormat("Made with {}{}: {}.", skillName.empty() ? std::string("a profession") : skillName,
                      skillNeeded ? Acore::StringFormat(" (skill {})", skillNeeded) : std::string(), links)));
        if (std::string const origin = SourceRowsWanted ? RecipeOriginRow(spell->second) : std::string(); !origin.empty())
            out += "  where that recipe is learned, as an entry of its own:" + SourceRow(origin) + "\n";
    }

    return out.empty() ? out : "Created by:\n" + out;
}

// For an item a quest asks for: where it is got, from the first entry of each kind of source.
std::string QuestItemWhere(uint32 itemId)
{
    ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemId);
    if (!proto)
        return "unknown item";

    SourceIndex const& index = Sources();
    std::vector<uint32> const references = ReferencesContaining(index, itemId);
    auto const objects = [&index](uint32 lootId)
    {
        std::vector<std::string> names;
        if (auto const owners = index.Owners[LOOT_KIND_GAMEOBJECT].find(lootId);
            owners != index.Owners[LOOT_KIND_GAMEOBJECT].end())
            for (uint32 const entry : owners->second)
                if (GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(entry))
                {
                    std::string const& location = ObjectLocation(entry);
                    names.push_back(Acore::StringFormat("object:{} {}{}", entry, object->name,
                        location.empty() ? std::string() : ", " + location));
                }

        return names;
    };

    std::string out;
    for (std::string const& section : { CreatureSources(index, LOOT_KIND_CREATURE, "dropped by", itemId, references),
             OtherSources(index, LOOT_KIND_GAMEOBJECT, "looted from", itemId, references, objects),
             VendorSources(*proto), CraftSources(index, itemId) })
    {
        std::size_t const titleEnd = section.find(":\n- ");
        if (titleEnd == std::string::npos)
            continue;

        std::size_t const entryStart = titleEnd + 4;
        std::string entry = section.substr(entryStart, section.find('\n', entryStart) - entryStart);
        if (entry.size() > MaxSourceHintBytes)
        {
            std::size_t const space = entry.rfind(' ', MaxSourceHintBytes);
            entry = entry.substr(0, space == std::string::npos ? MaxSourceHintBytes : space) + "...";
        }

        out += (out.empty() ? "" : "; ") + section.substr(0, titleEnd) + ": " + entry;
    }

    return out.empty() ? "no drop, object, vendor or recipe is listed: it is handed over or made during the quest "
                         "(look the item up with lookup_item)"
                       : out;
}

// Where an item comes from, in one phrase: the first entry of each kind of source that has one.
std::string SourceHint(ItemTemplate const& proto, Player* player)
{
    SourceIndex const& index = Sources();
    std::vector<uint32> const references = ReferencesContaining(index, proto.ItemId);
    std::string out;
    for (std::string const& section : { VendorSources(proto), QuestSources(proto.ItemId, player),
             CraftSources(index, proto.ItemId),
             CreatureSources(index, LOOT_KIND_CREATURE, "Dropped by", proto.ItemId, references) })
    {
        // A section is a title line ("Sold by (3 vendors):") followed by "- entry" lines.
        std::size_t const titleEnd = section.find(":\n- ");
        if (titleEnd == std::string::npos)
            continue;

        std::size_t const entryStart = titleEnd + 4;
        std::string entry = section.substr(entryStart, section.find('\n', entryStart) - entryStart);
        if (entry.size() > MaxSourceHintBytes)
        {
            std::size_t const space = entry.rfind(' ', MaxSourceHintBytes);
            entry = entry.substr(0, space == std::string::npos ? MaxSourceHintBytes : space) + "...";
        }

        out += (out.empty() ? "" : "; ") + section.substr(0, titleEnd) + ": " + entry;
    }

    return out.empty() ? "no vendor, quest, recipe or creature drop is listed (a chest, an event, or unobtainable)"
                       : out;
}

// The same in a few words for a row: "sold by npc:984", "quest:3463", "drops from npc:7267".
std::string Capitalized(std::string text)
{
    if (!text.empty())
        text[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(text[0])));

    return text;
}

// With `phrase` the same as words for a sentence row: "drops from [X]", "is sold by [X]", "is a world drop".
std::string ShortSource(ItemTemplate const& proto, Player* player, bool phrase)
{
    SourceIndex const& index = Sources();
    std::vector<uint32> const references = ReferencesContaining(index, proto.ItemId);
    std::pair<char const*, std::string> const sections[] =
    {
        // A word in front of every link: a bare NPC or quest after an item was read as anything from its
        // seller to its target.
        { "sold by", VendorSources(proto) },
        { "quest", QuestSources(proto.ItemId, player) },
        { "crafted", CraftSources(index, proto.ItemId) },
        { "drops from", CreatureSources(index, LOOT_KIND_CREATURE, "Dropped by", proto.ItemId, references) }
    };

    for (auto const& [label, section] : sections)
    {
        std::size_t const titleEnd = section.find(":\n- ");
        if (titleEnd == std::string::npos)
            continue;

        // "npc:984 Thralosh <Cloth...>, Swamp of Sorrows ..." -> the reference at its start.
        std::size_t const entryStart = titleEnd + 4;
        std::size_t cut = section.find_first_of(" \n", entryStart);
        std::string reference = section.substr(entryStart, cut - entryStart);
        bool const isReference = reference.find(':') != std::string::npos
            && std::isdigit(static_cast<unsigned char>(reference.back()));
        if (!isReference)
        {
            cut = section.find_first_of(",(\n", entryStart);
            reference = std::string(Trim(std::string_view(section).substr(entryStart, cut - entryStart)));
        }

        if (!isReference && section.find("world drop", entryStart) != std::string::npos)
            return phrase ? std::string("is a world drop") : Dim("world drop");

        if (!isReference)
            return phrase ? (std::string_view(label) == "crafted" ? std::string("is crafted")
                    : std::string_view(label) == "quest" ? std::string("is a quest reward") : std::string(label))
                : Dim(label);

        // Sold for honor, emblems or tokens: the cost goes with the seller ("sold by [Illiyana]" hid that a
        // staff costs 700 honor points).
        std::string cost;
        if (std::string_view(label) == "sold by" && reference.compare(0, 4, "npc:") == 0)
            if (uint32 vendor = 0; ParseId(std::string_view(reference).substr(4), vendor))
                if (uint32 const special = SpecialCost(vendor, proto.ItemId))
                    cost = Warn(CurrencyText(special));

        // A drop that comes once in hundreds of kills is said in the row: "drops from [X]" alone read as
        // something to go and farm (0.02% from the Shadowforge Archaeologist).
        if (std::string_view(label) == "drops from")
        {
            std::size_t const lineEnd = std::min(section.find('\n', entryStart), section.size());
            std::string_view const line = std::string_view(section).substr(entryStart, lineEnd - entryStart);
            if (std::size_t const at = line.find("% chance"); at != std::string_view::npos)
            {
                std::size_t begin = at;
                while (begin > 0 && (std::isdigit(static_cast<unsigned char>(line[begin - 1])) || line[begin - 1] == '.'))
                    --begin;

                std::string const number(line.substr(begin, at - begin));
                if (!number.empty() && std::atof(number.c_str()) < 5.0)
                    cost = Warn("rare drop, " + number + "%");
            }
        }

        if (phrase)
            return std::string(std::string_view(label) == "sold by" ? "is sold by"
                    : std::string_view(label) == "quest" ? "is a reward of the quest"
                    : std::string_view(label) == "crafted" ? "is crafted:" : label)
                + " [[" + reference + "]]" + AndPart(cost);

        return Parts({ Dim(label), "[[" + reference + "]]", cost });
    }

    return phrase ? std::string("has no known source") : Dim("special source");
}

// ---------------------------------------------------------------------------------------------
// Breaking items down (disenchanting, prospecting, milling) and what an item is used for
// ---------------------------------------------------------------------------------------------

// "item:10940 Strange Dust 80% (1-2)" for every item one roll of a loot table yields, likeliest first.
std::string YieldText(SourceIndex const& index, LootKind kind, uint32 lootId)
{
    std::map<uint32, std::pair<uint32, uint32>> counts; // item -> how many at once, for rows that name it directly
    if (auto const rows = index.Contents[kind].find(lootId); rows != index.Contents[kind].end())
        for (LootContent const& row : rows->second)
            if (!row.Reference)
                counts[row.Item] = { row.Min, row.Max };

    std::vector<std::pair<float, uint32>> yield;
    for (auto const& [item, chance] : LootYield(index, kind, lootId))
        if (chance > 0.0f && sObjectMgr->GetItemTemplate(item))
            yield.emplace_back(chance, item);

    std::sort(yield.begin(), yield.end(), [](auto const& left, auto const& right)
    {
        return left.first != right.first ? left.first > right.first : left.second < right.second;
    });

    constexpr std::size_t MaxYieldListed = 8;
    std::string out;
    for (std::size_t i = 0; i < std::min(yield.size(), MaxYieldListed); ++i)
    {
        auto const count = counts.find(yield[i].second);
        out += Acore::StringFormat("{}{} {:.3g}%{}", out.empty() ? "" : ", ", ItemRef(yield[i].second), yield[i].first,
            count == counts.end() || count->second.second <= 1 ? std::string()
                : count->second.first == count->second.second ? Acore::StringFormat(" ({} at once)", count->second.first)
                : Acore::StringFormat(" ({}-{} at once)", count->second.first, count->second.second));
    }

    if (yield.size() > MaxYieldListed)
        out += Acore::StringFormat(", and {} more", yield.size() - MaxYieldListed);

    return out;
}

// What breaking this item down gives: disenchanting gear, prospecting ore, milling herbs.
std::string ItemBreakdown(ItemTemplate const& proto)
{
    SourceIndex const& index = Sources();
    std::string out;
    if (proto.DisenchantID)
        if (std::string const yield = YieldText(index, LOOT_KIND_DISENCHANT, proto.DisenchantID); !yield.empty())
            out += Acore::StringFormat("  disenchants into (an enchanter with Enchanting {} or more): {}\n",
                proto.RequiredDisenchantSkill, yield);

    if (std::string const yield = YieldText(index, LOOT_KIND_PROSPECTING, proto.ItemId); !yield.empty())
        out += Acore::StringFormat("  prospecting 5 of it (Jewelcrafting{}) gives: {}\n",
            proto.RequiredSkillRank ? Acore::StringFormat(" {}", proto.RequiredSkillRank) : std::string(), yield);

    if (std::string const yield = YieldText(index, LOOT_KIND_MILLING, proto.ItemId); !yield.empty())
        out += Acore::StringFormat("  milling 5 of it (Inscription{}) gives: {}\n",
            proto.RequiredSkillRank ? Acore::StringFormat(" {}", proto.RequiredSkillRank) : std::string(), yield);

    return out;
}

// The gear that shares one disenchant table, in a few words: there are thousands of such items.
struct DisenchantGroup
{
    uint32 Count = 0;
    uint32 MinLevel = 0;
    uint32 MaxLevel = 0;
    uint32 Qualities = 0; // bit for each quality seen
    bool   Armor = false;
    bool   Weapons = false;
};

std::unordered_map<uint32, DisenchantGroup> const& DisenchantGroups()
{
    static std::unordered_map<uint32, DisenchantGroup> const groups = []
    {
        std::unordered_map<uint32, DisenchantGroup> out;
        for (auto const& [entry, proto] : *sObjectMgr->GetItemTemplateStore())
        {
            if (!proto.DisenchantID)
                continue;

            DisenchantGroup& group = out[proto.DisenchantID];
            group.MinLevel = group.Count ? std::min(group.MinLevel, proto.ItemLevel) : proto.ItemLevel;
            group.MaxLevel = std::max(group.MaxLevel, proto.ItemLevel);
            group.Qualities |= 1u << proto.Quality;
            group.Armor = group.Armor || proto.Class == ITEM_CLASS_ARMOR;
            group.Weapons = group.Weapons || proto.Class == ITEM_CLASS_WEAPON;
            ++group.Count;
        }

        return out;
    }();
    return groups;
}

std::vector<uint32> BossesOfChest(uint32 object);

// Where an item comes from by breaking other items down: the lines of item_sources for it.
std::string BreakdownSources(SourceIndex const& index, uint32 itemId, std::vector<uint32> const& references)
{
    std::string out;
    struct Line
    {
        float       Chance;
        std::string Text;
    };

    std::vector<Line> lines;
    for (auto const& [lootId, drop] : CollectDrops(index, LOOT_KIND_DISENCHANT, itemId, references))
    {
        auto const group = DisenchantGroups().find(lootId);
        if (group == DisenchantGroups().end())
            continue;

        std::string qualities;
        for (uint32 quality = ITEM_QUALITY_UNCOMMON; quality <= ITEM_QUALITY_EPIC; ++quality)
            if (group->second.Qualities & (1u << quality))
                qualities += (qualities.empty() ? "" : "/") + std::string(QualityName(quality));

        float const chance = ItemChance(index, LOOT_KIND_DISENCHANT, lootId, itemId);
        lines.push_back({ chance, Acore::StringFormat("- {} {} of item level {} to {} ({} items) - {:.3g}% chance\n",
            qualities, group->second.Armor && group->second.Weapons ? "armor and weapons"
                           : group->second.Weapons ? "weapons" : "armor",
            group->second.MinLevel, group->second.MaxLevel, group->second.Count, chance) });
    }

    auto const flush = [&](std::string const& title)
    {
        if (lines.empty())
            return;

        std::sort(lines.begin(), lines.end(), [](Line const& left, Line const& right)
        {
            return left.Chance != right.Chance ? left.Chance > right.Chance : left.Text < right.Text;
        });
        out += title;
        for (std::size_t i = 0; i < std::min(lines.size(), MaxSourcesListed); ++i)
            out += lines[i].Text;

        out += MoreLine(lines.size());
        lines.clear();
    };

    flush("From disenchanting (an enchanter breaks gear down; likeliest first):\n");
    for (LootKind const kind : { LOOT_KIND_PROSPECTING, LOOT_KIND_MILLING })
    {
        for (auto const& [lootId, drop] : CollectDrops(index, kind, itemId, references))
            if (sObjectMgr->GetItemTemplate(lootId))
            {
                float const chance = ItemChance(index, kind, lootId, itemId);
                lines.push_back({ chance, Acore::StringFormat("- {} - {:.3g}% chance for each 5\n", ItemRef(lootId), chance) });
            }

        flush(kind == LOOT_KIND_PROSPECTING ? "From prospecting ore (Jewelcrafting, 5 ore at a time):\n"
                                            : "From milling herbs (Inscription, 5 herbs at a time):\n");
    }

    return out;
}

// What an item is used for, the other way round from "where does it come from": the recipes it is
// a reagent of, the quests that ask for it, and what it buys when it is a token. Built once.
struct UsedForIndex
{
    struct Recipe
    {
        uint32 Spell = 0;
        uint32 Skill = 0;
        uint32 Rank = 0; // skill needed to learn it
    };

    std::unordered_map<uint32, std::vector<Recipe>> Recipes; // reagent -> recipes
    std::unordered_map<uint32, std::vector<uint32>> Quests;  // item -> quests that ask for it
    std::unordered_map<uint32, std::vector<uint32>> Buys;    // token -> items a vendor sells for it

    // One item on one vendor's list that costs a token, kept with the number of tokens: asking a
    // vendor for a price walks its whole stock, too slow to repeat for every item of a big token.
    struct Offer
    {
        uint32 Item = 0;
        uint32 Vendor = 0;
        uint32 Count = 0;
    };

    std::unordered_map<uint32, std::vector<Offer>> Offers;   // token -> who sells what for how many of it
};

UsedForIndex const& UsedFor()
{
    static UsedForIndex const index = []
    {
        UsedForIndex out;
        std::unordered_set<uint32> seen;
        for (uint32 i = 0; i < sSkillLineAbilityStore.GetNumRows(); ++i)
        {
            SkillLineAbilityEntry const* ability = sSkillLineAbilityStore.LookupEntry(i);
            SpellInfo const* spell = ability && IsProfessionSkill(ability->SkillLine)
                ? sSpellMgr->GetSpellInfo(ability->Spell) : nullptr;
            if (!spell || !seen.insert(ability->Spell).second)
                continue;

            for (uint32 r = 0; r < MAX_SPELL_REAGENTS; ++r)
                if (spell->Reagent[r] > 0)
                    out.Recipes[static_cast<uint32>(spell->Reagent[r])].push_back(
                        { ability->Spell, ability->SkillLine, ability->MinSkillLineRank });
        }

        for (auto& [item, recipes] : out.Recipes)
            std::sort(recipes.begin(), recipes.end(), [](UsedForIndex::Recipe const& left, UsedForIndex::Recipe const& right)
            {
                return std::tie(left.Skill, left.Rank, left.Spell) < std::tie(right.Skill, right.Rank, right.Spell);
            });

        for (auto const& [questId, quest] : sObjectMgr->GetQuestTemplates())
            for (uint32 i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; ++i)
                if (quest->RequiredItemId[i])
                    out.Quests[quest->RequiredItemId[i]].push_back(questId);

        for (auto& [item, quests] : out.Quests)
        {
            std::sort(quests.begin(), quests.end());
            quests.erase(std::unique(quests.begin(), quests.end()), quests.end());
        }

        for (auto const& [itemId, vendors] : VendorsByItem())
            for (uint32 const vendor : vendors)
                if (ItemExtendedCostEntry const* cost = sItemExtendedCostStore.LookupEntry(SpecialCost(vendor, itemId)))
                    for (uint32 i = 0; i < MAX_ITEM_EXTENDED_COST_REQUIREMENTS; ++i)
                    {
                        uint32 const token = cost->reqitem[i];
                        if (!token)
                            continue;

                        out.Offers[token].push_back({ itemId, vendor, cost->reqitemcount[i] });
                        if (out.Buys[token].empty() || out.Buys[token].back() != itemId)
                            out.Buys[token].push_back(itemId);
                    }

        for (auto& [token, items] : out.Buys)
        {
            std::sort(items.begin(), items.end());
            items.erase(std::unique(items.begin(), items.end()), items.end());
        }

        return out;
    }();
    return index;
}

std::string QuestRefs(std::vector<uint32> const& quests);
std::string ClassNameOf(uint8 classId);

// How a spell is learned other than from a class trainer or as a talent: the items that teach it
// (a recipe, a tome), the quests that give it, the trainers of a profession. Built once.
struct TaughtBy
{
    std::unordered_map<uint32, std::vector<uint32>> Items;   // spell -> items that teach it when used
    std::unordered_map<uint32, std::vector<uint32>> Quests;  // spell -> quests that give it
    std::unordered_map<uint32, uint32> TrainerSkill;         // spell -> skill a trainer asks for it (0: none)
};

TaughtBy const& SpellTeachers()
{
    static TaughtBy const index = []
    {
        TaughtBy out;
        for (auto const& [id, item] : *sObjectMgr->GetItemTemplateStore())
            for (auto const& use : item.Spells)
                if (use.SpellId > 0 && use.SpellTrigger == ITEM_SPELLTRIGGER_LEARN_SPELL_ID)
                    out.Items[static_cast<uint32>(use.SpellId)].push_back(id);

        for (auto& [spell, items] : out.Items)
            std::sort(items.begin(), items.end());

        for (auto const& [questId, quest] : sObjectMgr->GetQuestTemplates())
            for (int32 const spell : { quest->GetRewSpellCast(), static_cast<int32>(quest->GetRewSpell()) })
                if (spell > 0)
                    if (SpellInfo const* info = sSpellMgr->GetSpellInfo(spell))
                    {
                        // The spell a quest casts usually teaches another one; that one is what is learned.
                        bool taught = false;
                        for (SpellEffectInfo const& effect : info->Effects)
                            if (effect.Effect == SPELL_EFFECT_LEARN_SPELL && effect.TriggerSpell)
                            {
                                out.Quests[effect.TriggerSpell].push_back(questId);
                                taught = true;
                            }

                        if (!taught)
                            out.Quests[static_cast<uint32>(spell)].push_back(questId);
                    }

        for (auto& [spell, quests] : out.Quests)
        {
            std::sort(quests.begin(), quests.end());
            quests.erase(std::unique(quests.begin(), quests.end()), quests.end());
        }

        for (auto const& [entry, creature] : *sObjectMgr->GetCreatureTemplates())
            if (Trainer::Trainer const* trainer = sObjectMgr->GetTrainer(entry);
                trainer && trainer->GetTrainerType() == Trainer::Type::Tradeskill)
                for (Trainer::Spell const& spell : trainer->GetSpells())
                    out.TrainerSkill.emplace(spell.SpellId, spell.ReqSkillRank);

        return out;
    }();
    return index;
}

// "learned from a trainer at skill 50" / "taught by item:2553 Recipe: ... (where that comes from)" / "given by quest ...".
std::string LearnedFrom(uint32 spellId)
{
    TaughtBy const& index = SpellTeachers();
    std::string out;
    auto const add = [&out](std::string const& part) { out += (out.empty() ? "" : "; ") + part; };
    if (auto const trainer = index.TrainerSkill.find(spellId); trainer != index.TrainerSkill.end())
        add(trainer->second ? Acore::StringFormat("taught by the profession's trainers at skill {}", trainer->second)
                            : std::string("taught by the profession's trainers"));

    if (auto const items = index.Items.find(spellId); items != index.Items.end())
        for (std::size_t i = 0; i < std::min<std::size_t>(items->second.size(), 2); ++i)
            if (ItemTemplate const* item = sObjectMgr->GetItemTemplate(items->second[i]))
                add(Acore::StringFormat("taught by {}{} - {}", ItemRef(item->ItemId),
                    item->RequiredSkillRank ? Acore::StringFormat(" (needs skill {})", item->RequiredSkillRank)
                                            : std::string(),
                    SourceHint(*item, ActivePlayer)));

    if (auto const quests = index.Quests.find(spellId); quests != index.Quests.end())
    {
        std::vector<uint32> const first(quests->second.begin(),
            quests->second.begin() + std::min<std::size_t>(quests->second.size(), 3));
        add("given by " + QuestRefs(first));
    }

    return out;
}

// Where a recipe is learned, as a row: "The recipe is taught by trainers at skill 215." / "... by [Recipe: X]."
std::string RecipeOriginRow(uint32 spellId)
{
    TaughtBy const& index = SpellTeachers();
    if (auto const trainer = index.TrainerSkill.find(spellId); trainer != index.TrainerSkill.end())
        return trainer->second ? Acore::StringFormat("The recipe is taught by the profession's trainers at skill {}.", trainer->second)
                               : std::string("The recipe is taught by the profession's trainers.");

    if (auto const items = index.Items.find(spellId); items != index.Items.end() && !items->second.empty())
        if (sObjectMgr->GetItemTemplate(items->second.front()))
            return Acore::StringFormat("The recipe is learned from [[item:{}]].", items->second.front());

    if (auto const quests = index.Quests.find(spellId); quests != index.Quests.end() && !quests->second.empty())
        return Acore::StringFormat("The recipe is given by the quest [[quest:{}]].", quests->second.front());

    return {};
}

// The set an item belongs to: its pieces and what wearing several of them gives.
std::string ItemSetText(ItemTemplate const& proto)
{
    ItemSetEntry const* set = proto.ItemSet ? sItemSetStore.LookupEntry(proto.ItemSet) : nullptr;
    if (!set || !set->name[LOCALE_enUS])
        return {};

    std::string pieces;
    uint32 count = 0;
    for (uint32 const piece : set->itemId)
        if (piece && sObjectMgr->GetItemTemplate(piece))
        {
            ++count;
            pieces += (pieces.empty() ? "" : ", ") + ItemRef(piece);
        }

    std::string bonuses;
    for (uint32 i = 0; i < MAX_ITEM_SET_SPELLS; ++i)
        if (SpellInfo const* bonus = set->spells[i] ? sSpellMgr->GetSpellInfo(set->spells[i]) : nullptr)
        {
            // What the bonus does, as far as its numbers say: the game's own sentence is not on the server.
            std::string does;
            for (SpellEffectInfo const& effect : bonus->Effects)
            {
                if (effect.Effect != SPELL_EFFECT_APPLY_AURA)
                    continue;

                int32 const amount = effect.CalcValue();
                char const* what = effect.ApplyAuraName == SPELL_AURA_MOD_STAT ? "to a stat"
                    : effect.ApplyAuraName == SPELL_AURA_MOD_RESISTANCE ? "armor or resistance"
                    : effect.ApplyAuraName == SPELL_AURA_MOD_ATTACK_POWER ? "attack power"
                    : effect.ApplyAuraName == SPELL_AURA_MOD_DAMAGE_DONE ? "spell power"
                    : effect.ApplyAuraName == SPELL_AURA_MOD_HEALING_DONE ? "healing"
                    : effect.ApplyAuraName == SPELL_AURA_MOD_RATING ? "to a combat rating"
                    : effect.ApplyAuraName == SPELL_AURA_MOD_INCREASE_HEALTH ? "health"
                    : effect.ApplyAuraName == SPELL_AURA_MOD_POWER_REGEN ? "mana regeneration" : nullptr;
                if (what && amount)
                    does += Acore::StringFormat("{}{}{} {}", does.empty() ? "" : ", ", amount > 0 ? "+" : "", amount, what);
            }

            bonuses += Acore::StringFormat("{}{} pieces: {}{}", bonuses.empty() ? "" : "; ",
                set->items_to_triggerspell[i], bonus->SpellName[LOCALE_enUS] ? bonus->SpellName[LOCALE_enUS] : "a bonus",
                does.empty() ? std::string() : " (" + does + ")");
        }

    uint8 const made = ItemSetClass(proto.ItemSet);
    return Acore::StringFormat("  part of the set \"{}\" ({} pieces{}): {}\n{}", set->name[LOCALE_enUS], count,
        made ? ", made for the " + ClassNameOf(made) : std::string(), pieces,
        bonuses.empty() ? std::string() : "  set bonuses: " + bonuses + "\n");
}

// What a key opens: the objects whose lock asks for the item.
std::unordered_map<uint32, std::vector<uint32>> const& KeyOpens()
{
    static std::unordered_map<uint32, std::vector<uint32>> const index = []
    {
        std::unordered_map<uint32, std::vector<uint32>> locks; // lock -> key items
        for (uint32 i = 0; i < sLockStore.GetNumRows(); ++i)
            if (LockEntry const* lock = sLockStore.LookupEntry(i))
                for (uint32 slot = 0; slot < MAX_LOCK_CASE; ++slot)
                    if (lock->Type[slot] == LOCK_KEY_ITEM && lock->Index[slot])
                        locks[i].push_back(lock->Index[slot]);

        std::unordered_map<uint32, std::vector<uint32>> out;
        for (auto const& [entry, object] : *sObjectMgr->GetGameObjectTemplates())
            if (auto const lock = locks.find(object.GetLockId()); lock != locks.end() && !object.name.empty())
                for (uint32 const key : lock->second)
                    out[key].push_back(entry);

        return out;
    }();
    return index;
}

// What a token buys when that is too much to name item by item (an emblem buys 150 things): the
// kinds of goods with how many of each and what they cost, then the vendors that take it. Entries,
// so that each can be shown as a row.
std::string TokenGoods(ItemTemplate const& token, std::size_t items, std::vector<UsedForIndex::Offer> const& offers)
{
    constexpr std::size_t MaxKinds = 8;
    constexpr std::size_t MaxVendors = 6;
    // The kind of goods, from the item's own data.
    auto const kindOf = [](ItemTemplate const& item) -> std::string
    {
        if (item.Quality == ITEM_QUALITY_HEIRLOOM)
            return "Heirlooms";

        switch (item.Class)
        {
            case ITEM_CLASS_GEM:    return "Gems";
            case ITEM_CLASS_RECIPE: return "Recipes";
            case ITEM_CLASS_WEAPON: return "Weapons";
            case ITEM_CLASS_ARMOR:
                if (item.InventoryType == INVTYPE_CLOAK)
                    return "Cloaks";

                if (item.InventoryType == INVTYPE_TRINKET)
                    return "Trinkets";

                if (item.InventoryType == INVTYPE_FINGER || item.InventoryType == INVTYPE_NECK)
                    return "Rings and necklaces";

                switch (item.SubClass)
                {
                    case ITEM_SUBCLASS_ARMOR_CLOTH:
                    case ITEM_SUBCLASS_ARMOR_LEATHER:
                    case ITEM_SUBCLASS_ARMOR_MAIL:
                    case ITEM_SUBCLASS_ARMOR_PLATE:   return std::string(ArmorTypeName(item.SubClass)) + " armor";
                    case ITEM_SUBCLASS_ARMOR_BUCKLER:
                    case ITEM_SUBCLASS_ARMOR_SHIELD:  return "Shields";
                    case ITEM_SUBCLASS_ARMOR_LIBRAM:
                    case ITEM_SUBCLASS_ARMOR_IDOL:
                    case ITEM_SUBCLASS_ARMOR_TOTEM:
                    case ITEM_SUBCLASS_ARMOR_SIGIL:   return "Relics";
                    default:                          return "Other";
                }
            default:
                return "Other";
        }
    };

    struct Kind
    {
        std::string                Name;
        std::unordered_set<uint32> Items;
        uint32                     Lowest = 0; // price of one, in the token
        uint32                     Highest = 0;
    };

    std::vector<Kind> kinds;
    std::map<uint32, std::size_t> perVendor; // vendor -> how many of the items it sells to the character
    for (UsedForIndex::Offer const& offer : offers)
    {
        ItemTemplate const* item = sObjectMgr->GetItemTemplate(offer.Item);
        if (!item)
            continue;

        std::string const name = kindOf(*item);
        auto kind = std::find_if(kinds.begin(), kinds.end(), [&name](Kind const& known) { return known.Name == name; });
        if (kind == kinds.end())
            kind = kinds.insert(kinds.end(), Kind{ name, {}, offer.Count, offer.Count });

        kind->Items.insert(offer.Item);
        kind->Lowest = std::min(kind->Lowest, offer.Count);
        kind->Highest = std::max(kind->Highest, offer.Count);

        // Stock a vendor keeps back from this character does not count for that vendor.
        if (!VendorGate(offer.Vendor, offer.Item).Unmet)
            ++perVendor[offer.Vendor];
    }

    // The biggest kinds by name, the small ones together as "Other", which comes last.
    auto const byCount = [](Kind const& left, Kind const& right)
    {
        return (left.Name == "Other") != (right.Name == "Other") ? right.Name == "Other"
                                                                   : left.Items.size() > right.Items.size();
    };
    std::sort(kinds.begin(), kinds.end(), byCount);
    while (kinds.size() > MaxKinds)
    {
        Kind const small = kinds[kinds.size() - 2]; // the smallest that is not "Other"
        kinds.erase(kinds.end() - 2);
        // With no "Other" yet, the smallest kind of all becomes it.
        Kind& other = kinds.back();
        other.Name = "Other";
        other.Items.insert(small.Items.begin(), small.Items.end());
        other.Lowest = std::min(other.Lowest, small.Lowest);
        other.Highest = std::max(other.Highest, small.Highest);
    }

    std::string out = Acore::StringFormat("  a currency: vendors sell {} items for it. What it buys, by kind of goods "
        "(how many items, and the price of one in {}). These are all the kinds: show every one:\n", items, token.Name1);
    for (Kind const& kind : kinds)
    {
        std::string const price = kind.Lowest == kind.Highest ? Acore::StringFormat("{}", kind.Lowest)
                                                              : Acore::StringFormat("{}-{}", kind.Lowest, kind.Highest);
        out += Acore::StringFormat("- {}: {} item{}, {} {} each{}\n", kind.Name, kind.Items.size(),
            kind.Items.size() == 1 ? "" : "s", price, token.Name1,
            DisplayRow(Parts({ Dim(kind.Name), Acore::StringFormat("{} item{}", kind.Items.size(),
                kind.Items.size() == 1 ? "" : "s"), Dim(price + " " + token.Name1 + " each") })));
    }

    // The vendors that take it: those that trade with the character first, the nearest first.
    struct Taker
    {
        uint32      Entry = 0;
        std::size_t Sells = 0;
        NpcBar      Bar;
        float       Distance = 0.0f;
    };

    std::vector<Taker> takers;
    for (auto const& [entry, sells] : perVendor)
    {
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
        if (!creature || !HasSpawn(entry))
            continue;

        NpcBar bar = NpcBarOf(creature->Entry, ActivePlayer);
        if (!bar.OtherSide)
            takers.push_back({ entry, sells, std::move(bar), CreaturePlace(entry).Distance });
    }

    std::sort(takers.begin(), takers.end(), [](Taker const& left, Taker const& right)
    {
        return std::make_tuple(left.Bar.Order(), left.Distance, right.Sells, left.Entry)
            < std::make_tuple(right.Bar.Order(), right.Distance, left.Sells, right.Entry);
    });
    if (takers.empty())
        return out + (ActivePlayer ? "No vendor that takes it for the character stands in the open world.\n"
                                   : "No vendor that takes it stands in the open world.\n");

    out += Acore::StringFormat("Vendors that take it ({}{}{}):\n", takers.size(),
        ActivePlayer ? ", nearest to the character first" : "",
        takers.size() > MaxVendors ? Acore::StringFormat("; the first {}", MaxVendors) : std::string());
    for (std::size_t i = 0; i < std::min(takers.size(), MaxVendors); ++i)
    {
        Taker const& taker = takers[i];
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(taker.Entry);
        RowPlace const place = CreaturePlace(taker.Entry);
        out += Acore::StringFormat("- npc:{} {}{}, {} - sells {} of these items{}{}\n", taker.Entry, creature->Name,
            creature->SubName.empty() ? "" : " <" + creature->SubName + ">", NpcLocation(taker.Entry), taker.Sells,
            BarNote(taker.Bar),
            DisplayRow(Parts({ place.Way, Acore::StringFormat("[[npc:{}]]", taker.Entry), place.Where,
                Dim(Acore::StringFormat("{} item{}", taker.Sells, taker.Sells == 1 ? "" : "s")), taker.Bar.RowPart })));
    }

    return out + "npc_offers on one of these vendors lists its stock with the prices.\n";
}

std::string ItemUsedFor(ItemTemplate const& proto)
{
    constexpr std::size_t MaxUsesListed = 6;
    UsedForIndex const& index = UsedFor();
    std::string out;
    if (auto const found = index.Recipes.find(proto.ItemId); found != index.Recipes.end())
    {
        std::string list;
        for (std::size_t i = 0; i < std::min(found->second.size(), MaxUsesListed); ++i)
        {
            UsedForIndex::Recipe const& recipe = found->second[i];
            SpellInfo const* spell = sSpellMgr->GetSpellInfo(recipe.Spell);
            SkillLineEntry const* skill = sSkillLineStore.LookupEntry(recipe.Skill);
            std::string product = spell->SpellName[LOCALE_enUS];
            for (SpellEffectInfo const& effect : spell->Effects)
                if (effect.Effect == SPELL_EFFECT_CREATE_ITEM && effect.ItemType)
                    product = ItemRef(effect.ItemType);

            list += Acore::StringFormat("{}{} ({} {})", list.empty() ? "" : ", ", product,
                skill && skill->name[LOCALE_enUS] ? skill->name[LOCALE_enUS] : "profession", recipe.Rank);
        }

        out += Acore::StringFormat("  a reagent in {} recipe{} (lowest skill first): {}{}\n", found->second.size(),
            found->second.size() == 1 ? "" : "s", list,
            found->second.size() > MaxUsesListed ? Acore::StringFormat(", and {} more", found->second.size() - MaxUsesListed)
                                                 : std::string());
    }

    if (auto const found = index.Quests.find(proto.ItemId); found != index.Quests.end())
    {
        std::vector<uint32> const first(found->second.begin(),
            found->second.begin() + std::min(found->second.size(), MaxUsesListed));
        out += Acore::StringFormat("  asked for by {} quest{}: {}{}\n", found->second.size(),
            found->second.size() == 1 ? "" : "s", QuestRefs(first),
            found->second.size() > MaxUsesListed ? Acore::StringFormat(", and {} more", found->second.size() - MaxUsesListed)
                                                 : std::string());
    }

    if (auto const found = KeyOpens().find(proto.ItemId); found != KeyOpens().end())
    {
        // Many doors share a name: each name once, with where the first of them stands.
        std::string list;
        std::vector<std::string> named;
        for (uint32 const entry : found->second)
        {
            GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(entry);
            if (std::find(named.begin(), named.end(), object->name) != named.end() || named.size() >= MaxUsesListed)
                continue;

            named.push_back(object->name);
            std::string const& location = ObjectLocation(entry);
            list += Acore::StringFormat("{}object:{} {}{}", list.empty() ? "" : "; ", entry, object->name,
                location.empty() ? std::string() : ", " + location);
        }

        out += "  a key: it opens " + list + "\n";
    }

    if (auto const found = index.Buys.find(proto.ItemId);
        found != index.Buys.end() && found->second.size() > MaxUsesListed)
        out += TokenGoods(proto, found->second.size(), index.Offers.at(proto.ItemId));
    else if (found != index.Buys.end())
    {
        std::string list;
        for (std::size_t i = 0; i < std::min(found->second.size(), MaxUsesListed); ++i)
            list += (list.empty() ? "" : ", ") + ItemRef(found->second[i]);

        out += Acore::StringFormat("  a currency: vendors sell {} item{} for it: {} (npc_offers on a vendor lists its "
            "stock with the prices)\n", found->second.size(), found->second.size() == 1 ? "" : "s", list);
    }

    return out;
}

std::string ItemSources(Player* player, std::string_view query)
{
    struct RowsForSources
    {
        RowsForSources() { SourceRowsWanted = true; }
        ~RowsForSources() { SourceRowsWanted = false; }
    } const rowsForSources;

    uint32 id = 0;
    if (!ParseIdQuery(query, id))
    {
        std::string const lowered = ToLower(query);
        if (lowered.size() < 3)
            return Miss("Give an item id or at least three characters of the item name.");

        std::vector<NameMatch> matches;
        for (auto const& [entry, proto] : *sObjectMgr->GetItemTemplateStore())
            if (!IsPlaceholderName(ToLower(proto.Name1)))
                MatchName(proto.Name1, lowered, entry, matches);

        if (matches.empty())
            return NameMiss("item", query);

        std::size_t total = 0;
        KeepBest(matches, total);
        bool const unique = matches.size() == 1 || (matches[0].Rank == 0 && matches[1].Rank != 0);
        if (!unique)
        {
            std::string out = Acore::StringFormat("{} items match \"{}\". Call item_sources again with the id of "
                                                  "the one you mean:\n", total, query);
            for (NameMatch const& match : matches)
                if (ItemTemplate const* proto = sObjectMgr->GetItemTemplate(match.Id))
                    out += "- " + ItemBrief(*proto) + "\n";

            return out;
        }

        id = matches[0].Id;
    }

    ItemTemplate const* proto = sObjectMgr->GetItemTemplate(id);
    if (!proto)
        return IdMiss("item", id);

    SourceIndex const& index = Sources();
    std::vector<uint32> const references = ReferencesContaining(index, id);
    auto const objectNames = [&index](uint32 lootId)
    {
        std::vector<std::string> names;
        if (auto const owners = index.Owners[LOOT_KIND_GAMEOBJECT].find(lootId);
            owners != index.Owners[LOOT_KIND_GAMEOBJECT].end())
            for (uint32 const entry : owners->second)
                if (GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(entry))
                {
                    // A boss's chest: the boss is what a player knows it by.
                    std::string bosses;
                    for (uint32 const boss : BossesOfChest(entry))
                        if (CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(boss);
                            creature && bosses.find(creature->Name) == std::string::npos)
                            bosses += Acore::StringFormat("{}npc:{} {}", bosses.empty() ? "" : ", ", boss, creature->Name);

                    names.push_back("object \"" + object->name + "\""
                        + (bosses.empty() ? std::string() : " (the chest of " + bosses + ")"));
                }

        return names;
    };

    std::string const sources = VendorSources(*proto)
        + QuestSources(id, player)
        + CraftSources(index, id)
        + CreatureSources(index, LOOT_KIND_CREATURE, "Dropped by", id, references)
        + OtherSources(index, LOOT_KIND_GAMEOBJECT, "Looted from chests, nodes and other objects", id, references,
              objectNames)
        + OtherSources(index, LOOT_KIND_ITEM, "Found inside these items when opened", id, references,
              [](uint32 lootId) { return std::vector<std::string>{ ItemRef(lootId) }; })
        + OtherSources(index, LOOT_KIND_FISHING, "Fished up in", id, references,
              [](uint32 lootId)
              {
                  std::string const area = AreaName(lootId);
                  return area.empty() ? std::vector<std::string>() : std::vector<std::string>{ area };
              })
        + CreatureSources(index, LOOT_KIND_SKINNING, "Skinned, mined or herbed from", id, references)
        + CreatureSources(index, LOOT_KIND_PICKPOCKET, "Pickpocketed from", id, references)
        + BreakdownSources(index, id, references);

    if (sources.empty())
        return Acore::StringFormat("No source found for {}. It is not sold, dropped, crafted, fished, rewarded by a "
                                   "quest or got by disenchanting, prospecting or milling in this database; it may "
                                   "come from an event, a script, or not be obtainable at all.", ItemBrief(*proto));

    return Acore::StringFormat("Sources of {}:\n{}", ItemBrief(*proto), sources);
}

// ---------------------------------------------------------------------------------------------
// Shared pieces for the lookups below
// ---------------------------------------------------------------------------------------------

struct SpawnPoint
{
    uint32 Map = 0;
    float  X = 0.0f;
    float  Y = 0.0f;
    float  Z = 0.0f;
};

using SpawnsByEntry = std::unordered_map<uint32, std::vector<SpawnPoint>>;

bool IsOpenWorldMap(uint32 mapId)
{
    MapEntry const* map = sMapStore.LookupEntry(mapId);
    return map && !map->Instanceable();
}

// Open-world placements of every creature / game object, by template entry. Built once.
// Built again whenever the set of running world events changes: a holiday's spawns come and go
// with it. (A reference taken before is only used within the same lookup, where nothing changes.)
SpawnsByEntry const& CreatureSpawns();

// True when the creature stands somewhere in the world now (event-only spawns count while their event runs).
bool HasSpawn(uint32 creatureEntry)
{
    auto const spawns = CreatureSpawns().find(creatureEntry);
    return spawns != CreatureSpawns().end() && !spawns->second.empty();
}

SpawnsByEntry const& CreatureSpawns()
{
    static SpawnsByEntry spawns;
    static GameEventMgr::ActiveEvents builtFor;
    static bool built = false;
    if (!built || builtFor != sGameEventMgr->GetActiveEventList())
    {
        spawns.clear();
        for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
            if (IsOpenWorldMap(data.mapid) && CreatureSpawnPresent(spawnId))
                for (uint32 const entry : { data.id, data.id2, data.id3 })
                    if (entry)
                        spawns[entry].push_back({ data.mapid, data.posX, data.posY, data.posZ });

        builtFor = sGameEventMgr->GetActiveEventList();
        built = true;
    }

    return spawns;
}

bool OpposingSideFaction(FactionEntry const* faction, Player* player);

// Whether an object stands in a town of the other side or a hostile camp: the game marks only some
// towns so (not Kargath or Brackenwall Village, in contested zones), so the people around it decide:
// the nearest NPC offering a service within 60 yards.
// Creature spawns by a coarse grid cell, for looking around a point without walking every spawn of
// the world (150000 of them, once for each neutral NPC judged, froze the world thread). Built once:
// spawn places do not change while the server runs.
struct TownSpot
{
    float  X = 0.0f;
    float  Y = 0.0f;
    uint32 Entry = 0;
};

constexpr float TownCell = 64.0f;

uint64 TownCellKey(uint32 map, float x, float y)
{
    int32 const cx = static_cast<int32>(std::floor(x / TownCell)) + 100000;
    int32 const cy = static_cast<int32>(std::floor(y / TownCell)) + 100000;
    return (uint64(map) << 44) | (uint64(cx) << 22) | uint64(cy);
}

std::unordered_map<uint64, std::vector<TownSpot>> const& TownGrid()
{
    static std::unordered_map<uint64, std::vector<TownSpot>> const grid = []
    {
        std::unordered_map<uint64, std::vector<TownSpot>> out;
        for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
        {
            CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(data.id);
            if (!creature || IsPlaceholderNpc(creature->Name) || creature->type == CREATURE_TYPE_CRITTER
                || (creature->flags_extra & CREATURE_FLAG_EXTRA_TRIGGER))
                continue;

            out[TownCellKey(data.mapid, data.posX, data.posY)].push_back({ data.posX, data.posY, data.id });
        }

        return out;
    }();
    return grid;
}

// With camps (for an object: a forge, a mailbox): also a place where the nearest people are hostile
// humanoids and nobody serves (Grimtotem Post). Not for an NPC's own spot: a wolf 25 yards from a
// lone neutral quest giver would make it "the other side's camp".
bool InOtherSideTown(Player* player, uint32 map, float x, float y, float z, bool camps)
{
    // A sanctuary (Dalaran, Shattrath) belongs to neither side: its districts are full of both sides'
    // guards, and each NPC's own faction already says whom it serves.
    uint32 zoneId = 0;
    uint32 areaId = 0;
    sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, map, x, y, z);
    for (uint32 const id : { zoneId, areaId })
        if (AreaTableEntry const* area = sAreaTableStore.LookupEntry(id); area && (area->flags & AREA_FLAG_SANCTUARY))
            return false;

    constexpr float TownRadius = 60.0f;  // the other side's people serving this close: its town
    constexpr float OwnRadius = 150.0f;  // the character's own side serving this close: a town both use
    constexpr float CampRadius = 30.0f;
    bool const alliance = player->GetTeamId() == TEAM_ALLIANCE;
    bool otherSide = false;
    bool hostileCamp = false;
    bool ownSide = false; // someone of the character's side serves within OwnRadius
    bool ownNear = false; // and within TownRadius
    int32 const reach = static_cast<int32>(std::ceil(OwnRadius / TownCell));
    for (int32 dx = -reach; dx <= reach; ++dx)
        for (int32 dy = -reach; dy <= reach; ++dy)
        {
            auto const cell = TownGrid().find(TownCellKey(map, x + dx * TownCell, y + dy * TownCell));
            if (cell == TownGrid().end())
                continue;

            for (TownSpot const& spot : cell->second)
            {
                float const away = std::hypot(spot.X - x, spot.Y - y);
                if (away >= OwnRadius)
                    continue;

                CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(spot.Entry);
                if (!creature)
                    continue;

                bool const hostileToMine = HostileToSide(creature->faction, alliance);
                bool const hostileToOther = HostileToSide(creature->faction, !alliance);
                // Someone of the character's own side serving within reach: a town both sides use (Booty
                // Bay has a gryphon master and a wind rider master; in Gadgetzan they stand far apart).
                // It is weighed at the end: a quest giver of the character's side 138 yards outside
                // Bael'dun Keep made the fort's anvil, among hostile dwarves, a place to send a Horde character.
                if (creature->npcflag && !hostileToMine && hostileToOther)
                {
                    ownSide = true;
                    ownNear = ownNear || away < TownRadius;
                }

                FactionTemplateEntry const* faction = sFactionTemplateStore.LookupEntry(creature->faction);
                FactionEntry const* group = faction ? sFactionStore.LookupEntry(faction->faction) : nullptr;
                if (creature->npcflag && away < TownRadius
                    && (hostileToMine || (group && OpposingSideFaction(group, player))))
                    otherSide = true;

                if (camps && away < CampRadius && creature->type == CREATURE_TYPE_HUMANOID
                    && (hostileToMine || (faction && faction->IsHostileToPlayers())
                        // Hostile by its list of enemy factions, not by a side's mask: the dwarves of
                        // Bael'dun Keep, whose anvil was offered to Horde characters.
                        || (faction && player->GetFactionTemplateEntry()
                            && faction->IsHostileTo(*player->GetFactionTemplateEntry()))))
                    hostileCamp = true;
            }
        }

    // Hostile people right at the spot outweigh a friend who stands further off.
    if (hostileCamp)
        return !ownNear;

    return otherSide && !ownSide;
}

bool NpcFarAboveLevel(uint32 entry, uint32 level)
{
    auto const spawns = CreatureSpawns().find(entry);
    if (spawns == CreatureSpawns().end() || spawns->second.empty())
        return false;

    for (SpawnPoint const& point : spawns->second)
        if (!FarAboveLevel(point.Map, point.X, point.Y, point.Z, level))
            return false;

    return true;
}

bool HiddenFromPlayers(uint32 entry)
{
    static std::unordered_map<uint32, bool> known;
    if (auto const found = known.find(entry); found != known.end())
        return found->second;

    bool hidden = false;
    if (CreatureAddon const* addon = sObjectMgr->GetCreatureTemplateAddon(entry))
        for (uint32 const aura : addon->auras)
            if (SpellInfo const* spell = sSpellMgr->GetSpellInfo(aura))
                for (SpellEffectInfo const& effect : spell->Effects)
                    if (effect.ApplyAuraName == SPELL_AURA_MOD_INVISIBILITY)
                        hidden = true;

    return known[entry] = hidden;
}

bool StandsInCapital(uint32 entry)
{
    auto const spawns = CreatureSpawns().find(entry);
    if (spawns == CreatureSpawns().end() || spawns->second.empty())
        return false;

    SpawnPoint const& at = spawns->second.front();
    AreaTableEntry const* zone = sAreaTableStore.LookupEntry(sMapMgr->GetZoneId(PHASEMASK_NORMAL, at.Map, at.X, at.Y, at.Z));
    return zone && (zone->flags & AREA_FLAG_CAPITAL);
}

bool InOtherSideTown(Player* player, GameObjectData const& object)
{
    return InOtherSideTown(player, object.mapid, object.posX, object.posY, object.posZ, true);
}

NpcBar NpcBarOf(uint32 entry, Player* player, std::string_view deal)
{
    CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
    NpcBar bar = creature ? BarOf(creature->faction, player, deal) : NpcBar();
    if (!creature || !player || bar.OtherSide || bar.NeedsFaction
        || HostileToSide(creature->faction, player->GetTeamId() != TEAM_ALLIANCE))
        return bar;

    // Friendly to both sides, but every spawn stands in the other side's camp (Hecht Copperpinch at
    // Mor'shan Base Camp, a Horde camp): no place to send the character. Worked out once for each side.
    static std::unordered_map<uint64, bool> away;
    uint64 const key = (uint64(entry) << 1) | (player->GetTeamId() == TEAM_ALLIANCE ? 1u : 0u);
    auto known = away.find(key);
    if (known == away.end())
    {
        auto const spawns = CreatureSpawns().find(entry);
        bool all = spawns != CreatureSpawns().end() && !spawns->second.empty();
        if (all)
            for (SpawnPoint const& point : spawns->second)
                if (!InOtherSideTown(player, point.Map, point.X, point.Y, point.Z))
                {
                    all = false;
                    break;
                }

        known = away.emplace(key, all).first;
    }

    if (known->second)
    {
        bar.OtherSide = true;
        bar.Text = "stands in a town or camp of the other faction: no place to send the character";
        bar.RowPart = Bad("other faction's camp");
    }

    return bar;
}


SpawnsByEntry const& ObjectSpawns()
{
    static SpawnsByEntry spawns;
    static GameEventMgr::ActiveEvents builtFor;
    static bool built = false;
    if (!built || builtFor != sGameEventMgr->GetActiveEventList())
    {
        spawns.clear();
        for (auto const& [spawnId, data] : sObjectMgr->GetAllGOData())
            if (IsOpenWorldMap(data.mapid) && ObjectSpawnPresent(spawnId))
                spawns[data.id].push_back({ data.mapid, data.posX, data.posY, data.posZ });

        builtFor = sGameEventMgr->GetActiveEventList();
        built = true;
    }

    return spawns;
}

// A point whose own zone has no map of its own (the grounds in front of Maraudon, the Temple of
// Atal'Hakkar, Blackrock Mountain) is shown on the map of the zone around it: `zoneId` becomes that
// zone, and the name of the mapless zone is returned, to be shown as the part of it.
std::string SurroundingZone(uint32 map, float x, float y, uint32& zoneId)
{
    if (!IsOpenWorldMap(map) || !ZoneCoordinates(zoneId, x, y).empty())
        return {};

    // The zone the ground around it really belongs to: that of the nearest creature standing in a
    // zone with a map. (The smallest map rectangle that holds the point put the Wailing Caverns in
    // Mulgore.) Remembered for each mapless zone.
    static std::unordered_map<uint32, uint32> around;
    if (auto const known = around.find(zoneId); known != around.end() && known->second)
    {
        std::string part = AreaName(zoneId);
        zoneId = known->second;
        return part;
    }

    // An instance's own area at its door (Razorfen Downs, map 129) has an open-world twin of the same
    // name in a zone with a map (The Barrens): that zone. The nearest creatures put it in Dustwallow Marsh.
    if (AreaTableEntry const* own = sAreaTableStore.LookupEntry(zoneId); own && own->area_name[LOCALE_enUS])
        for (uint32 id = 0; id < sAreaTableStore.GetNumRows(); ++id)
            if (AreaTableEntry const* twin = sAreaTableStore.LookupEntry(id);
                twin && twin != own && twin->mapid == map && twin->zone && twin->area_name[LOCALE_enUS]
                && std::string_view(twin->area_name[LOCALE_enUS]) == own->area_name[LOCALE_enUS]
                && !ZoneCoordinates(twin->zone, x, y).empty())
            {
                around[zoneId] = twin->zone;
                std::string part = AreaName(zoneId);
                zoneId = twin->zone;
                return part;
            }

    {
        std::vector<std::pair<float, SpawnPoint const*>> near;
        for (auto const& [entry, points] : CreatureSpawns())
            for (SpawnPoint const& point : points)
                if (point.Map == map)
                    if (float const distance = std::hypot(point.X - x, point.Y - y); distance < 800.0f)
                        near.emplace_back(distance, &point);

        std::sort(near.begin(), near.end());
        for (std::size_t i = 0; i < std::min<std::size_t>(near.size(), 200); ++i)
        {
            SpawnPoint const& point = *near[i].second;
            uint32 const zone = sMapMgr->GetZoneId(PHASEMASK_NORMAL, point.Map, point.X, point.Y, point.Z);
            if (zone && zone != zoneId && !ZoneCoordinates(zone, x, y).empty())
            {
                around[zoneId] = zone;
                std::string part = AreaName(zoneId);
                zoneId = zone;
                return part;
            }
        }
    }

    AreaTableEntry const* best = nullptr;
    float bestSize = 0.0f;
    for (uint32 i = 0; i < sAreaTableStore.GetNumRows(); ++i)
    {
        AreaTableEntry const* entry = sAreaTableStore.LookupEntry(i);
        if (!entry || entry->zone || entry->mapid != map || entry->ID == zoneId || !entry->area_name[LOCALE_enUS])
            continue;

        float x1 = 0.0f, y1 = 0.0f, x2 = 100.0f, y2 = 100.0f;
        ZoneToMap(x1, y1, entry->ID);
        ZoneToMap(x2, y2, entry->ID);
        if ((x1 == 0.0f && y1 == 0.0f) || x < std::min(x1, x2) || x > std::max(x1, x2) || y < std::min(y1, y2)
            || y > std::max(y1, y2))
            continue;

        float const size = std::fabs(x1 - x2) * std::fabs(y1 - y2);
        if (!best || size < bestSize)
        {
            best = entry;
            bestSize = size;
        }
    }

    if (!best)
        return {};

    std::string part = AreaName(zoneId);
    zoneId = best->ID;
    return part;
}

// "The character has Riding 150; the next rank ... at level 60": from what riding trainers teach.
// The riding ranks every riding trainer teaches, with the level and the price each asks: for "when can I get
// a mount" asked about someone else, or in general. From the trainers' own data.
std::string RidingRanks(Player* player)
{
    std::map<uint32, std::pair<uint32, uint32>> ranks; // by level: spell, cost
    for (auto const& [entry, points] : CreatureSpawns())
    {
        Trainer::Trainer const* trainer = sObjectMgr->GetTrainer(entry);
        if (!trainer || trainer->GetTrainerType() != Trainer::Type::Mount)
            continue;

        for (Trainer::Spell const& spell : trainer->GetSpells())
            if (!ranks.count(spell.ReqLevel) && sSpellMgr->GetSpellInfo(spell.SpellId))
                ranks[spell.ReqLevel] = { spell.SpellId, spell.MoneyCost };
    }

    std::string out;
    for (auto const& [level, rank] : ranks)
    {
        // Against the asker's own level and money, so "can I afford Artisan Riding" is not left to the model.
        std::string mine;
        if (player && !player->HasSpell(rank.first))
            mine = player->GetLevel() < level ? Warn(Acore::StringFormat("you are level {}", player->GetLevel()))
                : player->GetMoney() < rank.second ? Warn("you cannot afford it: short by ") + Coins(rank.second - player->GetMoney())
                : Good("you can learn it now");
        else if (player)
            mine = Good("you know it");

        out += Acore::StringFormat("- {} from level {}, {}{}\n", SpellLabel(rank.first), level, Money(rank.second),
            DisplayRow(Acore::StringFormat("[[spell:{}]]: from level {}{}{}.", rank.first, level, AndPart(Coins(rank.second)),
                AndPart(mine))));
    }

    return out.empty() ? out
        : "The riding ranks a riding trainer teaches, the same for every race and class (prices before reputation "
          "discounts; the first one is the first mount). These entries are the whole list: show all of them, in "
          "this order.\n" + out;
}

std::string RidingLine(Player* player)
{
    struct Rank
    {
        uint32 Level = 0;
        uint32 Spell = 0;
        uint32 Cost = 0;
    };

    uint32 const riding = player->GetSkillValue(SKILL_RIDING);
    std::map<uint32, Rank> next; // by level: the riding ranks the character does not know
    for (auto const& [entry, points] : CreatureSpawns())
    {
        Trainer::Trainer const* trainer = sObjectMgr->GetTrainer(entry);
        if (!trainer || trainer->GetTrainerType() != Trainer::Type::Mount)
            continue;

        for (Trainer::Spell const& spell : trainer->GetSpells())
        {
            if (player->HasSpell(spell.SpellId) || next.count(spell.ReqLevel))
                continue;

            // The riding skill this rank brings (75 for each step): one the character's skill already
            // covers is not "next", whether or not it holds the spell.
            uint32 brings = 0;
            if (SpellInfo const* info = sSpellMgr->GetSpellInfo(spell.SpellId))
                for (SpellEffectInfo const& effect : info->Effects)
                    if (effect.Effect == SPELL_EFFECT_SKILL && effect.MiscValue == SKILL_RIDING)
                        brings = 75 * static_cast<uint32>(std::max(effect.CalcValue(), 0));

            if (brings && brings <= riding)
                continue;

            next[spell.ReqLevel] = { spell.ReqLevel, spell.SpellId, spell.MoneyCost };
        }
    }

    if (next.empty())
        return Acore::StringFormat("Verdict (worked out by the server): the character has Riding {} and has learned "
            "every riding rank the trainers teach: there is nothing left to train. Say that.{}\n", riding,
            DisplayRow(Parts({ Good(Acore::StringFormat("Riding {}", riding)), Dim("nothing left to train") })));

    Rank const& rank = next.begin()->second;
    return rank.Level <= player->GetLevel()
        ? Acore::StringFormat("Verdict (worked out by the server): the character has Riding {} and can learn the next "
              "rank now: {} (needs level {}), {}.{}\n", riding, SpellLabel(rank.Spell), rank.Level, Money(rank.Cost),
              DisplayRow(Parts({ Good(Acore::StringFormat("Riding {}", riding)), Good("the next rank can be learned now") })))
        : Acore::StringFormat("Verdict (worked out by the server): the character has Riding {} and can learn nothing "
              "more yet: the next rank, {}, needs level {} and the character is level {}. Say that. (The riding trainers "
              "listed below are the nearest ones; not every trainer teaches every rank.){}\n", riding,
              SpellLabel(rank.Spell), rank.Level, player->GetLevel(),
              DisplayRow(Parts({ Dim(Acore::StringFormat("Riding {}", riding)),
                  Warn(Acore::StringFormat("nothing to learn until level {}", rank.Level)) })));
}

// Whether the spawn of an NPC nearest to the character stands inside a capital city of the other side.
bool InEnemyCapital(Player* player, uint32 entry)
{
    auto const found = CreatureSpawns().find(entry);
    if (found == CreatureSpawns().end())
        return false;

    SpawnPoint const* nearest = nullptr;
    float best = 1.0e9f;
    for (SpawnPoint const& point : found->second)
        if (OnPlayersLand(player, point.Map, point.X, point.Y))
            if (float const distance = player->GetDistance(point.X, point.Y, point.Z); distance < best)
            {
                best = distance;
                nearest = &point;
            }

    if (!nearest)
        return false;

    AreaTableEntry const* zone = sAreaTableStore.LookupEntry(
        sMapMgr->GetZoneId(PHASEMASK_NORMAL, nearest->Map, nearest->X, nearest->Y, nearest->Z));
    return zone && (zone->flags & (AREA_FLAG_CAPITAL | AREA_FLAG_SLAVE_CAPITAL))
        && zone->team == (player->GetTeamId() == TEAM_ALLIANCE ? AREATEAM_HORDE : AREATEAM_ALLY);
}

std::string PlaceText(SpawnPoint const& point);
std::string DistanceText(Player* player, SpawnPoint const& point);

// "; 42 spawn points, the nearest to the character at Silithus (Staghelm Point) [[loc:..]], 3893 yards
// west": the places listed for an object are the first few in the data, not the nearest.
std::string NearestObjectText(Player* player, uint32 entry)
{
    auto const found = ObjectSpawns().find(entry);
    if (!player || found == ObjectSpawns().end() || found->second.size() < 2)
        return {};

    SpawnPoint const* nearest = nullptr;
    float best = 1.0e9f;
    for (SpawnPoint const& point : found->second)
        if (OnPlayersLand(player, point.Map, point.X, point.Y))
            if (float const distance = player->GetDistance(point.X, point.Y, point.Z); distance < best)
            {
                best = distance;
                nearest = &point;
            }

    return Acore::StringFormat("; {} spawn points in all{}", found->second.size(),
        nearest ? ", the nearest to the character at " + PlaceText(*nearest) + DistanceText(player, *nearest)
                : std::string(", none on the character's continent"));
}

// "Zone (Area) [[loc:...]]" for a point in the open world.
std::string PlaceText(SpawnPoint const& point)
{
    uint32 zoneId = 0;
    uint32 areaId = 0;
    sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, point.Map, point.X, point.Y, point.Z);
    std::string const part = SurroundingZone(point.Map, point.X, point.Y, zoneId);
    std::string place = part.empty() ? PlaceName(point.Map, zoneId, areaId) : AreaName(zoneId) + " (" + part + ")";

    return place + ZoneCoordinates(zoneId, point.X, point.Y);
}

RowPlace PlaceAmong(SpawnsByEntry const& spawns, uint32 entry);

RowPlace CreaturePlace(uint32 entry)
{
    return PlaceAmong(CreatureSpawns(), entry);
}

RowPlace ObjectPlace(uint32 entry)
{
    return PlaceAmong(ObjectSpawns(), entry);
}

std::string QuestNpcRow(uint32 npc, char const* role)
{
    if (!npc)
        return {};

    RowPlace const place = CreaturePlace(npc);
    return DisplayRow(Parts({ place.Way, Acore::StringFormat("[[npc:{}]]", npc), Dim(role), place.Where }));
}

RowPlace PlaceAmong(SpawnsByEntry const& spawns, uint32 entry)
{
    RowPlace out;
    auto const found = spawns.find(entry);
    if (found == spawns.end() || found->second.empty())
        return out;

    Player* const player = ActivePlayer;
    SpawnPoint const* best = nullptr;
    for (SpawnPoint const& point : found->second)
    {
        if (!player || !OnPlayersLand(player, point.Map, point.X, point.Y))
            continue;

        float const distance = player->GetDistance(point.X, point.Y, point.Z);
        if (distance < out.Distance)
        {
            out.Distance = distance;
            best = &point;
        }
    }

    if (!best)
        best = &found->second.front();

    out.Way = Waypoint(player, *best);
    out.Where = Where(player, *best);
    return out;
}

std::string SourceRow(std::string const& row)
{
    return SourceRowsWanted ? DisplayRow(row) : std::string();
}

// Who takes a finished quest, and where the first of them stands.
std::string QuestTaker(uint32 questId)
{
    std::string out = JoinSources(QuestNpcs(sObjectMgr->GetCreatureQuestInvolvedRelationMap(), questId),
        QuestObjects(sObjectMgr->GetGOQuestInvolvedRelationMap(), questId));
    for (auto const& [creature, quest] : *sObjectMgr->GetCreatureQuestInvolvedRelationMap())
    {
        if (quest != questId)
            continue;

        auto const spawns = CreatureSpawns().find(creature);
        if (spawns != CreatureSpawns().end() && !spawns->second.empty())
            out += " in " + PlaceText(spawns->second.front());

        break;
    }

    return out;
}

// A place as one link that shows `label` instead of its coordinates: "[[loc:440:58.9:53.0:Tanaris]]".
// Without a map position for the point it is just the label, dimmed.
std::string LabelledPlace(uint32 zoneId, float x, float y, std::string_view label)
{
    // Too long for the marker: the part of the zone alone ("The Stair of Destiny", not "Hellfire Peninsula
    // (The Stair of Desti"), and failing that a cut at a word.
    std::string whole(label);
    if (whole.size() > MaxPlaceLabelBytes && whole.back() == ')')
        if (std::size_t const open = whole.find(" ("); open != std::string::npos)
            whole = whole.substr(open + 2, whole.size() - open - 3);

    if (whole.size() > MaxPlaceLabelBytes)
    {
        std::size_t const space = whole.rfind(' ', MaxPlaceLabelBytes);
        whole.resize(space != std::string::npos && space >= MaxPlaceLabelBytes / 2 ? space : MaxPlaceLabelBytes);
    }

    std::string clean;
    for (char const c : whole)
        if (c != ':' && c != '[' && c != ']' && c != '^' && c != '|' && c != '\n')
            clean += c;

    std::string const marker(Trim(ZoneCoordinates(zoneId, x, y)));
    if (marker.size() < 4 || clean.empty())
        return marker.empty() ? Dim(clean) : marker;

    return marker.substr(0, marker.size() - 2) + ":" + clean + "]]";
}

// ", 120 yards north-east" from the player, or nothing when the point is on another map.
std::string DistanceText(Player* player, SpawnPoint const& point)
{
    if (!OnPlayersLand(player, point.Map, point.X, point.Y))
        return {};

    return Acore::StringFormat(", {:.0f} yards {}", player->GetDistance(point.X, point.Y, point.Z),
        CompassDirection(point.X - player->GetPositionX(), point.Y - player->GetPositionY()));
}

// A waypoint, the first part of a row about something on the player's map: a place link whose
// label starts with '>' and carries what its tooltip says, the distance with its direction and
// the part of the zone: "[[loc:440:51.2:28.7:>193 yd SW;Gadgetzan]]". The addon shows it as [>]
// and sets a waypoint on a click. A point without a position on a zone map (inside a dungeon)
// gets the coordinates 0:0: the same [>] and tooltip, with nothing to click. Nothing for a point
// in no known zone: the row then says the distance in words (see Where).
std::string NearbyPlace(uint32 zoneId, uint32 areaId, float x, float y, float distance, char const* direction,
    std::string const& part)
{
    std::string const plain = Acore::StringFormat("{:.0f} yd {}", distance, ShortDirection(direction));
    std::string const zone = AreaName(zoneId);
    if (zone.empty())
        return {};

    std::string label = ">" + plain + ";";
    // A place with no part of its own (a city without a named district): the zone's name, so the
    // marker does not read "<5520 yd S;>" with an empty place.
    std::string area = part.empty() ? AreaName(areaId) : part;
    if (area.empty() || area == zone)
        area = zone;

    // A name too long for what the marker has left is cut at a word, not in the middle of one
    // ("Westfall Brigade Encampmen").
    std::string name;
    for (char const c : area)
        if (c != ':' && c != ';' && c != '[' && c != ']' && c != '^' && c != '|' && c != '\\'
            && static_cast<unsigned char>(c) >= 0x20)
            name += c;

    if (std::size_t const room = MaxPlaceLabelBytes > label.size() ? MaxPlaceLabelBytes - label.size() : 0;
        name.size() > room)
    {
        std::size_t const space = name.rfind(' ', room);
        name.resize(space != std::string::npos && space >= room / 2 ? space : room);
    }

    label += name;

    std::string marker(Trim(ZoneCoordinates(zoneId, x, y)));
    if (marker.size() < 4)
        marker = Acore::StringFormat("[[loc:{}:0:0]]", zoneId);

    return marker.substr(0, marker.size() - 2) + ":" + label + "]]";
}

// The waypoint a row starts with when its point is on the player's map (see NearbyPlace).
std::string Waypoint(Player* player, SpawnPoint const& point)
{
    if (!player || !OnPlayersLand(player, point.Map, point.X, point.Y))
        return {};

    uint32 zoneId = 0;
    uint32 areaId = 0;
    sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, point.Map, point.X, point.Y, point.Z);
    std::string const part = SurroundingZone(point.Map, point.X, point.Y, zoneId);
    return NearbyPlace(zoneId, areaId, point.X, point.Y, player->GetDistance(point.X, point.Y, point.Z),
        CompassDirection(point.X - player->GetPositionX(), point.Y - player->GetPositionY()), part);
}

// The "where" part of a row. On the player's map the waypoint in front of the row says it, so
// this is empty (or "193 yd SW" in the rare place no waypoint can be made for). On another map
// it is the place as a clickable location (or its name when it has no map position).
std::string Where(Player* player, SpawnPoint const& point)
{
    if (player && OnPlayersLand(player, point.Map, point.X, point.Y))
        return !Waypoint(player, point).empty() ? std::string()
            : Dim(Acore::StringFormat("{:.0f} yd {}", player->GetDistance(point.X, point.Y, point.Z),
                ShortDirection(CompassDirection(point.X - player->GetPositionX(), point.Y - player->GetPositionY()))));

    return PlaceTextLink(PlaceText(point));
}

// "Zone (Area) [[loc:...]]" as one link that shows the place's name; its coordinates are in the tooltip.
std::string PlaceTextLink(std::string const& place)
{
    std::size_t const marker = place.find(" [[loc:");
    if (marker == std::string::npos)
        return Dim(place);

    // A name too long for the label keeps the part of the zone, which says more than the zone:
    // "Grom'gol Base Camp", not "Stranglethorn Vale (Grom'gol Base Camp" cut before its bracket.
    std::string name = place.substr(0, marker);
    if (name.size() > MaxPlaceLabelBytes && name.back() == ')')
        if (std::size_t const open = name.find(" ("); open != std::string::npos)
        {
            // The shorter of the two: the zone when its part has the long name.
            std::string const part = name.substr(open + 2, name.size() - open - 3);
            name = part.size() <= open ? part : name.substr(0, open);
        }

    std::string label;
    for (char const c : name.substr(0, MaxPlaceLabelBytes))
        if (c != ':' && c != '[' && c != ']' && c != '^' && c != '|' && c != '\n')
            label += c;

    std::string const link = place.substr(marker + 1);
    return label.empty() ? link : link.substr(0, link.size() - 2) + ":" + label + "]]";
}

// A top-level zone by area id or English name; several areas can share a name, a zone wins.
// An area by id or English name, exactly the one named: a zone, or a town or other part of one.
AreaTableEntry const* FindArea(std::string_view text)
{
    AreaTableEntry const* area = nullptr;
    uint32 areaId = 0;
    if (ParseId(Trim(text), areaId))
        area = sAreaTableStore.LookupEntry(areaId);
    else
    {
        // Several areas can share a name. "Dire Maul" is both the instance and the part of Feralas
        // around its entrance, and a guide addon standing there sends that name with coordinates on
        // the Feralas map. So an area in the open world beats an instance, and among those a zone
        // beats a part of a zone.
        std::string const wanted = ToLower(Trim(text));
        int best = 0;
        for (uint32 i = 0; i < sAreaTableStore.GetNumRows(); ++i)
        {
            AreaTableEntry const* entry = sAreaTableStore.LookupEntry(i);
            if (!entry || !entry->area_name[LOCALE_enUS] || ToLower(entry->area_name[LOCALE_enUS]) != wanted)
                continue;

            int const score = (IsOpenWorldMap(entry->mapid) ? 2 : 0) + (entry->zone ? 0 : 1) + 1;
            if (score > best)
            {
                best = score;
                area = entry;
            }
        }
    }

    return area;
}

// The zone an area name stands for: the client only has maps for zones without a parent, so a
// part of a zone is answered with its zone.
AreaTableEntry const* FindZone(std::string_view text)
{
    AreaTableEntry const* area = FindArea(text);
    if (area)
        return area->zone ? sAreaTableStore.LookupEntry(area->zone) : area;

    // "Stormwind" for Stormwind City, "Barrens" for The Barrens: the one zone whose name starts
    // with the words given, or is them after "The".
    std::string const wanted = ToLower(Trim(text));
    if (wanted.size() < 4)
        return nullptr;

    AreaTableEntry const* only = nullptr;
    for (uint32 i = 0; i < sAreaTableStore.GetNumRows(); ++i)
    {
        AreaTableEntry const* entry = sAreaTableStore.LookupEntry(i);
        if (!entry || entry->zone || !entry->area_name[LOCALE_enUS] || !IsOpenWorldMap(entry->mapid))
            continue;

        std::string const name = ToLower(entry->area_name[LOCALE_enUS]);
        if (name.compare(0, wanted.size(), wanted) != 0 && name != "the " + wanted)
            continue;

        if (only)
            return nullptr; // more than one: not for the server to pick

        only = entry;
    }

    return only;
}

// True when the point lies on that zone's map sheet. A rectangle test: cheap, and good enough to
// sort spawns into zones without asking the terrain.
bool IsInZoneRectangle(uint32 zoneId, float x, float y)
{
    float const worldX = x;
    MapToZone(x, y, zoneId);
    return x != worldX && x >= 0.0f && x <= 100.0f && y >= 0.0f && y <= 100.0f;
}

// Whether the zone has a map sheet with a size. Dalaran, The Nexus and Utgarde Keep have one that is
// all zeros in the game data (their map is drawn from another table), and some zones have none: the
// rectangle test then turns every point away.
bool ZoneHasRectangle(uint32 zoneId)
{
    // The core keeps the sheets to itself: asked through two opposite corners of the sheet, which
    // come back unchanged for a zone without one and as the same point for a sheet without a size.
    float left = 0.0f;
    float top = 0.0f;
    float right = 100.0f;
    float bottom = 100.0f;
    ZoneToMap(left, top, zoneId);
    ZoneToMap(right, bottom, zoneId);
    return left != right && top != bottom && (left != 0.0f || top != 0.0f || right != 100.0f || bottom != 100.0f);
}

// The cheap test to run in front of asking the terrain which zone a point is in: false only when the
// point surely lies outside the zone. A zone without a usable rectangle lets every point through, and
// the terrain test that follows decides alone.
bool MayBeInZone(uint32 zoneId, float x, float y)
{
    return !ZoneHasRectangle(zoneId) || IsInZoneRectangle(zoneId, x, y);
}

// One creature from an id or a name. `accept` narrows which templates qualify. Returns nullptr and
// fills `problem` with what to tell the model when nothing or too much matches.
template <typename Accept>
CreatureTemplate const* ResolveNpc(std::string_view query, Accept&& accept, char const* what, std::string& problem)
{
    uint32 id = 0;
    if (ParseIdQuery(query, id))
    {
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(id);
        if (!creature)
            problem = IdMiss("NPC", id);

        return creature;
    }

    std::string const lowered = ToLower(query);
    if (lowered.size() < 3)
    {
        problem = Miss("Give an NPC id or at least three characters of its name.");
        return nullptr;
    }

    std::vector<NameMatch> matches;
    std::vector<NameMatch> others; // found by name, but not a `what`
    for (auto const& [entry, creature] : *sObjectMgr->GetCreatureTemplates())
        MatchName(creature.Name, lowered, entry, accept(creature) ? matches : others);

    if (matches.empty() && !others.empty())
    {
        std::size_t total = 0;
        KeepBest(others, total);
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(others[0].Id);
        problem = Acore::StringFormat("npc:{} {} exists, but it is not a {}. Say that; lookup_npc tells where it is.",
            others[0].Id, creature ? creature->Name : std::string(query), what);
        return nullptr;
    }

    if (matches.empty())
    {
        problem = NameMiss(what, query);
        return nullptr;
    }

    std::size_t total = 0;
    KeepBest(matches, total);
    if (matches.size() > 1 && !(matches[0].Rank == 0 && matches[1].Rank != 0))
    {
        problem = Acore::StringFormat("{} {}s match \"{}\". Call again with the id of the one you mean:\n", total,
            what, query);
        for (NameMatch const& match : matches)
            if (CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(match.Id))
                problem += "- " + NpcDetails(*creature);

        return nullptr;
    }

    return sObjectMgr->GetCreatureTemplate(matches[0].Id);
}

// ---------------------------------------------------------------------------------------------
// find_quests: quests the player could pick up
// ---------------------------------------------------------------------------------------------

std::string QuestTags(Quest const& quest)
{
    std::string tags;
    if (quest.IsDaily())
        tags += ", daily";
    else if (quest.IsWeekly())
        tags += ", weekly";
    else if (quest.IsRepeatable())
        tags += ", repeatable";

    switch (quest.GetType())
    {
        case QUEST_TYPE_ELITE:   tags += ", elite"; break;
        case QUEST_TYPE_DUNGEON: tags += ", dungeon"; break;
        case QUEST_TYPE_RAID:    tags += ", raid"; break;
        case QUEST_TYPE_HEROIC:  tags += ", heroic dungeon"; break;
        case QUEST_TYPE_PVP:     tags += ", PvP"; break;
        default:                 break;
    }

    if (quest.GetSuggestedPlayers() > 1)
        tags += Acore::StringFormat(", meant for {} players", quest.GetSuggestedPlayers());

    return tags;
}

// "Which of my quests is nearest": the quests in the log, ordered by how far the next thing to do
// is. For a finished quest that is where it is handed in; otherwise the nearest creature or object
// it still asks for, and failing that (items to collect) the hand-in.
bool IsInZone(AreaTableEntry const& zone, SpawnPoint const& point, std::string* area);

// The creature to send the character to for an item: one it can attack, with a place in the world.
// The nearest on the character's own land among those that drop it at least a quarter as often as
// the best does; with none there, the one that drops it most often. 0 when none.
// (Highest chance alone named a Bloodmyst Isle spider for a Ghostlands quest, and the Alliance's
// own general for an Alliance character.)
uint32 BestDropper(uint32 itemId, Player* player)
{
    SourceIndex const& index = Sources();
    std::vector<uint32> const references = ReferencesContaining(index, itemId);
    FactionTemplateEntry const* const own = player ? player->GetFactionTemplateEntry() : nullptr;
    std::vector<std::pair<uint32, float>> droppers;
    float bestChance = -1.0f;
    for (auto const& [lootId, drop] : CollectDrops(index, LOOT_KIND_CREATURE, itemId, references))
    {
        auto const owners = index.Owners[LOOT_KIND_CREATURE].find(lootId);
        if (owners == index.Owners[LOOT_KIND_CREATURE].end())
            continue;

        for (uint32 const entry : owners->second)
        {
            if (!HasSpawn(entry))
                continue;

            CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
            FactionTemplateEntry const* faction = creature ? sFactionTemplateStore.LookupEntry(creature->faction) : nullptr;
            if (faction && own && faction->IsFriendlyTo(*own))
                continue;

            droppers.emplace_back(entry, drop.Chance);
            bestChance = std::max(bestChance, drop.Chance);
        }
    }

    uint32 best = 0;
    float bestDistance = 1.0e9f;
    float topChance = -1.0f;
    for (auto const& [entry, chance] : droppers)
    {
        float const distance = chance * 4.0f >= bestChance ? CreaturePlace(entry).Distance : 1.0e9f;
        if (distance < bestDistance || (distance == bestDistance && bestDistance >= 1.0e9f && chance > topChance))
        {
            best = entry;
            bestDistance = distance;
            topChance = chance;
        }
    }

    return best;
}

std::string QuestLogNearest(Player* player, AreaTableEntry const* zone = nullptr)
{
    // Whether something stands in the zone asked about ("which quests do I have in Tanaris").
    auto const stands = [zone](SpawnsByEntry const& spawns, uint32 entry)
    {
        auto const found = spawns.find(entry);
        return zone && found != spawns.end() && std::any_of(found->second.begin(), found->second.end(),
            [zone](SpawnPoint const& point) { return IsInZone(*zone, point, nullptr); });
    };

    struct Step
    {
        float       Distance = 1.0e9f;
        uint32      Quest = 0;
        std::string What;  // "kill npc:1 Name", "hand in to npc:2 Name"
        std::string Link;  // [[npc:1]]
        RowPlace    Place;
        bool        Ready = false;
        std::string Role;  // what the linked NPC or object is to the quest: "kill", "from", "hand in to"
        std::string Count; // how far that objective is: "3/10"
        bool        HandIn = false; // the link is the NPC that takes the quest, not something it asks for
        bool        InZone = false; // something of it (a target, its hand-in) is in the zone asked about
    };

    std::vector<Step> steps;
    std::size_t inLog = 0;
    for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
    {
        uint32 const questId = player->GetQuestSlotQuestId(slot);
        Quest const* quest = questId ? sObjectMgr->GetQuestTemplate(questId) : nullptr;
        if (!quest)
            continue;

        Step step;
        step.Quest = questId;
        step.Ready = player->GetQuestStatus(questId) == QUEST_STATUS_COMPLETE;
        // Every objective still open, not only the nearest one: Harpies Threaten asks for four kinds of
        // harpy, and "it needs 7 Bloodfury Slayers" was a quarter of it.
        std::vector<std::string> left;
        if (!step.Ready)
        {
            auto const progress = player->getQuestStatusMap().find(questId);
            for (uint8 i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
            {
                int32 const target = quest->RequiredNpcOrGo[i];
                if (!target || (progress != player->getQuestStatusMap().end()
                                && progress->second.CreatureOrGOCount[i] >= quest->RequiredNpcOrGoCount[i]))
                    continue;

                RowPlace const place = target > 0 ? CreaturePlace(target) : ObjectPlace(-target);
                step.InZone = step.InZone || (target > 0 ? stands(CreatureSpawns(), static_cast<uint32>(target))
                                                         : stands(ObjectSpawns(), static_cast<uint32>(-target)));
                uint32 const have = progress != player->getQuestStatusMap().end()
                    ? progress->second.CreatureOrGOCount[i] : 0;
                left.push_back(Acore::StringFormat("{} ({} of {})",
                    target > 0 ? NpcRef(target) : Acore::StringFormat("object:{}", -target), have,
                    quest->RequiredNpcOrGoCount[i]));
                if (place.Distance >= step.Distance)
                    continue;

                step.Distance = place.Distance;
                step.Place = place;
                step.What = Acore::StringFormat("in progress, it still asks for {} ({} of {} so far)",
                    target > 0 ? NpcRef(target) : Acore::StringFormat("object:{}", -target), have,
                    quest->RequiredNpcOrGoCount[i]);
                step.Link = target > 0 ? Acore::StringFormat("[[npc:{}]]", target)
                                       : Acore::StringFormat("[[object:{}]]", -target);
                // Something to fight when it is no friend of the character; else someone to go to.
                CreatureTemplate const* wanted = target > 0 ? sObjectMgr->GetCreatureTemplate(target) : nullptr;
                FactionTemplateEntry const* theirs = wanted ? sFactionTemplateStore.LookupEntry(wanted->faction) : nullptr;
                // An NPC that talks, trades or gives quests is no kill target either, whatever its faction says
                // ("kill [Moxie Steelgrille] 0/10" for the goblin the quest sends the player to).
                step.Role = target < 0 ? "at"
                    : (wanted && wanted->npcflag)
                        || (theirs && player->GetFactionTemplateEntry()
                            && theirs->IsFriendlyTo(*player->GetFactionTemplateEntry()))
                        ? "go to" : "kill";
                step.Count = Acore::StringFormat("{}/{}", have, quest->RequiredNpcOrGoCount[i]);
            }
        }

        // An item it still has to collect: the nearest vendor that sells it to this character, else
        // the creature to kill for it.
        if (!step.Ready)
            for (uint8 i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; ++i)
            {
                uint32 const item = quest->RequiredItemId[i];
                uint32 const have = item ? player->GetItemCount(item, true) : 0;
                if (!item || have >= quest->RequiredItemCount[i])
                    continue;

                uint32 seller = 0;
                float sellerDistance = 1.0e9f;
                if (auto const sold = VendorsByItem().find(item); sold != VendorsByItem().end())
                    for (uint32 const entry : sold->second)
                    {
                        if (!sObjectMgr->GetCreatureTemplate(entry) || !HasSpawn(entry) || VendorGate(entry, item).Unmet
                            || NpcBarOf(entry, player).OtherSide)
                            continue;

                        float const distance = CreaturePlace(entry).Distance;
                        if (!seller || distance < sellerDistance)
                        {
                            seller = entry;
                            sellerDistance = distance;
                        }
                    }

                uint32 const dropper = seller ? seller : BestDropper(item, player);
                if (!dropper)
                    continue;

                RowPlace const place = CreaturePlace(dropper);
                step.InZone = step.InZone || stands(CreatureSpawns(), dropper);
                left.push_back(Acore::StringFormat("{} ({} of {})", ItemRef(item), have, quest->RequiredItemCount[i]));
                if (place.Distance >= step.Distance && !step.What.empty())
                    continue;

                step.Distance = place.Distance;
                step.Place = place;
                step.What = Acore::StringFormat("in progress, it still needs {} {} {} ({} of {} so far)", ItemRef(item),
                    seller ? "sold by" : "from", NpcRef(dropper), have, quest->RequiredItemCount[i]);
                step.Link = Acore::StringFormat("[[npc:{}]]", dropper);
                // The item in the row too: "loot from [Sunscale Lashtail] (0/12)" did not say what.
                step.Role = Acore::StringFormat(seller ? "buy [[item:{}]] from" : "loot [[item:{}]] from", item);
                step.Count = Acore::StringFormat("{}/{}", have, quest->RequiredItemCount[i]);
            }

        if (left.size() > 1)
        {
            std::string all;
            for (std::string const& one : left)
                all += (all.empty() ? "" : ", ") + one;

            // Only after a step was found: on its own it hid the fallback that names the hand-in.
            if (!step.What.empty())
                step.What += Acore::StringFormat("; all {} things it still asks for: {}", left.size(), all);
        }

        uint32 const taker = FirstQuestNpc(sObjectMgr->GetCreatureQuestInvolvedRelationMap(), questId);
        step.InZone = step.InZone || (taker && stands(CreatureSpawns(), taker));
        if (step.What.empty())
            if (uint32 const ender = taker)
            {
                // A quest that is not finished is not sorted by its hand-in: that would send the
                // character to an NPC it has nothing for yet.
                step.Place = CreaturePlace(ender);
                // Finished, but the NPC that takes it belongs to a world event that is not running (a
                // Pilgrim's Bounty quest carried into December): it is not something to hand in now.
                uint16 const away = step.Ready && !HasSpawn(ender) ? EventKeepingAway(true, ender) : 0;
                if (away)
                    step.Ready = false;

                step.Distance = step.Ready ? step.Place.Distance : 9.0e8f;
                step.What = (away ? "finished, but it cannot be handed in now: the NPC that takes it is only there during "
                                        + EventWhen(away) + "; it is "
                    : step.Ready ? std::string("READY: hand it in to ")
                                 : std::string("in progress, NOT ready; what it asks for has no fixed place in the data "
                                               "(lookup_quest has the details); later it is handed in to "))
                    + NpcRef(ender);
                step.Link = Acore::StringFormat("[[npc:{}]]", ender);
                step.Role = step.Ready ? "hand in to" : "hand in later to"; // not done yet: nothing to hand in now
                step.HandIn = true;
            }

        // Handed in at an object (a book, a crate), or to nobody the data knows: still said as ready.
        if (step.What.empty())
        {
            uint32 const object = FirstQuestNpc(sObjectMgr->GetGOQuestInvolvedRelationMap(), questId);
            GameObjectTemplate const* thing = object ? sObjectMgr->GetGameObjectTemplate(object) : nullptr;
            if (thing)
            {
                step.Place = ObjectPlace(object);
                step.Distance = step.Ready ? step.Place.Distance : 9.0e8f;
                step.InZone = step.InZone || stands(ObjectSpawns(), object);
                step.Link = Acore::StringFormat("[[object:{}]]", object);
                step.Role = step.Ready ? "hand in at" : "hand in later at";
                step.HandIn = true;
            }

            std::string const where = thing ? Acore::StringFormat("the object \"{}\"", thing->name)
                                            : std::string("someone the data does not name");
            step.What = step.Ready ? "READY: hand it in at " + where
                                   : "in progress, NOT ready; what it asks for has no fixed place in the data "
                                     "(lookup_quest has the details); later it is handed in at " + where;
        }

        ++inLog;
        if (!zone || step.InZone)
            steps.push_back(std::move(step));
    }

    if (!inLog)
        return "Verdict (worked out by the server): the character's quest log is empty: it has no quests at all. Say "
               "that first. (find_quests without in_log lists quests it can pick up.)\n";

    if (steps.empty())
        return Acore::StringFormat("None of the {} quests in the character's log has a target or a hand-in in {}. Say "
            "that; find_quests with in_log and no zone lists them all.", inLog, zone->area_name[LOCALE_enUS]);

    // What can be handed in comes first, then by how near the next thing to do is.
    std::stable_sort(steps.begin(), steps.end(), [](Step const& a, Step const& b)
    {
        return a.Ready != b.Ready ? a.Ready : a.Distance < b.Distance;
    });
    std::size_t const ready = static_cast<std::size_t>(std::count_if(steps.begin(), steps.end(),
        [](Step const& step) { return step.Ready; }));
    std::string out = Acore::StringFormat("The {} quests in the character's log{}: the ones ready to hand in first, "
        "then by how near the next thing to do is (\"elsewhere\" is on another continent or inside a dungeon):\n",
        steps.size(), zone ? Acore::StringFormat(" (of {}) with a target or a hand-in in {}", inLog,
                                 zone->area_name[LOCALE_enUS])
                           : std::string(", wherever they are"));
    // In the verdict row a zone filter is named: "your one quest" over a log of nine read as the whole log.
    std::string const inZone = zone ? Acore::StringFormat(" in {}", zone->area_name[LOCALE_enUS]) : std::string();
    // Which quest has the nearest thing to do, said by the server: "which of my quests is closest" got the list
    // in order and no word on which one it was.
    std::string nearestSaid;
    {
        Step const* nearest = nullptr;
        for (Step const& step : steps)
            if (step.Place.Distance < 1.0e8f && (!nearest || step.Place.Distance < nearest->Place.Distance))
                nearest = &step;

        if (nearest && steps.size() > 1)
            nearestSaid = Acore::StringFormat(" The nearest thing to do is for [[quest:{}]].", nearest->Quest);
    }
    // Two lists when both kinds are there: an answer that shows every quest ready to hand in is whole,
    // and the quests still in progress are not "more" of it ("18 more not shown" under the hand-ins).
    // The verdict first, with a row of its own: "which can I hand in" is answered by it, and under the
    // lists it was left to the model's sentence.
    out += ready ? Acore::StringFormat("Verdict (worked out by the server): {} of the {} quests can be handed "
                       "in now (the first {} listed); the others are still in progress.{}\n", ready, steps.size(), ready,
                       DisplayRow("You can hand in " + Good(ready == steps.size() ? Acore::StringFormat("all {} of your quests", ready)
                               : Acore::StringFormat("{} of your {} quests", ready, steps.size()))
                           + inZone + (ready == steps.size() ? " now." : ready + 1 == steps.size()
                               ? " now; the other is still in progress." : " now; the others are still in progress.")
                           + nearestSaid))
                 : Acore::StringFormat("Verdict (worked out by the server): none of the {} quests is ready to "
                       "hand in; all are still in progress.{}\n", steps.size(),
                       DisplayRow(Warn(steps.size() == 1 ? std::string("Your one quest") : Acore::StringFormat("None of your {} quests", steps.size()))
                           + inZone + (steps.size() == 1 ? " is not ready to hand in yet." : " is ready to hand in yet; all are in progress.")
                           + nearestSaid));
    bool const twoLists = ready && ready < steps.size();
    bool progressSaid = false;
    if (twoLists)
        out += "Ready to hand in:\n";

    for (Step const& step : steps)
    {
        if (twoLists && !step.Ready && !progressSaid)
        {
            progressSaid = true;
            out += "Still in progress:\n";
        }

        Quest const* quest = sObjectMgr->GetQuestTemplate(step.Quest);
        bool const near = step.Place.Distance < 1.0e8f;
        out += Acore::StringFormat("- quest:{} {}: {}, {}{}\n", step.Quest, quest->GetTitle(),
            step.What.empty() ? "no place is known for it" : step.What,
            near ? Acore::StringFormat("{:.0f} yards away", step.Place.Distance) : std::string("elsewhere"),
            // The row as a sentence: "[A Helping Hand] is ready: hand it in to [Architect Nemos]." A far quest
            // names its place ("in <Forest Song>"); a near one has it behind the quest's link.
            DisplayRow(SentenceRow(step.Place.Way, Acore::StringFormat("[[quest:{}]]", step.Quest),
                (step.Ready ? "is " + Good("ready") + (step.Link.empty() ? std::string(" to hand in")
                        : ": hand it in " + (step.Role.rfind("hand in ", 0) == 0 ? step.Role.substr(8) : std::string("to")) + " " + step.Link)
                    : step.Link.empty() || step.Role.empty()
                        ? (step.Link.empty() ? std::string("is in progress") : ": " + step.Link)
                        : ": " + step.Role + " " + step.Link)
                    + (step.Ready || step.Count.empty() ? std::string() : " (" + Dim(step.Count) + ")")
                    + (near ? std::string() : step.Place.Where.empty() ? std::string(", elsewhere") : InPlace(step.Place.Where)))));
    }

    return out;
}

// A place as a link that shows its name, never the arrow with a distance from the asker: for
// answers about someone else, where "from you" means nothing.
std::string PlaceLink(SpawnPoint const& point)
{
    uint32 zoneId = 0;
    uint32 areaId = 0;
    sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, point.Map, point.X, point.Y, point.Z);
    std::string const part = SurroundingZone(point.Map, point.X, point.Y, zoneId);
    std::string const area = part.empty() ? AreaName(areaId) : part;
    return LabelledPlace(zoneId, point.X, point.Y, area.empty() ? AreaName(zoneId) : area);
}

std::string PlaceLinkAt(uint32 map, float x, float y, float z)
{
    return PlaceLink(SpawnPoint{ map, x, y, z });
}

// Whether an NPC's faction is hostile to one side's players.
bool HostileToSide(uint32 factionTemplate, bool alliance)
{
    FactionTemplateEntry const* faction = sFactionTemplateStore.LookupEntry(factionTemplate);
    return faction && (alliance ? faction->IsHostileToAlliancePlayers() : (faction->hostileMask & FACTION_MASK_HORDE) != 0);
}

// "alliance" / "horde" from an argument; the asker's own side when it says neither.
bool SideArgument(Player* player, nlohmann::json const& arguments, bool& stated)
{
    std::string const side = ToLower(Trim(StringArgument(arguments, "for_faction")));
    stated = side == "alliance" || side == "horde";
    return stated ? side == "alliance" : player->GetTeamId() == TEAM_ALLIANCE;
}

// The quests of a zone for someone else than the asker: a character of a stated level and side.
// Level and side are checked; the asker's own progress (done, in the log, earlier quests) and
// class are not, since they are not that character's.
std::string QuestsForOther(Player* player, AreaTableEntry const* zone, uint32 level, bool alliance, uint8 cls = 0)
{
    if (!zone)
        return Miss("Give the zone as well: quests for another level or faction are listed for one zone.");

    uint32 const grayLevel = Acore::XP::GetGrayLevel(static_cast<uint8>(std::min<uint32>(level, 80)));
    uint32 const sideMask = alliance ? 1101u : 690u;
    struct Line
    {
        int32       Level;
        std::string Title;
        std::string Text;
    };

    std::vector<Line> lines;
    std::unordered_set<std::string> titles;
    std::size_t tooHigh = 0;
    uint32 lowestAbove = 255;
    auto const consider = [&](QuestRelations const* relations, SpawnsByEntry const& spawns, bool object)
    {
        for (auto const& [giver, questId] : *relations)
        {
            Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
            auto const places = spawns.find(giver);
            if (!quest || places == spawns.end() || IsPlaceholderName(ToLower(quest->GetTitle())))
                continue;

            SpawnPoint const* where = nullptr;
            for (SpawnPoint const& point : places->second)
                if (IsInZone(*zone, point, nullptr))
                {
                    where = &point;
                    break;
                }

            if (!where)
                continue;

            if (!object)
                if (CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(giver);
                    !creature || HostileToSide(creature->faction, alliance))
                    continue;

            // Class quests only for the class asked about.
            if ((quest->GetAllowableRaces() && !(quest->GetAllowableRaces() & sideMask))
                || (quest->GetRequiredClasses() && (!cls || !(quest->GetRequiredClasses() & (1u << (cls - 1))))))
                continue;

            int32 const questLevel = quest->GetQuestLevel();
            if (quest->GetMinLevel() > level)
            {
                ++tooHigh;
                lowestAbove = std::min<uint32>(lowestAbove, quest->GetMinLevel());
                continue;
            }

            if (questLevel > 0 && static_cast<uint32>(questLevel) <= grayLevel)
                continue;

            if (!titles.insert(quest->GetTitle()).second)
                continue;

            // A quest that follows another cannot be taken by someone just arriving: said, and listed
            // after the ones that start a chain or stand alone.
            bool const followUp = quest->GetPrevQuestId() > 0;
            lines.push_back({ questLevel + (followUp ? 1000 : 0), quest->GetTitle(), Acore::StringFormat("- quest:{} {} "
                "(level {}, requires level {}{}) from {}, {}{}\n", questId, quest->GetTitle(),
                questLevel > 0 ? std::to_string(questLevel) : "scales", quest->GetMinLevel(),
                followUp ? ", and an earlier quest first" : "",
                object ? "an object" : NpcRef(giver), PlaceText(*where),
                DisplayRow(OfferRow({}, questId, object, giver, PlaceLink(*where),
                    questLevel > 0 ? Dim(Acore::StringFormat("level {}", questLevel)) : std::string(),
                    { followUp ? Warn("needs an earlier quest") : std::string(),
                      alliance != (player->GetTeamId() == TEAM_ALLIANCE) ? Warn(alliance ? "Alliance" : "Horde")
                                                                         : std::string() }))) });
        }
    };
    consider(sObjectMgr->GetCreatureQuestRelationMap(), CreatureSpawns(), false);
    consider(sObjectMgr->GetGOQuestRelationMap(), ObjectSpawns(), true);

    char const* const side = alliance ? "Alliance" : "Horde";
    if (lines.empty())
        return Acore::StringFormat("Verdict (worked out by the server): no quest given in {} is for a level {} {} "
            "character{}. Say that.\n", zone->area_name[LOCALE_enUS], level, side,
            tooHigh ? Acore::StringFormat(": {} need a higher level, the lowest level {}", tooHigh, lowestAbove)
                    : std::string(" (none for that side, or all far below that level)"));

    // The ones nearest to the level asked about first: only the first few can be shown.
    std::sort(lines.begin(), lines.end(), [level](Line const& a, Line const& b)
    {
        // (1000 was added to the level of a follow-up quest: those come after the others.)
        if ((a.Level >= 1000) != (b.Level >= 1000))
            return a.Level < 1000;

        int32 const offA = std::abs(a.Level % 1000 - static_cast<int32>(level));
        int32 const offB = std::abs(b.Level % 1000 - static_cast<int32>(level));
        return offA != offB ? offA < offB : a.Level != b.Level ? a.Level > b.Level : a.Title < b.Title;
    });
    constexpr std::size_t MaxListed = 30;
    std::string out = Acore::StringFormat("{} quests given in {} that a level {} {} character can be given, the ones "
        "closest to that level first{}. This was asked about SOMEONE ELSE than the asker: only that level and side{} are "
        "checked, not the asker's own progress or earlier quests in a chain.\n", lines.size(),
        zone->area_name[LOCALE_enUS], level, side,
        lines.size() > MaxListed ? Acore::StringFormat(" (the first {})", MaxListed) : std::string(),
        cls ? " and the class " + ClassNameOf(cls) + " (its class quests are included)"
            : std::string(" (no class was given: class quests are left out)"));
    // The row that says whom the list is for names the side: the same tag on every quest under it is noise.
    if (ActiveRows)
    {
        ActiveRows->DropPart(LookupFirstRow, Warn("Alliance"));
        ActiveRows->DropPart(LookupFirstRow, Warn("Horde"));
    }

    out += Acore::StringFormat("Verdict (worked out by the server): these quests are for a level {} {} character{}, not "
        "for the asker.{}\n", level, side, cls ? " (" + ClassNameOf(cls) + ")" : std::string(),
        DisplayRow(Acore::StringFormat("These quests are for a level {} {} {}.", level, side,
            cls ? ClassNameOf(cls) : std::string("character"))));
    ListTotal = lines.size();
    for (std::size_t i = 0; i < std::min(lines.size(), MaxListed); ++i)
        out += lines[i].Text;

    return out;
}

std::string HolidayFacts(HolidayMatch const& holiday);
std::string FindQuestsOf(Player* player, nlohmann::json const& arguments);

// The quests to pick up; asked about a zone, with a word on the character's own quests there. "Do I have any
// quests in Tanaris" was answered with the quests on offer there, because the list never said that it is not
// the character's log.
std::string FindQuests(Player* player, nlohmann::json const& arguments)
{
    std::string out = FindQuestsOf(player, arguments);
    std::string const zoneName = StringArgument(arguments, "zone");
    AreaTableEntry const* zone = zoneName.empty() ? nullptr : FindZone(zoneName);
    if (!zone || BoolArgument(arguments, "in_log") || !StringArgument(arguments, "holiday").empty()
        || !StringArgument(arguments, "for_level").empty() || !StringArgument(arguments, "for_faction").empty())
        return out;

    // The log's own lookup, read for its first line only and without entries of its own.
    RowBook* const rows = ActiveRows;
    ActiveRows = nullptr;
    bool const missed = LastLookupMissed;
    std::string const log = QuestLogNearest(player, zone);
    LastLookupMissed = missed;
    ActiveRows = rows;
    std::string const first = log.substr(0, log.find('\n'));
    return Acore::StringFormat("NOT the character's own quests: the list below is what can be PICKED UP in {}. About its "
        "own quests there, from its log: {} (for those entries call again with in_log true and this zone.)\n",
        zone->area_name[LOCALE_enUS], first) + out;
}

std::string FindQuestsOf(Player* player, nlohmann::json const& arguments)
{
    // The quests of a holiday ("quests for Love is in the Air"): with its facts, since they exist only while it runs.
    if (std::string const asked = StringArgument(arguments, "holiday"); !asked.empty())
    {
        HolidayMatch const holiday = FindHoliday(asked);
        if (holiday.Events.empty())
            return Miss(Acore::StringFormat("No holiday or world event is called \"{}\".", asked));

        if (std::string const facts = HolidayFacts(holiday); !facts.empty())
            return facts;
    }

    if (BoolArgument(arguments, "in_log"))
    {
        std::string const inZone = StringArgument(arguments, "zone");
        return QuestLogNearest(player, inZone.empty() ? nullptr : FindZone(inZone));
    }

    std::string const zoneText = StringArgument(arguments, "zone");
    bool const includeTrivial = BoolArgument(arguments, "include_low_level");
    uint32 const minLevel = UIntArgument(arguments, "min_level", 0);
    uint32 const maxLevel = UIntArgument(arguments, "max_level", 0);
    std::string const order = ToLower(Trim(StringArgument(arguments, "sort")));
    AreaTableEntry const* zone = zoneText.empty() ? nullptr : FindZone(zoneText);
    if (!zoneText.empty() && !zone)
        return Miss(Acore::StringFormat("No zone is called \"{}\". Use the English zone name, or leave zone out to "
                                   "search around the player.", zoneText));

    // Asked about another character: a stated level or side.
    {
        bool sideStated = false;
        bool alliance = SideArgument(player, arguments, sideStated);
        uint32 const forLevel = UIntArgument(arguments, "for_level", 0);
        // No side stated and the zone is one side's home ground ("quests in Westfall for a level 15"
        // asked by an orc): the zone's own side is meant.
        if (forLevel && !sideStated && zone && (zone->team == AREATEAM_ALLY || zone->team == AREATEAM_HORDE))
            alliance = zone->team == AREATEAM_ALLY;

        if (forLevel || (sideStated && alliance != (player->GetTeamId() == TEAM_ALLIANCE)))
        {
            uint8 cls = 0;
            std::string const forClass = ToLower(Trim(StringArgument(arguments, "for_class")));
            for (uint8 candidate = 1; candidate < MAX_CLASSES; ++candidate)
                if (!forClass.empty() && ToLower(ClassNameOf(candidate)) == forClass)
                    cls = candidate;

            return QuestsForOther(player, zone, forLevel ? forLevel : player->GetLevel(), alliance, cls);
        }
    }

    if (!zone && !IsOpenWorldMap(player->GetMapId()))
        return "The player is inside an instance; give a zone name to list quests there.";

    struct Offer
    {
        float      Distance = 0.0f;
        uint32     Giver = 0;
        bool       Object = false;
        SpawnPoint Where;
    };

    uint32 const grayLevel = Acore::XP::GetGrayLevel(player->GetLevel());
    std::map<uint32, Offer> offers;       // quest id -> its nearest giver
    // Quests given here that the character cannot take now (done, in its log, too high or too low,
    // another class or faction, a holiday that is not running), with their nearest giver. They are
    // what the answer falls back on when nothing can be taken: "none" is not an answer to "which
    // quests are there".
    std::map<uint32, Offer> others;
    std::unordered_set<uint32> outOfRange; // outside the quest levels the caller asked for
    std::unordered_set<uint32> hostileOnly; // in `others` only because the giver seen is of the other faction
    auto const consider = [&](QuestRelations const* relations, SpawnsByEntry const& spawns, bool object)
    {
        for (auto const& [giver, questId] : *relations)
        {
            if (outOfRange.count(questId))
                continue;

            auto const places = spawns.find(giver);
            if (places == spawns.end())
                continue;

            // A giver friendly to both sides stands at both sides' towns (the Wonderform Operator outside
            // Ironforge and outside Orgrimmar): the spawn in the other side's camp is not where to go.
            CreatureTemplate const* giverTemplate = object ? nullptr : sObjectMgr->GetCreatureTemplate(giver);
            // An object (the Winter Veil gifts under the tree in Ironforge and in Orgrimmar) takes no side either.
            bool const bothSides = object || (giverTemplate && !HostileToSide(giverTemplate->faction, true)
                && !HostileToSide(giverTemplate->faction, false));
            SpawnPoint const* best = nullptr;
            float bestDistance = 0.0f;
            for (SpawnPoint const& point : places->second)
            {
                if (zone ? (point.Map != zone->mapid || !MayBeInZone(zone->ID, point.X, point.Y))
                         : !OnPlayersLand(player, point.Map, point.X, point.Y))
                    continue;

                if (bothSides && InOtherSideTown(player, point.Map, point.X, point.Y, point.Z))
                    continue;

                // Or in the other side's home zone (Captain Grayson's ghost at the Westfall lighthouse
                // gave "Keeper of the Flame" to a tauren: an Alliance zone, nobody around him).
                if (bothSides)
                    if (AreaTableEntry const* home = sAreaTableStore.LookupEntry(
                            sMapMgr->GetZoneId(PHASEMASK_NORMAL, point.Map, point.X, point.Y, point.Z));
                        home && home->team == (player->GetTeamId() == TEAM_ALLIANCE ? AREATEAM_HORDE : AREATEAM_ALLY))
                        continue;

                // The rectangle of a zone's map covers corners of its neighbours (Felwood lies inside
                // Winterspring's): the giver has to stand in the zone itself.
                if (zone && sMapMgr->GetZoneId(PHASEMASK_NORMAL, point.Map, point.X, point.Y, point.Z) != zone->ID)
                    continue;

                float const distance = OnPlayersLand(player, point.Map, point.X, point.Y)
                    ? player->GetDistance(point.X, point.Y, point.Z) : 0.0f;
                if (!best || distance < bestDistance)
                {
                    best = &point;
                    bestDistance = distance;
                }
            }

            if (!best)
                continue;

            // A giver of the other faction, or of one the character stands below Neutral with, will not
            // talk to the player. Judged for every giver: the same quest may also have one that does.
            bool hostileGiver = false;
            if (!object)
            {
                CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(giver);
                hostileGiver = !creature || NpcBarOf(creature->Entry, player, "serve").Barred();
            }

            auto const known = offers.find(questId);
            if (known != offers.end())
            {
                if (!hostileGiver && bestDistance < known->second.Distance)
                    known->second = { bestDistance, giver, object, *best };

                continue;
            }

            // Left out only for its first giver's faction, and this giver is friendly: judge it again.
            if (!hostileGiver && hostileOnly.erase(questId))
                others.erase(questId);

            if (auto const other = others.find(questId); other != others.end())
            {
                if (bestDistance < other->second.Distance)
                    other->second = { bestDistance, giver, object, *best };

                continue;
            }

            // The costly checks, once per quest.
            Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
            // Not what is behind the character: handed in, in the log, or a step of a chain whose
            // later step is already finished.
            bool available = quest && QuestEventRunning(*quest) && player->GetQuestStatus(questId) == QUEST_STATUS_NONE
                && (!player->GetQuestRewardStatus(questId) || quest->IsRepeatable())
                && (quest->IsRepeatable() || !LaterStageDone(player, questId));
            if (available && !includeTrivial)
            {
                int32 const level = player->GetQuestLevel(quest);
                available = level <= 0 || static_cast<uint32>(level) > grayLevel;
            }

            // A level range the caller asked for is its own choice: outside it is simply not listed.
            if (quest && (minLevel || maxLevel))
            {
                uint32 const level = static_cast<uint32>(std::max<int32>(player->GetQuestLevel(quest), 0));
                if (level < minLevel || (maxLevel && level > maxLevel))
                {
                    outOfRange.insert(questId);
                    continue;
                }
            }

            if (available && hostileGiver)
            {
                available = false;
                hostileOnly.insert(questId);
            }

            if (!available || !player->CanTakeQuest(quest, false))
            {
                if (quest)
                    others[questId] = { bestDistance, giver, object, *best };

                continue;
            }

            offers[questId] = { bestDistance, giver, object, *best };
        }
    };

    consider(sObjectMgr->GetCreatureQuestRelationMap(), CreatureSpawns(), false);
    consider(sObjectMgr->GetGOQuestRelationMap(), ObjectSpawns(), true);
    std::string const where = zone ? std::string("in ") + zone->area_name[LOCALE_enUS] : std::string("on this continent");
    if (offers.empty() && others.empty())
        return Acore::StringFormat("No quest is given {}{}: no quest giver with a place there was found.", where,
            minLevel || maxLevel ? " within the quest levels asked for" : "");

    // Nothing the character can take: what is given there all the same, each with the reason.
    if (offers.empty())
    {
        std::vector<std::pair<uint32, Offer>> rest(others.begin(), others.end());
        // What the character will be able to take soonest comes first, what is never for it last:
        // only the first few can be shown, and a list by level alone began with other classes' quests.
        auto const rank = [player, &hostileOnly](uint32 questId)
        {
            Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
            switch (StageOf(player, *quest))
            {
                case QuestStage::NeedsLevel:   return 0;
                case QuestStage::NeedsEarlier: return 1;
                case QuestStage::Available:    return hostileOnly.count(questId) ? 6 : 2; // too low to give experience
                case QuestStage::EventAway:
                case QuestStage::Other:        return 3;
                case QuestStage::Done:         return 4;
                case QuestStage::WrongClass:   return 7;
                default:                       return 5;
            }
        };
        std::sort(rest.begin(), rest.end(), [player, &rank](auto const& left, auto const& right)
        {
            int const ra = rank(left.first);
            int const rb = rank(right.first);
            if (ra != rb)
                return ra < rb;

            int32 const a = player->GetQuestLevel(sObjectMgr->GetQuestTemplate(left.first));
            int32 const b = player->GetQuestLevel(sObjectMgr->GetQuestTemplate(right.first));
            return a != b ? a < b : left.second.Distance < right.second.Distance;
        });

        std::string out = Acore::StringFormat("No quest {} is offered to the character right now: none there fits "
            "its level, side and class and is still open. These {} are given there all the same{}, the ones it can "
            "take soonest first and the ones never for it last; each line says why it is not for the character now:\n",
            where, rest.size(),
            rest.size() > MaxQuestsListed ? Acore::StringFormat(" (the first {})", MaxQuestsListed) : std::string());
        std::unordered_set<std::string> titles;
        std::size_t shown = 0;
        for (std::size_t i = 0; i < rest.size() && shown < MaxQuestsListed; ++i)
        {
            Offer const& offer = rest[i].second;
            Quest const* quest = sObjectMgr->GetQuestTemplate(rest[i].first);
            // A quest with a copy for each side or each rank reads as one line said four times.
            if (!titles.insert(quest->GetTitle()).second)
                continue;

            ++shown;
            bool done = false;
            bool open = false;
            std::string status = StageStatus(player, *quest, done, open);
            QuestStage const at = StageOf(player, *quest);
            std::string part = at == QuestStage::Done ? Dim("done") : InLog(at) ? Warn("in your log")
                : at == QuestStage::WrongClass ? NotForPart(player, *quest)
                : at == QuestStage::NeedsLevel || at == QuestStage::NeedsEarlier ? StagePart(at, *quest)
                : Warn("not now");
            if (at == QuestStage::Available)
            {
                // The game would let the character take it; this lookup left it out for another reason.
                int32 const level = player->GetQuestLevel(quest);
                bool const gray = level > 0 && static_cast<uint32>(level) <= grayLevel;
                status = gray ? "far below the character's level: it gives no experience"
                              : "its giver belongs to the other faction";
                part = gray ? Dim("no experience") : Bad("other faction");
            }

            std::string giver = NpcRef(offer.Giver);
            if (offer.Object)
            {
                GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(offer.Giver);
                giver = "the object \"" + (object ? object->name : std::string("unknown")) + "\"";
            }

            out += Acore::StringFormat("- quest:{} {} (level {}) from {}, {} - {}{}\n", rest[i].first, quest->GetTitle(),
                QuestLevelText(player, *quest), giver, PlaceText(offer.Where), status,
                DisplayRow(OfferRow(Waypoint(player, offer.Where), rest[i].first, offer.Object, offer.Giver,
                    Where(player, offer.Where), {}, { part })));
        }

        // Why, counted over all of them and not only the ones listed: the model summed up the first
        // rows ("all need level 64", "you've done most") and got it wrong.
        std::size_t done = 0, needLevel = 0, earlier = 0, gray = 0, otherSide = 0, otherClass = 0, rest2 = 0;
        uint32 lowestNeeded = 255;
        for (auto const& [questId, offer] : rest)
        {
            Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
            switch (StageOf(player, *quest))
            {
                case QuestStage::Done:         ++done; break;
                case QuestStage::NeedsLevel:   ++needLevel; lowestNeeded = std::min<uint32>(lowestNeeded, quest->GetMinLevel()); break;
                case QuestStage::NeedsEarlier: ++earlier; break;
                case QuestStage::WrongClass:   player->SatisfyQuestRace(quest, false) ? ++otherClass : ++otherSide; break;
                case QuestStage::Available:    hostileOnly.count(questId) ? ++otherSide : ++gray; break;
                default:                       ++rest2; break;
            }
        }

        std::string why;
        auto const add = [&why](std::size_t count, std::string const& what)
        {
            if (count)
                why += Acore::StringFormat("{}{} {}", why.empty() ? "" : ", ", count, what);
        };
        add(needLevel, Acore::StringFormat("need a higher level (the lowest needs level {})", lowestNeeded));
        add(gray, "are far below the character's level and give no experience");
        add(done, "are already done");
        add(earlier, "need an earlier quest first");
        add(otherSide, "are for the other faction");
        add(otherClass, "are for another class or race");
        add(rest2, "are closed for another reason");
        return out + Acore::StringFormat("Verdict (worked out by the server): none of the {} quests given there is for "
            "the character right now: {}. Give these reasons with their counts; do not sum up the rows yourself.\n",
            rest.size(), why);
    }

    // Whether a quest asks for something to be killed.
    // Or something to collect that only a quest drops (WANTED: Baron Longshore wants his head, Raptor
    // Thieves raptor heads): those items are quest items. Cloth for a donation is trade goods, a hand-in.
    auto const fights = [](Quest const& quest)
    {
        for (uint8 i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
            if (quest.RequiredNpcOrGo[i] > 0 && quest.RequiredNpcOrGoCount[i])
                return true;

        for (uint8 i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; ++i)
            if (ItemTemplate const* item = quest.RequiredItemId[i] ? sObjectMgr->GetItemTemplate(quest.RequiredItemId[i])
                                                                   : nullptr;
                item && item->Class == ITEM_CLASS_QUEST)
                return true;

        return false;
    };

    std::vector<std::pair<uint32, Offer>> sorted(offers.begin(), offers.end());
    // Only the first few entries can be shown, so the order decides the answer: a question about
    // the lowest or highest quests asks for that order instead of the nearest.
    bool const byLevel = order == "lowest_level" || order == "highest_level";
    bool const highestFirst = order == "highest_level";
    // Nearest first, but those that suit the character's level before the rest: a level 50 quest next
    // door and a level 35 one were the first rows for a level 40, and those rows are the answer. A
    // repeatable hand-in (cloth donations, flowers) is no levelling quest and goes after them too.
    int32 const ownLevel = static_cast<int32>(player->GetLevel());
    auto const suits = [player, ownLevel](uint32 questId)
    {
        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!quest || quest->IsRepeatable() || quest->IsDailyOrWeekly())
            return false;

        int32 const level = player->GetQuestLevel(quest);
        return level <= 0 || (level >= ownLevel - 5 && level <= ownLevel + 2);
    };
    std::sort(sorted.begin(), sorted.end(), [player, byLevel, highestFirst, &suits](auto const& left, auto const& right)
    {
        int32 const a = player->GetQuestLevel(sObjectMgr->GetQuestTemplate(left.first));
        int32 const b = player->GetQuestLevel(sObjectMgr->GetQuestTemplate(right.first));
        if (byLevel && a != b)
            return highestFirst ? a > b : a < b;

        if (!byLevel && suits(left.first) != suits(right.first))
            return suits(left.first);

        // By distance around the player; in another zone distance means nothing, so by level there.
        if (left.second.Distance != right.second.Distance)
            return left.second.Distance < right.second.Distance;

        return a < b;
    });

    std::string out = Acore::StringFormat(
        "{} quests the player can take now (level, class, race and earlier quests all checked){}, {} first.{}\n",
        sorted.size(), zone ? std::string(" in ") + zone->area_name[LOCALE_enUS] : std::string(),
        highestFirst ? "highest level" : byLevel ? "lowest level"
            : zone && zone->mapid != player->GetMapId()
                ? "those that suit the character's level (5 below to 2 above, not repeatable) first, then lowest level"
                : "those that suit the character's level (5 below to 2 above, not repeatable) first, each group nearest",
        sorted.size() > MaxQuestsListed ? Acore::StringFormat(" Only the first {} are listed.", MaxQuestsListed)
                                        : std::string());
    ListTotal = sorted.size();
    for (std::size_t i = 0; i < std::min(sorted.size(), MaxQuestsListed); ++i)
    {
        Offer const& offer = sorted[i].second;
        Quest const* quest = sObjectMgr->GetQuestTemplate(sorted[i].first);
        std::string giver = NpcRef(offer.Giver);
        if (offer.Object)
        {
            GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(offer.Giver);
            giver = "the object \"" + (object ? object->name : std::string("unknown")) + "\"";
        }

        std::string const place = PlaceText(offer.Where);
        int32 const questLevel = player->GetQuestLevel(quest);
        bool const tooLow = questLevel > 0 && static_cast<uint32>(questLevel) <= grayLevel;
        // A hand-in with nothing to kill (a cloth donation of quest level 60) is not "19 above" anyone.
        bool const handIn = !fights(*quest) && questLevel > ownLevel + 2;
        out += Acore::StringFormat("- quest:{} {} (level {}{}{}{}) from {}{}, {}{}\n", sorted[i].first,
            quest->GetTitle(), questLevel,
            handIn ? std::string(", a hand-in with nothing to fight: its level does not matter")
            : questLevel > 0 ? LevelVersus(player, static_cast<uint32>(questLevel), static_cast<uint32>(questLevel))
                           : std::string(),
            QuestTags(*quest),
            tooLow ? ", the character is too high level for it: no experience" : "", giver,
            DistanceText(player, offer.Where), place,
            DisplayRow(OfferRow(Waypoint(player, offer.Where), sorted[i].first, offer.Object, offer.Giver,
                Where(player, offer.Where),
                // "Above you" only where something has to be killed: a cloth donation of quest level 60
                // is a hand-in anyone who can take it can do.
                tooLow ? std::string()
                    : questLevel > static_cast<int32>(player->GetLevel()) + 2 && fights(*quest)
                        ? Warn(Acore::StringFormat("level {}, {} above you", questLevel, questLevel - player->GetLevel()))
                        : questLevel > 0 ? Dim(Acore::StringFormat("level {}", questLevel)) : std::string(),
                { tooLow ? Warn("no experience") : std::string(),
                  QuestTags(*quest).size() > 2 ? Warn(QuestTags(*quest).substr(2)) : std::string() })));
    }

    if (!others.empty())
        out += Acore::StringFormat("Left out: {} more quests are given {} that the character cannot take now (done, in "
                                   "its log, too high or too low a level, another class or faction, a holiday).\n",
            others.size(), where);

    // Quests already done and only to be handed in come before new ones: "what should I do now" was
    // answered with new quests while two were ready in the log.
    std::string ready;
    std::size_t readyCount = 0;
    for (uint16 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
        if (uint32 const questId = player->GetQuestSlotQuestId(slot);
            questId && player->GetQuestStatus(questId) == QUEST_STATUS_COMPLETE)
            if (Quest const* quest = sObjectMgr->GetQuestTemplate(questId))
            {
                ++readyCount;
                if (readyCount <= 4)
                    ready += Acore::StringFormat("{}quest:{} {}", ready.empty() ? "" : ", ", questId, quest->GetTitle());
            }

    if (readyCount)
        out += Acore::StringFormat("Facts (worked out by the server): {} quest{} in the character's log {} ready to hand in "
            "({}{}). For \"what should I do now\" those come first: find_quests with in_log gives where.\n", readyCount,
            readyCount == 1 ? "" : "s", readyCount == 1 ? "is" : "are", ready, readyCount > 4 ? ", and more" : "");

    return out;
}

// ---------------------------------------------------------------------------------------------
// loot_table: what a creature or a dungeon's bosses drop
// ---------------------------------------------------------------------------------------------

void CollectLoot(SourceIndex const& index, LootKind kind, uint32 lootId, bool shared, float tableChance,
    uint32 depth, std::map<uint32, Drop>& out)
{
    auto const found = index.Contents[kind].find(lootId);
    if (found == index.Contents[kind].end() || depth > 4)
        return;

    for (LootContent const& row : found->second)
    {
        if (row.Reference)
        {
            // A whole shared table the character is shut out of (the other side's) is left out.
            if (GateOf(LootGateKind(kind), lootId, static_cast<int32>(row.Reference)).Unmet)
                continue;

            CollectLoot(index, LOOT_KIND_REFERENCE, row.Reference, true, shared ? tableChance : row.Chance,
                depth + 1, out);
        }
        else
        {
            Gate const gate = GateOf(LootGateKind(kind), lootId, static_cast<int32>(row.Item));
            out.emplace(row.Item, Drop{ shared ? tableChance : row.Chance, row.Quest, shared, 0.0f, gate.Text,
                gate.Unmet });
        }
    }
}

std::string LootLines(Player* player, ItemScorer& scorer, std::map<uint32, Drop> const& drops, uint32 minQuality,
    bool usableOnly, std::size_t limit, bool* anyUpgrade = nullptr, bool byValue = false, bool* anyLater = nullptr)
{
    std::vector<std::pair<ItemTemplate const*, Drop>> items;
    for (auto const& [itemId, drop] : drops)
    {
        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemId);
        if (!proto || (proto->Quality < minQuality && !drop.Quest))
            continue;

        // "Usable" only rules out gear the character can never wear; materials and the like stay.
        InventoryResult const usable = player->CanUseItem(proto);
        if (usableOnly && !EquipSlotsFor(proto->InventoryType).empty()
            && ((usable != EQUIP_ERR_OK && usable != EQUIP_ERR_CANT_EQUIP_LEVEL_I) || !ClassUses(player, *proto, false)))
            continue;

        items.emplace_back(proto, drop);
    }

    // What the character gains from comes first, what it can never use last: the entries that can
    // be shown are the first few, and a list by quality gave them to epics for other classes.
    std::unordered_map<uint32, std::pair<ItemVerdict, std::string>> notes;
    std::unordered_map<uint32, float> gains;
    for (auto const& [proto, drop] : items)
    {
        ItemVerdict judged = ItemVerdict::None;
        float gain = 0.0f;
        std::string note = UpgradeNote(player, scorer, *proto, &judged, &gain);
        notes[proto->ItemId] = { judged, std::move(note) };
        gains[proto->ItemId] = gain;
    }

    // A quest item the character is collecting now is the first thing to name; one for a quest it
    // is not on is of no use to it. The creature's own drops come before what it shares with a
    // thousand others (a raid boss also rolls on the world's level 47 rings).
    auto const rank = [&notes, player, byValue](ItemTemplate const* proto, Drop const& drop)
    {
        if (drop.Quest)
            return player->HasQuestForItem(proto->ItemId) ? 0 : 19;

        int const shared = drop.Shared ? 10 : 0;
        // A creature far above the character: nothing is for it now, so what the creature is known
        // for comes first (its own drops by quality and item level), not what fills an empty slot.
        if (byValue)
            return shared + 1;

        switch (notes[proto->ItemId].first)
        {
            case ItemVerdict::Upgrade:
            case ItemVerdict::EmptySlot:  return shared + 1;
            case ItemVerdict::None:       return shared + 2;
            case ItemVerdict::LevelLow:   return shared + 3;
            case ItemVerdict::NotUpgrade:
            case ItemVerdict::Worn:       return shared + 5;
            case ItemVerdict::Untrained:  return shared + 6;
            default:                      return shared + 7;
        }
    };

    std::sort(items.begin(), items.end(), [&rank, &gains, byValue](auto const& left, auto const& right)
    {
        int const a = rank(left.first, left.second);
        int const b = rank(right.first, right.second);
        if (a != b)
            return a < b;

        // Among upgrades the bigger gain first: the first one is called the best.
        if (!byValue && gains[left.first->ItemId] != gains[right.first->ItemId])
            return gains[left.first->ItemId] > gains[right.first->ItemId];

        if (byValue && left.first->Quality != right.first->Quality)
            return left.first->Quality > right.first->Quality;

        if (byValue && left.first->ItemLevel != right.first->ItemLevel)
            return left.first->ItemLevel > right.first->ItemLevel;

        if (left.second.Chance != right.second.Chance)
            return left.second.Chance > right.second.Chance;

        if (left.first->Quality != right.first->Quality)
            return left.first->Quality > right.first->Quality;

        if (left.first->ItemLevel != right.first->ItemLevel)
            return left.first->ItemLevel > right.first->ItemLevel;

        return left.first->ItemId < right.first->ItemId;
    });

    std::string out;
    bool bestSaid = false;
    for (std::size_t i = 0; i < std::min(items.size(), limit); ++i)
    {
        ItemVerdict const judged = notes[items[i].first->ItemId].first;
        std::string const note = notes[items[i].first->ItemId].second;
        char const* const verdict = ShortVerdict(judged);
        // The row gets the chance in a few words: the sentence for the model is too long for one.
        Drop const& drop = items[i].second;
        std::string const chance = ChanceText(drop);
        // An item of a shared table has no chance of its own to show: the table's would read as its.
        std::string shortChance = drop.Shared ? std::string("low chance, shared roll")
            : drop.Chance > 0.0f ? Acore::StringFormat("{:.3g}%", drop.Chance) : std::string();

        if (drop.Quest)
            shortChance += shortChance.empty() ? "quest only" : ", quest only";

        // The first upgrade of a list is the best one the list has for the character.
        bool const gain = judged == ItemVerdict::Upgrade || judged == ItemVerdict::EmptySlot;
        if (gain && anyUpgrade)
            *anyUpgrade = true;

        if (judged == ItemVerdict::LevelLow && anyLater)
            *anyLater = true;

        // The first upgrade listed is the biggest gain; a quest item being collected is said as such.
        bool const needed = drop.Quest && player->HasQuestForItem(items[i].first->ItemId);
        std::string const remark = needed ? Pick("is needed for a quest in your log")
            : gain && !bestSaid && !byValue && gains[items[i].first->ItemId] >= 0.5f
                ? Pick(Acore::StringFormat("has the highest score gain for you among these (+{:.0f})",
                                           gains[items[i].first->ItemId]))
                                : std::string();
        bestSaid = bestSaid || (gain && !needed);
        out += Acore::StringFormat("  - {} - {}{}{}{}\n", ItemBrief(*items[i].first), chance, note, remark,
            DisplayRow(Parts({ Acore::StringFormat("[[item:{}]]", items[i].first->ItemId), Dim(shortChance),
                VerdictPart(verdict) })));
    }


    if (items.size() > limit)
        out += Acore::StringFormat("  - ({} more not listed; raise min_quality to narrow)\n", items.size() - limit);

    return out;
}

// The chests that hold a boss's loot (entries of game objects), from the hand-kept list.
std::vector<uint32> ChestsOf(uint32 npc)
{
    std::vector<uint32> chests;
    for (auto const& [boss, chest] : BossChests)
        if (boss == npc && std::find(chests.begin(), chests.end(), chest) == chests.end()
            && sObjectMgr->GetGameObjectTemplate(chest))
            chests.push_back(chest);

    return chests;
}

// The bosses whose loot a chest holds.
std::vector<uint32> BossesOfChest(uint32 object)
{
    std::vector<uint32> bosses;
    for (auto const& [boss, chest] : BossChests)
        if (chest == object && sObjectMgr->GetCreatureTemplate(boss))
            bosses.push_back(boss);

    return bosses;
}

// Adds what the boss's chest holds to its drops; returns the note that says so, empty without a chest.
std::string AddChestLoot(SourceIndex const& index, std::initializer_list<uint32> entries, std::map<uint32, Drop>& drops);

std::string LootTable(Player* player, nlohmann::json const& arguments)
{
    std::string const qualityText = Normalize(StringArgument(arguments, "min_quality"));
    uint32 minQuality = ITEM_QUALITY_UNCOMMON;
    for (uint32 quality = ITEM_QUALITY_POOR; quality <= ITEM_QUALITY_HEIRLOOM; ++quality)
        if (qualityText == QualityName(quality))
            minQuality = quality;

    bool const usableOnly = BoolArgument(arguments, "usable_by_player");
    SourceIndex const& index = Sources();
    ItemScorer scorer(player);
    std::string const header = Acore::StringFormat(
        "Items of {} quality or better{}. Chances are per kill. For worn items the line ends with how the item "
        "compares with what the character wears now{}.\n", QualityName(minQuality),
        usableOnly ? ", leaving out gear this character can never wear" : "",
        ItemScorer::Available() ? "" : " (not available on this server)");

    // The dungeon is meant to be an id, but a model will pass a name; take the plain (non-heroic) match.
    uint32 dungeonId = UIntArgument(arguments, "dungeon", 0);
    std::string const dungeonName = ToLower(Trim(StringArgument(arguments, "dungeon")));
    if (!dungeonId && dungeonName.size() >= 3)
        for (uint32 i = 0; i < sLFGDungeonStore.GetNumRows() && !dungeonId; ++i)
        {
            LFGDungeonEntry const* candidate = sLFGDungeonStore.LookupEntry(i);
            if (candidate && candidate->Name[LOCALE_enUS] && candidate->TypeID != 5 && DungeonTypeName(*candidate)
                && ContainsAllWords(ToLower(candidate->Name[LOCALE_enUS]), dungeonName))
                dungeonId = candidate->ID;
        }

    if (!dungeonName.empty() && !dungeonId)
        return Miss(Acore::StringFormat("No dungeon matches \"{}\"; take the id from lookup_dungeon.", dungeonName));

    if (dungeonId)
    {
        LFGDungeonEntry const* dungeon = sLFGDungeonStore.LookupEntry(dungeonId);
        if (!dungeon || !dungeon->Name[LOCALE_enUS] || !DungeonTypeName(*dungeon))
            return Miss(Acore::StringFormat("No dungeon has id {}; take the id from lookup_dungeon.", dungeonId));

        DungeonEncounterList const* encounters =
            sObjectMgr->GetDungeonEncounterList(dungeon->MapID, Difficulty(dungeon->Difficulty));
        if (!encounters)
            return Acore::StringFormat("No boss list is known for {}.", dungeon->Name[LOCALE_enUS]);

        std::string out = Acore::StringFormat("Boss loot in dungeon:{} {} ({}). ", dungeonId,
            dungeon->Name[LOCALE_enUS], DungeonTypeName(*dungeon)) + header;
        for (DungeonEncounter const* encounter : *encounters)
        {
            if (encounter->creditType != ENCOUNTER_CREDIT_KILL_CREATURE)
                continue;

            CreatureTemplate const* boss = TemplateForDifficulty(encounter->creditEntry, dungeon->Difficulty);
            if (!boss)
                continue;

            std::map<uint32, Drop> drops;
            CollectLoot(index, LOOT_KIND_CREATURE, boss->lootid, false, 0.0f, 0, drops);
            std::string const chest = AddChestLoot(index, { encounter->creditEntry, boss->Entry }, drops);
            std::string const lines = LootLines(player, scorer, drops, minQuality, usableOnly, MaxBossLootListed);
            out += Acore::StringFormat("- {}, level {}{}:\n{}", NpcRef(encounter->creditEntry), LevelText(*boss), chest,
                !lines.empty() ? lines
                : usableOnly && !drops.empty() ? "  - nothing here that the character can use\n"
                : "  - nothing listed on the boss itself (the loot may be in a chest)\n");
        }

        return out;
    }

    std::string problem;
    CreatureTemplate const* creature = ResolveNpc(Trim(StringArgument(arguments, "npc")),
        [](CreatureTemplate const& candidate) { return candidate.lootid != 0 || !ChestsOf(candidate.Entry).empty(); },
        "creature with loot", problem);
    if (!creature)
        return problem.empty() ? "Give npc (a creature id or name) or dungeon (an id from lookup_dungeon)."
                               : problem;

    std::map<uint32, Drop> drops;
    CollectLoot(index, LOOT_KIND_CREATURE, creature->lootid, false, 0.0f, 0, drops);
    std::string const chest = AddChestLoot(index, { creature->Entry }, drops);
    bool anyUpgrade = false;
    bool anyLater = false; // something that would be an upgrade once the character's level allows it
    std::string const lines = LootLines(player, scorer, drops, minQuality, usableOnly, MaxLootListed, &anyUpgrade,
        creature->minlevel > player->GetLevel() + 5, &anyLater);
    if (lines.empty() && usableOnly)
    {
        // Nothing the character can use: show what there is, and say so.
        std::string const all = LootLines(player, scorer, drops, minQuality, false, MaxLootListed);
        if (!all.empty())
            return Acore::StringFormat("Loot of {}{}", NpcDetails(*creature), header) + all
                + "None of this is usable by the character (see each verdict). Say that.\n";
    }

    // The verdict before the drops: its row is then the first thing shown.
    std::string const verdict = creature->minlevel > player->GetLevel() + 5
        ? Acore::StringFormat("Verdict (worked out by the server): {} is level {}, {} above the character, so "
              "its loot is for later; say that first.{}\n", creature->Name, creature->minlevel,
              creature->minlevel - player->GetLevel(),
              DisplayRow(Parts({ Warn(Acore::StringFormat("level {}, {} above you", creature->minlevel,
                  creature->minlevel - player->GetLevel())), Dim("its loot is for later") })))
        : lines.empty() || anyUpgrade || !ItemScorer::Available() ? std::string()
        : anyLater ? "Verdict (worked out by the server): nothing listed here is an upgrade the character can wear now; "
                     "an entry marked \"level too low\" would be one at that level. Say both."
                         + DisplayRow(Parts({ Warn("nothing here is an upgrade you can wear now") })) + "\n"
                   : "Verdict (worked out by the server): nothing listed here is an upgrade for the character. Say "
                     "that." + DisplayRow(Parts({ Warn("nothing here is an upgrade for you") })) + "\n";
    // "nothing here is an upgrade for you" stands over the rows: the same tag on every one of them is noise.
    if (ActiveRows && creature->minlevel <= player->GetLevel() + 5 && !lines.empty() && !anyUpgrade && !anyLater
        && ItemScorer::Available())
        ActiveRows->DropPart(LookupFirstRow, Dim("not an upgrade"));

    // Whose loot this is, as the first entry: the creature with its level and place. The item rows alone named
    // neither ("what does Malor the Zealous drop" showed drops and no Malor, no Stratholme).
    RowPlace const lair = CreaturePlace(creature->Entry);
    std::string const whose = Acore::StringFormat("Verdict (worked out by the server): the entries are the loot of {}, "
        "level {}; show this entry first.{}\n", creature->Name, LevelText(*creature),
        DisplayRow(SentenceRow(lair.Way, Acore::StringFormat("[[npc:{}]]", creature->Entry),
            Acore::StringFormat("(level {}){} drops these", LevelText(*creature), InPlace(lair.Where)))));
    return Acore::StringFormat("Loot of {}{}", NpcDetails(*creature), header)
        + (chest.empty() ? std::string() : "Its loot is not on the creature:" + chest + ".\n")
        + whose + verdict + (lines.empty() ? "  - nothing of that quality\n" : lines);
}

std::string AddChestLoot(SourceIndex const& index, std::initializer_list<uint32> entries, std::map<uint32, Drop>& drops)
{
    std::string note;
    std::vector<uint32> done;
    for (uint32 const entry : entries)
        for (uint32 const chest : ChestsOf(entry))
        {
            if (std::find(done.begin(), done.end(), chest) != done.end())
                continue;

            done.push_back(chest);
            GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(chest);
            CollectLoot(index, LOOT_KIND_GAMEOBJECT, object->GetLootId(), false, 0.0f, 0, drops);
            note += Acore::StringFormat("{} the chest object:{} {} that appears when it is defeated",
                note.empty() ? " (the loot is in" : " or", chest, object->name);
        }

    return note.empty() ? note : note + ")";
}

// ---------------------------------------------------------------------------------------------
// lookup_item: how an item compares with what the character wears
// ---------------------------------------------------------------------------------------------

// For something a character wears: its score for this character's class and spec, what is worn in
// that slot, and the verdict. Empty for anything else, and when nobody is online to compare with.
std::string WornComparison(Player* player, ItemTemplate const& proto)
{
    std::vector<uint8> const slots = EquipSlotsFor(proto.InventoryType);
    if (!player || slots.empty() || !ItemScorer::Available())
        return {};

    ItemScorer scorer(player);
    std::string out = Acore::StringFormat("  score for this character's class and spec: {:.0f}\n",
        scorer.Score(proto));
    for (uint8 const slot : slots)
    {
        Item const* equipped = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        out += equipped ? Acore::StringFormat("  worn in that slot: {}, score {:.0f}\n", ItemRef(equipped->GetEntry()),
                              scorer.Score(*equipped))
                        : std::string("  that slot is empty\n");
    }

    ItemVerdict judged = ItemVerdict::None;
    std::string const verdict = UpgradeNote(player, scorer, proto, &judged);
    // The verdict for the asker as an entry of its own, under the item's facts.
    return out + "  verdict:" + (verdict.size() > 2 ? verdict.substr(2) : std::string(" none"))
        + (VerdictPart(ShortVerdict(judged)).empty() ? std::string()
                                                     : DisplayRow("For you: " + VerdictPart(ShortVerdict(judged)) + "."))
        + "\n";
}

// ---------------------------------------------------------------------------------------------
// npc_offers: what a vendor sells and a trainer teaches
// ---------------------------------------------------------------------------------------------

// A spell a trainer teaches, as a sentence row: "[Serpent Sting] (Rank 4), level 26, 70s."
std::string SpellRow(uint32 spellId, std::string const& level, uint32 cost, std::string const& remark = {})
{
    SpellInfo const* info = sSpellMgr->GetSpellInfo(spellId);
    std::string const rank = info && info->Rank[LOCALE_enUS] && *info->Rank[LOCALE_enUS]
        ? " (" + Dim(info->Rank[LOCALE_enUS]) + ")" : std::string();
    // "[Renew] (Rank 4) costs 60s, from level 26." Without the level (dropped under a verdict that says it for
    // all of them) it still reads: "[Renew] (Rank 4) costs 60s."
    std::string rest = (cost ? "costs " + Coins(cost) : std::string()) + AndPart(level) + AndPart(remark);

    return SentenceRow({}, Acore::StringFormat("[[spell:{}]]", spellId) + rank, rest);
}

std::string SpellLabel(uint32 spellId)
{
    SpellInfo const* info = sSpellMgr->GetSpellInfo(spellId);
    if (!info || !info->SpellName[LOCALE_enUS])
        return Acore::StringFormat("spell {}", spellId);

    std::string label = info->SpellName[LOCALE_enUS];
    if (info->Rank[LOCALE_enUS] && *info->Rank[LOCALE_enUS])
        label += std::string(" (") + info->Rank[LOCALE_enUS] + ")";

    return label;
}

std::string NpcOffers(Player* player, std::string_view query, uint32 fromLevel, uint32 toLevel)
{
    std::string problem;
    CreatureTemplate const* creature = ResolveNpc(query, [](CreatureTemplate const& candidate)
    {
        return (candidate.npcflag & (UNIT_NPC_FLAG_VENDOR_MASK | UNIT_NPC_FLAG_VENDOR_FOOD
            | UNIT_NPC_FLAG_TRAINER | UNIT_NPC_FLAG_TRAINER_CLASS | UNIT_NPC_FLAG_TRAINER_PROFESSION)) != 0;
    }, "vendor or trainer", problem);
    if (!creature)
        return problem;

    std::string out = NpcDetails(*creature);
    if (VendorItemData const* stock = sObjectMgr->GetNpcVendorItemList(creature->Entry))
    {
        // Whose stock it is and where, as the first row: the wares alone named neither the vendor nor the place.
        RowPlace const stall = CreaturePlace(creature->Entry);
        out += Acore::StringFormat("Verdict (worked out by the server): this is the stock of {}, {} item{}.{}\n",
            NpcRef(creature->Entry), stock->m_items.size(), stock->m_items.size() == 1 ? "" : "s",
            DisplayRow(Parts({ stall.Way, Acore::StringFormat("[[npc:{}]]", creature->Entry), stall.Where,
                Dim(Acore::StringFormat("sells {} item{}", stock->m_items.size(), stock->m_items.size() == 1 ? "" : "s")) })));
        // The stock of the one vendor asked about is the answer as a whole when it is short enough to show:
        // answers showed none, five or seven of an innkeeper's twelve wares, and named ones that were not shown.
        out += Acore::StringFormat("Sells {} items (the player has {}){}:\n", stock->m_items.size(),
            Money(player->GetMoney()), stock->m_items.size() < MaxPinnedEntries ? "; show every one of them" : "");
        std::size_t listed = 0;
        for (VendorItem const* sold : stock->m_items)
        {
            ItemTemplate const* proto = sObjectMgr->GetItemTemplate(sold->item);
            if (!proto || ++listed > MaxStockListed)
                continue;

            std::string const price = sold->ExtendedCost ? CurrencyText(sold->ExtendedCost) : Money(proto->BuyPrice);
            out += Acore::StringFormat("- {} - {}{}{}{}\n", ItemBrief(*proto),
                (sold->ExtendedCost ? "costs " + price : price) + GateNote(VendorGate(creature->Entry, sold->item)),
                proto->BuyCount > 1 ? Acore::StringFormat(" for {}", proto->BuyCount) : std::string(),
                sold->maxcount ? ", limited stock" : "",
                DisplayRow(Parts({ Acore::StringFormat("[[item:{}]]", sold->item),
                    sold->ExtendedCost ? Dim(price) : Coins(proto->BuyPrice),
                    proto->BuyCount > 1 ? Dim(Acore::StringFormat("per {}", proto->BuyCount)) : std::string(),
                    // What the character cannot use yet says so; the level of the rest shows which drink fits.
                    proto->RequiredLevel > player->GetLevel()
                        ? Warn(Acore::StringFormat("from level {}", proto->RequiredLevel))
                        : proto->RequiredLevel > 1 ? Dim(Acore::StringFormat("level {}", proto->RequiredLevel))
                                                   : std::string() })));
        }

        if (listed > MaxStockListed)
            out += Acore::StringFormat("- ({} more not listed)\n", listed - MaxStockListed);
    }

    if (Trainer::Trainer const* trainer = sObjectMgr->GetTrainer(creature->Entry))
    {
        // Another class's or profession's trainer, or a question about a level range: there is no
        // "can learn now" to report, so list what is taught by the level it needs.
        bool const forPlayer = trainer->IsTrainerValidForPlayer(player);
        if (!forPlayer || fromLevel || toLevel)
        {
            uint32 const from = fromLevel ? fromLevel : 1;
            uint32 const to = toLevel ? toLevel : 255;
            std::vector<std::pair<uint32, std::string>> taught;
            for (Trainer::Spell const& spell : trainer->GetSpells())
                if (spell.ReqLevel >= from && spell.ReqLevel <= to)
                    taught.emplace_back(spell.ReqLevel, Acore::StringFormat("- level {}: {} - {}{}{}\n", spell.ReqLevel,
                        SpellLabel(spell.SpellId), Money(spell.MoneyCost),
                        spell.ReqSkillRank ? Acore::StringFormat(", needs skill {}", spell.ReqSkillRank)
                                           : std::string(),
                        DisplayRow(SpellRow(spell.SpellId, Dim(Acore::StringFormat("level {}", spell.ReqLevel)),
                            spell.MoneyCost))));

            std::sort(taught.begin(), taught.end());
            out += Acore::StringFormat("{}Teaches {} spells that need level {} to {}:\n",
                forPlayer ? "" : "This trainer does not teach this character (another class, race or profession). ",
                taught.size(), from, to == 255 ? std::string("any") : std::to_string(to));
            for (std::size_t i = 0; i < std::min<std::size_t>(taught.size(), 80); ++i)
                out += taught[i].second;

            if (taught.size() > 80)
                out += Acore::StringFormat("- ({} more; narrow with min_level and max_level)\n", taught.size() - 80);

            return out;
        }

        std::string now;
        std::vector<std::pair<uint32, std::string>> later; // sorted by the level or skill needed
        uint32 known = 0;
        uint32 total = 0;
        uint32 cost = 0;
        for (Trainer::Spell const& spell : trainer->GetSpells())
        {
            ++total;
            if (player->HasSpell(spell.SpellId))
            {
                ++known;
                continue;
            }

            if (trainer->CanTeachSpell(player, &spell))
            {
                now += Acore::StringFormat("- {} - {}{}\n", SpellLabel(spell.SpellId), Money(spell.MoneyCost),
                    DisplayRow(SpellRow(spell.SpellId, {}, spell.MoneyCost)));
                cost += spell.MoneyCost;
                continue;
            }

            std::string needs;
            if (spell.ReqLevel > player->GetLevel())
                needs = Acore::StringFormat("level {}", spell.ReqLevel);

            if (spell.ReqSkillLine && player->GetSkillValue(spell.ReqSkillLine) < spell.ReqSkillRank)
            {
                SkillLineEntry const* skill = sSkillLineStore.LookupEntry(spell.ReqSkillLine);
                needs += Acore::StringFormat("{}{} skill {}", needs.empty() ? "" : " and ",
                    skill && skill->name[LOCALE_enUS] ? skill->name[LOCALE_enUS] : "profession", spell.ReqSkillRank);
            }

            later.emplace_back(spell.ReqLevel * 1000 + spell.ReqSkillRank,
                Acore::StringFormat("- {} - needs {}, {}{}\n", SpellLabel(spell.SpellId),
                    needs.empty() ? "an earlier rank or ability first" : needs, Money(spell.MoneyCost),
                    DisplayRow(SpellRow(spell.SpellId,
                        spell.ReqLevel ? Dim(Acore::StringFormat("level {}", spell.ReqLevel)) : std::string(),
                        spell.MoneyCost, Warn("not yet")))));
        }

        std::sort(later.begin(), later.end());
        out += Acore::StringFormat("Teaches {} spells; the character already knows {}.\n", total, known);
        out += now.empty() ? "Nothing new can be learned here right now.\n"
                           : Acore::StringFormat("Can be learned now (all together {}; the player has {}):\n{}",
                                 Money(cost), Money(player->GetMoney()), now);
        if (!later.empty())
        {
            out += "Not yet (soonest first):\n";
            for (std::size_t i = 0; i < std::min<std::size_t>(later.size(), 25); ++i)
                out += later[i].second;

            if (later.size() > 25)
                out += Acore::StringFormat("- ({} more later on)\n", later.size() - 25);
        }
    }

    return out;
}

// ---------------------------------------------------------------------------------------------
// class_spells, flight_paths, reputation, gathering_spots, rares (zone_creatures with rare)
// ---------------------------------------------------------------------------------------------

std::string QuestRefs(std::vector<uint32> const& quests);
std::string SpellRef(uint32 spellId);
std::string ClassNameOf(uint8 classId);

// The zone a lookup is about: the named one, or the one the player stands in. Returns nullptr and
// fills `problem` when neither can be used.
AreaTableEntry const* ZoneArgument(Player* player, nlohmann::json const& arguments, std::string& problem)
{
    std::string const text = StringArgument(arguments, "zone");
    if (!text.empty())
    {
        AreaTableEntry const* zone = FindZone(text);

        // Asked from inside an instance for the instance by name ("what is around me" in Zul'Farrak).
        // The name also belongs to the ground around its entrance, which would answer with the zone
        // outside as if it were the dungeon.
        if (player && !IsOpenWorldMap(player->GetMapId())
            && ToLower(Trim(text)) == ToLower(AreaName(player->GetZoneId())))
        {
            problem = Acore::StringFormat("The player is inside the instance {}. Zone lookups cover the open world "
                "only: for this instance use lookup_dungeon (its bosses and requirements) and loot_table with "
                "dungeon (what they drop).{}", AreaName(player->GetZoneId()),
                zone ? Acore::StringFormat(" The zone outside its entrance is {}; name that zone for what lives "
                                           "there.", zone->area_name[LOCALE_enUS]) : std::string());
            return nullptr;
        }
        if (!zone)
            problem = Miss(Acore::StringFormat("No zone is called \"{}\". Use the English zone name, or leave zone out "
                                          "for the zone the player is in.", text));

        return zone;
    }

    if (!IsOpenWorldMap(player->GetMapId()))
    {
        problem = "The player is inside an instance; give a zone name.";
        return nullptr;
    }

    AreaTableEntry const* zone = sAreaTableStore.LookupEntry(player->GetZoneId());
    if (!zone)
        problem = "The player's zone is not known; give a zone name.";

    return zone;
}

// Whether a point lies in the zone; `area` receives the name of the part of the zone it is in.
bool IsInZone(AreaTableEntry const& zone, SpawnPoint const& point, std::string* area = nullptr)
{
    if (point.Map != zone.mapid || !MayBeInZone(zone.ID, point.X, point.Y))
        return false;

    uint32 zoneId = 0;
    uint32 areaId = 0;
    sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, point.Map, point.X, point.Y, point.Z);
    if (zoneId != zone.ID)
        return false;

    if (area)
        *area = AreaName(areaId);

    return true;
}

// Which races can be which class, from the server's character creation data: "what classes can an orc be"
// was answered from memory, with a mage among them.
std::string RaceClassLines(std::string const& raceQuery, std::string const& classQuery)
{
    auto const named = [](char const* const* names, std::string const& query)
    {
        return names[LOCALE_enUS] && *names[LOCALE_enUS] && !query.empty()
            && ToLower(names[LOCALE_enUS]).find(query) != std::string::npos;
    };

    std::string out;
    for (uint32 race = 1; race < sChrRacesStore.GetNumRows() && !raceQuery.empty(); ++race)
    {
        ChrRacesEntry const* entry = sChrRacesStore.LookupEntry(race);
        if (!entry || !named(entry->name, raceQuery))
            continue;

        std::string classes;
        std::string asked;
        for (uint32 cls = 1; cls < sChrClassesStore.GetNumRows(); ++cls)
            if (ChrClassesEntry const* classEntry = sChrClassesStore.LookupEntry(cls);
                classEntry && classEntry->name[LOCALE_enUS])
            {
                bool const can = sObjectMgr->GetPlayerInfo(race, cls) != nullptr;
                if (can)
                    classes += (classes.empty() ? "" : ", ") + std::string(classEntry->name[LOCALE_enUS]);

                if (named(classEntry->name, classQuery))
                    asked = Acore::StringFormat("{} {} be a {}.", entry->name[LOCALE_enUS], can ? "can" : "cannot",
                        classEntry->name[LOCALE_enUS]);
            }

        if (classes.empty())
            continue;

        if (!asked.empty())
            out += "- " + asked + DisplayRow(asked) + "\n";

        std::string const line = Acore::StringFormat("{} can be: {}.", entry->name[LOCALE_enUS], classes);
        out += "- " + line + DisplayRow(line) + "\n";
    }

    if (raceQuery.empty() && !classQuery.empty())
        for (uint32 cls = 1; cls < sChrClassesStore.GetNumRows(); ++cls)
        {
            ChrClassesEntry const* classEntry = sChrClassesStore.LookupEntry(cls);
            if (!classEntry || !named(classEntry->name, classQuery))
                continue;

            std::string races;
            for (uint32 race = 1; race < sChrRacesStore.GetNumRows(); ++race)
                if (ChrRacesEntry const* entry = sChrRacesStore.LookupEntry(race);
                    entry && entry->name[LOCALE_enUS] && sObjectMgr->GetPlayerInfo(race, cls))
                    races += (races.empty() ? "" : ", ") + std::string(entry->name[LOCALE_enUS]);

            if (races.empty())
                continue;

            std::string const line = Acore::StringFormat("Races that can be a {}: {}.", classEntry->name[LOCALE_enUS], races);
            out += "- " + line + DisplayRow(line) + "\n";
        }

    return out;
}

std::string ClassSpellsOf(Player* player, nlohmann::json const& arguments);
std::string ClassKindVerdict(std::string const& kindQuery, std::string const& classQuery);
std::string RidingRanks(Player* player);

std::string ClassSpells(Player* player, nlohmann::json const& arguments)
{
    std::string const race = ToLower(Trim(StringArgument(arguments, "race")));
    std::string const cls = ToLower(Trim(StringArgument(arguments, "class")));
    if (!race.empty())
    {
        std::string const lines = RaceClassLines(race, cls);
        return !lines.empty() ? "From the server's character creation data (show the entry or entries):\n" + lines
            : Miss(Acore::StringFormat("No playable race is called \"{}\" in this game version.", race));
    }

    if (BoolArgument(arguments, "riding"))
        if (std::string const ranks = RidingRanks(player); !ranks.empty())
            return ranks;

    if (std::string const kind = ToLower(Trim(StringArgument(arguments, "can_use"))); !kind.empty())
    {
        std::string const lines = ClassKindVerdict(kind, cls);
        return !lines.empty() ? "From the server's class rules (show the entry or entries; a class that can never "
                                "use it has no trainer for it anywhere):\n" + lines
            : Miss(Acore::StringFormat("\"{}\" is no kind of weapon or armor here. The kinds are: daggers, swords, maces, "
                  "axes, polearms, staves, fist weapons, bows, guns, crossbows, thrown weapons, wands, cloth, leather, "
                  "mail, plate, shields.", kind));
    }

    if (BoolArgument(arguments, "races") && !cls.empty())
    {
        std::string const lines = RaceClassLines({}, cls);
        return !lines.empty() ? "From the server's character creation data (show the entry):\n" + lines
            : Miss(Acore::StringFormat("No class is called \"{}\" in this game version.", cls));
    }

    return ClassSpellsOf(player, arguments);
}

std::string ClassSpellsOf(Player* player, nlohmann::json const& arguments)
{
    uint32 from = UIntArgument(arguments, "min_level", 0);
    uint32 to = UIntArgument(arguments, "max_level", 0);
    bool range = from || to;
    uint32 const level = player->GetLevel();
    if (range)
    {
        // One bound given means that single level.
        from = from ? from : to;
        to = to ? to : from;
        if (to < from)
            std::swap(from, to);
    }
    else
    {
        from = 1;
        to = level + ClassSpellsAhead;
    }

    // Every trainer of the class teaches much the same list; merge them by spell.
    // Another class can be asked about; then it is a plain list by level.
    uint8 classId = player->getClass();
    std::string const className = ToLower(Trim(StringArgument(arguments, "class")));
    if (!className.empty())
    {
        classId = 0;
        for (uint8 candidate = 1; candidate < MAX_CLASSES; ++candidate)
            if (ToLower(ClassNameOf(candidate)) == className)
                classId = candidate;

        if (!classId)
            return Miss(Acore::StringFormat("\"{}\" is not a class. Use warrior, paladin, hunter, rogue, priest, "
                "death knight, shaman, mage, warlock or druid.", className));
    }

    bool const own = classId == player->getClass();
    if (!own && !range)
    {
        range = true;
        from = level;
        to = level;
    }

    std::map<uint32, Trainer::Spell const*> spells;
    std::unordered_set<uint32> teachable; // what a trainer would teach this character right now
    try
    {
        for (Trainer::Trainer const* trainer : sObjectMgr->GetClassTrainers(classId))
            if (trainer && (!own || trainer->IsTrainerValidForPlayer(player)))
                for (Trainer::Spell const& spell : trainer->GetSpells())
                {
                    spells.emplace(spell.SpellId, &spell);
                    if (trainer->CanTeachSpell(player, &spell))
                        teachable.insert(spell.SpellId);
                }
    }
    catch (std::out_of_range const&)
    {
    }

    if (spells.empty())
        return "No class trainer on this server teaches this character's class anything.";

    struct Line
    {
        uint32      Level = 0;
        std::string Text;

        bool operator<(Line const& other) const { return std::tie(Level, Text) < std::tie(other.Level, other.Text); }
    };

    std::vector<Line> now;
    std::vector<Line> blocked;
    std::vector<Line> later;
    std::vector<Line> listed;
    uint32 cost = 0;
    uint32 known = 0;
    for (auto const& [spellId, spell] : spells)
    {
        bool const has = own && player->HasSpell(spellId);
        known += has;
        if (spell->ReqLevel < from || spell->ReqLevel > to)
            continue;

        // The trainers of both sides are read together: a spell of the other side (a mage's portal
        // to the other side's cities) is never one for this character.
        if (own && !has && !player->IsSpellFitByClassAndRace(spellId))
            continue;

        // A higher rank of a talent the character has not taken is not coming for it.
        uint32 const firstRank = sSpellMgr->GetFirstSpellInChain(spellId);
        bool const untakenTalent = own && firstRank != spellId && GetTalentSpellCost(firstRank)
            && !player->HasSpell(firstRank);

        std::string const label = Acore::StringFormat("{} - {}", SpellRef(spellId), Money(spell->MoneyCost));
        if (range)
            listed.push_back({ spell->ReqLevel, Acore::StringFormat("- level {}: {}{}{}\n", spell->ReqLevel, label,
                has ? ", already known" : "", DisplayRow(SpellRow(spellId,
                    Dim(Acore::StringFormat("level {}", spell->ReqLevel)), spell->MoneyCost,
                    has ? Good("known") : std::string()))) });
        else if (has)
            continue;
        else if (teachable.count(spellId))
        {
            now.push_back({ spell->ReqLevel, Acore::StringFormat("- {} (level {}){}\n", label, spell->ReqLevel,
                DisplayRow(SpellRow(spellId, {}, spell->MoneyCost))) });
            cost += spell->MoneyCost;
        }
        else if (spell->ReqLevel <= level)
        {
            // Why not, from the trainer's own row: Summon Felsteed wants Riding, a rank its earlier rank.
            // "Needs a talent" for all of them was wrong for most.
            std::string why;
            if (spell->ReqSkillLine && player->GetSkillValue(spell->ReqSkillLine) < spell->ReqSkillRank)
            {
                SkillLineEntry const* skill = sSkillLineStore.LookupEntry(spell->ReqSkillLine);
                why = Acore::StringFormat("needs {} {}", skill && skill->name[LOCALE_enUS] ? skill->name[LOCALE_enUS]
                                                                                        : "a skill", spell->ReqSkillRank);
            }

            for (uint32 const ability : spell->ReqAbility)
                if (ability && !player->HasSpell(ability) && why.empty())
                    why = Acore::StringFormat("needs {}{} first", GetTalentSpellCost(sSpellMgr->GetFirstSpellInChain(ability))
                        ? "the talent " : "", SpellLabel(ability));

            blocked.push_back({ spell->ReqLevel, Acore::StringFormat("- {} (level {}): {}\n", label, spell->ReqLevel,
                why.empty() ? std::string("another requirement of the trainer") : why) });
        }
        else if (!untakenTalent)
            later.push_back({ spell->ReqLevel, Acore::StringFormat("- level {}: {}{}\n", spell->ReqLevel, label,
                DisplayRow(SpellRow(spellId, Warn(Acore::StringFormat("from level {}", spell->ReqLevel)),
                    spell->MoneyCost))) });
    }

    std::string out = own
        ? Acore::StringFormat("Class trainers teach this character's class {} spells and ranks; the character is "
              "level {} and knows {} of them. Any trainer of the class teaches them (find one with find_nearby, role "
              "\"class trainer\").\n", spells.size(), level, known)
        : Acore::StringFormat("{} trainers teach {} spells and ranks. This is not the character's class.\n",
              ClassNameOf(classId), spells.size()) + ClassKindsLines(classId, to);
    auto const append = [&out](std::vector<Line>& lines)
    {
        std::sort(lines.begin(), lines.end());
        for (std::size_t i = 0; i < std::min(lines.size(), MaxSpellsListed); ++i)
            out += lines[i].Text;

        if (lines.size() > MaxSpellsListed)
            out += Acore::StringFormat("- ({} more; narrow with min_level and max_level)\n",
                lines.size() - MaxSpellsListed);
    };

    if (range)
    {
        out += Acore::StringFormat("Taught at level {} to {} ({}):\n", from, to, listed.size());
        if (listed.empty())
        {
            // Nothing at the levels asked for: say where the nearest new spells are.
            uint32 before = 0;
            uint32 after = 0;
            for (auto const& [spellId, spell] : spells)
            {
                if (spell->ReqLevel > to && (!after || spell->ReqLevel < after))
                    after = spell->ReqLevel;

                if (spell->ReqLevel < from && spell->ReqLevel > before)
                    before = spell->ReqLevel;
            }

            out += "- nothing new at these levels";
            if (after)
                out += Acore::StringFormat("; the next new spells come at level {}", after);

            if (before)
                out += Acore::StringFormat("; the last ones came at level {}", before);

            out += ". Say that; call again with that level for the list.\n";
        }

        append(listed);
        return out;
    }

    // Nothing to learn now: what comes next is the nearest level with something new, and only that
    // level is listed, each entry marked with its level. (A list of several levels with prices read
    // as "trainable now" once the sentence saying otherwise was gone.)
    uint32 nextLevel = 0;
    for (Line const& line : later)
        if (!nextLevel || line.Level < nextLevel)
            nextLevel = line.Level;

    if (now.empty())
    {
        later.erase(std::remove_if(later.begin(), later.end(),
            [nextLevel](Line const& line) { return line.Level != nextLevel; }), later.end());
        // The verdict row says the level for all of them: "from level 18" on every row under it is noise.
        if (ActiveRows && nextLevel)
            ActiveRows->DropPart(LookupFirstRow, Warn(Acore::StringFormat("from level {}", nextLevel)));

        out += nextLevel
            ? Acore::StringFormat("Verdict (worked out by the server): nothing can be learned at a trainer right now; "
                  "the next new spells come at level {} (the {} entr{} below). Show those entries, then say in one "
                  "sentence that nothing can be learned before level {}; do not name the spells in the sentence.{}\n",
                  nextLevel, later.size(), later.size() == 1 ? "y" : "ies", nextLevel,
                  DisplayRow(Parts({ Warn(Acore::StringFormat("nothing to learn before level {}", nextLevel)) })))
            : [&]
              {
                  // Nothing in the levels looked at (a bot that knows its spells well ahead): the first
                  // level past them with something it does not know yet.
                  uint32 beyond = 0;
                  for (auto const& [spellId, spell] : spells)
                      if (spell->ReqLevel > to && (!beyond || spell->ReqLevel < beyond) && !player->HasSpell(spellId)
                          && player->IsSpellFitByClassAndRace(spellId))
                          beyond = spell->ReqLevel;

                  return beyond
                      ? Acore::StringFormat("Verdict (worked out by the server): nothing can be learned at a trainer "
                            "right now; the character already knows everything up to level {}, and the next new spells "
                            "come at level {}. Say that in one sentence.{}\n", to, beyond,
                            DisplayRow(Parts({ Warn(Acore::StringFormat("nothing to learn before level {}", beyond)) })))
                      : "Verdict (worked out by the server): nothing can be learned at a trainer right "
                        "now, and nothing new is left to learn. Say that in one sentence."
                            + DisplayRow(Parts({ Dim("nothing left to learn at a trainer") })) + "\n";
              }();
    }
    else
    {
        out += Acore::StringFormat("Can be learned at a trainer right now (together {}; the player has {}):\n",
            Money(cost), Money(player->GetMoney()));
        append(now);
    }

    if (!blocked.empty())
    {
        out += "The level is reached but a trainer will not teach these yet; each line says what it needs first. Do "
               "not recommend them unless asked:\n";
        append(blocked);
    }

    if (!later.empty())
    {
        out += now.empty() ? Acore::StringFormat("Coming at level {}:\n", nextLevel)
                           : Acore::StringFormat("Coming in the next {} levels:\n", ClassSpellsAhead);
        append(later);
    }

    return out;
}

// The flight master standing at a flight point, as "npc:ID Name", or empty when none is spawned
// there. The player's faction decides between the two a shared town can have.
std::string FlightMasterAt(Player* player, TaxiNodesEntry const& node)
{
    struct Master
    {
        uint32     Entry = 0;
        SpawnPoint Where;
    };

    static std::vector<Master> const masters = []
    {
        std::vector<Master> out;
        for (auto const& [entry, points] : CreatureSpawns())
        {
            CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
            if (creature && (creature->npcflag & UNIT_NPC_FLAG_FLIGHTMASTER))
                for (SpawnPoint const& point : points)
                    out.push_back({ entry, point });
        }

        return out;
    }();

    uint32 best = 0;
    float bestDistance = FlightMasterRange;
    for (Master const& master : masters)
    {
        if (master.Where.Map != node.map_id)
            continue;

        float const distance = std::hypot(master.Where.X - node.x, master.Where.Y - node.y);
        if (distance >= bestDistance)
            continue;

        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(master.Entry);
        if (creature && NpcBarOf(creature->Entry, player, "serve").Barred())
            continue;

        best = master.Entry;
        bestDistance = distance;
    }

    return best ? NpcRef(best) : std::string();
}

// "Aerie Peak, The Hinterlands (flight master npc:8018 Guthrum Thunderfist)".
std::string FlightPointName(Player* player, TaxiNodesEntry const& node)
{
    std::string const master = FlightMasterAt(player, node);
    return master.empty() ? std::string(node.name[LOCALE_enUS])
                          : Acore::StringFormat("{} (flight master {})", node.name[LOCALE_enUS], master);
}

// How many creature loot tables list an item directly. Counted once.
uint32 CreaturesDropping(uint32 itemId)
{
    static std::unordered_map<uint32, uint32> const counts = []
    {
        std::unordered_map<uint32, uint32> out;
        for (auto const& [lootId, rows] : Sources().Contents[LOOT_KIND_CREATURE])
            for (LootContent const& row : rows)
                if (row.Item)
                    ++out[row.Item];

        return out;
    }();

    auto const found = counts.find(itemId);
    return found == counts.end() ? 0 : found->second;
}

// ---------------------------------------------------------------------------------------------
// flight_paths: boats and zeppelins
// ---------------------------------------------------------------------------------------------

// One boat or zeppelin line: its name and the places it stops at.
struct ShipRoute
{
    struct Stop
    {
        SpawnPoint  Where;
        uint32      Zone = 0;
        bool        Town = false;                // a flight point is next to it
        bool        Sides[2] = { false, false }; // which side that flight point serves: Horde, Alliance
        std::string Label;  // "Ratchet, The Barrens [[loc:17:63.7:38.6]]"
        std::string Search; // lower case: the town, the zone and the area, to match a name against
    };

    std::string       Name;
    std::vector<Stop> Stops;
};

// The lines that sail or fly in the open world, from the paths the server moves them along. A
// stop is named after the flight point next to it when there is one, since a dock itself often
// lies in an area without a name. Built once. World thread only.
std::vector<ShipRoute> const& ShipRoutes()
{
    static std::vector<ShipRoute> const routes = []
    {
        std::map<std::string, ShipRoute> byStops; // two ships on one line are one route
        for (auto const& [entry, object] : *sObjectMgr->GetGameObjectTemplates())
        {
            TransportTemplate const* transport = object.type == GAMEOBJECT_TYPE_MO_TRANSPORT
                ? sTransportMgr->GetTransportTemplate(entry) : nullptr;
            if (!transport || transport->inInstance)
                continue;

            // "Ship (The Lady Mehley)" -> "The Lady Mehley"
            ShipRoute route;
            route.Name = object.name;
            if (std::size_t const open = route.Name.rfind('('); open != std::string::npos && route.Name.back() == ')')
                route.Name = route.Name.substr(open + 1, route.Name.size() - open - 2);

            std::string key;
            for (KeyFrame const& frame : transport->keyFrames)
            {
                if (!frame.IsStopFrame() || !IsOpenWorldMap(frame.Node->mapid))
                    continue;

                SpawnPoint const point{ frame.Node->mapid, frame.Node->x, frame.Node->y, frame.Node->z };
                if (std::any_of(route.Stops.begin(), route.Stops.end(), [&point](ShipRoute::Stop const& known)
                    {
                        return known.Where.Map == point.Map
                            && std::hypot(known.Where.X - point.X, known.Where.Y - point.Y) < ShipStopRange;
                    }))
                    continue;

                ShipRoute::Stop stop;
                stop.Where = point;
                uint32 areaId = 0;
                sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, stop.Zone, areaId, point.Map, point.X, point.Y, point.Z);

                std::string town;
                float best = ShipStopRange;
                for (uint32 i = 0; i < sTaxiNodesStore.GetNumRows(); ++i)
                {
                    TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(i);
                    // Real flight points only: the data has points for scenery and quest flights too.
                    uint32 const maskField = node ? (node->ID - 1) / 32 : TaxiMaskSize;
                    if (!node || node->map_id != point.Map || !node->name[LOCALE_enUS] || maskField >= TaxiMaskSize
                        || !(sTaxiNodesMask[maskField] & (1u << ((node->ID - 1) % 32)))
                        || (!node->MountCreatureID[0] && !node->MountCreatureID[1])
                        || !sTaxiPathSetBySource.count(node->ID))
                        continue;

                    // A neutral town can have a flight point for each side (Booty Bay): the town
                    // serves whoever any of them serves.
                    float const distance = std::hypot(node->x - point.X, node->y - point.Y);
                    if (distance >= ShipStopRange)
                        continue;

                    stop.Town = true;
                    stop.Sides[0] = stop.Sides[0] || node->MountCreatureID[0] != 0;
                    stop.Sides[1] = stop.Sides[1] || node->MountCreatureID[1] != 0;
                    if (distance < best)
                    {
                        best = distance;
                        town = node->name[LOCALE_enUS];
                    }
                }

                std::string const place = PlaceText(point);
                std::size_t const marker = place.find(" [[loc:");
                stop.Label = town.empty() ? place : town + (marker == std::string::npos ? "" : place.substr(marker));
                stop.Search = ToLower(town + " " + place.substr(0, marker));
                key += stop.Label + "|";
                route.Stops.push_back(std::move(stop));
            }

            if (route.Stops.size() >= 2)
                byStops.emplace(std::move(key), std::move(route));
        }

        std::vector<ShipRoute> out;
        for (auto& [key, route] : byStops)
            out.push_back(std::move(route));

        return out;
    }();
    return routes;
}

// The lines with a stop that `wanted` accepts, one per line, for a character of the player's side.
// A line is the other side's when one of its stops is a town only they can fly from (Grom'gol,
// Orgrimmar), or, for a stop with no flight point next to it, when it lies on their home ground.
// The zone alone does not tell: the neutral port of Ratchet lies in a Horde zone.
std::string PointText(Player* player, uint32 map, float x, float y, float z)
{
    SpawnPoint const point{ map, x, y, z };
    return PlaceText(point) + (player ? DistanceText(player, point) : std::string());
}

std::string PointWaypoint(Player* player, uint32 map, float x, float y, float z)
{
    return Waypoint(player, SpawnPoint{ map, x, y, z });
}

std::string PointWhere(Player* player, uint32 map, float x, float y, float z)
{
    return Where(player, SpawnPoint{ map, x, y, z });
}

std::string ShipLines(Player* player, std::function<bool(ShipRoute::Stop const&)> const& wanted, bool rows,
    std::function<bool(ShipRoute::Stop const&)> const& also = nullptr)
{
    uint32 const hostileTeam = player->GetTeamId() == TEAM_ALLIANCE ? AREATEAM_HORDE : AREATEAM_ALLY;
    uint32 const side = player->GetTeamId() == TEAM_ALLIANCE ? 1 : 0;
    std::string out;
    for (ShipRoute const& route : ShipRoutes())
    {
        if (std::none_of(route.Stops.begin(), route.Stops.end(), wanted)
            || (also && std::none_of(route.Stops.begin(), route.Stops.end(), also)))
            continue;

        if (std::any_of(route.Stops.begin(), route.Stops.end(), [hostileTeam, side](ShipRoute::Stop const& stop)
            {
                if (stop.Town)
                    return !stop.Sides[side];

                AreaTableEntry const* zone = sAreaTableStore.LookupEntry(stop.Zone);
                return zone && zone->team == hostileTeam;
            }))
            continue;

        std::string stops;
        std::string towns;
        for (ShipRoute::Stop const& stop : route.Stops)
        {
            stops += (stops.empty() ? "" : " and ") + stop.Label;
            towns += (towns.empty() ? "" : " - ") + stop.Label.substr(0, stop.Label.find_first_of(",["));
        }

        out += Acore::StringFormat("- {}: sails or flies between {}{}\n", route.Name, stops,
            rows ? DisplayRow(Parts({ route.Name, Dim(std::string(Trim(towns))), Dim("boat or zeppelin, free") }))
                 : std::string());
    }

    return out;
}

// Every boat, zeppelin and other line that stops at a named place, whichever side it belongs to: "which boat
// goes to Valgarde" asked by a Horde character got that character's own route, and "is there a boat from
// Rut'theran to Auberdine" could not be confirmed. Says which side can ride each.
// A way through a small map of its own with two doors in the open world (the Deeprun Tram), by its name or
// by a place one of its doors stands in: "where does the Deeprun Tram go" had no lookup to answer it.
std::string TunnelsAt(std::string const& wanted, std::size_t& found)
{
    std::map<uint32, std::vector<AreaTrigger const*>> doors; // inner map -> its doors in the open world
    for (auto const& [triggerId, teleport] : sObjectMgr->GetAllAreaTriggerTeleports())
        if (AreaTrigger const* trigger = sObjectMgr->GetAreaTrigger(triggerId);
            trigger && IsOpenWorldMap(trigger->map) && teleport.target_mapId != trigger->map)
            if (MapEntry const* inner = sMapStore.LookupEntry(teleport.target_mapId);
                inner && !inner->Instanceable() && !inner->IsContinent())
                doors[teleport.target_mapId].push_back(trigger);

    std::string out;
    for (auto const& [inner, entrances] : doors)
    {
        MapEntry const* map = sMapStore.LookupEntry(inner);
        std::string const name = map && map->name[LOCALE_enUS] ? map->name[LOCALE_enUS] : "";
        // Two doors far apart: the two ends.
        AreaTrigger const* first = nullptr;
        AreaTrigger const* second = nullptr;
        for (AreaTrigger const* a : entrances)
            for (AreaTrigger const* b : entrances)
                if (!first && a != b && (a->map != b->map || std::hypot(a->x - b->x, a->y - b->y) > 1800.0f))
                {
                    first = a;
                    second = b;
                }

        if (name.empty() || !first)
            continue;

        std::string const ends = PlaceText({ first->map, first->x, first->y, first->z }) + " and "
            + PlaceText({ second->map, second->x, second->y, second->z });
        if (ToLower(name).find(wanted) == std::string::npos && ToLower(ends).find(wanted) == std::string::npos)
            continue;

        ++found;
        out += Acore::StringFormat("- {}: runs between {} (free, no flight point needed; walk in at either end){}\n", name,
            ends, DisplayRow(Acore::StringFormat("The {} runs between {} and {} (free).", name,
                      PlaceLinkAt(first->map, first->x, first->y, first->z),
                      PlaceLinkAt(second->map, second->x, second->y, second->z))));
    }

    return out;
}

std::string TransportsAt(std::string const& place, std::string const& other)
{
    std::string const wanted = ToLower(std::string(Trim(place)));
    std::string const second = ToLower(std::string(Trim(other)));
    auto const stopsAt = [](ShipRoute const& route, std::string const& name)
    {
        return std::any_of(route.Stops.begin(), route.Stops.end(),
            [&name](ShipRoute::Stop const& stop) { return stop.Search.find(name) != std::string::npos; });
    };
    // Whether a side can ride it: no stop is at a town of the other side only, or in the other side's land.
    auto const rides = [](ShipRoute const& route, uint32 side)
    {
        uint32 const hostileTeam = side == 1 ? AREATEAM_HORDE : AREATEAM_ALLY;
        return std::none_of(route.Stops.begin(), route.Stops.end(), [hostileTeam, side](ShipRoute::Stop const& stop)
        {
            if (stop.Town)
                return !stop.Sides[side];

            AreaTableEntry const* zone = sAreaTableStore.LookupEntry(stop.Zone);
            return zone && zone->team == hostileTeam;
        });
    };

    std::string out;
    std::size_t found = 0;
    for (ShipRoute const& route : ShipRoutes())
    {
        if (wanted.size() < 3 || !stopsAt(route, wanted) || (!second.empty() && !stopsAt(route, second)))
            continue;

        ++found;
        std::string stops;
        std::string links;
        for (ShipRoute::Stop const& stop : route.Stops)
        {
            stops += (stops.empty() ? "" : " and ") + stop.Label;
            links += (links.empty() ? "" : " and ") + PlaceTextLink(stop.Label);
        }

        bool const horde = rides(route, 0);
        bool const alliance = rides(route, 1);
        char const* const who = horde && alliance ? "both sides" : alliance ? "Alliance only" : horde ? "Horde only" : "";
        out += Acore::StringFormat("- {}: sails or flies between {} (free{}{}){}\n", route.Name, stops, *who ? ", " : "", who,
            DisplayRow(Acore::StringFormat("{} runs between {} ({}{}).", route.Name, links, "free", *who ? std::string(", ") + who : std::string())));
    }

    // The tram and the like: by name, or by a place it has a door in.
    if (second.empty() && wanted.size() >= 3)
        out += TunnelsAt(wanted, found);

    if (!found)
        return Miss(second.empty()
            ? Acore::StringFormat("No boat, zeppelin or other line stops at a place called \"{}\".", place)
            : Acore::StringFormat("Verdict (worked out by the server): no boat, zeppelin or other line runs between \"{}\" "
                  "and \"{}\".", place, other));

    return Acore::StringFormat("The boats, zeppelins and other lines that stop at \"{}\"{} (all of them, whichever "
            "side; each says who can ride it). Show every one:\n", place,
            second.empty() ? std::string() : " and at \"" + other + "\"") + out;
}

// The flights to take from the discovered point nearest to the player to the point called `to`,
// over points the character has discovered: the same connections the flight master's map offers.
bool InTaxiNetwork(TaxiNodesEntry const& node);

// The piece of land a point is on. One map (530) holds three that no road joins: Outland, the blood
// elves' Quel'Thalas and the draenei isles; a route treated them as one and sent a draenei on foot
// from the Ghostlands to the Exodar.
uint32 Landmass(uint32 map, float x, float y)
{
    if (map != 530)
        return map;

    return y > -3000.0f ? 530u : x > 3000.0f ? 5301u : 5302u;
}

uint32 Landmass(SpawnPoint const& point) { return Landmass(point.Map, point.X, point.Y); }

// On the same piece of land as the character: what "this continent" and a distance in yards mean.
// The map alone put Shattrath "17000 yards away, on this continent" for a draenei in the Exodar.
bool OnPlayersLand(Player* player, uint32 map, float x, float y)
{
    return Landmass(map, x, y) == Landmass(player->GetMapId(), player->GetPositionX(), player->GetPositionY());
}

// What a player calls the land a point is on. The blood elf and draenei lands are stored on
// Outland's map, but nobody thinks of Eversong Woods or Bloodmyst Isle as Outland.
std::string LandName(uint32 map, float x, float y)
{
    switch (Landmass(map, x, y))
    {
        case 5301: return "Quel'Thalas (north of the Eastern Kingdoms)";
        case 5302: return "the Azuremyst isles (off Kalimdor)";
        default:   break;
    }

    MapEntry const* entry = sMapStore.LookupEntry(map);
    return entry && entry->name[LOCALE_enUS] ? entry->name[LOCALE_enUS] : "unknown continent";
}

// The Ebon Hold's flight point: its flight master serves Death Knights only, so for any other class it
// is neither missing nor a way to travel.
bool DeathKnightOnlyNode(TaxiNodesEntry const& node, Player* player)
{
    return player && player->getClass() != CLASS_DEATH_KNIGHT && node.name[LOCALE_enUS]
        && std::string_view(node.name[LOCALE_enUS]).substr(0, 7) == "Acherus";
}

// The last step when the flight point a route ends at is not the place asked for, but a portal there
// leads into it (Rut'theran Village to Darnassus). Empty otherwise.
std::string OnwardPortal(SpawnPoint const& end, std::string const& to)
{
    AreaTableEntry const* wanted = FindArea(to);
    if (!wanted)
        wanted = FindZone(to);

    if (!wanted)
        return {};

    auto const inWanted = [wanted](uint32 map, float x, float y, float z)
    {
        uint32 zoneId = 0;
        uint32 areaId = 0;
        sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, map, x, y, z);
        return zoneId == wanted->ID || areaId == wanted->ID;
    };

    if (inWanted(end.Map, end.X, end.Y, end.Z))
        return {};

    for (auto const& [triggerId, teleport] : sObjectMgr->GetAllAreaTriggerTeleports())
        if (AreaTrigger const* trigger = sObjectMgr->GetAreaTrigger(triggerId);
            trigger && trigger->map == end.Map && std::hypot(trigger->x - end.X, trigger->y - end.Y) < 400.0f
            && inWanted(teleport.target_mapId, teleport.target_X, teleport.target_Y, teleport.target_Z))
            return Acore::StringFormat("- from there into {}: walk through the portal at {}{}\n",
                wanted->area_name[LOCALE_enUS], PlaceText({ trigger->map, trigger->x, trigger->y, trigger->z }),
                DisplayRow(Flow(Parts({ "Then walk through the portal to",
                    PlaceLinkAt(teleport.target_mapId, teleport.target_X, teleport.target_Y, teleport.target_Z) }))));

    return {};
}

// A way under or through the ground between two places of one continent: a small map of its own
// that two doors in the open world lead into (the Deeprun Tram, Stormwind to Ironforge). Free and
// needs no flight point. Empty when the start and the end are not at its two doors.
std::string TunnelNote(SpawnPoint const& from, SpawnPoint const& to)
{
    constexpr float NearDoor = 900.0f;
    std::map<uint32, std::vector<AreaTrigger const*>> doors; // inner map -> its doors in the open world
    for (auto const& [triggerId, teleport] : sObjectMgr->GetAllAreaTriggerTeleports())
        if (AreaTrigger const* trigger = sObjectMgr->GetAreaTrigger(triggerId);
            trigger && IsOpenWorldMap(trigger->map) && teleport.target_mapId != trigger->map)
            // A small map of the open world that is no continent (the tram's map 369).
            if (MapEntry const* inner = sMapStore.LookupEntry(teleport.target_mapId);
                inner && !inner->Instanceable() && !inner->IsContinent())
                doors[teleport.target_mapId].push_back(trigger);

    for (auto const& [inner, entrances] : doors)
        for (AreaTrigger const* a : entrances)
            for (AreaTrigger const* b : entrances)
                if (a != b && a->map == from.Map && b->map == to.Map
                    && std::hypot(a->x - from.X, a->y - from.Y) < NearDoor && std::hypot(b->x - to.X, b->y - to.Y) < NearDoor
                    && std::hypot(a->x - b->x, a->y - b->y) > 2 * NearDoor)
                {
                    MapEntry const* map = sMapStore.LookupEntry(inner);
                    // An entry of its own, so it is shown with the flight: left in the text, the model
                    // gave the flight alone.
                    std::string const name = map && map->name[LOCALE_enUS] ? map->name[LOCALE_enUS] : "a tunnel";
                    return Acore::StringFormat("- or, free and without a flight point: the {} links the two; go in at {} "
                        "and come out at {}{}\n", name, PlaceText({ a->map, a->x, a->y, a->z }),
                        PlaceText({ b->map, b->x, b->y, b->z }),
                        DisplayRow(Parts({ "Or free: " + name, PlaceLinkAt(a->map, a->x, a->y, a->z), "to",
                            PlaceLinkAt(b->map, b->x, b->y, b->z) })));
                }

    return {};
}

std::string FlightRoute(Player* player, std::string const& to, bool* crossing = nullptr, SpawnPoint const* fromPoint = nullptr,
    int forSide = -1)
{
    // Asked about someone else ("how does a Horde player get from Orgrimmar to Undercity"): the start
    // and the side are the ones stated, and every flight point of that side counts as discovered,
    // since the lookups know nothing of that character.
    bool const other = fromPoint || forSide >= 0;
    bool const alliance = forSide >= 0 ? forSide == 1 : player->GetTeamId() == TEAM_ALLIANCE;
    SpawnPoint const origin = fromPoint ? *fromPoint
        : SpawnPoint{ player->GetMapId(), player->GetPositionX(), player->GetPositionY(), player->GetPositionZ() };
    auto const known = [&](uint32 node) { return other || player->m_taxi.IsTaximaskNodeKnown(node); };
    auto const fromOrigin = [&](float x, float y, float z)
    {
        return std::sqrt((x - origin.X) * (x - origin.X) + (y - origin.Y) * (y - origin.Y) + (z - origin.Z) * (z - origin.Z));
    };
    // The arrow that sets a waypoint is measured from the asker: left out when the route is not the asker's.
    auto const arrow = [&](SpawnPoint const& point) { return other ? std::string() : Waypoint(player, point); };
    // One part of a way as a row that reads on its own: what to do, where (the arrow with its distance on
    // the asker's own map, else the name), and a note. The name is added when the arrow's place is another
    // one ("<Teldrassil>" for Rut'theran Village). Rows that began with a bare arrow and a name ("<Orgrimmar>
    // Orgrimmar, Durotar  on foot") said the place twice and the action last.
    auto const leg = [&](char const* action, SpawnPoint const& where, std::string const& name, std::string const& note)
    {
        std::string const way = arrow(where);
        std::string const shortName = name.substr(0, name.find(','));
        // One sentence with the place last: the client draws a waypoint that has no link of its own at the END
        // of the line, so a remark written behind it stood in front of the place ("Walk to ! flight master not
        // discovered  <Mudsprocket>"). The remark opens the row instead.
        std::string verb = action;
        if (!note.empty() && !verb.empty())
            verb[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(verb[0])));

        return DisplayRow(Flow(Parts({ note.empty() ? verb : note + ": " + verb,
            way.empty() || way.find(shortName) != std::string::npos ? std::string() : shortName,
            way.empty() ? shortName : way })));
    };
    auto const distanceText = [&](SpawnPoint const& point) { return other ? std::string() : DistanceText(player, point); };
    uint32 const side = alliance ? 1 : 0;
    // Only points of the real network: the data also holds developers' and quest-flight points ("CC
    // Prologue - GT - Battle Flight - Start" was once given as where a journey begins).
    auto const usable = [side, player, other](TaxiNodesEntry const* node)
    {
        return node && node->MountCreatureID[side] && node->name[LOCALE_enUS] && *node->name[LOCALE_enUS]
            && IsOpenWorldMap(node->map_id) && (other || !DeathKnightOnlyNode(*node, player)) && InTaxiNetwork(*node);
    };

    std::vector<NameMatch> matches;
    TaxiNodesEntry const* start = nullptr;
    float startDistance = 0.0f;
    std::string const wanted = ToLower(to);
    for (uint32 i = 0; i < sTaxiNodesStore.GetNumRows(); ++i)
    {
        TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(i);
        if (!usable(node))
            continue;

        MatchName(node->name[LOCALE_enUS], wanted, node->ID, matches);
        if (node->map_id != origin.Map || !known(node->ID))
            continue;

        float const distance = fromOrigin(node->x, node->y, node->z);
        if (!start || distance < startDistance)
        {
            start = node;
            startDistance = distance;
        }
    }

    bool continentTarget = false; // a whole continent was asked for, not a place on it
    // A continent by name ("Northrend", "Outland"): its flight point nearest to where a boat or a
    // portal from elsewhere lands.
    if (matches.empty())
        for (uint32 const mapId : { 0u, 1u, 530u, 571u })
        {
            MapEntry const* map = sMapStore.LookupEntry(mapId);
            if (!map || !map->name[LOCALE_enUS] || ToLower(map->name[LOCALE_enUS]) != wanted
                || mapId == origin.Map)
                continue;

            auto const north = [mapId](float y) { return mapId != 530 || y > -3000.0f; };
            std::vector<std::pair<float, float>> landings;
            for (ShipRoute const& route : ShipRoutes())
                for (ShipRoute::Stop const& stop : route.Stops)
                    if (stop.Where.Map == mapId && north(stop.Where.Y))
                        landings.emplace_back(stop.Where.X, stop.Where.Y);

            for (auto const& [triggerId, teleport] : sObjectMgr->GetAllAreaTriggerTeleports())
                if (AreaTrigger const* trigger = sObjectMgr->GetAreaTrigger(triggerId);
                    trigger && teleport.target_mapId == mapId && trigger->map != mapId && IsOpenWorldMap(trigger->map))
                    landings.emplace_back(teleport.target_X, teleport.target_Y);

            TaxiNodesEntry const* best = nullptr;
            float bestDistance = 0.0f;
            for (uint32 i = 0; i < sTaxiNodesStore.GetNumRows(); ++i)
            {
                TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(i);
                if (!usable(node) || node->map_id != mapId || !north(node->y) || !InTaxiNetwork(*node)
                    || FlightMasterAt(player, *node).empty())
                    continue;

                for (auto const& [x, y] : landings)
                    if (float const distance = std::hypot(node->x - x, node->y - y); !best || distance < bestDistance)
                    {
                        best = node;
                        bestDistance = distance;
                    }
            }

            if (best)
            {
                matches.push_back(NameMatch{ best->ID, 0, 0 });
                continentTarget = true;
            }
        }

    // A city or zone by name that no flight point is named after ("Darnassus", whose flight point is
    // Rut'theran Village): the flight point of this side nearest to the middle of it.
    if (matches.empty())
        if (AreaTableEntry const* place = FindZone(to); place && IsOpenWorldMap(place->mapid))
        {
            float x = 50.0f, y = 50.0f;
            ZoneToMap(x, y, place->ID);
            TaxiNodesEntry const* best = nullptr;
            float bestAway = 4000.0f;
            if (x != 50.0f || y != 50.0f)
                for (uint32 i = 0; i < sTaxiNodesStore.GetNumRows(); ++i)
                    if (TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(i);
                        usable(node) && node->map_id == place->mapid && InTaxiNetwork(*node))
                        if (float const away = std::hypot(node->x - x, node->y - y); away < bestAway)
                        {
                            best = node;
                            bestAway = away;
                        }

            if (best)
                matches.push_back(NameMatch{ best->ID, 0, 0 });
        }

    if (matches.empty())
        return Miss(Acore::StringFormat("No flight point of the player's faction has \"{}\" in its name. Flight "
            "points are named after the town and its zone, for example \"Ironforge, Dun Morogh\"; call flight_paths "
            "with a zone to see the names there.", to));

    std::sort(matches.begin(), matches.end());
    TaxiNodesEntry const* target = sTaxiNodesStore.LookupEntry(matches.front().Id);

    // Asked for the city or zone the character stands in: it is there. ("Darnassus is reached on foot, 118
    // yards south-east" was said to a character inside Darnassus.)
    if (!other)
        if (AreaTableEntry const* place = FindZone(to); place && place->mapid == origin.Map
            && (place->flags & AREA_FLAG_CAPITAL) && (player->GetZoneId() == place->ID || player->GetAreaId() == place->ID))
            return Acore::StringFormat("Verdict (worked out by the server): the character is already in {}. Say that; "
                "no route is needed.{}\n", place->area_name[LOCALE_enUS],
                DisplayRow(Parts({ Good(std::string("already in ") + place->area_name[LOCALE_enUS]) })));

    // A city asked for by name whose flight point lies outside it (Darnassus, whose flight point is
    // Rut'theran Village): from the same land and nearer than that flight point, the way is a walk to
    // the city itself. From Dolanaar Darnassus is a walk west, Rut'theran lies 1740 yards south.
    // Only for a capital, and only when the city is nearer than that flight point: at Rut'theran itself
    // the way in is the portal (see OnwardPortal), and "Elwynn Forest" is no city to walk to.
    if (AreaTableEntry const* place = FindZone(to); place && place->mapid == origin.Map
        && (place->flags & AREA_FLAG_CAPITAL)
        && sMapMgr->GetZoneId(PHASEMASK_NORMAL, target->map_id, target->x, target->y, target->z) != place->ID)
    {
        float x = 50.0f, y = 50.0f;
        ZoneToMap(x, y, place->ID);
        float const cityAway = std::hypot(x - origin.X, y - origin.Y);
        if ((x != 50.0f || y != 50.0f) && Landmass(place->mapid, x, y) == Landmass(origin.Map, origin.X, origin.Y)
            // The flight point far above or below the character is no walk at all (Rut'theran lies at the
            // foot of the tree, 1300 yards under Teldrassil), however near it is on the map.
            && (cityAway < std::hypot(target->x - origin.X, target->y - origin.Y)
                || std::fabs(target->z - origin.Z) > 300.0f))
        {
            SpawnPoint const city{ place->mapid, x, y, origin.Z };
            return Acore::StringFormat("Verdict (worked out by the server): {} has no flight point of its own and "
                "its flight point ({}) lies outside it: it is reached on foot, {:.0f} yards {} in a straight line. Say "
                "that; name no boat or flight.{}\n", place->area_name[LOCALE_enUS], target->name[LOCALE_enUS], cityAway,
                CompassDirection(x - origin.X, y - origin.Y),
                // One place part, the city by its own name (the arrow's label came from the middle of the map:
                // "The Dead Scar" for Silvermoon), and the walk said in the row.
                DisplayRow(Parts({ LabelledPlace(place->ID, x, y, place->area_name[LOCALE_enUS]),
                    Dim(Acore::StringFormat("on foot, {:.0f} yd {}", cityAway, CompassDirection(x - origin.X, y - origin.Y))),
                    Dim("no flight point of its own") })));
        }
    }

    // No flight point discovered on this continent: a place here is reached on foot, and the way is
    // told as a distance and a direction. (Another continent is handled below: boats need no flight.)
    uint32 const ownLand = Landmass(origin.Map, origin.X, origin.Y);
    uint32 const targetLand = Landmass(target->map_id, target->x, target->y);
    if (!start && targetLand == ownLand)
    {
        SpawnPoint const goal{ target->map_id, target->x, target->y, target->z };
        return Acore::StringFormat("The character has not discovered any flight point on this continent, so it cannot "
            "fly anywhere here. {} is {:.0f} yards {} of it in a straight line, on foot; the lookups cannot route over "
            "the ground.{}\n", target->name[LOCALE_enUS], fromOrigin(goal.X, goal.Y, goal.Z),
            CompassDirection(goal.X - origin.X, goal.Y - origin.Y),
            leg("On foot to", goal, CleanName(target->name[LOCALE_enUS], 50), Warn("no flight point discovered")));
    }
    std::string out;
    if (targetLand != ownLand)
    {
        // Another continent: the crossing is worked out below, whatever is discovered over there.
        if (!known(target->ID))
            out = Acore::StringFormat("The character has not discovered the flight point {} yet. ",
                target->name[LOCALE_enUS]);
    }
    else if (!known(target->ID))
    {
        // Fly to the discovered point closest to it and walk the rest.
        TaxiNodesEntry const* closest = nullptr;
        float best = 0.0f;
        for (uint32 i = 0; i < sTaxiNodesStore.GetNumRows(); ++i)
        {
            TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(i);
            if (!usable(node) || node->map_id != target->map_id || !known(node->ID))
                continue;

            float const distance = std::hypot(node->x - target->x, node->y - target->y);
            if (!closest || distance < best)
            {
                closest = node;
                best = distance;
            }
        }

        out = Acore::StringFormat("The character has NOT discovered {} ({}), so no flight goes there yet. ",
            target->name[LOCALE_enUS], PlaceText({ target->map_id, target->x, target->y, target->z }));
        if (!closest)
            return out + "No discovered flight point is on that continent either.";

        // The place asked for is a zone, and it begins nearer to where the character stands than the
        // flight would end from it: it is next door.
        if (AreaTableEntry const* zone = FindZone(to); zone && zone->mapid == origin.Map
            && zone->area_name[LOCALE_enUS])
        {
            // How far the zone really is: the nearest creature that stands in it. (The rectangle of
            // its map overlaps its neighbours and made Un'Goro begin 595 yards from Gadgetzan.)
            float edge = 1.0e9f;
            SpawnPoint const* nearest = nullptr;
            for (auto const& [entry, points] : CreatureSpawns())
                for (SpawnPoint const& point : points)
                {
                    if (point.Map != origin.Map || !MayBeInZone(zone->ID, point.X, point.Y))
                        continue;

                    float const distance = fromOrigin(point.X, point.Y, point.Z);
                    if (distance < edge
                        && sMapMgr->GetZoneId(PHASEMASK_NORMAL, point.Map, point.X, point.Y, point.Z) == zone->ID)
                    {
                        edge = distance;
                        nearest = &point;
                    }
                }

            if (nearest && edge <= best)
                return out + Acore::StringFormat("{} itself begins about {:.0f} yards {} of where the character "
                    "stands, nearer than any discovered flight point would bring it: it is reached on foot from "
                    "here. The tools cannot plan a route over the ground.{}\n", zone->area_name[LOCALE_enUS],
                    edge, CompassDirection(nearest->X - origin.X, nearest->Y - origin.Y),
                    leg("On foot to", *nearest, CleanName(zone->area_name[LOCALE_enUS], MaxPlaceLabelBytes),
                        Warn("its flight point is not discovered")));
        }

        // Standing nearer to it than any flight point the character knows: flying would lead away.
        if (target->map_id == origin.Map)
            if (float const own = fromOrigin(target->x, target->y, target->z); own <= best * 1.25f)
                return out + Acore::StringFormat("The character already stands nearer to it than any flight point it "
                    "has discovered: {:.0f} yards {} from here. No flight helps; it is reached on foot, and the tools "
                    "cannot plan a route over the ground.{}\n", own,
                    CompassDirection(target->x - origin.X, target->y - origin.Y),
                    leg("On foot to", { target->map_id, target->x, target->y, target->z }, CleanName(target->name[LOCALE_enUS], 50),
                        Warn("its flight point is not discovered")));

        out += Acore::StringFormat("The discovered point closest to it is {}, {:.0f} yards away; the rest is on foot. "
            "Route to that point:\n", closest->name[LOCALE_enUS], best);
        target = closest;
    }

    // A flight master right where the character stands that it has not talked to yet, while the start
    // it knows is far (Nijel's Point 133 yards off, the route starting from Auberdine 6131 yards away):
    // when flights lead from it to the place asked for, the trip starts there, and its row says to
    // talk to the flight master first. (As a sentence before the route it was left out of the answer.)
    bool freshStart = false;
    if (!other && start && startDistance > 1000.0f && start->ID != target->ID)
        for (uint32 i = 0; i < sTaxiNodesStore.GetNumRows() && !freshStart; ++i)
        {
            TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(i);
            if (!usable(node) || node->map_id != origin.Map || !InTaxiNetwork(*node) || known(node->ID)
                || fromOrigin(node->x, node->y, node->z) >= 300.0f)
                continue;

            std::set<uint32> seen{ node->ID };
            std::deque<uint32> open{ node->ID };
            while (!open.empty() && !seen.count(target->ID))
            {
                uint32 const at = open.front();
                open.pop_front();
                auto const connections = sTaxiPathSetBySource.find(at);
                if (connections == sTaxiPathSetBySource.end())
                    continue;

                for (auto const& [destination, path] : connections->second)
                    if (!seen.count(destination) && usable(sTaxiNodesStore.LookupEntry(destination))
                        && known(destination))
                    {
                        seen.insert(destination);
                        open.push_back(destination);
                    }
            }

            if (seen.count(target->ID))
            {
                start = node;
                startDistance = fromOrigin(node->x, node->y, node->z);
                freshStart = true;
            }
        }

    // Fewest flights first: a breadth-first walk over the connections between discovered points.
    std::map<uint32, uint32> cameFrom;
    if (start)
        cameFrom[start->ID] = 0;

    std::map<uint32, uint32> price;
    std::deque<uint32> queue;
    if (start)
        queue.push_back(start->ID);

    while (!queue.empty() && !cameFrom.count(target->ID))
    {
        uint32 const at = queue.front();
        queue.pop_front();
        auto const connections = sTaxiPathSetBySource.find(at);
        if (connections == sTaxiPathSetBySource.end())
            continue;

        for (auto const& [destination, path] : connections->second)
        {
            if (cameFrom.count(destination) || !usable(sTaxiNodesStore.LookupEntry(destination))
                || !known(destination))
                continue;

            cameFrom[destination] = at;
            price[destination] = path ? path->price : 0;
            queue.push_back(destination);
        }
    }

    // The place asked for is itself the nearest flight point the character knows, but it stands far
    // from it: no flight helps, it is a walk.
    if (start && start->ID == target->ID && startDistance > 300.0f)
    {
        SpawnPoint const goal{ target->map_id, target->x, target->y, target->z };
        // A flight point close by that the character has not discovered would open a flight.
        TaxiNodesEntry const* undiscovered = nullptr;
        float undiscoveredAway = 1500.0f;
        for (uint32 i = 0; i < sTaxiNodesStore.GetNumRows(); ++i)
            if (TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(i);
                usable(node) && node->map_id == origin.Map && InTaxiNetwork(*node) && !known(node->ID))
                if (float const away = fromOrigin(node->x, node->y, node->z); away < undiscoveredAway)
                {
                    undiscovered = node;
                    undiscoveredAway = away;
                }

        if (undiscovered && undiscoveredAway * 2.0f < startDistance)
            return out + Acore::StringFormat("Verdict (worked out by the server): walk {:.0f} yards to the flight master "
                "at {}, which the character has not discovered yet, and fly from there: {} itself is discovered. "
                "(Without that it is {:.0f} yards {} on foot.)\n- first: the flight master to discover{}\n- then: fly from "
                "there{}\nThese entries are the whole way in order: show all of them, in this order.\n", undiscoveredAway, undiscovered->name[LOCALE_enUS],
                target->name[LOCALE_enUS], startDistance, CompassDirection(goal.X - origin.X, goal.Y - origin.Y),
                leg("Walk to", { undiscovered->map_id, undiscovered->x, undiscovered->y, undiscovered->z },
                    CleanName(undiscovered->name[LOCALE_enUS], 50), Warn("flight master not discovered: talk to it first")),
                leg("Then fly to", goal, CleanName(target->name[LOCALE_enUS], 50), std::string()));

        return out + Acore::StringFormat("Verdict (worked out by the server): the character CANNOT fly to {} from here: "
            "that is itself the nearest flight point it has discovered, {:.0f} yards {} of it, so the way is on foot "
            "(the lookups cannot route over the ground).{}{}\n", target->name[LOCALE_enUS], startDistance,
            CompassDirection(goal.X - origin.X, goal.Y - origin.Y), std::string(),
            leg("On foot to", goal, CleanName(target->name[LOCALE_enUS], 50), Warn("no flight helps")))
            + TunnelNote(origin, goal);
    }

    if (start && start->ID == target->ID)
        return out + Acore::StringFormat("{} is the flight point the character is nearest to already: {}{}.",
            FlightPointName(player, *start), PlaceText({ start->map_id, start->x, start->y, start->z }),
            distanceText({ start->map_id, start->x, start->y, start->z }));

    if (!cameFrom.count(target->ID) && targetLand != ownLand)
    {
        // Another continent: the way there over boats, zeppelins and portals, at most two of them,
        // the shortest in all first. The model is given the legs, not a list of boats to pick from.
        struct Edge
        {
            SpawnPoint  From, To;
            std::string Name, FromLabel, ToLabel;
            bool        Portal = false; // walked or clicked through, not boarded
        };

        uint32 const hostileTeam = alliance ? AREATEAM_HORDE : AREATEAM_ALLY;
        std::vector<Edge> edges;
        for (ShipRoute const& route : ShipRoutes())
        {
            if (std::any_of(route.Stops.begin(), route.Stops.end(), [hostileTeam, side](ShipRoute::Stop const& stop)
                {
                    if (stop.Town)
                        return !stop.Sides[side];

                    AreaTableEntry const* zone = sAreaTableStore.LookupEntry(stop.Zone);
                    return zone && zone->team == hostileTeam;
                }))
                continue;

            for (ShipRoute::Stop const& from : route.Stops)
                for (ShipRoute::Stop const& to : route.Stops)
                    if (Landmass(from.Where) != Landmass(to.Where))
                        edges.push_back({ from.Where, to.Where, route.Name, from.Label, to.Label });
        }

        // Portals one walks through in the open world (the Dark Portal).
        for (auto const& [triggerId, teleport] : sObjectMgr->GetAllAreaTriggerTeleports())
        {
            AreaTrigger const* trigger = sObjectMgr->GetAreaTrigger(triggerId);
            if (!trigger || !IsOpenWorldMap(trigger->map) || !IsOpenWorldMap(teleport.target_mapId))
                continue;

            SpawnPoint const from{ trigger->map, trigger->x, trigger->y, trigger->z };
            SpawnPoint const to{ teleport.target_mapId, teleport.target_X, teleport.target_Y, teleport.target_Z };
            if (Landmass(from) == Landmass(to))
                continue;

            edges.push_back({ from, to, "the portal there", PlaceText(from), PlaceText(to), true });
        }

        // Portals and orbs that are objects casting a teleport (the city portals in Dalaran and
        // Shattrath, the Orb of Translocation between Undercity and Silvermoon). Not those in the other
        // side's towns or leading into its cities, and not the Death Knights' portal to Acherus.
        for (auto const& [spawnId, data] : sObjectMgr->GetAllGOData())
        {
            GameObjectTemplate const* object = IsOpenWorldMap(data.mapid) ? sObjectMgr->GetGameObjectTemplate(data.id)
                                                                          : nullptr;
            uint32 const spellId = !object ? 0
                : object->type == GAMEOBJECT_TYPE_SPELLCASTER ? object->spellcaster.spellId
                : object->type == GAMEOBJECT_TYPE_GOOBER ? object->goober.spellId : 0;
            SpellInfo const* spell = spellId ? sSpellMgr->GetSpellInfo(spellId) : nullptr;
            if (!spell || (!other && object->name.find("Acherus") != std::string::npos
                              && player->getClass() != CLASS_DEATH_KNIGHT))
                continue;

            // A condition the server puts on the portal's spell (the capitals' Portal to Blasted Lands needs
            // level 58): a character that does not meet it cannot use the portal, so it is no way for it.
            if (!other)
            {
                ConditionList const conditions = sConditionMgr->GetConditionsForNotGroupedEntry(
                    CONDITION_SOURCE_TYPE_SPELL, spellId);
                if (!conditions.empty() && !sConditionMgr->IsObjectMeetToConditions(player, conditions))
                    continue;
            }

            // A spell that casts the teleport (the Orbs of Translocation: a script effect whose spell_scripts
            // row casts it): followed one step.
            if (std::none_of(std::begin(spell->Effects), std::end(spell->Effects),
                    [](SpellEffectInfo const& effect) { return effect.Effect == SPELL_EFFECT_TELEPORT_UNITS; }))
                for (uint8 index = 0; index < MAX_SPELL_EFFECTS; ++index)
                {
                    SpellEffectInfo const& effect = spell->Effects[index];
                    uint32 next = (effect.Effect == SPELL_EFFECT_TRIGGER_SPELL || effect.Effect == SPELL_EFFECT_FORCE_CAST)
                        ? effect.TriggerSpell : 0;
                    if (effect.Effect == SPELL_EFFECT_SCRIPT_EFFECT)
                        if (auto const script = sSpellScripts.find(spell->Id | (uint32(index) << 24));
                            script != sSpellScripts.end())
                            for (auto const& [delay, step] : script->second)
                                if (step.command == SCRIPT_COMMAND_CAST_SPELL)
                                    next = step.CastSpell.SpellID;

                    if (SpellInfo const* cast = next ? sSpellMgr->GetSpellInfo(next) : nullptr)
                    {
                        spell = cast;
                        break;
                    }
                }

            for (uint8 effect = 0; effect < MAX_SPELL_EFFECTS; ++effect)
            {
                if (spell->Effects[effect].Effect != SPELL_EFFECT_TELEPORT_UNITS)
                    continue;

                SpellTargetPosition const* target = sSpellMgr->GetSpellTargetPosition(spell->Id, SpellEffIndex(effect));
                if (!target || !IsOpenWorldMap(target->target_mapId))
                    break;

                SpawnPoint const from{ data.mapid, data.posX, data.posY, data.posZ };
                SpawnPoint const to{ target->target_mapId, target->target_X, target->target_Y, target->target_Z };
                AreaTableEntry const* arrival = sAreaTableStore.LookupEntry(
                    sMapMgr->GetZoneId(PHASEMASK_NORMAL, to.Map, to.X, to.Y, to.Z));
                // Whose town a portal stands in does not change: worked out once for each side.
                static std::unordered_map<uint64, bool> otherTown;
                uint64 const key = (uint64(spawnId) << 1) | (alliance ? 1u : 0u);
                auto cached = otherTown.find(key);
                if (!other && cached == otherTown.end())
                    cached = otherTown.emplace(key, InOtherSideTown(player, data)).first;

                if (Landmass(from) == Landmass(to) || (arrival && arrival->team == hostileTeam)
                    || (!other && cached->second))
                    break;

                edges.push_back({ from, to, object->name, PlaceText(from), PlaceText(to), true });
                break;
            }
        }

        auto const span = [](SpawnPoint const& a, float x, float y) { return std::hypot(a.X - x, a.Y - y); };
        // Outland shares its map with the draenei and blood elf starting lands, far to the south of
        // it: a boat to the Exodar is not a way to Outland.
        auto const lands = [targetLand](Edge const& edge) { return Landmass(edge.To) == targetLand; };

        struct Way
        {
            float                    Total;
            std::vector<Edge const*> Legs;
        };

        std::vector<Way> ways;
        float const px = origin.X;
        float const py = origin.Y;
        for (Edge const& first : edges)
        {
            if (Landmass(first.From) != ownLand)
                continue;

            if (lands(first))
                ways.push_back({ span(first.From, px, py) + span(first.To, target->x, target->y), { &first } });

            for (Edge const& second : edges)
                if (Landmass(second.From) == Landmass(first.To) && Landmass(second.From) != ownLand && lands(second)
                    && Landmass(first.To) != targetLand)
                    ways.push_back({ span(first.From, px, py) + span(first.To, second.From.X, second.From.Y)
                                         + span(second.To, target->x, target->y),
                        { &first, &second } });
        }

        // Nothing in two crossings (from the Exodar to Northrend it takes three): once more with three.
        if (ways.empty())
            for (Edge const& first : edges)
            {
                if (Landmass(first.From) != ownLand || Landmass(first.To) == ownLand)
                    continue;

                for (Edge const& second : edges)
                {
                    if (Landmass(second.From) != Landmass(first.To) || Landmass(second.To) == Landmass(first.To)
                        || Landmass(second.To) == ownLand || Landmass(second.To) == targetLand)
                        continue;

                    for (Edge const& third : edges)
                        if (Landmass(third.From) == Landmass(second.To) && lands(third))
                            ways.push_back({ span(first.From, px, py) + span(first.To, second.From.X, second.From.Y)
                                                 + span(second.To, third.From.X, third.From.Y)
                                                 + span(third.To, target->x, target->y),
                                { &first, &second, &third } });
                }
            }

        out += Acore::StringFormat("{} is on another continent than the character, so no flight goes there directly. ",
            target->name[LOCALE_enUS]);
        if (ways.empty())
            return out + "The lookups know no boat, zeppelin or portal of the character's faction that leads there in "
                         "three crossings or fewer. Say that; do not describe a route from memory.";

        // The least ground to cover, a crossing counted as a stretch of ground: one portal and 7000 yards
        // through the Blasted Lands and the Burning Steppes is a worse way from the Exodar to Ironforge than
        // two boats that land next to it.
        constexpr float CrossingCost = 1500.0f;
        std::sort(ways.begin(), ways.end(), [](Way const& a, Way const& b)
        {
            return a.Total + CrossingCost * a.Legs.size() < b.Total + CrossingCost * b.Legs.size();
        });
        if (crossing)
            *crossing = true;

        // A place as a row part: a link that shows the name (the arrow with a distance only for the
        // asker's own map).
        auto const crossingPlace = [&](SpawnPoint const& point, std::string const& name)
        {
            uint32 zoneId = 0;
            uint32 areaId = 0;
            sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, point.Map, point.X, point.Y, point.Z);
            SurroundingZone(point.Map, point.X, point.Y, zoneId);
            return LabelledPlace(zoneId, point.X, point.Y, name);
        };

        // A whole continent was asked for ("which boat goes to Northrend"): every crossing of this side
        // that lands on it, the one whose departure is nearest first. Where on the continent is not asked.
        if (continentTarget)
        {
            out = Acore::StringFormat("Every boat, zeppelin or portal of this side that lands on {}, the one that leaves "
                "nearest to the start first. These entries are the whole answer: show them all.\n",
                LandName(target->map_id, target->x, target->y));
            std::unordered_set<std::string> said;
            for (Way const& option : ways)
            {
                Edge const* last = option.Legs.back();
                if (!said.insert(last->Name + last->FromLabel).second)
                    continue;

                std::string const fromTown(Trim(last->FromLabel.substr(0, last->FromLabel.find_first_of(",["))));
                std::string const toTown(Trim(last->ToLabel.substr(0, last->ToLabel.find_first_of(",["))));
                out += Acore::StringFormat("- {} from {} to {}{}{}\n",
                    last->Name == "the portal there" ? std::string("the portal") : last->Name, last->FromLabel,
                    last->ToLabel,
                    option.Legs.size() > 1 ? Acore::StringFormat("; its departure is on another continent than the start: "
                                                 "first take {} to get there", option.Legs.front()->Portal && option.Legs.front()->Name != "the portal there"
                                                 ? "the " + option.Legs.front()->Name : option.Legs.front()->Name)
                                           : std::string(),
                    DisplayRow(Flow("From " + Parts({ crossingPlace(last->From, fromTown),
                        last->Name == "the portal there" ? std::string("take the portal to")
                            : last->Portal ? "use the " + last->Name + " to" : "take " + last->Name + " to",
                        crossingPlace(last->To, toTown) }))));
            }

            return out;
        }

        Way const& way = ways.front();
        out += Acore::StringFormat("The way there with the least ground to cover between crossings ({} crossing{}), "
            "one part after another:\n", way.Legs.size(), way.Legs.size() > 1 ? "s" : "");
        SpawnPoint at{ origin.Map, px, py, origin.Z };
        // A place as a row part: on the character's map the arrow that sets a waypoint and the
        // name, elsewhere a link that shows the name.
        auto const stepPlace = [&](SpawnPoint const& point, std::string const& name)
        {
            uint32 zoneId = 0;
            uint32 areaId = 0;
            sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, point.Map, point.X, point.Y, point.Z);
            SurroundingZone(point.Map, point.X, point.Y, zoneId);
            return LabelledPlace(zoneId, point.X, point.Y, name);
        };
        // How one part on a single continent is travelled: by the flight points the character has
        // discovered and that connect, as far as they bring it, and on foot for the rest. A flight
        // is only promised when the points really link up.
        // A part of the way reads "From <where it starts> <how> to <where it ends>": From is the town a
        // flight leaves from (empty: wherever the step before ended), Verb the way of travelling,
        // Note what else the row needs (a distance when no arrow shows it, a warning).
        struct Hop
        {
            std::string Text;
            std::string From;
            std::string Verb;
            std::string Note;
            float Walk = 0.0f;              // yards on foot at the end of this part; shown in the place's tooltip
            char const* WalkWay = "";
        };
        // The place a part ends at when its last stretch is walked: the walk's length rides in the link, for
        // its tooltip. (No distance is written into a row.)
        auto const walkPlace = [&](SpawnPoint const& point, std::string const& name, Hop const& part)
        {
            if (part.Walk <= 0.0f)
                return stepPlace(point, name);

            uint32 zoneId = 0;
            uint32 areaId = 0;
            sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, point.Map, point.X, point.Y, point.Z);
            SurroundingZone(point.Map, point.X, point.Y, zoneId);
            // "Stormwind City (Stormwind Harbor)" -> "Stormwind Harbor": the distance takes part of the room.
            std::string part1 = name;
            if (std::size_t const open = part1.find(" ("); open != std::string::npos && part1.back() == ')')
                part1 = part1.substr(open + 2, part1.size() - open - 3);

            std::string const way = NearbyPlace(zoneId, areaId, point.X, point.Y, part.Walk, part.WalkWay, part1);
            return way.empty() ? stepPlace(point, name) : way;
        };
        auto const hop = [&](SpawnPoint const& from, SpawnPoint const& to) -> Hop
        {
            float const direct = span(from, to.X, to.Y);
            char const* const direction = CompassDirection(to.X - from.X, to.Y - from.Y);
            // The arrow in front of a place on the asker's own map already shows the distance.
            // (No distance is written into a row: it belongs in a tooltip.)
            // A flight master right where this part starts that the character has not talked to yet: talking
            // to it discovers it, so flying can start there. (Booty Bay to Stormwind was a 5900 yard walk
            // with the gryphon master 37 yards away.)
            TaxiNodesEntry const* fresh = nullptr;
            float freshAway = 300.0f;
            for (uint32 i = 0; !other && i < sTaxiNodesStore.GetNumRows(); ++i)
            {
                TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(i);
                if (!usable(node) || node->map_id != from.Map || !InTaxiNetwork(*node) || known(node->ID))
                    continue;

                if (float const away = std::hypot(node->x - from.X, node->y - from.Y); away < freshAway)
                {
                    fresh = node;
                    freshAway = away;
                }
            }

            // The walk is what is left when discovering the flight point right here would not shorten it
            // either (nothing it can fly to lies nearer): "discover the flight point here first" on such a
            // walk promised a flight that does not exist.
            Hop const walk{ Acore::StringFormat("on foot, {:.0f} yards {} in a straight line; no flight the character "
                                "knows covers it, and the lookups cannot route over the ground.", direct, direction),
                // No distance is written into a row: the walk's length rides in the place link, for its tooltip.
                // A walk of thousands of yards is called long in the tag ("on foot to <Auberdine>" hid 5500 yards).
                std::string(), "on foot to", Warn(direct >= 2000.0f ? "long walk: no flight known" : "no flight known"),
                direct, direction };

            // Where flying can start: a discovered flight point near where this part begins, or the one
            // right there that only needs to be discovered.
            TaxiNodesEntry const* first = nullptr;
            float firstAway = 2500.0f;
            for (uint32 i = 0; i < sTaxiNodesStore.GetNumRows(); ++i)
            {
                TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(i);
                if (!usable(node) || Landmass(node->map_id, node->x, node->y) != Landmass(from) || !InTaxiNetwork(*node)
                    || (!known(node->ID) && node != fresh))
                    continue;

                if (float const away = std::hypot(node->x - from.X, node->y - from.Y); away < firstAway)
                {
                    first = node;
                    firstAway = away;
                }
            }

            // A boat between two places of one land (The Moonspray, Auberdine to Rut'theran Village): the
            // way across the water, which a straight line "on foot" was not.
            if (direct > 600.0f)
                for (ShipRoute const& route : ShipRoutes())
                    for (ShipRoute::Stop const& a : route.Stops)
                        for (ShipRoute::Stop const& b : route.Stops)
                            if (&a != &b && Landmass(a.Where) == Landmass(b.Where) && (!a.Town || a.Sides[side])
                                && (!b.Town || b.Sides[side]) && span(a.Where, from.X, from.Y) < 600.0f
                                && span(b.Where, to.X, to.Y) < 900.0f)
                                return Hop{ Acore::StringFormat("take the boat {} (free) from {} to {}", route.Name,
                                                a.Label, b.Label),
                                    std::string(), "take " + route.Name + " to", std::string() };

            if (!first)
                return walk;

            // Every point that can be reached from there over discovered points, and the one nearest
            // to where this part ends.
            std::map<uint32, uint32> flights = { { first->ID, 0 } };
            std::deque<uint32> queue = { first->ID };
            TaxiNodesEntry const* best = first;
            float bestAway = std::hypot(first->x - to.X, first->y - to.Y);
            while (!queue.empty())
            {
                uint32 const here = queue.front();
                queue.pop_front();
                auto const connections = sTaxiPathSetBySource.find(here);
                if (connections == sTaxiPathSetBySource.end())
                    continue;

                for (auto const& [destination, path] : connections->second)
                {
                    TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(destination);
                    if (flights.count(destination) || !usable(node) || !known(destination))
                        continue;

                    flights[destination] = flights[here] + 1;
                    queue.push_back(destination);
                    if (float const away = std::hypot(node->x - to.X, node->y - to.Y); away < bestAway)
                    {
                        best = node;
                        bestAway = away;
                    }
                }
            }

            std::string const town(std::string_view(best->name[LOCALE_enUS]).substr(0,
                std::string_view(best->name[LOCALE_enUS]).find(',')));
            if (best == first)
                return bestAway < direct * 0.8f || direct < 400.0f
                    ? Hop{ Acore::StringFormat("on foot, {:.0f} yards {}; it is near the flight point {}", direct,
                               direction, first->name[LOCALE_enUS]),
                           std::string(), "on foot to", std::string() }
                    : walk;

            std::string const from1(std::string_view(first->name[LOCALE_enUS]).substr(0,
                std::string_view(first->name[LOCALE_enUS]).find(',')));
            // For someone else every point of the side counts as discovered: said so, not "the character's".
            std::string const over = other ? std::string("over the side's flight points, assuming all are discovered")
                : first == fresh ? Acore::StringFormat("after discovering the flight point of {} by talking to its flight "
                                       "master, over points the character has discovered", from1)
                                 : std::string("over points the character has discovered");
            // The flight point can stand a good way from where this part starts (the Caverns of Time are
            // 1400 yards from Gadgetzan's): that walk is said, not left out.
            std::string const reach = firstAway > 400.0f
                ? Acore::StringFormat("go {:.0f} yards {} to the flight master at {}, then ", firstAway,
                      CompassDirection(first->x - from.X, first->y - from.Y), from1)
                : std::string();
            std::string const reachPart = firstAway > 400.0f
                ? Dim(Acore::StringFormat("{:.0f} yd to its flight master first", firstAway)) : std::string();
            if (bestAway < 700.0f)
                return { Acore::StringFormat("{}fly from {} to {} ({} flight{} {})", reach,
                             from1, best->name[LOCALE_enUS], flights[best->ID], flights[best->ID] == 1 ? "" : "s", over),
                         from1, "fly to", first == fresh ? Warn("discover the flight point first") : reachPart };

            if (bestAway < direct * 0.8f)
            {
                // Only a flight point that stands at the place and is not discovered is called that: the
                // harbour of Stormwind has none of its own, and "its flight point is not discovered" sent
                // a player looking for one.
                bool undiscoveredThere = false;
                for (uint32 i = 0; i < sTaxiNodesStore.GetNumRows() && !undiscoveredThere; ++i)
                    if (TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(i);
                        usable(node) && node->map_id == to.Map && InTaxiNetwork(*node) && !known(node->ID)
                        && std::hypot(node->x - to.X, node->y - to.Y) < 700.0f)
                        undiscoveredThere = true;

                return { Acore::StringFormat("{}fly from {} to {}, the nearest point to it the character can fly to, then "
                             "{:.0f} yards {} on foot ({})", reach, from1,
                             best->name[LOCALE_enUS], bestAway, CompassDirection(to.X - best->x, to.Y - best->y),
                             undiscoveredThere ? "its own flight point is not discovered"
                                               : "no flight point stands nearer to it: nothing is left to discover there"),
                         from1, "fly to " + town + ", then on foot to",
                         undiscoveredThere ? Warn("its flight point is not discovered") : std::string(),
                         bestAway, CompassDirection(to.X - best->x, to.Y - best->y) };
            }

            return walk;
        };

        // Where the part before ended, by name: "here" for the asker, the town a journey for someone
        // else starts in.
        std::string hereName = other ? std::string("the start") : std::string("here");
        for (Edge const* leg : way.Legs)
        {
            std::string const fromTown(Trim(leg->FromLabel.substr(0, leg->FromLabel.find_first_of(",["))));
            std::string const toTown(Trim(leg->ToLabel.substr(0, leg->ToLabel.find_first_of(",["))));
            // A zeppelin "to Undercity" lands outside it, and a walk "to Undercity" follows: the crossing then
            // goes "to the landing for" the place, so two rows do not end on it the same way. (The landing's
            // zone as its name gave "to The Veiled Sea" for the boat to the Exodar.)
            std::string_view const goalTown = std::string_view(target->name[LOCALE_enUS]).substr(0,
                std::string_view(target->name[LOCALE_enUS]).find(','));
            bool const landsOutside = ToLower(toTown) == ToLower(std::string(goalTown))
                && span(leg->To, target->x, target->y) >= 300.0f;
            // Each thing to do is a line with its own entry: where to go, and how.
            bool const portal = leg->Portal;
            std::string const through = leg->Name == "the portal there" ? std::string("the portal") : "the " + leg->Name;
            // Already where the crossing leaves from (a journey that starts in that town): no step to get there.
            bool const ledThere = span(at, leg->From.X, leg->From.Y) >= 700.0f;
            if (ledThere)
            {
                Hop const there = hop(at, leg->From);
                std::string const startsAt = there.From.empty() ? hereName : there.From;
                out += Acore::StringFormat("- from {} to {}: {}{}\n", startsAt, leg->FromLabel, there.Text,
                    DisplayRow(Flow(Parts({ "From " + startsAt + (there.Note.empty() ? std::string() : " (" + there.Note + ")"),
                        there.Verb, walkPlace(leg->From, fromTown, there) }))));
            }

            // A place the game only lets in from a certain level (set on this server or not at all).
            DungeonProgressionRequirements const* gate = sObjectMgr->GetAccessRequirement(leg->To.Map, REGULAR_DIFFICULTY);
            bool const tooLow = gate && gate->levelMin > (other ? 0u : player->GetLevel());
            out += Acore::StringFormat("- from {}: {} to {}{}{}\n", fromTown,
                portal ? "use " + through : "take the boat or zeppelin " + leg->Name + " (free)",
                leg->ToLabel,
                tooLow ? (other ? Acore::StringFormat("; this needs level {}", gate->levelMin)
                                : Acore::StringFormat("; the character is level {} and this needs level {}: it cannot go "
                                      "there yet", player->GetLevel(), gate->levelMin))
                       : std::string(),
                // The place of departure with its arrow only when no step led to it (a journey that starts
                // there): otherwise the step before already shows it, and its name alone is enough.
                DisplayRow(Flow(Parts({ "From " + fromTown,
                    portal ? "use " + through + " to" : "take " + leg->Name + (landsOutside ? " to the landing for" : " to"),
                    stepPlace(leg->To, toTown),
                    tooLow ? "(" + Bad(Acore::StringFormat("needs level {}", gate->levelMin)) + ")" : std::string() }))));
            at = leg->To;
            hereName = toTown;
        }

        SpawnPoint const goal{ target->map_id, target->x, target->y, target->z };
        std::string const goalName(std::string_view(target->name[LOCALE_enUS]).substr(0,
            std::string_view(target->name[LOCALE_enUS]).find(',')));
        if (span(at, target->x, target->y) >= 300.0f)
        {
            Hop const last = hop(at, goal);
            // A zeppelin "to Undercity" lands outside it: "from Undercity on to Undercity" says nothing.
            std::string const startsAt = !last.From.empty() ? last.From
                : ToLower(hereName) == ToLower(goalName) ? std::string("the landing") : hereName;
            out += Acore::StringFormat("- from {} on to {}: {}{}\n", startsAt, target->name[LOCALE_enUS], last.Text,
                DisplayRow(Flow(Parts({ "From " + startsAt + (last.Note.empty() ? std::string() : " (" + last.Note + ")"),
                    last.Verb, walkPlace(goal, goalName, last) }))));
        }

        out += OnwardPortal(goal, to);
        // Whom the way is for is a row of the server's now: asked for a sentence about it as well, the model
        // wrote "for an Alliance character is for an Alliance character".
        return out + (other ? std::string("These entries are the whole way in order: show all of them, in this order, and "
                                          "write no sentence after them (a row already says whom the way is for).\n")
                            : std::string("These entries are the whole way in order: show all of them, in this order, and "
                                          "write no sentence after them (each already says how that part is travelled).\n"));
    }

    if (!cameFrom.count(target->ID))
    {
        // No chain of flights between discovered points. What can be done is worked out and said: the
        // bare "part of the way is on foot" left the model to invent a ride through the Wetlands.
        // How many flights lead from a point to every point it reaches, over discovered points (and one
        // more, when a point about to be discovered is counted in).
        auto const reached = [&](uint32 fromId, uint32 also)
        {
            std::map<uint32, uint32> flights{ { fromId, 0u } };
            std::deque<uint32> open{ fromId };
            while (!open.empty())
            {
                uint32 const at = open.front();
                open.pop_front();
                auto const connections = sTaxiPathSetBySource.find(at);
                if (connections == sTaxiPathSetBySource.end())
                    continue;

                for (auto const& [destination, path] : connections->second)
                    if (!flights.count(destination) && usable(sTaxiNodesStore.LookupEntry(destination))
                        && (known(destination) || destination == also))
                    {
                        flights[destination] = flights[at] + 1;
                        open.push_back(destination);
                    }
            }

            return flights;
        };

        SpawnPoint const goal{ target->map_id, target->x, target->y, target->z };
        float const direct = std::hypot(goal.X - origin.X, goal.Y - origin.Y);
        auto const flightsText = [](uint32 count) { return Acore::StringFormat("{} flight{}", count, count == 1 ? "" : "s"); };
        std::string const head = Acore::StringFormat("Verdict (worked out by the server): no chain of flights between "
            "points the character has discovered leads from {} to {}. ", start->name[LOCALE_enUS], target->name[LOCALE_enUS]);

        // A flight master close by that the character has not talked to, from where the chain does lead there.
        TaxiNodesEntry const* fresh = nullptr;
        float freshAway = 1500.0f;
        for (uint32 i = 0; i < sTaxiNodesStore.GetNumRows(); ++i)
            if (TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(i);
                usable(node) && node->map_id == origin.Map && !known(node->ID))
                if (float const away = fromOrigin(node->x, node->y, node->z);
                    away < freshAway && reached(node->ID, node->ID).count(target->ID))
                {
                    fresh = node;
                    freshAway = away;
                }

        // The discovered point the chain from the start does reach that is nearest to the place asked for,
        // and the discovered point nearest to the character from where flights do lead there.
        std::map<uint32, uint32> const fromStart = reached(start->ID, 0);
        std::map<uint32, uint32> const fromTarget = reached(target->ID, 0);
        TaxiNodesEntry const* farEnd = nullptr;
        float farAway = direct;
        for (auto const& [nodeId, flights] : fromStart)
            if (TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(nodeId); node && nodeId != start->ID)
                if (float const away = std::hypot(node->x - goal.X, node->y - goal.Y); away < farAway)
                {
                    farEnd = node;
                    farAway = away;
                }

        TaxiNodesEntry const* nearEnd = nullptr;
        float nearAway = direct;
        for (auto const& [nodeId, flights] : fromTarget)
            if (TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(nodeId);
                node && nodeId != target->ID && node->map_id == origin.Map)
                if (float const away = std::hypot(node->x - origin.X, node->y - origin.Y); away < nearAway)
                {
                    nearEnd = node;
                    nearAway = away;
                }

        auto const point = [](TaxiNodesEntry const* node) { return SpawnPoint{ node->map_id, node->x, node->y, node->z }; };
        std::string const goalRow = leg("Then fly to", goal, CleanName(target->name[LOCALE_enUS], 50), std::string());
        if (fresh && freshAway < std::min(nearAway, farAway))
            return out + head + Acore::StringFormat("What to do: go {:.0f} yards {} to the flight master at {}, which the "
                "character has not discovered yet; talking to it discovers the point, and from there it is {} over "
                "discovered points to {}.\n- first: walk to the flight master there and talk to it{}\n- then: fly from there to the place asked for{}\nThese entries are the whole way in order: show all of them, in this order.\n", freshAway, CompassDirection(fresh->x - origin.X, fresh->y - origin.Y),
                fresh->name[LOCALE_enUS], flightsText(reached(fresh->ID, fresh->ID)[target->ID]), target->name[LOCALE_enUS],
                leg("Walk to", point(fresh), CleanName(fresh->name[LOCALE_enUS], 50),
                    Warn("flight master not discovered: talk to it first")), goalRow);

        if (nearEnd && nearAway < direct * 0.8f && nearAway <= farAway)
            return out + head + Acore::StringFormat("What to do: go {:.0f} yards {} on foot to the flight master at {}, "
                "which the character has discovered; from there it is {} to {}.\n- first: on foot to this flight master{}\n"
                "- then: fly from there{}\nThese entries are the whole way in order: show all of them, in this order.\n", nearAway,
                CompassDirection(nearEnd->x - origin.X, nearEnd->y - origin.Y), nearEnd->name[LOCALE_enUS],
                flightsText(fromTarget.at(nearEnd->ID)), target->name[LOCALE_enUS],
                leg("Walk to", point(nearEnd), CleanName(nearEnd->name[LOCALE_enUS], 50),
                    Dim("its flight master is discovered")), goalRow);

        if (farEnd && farAway < direct * 0.8f)
            return out + head + Acore::StringFormat("What to do: fly from {} to {} ({}), the nearest point to it the "
                "character can fly to, then go {:.0f} yards {} on foot.\n- first: fly to that point{}\n- then: on foot from there to the place asked for{}\nThese entries are the whole way in order: show all of them, in this order.\n",
                start->name[LOCALE_enUS],
                farEnd->name[LOCALE_enUS], flightsText(fromStart.at(farEnd->ID)), farAway,
                CompassDirection(goal.X - farEnd->x, goal.Y - farEnd->y),
                leg("Fly to", point(farEnd), CleanName(farEnd->name[LOCALE_enUS], 50), std::string()),
                leg("Then on foot to", goal, CleanName(target->name[LOCALE_enUS], 50), Dim(Acore::StringFormat("{:.0f} yd {}", farAway,
                    ShortDirection(CompassDirection(goal.X - farEnd->x, goal.Y - farEnd->y))))));

        return out + head + Acore::StringFormat("No flight shortens the way: it is {:.0f} yards {} on foot (the lookups "
            "cannot route over the ground).{}\n", direct, CompassDirection(goal.X - origin.X, goal.Y - origin.Y),
            leg("On foot to", goal, CleanName(target->name[LOCALE_enUS], 50), Warn("no flight shortens it")))
            + TunnelNote(origin, goal);
    }

    std::vector<uint32> hops;
    uint32 total = 0;
    for (uint32 at = target->ID; at != start->ID; at = cameFrom[at])
    {
        hops.insert(hops.begin(), at);
        total += price[at];
    }

    if (freshStart)
        out += "The flight point right next to the character is not discovered yet: talking to its flight master "
            "discovers it, and the trip starts there (far nearer than any point it has discovered). ";

    out += Acore::StringFormat("Flight route with the fewest flights, over points the character has discovered: "
        "start at {} ({}{})", FlightPointName(player, *start),
        PlaceText({ start->map_id, start->x, start->y, start->z }),
        distanceText({ start->map_id, start->x, start->y, start->z }));
    for (uint32 const hop : hops)
    {
        TaxiNodesEntry const* stop = sTaxiNodesStore.LookupEntry(hop);
        out += Acore::StringFormat(" -> {}", stop->name[LOCALE_enUS]);
        if (hop == target->ID)
            out += Acore::StringFormat(" ({})", PlaceText({ stop->map_id, stop->x, stop->y, stop->z }));
    }

    // Two rows: where to start, with the flight master to talk to, and where the trip ends.
    auto const town = [](TaxiNodesEntry const& node)
    {
        std::string_view const name = node.name[LOCALE_enUS];
        return std::string(name.substr(0, name.find(',')));
    };

    std::string const master = FlightMasterAt(player, *start);
    std::string const targetPlace = PlaceText({ target->map_id, target->x, target->y, target->z });
    std::size_t const marker = targetPlace.find(" [[loc:");
    // Both rows are the trip: said in the words that make the server show them together.
    std::string const startWay = arrow({ start->map_id, start->x, start->y, start->z });
    // The two entries say what their rows say: "Start of the trip" gave the model nothing to go on, and it
    // wrote sentences like "Deeprun Tram is the free Deeprun Tram" around them.
    std::string const rows = Acore::StringFormat("\nThese entries are the whole answer: show all of them, in this "
        "order.\n- fly from {}{}{}{}\n  (it lands at {}: {} flight{}, about {}){}\n", town(*start),
        master.empty() ? std::string() : ", at its flight master " + master,
        freshStart ? " (not discovered yet: talk to the flight master first)" : "",
        // The flight as one row, from where to where, and the same row again as the trip's end: one step in
        // two rows ("Fly from Stormwind" and "to Ironforge 1 flight 50c") read as two things.
        // "Fly from Stormwind at [Dungar Longdrink] to <Ironforge>: 1 flight, 50c." The start's waypoint hangs on
        // the flight master's link; without a master to carry it, it is left out (it would be drawn at the end).
        DisplayRow(Acore::StringFormat("{}Fly from {}{}{} to {}: {} flight{}{}.",
            freshStart ? Warn("not discovered, talk to the flight master first") + ": " : std::string(),
            master.empty() ? std::string() : startWay, town(*start),
            master.empty() ? std::string() : " at [[" + master.substr(0, master.find(' ')) + "]]",
            LabelledPlace(sMapMgr->GetZoneId(PHASEMASK_NORMAL, target->map_id, target->x, target->y, target->z),
                target->x, target->y, town(*target)),
            hops.size(), hops.size() == 1 ? "" : "s", AndPart(Coins(total)))),
        town(*target), hops.size(), hops.size() == 1 ? "" : "s", Money(total), std::string());

    return out + Acore::StringFormat(". {} flight(s); the flight master chains them into one trip when the "
        "destination is picked on the flight map. Price about {} before reputation discounts. Flying time is not "
        "known here.", hops.size(), Money(total))
        + rows + TunnelNote(origin, { target->map_id, target->x, target->y, target->z })
        + OnwardPortal({ target->map_id, target->x, target->y, target->z }, to);
}

// The flight data also holds points nobody can fly to from a flight master: a developers' "Filming"
// point at Goldshire, the start and end of quest flights. A real one is part of the taxi network and
// has flights leaving it.
bool InTaxiNetwork(TaxiNodesEntry const& node)
{
    if (!node.ID)
        return false;

    uint32 const maskField = (node.ID - 1) / 32;
    auto const flights = sTaxiPathSetBySource.find(node.ID);
    return maskField < TaxiMaskSize && (sTaxiNodesMask[maskField] & (1u << ((node.ID - 1) % 32)))
        && flights != sTaxiPathSetBySource.end() && !flights->second.empty();
}

std::string FlightPathsTo(Player* player, nlohmann::json const& arguments);
bool AreaPoint(AreaTableEntry const& area, SpawnPoint& out);

// The way to a place. A goal that is no flight point, city or zone but a named part of a zone (the Caverns
// of Time in Tanaris) is answered with the way to its zone and the place itself as the last entry, so the
// answer has something to click: left as a miss, the model described the way from memory, with no link.
std::string FlightPaths(Player* player, nlohmann::json const& arguments)
{
    if (std::string const port = StringArgument(arguments, "transports_at"); !port.empty())
        return TransportsAt(port, StringArgument(arguments, "transports_and"));

    bool const missedBefore = LastLookupMissed;
    std::string result = FlightPathsTo(player, arguments);
    std::string const to = StringArgument(arguments, "to");
    // A portal that leads there, as an object in the world ("Portal to Stormwind"): named with its places, next
    // to whatever way was found. "Where is the portal to X" was answered with a walking route.
    if (!to.empty())
    {
        bool const missedNow = LastLookupMissed;
        LastLookupMissed = false;
        std::string portal;
        {
            // Only portals that stand in the world: one with no spawn ("Shattrath Portal to Valiance Keep") was
            // shown under routes it has nothing to do with.
            std::string const all = LookupObject("Portal to " + std::string(Trim(to)));
            for (std::size_t start = 0; start < all.size();)
            {
                std::size_t const end = std::min(all.find('\n', start), all.size());
                std::string const line = all.substr(start, end - start);
                if (line.find("not placed in the open world") == std::string::npos
                    && line.find("NOT in the world now") == std::string::npos && line.compare(0, 7, "object:") == 0)
                    portal += line + "\n";

                start = end + 1;
            }
        }

        bool const found = !LastLookupMissed && !portal.empty();
        LastLookupMissed = missedNow;
        if (found && !portal.empty())
        {
            result += "\nA portal object by that name stands in the world (for \"is there a portal to it\", "
                      "\"where is the portal\": show its entries; a portal may be for one side or need a spell or quest):\n"
                + portal;
            // The portal is an answer even where no flight leads there.
            LastLookupMissed = missedBefore;
            if (result.find("No flight point of the player's faction has") == 0)
                return result;
        }
    }

    if (to.empty() || result.find("No flight point of the player's faction has") == std::string::npos)
        return result;

    AreaTableEntry const* named = FindArea(to);
    // A name that is both a zone of its own without a map (the Caverns of Time instance grounds) and a part of
    // an ordinary zone (Tanaris): the part is what can be pointed at.
    if (!named || !named->zone)
    {
        std::string const wanted = ToLower(named && named->area_name[LOCALE_enUS] ? std::string(named->area_name[LOCALE_enUS])
                                                                                  : std::string(Trim(to)));
        named = nullptr;
        for (uint32 i = 0; i < sAreaTableStore.GetNumRows() && !named; ++i)
            if (AreaTableEntry const* entry = sAreaTableStore.LookupEntry(i);
                entry && entry->zone && entry->area_name[LOCALE_enUS] && IsOpenWorldMap(entry->mapid)
                && ToLower(entry->area_name[LOCALE_enUS]) == wanted)
                named = entry;
    }

    AreaTableEntry const* zone = named && named->zone ? sAreaTableStore.LookupEntry(named->zone) : nullptr;
    SpawnPoint point;
    if (!named || !zone || !named->area_name[LOCALE_enUS] || !zone->area_name[LOCALE_enUS]
        || !IsOpenWorldMap(named->mapid) || !AreaPoint(*named, point))
        return result;

    LastLookupMissed = missedBefore;
    nlohmann::json toZone = arguments;
    toZone["to"] = zone->area_name[LOCALE_enUS];
    std::string const way = FlightPathsTo(player, toZone);
    LastLookupMissed = missedBefore;
    std::string const place = Waypoint(player, point).empty()
        ? LabelledPlace(zone->ID, point.X, point.Y, named->area_name[LOCALE_enUS])
        : Parts({ Waypoint(player, point) });
    return Acore::StringFormat("{} is no flight point: it is a part of {}. The way to {} first, then the place itself as "
            "the last entry (always show that entry: it is where to go).\n{}", named->area_name[LOCALE_enUS],
            zone->area_name[LOCALE_enUS], zone->area_name[LOCALE_enUS], way)
        + Acore::StringFormat("- then on to {}, a part of {},{}{}: show this entry{}\n", named->area_name[LOCALE_enUS],
            zone->area_name[LOCALE_enUS], ZoneCoordinates(zone->ID, point.X, point.Y), DistanceText(player, point),
            DisplayRow(place + " is a part of " + zone->area_name[LOCALE_enUS] + "."));
}

std::string FlightPathsTo(Player* player, nlohmann::json const& arguments)
{
    if (std::string const to(Trim(StringArgument(arguments, "to"))); !to.empty())
    {
        // Boats and zeppelins that stop at the place asked for come with the flights: they are how
        // one gets between continents, and to places no flight reaches.
        // A route over another continent already names its crossings; the ships are then left out.
        std::string const wanted = ToLower(to);
        // A start or a side the question states: the route is then not the asker's own.
        bool sideStated = false;
        bool const forAlliance = SideArgument(player, arguments, sideStated);
        std::string const fromText = ToLower(Trim(StringArgument(arguments, "from")));
        SpawnPoint fromPoint;
        bool fromFound = false;
        if (!fromText.empty())
        {
            std::vector<NameMatch> starts;
            for (uint32 i = 0; i < sTaxiNodesStore.GetNumRows(); ++i)
                if (TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(i);
                    node && node->name[LOCALE_enUS] && node->MountCreatureID[forAlliance ? 1 : 0]
                    && IsOpenWorldMap(node->map_id) && InTaxiNetwork(*node))
                    MatchName(node->name[LOCALE_enUS], fromText, node->ID, starts);

            std::sort(starts.begin(), starts.end());
            if (!starts.empty())
            {
                TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(starts.front().Id);
                fromPoint = { node->map_id, node->x, node->y, node->z };
                // The start named is where the asker stands (from Theramore, asked in Theramore): its own
                // way, with its own discovered points, not a journey for someone else.
                fromFound = !(node->map_id == player->GetMapId()
                    && player->GetDistance(node->x, node->y, node->z) < 500.0f && !sideStated);
            }
            else
                return Miss(Acore::StringFormat("No flight point of that side is called \"{}\", so the start is not "
                    "known. Give the town the journey starts in.", fromText));
        }

        // A route for a side with no start stated: its main capital is taken as the start (the capital
        // with the most flight connections), and the result says so. The asker's own position is no
        // start for "an Alliance player", also when the asker is of that side: from Southshore the
        // answer was one flight with no word on where it began.
        std::string assumed;
        if (sideStated && !fromFound)
        {
            TaxiNodesEntry const* capital = nullptr;
            std::size_t most = 0;
            for (uint32 i = 0; i < sTaxiNodesStore.GetNumRows(); ++i)
            {
                TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(i);
                if (!node || !node->name[LOCALE_enUS] || !node->MountCreatureID[forAlliance ? 1 : 0]
                    || !IsOpenWorldMap(node->map_id) || !InTaxiNetwork(*node))
                    continue;

                AreaTableEntry const* zone = sAreaTableStore.LookupEntry(
                    sMapMgr->GetZoneId(PHASEMASK_NORMAL, node->map_id, node->x, node->y, node->z));
                auto const links = sTaxiPathSetBySource.find(node->ID);
                // A capital of that side itself (Stormwind, Orgrimmar), not a neutral one such as Dalaran.
                if (!zone || !(zone->flags & AREA_FLAG_CAPITAL) || links == sTaxiPathSetBySource.end()
                    || zone->team != (forAlliance ? AREATEAM_ALLY : AREATEAM_HORDE)
                    || Landmass(node->map_id, node->x, node->y) > 1)
                    continue;

                // Not the place asked for itself: "how does an Alliance player get to Ironforge" started
                // in Ironforge and had no way to give.
                if (ContainsAllWords(ToLower(node->name[LOCALE_enUS]), wanted))
                    continue;

                if (links->second.size() > most)
                {
                    most = links->second.size();
                    capital = node;
                }
            }

            if (capital)
            {
                fromPoint = { capital->map_id, capital->x, capital->y, capital->z };
                fromFound = true;
                assumed = capital->name[LOCALE_enUS];
            }
        }

        bool crossing = false;
        bool const someoneElse = fromFound || sideStated;
        std::string flights = FlightRoute(player, to, &crossing, fromFound ? &fromPoint : nullptr,
            sideStated ? (forAlliance ? 1 : 0) : -1);
        if (someoneElse)
            flights = Acore::StringFormat("Worked out for {} character starting {}, taking every flight point of its side "
                "as discovered. This was asked about SOMEONE ELSE than the asker: give no "
                "distance \"from you\".\n", forAlliance ? "an Alliance" : "a Horde",
                !assumed.empty() ? "at " + assumed + " (no start was stated, so its side's main capital is assumed)"
                    : fromFound ? "at " + fromText : std::string("where the asker stands"))
                // Whom the way is for and where it starts, as a row of the server's: asked of the model's
                // sentence it was left out of every second answer.
                + Acore::StringFormat("Verdict (worked out by the server): this is the way for {} character{}.{}\n",
                      forAlliance ? "an Alliance" : "a Horde",
                      !assumed.empty() ? ", starting at " + assumed + " (assumed, no start was stated)" : std::string(),
                      DisplayRow(Acore::StringFormat("This is the way for {} character{}.",
                          forAlliance ? "an Alliance" : "a Horde",
                          assumed.empty() ? std::string() : ", starting from " + assumed + " (assumed)")))
                + flights;

        if (crossing || someoneElse)
            return flights;

        bool const missed = LastLookupMissed;
        // With a flight route found, the boats that stop there are added as text only (no entries of
        // their own next to the route): enough to answer "is there a boat to X".
        std::string const ships = ShipLines(player,
            [&wanted](ShipRoute::Stop const& stop) { return ContainsAllWords(stop.Search, wanted); }, missed);
        LastLookupMissed = missed;
        if (ships.empty())
            return flights;

        std::string const header = Acore::StringFormat("Boats and zeppelins that stop at \"{}\" (free, no flight "
            "point needed; board at the dock or the zeppelin tower of either stop):\n", to);
        if (!LastLookupMissed)
            return flights + "\n" + header + ships + "(Mention a boat only when the question asks for one.)\n";

        // No flight point is called that, but a ship goes there.
        LastLookupMissed = false;
        return header + ships;
    }

    std::string const zoneText = StringArgument(arguments, "zone");
    AreaTableEntry const* zone = zoneText.empty() ? nullptr : FindZone(zoneText);
    if (!zoneText.empty() && !zone)
        return Miss(Acore::StringFormat("No zone is called \"{}\". Use the English zone name, or leave zone out for "
                                   "the player's continent.", zoneText));

    if (!zone && !IsOpenWorldMap(player->GetMapId()))
        return "The player is inside an instance; give a zone name to list flight points there.";

    struct Node
    {
        float       Distance = 0.0f;
        bool        Known = false;
        std::string Text;
        std::string Master;
        std::string Row;

        bool operator<(Node const& other) const { return Distance < other.Distance; }
    };

    uint32 const side = player->GetTeamId() == TEAM_ALLIANCE ? 1 : 0;
    std::vector<Node> nodes;
    std::size_t known = 0;
    for (uint32 i = 0; i < sTaxiNodesStore.GetNumRows(); ++i)
    {
        TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(i);
        if (!node || !node->MountCreatureID[side] || !node->name[LOCALE_enUS] || !*node->name[LOCALE_enUS]
            || !IsOpenWorldMap(node->map_id) || DeathKnightOnlyNode(*node, player))
            continue;

        SpawnPoint const point{ node->map_id, node->x, node->y, node->z };
        // The land the character is on: the Exodar's isles, Quel'Thalas and Outland share a map but
        // no flight joins them.
        if (zone ? !IsInZone(*zone, point)
                 : Landmass(point.Map, point.X, point.Y)
                       != Landmass(player->GetMapId(), player->GetPositionX(), player->GetPositionY()))
            continue;

        Node entry;
        entry.Known = player->m_taxi.IsTaximaskNodeKnown(node->ID);
        entry.Distance = OnPlayersLand(player, point.Map, point.X, point.Y) ? player->GetDistance(point.X, point.Y, point.Z) : 0.0f;
        entry.Master = FlightMasterAt(player, *node);

        // The flight data also holds points nobody can fly to from a flight master: a developers'
        // "Filming" point at Goldshire, the start and end of quest flights. A real one is part of
        // the taxi network, has flights leaving it and has a flight master standing at it.
        if (entry.Master.empty() || !InTaxiNetwork(*node))
            continue;

        // "Aerie Peak, The Hinterlands" -> "Aerie Peak": the zone is in the flight master's tooltip.
        std::string const town(std::string_view(node->name[LOCALE_enUS]).substr(0,
            std::string_view(node->name[LOCALE_enUS]).find(',')));
        // The point's name once: the arrow's place usually is the town ("<Rut'theran Village>  Rut'theran
        // Village"). And no "not discovered" on every row: the verdict row above them says how many are.
        std::string const way = Waypoint(player, point);
        // The point first (its place, and its name when the place is another), then who to talk to: a row
        // that began with the flight master's name did not say it was a flight point.
        // (Tried with the point first and the flight master after it: the row then lost its arrow and distance,
        // which belong to the link they follow. The flight master's link stays first.)
        // As a sentence, the point first: "Camp Taurajo: talk to [Omusa Thunderhorn] to discover it." The waypoint
        // stands right behind the flight master's link, which carries it (with the space in front of it: the
        // client drops the spaces after a hidden waypoint).
        entry.Row = Acore::StringFormat("{}: talk to [[{}]] {}{}{}.", town, entry.Master.substr(0, entry.Master.find(' ')),
            way, entry.Known ? "(" + Good("discovered") + ")" : std::string("to discover it"), InPlace(Where(player, point)));
        entry.Text = Acore::StringFormat("- {} - {}{} - {}", FlightPointName(player, *node), PlaceText(point),
            DistanceText(player, point), entry.Known ? "known" : "not discovered");
        known += entry.Known;
        nodes.push_back(std::move(entry));
    }

    if (nodes.empty())
        return zone ? Acore::StringFormat("{} has no flight point for the player's faction.",
                          zone->area_name[LOCALE_enUS])
                    : std::string("This continent has no flight point for the player's faction.");

    // The ones still to discover first: they are what "which am I missing" asks for, and the known
    // ones need no visit.
    std::sort(nodes.begin(), nodes.end());
    std::stable_partition(nodes.begin(), nodes.end(), [](Node const& node) { return !node.Known; });
    std::string out = Acore::StringFormat("Flight points for the player's faction {}: {}, of which the character "
        "has discovered {}. The ones not discovered yet first, each group closest first. A point must be visited on foot once before the character can fly to "
        "it. For how to fly somewhere call this tool again with \"to\"; do not guess which points connect. Link a "
        "flight point through its flight master.\n",
        zone ? Acore::StringFormat("in {}", zone->area_name[LOCALE_enUS]) : std::string("on this continent"),
        nodes.size(), known);
    out += nodes.size() > known
        ? Acore::StringFormat("Verdict (worked out by the server): {} flight points {} are not discovered yet; the "
              "nearest of them are listed first and only some can be shown.{}\n", nodes.size() - known,
              zone ? "there" : "on this continent",
              DisplayRow(Parts({ Warn(Acore::StringFormat("{} of {} flight points not discovered", nodes.size() - known,
                  nodes.size())) })))
        : "Verdict (worked out by the server): every flight point here is discovered; none is missing."
              + DisplayRow(Parts({ Good("every flight point here is discovered") })) + "\n";
    // The list is of the missing points; the known ones after them are not "more" of it.
    ListTotal = nodes.size() - known;
    ListMixed = nodes.size() == known;
    // Rows are registered in the order shown, nearest first.
    for (std::size_t i = 0; i < std::min(nodes.size(), MaxFlightPointsListed); ++i)
        out += nodes[i].Text + DisplayRow(nodes[i].Row) + "\n";

    if (nodes.size() > MaxFlightPointsListed)
        out += Acore::StringFormat("- ({} more further away; give a zone to see those)\n",
            nodes.size() - MaxFlightPointsListed);

    // Without rows: a ranked list shows only its first rows, and those are the flight points.
    uint32 const shipZone = zone ? zone->ID : player->GetZoneId();
    std::string const ships = ShipLines(player,
        [shipZone](ShipRoute::Stop const& stop) { return stop.Zone == shipZone; }, false);
    if (!ships.empty())
        out += "Boats and zeppelins that stop in this zone (free, no flight point needed):\n" + ships;

    return out;
}

char const* RankName(uint32 rank)
{
    static char const* const names[MAX_REPUTATION_RANK] =
        { "Hated", "Hostile", "Unfriendly", "Neutral", "Friendly", "Honored", "Revered", "Exalted" };
    return rank < MAX_REPUTATION_RANK ? names[rank] : "unknown";
}

// "Honored 3200/12000": the rank and how far into it the character is.
std::string StandingText(Player* player, FactionEntry const* faction)
{
    int32 const standing = player->GetReputationMgr().GetReputation(faction);
    int32 floor = ReputationMgr::Reputation_Bottom;
    for (uint32 rank = 0; rank < MAX_REPUTATION_RANK; ++rank)
    {
        int32 const size = ReputationMgr::PointsInRank[rank];
        if (standing < floor + size || rank + 1 == MAX_REPUTATION_RANK)
            return Acore::StringFormat("{} {}/{}", RankName(rank), std::min(standing - floor, size), size);

        floor += size;
    }

    return {};
}

std::string Reputation(Player* player, nlohmann::json const& arguments)
{
    std::string const wanted = ToLower(Trim(StringArgument(arguments, "faction")));
    ReputationMgr const& reputation = player->GetReputationMgr();
    if (wanted.empty())
    {
        // Fewest points to the next rank first: "which am I close to" is read off, and a faction at
        // the highest rank, which has no next one, comes last.
        struct Line
        {
            int32       Left = 0; // points to the next rank; a large number when there is none
            std::string Name;
            std::string Text;
            std::string Row;
            std::string Remark;
        };

        std::vector<Line> lines;
        for (auto const& [listId, state] : reputation.GetStateList())
        {
            FactionEntry const* faction = sFactionStore.LookupEntry(state.ID);
            if (!faction || !(state.Flags & FACTION_FLAG_VISIBLE) || !faction->name[LOCALE_enUS])
                continue;

            // Not the other side's factions: the character cannot gain standing with them.
            if (OpposingSideFaction(faction, player))
                continue;

            ReputationRank const rank = reputation.GetRank(faction);
            int32 into = reputation.GetReputation(faction) - ReputationMgr::Reputation_Bottom;
            for (int32 r = 0; r < static_cast<int32>(rank); ++r)
                into -= ReputationMgr::PointsInRank[r];

            bool const top = rank >= REP_EXALTED;
            int32 const left = top ? 0 : ReputationMgr::PointsInRank[rank] - into;
            std::string const standing = StandingText(player, faction);
            Line line;
            // Below neutral a next rank is no progress worth naming first: after the others.
            line.Left = top ? 10000000 : rank < REP_NEUTRAL ? 5000000 + left : left;
            line.Name = faction->name[LOCALE_enUS];
            line.Text = Acore::StringFormat("- {}: {}{}", line.Name, standing,
                top ? std::string(", the highest rank: nothing left to gain")
                    : Acore::StringFormat(", {} points to {}", left, RankName(rank + 1)));
            line.Row = Parts({ CleanName(faction->name[LOCALE_enUS], 50), Dim(standing),
                top ? Dim("highest rank") : Dim(Acore::StringFormat("{} to {}", left, RankName(rank + 1))) });
            if (!top && rank >= REP_NEUTRAL)
                line.Remark = Acore::StringFormat("has the fewest points to its next rank of those at Neutral or better: "
                    "{} to {}", left, RankName(rank + 1));

            lines.push_back(std::move(line));
        }

        std::sort(lines.begin(), lines.end(), [](Line const& a, Line const& b)
        {
            return a.Left != b.Left ? a.Left < b.Left : a.Name < b.Name;
        });
        std::string out = Acore::StringFormat("The character's reputations ({} factions met so far), the one closest "
            "to its next rank first; those at the highest rank last. Call again with a faction name for its rewards "
            "and how to gain standing:\n", lines.size());
        for (std::size_t i = 0; i < lines.size(); ++i)
            out += lines[i].Text + (i == 0 ? Pick(lines[i].Remark) : std::string()) + DisplayRow(lines[i].Row) + "\n";

        return out;
    }

    std::vector<NameMatch> matches;
    for (uint32 i = 0; i < sFactionStore.GetNumRows(); ++i)
    {
        FactionEntry const* candidate = sFactionStore.LookupEntry(i);
        if (candidate && candidate->CanHaveReputation() && candidate->name[LOCALE_enUS])
            MatchName(candidate->name[LOCALE_enUS], wanted, candidate->ID, matches);
    }

    if (matches.empty())
        return Miss(Acore::StringFormat("No faction with a reputation is called \"{}\".", wanted));

    std::size_t total = 0;
    KeepBest(matches, total);
    if (matches.size() > 1 && matches[0].Rank != 0 && matches[0].Rank == matches[1].Rank)
    {
        std::string out = Acore::StringFormat("{} factions match; name one of:\n", total);
        for (NameMatch const& match : matches)
            if (FactionEntry const* candidate = sFactionStore.LookupEntry(match.Id))
                out += Acore::StringFormat("- {}\n", candidate->name[LOCALE_enUS]);

        return out;
    }

    FactionEntry const* faction = sFactionStore.LookupEntry(matches[0].Id);
    uint32 const rank = reputation.GetRank(faction);
    bool const top = rank + 1 >= MAX_REPUTATION_RANK;
    int32 into = reputation.GetReputation(faction) - ReputationMgr::Reputation_Bottom;
    for (uint32 r = 0; r < rank; ++r)
        into -= ReputationMgr::PointsInRank[r];

    int32 const left = top ? 0 : ReputationMgr::PointsInRank[rank] - into;
    std::string const standing = StandingText(player, faction);
    // An entry with a row, as in the list of all factions: where the character stands is the answer
    // to "what is my standing with X", and what is still to gain is worked out here.
    std::string out = Acore::StringFormat("- {}: the character is {}{}{}{}\n", faction->name[LOCALE_enUS], standing,
        reputation.IsAtWar(faction) ? ", at war" : "",
        top ? std::string(", the highest rank: nothing is left to gain")
            : Acore::StringFormat(", {} points to {}", left, RankName(rank + 1)),
        DisplayRow(Parts({ CleanName(faction->name[LOCALE_enUS], 50), Dim(standing),
            top ? Dim("highest rank") : Dim(Acore::StringFormat("{} to {}", left, RankName(rank + 1))) })));

    // Items that ask for a standing with this faction, the lowest standing first.
    std::vector<std::pair<uint32, uint32>> rewards; // standing asked, item
    for (auto const& [itemId, proto] : *sObjectMgr->GetItemTemplateStore())
        if (proto.RequiredReputationFaction == faction->ID && !IsPlaceholderName(ToLower(proto.Name1))
            && proto.Class != ITEM_CLASS_QUEST)
            rewards.emplace_back(proto.RequiredReputationRank, itemId);

    std::sort(rewards.begin(), rewards.end());
    // Asked about one standing ("what do I get at revered"): only the items of that standing. With all
    // 23 of the Argent Dawn listed lowest first, the Revered ones were past the rows that get shown.
    std::string const wantedText = ToLower(Trim(StringArgument(arguments, "standing")));
    std::string onlyName;
    if (!wantedText.empty())
        for (uint32 r = 0; r < MAX_REPUTATION_RANK; ++r)
            if (ToLower(RankName(r)) == wantedText)
            {
                onlyName = RankName(r);
                rewards.erase(std::remove_if(rewards.begin(), rewards.end(),
                    [r](auto const& reward) { return reward.first != r; }), rewards.end());
            }

    if (rewards.empty())
        out += onlyName.empty() ? "No item asks for a standing with this faction.\n"
                                : Acore::StringFormat("No item asks for {} with this faction.\n", onlyName);
    else
    {
        out += Acore::StringFormat("Items that need {} with this faction ({}{}; each with who sells it or the quest that "
            "gives it){}:\n", onlyName.empty() ? std::string("a standing") : onlyName, rewards.size(),
            onlyName.empty() ? ", the lowest standing first" : "",
            onlyName.empty() ? std::string() : ". These are all of them: show every one");
        for (std::size_t i = 0; i < std::min(rewards.size(), MaxReputationRewards); ++i)
        {
            uint32 const itemId = rewards[i].second;
            ItemTemplate const& proto = *sObjectMgr->GetItemTemplate(itemId);
            bool const reached = proto.RequiredReputationRank <= rank;

            // Who sells it: one that deals with the character before one of the other side's camps (an
            // Alliance character was sent to the Argent Dawn's quartermaster at the Horde's Bulwark), then
            // the faction's own vendor, then the nearest on the character's land.
            uint32 vendor = 0;
            std::tuple<uint32, uint32, float> vendorOrder;
            if (auto const sellers = VendorsByItem().find(itemId); sellers != VendorsByItem().end())
                for (uint32 const entry : sellers->second)
                {
                    CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
                    FactionTemplateEntry const* side =
                        creature ? sFactionTemplateStore.LookupEntry(creature->faction) : nullptr;
                    if (!creature || !HasSpawn(entry))
                        continue;

                    float away = std::numeric_limits<float>::max();
                    if (auto const spawns = CreatureSpawns().find(entry); spawns != CreatureSpawns().end())
                        for (SpawnPoint const& point : spawns->second)
                            if (OnPlayersLand(player, point.Map, point.X, point.Y))
                                away = std::min(away, player->GetDistance(point.X, point.Y, point.Z));

                    std::tuple<uint32, uint32, float> const order{ NpcBarOf(entry, player).Order(),
                        side && side->faction == faction->ID ? 0u : 1u, away };
                    if (!vendor || order < vendorOrder)
                    {
                        vendor = entry;
                        vendorOrder = order;
                    }
                }

            // Not sold: the quest that rewards it.
            Quest const* quest = nullptr;
            if (!vendor)
                if (auto const quests = QuestsByItem().find(itemId); quests != QuestsByItem().end())
                    for (uint32 const questId : quests->second)
                        if (!quest)
                            quest = sObjectMgr->GetQuestTemplate(questId);

            RowPlace const place = vendor ? CreaturePlace(vendor) : RowPlace();
            // The entry begins with the item: one that began with a rank ("- Exalted: item ...") was
            // read as the character's own rank.
            out += Acore::StringFormat("- {} - needs {} ({}){}{}\n", ItemBrief(proto),
                RankName(proto.RequiredReputationRank), reached ? "reached" : "not reached",
                vendor ? Acore::StringFormat(", sold by {}, {}, {}{}", NpcRef(vendor), NpcLocation(vendor),
                             PriceText(vendor, proto), GateNote(VendorGate(vendor, itemId)))
                : quest ? Acore::StringFormat(", reward of quest:{} {}", quest->GetQuestId(), quest->GetTitle())
                        : std::string(),
                // The item, its price, who has it and where; the rank only when it is not reached (it was on
                // every row of a list asked for one rank), and a word for a reward with no known source.
                DisplayRow(Parts({ place.Way, Acore::StringFormat("[[item:{}]]", itemId),
                    vendor ? PricePart(vendor, proto) : std::string(),
                    vendor ? Acore::StringFormat("sold by [[npc:{}]]", vendor)
                    : quest ? Acore::StringFormat("quest [[quest:{}]]", quest->GetQuestId()) : Dim("no source known"),
                    place.Where,
                    reached ? std::string()
                            : Warn(Acore::StringFormat("needs {}", RankName(proto.RequiredReputationRank))) })));
        }

        if (rewards.size() > MaxReputationRewards)
            out += Acore::StringFormat("- ({} more not listed)\n", rewards.size() - MaxReputationRewards);
    }

    // At the highest rank nothing more is gained: what would give standing is not listed.
    if (top)
        return out + "Facts (worked out by the server): the character is at the highest rank with this faction, so "
                     "the kills and quests that give standing with it are left out: nothing is left to gain.\n";

    // Creatures whose death gives standing, best first.
    struct Kill
    {
        float  Value = 0.0f;
        uint32 Cap = 0;
        uint32 Entry = 0;

        bool operator<(Kill const& other) const { return Value > other.Value; }
    };

    std::vector<Kill> kills;
    for (auto const& [entry, creature] : *sObjectMgr->GetCreatureTemplates())
        if (ReputationOnKillEntry const* onKill = sObjectMgr->GetReputationOnKilEntry(entry))
        {
            if (onKill->RepFaction1 == faction->ID && onKill->RepValue1 > 0.0f)
                kills.push_back({ onKill->RepValue1, onKill->ReputationMaxCap1, entry });
            else if (onKill->RepFaction2 == faction->ID && onKill->RepValue2 > 0.0f)
                kills.push_back({ onKill->RepValue2, onKill->ReputationMaxCap2, entry });
        }

    std::sort(kills.begin(), kills.end());
    std::size_t useful = 0;
    std::string killText;
    for (Kill const& kill : kills)
    {
        // The cap is the last rank at which the kill still counts.
        if (kill.Cap < rank)
            continue;

        if (++useful > MaxReputationKills)
            continue;

        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(kill.Entry);
        std::string const& location = NpcLocation(kill.Entry);
        RowPlace const place = CreaturePlace(kill.Entry);
        killText += Acore::StringFormat("- {} - level {}, {:.0f} standing each, counts through {}{}{}\n",
            NpcRef(kill.Entry), creature ? LevelText(*creature) : std::string("?"), kill.Value, RankName(kill.Cap),
            location.empty() ? ", no spawn in the open world" : ", " + location,
            DisplayRow(Parts({ place.Way, Acore::StringFormat("[[npc:{}]]", kill.Entry),
                creature ? Dim("level " + LevelText(*creature)) : std::string(), place.Where,
                Dim(Acore::StringFormat("{:.0f} standing", kill.Value)) })));
    }

    if (useful)
    {
        out += Acore::StringFormat("Kills that still give standing at the character's rank ({} kinds of creature, "
            "highest value first; base values before server rates):\n", useful);
        out += killText;
        if (useful > MaxReputationKills)
            out += Acore::StringFormat("- ({} more not listed)\n", useful - MaxReputationKills);
    }
    else
        out += kills.empty() ? "No creature gives standing with this faction when killed.\n"
                             : "Kills no longer give standing at the character's rank.\n";

    // Quests that reward standing: how many, and the ones open to the character now.
    std::size_t questCount = 0;
    std::vector<uint32> open;
    for (auto const& [questId, quest] : sObjectMgr->GetQuestTemplates())
    {
        bool gives = false;
        for (uint32 i = 0; i < QUEST_REPUTATIONS_COUNT; ++i)
            gives |= quest->RewardFactionId[i] == faction->ID
                && (quest->RewardFactionValueId[i] > 0 || quest->RewardFactionValueIdOverride[i] > 0);

        if (!gives)
            continue;

        ++questCount;
        if (open.size() < MaxReputationQuests && QuestEventRunning(*quest) && !player->GetQuestRewardStatus(questId)
            && player->GetQuestStatus(questId) == QUEST_STATUS_NONE && player->CanTakeQuest(quest, false))
            open.push_back(questId);
    }

    out += Acore::StringFormat("{} quests reward standing with this faction.", questCount);
    if (!open.empty())
    {
        out += Acore::StringFormat(" Open to the character now ({}{}):\n", open.size(),
            open.size() == MaxReputationQuests ? " shown, there may be more" : "");
        for (uint32 const questId : open)
        {
            Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
            uint32 const giver = FirstQuestNpc(sObjectMgr->GetCreatureQuestRelationMap(), questId);
            RowPlace const place = giver ? CreaturePlace(giver) : RowPlace();
            std::string const& location = giver ? NpcLocation(giver) : std::string();
            out += Acore::StringFormat("- quest:{} {}{}{}\n", questId, quest->GetTitle(),
                giver ? " from " + NpcRef(giver) + (location.empty() ? std::string() : ", " + location) : std::string(),
                DisplayRow(Parts({ place.Way, Acore::StringFormat("[[quest:{}]]", questId),
                    giver ? Acore::StringFormat("[[npc:{}]]", giver) : std::string(), place.Where })));
        }

        return out;
    }

    return out + "\n";
}

// Herb and ore nodes: object entry -> the skill and skill level needed to gather it. Built once.
struct GatherNode
{
    uint32 Skill = 0;
    uint32 Level = 0;
};

std::unordered_map<uint32, GatherNode> const& GatherNodes()
{
    static std::unordered_map<uint32, GatherNode> const nodes = []
    {
        std::unordered_map<uint32, GatherNode> out;
        for (auto const& [entry, object] : *sObjectMgr->GetGameObjectTemplates())
        {
            if (object.type != GAMEOBJECT_TYPE_CHEST)
                continue;

            LockEntry const* lock = sLockStore.LookupEntry(object.GetLockId());
            if (!lock)
                continue;

            // What it holds is only handed out to someone on a quest (a Cactus Apple, Gloom Weed): a
            // quest object anyone on that quest opens, with a herb's lock but nothing to gather.
            if (auto const holds = Sources().Contents[LOOT_KIND_GAMEOBJECT].find(object.GetLootId());
                holds != Sources().Contents[LOOT_KIND_GAMEOBJECT].end() && !holds->second.empty()
                && std::all_of(holds->second.begin(), holds->second.end(), [](LootContent const& content)
                   {
                       ItemTemplate const* item = content.Item ? sObjectMgr->GetItemTemplate(content.Item) : nullptr;
                       return content.Quest || (item && item->Class == ITEM_CLASS_QUEST);
                   }))
                continue;

            for (uint32 i = 0; i < MAX_LOCK_CASE; ++i)
                // A "herb" that is tied to a quest is a quest object anyone opens (a Cactus Apple), not
                // something to gather. (Copper and Peacebloom ask for skill 0 in the lock, so the skill
                // number does not tell.)
                if (lock->Type[i] == LOCK_KEY_SKILL && !object.chest.questId
                    && (lock->Index[i] == LOCKTYPE_HERBALISM || lock->Index[i] == LOCKTYPE_MINING))
                    out[entry] = { lock->Index[i] == LOCKTYPE_HERBALISM ? uint32(SKILL_HERBALISM)
                                                                        : uint32(SKILL_MINING), lock->Skill[i] };
        }

        return out;
    }();
    return nodes;
}

// How many of a node's spawn points are up at a time, on average. Most ore and herb spots are a
// pool: one of several kinds appears there, each with its own chance, and often only some of a
// zone's spots are filled at once. A plain count of spawn points made gold look like the most common
// ore of Tanaris, where it is a rare alternative at many mithril spots.
struct NodeSpawn
{
    SpawnPoint Point;
    float      Share = 1.0f; // the chance this spawn point holds the node at a given moment
};

std::unordered_map<uint32, std::vector<NodeSpawn>> const& NodeSpawns()
{
    static std::unordered_map<uint32, std::vector<NodeSpawn>> const spawns = []
    {
        // The chance one member of a pool is the one (of `limit`) that is up.
        auto const share = [](auto const* group, uint32 member, uint32 limit)
        {
            if (!group)
                return 1.0f;

            float fixed = 0.0f;
            for (PoolObject const& object : group->GetExplicitlyChanced())
                fixed += object.chance;

            float chance = 0.0f;
            for (PoolObject const& object : group->GetExplicitlyChanced())
                if (object.guid == member)
                    chance = object.chance / 100.0f;

            for (PoolObject const& object : group->GetEqualChanced())
                if (object.guid == member)
                    chance = std::max(0.0f, 100.0f - fixed) / 100.0f / static_cast<float>(group->GetEqualChanced().size());

            return std::min(1.0f, chance * static_cast<float>(std::max<uint32>(limit, 1)));
        };

        std::unordered_map<uint32, std::vector<NodeSpawn>> out;
        auto const& nodes = GatherNodes();
        for (auto const& [guid, data] : sObjectMgr->GetAllGOData())
        {
            if (!nodes.count(data.id) || !IsOpenWorldMap(data.mapid))
                continue;

            NodeSpawn spawn;
            spawn.Point = { data.mapid, data.posX, data.posY, data.posZ };
            if (uint32 const pool = sPoolMgr->GetGameObjectPoolId(guid))
            {
                PoolTemplateData const* setup = sPoolMgr->GetPoolTemplate(pool);
                spawn.Share = share(sPoolMgr->GetPoolGameObjectGroup(pool), guid, setup ? setup->MaxLimit : 1);
                // The spot itself is often one of many in a zone-wide pool that fills only some.
                if (uint32 const mother = sPoolMgr->IsPartOfAPool<Pool>(pool))
                {
                    PoolTemplateData const* outer = sPoolMgr->GetPoolTemplate(mother);
                    spawn.Share *= share(sPoolMgr->GetPoolPoolGroup(mother), pool, outer ? outer->MaxLimit : 1);
                }
            }

            out[data.id].push_back(spawn);
        }

        return out;
    }();
    return spawns;
}

// For a herb or an ore: the node it is gathered from, the skill that node asks for and the zones with the
// most of them. "What Herbalism skill for Goldclover" went to the item lookup, which then said "no skill
// requirement": the item itself has none, the node has.
std::string GatheredFrom(uint32 itemId)
{
    std::string out;
    for (auto const& [entry, node] : GatherNodes())
    {
        GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(entry);
        if (!object)
            continue;

        auto const holds = Sources().Contents[LOOT_KIND_GAMEOBJECT].find(object->GetLootId());
        if (holds == Sources().Contents[LOOT_KIND_GAMEOBJECT].end()
            || std::none_of(holds->second.begin(), holds->second.end(),
                   [itemId](LootContent const& content) { return content.Item == itemId; }))
            continue;

        // Where its nodes stand, the zone with the most first.
        std::map<uint32, uint32> perZone;
        if (auto const spawns = ObjectSpawns().find(entry); spawns != ObjectSpawns().end())
            for (SpawnPoint const& point : spawns->second)
                ++perZone[sMapMgr->GetZoneId(PHASEMASK_NORMAL, point.Map, point.X, point.Y, point.Z)];

        if (perZone.empty())
            continue;

        std::vector<std::pair<uint32, uint32>> zones(perZone.begin(), perZone.end());
        std::sort(zones.begin(), zones.end(), [](auto const& a, auto const& b) { return a.second > b.second; });
        std::string text, links;
        for (std::size_t i = 0; i < std::min<std::size_t>(zones.size(), 3); ++i)
            if (AreaTableEntry const* zone = sAreaTableStore.LookupEntry(zones[i].first); zone && zone->area_name[LOCALE_enUS])
            {
                text += Acore::StringFormat("{}{} ({} nodes)", text.empty() ? "" : ", ", zone->area_name[LOCALE_enUS], zones[i].second);
                links += Acore::StringFormat("{}[[loc:{}:50.0:50.0:{}]]", links.empty() ? "" : ", ", zone->ID,
                    CleanName(zone->area_name[LOCALE_enUS], MaxPlaceLabelBytes));
            }

        char const* const skill = node.Skill == SKILL_HERBALISM ? "Herbalism" : "Mining";
        out += Acore::StringFormat("  gathered from the node object:{} {}: it needs {} {}; most nodes in {}{}\n", entry,
            object->name, skill, node.Level, text.empty() ? std::string("no zone known") : text,
            DisplayRow(Acore::StringFormat("Gathered from [[object:{}]]: needs {} {}{}.", entry, skill, node.Level,
                links.empty() ? std::string() : "; most nodes in " + links)));
        // One node kind is enough: the rich and plain veins of an ore differ in little.
        break;
    }

    return out;
}

// For a gathering node asked about as an object: the skill it needs and the zones with the most of them.
std::string NodeFacts(uint32 entry)
{
    auto const node = GatherNodes().find(entry);
    if (node == GatherNodes().end())
        return {};

    std::map<uint32, uint32> perZone;
    if (auto const spawns = ObjectSpawns().find(entry); spawns != ObjectSpawns().end())
        for (SpawnPoint const& point : spawns->second)
            ++perZone[sMapMgr->GetZoneId(PHASEMASK_NORMAL, point.Map, point.X, point.Y, point.Z)];

    std::vector<std::pair<uint32, uint32>> zones(perZone.begin(), perZone.end());
    std::sort(zones.begin(), zones.end(), [](auto const& a, auto const& b) { return a.second > b.second; });
    std::string text, links;
    for (std::size_t i = 0; i < std::min<std::size_t>(zones.size(), 3); ++i)
        if (AreaTableEntry const* zone = sAreaTableStore.LookupEntry(zones[i].first); zone && zone->area_name[LOCALE_enUS])
        {
            text += Acore::StringFormat("{}{} ({} nodes)", text.empty() ? "" : ", ", zone->area_name[LOCALE_enUS], zones[i].second);
            links += Acore::StringFormat("{}[[loc:{}:50.0:50.0:{}]]", links.empty() ? "" : ", ", zone->ID,
                CleanName(zone->area_name[LOCALE_enUS], MaxPlaceLabelBytes));
        }

    char const* const skill = node->second.Skill == SKILL_HERBALISM ? "Herbalism" : "Mining";
    return Acore::StringFormat("  a gathering node: it needs {} {}; the zones with the most of them: {}{}\n", skill,
        node->second.Level, text.empty() ? std::string("none known") : text,
        DisplayRow(Acore::StringFormat("It needs {} {}{}.", skill, node->second.Level,
            links.empty() ? std::string() : "; most nodes are in " + links)));
}

std::string GatheringSpots(Player* player, nlohmann::json const& arguments)
{
    std::string problem;
    AreaTableEntry const* zone = ZoneArgument(player, arguments, problem);
    if (!zone)
        return problem;

    std::string const kind = ToLower(Trim(StringArgument(arguments, "kind")));
    bool const herbs = kind.empty() || kind == "herbs";
    bool const ore = kind.empty() || kind == "ore";
    bool const fishing = kind.empty() || kind == "fishing";
    if (!herbs && !ore && !fishing)
        return "kind must be herbs, ore or fishing.";

    struct Found
    {
        uint32                        Entry = 0;
        GatherNode                    Node;
        std::size_t                   Points = 0;
        std::map<std::string, uint32> Areas;
        std::map<std::string, SpawnPoint> Places; // one node of each area, to point at
        float Up = 0.0f;                          // how many are up at a time, on average

        bool operator<(Found const& other) const
        {
            return std::tie(Node.Skill, Node.Level, Entry) < std::tie(other.Node.Skill, other.Node.Level, other.Entry);
        }
    };

    std::vector<Found> found;
    SpawnsByEntry const& spawns = ObjectSpawns();
    for (auto const& [entry, node] : GatherNodes())
    {
        if (node.Skill == SKILL_HERBALISM ? !herbs : !ore)
            continue;

        auto const points = spawns.find(entry);
        if (points == spawns.end())
            continue;

        Found item;
        item.Entry = entry;
        item.Node = node;
        std::string area;
        for (SpawnPoint const& point : points->second)
            if (IsInZone(*zone, point, &area))
            {
                std::string const name = area.empty() ? std::string(zone->area_name[LOCALE_enUS]) : area;
                ++item.Points;
                ++item.Areas[name];
                item.Places.emplace(name, point);
            }

        if (auto const pooled = NodeSpawns().find(entry); pooled != NodeSpawns().end())
            for (NodeSpawn const& spawn : pooled->second)
                if (IsInZone(*zone, spawn.Point, &area))
                    item.Up += spawn.Share;

        if (item.Points)
            found.push_back(std::move(item));
    }

    // One vein has several object ids (one for each look of it): they are one entry.
    {
        std::vector<Found> merged;
        for (Found& item : found)
        {
            GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(item.Entry);
            auto const same = std::find_if(merged.begin(), merged.end(), [&](Found const& other)
            {
                GameObjectTemplate const* known = sObjectMgr->GetGameObjectTemplate(other.Entry);
                return object && known && object->name == known->name && other.Node.Skill == item.Node.Skill
                    && other.Node.Level == item.Node.Level;
            });
            if (same == merged.end())
            {
                merged.push_back(std::move(item));
                continue;
            }

            same->Points += item.Points;
            same->Up += item.Up;
            for (auto const& [area, count] : item.Areas)
                same->Areas[area] += count;

            for (auto const& [area, place] : item.Places)
                same->Places.emplace(area, place);
        }

        found = std::move(merged);
    }

    std::sort(found.begin(), found.end());
    std::string out = Acore::StringFormat("Gathering in {}. Spawn points are places a node can appear; only some "
        "are up at any moment.\n", zone->area_name[LOCALE_enUS]);
    for (uint32 const skill : { uint32(SKILL_HERBALISM), uint32(SKILL_MINING) })
    {
        if (skill == SKILL_HERBALISM ? !herbs : !ore)
            continue;

        char const* const name = skill == SKILL_HERBALISM ? "Herbalism" : "Mining";
        uint32 const value = player->GetSkillValue(skill);
        out += Acore::StringFormat("{} (the character {}):\n", name,
            player->HasSkill(skill) ? Acore::StringFormat("has skill {}", value) : std::string("does not have it"));
        bool const anyHere = std::any_of(found.begin(), found.end(),
            [skill](Found const& item) { return item.Node.Skill == skill; });
        if (!anyHere)
            out += Acore::StringFormat("Verdict (worked out by the server): nothing for {} is in this zone. Say that.{}\n",
                name, DisplayRow(Parts({ Warn(std::string("nothing for ") + name + " in this zone") })));
        else if (!player->HasSkill(skill))
            // Asked about a zone by name ("what herbs grow in Elwynn"), the list is the answer; the
            // missing skill is a side note. Asked about here, it decides.
            out += Trim(StringArgument(arguments, "zone")).empty()
                // The row stands on its own ("cannot gather these yet" pointed at rows the answer did not show),
                // and it is the server that says it: asked to "say that" as well, the model said it twice.
                ? Acore::StringFormat("Verdict (worked out by the server): the character has not learned {}, so it "
                      "cannot gather any of the {} kinds listed below yet.{}\n", name,
                      std::count_if(found.begin(), found.end(), [skill](Found const& item) { return item.Node.Skill == skill; }),
                      DisplayRow(Parts({ Warn(std::string(name) + " not learned"),
                          Dim(Acore::StringFormat("{} here, none you can gather yet",
                              [&]
                              {
                                  auto const kinds = std::count_if(found.begin(), found.end(),
                                      [skill](Found const& item) { return item.Node.Skill == skill; });
                                  return kinds == 1 ? std::string("1 kind") : std::to_string(kinds) + " kinds";
                              }())) })))
                : Acore::StringFormat("(The asker has not learned {}; the list below is what the zone has, which is "
                      "what was asked.)\n", name);

        // The node with the most up at a time, so "most common" is read off, not guessed.
        float most = 0.0f;
        for (Found const& item : found)
            if (item.Node.Skill == skill)
                most = std::max(most, item.Up);

        bool any = false;
        for (Found const& item : found)
        {
            if (item.Node.Skill != skill)
                continue;

            any = true;
            GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(item.Entry);

            // The parts of the zone with the most spawn points.
            std::vector<std::pair<uint32, std::string>> areas;
            for (auto const& [area, count] : item.Areas)
                areas.emplace_back(count, area);

            std::sort(areas.rbegin(), areas.rend());
            std::string where;
            for (std::size_t i = 0; i < std::min<std::size_t>(areas.size(), 3); ++i)
            {
                SpawnPoint const& place = item.Places.at(areas[i].second);
                where += Acore::StringFormat("{}{}{} ({})", where.empty() ? "" : ", ", areas[i].second,
                    ZoneCoordinates(zone->ID, place.X, place.Y), areas[i].first);
            }

            out += Acore::StringFormat("- object:{} {} - needs skill {}{}, about {:.0f} up at a time (of {} spawn points), "
                "most in {}{}\n", item.Entry,
                object ? object->name : std::string("node"), std::max<uint32>(1, item.Node.Level),
                player->HasSkill(skill) && value < item.Node.Level ? " (too high for the character)" : "",
                item.Up, item.Points, where + (item.Up == most && most > 0.0f && player->HasSkill(skill)
                    ? Pick(Acore::StringFormat("has the most nodes up at a time here (about {:.0f})", item.Up))
                    : std::string()),
                DisplayRow(Parts({ Acore::StringFormat("[[object:{}]]", item.Entry),
                    Dim(Acore::StringFormat("needs {} {}", name, std::max<uint32>(1, item.Node.Level))),
                    item.Up < 0.5f ? Dim("rarely up") : Dim(Acore::StringFormat("about {:.0f} up at once", item.Up)),
                    areas.empty() ? std::string() : LabelledPlace(zone->ID, item.Places.at(areas[0].second).X,
                        item.Places.at(areas[0].second).Y, areas[0].second) })));
        }

        if (!any)
            out += "- none in this zone\n";
    }

    if (fishing)
    {
        int32 const base = sObjectMgr->GetFishingBaseSkillLevel(zone->ID);
        if (!player->HasSkill(SKILL_FISHING))
            out += "Verdict (worked out by the server): the character has not learned Fishing, so it cannot fish here "
                   "or anywhere yet. Say that first."
                + DisplayRow(Parts({ Warn("Fishing not learned"), Dim("cannot fish yet") })) + "\n";

        out += Acore::StringFormat("Fishing (the character {}): ", player->HasSkill(SKILL_FISHING)
            ? Acore::StringFormat("has skill {}", player->GetSkillValue(SKILL_FISHING))
            : std::string("does not have it"));
        // Beginner zones are stored with a level below zero: nothing gets away there.
        if (base < 0 && player->HasSkill(SKILL_FISHING))
            out = "Verdict (worked out by the server): yes, the character can fish here: a beginner zone, where any "
                  "Fishing skill works and every cast catches a fish."
                + DisplayRow(Parts({ Good("can fish here"), Dim("beginner zone: any Fishing skill works") })) + "\n" + out;

        if (base > 0 && player->HasSkill(SKILL_FISHING))
        {
            // The game's own rule: with skill at the zone's level plus 95 no cast fails; below it the
            // share of casts that catch something is (skill / that) squared.
            int32 const skillNow = player->GetSkillValue(SKILL_FISHING);
            int32 const noMiss = base + 95;
            int32 const chance = skillNow >= noMiss ? 100
                : std::max(1, static_cast<int32>(std::pow(static_cast<double>(skillNow) / noMiss, 2) * 100));
            out = Acore::StringFormat("Verdict (worked out by the server): yes, the character can fish here. With its "
                "Fishing {} about {}% of casts in open water catch a fish; the rest bring up junk. At skill {} every "
                "cast catches a fish.{}\n", skillNow, chance, noMiss,
                DisplayRow(Parts({ Good("can fish here"), Dim(Acore::StringFormat("Fishing {}", skillNow)),
                    chance >= 100 ? Dim("every cast catches a fish")
                                  : Dim(Acore::StringFormat("{}% of casts catch a fish, the rest junk", chance)) }))) + out;
        }

        out += base > 0 ? Acore::StringFormat("the zone's fishing level is {}; no cast fails at skill {}. "
                              "Parts of a zone can differ.\n", base, base + 95)
             : base < 0 ? std::string("a beginner zone: any fishing skill works here.\n")
                        : std::string("Verdict (worked out by the server): the game's data sets no fishing level and no "
                                      "catches for this zone, so whether there is water to fish in here is not known. "
                                      "Say only that: do NOT say the character can fish here, and do not judge its "
                                      "skill against the zone.")
                              + DisplayRow(Parts({ Warn("no fishing data for this zone") })) + "\n";

        // What open water in the zone gives. Schools of fish have their own tables (see lookup_object).
        auto const& tables = Sources().Contents[LOOT_KIND_FISHING];
        if (auto const table = tables.find(zone->ID); table != tables.end())
        {
            // A zone's table often just points at a table several zones share; look one step into it.
            std::vector<std::pair<float, uint32>> catches;
            std::vector<std::pair<float, uint32>> sharedCatches;
            auto const& references = Sources().Contents[LOOT_KIND_REFERENCE];
            for (LootContent const& row : table->second)
            {
                if (row.Item && !row.Quest)
                    catches.emplace_back(row.Chance, row.Item);

                if (auto const shared = references.find(row.Reference); row.Reference && shared != references.end())
                    for (LootContent const& inner : shared->second)
                        if (inner.Item && !inner.Quest)
                            sharedCatches.emplace_back(inner.Chance, inner.Item);
            }

            auto const list = [&out](std::vector<std::pair<float, uint32>>& rows, char const* what)
            {
                // Entries without a chance of their own share what the listed chances leave: worked out
                // here, since that share is often the commonest catch of all.
                float listed = 0.0f;
                std::size_t unlisted = 0;
                for (auto const& [chance, item] : rows)
                {
                    listed += chance;
                    unlisted += chance <= 0.0f;
                }

                if (unlisted && listed < 100.0f)
                    for (auto& [chance, item] : rows)
                        if (chance <= 0.0f)
                            chance = (100.0f - listed) / static_cast<float>(unlisted);

                std::sort(rows.rbegin(), rows.rend());
                for (std::size_t i = 0; i < std::min(rows.size(), MaxFishListed); ++i)
                    out += Acore::StringFormat("- {} - {}{}\n", ItemRef(rows[i].second), rows[i].first > 0.0f
                        ? Acore::StringFormat("{:.3g}% {}", rows[i].first, what)
                        : std::string("an equal share of what the listed chances leave"),
                        DisplayRow(Parts({ Acore::StringFormat("[[item:{}]]", rows[i].second),
                            rows[i].first > 0.0f ? Dim(Acore::StringFormat("{:.3g}%", rows[i].first)) : Dim("shared") })));
            };

            list(catches, "of catches in open water");
            if (!sharedCatches.empty())
            {
                out += "From a table this zone shares with others (chances are within that table):\n";
                list(sharedCatches, "of that table");
            }

            if (catches.empty() && sharedCatches.empty())
                out += "- no single catch is listed for the zone as a whole\n";
        }
        else
            out += "- no list of catches is stored for the zone as a whole\n";
    }

    return out;
}

std::string RareSpawns(Player* player, nlohmann::json const& arguments)
{
    std::string problem;
    AreaTableEntry const* zone = ZoneArgument(player, arguments, problem);
    if (!zone)
        return problem;

    struct Rare
    {
        uint32      Level = 0;
        std::string Text;

        bool operator<(Rare const& other) const { return std::tie(Level, Text) < std::tie(other.Level, other.Text); }
    };

    // In the zone the character stands in the nearest come first ("rares near me"); for a zone
    // elsewhere, the ones closest to its level.
    bool const nearHere = zone->ID == player->GetZoneId();
    std::size_t tooHighCount = 0; // rares more than three levels above the character
    bool anyUpgradeDrop = false; // does any rare here drop something better than what is worn
    std::vector<Rare> rares;
    // The nearest of them all, worked out here: from a list sorted by level the model picked "the nearest"
    // itself and named the wrong one.
    float closestAll = 1.0e9f;
    uint32 closestEntry = 0;
    ItemScorer scorer(player);
    for (auto const& [entry, points] : CreatureSpawns())
    {
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
        if (!creature || (creature->rank != CREATURE_ELITE_RARE && creature->rank != CREATURE_ELITE_RAREELITE))
            continue;

        // Only what the character can attack: a rare of its own side (a night elf sentinel for a
        // night elf) is a target for the other faction, not for it.
        if (FactionTemplateEntry const* faction = sFactionTemplateStore.LookupEntry(creature->faction);
            faction && player->GetFactionTemplateEntry() && faction->IsFriendlyTo(*player->GetFactionTemplateEntry()))
            continue;

        // The spawn point nearest to the character stands for the creature.
        SpawnPoint const* first = nullptr;
        float nearest = 1.0e9f;
        std::size_t count = 0;
        for (SpawnPoint const& point : points)
            if (IsInZone(*zone, point))
            {
                float const distance = OnPlayersLand(player, point.Map, point.X, point.Y)
                    ? player->GetDistance(point.X, point.Y, point.Z) : 1.0e8f;
                if (!first || distance < nearest)
                {
                    first = &point;
                    nearest = distance;
                }

                ++count;
            }

        if (!first)
            continue;

        // What it is worth killing for: its own uncommon-or-better drops, judged for this character.
        std::vector<std::pair<uint32, std::string>> drops;
        std::unordered_set<uint32> upgradeDrops;          // drops that are an upgrade for the character
        std::unordered_map<std::string, uint32> dropIds;  // a drop's text to its item
        auto const& tables = Sources().Contents[LOOT_KIND_CREATURE];
        if (auto const table = tables.find(creature->lootid); table != tables.end())
            for (LootContent const& row : table->second)
            {
                ItemTemplate const* proto = row.Item && !row.Quest ? sObjectMgr->GetItemTemplate(row.Item) : nullptr;
                if (!proto || proto->Quality < ITEM_QUALITY_UNCOMMON)
                    continue;

                // Not what half the zone drops as well (the distress beacons of Tanaris): that is no
                // reason to look for this creature.
                if (CreaturesDropping(row.Item) > MaxDroppersOfOwnLoot)
                    continue;

                ItemVerdict judged = ItemVerdict::None;
                UpgradeNote(player, scorer, *proto, &judged);
                char const* const verdict = ShortVerdict(judged);
                // Something for a slot that holds nothing is a gain too: "none drops an upgrade" stood over a
                // rare whose drop "fills an empty slot".
                if (judged == ItemVerdict::Upgrade || judged == ItemVerdict::EmptySlot)
                    upgradeDrops.insert(row.Item);

                drops.emplace_back(proto->Quality, Acore::StringFormat("[[item:{}]] ({}{}{})", row.Item,
                    proto->Name1, *verdict ? ", " : "", verdict));
                dropIds[drops.back().second] = row.Item;
            }

        std::sort(drops.rbegin(), drops.rend());
        std::string dropText;
        for (std::size_t i = 0; i < std::min(drops.size(), MaxRareDrops); ++i)
            dropText += (dropText.empty() ? "; own drops: " : ", ") + drops[i].second;

        // The row names a drop only when it is an upgrade for the character: a bare item link at the end of
        // the row read as "this one drops something worth having" for drops that are not.
        std::string rowDrop;
        for (auto const& [chance, drop] : drops)
            if (upgradeDrops.count(dropIds[drop]))
            {
                rowDrop = Dim("drops") + "  " + drop.substr(0, drop.find("]]") + 2) + "  " + Good("upgrade");
                break;
            }

        anyUpgradeDrop = anyUpgradeDrop || !upgradeDrops.empty();
        // Closest to the character's level first: only the top of the list is shown.
        uint32 const fit = creature->minlevel > player->GetLevel() ? creature->minlevel - player->GetLevel()
                                                                   : player->GetLevel() - creature->minlevel;
        // More than three levels above the character, or elite: not one to go and kill alone. Said
        // in the row and listed after the others.
        bool const tooHigh = creature->minlevel > player->GetLevel() + 3;
        tooHighCount += tooHigh;
        if (nearest < closestAll)
        {
            closestAll = nearest;
            closestEntry = entry;
        }
        rares.push_back({ (tooHigh ? 1000000u : 0u) + (nearHere ? static_cast<uint32>(nearest) : fit), Acore::StringFormat("- {} - level {}, {}{}{}{}{}\n", NpcRef(entry),
            LevelText(*creature) + LevelVersus(player, creature->minlevel, creature->maxlevel), PlaceText(*first),
            DistanceText(player, *first),
            count > 1 ? Acore::StringFormat(" ({} possible spawn points)", count) : std::string(),
            dropText.empty() ? std::string("; no uncommon or better drop of its own") : dropText,
            DisplayRow(Parts({ Waypoint(player, *first), Acore::StringFormat("[[npc:{}]]", entry),
                // The level and kind in every row, the danger as its own tag ("! level 31, 5 above you" lost
                // "rare elite").
                Dim("level " + LevelText(*creature)),
                tooHigh ? Warn(Acore::StringFormat("{} above you", creature->minlevel - player->GetLevel()))
                        : std::string(),
                // An elite near the character's level or above it is not one to fight alone: said on its own
                // row, where "all safe to solo" was read from a list that held two rare elites.
                (creature->rank == CREATURE_ELITE_ELITE || creature->rank == CREATURE_ELITE_RAREELITE
                        || creature->rank == CREATURE_ELITE_WORLDBOSS)
                    && creature->maxlevel + 5 >= player->GetLevel() ? Warn("elite: needs a group") : std::string(),
                Where(player, *first), rowDrop }))) });
    }

    // Asked inside a city ("any rares around here" in Orgrimmar): a city holds none, and the model then
    // guessed a zone. The zone around it, as the nearest spawns outside the city say, is looked at instead.
    if (rares.empty() && StringArgument(arguments, "zone").empty() && (zone->flags & AREA_FLAG_CAPITAL))
    {
        uint32 around = 0;
        float nearest = 0.0f;
        for (auto const& [entry, points] : CreatureSpawns())
            for (SpawnPoint const& point : points)
            {
                if (!OnPlayersLand(player, point.Map, point.X, point.Y))
                    continue;

                float const away = player->GetDistance(point.X, point.Y, point.Z);
                if (around && away >= nearest)
                    continue;

                uint32 const zoneId = sMapMgr->GetZoneId(PHASEMASK_NORMAL, point.Map, point.X, point.Y, point.Z);
                AreaTableEntry const* other = sAreaTableStore.LookupEntry(zoneId);
                if (other && zoneId != zone->ID && !(other->flags & AREA_FLAG_CAPITAL) && other->area_name[LOCALE_enUS])
                {
                    around = zoneId;
                    nearest = away;
                }
            }

        if (AreaTableEntry const* other = around ? sAreaTableStore.LookupEntry(around) : nullptr)
        {
            nlohmann::json wider = arguments;
            wider["zone"] = other->area_name[LOCALE_enUS];
            return Acore::StringFormat("No rare creature has a spawn point in {}, a city. The zone around it, {}, "
                "instead:\n", zone->area_name[LOCALE_enUS], other->area_name[LOCALE_enUS]) + RareSpawns(player, wider);
        }
    }

    if (rares.empty())
        return Acore::StringFormat("No rare creature has a spawn point in {}.", zone->area_name[LOCALE_enUS]);

    std::sort(rares.begin(), rares.end());
    std::string out = Acore::StringFormat("Rare creatures with a spawn point in {} ({}), {}. A rare "
        "is often not up: after a kill it takes hours to return. Each line already names its best own drops and "
        "whether they are an upgrade; there is no need to call loot_table for each. When you mention a drop, copy "
        "its [[item:ID]] marker; never shorten the item's name into plain words.\n",
        zone->area_name[LOCALE_enUS], rares.size(),
        nearHere ? "nearest to the character first, those more than three levels above it after the others"
                 : "closest to the character's level, NOT nearest first (each line has its own distance: do not "
                   "call the first one the nearest)");
    ListTotal = rares.size();
    // Where the verdicts go: in front of the list, so their rows come first in the answer too (rows are
    // shown in the order of the result, and after forty rares a verdict landed in the middle of them).
    std::size_t const listAt = out.size();
    for (std::size_t i = 0; i < std::min(rares.size(), MaxRaresListed); ++i)
        out += rares[i].Text;

    if (rares.size() > MaxRaresListed)
        out += Acore::StringFormat("- ({} more not listed)\n", rares.size() - MaxRaresListed);

    std::string verdicts;
    if (!nearHere && closestEntry && closestAll < 1.0e7f)
        verdicts += Acore::StringFormat("Nearest (worked out by the server): of all {} rares the nearest spawn point is "
            "that of {}, {:.0f} yards away. Call no other one the nearest.\n", rares.size(), NpcRef(closestEntry),
            closestAll);

    if (tooHighCount)
        verdicts += Acore::StringFormat("Verdict (worked out by the server): {} of the {} rares here {} more than three levels "
            "above the character (listed last): too dangerous to go for alone; \"elite\" ones need a group.{}\n",
            tooHighCount, rares.size(), tooHighCount == 1 ? "is" : "are",
            DisplayRow(Parts({ Warn(Acore::StringFormat("{} of {} too dangerous alone", tooHighCount, rares.size())),
                Dim("more than 3 levels above you") })));

    if (!anyUpgradeDrop && ItemScorer::Available())
        verdicts += "Verdict (worked out by the server): none of these rares has a drop of its own that is an upgrade for the "
               "character. (A rare also rolls on the shared table of greens for its level, which is not listed"
            + std::string(tooHighCount ? ": that is no reason to send the character at one above its level" : "") + ".)"
            + DisplayRow(Parts({ Warn("none of them drops an upgrade for you") })) + "\n";

    out.insert(listAt, verdicts);
    return out;
}

// ---------------------------------------------------------------------------------------------
// quest_chain
// ---------------------------------------------------------------------------------------------

// For every quest, the quests that follow it. The data links stages in three ways (the quest a
// reward dialog offers next, a "next quest" field, and a "previous quest" field on the follower),
// so all three are gathered here. Built once.
std::unordered_map<uint32, std::vector<uint32>> const& QuestFollowers()
{
    static std::unordered_map<uint32, std::vector<uint32>> const followers = []
    {
        std::unordered_map<uint32, std::vector<uint32>> out;
        auto const link = [&out](uint32 from, uint32 to)
        {
            if (!from || !to || from == to || !sObjectMgr->GetQuestTemplate(from))
                return;

            std::vector<uint32>& list = out[from];
            if (std::find(list.begin(), list.end(), to) == list.end())
                list.push_back(to);
        };

        for (auto const& [questId, quest] : sObjectMgr->GetQuestTemplates())
        {
            link(questId, quest->GetNextQuestInChain());
            link(questId, quest->GetNextQuestId());
            if (quest->GetPrevQuestId() > 0)
                link(static_cast<uint32>(quest->GetPrevQuestId()), questId);
        }

        return out;
    }();
    return followers;
}

std::unordered_map<uint32, std::vector<uint32>> const& QuestPredecessors()
{
    static std::unordered_map<uint32, std::vector<uint32>> const predecessors = []
    {
        std::unordered_map<uint32, std::vector<uint32>> out;
        for (auto const& [from, list] : QuestFollowers())
            for (uint32 const to : list)
                out[to].push_back(from);

        return out;
    }();
    return predecessors;
}

// Of several linked quests, the one this character is on or can do: a chain often has a copy per
// race, class or faction.
uint32 PickStage(Player* player, std::vector<uint32> const& candidates, std::unordered_set<uint32> const& seen)
{
    uint32 fallback = 0;
    uint32 other = 0;
    for (uint32 const questId : candidates)
    {
        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!quest || seen.count(questId))
            continue;

        if (player->GetQuestRewardStatus(questId) || player->GetQuestStatus(questId) != QUEST_STATUS_NONE)
            return questId;

        if (!fallback && player->SatisfyQuestRace(quest, false) && player->SatisfyQuestClass(quest, false))
            fallback = questId;

        if (!other)
            other = questId;
    }

    // A chain of another class, race or faction is still a chain: its stages are walked and each
    // says that it is not for this character, instead of the chain being cut off as "stands alone".
    return fallback ? fallback : other;
}

// Where the character stands on one stage. `done` and `open` tell the caller how to count it.
std::string QuestLevelText(Player* player, Quest const& quest)
{
    int32 const level = player ? player->GetQuestLevel(&quest) : quest.GetQuestLevel();
    return level > 0 ? std::to_string(level) : std::string("scales");
}

// True when the character has finished a quest that follows this one in its chain. The quest is
// then behind the character even if the server holds no record of it: the chain was entered by
// another start, or the stage was passed some other way.
bool LaterStageDone(Player* player, uint32 questId)
{
    std::vector<uint32> pending{ questId };
    std::vector<uint32> seen;
    while (!pending.empty() && seen.size() < 40)
    {
        uint32 const current = pending.back();
        pending.pop_back();
        if (std::find(seen.begin(), seen.end(), current) != seen.end())
            continue;

        seen.push_back(current);
        auto const followers = QuestFollowers().find(current);
        if (followers == QuestFollowers().end())
            continue;

        for (uint32 const next : followers->second)
        {
            if (player->GetQuestRewardStatus(next))
                return true;

            pending.push_back(next);
        }
    }

    return false;
}

QuestStage StageOf(Player* player, Quest const& quest)
{
    uint32 const id = quest.GetQuestId();
    if (player->GetQuestRewardStatus(id))
        return QuestStage::Done;

    switch (player->GetQuestStatus(id))
    {
        case QUEST_STATUS_COMPLETE:   return QuestStage::Ready;
        case QUEST_STATUS_INCOMPLETE: return QuestStage::InProgress;
        case QUEST_STATUS_FAILED:     return QuestStage::Failed;
        default:                      break;
    }

    if (LaterStageDone(player, id))
        return QuestStage::Done;

    if (!QuestEventRunning(quest))
        return QuestStage::EventAway;

    if (player->CanTakeQuest(&quest, false))
        return QuestStage::Available;

    if (!player->SatisfyQuestRace(&quest, false) || !player->SatisfyQuestClass(&quest, false))
        return QuestStage::WrongClass;

    if (quest.GetMinLevel() > player->GetLevel())
        return QuestStage::NeedsLevel;

    if (!player->SatisfyQuestPreviousQuest(&quest, false))
        return QuestStage::NeedsEarlier;

    return QuestStage::Other;
}

std::string StagePart(QuestStage stage, Quest const& quest)
{
    switch (stage)
    {
        case QuestStage::Done:         return Good("done");
        case QuestStage::Ready:        return Good("ready to hand in");
        case QuestStage::InProgress:   return Warn("in progress");
        case QuestStage::Failed:       return Bad("failed");
        case QuestStage::Available:    return Good("available");
        case QuestStage::WrongClass:   return NotForPart(ActivePlayer, quest);
        case QuestStage::NeedsLevel:   return Warn(Acore::StringFormat("needs level {}", quest.GetMinLevel()));
        case QuestStage::NeedsEarlier: return Warn("an earlier stage comes first");
        default:                       return Warn("not yet");
    }
}

// The same stage in words, for the model. `done`: nothing is left to do; `open`: it can be worked on now.
std::string StageStatus(Player* player, Quest const& quest, bool& done, bool& open)
{
    QuestStage const stage = StageOf(player, quest);
    done = stage == QuestStage::Done;
    open = InLog(stage) || stage == QuestStage::Available;
    switch (stage)
    {
        case QuestStage::Done:
            return player->GetQuestRewardStatus(quest.GetQuestId()) ? "done"
                                                                    : "done (a later stage of its chain is finished)";
        case QuestStage::Ready:        return "in the log, ready to hand in";
        case QuestStage::InProgress:   return "in the log, in progress";
        case QuestStage::Failed:       return "in the log, failed";
        case QuestStage::EventAway:    return "not available now: it belongs to " + EventWhen(quest.GetEventIdForQuest());
        case QuestStage::Available:
            return LacksStartItem(player, quest.GetQuestId())
                ? "not yet: it starts from " + ItemRef(QuestStartItem(quest.GetQuestId())) + ", which the character does "
                  "not have"
                : std::string("can be picked up now");
        case QuestStage::WrongClass:   return "not for this character's race or class" + QuestFor(quest);
        case QuestStage::NeedsLevel:   return Acore::StringFormat("not yet: needs level {}", quest.GetMinLevel());
        case QuestStage::NeedsEarlier: return "not yet: an earlier stage comes first";
        default:                       return "not available yet (another requirement: a skill, reputation or another quest)";
    }
}

std::string QuestChain(Player* player, std::string_view query)
{
    Quest const* asked = nullptr;
    uint32 id = 0;
    if (ParseIdQuery(query, id))
    {
        asked = sObjectMgr->GetQuestTemplate(id);
        if (!asked)
            return IdMiss("quest", id);
    }
    else
    {
        std::string const lowered = ToLower(query);
        if (lowered.size() < 3)
            return Miss("Give a quest id or at least three characters of the quest title.");

        std::vector<NameMatch> matches;
        for (auto const& [questId, quest] : sObjectMgr->GetQuestTemplates())
            if (!IsPlaceholderName(ToLower(quest->GetTitle())))
                MatchName(quest->GetTitle(), lowered, questId, matches);

        if (matches.empty())
            return NameMiss("quest", query);

        // Several quests can share a title; the one the character is on is the one meant.
        std::sort(matches.begin(), matches.end());
        std::vector<uint32> best;
        for (NameMatch const& match : matches)
            if (match.Rank == matches.front().Rank)
                best.push_back(match.Id);

        for (uint32 const questId : best)
            if (!asked && (player->GetQuestStatus(questId) != QUEST_STATUS_NONE
                    || player->GetQuestRewardStatus(questId)))
                asked = sObjectMgr->GetQuestTemplate(questId);

        if (!asked && best.size() > 1 && matches.front().Rank != 0)
        {
            best.resize(std::min<std::size_t>(best.size(), MaxSearchResults));
            return Miss(Acore::StringFormat("{} quests match \"{}\" equally; call again with the id of one: {}",
                matches.size(), query, QuestRefs(best)));
        }

        if (!asked)
            asked = sObjectMgr->GetQuestTemplate(PickStage(player, best, {}) ? PickStage(player, best, {}) : best[0]);
    }

    // Back to the first stage, then forward to the last.
    std::unordered_set<uint32> seen = { asked->GetQuestId() };
    std::vector<uint32> stages = { asked->GetQuestId() };
    auto const& predecessors = QuestPredecessors();
    auto const& followers = QuestFollowers();
    for (uint32 at = asked->GetQuestId(); stages.size() < MaxChainStages;)
    {
        auto const found = predecessors.find(at);
        at = found == predecessors.end() ? 0 : PickStage(player, found->second, seen);
        if (!at)
            break;

        seen.insert(at);
        stages.insert(stages.begin(), at);
    }

    std::string branches;
    for (uint32 at = asked->GetQuestId(); stages.size() < MaxChainStages;)
    {
        auto const found = followers.find(at);
        uint32 const next = found == followers.end() ? 0 : PickStage(player, found->second, seen);
        if (!next)
            break;

        // Other quests the same stage opens are side branches, not part of this line.
        std::vector<uint32> others;
        for (uint32 const other : found->second)
            if (other != next && !seen.count(other) && others.size() < 4)
                others.push_back(other);

        if (!others.empty())
            if (Quest const* from = sObjectMgr->GetQuestTemplate(at))
                branches += Acore::StringFormat("- finishing quest:{} {} also opens: {}\n", at, from->GetTitle(),
                    QuestRefs(others));

        seen.insert(next);
        stages.push_back(next);
        at = next;
    }

    if (stages.size() == 1)
        return Acore::StringFormat("quest:{} {} is not linked to an earlier or a later quest in the quest data; "
            "it stands alone. Use lookup_quest for its details.", asked->GetQuestId(), asked->GetTitle());

    std::string lines;
    std::size_t doneCount = 0;
    Quest const* nextUp = nullptr;
    for (std::size_t i = 0; i < stages.size(); ++i)
    {
        Quest const* quest = sObjectMgr->GetQuestTemplate(stages[i]);
        if (!quest)
            continue;

        bool done = false;
        bool open = false;
        std::string const status = StageStatus(player, *quest, done, open);
        doneCount += done;
        if (open && !nextUp)
            nextUp = quest;

        lines += Acore::StringFormat("{}. quest:{} {} (level {}) - {}{}{}\n", i + 1, stages[i], quest->GetTitle(),
            quest->GetQuestLevel() > 0 ? std::to_string(quest->GetQuestLevel()) : std::string("scales"), status,
            quest == asked ? " <- the quest asked about" : "",
            DisplayRow(Parts({ Acore::StringFormat("[[quest:{}]]", stages[i]),
                Dim(Acore::StringFormat("step {}", i + 1)),
                StagePart(StageOf(player, *quest), *quest) })));
    }

    std::string out = Acore::StringFormat("Quest chain around quest:{} {}: {} linked stages, the character has "
        "finished {}. Stages are joined by the links in the quest data; a chain can have branches that are not "
        "shown, so do not promise a final reward from this list.{}\n", asked->GetQuestId(), asked->GetTitle(),
        stages.size(), doneCount,
        stages.size() >= MaxChainStages ? " The chain is longer than shown; ask again from its last stage." : "");
    out += lines;
    if (nextUp)
    {
        bool const inLog = player->GetQuestStatus(nextUp->GetQuestId()) != QUEST_STATUS_NONE;
        uint32 const nextId = nextUp->GetQuestId();
        std::string const who = inLog
            ? JoinSources(QuestNpcs(sObjectMgr->GetCreatureQuestInvolvedRelationMap(), nextId),
                  QuestObjects(sObjectMgr->GetGOQuestInvolvedRelationMap(), nextId))
            : JoinSources(QuestNpcs(sObjectMgr->GetCreatureQuestRelationMap(), nextId),
                  QuestObjects(sObjectMgr->GetGOQuestRelationMap(), nextId));
        out += Acore::StringFormat("Next step for the character: quest:{} {}{}\n", nextId, nextUp->GetTitle(),
            who.empty() ? std::string() : Acore::StringFormat(" - {} {}", inLog ? "handed in to" : "given by", who));
    }
    else if (doneCount == stages.size())
        out += "The character has finished every stage shown.\n";

    if (!branches.empty())
        out += "Side branches:\n" + branches;

    return out;
}

// ---------------------------------------------------------------------------------------------
// zone_creatures, zone_info, lookup_spell
// ---------------------------------------------------------------------------------------------

char const* CreatureTypeName(uint32 type)
{
    switch (type)
    {
        case CREATURE_TYPE_BEAST:      return "beast";
        case CREATURE_TYPE_DRAGONKIN:  return "dragonkin";
        case CREATURE_TYPE_DEMON:      return "demon";
        case CREATURE_TYPE_ELEMENTAL:  return "elemental";
        case CREATURE_TYPE_GIANT:      return "giant";
        case CREATURE_TYPE_UNDEAD:     return "undead";
        case CREATURE_TYPE_HUMANOID:   return "humanoid";
        case CREATURE_TYPE_MECHANICAL: return "mechanical";
        default:                       return "creature";
    }
}

// "Cat, ferocity pet, eats meat and fish" for a creature a hunter can tame.
std::string PetText(CreatureTemplate const& creature)
{
    CreatureFamilyEntry const* family = sCreatureFamilyStore.LookupEntry(creature.family);
    if (!family || !family->Name[LOCALE_enUS])
        return {};

    static char const* const foods[] = { "meat", "fish", "cheese", "bread", "fungus", "fruit", "raw meat", "raw fish" };
    std::string diet;
    for (uint32 i = 0; i < std::size(foods); ++i)
        if (family->petFoodMask & (1u << i))
            diet += (diet.empty() ? "" : ", ") + std::string(foods[i]);

    char const* const talents = family->petTalentType == 0 ? "ferocity" : family->petTalentType == 1 ? "tenacity"
                              : family->petTalentType == 2 ? "cunning" : "";
    return Acore::StringFormat("{}{}{}", family->Name[LOCALE_enUS],
        *talents ? Acore::StringFormat(", {} pet", talents) : std::string(),
        diet.empty() ? std::string() : ", eats " + diet);
}

// The zones on the player's continent where a pet family lives, nearest first: said when the zone
// asked about has none, so the model does not name zones from memory.
std::string FamilyElsewhere(Player* player, std::string const& family)
{
    struct Home
    {
        float  Distance = 1.0e9f;
        uint32 Low = 255;
        uint32 High = 0;
    };

    std::map<uint32, Home> homes;
    for (auto const& [entry, points] : CreatureSpawns())
    {
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
        if (!creature || !creature->IsTameable(true)
            || ToLower(PetText(*creature)).compare(0, family.size(), family) != 0)
            continue;

        for (SpawnPoint const& point : points)
        {
            if (!OnPlayersLand(player, point.Map, point.X, point.Y))
                continue;

            uint32 zoneId = 0;
            uint32 areaId = 0;
            sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, point.Map, point.X, point.Y, point.Z);
            if (AreaName(zoneId).empty())
                continue;

            Home& home = homes[zoneId];
            home.Distance = std::min(home.Distance, player->GetDistance(point.X, point.Y, point.Z));
            home.Low = std::min<uint32>(home.Low, creature->minlevel);
            home.High = std::max<uint32>(home.High, creature->maxlevel);
        }
    }

    std::vector<std::pair<float, uint32>> nearest;
    for (auto const& [zoneId, home] : homes)
        nearest.push_back({ home.Distance, zoneId });

    std::sort(nearest.begin(), nearest.end());
    std::string out;
    for (std::size_t i = 0; i < std::min<std::size_t>(nearest.size(), 4); ++i)
    {
        Home const& home = homes[nearest[i].second];
        out += Acore::StringFormat("{}{} (level {}-{}, {:.0f} yards away)", i ? ", " : "", AreaName(nearest[i].second),
            home.Low, home.High, home.Distance);
    }

    return out.empty() ? " No zone of this continent has that family either."
                       : " Zones of this continent that do have it, nearest first: " + out
                             + ". Name only these; call this tool again with one of them for the creatures.";
}

std::string ZoneCreatures(Player* player, nlohmann::json const& arguments)
{
    std::string problem;
    AreaTableEntry const* zone = ZoneArgument(player, arguments, problem);
    if (!zone)
        return problem;

    uint32 const minLevel = UIntArgument(arguments, "min_level", 0);
    uint32 const maxLevel = UIntArgument(arguments, "max_level", 0);
    bool const tameable = BoolArgument(arguments, "tameable");
    std::string const family = ToLower(Trim(StringArgument(arguments, "family")));
    FactionTemplateEntry const* playerFaction = player->GetFactionTemplateEntry();

    struct Row
    {
        uint32      Level = 0;
        std::string Text;

        bool operator<(Row const& other) const { return std::tie(Level, Text) < std::tie(other.Level, other.Text); }
    };

    // Asked about where the character stands ("what is around me", "what can I grind here"), the
    // list is nearest first and each entry points at its nearest spawn. For a zone named in the
    // question or a level range it is by level.
    bool const nearHere = Trim(StringArgument(arguments, "zone")).empty() && !minLevel && !maxLevel
        && zone->mapid == player->GetMapId();
    // A zone named with nothing else asked ("what lives in Borean Tundra"): what it has most of first.
    bool const common = !nearHere && !minLevel && !maxLevel && !tameable && family.empty();

    std::vector<Row> rows;
    std::size_t fitting = 0; // kinds near the character's level
    for (auto const& [entry, points] : CreatureSpawns())
    {
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
        if (!creature || creature->npcflag || creature->type == CREATURE_TYPE_CRITTER
            || creature->type == CREATURE_TYPE_TOTEM || creature->type == CREATURE_TYPE_NON_COMBAT_PET
            || creature->type == CREATURE_TYPE_GAS_CLOUD || IsPlaceholderNpc(creature->Name)
            || (creature->flags_extra & CREATURE_FLAG_EXTRA_TRIGGER) || creature->Name.find("Invisible") != std::string::npos
            || creature->Name.find('[') != std::string::npos
            // Training dummies and archery targets: nothing to kill (the dummy's script, or a thing that
            // cannot be selected).
            || sObjectMgr->GetScriptName(creature->ScriptID).find("dummy") != std::string::npos
            || (creature->unit_flags & UNIT_FLAG_NOT_SELECTABLE))
            continue;

        if ((maxLevel && creature->minlevel > maxLevel) || (minLevel && creature->maxlevel < minLevel))
            continue;

        // What can be fought: everything not on the player's own side.
        FactionTemplateEntry const* faction = sFactionTemplateStore.LookupEntry(creature->faction);
        if (faction && playerFaction && faction->IsFriendlyTo(*playerFaction))
            continue;

        // A town's guards are neutral on paper, far above the zone's level, and nothing to hunt.
        if ((creature->flags_extra & CREATURE_FLAG_EXTRA_GUARD)
            || (faction && playerFaction && !faction->IsHostileTo(*playerFaction) && !creature->IsTameable(true)
                && creature->minlevel > player->GetLevel() + 10))
            continue;

        bool const canTame = creature->IsTameable(player->CanTameExoticPets());
        // What a hunter's pet it would make is said to a hunter, or when the question was about taming:
        // a mage was told a boar is "tameable, worth a look".
        std::string const pet = creature->IsTameable(true) && (player->getClass() == CLASS_HUNTER || tameable
                                                                || !family.empty())
            ? PetText(*creature) : std::string();
        if (tameable && !creature->IsTameable(true))
            continue;

        if (!family.empty() && ToLower(pet).compare(0, family.size(), family) != 0)
            continue;

        std::map<std::string, uint32> areas;
        std::map<std::string, SpawnPoint> places; // one spawn point of each area, to point at
        std::size_t count = 0;
        std::string area;
        SpawnPoint const* nearestPoint = nullptr;
        float nearestDistance = 1.0e9f;
        for (SpawnPoint const& point : points)
            if (IsInZone(*zone, point, &area))
            {
                std::string const name = area.empty() ? std::string(zone->area_name[LOCALE_enUS]) : area;
                ++count;
                ++areas[name];
                places.emplace(name, point);
                if (nearHere && OnPlayersLand(player, point.Map, point.X, point.Y))
                    if (float const distance = player->GetDistance(point.X, point.Y, point.Z); distance < nearestDistance)
                    {
                        nearestDistance = distance;
                        nearestPoint = &point;
                    }
            }

        if (!count)
            continue;

        // Something to fight for experience: within five levels below and three above.
        if (creature->maxlevel + 5 >= player->GetLevel() && creature->minlevel <= player->GetLevel() + 3)
            ++fitting;

        auto const busiest = std::max_element(areas.begin(), areas.end(),
            [](auto const& a, auto const& b) { return a.second < b.second; });
        // With a level range asked for, lowest first; otherwise what fits the character best first.
        uint32 const fit = creature->minlevel > player->GetLevel() ? creature->minlevel - player->GetLevel()
                                                                   : player->GetLevel() - creature->minlevel;
        // Around the character ("what is worth killing"): what is within three levels first, then the
        // lower ones, and what is more than three levels above last, each group nearest first.
        uint32 const band = creature->minlevel > player->GetLevel() + 3 ? 2u
            : creature->maxlevel + 3 >= player->GetLevel() ? 0u : 1u;
        rows.push_back({ nearestPoint ? band * 1000000u + static_cast<uint32>(nearestDistance)
                             : minLevel || maxLevel ? creature->minlevel
                             : common ? 1000000 - static_cast<uint32>(std::min<std::size_t>(count, 1000000)) : fit,
            Acore::StringFormat("- {} - level {}, {}{}, {} spawn points, most in {}{}",
            NpcRef(entry), LevelText(*creature) + LevelVersus(player, creature->minlevel, creature->maxlevel),
            CreatureTypeName(creature->type),
            pet.empty() ? std::string()
                        : Acore::StringFormat(" (tameable{}: {})", canTame ? "" : " only with exotic pets", pet),
            count, busiest->first + ZoneCoordinates(zone->ID, places[busiest->first].X, places[busiest->first].Y),
            nearestPoint ? "; the nearest one" + DistanceText(player, *nearestPoint) : std::string())
            // A question about pets needs the creature and where it is: the level and, when a family
            // was asked for, the family are left out. The place is one link that shows its name.
            + DisplayRow(Parts({ nearestPoint ? Waypoint(player, *nearestPoint) : std::string(),
                  Acore::StringFormat("[[npc:{}]]", entry),
                  tameable || !family.empty() ? std::string()
                      : creature->minlevel > player->GetLevel() + 3
                          ? Warn(Acore::StringFormat("level {}, {} above you", LevelText(*creature),
                                creature->minlevel - player->GetLevel()))
                          : Dim("level " + LevelText(*creature)),
                  tameable || !family.empty() ? std::string()
                      : (creature->rank == CREATURE_ELITE_ELITE || creature->rank == CREATURE_ELITE_RAREELITE
                              || creature->rank == CREATURE_ELITE_WORLDBOSS)
                          && creature->maxlevel + 5 >= player->GetLevel() ? Warn("elite: needs a group") : std::string(),
                  pet.empty() || !family.empty() ? std::string() : Dim(pet.substr(0, pet.find(','))),
                  nearestPoint ? std::string()
                      : LabelledPlace(zone->ID, places[busiest->first].X, places[busiest->first].Y, busiest->first) }))
            + "\n" });
    }

    std::string const range = minLevel || maxLevel
        ? Acore::StringFormat(" of level {} to {}", minLevel ? std::to_string(minLevel) : std::string("1"),
              maxLevel ? std::to_string(maxLevel) : std::string("any"))
        : std::string();
    if (rows.empty() && (minLevel || maxLevel))
    {
        // None of that level: the creatures the zone does have, and say so.
        nlohmann::json wider = arguments;
        wider.erase("min_level");
        wider.erase("max_level");
        return Acore::StringFormat("No creature{} has a spawn point in {}. Say that; these are the ones there, "
            "whatever their level:\n", range, zone->area_name[LOCALE_enUS]) + ZoneCreatures(player, wider);
    }

    if (rows.empty())
        return Acore::StringFormat("No {}creature{} that the character can fight has a spawn point in {}{}. Every "
            "spawn in the zone was checked.{}", tameable ? "tameable " : "", range, zone->area_name[LOCALE_enUS],
            family.empty() ? std::string() : " for pet family \"" + family + "\"",
            family.empty() ? std::string() : FamilyElsewhere(player, family));

    std::sort(rows.begin(), rows.end());
    std::string out = Acore::StringFormat("Creatures{} in {} that the character can fight ({} kinds{}, {} first; "
        "the character is level {}). Use loot_table for what one drops.\n", range,
        zone->area_name[LOCALE_enUS], rows.size(),
        fitting && nearHere ? Acore::StringFormat(", {} of them near the character's level", fitting) : std::string(),
        nearHere ? "those within three levels of the character first, then lower ones, those more than three "
                   "levels above it last; nearest within each group"
                 : minLevel || maxLevel ? "lowest level" : common ? "most common"
                                                                  : "closest to the character's level",
        player->GetLevel());
    // Near the character the list is read as "what is worth fighting": the kinds near its level, listed first.
    ListTotal = fitting && nearHere ? fitting : rows.size();
    std::size_t const creaturesAt = out.size(); // where a verdict that stands over the list goes
    for (std::size_t i = 0; i < std::min(rows.size(), MaxZoneCreatures); ++i)
        out += rows[i].Text;

    if (rows.size() > MaxZoneCreatures)
        out += Acore::StringFormat("- ({} more; narrow with min_level and max_level)\n",
            rows.size() - MaxZoneCreatures);

    if (fitting && nearHere)
        out += Acore::StringFormat("Verdict (worked out by the server): {} kinds here are near the character's level {} "
            "(listed first): those are the ones worth fighting for experience.\n", fitting, player->GetLevel());

    if (!fitting && !minLevel && !maxLevel && !tameable && family.empty())
    {
        // The entries the verdict says not to show lose their handles: with handles the model showed them.
        for (std::size_t tag = out.find(RowTag, creaturesAt); tag != std::string::npos; tag = out.find(RowTag, tag))
            out.erase(tag, std::min(out.find('\n', tag), out.size()) - tag);

        out.insert(creaturesAt, Acore::StringFormat("Verdict (worked out by the server): nothing in {} is near the "
            "character's level {} (within five below and three above), so nothing here is worth fighting for "
            "experience. Say that, show none of the entries below (they have no handle), then call zone_info with "
            "the character's level and name a zone that fits.{}\n", zone->area_name[LOCALE_enUS], player->GetLevel(),
            DisplayRow(Parts({ Warn(Acore::StringFormat("nothing here is near level {}", player->GetLevel())),
                Dim("not worth fighting for experience") }))));
    }

    return out;
}

// The level range of every zone that has one, from the levels the game gives its areas. Built once.
struct ZoneLevels
{
    uint32 Min = 0;
    uint32 Max = 0;
};

// The level range of each zone, worked out from the game's data and nothing else:
//  - the levels the game gives the zone's areas, without the few that stand apart (an island, a raid's
//    grounds or a daily corner four or more levels off, in under 15 in 100 of the areas: Alcaz Island 61
//    made Dustwallow Marsh "35 to 61");
//  - averaged with the levels of the hostile creatures spawned in the zone, between the 15th and the
//    95th in 100 of them.
// A zone whose lowest area is level 6 or under is where characters start: it begins at 1. Measured
// against the ranges players know from the map (the LibTourist table the Cromulent addon shows), this
// is within one level at both ends for 48 of 62 zones and within two for 52; the areas alone for 41.
std::map<uint32, ZoneLevels> const& AllZoneLevels()
{
    static std::map<uint32, ZoneLevels> const levels = []
    {
        constexpr uint32 ApartBy = 4;         // levels between a group of areas and the rest
        constexpr std::size_t ApartShare = 15; // in 100: the most areas such a group may hold
        constexpr std::size_t MinCreatures = 20;
        std::map<uint32, std::vector<uint32>> areas;
        for (uint32 i = 0; i < sAreaTableStore.GetNumRows(); ++i)
        {
            AreaTableEntry const* area = sAreaTableStore.LookupEntry(i);
            if (!area || area->area_level <= 0 || !IsOpenWorldMap(area->mapid))
                continue;

            areas[area->zone ? area->zone : area->ID].push_back(static_cast<uint32>(area->area_level));
        }

        // Hostile creatures of ordinary rank, by the zone they are spawned in.
        std::map<uint32, std::vector<uint32>> creatures;
        for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
        {
            if (!IsOpenWorldMap(data.mapid))
                continue;

            CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(data.id);
            if (!creature || creature->npcflag || creature->type == CREATURE_TYPE_CRITTER
                || creature->rank != CREATURE_ELITE_NORMAL || (creature->flags_extra & CREATURE_FLAG_EXTRA_TRIGGER)
                || creature->maxlevel <= 1)
                continue;

            FactionTemplateEntry const* faction = sFactionTemplateStore.LookupEntry(creature->faction);
            if (!faction || !faction->IsHostileToPlayers())
                continue;

            creatures[sMapMgr->GetZoneId(PHASEMASK_NORMAL, data.mapid, data.posX, data.posY, data.posZ)].push_back(
                (creature->minlevel + creature->maxlevel) / 2);
        }

        std::map<uint32, ZoneLevels> out;
        for (auto& [zoneId, list] : areas)
        {
            std::sort(list.begin(), list.end());
            std::size_t const most = std::max<std::size_t>(1, list.size() * ApartShare / 100);
            std::size_t first = 0;
            std::size_t last = list.size(); // one past the end
            // From the top, then from the bottom: a few areas at one level, far from the next level.
            while (last - first > 3)
            {
                std::size_t group = last;
                while (group > first && list[group - 1] == list[last - 1])
                    --group;

                if (group == first || list[last - 1] - list[group - 1] < ApartBy || last - group > most)
                    break;

                last = group;
            }

            while (last - first > 3)
            {
                std::size_t group = first;
                while (group < last && list[group] == list[first])
                    ++group;

                if (group == last || list[group] - list[first] < ApartBy || group - first > most)
                    break;

                first = group;
            }

            uint32 low = list[first];
            uint32 high = list[last - 1];
            if (auto found = creatures.find(zoneId); found != creatures.end() && found->second.size() >= MinCreatures)
            {
                std::vector<uint32>& spawned = found->second;
                std::sort(spawned.begin(), spawned.end());
                low = (low + spawned[(spawned.size() - 1) * 15 / 100]) / 2;        // rounded down
                high = (high + spawned[(spawned.size() - 1) * 95 / 100] + 1) / 2;  // rounded up
            }

            out[zoneId] = { low <= 6 ? 1u : low, std::max(high, low) };
        }

        return out;
    }();
    return levels;
}

bool FarAboveLevel(uint32 map, float x, float y, float z, uint32 level)
{
    std::map<uint32, ZoneLevels> const& levels = AllZoneLevels();
    auto const found = levels.find(sMapMgr->GetZoneId(PHASEMASK_NORMAL, map, x, y, z));
    return found != levels.end() && found->second.Min > 6 && found->second.Min > level + 10;
}

using ZoneQuestLevels = std::unordered_map<uint32, std::vector<int32>>;
ZoneQuestLevels QuestsGivenBySide(bool alliance);

// The levels of the quests given in each zone by NPCs standing there, for any class: a quest of one
// class (the death knights' Scarlet Enclave, the druids' Moonglade), of a holiday or of a profession
// is not what one goes to a zone to level on. A sea, a subzone listed as a zone or a raid's grounds
// has none. A level below 1 is a quest that takes the character's own level. Built once.
ZoneQuestLevels const& QuestsGivenByZone(bool alliance)
{
    static ZoneQuestLevels const both[2] = { QuestsGivenBySide(false), QuestsGivenBySide(true) };
    return both[alliance ? 1 : 0];
}

ZoneQuestLevels QuestsGivenBySide(bool alliance)
{
    {
        ZoneQuestLevels out;
        std::unordered_map<uint32, uint32> zoneOf; // creature entry -> zone of its first spawn
        for (auto const& [entry, points] : CreatureSpawns())
            if (!points.empty() && IsOpenWorldMap(points.front().Map))
                zoneOf[entry] = sMapMgr->GetZoneId(PHASEMASK_NORMAL, points.front().Map, points.front().X,
                    points.front().Y, points.front().Z);

        for (auto const& [giver, questId] : *sObjectMgr->GetCreatureQuestRelationMap())
            if (auto const zone = zoneOf.find(giver); zone != zoneOf.end())
                if (CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(giver);
                    creature && !HostileToSide(creature->faction, alliance))
                    if (Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
                        quest && !quest->GetRequiredClasses() && quest->GetZoneOrSort() >= 0)
                        out[zone->second].push_back(quest->GetQuestLevel());

        return out;
    }
}

char const* TerritoryName(AreaTableEntry const& zone)
{
    return zone.team == AREATEAM_ALLY ? "Alliance territory" : zone.team == AREATEAM_HORDE ? "Horde territory"
                                                                                           : "contested";
}

// A point inside a named part of a zone (a town, a camp), to point at: areas have no position of
// their own, so it is where its creatures stand, an NPC with a service by preference, nearest to
// the middle of them all. Worked out once for each area.
bool AreaPoint(AreaTableEntry const& area, SpawnPoint& out);

bool InTown(AreaTableEntry const& town, CreatureData const& data)
{
    uint32 zoneId = 0;
    uint32 areaId = 0;
    sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, data.mapid, data.posX, data.posY, data.posZ);
    if (areaId == town.ID)
        return true;

    SpawnPoint middle;
    return AreaPoint(town, middle) && middle.Map == data.mapid
        && std::hypot(middle.X - data.posX, middle.Y - data.posY) < 200.0f;
}

bool AreaPoint(AreaTableEntry const& area, SpawnPoint& out)
{
    static std::map<uint32, std::pair<bool, SpawnPoint>> known;
    if (auto const found = known.find(area.ID); found != known.end())
    {
        out = found->second.second;
        return found->second.first;
    }

    struct Spot
    {
        SpawnPoint Point;
        bool       Service;
    };

    std::vector<Spot> spots;
    float sumX = 0.0f;
    float sumY = 0.0f;
    for (auto const& [entry, points] : CreatureSpawns())
    {
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
        if (!creature)
            continue;

        for (SpawnPoint const& point : points)
        {
            if (point.Map != area.mapid || !MayBeInZone(area.zone, point.X, point.Y))
                continue;

            uint32 zoneId = 0;
            uint32 areaId = 0;
            sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, point.Map, point.X, point.Y, point.Z);
            if (areaId != area.ID)
                continue;

            spots.push_back({ point, creature->npcflag != 0 });
            sumX += point.X;
            sumY += point.Y;
        }
    }

    bool const anyService = std::any_of(spots.begin(), spots.end(), [](Spot const& spot) { return spot.Service; });
    float best = 1.0e30f;
    for (Spot const& spot : spots)
    {
        if (anyService && !spot.Service)
            continue;

        float const dx = spot.Point.X - sumX / spots.size();
        float const dy = spot.Point.Y - sumY / spots.size();
        if (dx * dx + dy * dy < best)
        {
            best = dx * dx + dy * dy;
            out = spot.Point;
        }
    }

    known[area.ID] = { !spots.empty(), out };
    return !spots.empty();
}

std::string ZoneInfoOf(Player* player, nlohmann::json const& arguments);
uint32 LevelInQuestion();

// A holiday asked about by name: whether it runs now, when it starts and how long it lasts, from the
// server's event data. "How long does Brewfest last" was answered "not in this server's data" or from memory
// with invented dates; "what can I do during X" had nothing to go on.
std::string HolidayFacts(HolidayMatch const& holiday)
{
    GameEventMgr::GameEventDataMap const& events = sGameEventMgr->GetEventMap();
    uint16 const event = holiday.Events.front();
    if (!event || event >= events.size())
        return {};

    GameEventData const& data = events[event];
    bool const running = sGameEventMgr->IsActiveEvent(event);
    uint32 const days = (data.Length + 720) / 1440;
    std::string const length = !data.Length ? std::string()
        : days >= 1 ? Acore::StringFormat("{} day{}", days, days == 1 ? "" : "s")
                    : Acore::StringFormat("{} hours", std::max<uint32>(1, data.Length / 60));
    std::string when;
    if (!running)
    {
        time_t const seconds = EventStartsIn(data);
        when = !seconds ? std::string()
            : seconds < 2 * DAY ? Acore::StringFormat("it starts in {} hours", std::max<time_t>(1, seconds / HOUR))
                                : Acore::StringFormat("it starts in {} days", seconds / DAY);
    }

    std::string const row = Acore::StringFormat("{} is {}{}{}.", holiday.Name,
        running ? Good("running now") : Warn("not running now"),
        when.empty() ? std::string() : " (" + when + ")",
        length.empty() ? std::string() : "; it lasts " + length);
    // Its quests, the lowest level first: "what can I do during X" and "quests for X" had nothing to go on.
    std::vector<Quest const*> quests;
    for (auto const& [questId, quest] : sObjectMgr->GetQuestTemplates())
        if (uint16 const of = quest->GetEventIdForQuest();
            of && std::find(holiday.Events.begin(), holiday.Events.end(), of) != holiday.Events.end()
            && !IsPlaceholderName(ToLower(quest->GetTitle())))
            quests.push_back(quest);

    std::sort(quests.begin(), quests.end(), [](Quest const* a, Quest const* b)
    {
        return a->GetQuestLevel() != b->GetQuestLevel() ? a->GetQuestLevel() < b->GetQuestLevel()
                                                        : a->GetQuestId() < b->GetQuestId();
    });
    constexpr std::size_t MaxHolidayQuests = 8;
    std::string list;
    std::set<std::string> titles;
    for (Quest const* quest : quests)
    {
        // One of each title: a holiday quest exists once for each side or city.
        if (!titles.insert(quest->GetTitle()).second || titles.size() > MaxHolidayQuests)
            continue;

        // What it gives, in the row: "what does Brewfest give" got quest titles and nothing they pay.
        std::string gives;
        for (uint32 const item : quest->RewardItemId)
            if (item && gives.empty() && sObjectMgr->GetItemTemplate(item))
                gives = Acore::StringFormat(" gives [[item:{}]]", item);

        for (uint32 const item : quest->RewardChoiceItemId)
            if (item && gives.empty() && sObjectMgr->GetItemTemplate(item))
                gives = Acore::StringFormat(" gives a choice, among them [[item:{}]]", item);

        list += Acore::StringFormat("- quest:{} {} (level {}{}){}", quest->GetQuestId(), quest->GetTitle(),
                quest->GetQuestLevel(), quest->IsDaily() ? ", daily" : "",
                gives.empty() ? std::string(" - no item reward") : " - rewards an item (in its entry)")
            + DisplayRow(Acore::StringFormat("[[quest:{}]]{}{}.", quest->GetQuestId(),
                  quest->IsDaily() ? " (" + Dim("daily") + ")" : std::string(), gives)) + "\n";
    }

    std::size_t distinct = 0;
    {
        std::set<std::string> all;
        for (Quest const* quest : quests)
            all.insert(quest->GetTitle());

        distinct = all.size();
    }

    return Acore::StringFormat("Verdict (worked out by the server): the holiday {} is {}{}{}.{}\n"
            "For what it offers: find with kind items and holiday \"{}\" lists what its vendors sell and its quests "
            "give; nearby with a name finds its NPCs while it runs. Its quests and places are only in the world "
            "while it runs.\n", holiday.Name, running ? "running now" : "NOT running now",
            when.empty() ? std::string() : " (" + when + ")", length.empty() ? std::string() : "; it lasts " + length,
            DisplayRow(row), holiday.Name)
        + (list.empty() ? std::string("No quest of this holiday is in the server's data.\n")
            : Acore::StringFormat("Its quests ({} by title{}; explain with kind quest for one of them):\n", distinct,
                  distinct > MaxHolidayQuests ? Acore::StringFormat(", the first {} by level", MaxHolidayQuests) : std::string())
              + list);
}

std::string ZoneInfo(Player* player, nlohmann::json const& arguments)
{
    // A holiday given as the "zone" ("where do I go for Day of the Dead"): its facts, not "no such zone".
    if (std::string const asked = StringArgument(arguments, "zone"); !asked.empty() && !FindZone(asked) && !FindArea(asked))
        if (HolidayMatch const holiday = FindHoliday(asked); !holiday.Events.empty())
            if (std::string const facts = HolidayFacts(holiday); !facts.empty())
                return facts;

    return ZoneInfoOf(player, arguments);
}

std::string ZoneInfoOf(Player* player, nlohmann::json const& arguments)
{

    std::map<uint32, ZoneLevels> const& levels = AllZoneLevels();
    uint32 const wantedLevel = UIntArgument(arguments, "level", 0);
    bool const alliance = player->GetTeamId() == TEAM_ALLIANCE;
    auto const fits = [&](uint32 level)
    {
        // Zones whose levels are around `level` and that are not the other side's home ground.
        std::vector<std::pair<uint32, std::string>> found;
        std::pair<float, std::string> nearestZone{ 0.0f, std::string() }; // distance, its line
        bool standsInOne = false;
        // The asker's own level, give or take one ("where should I level next" is asked with the next
        // level as often as with the present one): then its place counts.
        bool const own = level + 1 >= player->GetLevel() && level <= player->GetLevel() + 1;
        // The top of the zone the character stands in, when that zone still fits its level: zones that
        // end no higher are no place to move on to (another starting zone for a level 9 in Durotar).
        uint32 stayMax = 0;
        if (auto const mine = levels.find(player->GetZoneId());
            own && mine != levels.end() && mine->second.Max >= level && (mine->second.Min <= level || mine->second.Min <= 6))
        {
            // A very wide range comes from a raid or a high-level corner (Feralas 41 to 60): its top says
            // little, so a dozen levels past its bottom stand for it. Feralas still fits a level 44, and
            // Azshara 10000 yards off was named instead.
            uint32 const top = std::min<uint32>(mine->second.Max, mine->second.Min + 12);
            if (top >= level)
                stayMax = top;
        }

        std::map<std::string, std::string> reasons; // by line: why a zone is the first for the asker
        for (auto const& [zoneId, range] : levels)
        {
            AreaTableEntry const* zone = sAreaTableStore.LookupEntry(zoneId);
            // A starting zone's lowest area is level 5 or so in the data, but it is where a level 1 begins.
            // For the asker a zone that opens within two levels is listed too: it is where to go next.
            // A capital city (Orgrimmar "levels 10 to 10") is no place to level in.
            if (!zone || zone->zone || !zone->area_name[LOCALE_enUS] || (zone->flags & AREA_FLAG_CAPITAL)
                || (range.Min > level + (own ? 2u : 0u) && range.Min > 6)
                || range.Max < level || zone->team == (alliance ? AREATEAM_HORDE : AREATEAM_ALLY))
                continue;

            // Somewhere to quest for this side: a handful of quests are given there by NPCs that deal with it.
            // Quests of about the zone's own levels: Moonglade's few are for level 55 and up, while its
            // creatures put it at 37 to 48.
            auto const quests = QuestsGivenByZone(alliance).find(zoneId);
            if (quests == QuestsGivenByZone(alliance).end()
                || std::count_if(quests->second.begin(), quests->second.end(), [&range](int32 questLevel)
                   {
                       return questLevel < 1 || (questLevel + 3 >= int32(range.Min) && questLevel <= int32(range.Max) + 3);
                   }) < 5)
                continue;

            // The character's own continent first, then by level. A zone has no link of its own
            // kind: its row is a place link to the middle of its map that shows the zone's name.
            float midX = 50.0f, midY = 50.0f;
            ZoneToMap(midX, midY, zoneId);
            bool const here = Landmass(zone->mapid, midX, midY)
                == Landmass(player->GetMapId(), player->GetPositionX(), player->GetPositionY());
            std::string const continent = LandName(zone->mapid, midX, midY);
            // Best fit first. For someone else: the middle of the zone's levels closest to the level
            // asked about. For the asker: a zone it is in the lower part of (a quarter into its range),
            // since that is one to grow into; the zone it stands in comes first while it still fits, and
            // zones that end no higher than that one go behind the rest. A zone whose range is very wide
            // (it holds a raid or a high-level corner) says little and goes last.
            bool const current = zoneId == player->GetZoneId();
            bool const sibling = stayMax && !current && range.Max <= stayMax;
            // Four times the distance from the level to the point aimed at, so the numbers stay whole.
            uint32 const aim = own ? 3 * range.Min + range.Max : 2 * (range.Min + range.Max);
            uint32 const order = current && stayMax ? 0u
                : 1u + (here && own ? 0u : own ? 10000u : 0u)
                    + (aim > 4 * level ? aim - 4 * level : 4 * level - aim)
                    + (sibling ? 500u : 0u)
                    + (range.Max - range.Min > 15 ? 1000u : 0u);
            // How far the middle of its map is, so that "closest" is not a guess.
            float cx = 50.0f, cy = 50.0f;
            ZoneToMap(cx, cy, zoneId);
            // Asked for another level than the asker's ("what zone should a level 25 go to"), it is
            // about someone else: no distance from the asker, and no "nearest".
            float const away = own && here && !current && (cx != 50.0f || cy != 50.0f)
                ? std::hypot(cx - player->GetPositionX(), cy - player->GetPositionY()) : 0.0f;
            // Listed first for the asker, it is said why: only "room to grow" when that is so.
            std::string const reason = 2 * level <= range.Min + range.Max
                ? Acore::StringFormat("is listed first: level {} is in the lower part of its range, so there is room to "
                      "grow there", level)
                : range.Max <= level + 1
                    ? Acore::StringFormat("is listed first only because it is on the land the character is on: level {} "
                          "is the top of its range, so little is left there and the zones after it, on other lands, "
                          "are where to go next", level)
                    : Acore::StringFormat("is listed first: its range holds level {}, with levels left above it up to "
                          "{}", level, range.Max);
            found.emplace_back(order, Acore::StringFormat("- {} - levels {} to {}, {}, {}{}{}{}{}\n",
                zone->area_name[LOCALE_enUS], range.Min, range.Max, TerritoryName(*zone), continent,
                here ? " (the continent the character is on)" : "",
                current ? "; the character is in this zone now" : "",
                away > 0.0f ? Acore::StringFormat("; its middle is about {:.0f} yards away", away) : std::string(),
                // "<Feralas> is for levels 41-49, on Kalimdor." The territory only when it is one side's.
                DisplayRow(Acore::StringFormat("[[loc:{}:50.0:50.0:{}]] is for levels {}-{}{}{}.", zoneId,
                    CleanName(zone->area_name[LOCALE_enUS], MaxPlaceLabelBytes), range.Min, range.Max,
                    zone->team == AREATEAM_ALLY || zone->team == AREATEAM_HORDE ? std::string(", ") + TerritoryName(*zone) : std::string(),
                    current ? std::string(" (you are here)") : here ? std::string() : ", on " + continent))));
            reasons[found.back().second] = reason;
            if (away > 0.0f && (nearestZone.first == 0.0f || away < nearestZone.first))
                nearestZone = { away, found.back().second };

            // Standing in one of the listed zones: that one is the nearest, no other is to be called so.
            standsInOne = standsInOne || (current && own);
        }

        std::sort(found.begin(), found.end());
        std::string out;
        bool nextSaid = false;
        for (std::size_t i = 0; i < found.size(); ++i)
        {
            // The first is the best fit; the server says so, and which one is the nearest.
            std::string line = found[i].second;
            bool const standsHere = line.find("the character is in this zone now") != std::string::npos;
            // The zone the character stands in, when it fits, is named as such; the best fit among the
            // others is where to move on to (whether quests are left where it stands is not known here).
            bool const firstOther = !standsHere && !nextSaid && found[i].first < 500;
            nextSaid = nextSaid || firstOther;
            std::string remark = standsHere && stayMax
                ? Acore::StringFormat("is where the character is now and it still fits: its areas go up to level {}, so "
                      "the character can stay here for now", stayMax)
                : !firstOther ? std::string()
                : stayMax ? std::string("is listed as the place to move on to after the zone the character is in: its "
                                        "levels go higher and it is on the character's own continent")
                : own ? reasons[line]
                      : Acore::StringFormat("is listed first: its level range holds level {} and its middle is nearest "
                            "to it of the zones listed with it on one continent", level);
            if (nearestZone.second == line && nearestZone.first > 0.0f && !standsInOne)
                remark += Acore::StringFormat("{}is the nearest of these, about {:.0f} yards in a straight line",
                    remark.empty() ? "" : " and ", nearestZone.first);

            if (!remark.empty())
                line.insert(PickSpot(line), Pick(remark));

            out += line;
        }

        return out;
    };

    if (StringArgument(arguments, "zone").empty() && wantedLevel)
    {
        // At the highest level there is nowhere to level next.
        uint32 const top = sWorld->getIntConfig(CONFIG_MAX_PLAYER_LEVEL);
        if (player->GetLevel() >= top && wantedLevel + 1 >= top)
            return Acore::StringFormat("Verdict (worked out by the server): the character is level {}, the highest "
                "level on this server: there is nowhere to level next. Say that; dungeons, raids, reputations and "
                "professions are what is left (lookup_dungeon, reputation).\n", player->GetLevel());

        std::string const list = fits(wantedLevel);
        // Asked for another level than the asker's: whom the list is for, as a row of the server's.
        std::string const forWhom = wantedLevel + 1 >= player->GetLevel() && wantedLevel <= player->GetLevel() + 1
            ? std::string()
            : Acore::StringFormat("Verdict (worked out by the server): these zones are for a level {} character, not "
                  "for the asker.{}\n", wantedLevel,
                  DisplayRow(Acore::StringFormat("These zones suit a level {} character.", wantedLevel)));
        return list.empty() ? Acore::StringFormat("No zone has areas of level {}.", wantedLevel)
                            : forWhom + Acore::StringFormat("Zones with areas around level {} (levels are the ones the game "
                                  "gives the zone's areas; best fit first, not nearest first; use find_quests with a zone for "
                                  "what to do there){}:\n{}",
                                  wantedLevel, wantedLevel + 1 >= player->GetLevel() && wantedLevel <= player->GetLevel() + 1 ? ""
                                      : ". That is not the asker's own level, so this is about SOMEONE ELSE: no distance "
                                        "from the asker is given; say whom it is for",
                                  list);
    }

    std::string problem;
    AreaTableEntry const* zone = ZoneArgument(player, arguments, problem);
    if (!zone)
        return problem;

    // A town or another part of a zone was named: say where it is, then describe its zone.
    // A name that is both a zone of its own without a map (the Caverns of Time instance grounds) and
    // a part of an ordinary zone (Tanaris): the part is what can be pointed at.
    AreaTableEntry const* named = FindArea(StringArgument(arguments, "zone"));
    if (!(named && named->zone == zone->ID) && levels.find(zone->ID) == levels.end() && zone->area_name[LOCALE_enUS])
        for (uint32 i = 0; i < sAreaTableStore.GetNumRows(); ++i)
        {
            AreaTableEntry const* entry = sAreaTableStore.LookupEntry(i);
            AreaTableEntry const* parent = entry && entry->zone ? sAreaTableStore.LookupEntry(entry->zone) : nullptr;
            if (parent && entry->area_name[LOCALE_enUS] && IsOpenWorldMap(entry->mapid)
                && levels.find(parent->ID) != levels.end()
                && std::string_view(entry->area_name[LOCALE_enUS]) == zone->area_name[LOCALE_enUS])
            {
                named = entry;
                zone = parent;
                break;
            }
        }

    std::string part;
    if (named && named->zone == zone->ID && named->area_name[LOCALE_enUS])
    {
        SpawnPoint point;
        bool const placed = AreaPoint(*named, point);
        part = Acore::StringFormat("{} is a part of {}{}{}{}\n", named->area_name[LOCALE_enUS],
            zone->area_name[LOCALE_enUS], placed ? "," : ".",
            placed ? ZoneCoordinates(zone->ID, point.X, point.Y) + DistanceText(player, point) + "." : std::string(),
            placed ? DisplayRow(Parts({ Waypoint(player, point),
                         Waypoint(player, point).empty()
                             ? LabelledPlace(zone->ID, point.X, point.Y, named->area_name[LOCALE_enUS])
                             : std::string(),
                         Dim(std::string("part of ") + zone->area_name[LOCALE_enUS]) }))
                   : std::string());
        if (named->ID == player->GetAreaId())
            part += Acore::StringFormat("The character is standing in {} now.\n", named->area_name[LOCALE_enUS]);
    }

    auto const range = levels.find(zone->ID);
    // A capital city has no level range worth naming ("levels 10-10" is its area's number, not a
    // place to level).
    bool const hasRange = range != levels.end() && !(zone->flags & (AREA_FLAG_CAPITAL | AREA_FLAG_SLAVE_CAPITAL));
    MapEntry const* zoneMap = sMapStore.LookupEntry(zone->mapid);
    std::string const continent = zoneMap && zoneMap->name[LOCALE_enUS] ? zoneMap->name[LOCALE_enUS] : "";
    bool const sameContinent = zone->mapid == player->GetMapId();
    bool const standingIn = zone->ID == player->GetZoneId();
    std::string const versus = !hasRange ? std::string()
        : range->second.Min > player->GetLevel() + 2
            ? Acore::StringFormat(", above the character's level {}", player->GetLevel())
        : range->second.Max + 2 < player->GetLevel()
            ? Acore::StringFormat(", below the character's level {}", player->GetLevel()) : std::string();
    std::string out = part + Acore::StringFormat("{}: {}{}, {}; it is on {}{}.{}\n", zone->area_name[LOCALE_enUS],
        !hasRange ? std::string("no level range (a city or a special area)")
                              : Acore::StringFormat("levels {} to {}", range->second.Min, range->second.Max),
        versus, TerritoryName(*zone), continent.empty() ? std::string("an unknown continent") : continent,
        standingIn ? ", and the character is in it now"
            : sameContinent ? ", the continent the character is on"
            : ", another continent than the character is on (flight_paths with to gives the way there)",
        DisplayRow(Acore::StringFormat("[[loc:{}:50.0:50.0:{}]] {}{}{}.", zone->ID,
            CleanName(zone->area_name[LOCALE_enUS], MaxPlaceLabelBytes),
            !hasRange ? std::string("has no level range")
                      : Acore::StringFormat("is for levels {}-{}", range->second.Min, range->second.Max),
            zone->team == AREATEAM_ALLY || zone->team == AREATEAM_HORDE ? std::string(", ") + TerritoryName(*zone) : std::string(),
            standingIn ? std::string(" (you are here)") : sameContinent || continent.empty() ? std::string() : ", on " + continent)));
    // One zone asked about by name: how the level asked about (or the asker's) stands to its range, said by the
    // server. "Is Bloodmyst Isle ok for a 12" and "am I high enough for X" got the range and no yes or no.
    if (hasRange)
    {
        uint32 const judged = wantedLevel ? wantedLevel : LevelInQuestion() ? LevelInQuestion() : player->GetLevel();
        bool const below = judged < range->second.Min;
        bool const above = judged > range->second.Max;
        out += Acore::StringFormat("Verdict (worked out by the server) for level {}: it is {} this zone's level range "
            "{}-{}.{}\n", judged, below ? "BELOW" : above ? "ABOVE" : "inside", range->second.Min, range->second.Max,
            DisplayRow(Acore::StringFormat("Level {} is {} the level range of {} ({}-{}).", judged,
                below ? Warn(Acore::StringFormat("{} below", range->second.Min - judged))
                    : above ? Warn(Acore::StringFormat("{} above", judged - range->second.Max)) : Good("inside"),
                zone->area_name[LOCALE_enUS], range->second.Min, range->second.Max)));
    }

    // "Where do I go after X": the zones that pick up where this one's levels end, whatever the asker's level.
    // The list for the asker's own level was given for it ("where after Dragonblight" got Feralas and Tanaris).
    if (BoolArgument(arguments, "after") && hasRange)
    {
        std::string const next = fits(range->second.Max + 1);
        if (!next.empty())
            return out + Acore::StringFormat("Verdict (worked out by the server): {} ends at level {}; the zones that "
                "continue from level {} follow, the best fit first.{}\n", zone->area_name[LOCALE_enUS], range->second.Max,
                range->second.Max + 1,
                DisplayRow(Acore::StringFormat("{} ends at level {}; these zones continue from there.",
                    zone->area_name[LOCALE_enUS], range->second.Max))) + next;
    }

    // A place on another continent: "where is it" is also "how do I get there", so the way from
    // where the character stands comes with it, as entries. Not when a level was asked about ("is X ok for a
    // 50"): that is a question about fit, and the route stood in the answer unasked.
    if (!sameContinent && !standingIn && !wantedLevel)
    {
        bool const missed = LastLookupMissed;
        LastLookupMissed = false;
        std::string const way = FlightRoute(player, zone->area_name[LOCALE_enUS]);
        if (!LastLookupMissed)
            out += "The way there from where the character stands; show these entries after the place itself and write "
                   "no sentence of your own about how to get there:\n" + way;

        LastLookupMissed = missed;
    }

    std::string flights;
    uint32 const side = alliance ? 1 : 0;
    for (uint32 i = 0; i < sTaxiNodesStore.GetNumRows(); ++i)
    {
        TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(i);
        if (node && node->MountCreatureID[side] && node->name[LOCALE_enUS] && InTaxiNetwork(*node)
            && !FlightMasterAt(player, *node).empty()
            && IsInZone(*zone, { node->map_id, node->x, node->y, node->z }))
            flights += Acore::StringFormat("{}{} ({})", flights.empty() ? "" : "; ", node->name[LOCALE_enUS],
                player->m_taxi.IsTaximaskNodeKnown(node->ID) ? "known" : "not discovered");
    }

    out += "Flight points for the player's faction: " + (flights.empty() ? std::string("none") : flights) + "\n";
    if (int32 const fishing = sObjectMgr->GetFishingBaseSkillLevel(zone->ID); fishing > 0)
        out += Acore::StringFormat("Fishing level: {}\n", fishing);

    // Other zones only when none was asked about: a named zone is the answer, the rest is noise.
    uint32 const level = wantedLevel ? wantedLevel : player->GetLevel();
    std::string const others = StringArgument(arguments, "zone").empty() || wantedLevel ? fits(level) : std::string();
    if (!others.empty())
        out += Acore::StringFormat("Zones with areas around level {}{}:\n{}", level,
            wantedLevel ? "" : " (the character's level)", others);

    return out + "For more on this zone: find_quests, zone_creatures (rare true for its rares), gathering_spots.\n";
}

// Where a spell comes from: a class trainer (with level and cost) or a talent.
struct SpellOrigin
{
    uint8  Class = 0;
    bool   Talent = false;
    uint32 Level = 0;
    uint32 Cost = 0;
};

std::unordered_map<uint32, SpellOrigin> const& SpellOrigins()
{
    static std::unordered_map<uint32, SpellOrigin> const origins = []
    {
        std::unordered_map<uint32, SpellOrigin> out;
        for (uint8 classId = 1; classId < MAX_CLASSES; ++classId)
        {
            try
            {
                for (Trainer::Trainer const* trainer : sObjectMgr->GetClassTrainers(classId))
                    if (trainer)
                        for (Trainer::Spell const& spell : trainer->GetSpells())
                            out.emplace(spell.SpellId, SpellOrigin{ classId, false, spell.ReqLevel, spell.MoneyCost });
            }
            catch (std::out_of_range const&)
            {
            }
        }

        for (uint32 i = 0; i < sTalentStore.GetNumRows(); ++i)
        {
            TalentEntry const* talent = sTalentStore.LookupEntry(i);
            TalentTabEntry const* tab = talent ? sTalentTabStore.LookupEntry(talent->TalentTab) : nullptr;
            if (!tab || !tab->ClassMask)
                continue;

            uint8 classId = 1;
            while (classId < MAX_CLASSES && !(tab->ClassMask & (1u << (classId - 1))))
                ++classId;

            for (uint32 const spellId : talent->RankID)
                if (spellId)
                    out[spellId] = SpellOrigin{ classId, true, 10 + talent->Row * 5, 0 };
        }

        return out;
    }();
    return origins;
}

std::string ClassNameOf(uint8 classId)
{
    ChrClassesEntry const* entry = sChrClassesStore.LookupEntry(classId);
    return entry && entry->name[LOCALE_enUS] ? entry->name[LOCALE_enUS] : "unknown class";
}

std::string SpellRef(uint32 spellId)
{
    return Acore::StringFormat("spell:{} {}", spellId, SpellLabel(spellId));
}

// A spell no class trainer teaches may still be taught by another trainer: riding ranks, cold
// weather flying, profession ranks. Every trainer that stands in the world is searched.
std::string TrainedElsewhere(Player* player, std::string_view query)
{
    constexpr std::size_t MaxSpellsListed = 4;
    constexpr std::size_t MaxTrainersListed = 3;
    struct Taught
    {
        Trainer::Spell const* Spell = nullptr;
        std::vector<uint32> Trainers; // creature entries
    };

    std::string const lowered = ToLower(query);
    if (lowered.size() < 3)
        return {};

    std::map<uint32, Taught> found;
    for (auto const& [entry, points] : CreatureSpawns())
    {
        if (points.empty())
            continue;

        Trainer::Trainer const* trainer = sObjectMgr->GetTrainer(entry);
        CreatureTemplate const* creature = trainer ? sObjectMgr->GetCreatureTemplate(entry) : nullptr;
        if (!creature)
            continue;

        for (Trainer::Spell const& spell : trainer->GetSpells())
        {
            SpellInfo const* info = sSpellMgr->GetSpellInfo(spell.SpellId);
            if (!info || !info->SpellName[LOCALE_enUS] || !ContainsAllWords(ToLower(info->SpellName[LOCALE_enUS]), lowered))
                continue;

            Taught& taught = found[spell.SpellId];
            taught.Spell = &spell;
            taught.Trainers.push_back(entry);
        }
    }

    if (found.empty())
        return {};

    std::string out = Acore::StringFormat("No class spell or talent is called \"{}\", but trainers teach {} spell(s) "
        "with that name{}:\n", query, found.size(),
        found.size() > MaxSpellsListed ? Acore::StringFormat(", the first {}", MaxSpellsListed) : std::string());
    std::size_t listed = 0;
    for (auto& [spellId, taught] : found)
    {
        if (++listed > MaxSpellsListed)
            break;

        std::string needs;
        if (taught.Spell->ReqSkillLine)
            if (SkillLineEntry const* skill = sSkillLineStore.LookupEntry(taught.Spell->ReqSkillLine))
                needs = Acore::StringFormat(", needs {} {}", skill->name[LOCALE_enUS] ? skill->name[LOCALE_enUS] : "skill",
                    taught.Spell->ReqSkillRank);

        out += Acore::StringFormat("- {}: costs {} at a trainer, requires level {}{}{}; taught by {} trainer(s){}\n",
            SpellLabel(spellId), Money(taught.Spell->MoneyCost), taught.Spell->ReqLevel, needs,
            player ? (player->HasSpell(spellId) ? "; the character knows it"
                      : player->GetLevel() < taught.Spell->ReqLevel ? "; the character's level is too low for it"
                      : "") : "",
            taught.Trainers.size(),
            DisplayRow(Parts({ Acore::StringFormat("[[spell:{}]]", spellId),
                Dim(Acore::StringFormat("level {}", taught.Spell->ReqLevel)), Coins(taught.Spell->MoneyCost) })));

        // Those that teach the character first, then those that want a standing with their faction,
        // then the other side's; the nearest first within each.
        auto const barOf = [player](uint32 entry)
        {
            return NpcBarOf(entry, player, "teach");
        };
        std::vector<std::tuple<uint32, float, uint32>> order;
        for (uint32 const entry : taught.Trainers)
            order.emplace_back(barOf(entry).Order(), CreaturePlace(entry).Distance, entry);

        std::sort(order.begin(), order.end());
        for (std::size_t i = 0; i < std::min(order.size(), MaxTrainersListed); ++i)
        {
            uint32 const entry = std::get<2>(order[i]);
            RowPlace const place = CreaturePlace(entry);
            NpcBar const bar = barOf(entry);
            out += Acore::StringFormat("  - {}, {}{}{}\n", NpcRef(entry), NpcLocation(entry), BarNote(bar),
                DisplayRow(Parts({ place.Way, Acore::StringFormat("[[npc:{}]]", entry), Dim("teaches it"), place.Where,
                    bar.RowPart })));
        }
    }

    return out;
}

std::string LookupSpell(Player* player, std::string_view query)
{
    std::unordered_map<uint32, SpellOrigin> const& origins = SpellOrigins();
    auto const describe = [&](uint32 spellId, SpellOrigin const& origin)
    {
        bool const known = player && player->HasSpell(spellId);
        return Acore::StringFormat("- {} - {} {}{}{}\n", SpellRef(spellId), ClassNameOf(origin.Class),
            origin.Talent ? Acore::StringFormat("talent (its row opens at level {}); not taught by a trainer",
                                origin.Level)
                          : Acore::StringFormat("trainer spell, level {}, {}", origin.Level, Money(origin.Cost)),
            known ? ", the character knows it" : "",
            // Every rank is an entry, with its class and rank: "what level is Enrage" had two rows that could
            // not be told apart (a warrior talent and a druid spell), and a known rank had no row to link.
            DisplayRow([&]
            {
                SpellInfo const* info = sSpellMgr->GetSpellInfo(spellId);
                std::string const rank = info && info->Rank[LOCALE_enUS] && *info->Rank[LOCALE_enUS]
                    ? " (" + Dim(info->Rank[LOCALE_enUS]) + ")" : std::string();
                return Acore::StringFormat("[[spell:{}]]{}: {} {}, level {}{}{}.", spellId, rank, ClassNameOf(origin.Class),
                    origin.Talent ? "talent" : "spell", origin.Level,
                    origin.Talent ? std::string() : AndPart(Coins(origin.Cost)),
                    known ? AndPart(Good("you know it")) : std::string());
            }()));
    };

    uint32 id = 0;
    if (ParseIdQuery(query, id))
    {
        auto const found = origins.find(id);
        if (found != origins.end())
            return describe(id, found->second);

        if (std::string const learned = sSpellMgr->GetSpellInfo(id) ? LearnedFrom(id) : std::string(); !learned.empty())
            return Acore::StringFormat("{} is not taught by a class trainer and is not a talent. It is {}.\n",
                SpellRef(id), learned);

        return sSpellMgr->GetSpellInfo(id)
            ? Acore::StringFormat("{} is not taught by a class trainer and is not a talent: it comes from an item, "
                  "a profession, a racial or a quest.", SpellRef(id))
            : IdMiss("spell", id);
    }

    std::string const lowered = ToLower(query);
    if (lowered.size() < 3)
        return Miss("Give at least three characters of the spell's name.");

    // Match on the name alone; a spell's ranks then come together.
    std::map<std::string, std::vector<uint32>> byName;
    std::vector<NameMatch> matches;
    uint32 nameIndex = 0;
    std::vector<std::string> names;
    for (auto const& [spellId, origin] : origins)
    {
        SpellInfo const* info = sSpellMgr->GetSpellInfo(spellId);
        if (info && info->SpellName[LOCALE_enUS])
            byName[info->SpellName[LOCALE_enUS]].push_back(spellId);
    }

    for (auto const& [name, ids] : byName)
    {
        names.push_back(name);
        MatchName(name, lowered, nameIndex++, matches);
    }

    if (matches.empty())
        if (std::string const other = TrainedElsewhere(player, query); !other.empty())
            return other;

    if (matches.empty())
        return Miss(Acore::StringFormat("No class spell or talent is called \"{}\". Every spell that class trainers "
            "teach and every talent was searched; spells from items, professions and racials are not covered.",
            query));

    std::size_t total = 0;
    KeepBest(matches, total);
    std::string out = total > matches.size()
        ? Acore::StringFormat("{} spells match; the {} closest.\n", total, matches.size()) : std::string();
    if (player)
        out += Acore::StringFormat("The character is a level {} {}.\n", player->GetLevel(),
            ClassNameOf(player->getClass()));
    std::size_t lines = 0;
    for (NameMatch const& match : matches)
    {
        std::vector<uint32> ids = byName[names[match.Id]];
        std::sort(ids.begin(), ids.end(), [&origins](uint32 a, uint32 b)
        {
            return std::tie(origins.at(a).Class, origins.at(a).Level, a)
                 < std::tie(origins.at(b).Class, origins.at(b).Level, b);
        });

        for (uint32 const spellId : ids)
            if (++lines <= MaxSpellsListed)
                out += describe(spellId, origins.at(spellId));
    }

    if (lines > MaxSpellsListed)
        out += Acore::StringFormat("- ({} more ranks not listed)\n", lines - MaxSpellsListed);

    return out;
}

// ---------------------------------------------------------------------------------------------
// profession_info
// ---------------------------------------------------------------------------------------------

// The skill a recipe needs before it can be learned: what a trainer asks for it, or the recipe item
// that teaches it. The game's own table says 1 for most of them.
uint32 RecipeSkill(SkillLineAbilityEntry const& ability)
{
    static std::unordered_map<uint32, uint32> const needed = []
    {
        std::unordered_map<uint32, uint32> out;
        for (auto const& [entry, points] : CreatureSpawns())
            if (Trainer::Trainer const* trainer = sObjectMgr->GetTrainer(entry))
                for (Trainer::Spell const& spell : trainer->GetSpells())
                    if (spell.ReqSkillRank)
                        out.emplace(spell.SpellId, spell.ReqSkillRank);

        for (auto const& [id, item] : *sObjectMgr->GetItemTemplateStore())
            if (item.Class == ITEM_CLASS_RECIPE && item.RequiredSkillRank)
                for (auto const& use : item.Spells)
                    if (use.SpellId > 0 && use.SpellTrigger == ITEM_SPELLTRIGGER_LEARN_SPELL_ID)
                        out.emplace(use.SpellId, item.RequiredSkillRank);

        return out;
    }();

    auto const found = needed.find(ability.Spell);
    return found != needed.end() ? found->second
        : ability.MinSkillLineRank > 1 ? ability.MinSkillLineRank : ability.TrivialSkillLineRankLow;
}

// "How do I make Superior Healing Potion": the recipe of one thing by its name, whatever profession makes
// it. Every ingredient is a link, with the skill it needs, where the recipe is learned and how the asking
// character stands to it. Empty when no profession makes anything of that name.
std::string RecipeByName(Player* player, std::string const& query)
{
    std::vector<std::string> words;
    {
        std::string word;
        for (char const c : ToLower(query) + " ")
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '\'')
                word += c;
            else if (!word.empty())
            {
                words.push_back(word);
                word.clear();
            }
    }

    if (words.empty())
        return {};

    struct Made
    {
        uint32 Item = 0;
        uint32 Spell = 0;
        uint32 Skill = 0;   // the profession
        uint32 Needs = 0;   // skill value the recipe asks for
        bool   Exact = false;
        std::string Name;   // lower case, of the item or (for an enchant) the spell
    };

    std::vector<Made> found;
    for (uint32 a = 0; a < sSkillLineAbilityStore.GetNumRows(); ++a)
    {
        SkillLineAbilityEntry const* ability = sSkillLineAbilityStore.LookupEntry(a);
        SpellInfo const* info = ability && IsProfessionSkill(ability->SkillLine) ? sSpellMgr->GetSpellInfo(ability->Spell) : nullptr;
        // Any reagent slot: some recipes leave the first one empty (Enchant Cloak - Titanweave was not found).
        if (!info || std::none_of(info->Reagent.begin(), info->Reagent.end(), [](int32 reagent) { return reagent > 0; }))
            continue;

        uint32 item = 0;
        for (SpellEffectInfo const& effect : info->Effects)
            if (effect.Effect == SPELL_EFFECT_CREATE_ITEM && effect.ItemType)
                item = effect.ItemType;

        // An enchant makes no item: it is found by the name of its spell ("Enchant Bracer - Minor Agility").
        ItemTemplate const* proto = item ? sObjectMgr->GetItemTemplate(item) : nullptr;
        if (item && !proto)
            continue;

        if (!proto && !info->SpellName[LOCALE_enUS])
            continue;

        std::string const name = ToLower(proto ? proto->Name1 : std::string(info->SpellName[LOCALE_enUS]));
        if (!std::all_of(words.begin(), words.end(), [&name](std::string const& word) { return name.find(word) != std::string::npos; }))
            continue;

        uint32 const spell = ability->Spell;
        if (std::none_of(found.begin(), found.end(),
                [item, spell](Made const& made) { return item ? made.Item == item : made.Spell == spell; }))
            found.push_back({ item, spell, ability->SkillLine, RecipeSkill(*ability), name == ToLower(std::string(Trim(query))), name });
    }

    if (found.empty())
        return {};

    // The one named exactly first, then the shortest names: "healing potion" is not "Superior Healing Potion".
    std::stable_sort(found.begin(), found.end(), [](Made const& a, Made const& b)
    {
        if (a.Exact != b.Exact)
            return a.Exact;

        return a.Name.size() < b.Name.size();
    });

    constexpr std::size_t MaxRecipesByName = 3;
    bool const one = found.size() == 1 || found.front().Exact;
    std::string out = one ? std::string("The recipe asked about, from the server's data:\n")
        : Acore::StringFormat("{} things with \"{}\" in the name can be made (the first {}):\n", found.size(), query,
              std::min(found.size(), MaxRecipesByName));
    bool const rowsWanted = SourceRowsWanted;
    SourceRowsWanted = true;
    for (std::size_t i = 0; i < (one ? 1 : std::min(found.size(), MaxRecipesByName)); ++i)
    {
        Made const& made = found[i];
        SkillLineEntry const* skill = sSkillLineStore.LookupEntry(made.Skill);
        std::string const skillName = skill && skill->name[LOCALE_enUS] ? skill->name[LOCALE_enUS] : "the profession";
        uint32 const own = player->HasSkill(made.Skill) ? player->GetPureSkillValue(made.Skill) : 0;
        // How the asker stands to it, worked out here: left to the model it was guessed.
        std::string const standing = player->HasSpell(made.Spell) ? Good("you know this recipe")
            : !player->HasSkill(made.Skill) ? Warn(Acore::StringFormat("you have not learned {}", skillName))
            : own < made.Needs ? Warn(Acore::StringFormat("needs {} {}, yours is {}", skillName, made.Needs, own))
            : Warn("you have not learned this recipe yet");
        SpellInfo const* const recipe = sSpellMgr->GetSpellInfo(made.Spell);
        out += Acore::StringFormat("- {} is made with {} at skill {}; the character {}{}\n",
            made.Item ? ItemRef(made.Item) : SpellRef(made.Spell), skillName, made.Needs,
            player->HasSpell(made.Spell) ? "knows the recipe"
                : !player->HasSkill(made.Skill) ? "does not have that profession"
                : own < made.Needs ? Acore::StringFormat("has {} {}, too low for it", skillName, own)
                : "has the skill but has not learned the recipe",
            DisplayRow(made.Item ? Acore::StringFormat("[[item:{}]]: {}.", made.Item, standing)
                                 : Acore::StringFormat("[[spell:{}]]: {}.", made.Spell, standing)));
        if (made.Item)
            out += CraftSources(Sources(), made.Item);
        else if (recipe)
        {
            // No item to ask the sources of: the same entries, written here.
            std::string const links = ReagentLinks(*recipe);
            std::string const learned = LearnedFrom(made.Spell);
            out += Acore::StringFormat("  it takes the reagents of the entry{}{}\n",
                learned.empty() ? std::string() : "; the recipe is " + learned,
                links.empty() ? std::string() : DisplayRow(Acore::StringFormat("Made with {} (skill {}): {}.", skillName, made.Needs, links)));
            if (std::string const origin = RecipeOriginRow(made.Spell); !origin.empty())
                out += "  where that recipe is learned, as an entry of its own:" + DisplayRow(origin) + "\n";
        }
    }

    SourceRowsWanted = rowsWanted;
    return out + "Explain (the server's data on this one item): the entries above are the whole recipe: show all of "
                 "them, in this order. Name no ingredient, skill or place that is not in them.\n";
}

// "What can I make with Mild Spices": the recipes a named ingredient goes into, lowest skill first. Empty when
// no recipe takes an item of that name.
std::string RecipesUsing(std::string const& query, bool* namedInFull = nullptr)
{
    std::string const wanted = ToLower(std::string(Trim(query)));
    struct Use
    {
        uint32 Needs = 0;
        uint32 Spell = 0;
        uint32 Skill = 0;
        uint32 Reagent = 0;
    };

    std::vector<Use> uses;
    bool exact = false;
    for (uint32 a = 0; a < sSkillLineAbilityStore.GetNumRows(); ++a)
    {
        SkillLineAbilityEntry const* ability = sSkillLineAbilityStore.LookupEntry(a);
        SpellInfo const* info = ability && IsProfessionSkill(ability->SkillLine) ? sSpellMgr->GetSpellInfo(ability->Spell) : nullptr;
        if (!info || !info->SpellName[LOCALE_enUS])
            continue;

        for (std::size_t r = 0; r < MAX_SPELL_REAGENTS; ++r)
        {
            ItemTemplate const* reagent = info->Reagent[r] > 0 && info->ReagentCount[r]
                ? sObjectMgr->GetItemTemplate(info->Reagent[r]) : nullptr;
            if (!reagent)
                continue;

            std::string const name = ToLower(reagent->Name1);
            if (name != wanted && !ContainsAllWords(name, wanted))
                continue;

            // The ingredient named in full wins over others that only hold its words.
            if (name == wanted && !exact)
            {
                exact = true;
                uses.clear();
            }

            if (exact && name != wanted)
                continue;

            if (std::none_of(uses.begin(), uses.end(), [ability](Use const& use) { return use.Spell == ability->Spell; }))
                uses.push_back({ RecipeSkill(*ability), ability->Spell, ability->SkillLine, reagent->ItemId });
        }
    }

    if (uses.empty())
        return {};

    if (namedInFull)
        *namedInFull = exact;

    std::sort(uses.begin(), uses.end(), [](Use const& a, Use const& b) { return a.Needs < b.Needs; });
    constexpr std::size_t MaxUsesListed = 8;
    std::string out = Acore::StringFormat("{} is an ingredient of {} recipe{} (lowest skill first{}):\n",
        ItemRef(uses.front().Reagent), uses.size(), uses.size() == 1 ? "" : "s",
        uses.size() > MaxUsesListed ? Acore::StringFormat(", the first {}", MaxUsesListed) : std::string());
    ListTotal = uses.size();
    for (std::size_t i = 0; i < std::min(uses.size(), MaxUsesListed); ++i)
    {
        SpellInfo const* info = sSpellMgr->GetSpellInfo(uses[i].Spell);
        SkillLineEntry const* skill = sSkillLineStore.LookupEntry(uses[i].Skill);
        std::string const skillName = skill && skill->name[LOCALE_enUS] ? skill->name[LOCALE_enUS] : "a profession";
        uint32 item = 0;
        for (SpellEffectInfo const& effect : info->Effects)
            if (effect.Effect == SPELL_EFFECT_CREATE_ITEM && effect.ItemType)
                item = effect.ItemType;

        out += Acore::StringFormat("- {} ({} {}){}\n", item ? ItemRef(item) : std::string(info->SpellName[LOCALE_enUS]),
            skillName, uses[i].Needs,
            DisplayRow(Acore::StringFormat("{} ({}): {}.", item ? Acore::StringFormat("[[item:{}]]", item)
                                                                 : Acore::StringFormat("[[spell:{}]]", uses[i].Spell),
                Dim(Acore::StringFormat("{} {}", skillName, uses[i].Needs)), ReagentLinks(*info))));
    }

    return out;
}

std::string ProfessionInfo(Player* player, nlohmann::json const& arguments)
{
    if (std::string const name(Trim(StringArgument(arguments, "name"))); !name.empty())
    {
        // An ingredient named in full ("linen cloth", "rough grinding stone") that no recipe is called after word
        // for word: what it goes into. "What can I make with linen cloth" was answered with how Bolt of Linen
        // Cloth is made, whose name only holds the words.
        bool ingredient = false;
        std::string const uses = RecipesUsing(name, &ingredient);
        std::string recipe = RecipeByName(player, name);
        bool const madeByThatName = recipe.rfind("The recipe asked about", 0) == 0
            && ToLower(recipe).find(" " + ToLower(name) + " is made with ") != std::string::npos;
        if (ingredient && !madeByThatName)
            recipe = uses;
        else if (ingredient && madeByThatName)
            // Both made and used ("rough grinding stone"): the recipe first, then what it goes into.
            recipe += "\nIt is also an ingredient:\n" + uses;
        else if (recipe.empty())
            // Not something that is made: perhaps something things are made WITH.
            recipe = uses;

        return !recipe.empty() ? recipe
            : Miss(Acore::StringFormat("No profession makes anything with \"{}\" in its name. It may be named differently, "
                  "or not be crafted at all: explain with kind item and its name says where it comes from.", name));
    }

    std::string const wanted = ToLower(Trim(StringArgument(arguments, "profession")));
    std::string const show = Normalize(StringArgument(arguments, "show"));

    // The character's professions, and the one asked for.
    std::string overview;
    SkillLineEntry const* chosen = nullptr;
    for (auto const& [skillId, status] : player->GetSkillStatusMap())
    {
        SkillLineEntry const* skill = status.uState == SKILL_DELETED ? nullptr : sSkillLineStore.LookupEntry(skillId);
        if (!skill || !skill->name[LOCALE_enUS] || !IsProfessionSkill(skillId))
            continue;

        overview += Acore::StringFormat("- {} {}/{}\n", skill->name[LOCALE_enUS], player->GetPureSkillValue(skillId),
            player->GetMaxSkillValue(skillId));
        if (!wanted.empty() && ToLower(skill->name[LOCALE_enUS]).find(wanted) != std::string::npos)
            chosen = skill;
    }

    // A profession the character does not have: what that profession makes, so "what can a 450
    // tailor make" is answered for anyone.
    if ((!chosen || UIntArgument(arguments, "skill", 0)) && !wanted.empty())
        for (uint32 i = 0; i < sSkillLineStore.GetNumRows(); ++i)
        {
            SkillLineEntry const* skill = sSkillLineStore.LookupEntry(i);
            if (!skill || !skill->name[LOCALE_enUS] || !IsProfessionSkill(skill->id)
                || ToLower(skill->name[LOCALE_enUS]).find(wanted) == std::string::npos)
                continue;

            constexpr std::size_t MaxRecipesListed = 12;
            uint32 const at = UIntArgument(arguments, "skill", 0);
            std::vector<std::pair<uint32, uint32>> recipes; // skill needed, spell
            for (uint32 a = 0; a < sSkillLineAbilityStore.GetNumRows(); ++a)
            {
                SkillLineAbilityEntry const* ability = sSkillLineAbilityStore.LookupEntry(a);
                SpellInfo const* info = ability && ability->SkillLine == skill->id
                    ? sSpellMgr->GetSpellInfo(ability->Spell) : nullptr;
                if (!info || !info->SpellName[LOCALE_enUS]
                    || std::none_of(info->Reagent.begin(), info->Reagent.end(), [](int32 reagent) { return reagent > 0; }))
                    continue;

                uint32 const needs = RecipeSkill(*ability);
                if (!at || needs <= at)
                    recipes.emplace_back(needs, ability->Spell);
            }

            if (recipes.empty())
                break;

            // The highest the skill reaches first: that is what such a crafter makes.
            std::sort(recipes.begin(), recipes.end(), std::greater<>());
            std::string out = Acore::StringFormat("{} {}. This is what the profession makes"
                "{} ({} recipes, highest skill first{}); not the character's own recipes:\n",
                chosen ? "The character has" : "The character does not have",
                skill->name[LOCALE_enUS],
                at ? Acore::StringFormat(" at skill {}", at) : std::string(), recipes.size(),
                recipes.size() > MaxRecipesListed ? Acore::StringFormat(", the first {}", MaxRecipesListed) : std::string());
            for (std::size_t r = 0; r < std::min(recipes.size(), MaxRecipesListed); ++r)
            {
                SpellInfo const* info = sSpellMgr->GetSpellInfo(recipes[r].second);
                uint32 item = 0;
                for (SpellEffectInfo const& effect : info->Effects)
                    if (effect.Effect == SPELL_EFFECT_CREATE_ITEM && effect.ItemType)
                        item = effect.ItemType;

                // The ingredients in the row, as links: "[Adept's Elixir] (skill 300): 1 [Dreamfoil], 1 [Felweed]."
                std::string const links = ReagentLinks(*info);
                out += Acore::StringFormat("- {} - needs skill {}{}\n", item ? ItemRef(item) : info->SpellName[LOCALE_enUS],
                    recipes[r].first, DisplayRow((item ? Acore::StringFormat("[[item:{}]]", item)
                                                       : std::string(info->SpellName[LOCALE_enUS]))
                        + " (" + Dim(Acore::StringFormat("skill {}", recipes[r].first)) + ")"
                        + (links.empty() ? std::string() : ": " + links + ".")));
            }

            return out + (chosen ? "" : "The character would have to learn the profession first (find_nearby, role "
                                        "\"profession trainer\", with its name).\n");
        }

    if (overview.empty())
        return "The character has no professions.";

    if (!chosen)
        return (wanted.empty() ? std::string("The character's professions (call again with one of them for its "
                                             "recipes):\n")
                               : Acore::StringFormat("The character does not have \"{}\". Professions:\n", wanted))
            + overview;

    uint32 const value = player->GetPureSkillValue(chosen->id);
    struct Recipe
    {
        int         Order = 0; // 0 orange .. 3 grey
        std::string Line;
    };

    std::vector<Recipe> known;
    std::size_t canMake = 0; // of the ones shown, how many the bags hold the materials for
    std::size_t learned = 0; // recipes the character knows, whatever is shown
    std::vector<std::pair<uint32, std::string>> unknown; // by skill needed
    for (uint32 i = 0; i < sSkillLineAbilityStore.GetNumRows(); ++i)
    {
        SkillLineAbilityEntry const* ability = sSkillLineAbilityStore.LookupEntry(i);
        SpellInfo const* info = ability && ability->SkillLine == chosen->id
            ? sSpellMgr->GetSpellInfo(ability->Spell) : nullptr;
        if (!info || !info->SpellName[LOCALE_enUS])
            continue;

        // Only things that are made: a recipe consumes reagents.
        std::string reagents;
        uint32 craftable = 0;
        bool first = true;
        for (uint32 r = 0; r < MAX_SPELL_REAGENTS; ++r)
        {
            if (info->Reagent[r] <= 0 || !info->ReagentCount[r])
                continue;

            uint32 const have = player->GetItemCount(info->Reagent[r], false);
            uint32 const times = have / info->ReagentCount[r];
            craftable = first ? times : std::min(craftable, times);
            first = false;
            reagents += Acore::StringFormat("{}{}x {} (has {})", reagents.empty() ? "" : ", ", info->ReagentCount[r],
                ItemRef(info->Reagent[r]), have);
        }

        if (reagents.empty())
            continue;

        std::string product = info->SpellName[LOCALE_enUS];
        // What is made, as a link for the row: the item, or the spell for an enchant.
        std::string productLink = Acore::StringFormat("[[spell:{}]]", ability->Spell);
        for (SpellEffectInfo const& effect : info->Effects)
            if (effect.Effect == SPELL_EFFECT_CREATE_ITEM && effect.ItemType)
            {
                product = ItemRef(effect.ItemType);
                productLink = Acore::StringFormat("[[item:{}]]", effect.ItemType);
            }

        // Every recipe is an entry with its ingredients as links: with no entries at all, the answer was a
        // sentence of the model's with made-up row codes ("R1-R3 are your known recipes").
        std::string const ingredients = ReagentLinks(*info);
        if (!player->HasSpell(ability->Spell))
        {
            uint32 const needs = RecipeSkill(*ability);
            std::string line = Acore::StringFormat("- {} - not learned; needs skill {}{}\n", product, needs,
                DisplayRow(Acore::StringFormat("{} ({}): {}.", productLink,
                    Warn(Acore::StringFormat("not learned, skill {}", needs)), ingredients)));
            if (needs <= value + 25 && std::none_of(unknown.begin(), unknown.end(),
                    [&line](auto const& other) { return other.second == line; }))
                unknown.emplace_back(needs, std::move(line));

            continue;
        }

        // Colours as in the profession window.
        uint32 const yellowAt = ability->TrivialSkillLineRankLow;
        uint32 const greyAt = ability->TrivialSkillLineRankHigh;
        int const order = value >= greyAt ? 3 : value >= (yellowAt + greyAt) / 2 ? 2 : value >= yellowAt ? 1 : 0;
        ++learned;
        if ((show == "craftable" && !craftable) || (show == "skillups" && order == 3))
            continue;

        static char const* const colours[] = { "orange, always a skill point", "yellow, usually a skill point",
                                               "green, rarely a skill point", "grey, no skill point" };
        static char const* const shortColours[] = { "orange", "yellow", "green", "grey" };
        canMake += craftable ? 1 : 0;
        known.push_back({ order, Acore::StringFormat("- {} ({}) - can make {} now - needs {}{}\n", product,
            colours[order], craftable, reagents,
            DisplayRow(Acore::StringFormat("{} ({}): {}, {}.", productLink, Dim(shortColours[order]), ingredients,
                craftable ? Good(Acore::StringFormat("you can make {} now", craftable)) : Warn("materials missing")))) });
    }

    std::stable_sort(known.begin(), known.end(),
        [](Recipe const& left, Recipe const& right) { return left.Order < right.Order; });
    std::sort(unknown.begin(), unknown.end());

    // The verdict first, as a row: how far the profession is and what can be made right now.
    std::string const verdict = Acore::StringFormat("Your {} is {}/{}: you know {} recipe{} and have the materials for {} now.",
        chosen->name[LOCALE_enUS], value, player->GetMaxSkillValue(chosen->id), learned, learned == 1 ? "" : "s",
        canMake ? std::to_string(canMake) + " of them" : std::string("none of them"));
    std::string out = Acore::StringFormat("Verdict (worked out by the server): {} {}/{}; {} recipes known, materials in "
        "the bags for {} of them.{}\n", chosen->name[LOCALE_enUS], value, player->GetMaxSkillValue(chosen->id), learned,
        canMake, DisplayRow(verdict));
    out += Acore::StringFormat("{} known recipes{}, best for skill points first (\"has\" counts bags only, not the "
        "bank; show every one):\n", known.size(), show == "craftable" ? " that can be made now"
        : show == "skillups" ? " that can still give skill points" : "");
    if (known.empty() && learned)
        out += Acore::StringFormat("The character has learned {} recipes of this profession, but {}.\n", learned,
            show == "craftable" ? "has the materials for none of them in its bags" : "none of them gives skill points any more");

    for (std::size_t i = 0; i < std::min(known.size(), MaxRecipesListed); ++i)
        out += known[i].Line;

    if (known.size() > MaxRecipesListed)
        out += Acore::StringFormat("- ({} more not listed; use show to narrow)\n", known.size() - MaxRecipesListed);

    if (!unknown.empty())
    {
        out += "Recipes not learned that are within reach (from a trainer, see npc_offers, or from a recipe item, "
               "see item_sources; show every one):\n";
        for (std::size_t i = 0; i < std::min<std::size_t>(unknown.size(), 40); ++i)
            out += unknown[i].second;
    }

    return out;
}

// ---------------------------------------------------------------------------------------------
// party_status
// ---------------------------------------------------------------------------------------------

// Lowest and average durability of worn gear, in percent; false when nothing worn has durability.
bool Durability(Player* member, uint32& lowest, uint32& average)
{
    uint32 total = 0;
    uint32 count = 0;
    lowest = 100;
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
    {
        Item const* item = member->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        uint32 const maximum = item ? item->GetUInt32Value(ITEM_FIELD_MAXDURABILITY) : 0;
        if (!maximum)
            continue;

        uint32 const percent = item->GetUInt32Value(ITEM_FIELD_DURABILITY) * 100 / maximum;
        lowest = std::min(lowest, percent);
        total += percent;
        ++count;
    }

    average = count ? total / count : 100;
    return count != 0;
}

std::string QuestRefs(std::vector<uint32> const& quests)
{
    std::string out;
    for (uint32 const questId : quests)
        if (Quest const* quest = sObjectMgr->GetQuestTemplate(questId))
            out += Acore::StringFormat("{}quest:{} {}", out.empty() ? "" : ", ", questId, quest->GetTitle());

    return out;
}

std::string PartyStatus(Player* player, nlohmann::json const& arguments)
{
    Group* group = player->GetGroup();
    if (!group)
        return "The player is not in a group.";

    std::string const memberName = ToLower(Trim(StringArgument(arguments, "member")));
    std::string const detail = Normalize(StringArgument(arguments, "detail"));
    std::string out = "Read-only view of the group; nothing is changed. Quests are compared with the player's "
                      "quest log.\n";
    bool any = false;
    for (GroupReference* reference = group->GetFirstMember(); reference; reference = reference->next())
    {
        Player* member = reference->GetSource();
        if (!member || member == player || (!memberName.empty() && ToLower(member->GetName()) != memberName))
            continue;

        any = true;
        uint32 lowest = 0;
        uint32 average = 0;
        std::string const wear = Durability(member, lowest, average)
            ? Acore::StringFormat("gear durability {}% on average, worst piece {}%", average, lowest)
            : std::string("no gear with durability");
        // A bot's row says how it is set up: its talents and the mode it plays in. That is what "how
        // are my bots set up" asks, and a row of bag space and gold did not answer it.
        GroupMember described;
        bool const bot = DescribeCharacter(member->GetName(), described) && described.Bot;
        auto const roleOf = [](std::string const& text)
        {
            std::string const lowered = ToLower(text);
            return lowered.find("tank") != std::string::npos ? 't' : lowered.find("heal") != std::string::npos ? 'h' : 'd';
        };
        bool const mismatch = bot && !described.TalentRole.empty() && !described.BotRole.empty()
            && roleOf(described.TalentRole) != roleOf(described.BotRole);
        out += Acore::StringFormat("- {} ({}, level {}{}): {} free bag slots, {}, {}{}\n", member->GetName(),
            IsBot(member) ? "bot" : "player", member->GetLevel(), member->IsAlive() ? "" : ", dead",
            member->GetFreeInventorySpace(), wear, Money(member->GetMoney()),
            DisplayRow(Parts({ Acore::StringFormat("[[member:{}]]", member->GetName()),
                bot ? Dim(described.Spec.empty() ? std::string("no talents spent") : described.Spec) : std::string(),
                !bot || described.BotRole.empty() ? std::string()
                    : mismatch ? Warn(described.BotRole + " mode") : Dim(described.BotRole + " mode"),
                Dim(Acore::StringFormat("{} free slots", member->GetFreeInventorySpace())),
                // Gear in good repair is not news: the row says so only when something needs mending.
                !average && !lowest ? std::string()
                    : lowest < 30 ? Warn(Acore::StringFormat("worst piece {}%", lowest))
                    : average < 90 ? Warn(Acore::StringFormat("gear {}%", average)) : std::string() })));

        if (bot)
            out += Acore::StringFormat("  talents: {} ({}); bot mode: {}\n  combat strategies: {}\n  out-of-combat "
                                       "strategies: {}\n", described.Spec.empty() ? "none spent" : described.Spec,
                described.TalentRole.empty() ? "role unknown" : described.TalentRole, described.BotRole,
                described.CombatModes, described.NonCombatModes);

        if (mismatch)
            out += Acore::StringFormat("  Facts (worked out by the server): its talents are for {} but it is set to "
                                       "{} mode: say that.\n", described.TalentRole, described.BotRole);

        // mod-playerbots names its ready-made talent builds in its config; the bot only accepts the
        // exact name, so list them rather than let the model guess "protection".
        if (described.Bot)
        {
            std::string specs;
            for (uint32 number = 0; number < 20; ++number)
            {
                std::string const name = sConfigMgr->GetOption<std::string>(Acore::StringFormat(
                    "Playerbots.PremadeSpecName.{}.{}", member->getClass(), number), "", false);
                if (name.empty())
                    break;

                specs += (specs.empty() ? "" : ", ") + name;
            }

            if (!specs.empty())
                out += "  to change its talents the player whispers it: talents spec <name>, with <name> exactly one "
                       "of: " + specs + " (there is no reset command; the new build replaces the old)\n";
        }

        std::vector<uint32> missing;
        std::vector<uint32> done;
        std::vector<uint32> extra;
        for (uint16 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
        {
            if (uint32 const questId = player->GetQuestSlotQuestId(slot))
                if (member->GetQuestStatus(questId) == QUEST_STATUS_NONE)
                    (member->GetQuestRewardStatus(questId) ? done : missing).push_back(questId);

            if (uint32 const questId = member->GetQuestSlotQuestId(slot))
                if (player->GetQuestStatus(questId) == QUEST_STATUS_NONE)
                    extra.push_back(questId);
        }

        // One line for each quest the member lacks, so an answer can show them as entries.
        out += Acore::StringFormat("  does not have these quests of the player's ({}){}\n", missing.size(),
            missing.empty() ? ": none" : ":");
        for (uint32 const questId : missing)
            if (Quest const* quest = sObjectMgr->GetQuestTemplate(questId))
                out += Acore::StringFormat("    - quest:{} {}{}\n", questId, quest->GetTitle(),
                    DisplayRow(Parts({ Acore::StringFormat("[[quest:{}]]", questId),
                        Acore::StringFormat("[[member:{}]]", member->GetName()), Bad("missing") })));

        if (!done.empty())
            out += "  has already finished: " + QuestRefs(done) + "\n";

        if (!extra.empty())
            out += "  has quests the player does not: " + QuestRefs(extra) + "\n";

        if (detail == "gear")
            for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
                if (Item const* item = member->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                    out += "  wears " + ItemBrief(*item->GetTemplate()) + "\n";

        if (detail == "bags")
            out += ListInventory(member, "bags", "");
    }

    if (!any)
        return memberName.empty() ? "No other group member is online."
                                  : "No online group member has that name.";

    return out;
}
}

// "Gear durability: 84% on average, worst piece 60%" for the character sheet.

// ---------------------------------------------------------------------------------------------
// talents: the character's trees, what can be taken now, and the next picks of a premade build
// ---------------------------------------------------------------------------------------------

// A premade build from the playerbots module's configuration, when that module is installed:
// "Playerbots.PremadeSpecLink.<class>.<spec>.<level>" holds the ranks of every talent, tree by
// tree, as digits with '-' between the trees. Read through the configuration, so this module
// does not depend on the other one; without it there is simply no build to follow.
struct PremadeBuild
{
    std::string                     Name;
    std::vector<std::vector<uint8>> Ranks; // per tree, per talent in row and column order
};

std::vector<PremadeBuild> PremadeBuilds(uint8 cls, uint32 level)
{
    std::vector<PremadeBuild> out;
    for (uint32 spec = 0; spec < 20; ++spec)
    {
        std::string const name = sConfigMgr->GetOption<std::string>(
            Acore::StringFormat("Playerbots.PremadeSpecName.{}.{}", cls, spec), "", false);
        if (name.empty())
            continue;

        // The build for the nearest level at or above the character's, else the highest below it.
        std::string link;
        for (uint32 at = level; at <= 80 && link.empty(); ++at)
            link = sConfigMgr->GetOption<std::string>(
                Acore::StringFormat("Playerbots.PremadeSpecLink.{}.{}.{}", cls, spec, at), "", false);

        for (uint32 at = level; at > 1 && link.empty(); --at)
            link = sConfigMgr->GetOption<std::string>(
                Acore::StringFormat("Playerbots.PremadeSpecLink.{}.{}.{}", cls, spec, at - 1), "", false);

        if (link.empty())
            continue;

        PremadeBuild build;
        build.Name = name;
        build.Ranks.emplace_back();
        for (char const c : link)
        {
            if (c == '-')
                build.Ranks.emplace_back();
            else if (c >= '0' && c <= '9')
                build.Ranks.back().push_back(static_cast<uint8>(c - '0'));
        }

        out.push_back(std::move(build));
    }

    return out;
}

std::string TalentsOf(Player* player);

// The asker's own talents. Said so at the top: "best spec for levelling a rogue", asked by a hunter, was
// answered with the hunter's own next picks.
std::string Talents(Player* player)
{
    return Acore::StringFormat("These are the ASKING character's own talents (a {}). They say nothing about another "
        "class: for a question about another class's spec there is no data here; answer it as general knowledge, "
        "marked as such, and show none of these entries.\n", ClassNameOf(player->getClass())) + TalentsOf(player);
}

std::string TalentsOf(Player* player)
{
    constexpr std::size_t MaxPicksListed = 8;
    // The first talent point comes at level 10 (a death knight starts at 55 with its own): a level 3
    // mage was told "at level 4 your first point goes into Arcane Subtlety".
    if (player->GetLevel() < 10 && player->getClass() != CLASS_DEATH_KNIGHT)
        return Acore::StringFormat("Verdict (worked out by the server): the character is level {} and has no talent "
            "points yet: the first one comes at level 10, then one more each level. Say that in one sentence; name no "
            "talent and no other level.\n", player->GetLevel());

    struct Tree
    {
        TalentTabEntry const*           Tab;
        std::vector<TalentEntry const*> Talents;
        uint32                          Spent = 0;
    };

    std::vector<Tree> trees;
    for (uint32 i = 0; i < sTalentTabStore.GetNumRows(); ++i)
        if (TalentTabEntry const* tab = sTalentTabStore.LookupEntry(i))
            if (tab->ClassMask & player->getClassMask())
                trees.push_back({ tab, {}, 0 });

    if (trees.empty())
        return Miss("This class has no talent trees in the server's data.");

    std::sort(trees.begin(), trees.end(), [](Tree const& a, Tree const& b) { return a.Tab->tabpage < b.Tab->tabpage; });
    for (uint32 i = 0; i < sTalentStore.GetNumRows(); ++i)
        if (TalentEntry const* talent = sTalentStore.LookupEntry(i))
            for (Tree& tree : trees)
                if (tree.Tab->TalentTabID == talent->TalentTab)
                    tree.Talents.push_back(talent);

    uint8 const spec = player->GetActiveSpec();
    auto const rankOf = [&](TalentEntry const& talent)
    {
        uint32 rank = 0;
        for (uint32 r = 0; r < MAX_TALENT_RANK; ++r)
            if (talent.RankID[r] && player->HasTalent(talent.RankID[r], spec))
                rank = r + 1;

        return rank;
    };
    auto const maxRank = [](TalentEntry const& talent)
    {
        uint32 rank = 0;
        for (uint32 r = 0; r < MAX_TALENT_RANK; ++r)
            if (talent.RankID[r])
                rank = r + 1;

        return rank;
    };
    auto const nameOf = [](TalentEntry const& talent) -> std::string
    {
        SpellInfo const* info = talent.RankID[0] ? sSpellMgr->GetSpellInfo(talent.RankID[0]) : nullptr;
        return info && info->SpellName[LOCALE_enUS] ? info->SpellName[LOCALE_enUS] : "talent";
    };

    std::size_t mainTree = 0;
    for (std::size_t t = 0; t < trees.size(); ++t)
    {
        std::sort(trees[t].Talents.begin(), trees[t].Talents.end(), [](TalentEntry const* a, TalentEntry const* b)
        {
            return a->Row != b->Row ? a->Row < b->Row : a->Col < b->Col;
        });
        for (TalentEntry const* talent : trees[t].Talents)
            trees[t].Spent += rankOf(*talent);

        if (trees[t].Spent > trees[mainTree].Spent)
            mainTree = t;
    }

    // A talent can be taken when its row is open (five points in the tree per row) and the talent
    // it depends on has the rank asked for.
    auto const open = [&](Tree const& tree, TalentEntry const& talent)
    {
        if (talent.Row * 5 > tree.Spent)
            return false;

        if (TalentEntry const* needs = talent.DependsOn ? sTalentStore.LookupEntry(talent.DependsOn) : nullptr)
            return rankOf(*needs) > talent.DependsOnRank;

        return true;
    };

    uint8 const cls = player->getClass();
    uint32 const unspent = player->GetFreeTalentPoints();
    std::string out = "Talent points spent:";
    for (std::size_t t = 0; t < trees.size(); ++t)
        out += Acore::StringFormat("{} {} {}", t ? "," : "", TreeName(cls, static_cast<uint8>(t)), trees[t].Spent);

    out += Acore::StringFormat(". Unspent points: {}.\n", unspent);
    for (std::size_t t = 0; t < trees.size(); ++t)
    {
        std::string taken;
        for (TalentEntry const* talent : trees[t].Talents)
            if (uint32 const rank = rankOf(*talent))
                taken += Acore::StringFormat("{}{} {}/{}", taken.empty() ? "" : ", ", nameOf(*talent), rank,
                    maxRank(*talent));

        if (!taken.empty())
            out += Acore::StringFormat("{} taken: {}\n", TreeName(cls, static_cast<uint8>(t)), taken);
    }

    // The premade build for the tree the character has put most points in.
    std::vector<PremadeBuild> const builds = PremadeBuilds(cls, player->GetLevel());
    PremadeBuild const* build = nullptr;
    for (PremadeBuild const& candidate : builds)
    {
        std::size_t best = 0;
        std::vector<uint32> sums;
        for (std::vector<uint8> const& ranks : candidate.Ranks)
            sums.push_back(std::accumulate(ranks.begin(), ranks.end(), 0u));

        for (std::size_t t = 0; t < sums.size(); ++t)
            if (sums[t] > sums[best])
                best = t;

        if (best == mainTree || (!trees[mainTree].Spent && !build))
        {
            build = &candidate;
            break;
        }
    }

    struct Pick
    {
        std::size_t        Tree;
        TalentEntry const* Talent;
        uint32             Has;
        uint32             Wanted; // 0: no build to follow
    };

    std::vector<Pick> picks;
    for (std::size_t t = 0; t < trees.size(); ++t)
        for (std::size_t i = 0; i < trees[t].Talents.size(); ++i)
        {
            TalentEntry const& talent = *trees[t].Talents[i];
            uint32 const has = rankOf(talent);
            uint32 const wanted = build && t < build->Ranks.size() && i < build->Ranks[t].size()
                ? build->Ranks[t][i] : 0;
            if (has < maxRank(talent) && open(trees[t], talent) && (!build || wanted > has))
                picks.push_back({ t, &talent, has, wanted });
        }

    // With a build: the main tree first, lowest row first. Without one: the same order, all open talents.
    std::stable_sort(picks.begin(), picks.end(), [&](Pick const& a, Pick const& b)
    {
        return (a.Tree == mainTree) != (b.Tree == mainTree) ? a.Tree == mainTree : false;
    });

    // Said before the list and as a row: under the list it was left out of the answers.
    if (!unspent)
        out += "Verdict (worked out by the server): the character has no unspent talent point now; the entries below "
               "are for its next points." + DisplayRow(Parts({ Dim("no unspent points now: these are the next picks") }))
            + "\n";

    if (build)
        out += Acore::StringFormat("This server's premade build for this spec is \"{}\". Its talents the character "
            "can take now and does not have in full ({}{}):\n", build->Name, picks.size(),
            picks.size() > MaxPicksListed ? Acore::StringFormat(", the first {}", MaxPicksListed) : std::string());
    else
        out += Acore::StringFormat("This server has no premade build for this class, so there is no recommendation: "
            "say that. The talents the character can put a point in now ({}{}):\n", picks.size(),
            picks.size() > MaxPicksListed ? Acore::StringFormat(", the first {}", MaxPicksListed) : std::string());

    for (std::size_t i = 0; i < std::min(picks.size(), MaxPicksListed); ++i)
    {
        Pick const& pick = picks[i];
        uint32 const next = pick.Talent->RankID[pick.Has];
        std::string const tree = TreeName(cls, static_cast<uint8>(pick.Tree));
        out += Acore::StringFormat("- spell:{} {} ({}, row {}): the character has rank {} of {}{}{}\n", next,
            nameOf(*pick.Talent), tree, pick.Talent->Row + 1, pick.Has, maxRank(*pick.Talent),
            pick.Wanted ? Acore::StringFormat("; the build takes {}", pick.Wanted) : std::string(),
            DisplayRow(Parts({ Acore::StringFormat("[[spell:{}]]", next), Dim(tree),
                pick.Wanted ? Good(Acore::StringFormat("rank {} to {}", pick.Has, pick.Wanted))
                            : Dim(Acore::StringFormat("rank {} of {}", pick.Has, maxRank(*pick.Talent))) })));
    }

    if (picks.empty())
        out += build ? "- nothing: every talent of the build that is open now is taken in full. Which talent the build "
                       "takes at a later level is not in this result: name none, say only that nothing is open now\n"
                     : "- nothing\n";


    if (build && builds.size() > 1)
    {
        std::string names;
        for (PremadeBuild const& other : builds)
            if (&other != build)
                names += (names.empty() ? "" : ", ") + other.Name;

        out += "Other premade builds for this class: " + names + ".\n";
    }

    return out;
}

// What the character's class can wield and wear, for the character sheet: "can priests use swords"
// and "can I wear plate" are otherwise answered from memory, and wrongly.
namespace
{
struct Kind { uint32 Class; uint32 SubClass; char const* Name; };
static constexpr std::array<Kind, 21> kinds =
{ {
    { ITEM_CLASS_WEAPON, ITEM_SUBCLASS_WEAPON_DAGGER, "daggers" },
    { ITEM_CLASS_WEAPON, ITEM_SUBCLASS_WEAPON_SWORD, "one-handed swords" },
    { ITEM_CLASS_WEAPON, ITEM_SUBCLASS_WEAPON_SWORD2, "two-handed swords" },
    { ITEM_CLASS_WEAPON, ITEM_SUBCLASS_WEAPON_MACE, "one-handed maces" },
    { ITEM_CLASS_WEAPON, ITEM_SUBCLASS_WEAPON_MACE2, "two-handed maces" },
    { ITEM_CLASS_WEAPON, ITEM_SUBCLASS_WEAPON_AXE, "one-handed axes" },
    { ITEM_CLASS_WEAPON, ITEM_SUBCLASS_WEAPON_AXE2, "two-handed axes" },
    { ITEM_CLASS_WEAPON, ITEM_SUBCLASS_WEAPON_POLEARM, "polearms" },
    { ITEM_CLASS_WEAPON, ITEM_SUBCLASS_WEAPON_STAFF, "staves" },
    { ITEM_CLASS_WEAPON, ITEM_SUBCLASS_WEAPON_FIST, "fist weapons" },
    { ITEM_CLASS_WEAPON, ITEM_SUBCLASS_WEAPON_BOW, "bows" },
    { ITEM_CLASS_WEAPON, ITEM_SUBCLASS_WEAPON_GUN, "guns" },
    { ITEM_CLASS_WEAPON, ITEM_SUBCLASS_WEAPON_CROSSBOW, "crossbows" },
    { ITEM_CLASS_WEAPON, ITEM_SUBCLASS_WEAPON_THROWN, "thrown weapons" },
    { ITEM_CLASS_WEAPON, ITEM_SUBCLASS_WEAPON_WAND, "wands" },
    { ITEM_CLASS_ARMOR, ITEM_SUBCLASS_ARMOR_CLOTH, "cloth" },
    { ITEM_CLASS_ARMOR, ITEM_SUBCLASS_ARMOR_LEATHER, "leather" },
    { ITEM_CLASS_ARMOR, ITEM_SUBCLASS_ARMOR_MAIL, "mail" },
    { ITEM_CLASS_ARMOR, ITEM_SUBCLASS_ARMOR_PLATE, "plate" },
    { ITEM_CLASS_ARMOR, ITEM_SUBCLASS_ARMOR_SHIELD, "shields" },
    { ITEM_CLASS_WEAPON, ITEM_SUBCLASS_WEAPON_FISHING_POLE, "" },
} };

// Which classes can use a kind of weapon or armor, and whether one class can: "can a mage equip mail" and
// "when can my hunter use a shield" were answered from memory, the second with "from level 1". The same
// rules the character's own sheet is written from, taken at the highest level so "ever" is answered.
std::string ClassKindVerdict(std::string const& kindQuery, std::string const& classQuery)
{
    uint32 const top = sWorld->getIntConfig(CONFIG_MAX_PLAYER_LEVEL);
    std::string out;
    for (Kind const& kind : kinds)
    {
        std::string const name = kind.Name;
        // "shield" finds "shields", "mail" finds "mail"; "sword" finds both kinds of sword.
        if (name.empty() || kindQuery.empty()
            || (name.find(kindQuery) == std::string::npos && kindQuery.find(name) == std::string::npos))
            continue;

        ItemTemplate proto{};
        proto.Class = kind.Class;
        proto.SubClass = kind.SubClass;
        std::string able;
        std::string asked;
        for (uint32 cls = 1; cls < sChrClassesStore.GetNumRows(); ++cls)
        {
            ChrClassesEntry const* entry = sChrClassesStore.LookupEntry(cls);
            if (!entry || !entry->name[LOCALE_enUS] || !*entry->name[LOCALE_enUS])
                continue;

            bool const can = ClassUsesAs(static_cast<uint8>(cls), top, proto);
            if (can)
                able += (able.empty() ? "" : ", ") + std::string(entry->name[LOCALE_enUS]);

            if (!classQuery.empty() && ToLower(entry->name[LOCALE_enUS]).find(classQuery) != std::string::npos)
                asked = Acore::StringFormat("A {} {} use {}{}.", entry->name[LOCALE_enUS], can ? "can" : "can never", name,
                    can && !ClassUsesAs(static_cast<uint8>(cls), 1, proto) ? ", but not from level 1" : "");
        }

        if (!asked.empty())
            out += "- " + asked + DisplayRow(asked) + "\n";

        std::string const line = Acore::StringFormat("Classes that can use {}: {}.", name, able.empty() ? std::string("none") : able);
        out += "- " + line + DisplayRow(line) + "\n";
    }

    return out;
}


// What a class can and cannot use at a level, for a class that is not the asker's ("can a paladin
// use two-handed axes"): the same rules the character's own sheet is written from.
std::string ClassKindsLines(uint8 cls, uint32 level)
{
    std::string can, never;
    for (Kind const& kind : kinds)
    {
        if (!*kind.Name)
            continue;

        ItemTemplate proto{};
        proto.Class = kind.Class;
        proto.SubClass = kind.SubClass;
        std::string& list = ClassUsesAs(cls, level, proto) ? can : never;
        list += (list.empty() ? "" : ", ") + std::string(kind.Name);
    }

    return Acore::StringFormat("A level {} {} can use (some weapon kinds only after training at a weapon master): {}\n"
        "A level {} {} CANNOT use: {}\n", level, ClassNameOf(cls), can.empty() ? std::string("none") : can, level,
        ClassNameOf(cls), never.empty() ? std::string("nothing listed") : never);
}
}

std::string ProficiencyLine(Player* player)
{
    std::string can, untrained, never;
    auto const add = [](std::string& list, char const* name) { list += (list.empty() ? "" : ", ") + std::string(name); };
    for (Kind const& kind : kinds)
    {
        if (!*kind.Name)
            continue;

        ItemTemplate proto{};
        proto.Class = kind.Class;
        proto.SubClass = kind.SubClass;
        if (ClassUses(player, proto, true))
            add(can, kind.Name);
        else if (ClassUses(player, proto, false))
            add(untrained, kind.Name);
        else
            add(never, kind.Name);
    }

    // One line per answer: on a single long line a small model reads "swords" in the wrong list.
    return "Can use (weapon and armor kinds the character can equip now): " + (can.empty() ? std::string("none") : can)
        + "\n"
        + (untrained.empty() ? "" : "Can use after training at a weapon master: " + untrained + "\n")
        + (never.empty() ? "" : "CANNOT use (never for this class, or not at this level): " + never + "\n");
}

std::string LandOf(std::uint32_t map, float x, float y) { return LandName(map, x, y); }

namespace
{
// The capital of the character's side nearest to where its race starts; nullptr when none is found.
AreaTableEntry const* HomeCity(Player* player)
{
    // Where the race starts (any class but a death knight, who starts elsewhere).
    PlayerInfo const* start = nullptr;
    for (uint8 cls = 1; cls < sChrClassesStore.GetNumRows() && !start; ++cls)
        if (cls != CLASS_DEATH_KNIGHT)
            if (PlayerInfo const* info = sObjectMgr->GetPlayerInfo(player->getRace(), cls); info && info->mapId != 609)
                start = info;

    if (!start)
        return nullptr;

    uint32 const land = Landmass(start->mapId, start->positionX, start->positionY);
    uint32 const ownTeam = player->GetTeamId() == TEAM_ALLIANCE ? AREATEAM_ALLY : AREATEAM_HORDE;
    AreaTableEntry const* best = nullptr;
    float bestAway = 0.0f;
    for (uint32 i = 0; i < sAreaTableStore.GetNumRows(); ++i)
    {
        AreaTableEntry const* zone = sAreaTableStore.LookupEntry(i);
        if (!zone || zone->zone || !(zone->flags & AREA_FLAG_CAPITAL) || zone->team != ownTeam
            || !zone->area_name[LOCALE_enUS] || !IsOpenWorldMap(zone->mapid))
            continue;

        float x = 50.0f, y = 50.0f;
        ZoneToMap(x, y, zone->ID);
        if ((x == 50.0f && y == 50.0f) || Landmass(zone->mapid, x, y) != land)
            continue;

        float const away = std::hypot(x - start->positionX, y - start->positionY);
        if (!best || away < bestAway)
        {
            best = zone;
            bestAway = away;
        }
    }

    return best;
}
}

std::string HomeCityLine(Player* player)
{
    AreaTableEntry const* city = HomeCity(player);
    return city ? Acore::StringFormat("Home city: {} (the capital of its side nearest to where its race starts)\n",
                      city->area_name[LOCALE_enUS])
                : std::string();
}

std::string DurabilityLine(Player* player)
{
    uint32 lowest = 0;
    uint32 average = 0;
    return Durability(player, lowest, average)
        ? Acore::StringFormat("Gear durability: {}% on average, worst piece {}%\n", average, lowest) : std::string();
}

// The holidays running now and the next ones to start, for the character sheet: "is the Darkmoon
// Faire up", "when is the next holiday" need no lookup.
std::string WorldEventsLine()
{
    GameEventMgr::GameEventDataMap const& events = sGameEventMgr->GetEventMap();
    std::string running;
    std::vector<std::pair<time_t, std::string>> coming;
    for (uint16 id = 1; id < events.size(); ++id)
    {
        GameEventData const& data = events[id];
        if (!data.HolidayId || data.Description.empty() || data.Description.find("Building") != std::string::npos)
            continue;

        if (sGameEventMgr->IsActiveEvent(id))
        {
            if (running.find(data.Description) == std::string::npos)
                running += (running.empty() ? "" : ", ") + data.Description;
        }
        else if (time_t const seconds = EventStartsIn(data))
            coming.emplace_back(seconds, data.Description);
    }

    std::sort(coming.begin(), coming.end());
    std::string next;
    std::size_t listed = 0;
    for (auto const& [seconds, name] : coming)
    {
        if (next.find(name) != std::string::npos || running.find(name) != std::string::npos)
            continue;

        if (++listed > 20)
            break;

        next += (next.empty() ? "" : ", ") + name + (seconds < 2 * DAY
            ? Acore::StringFormat(" in {} hours", std::max<time_t>(1, seconds / HOUR))
            : Acore::StringFormat(" in {} days", seconds / DAY));
    }

    return "Holidays running now: " + (running.empty() ? std::string("none") : running)
        + (next.empty() ? std::string() : ". Next to start: " + next) + "\n";
}

std::string QuestTurnIn(uint32_t questId)
{
    return QuestTaker(questId);
}

std::string const& ToolDefinitionsJson()
{
    static std::string const definitions = R"JSON([
{"type":"function","function":{"name":"list_inventory","description":"Items in the player's bags and/or bank, with counts; with sell true, what in the bags is not needed and can go to a vendor. Equipped gear is already in the character state. Use sell for 'what should I sell', 'what can I throw away', 'what do I not need'.","parameters":{"type":"object","properties":{"location":{"type":"string","enum":["bags","bank","all"],"description":"Which storage to list."},"name":{"type":"string","description":"Optional: only items whose name contains this text."},"sell":{"type":"boolean","description":"List only what is safe to sell, judged by the server: junk, gear the character cannot use, gear worse than what it wears. Never judge this yourself from prices."}},"required":[]}}},
{"type":"function","function":{"name":"lookup_item","description":"One item by name or id: what it is, where a usable item has to be used and what it does, what it is used for (the recipes it is a reagent of, the quests that ask for it, what it buys when it is a token), what disenchanting, prospecting or milling it gives, and for gear whether it is an upgrade over what the character wears, scored by the server. Use it for 'what does X do', 'what is X used for', 'what does X disenchant into', 'where do I use X', 'is X better than what I wear'; never judge stats yourself.","parameters":{"type":"object","properties":{"query":{"type":"string","description":"Item name, part of a name, or numeric item id. For several items at once separate them with a semicolon, at most 6."},"for_class":{"type":"string","description":"When the question names a class that is not necessarily the asker's ('is X good for a warrior', 'can a rogue use X'): that class, so the server says whether it can use the item."}},"required":["query"]}}},
{"type":"function","function":{"name":"find_items","description":"List items of a kind, best first, for questions such as 'which cloth chest pieces can I wear' or 'what wands have spell power'. Filters combine; give at least one of category, slot, type or holiday. With upgrades true and nothing else: the best upgrade for every gear slot at once; use that for 'what should I upgrade', 'is my gear ok', 'best upgrade for each slot', never one search per slot. Use lookup_item instead when you already know the item's name.","parameters":{"type":"object","properties":{"category":{"type":"string","enum":["weapon","armor","consumable","container","gem","reagent","projectile","trade_goods","recipe","quiver","quest_item","key","glyph","miscellaneous"],"description":"Broad item category."},"slot":{"type":"string","enum":["head","neck","shoulder","back","chest","shirt","tabard","wrist","hands","waist","legs","feet","finger","trinket","one_hand","main_hand","off_hand","two_hand","held_in_off_hand","ranged","thrown","relic","ammo","bag","quiver"],"description":"Equipment slot. Shields are slot off_hand with type shield. one_hand, main_hand and off_hand weapons are separate values."},"type":{"type":"string","enum":["cloth","leather","mail","plate","shield","libram","idol","totem","sigil","axe","mace","sword","dagger","fist_weapon","polearm","staff","bow","gun","crossbow","wand","thrown","fishing_pole"],"description":"Armor material or weapon type."},"stat":{"type":"string","enum":["strength","agility","stamina","intellect","spirit","spell_power","attack_power","ranged_attack_power","hit_rating","critical_strike_rating","haste_rating","expertise_rating","armor_penetration_rating","spell_penetration","defense_rating","dodge_rating","parry_rating","block_rating","block_value","resilience_rating","mana_per_5_sec","health_per_5_sec"],"description":"Only items that give this stat."},"name":{"type":"string","description":"Only items whose name contains all of these words."},"holiday":{"type":"string","description":"Only the items of a holiday or world event: what its vendors sell, its quests give and its gifts hold, e.g. 'Winter Veil' for 'winter veil toys' (then name 'toy'), 'Hallow's End' for 'hallows end masks'. Needs no category."},"min_quality":{"type":"string","enum":["poor","common","uncommon","rare","epic","legendary","heirloom"],"description":"Lowest quality to include."},"min_level":{"type":"integer","description":"Lowest level requirement to include."},"max_level":{"type":"integer","description":"Highest level requirement to include. Defaults to the player's level when usable_by_player is true."},"usable_by_player":{"type":"boolean","description":"Only items this character's class, race and proficiencies allow."},"upgrades":{"type":"boolean","description":"The character's gear as a whole: for each slot the best obtainable item that beats what is worn, biggest gain first. No other argument is needed."},"for_class":{"type":"string","description":"Only when the question is about someone else's class ('best cloth chest for a level 60 mage', 'mail shoulders a shaman can wear'): the class it is for. Never combine with usable_by_player."},"for_level":{"type":"integer","description":"Only when the question states a level that is not the asker's ('for a level 60 mage', 'a staff for level 30'): the level it is for. Never combine with usable_by_player."},"for_faction":{"type":"string","enum":["alliance","horde"],"description":"Only with for_class or for_level, when the question states a side ('for a horde mage')."}},"required":[]}}},
{"type":"function","function":{"name":"item_sources","description":"Where an item comes from: vendors, quest rewards, drops, containers, gathering and crafting. Use it for any 'where do I get' or 'how do I obtain' question.","parameters":{"type":"object","properties":{"query":{"type":"string","description":"Numeric item id (preferred, as in item:123) or the item's name. For several items at once separate them with a semicolon, at most 6: \"item:2756; item:2757\"."}},"required":["query"]}}},
{"type":"function","function":{"name":"find_nearby","description":"NPCs, and mailboxes, forges, anvils and cooking fires, closest to where the player stands right now. Use it for every 'nearest', 'nearby' or 'around here' question (vendor, repair, trainer, innkeeper, flight master, bank, mailbox, forge), one call for each kind asked about, and with sells for 'where can I buy X' and 'who sells X'; never answer those from an earlier message or from memory.","parameters":{"type":"object","properties":{"role":{"type":"string","enum":["vendor","repairs","class trainer","profession trainer","flight master","innkeeper","banker","auctioneer","stable master","battlemaster","quest giver","mailbox","forge","anvil","cooking fire"],"description":"Service the NPC must offer; 'mailbox', 'forge', 'anvil' and 'cooking fire' find the nearest of those objects instead of an NPC ('where is a forge': role forge, not a vendor)."},"race":{"type":"string","description":"With role class trainer and the class in name, when the question names a race too ('where does a troll druid train', 'gnome paladin trainer'): the race, so the server can say when that race cannot be that class."},"name":{"type":"string","description":"Optional words that must appear in the NPC's name or title, e.g. 'mining', 'reagent', 'rogue'. With role 'class trainer' and no name, only trainers for the player's own class are listed; give a class here only when the player asked about another class. For a profession trainer give the profession, e.g. 'tailoring'; for 'who trains my professions' give no name: one call returns the nearest trainer for each profession the player has; a riding trainer is a profession trainer with the name 'riding'."},"sells":{"type":"string","description":"Something to buy, as words of the item's name: 'water', 'arrow', 'fishing pole', 'bandage'. Lists the nearest vendors that really stock such an item, with the item and its price; role and name are then not needed. Never say what a vendor sells without this or npc_offers."},"zone":{"type":"string","description":"Only when the player names a place, written as the player named it: a city, a zone, or a town in a zone ('in Stormwind City', 'in Booty Bay': give Booty Bay, not its zone). Lists the matching NPCs that stand in that place, on any continent, instead of the ones nearest to the player."},"for_faction":{"type":"string","enum":["alliance","horde"],"description":"Only when the question is about a side, not about the asker: 'where does a horde priest train', 'where do alliance players learn riding'. Lists the NPCs that serve that side, one for each place, with no distance from the asker."},"for_level":{"type":"integer","description":"Only with sells, when the question states a level that is not the asker's ('a level 20 rogue asks where to buy poison'): the item is picked for that level."}},"required":[]}}},
{"type":"function","function":{"name":"find_quests","description":"The quests of a holiday (give holiday), or quests the player can pick up right now: every requirement is checked by the server, and quests done or in the log are left out. Without zone: the nearest quest givers on the player's continent; with zone: that zone. Use it for 'what quests are there', 'what should I do next', 'where can I quest'.","parameters":{"type":"object","properties":{"holiday":{"type":"string","description":"A holiday or world event (Brewfest, Love is in the Air, Winter Veil): its quests, whether it runs now, when it starts and how long it lasts. For 'quests for X', 'what can I do during X', 'when is X', 'how long does X last'. Nothing else is needed with it."},"zone":{"type":"string","description":"English zone name (or area id) to search instead of the player's surroundings."},"include_low_level":{"type":"boolean","description":"Also list quests so far below the player's level that they give no experience; each is marked. Set it, with sort lowest_level, for 'which quests am I too high level for'."},"sort":{"type":"string","enum":["nearest","lowest_level","highest_level"],"description":"Only the first entries are shown, so choose the order the question needs: nearest (default), or by quest level for questions about the lowest or highest quests."},"min_level":{"type":"integer","description":"Only quests of this quest level or higher."},"max_level":{"type":"integer","description":"Only quests of this quest level or lower."},"for_level":{"type":"integer","description":"Only when the question is about a character of another level ('quests in Westfall for a level 15', 'what if I was level 70'): lists the zone's quests for that level; give the zone too."},"for_faction":{"type":"string","enum":["alliance","horde"],"description":"Only when the question is about the other side ('horde quests in the Barrens'): lists the zone's quests for that side; give the zone too."},"for_class":{"type":"string","description":"With for_level, when the question names the other character's class ('a level 15 druid'): class quests of that class are included."},"in_log":{"type":"boolean","description":"Instead of quests to pick up: the quests already in the character's log (with zone: only those with a target or hand-in there), the ones ready to hand in first, then nearest next step. For 'which quests do I have', 'which of my quests can I hand in', 'which of my quests is nearest', 'what should I finish first'."}},"required":[]}}},
{"type":"function","function":{"name":"loot_table","description":"What a creature drops, or what every boss of a dungeon or raid drops, with drop chances and whether gear is an upgrade for this character. Use it for 'what does X drop' and 'what is worth getting in dungeon Y'. Give npc or dungeon, not both.","parameters":{"type":"object","properties":{"npc":{"type":"string","description":"Creature id (as in npc:123) or name."},"dungeon":{"type":"string","description":"Dungeon id from lookup_dungeon (as in dungeon:123) or its name: lists the loot of each boss."},"min_quality":{"type":"string","enum":["poor","common","uncommon","rare","epic","legendary","heirloom"],"description":"Lowest item quality to list. Default uncommon."},"usable_by_player":{"type":"boolean","description":"Leave out armor and weapons this character can never use."}},"required":[]}}},
{"type":"function","function":{"name":"npc_offers","description":"What a specific vendor sells, with prices, and what a specific trainer can teach this character now and later, with costs. Find the NPC first with find_nearby or lookup_npc.","parameters":{"type":"object","properties":{"npc":{"type":"string","description":"NPC id (as in npc:123) or name."},"min_level":{"type":"integer","description":"Trainers only: list what is taught from this character level on, instead of what this character can learn now. Use it when the player asks about a level or a level range."},"max_level":{"type":"integer","description":"Trainers only: upper end of that level range."}},"required":["npc"]}}},
{"type":"function","function":{"name":"profession_info","description":"The character's professions, what any profession makes, or how one named thing is made ('how do I make X', 'what do I need for X': give name). Without a profession: the list with skill levels. With a name: the known recipes, what can be made from the bags, and recipes within reach; for a profession the character does not have, what that profession makes.","parameters":{"type":"object","properties":{"profession":{"type":"string","description":"Profession name, for example Tailoring or First Aid."},"name":{"type":"string","description":"The name of ONE thing to make, for 'how do I make X', 'what do I need for X', 'recipe for X', or of an ingredient for 'what can I make with X': its recipe with every ingredient, the skill it needs, where the recipe is learned and whether this character can make it. No profession needed with it."},"show":{"type":"string","enum":["all","craftable","skillups"],"description":"craftable: only what can be made now. skillups: only recipes that can still give skill points."},"skill":{"type":"integer","description":"For a profession the character does not have ('what can a 450 tailor make', 'what does an engineer make at 300'): the skill level asked about."}},"required":[]}}},
{"type":"function","function":{"name":"party_status","description":"Read-only status of the other group members, bots included: bag space, durability, money, how their quest logs differ from the player's, and for a bot its talents, mode and strategies.","parameters":{"type":"object","properties":{"member":{"type":"string","description":"Only this member, by name."},"detail":{"type":"string","enum":["summary","gear","bags"],"description":"gear: also list what each member wears. bags: also list what each member carries."}},"required":[]}}},
{"type":"function","function":{"name":"lookup_dungeon","description":"Dungeons and raids from this server's data: level range, enemy levels, entrance, and for a named one its bosses and entry requirements. Use it for 'what do I need to enter X' and 'which dungeons fit my level', and with group_check for 'can my group do X'. Give a name, a level, or both; with neither it lists every dungeon and raid.","parameters":{"type":"object","properties":{"name":{"type":"string","description":"Dungeon, raid or battleground name, or part of it."},"battlegrounds":{"type":"boolean","description":"true for the list of battlegrounds with the levels that can join each ('which battlegrounds can a level 30 join')."},"only":{"type":"string","enum":["raids","heroics","dungeons"],"description":"Only that kind, with a level or without: raids for 'which raid first at 80', 'what raids are there', heroics for 'which heroic should I start with'."},"level":{"type":"integer","description":"The level the question names ('is Deadmines good for a 15', 'dungeons for a 30'): with name, that dungeon is judged for this level instead of the asker's; without name, only instances the Dungeon Finder allows at this level."},"group_check":{"type":"boolean","description":"Set true when the question is whether the player's group, party or bots can do the instance: adds a line per member and a verdict. Leave it out for questions about the instance itself (requirements, bosses, levels)."}},"required":[]}}},
{"type":"function","function":{"name":"class_spells","description":"What the character's class trainers teach, which races can be which class (race, or class with races true), and which classes can use a kind of weapon or armor (can_use). Without arguments: what can be learned now, with costs, and what comes in the next few levels. With a level or range: everything taught at those levels. Use it for 'what should I train', 'what do I get at level 40'. Talents and profession recipes are not included. For one spell the player names ('when do I learn Blink') use lookup_spell instead.","parameters":{"type":"object","properties":{"class":{"type":"string","description":"Another class to list, for example mage; leave out for the character's own class. Needs a level or level range."},"race":{"type":"string","description":"A race, for 'what classes can an orc be' or, with class, 'can a tauren be a paladin'. Nothing else is needed with it."},"races":{"type":"boolean","description":"With class, true for 'which races can be a rogue'."},"riding":{"type":"boolean","description":"true for the riding ranks with the level and price of each, for 'when can a level 30 get a mount', 'what level for epic riding', 'how much is flying': asked about someone else or in general. For the asking character's own next rank use nearby with role riding trainer."},"can_use":{"type":"string","description":"A kind of weapon or armor (mail, plate, shields, wands, bows, two-handed swords...), for 'can a mage wear mail', 'which classes use shields', 'when can a hunter use a shield'; with class for one class. Nothing else is needed with it."},"min_level":{"type":"integer","description":"First character level of the range. Give only this for a single level."},"max_level":{"type":"integer","description":"Last character level of the range."}},"required":[]}}},
{"type":"function","function":{"name":"flight_paths","description":"Flight points of the player's faction, closest first, each marked as known or not discovered yet, and the boats and zeppelins of the zone. Without zone: the continent the player is on. Use it for 'which flight paths am I missing', 'where is the flight point in X', 'can I fly to X', 'is there a boat to X'.","parameters":{"type":"object","properties":{"transports_at":{"type":"string","description":"A port, town or zone, or the name of a line such as the Deeprun Tram, for 'which boat goes to X', 'what zeppelins leave from X', 'is there a boat to X', 'where does the tram go': every boat and zeppelin that stops there, for either side, with who can ride it. Nothing else is needed, except transports_and."},"transports_and":{"type":"string","description":"With transports_at, a second place, for 'is there a boat from A to B': only the lines that stop at both."},"zone":{"type":"string","description":"English zone name: only flight points in that zone."},"to":{"type":"string","description":"A town or flight point to travel to, for example Ironforge or Booty Bay: returns the way there from where the player stands, as numbered steps, with flights over the points the character has discovered. Use it for 'how do I get to X', 'fastest route to X' and 'is there a boat from A to B' (give B)."},"from":{"type":"string","description":"Only when the question names another starting town than where the asker is ('from Orgrimmar to Undercity', 'is there a boat from Booty Bay to Ratchet'): the town the journey starts in. Needs to."},"for_faction":{"type":"string","enum":["alliance","horde"],"description":"Only when the question is about a side, not the asker ('how does a horde player get to Undercity'): the side whose flights and boats to use. Needs to."}},"required":[]}}},
{"type":"function","function":{"name":"reputation","description":"The character's reputation. Without a faction: every standing. With a faction: how to gain standing and what each standing unlocks. Use it for 'how do I gain rep with X', 'what do I get at revered'.","parameters":{"type":"object","properties":{"faction":{"type":"string","description":"Faction name or part of it, for example Timbermaw Hold."},"standing":{"type":"string","enum":["friendly","honored","revered","exalted"],"description":"Only with a faction, when the question names a standing ('what do I get at revered'): only the items of that standing."}},"required":[]}}},
{"type":"function","function":{"name":"gathering_spots","description":"Herb and ore nodes and the fishing level of a zone, compared with the character's skills. Without zone: where the player is. Use it for 'where can I mine tin', 'what herbs grow here', 'can I fish here'. For one kind of node across the world use lookup_object with its name.","parameters":{"type":"object","properties":{"zone":{"type":"string","description":"English zone name."},"kind":{"type":"string","enum":["herbs","ore","fishing"],"description":"Only this kind; leave out for all three."}},"required":[]}}},
{"type":"function","function":{"name":"zone_creatures","description":"The creatures of a zone that the character can fight, by level, and where most are; with rare true, the zone's rare and rare elite creatures instead. Without zone: the zone the player is in, nearest to the player first. Use it for 'what is around me', 'what can I grind here', 'where can I tame a cat', 'are there rares near me'. For one creature the player names use lookup_npc instead.","parameters":{"type":"object","properties":{"zone":{"type":"string","description":"English zone name."},"min_level":{"type":"integer","description":"Lowest creature level wanted."},"max_level":{"type":"integer","description":"Highest creature level wanted."},"tameable":{"type":"boolean","description":"Only creatures a hunter can tame."},"family":{"type":"string","description":"Only this pet family, for example cat, wolf or bear."},"rare":{"type":"boolean","description":"List the zone's rare and rare elite creatures instead; the other filters are then ignored."}},"required":[]}}},
{"type":"function","function":{"name":"zone_info","description":"A zone, or a town or other named part of one, at a glance: where it is, level range, whose territory, flight points, and the zones that fit the character's level. With only a level: the zones for that level. Use it for 'where is X' when X is a place, 'what level is X', 'where should I go next'.","parameters":{"type":"object","properties":{"zone":{"type":"string","description":"The place as the player named it: a zone, or a town, camp or other named part of one (\"Gadgetzan\", not its zone). Leave out for the zone the player is in."},"after":{"type":"boolean","description":"With zone, true for 'where do I go after X', 'what comes after X': the zones that continue where that zone's levels end."},"level":{"type":"integer","description":"The level the question names ('is Felwood ok for a 50', 'zones for a 30'): with zone, that zone is judged for this level instead of the asker's; without zone, the zones for this level are listed."}},"required":[]}}},
{"type":"function","function":{"name":"lookup_spell","description":"A class spell or talent by name or id: the level and cost of each rank, or that it is a talent, and whether the character knows it. Use it for 'when do I get X', 'is X a talent'. For everything a class learns at a level use class_spells.","parameters":{"type":"object","properties":{"query":{"type":"string","description":"Spell name, part of it, or numeric spell id."}},"required":["query"]}}},
{"type":"function","function":{"name":"talents","description":"The character's talent trees: points spent per tree, unspent points, the talents it has, and the talents it can take now, with the next picks of this server's premade build for its spec when there is one. Use it for 'which talents should I take', 'where do I put my points', 'what is a good build'. Name only talents this lookup returned.","parameters":{"type":"object","properties":{},"required":[]}}},
{"type":"function","function":{"name":"read_guide","description":"Open one of the server's guides (listed in the system prompt) and return its full text. Read the matching guide before answering any question on its subject.","parameters":{"type":"object","properties":{"name":{"type":"string","description":"Guide name exactly as listed, for example playerbots."}},"required":["name"]}}},
{"type":"function","function":{"name":"lookup_quest","description":"One or more quests by title or id: objectives and where to do them, who gives it and who takes it, rewards, and the player's progress. Use it for 'where do I find X for this quest', 'how do I do this quest', 'where do I hand it in'; do not describe a quest from its title.","parameters":{"type":"object","properties":{"query":{"type":"string","description":"Quest title, part of a title, or numeric quest id. For several quests at once separate them with a semicolon, at most 6: \"quest:208; quest:1446\"."}},"required":["query"]}}},
{"type":"function","function":{"name":"quest_chain","description":"The whole chain a quest belongs to, in order, with the character's status on every stage and the next step. Use it for 'what comes after this quest', 'how many steps are left', 'why can I not get quest X'. The order of a chain comes from here, not from lookup_quest.","parameters":{"type":"object","properties":{"query":{"type":"string","description":"Quest id (as in quest:123) or the title of any stage."}},"required":["query"]}}},
{"type":"function","function":{"name":"lookup_object","description":"A game object by name or id (altar, shrine, chest, book, forge, plant): where it is. Use it when the player cannot find such a place; do not guess its location. Names can be spelled oddly in the data, so search with one distinctive word.","parameters":{"type":"object","properties":{"query":{"type":"string","description":"Object name, part of a name, or numeric id."}},"required":["query"]}}},
{"type":"function","function":{"name":"lookup_npc","description":"An NPC or creature by name (or part of it) or by id: level, role (vendor, trainer, quest giver...) and where it is found. Use it for 'where is X' when X is a person or creature; for a town, a camp or a zone use zone_info.","parameters":{"type":"object","properties":{"query":{"type":"string","description":"NPC name, part of a name, or numeric NPC id."}},"required":["query"]}}}
])JSON";
    return definitions;
}

void LoadGuides(std::string const& directory)
{
    Guides.clear();
    if (directory.empty())
        return;

    std::error_code error;
    for (auto const& file : std::filesystem::directory_iterator(directory, error))
    {
        std::error_code ignored;
        std::string const extension = ToLower(file.path().extension().string());
        if (!file.is_regular_file(ignored) || (extension != ".md" && extension != ".txt"))
            continue;

        std::ifstream stream(file.path(), std::ios::binary);
        std::string text(MaxGuideBytes, '\0');
        stream.read(text.data(), static_cast<std::streamsize>(text.size()));
        text.resize(static_cast<std::size_t>(stream.gcount()));
        if (Trim(text).empty())
            continue;

        std::string_view summary = Trim(std::string_view(text).substr(0, text.find('\n')));
        while (!summary.empty() && (summary.front() == '#' || summary.front() == ' '))
            summary.remove_prefix(1);

        Guides[ToLower(file.path().stem().string())] = { std::string(summary), std::move(text) };
    }

    if (error)
        LOG_ERROR("module.aicompanion", "mod-ai-companion: cannot read AICompanion.GuidesDir \"{}\": {}", directory,
            error.message());

    LOG_INFO("server.loading", "mod-ai-companion: {} guide(s) loaded", Guides.size());
}

std::string GuideIndex()
{
    if (Guides.empty())
        return {};

    std::string out = "\n\nGuides available through the read_guide tool. When a question touches a guide's subject, "
                      "read the guide first and answer only from it; never make up commands or settings:\n";
    for (auto const& [name, guide] : Guides)
        out += Acore::StringFormat("- {}: {}\n", name, guide.Summary);

    return out;
}

void PreloadToolData()
{
    Sources();
}

char const* ToolInstructions()
{
    return "You have tools that read this server's game data and the character. Use them instead of memory for "
           "ids, stats, locations and quest details. If a search finds nothing, change the query once, then answer "
           "with what you have and say what you could not find. "
           "The character state that comes with each question is current, and your earlier answers in this "
           "conversation may be out of date: for any question about how things are now, including \"and now?\", "
           "run the lookup again. "
           "Whether an item is better for the player is decided by the scores and verdicts the tools give, not "
           "by your own reading of the stats; say \"upgrade\" only when the tool does. "
           "Never state from memory where an item comes from, who gives or takes a quest, where something is, "
           "or which zone or creature has something: say only what a lookup returned. "
           "Places in tool results are followed by a marker such as [[loc:47:37.2:71.5]]. In a sentence of your "
           "own that says where something is, copy that marker exactly after the place name; never write one "
           "of your own. "
           "In a sentence of your own, refer to a thing whose id you know as [[item:ID]], [[quest:ID]], "
           "[[npc:ID]], [[object:ID]], [[spell:ID]] or [[dungeon:ID]] in place of its name, and to a group member "
           "as [[member:Name]]. Never invent an id. "
           "When a question can mean several things and neither the character state nor one lookup settles it, "
           "ask the player one short question instead of guessing. "
           "The tools cannot do these, so say so in one sentence instead of improvising: plan a route other than by "
           "flight points, boats and zeppelins (flight_paths with \"to\" gives those), give travel times, "
           "simulate damage or healing, tell what other players or the auction house have, or say whether a "
           "rare creature is alive right now. For talents use the talents lookup and name only talents it returned. "
           "When the question is about someone else than the asker (it states a level, a class, a side or a "
           "\"what if\"), pass that as for_level, for_class or for_faction, never use usable_by_player or upgrades "
           "for it, and say whom the answer is for. "
           "A list from a lookup already carries what an answer needs for each entry: do not look every entry up "
           "one by one. lookup_quest, lookup_item and item_sources take several things in one call, separated by "
           "semicolons; use that instead of one call each. A question gets at most eight lookups in total; plan "
           "for two or three.";
}

// ---------------------------------------------------------------------------------------------
// Compact tools (an experiment, AICompanion.CompactTools): one tool with a topic stands in for
// several lookups. The lookups underneath are the same ones; only what the model is offered and
// has to choose from changes, so both can be asked the same questions and compared.
// ---------------------------------------------------------------------------------------------

bool CompactOn(std::string_view tool)
{
    std::string const chosen = "," + GetConfig().compactTools + ",";
    return chosen.find("," + std::string(tool) + ",") != std::string::npos;
}

constexpr char const* MeDefinition = R"JSON({"type":"function","function":{"name":"me","description":"About the asking character itself, one topic for each call. bags: what it carries (location, name). sell: what in its bags is not needed and can go to a vendor, judged by the server; for 'what should I sell', 'what can I throw away'. upgrades: the best obtainable upgrade for every gear slot at once and whether its gear is ok for its level; for 'what should I upgrade', 'is my gear ok', never one search per slot. talents: its trees, unspent points and the next picks of this server's build for its spec; for 'which talents should I take' asked about the ASKING character only (a question about another class, 'best spec for a rogue', is general knowledge: answer it as such, never with these picks). reputation: every standing, or with faction how to gain standing there and what each standing unlocks. party: the other group members, bots included (member, detail). professions: its professions and what it can craft. Equipped gear, quests and position are already in the character state.","parameters":{"type":"object","properties":{"about":{"type":"string","enum":["bags","sell","upgrades","talents","reputation","party","professions"],"description":"The topic."},"location":{"type":"string","enum":["bags","bank","all"],"description":"With bags: which storage to list."},"name":{"type":"string","description":"With bags: only items whose name contains this text."},"faction":{"type":"string","description":"With reputation: faction name or part of it, for example Timbermaw Hold."},"standing":{"type":"string","enum":["friendly","honored","revered","exalted"],"description":"With reputation and a faction, when the question names a standing ('what do I get at revered'): only the items of that standing."},"member":{"type":"string","description":"With party: only this member, by name."},"detail":{"type":"string","enum":["summary","gear","bags"],"description":"With party: gear also lists what each member wears, bags what each carries."}},"required":["about"]}}})JSON";

// find and explain: one tool with the kind of thing as its first argument stands in for several
// lookups. Each kind is one of those lookups; its arguments keep their names, except the gathering
// lookup's own "kind", which is "node" under find.
struct MergedKind
{
    char const* Kind;
    char const* Tool;
};

struct MergedTool
{
    char const*                   Name;
    char const*                   Intro;
    std::span<MergedKind const>   Kinds;
};

constexpr MergedKind FindKinds[] =
{
    { "items", "find_items" }, { "quests", "find_quests" }, { "creatures", "zone_creatures" },
    { "gathering", "gathering_spots" }, { "spells", "class_spells" }, { "recipes", "profession_info" }
};

constexpr MergedKind ExplainKinds[] =
{
    // No kind is called like a lookup: text that names a lookup is rewritten to the merged tool, and a
    // kind of the same name would be rewritten with it.
    { "item", "lookup_item" }, { "sources", "item_sources" }, { "npc", "lookup_npc" },
    { "offers", "npc_offers" }, { "loot", "loot_table" }, { "object", "lookup_object" },
    { "quest", "lookup_quest" }, { "chain", "quest_chain" }, { "spell", "lookup_spell" },
    { "zone", "zone_info" }, { "dungeon", "lookup_dungeon" }
};

constexpr MergedTool MergedTools[] =
{
    { "find", "A list of things of one kind; give kind and that kind's filters, and no filter of another kind.",
      FindKinds },
    // The kinds with the questions they answer come first and in a few words: with only the long
    // descriptions after it, "when do I learn Blink" went to the list of a class's spells instead of
    // the one spell.
    { "explain", "Everything about one thing the player names: give kind for what it is and what is wanted about "
                 "it, and that kind's arguments only. Which kind: item = what an item is, does and is used for, is it "
                 "an upgrade; sources = where an item comes from; npc = where an NPC is and what it is; offers = "
                 "what a named vendor sells or trainer teaches; loot = what a creature or a dungeon's bosses drop; "
                 "object = where a chest, altar or node is; quest = what a quest asks, who gives and takes it; chain "
                 "= what comes before and after a quest; spell = one spell by name: 'when do I learn X', 'what does "
                 "X cost', 'is X a talent'; zone = a zone's levels, or which zone fits a level; dungeon = a "
                 "dungeon's levels, entrance, bosses, whether the group can do it.",
      ExplainKinds }
};

MergedTool const* MergedByName(std::string_view name)
{
    for (MergedTool const& tool : MergedTools)
        if (name == tool.Name)
            return &tool;

    return nullptr;
}

// The merged tool a lookup belongs to and its kind there; nullptr when it belongs to none.
MergedTool const* MergedOf(std::string_view lookup, char const** kind = nullptr)
{
    for (MergedTool const& tool : MergedTools)
        for (MergedKind const& entry : tool.Kinds)
            if (lookup == entry.Tool)
            {
                if (kind)
                    *kind = entry.Kind;

                return &tool;
            }

    return nullptr;
}

char const* LookupOfKind(MergedTool const& tool, std::string_view kind)
{
    for (MergedKind const& entry : tool.Kinds)
        if (kind == entry.Kind)
            return entry.Tool;

    return nullptr;
}

// An argument's name under the merged tool.
std::string MergedKey(std::string_view lookup, std::string const& key)
{
    return lookup == "gathering_spots" && key == "kind" ? std::string("node") : key;
}

// The definition of a merged tool, put together from the definitions of the lookups it stands in
// for: what each kind is for, and every argument with the kinds it belongs to.
nlohmann::json MergedDefinition(MergedTool const& merged, nlohmann::json const& tools)
{
    std::string description = merged.Intro;
    nlohmann::json properties = nlohmann::json::object();
    nlohmann::json kinds = nlohmann::json::array();
    std::map<std::string, std::string> notes; // argument -> what it means for each kind that has it
    for (MergedKind const& entry : merged.Kinds)
        for (auto const& tool : tools)
        {
            if (tool["function"].value("name", std::string()) != entry.Tool)
                continue;

            kinds.push_back(entry.Kind);
            description += Acore::StringFormat(" {}: {}", entry.Kind, tool["function"].value("description", std::string()));
            for (auto const& [key, property] : tool["function"]["parameters"]["properties"].items())
            {
                std::string const name = MergedKey(entry.Tool, key);
                if (!properties.contains(name))
                {
                    properties[name] = property;
                    properties[name].erase("description");
                }
                else if (property.contains("enum") && properties[name].contains("enum"))
                    for (auto const& value : property["enum"])
                        if (std::find(properties[name]["enum"].begin(), properties[name]["enum"].end(), value)
                            == properties[name]["enum"].end())
                            properties[name]["enum"].push_back(value);

                notes[name] += Acore::StringFormat("{}{}: {}", notes[name].empty() ? "" : " ", entry.Kind,
                    property.value("description", std::string()));
            }
        }

    for (auto const& [name, note] : notes)
        properties[name]["description"] = note;

    properties["kind"] = { { "type", "string" }, { "enum", kinds }, { "description", "What it is about." } };
    return { { "type", "function" },
             { "function", { { "name", merged.Name }, { "description", description },
                             { "parameters", { { "type", "object" }, { "properties", properties },
                                               { "required", nlohmann::json::array({ "kind" }) } } } } } };
}

// A compact call as the lookup underneath it. False when it is no compact call.
bool ToClassic(std::string& name, nlohmann::json& arguments)
{
    if (MergedTool const* merged = MergedByName(name))
    {
        char const* const lookup = LookupOfKind(*merged, arguments.value("kind", std::string()));
        if (!lookup)
            return false;

        nlohmann::json out = nlohmann::json::object();
        for (auto const& [key, value] : arguments.items())
            if (key != "kind")
                out[std::string_view(lookup) == "gathering_spots" && key == "node" ? "kind" : key] = value;

        name = lookup;
        arguments = std::move(out);
        return true;
    }

    // Two are the same lookup under a shorter name, with the same arguments.
    if (name == "route" || name == "nearby")
    {
        name = name == "route" ? "flight_paths" : "find_nearby";
        return true;
    }

    if (name != "me")
        return false;

    std::string const about = arguments.value("about", std::string());
    nlohmann::json out = nlohmann::json::object();
    auto const carry = [&](char const* key)
    {
        if (arguments.contains(key))
            out[key] = arguments[key];
    };

    if (about == "bags")
    {
        name = "list_inventory";
        carry("location");
        carry("name");
    }
    else if (about == "sell")
    {
        name = "list_inventory";
        out["sell"] = true;
    }
    else if (about == "upgrades")
    {
        name = "find_items";
        out["upgrades"] = true;
    }
    else if (about == "talents")
        name = "talents";
    else if (about == "reputation")
    {
        name = "reputation";
        carry("faction");
        carry("standing");
    }
    else if (about == "party")
    {
        name = "party_status";
        carry("member");
        carry("detail");
    }
    else if (about == "professions")
        name = "profession_info";
    else
        return false;

    arguments = std::move(out);
    return true;
}

// The other way round, for the worked examples: a lookup as the compact call that stands in for it.
bool ToCompact(std::string& name, nlohmann::json& arguments)
{
    if ((name == "flight_paths" && CompactOn("route")) || (name == "find_nearby" && CompactOn("nearby")))
    {
        name = name == "flight_paths" ? "route" : "nearby";
        return true;
    }

    // The whole-gear search and the plain list of professions belong to "me" when that is on.
    bool const mine = CompactOn("me") && (name == "list_inventory" || name == "talents" || name == "reputation"
        || name == "party_status" || (name == "find_items" && arguments.value("upgrades", false))
        || (name == "profession_info" && arguments.empty()));
    if (!mine)
    {
        char const* kind = nullptr;
        MergedTool const* const merged = MergedOf(name, &kind);
        if (!merged || !CompactOn(merged->Name))
            return false;

        nlohmann::json out = { { "kind", kind } };
        for (auto const& [key, value] : arguments.items())
            out[MergedKey(name, key)] = value;

        name = merged->Name;
        arguments = std::move(out);
        return true;
    }

    nlohmann::json out = nlohmann::json::object();
    auto const carry = [&](char const* key)
    {
        if (arguments.contains(key))
            out[key] = arguments[key];
    };

    if (name == "list_inventory")
    {
        bool const sell = arguments.value("sell", false);
        out["about"] = sell ? "sell" : "bags";
        if (!sell)
        {
            carry("location");
            carry("name");
        }
    }
    else if (name == "find_items" && arguments.value("upgrades", false))
        out["about"] = "upgrades";
    else if (name == "talents")
        out["about"] = "talents";
    else if (name == "reputation")
    {
        out["about"] = "reputation";
        carry("faction");
        carry("standing");
    }
    else if (name == "party_status")
    {
        out["about"] = "party";
        carry("member");
        carry("detail");
    }
    else if (name == "profession_info" && arguments.empty())
        out["about"] = "professions";
    else
        return false;

    name = "me";
    arguments = std::move(out);
    return true;
}

// "what should i sell => list_inventory {...}" with every lookup in it written as its compact call.
std::string CompactExample(std::string const& line)
{
    std::string out;
    std::size_t at = 0;
    while (at < line.size())
    {
        // A call is a tool name, a space and a flat object of arguments.
        std::size_t const open = line.find(" {", at);
        std::size_t const close = open == std::string::npos ? open : line.find('}', open);
        if (close == std::string::npos)
            break;

        std::size_t start = open;
        while (start > at && (std::isalnum(static_cast<unsigned char>(line[start - 1])) || line[start - 1] == '_'))
            --start;

        std::string name = line.substr(start, open - start);
        nlohmann::json arguments = nlohmann::json::parse(line.substr(open + 1, close - open), nullptr, false);
        out += line.substr(at, start - at);
        if (!name.empty() && arguments.is_object() && ToCompact(name, arguments))
            out += name + " " + arguments.dump();
        else
            out += line.substr(start, close + 1 - start);

        at = close + 1;
    }

    return out + line.substr(at);
}

// Text written for the full list of lookups (a result that says "call find_nearby", the tool
// instructions) with the names of the compact tools that are switched on.
std::string CompactNames(std::string text)
{
    auto const rename = [&text](std::string_view from, std::string_view to)
    {
        for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size()))
            text.replace(at, from.size(), to);
    };

    if (CompactOn("route"))
        rename("flight_paths", "route");

    if (CompactOn("nearby"))
        rename("find_nearby", "nearby");

    for (MergedTool const& merged : MergedTools)
        if (CompactOn(merged.Name))
            for (MergedKind const& entry : merged.Kinds)
                rename(entry.Tool, std::string(merged.Name) + " with kind " + entry.Kind);

    return text;
}

std::string ToolDefinitionsFor()
{
    bool const me = CompactOn("me");
    bool const route = CompactOn("route");
    bool const nearby = CompactOn("nearby");
    bool const find = CompactOn("find");
    bool const explain = CompactOn("explain");
    if (!me && !route && !nearby && !find && !explain)
        return ToolDefinitionsJson();

    nlohmann::json tools = nlohmann::json::parse(ToolDefinitionsJson(), nullptr, false);
    nlohmann::json kept = nlohmann::json::array();
    if (me)
        kept.push_back(nlohmann::json::parse(MeDefinition, nullptr, false));

    for (auto& tool : tools)
    {
        std::string const name = tool["function"].value("name", std::string());
        if (me && (name == "list_inventory" || name == "talents" || name == "reputation" || name == "party_status"))
            continue;

        // The whole-gear search moved to the compact tool: the item search no longer offers it.
        if (me && name == "find_items")
        {
            tool["function"]["parameters"]["properties"].erase("upgrades");
            std::string description = tool["function"].value("description", std::string());
            std::size_t const from = description.find(" With upgrades true");
            std::size_t const to = description.find(" Use lookup_item instead");
            if (from != std::string::npos && to != std::string::npos && to > from)
                description.erase(from, to - from);

            tool["function"]["description"] = description;
        }

        // The same lookup under a shorter name and with a shorter description; its arguments stay.
        if (route && name == "flight_paths")
        {
            tool["function"]["name"] = "route";
            tool["function"]["description"] = "Getting somewhere, and the flight points and boats of a place. With "
                "to: the way there from where the player stands, as steps, over flights, boats and zeppelins; for "
                "'how do I get to X', 'can I fly to X', 'is there a boat to X'. Without to: the flight points of the "
                "player's side, closest first, each known or not discovered yet, and the boats of the zone; for "
                "'which flight paths am I missing', 'where is the flight point in X'.";
        }

        if (nearby && name == "find_nearby")
        {
            tool["function"]["name"] = "nearby";
            tool["function"]["description"] = "What is closest to where the player stands right now: NPCs by the "
                "service they offer, mailboxes, and with sells the vendors that stock something. For every "
                "'nearest', 'nearby', 'around here', 'where can I buy X' and 'who sells X' question, one call for "
                "each kind asked about; never answer those from an earlier message or from memory.";
        }

        kept.push_back(tool);
    }

    // Built from the lookups as they stand now (the item search without the whole-gear search when
    // "me" has it), then put in their place.
    for (MergedTool const& merged : MergedTools)
    {
        if (!CompactOn(merged.Name))
            continue;

        nlohmann::json others = nlohmann::json::array();
        others.push_back(MergedDefinition(merged, kept));
        for (auto const& tool : kept)
            if (MergedOf(tool["function"].value("name", std::string())) != &merged)
                others.push_back(tool);

        kept = std::move(others);
    }

    return CompactNames(kept.dump());
}

std::string ToolInstructionsFor()
{
    return CompactNames(ToolInstructions());
}

std::string ClassicToolName(std::string const& name, std::string const& argumentsJson)
{
    std::string classic = name;
    nlohmann::json arguments = nlohmann::json::parse(argumentsJson.empty() ? "{}" : argumentsJson, nullptr, false);
    if (arguments.is_object())
        ToClassic(classic, arguments);

    return classic;
}

std::string ExamplesFor(std::string const& directory, std::string const& question)
{
    constexpr std::size_t MaxExamples = 4;
    if (directory.empty())
        return {};

    std::ifstream file(directory + "/examples.txt");
    if (!file)
        return {};

    // Words that say nothing about what is asked.
    static constexpr std::array<std::string_view, 27> common =
    {
        "the", "and", "for", "from", "with", "you", "your", "this", "that", "are", "can", "does", "did", "have",
        "has", "there", "here", "any", "get", "need", "want", "please", "tell", "show", "much", "now", "some"
    };

    auto const words = [](std::string_view text)
    {
        std::vector<std::string> out;
        std::string const lowered = ToLower(text);
        for (std::size_t i = 0; i < lowered.size();)
        {
            if (!std::isalnum(static_cast<unsigned char>(lowered[i])))
            {
                ++i;
                continue;
            }

            std::size_t end = i;
            while (end < lowered.size() && (std::isalnum(static_cast<unsigned char>(lowered[end])) || lowered[end] == '\''))
                ++end;

            std::string word = lowered.substr(i, end - i);
            i = end;

            // "quests" and "quest", "trains" and "train" are one word here.
            // Two letters count only as dungeon shorthand ("zf", "st", "mc"), not as "is", "my", "to".
            static constexpr std::array<std::string_view, 28> little =
            {
                "is", "do", "my", "in", "to", "of", "at", "me", "we", "it", "on", "or", "an", "as", "be", "by", "go",
                "he", "if", "no", "so", "up", "us", "am", "im", "id", "ok", "hi"
            };
            if (std::find(common.begin(), common.end(), word) != common.end()
                || (word.size() == 2 && std::find(little.begin(), little.end(), word) != little.end()))
                continue;

            if (word.size() > 3 && word.back() == 's')
                word.pop_back();

            if (word.size() >= 2 && std::find(common.begin(), common.end(), word) == common.end()
                && std::find(out.begin(), out.end(), word) == out.end())
                out.push_back(std::move(word));
        }

        return out;
    };

    std::vector<std::string> const asked = words(question);
    if (asked.empty())
        return {};

    std::vector<std::pair<float, std::string>> scored;
    std::string line;
    while (std::getline(file, line))
    {
        std::size_t const arrow = line.find(" => ");
        if (line.empty() || line[0] == '#' || arrow == std::string::npos)
            continue;

        std::vector<std::string> const example = words(std::string_view(line).substr(0, arrow));
        // "where", "what" and the like count towards the score, but an example must share a word
        // about the subject too: "where is the bank" is no model for "where is Thrall".
        static constexpr std::array<std::string_view, 9> asking =
            { "what", "where", "which", "who", "how", "when", "should", "would", "than" };
        std::size_t shared = 0;
        bool subject = false;
        for (std::string const& word : example)
            if (std::find(asked.begin(), asked.end(), word) != asked.end())
            {
                ++shared;
                subject = subject || std::find(asking.begin(), asking.end(), word) == asking.end();
            }

        if (shared && subject)
            scored.push_back({ static_cast<float>(shared) / std::sqrt(static_cast<float>(asked.size() * example.size())),
                               std::string(Trim(line)) });
    }

    std::stable_sort(scored.begin(), scored.end(), [](auto const& a, auto const& b) { return a.first > b.first; });
    std::string out;
    for (std::size_t i = 0; i < std::min(scored.size(), MaxExamples); ++i)
        out += "- " + CompactNames(CompactExample(scored[i].second)) + "\n";

    return out;
}

AnswerStyle LoadStyle(std::string const& directory, std::string const& name)
{
    AnswerStyle style;
    style.Name = "built-in";
    style.Rules =
        "The player sees everything you write as you write it. Before a lookup write nothing, or at most five "
        "words such as \"Checking sources.\"; never explain your plan, and never start or draft the answer until "
        "all your lookups are done. Write the answer once, at the end. "
        "The player can hover an item link to see its tooltip, so do not list what the tooltip already shows: "
        "item level, required level, quality, stats, armor or damage. Item level in the data is for your own "
        "comparisons only; never quote it. Mention a level only when it decides the advice, for example that "
        "the player cannot equip an item yet, and then give the required level, never the item level. "
        "Say why an item is worth getting instead.";
    style.Reminder =
        "(Reminder for your answer: refer to items, quests and NPCs as [[item:ID]], [[quest:ID]], [[npc:ID]] "
        "only. The link's tooltip already shows stats, armor, quality, item level and level requirement, so do "
        "not write any of those; say only why it fits and where it comes from.)";

    bool const plainName = !name.empty() && std::all_of(name.begin(), name.end(), [](unsigned char c)
    {
        return std::isalnum(c) || c == '-' || c == '_';
    });
    if (directory.empty() || !plainName)
        return style;

    std::ifstream stream(directory + "/" + name + ".txt", std::ios::binary);
    std::string text(MaxGuideBytes, '\0');
    stream.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<std::size_t>(stream.gcount()));
    if (Trim(text).empty())
    {
        LOG_ERROR("module.aicompanion", "mod-ai-companion: style \"{}\" cannot be read from {}; using the built-in "
            "style", name, directory);
        return style;
    }

    constexpr std::string_view rowsMark = "#rows";
    constexpr std::string_view formMark = "#rows-form";
    constexpr std::string_view reminderMark = "---reminder---";
    std::string_view rest = text;
    style.Form = Trim(rest).substr(0, formMark.size()) == formMark;
    style.Rows = style.Form || Trim(rest).substr(0, rowsMark.size()) == rowsMark;
    if (style.Rows)
        rest = Trim(rest).substr(style.Form ? formMark.size() : rowsMark.size());

    std::size_t const split = rest.find(reminderMark);
    style.Name = name;
    style.Rules = std::string(Trim(rest.substr(0, split)));
    style.Reminder = split == std::string_view::npos ? std::string()
                                                     : std::string(Trim(rest.substr(split + reminderMark.size())));
    return style;
}

std::string RunTool(Player* player, std::string const& name, std::string const& argumentsJson);

std::string ExecuteClassic(Player* player, std::string const& name, std::string const& argumentsJson, bool* usable,
    RowBook* rows);

void SetQuestionText(std::string_view text)
{
    QuestionText = ToLower(text);
}

std::string ExecuteTool(Player* player, std::string const& name, std::string const& argumentsJson, bool* usable,
    RowBook* rows)
{
    // A compact tool is checked against its own definition, then run as the lookup underneath it.
    if (name == "me")
    {
        nlohmann::json arguments = nlohmann::json::parse(argumentsJson.empty() ? "{}" : argumentsJson, nullptr, false);
        nlohmann::json const definition = nlohmann::json::parse(MeDefinition, nullptr, false);
        std::string const problem = arguments.is_object()
            ? ArgumentProblem(definition["function"]["parameters"], arguments)
            : std::string("The arguments are not a JSON object.");
        std::string classic = name;
        if (!problem.empty() || !ToClassic(classic, arguments))
        {
            if (usable)
                *usable = false;

            return (problem.empty() ? std::string("Give about: bags, sell, upgrades, talents, reputation, party or "
                                                  "professions.")
                                    : problem)
                + " Nothing was looked up; call the tool again with corrected arguments.";
        }

        return CompactNames(ExecuteClassic(player, classic, arguments.dump(), usable, rows));
    }

    if (MergedTool const* merged = MergedByName(name))
    {
        nlohmann::json arguments = nlohmann::json::parse(argumentsJson.empty() ? "{}" : argumentsJson, nullptr, false);
        nlohmann::json const definition =
            MergedDefinition(*merged, nlohmann::json::parse(ToolDefinitionsJson(), nullptr, false));
        std::string const problem = arguments.is_object()
            ? ArgumentProblem(definition["function"]["parameters"], arguments)
            : std::string("The arguments are not a JSON object.");
        std::string classic = name;
        if (!problem.empty() || !ToClassic(classic, arguments))
        {
            if (usable)
                *usable = false;

            std::string kinds;
            for (MergedKind const& entry : merged->Kinds)
                kinds += (kinds.empty() ? "" : ", ") + std::string(entry.Kind);

            return (problem.empty() ? "Give kind: one of " + kinds + "." : problem)
                + " Nothing was looked up; call the tool again with corrected arguments.";
        }

        bool worked = true;
        std::string result = ExecuteClassic(player, classic, arguments.dump(), &worked, rows);
        // A name asked for as the wrong kind of thing: a quest searched as an NPC ("can I solo The Grimtotem
        // Weapon"), a place as an object, an item as a quest. The model then said "can't find" or answered from
        // memory. The server tries the name as each other kind and gives the first that knows it.
        static constexpr struct { char const* Tool; char const* Key; char const* Label; } nameLookups[] =
        {
            { "lookup_quest", "query", "quest" }, { "lookup_item", "query", "item" }, { "lookup_npc", "query", "NPC" },
            { "lookup_object", "query", "object" }, { "zone_info", "zone", "zone or place" },
            { "lookup_dungeon", "name", "dungeon, raid or battleground" }, { "lookup_spell", "query", "spell" }
        };
        if (!worked && std::string_view(merged->Name) == "explain")
        {
            std::string named;
            for (auto const& lookup : nameLookups)
                if (classic == lookup.Tool)
                    named = std::string(Trim(StringArgument(arguments, lookup.Key)));

            // A name, not an id: an id says what kind it is.
            if (named.size() >= 3 && named.find(':') == std::string::npos
                && !std::all_of(named.begin(), named.end(), [](unsigned char c) { return std::isdigit(c) != 0; }))
                for (auto const& lookup : nameLookups)
                {
                    if (classic == lookup.Tool)
                        continue;

                    bool hit = true;
                    std::string const other = ExecuteClassic(player, lookup.Tool,
                        nlohmann::json{ { lookup.Key, named } }.dump(), &hit, rows);
                    if (!hit)
                        continue;

                    worked = true;
                    result = Acore::StringFormat("Nothing of the kind asked for is called \"{}\", but a {} is; this is "
                        "that {}'s data (say what it is):\n", named, lookup.Label, lookup.Label) + other;
                    break;
                }
        }

        if (usable)
            *usable = worked;

        return CompactNames(result);
    }

    // The same lookup under a shorter name: its arguments are checked as that lookup's.
    if (name == "route" || name == "nearby")
        return CompactNames(ExecuteClassic(player, name == "route" ? "flight_paths" : "find_nearby", argumentsJson,
            usable, rows));

    return CompactNames(ExecuteClassic(player, name, argumentsJson, usable, rows));
}

std::string ExecuteClassic(Player* player, std::string const& name, std::string const& argumentsJson, bool* usable,
    RowBook* rows)
{
    LastLookupMissed = false;
    ActiveRows = rows;
    ActivePlayer = player;
    ListTotal = 0;
    ListMixed = false;
    std::size_t const rowsBefore = rows ? rows->Size() : 0;
    LookupFirstRow = rowsBefore;
    std::string result = RunTool(player, name, argumentsJson);
    ActiveRows = nullptr;
    ActivePlayer = nullptr;
    SourceRowsWanted = false;

    // Some lookups register their rows before sorting the lines; the model reads the handles as
    // line numbers ("R4 to R6"), so they are made to count up in the order shown.
    if (rows)
        result = NumberRowsAsShown(result, rowsBefore, *rows);
    if (usable)
        *usable = !LastLookupMissed;

    // Only lists the lookup has ranked (best or nearest first) are cut to the top entries; a bag, a
    // vendor's stock, a quest chain or a group is shown whole.
    static constexpr std::array<std::string_view, 7> ranked =
        { "find_items", "find_nearby", "find_quests", "loot_table", "zone_creatures", "flight_paths",
          "gathering_spots" };
    // A vendor's stock is one kind of thing and is handed over whole: six of twelve wares shown read as
    // all of them.
    if (rows && (name == "npc_offers" || name == "class_spells"))
        NoteWholeLists(result, *rows);

    return rows && std::find(ranked.begin(), ranked.end(), name) != ranked.end()
        ? KeepTopRows(result, MaxRowsPerLookup, *rows, true, ListTotal, !ListMixed) : result;
}

// --- One thing asked about: the whole picture ---------------------------------------------------
// A question about one item or one NPC gets everything the server has that hangs on it, in one result:
// the player asked about that thing and wants the full picture, judged for the character's level
// ("tell me about the npc X" came back as one row with its place and nothing else).

// The id of the one thing a lookup result is about: the only line that starts with "item:" or "npc:".
// 0 when the result lists several matches (a search, not an explanation) or none.
uint32 OnlyEntry(std::string const& result, std::string_view prefix)
{
    uint32 found = 0;
    std::size_t count = 0;
    for (std::size_t at = 0; at != std::string::npos && at < result.size();)
    {
        if (result.compare(at, prefix.size(), prefix) == 0)
        {
            ++count;
            ParseId(std::string_view(result).substr(at + prefix.size(),
                result.find_first_not_of("0123456789", at + prefix.size()) - at - prefix.size()), found);
        }

        at = result.find('\n', at);
        if (at != std::string::npos)
            ++at;
    }

    return count == 1 ? found : 0;
}

// The quests an NPC gives, takes, or is the target of, nearest to the character's level first, each
// with where the character stands with it.
std::string NpcQuests(Player* player, uint32 entry)
{
    struct Line { int32 Off; uint32 Quest; char const* Role; };
    std::vector<Line> lines;
    int32 const level = player ? player->GetLevel() : 0;
    auto const add = [&](uint32 questId, char const* role)
    {
        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!quest || IsPlaceholderName(ToLower(quest->GetTitle())))
            return;

        for (Line& line : lines)
            if (line.Quest == questId)
            {
                if (std::string_view(line.Role) == "gives" && std::string_view(role) == "takes")
                    line.Role = "gives and takes";

                return;
            }

        int32 const questLevel = quest->GetQuestLevel() > 0 ? quest->GetQuestLevel() : level;
        lines.push_back({ level ? std::abs(questLevel - level) : 0, questId, role });
    };
    for (auto const& [creature, quest] : *sObjectMgr->GetCreatureQuestRelationMap())
        if (creature == entry)
            add(quest, "gives");

    for (auto const& [creature, quest] : *sObjectMgr->GetCreatureQuestInvolvedRelationMap())
        if (creature == entry)
            add(quest, "takes");

    for (auto const& [questId, quest] : sObjectMgr->GetQuestTemplates())
        for (uint32 i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
            if (quest->RequiredNpcOrGo[i] == static_cast<int32>(entry) && quest->RequiredNpcOrGoCount[i])
                add(questId, "is the target of");

    // The quests that need an item it drops ("tell me about Mosh'Ogg Lord" said nothing of the key it carries
    // for a quest). Which quests need which item is worked out once.
    static std::unordered_map<uint32, std::vector<uint32>> const neededBy = []
    {
        std::unordered_map<uint32, std::vector<uint32>> out;
        for (auto const& [questId, quest] : sObjectMgr->GetQuestTemplates())
            for (uint32 i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; ++i)
                if (quest->RequiredItemId[i] && quest->RequiredItemCount[i])
                    out[quest->RequiredItemId[i]].push_back(questId);

        return out;
    }();
    if (CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry); creature && creature->lootid)
    {
        std::map<uint32, Drop> drops;
        CollectLoot(Sources(), LOOT_KIND_CREATURE, creature->lootid, false, 0.0f, 0, drops);
        for (auto const& [itemId, drop] : drops)
            if (auto const needed = neededBy.find(itemId); needed != neededBy.end())
                for (uint32 const questId : needed->second)
                    add(questId, "drops an item for");
    }

    if (lines.empty())
        return {};

    std::stable_sort(lines.begin(), lines.end(), [](Line const& a, Line const& b) { return a.Off < b.Off; });
    constexpr std::size_t MaxNpcQuests = 8;
    std::string out = Acore::StringFormat("Quests it is part of ({}{}):\n", lines.size(),
        lines.size() > MaxNpcQuests ? ", those nearest to the character's level first" : "");
    for (std::size_t i = 0; i < std::min(lines.size(), MaxNpcQuests); ++i)
    {
        Quest const* quest = sObjectMgr->GetQuestTemplate(lines[i].Quest);
        std::string const stage = player ? StagePart(StageOf(player, *quest), *quest) : std::string();
        out += Acore::StringFormat("- {} quest:{} {} (level {}){}\n", lines[i].Role, lines[i].Quest, quest->GetTitle(),
            QuestLevelText(player, *quest),
            DisplayRow(Parts({ Acore::StringFormat("[[quest:{}]]", lines[i].Quest), Dim(lines[i].Role),
                Dim("level " + QuestLevelText(player, *quest)), stage })));
    }

    if (lines.size() > MaxNpcQuests)
        out += Acore::StringFormat("- ({} more not listed)\n", lines.size() - MaxNpcQuests);

    return out;
}

std::string WholeItem(Player* player, uint32 itemId)
{
    return "\nWhere it comes from:\n" + ItemSources(player, Acore::StringFormat("item:{}", itemId))
        + "Explain (the server's data on this one item): the player asked about this item and wants the full "
          "picture for the character's level: show the item's entry and the entries of where it comes from, then "
          "one sentence with what the entries do not say (its stats or use, whether it is worth getting "
          "now). The sources are already here: do not look them up again.\n";
}

std::string WholeNpc(Player* player, uint32 entry)
{
    CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
    if (!creature)
        return {};

    std::string out = "\n" + NpcQuests(player, entry);
    // Whether a hunter can tame it: "can a hunter tame Den Mother" got rows that did not say.
    if (creature->type == CREATURE_TYPE_BEAST)
    {
        CreatureFamilyEntry const* family = sCreatureFamilyStore.LookupEntry(creature->family);
        std::string const kind = family && family->Name[LOCALE_enUS] ? ToLower(family->Name[LOCALE_enUS]) : std::string("beast");
        bool const tameable = creature->IsTameable(true);
        bool const exotic = tameable && !creature->IsTameable(false);
        std::string const line = tameable
            ? Acore::StringFormat("A hunter can tame it: {}{}, level {}.", kind, exotic ? " (an exotic pet)" : "",
                  creature->minlevel == creature->maxlevel ? std::to_string(creature->minlevel)
                      : Acore::StringFormat("{}-{}", creature->minlevel, creature->maxlevel))
            : std::string("A hunter cannot tame it.");
        out += "\nTaming: " + line + DisplayRow(line) + "\n";
    }

    std::string const reference = Acore::StringFormat("npc:{}", entry);
    if (player && (creature->npcflag & (UNIT_NPC_FLAG_VENDOR_MASK | UNIT_NPC_FLAG_VENDOR_FOOD | UNIT_NPC_FLAG_TRAINER
            | UNIT_NPC_FLAG_TRAINER_CLASS | UNIT_NPC_FLAG_TRAINER_PROFESSION)))
        out += "\nWhat it sells or teaches:\n" + NpcOffers(player, reference, 0, 0) + "\n";

    if (player && creature->lootid)
    {
        nlohmann::json loot;
        loot["npc"] = reference;
        out += "\nWhat it drops:\n" + LootTable(player, loot) + "\n";
    }

    return out + "Explain (the server's data on this one NPC): the player asked about this NPC and wants the full "
        "picture for the character's level: show its own entry, then the entries of its quests, what it sells or "
        "teaches and what it drops, as far as they are listed above, and one sentence with what matters "
        "most about it for this character. All of it is already here: do not look it up again.\n";
}

std::string RunTool(Player* player, std::string const& name, std::string const& argumentsJson)
{
    nlohmann::json parsed = nlohmann::json::parse(argumentsJson, nullptr, false);
    if (!parsed.is_object())
        return Miss("The arguments were not a valid JSON object.");

    // One name for one thing in every tool. The names some tools used before are still read, so
    // recorded questions and a model that remembers them keep working.
    static constexpr std::pair<std::string_view, std::string_view> renamed[] =
        { { "from_level", "min_level" }, { "to_level", "max_level" }, { "filter", "name" } };
    for (auto const& [before, now] : renamed)
        if (auto const found = parsed.find(before); found != parsed.end() && !parsed.contains(now))
        {
            parsed[std::string(now)] = *found;
            parsed.erase(std::string(before));
        }

    nlohmann::json const& arguments = parsed;

    // Checked against the tool's own definition, so a made-up argument or value is named to the
    // model instead of being silently ignored.
    static nlohmann::json const definitions = nlohmann::json::parse(ToolDefinitionsJson(), nullptr, false);
    bool known = false;
    for (auto const& tool : definitions)
        if (tool["function"].value("name", std::string()) == name)
        {
            known = true;
            std::string const problem = ArgumentProblem(tool["function"]["parameters"], arguments);
            if (!problem.empty())
                return Miss(problem + " Nothing was looked up; call the tool again with corrected arguments.");
        }

    if (!known)
        return Miss("There is no tool named " + name + ".");

    // Lookups about the world work with nobody online; the ones about a character need one.
    static constexpr std::array<std::string_view, 7> worldOnly =
        { "lookup_item", "item_sources", "lookup_npc", "lookup_object", "lookup_quest", "lookup_spell", "read_guide" };
    if (!player && std::find(worldOnly.begin(), worldOnly.end(), name) == worldOnly.end())
        return Miss(name + " reads a character (position, bags, quests, group), and none is online for this "
                           "lookup. Without one only these work: lookup_item, item_sources, lookup_npc, "
                           "lookup_object, lookup_quest, lookup_spell, read_guide.");

    if (name == "find_items")
        return FindItems(player, arguments);

    if (name == "find_nearby")
        return FindNearby(player, arguments);

    if (name == "find_quests")
        return FindQuests(player, arguments);

    if (name == "loot_table")
        return LootTable(player, arguments);

    if (name == "profession_info")
        return ProfessionInfo(player, arguments);

    if (name == "party_status")
        return PartyStatus(player, arguments);

    if (name == "npc_offers")
        return NpcOffers(player, Trim(StringArgument(arguments, "npc")), UIntArgument(arguments, "min_level", 0),
            UIntArgument(arguments, "max_level", 0));

    if (name == "lookup_dungeon")
        return LookupDungeon(player, arguments);

    if (name == "class_spells")
        return ClassSpells(player, arguments);

    if (name == "flight_paths")
        return FlightPaths(player, arguments);

    if (name == "reputation")
        return Reputation(player, arguments);

    if (name == "gathering_spots")
        return GatheringSpots(player, arguments);

    if (name == "zone_creatures")
        return BoolArgument(arguments, "rare") ? RareSpawns(player, arguments) : ZoneCreatures(player, arguments);

    if (name == "zone_info")
        return ZoneInfo(player, arguments);

    if (name == "talents")
        return Talents(player);

    if (name == "read_guide")
        return ReadGuide(StringArgument(arguments, "name"));

    if (name == "list_inventory")
        return BoolArgument(arguments, "sell")
            ? SellCandidates(player)
            : ListInventory(player, StringArgument(arguments, "location"), StringArgument(arguments, "name"));

    std::string const queryText = StringArgument(arguments, "query");
    if (Trim(queryText).empty())
        return Miss("The query argument is missing.");

    auto const one = [&](std::string_view query)
    {
        if (name == "lookup_item")
        {
            std::string out = LookupItem(player, query);
            uint32 const only = LastLookupMissed ? 0 : OnlyEntry(out, "item:");
            if (only)
                out += WholeItem(player, only);

            // The question names another class ("is X good for a warrior", "can a rogue use X"): whether THAT
            // class can use the item, by the class rules. The asker's own verdict was read as the answer: a
            // priest's "cannot use" became "a warrior can't wear leather".
            std::string const forClass = ToLower(std::string(Trim(StringArgument(arguments, "for_class"))));
            ItemTemplate const* proto = only ? sObjectMgr->GetItemTemplate(only) : nullptr;
            if (proto && !forClass.empty())
                for (uint8 cls = 1; cls < sChrClassesStore.GetNumRows(); ++cls)
                    if (ToLower(ClassNameOf(cls)) == forClass)
                    {
                        uint32 const top = sWorld->getIntConfig(CONFIG_MAX_PLAYER_LEVEL);
                        bool const wearable = proto->Class == ITEM_CLASS_WEAPON || proto->Class == ITEM_CLASS_ARMOR;
                        bool const allowed = static_cast<int32>(proto->AllowableClass) == -1
                            || (proto->AllowableClass & (1u << (cls - 1)));
                        bool const can = allowed && (!wearable || ClassUsesAs(cls, top, *proto));
                        std::string const row = Acore::StringFormat("A {} {} use [[item:{}]]{}.", ClassNameOf(cls),
                            can ? Good("can") : Bad("cannot"), only,
                            proto->RequiredLevel > 1 ? Acore::StringFormat(" (it requires level {})", proto->RequiredLevel)
                                                     : std::string());
                        out += Acore::StringFormat("Verdict (worked out by the server) for the class asked about: a {} {} "
                            "use this item{}. The verdict above is for the ASKER's own class; this one answers the "
                            "question.{}\n", ClassNameOf(cls), can ? "CAN" : "CANNOT",
                            allowed ? "" : " (it is limited to other classes)", DisplayRow(row));
                    }

            return out;
        }

        if (name == "item_sources")
            return ItemSources(player, query);

        if (name == "lookup_quest")
            return LookupQuest(player, query);

        if (name == "quest_chain")
            return QuestChain(player, query);

        if (name == "lookup_spell")
            return LookupSpell(player, query);

        if (name == "lookup_npc")
        {
            std::string out = LookupNpc(query);
            if (uint32 const only = LastLookupMissed ? 0 : OnlyEntry(out, "npc:"))
                out += WholeNpc(player, only);

            return out;
        }

        if (name == "lookup_object")
            return LookupObject(query);

        return Miss("There is no tool named " + name + ".");
    };

    // "quest:208; quest:1446": several things in one lookup, so a question about a handful of
    // quests or items does not use up its lookups one thing at a time.
    static constexpr std::array<std::string_view, 3> several = { "lookup_item", "item_sources", "lookup_quest" };
    if (queryText.find(';') == std::string::npos
        || std::find(several.begin(), several.end(), name) == several.end())
        return one(Trim(queryText));

    std::string out;
    std::size_t parts = 0;
    bool anyFound = false;
    for (std::size_t start = 0; start <= queryText.size();)
    {
        std::size_t const end = std::min(queryText.find(';', start), queryText.size());
        std::string_view const part = Trim(std::string_view(queryText).substr(start, end - start));
        start = end + 1;
        if (part.empty())
            continue;

        if (++parts > MaxQueriesPerLookup)
        {
            out += Acore::StringFormat("(Only the first {} were looked up; ask for the others in another call.)\n",
                MaxQueriesPerLookup);
            break;
        }

        LastLookupMissed = false;
        std::string const result = one(part);
        anyFound = anyFound || !LastLookupMissed;
        out += Acore::StringFormat("=== {} ===\n{}{}", part, result,
            result.empty() || result.back() != '\n' ? "\n" : "");
    }

    // One of them found is a lookup that worked.
    LastLookupMissed = !anyFound;
    return out;
}

std::string LinkName(std::string_view body);

// 'd', 'g', 'w' or 'b' for the kinds of marker that style a piece of text; 0 for anything else.
char StyleLetter(std::string_view kind)
{
    return kind == "dim" ? 'd' : kind == "good" ? 'g' : kind == "warn" ? 'w' : kind == "bad" ? 'b' : '\0';
}

// "2g 60s" for an amount in copper: only the coins that are not zero.
std::string ShortMoney(uint32 copper)
{
    std::string out;
    if (copper / GOLD)
        out += Acore::StringFormat("{}g", copper / GOLD);

    if ((copper % GOLD) / SILVER)
        out += Acore::StringFormat("{}{}s", out.empty() ? "" : " ", (copper % GOLD) / SILVER);

    if (copper % SILVER || out.empty())
        out += Acore::StringFormat("{}{}c", out.empty() ? "" : " ", copper % SILVER);

    return out;
}

std::string ResolveLink(std::string_view marker)
{
    std::size_t const colon = marker.find(':');
    if (colon == std::string_view::npos)
        return {};

    std::string const kind = ToLower(Trim(marker.substr(0, colon)));

    // Styled parts of a row: "\Lt<style>^<text>\E" with style d(im), g(ood), w(arn), b(ad), and
    // money as "\L$<copper>\E".
    if (StyleLetter(kind))
    {
        std::string const text = CleanName(Trim(marker.substr(colon + 1)), 120);
        return text.empty() ? std::string() : Acore::StringFormat("\\Lt{}^{}\\E", StyleLetter(kind), text);
    }

    if (kind == "money")
    {
        uint32 copper = 0;
        return ParseId(Trim(marker.substr(colon + 1)), copper) && copper
            ? Acore::StringFormat("\\L${}\\E", copper) : std::string();
    }

    if (kind == "member")
    {
        // A character by name: the group members the model was shown.
        GroupMember member;
        if (!DescribeCharacter(std::string(Trim(marker.substr(colon + 1))), member))
            return {};

        return Acore::StringFormat("\\Lm{}^{}^{}^{}^{}^{}\\E", CleanName(member.Name, 20), member.Level,
            CleanName(member.Class, 20),
            CleanName((member.Spec.empty() ? std::string() : member.Spec + " talents")
                + (member.Bot ? std::string(member.Spec.empty() ? "" : ", ") + "bot in " + member.BotRole + " mode"
                              : member.Role.empty() ? std::string() : ", " + member.Role), 60),
            member.Online ? Acore::StringFormat("{:.0f}", member.ItemLevel) : std::string(),
            CleanName(!member.Online ? std::string("offline") : member.Dead ? "dead" : member.Zone, 50));
    }

    if (kind == "loc")
    {
        // loc:<zone id>:<x>:<y>, as the tools write it after a place name.
        std::string_view rest = marker.substr(colon + 1);
        std::size_t const first = rest.find(':');
        std::size_t const second = first == std::string_view::npos ? first : rest.find(':', first + 1);
        uint32 zoneId = 0;
        if (second == std::string_view::npos || !ParseId(Trim(rest.substr(0, first)), zoneId))
            return {};

        // A row may give the link a label of its own, "loc:440:58.9:53.0:The Noxious Lair": the
        // link then shows that name, and the coordinates stay in its tooltip.
        std::size_t const third = rest.find(':', second + 1);
        std::string const x(Trim(rest.substr(first + 1, second - first - 1)));
        std::string const y(Trim(rest.substr(second + 1,
            third == std::string_view::npos ? third : third - second - 1)));
        std::string const label = third == std::string_view::npos ? std::string()
                                                                  : CleanName(Trim(rest.substr(third + 1)), 40);
        AreaTableEntry const* zone = sAreaTableStore.LookupEntry(zoneId);
        auto const isNumber = [](std::string const& text)
        {
            return !text.empty() && text.size() <= 5
                && text.find_first_not_of("0123456789.") == std::string::npos;
        };

        if (!zone || !zone->area_name[LOCALE_enUS] || !isNumber(x) || !isNumber(y))
            return {};

        return Acore::StringFormat("\\Lp{}^{}^{}^{}{}\\E", zoneId, x, y, CleanName(zone->area_name[LOCALE_enUS], 60),
            // A place written without a name of its own shows its zone's name, not bare numbers; the
            // coordinates are in the tooltip.
            "^" + (label.empty() ? CleanName(zone->area_name[LOCALE_enUS], 40) : label));
    }

    if (kind == "dungeon")
    {
        // The model sometimes has only the name ("dungeon:Zul'Farrak"), from a result that named the
        // place without its id. The plain version of the dungeon is meant, not the heroic one.
        std::string_view const text = Trim(marker.substr(colon + 1));
        if (!text.empty() && !std::isdigit(static_cast<unsigned char>(text.front())))
        {
            std::string const wanted = ToLower(text);
            for (uint32 i = 0; i < sLFGDungeonStore.GetNumRows(); ++i)
            {
                LFGDungeonEntry const* candidate = sLFGDungeonStore.LookupEntry(i);
                if (candidate && candidate->Name[LOCALE_enUS] && candidate->TypeID != 5
                    && DungeonTypeName(*candidate) && ToLower(candidate->Name[LOCALE_enUS]) == wanted)
                    return ResolveLink("dungeon:" + std::to_string(candidate->ID));
            }

            return {};
        }
    }

    std::string_view digits = Trim(marker.substr(colon + 1));
    std::size_t length = 0;
    while (length < digits.size() && std::isdigit(static_cast<unsigned char>(digits[length])))
        ++length;

    uint32 id = 0;
    if (!ParseId(digits.substr(0, length), id))
        return {};

    if (kind == "item")
    {
        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(id);
        return proto ? Acore::StringFormat("\\Li{}^{}^{}\\E", id, proto->Quality, CleanName(proto->Name1, 80))
                     : std::string();
    }

    if (kind == "quest")
    {
        Quest const* quest = sObjectMgr->GetQuestTemplate(id);
        return quest ? Acore::StringFormat("\\Lq{}^{}^{}\\E", id, quest->GetQuestLevel(),
                           CleanName(quest->GetTitle(), 80))
                     : std::string();
    }

    if (kind == "dungeon")
    {
        LFGDungeonEntry const* dungeon = sLFGDungeonStore.LookupEntry(id);
        if (!dungeon || !dungeon->Name[LOCALE_enUS] || !DungeonTypeName(*dungeon))
            return {};

        return Acore::StringFormat("\\Ld{}^{}^{}^{}\\E", id, CleanName(dungeon->Name[LOCALE_enUS], 80),
            CleanName(DungeonTypeName(*dungeon), 40), CleanName(InstanceEntrance(dungeon->MapID), 60));
    }

    if (kind == "spell")
    {
        SpellInfo const* spell = sSpellMgr->GetSpellInfo(id);
        return spell && spell->SpellName[LOCALE_enUS]
            ? Acore::StringFormat("\\Ls{}^{}\\E", id, CleanName(spell->SpellName[LOCALE_enUS], 60)) : std::string();
    }

    if (kind == "object")
    {
        GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(id);
        return object ? Acore::StringFormat("\\Lo{}^{}^{}\\E", id, CleanName(object->name, 60),
                            CleanName(PlainLocation(ObjectLocation(id)), 60))
                      : std::string();
    }

    if (kind == "npc")
    {
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(id);
        return creature ? Acore::StringFormat("\\Ln{}^{}^{}^{}^{}\\E", id, CleanName(creature->Name, 60),
                              CleanName(creature->SubName, 40), LevelText(*creature),
                              CleanName(PlainLocation(NpcLocation(id)), 60))
                        : std::string();
    }

    return {};
}

// Whether a name is also the name of a zone or a place in one. Read from the area table once.
bool IsPlaceName(std::string const& name)
{
    static std::unordered_set<std::string> const places = []
    {
        std::unordered_set<std::string> out;
        for (AreaTableEntry const* area : sAreaTableStore)
            if (area && area->area_name[LOCALE_enUS])
                out.insert(ToLower(area->area_name[LOCALE_enUS]));

        return out;
    }();

    return places.count(ToLower(name)) != 0;
}

void CollectLinkNames(std::string_view text, LinkNames& names)
{
    for (std::string_view const kind : { std::string_view("item:"), std::string_view("quest:"),
                                         std::string_view("npc:"), std::string_view("dungeon:"),
                                         std::string_view("object:") })
        for (std::size_t at = text.find(kind); at != std::string_view::npos; at = text.find(kind, at + 1))
        {
            if (names.size() >= MaxLinkNames)
                return;

            if (at && IsWordChar(text[at - 1]))
                continue;

            std::size_t end = at + kind.size();
            while (end < text.size() && std::isdigit(static_cast<unsigned char>(text[end])))
                ++end;

            uint32 id = 0;
            if (!ParseId(text.substr(at + kind.size(), end - at - kind.size()), id))
                continue;

            std::string name;
            if (kind == "item:")
            {
                if (ItemTemplate const* proto = sObjectMgr->GetItemTemplate(id))
                    name = proto->Name1;
            }
            else if (kind == "quest:")
            {
                if (Quest const* quest = sObjectMgr->GetQuestTemplate(id))
                    name = quest->GetTitle();
            }
            else if (kind == "object:")
            {
                if (GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(id))
                    name = object->name;
            }
            else if (kind == "dungeon:")
            {
                LFGDungeonEntry const* dungeon = sLFGDungeonStore.LookupEntry(id);
                if (dungeon && dungeon->Name[LOCALE_enUS])
                    name = dungeon->Name[LOCALE_enUS];
            }
            else if (CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(id))
                name = creature->Name;

            // Short names are too likely to be ordinary words; brackets would break the marker syntax.
            if (name.size() < MinLinkNameBytes || name.find_first_of("[]|\n") != std::string::npos)
                continue;

            // A quest, creature or item named after a place ("Hammerfall" the quest): the plain word in
            // a sentence nearly always means the place, so it is not turned into a link.
            if (kind != "dungeon:" && IsPlaceName(name))
                continue;

            // A quest and the item it is about often share a name ("Divino-matic Rod"). Both are
            // kept, one of each kind, and where the name is written decides which was meant.
            std::string const target = std::string(kind) + std::to_string(id);
            auto const [known, added] = names.emplace(std::move(name), target);
            if (!added && ("|" + known->second + "|").find("|" + std::string(kind)) == std::string::npos)
                known->second += "|" + target;
        }
}

std::string PlainAnswer(std::string_view linked)
{
    std::string out;
    for (std::size_t i = 0; i < linked.size();)
    {
        std::size_t const close = linked.compare(i, 2, "[[") == 0 ? linked.find("]]", i) : std::string_view::npos;
        if (close == std::string_view::npos)
        {
            out += linked[i++];
            continue;
        }

        std::string_view const body = linked.substr(i + 2, close - i - 2);

        // A waypoint ("loc:440:51.2:28.7:>193 yd SW;Gadgetzan") is not text the player reads: it is
        // what a click on the link before it does.
        if (std::size_t const way = body.find(":>"); body.compare(0, 4, "loc:") == 0 && way != std::string_view::npos)
        {
            i = close + 2;
            while (i < linked.size() && linked[i] == ' ')
                ++i;

            if (i >= linked.size() || linked[i] == '\n')
                while (!out.empty() && out.back() == ' ')
                    out.pop_back();

            continue;
        }

        std::string name = LinkName(body);
        if (body.compare(0, 4, "loc:") == 0)
            name = PlainLocation(" [[" + std::string(body) + "]]").substr(1);

        // A link that resolves to nothing is not shown at all. A styled part or an amount of money
        // is ordinary words; only links get brackets.
        std::string const kind = ToLower(Trim(body.substr(0, body.find(':'))));
        if (StyleLetter(kind) || kind == "money")
            out += name;
        else if (!name.empty())
            out += "[" + name + "]";

        i = close + 2;
    }

    return out;
}

std::string ModelView(std::string const& result, RowBook const& rows, std::string_view tool, uint32 characterLevel)
{
    struct Entry
    {
        std::size_t Handle = 0;
        int         Yards = -1;
        int         Low = 0; // level, or the low end of a level range
        int         High = 0;
    };

    auto const number = [](std::string_view text, std::size_t at, int& value)
    {
        std::size_t const from = at;
        for (value = 0; at < text.size() && std::isdigit(static_cast<unsigned char>(text[at])) && value < 100000; ++at)
            value = value * 10 + (text[at] - '0');

        return at - from;
    };

    std::vector<Entry> entries;
    std::vector<std::string> picks; // what the server concluded about single entries
    std::string out;
    for (std::size_t start = 0; start < result.size();)
    {
        std::size_t const end = std::min(result.find('\n', start), result.size());
        std::string_view const line = std::string_view(result).substr(start, end - start);
        start = end + 1;

        std::size_t const tag = line.rfind(RowTag);
        int handle = 0;
        std::size_t digits = 0;
        if (tag != std::string_view::npos && tag + RowTag.size() < line.size() && line[tag + RowTag.size()] == 'R')
            digits = number(line, tag + RowTag.size() + 1, handle);

        std::string const* row = digits ? rows.Find(static_cast<std::size_t>(handle)) : nullptr;
        constexpr std::string_view PickMark = " ^pick:";
        if (!row)
        {
            // An entry that lost its code keeps its text, without the server's remark on it.
            out.append(line.substr(0, line.find(PickMark)));
            out += '\n';
            continue;
        }

        // The row as the player reads it, its parts set apart.
        std::string shows = PlainAnswer(*row);
        for (std::size_t at = shows.find("  "); at != std::string::npos; at = shows.find("  ", at + 3))
            shows.replace(at, 2, " | ");

        std::string_view also = Trim(line.substr(0, tag));
        if (std::size_t const pick = also.find(PickMark); pick != std::string_view::npos)
        {
            if (picks.size() < 3)
                picks.push_back(Acore::StringFormat("R{} {}", handle, Trim(also.substr(pick + PickMark.size()))));

            also = Trim(also.substr(0, pick));
        }

        if (also.size() > 2 && also[0] == '-' && also[1] == ' ')
            also.remove_prefix(2);

        out += Acore::StringFormat("R{} shows: {}. Also: {}{}\n", handle, shows, also,
            line.substr(tag + RowTag.size() + 1 + digits));

        Entry entry;
        entry.Handle = static_cast<std::size_t>(handle);
        std::string_view const text = *row;
        std::size_t at = text.find(":>");
        if (at == std::string_view::npos)
            at = text.find(" yd") == std::string_view::npos ? at : text.rfind("[[dim:", text.find(" yd")) + 4;

        int yards = 0;
        if (at != std::string_view::npos && number(text, at + 2, yards)
            && text.compare(at + 2 + number(text, at + 2, yards), 3, " yd") == 0)
            entry.Yards = yards;

        if (std::size_t const level = text.find("[[dim:level "); level != std::string_view::npos)
        {
            std::size_t const read = number(text, level + 12, entry.Low);
            entry.High = entry.Low;
            if (read && level + 12 + read < text.size() && text[level + 12 + read] == '-')
                number(text, level + 13 + read, entry.High);

            if (entry.High < entry.Low)
                entry.High = entry.Low;
        }

        entries.push_back(entry);
    }

    constexpr std::size_t MaxFactEntries = 12;
    constexpr std::size_t MaxShownEntries = 6;
    if (!picks.empty())
    {
        out += "Verdict (worked out by the server):";
        for (std::size_t i = 0; i < picks.size(); ++i)
            out += (i ? "; " : " ") + picks[i];

        out += ".\n";
    }

    // Which entries make up the list, so the same question shows the same rows every time: how
    // many to show is otherwise the model's guess, and it guesses differently from run to run.
    // Only for lookups whose order is a ranking (nearest, best, best fit): elsewhere the first
    // entries are just the first, and which ones matter depends on the question. A list of the
    // nearest of something is answered by the first few.
    static constexpr std::array<std::string_view, 9> ranked =
        { "find_items", "find_nearby", "find_quests", "loot_table", "zone_creatures", "flight_paths",
          "gathering_spots", "lookup_dungeon", "zone_info" };
    // A handful of entries is shown whole: three of four vendors with the fourth named in a sentence
    // read worse than four rows.
    std::size_t const showCount = tool == "find_nearby" && entries.size() > 5 ? 3 : MaxShownEntries;
    if (entries.size() >= 2 && std::find(ranked.begin(), ranked.end(), tool) != ranked.end())
    {
        out += "If the answer is this list, show exactly these codes, in this order:";
        for (std::size_t i = 0; i < std::min(entries.size(), showCount); ++i)
            out += Acore::StringFormat("{} R{}", i ? "," : "", entries[i].Handle);

        out += ". Show fewer only when the question asks for some of them (one kind, one rank, the nearest).\n";
    }

    // Only a list that was scored for the character has a "best": one sorted by item level has not.
    if (tool == "find_items" && !entries.empty() && result.find("by score for this character") != std::string::npos)
        out += Acore::StringFormat("Facts (worked out by the server): the list is best first; R{} is the best of "
                                   "these for the character.\n", entries.front().Handle);

    // Distances: stated in order, so "nearest" is read off, not worked out.
    std::vector<Entry> near;
    for (Entry const& entry : entries)
        if (entry.Yards >= 0)
            near.push_back(entry);

    if (near.size() >= 2)
    {
        std::stable_sort(near.begin(), near.end(), [](Entry const& a, Entry const& b) { return a.Yards < b.Yards; });
        out += "Facts (worked out by the server): by distance, nearest first:";
        for (std::size_t i = 0; i < std::min(near.size(), MaxFactEntries); ++i)
            out += Acore::StringFormat("{} R{} {} yd", i ? "," : "", near[i].Handle, near[i].Yards);

        out += ".\n";
    }

    // Levels against the character's own, for lists of things to fight or enter.
    if (characterLevel && tool == "zone_creatures")
    {
        int const own = static_cast<int>(characterLevel);
        std::string list;
        std::size_t listed = 0;
        bool anyAbove = false;
        for (Entry const& entry : entries)
        {
            if (!entry.Low || listed >= MaxFactEntries)
                continue;

            std::string const level = entry.High > entry.Low ? Acore::StringFormat("{}-{}", entry.Low, entry.High)
                                                              : std::to_string(entry.Low);
            std::string const versus = entry.Low > own ? Acore::StringFormat("{} above", entry.Low - own)
                : entry.High < own ? Acore::StringFormat("{} below", own - entry.High)
                : entry.High > entry.Low ? std::string("the character is inside this range") : std::string("the same");
            anyAbove = anyAbove || entry.Low > own;
            list += Acore::StringFormat("{} R{} level {} ({})", listed++ ? "," : "", entry.Handle, level, versus);
        }

        if (listed)
            out += Acore::StringFormat("Facts (worked out by the server): against the character's level {}:{}.{}\n",
                own, list, anyAbove ? "" : " None of these is above the character's level.");
    }

    return out;
}

std::string PlainStyles(std::string_view linked)
{
    std::string out;
    for (std::size_t i = 0; i < linked.size();)
    {
        std::size_t const close = linked.compare(i, 2, "[[") == 0 ? MarkerEnd(linked, i) : std::string_view::npos;
        if (close == std::string_view::npos)
        {
            out += linked[i++];
            continue;
        }

        std::string_view const body = linked.substr(i + 2, close - i - 2);
        std::string const kind = ToLower(Trim(body.substr(0, body.find(':'))));
        if (StyleLetter(kind) || kind == "money")
            out += LinkName(body);
        else
            out.append(linked.substr(i, close + 2 - i));

        i = close + 2;
    }

    return out;
}

void CollectDungeonNames(LinkNames& names)
{
    // Plain dungeons first, so a name shared with its heroic version links to the plain one.
    for (bool const heroic : { false, true })
        for (uint32 i = 0; i < sLFGDungeonStore.GetNumRows(); ++i)
        {
            LFGDungeonEntry const* dungeon = sLFGDungeonStore.LookupEntry(i);
            if (!dungeon || !dungeon->Name[LOCALE_enUS] || !DungeonTypeName(*dungeon)
                || (dungeon->TypeID == 5) != heroic)
                continue;

            std::string name = dungeon->Name[LOCALE_enUS];
            if (name.size() >= MinLinkNameBytes && name.find_first_of("[]\n") == std::string::npos)
                names.emplace(std::move(name), "dungeon:" + std::to_string(dungeon->ID));
        }
}

// The name a link shows, taken from the token it resolves to; empty when it resolves to nothing.
std::string LinkName(std::string_view body)
{
    std::string const token = ResolveLink(body);
    if (token.size() < 5)
        return {};

    // "\L<kind><field>^<field>...\E": the name is the third field of an item or quest, the first of
    // a member, the second of everything else.
    char const kind = token[2];
    if (kind == '$')
        return ShortMoney(static_cast<uint32>(std::strtoul(token.c_str() + 3, nullptr, 10)));

    std::size_t const wanted = kind == 'i' || kind == 'q' ? 2 : kind == 'm' ? 0 : kind == 'p' ? 3 : 1;
    std::string_view rest = std::string_view(token).substr(3, token.size() - 5);
    for (std::size_t field = 0;; ++field)
    {
        std::size_t const end = rest.find('^');
        if (field == wanted)
            return std::string(rest.substr(0, end));

        if (end == std::string_view::npos)
            return {};

        rest.remove_prefix(end + 1);
    }
}

std::string Linkify(std::string_view raw, LinkNames const& names, bool final, std::size_t& consumed,
    LineTidier* tidier)

{
    consumed = final ? raw.size() : SafeCut(raw);
    std::string_view const text = raw.substr(0, consumed);

    // First every known name becomes a marker, leaving the markers the model wrote alone.
    std::string linked;
    for (std::size_t i = 0; i < text.size();)
    {
        if (text.compare(i, 2, "[[") == 0)
        {
            // A marker is copied whole; brackets that do not close on the line are just text.
            std::size_t const close = MarkerEnd(text, i);
            std::size_t const end = close == std::string_view::npos ? i + 2 : close + 2;
            linked.append(text.substr(i, end - i));
            i = end;
            continue;
        }

        // The longest known name that stands here, also with a plural "s" the name itself lacks
        // ("Uncracked Scarab Shells"). Quest titles and group members are matched as written.
        std::string const* marker = nullptr;
        std::size_t length = 0;
        if (i == 0 || !IsWordChar(text[i - 1]))
            for (auto const& [name, target] : names)
            {
                bool const plural = target.compare(0, 6, "quest:") != 0 && target.compare(0, 7, "member:") != 0;
                std::size_t const matched = NameLengthAt(text, i, name, plural);
                if (matched > length)
                {
                    marker = &target;
                    length = matched;
                }
            }

        // A name that is only the tail of a longer one the model wrote is not that thing: "Uncracked
        // Scarab Shells" is not the quest "Scarab Shells".
        if (!marker || IsTailOfLongerName(text, i))
        {
            linked += text[i++];
            continue;
        }

        linked += "[[" + std::string(ChooseLinkTarget(text, i, i + length, *marker)) + "]]";
        i += length;
    }

    linked = WrapBareIds(linked);

    // Then "[[item:1]] ([[item:1]])", which is what "Name ([[item:1]])" has become, shrinks to one link.
    std::string out;
    for (std::size_t i = 0; i < linked.size();)
    {
        std::size_t const close = linked.compare(i, 2, "[[") == 0 ? MarkerEnd(linked, i) : std::string::npos;
        if (close == std::string::npos)
        {
            out += linked[i++];
            continue;
        }

        std::string const marker = linked.substr(i, close + 2 - i);

        // A kind of link that does not exist ("[[zone:Tanaris]]") is shown as its text.
        if (std::string const text = UnknownMarkerText(marker); !text.empty())
        {
            out += text;
            i = close + 2;
            continue;
        }

        // A marker that resolves to nothing would reach the player as raw brackets. One written with
        // a name where the id belongs ("[[item:Some Sword]]") is shown as that name; an id that does
        // not exist or a placeholder ("??") is dropped, with the dash after it.
        std::string const body = marker.substr(2, marker.size() - 4);
        if (std::size_t const colon = body.find(':'); colon != std::string::npos && ResolveLink(body).empty())
        {
            std::string_view const name = Trim(std::string_view(body).substr(colon + 1));
            i = close + 2;
            if (std::any_of(name.begin(), name.end(), [](unsigned char c) { return std::isalpha(c) != 0; }))
                out += std::string(name);
            else
            {
                std::size_t const next = linked.find_first_not_of(' ', i);
                if (next != std::string::npos && linked[next] == '-')
                    i = std::min(linked.find_first_not_of(' ', next + 1), linked.size());
            }

            continue;
        }

        // Lookup results write "quest:123 Title"; a model that copies that leaves the bare id in front
        // of the link the title became.
        std::string const bare = body + " ";
        if (out.size() >= bare.size() && out.compare(out.size() - bare.size(), bare.size(), bare) == 0)
            out.erase(out.size() - bare.size());

        // "The Hinterlands (Jintha'Alor) [[loc:47:59.7:77.8]]" is how lookups write a place, and what a
        // model copies. The name in front becomes the link's own text: one named link, not a name
        // followed by numbers.
        std::string emitted = marker;
        if (body.compare(0, 4, "loc:") == 0 && std::count(body.begin(), body.end(), ':') == 3)
        {
            std::string const zoneName = AreaName(static_cast<uint32>(std::atoi(body.c_str() + 4)));
            std::size_t end = out.size();
            while (end && out[end - 1] == ' ')
                --end;

            std::size_t start = std::string::npos;
            if (!zoneName.empty() && end && out[end - 1] == ')')
            {
                std::size_t const open = out.rfind(" (", end);
                if (open != std::string::npos && open >= zoneName.size()
                    && out.compare(open - zoneName.size(), zoneName.size(), zoneName) == 0)
                    start = open - zoneName.size();
            }
            else if (!zoneName.empty() && end >= zoneName.size()
                && out.compare(end - zoneName.size(), zoneName.size(), zoneName) == 0)
                start = end - zoneName.size();

            if (start != std::string::npos && (start == 0 || !IsWordChar(out[start - 1])))
            {
                std::string label;
                for (char const c : out.substr(start, std::min(end - start, MaxPlaceLabelBytes)))
                    if (c != ':' && c != '[' && c != ']' && c != '^' && c != '|')
                        label += c;

                out.erase(start);
                emitted = "[[" + body + ":" + label + "]]";
            }
        }

        // "[[quest:1]]" in quotes: a link needs none.
        bool const inQuotes = !out.empty() && out.back() == '"' && close + 2 < linked.size() && linked[close + 2] == '"';
        if (inQuotes)
            out.pop_back();

        out += emitted;
        i = close + 2 + (inQuotes ? 1 : 0);

        // The model often writes the name again after the link: "[[spell:17]] - Power Word: Shield -
        // absorbs". Whatever the kind of link, a name that only repeats it is dropped.
        if (std::string const name = LinkName(body); name.size() >= MinRepeatedNameBytes)
        {
            std::size_t next = linked.find_first_not_of(' ', i);
            bool const bracketed = next != std::string::npos && linked[next] == '(';
            bool const quoted = next != std::string::npos && linked[next] == '"';
            if (next != std::string::npos && (bracketed || quoted || linked[next] == '-' || linked[next] == ':'))
                next = linked.find_first_not_of(' ', next + 1);

            if (next != std::string::npos && linked.size() - next >= name.size()
                && ToLower(std::string_view(linked).substr(next, name.size())) == ToLower(name)
                && (next + name.size() == linked.size() || !IsWordChar(linked[next + name.size()])))
            {
                std::size_t end = next + name.size();
                if (quoted)
                {
                    // [[quest:1]] "The Name," -> the link, and the comma that belonged to the sentence.
                    char const punctuation = end < linked.size() && (linked[end] == ',' || linked[end] == '.')
                        ? linked[end++] : '\0';
                    if (end < linked.size() && linked[end] == '"')
                    {
                        i = end + 1;
                        if (punctuation)
                            out += punctuation;
                    }
                }
                else
                {
                    i = end;
                    if (bracketed && i < linked.size() && linked[i] == ')')
                        ++i;
                }
            }
        }

        for (;;)
        {
            std::size_t next = linked.find_first_not_of(' ', i);
            bool const bracketed = next != std::string::npos && linked[next] == '(';
            bool const quoted = next != std::string::npos && linked[next] == '"';
            if (next != std::string::npos && (bracketed || quoted || linked[next] == '-' || linked[next] == ':'))
                next = linked.find_first_not_of(' ', next + 1);

            if (next == std::string::npos || linked.compare(next, marker.size(), marker) != 0)
            {
                // "[[quest:1]] quest ([[quest:1]])": the kind word may stand between the two.
                std::size_t const word = bracketed ? std::string::npos : linked.find_first_not_of(' ', i);
                std::size_t repeat = std::string::npos;
                for (std::string_view const kindWord : { std::string_view("quest ("), std::string_view("item ("),
                         std::string_view("chain (") })
                    if (word != std::string::npos && linked.compare(word, kindWord.size(), kindWord) == 0)
                        repeat = word + kindWord.size();

                if (repeat == std::string::npos || linked.compare(repeat, marker.size(), marker) != 0
                    || repeat + marker.size() >= linked.size() || linked[repeat + marker.size()] != ')')
                    break;

                // Keep " quest", drop " (the same link)".
                out.append(linked, i, repeat - 2 - i);
                i = repeat + marker.size() + 1;
                continue;
            }

            if (quoted)
            {
                // [[quest:1]] "[[quest:1]]," -> one link; anything else in quotes is left alone.
                std::size_t end = next + marker.size();
                char const punctuation = end < linked.size() && (linked[end] == ',' || linked[end] == '.')
                    ? linked[end++] : '\0';
                if (end >= linked.size() || linked[end] != '"')
                    break;

                i = end + 1;
                if (punctuation)
                    out += punctuation;

                continue;
            }

            i = next + marker.size();
            if (!bracketed)
                continue;

            if (i < linked.size() && linked[i] == ')')
                ++i;
            else
            {
                // "Scarabs ([[npc:1]], level 44)": the bracket says more than the id, so it stays open.
                while (i < linked.size() && (linked[i] == ',' || linked[i] == ' '))
                    ++i;

                out += " (";
            }
        }
    }

    // The rules about lines are applied to complete lines only. Without a tidier of the caller's the
    // text is taken to be a whole answer.
    if (!final)
        return out;

    if (tidier)
        return tidier->Apply(out);

    LineTidier whole;
    std::string tidy = whole.Apply(out);
    tidy += whole.Finish();
    while (!tidy.empty() && tidy.back() == '\n')
        tidy.pop_back();

    return tidy;
}

TravelTarget FindTravelTarget(Player* player, std::string_view kind, uint32_t id)
{
    TravelTarget target;
    if (kind == "dungeon")
    {
        LFGDungeonEntry const* dungeon = sLFGDungeonStore.LookupEntry(id);
        if (dungeon && dungeon->Name[LOCALE_enUS] && InstanceEntrancePosition(dungeon->MapID, target))
        {
            target.Found = true;
            target.Label = std::string("the entrance of ") + dungeon->Name[LOCALE_enUS];
        }

        return target;
    }

    if (kind == "object")
    {
        GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(id);
        if (object && NearestObjectSpawn(player, id, target))
        {
            target.Found = true;
            target.Label = object->name;
        }

        return target;
    }

    uint32 npc = id;
    if (kind == "quest")
    {
        // Not taken yet: whoever gives it. Otherwise: whoever takes it back.
        bool const taken = player->GetQuestStatus(id) != QUEST_STATUS_NONE;
        npc = FirstQuestNpc(taken ? sObjectMgr->GetCreatureQuestInvolvedRelationMap()
                                  : sObjectMgr->GetCreatureQuestRelationMap(), id);
    }
    else if (kind != "npc")
        return target;

    CreatureTemplate const* creature = npc ? sObjectMgr->GetCreatureTemplate(npc) : nullptr;
    if (creature && NearestSpawn(player, npc, target))
    {
        target.Found = true;
        target.Label = creature->Name;
        return target;
    }

    if (kind != "quest")
        return target;

    // No NPC: the quest starts or ends at a game object.
    bool const taken = player->GetQuestStatus(id) != QUEST_STATUS_NONE;
    uint32 const objectEntry = FirstQuestNpc(taken ? sObjectMgr->GetGOQuestInvolvedRelationMap()
                                                   : sObjectMgr->GetGOQuestRelationMap(), id);
    GameObjectTemplate const* object = objectEntry ? sObjectMgr->GetGameObjectTemplate(objectEntry) : nullptr;
    if (!object)
        return target;

    if (NearestObjectSpawn(player, objectEntry, target))
    {
        target.Found = true;
        target.Label = object->name;
    }

    return target;
}

TravelTarget FindZoneTravelTarget(std::string_view zone, float xPercent, float yPercent)
{
    TravelTarget target;
    if (xPercent < 0.0f || xPercent > 100.0f || yPercent < 0.0f || yPercent > 100.0f)
        return target;

    AreaTableEntry const* zoneEntry = FindZone(zone);
    Map const* map = zoneEntry ? sMapMgr->CreateBaseMap(zoneEntry->mapid) : nullptr;
    if (!map || map->Instanceable())
        return target;

    // The exact middle of the map is what an addon sends for "this zone" without a real coordinate.
    // The middle of a zone is as likely a mountain top or the inside of a wall as anything; the
    // core's own teleport list (the one the .tele command uses) has a hand-placed arrival point for
    // most zones and cities, so use that.
    if (xPercent == 50.0f && yPercent == 50.0f)
        if (GameTele const* arrival = ZoneArrivalPoint(zoneEntry->area_name[LOCALE_enUS], zoneEntry->mapid))
        {
            target.Found = true;
            target.Map = arrival->mapId;
            target.X = arrival->position_x;
            target.Y = arrival->position_y;
            target.Z = arrival->position_z;
            target.Orientation = arrival->orientation;
            target.Label = zoneEntry->area_name[LOCALE_enUS];
            target.Debug = "zone without coordinates: teleport list entry \"" + arrival->name + "\"";
            return target;
        }

    float x = xPercent;
    float y = yPercent;
    ZoneToMap(x, y, zoneEntry->ID);
    if ((x == xPercent && y == yPercent) || !MapMgr::IsValidMapCoord(zoneEntry->mapid, x, y))
        return target;

    // The nearest spawn tells which of the stacked floors is the one people walk on.
    float hint = INVALID_HEIGHT;
    float hintX = 0.0f;
    float hintY = 0.0f;
    float nearest = TravelSnapDistance * TravelSnapDistance;

    // A spawn further off is too far to stand at, but still says roughly how high people walk
    // around here: on top of a ruin or castle, or on the ground beneath it.
    float farHint = INVALID_HEIGHT;
    float farNearest = TravelFarHintDistance * TravelFarHintDistance;
    for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
    {
        if (data.mapid != zoneEntry->mapid)
            continue;

        float const distance = (data.posX - x) * (data.posX - x) + (data.posY - y) * (data.posY - y);
        if (distance < nearest)
        {
            nearest = distance;
            hint = data.posZ;
            hintX = data.posX;
            hintY = data.posY;
        }

        if (distance < farNearest)
        {
            farNearest = distance;
            farHint = data.posZ;
        }
    }

    // Every surface at this point, top down: roofs, building floors, the terrain, cellars. One height
    // query only finds the first surface below its start, and only within 50 yards, so walk down.
    float const ground = map->GetGridHeight(x, y);
    std::vector<float> floors;
    float start = ground + FloorScanRange;
    for (uint32 i = 0; i < MaxFloorQueries && start > ground - FloorScanRange; ++i)
    {
        // From anywhere above the terrain the core answers with the terrain itself when no building
        // surface lies within its 50 yard reach. That is "nothing here yet", not a floor: taking it
        // would jump the search straight past the buildings below. The terrain is the fallback anyway.
        float const floor = map->GetHeight(PHASEMASK_NORMAL, x, y, start, true, DEFAULT_HEIGHT_SEARCH);
        if (floor <= INVALID_HEIGHT || floor > start + FloorStepBelow || std::fabs(floor - ground) < 0.05f
            || (!floors.empty() && floor > floors.back() - 0.1f))
        {
            start -= FloorScanStep;
            continue;
        }

        floors.push_back(floor);
        start = floor - FloorStepBelow;
    }

    // Stand on the highest surface that is not far above where people walk here: the nearest spawn
    // and the terrain both say where that is. This takes a house floor over the ground beneath it
    // and a city floor over the terrain far below, but not a roof.
    float const limit = std::max(hint, ground) + FloorHeadroom;
    float z = ground;
    bool onFloor = false;
    for (float const floor : floors)
        if (floor <= limit)
        {
            z = floor;
            onFloor = true;
            break;
        }

    target.Debug = Acore::StringFormat("ground {:.1f}, nearest spawn z {}, surfaces", ground,
        hint > INVALID_HEIGHT ? Acore::StringFormat("{:.1f}", hint) : std::string("none"));
    for (float const floor : floors)
        target.Debug += Acore::StringFormat(" {:.1f}", floor);

    // No spawn close by to say which level is the walking one, yet there are surfaces above the
    // terrain: a ruin, a castle, a bridge. Under such a structure the terrain is usually sealed in.
    if (hint <= INVALID_HEIGHT && !floors.empty())
    {
        // A spawn further off only settles it when it walks at the height of one of the levels. A
        // spawn on a ramp or a hillside between them says nothing (Dire Maul's courtyard is 67 yards
        // above the terrain sealed under it, with ogres on the slopes in between).
        float settled = INVALID_HEIGHT;
        if (farHint > INVALID_HEIGHT)
        {
            if (std::fabs(ground - farHint) <= FarHintTolerance)
                settled = ground;

            for (float const floor : floors)
                if (std::fabs(floor - farHint) <= FarHintTolerance
                    && (settled <= INVALID_HEIGHT || std::fabs(floor - farHint) < std::fabs(settled - farHint)))
                    settled = floor;
        }

        if (settled > INVALID_HEIGHT)
        {
            z = settled;
            onFloor = settled != ground;
            target.Debug += Acore::StringFormat("; no spawn within {:.0f} yd, level set by a spawn at z {:.1f} "
                "further off", TravelSnapDistance, farHint);
        }
        else if (!onFloor)
        {
            // Nothing to go by, and no floor at terrain level either: a surface far above the terrain
            // is a large structure and its lowest level is the place to stand; one just above the
            // terrain is a roof or a tree, and the terrain is.
            for (float const floor : floors)
                if (floor - ground > RaisedStructureGap)
                {
                    z = floor;
                    onFloor = true;
                }

            if (onFloor)
                target.Debug += "; no spawn near, took the lowest level of the structure above the terrain";
        }
    }

    // No floor at this exact point although people walk well above the terrain here: the point is
    // inside a wall or under a roof of a raised city (the middle of the Stormwind map is one), and
    // the terrain lies underneath the city. Look around it, nearest first, for a surface at the
    // height people walk at; only if there is none stand where the nearest spawn stands.
    if (!onFloor && hint > ground + FloorHeadroom)
    {
        bool moved = false;
        for (float radius = FloorSearchStep; radius <= TravelSnapDistance && !moved; radius += FloorSearchStep)
            for (uint32 step = 0; step < FloorSearchDirections && !moved; ++step)
            {
                float const angle = 2.0f * static_cast<float>(M_PI) * step / FloorSearchDirections;
                float const nearX = x + radius * std::cos(angle);
                float const nearY = y + radius * std::sin(angle);

                // The first surface below "a little above walking height"; it counts when it is close
                // to that height and is not just the terrain far beneath.
                float const floor = map->GetHeight(PHASEMASK_NORMAL, nearX, nearY, hint + FloorHeadroom, true,
                    DEFAULT_HEIGHT_SEARCH);
                if (floor > hint - FloorSearchBelow && floor <= hint + FloorHeadroom)
                {
                    target.Debug += Acore::StringFormat("; no floor at the point, moved {:.0f} yd to one at {:.1f}",
                        radius, floor);
                    x = nearX;
                    y = nearY;
                    z = floor;
                    moved = true;
                }
            }

        if (!moved)
        {
            x = hintX;
            y = hintY;
            z = hint;
            target.Debug += "; no floor at or around the point, moved to the nearest spawn";
        }
    }
    else
        z = std::max(z, map->GetWaterLevel(x, y));

    target.Found = true;
    target.Map = zoneEntry->mapid;
    target.X = x;
    target.Y = y;
    target.Z = z + TravelLift;
    target.Label = Acore::StringFormat("{} {:.1f}, {:.1f}", zoneEntry->area_name[LOCALE_enUS], xPercent, yPercent);
    return target;
}
}
