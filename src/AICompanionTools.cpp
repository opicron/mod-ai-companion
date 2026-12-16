/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "AICompanionTools.h"
#include "AICompanionChecks.h"

#include "AICompanionSnapshot.h"
#include "Bag.h"
#include "Config.h"
#include "CreatureData.h"
#include "DBCStores.h"
#include "DatabaseEnv.h"
#include "Formulas.h"
#include "GameObject.h"
#include "Group.h"
#include "Item.h"
#include "ItemTemplate.h"
#include "Log.h"
#include "MapMgr.h"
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
namespace
{
constexpr std::size_t MaxScoredItems = 3000;
constexpr uint32 NoRequirementItemLevelMargin = 12; // item levels above the character level still in reach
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

// Registers a finished line for an entry and returns the tag that tells the model its handle. The
// model shows the entry by writing the handle; the server puts the line in its place, so the link,
// the place and the facts on it are never retyped by the model.
std::string DisplayRow(std::string const& row)
{
    if (!ActiveRows)
        return {};

    return ActiveRows->Add(row);
}

std::string_view Trim(std::string_view text);

// A row says only what the reader needs. The normal, good state is not written out: an item on
// an upgrade list is an upgrade, a group member without a remark is fine, a flight point without
// one is known. Only what differs gets a word.
//
// The parts of a row. A row is the thing's link followed by at most three parts, always in the
// order "what it is", "where", "the answer". The addon draws each kind of part its own way, so no
// separators or filler words ("drops", "sold by") are written.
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

std::string Parts(std::initializer_list<std::string> parts)
{
    std::string out;
    for (std::string const& part : parts)
        if (!part.empty())
            out += (out.empty() ? "" : "  ") + part;

    return out;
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

    return Acore::StringFormat("There is no guide named \"{}\". Available guides: {}.", name, names);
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

std::string ItemDetails(ItemTemplate const& proto, Player* player)
{
    std::string out = ItemBrief(proto) + "\n";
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

    out += ItemUse(proto);
    out += proto.SellPrice ? "  vendor sell price: " + Money(proto.SellPrice) + "\n" : "  cannot be sold to vendors\n";

    uint32 const carried = player ? player->GetItemCount(proto.ItemId, false) : 0;
    uint32 const withBank = player ? player->GetItemCount(proto.ItemId, true) : 0;
    if (withBank)
        out += Acore::StringFormat("  the player has {} (equipped or in bags) and {} in the bank\n",
            carried, withBank - carried);

    return out;
}

std::string LookupItem(Player* player, std::string_view query)
{
    uint32 id = 0;
    if (ParseIdQuery(query, id))
    {
        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(id);
        return proto ? ItemDetails(*proto, player) + WornComparison(player, *proto) : IdMiss("item", id);
    }

    std::string const lowered = ToLower(query);
    if (lowered.size() < 3)
        return "Give at least three characters of the item name.";

    std::vector<NameMatch> matches;
    for (auto const& [entry, proto] : *sObjectMgr->GetItemTemplateStore())
        MatchName(proto.Name1, lowered, entry, matches);

    if (matches.empty())
        return NameMiss("item", query);

    std::size_t total = 0;
    KeepBest(matches, total);
    std::string out = total > matches.size()
        ? Acore::StringFormat("{} items match; the {} closest:\n", total, matches.size()) : std::string();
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
            out += "- (more items not listed; use the filter argument)\n";
            break;
        }

        out += Acore::StringFormat("- {}x {}{}\n", count, ItemBrief(*proto),
            DisplayRow(Parts({ Acore::StringFormat("[[item:{}]]", entry), Dim(Acore::StringFormat("{}x", count)),
                Coins(proto->SellPrice * count) })));
        ++lines;
    }

    return Acore::StringFormat("{}:\n{}", title, out.empty() ? "- nothing\n" : out);
}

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

std::string AreaName(uint32 areaId)
{
    AreaTableEntry const* area = sAreaTableStore.LookupEntry(areaId);
    return area && area->area_name[LOCALE_enUS] ? area->area_name[LOCALE_enUS] : "";
}

