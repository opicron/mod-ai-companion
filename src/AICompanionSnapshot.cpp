/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "AICompanionSnapshot.h"

#include "DBCStores.h"
#include "Group.h"
#include "Item.h"
#include "ItemTemplate.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "QuestDef.h"
#include "SharedDefines.h"
#include "StringFormat.h"
#include "WorldSession.h"

namespace AICompanion
{
namespace
{
// Longest snapshot handed to the model; a full quest log plus gear stays well below this.
constexpr std::size_t MaxSnapshotBytes = 9000;

char const* ClassName(uint8 cls)
{
    switch (cls)
    {
        case CLASS_WARRIOR:      return "Warrior";
        case CLASS_PALADIN:      return "Paladin";
        case CLASS_HUNTER:       return "Hunter";
        case CLASS_ROGUE:        return "Rogue";
        case CLASS_PRIEST:       return "Priest";
        case CLASS_DEATH_KNIGHT: return "Death Knight";
        case CLASS_SHAMAN:       return "Shaman";
        case CLASS_MAGE:         return "Mage";
        case CLASS_WARLOCK:      return "Warlock";
        case CLASS_DRUID:        return "Druid";
        default:                 return "Unknown class";
    }
}

char const* RaceName(uint8 race)
{
    switch (race)
    {
        case RACE_HUMAN:         return "Human";
        case RACE_ORC:           return "Orc";
        case RACE_DWARF:         return "Dwarf";
        case RACE_NIGHTELF:      return "Night Elf";
        case RACE_UNDEAD_PLAYER: return "Undead";
        case RACE_TAUREN:        return "Tauren";
        case RACE_GNOME:         return "Gnome";
        case RACE_TROLL:         return "Troll";
        case RACE_BLOODELF:      return "Blood Elf";
        case RACE_DRAENEI:       return "Draenei";
        default:                 return "Unknown race";
    }
}

// Talent tab names are not loaded from DBC by the core, so they are listed
// here in tab-page order.
char const* TalentTreeName(uint8 cls, uint8 tab)
{
    static char const* const names[MAX_CLASSES][3] =
    {
        { "", "", "" },
        { "Arms", "Fury", "Protection" },
        { "Holy", "Protection", "Retribution" },
        { "Beast Mastery", "Marksmanship", "Survival" },
        { "Assassination", "Combat", "Subtlety" },
        { "Discipline", "Holy", "Shadow" },
        { "Blood", "Frost", "Unholy" },
        { "Elemental", "Enhancement", "Restoration" },
        { "Arcane", "Fire", "Frost" },
        { "Affliction", "Demonology", "Destruction" },
        { "", "", "" },
        { "Balance", "Feral Combat", "Restoration" }
    };

    if (cls >= MAX_CLASSES || tab >= 3)
        return "";

    return names[cls][tab];
}

char const* SlotName(uint8 slot)
{
    static char const* const names[EQUIPMENT_SLOT_END] =
    {
        "Head", "Neck", "Shoulders", "Shirt", "Chest", "Waist", "Legs", "Feet", "Wrists", "Hands",
        "Ring 1", "Ring 2", "Trinket 1", "Trinket 2", "Back", "Main hand", "Off hand", "Ranged", "Tabard"
    };

    return slot < EQUIPMENT_SLOT_END ? names[slot] : "Slot";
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
        default:                     return "other";
    }
}

std::string AreaName(uint32 areaId, LocaleConstant locale)
{
    AreaTableEntry const* area = sAreaTableStore.LookupEntry(areaId);
    if (!area)
        return {};

    char const* name = area->area_name[locale];
    if (!name || !*name)
        name = area->area_name[LOCALE_enUS];

    return name ? name : "";
}

// What a character with most points in `tree` usually does in a group.
char const* RoleName(uint8 cls, uint8 tree)
{
    switch (cls)
    {
        case CLASS_WARRIOR:      return tree == 2 ? "tank" : "melee damage";
        case CLASS_PALADIN:      return tree == 0 ? "healer" : tree == 1 ? "tank" : "melee damage";
        case CLASS_PRIEST:       return tree == 2 ? "ranged damage" : "healer";
        case CLASS_SHAMAN:       return tree == 2 ? "healer" : tree == 1 ? "melee damage" : "ranged damage";
        case CLASS_DRUID:        return tree == 2 ? "healer" : tree == 1 ? "tank or melee damage" : "ranged damage";
        case CLASS_DEATH_KNIGHT: return "tank or melee damage";
        case CLASS_ROGUE:        return "melee damage";
        default:                 return "ranged damage";
    }
}

// One line per group member the server can see; the group is what "can we do this dungeon" is about.
std::string DescribeGroup(Player* player, LocaleConstant locale)
{
    Group* group = player->GetGroup();
    if (!group)
        return "Group: none, the player is alone\n";

    std::string out = Acore::StringFormat("{} ({} members):\n", group->isRaidGroup() ? "Raid" : "Party",
        group->GetMembersCount());
    uint32 listed = 0;
    for (GroupReference* reference = group->GetFirstMember(); reference; reference = reference->next())
    {
        Player* member = reference->GetSource();
        if (!member)
            continue;

        ++listed;
        uint8 const cls = member->getClass();
        uint8 points[3] = { 0, 0, 0 };
        member->GetTalentTreePoints(points);
        uint8 const tree = member->GetMostPointsTalentTree();
        std::string const spec = points[0] + points[1] + points[2] == 0 ? std::string("no talents spent")
            : Acore::StringFormat("{} ({})", TalentTreeName(cls, tree), RoleName(cls, tree));

        out += Acore::StringFormat("- {}{}: level {} {} {}, {}, average item level {:.0f}", member->GetName(),
            member == player ? " (the player)" : "", member->GetLevel(), RaceName(member->getRace()),
            ClassName(cls), spec, member->GetAverageItemLevel());
        if (!member->IsAlive())
            out += ", dead";

        if (member != player && member->GetZoneId() != player->GetZoneId())
            out += ", currently in " + AreaName(member->GetZoneId(), locale);

        out += '\n';
    }

    if (listed < group->GetMembersCount())
        out += Acore::StringFormat("- {} more member(s) offline\n", group->GetMembersCount() - listed);

    return out;
}
}

