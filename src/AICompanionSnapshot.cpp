/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "AICompanionSnapshot.h"
#include "AICompanionTools.h"
#include "GameTime.h"
#include "Bag.h"

#include "CharacterCache.h"
#include "DBCStores.h"
#include "Group.h"
#include "Guild.h"
#include "GuildMgr.h"
#include "InstanceSaveMgr.h"
#include <algorithm>
#include <bit>
#include <ctime>
#include "Item.h"
#include "ItemTemplate.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Pet.h"
#include "Player.h"
#include "QuestDef.h"
#include "SharedDefines.h"
#include "SpellMgr.h"
#include "StringFormat.h"
#include "World.h"
#include "WorldSession.h"

// mod-playerbots is optional. A bot's role is what it has been set to do (its strategies), which
// can differ from its talents: an Arms warrior told to tank is the group's tank.
#if defined(__has_include)
#  if __has_include("PlayerbotAI.h") && __has_include("PlayerbotMgr.h")
#    include "PlayerbotAI.h"
#    include "PlayerbotMgr.h"
#    define AICOMPANION_HAVE_PLAYERBOTS 1
#  endif
#endif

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

// What a character with most points in `tree` usually does in a group, as GroupRole bits: the talents of a
// death knight or a feral druid fit two roles.
uint8 TreeRoles(uint8 cls, uint8 tree)
{
    switch (cls)
    {
        case CLASS_WARRIOR:      return tree == 2 ? GROUP_ROLE_TANK : GROUP_ROLE_MELEE;
        case CLASS_PALADIN:      return tree == 0 ? GROUP_ROLE_HEALER : tree == 1 ? GROUP_ROLE_TANK : GROUP_ROLE_MELEE;
        case CLASS_PRIEST:       return tree == 2 ? GROUP_ROLE_RANGED : GROUP_ROLE_HEALER;
        case CLASS_SHAMAN:       return tree == 2 ? GROUP_ROLE_HEALER : tree == 1 ? GROUP_ROLE_MELEE
                                                                                  : GROUP_ROLE_RANGED;
        case CLASS_DRUID:
            if (tree == 1)
                return GROUP_ROLE_TANK | GROUP_ROLE_MELEE;

            return tree == 2 ? GROUP_ROLE_HEALER : GROUP_ROLE_RANGED;
        case CLASS_DEATH_KNIGHT: return GROUP_ROLE_TANK | GROUP_ROLE_MELEE;
        case CLASS_ROGUE:        return GROUP_ROLE_MELEE;
        default:                 return GROUP_ROLE_RANGED;
    }
}

// Those roles in words, the same for talents and for a bot's mode.
char const* RoleName(uint8 roles)
{
    switch (roles)
    {
        case GROUP_ROLE_TANK:                    return "tank";
        case GROUP_ROLE_HEALER:                  return "healer";
        case GROUP_ROLE_MELEE:                   return "melee damage";
        case GROUP_ROLE_TANK | GROUP_ROLE_MELEE: return "tank or melee damage";
        default:                                 return "ranged damage";
    }
}

// One line per group member; the group is what "can we do this dungeon" is about.
std::string DescribeGroup(Player* player)
{
    std::vector<GroupMember> const members = GroupMembers(player);
    if (members.empty())
        return "Group: none, the player is alone\n";

    std::string out = Acore::StringFormat("{} ({} members):\n", player->GetGroup()->isRaidGroup() ? "Raid" : "Party",
        members.size());
    for (GroupMember const& member : members)
    {
        if (!member.Online)
        {
            out += Acore::StringFormat("- {}: level {} {}, OFFLINE (spec, role and gear are unknown until they log "
                                       "in)\n", member.Name, member.Level, member.Class);
            continue;
        }

        std::string role = member.Spec.empty() ? std::string("no talents spent")
            : Acore::StringFormat("talents {} ({})", member.Spec, member.TalentRole);
        if (member.Bot)
            role += ", bot in " + member.BotRole + " mode";

        // The item level cut to a whole number, as a dungeon's door compares it.
        out += Acore::StringFormat("- {}{}: level {} {}, {}, average item level {}{}{}\n", member.Name,
            member.IsSelf ? " (the player)" : "", member.Level, member.Class, role,
            static_cast<uint32>(member.ItemLevel),
            member.Dead ? ", dead" : "", member.Zone.empty() ? std::string() : ", currently in " + member.Zone);
    }

    return out;
}
}