// " [[loc:440:51.2:28.6]]": the position as the zone map shows it (zone id, x, y), or nothing for
// places without a zone map.
std::string ZoneCoordinates(uint32 zoneId, float x, float y)
{
    if (!zoneId)
        return {};

    float const worldX = x;
    Map2ZoneCoordinates(x, y, zoneId);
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
        std::string place = AreaName(zoneId);
        std::string const area = AreaName(areaId);
        if (place.empty())
        {
            MapEntry const* map = sMapStore.LookupEntry(data.mapid);
            place = map && map->name[LOCALE_enUS] ? map->name[LOCALE_enUS] : "unknown map";
        }
        else if (!area.empty() && area != place)
            place += " (" + area + ")";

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

std::string NpcDetails(CreatureTemplate const& creature)
{
    std::string out = Acore::StringFormat("npc:{} {}", creature.Entry, creature.Name);
    if (!creature.SubName.empty())
        out += " <" + creature.SubName + ">";

    out += ", level " + LevelText(creature);
    std::string const roles = NpcRoles(creature.npcflag);
    if (!roles.empty())
        out += ", " + roles;

    std::string const& location = NpcLocation(creature.Entry);
    return out + (location.empty() ? ", no fixed spawn (summoned, scripted or instance-only)\n"
                                   : ", found in " + location + "\n");
}

std::string LookupNpc(std::string_view query)
{
    uint32 id = 0;
    if (ParseIdQuery(query, id))
    {
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(id);
        return creature ? NpcDetails(*creature) : IdMiss("NPC", id);
    }

    std::string const lowered = ToLower(query);
    if (lowered.size() < 3)
        return "Give at least three characters of the NPC name.";

    std::vector<NameMatch> matches;
    for (auto const& [entry, creature] : *sObjectMgr->GetCreatureTemplates())
        MatchName(creature.Name, lowered, entry, matches);

    if (matches.empty())
        return NameMiss("NPC", query);

    std::size_t total = 0;
    KeepBest(matches, total);
    std::string out = total > matches.size()
        ? Acore::StringFormat("{} NPCs match; the {} closest:\n", total, matches.size()) : std::string();
    for (NameMatch const& match : matches)
        if (CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(match.Id))
            out += NpcDetails(*creature);

    return out;
}

// Developer and script helpers that are spawned in the world but are not NPCs a player deals with.
bool IsPlaceholderNpc(std::string const& name)
{
    std::string const lowered = ToLower(name);
    for (char const* marker : { "[dnd]", "(dnd)", "[ph]", "[unused]", "[not used]", "dnd ", " trigger", " bunny" })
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

std::string StringArgument(nlohmann::json const& arguments, char const* key);
bool BoolArgument(nlohmann::json const& arguments, char const* key);

struct SpawnPoint;
std::string Where(Player* player, SpawnPoint const& point);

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

// NPCs offering a service, nearest to the player first.
std::string FindNearby(Player* player, nlohmann::json const& arguments)
{
    std::string const role = ToLower(Trim(StringArgument(arguments, "role")));
    std::string const name = ToLower(Trim(StringArgument(arguments, "name")));
    FactionTemplateEntry const* playerFaction = player->GetFactionTemplateEntry();

    // Nearest spawn of each matching creature.
    std::map<uint32, std::pair<float, CreatureData const*>> nearest;
    for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
    {
        if (data.mapid != player->GetMapId())
            continue;

        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(data.id);
        if (!creature || !creature->npcflag)
            continue;

        if (!role.empty() && ToLower(NpcRoles(creature->npcflag)).find(role) == std::string::npos)
            continue;

        // Invisible helpers such as "[DND] TAR Pedestal" carry vendor and repair flags too.
        if (IsPlaceholderNpc(creature->Name))
            continue;

        // "Class trainer" means one for this character, since a rogue trainer is no use to a priest,
        // unless the question named a class: then the name words ("rogue") have done the selecting.
        if (role == "class trainer" && name.empty())
        {
            Trainer::Trainer const* trainer = sObjectMgr->GetTrainer(data.id);
            if (!trainer || !trainer->IsTrainerValidForPlayer(player))
                continue;
        }

        if (!name.empty() && !ContainsAllWords(ToLower(creature->Name + " " + creature->SubName), name))
            continue;

        // The other faction's vendors are no use.
        FactionTemplateEntry const* faction = sFactionTemplateStore.LookupEntry(creature->faction);
        if (faction && playerFaction && faction->IsHostileTo(*playerFaction))
            continue;

        float const distance = player->GetDistance(data.posX, data.posY, data.posZ);
        auto const found = nearest.find(data.id);
        if (found == nearest.end() || distance < found->second.first)
            nearest[data.id] = { distance, &data };
    }

    if (nearest.empty())
        return Acore::StringFormat("No matching NPC is spawned on this continent or map; every spawn on it was "
                                   "checked, so do not name one from memory{}.",
            role.empty() ? "" : " (role must be one of: vendor, repairs, class trainer, profession trainer, "
                                "flight master, innkeeper, banker, auctioneer, stable master, battlemaster, "
                                "quest giver)");

    std::vector<std::pair<float, CreatureData const*>> sorted;
    for (auto const& [entry, spawn] : nearest)
        sorted.push_back(spawn);

    std::sort(sorted.begin(), sorted.end(),
        [](auto const& left, auto const& right) { return left.first < right.first; });

    std::string out = Acore::StringFormat("Nearest to the player's current position ({} found, closest first):\n",
        sorted.size());
    // The other faction's cities and home zones hold NPCs that are friendly on paper (a generic
    // "Priest Trainer" in Undercity) but cannot be reached; leave those places out.
    uint32 const hostileTeam = player->GetTeamId() == TEAM_ALLIANCE ? AREATEAM_HORDE : AREATEAM_ALLY;
    std::size_t listed = 0;
    std::size_t hostile = 0;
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

        ++listed;
        std::string place = AreaName(zoneId);
        std::string const area = AreaName(areaId);
        if (!area.empty() && area != place)
            place += " (" + area + ")";

        char const* const direction =
            CompassDirection(data.posX - player->GetPositionX(), data.posY - player->GetPositionY());
        std::string const coordinates = ZoneCoordinates(zoneId, data.posX, data.posY);
        out += Acore::StringFormat("- npc:{} {}{} ({}), {:.0f} yards {}, {}{}{}\n", data.id, creature->Name,
            creature->SubName.empty() ? "" : " <" + creature->SubName + ">", NpcRoles(creature->npcflag),
            sorted[i].first, direction, place, coordinates,
            DisplayRow(Parts({ Acore::StringFormat("[[npc:{}]]", data.id),
                Dim(role.empty() ? MainRole(NpcRoles(creature->npcflag)) : role),
                Dim(Acore::StringFormat("{:.0f} yd {}", sorted[i].first, ShortDirection(direction))) })));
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
        std::string place = AreaName(zoneId);
        std::string const area = AreaName(areaId);
        if (place.empty())
        {
            MapEntry const* map = sMapStore.LookupEntry(data.mapid);
            place = map && map->name[LOCALE_enUS] ? map->name[LOCALE_enUS] : "unknown map";
        }
        else if (!area.empty() && area != place)
            place += " (" + area + ")";

        if (std::find(seen.begin(), seen.end(), place) != seen.end())
            continue;

        seen.push_back(place);
        text += (text.empty() ? "" : "; ") + place + ZoneCoordinates(zoneId, data.posX, data.posY);
    }

    return cache.emplace(entry, std::move(text)).first->second;
}

// A game object by name or id: altars, chests, books, forges and other things a quest sends the
// player to. Many have no visible model (a spot to use an item at), so the position matters.
std::string LookupObject(std::string_view query)
{
    auto const describe = [](GameObjectTemplate const& object)
    {
        std::string const& location = ObjectLocation(object.entry);
        return Acore::StringFormat("object:{} {}{}, {}\n", object.entry, object.name,
            object.displayId ? "" : " (no visible model: it marks a spot, for example where an item is used)",
            location.empty() ? std::string("not placed in the open world (inside an instance, or summoned)")
                             : "found in " + location);
    };

    uint32 id = 0;
    if (ParseIdQuery(query, id))
    {
        GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(id);
        return object ? describe(*object) : IdMiss("object", id);
    }

    std::string const lowered = ToLower(query);
    if (lowered.size() < 3)
        return "Give at least three characters of the object's name.";

    std::vector<NameMatch> matches;
    for (auto const& [entry, object] : *sObjectMgr->GetGameObjectTemplates())
        MatchName(object.name, lowered, entry, matches);

    if (matches.empty())
        return Miss(Acore::StringFormat("No object name contains \"{}\". Names in the data can be spelled oddly "
                                   "(\"Alter\" for \"Altar\"); try one distinctive word.", query));

    std::size_t total = 0;
    KeepBest(matches, total);
    std::string out = total > matches.size()
        ? Acore::StringFormat("{} objects match; the {} closest:\n", total, matches.size()) : std::string();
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
std::string QuestNpcs(QuestRelations const* relations, uint32 questId)
{
    std::string out;
    std::size_t listed = 0;
    for (auto const& [creature, quest] : *relations)
    {
        if (quest != questId)
            continue;

        if (++listed > 3)
            break;

        out += (out.empty() ? "" : ", ") + NpcRef(creature);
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

std::string QuestDetails(Quest const& quest, Player* player)
{
    uint32 const id = quest.GetQuestId();
    std::string out = Acore::StringFormat("quest:{} {} (level {}, requires level {})\n", id, quest.GetTitle(),
        player ? player->GetQuestLevel(&quest) : quest.GetQuestLevel(), quest.GetMinLevel());

    // Without a character (a lookup made from the console with nobody online) only the quest's own
    // data is known.
    char const* status = player ? "not started" : "unknown: no character is online for this lookup";
    if (!player)
    {
    }
    else if (player->GetQuestRewardStatus(id))
        status = "already completed and turned in";
    else
    {
        switch (player->GetQuestStatus(id))
        {
            case QUEST_STATUS_COMPLETE:
                status = "in the quest log, complete; hand it in at the place under \"turned in to\"";
                break;
            case QUEST_STATUS_INCOMPLETE: status = "in the quest log, in progress"; break;
            case QUEST_STATUS_FAILED:     status = "in the quest log, failed"; break;
            default:                      break;
        }
    }

    out += Acore::StringFormat("  player status: {}\n", status);
    if (!quest.GetObjectives().empty())
        out += "  objectives: " + Shorten(quest.GetObjectives()) + "\n";

    for (uint32 i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
    {
        int32 const target = quest.RequiredNpcOrGo[i];
        if (!target || !quest.RequiredNpcOrGoCount[i])
            continue;

        // Each objective comes with where it is, so "where do I find them" is answered from data.
        if (target > 0)
        {
            std::string const& location = NpcLocation(target);
            out += Acore::StringFormat("  needs: {}x {} - {}\n", quest.RequiredNpcOrGoCount[i], NpcRef(target),
                location.empty() ? std::string("no fixed spawn: summoned during the quest, or inside an instance")
                                 : "found in " + location);
        }
        else if (GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(-target))
        {
            std::string const& location = ObjectLocation(-target);
            out += Acore::StringFormat("  needs: {}x object:{} {} - {}\n", quest.RequiredNpcOrGoCount[i], -target,
                object->name, location.empty() ? std::string("not placed in the open world") : "found in " + location);
        }
    }

    for (uint32 i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; ++i)
        if (quest.RequiredItemId[i] && quest.RequiredItemCount[i])
            out += Acore::StringFormat("  needs: {}x {} - {}\n", quest.RequiredItemCount[i],
                ItemRef(quest.RequiredItemId[i]), QuestItemWhere(quest.RequiredItemId[i]));

    // An item handed over when the quest is accepted is usually the tool for it: say where it is used.
    if (uint32 const given = quest.GetSrcItemId())
        if (ItemTemplate const* proto = sObjectMgr->GetItemTemplate(given))
            out += Acore::StringFormat("  given when accepted: {}\n{}", ItemRef(given), ItemUse(*proto));

    std::string const starters = JoinSources(QuestNpcs(sObjectMgr->GetCreatureQuestRelationMap(), id),
        QuestObjects(sObjectMgr->GetGOQuestRelationMap(), id));
    if (!starters.empty())
        out += "  given by: " + starters + "\n";

    std::string const enders = JoinSources(QuestNpcs(sObjectMgr->GetCreatureQuestInvolvedRelationMap(), id),
        QuestObjects(sObjectMgr->GetGOQuestInvolvedRelationMap(), id));
    out += "  turned in to: " + (enders.empty() ? std::string("unknown, not in the database; do not guess") : enders)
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

    if (uint32 const next = quest.GetNextQuestInChain())
        if (Quest const* following = sObjectMgr->GetQuestTemplate(next))
            out += Acore::StringFormat("  next in chain: quest:{} {}\n", next, following->GetTitle());

    if (QuestFollowers().count(id) || QuestPredecessors().count(id))
        out += "  part of a chain: call quest_chain with this id for every stage in order and the character's "
               "progress through it\n";

    return out;
}

std::string LookupQuest(Player* player, std::string_view query)
{
    uint32 id = 0;
    if (ParseIdQuery(query, id))
    {
        Quest const* quest = sObjectMgr->GetQuestTemplate(id);
        return quest ? QuestDetails(*quest, player) : IdMiss("quest", id);
    }

    std::string const lowered = ToLower(query);
    if (lowered.size() < 3)
        return "Give at least three characters of the quest title.";

    std::vector<NameMatch> matches;
    for (auto const& [questId, quest] : sObjectMgr->GetQuestTemplates())
        MatchName(quest->GetTitle(), lowered, questId, matches);

    if (matches.empty())
        return NameMiss("quest", query);

    std::size_t total = 0;
    KeepBest(matches, total);
    std::string out = total > matches.size()
        ? Acore::StringFormat("{} quests match; the {} closest:\n", total, matches.size()) : std::string();
    for (NameMatch const& match : matches)
        if (Quest const* quest = sObjectMgr->GetQuestTemplate(match.Id))
            out += QuestDetails(*quest, player);

    return out;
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
            switch (dungeon.Difficulty)
            {
                case 0:  return "raid, 10 players";
                case 1:  return "raid, 25 players";
                case 2:  return "heroic raid, 10 players";
                default: return "heroic raid, 25 players";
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

// "level 44-47", from what is actually spawned inside; empty when the map has no ordinary spawns.
std::string InstanceMobLevels(uint32 mapId, uint32 difficulty)
{
    auto const spawns = InstanceSpawns().find(mapId);
    if (spawns == InstanceSpawns().end())
        return {};

    // What a group fights in an instance is elite. Quest givers, prisoners, pets and scripted helpers
    // are not, and their levels (often far off) would stretch the range into something meaningless.
    // Instances without elites fall back to everything that can be fought.
    uint32 lowest = 255;
    uint32 highest = 0;
    uint32 lowestElite = 255;
    uint32 highestElite = 0;
    for (auto const& [entry, mask] : spawns->second)
    {
        CreatureTemplate const* creature = (mask & (1 << difficulty)) ? TemplateForDifficulty(entry, difficulty)
                                                                        : nullptr;
        // Bosses are listed on their own; critters and invisible triggers say nothing about difficulty.
        if (!creature || creature->rank == CREATURE_ELITE_WORLDBOSS || creature->type == CREATURE_TYPE_CRITTER
            || (creature->flags_extra & CREATURE_FLAG_EXTRA_TRIGGER) || creature->maxlevel <= 1)
            continue;

        lowest = std::min<uint32>(lowest, creature->minlevel);
        highest = std::max<uint32>(highest, creature->maxlevel);
        if (creature->rank == CREATURE_ELITE_ELITE || creature->rank == CREATURE_ELITE_RAREELITE)
        {
            lowestElite = std::min<uint32>(lowestElite, creature->minlevel);
            highestElite = std::max<uint32>(highestElite, creature->maxlevel);
        }
    }

    if (highestElite)
    {
        lowest = lowestElite;
        highest = highestElite;
    }

    if (!highest)
        return {};

    return lowest == highest ? Acore::StringFormat("level {}", lowest)
                             : Acore::StringFormat("level {}-{}", lowest, highest);
}

// Zone the instance is entered from, e.g. "Tanaris (Zul'Farrak)"; empty when no entrance trigger is known.
std::string InstanceEntrance(uint32 mapId)
{
    for (auto const& [triggerId, teleport] : sObjectMgr->GetAllAreaTriggerTeleports())
    {
        if (teleport.target_mapId != mapId)
            continue;

        AreaTrigger const* trigger = sObjectMgr->GetAreaTrigger(triggerId);
        if (!trigger || trigger->map == mapId)
            continue;

        uint32 zoneId = 0;
        uint32 areaId = 0;
        sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, trigger->map, trigger->x, trigger->y, trigger->z);
        std::string place = AreaName(zoneId);
        std::string const area = AreaName(areaId);
        if (place.empty())
        {
            MapEntry const* map = sMapStore.LookupEntry(trigger->map);
            place = map && map->name[LOCALE_enUS] ? map->name[LOCALE_enUS] : "";
        }
        else if (!area.empty() && area != place)
            place += " (" + area + ")";

        if (!place.empty())
            return place;
    }

    return {};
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
        bool const sameMap = !instanced && data.mapid == player->GetMapId();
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

        bool const sameMap = data.mapid == player->GetMapId();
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

std::string InstanceBosses(uint32 mapId, uint32 difficulty)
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
            out += Acore::StringFormat("    - npc:{} {}, level {}\n", encounter->creditEntry,
                sObjectMgr->GetCreatureTemplate(encounter->creditEntry)->Name, LevelText(*boss));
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
                    : Warn(Acore::StringFormat("you are level {}", player->GetLevel())) })));

    if (rules->levelMax)
        out += Acore::StringFormat("    - maximum level {}{}\n", rules->levelMax,
            DisplayRow(Parts({ Acore::StringFormat("maximum level {}", rules->levelMax),
                player->GetLevel() <= rules->levelMax ? Good("met")
                    : Warn(Acore::StringFormat("you are level {}", player->GetLevel())) })));

    if (rules->reqItemLevel)
        out += Acore::StringFormat("    - average item level {} or higher{}\n", rules->reqItemLevel,
            DisplayRow(Acore::StringFormat("average item level {} or higher", rules->reqItemLevel)));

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
        if (member.Level + 2 < bossLevel)
        {
            level = Acore::StringFormat("{} levels below the bosses", bossLevel - member.Level);
            problems.push_back(Acore::StringFormat("{} is {} levels below the bosses", member.Name,
                bossLevel - member.Level));
        }

        out += Acore::StringFormat("    - {}: level {} {} ({}) - {}{}\n", member.Name, member.Level, member.Class, role,
            level, DisplayRow(Parts({ Acore::StringFormat("[[member:{}]]", member.Name),
                Dim(Acore::StringFormat("{} {}", member.Level, member.Class)),
                Dim(!member.Online ? std::string("offline") : member.Bot && !member.BotRole.empty() ? member.BotRole
                    : member.Role),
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

std::string LookupDungeon(Player* player, nlohmann::json const& arguments)
{
    std::string const name = ToLower(Trim(StringArgument(arguments, "name")));
    uint32 level = 0;
    ParseId(Trim(StringArgument(arguments, "level")), level);

    // Sorted by the level the place is tuned for, then by name.
    std::map<std::pair<uint32, std::string>, LFGDungeonEntry const*> matches;
    for (uint32 i = 0; i < sLFGDungeonStore.GetNumRows(); ++i)
    {
        LFGDungeonEntry const* dungeon = sLFGDungeonStore.LookupEntry(i);
        if (!dungeon || !dungeon->Name[LOCALE_enUS] || !DungeonTypeName(*dungeon))
            continue;

        std::string const dungeonName = dungeon->Name[LOCALE_enUS];
        if (!name.empty() && !ContainsAllWords(ToLower(dungeonName), name))
            continue;

        if (level && (level < dungeon->MinLevel || level > dungeon->MaxLevel))
            continue;

        matches[{ dungeon->TargetLevel, dungeonName + DungeonTypeName(*dungeon) }] = dungeon;
    }

    if (matches.empty())
        return Miss("No dungeon or raid matches. Try part of the name, or a level on its own.");

    bool const detailed = matches.size() <= MaxDetailedDungeons;
    std::string out = Acore::StringFormat(
        "{} match(es), lowest level first. The player is level {}. "
        "\"Enemies\" is the level of what is actually spawned inside on this server and is the best guide: a "
        "group should be at or just below those levels, with a tank and a healer for 5-player dungeons. Wings "
        "of one instance share a map, so they show the same enemy levels.{}\n",
        matches.size(), player->GetLevel(),
        detailed ? "" : " Ask again with a name for bosses and entry requirements.");
    for (auto const& [key, dungeon] : matches)
    {
        out += Acore::StringFormat("- dungeon:{} {} ({}): Dungeon Finder allows level {}-{}", dungeon->ID,
            dungeon->Name[LOCALE_enUS], DungeonTypeName(*dungeon), dungeon->MinLevel, dungeon->MaxLevel);
        std::string const mobs = InstanceMobLevels(dungeon->MapID, dungeon->Difficulty);
        if (!mobs.empty())
            out += "; enemies " + mobs;

        std::string const entrance = InstanceEntrance(dungeon->MapID);
        if (!entrance.empty())
            out += "; entrance in " + entrance;

        out += DisplayRow(Parts({ Acore::StringFormat("[[dungeon:{}]]", dungeon->ID),
            Dim(Acore::StringFormat("level {}-{}", dungeon->MinLevel, dungeon->MaxLevel)),
            mobs.empty() ? std::string() : Dim("enemies " + mobs) }));
        out += '\n';
        if (!detailed)
            continue;

        std::string const bosses = InstanceBosses(dungeon->MapID, dungeon->Difficulty);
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
    }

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
    return ParseId(Trim(StringArgument(arguments, key)), value) ? value : fallback;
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
    for (char const* marker : { "deprecated", "(old)", "monster - ", "[ph]", "npc equip", "unused", "(test)" })
        if (lowered.find(marker) != std::string::npos)
            return true;

    return lowered.compare(0, 5, "test ") == 0;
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
    float Score(ItemTemplate const& proto) { return _calculator.CalculateItem(proto.ItemId); }

private:
    StatsWeightCalculator _calculator;
#else
    explicit ItemScorer(Player* /*player*/) { }

    static bool Available() { return false; }
    float Score(ItemTemplate const& /*proto*/) { return 0.0f; }
#endif
};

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
std::string UpgradeNote(Player* player, ItemScorer& scorer, ItemTemplate const& proto)
{
    std::vector<uint8> const slots = EquipSlotsFor(proto.InventoryType);
    if (!ItemScorer::Available() || slots.empty())
        return {};

    InventoryResult const usable = player->CanUseItem(&proto);
    if (usable != EQUIP_ERR_OK && usable != EQUIP_ERR_CANT_EQUIP_LEVEL_I)
        return " | this character cannot use it";

    // With two slots (rings, trinkets) the item would replace the weaker of the two.
    Item const* worst = nullptr;
    float worstScore = 0.0f;
    for (uint8 const slot : slots)
    {
        Item const* equipped = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        if (!equipped)
            return " | fills a slot that is empty now";

        if (equipped->GetEntry() == proto.ItemId)
            return " | this is what the character wears";

        float const score = scorer.Score(*equipped->GetTemplate());
        if (!worst || score < worstScore)
        {
            worst = equipped;
            worstScore = score;
        }
    }

    float const score = scorer.Score(proto);
    char const* const random = proto.RandomProperty || proto.RandomSuffix ? ", its random stats not counted" : "";
    if (usable == EQUIP_ERR_CANT_EQUIP_LEVEL_I)
        return Acore::StringFormat(" | level too low to wear it yet; score {:.0f} against {:.0f} for the worn {}{}",
            score, worstScore, ItemRef(worst->GetEntry()), random);

    if (score > worstScore * 1.02f)
        return Acore::StringFormat(" | UPGRADE: score {:.0f} against {:.0f} for the worn {}{}", score, worstScore,
            ItemRef(worst->GetEntry()), random);

    return Acore::StringFormat(" | not an upgrade: score {:.0f} against {:.0f} for the worn {}{}", score,
        worstScore, ItemRef(worst->GetEntry()), random);
}

// The few words of an UpgradeNote that belong in a display row.
char const* ShortVerdict(std::string const& note)
{
    if (note.find("UPGRADE") != std::string::npos)
        return "upgrade";

    if (note.find("not an upgrade") != std::string::npos)
        return "not an upgrade";

    if (note.find("empty") != std::string::npos)
        return "fills an empty slot";

    if (note.find("level too low") != std::string::npos)
        return "for later, level too low now";

    if (note.find("cannot use") != std::string::npos)
        return "cannot be used";

    return note.find("wears") != std::string::npos ? "already worn" : "";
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
std::string ShortSource(ItemTemplate const& proto, Player* player);

std::string FindItems(Player* player, nlohmann::json const& arguments)
{
    std::string const category = Normalize(StringArgument(arguments, "category"));
    std::string const slot = Normalize(StringArgument(arguments, "slot"));
    std::string const type = Normalize(StringArgument(arguments, "type"));
    std::string const stat = Normalize(StringArgument(arguments, "stat"));
    std::string const name = Normalize(StringArgument(arguments, "name"));
    std::string const qualityText = Normalize(StringArgument(arguments, "min_quality"));
    if (category.empty() && slot.empty() && type.empty())
        return Miss("Give at least one of category, slot or type.");

    bool const usableOnly = BoolArgument(arguments, "usable_by_player");
    uint32 const minLevel = UIntArgument(arguments, "min_level", 0);
    uint32 const maxLevel = UIntArgument(arguments, "max_level", usableOnly ? player->GetLevel() : 255);
    uint32 minQuality = 0;
    for (uint32 quality = ITEM_QUALITY_POOR; quality <= ITEM_QUALITY_HEIRLOOM; ++quality)
        if (qualityText == QualityName(quality))
            minQuality = quality;

    std::vector<ItemTemplate const*> found;
    for (auto const& [entry, proto] : *sObjectMgr->GetItemTemplateStore())
    {
        if (proto.RequiredLevel < minLevel || proto.RequiredLevel > maxLevel || proto.Quality < minQuality)
            continue;

        // Many quest rewards carry no level requirement, yet come from quests far above the player.
        // Item level tracks the content an item is from, so use it to leave those out.
        if (usableOnly && !proto.RequiredLevel && proto.ItemLevel > maxLevel + NoRequirementItemLevelMargin)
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

        if (usableOnly)
        {
            // Level is the caller's to choose through min_level / max_level.
            InventoryResult const result = player->CanUseItem(&proto);
            if (result != EQUIP_ERR_OK && result != EQUIP_ERR_CANT_EQUIP_LEVEL_I)
                continue;
        }

        found.push_back(&proto);
    }

    std::string filters;
    for (char const* key : { "category", "slot", "type", "stat", "name", "min_quality", "min_level", "max_level" })
    {
        std::string const value = StringArgument(arguments, key);
        if (!value.empty())
            filters += Acore::StringFormat("{}{}={}", filters.empty() ? "" : ", ", key, value);
    }

    if (usableOnly)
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

    std::sort(found.begin(), found.end(), [&scores, scored](ItemTemplate const* left, ItemTemplate const* right)
    {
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
    if (found.size() > MaxFoundItems)
        out += Acore::StringFormat("Only the top {} are listed; add filters (level range, min_quality, stat, type) "
                                   "to see others.\n", MaxFoundItems);

    out += Acore::StringFormat("Line format: item:ID name (quality, item level, slot and type, level requirement) | "
        "stats | armor or dps | notes{}. For every source of an item, call item_sources with its id.\n",
        scored ? Acore::StringFormat(" | from: where the first {} come from (the first entry of each kind of source; "
                     "enough to say where to get it)", MaxSourceHints) : std::string());
    for (std::size_t i = 0; i < std::min(found.size(), MaxFoundItems); ++i)
    {
        std::string row = ItemRow(*found[i]);
        row.pop_back();
        std::string note = scored ? UpgradeNote(player, scorer, *found[i]) : std::string();
        if (scored && i < MaxSourceHints)
            note += " | from: " + SourceHint(*found[i], player);

        // Owning it and wearing it are different things, and neither is "has the quest for it".
        if (uint32 const owned = scored ? player->GetItemCount(found[i]->ItemId, true) : 0;
            owned && note.find("wears") == std::string::npos)
            note += " | the character already OWNS this item (bags or bank) and only has to equip it";

        char const* const verdict = ShortVerdict(note);
        // The list is sorted best first, so "upgrade" on every row says nothing. A row only carries
        // a verdict when it is something else: for later, cannot use, already worn.
        out += row + note + DisplayRow(Parts({ Acore::StringFormat("[[item:{}]]", found[i]->ItemId),
            std::string_view(verdict) == "upgrade" ? std::string() : VerdictPart(verdict),
            ActiveRows && scored && i < MaxSourceHints ? ShortSource(*found[i], player) : std::string() })) + "\n";
    }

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
    MAX_LOOT_KIND
};

constexpr char const* LootTables[MAX_LOOT_KIND] = {
    "creature_loot_template", "skinning_loot_template", "pickpocketing_loot_template", "gameobject_loot_template",
    "item_loot_template", "fishing_loot_template", "reference_loot_template"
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
        QueryResult result = WorldDatabase.Query("SELECT Entry, Item, Reference, Chance, QuestRequired FROM {}",
            LootTables[kind]);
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
                static_cast<uint32>(std::abs(reference)), row.Chance, row.Quest });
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
                if (effect.Effect == SPELL_EFFECT_CREATE_ITEM && effect.ItemType)
                    index.CraftedBy.emplace(effect.ItemType, spellId);

    return index;
}

SourceIndex const& Sources()
{
    static SourceIndex const index = BuildSourceIndex();
    return index;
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

struct Drop
{
    float Chance = 0.0f;
    bool  Quest = false;
    bool  Shared = false; // reached through a reference table; Chance is then the chance to roll that table

    // Best first: direct drops before shared tables, then by chance.
    bool operator<(Drop const& other) const
    {
        return Shared != other.Shared ? !Shared : Chance > other.Chance;
    }
};

// Loot id (of the given table) -> how that loot yields the item.
std::map<uint32, Drop> CollectDrops(SourceIndex const& index, LootKind kind, uint32 itemId,
    std::vector<uint32> const& references)
{
    std::map<uint32, Drop> drops;
    if (auto const found = index.ByItem[kind].find(itemId); found != index.ByItem[kind].end())
        for (LootRow const& row : found->second)
            drops.emplace(row.Entry, Drop{ row.Chance, row.Quest, false });

    for (uint32 const reference : references)
        if (auto const found = index.ByReference[kind].find(reference); found != index.ByReference[kind].end())
            for (LootRow const& row : found->second)
                drops.emplace(row.Entry, Drop{ row.Chance, row.Quest, true });

    return drops;
}

std::string ChanceText(Drop const& drop)
{
    std::string out = drop.Shared
        ? Acore::StringFormat("one of several items in a shared loot table that is rolled {:.3g}% of the time",
              drop.Chance)
        : drop.Chance > 0.0f ? Acore::StringFormat("{:.3g}% chance", drop.Chance)
        : std::string("equal share of a loot group");
    if (drop.Quest)
        out += ", only while on the quest that needs it";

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
    std::size_t const listed = std::min(sources.size(), worldDrop ? WorldDropExamples : MaxSourcesListed);
    std::string out = Acore::StringFormat("{} ({} creatures):\n", title, sources.size());
    if (worldDrop)
        out += Acore::StringFormat("- This is a world drop: {} different creatures of level {}-{} can yield it, so "
                                   "no single one is worth farming. The {} best:\n", sources.size(), lowest, highest,
                                   listed);

    for (std::size_t i = 0; i < listed; ++i)
    {
        CreatureTemplate const& creature = *sources[i].second;
        std::string const& location = NpcLocation(creature.Entry);
        out += Acore::StringFormat("- npc:{} {}, level {}, {} - {}\n", creature.Entry, creature.Name,
            LevelText(creature), location.empty() ? "no fixed spawn" : location, ChanceText(sources[i].first));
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
            if (VendorItemData const* stock = sObjectMgr->GetNpcVendorItemList(entry))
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
        for (auto const& [questId, quest] : sObjectMgr->GetQuestTemplates())
            ids.push_back(questId);

        std::sort(ids.begin(), ids.end());
        for (uint32 const questId : ids)
        {
            Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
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

    for (uint32 const entry : vendors->second)
    {
        CreatureTemplate const* found = sObjectMgr->GetCreatureTemplate(entry);
        VendorItemData const* stock = sObjectMgr->GetNpcVendorItemList(entry);
        if (!found || !stock)
            continue;

        CreatureTemplate const& creature = *found;

        auto const sold = std::find_if(stock->m_items.begin(), stock->m_items.end(),
            [&proto](VendorItem const* item) { return item->item == proto.ItemId; });
        if (sold == stock->m_items.end() || ++total > MaxSourcesListed)
            continue;

        std::string const& location = NpcLocation(entry);
        out += Acore::StringFormat("- npc:{} {}{}, {} - {}{}\n", entry, creature.Name,
            creature.SubName.empty() ? "" : " <" + creature.SubName + ">",
            location.empty() ? "no fixed spawn" : location,
            (*sold)->ExtendedCost ? "costs a special currency (honor, emblems or tokens), not just gold"
                                  : Money(proto.BuyPrice),
            (*sold)->maxcount ? ", limited stock" : "");
    }

    return total ? Acore::StringFormat("Sold by ({} vendors):\n", total) + out + MoreLine(total) : std::string();
}

// With a player, each quest also says where the character stands on it, so "has the quest" is not
// mistaken for "has the item", and a reward of a finished quest is not offered again.
std::string QuestSources(uint32 itemId, Player* player = nullptr)
{
    std::string out;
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
            if (player->GetQuestRewardStatus(questId) && !quest->IsRepeatable())
                status = "; the character already finished this quest, so this reward can no longer be had from it";
            else if (player->GetQuestStatus(questId) != QUEST_STATUS_NONE)
                status = "; the quest is in the character's log but the item is NOT owned yet: finish the quest "
                         "to get it";
            else if (player->CanTakeQuest(quest, false))
                status = "; the character can pick this quest up now";
            else
                status = "; the character cannot take this quest yet";
        }

        out += Acore::StringFormat("- quest:{} {} (quest level {}, requires level {}) - {}{}\n", questId,
            quest->GetTitle(), quest->GetQuestLevel(), quest->GetMinLevel(), how, status);
    }

    return total ? Acore::StringFormat("From quests ({}):\n", total) + out + MoreLine(total) : std::string();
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
        SkillLineAbilityMapBounds const abilities = sSpellMgr->GetSkillLineAbilityMapBounds(spell->second);
        for (auto ability = abilities.first; ability != abilities.second && skillName.empty(); ++ability)
            if (SkillLineEntry const* skill = sSkillLineStore.LookupEntry(ability->second->SkillLine))
                if (skill->name[LOCALE_enUS])
                    skillName = skill->name[LOCALE_enUS];

        out += Acore::StringFormat("- spell \"{}\"{}\n", info->SpellName[LOCALE_enUS],
            skillName.empty() ? "" : " (" + skillName + ")");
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
            entry = entry.substr(0, SafeCut(std::string_view(entry).substr(0, MaxSourceHintBytes))) + "...";

        out += (out.empty() ? "" : "; ") + section.substr(0, titleEnd) + ": " + entry;
    }

    return out.empty() ? "no vendor, quest, recipe or creature drop is listed (a chest, an event, or unobtainable)"
                       : out;
}

// The same in a few words for a row: "sold by npc:984", "quest:3463", "drops from npc:7267".
std::string ShortSource(ItemTemplate const& proto, Player* player)
{
    SourceIndex const& index = Sources();
    std::vector<uint32> const references = ReferencesContaining(index, proto.ItemId);
    std::pair<char const*, std::string> const sections[] =
    {
        // No word in front of a vendor or a quest: the link's own tooltip says what it is (a
        // merchant's trade, a quest).
        { "", VendorSources(proto) },
        { "", QuestSources(proto.ItemId, player) },
        { "crafted", CraftSources(index, proto.ItemId) },
        { "", CreatureSources(index, LOOT_KIND_CREATURE, "Dropped by", proto.ItemId, references) }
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
            return Dim("world drop");

        if (!isReference)
            return Dim(label);

        return Parts({ Dim(label), "[[" + reference + "]]" });
    }

    return Dim("special source");
}

std::string ItemSources(Player* player, std::string_view query)
{
    uint32 id = 0;
    if (!ParseIdQuery(query, id))
    {
        std::string const lowered = ToLower(query);
        if (lowered.size() < 3)
            return "Give an item id or at least three characters of the item name.";

        std::vector<NameMatch> matches;
        for (auto const& [entry, proto] : *sObjectMgr->GetItemTemplateStore())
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
                    names.push_back("object \"" + object->name + "\"");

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
        + CreatureSources(index, LOOT_KIND_PICKPOCKET, "Pickpocketed from", id, references);

    if (sources.empty())
        return Acore::StringFormat("No source found for {}. It is not sold, dropped, crafted, fished or rewarded by "
                                   "a quest in this database; it may come from disenchanting, prospecting, milling, "
                                   "an event, a script, or not be obtainable at all.", ItemBrief(*proto));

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
SpawnsByEntry const& CreatureSpawns()
{
    static SpawnsByEntry const spawns = []
    {
        SpawnsByEntry out;
        for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
            if (IsOpenWorldMap(data.mapid))
                for (uint32 const entry : { data.id, data.id2, data.id3 })
                    if (entry)
                        out[entry].push_back({ data.mapid, data.posX, data.posY, data.posZ });

        return out;
    }();
    return spawns;
}

SpawnsByEntry const& ObjectSpawns()
{
    static SpawnsByEntry const spawns = []
    {
        SpawnsByEntry out;
        for (auto const& [spawnId, data] : sObjectMgr->GetAllGOData())
            if (IsOpenWorldMap(data.mapid))
                out[data.id].push_back({ data.mapid, data.posX, data.posY, data.posZ });

        return out;
    }();
    return spawns;
}

// "Zone (Area) [[loc:...]]" for a point in the open world.
std::string PlaceText(SpawnPoint const& point)
{
    uint32 zoneId = 0;
    uint32 areaId = 0;
    sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, point.Map, point.X, point.Y, point.Z);
    std::string place = AreaName(zoneId);
    std::string const area = AreaName(areaId);
    if (place.empty())
    {
        MapEntry const* map = sMapStore.LookupEntry(point.Map);
        place = map && map->name[LOCALE_enUS] ? map->name[LOCALE_enUS] : "unknown map";
    }
    else if (!area.empty() && area != place)
        place += " (" + area + ")";

    return place + ZoneCoordinates(zoneId, point.X, point.Y);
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
    std::string clean;
    for (char const c : label.substr(0, MaxPlaceLabelBytes))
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
    if (point.Map != player->GetMapId())
        return {};

    return Acore::StringFormat(", {:.0f} yards {}", player->GetDistance(point.X, point.Y, point.Z),
        CompassDirection(point.X - player->GetPositionX(), point.Y - player->GetPositionY()));
}

// The "where" part of a row: "193 yd SW" when on the player's map, otherwise the place as a
// clickable location (or its name when it has no map position).
std::string Where(Player* player, SpawnPoint const& point)
{
    if (point.Map == player->GetMapId())
        return Dim(Acore::StringFormat("{:.0f} yd {}", player->GetDistance(point.X, point.Y, point.Z),
            ShortDirection(CompassDirection(point.X - player->GetPositionX(), point.Y - player->GetPositionY()))));

    std::string const place = PlaceText(point);
    std::size_t const marker = place.find(" [[loc:");
    return marker == std::string::npos ? Dim(place) : Parts({ Dim(place.substr(0, marker)), place.substr(marker + 1) });
}

// A top-level zone by area id or English name; several areas can share a name, a zone wins.
AreaTableEntry const* FindZone(std::string_view text)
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

    // The client only has maps for zones without a parent.
    return area && area->zone ? sAreaTableStore.LookupEntry(area->zone) : area;
}

// True when the point lies on that zone's map sheet. A rectangle test: cheap, and good enough to
// sort spawns into zones without asking the terrain.
bool IsInZoneRectangle(uint32 zoneId, float x, float y)
{
    float const worldX = x;
    Map2ZoneCoordinates(x, y, zoneId);
    return x != worldX && x >= 0.0f && x <= 100.0f && y >= 0.0f && y <= 100.0f;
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
        problem = "Give an NPC id or at least three characters of its name.";
        return nullptr;
    }

    std::vector<NameMatch> matches;
    for (auto const& [entry, creature] : *sObjectMgr->GetCreatureTemplates())
        if (accept(creature))
            MatchName(creature.Name, lowered, entry, matches);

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

std::string FindQuests(Player* player, nlohmann::json const& arguments)
{
    std::string const zoneText = StringArgument(arguments, "zone");
    bool const includeTrivial = BoolArgument(arguments, "include_low_level");
    uint32 const minLevel = UIntArgument(arguments, "min_level", 0);
    uint32 const maxLevel = UIntArgument(arguments, "max_level", 0);
    std::string const order = ToLower(Trim(StringArgument(arguments, "sort")));
    AreaTableEntry const* zone = zoneText.empty() ? nullptr : FindZone(zoneText);
    if (!zoneText.empty() && !zone)
        return Miss(Acore::StringFormat("No zone is called \"{}\". Use the English zone name, or leave zone out to "
                                   "search around the player.", zoneText));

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
    FactionTemplateEntry const* playerFaction = player->GetFactionTemplateEntry();
    std::map<uint32, Offer> offers;       // quest id -> its nearest giver
    std::unordered_set<uint32> rejected;  // quests already found not to be available
    auto const consider = [&](QuestRelations const* relations, SpawnsByEntry const& spawns, bool object)
    {
        for (auto const& [giver, questId] : *relations)
        {
            if (rejected.count(questId))
                continue;

            auto const places = spawns.find(giver);
            if (places == spawns.end())
                continue;

            SpawnPoint const* best = nullptr;
            float bestDistance = 0.0f;
            for (SpawnPoint const& point : places->second)
            {
                if (zone ? (point.Map != zone->mapid || !IsInZoneRectangle(zone->ID, point.X, point.Y))
                         : point.Map != player->GetMapId())
                    continue;

                float const distance = point.Map == player->GetMapId()
                    ? player->GetDistance(point.X, point.Y, point.Z) : 0.0f;
                if (!best || distance < bestDistance)
                {
                    best = &point;
                    bestDistance = distance;
                }
            }

            if (!best)
                continue;

            auto const known = offers.find(questId);
            if (known != offers.end())
            {
                if (bestDistance < known->second.Distance)
                    known->second = { bestDistance, giver, object, *best };

                continue;
            }

            // The costly checks, once per quest.
            Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
            bool available = quest && player->GetQuestStatus(questId) == QUEST_STATUS_NONE
                && (!player->GetQuestRewardStatus(questId) || quest->IsRepeatable());
            if (available && !includeTrivial)
            {
                int32 const level = player->GetQuestLevel(quest);
                available = level <= 0 || static_cast<uint32>(level) > grayLevel;
            }

            if (available && (minLevel || maxLevel))
            {
                uint32 const level = static_cast<uint32>(std::max<int32>(player->GetQuestLevel(quest), 0));
                available = level >= minLevel && (!maxLevel || level <= maxLevel);
            }

            if (available && !object)
            {
                // A quest giver of the other faction will not talk to the player.
                CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(giver);
                FactionTemplateEntry const* faction = creature
                    ? sFactionTemplateStore.LookupEntry(creature->faction) : nullptr;
                available = creature && !(faction && playerFaction && faction->IsHostileTo(*playerFaction));
            }

            if (!available || !player->CanTakeQuest(quest, false))
            {
                rejected.insert(questId);
                continue;
            }

            offers[questId] = { bestDistance, giver, object, *best };
        }
    };

    consider(sObjectMgr->GetCreatureQuestRelationMap(), CreatureSpawns(), false);
    consider(sObjectMgr->GetGOQuestRelationMap(), ObjectSpawns(), true);
    if (offers.empty())
        return Acore::StringFormat("No quest the player can take right now is offered {}{}{}.",
            zone ? std::string("in ") + zone->area_name[LOCALE_enUS] : std::string("on this continent"),
            minLevel || maxLevel ? " within the quest levels asked for" : "",
            includeTrivial ? "" : " (low-level quests that give no experience are left out; set "
                                  "include_low_level to see them)");

    std::vector<std::pair<uint32, Offer>> sorted(offers.begin(), offers.end());
    // Only the first few entries can be shown, so the order decides the answer: a question about
    // the lowest or highest quests asks for that order instead of the nearest.
    bool const byLevel = order == "lowest_level" || order == "highest_level";
    bool const highestFirst = order == "highest_level";
    std::sort(sorted.begin(), sorted.end(), [player, byLevel, highestFirst](auto const& left, auto const& right)
    {
        int32 const a = player->GetQuestLevel(sObjectMgr->GetQuestTemplate(left.first));
        int32 const b = player->GetQuestLevel(sObjectMgr->GetQuestTemplate(right.first));
        if (byLevel && a != b)
            return highestFirst ? a > b : a < b;

        // By distance around the player; in another zone distance means nothing, so by level there.
        if (left.second.Distance != right.second.Distance)
            return left.second.Distance < right.second.Distance;

        return a < b;
    });

    std::string out = Acore::StringFormat(
        "{} quests the player can take now (level, class, race and earlier quests all checked){}, {} first.{}\n",
        sorted.size(), zone ? std::string(" in ") + zone->area_name[LOCALE_enUS] : std::string(),
        highestFirst ? "highest level" : byLevel || (zone && zone->mapid != player->GetMapId()) ? "lowest level"
                                                                                                : "nearest",
        sorted.size() > MaxQuestsListed ? Acore::StringFormat(" Only the first {} are listed.", MaxQuestsListed)
                                        : std::string());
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
        out += Acore::StringFormat("- quest:{} {} (level {}{}) from {}{}, {}{}\n", sorted[i].first,
            quest->GetTitle(), player->GetQuestLevel(quest), QuestTags(*quest), giver,
            DistanceText(player, offer.Where), place,
            DisplayRow(Parts({ Acore::StringFormat("[[quest:{}]]", sorted[i].first),
                offer.Object ? Dim("object") : Acore::StringFormat("[[npc:{}]]", offer.Giver),
                Where(player, offer.Where) })));
    }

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
            CollectLoot(index, LOOT_KIND_REFERENCE, row.Reference, true, shared ? tableChance : row.Chance,
                depth + 1, out);
        else
            out.emplace(row.Item, Drop{ shared ? tableChance : row.Chance, row.Quest, shared });
    }
}

std::string LootLines(Player* player, ItemScorer& scorer, std::map<uint32, Drop> const& drops, uint32 minQuality,
    bool usableOnly, std::size_t limit)
{
    std::vector<std::pair<ItemTemplate const*, Drop>> items;
    for (auto const& [itemId, drop] : drops)
    {
        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemId);
        if (!proto || (proto->Quality < minQuality && !drop.Quest))
            continue;

        // "Usable" only rules out gear the character can never wear; materials and the like stay.
        InventoryResult const usable = player->CanUseItem(proto);
        if (usableOnly && !EquipSlotsFor(proto->InventoryType).empty() && usable != EQUIP_ERR_OK
            && usable != EQUIP_ERR_CANT_EQUIP_LEVEL_I)
            continue;

        items.emplace_back(proto, drop);
    }

    std::sort(items.begin(), items.end(), [](auto const& left, auto const& right)
    {
        if (left.first->Quality != right.first->Quality)
            return left.first->Quality > right.first->Quality;

        if (left.first->ItemLevel != right.first->ItemLevel)
            return left.first->ItemLevel > right.first->ItemLevel;

        return left.first->ItemId < right.first->ItemId;
    });

    std::string out;
    for (std::size_t i = 0; i < std::min(items.size(), limit); ++i)
    {
        std::string const note = UpgradeNote(player, scorer, *items[i].first);
        char const* const verdict = ShortVerdict(note);
        // The row gets the chance in a few words: the sentence for the model is too long for one.
        Drop const& drop = items[i].second;
        std::string const chance = ChanceText(drop);
        std::string shortChance = drop.Chance > 0.0f ? Acore::StringFormat("{:.3g}%", drop.Chance) : std::string();
        if (drop.Shared)
            shortChance += shortChance.empty() ? "shared table" : ", shared table";

        if (drop.Quest)
            shortChance += shortChance.empty() ? "quest only" : ", quest only";

        out += Acore::StringFormat("  - {} - {}{}{}\n", ItemBrief(*items[i].first), chance, note,
            DisplayRow(Parts({ Acore::StringFormat("[[item:{}]]", items[i].first->ItemId), Dim(shortChance),
                VerdictPart(verdict) })));
    }


    if (items.size() > limit)
        out += Acore::StringFormat("  - ({} more not listed; raise min_quality to narrow)\n", items.size() - limit);

    return out;
}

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
            std::string const lines = LootLines(player, scorer, drops, minQuality, usableOnly, MaxBossLootListed);
            out += Acore::StringFormat("- {}, level {}:\n{}", NpcRef(encounter->creditEntry), LevelText(*boss),
                lines.empty() ? "  - nothing listed on the boss itself (the loot may be in a chest)\n" : lines);
        }

        return out;
    }

    std::string problem;
    CreatureTemplate const* creature = ResolveNpc(Trim(StringArgument(arguments, "npc")),
        [](CreatureTemplate const& candidate) { return candidate.lootid != 0; }, "creature with loot", problem);
    if (!creature)
        return problem.empty() ? "Give npc (a creature id or name) or dungeon (an id from lookup_dungeon)."
                               : problem;

    std::map<uint32, Drop> drops;
    CollectLoot(index, LOOT_KIND_CREATURE, creature->lootid, false, 0.0f, 0, drops);
    std::string const lines = LootLines(player, scorer, drops, minQuality, usableOnly, MaxLootListed);
    return Acore::StringFormat("Loot of {}{}", NpcDetails(*creature), header)
        + (lines.empty() ? "  - nothing of that quality\n" : lines);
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
                              scorer.Score(*equipped->GetTemplate()))
                        : std::string("  that slot is empty\n");
    }

    std::string const verdict = UpgradeNote(player, scorer, proto);
    return out + "  verdict:" + (verdict.size() > 2 ? verdict.substr(2) : std::string(" none")) + "\n";
}