std::string BuildSnapshot(Player* player)
{
    LocaleConstant const locale = player->GetSession()->GetSessionDbcLocale();
    uint8 const cls = player->getClass();
    std::string out;

    out += Acore::StringFormat("Name: {}\nRace: {}\nClass: {}\nLevel: {}\n",
        player->GetName(), RaceName(player->getRace()), ClassName(cls), player->GetLevel());

    uint8 points[3] = { 0, 0, 0 };
    player->GetTalentTreePoints(points);
    out += Acore::StringFormat("Talents: {} {} / {} {} / {} {} (unspent points: {})\n",
        TalentTreeName(cls, 0), points[0], TalentTreeName(cls, 1), points[1],
        TalentTreeName(cls, 2), points[2], player->GetFreeTalentPoints());

    std::string const zone = AreaName(player->GetZoneId(), locale);
    std::string const area = AreaName(player->GetAreaId(), locale);
    if (!zone.empty())
    {
        out += "Location: " + zone;
        if (!area.empty() && area != zone)
            out += " (" + area + ")";

        // Map coordinates as the zone map shows them, when the zone has a map.
        float x = player->GetPositionX();
        float y = player->GetPositionY();
        Map2ZoneCoordinates(x, y, player->GetZoneId());
        if (x != player->GetPositionX() && x >= 0.0f && x <= 100.0f && y >= 0.0f && y <= 100.0f)
            out += Acore::StringFormat(" at {:.1f}, {:.1f}", x, y);

        out += " (this is where the player is right now)\n";
    }

    if (MapEntry const* map = sMapStore.LookupEntry(player->GetMapId()))
    {
        char const* mapName = map->name[locale] && *map->name[locale] ? map->name[locale] : map->name[LOCALE_enUS];
        out += Acore::StringFormat("Map: {}{}\n", mapName ? mapName : "unknown",
            map->IsRaid() ? " (inside a raid instance)" : map->IsDungeon() ? " (inside a dungeon instance)"
            : map->IsBattlegroundOrArena() ? " (battleground or arena)" : " (open world)");
    }

    uint32 const money = player->GetMoney();
    out += Acore::StringFormat("Money: {}g {}s {}c\n", money / GOLD, (money % GOLD) / SILVER, money % SILVER);

    out += DescribeGroup(player, locale);
    out += "Equipped gear:\n";
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
    {
        if (slot == EQUIPMENT_SLOT_BODY || slot == EQUIPMENT_SLOT_TABARD)
            continue;

        Item const* item = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        if (!item)
        {
            out += Acore::StringFormat("- {}: empty\n", SlotName(slot));
            continue;
        }

        ItemTemplate const* proto = item->GetTemplate();
        out += Acore::StringFormat("- {}: item:{} {} (item level {}, {})\n",
            SlotName(slot), proto->ItemId, proto->Name1, proto->ItemLevel, QualityName(proto->Quality));
    }

    std::string quests;
    for (uint16 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
    {
        uint32 const questId = player->GetQuestSlotQuestId(slot);
        if (!questId)
            continue;

        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!quest)
            continue;

        quests += Acore::StringFormat("- quest:{} {} (level {}{})\n", questId, quest->GetTitle(),
            player->GetQuestLevel(quest),
            player->GetQuestStatus(questId) == QUEST_STATUS_COMPLETE ? ", ready to turn in" : "");
    }

    out += quests.empty() ? "Quest log: empty\n" : "Quest log:\n" + quests;

    std::string professions;
    for (auto const& [skillId, status] : player->GetSkillStatusMap())
    {
        if (status.uState == SKILL_DELETED)
            continue;

        SkillLineEntry const* skill = sSkillLineStore.LookupEntry(skillId);
        if (!skill || (skill->categoryId != SKILL_CATEGORY_PROFESSION
                       && skill->categoryId != SKILL_CATEGORY_SECONDARY))
            continue;

        char const* name = skill->name[locale];
        if (!name || !*name)
            name = skill->name[LOCALE_enUS];

        if (!name || !*name)
            continue;

        professions += Acore::StringFormat("- {} {}/{}\n", name,
            player->GetPureSkillValue(skillId), player->GetMaxSkillValue(skillId));
    }

    out += professions.empty() ? "Professions: none\n" : "Professions:\n" + professions;

    if (out.size() > MaxSnapshotBytes)
        out.resize(MaxSnapshotBytes);

    return out;
}
}