namespace
{
// Fills in what only an online character can tell.
void DescribeOnline(Player* member, GroupMember& info)
{
    uint8 const cls = member->getClass();
    uint8 points[3] = { 0, 0, 0 };
    member->GetTalentTreePoints(points);
    if (points[0] + points[1] + points[2] != 0)
    {
        uint8 const tree = member->GetMostPointsTalentTree();
        info.Spec = TalentTreeName(cls, tree);
        info.TalentRoles = TreeRoles(cls, tree);
        info.TalentRole = RoleName(info.TalentRoles);
        info.Role = info.TalentRole;
    }

    info.Class = ClassName(cls);
    info.Level = member->GetLevel();
    // The item levels the tooltips show, as a dungeon's entry requirement measures them; the core's other average
    // counts green and blue pieces lower, and the "me" lookup's stats give this one.
    info.ItemLevel = member->GetAverageItemLevelForDF();
    info.Online = true;
    info.Dead = !member->IsAlive();

#ifdef AICOMPANION_HAVE_PLAYERBOTS
    // A bot does what its mode says, whatever its talents: both are reported, and the mode decides.
    if (PlayerbotAI* botAI = sPlayerbotsMgr.GetPlayerbotAI(member))
    {
        info.Bot = true;
        info.BotRoles = PlayerbotAI::IsTank(member) ? GROUP_ROLE_TANK : PlayerbotAI::IsHeal(member) ? GROUP_ROLE_HEALER
            : PlayerbotAI::IsRanged(member) ? GROUP_ROLE_RANGED : GROUP_ROLE_MELEE;
        info.BotRole = RoleName(info.BotRoles);
        info.Role = info.BotRole;
        auto const join = [](std::vector<std::string> const& names)
        {
            std::string out;
            for (std::string const& name : names)
                out += (out.empty() ? "" : ", ") + name;

            return out;
        };

        info.CombatModes = join(botAI->GetStrategies(BOT_STATE_COMBAT));
        info.NonCombatModes = join(botAI->GetStrategies(BOT_STATE_NON_COMBAT));
    }
#endif
}

// Offline: the character cache still knows class and level.
bool DescribeOffline(ObjectGuid guid, GroupMember& info)
{
    CharacterCacheEntry const* cached = sCharacterCache->GetCharacterCacheByGuid(guid);
    if (!cached)
        return false;

    info.Class = ClassName(cached->Class);
    info.Level = cached->Level;
    return true;
}
}

std::vector<GroupMember> GroupMembers(Player* player)
{
    std::vector<GroupMember> out;
    Group* group = player->GetGroup();
    if (!group)
        return out;

    LocaleConstant const locale = player->GetSession()->GetSessionDbcLocale();
    for (Group::MemberSlot const& slot : group->GetMemberSlots())
    {
        GroupMember info;
        info.Name = slot.name;
        if (Player* member = ObjectAccessor::FindConnectedPlayer(slot.guid))
        {
            DescribeOnline(member, info);
            info.IsSelf = member == player;
            if (member != player && member->GetZoneId() != player->GetZoneId())
                info.Zone = AreaName(member->GetZoneId(), locale);
        }
        else
            DescribeOffline(slot.guid, info);

        out.push_back(std::move(info));
    }

    return out;
}

bool DescribeCharacter(std::string const& name, GroupMember& out)
{
    out.Name = name;
    if (Player* member = ObjectAccessor::FindPlayerByName(name, false))
    {
        out.Name = member->GetName();
        DescribeOnline(member, out);
        out.Zone = AreaName(member->GetZoneId(), LOCALE_enUS);
        return true;
    }

    ObjectGuid const guid = sCharacterCache->GetCharacterGuidByName(name);
    return guid && DescribeOffline(guid, out);
}

bool CanTank(unsigned char cls)
{
    constexpr uint8 Trees = 3;
    for (uint8 tree = 0; tree < Trees; ++tree)
        if (TreeRoles(cls, tree) & GROUP_ROLE_TANK)
            return true;

    return false;
}