// ---------------------------------------------------------------------------------------------
// npc_offers: what a vendor sells and a trainer teaches
// ---------------------------------------------------------------------------------------------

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
        out += Acore::StringFormat("Sells {} items (the player has {}):\n", stock->m_items.size(),
            Money(player->GetMoney()));
        std::size_t listed = 0;
        for (VendorItem const* sold : stock->m_items)
        {
            ItemTemplate const* proto = sObjectMgr->GetItemTemplate(sold->item);
            if (!proto || ++listed > MaxStockListed)
                continue;

            std::string const price = sold->ExtendedCost ? std::string("special currency") : Money(proto->BuyPrice);
            out += Acore::StringFormat("- {} - {}{}{}{}\n", ItemBrief(*proto),
                sold->ExtendedCost ? std::string("costs a special currency (honor, emblems or tokens)") : price,
                proto->BuyCount > 1 ? Acore::StringFormat(" for {}", proto->BuyCount) : std::string(),
                sold->maxcount ? ", limited stock" : "",
                DisplayRow(Parts({ Acore::StringFormat("[[item:{}]]", sold->item),
                    sold->ExtendedCost ? Dim("special currency") : Coins(proto->BuyPrice) })));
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
                    taught.emplace_back(spell.ReqLevel, Acore::StringFormat("- level {}: {} - {}{}\n", spell.ReqLevel,
                        SpellLabel(spell.SpellId), Money(spell.MoneyCost),
                        spell.ReqSkillRank ? Acore::StringFormat(", needs skill {}", spell.ReqSkillRank)
                                           : std::string()));

            std::sort(taught.begin(), taught.end());
            out += Acore::StringFormat("{}Teaches {} spells that need level {} to {}:\n",
                forPlayer ? "" : "This trainer does not teach this character (another class, race or profession). ",
                taught.size(), from, to == 255 ? std::string("any") : std::to_string(to));
            for (std::size_t i = 0; i < std::min<std::size_t>(taught.size(), 80); ++i)
                out += taught[i].second;

            if (taught.size() > 80)
                out += Acore::StringFormat("- ({} more; narrow with from_level and to_level)\n", taught.size() - 80);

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
                    DisplayRow(Parts({ Acore::StringFormat("[[spell:{}]]", spell.SpellId), Coins(spell.MoneyCost) })));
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
                Acore::StringFormat("- {} - needs {}, {}\n", SpellLabel(spell.SpellId),
                    needs.empty() ? "an earlier rank or ability first" : needs, Money(spell.MoneyCost)));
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
    if (point.Map != zone.mapid || !IsInZoneRectangle(zone.ID, point.X, point.Y))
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

