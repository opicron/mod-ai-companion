/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef MOD_AI_COMPANION_ZONE_LEVELS_H
#define MOD_AI_COMPANION_ZONE_LEVELS_H

// The level range of each open-world zone as players know it ("Dustwallow Marsh 35-45"), by the
// zone's English name. From LibTourist-3.0 (revision 98, by ckknight and Arrowmaster, MIT license),
// the library the Cromulent addon shows zone levels with. The game's own data gives a level to each
// small area of a zone, and a range worked out from those is skewed by one island or raid entrance;
// this is the range a player sees on the map. A zone not listed here falls back to the area levels.

#include <string_view>

namespace AICompanion
{
struct KnownZoneLevels
{
    std::string_view Zone;
    unsigned         Low;
    unsigned         High;
};

inline constexpr KnownZoneLevels ZoneLevelTable[] =
{
    { "Alterac Mountains", 30, 40 },
    { "Arathi Highlands", 30, 40 },
    { "Ashenvale", 18, 30 },
    { "Azshara", 45, 55 },
    { "Azuremyst Isle", 1, 10 },
    { "Badlands", 35, 45 },
    { "Blackrock Mountain", 42, 54 },
    { "Blade's Edge Mountains", 65, 68 },
    { "Blasted Lands", 45, 55 },
    { "Bloodmyst Isle", 10, 20 },
    { "Borean Tundra", 68, 72 },
    { "Burning Steppes", 50, 58 },
    { "Crystalsong Forest", 77, 80 },
    { "Darkshore", 10, 20 },
    { "Deadwind Pass", 55, 60 },
    { "Desolace", 30, 40 },
    { "Dragonblight", 71, 74 },
    { "Dun Morogh", 1, 10 },
    { "Durotar", 1, 10 },
    { "Duskwood", 18, 30 },
    { "Dustwallow Marsh", 35, 45 },
    { "Eastern Plaguelands", 53, 60 },
    { "Elwynn Forest", 1, 10 },
    { "Eversong Woods", 1, 10 },
    { "Felwood", 48, 55 },
    { "Feralas", 40, 50 },
    { "Ghostlands", 10, 20 },
    { "Grizzly Hills", 73, 75 },
    { "Hellfire Peninsula", 58, 63 },
    { "Hillsbrad Foothills", 20, 30 },
    { "Howling Fjord", 68, 72 },
    { "Icecrown", 77, 80 },
    { "Isle of Quel'Danas", 70, 70 },
    { "Loch Modan", 10, 20 },
    { "Mulgore", 1, 10 },
    { "Nagrand", 64, 67 },
    { "Netherstorm", 67, 70 },
    { "Redridge Mountains", 15, 25 },
    { "Searing Gorge", 43, 50 },
    { "Shadowmoon Valley", 67, 70 },
    { "Sholazar Basin", 76, 78 },
    { "Silithus", 55, 60 },
    { "Silverpine Forest", 10, 20 },
    { "Stonetalon Mountains", 15, 27 },
    { "Stranglethorn Vale", 30, 45 },
    { "Swamp of Sorrows", 35, 45 },
    { "Tanaris", 40, 50 },
    { "Teldrassil", 1, 10 },
    { "Terokkar Forest", 62, 65 },
    { "The Barrens", 10, 25 },
    { "The Hinterlands", 45, 50 },
    { "The Storm Peaks", 77, 80 },
    { "Thousand Needles", 25, 35 },
    { "Tirisfal Glades", 1, 10 },
    { "Un'Goro Crater", 48, 55 },
    { "Western Plaguelands", 51, 58 },
    { "Westfall", 10, 20 },
    { "Wetlands", 20, 30 },
    { "Wintergrasp", 77, 80 },
    { "Winterspring", 53, 60 },
    { "Zangarmarsh", 60, 64 },
    { "Zul'Drak", 74, 77 },
};
}

#endif
