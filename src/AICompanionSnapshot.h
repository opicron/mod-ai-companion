/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef MOD_AI_COMPANION_SNAPSHOT_H
#define MOD_AI_COMPANION_SNAPSHOT_H

#include <string>

class Player;

namespace AICompanion
{
// Compact plain-text description of the character for the prompt: identity,
// talents, location, gold, equipped gear, quest log, professions.
// Reads live Player state, so world thread only.
std::string BuildSnapshot(Player* player);
}

#endif