std::string ClassSpells(Player* player, nlohmann::json const& arguments)
{
    uint32 from = UIntArgument(arguments, "from_level", 0);
    uint32 to = UIntArgument(arguments, "to_level", 0);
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

        std::string const label = Acore::StringFormat("{} - {}", SpellRef(spellId), Money(spell->MoneyCost));
        if (range)
            listed.push_back({ spell->ReqLevel, Acore::StringFormat("- level {}: {}{}{}\n", spell->ReqLevel, label,
                has ? ", already known" : "", DisplayRow(Parts({ Acore::StringFormat("[[spell:{}]]", spellId),
                    Dim(Acore::StringFormat("level {}", spell->ReqLevel)), Coins(spell->MoneyCost),
                    has ? Good("known") : std::string() }))) });
        else if (has)
            continue;
        else if (teachable.count(spellId))
        {
            now.push_back({ spell->ReqLevel, Acore::StringFormat("- {} (level {}){}\n", label, spell->ReqLevel,
                DisplayRow(Parts({ Acore::StringFormat("[[spell:{}]]", spellId), Coins(spell->MoneyCost) }))) });
            cost += spell->MoneyCost;
        }
        else if (spell->ReqLevel <= level)
            blocked.push_back({ spell->ReqLevel, Acore::StringFormat("- {} (level {})\n", label, spell->ReqLevel) });
        else
            later.push_back({ spell->ReqLevel, Acore::StringFormat("- level {}: {}{}\n", spell->ReqLevel, label,
                DisplayRow(Parts({ Acore::StringFormat("[[spell:{}]]", spellId),
                    Dim(Acore::StringFormat("level {}", spell->ReqLevel)), Coins(spell->MoneyCost) }))) });
    }

    std::string out = own
        ? Acore::StringFormat("Class trainers teach this character's class {} spells and ranks; the character is "
              "level {} and knows {} of them. Any trainer of the class teaches them (find one with find_nearby, role "
              "\"class trainer\").\n", spells.size(), level, known)
        : Acore::StringFormat("{} trainers teach {} spells and ranks. This is not the character's class.\n",
              ClassNameOf(classId), spells.size());
    auto const append = [&out](std::vector<Line>& lines)
    {
        std::sort(lines.begin(), lines.end());
        for (std::size_t i = 0; i < std::min(lines.size(), MaxSpellsListed); ++i)
            out += lines[i].Text;

        if (lines.size() > MaxSpellsListed)
            out += Acore::StringFormat("- ({} more; narrow with from_level and to_level)\n",
                lines.size() - MaxSpellsListed);
    };

    if (range)
    {
        out += Acore::StringFormat("Taught at level {} to {} ({}):\n", from, to, listed.size());
        if (listed.empty())
            out += "- nothing new at these levels\n";

        append(listed);
        return out;
    }

    if (now.empty())
        out += "Nothing can be learned at a trainer right now.\n";
    else
    {
        out += Acore::StringFormat("Can be learned at a trainer right now (together {}; the player has {}):\n",
            Money(cost), Money(player->GetMoney()));
        append(now);
    }

    if (!blocked.empty())
    {
        out += "The level is reached but a trainer will not teach these yet: each needs a talent the character has "
               "not taken, or its earlier rank. Do not recommend them unless asked:\n";
        append(blocked);
    }

    if (!later.empty())
    {
        out += Acore::StringFormat("Coming in the next {} levels:\n", ClassSpellsAhead);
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

    FactionTemplateEntry const* playerFaction = player->GetFactionTemplateEntry();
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
        FactionTemplateEntry const* faction = creature ? sFactionTemplateStore.LookupEntry(creature->faction) : nullptr;
        if (faction && playerFaction && faction->IsHostileTo(*playerFaction))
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
std::string ShipLines(Player* player, std::function<bool(ShipRoute::Stop const&)> const& wanted, bool rows)
{
    uint32 const hostileTeam = player->GetTeamId() == TEAM_ALLIANCE ? AREATEAM_HORDE : AREATEAM_ALLY;
    uint32 const side = player->GetTeamId() == TEAM_ALLIANCE ? 1 : 0;
    std::string out;
    for (ShipRoute const& route : ShipRoutes())
    {
        if (std::none_of(route.Stops.begin(), route.Stops.end(), wanted))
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

// The flights to take from the discovered point nearest to the player to the point called `to`,
// over points the character has discovered: the same connections the flight master's map offers.
std::string FlightRoute(Player* player, std::string const& to)
{
    uint32 const side = player->GetTeamId() == TEAM_ALLIANCE ? 1 : 0;
    auto const usable = [side](TaxiNodesEntry const* node)
    {
        return node && node->MountCreatureID[side] && node->name[LOCALE_enUS] && *node->name[LOCALE_enUS]
            && IsOpenWorldMap(node->map_id);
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
        if (node->map_id != player->GetMapId() || !player->m_taxi.IsTaximaskNodeKnown(node->ID))
            continue;

        float const distance = player->GetDistance(node->x, node->y, node->z);
        if (!start || distance < startDistance)
        {
            start = node;
            startDistance = distance;
        }
    }

    if (matches.empty())
        return Miss(Acore::StringFormat("No flight point of the player's faction has \"{}\" in its name. Flight "
            "points are named after the town and its zone, for example \"Ironforge, Dun Morogh\"; call flight_paths "
            "with a zone to see the names there.", to));

    if (!start)
        return "The character has not discovered any flight point on this continent, so no flight can start here.";

    std::sort(matches.begin(), matches.end());
    TaxiNodesEntry const* target = sTaxiNodesStore.LookupEntry(matches.front().Id);
    std::string out;
    if (!player->m_taxi.IsTaximaskNodeKnown(target->ID))
    {
        // Fly to the discovered point closest to it and walk the rest.
        TaxiNodesEntry const* closest = nullptr;
        float best = 0.0f;
        for (uint32 i = 0; i < sTaxiNodesStore.GetNumRows(); ++i)
        {
            TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(i);
            if (!usable(node) || node->map_id != target->map_id || !player->m_taxi.IsTaximaskNodeKnown(node->ID))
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

        out += Acore::StringFormat("The discovered point closest to it is {}, {:.0f} yards away; the rest is on foot. "
            "Route to that point:\n", closest->name[LOCALE_enUS], best);
        target = closest;
    }

    // Fewest flights first: a breadth-first walk over the connections between discovered points.
    std::map<uint32, uint32> cameFrom = { { start->ID, 0 } };
    std::map<uint32, uint32> price;
    std::deque<uint32> queue = { start->ID };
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
                || !player->m_taxi.IsTaximaskNodeKnown(destination))
                continue;

            cameFrom[destination] = at;
            price[destination] = path ? path->price : 0;
            queue.push_back(destination);
        }
    }

    if (start->ID == target->ID)
        return out + Acore::StringFormat("{} is the flight point the character is nearest to already: {}{}.",
            FlightPointName(player, *start), PlaceText({ start->map_id, start->x, start->y, start->z }),
            DistanceText(player, { start->map_id, start->x, start->y, start->z }));

    if (!cameFrom.count(target->ID))
        return out + Acore::StringFormat("No chain of flights between discovered points leads from {} to {}. They "
            "are on different continents, or a point in between is not discovered. Between continents travel goes "
            "by boat or zeppelin (listed below when one stops there), the Deeprun Tram or a portal.",
            start->name[LOCALE_enUS], target->name[LOCALE_enUS]);

    std::vector<uint32> hops;
    uint32 total = 0;
    for (uint32 at = target->ID; at != start->ID; at = cameFrom[at])
    {
        hops.insert(hops.begin(), at);
        total += price[at];
    }

    out += Acore::StringFormat("Flight route with the fewest flights, over points the character has discovered: "
        "start at {} ({}{})", FlightPointName(player, *start),
        PlaceText({ start->map_id, start->x, start->y, start->z }),
        DistanceText(player, { start->map_id, start->x, start->y, start->z }));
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
    std::string const rows = Acore::StringFormat("\nStart of the trip{}\nEnd of the trip{}\n",
        DisplayRow(Parts({ master.empty() ? std::string() : "[[" + master.substr(0, master.find(' ')) + "]]",
            master.empty() ? town(*start) : Dim(town(*start)),
            Where(player, { start->map_id, start->x, start->y, start->z }) })),
        DisplayRow(Parts({ town(*target), marker == std::string::npos ? std::string() : targetPlace.substr(marker + 1),
            Dim(Acore::StringFormat("{} flight{}", hops.size(), hops.size() == 1 ? "" : "s")), Coins(total) })));

    return out + rows + Acore::StringFormat(". {} flight(s); the flight master chains them into one trip when the "
        "destination is picked on the flight map. Link the flight master the player has to talk to, and give "
        "the destination with its location marker. "
        "Price about {} before reputation discounts. Flying time is not "
        "known here.", hops.size(), Money(total));
}

std::string FlightPaths(Player* player, nlohmann::json const& arguments)
{
    if (std::string const to(Trim(StringArgument(arguments, "to"))); !to.empty())
    {
        // Boats and zeppelins that stop at the place asked for come with the flights: they are how
        // one gets between continents, and to places no flight reaches.
        std::string const wanted = ToLower(to);
        std::string const ships = ShipLines(player,
            [&wanted](ShipRoute::Stop const& stop) { return ContainsAllWords(stop.Search, wanted); }, true);
        std::string const flights = FlightRoute(player, to);
        if (ships.empty())
            return flights;

        std::string const header = Acore::StringFormat("Boats and zeppelins that stop at \"{}\" (free, no flight "
            "point needed; board at the dock or the zeppelin tower of either stop):\n", to);
        if (!LastLookupMissed)
            return flights + "\n" + header + ships;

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
            || !IsOpenWorldMap(node->map_id))
            continue;

        SpawnPoint const point{ node->map_id, node->x, node->y, node->z };
        if (zone ? !IsInZone(*zone, point) : point.Map != player->GetMapId())
            continue;

        Node entry;
        entry.Known = player->m_taxi.IsTaximaskNodeKnown(node->ID);
        entry.Distance = point.Map == player->GetMapId() ? player->GetDistance(point.X, point.Y, point.Z) : 0.0f;
        entry.Master = FlightMasterAt(player, *node);

        // The flight data also holds points nobody can fly to from a flight master: a developers'
        // "Filming" point at Goldshire, the start and end of quest flights. A real one is part of
        // the taxi network, has flights leaving it and has a flight master standing at it.
        uint32 const maskField = (node->ID - 1) / 32;
        auto const flights = sTaxiPathSetBySource.find(node->ID);
        if (entry.Master.empty() || !node->ID || maskField >= TaxiMaskSize
            || !(sTaxiNodesMask[maskField] & (1u << ((node->ID - 1) % 32)))
            || flights == sTaxiPathSetBySource.end() || flights->second.empty())
            continue;

        // "Aerie Peak, The Hinterlands" -> "Aerie Peak": the zone is in the flight master's tooltip.
        std::string const town(std::string_view(node->name[LOCALE_enUS]).substr(0,
            std::string_view(node->name[LOCALE_enUS]).find(',')));
        entry.Row = Parts({ "[[" + entry.Master.substr(0, entry.Master.find(' ')) + "]]", Dim(town),
            Where(player, point),
            entry.Known ? std::string() : Warn("not discovered") });
        entry.Text = Acore::StringFormat("- {} - {}{} - {}", FlightPointName(player, *node), PlaceText(point),
            DistanceText(player, point), entry.Known ? "known" : "NOT discovered yet");
        known += entry.Known;
        nodes.push_back(std::move(entry));
    }

    if (nodes.empty())
        return zone ? Acore::StringFormat("{} has no flight point for the player's faction.",
                          zone->area_name[LOCALE_enUS])
                    : std::string("This continent has no flight point for the player's faction.");

    std::sort(nodes.begin(), nodes.end());
    std::string out = Acore::StringFormat("Flight points for the player's faction {}: {}, of which the character "
        "has discovered {}. Closest first. A point must be visited on foot once before the character can fly to "
        "it. For how to fly somewhere call this tool again with \"to\"; do not guess which points connect. Link a "
        "flight point through its flight master.\n",
        zone ? Acore::StringFormat("in {}", zone->area_name[LOCALE_enUS]) : std::string("on this continent"),
        nodes.size(), known);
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
        std::vector<std::string> lines;
        for (auto const& [listId, state] : reputation.GetStateList())
        {
            FactionEntry const* faction = sFactionStore.LookupEntry(state.ID);
            if (!faction || !(state.Flags & FACTION_FLAG_VISIBLE) || !faction->name[LOCALE_enUS])
                continue;

            lines.push_back(Acore::StringFormat("- {}: {}\n", faction->name[LOCALE_enUS],
                StandingText(player, faction)));
        }

        std::sort(lines.begin(), lines.end());
        std::string out = Acore::StringFormat("The character's reputations ({} factions met so far). Call again "
            "with a faction name for its rewards and how to gain standing:\n", lines.size());
        for (std::string const& line : lines)
            out += line;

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
    std::string out = Acore::StringFormat("{}: the character is {}{}.\n", faction->name[LOCALE_enUS],
        StandingText(player, faction), reputation.IsAtWar(faction) ? ", at war" : "");

    // Items that ask for a standing with this faction.
    std::vector<std::pair<uint32, std::string>> rewards;
    for (auto const& [itemId, proto] : *sObjectMgr->GetItemTemplateStore())
        if (proto.RequiredReputationFaction == faction->ID)
            rewards.emplace_back(proto.RequiredReputationRank, Acore::StringFormat("- {}: {}{}{}\n",
                RankName(proto.RequiredReputationRank), ItemBrief(proto),
                proto.RequiredReputationRank <= rank ? " - standing reached" : "",
                DisplayRow(Parts({ Acore::StringFormat("[[item:{}]]", itemId),
                    Dim(RankName(proto.RequiredReputationRank)),
                    proto.RequiredReputationRank <= rank ? std::string() : Warn("standing not reached") }))));

    std::sort(rewards.begin(), rewards.end());
    if (rewards.empty())
        out += "No item asks for a standing with this faction.\n";
    else
    {
        out += Acore::StringFormat("Items that need a standing with this faction ({}; use item_sources for who "
            "sells one):\n", rewards.size());
        for (std::size_t i = 0; i < std::min(rewards.size(), MaxReputationRewards); ++i)
            out += rewards[i].second;

        if (rewards.size() > MaxReputationRewards)
            out += Acore::StringFormat("- ({} more not listed)\n", rewards.size() - MaxReputationRewards);
    }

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
        killText += Acore::StringFormat("- {} - level {}, {:.0f} standing each, counts through {}{}\n",
            NpcRef(kill.Entry), creature ? LevelText(*creature) : std::string("?"), kill.Value, RankName(kill.Cap),
            location.empty() ? ", inside an instance" : ", " + location);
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
        if (open.size() < MaxReputationQuests && !player->GetQuestRewardStatus(questId)
            && player->GetQuestStatus(questId) == QUEST_STATUS_NONE && player->CanTakeQuest(quest, false))
            open.push_back(questId);
    }

    out += Acore::StringFormat("{} quests reward standing with this faction.", questCount);
    if (!open.empty())
        out += Acore::StringFormat(" Open to the character now ({}{}): {}", open.size(),
            open.size() == MaxReputationQuests ? " shown, there may be more" : "", QuestRefs(open));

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

            for (uint32 i = 0; i < MAX_LOCK_CASE; ++i)
                if (lock->Type[i] == LOCK_KEY_SKILL
                    && (lock->Index[i] == LOCKTYPE_HERBALISM || lock->Index[i] == LOCKTYPE_MINING))
                    out[entry] = { lock->Index[i] == LOCKTYPE_HERBALISM ? uint32(SKILL_HERBALISM)
                                                                        : uint32(SKILL_MINING), lock->Skill[i] };
        }

        return out;
    }();
    return nodes;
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

        if (item.Points)
            found.push_back(std::move(item));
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

            out += Acore::StringFormat("- object:{} {} - needs skill {}{}, {} spawn points, most in {}{}\n", item.Entry,
                object ? object->name : std::string("node"), item.Node.Level,
                player->HasSkill(skill) && value < item.Node.Level ? " (too high for the character)" : "",
                item.Points, where,
                DisplayRow(Parts({ Acore::StringFormat("[[object:{}]]", item.Entry),
                    Dim(Acore::StringFormat("skill {}", item.Node.Level)),
                    areas.empty() ? std::string() : Dim(areas[0].second),
                    areas.empty() ? std::string() : std::string(Trim(ZoneCoordinates(zone->ID,
                        item.Places.at(areas[0].second).X, item.Places.at(areas[0].second).Y))) })));
        }

        if (!any)
            out += "- none in this zone\n";
    }

    if (fishing)
    {
        int32 const base = sObjectMgr->GetFishingBaseSkillLevel(zone->ID);
        out += Acore::StringFormat("Fishing (the character {}): ", player->HasSkill(SKILL_FISHING)
            ? Acore::StringFormat("has skill {}", player->GetSkillValue(SKILL_FISHING))
            : std::string("does not have it"));
        // Beginner zones are stored with a level below zero: nothing gets away there.
        out += base > 0 ? Acore::StringFormat("the zone's fishing level is {}; well below it most catches are junk. "
                              "Parts of a zone can differ.\n", base)
             : base < 0 ? std::string("a beginner zone: any fishing skill works here.\n")
                        : std::string("no fishing level is set for this zone.\n");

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
                std::sort(rows.rbegin(), rows.rend());
                for (std::size_t i = 0; i < std::min(rows.size(), MaxFishListed); ++i)
                    out += Acore::StringFormat("- {} - {}\n", ItemRef(rows[i].second), rows[i].first > 0.0f
                        ? Acore::StringFormat("{:.0f}% {}", rows[i].first, what)
                        : std::string("an equal share of what the listed chances leave"));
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

    std::vector<Rare> rares;
    ItemScorer scorer(player);
    for (auto const& [entry, points] : CreatureSpawns())
    {
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
        if (!creature || (creature->rank != CREATURE_ELITE_RARE && creature->rank != CREATURE_ELITE_RAREELITE))
            continue;

        SpawnPoint const* first = nullptr;
        std::size_t count = 0;
        for (SpawnPoint const& point : points)
            if (IsInZone(*zone, point))
            {
                first = first ? first : &point;
                ++count;
            }

        if (!first)
            continue;

        // What it is worth killing for: its own uncommon-or-better drops, judged for this character.
        std::vector<std::pair<uint32, std::string>> drops;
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

                char const* const verdict = ShortVerdict(UpgradeNote(player, scorer, *proto));
                drops.emplace_back(proto->Quality, Acore::StringFormat("[[item:{}]] ({}{}{})", row.Item,
                    proto->Name1, *verdict ? ", " : "", verdict));
            }

        std::sort(drops.rbegin(), drops.rend());
        std::string dropText;
        for (std::size_t i = 0; i < std::min(drops.size(), MaxRareDrops); ++i)
            dropText += (dropText.empty() ? "; own drops: " : ", ") + drops[i].second;

        // The row names the one best drop: its link, and "upgrade" when it is one.
        std::string rowDrop;
        if (!drops.empty())
        {
            std::string const& drop = drops.front().second;
            rowDrop = drop.substr(0, drop.find("]]") + 2);
            if (drop.find(", upgrade)") != std::string::npos)
                rowDrop += "  " + Good("upgrade");
        }

        // Closest to the character's level first: only the top of the list is shown.
        uint32 const fit = creature->minlevel > player->GetLevel() ? creature->minlevel - player->GetLevel()
                                                                   : player->GetLevel() - creature->minlevel;
        rares.push_back({ fit, Acore::StringFormat("- {} - level {}, {}{}{}{}{}\n", NpcRef(entry),
            LevelText(*creature), PlaceText(*first), DistanceText(player, *first),
            count > 1 ? Acore::StringFormat(" ({} possible spawn points)", count) : std::string(),
            dropText.empty() ? std::string("; no uncommon or better drop of its own") : dropText,
            DisplayRow(Parts({ Acore::StringFormat("[[npc:{}]]", entry), Where(player, *first), rowDrop }))) });
    }

    if (rares.empty())
        return Acore::StringFormat("No rare creature has a spawn point in {}.", zone->area_name[LOCALE_enUS]);

    std::sort(rares.begin(), rares.end());
    std::string out = Acore::StringFormat("Rare creatures with a spawn point in {} ({}), closest to the "
        "character's level first. A rare "
        "is often not up: after a kill it takes hours to return. Each line already names its best own drops and "
        "whether they are an upgrade; there is no need to call loot_table for each. When you mention a drop, copy "
        "its [[item:ID]] marker; never shorten the item's name into plain words.\n",
        zone->area_name[LOCALE_enUS], rares.size());
    for (std::size_t i = 0; i < std::min(rares.size(), MaxRaresListed); ++i)
        out += rares[i].Text;

    if (rares.size() > MaxRaresListed)
        out += Acore::StringFormat("- ({} more not listed)\n", rares.size() - MaxRaresListed);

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
    for (uint32 const questId : candidates)
    {
        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!quest || seen.count(questId))
            continue;

        if (player->GetQuestRewardStatus(questId) || player->GetQuestStatus(questId) != QUEST_STATUS_NONE)
            return questId;

        if (!fallback && player->SatisfyQuestRace(quest, false) && player->SatisfyQuestClass(quest, false))
            fallback = questId;
    }

    return fallback;
}

