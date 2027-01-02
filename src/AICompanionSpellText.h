/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef MOD_AI_COMPANION_SPELL_TEXT_H
#define MOD_AI_COMPANION_SPELL_TEXT_H

#include "Define.h"

#include <cstddef>
#include <functional>
#include <string>

struct CreatureTemplate;

// What a spell does, in the words of the client's tooltip ("Restores 1050 to 1750 health."). The core does not
// load these texts, so they are read from the client data file; their placeholders ("$s1", "$d", "${...}") are
// filled the way the 3.3.5a client fills them, from the numbers the server holds for the spell. What needs a
// player to work out (attack power, level, a talent) reads "(not computed)" in place of that one value: nothing
// is guessed, and no placeholder is left in a text. A text is one line: its line breaks are spaces.
// World thread only.
namespace AICompanion
{
// Who casts the spell: its numbers grow with the caster's level, as the core counts them. None named, they are those
// of the spell's own level. A creature is named as well: some of its spells grow with the damage of its level.
struct SpellCaster
{
    uint32                  Level = 0;
    CreatureTemplate const* Creature = nullptr;
};

// How many levels the numbers of a spell have grown by with its caster's.
int32 LevelsGrown(uint32 spellId, uint32 casterLevel);

// Reads the description and the aura text of every spell from dbc/Spell.dbc in the server's data folder. Call it
// once at startup. Returns how many spells have a text; 0 when the file cannot be read or is not laid out as the
// one of 3.3.5a, and then every text is empty.
std::size_t LoadSpellTexts();

// The tooltip text of the spell; empty when it has none.
std::string SpellDescription(uint32 spellId, SpellCaster const& caster = {});

// The text on the aura the spell leaves, filled the same way; empty when it has none.
std::string SpellAuraText(uint32 spellId);

// Reads a client data file of the server's data folder ("DungeonEncounter.dbc") for what the core leaves out of it:
// `read` is called for each row with two readers, of the number and of the text in a field. Nothing is read from a file
// that is missing or has another number of fields.
void EachClientRow(std::string const& file, uint32 fields, std::function<void(
    std::function<uint32(uint32)> const& number, std::function<std::string(uint32)> const& text)> const& read);

// A text of these for a player to read, without the values that read "(not computed)": "dealing Fire damage", and
// nothing of a list that gives one for each combo point.
std::string WithoutUnknown(std::string text);
}

#endif
