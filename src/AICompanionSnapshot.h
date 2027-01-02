/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef MOD_AI_COMPANION_SNAPSHOT_H
#define MOD_AI_COMPANION_SNAPSHOT_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

class Player;
struct ItemTemplate;

namespace AICompanion
{
// What a member does in a group, as bits. Talents can fit two roles (a death knight's: tank and melee
// damage); a playerbot's mode is one.
enum GroupRole : uint8_t
{
    GROUP_ROLE_TANK   = 0x1,
    GROUP_ROLE_HEALER = 0x2,
    GROUP_ROLE_MELEE  = 0x4,
    GROUP_ROLE_RANGED = 0x8
};

// One member of the player's group, the player included. For a member who is offline only name,
// class and level are known.
struct GroupMember
{
    std::string Name;
    std::string Class;
    std::string Spec;   // talent tree with most points; empty when offline or no talents spent
    std::string Role;   // what they do in a group: "tank", "healer", "melee damage", "ranged damage",
                        // "tank or melee damage"; empty if unknown. For a bot this is its mode.
    std::string TalentRole;      // the same, judged from talents alone
    std::string BotRole;         // a playerbot's mode: tank, healer or damage; empty for players
    std::string CombatModes;     // a playerbot's active combat strategies, comma separated
    std::string NonCombatModes;  // and its out-of-combat ones
    std::string Zone;   // only when in another zone than the player
    uint8_t     TalentRoles = 0; // TalentRole as GroupRole bits; 0 while it is empty
    uint8_t     BotRoles = 0;    // BotRole as its GroupRole bit; 0 for players
    uint8_t     Level = 0;
    float       ItemLevel = 0.0f;
    bool        Online = false;
    bool        IsSelf = false;
    bool        Dead = false;
    bool        Bot = false;
};

// Everyone in the player's group; empty when the player is alone. World thread only.
std::vector<GroupMember> GroupMembers(Player* player);

// What is known about the character with that name, online or not. False when there is no such
// character. World thread only.
bool DescribeCharacter(std::string const& name, GroupMember& out);

// Whether any of a class's talent trees is one to tank with.
bool CanTank(unsigned char cls);

// The free bag slots of a character: `general` in the backpack and the bags that take any item, `special` in the
// bags that take one kind of item only (a quiver, a soul bag, a herb bag), which `specialBags` then names.
// Counted together, free room for arrows or soul shards read as room for loot. World thread only.
void FreeBagSlots(Player* player, uint32_t& general, uint32_t& special,
    std::vector<ItemTemplate const*>* specialBags = nullptr);

// The same in words, for the character sheet: "12", or "12 (and 16 more in item:21340 Soul Pouch, a bag for one
// kind of item only)". With `row`: the sentence a display row says to the character, its bags as links.
std::string FreeBagSlotsText(Player* player, bool row = false);

// A skill of the character's with the cap of its rank, without what race, gear or a lure add, and that behind them:
// "70/75 (+15, counts as 85)". With the bonus in the cap alone, "70/90" read as twenty points to gain.
std::string SkillStanding(Player const* player, unsigned int skill);

// Compact plain-text description of the character for the prompt: identity,
// talents, location, gold, equipped gear, quest log, professions.
// Reads live Player state, so world thread only. `settled`: where its last lines begin, the ones that change from
// question to question though little was done in between (quest counts, experience, cooldowns, place, time). `clock`:
// where the very last one begins, the time, which changes while the character only stands there.
std::string BuildSnapshot(Player* player, std::size_t* settled = nullptr, std::size_t* clock = nullptr);

// English name of a talent tree of a class, by tab page (0 to 2).
char const* TreeName(unsigned char cls, unsigned char tab);

// The name the character state gives an equipment slot ("Shoulders", "Ring 1", "Main hand"): a lookup that
// speaks of a worn piece names its slot the same way.
char const* EquipmentSlotName(unsigned char slot);
}

#endif
