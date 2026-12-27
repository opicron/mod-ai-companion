/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef MOD_AI_COMPANION_SNAPSHOT_H
#define MOD_AI_COMPANION_SNAPSHOT_H

#include <cstdint>
#include <string>
#include <vector>

class Player;

namespace AICompanion
{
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

// Compact plain-text description of the character for the prompt: identity,
// talents, location, gold, equipped gear, quest log, professions.
// Reads live Player state, so world thread only.
std::string BuildSnapshot(Player* player);

// English name of a talent tree of a class, by tab page (0 to 2).
char const* TreeName(unsigned char cls, unsigned char tab);

// The name the character state gives an equipment slot ("Shoulders", "Ring 1", "Main hand"): a lookup that
// speaks of a worn piece names its slot the same way.
char const* EquipmentSlotName(unsigned char slot);
}

#endif
