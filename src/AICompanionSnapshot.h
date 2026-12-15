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
    std::string Role;   // "tank", "healer", "melee damage", "ranged damage", "tank or melee damage"; empty if unknown
    std::string Zone;   // only when in another zone than the player
    uint8_t     Level = 0;
    float       ItemLevel = 0.0f;
    bool        Online = false;
    bool        IsSelf = false;
    bool        Dead = false;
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
}

#endif