char const* TreeName(uint8 cls, uint8 tab)
{
    return TalentTreeName(cls, tab);
}

char const* EquipmentSlotName(unsigned char slot)
{
    return SlotName(slot);
}

void FreeBagSlots(Player* player, uint32& general, uint32& special, std::vector<ItemTemplate const*>* specialBags)
{
    general = 0;
    special = 0;
    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        if (!player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            ++general;

    for (uint8 slot = INVENTORY_SLOT_BAG_START; slot < INVENTORY_SLOT_BAG_END; ++slot)
    {
        Bag const* bag = player->GetBagByPos(slot);
        uint32 const free = bag ? bag->GetFreeSlots() : 0;
        if (!free)
            continue;

        // The core's own rule (ItemCanGoIntoBag): only a plain container takes any item.
        ItemTemplate const* proto = bag->GetTemplate();
        if (proto->Class == ITEM_CLASS_CONTAINER && proto->SubClass == ITEM_SUBCLASS_CONTAINER)
        {
            general += free;
            continue;
        }

        special += free;
        if (specialBags && std::find(specialBags->begin(), specialBags->end(), proto) == specialBags->end())
            specialBags->push_back(proto);
    }
}

std::string FreeBagSlotsText(Player* player, bool row)
{
    uint32 general = 0;
    uint32 special = 0;
    std::vector<ItemTemplate const*> bags;
    FreeBagSlots(player, general, special, &bags);
    std::string names;
    for (std::size_t i = 0; i < bags.size(); ++i)
        names += (!i ? "" : i + 1 == bags.size() ? " and " : ", ")
            + (row ? Acore::StringFormat("[[item:{}]]", bags[i]->ItemId)
                   : Acore::StringFormat("item:{} {}", bags[i]->ItemId, bags[i]->Name1));

    // With no general slot free the room in such a bag is not "more": "no free bag slots, but 5 in the quiver".
    std::string const more = !special ? std::string()
        : Acore::StringFormat("{} {}{} in {}, {} for one kind of item only", general ? "and" : "but", special,
              general ? " more" : "", names, bags.size() == 1 ? "a bag" : "bags");
    if (!row)
        return std::to_string(general) + (more.empty() ? std::string() : " (" + more + ")");

    return Acore::StringFormat("You have {} free bag slot{}{}.", general ? std::to_string(general) : std::string("no"),
        general == 1 ? "" : "s", more.empty() ? std::string() : ", " + more);
}

namespace
{
// The character's pet (a hunter's beast, a warlock's demon): "is my pet happy" and "what family is my pet" had nothing
// to go by. A pet that is out is described by PetLine; one that is not is named from the stable's record of it.
std::string DescribePet(Player* player)
{
    if (player->GetPet())
        return PetLine(player);

    // A hunter's pet sent away with Dismiss Pet leaves the current slot for the unslotted list.
    PetStable const* const stable = player->GetPetStable();
    PetStable::PetInfo const* const kept = !stable ? nullptr
        : stable->CurrentPet ? &*stable->CurrentPet : stable->GetUnslottedHunterPet();
    if (!kept)
        return {};

    return Acore::StringFormat("Pet: none out now (its pet {}, level {}, is dismissed, dead or not summoned)\n",
        kept->Name, kept->Level);
}

// What a quest in progress still asks for, once something of it has been counted: "3x Tough Wolf Meat, 2x Kobold
// Worker". Empty before that and for a quest that counts nothing. What the quest itself hands over is no progress,
// unless it asks for more of it. One with every count full that is still in progress waits for something else (an area
// to explore).
std::string QuestLeft(Player* player, Quest const& quest)
{
    auto const found = player->getQuestStatusMap().find(quest.GetQuestId());
    if (found == player->getQuestStatusMap().end())
        return {};

    bool begun = false;
    std::string left;
    auto const add = [&begun, &left](uint32 have, uint32 needed, std::string const& name)
    {
        begun = begun || (have && needed);
        if (have < needed && !name.empty())
            left += Acore::StringFormat("{}{}x {}", left.empty() ? "" : ", ", needed - have, name);
    };
    for (uint32 i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
        if (int32 const target = quest.RequiredNpcOrGo[i])
        {
            // By the words of the quest log, where the quest has its own for it.
            std::string name = quest.ObjectiveText[i];
            if (CreatureTemplate const* creature = name.empty() && target > 0 ? sObjectMgr->GetCreatureTemplate(target)
                                                                              : nullptr)
                name = creature->Name;
            else if (GameObjectTemplate const* object = name.empty() && target < 0
                    ? sObjectMgr->GetGameObjectTemplate(-target) : nullptr)
                name = object->name;

            add(found->second.CreatureOrGOCount[i], quest.RequiredNpcOrGoCount[i], name);
        }

    // Counted with the bank, as the game counts a quest's items.
    for (uint32 i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; ++i)
        if (uint32 const item = quest.RequiredItemId[i]; item && (item != quest.GetSrcItemId()
            || quest.RequiredItemCount[i] > std::max<uint32>(quest.GetSrcItemCount(), 1)))
            if (ItemTemplate const* proto = sObjectMgr->GetItemTemplate(item))
                add(player->GetItemCount(item, true), quest.RequiredItemCount[i], proto->Name1);

    add(found->second.PlayerCount, quest.GetPlayersSlain(), "enemy player");
    return !begun ? std::string() : left.empty() ? "all counts done" : left;
}
}

std::string SkillStanding(Player const* player, unsigned int skill)
{
    int32 const bonus = player->GetSkillPermBonusValue(skill) + player->GetSkillTempBonusValue(skill);
    return Acore::StringFormat("{}/{}", player->GetPureSkillValue(skill), player->GetPureMaxSkillValue(skill))
        + (bonus ? Acore::StringFormat(" ({:+}, counts as {})", bonus, player->GetSkillValue(skill)) : std::string());
}

std::string BuildSnapshot(Player* player, std::size_t* settled, std::size_t* clock)
{
    LocaleConstant const locale = player->GetSession()->GetSessionDbcLocale();
    uint8 const cls = player->getClass();
    std::string out;
    // What changes while a character plays (where it stands, the time, money, quest progress) goes at the
    // end of the state. The model server reuses a prompt only up to its first changed word, and only when
    // that is near the prompt's end: with the position in the fifth line, a step to the side made it read
    // the whole prompt again (a third of the questions of a round).
    std::string tail;

    out += Acore::StringFormat("Name: {}\nRace: {}\nClass: {}\nLevel: {}\n",
        player->GetName(), RaceName(player->getRace()), ClassName(cls), player->GetLevel());

    uint8 points[3] = { 0, 0, 0 };
    player->GetTalentTreePoints(points);
    out += Acore::StringFormat("Talents: {} {} / {} {} / {} {} (unspent points: {})\n",
        TalentTreeName(cls, 0), points[0], TalentTreeName(cls, 1), points[1],
        TalentTreeName(cls, 2), points[2], player->GetFreeTalentPoints());

    // The holidays that run stand up here. The ones about to start count down by the day: they open the part
    // that changes, where the day they change costs the model server the least.
    std::string comingEvents;
    out += WorldEventsLine(comingEvents);
    tail += comingEvents;

    // Not Player::GetGuildName(): it dereferences a null guild for a character that has none.
    if (Guild const* guild = sGuildMgr->GetGuildById(player->GetGuildId()))
        out += "Guild: " + guild->GetName() + "\n";
    else
        out += "Guild: none\n";

    out += HomeCityLine(player);
    // Where the hearthstone takes the character: asked "where is my hearthstone set", the model looked for the
    // item in the bags, since nothing here said it.
    if (AreaTableEntry const* home = sAreaTableStore.LookupEntry(player->m_homebindAreaId))
    {
        std::string const area = AreaName(home->ID, locale);
        std::string const zone = home->zone ? AreaName(home->zone, locale) : std::string();
        if (!area.empty())
            out += "Hearthstone is set to (home inn): " + area + (zone.empty() || zone == area ? std::string() : ", " + zone) + "\n";
    }

    out += ProficiencyLine(player);
    // The weapon skills with their values: "what are my weapon skills" had only the kinds the class can use.
    {
        std::string skills;
        for (auto const& [skillId, status] : player->GetSkillStatusMap())
        {
            SkillLineEntry const* skill = status.uState == SKILL_DELETED ? nullptr : sSkillLineStore.LookupEntry(skillId);
            if (!skill || skill->categoryId != SKILL_CATEGORY_WEAPON || !skill->name[LOCALE_enUS] || !*skill->name[LOCALE_enUS])
                continue;

            skills += Acore::StringFormat("{}{} {}", skills.empty() ? "" : ", ", skill->name[LOCALE_enUS],
                SkillStanding(player, skillId));
        }

        if (!skills.empty())
            out += "Weapon skills: " + skills + "\n";
    }
    out += Acore::StringFormat("Stats: health {}, ", player->GetMaxHealth());
    if (uint32 const mana = player->GetMaxPower(POWER_MANA))
        out += Acore::StringFormat("mana {}, ", mana);

    // Spell and healing power only for a character with mana: without it they say nothing but take room.
    out += Acore::StringFormat("armor {}, strength {:.0f}, agility {:.0f}, stamina {:.0f}, intellect {:.0f}, "
        "spirit {:.0f}, attack power {:.0f}{}\n", player->GetArmor(),
        player->GetStat(STAT_STRENGTH), player->GetStat(STAT_AGILITY), player->GetStat(STAT_STAMINA),
        player->GetStat(STAT_INTELLECT), player->GetStat(STAT_SPIRIT), player->GetTotalAttackPowerValue(BASE_ATTACK),
        !player->GetMaxPower(POWER_MANA) ? std::string()
            : Acore::StringFormat(", spell power {}, healing power {}",
                  player->SpellBaseDamageBonusDone(SPELL_SCHOOL_MASK_MAGIC),
                  player->SpellBaseHealingBonusDone(SPELL_SCHOOL_MASK_MAGIC)));

    // The difficulty the next instance is entered in, as the character has set it: "is my dungeon set to heroic".
    Difficulty const raidMode = player->GetRaidDifficulty();
    out += Acore::StringFormat("Difficulty set: dungeons {}, raids {} players{}\n",
        player->GetDungeonDifficulty() == DUNGEON_DIFFICULTY_HEROIC ? "heroic" : "normal",
        (raidMode & RAID_DIFFICULTY_MASK_25MAN) ? 25 : 10, raidMode >= RAID_DIFFICULTY_10MAN_HEROIC ? " heroic" : "");
    out += "Equipped gear:\n";
    // The ranged slot of a character that can use no ranged weapon holds a relic (a libram, an idol), and the off
    // hand beside a two-hander the core does not let it fill: both read "empty" and drew advice to fill them.
    bool const relics = !(player->GetWeaponProficiency()
        & (ITEM_SUBCLASS_MASK_WEAPON_RANGED | (1 << ITEM_SUBCLASS_WEAPON_WAND)));
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
    {
        if (slot == EQUIPMENT_SLOT_BODY || slot == EQUIPMENT_SLOT_TABARD)
            continue;

        Item const* item = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        char const* const name = (slot == EQUIPMENT_SLOT_RANGED && relics) ? "Relic" : SlotName(slot);
        if (!item)
        {
            out += slot == EQUIPMENT_SLOT_OFFHAND && player->IsTwoHandUsed()
                ? Acore::StringFormat("- {}: none (the two-handed weapon in the main hand takes both hands)\n", name)
                : Acore::StringFormat("- {}: empty\n", name);
            continue;
        }

        ItemTemplate const* proto = item->GetTemplate();
        out += Acore::StringFormat("- {}: item:{} {} (item level {}, {})\n",
            name, proto->ItemId, proto->Name1, proto->ItemLevel, QualityName(proto->Quality));
    }

    // Every quest says how it stands, and the heading says how many are finished: left to infer
    // "not finished" from a missing note, the model looks each quest up instead. Who takes a finished quest and
    // where is left to the quest lookups, and the heading says so: with the taker on each line "which of my
    // quests can I hand in" was answered from this list, with lines the model wrote and no entry of the server.
    // What is left of a quest changes with every kill: it stands apart from this list, among the changing lines, and
    // is short, as all of those have to fit into one block of the model server (AICompanion.CacheBlockTokens).
    constexpr std::size_t MaxLeftBytes = 200;
    std::string left;
    uint32 leftOut = 0;
    std::string quests;
    uint32 questCount = 0;
    uint32 readyCount = 0;
    uint32 failedCount = 0;
    for (uint16 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
    {
        uint32 const questId = player->GetQuestSlotQuestId(slot);
        if (!questId)
            continue;

        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!quest)
            continue;

        std::string state = "in progress";
        QuestStatus const status = player->GetQuestStatus(questId);
        if (status == QUEST_STATUS_COMPLETE)
        {
            ++readyCount;
            state = "ready to turn in";
        }
        else if (status == QUEST_STATUS_FAILED)
        {
            ++failedCount;
            state = "failed";
        }
        else if (std::string const toDo = QuestLeft(player, *quest); !toDo.empty())
        {
            std::string const part = Acore::StringFormat("{}quest:{} {}", left.empty() ? "" : "; ", questId, toDo);
            if (left.empty() || left.size() + part.size() <= MaxLeftBytes)
                left += part;
            else
                ++leftOut;
        }

        ++questCount;
        quests += Acore::StringFormat("- quest:{} {} (level {}{}) - {}\n", questId, quest->GetTitle(),
            player->GetQuestLevel(quest), quest->IsDaily() ? ", daily" : quest->IsWeekly() ? ", weekly" : "", state);
    }

    tail += quests.empty() ? "Quest log: empty\n"
        : Acore::StringFormat("Quest log ({} quests, {} ready to turn in; what is left of those begun is said below, "
              "any other in progress has nothing counted yet; who takes a quest, and where to do it, is not in this "
              "state: that takes a lookup):\n", questCount,
              readyCount ? std::to_string(readyCount) : std::string("none")) + quests;

    // The core refuses a daily quest once all of these slots are taken (SatisfyQuestDay); the Dungeon Finder's own
    // dailies are kept apart and do not count.
    {
        uint32 dailiesDone = 0;
        for (uint32 i = 0; i < PLAYER_MAX_DAILY_QUESTS; ++i)
            if (player->GetUInt32Value(PLAYER_FIELD_DAILY_QUESTS_1 + i))
                ++dailiesDone;

        Seconds const now = GameTime::GetGameTime();
        Seconds const reset = sWorld->GetNextDailyQuestsResetTime();
        uint32 const hours = reset > now ? static_cast<uint32>((reset - now).count() / HOUR) : 0;
        tail += Acore::StringFormat("Daily quests done today: {} of {}; daily quests reset in {}\n", dailiesDone,
            PLAYER_MAX_DAILY_QUESTS, hours ? Acore::StringFormat("{} hour{}", hours, hours == 1 ? "" : "s")
                                           : std::string("less than an hour"));
    }

    std::string professions;
    for (auto const& [skillId, status] : player->GetSkillStatusMap())
    {
        if (status.uState == SKILL_DELETED)
            continue;

        SkillLineEntry const* skill = sSkillLineStore.LookupEntry(skillId);
        // Professions and riding: the secondary category also holds the racial skill line
        // ("Draenei Racial 230/230"), which is no profession.
        if (!skill || !IsProfessionOrRidingSkill(skillId))
            continue;

        char const* name = skill->name[locale];
        if (!name || !*name)
            name = skill->name[LOCALE_enUS];

        if (!name || !*name)
            continue;

        professions += Acore::StringFormat("- {} {}\n", name, SkillStanding(player, skillId));
    }

    out += professions.empty() ? "Professions: none\n" : "Professions:\n" + professions;
    // The group last of what a cut may shorten: in a raid of bots its member lines pushed the gear and the
    // professions out of the state.
    std::size_t const groupAt = out.size();
    out += DescribeGroup(player);
    tail += DescribePet(player);
    tail += Acore::StringFormat("Free bag slots: {}\n", FreeBagSlotsText(player));

    uint32 const money = player->GetMoney();
    tail += Acore::StringFormat("Money: {}g {}s {}c\n", money / GOLD, (money % GOLD) / SILVER, money % SILVER);
    // The other things a vendor takes: honor and arena points, and the tokens on the currency tab (emblems, marks).
    std::string currencies;
    if (uint32 const honor = player->GetHonorPoints())
        currencies += Acore::StringFormat("{} honor points", honor);

    if (uint32 const arena = player->GetArenaPoints())
        currencies += Acore::StringFormat("{}{} arena points", currencies.empty() ? "" : ", ", arena);

    for (uint8 slot = CURRENCYTOKEN_SLOT_START; slot < CURRENCYTOKEN_SLOT_END; ++slot)
        if (Item const* token = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            currencies += Acore::StringFormat("{}{}x item:{} {}", currencies.empty() ? "" : ", ", token->GetCount(),
                token->GetEntry(), token->GetTemplate()->Name1);

    tail += currencies.empty() ? "Currencies: none (no honor points, arena points or tokens)\n"
                               : "Currencies (any not named is 0): " + currencies + "\n";
    tail += DurabilityLine(player);

    // The instances the character is saved to, as the raid info window lists them (permanent binds only), with the
    // bosses killed and when the lock ends: "am I saved to Naxxramas" was a guess.
    std::string locks;
    time_t const lockNow = GameTime::GetGameTime().count();
    for (uint8 mode = 0; mode < MAX_DIFFICULTY; ++mode)
        for (auto const& [mapId, bind] : sInstanceSaveMgr->PlayerGetBoundInstances(player->GetGUID(), Difficulty(mode)))
        {
            MapEntry const* map = bind.perm && bind.save ? sMapStore.LookupEntry(mapId) : nullptr;
            if (!map)
                continue;

            // The Dungeon Finder's entry of that map and mode gives the code; a mode it does not list keeps the name.
            std::string name = map->name[LOCALE_enUS] ? map->name[LOCALE_enUS] : "";
            for (uint32 i = 0; i < sLFGDungeonStore.GetNumRows(); ++i)
            {
                LFGDungeonEntry const* dungeon = sLFGDungeonStore.LookupEntry(i);
                if (!dungeon || dungeon->MapID != mapId || dungeon->Difficulty != uint32(mode)
                    || (dungeon->TypeID != 1 && dungeon->TypeID != 2 && dungeon->TypeID != 5))
                    continue;

                name = Acore::StringFormat("dungeon:{} {}", dungeon->ID,
                    dungeon->Name[LOCALE_enUS] ? dungeon->Name[LOCALE_enUS] : name);
                break;
            }

            DungeonEncounterList const* encounters = sObjectMgr->GetDungeonEncounterList(mapId, Difficulty(mode));
            time_t const reset = bind.extended ? bind.save->GetExtendedResetTime() : bind.save->GetResetTime();
            time_t const left = reset > lockNow ? reset - lockNow : 0;
            time_t const hours = std::max<time_t>(1, left / HOUR);
            locks += Acore::StringFormat("- {} ({}): {}{} bosses killed; the lock ends in {}\n", name,
                !map->IsRaid() ? (mode == DUNGEON_DIFFICULTY_HEROIC ? "heroic" : "normal")
                    : Acore::StringFormat("{} players{}", (mode & RAID_DIFFICULTY_MASK_25MAN) ? 25 : 10,
                          mode >= RAID_DIFFICULTY_10MAN_HEROIC ? " heroic" : ""),
                std::popcount(bind.save->GetCompletedEncounterMask()),
                encounters ? Acore::StringFormat(" of {}", encounters->size()) : std::string(),
                left < 2 * DAY ? Acore::StringFormat("{} hour{}", hours, hours == 1 ? "" : "s")
                               : Acore::StringFormat("{} days", left / DAY));
        }

    tail += locks.empty() ? "Instance locks: none (saved to no dungeon or raid)\n" : "Instance locks:\n" + locks;

    std::size_t const changing = tail.size();
    if (questCount > readyCount + failedCount)
        tail += "Left to do on quests begun: " + (left.empty() ? std::string("nothing counted yet") : left)
            + (leftOut ? Acore::StringFormat("; and {} more begun, not named here", leftOut) : std::string()) + "\n";

    // At the level cap the next-level field is 0: the line was left out, and "am I max level" had no fact. Rested
    // experience and the flag that turns experience off are the character's own state, read from the core.
    std::string const noGain = player->HasPlayerFlag(PLAYER_FLAGS_NO_XP_GAIN) ? "; experience gain is turned off"
        : "";
    uint32 const nextLevelXp = player->GetUInt32Value(PLAYER_NEXT_LEVEL_XP);
    if (player->IsMaxLevel() || !nextLevelXp)
        tail += Acore::StringFormat("Experience: maximum level ({}){}\n", player->GetLevel(), noGain);
    else
    {
        uint32 const xp = player->GetUInt32Value(PLAYER_XP);
        uint32 const rested = uint32(player->GetRestBonus());
        tail += Acore::StringFormat("Experience: {} of {} ({} to go to level {}){}{}{}\n", xp, nextLevelXp,
            nextLevelXp > xp ? nextLevelXp - xp : 0, player->GetLevel() + 1,
            rested ? Acore::StringFormat("; rested bonus {} experience, kills give double until it is used",
                rested) : std::string(),
            player->HasPlayerFlag(PLAYER_FLAGS_RESTING) ? "; resting now" : "", noGain);
    }

    // Cooldowns count down by the minute, as the time below does: "can I hearth now" and "when is my transmute
    // ready" had nothing to go by.
    tail += HomeWayLine(player);
    tail += ProfessionCooldownsLine(player);

    // Where the character is and what time it is change most often: they come last of all.
    std::string where;
    if (MapEntry const* map = sMapStore.LookupEntry(player->GetMapId()))
    {
        char const* mapName = map->name[locale] && *map->name[locale] ? map->name[locale] : map->name[LOCALE_enUS];
        // The blood elf and draenei lands are stored on Outland's map: "Map: Outland" for a character
        // in Silvermoon made the model ask for quests "in Outland".
        std::string const land = LandOf(map->MapID, player->GetPositionX(), player->GetPositionY());
        bool const ownName = map->MapID == 530 && land != map->name[LOCALE_enUS];
        where += Acore::StringFormat("Map: {}{}\n", ownName ? land : mapName ? mapName : "unknown",
            map->IsRaid() ? " (inside a raid instance)" : map->IsDungeon() ? " (inside a dungeon instance)"
            : map->IsBattlegroundOrArena() ? " (battleground or arena)" : " (open world)");
    }

    std::string const zone = AreaName(player->GetZoneId(), locale);
    std::string const area = AreaName(player->GetAreaId(), locale);
    if (!zone.empty())
    {
        where += "Location: " + zone;
        if (!area.empty() && area != zone)
            where += " (" + area + ")";

        // Map coordinates as the zone map shows them, when the zone has a map.
        float x = player->GetPositionX();
        float y = player->GetPositionY();
        MapToZone(x, y, player->GetZoneId());
        if (x != player->GetPositionX() && x >= 0.0f && x <= 100.0f && y >= 0.0f && y <= 100.0f)
            where += Acore::StringFormat(" at {:.1f}, {:.1f}", x, y);

        where += " (this is where the player is right now)\n";
    }

    std::size_t const timeAt = tail.size() + where.size();
    {
        time_t const now = GameTime::GetGameTime().count();
        tm local{};
        localtime_r(&now, &local);
        char text[40];
        if (std::strftime(text, sizeof(text), "%H:%M, %A", &local))
            where += std::string("Server time: ") + text + "\n";
    }

    tail += where;

    // Cut at a line, and say so: half a line reads as a fact. The part that changes is kept whole: it
    // holds where the character is.
    if (out.size() + tail.size() > MaxSnapshotBytes)
    {
        out.resize(MaxSnapshotBytes > tail.size() ? MaxSnapshotBytes - tail.size() : 0);
        out.resize(out.rfind('\n') == std::string::npos ? 0 : out.rfind('\n') + 1);
        out += out.size() > groupAt
            ? "(the rest of the group was left out for length; a lookup of the party lists every member)\n"
            : "(the rest of the character state was left out for length)\n";
    }

    if (settled)
        *settled = out.size() + changing;

    if (clock)
        *clock = out.size() + timeAt;

    return out + tail;
}
}