// Where the character stands on one stage. `done` and `open` tell the caller how to count it.
std::string StageStatus(Player* player, Quest const& quest, bool& done, bool& open)
{
    uint32 const id = quest.GetQuestId();
    done = player->GetQuestRewardStatus(id);
    open = false;
    if (done)
        return "done";

    switch (player->GetQuestStatus(id))
    {
        case QUEST_STATUS_COMPLETE:   open = true; return "in the log, ready to hand in";
        case QUEST_STATUS_INCOMPLETE: open = true; return "in the log, in progress";
        case QUEST_STATUS_FAILED:     open = true; return "in the log, failed";
        default:                      break;
    }

    if (player->CanTakeQuest(&quest, false))
    {
        open = true;
        return "can be picked up now";
    }

    if (!player->SatisfyQuestRace(&quest, false) || !player->SatisfyQuestClass(&quest, false))
        return "not for this character's race or class";

    if (quest.GetMinLevel() > player->GetLevel())
        return Acore::StringFormat("not yet: needs level {}", quest.GetMinLevel());

    if (!player->SatisfyQuestPreviousQuest(&quest, false))
        return "not yet: an earlier stage comes first";

    return "not available yet (another requirement: a skill, reputation or another quest)";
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
                done ? Good("done") : status.find("ready to hand in") != std::string::npos ? Good("ready to hand in")
                : status.find("in the log") != std::string::npos ? Warn("in progress")
                : status == "can be picked up now" ? Good("available")
                : Warn(status.compare(0, 9, "not yet: ") == 0 ? status.substr(9) : std::string("not yet")) })));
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

    std::vector<Row> rows;
    for (auto const& [entry, points] : CreatureSpawns())
    {
        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
        if (!creature || creature->npcflag || creature->type == CREATURE_TYPE_CRITTER
            || creature->type == CREATURE_TYPE_TOTEM || creature->type == CREATURE_TYPE_NON_COMBAT_PET
            || creature->type == CREATURE_TYPE_GAS_CLOUD || IsPlaceholderNpc(creature->Name))
            continue;

        if ((maxLevel && creature->minlevel > maxLevel) || (minLevel && creature->maxlevel < minLevel))
            continue;

        // What can be fought: everything not on the player's own side.
        FactionTemplateEntry const* faction = sFactionTemplateStore.LookupEntry(creature->faction);
        if (faction && playerFaction && faction->IsFriendlyTo(*playerFaction))
            continue;

        bool const canTame = creature->IsTameable(player->CanTameExoticPets());
        std::string const pet = creature->IsTameable(true) ? PetText(*creature) : std::string();
        if (tameable && !creature->IsTameable(true))
            continue;

        if (!family.empty() && ToLower(pet).compare(0, family.size(), family) != 0)
            continue;

        std::map<std::string, uint32> areas;
        std::map<std::string, SpawnPoint> places; // one spawn point of each area, to point at
        std::size_t count = 0;
        std::string area;
        for (SpawnPoint const& point : points)
            if (IsInZone(*zone, point, &area))
            {
                std::string const name = area.empty() ? std::string(zone->area_name[LOCALE_enUS]) : area;
                ++count;
                ++areas[name];
                places.emplace(name, point);
            }

        if (!count)
            continue;

        auto const busiest = std::max_element(areas.begin(), areas.end(),
            [](auto const& a, auto const& b) { return a.second < b.second; });
        // With a level range asked for, lowest first; otherwise what fits the character best first.
        uint32 const fit = creature->minlevel > player->GetLevel() ? creature->minlevel - player->GetLevel()
                                                                   : player->GetLevel() - creature->minlevel;
        rows.push_back({ minLevel || maxLevel ? creature->minlevel : fit,
            Acore::StringFormat("- {} - level {}, {}{}, {} spawn points, most in {}\n",
            NpcRef(entry), LevelText(*creature), CreatureTypeName(creature->type),
            pet.empty() ? std::string()
                        : Acore::StringFormat(" (tameable{}: {})", canTame ? "" : " only with exotic pets", pet),
            count, busiest->first + ZoneCoordinates(zone->ID, places[busiest->first].X, places[busiest->first].Y))
            // A question about pets needs the creature and where it is: the level and, when a family
            // was asked for, the family are left out. The place is one link that shows its name.
            + DisplayRow(Parts({ Acore::StringFormat("[[npc:{}]]", entry),
                  tameable || !family.empty() ? std::string() : Dim("level " + LevelText(*creature)),
                  LabelledPlace(zone->ID, places[busiest->first].X, places[busiest->first].Y, busiest->first),
                  pet.empty() || !family.empty() ? std::string() : Dim(pet.substr(0, pet.find(','))) })) });
    }

    std::string const range = minLevel || maxLevel
        ? Acore::StringFormat(" of level {} to {}", minLevel ? std::to_string(minLevel) : std::string("1"),
              maxLevel ? std::to_string(maxLevel) : std::string("any"))
        : std::string();
    if (rows.empty())
        return Acore::StringFormat("No {}creature{} that the character can fight has a spawn point in {}{}. Every "
            "spawn in the zone was checked.", tameable ? "tameable " : "", range, zone->area_name[LOCALE_enUS],
            family.empty() ? std::string() : " for pet family \"" + family + "\"");

    std::sort(rows.begin(), rows.end());
    std::string out = Acore::StringFormat("Creatures{} in {} that the character can fight ({} kinds, {} first; "
        "the character is level {}). Use loot_table for what one drops.\n", range,
        zone->area_name[LOCALE_enUS], rows.size(),
        minLevel || maxLevel ? "lowest level" : "closest to the character's level", player->GetLevel());
    for (std::size_t i = 0; i < std::min(rows.size(), MaxZoneCreatures); ++i)
        out += rows[i].Text;

    if (rows.size() > MaxZoneCreatures)
        out += Acore::StringFormat("- ({} more; narrow with min_level and max_level)\n",
            rows.size() - MaxZoneCreatures);

    return out;
}

// The level range of every zone that has one, from the levels the game gives its areas. Built once.
struct ZoneLevels
{
    uint32 Min = 0;
    uint32 Max = 0;
};

std::map<uint32, ZoneLevels> const& AllZoneLevels()
{
    static std::map<uint32, ZoneLevels> const levels = []
    {
        std::map<uint32, ZoneLevels> out;
        for (uint32 i = 0; i < sAreaTableStore.GetNumRows(); ++i)
        {
            AreaTableEntry const* area = sAreaTableStore.LookupEntry(i);
            if (!area || area->area_level <= 0 || !IsOpenWorldMap(area->mapid))
                continue;

            ZoneLevels& zone = out[area->zone ? area->zone : area->ID];
            uint32 const level = static_cast<uint32>(area->area_level);
            zone.Min = zone.Min ? std::min(zone.Min, level) : level;
            zone.Max = std::max(zone.Max, level);
        }

        return out;
    }();
    return levels;
}

char const* TerritoryName(AreaTableEntry const& zone)
{
    return zone.team == AREATEAM_ALLY ? "Alliance territory" : zone.team == AREATEAM_HORDE ? "Horde territory"
                                                                                           : "contested";
}

std::string ZoneInfo(Player* player, nlohmann::json const& arguments)
{
    std::map<uint32, ZoneLevels> const& levels = AllZoneLevels();
    uint32 const wantedLevel = UIntArgument(arguments, "level", 0);
    bool const alliance = player->GetTeamId() == TEAM_ALLIANCE;
    auto const fits = [&](uint32 level)
    {
        // Zones whose levels are around `level` and that are not the other side's home ground.
        std::vector<std::pair<uint32, std::string>> found;
        for (auto const& [zoneId, range] : levels)
        {
            AreaTableEntry const* zone = sAreaTableStore.LookupEntry(zoneId);
            if (!zone || zone->zone || !zone->area_name[LOCALE_enUS] || range.Min > level || range.Max + 1 < level
                || zone->team == (alliance ? AREATEAM_HORDE : AREATEAM_ALLY))
                continue;

            MapEntry const* map = sMapStore.LookupEntry(zone->mapid);
            found.emplace_back(range.Min, Acore::StringFormat("- {} - levels {} to {}, {}, {}\n",
                zone->area_name[LOCALE_enUS], range.Min, range.Max, TerritoryName(*zone),
                map && map->name[LOCALE_enUS] ? map->name[LOCALE_enUS] : "unknown continent"));
        }

        std::sort(found.begin(), found.end());
        std::string out;
        for (auto const& [low, line] : found)
            out += line;

        return out;
    };

    if (StringArgument(arguments, "zone").empty() && wantedLevel)
    {
        std::string const list = fits(wantedLevel);
        return list.empty() ? Acore::StringFormat("No zone has areas of level {}.", wantedLevel)
                            : Acore::StringFormat("Zones with areas around level {} (levels are the ones the game "
                                  "gives the zone's areas; use find_quests with a zone for what to do there):\n{}",
                                  wantedLevel, list);
    }

    std::string problem;
    AreaTableEntry const* zone = ZoneArgument(player, arguments, problem);
    if (!zone)
        return problem;

    auto const range = levels.find(zone->ID);
    std::string out = Acore::StringFormat("{}: {}, {}.\n", zone->area_name[LOCALE_enUS],
        range == levels.end() ? std::string("no level range (a city or a special area)")
                              : Acore::StringFormat("levels {} to {}", range->second.Min, range->second.Max),
        TerritoryName(*zone));

    std::string flights;
    uint32 const side = alliance ? 1 : 0;
    for (uint32 i = 0; i < sTaxiNodesStore.GetNumRows(); ++i)
    {
        TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(i);
        if (node && node->MountCreatureID[side] && node->name[LOCALE_enUS]
            && IsInZone(*zone, { node->map_id, node->x, node->y, node->z }))
            flights += Acore::StringFormat("{}{} ({})", flights.empty() ? "" : "; ", node->name[LOCALE_enUS],
                player->m_taxi.IsTaximaskNodeKnown(node->ID) ? "known" : "not discovered");
    }

    out += "Flight points for the player's faction: " + (flights.empty() ? std::string("none") : flights) + "\n";
    if (int32 const fishing = sObjectMgr->GetFishingBaseSkillLevel(zone->ID); fishing > 0)
        out += Acore::StringFormat("Fishing level: {}\n", fishing);

    uint32 const level = wantedLevel ? wantedLevel : player->GetLevel();
    std::string const others = fits(level);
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

std::string LookupSpell(Player* player, std::string_view query)
{
    std::unordered_map<uint32, SpellOrigin> const& origins = SpellOrigins();
    auto const describe = [&](uint32 spellId, SpellOrigin const& origin)
    {
        return Acore::StringFormat("- {} - {} {}{}\n", SpellRef(spellId), ClassNameOf(origin.Class),
            origin.Talent ? Acore::StringFormat("talent (its row opens at level {}); not taught by a trainer",
                                origin.Level)
                          : Acore::StringFormat("trainer spell, level {}, {}", origin.Level, Money(origin.Cost)),
            player && player->HasSpell(spellId) ? ", the character knows it" : "");
    };

    uint32 id = 0;
    if (ParseIdQuery(query, id))
    {
        auto const found = origins.find(id);
        if (found != origins.end())
            return describe(id, found->second);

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
        return Miss(Acore::StringFormat("No class spell or talent is called \"{}\". Every spell that class trainers "
            "teach and every talent was searched; spells from items, professions and racials are not covered.",
            query));

    std::size_t total = 0;
    KeepBest(matches, total);
    std::string out = total > matches.size()
        ? Acore::StringFormat("{} spells match; the {} closest. ", total, matches.size()) : std::string();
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

std::string ProfessionInfo(Player* player, nlohmann::json const& arguments)
{
    std::string const wanted = ToLower(Trim(StringArgument(arguments, "profession")));
    std::string const show = Normalize(StringArgument(arguments, "show"));

    // The character's professions, and the one asked for.
    std::string overview;
    SkillLineEntry const* chosen = nullptr;
    for (auto const& [skillId, status] : player->GetSkillStatusMap())
    {
        SkillLineEntry const* skill = status.uState == SKILL_DELETED ? nullptr : sSkillLineStore.LookupEntry(skillId);
        if (!skill || !skill->name[LOCALE_enUS] || (skill->categoryId != SKILL_CATEGORY_PROFESSION
                                                    && skill->categoryId != SKILL_CATEGORY_SECONDARY))
            continue;

        overview += Acore::StringFormat("- {} {}/{}\n", skill->name[LOCALE_enUS], player->GetPureSkillValue(skillId),
            player->GetMaxSkillValue(skillId));
        if (!wanted.empty() && ToLower(skill->name[LOCALE_enUS]).find(wanted) != std::string::npos)
            chosen = skill;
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
        for (SpellEffectInfo const& effect : info->Effects)
            if (effect.Effect == SPELL_EFFECT_CREATE_ITEM && effect.ItemType)
                product = ItemRef(effect.ItemType);

        if (!player->HasSpell(ability->Spell))
        {
            if (ability->MinSkillLineRank <= value + 25)
                unknown.emplace_back(ability->MinSkillLineRank, Acore::StringFormat(
                    "- {} - not learned; needs skill {}\n", product, ability->MinSkillLineRank));

            continue;
        }

        // Colours as in the profession window.
        uint32 const yellowAt = ability->TrivialSkillLineRankLow;
        uint32 const greyAt = ability->TrivialSkillLineRankHigh;
        int const order = value >= greyAt ? 3 : value >= (yellowAt + greyAt) / 2 ? 2 : value >= yellowAt ? 1 : 0;
        if ((show == "craftable" && !craftable) || (show == "skillups" && order == 3))
            continue;

        static char const* const colours[] = { "orange, always a skill point", "yellow, usually a skill point",
                                               "green, rarely a skill point", "grey, no skill point" };
        known.push_back({ order, Acore::StringFormat("- {} ({}) - can make {} now - needs {}\n", product,
            colours[order], craftable, reagents) });
    }

    std::stable_sort(known.begin(), known.end(),
        [](Recipe const& left, Recipe const& right) { return left.Order < right.Order; });
    std::sort(unknown.begin(), unknown.end());

    std::string out = Acore::StringFormat("{} {}/{}. {} known recipes{}, best for skill points first; \"has\" counts "
        "bags only, not the bank.\n", chosen->name[LOCALE_enUS], value, player->GetMaxSkillValue(chosen->id),
        known.size(), show == "craftable" ? " that can be made now" : show == "skillups" ? " that can still give "
        "skill points" : "");
    for (std::size_t i = 0; i < std::min(known.size(), MaxRecipesListed); ++i)
        out += known[i].Line;

    if (known.size() > MaxRecipesListed)
        out += Acore::StringFormat("- ({} more not listed; use show to narrow)\n", known.size() - MaxRecipesListed);

    if (!unknown.empty())
    {
        out += "Recipes not learned that are within reach (from a trainer, see npc_offers, or from a recipe item, "
               "see item_sources):\n";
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
        out += Acore::StringFormat("- {} ({}, level {}{}): {} free bag slots, {}, {}\n", member->GetName(),
            IsBot(member) ? "bot" : "player", member->GetLevel(), member->IsAlive() ? "" : ", dead",
            member->GetFreeInventorySpace(), wear, Money(member->GetMoney()));

        GroupMember described;
        if (DescribeCharacter(member->GetName(), described) && described.Bot)
            out += Acore::StringFormat("  talents: {} ({}); bot mode: {}\n  combat strategies: {}\n  out-of-combat "
                                       "strategies: {}\n", described.Spec.empty() ? "none spent" : described.Spec,
                described.TalentRole.empty() ? "role unknown" : described.TalentRole, described.BotRole,
                described.CombatModes, described.NonCombatModes);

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

        out += "  does not have these quests of the player's: "
            + (missing.empty() ? std::string("none") : QuestRefs(missing)) + "\n";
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

std::string QuestTurnIn(uint32_t questId)
{
    return QuestTaker(questId);
}

std::string const& ToolDefinitionsJson()
{
    static std::string const definitions = R"JSON([
{"type":"function","function":{"name":"list_inventory","description":"Items in the player's bags and/or bank, with counts. Equipped gear is already in the character state.","parameters":{"type":"object","properties":{"location":{"type":"string","enum":["bags","bank","all"],"description":"Which storage to list."},"filter":{"type":"string","description":"Optional: only items whose name contains this text."}},"required":["location"]}}},
{"type":"function","function":{"name":"lookup_item","description":"One item by name or id: what it is, where a usable item has to be used and what it does, and for gear whether it is an upgrade over what the character wears, scored by the server. Use it for 'what does X do', 'where do I use X', 'is X better than what I wear'; never judge stats yourself.","parameters":{"type":"object","properties":{"query":{"type":"string","description":"Item name, part of a name, or numeric item id. For several items at once separate them with a semicolon, at most 6."}},"required":["query"]}}},
{"type":"function","function":{"name":"find_items","description":"List items of a kind, best first, for questions such as 'which cloth chest pieces can I wear' or 'what wands have spell power'. Filters combine; give at least one of category, slot or type. Use lookup_item instead when you already know the item's name.","parameters":{"type":"object","properties":{"category":{"type":"string","enum":["weapon","armor","consumable","container","gem","reagent","projectile","trade_goods","recipe","quiver","quest_item","key","glyph","miscellaneous"],"description":"Broad item category."},"slot":{"type":"string","enum":["head","neck","shoulder","back","chest","shirt","tabard","wrist","hands","waist","legs","feet","finger","trinket","one_hand","main_hand","off_hand","two_hand","held_in_off_hand","ranged","thrown","relic","ammo","bag","quiver"],"description":"Equipment slot. Shields are slot off_hand with type shield. one_hand, main_hand and off_hand weapons are separate values."},"type":{"type":"string","enum":["cloth","leather","mail","plate","shield","libram","idol","totem","sigil","axe","mace","sword","dagger","fist_weapon","polearm","staff","bow","gun","crossbow","wand","thrown","fishing_pole"],"description":"Armor material or weapon type."},"stat":{"type":"string","enum":["strength","agility","stamina","intellect","spirit","spell_power","attack_power","ranged_attack_power","hit_rating","critical_strike_rating","haste_rating","expertise_rating","armor_penetration_rating","spell_penetration","defense_rating","dodge_rating","parry_rating","block_rating","block_value","resilience_rating","mana_per_5_sec","health_per_5_sec"],"description":"Only items that give this stat."},"name":{"type":"string","description":"Only items whose name contains all of these words."},"min_quality":{"type":"string","enum":["poor","common","uncommon","rare","epic","legendary","heirloom"],"description":"Lowest quality to include."},"min_level":{"type":"integer","description":"Lowest level requirement to include."},"max_level":{"type":"integer","description":"Highest level requirement to include. Defaults to the player's level when usable_by_player is true."},"usable_by_player":{"type":"boolean","description":"Only items this character's class, race and proficiencies allow."}},"required":[]}}},
{"type":"function","function":{"name":"item_sources","description":"Where an item comes from: vendors, quest rewards, drops, containers, gathering and crafting. Use it for any 'where do I get' or 'how do I obtain' question.","parameters":{"type":"object","properties":{"query":{"type":"string","description":"Numeric item id (preferred, as in item:123) or the item's name. For several items at once separate them with a semicolon, at most 6: \"item:2756; item:2757\"."}},"required":["query"]}}},
{"type":"function","function":{"name":"find_nearby","description":"NPCs closest to where the player stands right now. Use it for every 'nearest', 'nearby' or 'around here' question (vendor, repair, trainer, innkeeper, flight master, bank); never answer those from an earlier message or from memory.","parameters":{"type":"object","properties":{"role":{"type":"string","enum":["vendor","repairs","class trainer","profession trainer","flight master","innkeeper","banker","auctioneer","stable master","battlemaster","quest giver"],"description":"Service the NPC must offer."},"name":{"type":"string","description":"Optional words that must appear in the NPC's name or title, e.g. 'mining', 'reagent', 'rogue'. With role 'class trainer' and no name, only trainers for the player's own class are listed; give a class here only when the player asked about another class. For a profession trainer give the profession, e.g. 'tailoring'."}},"required":[]}}},
{"type":"function","function":{"name":"find_quests","description":"Quests the player can pick up right now: every requirement is checked by the server, and quests done or in the log are left out. Without zone: the nearest quest givers on the player's continent; with zone: that zone. Use it for 'what quests are there', 'what should I do next', 'where can I quest'.","parameters":{"type":"object","properties":{"zone":{"type":"string","description":"English zone name (or area id) to search instead of the player's surroundings."},"include_low_level":{"type":"boolean","description":"Also list quests so far below the player's level that they give no experience."},"sort":{"type":"string","enum":["nearest","lowest_level","highest_level"],"description":"Only the first entries are shown, so choose the order the question needs: nearest (default), or by quest level for questions about the lowest or highest quests."},"min_level":{"type":"integer","description":"Only quests of this quest level or higher."},"max_level":{"type":"integer","description":"Only quests of this quest level or lower."}},"required":[]}}},
{"type":"function","function":{"name":"loot_table","description":"What a creature drops, or what every boss of a dungeon or raid drops, with drop chances and whether gear is an upgrade for this character. Use it for 'what does X drop' and 'what is worth getting in dungeon Y'. Give npc or dungeon, not both.","parameters":{"type":"object","properties":{"npc":{"type":"string","description":"Creature id (as in npc:123) or name."},"dungeon":{"type":"string","description":"Dungeon id from lookup_dungeon (as in dungeon:123) or its name: lists the loot of each boss."},"min_quality":{"type":"string","enum":["poor","common","uncommon","rare","epic","legendary"],"description":"Lowest item quality to list. Default uncommon."},"usable_by_player":{"type":"boolean","description":"Leave out armor and weapons this character can never use."}},"required":[]}}},
{"type":"function","function":{"name":"npc_offers","description":"What a specific vendor sells, with prices, and what a specific trainer can teach this character now and later, with costs. Find the NPC first with find_nearby or lookup_npc.","parameters":{"type":"object","properties":{"npc":{"type":"string","description":"NPC id (as in npc:123) or name."},"from_level":{"type":"integer","description":"Trainers only: list what is taught from this character level on, instead of what this character can learn now. Use it when the player asks about a level or a level range."},"to_level":{"type":"integer","description":"Trainers only: upper end of that level range."}},"required":["npc"]}}},
{"type":"function","function":{"name":"profession_info","description":"The character's professions. Without a name: the list with skill levels. With a name: the known recipes, what can be made from the bags, and recipes within reach.","parameters":{"type":"object","properties":{"profession":{"type":"string","description":"Profession name, for example Tailoring or First Aid."},"show":{"type":"string","enum":["all","craftable","skillups"],"description":"craftable: only what can be made now. skillups: only recipes that can still give skill points."}},"required":[]}}},
{"type":"function","function":{"name":"party_status","description":"Read-only status of the other group members, bots included: bag space, durability, money, how their quest logs differ from the player's, and for a bot its talents, mode and strategies.","parameters":{"type":"object","properties":{"member":{"type":"string","description":"Only this member, by name."},"detail":{"type":"string","enum":["summary","gear","bags"],"description":"gear: also list what each member wears. bags: also list what each member carries."}},"required":[]}}},
{"type":"function","function":{"name":"lookup_dungeon","description":"Dungeons and raids from this server's data: level range, enemy levels, entrance, and for a named one its bosses and entry requirements. Use it for 'what do I need to enter X' and 'which dungeons fit my level', and with group_check for 'can my group do X'. Give a name, a level, or both; with neither it lists every dungeon and raid.","parameters":{"type":"object","properties":{"name":{"type":"string","description":"Dungeon or raid name, or part of it."},"level":{"type":"integer","description":"Only instances the Dungeon Finder allows at this character level."},"group_check":{"type":"boolean","description":"Set true when the question is whether the player's group, party or bots can do the instance: adds a line per member and a verdict. Leave it out for questions about the instance itself (requirements, bosses, levels)."}},"required":[]}}},
{"type":"function","function":{"name":"class_spells","description":"What the character's class trainers teach. Without arguments: what can be learned now, with costs, and what comes in the next few levels. With a level or range: everything taught at those levels. Use it for 'what should I train', 'what do I get at level 40'. Talents and profession recipes are not included.","parameters":{"type":"object","properties":{"class":{"type":"string","description":"Another class to list, for example mage; leave out for the character's own class. Needs a level or level range."},"from_level":{"type":"integer","description":"First character level of the range. Give only this for a single level."},"to_level":{"type":"integer","description":"Last character level of the range."}},"required":[]}}},
{"type":"function","function":{"name":"flight_paths","description":"Flight points of the player's faction, closest first, each marked as known or not discovered yet, and the boats and zeppelins of the zone. Without zone: the continent the player is on. Use it for 'which flight paths am I missing', 'where is the flight point in X', 'can I fly to X', 'is there a boat to X'.","parameters":{"type":"object","properties":{"zone":{"type":"string","description":"English zone name: only flight points in that zone."},"to":{"type":"string","description":"A town or flight point to travel to, for example Ironforge or Booty Bay: returns the flights to take from the discovered point nearest to the player, with the price, and every boat or zeppelin that stops there. Use it for 'how do I get to X', 'fastest route to X' and 'is there a boat from A to B' (give B)."}},"required":[]}}},
{"type":"function","function":{"name":"reputation","description":"The character's reputation. Without a faction: every standing. With a faction: how to gain standing and what each standing unlocks. Use it for 'how do I gain rep with X', 'what do I get at revered'.","parameters":{"type":"object","properties":{"faction":{"type":"string","description":"Faction name or part of it, for example Timbermaw Hold."}},"required":[]}}},
{"type":"function","function":{"name":"gathering_spots","description":"Herb and ore nodes and the fishing level of a zone, compared with the character's skills. Without zone: where the player is. Use it for 'where can I mine tin', 'what herbs grow here', 'can I fish here'. For one kind of node across the world use lookup_object with its name.","parameters":{"type":"object","properties":{"zone":{"type":"string","description":"English zone name."},"kind":{"type":"string","enum":["herbs","ore","fishing"],"description":"Only this kind; leave out for all three."}},"required":[]}}},
{"type":"function","function":{"name":"zone_creatures","description":"The creatures of a zone that the character can fight, by level, and where most are; with rare true, the zone's rare and rare elite creatures instead. Without zone: where the player is. Use it for 'what can I grind here', 'where can I tame a cat', 'are there rares near me'.","parameters":{"type":"object","properties":{"zone":{"type":"string","description":"English zone name."},"min_level":{"type":"integer","description":"Lowest creature level wanted."},"max_level":{"type":"integer","description":"Highest creature level wanted."},"tameable":{"type":"boolean","description":"Only creatures a hunter can tame."},"family":{"type":"string","description":"Only this pet family, for example cat, wolf or bear."},"rare":{"type":"boolean","description":"List the zone's rare and rare elite creatures instead; the other filters are then ignored."}},"required":[]}}},
{"type":"function","function":{"name":"zone_info","description":"A zone at a glance: level range, whose territory, flight points, and the zones that fit the character's level. With only a level: the zones for that level. Use it for 'what level is X', 'where should I go next'.","parameters":{"type":"object","properties":{"zone":{"type":"string","description":"English zone name; leave out for the zone the player is in."},"level":{"type":"integer","description":"List zones for this level instead of the character's own."}},"required":[]}}},
{"type":"function","function":{"name":"lookup_spell","description":"A class spell or talent by name or id: the level and cost of each rank, or that it is a talent, and whether the character knows it. Use it for 'when do I get X', 'is X a talent'. For everything a class learns at a level use class_spells.","parameters":{"type":"object","properties":{"query":{"type":"string","description":"Spell name, part of it, or numeric spell id."}},"required":["query"]}}},
{"type":"function","function":{"name":"read_guide","description":"Open one of the server's guides (listed in the system prompt) and return its full text. Read the matching guide before answering any question on its subject.","parameters":{"type":"object","properties":{"name":{"type":"string","description":"Guide name exactly as listed, for example playerbots."}},"required":["name"]}}},
{"type":"function","function":{"name":"lookup_quest","description":"One or more quests by title or id: objectives and where to do them, who gives it and who takes it, rewards, and the player's progress. Use it for 'where do I find X for this quest', 'how do I do this quest', 'where do I hand it in'; do not describe a quest from its title.","parameters":{"type":"object","properties":{"query":{"type":"string","description":"Quest title, part of a title, or numeric quest id. For several quests at once separate them with a semicolon, at most 6: \"quest:208; quest:1446\"."}},"required":["query"]}}},
{"type":"function","function":{"name":"quest_chain","description":"The whole chain a quest belongs to, in order, with the character's status on every stage and the next step. Use it for 'what comes after this quest', 'how many steps are left', 'why can I not get quest X'. The order of a chain comes from here, not from lookup_quest.","parameters":{"type":"object","properties":{"query":{"type":"string","description":"Quest id (as in quest:123) or the title of any stage."}},"required":["query"]}}},
{"type":"function","function":{"name":"lookup_object","description":"A game object by name or id (altar, shrine, chest, book, forge, plant): where it is. Use it when the player cannot find such a place; do not guess its location. Names can be spelled oddly in the data, so search with one distinctive word.","parameters":{"type":"object","properties":{"query":{"type":"string","description":"Object name, part of a name, or numeric id."}},"required":["query"]}}},
{"type":"function","function":{"name":"lookup_npc","description":"Look up an NPC or creature by name (or part of it) or by id. Returns level, role (vendor, trainer, quest giver...) and the zone where it is found.","parameters":{"type":"object","properties":{"query":{"type":"string","description":"NPC name, part of a name, or numeric NPC id."}},"required":["query"]}}}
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
           "ids, stats, locations and quest details. If a search finds nothing, change the query once or twice, "
           "then answer with what you have and say what you could not find. "
           "The character state that comes with each question is current, and your earlier answers in this "
           "conversation may be out of date: for any question about how things are now, including \"and now?\", "
           "run the lookup again. "
           "Whether an item is better for the player is decided by the scores and verdicts the tools give, not "
           "by your own reading of the stats; say \"upgrade\" only when the tool does. "
           "Never state from memory where an item comes from, who gives or takes a quest, or where something "
           "is: report what the lookup returns. "
           "Places in tool results are followed by a marker such as [[loc:47:37.2:71.5]]. When you say where "
           "something is, copy that marker exactly after the place name; never write one of your own. "
           "Refer to a thing whose id you know as [[item:ID]], [[quest:ID]], [[npc:ID]], [[object:ID]], "
           "[[spell:ID]] or [[dungeon:ID]] in place of its name, and to a group member as [[member:Name]]. "
           "Never invent an id. "
           "When a question can mean several things and neither the character state nor one lookup settles it, "
           "ask the player one short question instead of guessing. "
           "The tools cannot do these, so say so in one sentence instead of improvising: plan a route other than by "
           "flight points, boats and zeppelins (flight_paths with \"to\" gives those), give travel times, "
           "simulate damage or healing, judge talent builds beyond what a guide says, tell what other players or "
           "the auction house have, or say whether a rare creature is alive right now. "
           "Mention group members only when the question is about the group or a member. "
           "A list from a lookup already carries what an answer needs for each entry: do not look every entry up "
           "one by one. lookup_quest, lookup_item and item_sources take several things in one call, separated by "
           "semicolons; use that instead of one call each. A question gets at most eight lookups in total; plan "
           "for two or three.";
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
    constexpr std::string_view reminderMark = "---reminder---";
    std::string_view rest = text;
    style.Rows = Trim(rest).substr(0, rowsMark.size()) == rowsMark;
    if (style.Rows)
        rest = Trim(rest).substr(rowsMark.size());

    std::size_t const split = rest.find(reminderMark);
    style.Name = name;
    style.Rules = std::string(Trim(rest.substr(0, split)));
    style.Reminder = split == std::string_view::npos ? std::string()
                                                     : std::string(Trim(rest.substr(split + reminderMark.size())));
    return style;
}

std::string RunTool(Player* player, std::string const& name, std::string const& argumentsJson);

std::string ExecuteTool(Player* player, std::string const& name, std::string const& argumentsJson, bool* usable,
    RowBook* rows)
{
    LastLookupMissed = false;
    ActiveRows = rows;
    std::size_t const rowsBefore = rows ? rows->Size() : 0;
    std::string result = RunTool(player, name, argumentsJson);
    ActiveRows = nullptr;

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
    return rows && std::find(ranked.begin(), ranked.end(), name) != ranked.end()
        ? KeepTopRows(result, MaxRowsPerLookup, *rows) : result;
}

std::string RunTool(Player* player, std::string const& name, std::string const& argumentsJson)
{
    nlohmann::json const arguments = nlohmann::json::parse(argumentsJson, nullptr, false);
    if (!arguments.is_object())
        return Miss("The arguments were not a valid JSON object.");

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
        return NpcOffers(player, Trim(StringArgument(arguments, "npc")), UIntArgument(arguments, "from_level", 0),
            UIntArgument(arguments, "to_level", 0));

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

    if (name == "read_guide")
        return ReadGuide(StringArgument(arguments, "name"));

    if (name == "list_inventory")
        return ListInventory(player, StringArgument(arguments, "location"), StringArgument(arguments, "filter"));

    std::string const queryText = StringArgument(arguments, "query");
    if (Trim(queryText).empty())
        return Miss("The query argument is missing.");

    auto const one = [&](std::string_view query)
    {
        if (name == "lookup_item")
            return LookupItem(player, query);

        if (name == "item_sources")
            return ItemSources(player, query);

        if (name == "lookup_quest")
            return LookupQuest(player, query);

        if (name == "quest_chain")
            return QuestChain(player, query);

        if (name == "lookup_spell")
            return LookupSpell(player, query);

        if (name == "lookup_npc")
            return LookupNpc(query);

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
            label.empty() ? std::string() : "^" + label);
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

        out += marker;
        i = close + 2;

        // The model often writes the name again after the link: "[[spell:17]] - Power Word: Shield -
        // absorbs". Whatever the kind of link, a name that only repeats it is dropped.
        if (std::string const name = LinkName(body); name.size() >= MinRepeatedNameBytes)
        {
            std::size_t next = linked.find_first_not_of(' ', i);
            bool const bracketed = next != std::string::npos && linked[next] == '(';
            if (next != std::string::npos && (bracketed || linked[next] == '-' || linked[next] == ':'))
                next = linked.find_first_not_of(' ', next + 1);

            if (next != std::string::npos && linked.size() - next >= name.size()
                && ToLower(std::string_view(linked).substr(next, name.size())) == ToLower(name)
                && (next + name.size() == linked.size() || !IsWordChar(linked[next + name.size()])))
            {
                i = next + name.size();
                if (bracketed && i < linked.size() && linked[i] == ')')
                    ++i;
            }
        }

        for (;;)
        {
            std::size_t next = linked.find_first_not_of(' ', i);
            bool const bracketed = next != std::string::npos && linked[next] == '(';
            if (next != std::string::npos && (bracketed || linked[next] == '-' || linked[next] == ':'))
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
    Zone2MapCoordinates(x, y, zoneEntry->ID);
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
