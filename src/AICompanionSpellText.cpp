/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "AICompanionSpellText.h"

#include "CreatureData.h"
#include "DBCStructure.h"
#include "Log.h"
#include "ObjectMgr.h"
#include "SharedDefines.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StringFormat.h"
#include "World.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>
#include <limits>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// The grammar below is the one of the 3.3.5a client's own parser, followed routine by routine with its quirks, so
// that a text reads here as it does in the game. Where the client asks the player (a talent, a glyph, attack
// power) there is none: a condition is false and a value is not computed.
namespace AICompanion
{
namespace
{
// Stands in place of a value that takes a player to work out. No text of the client holds these words.
constexpr std::string_view NotComputed = "(not computed)";

// Wording of the client's interface, not game data: its strings for a duration without an end and for a home it
// does not know. The units of time are in FormatDuration.
constexpr std::string_view UntilCancelled = "until cancelled";
constexpr std::string_view HomeInn = "your inn";

// Limits of the client's parser.
constexpr std::size_t MaxExpressionBytes = 255;
constexpr std::size_t MaxVariableNameBytes = 14;
constexpr std::size_t MaxBranchBytes = 1023;
constexpr std::size_t MaxFactorDigits = 7;

// A branch of "$?" is rendered as a text of its own. It cannot hold a "]" and so no whole "$?" again; the limit
// keeps the recursion finite even if that were to change.
constexpr uint32 MaxBranchDepth = 8;

// The longest condition of a "$?" that is walked. The longest one of the client has 36 bytes.
constexpr std::size_t MaxConditionBytes = 1023;

// The tick the client assumes where an effect names no period, and its heartbeat.
constexpr int32 DefaultPeriodMs = 5000;

// The server gives every caster the duration of the spell's own level, so that is the one told.
constexpr int32 OwnLevel = 0;

constexpr int32 MsPerSecond = 1000;
constexpr int32 MsPerMinute = 60000;
constexpr int32 MsPerHour = 3600000;
constexpr int32 MsPerDay = 86400000;

// The client's constants, in the single precision it keeps them in.
constexpr float Thousandth = 0.001f;
constexpr float Hundredth = 0.01f;
constexpr float PerMinute = static_cast<float>(1.0 / MsPerMinute);
constexpr float PerHour = static_cast<float>(1.0 / MsPerHour);
constexpr float PerDay = static_cast<float>(1.0 / MsPerDay);
constexpr float EqualWithin = 0.0001f;

// Whole numbers are int64. A value beyond this (no spell has one) is cut off instead of overflowing.
constexpr double LargestWhole = 9.0e18;

// ---------------------------------------------------------------------------------------------
// Characters and numbers
// ---------------------------------------------------------------------------------------------

// By range, not with isdigit and its kin: those follow the locale.
bool IsDigit(char c) { return c >= '0' && c <= '9'; }
bool IsLetter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
char Lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

// The character at a position, NUL behind the end: a text can stop in the middle of a placeholder.
char At(std::string_view text, std::size_t pos)
{
    return pos < text.size() ? text[pos] : '\0';
}

std::size_t SkipSpaces(std::string_view text, std::size_t pos)
{
    while (At(text, pos) == ' ')
        ++pos;

    return pos;
}

std::string_view TrimSpaces(std::string_view text)
{
    while (!text.empty() && text.front() == ' ')
        text.remove_prefix(1);

    while (!text.empty() && text.back() == ' ')
        text.remove_suffix(1);

    return text;
}

// A run of digits as a number. One too long for a spell id stops growing, larger than any id.
uint64 ReadDigits(std::string_view digits)
{
    uint64 value = 0;
    for (char const c : digits)
        if (value <= std::numeric_limits<uint32>::max())
            value = value * 10 + static_cast<uint64>(c - '0');

    return value;
}

// The client stores every intermediate value in single precision; the arithmetic itself is done in double.
double Single(double value)
{
    return static_cast<float>(value);
}

// (int)x of the client: toward zero.
int64 Trunc(double value)
{
    if (std::isnan(value))
        return 0;

    return static_cast<int64>(std::clamp(value, -LargestWhole, LargestWhole));
}

// The nearest whole number, a tie away from zero.
int64 RoundAway(double value)
{
    return Trunc(value > 0.0 ? std::floor(value + 0.5) : std::ceil(value - 0.5));
}

struct WholeNumber
{
    bool  Near;     // the value is within a thousandth of a whole number
    int64 Value;    // that number; else the whole part of the value
};

// The client's test for printing a value without decimals. The value is not negative.
WholeNumber NearWhole(double value)
{
    double const low = std::floor(value);
    double const high = std::ceil(value);
    if (value - low < Thousandth)
        return { true, Trunc(low) };

    if (high - value < Thousandth)
        return { true, Trunc(high) };

    return { false, Trunc(low) };
}

// printf("%.Nf") as the client's C runtime prints it: a tie is rounded away from zero, where fmt rounds it to
// even ("{:.0f}" of 4.5 is 4, the client prints 5).
std::string Fixed(double value, int decimals)
{
    double scale = 1.0;
    for (int i = 0; i < decimals; ++i)
        scale *= 10.0;

    // Exact: a single precision value times a power of ten fits a double.
    double const scaled = std::round(std::fabs(value) * scale);
    if (!(scaled < LargestWhole))
        return Acore::StringFormat("{:.{}f}", value, decimals); // too large to hold a fraction that could tie

    std::string digits = std::to_string(static_cast<uint64>(scaled));
    if (decimals > 0)
    {
        std::size_t const places = static_cast<std::size_t>(decimals);
        if (digits.size() <= places)
            digits = std::string(places + 1 - digits.size(), '0') + digits;

        digits.insert(digits.size() - places, 1, '.');
    }

    // A negative value that rounds to nothing prints without its sign.
    return value < 0.0 && scaled != 0.0 ? "-" + digits : digits;
}

// ---------------------------------------------------------------------------------------------
// The client data files
// ---------------------------------------------------------------------------------------------

constexpr std::size_t DbcHeaderBytes = 20;
constexpr uint32 DbcFieldBytes = 4;

// Spell.dbc of 3.3.5a (SpellEntry in DBCStructure.h, SpellEntryfmt in DBCfmt.h). The core skips the two blocks
// of texts, one column for each language and a flags word, and the id of the row of description variables.
constexpr uint32 SpellFields = 234;
constexpr uint32 SpellIdField = 0;
constexpr uint32 SpellEffectField = 71;     // one column for each of the three effects
constexpr uint32 SpellEffectAuraField = 95; // the same
constexpr uint32 SpellDescriptionField = 170;
constexpr uint32 SpellAuraTextField = 187;
constexpr uint32 SpellVariablesField = 232;

// SpellDescriptionVariables.dbc: an id and the definitions of the "$<name>" a spell's texts use.
constexpr uint32 VariablesFields = 2;
constexpr uint32 VariablesIdField = 0;
constexpr uint32 VariablesTextField = 1;

// A WDBC file in memory: a header of five numbers, records of 4-byte fields, then the block of texts that the
// string fields point into.
struct DbcFile
{
    std::string Bytes;
    uint32      Records = 0;
    uint32      RecordBytes = 0;
    uint32      TextBytes = 0;

    // Little endian, whatever the machine is.
    uint32 UInt(std::size_t offset) const
    {
        uint32 value = 0;
        for (std::size_t i = DbcFieldBytes; i-- > 0;)
            value = (value << 8) | static_cast<unsigned char>(Bytes[offset + i]);

        return value;
    }

    uint32 Field(uint32 record, uint32 field) const
    {
        return UInt(DbcHeaderBytes + std::size_t(record) * RecordBytes + std::size_t(field) * DbcFieldBytes);
    }

    // The text a string field points at: it runs to the next NUL. An offset outside the block is no text.
    std::string_view Text(uint32 record, uint32 field) const
    {
        uint32 const offset = Field(record, field);
        if (offset >= TextBytes)
            return {};

        std::size_t const start = DbcHeaderBytes + std::size_t(Records) * RecordBytes + offset;
        return std::string_view(Bytes).substr(start, Bytes.find('\0', start) - start);
    }
};

// The bytes of a file. Returns why they cannot be had, or nothing.
std::string ReadBytes(std::string const& path, std::string& bytes)
{
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream)
        return "cannot be opened";

    std::streamoff const size = stream.tellg();
    if (size < 0)
        return "cannot be read";

    bytes.resize(static_cast<std::size_t>(size));
    stream.seekg(0);
    if (!stream.read(bytes.data(), static_cast<std::streamsize>(size)))
        return "cannot be read";

    return {};
}

// Reads a WDBC file whole. Returns why it cannot be used, or nothing; `file` is only good after that. Everything
// its readers rely on is checked here, so that a file of another layout gives no text instead of a wrong one.
std::string ReadDbc(std::string const& path, uint32 fields, DbcFile& file)
{
    std::string const unread = ReadBytes(path, file.Bytes);
    if (!unread.empty())
        return unread;

    if (file.Bytes.size() < DbcHeaderBytes || file.Bytes.compare(0, 4, "WDBC") != 0)
        return "is not a WDBC file";

    file.Records = file.UInt(4);
    uint32 const fileFields = file.UInt(8);
    file.RecordBytes = file.UInt(12);
    file.TextBytes = file.UInt(16);
    if (fileFields != fields || file.RecordBytes != fields * DbcFieldBytes)
        return Acore::StringFormat("has {} fields in records of {} bytes, where the file of 3.3.5a has {} fields of "
            "{} bytes each", fileFields, file.RecordBytes, fields, DbcFieldBytes);

    if (DbcHeaderBytes + uint64(file.Records) * file.RecordBytes + file.TextBytes != file.Bytes.size())
        return "is not as long as its header says";

    return {};
}

// The raw texts of one spell, as the client file has them.
struct SpellTexts
{
    std::string Description;
    std::string AuraText;
    uint32      VariablesId = 0; // its row of description variables, 0 for none
};

struct TextStore
{
    std::unordered_map<uint32, SpellTexts>  Spells;       // only the spells that have a text
    std::unordered_map<uint32, std::string> VariableRows; // the rows of description variables, by their id
    std::unordered_set<uint32>              ClientSpells; // every spell of the client file: a text names only these

    // Of a spell, two effects that the core holds in each other's place.
    std::unordered_map<uint32, std::pair<uint32, uint32>> Swapped;
};

// World thread only.
TextStore& Texts()
{
    static TextStore store;
    return store;
}

// ---------------------------------------------------------------------------------------------
// The numbers of a spell, as the client reads them
// ---------------------------------------------------------------------------------------------

// The client reads these fields as signed numbers; the server holds them unsigned.
int64 Signed(uint32 value)
{
    return static_cast<int32>(value);
}

// The spell a text names by its id. One the client file lacks is none: under such an id the server can hold a
// spell of its own (the table spell_dbc), which need not be the one the text was written for.
SpellInfo const* FindSpell(uint64 id)
{
    if (id > std::numeric_limits<uint32>::max() || !Texts().ClientSpells.count(static_cast<uint32>(id)))
        return nullptr;

    return sSpellMgr->GetSpellInfo(static_cast<uint32>(id));
}

// The lowest and the highest of a value, with their signs.
struct Bounds
{
    double Low;
    double High;
};

// The place the core holds an effect at that a text names by its place in the client file: of a few spells it swaps
// two (Envenom, whose damage was told as a chance of 118%).
uint32 CoreIndex(SpellInfo const& spell, uint32 index)
{
    auto const swapped = Texts().Swapped.find(spell.Id);
    if (swapped == Texts().Swapped.end())
        return index;

    auto const& [first, second] = swapped->second;
    return index == first ? second : index == second ? first : index;
}

// By how much an effect of a creature's spell grows that has no growth per level of its own: a spell marked for it
// follows the damage creatures do at their level (SpellEffectInfo::CalcValue, the same effects and auras).
double CreatureGrowth(SpellInfo const& spell, SpellEffectInfo const& effect, SpellCaster const& caster)
{
    if (!caster.Creature || !spell.SpellLevel || spell.SpellLevel == caster.Level || effect.RealPointsPerLevel != 0.0f
        || !spell.HasAttribute(SPELL_ATTR0_SCALES_WITH_CREATURE_LEVEL))
        return 1.0;

    // (The spell it sets off grows by itself.)
    SpellInfo const* const triggered = sSpellMgr->GetSpellInfo(effect.TriggerSpell);
    if (triggered && triggered->HasAttribute(SPELL_ATTR0_SCALES_WITH_CREATURE_LEVEL))
        return 1.0;

    constexpr uint32 Effects[] = { SPELL_EFFECT_SCHOOL_DAMAGE, SPELL_EFFECT_DUMMY, SPELL_EFFECT_POWER_DRAIN,
        SPELL_EFFECT_HEALTH_LEECH, SPELL_EFFECT_HEAL, SPELL_EFFECT_WEAPON_DAMAGE, SPELL_EFFECT_POWER_BURN,
        SPELL_EFFECT_SCRIPT_EFFECT, SPELL_EFFECT_NORMALIZED_WEAPON_DMG, SPELL_EFFECT_FORCE_CAST_WITH_VALUE,
        SPELL_EFFECT_TRIGGER_SPELL_WITH_VALUE, SPELL_EFFECT_TRIGGER_MISSILE_SPELL_WITH_VALUE };
    constexpr uint32 Auras[] = { SPELL_AURA_PERIODIC_DAMAGE, SPELL_AURA_DUMMY, SPELL_AURA_PERIODIC_HEAL,
        SPELL_AURA_DAMAGE_SHIELD, SPELL_AURA_PROC_TRIGGER_DAMAGE, SPELL_AURA_PERIODIC_LEECH,
        SPELL_AURA_PERIODIC_MANA_LEECH, SPELL_AURA_SCHOOL_ABSORB, SPELL_AURA_PERIODIC_TRIGGER_SPELL_WITH_VALUE };
    if (std::find(std::begin(Effects), std::end(Effects), uint32(effect.Effect)) == std::end(Effects)
        && std::find(std::begin(Auras), std::end(Auras), uint32(effect.ApplyAuraName)) == std::end(Auras))
        return 1.0;

    auto const damage = [&caster](uint32 level) -> double
    {
        return sObjectMgr->GetCreatureBaseStats(static_cast<uint8>(level), caster.Creature->unit_class)
            ->BaseDamage[caster.Creature->expansion];
    };
    double const own = damage(spell.SpellLevel);
    return own > 0.0 ? damage(caster.Level) / own : 1.0;
}

// What an effect does when `caster` casts the spell.
Bounds Points(SpellInfo const& spell, uint32 index, SpellCaster const& caster)
{
    SpellEffectInfo const& effect = spell.Effects[index];
    int32 const levels = LevelsGrown(spell.Id, caster.Level);
    double const base = effect.BasePoints + std::trunc(double(levels) * effect.RealPointsPerLevel);
    double const growth = CreatureGrowth(spell, effect, caster);

    // The server rolls nothing for DieSides 0 (SpellEffectInfo::CalcValue); the client prints "1 to 0" there.
    double const low = effect.DieSides == 0 ? base : base + 1.0;
    double const high = base + effect.DieSides;
    if (growth == 1.0)
        return { low, high };

    return { std::trunc(low * growth), std::trunc(high * growth) };
}

// The duration the client prints; 0 or less has no end. Not SpellInfo::GetDuration(): that one drops the sign
// and does not cap the first value of the row with its last.
int32 DurationMs(SpellInfo const& spell, int32 levels)
{
    SpellDurationEntry const* const duration = spell.DurationEntry;
    if (!duration)
        return 0;

    int64 const grown = int64(duration->Duration[0]) + int64(duration->Duration[1]) * levels;
    return grown >= duration->Duration[2] ? duration->Duration[2] : static_cast<int32>(grown);
}

// The period "$t" shows. The client takes this flag for "ticks with the heartbeat".
int32 PeriodMs(SpellInfo const& spell, uint32 index)
{
    if (spell.ProcFlags & PROC_FLAG_KILLED)
        return DefaultPeriodMs;

    return static_cast<int32>(spell.Effects[index].Amplitude);
}

// "$o": what a periodic effect does over the whole duration. The client multiplies by duration / period as it
// is, without forming whole ticks: 30 every 3 sec for 10 sec is 100.
Bounds PeriodicTotal(SpellInfo const& spell, uint32 index, SpellCaster const& caster)
{
    Bounds const points = Points(spell, index, caster);
    int32 period = static_cast<int32>(spell.Effects[index].Amplitude);
    if (period == 0)
        period = DefaultPeriodMs;
    else if (period < 0)
        return { 0.0, 0.0 };

    int64 duration = DurationMs(spell, OwnLevel);
    if (duration <= 0)
        return { 0.0, 0.0 };

    // One more tick, at the moment the aura is applied.
    if (spell.HasAttribute(SPELL_ATTR5_EXTRA_INITIAL_PERIOD))
        duration += period;

    return { Single(points.Low * double(duration) / period), Single(points.High * double(duration) / period) };
}

// Whether a time is a whole number of its own unit (days, hours, minutes or seconds), by the client's test.
bool IsWholeTime(int32 ms)
{
    double const time = Single(ms);
    float const perUnit = time >= MsPerDay ? PerDay : time >= MsPerHour ? PerHour
        : time >= MsPerMinute ? PerMinute : Thousandth;
    double const inUnit = Single(time * perUnit);
    return inUnit - std::floor(inUnit) < Hundredth;
}

// "$d". The words are the client's: "1 hour" but "2 hrs", and two decimals for a time that is not whole.
std::string FormatDuration(int32 ms)
{
    if (ms <= 0)
        return std::string(UntilCancelled);

    if (IsWholeTime(ms))
    {
        if (ms >= MsPerDay)
            return Acore::StringFormat("{} {}", ms / MsPerDay, ms / MsPerDay == 1 ? "day" : "days");

        if (ms >= MsPerHour)
            return Acore::StringFormat("{} {}", ms / MsPerHour, ms / MsPerHour == 1 ? "hour" : "hrs");

        if (ms >= MsPerMinute)
            return Acore::StringFormat("{} min", ms / MsPerMinute);

        return Acore::StringFormat("{} sec", ms / MsPerSecond);
    }

    double const time = Single(ms);
    if (time >= MsPerDay)
        return Fixed(Single(time / MsPerDay), 2) + " days";

    if (time >= MsPerHour)
        return Fixed(Single(time / MsPerHour), 2) + " hrs";

    if (time >= MsPerMinute)
        return Fixed(Single(time * PerMinute), 2) + " min";

    return Fixed(Single(time * Thousandth), 2) + " sec";
}

// "$t": whole seconds as a number, else with two decimals. The period is not 0.
std::string FormatPeriod(int32 ms)
{
    if (IsWholeTime(ms))
        return std::to_string(ms / MsPerSecond);

    return Fixed(ms * double(Thousandth), 2);
}

// ---------------------------------------------------------------------------------------------
// "$?condition[then][else]"
// ---------------------------------------------------------------------------------------------

bool IsAtom(char c) { return c == 's' || c == 'S' || c == 'a' || c == 'A'; }

// "s<id>" (the player knows that spell) or "a<id>" (has that aura), with its digits. Without a player neither
// holds, which gives the wording without the talent or the glyph.
bool Atom(std::string_view text, std::size_t& pos)
{
    ++pos;
    while (IsDigit(At(text, pos)))
        ++pos;

    return false;
}

// To behind the ")" that closes the group the position stands in.
std::size_t SkipGroup(std::string_view text, std::size_t pos, std::size_t end)
{
    uint32 depth = 1;
    for (; pos < end; ++pos)
    {
        if (text[pos] == '(')
            ++depth;
        else if (text[pos] == ')' && --depth == 0)
            return pos + 1;
    }

    return pos;
}

// Whether a condition holds, from `pos` up to `end`. This is the client's own evaluator, kept as it is: there is
// no precedence, "&" and "|" give up early, and a "!" looks ahead for what it negates.
bool Holds(std::string_view text, std::size_t& pos, std::size_t end)
{
    end = std::min(end, text.size());
    bool truth = false;
    while (pos < end)
    {
        char const c = text[pos];
        if (c == '!')
        {
            for (++pos; pos < end; ++pos)
            {
                if (IsAtom(text[pos]))
                {
                    truth = !Atom(text, pos);
                    break;
                }

                if (text[pos] == '(')
                {
                    truth = !Holds(text, pos, end);
                    pos = SkipGroup(text, pos, end);
                    break;
                }
            }
        }
        else if (c == '(')
        {
            ++pos;
            truth = Holds(text, pos, end);
            pos = SkipGroup(text, pos, end);
        }
        else if (c == '&')
        {
            if (!truth)
                return false;

            ++pos;
            truth = Holds(text, pos, end);
        }
        else if (c == '|')
        {
            if (truth)
                return true;

            ++pos;
            truth = Holds(text, pos, end);
        }
        else if (IsAtom(c))
            truth = Atom(text, pos);
        else if (c == ')')
            return truth;
        else
            ++pos;
    }

    return truth;
}

// Where the parts of a "$?" stand: the brackets of its then-branch, the condition chained behind that branch
// ("]?condition[") or npos, and the brackets of the else-branch, which is the one of the last condition of a chain.
struct Branches
{
    std::size_t ThenOpen = 0;
    std::size_t ThenClose = 0;
    std::size_t Chain = 0;
    std::size_t ElseOpen = 0;
    std::size_t ElseClose = 0;
};

// By plain searches, as the client does: a branch cannot hold a "]". False when a bracket is missing.
bool FindBranches(std::string_view text, std::size_t pos, Branches& shape)
{
    shape.ThenOpen = text.find('[', pos);
    if (shape.ThenOpen == std::string_view::npos)
        return false;

    shape.ThenClose = text.find(']', shape.ThenOpen);
    if (shape.ThenClose == std::string_view::npos)
        return false;

    shape.Chain = At(text, shape.ThenClose + 1) == '?' ? shape.ThenClose + 2 : std::string_view::npos;

    std::size_t last = shape.ThenClose;
    while (At(text, last + 1) == '?')
    {
        std::size_t const open = text.find('[', last + 2);
        if (open == std::string_view::npos)
            return false;

        last = text.find(']', open);
        if (last == std::string_view::npos)
            return false;
    }

    shape.ElseOpen = text.find('[', last);
    if (shape.ElseOpen == std::string_view::npos)
        return false;

    shape.ElseClose = text.find(']', shape.ElseOpen);
    return shape.ElseClose != std::string_view::npos;
}

// The branch of a "$?" that applies; `pos` stands behind the "?". On success `pos` is behind the else-branch.
// False when the form is not complete or a condition is too long to be walked: `pos` then stands at the condition
// that was reached, behind its spaces.
bool Branch(std::string_view text, std::size_t& pos, std::string_view& branch)
{
    for (;;)
    {
        pos = SkipSpaces(text, pos);
        Branches shape;
        if (!FindBranches(text, pos, shape))
            return false;

        // Holds calls itself for every "&", "|" and "(": a condition longer than any real one is not walked, so
        // that a damaged file cannot make it go deep.
        if (shape.ThenOpen - pos > MaxConditionBytes)
            return false;

        std::size_t at = pos;
        bool const truth = Holds(text, at, shape.ThenOpen);
        if (!truth && shape.Chain != std::string_view::npos)
        {
            pos = shape.Chain; // the next condition of the chain decides
            continue;
        }

        std::size_t const open = truth ? shape.ThenOpen : shape.ElseOpen;
        std::size_t const close = truth ? shape.ThenClose : shape.ElseClose;
        branch = text.substr(open + 1, close - open - 1);
        pos = shape.ElseClose + 1;
        return true;
    }
}

// ---------------------------------------------------------------------------------------------
// "${expression}"
// ---------------------------------------------------------------------------------------------

// How a "${...}" ends.
enum class Outcome : uint8
{
    Value,
    NotComputed,    // it names a value that takes a player
    Failed          // the client cannot evaluate it either
};

// What one "${...}" gives.
struct Computed
{
    Outcome     How = Outcome::Failed;
    std::string Text;           // as it prints
    double      Value = 0.0;
    int64       Whole = 0;      // what a "$l" behind it agrees with
};

// The description variables of the spell that is rendered ("$<name>"), defined by its row of
// SpellDescriptionVariables.dbc.
class Variables
{
public:
    // The rows of variables were not read: a variable then counts as not computed, where the client takes one
    // that is not defined for 0.
    void SetUnknown() { _known = false; }
    bool Known() const { return _known; }

    // A later definition of a name replaces the earlier one.
    void Set(std::string_view name, Computed result)
    {
        // An expression the client cannot evaluate defines nothing.
        if (result.How == Outcome::Failed)
            return;

        name = name.substr(0, MaxVariableNameBytes);
        for (Entry& entry : _entries)
        {
            if (entry.Name == name)
            {
                entry.Result = std::move(result);
                return;
            }
        }

        _entries.push_back({ std::string(name), std::move(result) });
    }

    Computed const* Find(std::string_view name) const
    {
        name = name.substr(0, MaxVariableNameBytes);
        for (Entry const& entry : _entries)
            if (entry.Name == name)
                return &entry.Result;

        return nullptr;
    }

private:
    struct Entry
    {
        std::string Name;
        Computed    Result;
    };

    std::vector<Entry> _entries;
    bool               _known = true;
};

// What ends a token of an expression. Each is a token of its own, except the space.
constexpr std::string_view Delimiters = "()[]^*/%+-#,> ";

bool IsDelimiter(char c) { return Delimiters.find(c) != std::string_view::npos; }

enum class Function : uint8 { Abs, Ceil, Floor, Min, Max, Gt, Lt, Gte, Lte, Eq, Cond, Clamp };

struct FunctionName
{
    std::string_view Name;      // lower case; it is matched without regard to case
    Function         Which;
    std::size_t      Arguments;
};

// The functions of the client's expressions.
constexpr FunctionName Functions[] =
{
    { "abs", Function::Abs, 1 }, { "ceil", Function::Ceil, 1 }, { "floor", Function::Floor, 1 },
    { "min", Function::Min, 2 }, { "max", Function::Max, 2 }, { "gt", Function::Gt, 2 }, { "lt", Function::Lt, 2 },
    { "gte", Function::Gte, 2 }, { "lte", Function::Lte, 2 }, { "eq", Function::Eq, 2 },
    { "cond", Function::Cond, 3 }, { "clamp", Function::Clamp, 3 }
};

constexpr std::size_t MaxArguments = 3;

// The client's names for values of the player who reads the text: stats, attack and spell power, weapon damage
// and speed, level, what the spell costs. With regard to case.
constexpr std::string_view PlayerValues[] =
{
    "STR", "AGI", "STA", "INT", "SPI", "str", "agi", "sta", "int", "spi", "c", "C", "p", "P", "ap", "AP", "rap",
    "RAP", "mwb", "MWB", "owb", "OWB", "rwb", "RWB", "mw", "MW", "ow", "OW", "rw", "RW", "ar", "AR", "mws", "MWS",
    "ows", "OWS", "rws", "RWS", "pl", "PL", "hnd", "HND", "sp", "SP", "sph", "spfi", "spn", "spfr", "sps", "spa",
    "SPH", "SPFI", "SPN", "SPFR", "SPS", "SPA", "bh", "BH", "ph", "pfi", "pn", "pfr", "ps", "pa", "PH", "PFI", "PN",
    "PFR", "PS", "PA", "pbh", "pBH", "pbhd", "pBHD"
};

// The letters an expression names a value of a spell by: these stand alone, the ones of an effect ("m1", "bc2")
// are followed by the effect's number. "s" and "o" are not among them.
constexpr std::string_view SpellLetters = "dDhHnNuUvViI";
constexpr std::string_view EffectLetters = "mMaAxXtTbBeEfFqQ";

bool IsPlayerValue(std::string_view name)
{
    return std::find(std::begin(PlayerValues), std::end(PlayerValues), name) != std::end(PlayerValues);
}

bool IsSpellValue(std::string_view name)
{
    if (name.size() == 1)
        return SpellLetters.find(name[0]) != std::string_view::npos;

    if (name.size() < 2 || name.back() < '1' || name.back() > '3')
        return false;

    std::string_view const key = name.substr(0, name.size() - 1);
    return key == "bc" || key == "BC" || (key.size() == 1 && EffectLetters.find(key[0]) != std::string_view::npos);
}

// The value of a spell that an expression names (see IsSpellValue). Unlike in a text, the points keep their
// sign, the duration is in seconds and the period in milliseconds.
double NamedValue(SpellInfo const& spell, std::string_view name, SpellCaster const& caster)
{
    if (name.size() == 1)
    {
        switch (Lower(name[0]))
        {
            case 'd': return Single(DurationMs(spell, OwnLevel) * double(Thousandth));
            case 'h': return static_cast<double>(Signed(spell.ProcChance));
            case 'n': return static_cast<double>(Signed(spell.ProcCharges));
            case 'u': return static_cast<double>(Signed(spell.StackAmount));
            case 'v': return static_cast<double>(Signed(spell.MaxTargetLevel));
            default:  return static_cast<double>(Signed(spell.MaxAffectedTargets));
        }
    }

    uint32 const index = CoreIndex(spell, static_cast<uint32>(name.back() - '1'));
    SpellEffectInfo const& effect = spell.Effects[index];
    if (name.size() == 3)
        return effect.BonusMultiplier;

    switch (name[0])
    {
        case 'm': return Points(spell, index, caster).Low;
        case 'M': return Points(spell, index, caster).High;
        case 'a':
        case 'A': return effect.RadiusEntry ? effect.RadiusEntry->RadiusMin : 0.0;
        case 'x':
        case 'X': return static_cast<double>(Signed(effect.ChainTarget));
        case 't':
        case 'T': return PeriodMs(spell, index);
        case 'b':
        case 'B': return effect.PointsPerComboPoint;
        case 'e':
        case 'E': return effect.ValueMultiplier;
        case 'f':
        case 'F': return effect.DamageMultiplier;
        default:  return effect.MiscValue;
    }
}

// A number of an expression: digits with at most one point. Read by hand, because strtod follows the locale.
double Number(std::string_view token)
{
    double digits = 0.0;
    double scale = 1.0;
    bool point = false;
    for (char const c : token)
    {
        if (c == '.' && !point)
        {
            point = true;
            continue;
        }

        if (!IsDigit(c))
            break;

        digits = digits * 10.0 + (c - '0');
        if (point)
            scale *= 10.0;
    }

    return Single(digits / scale);
}

// The client compiles a "${...}" to reverse polish and then runs that. Evaluating while reading gives the same,
// because it skips nothing; as there, a mistake in the form counts before anything that goes wrong with a value.
class Expression
{
public:
    Expression(std::string_view source, SpellInfo const& spell, Variables const& variables, SpellCaster const& caster)
        : _source(source), _spell(spell), _variables(variables), _caster(caster) { }

    Outcome Evaluate(double& value)
    {
        std::size_t pos = 0;
        if (!Sum(pos))
            return Outcome::Failed;

        // What stands behind a complete expression is not read, as in the client.
        value = Single(Pop());
        if (_outcome == Outcome::Value && !std::isfinite(value))
            return Outcome::Failed;

        return _outcome;
    }

private:
    // Nothing when the source has ended.
    std::string_view Token(std::size_t& pos) const
    {
        pos = SkipSpaces(_source, pos);
        if (pos >= _source.size())
            return {};

        std::size_t const start = pos++;
        if (!IsDelimiter(_source[start]))
            while (pos < _source.size() && !IsDelimiter(_source[pos]))
                ++pos;

        return _source.substr(start, pos - start);
    }

    bool Expect(char what, std::size_t& pos) const
    {
        std::string_view const token = Token(pos);
        return token.size() == 1 && token[0] == what;
    }

    // The operator behind an operand is looked at where it stands: a space in front of it ends the expression.
    bool Sum(std::size_t& pos)
    {
        if (!Product(pos))
            return false;

        for (char op = At(_source, pos); op == '+' || op == '-'; op = At(_source, pos))
        {
            ++pos;
            if (!Product(pos))
                return false;

            Binary(op);
        }

        return true;
    }

    bool Product(std::size_t& pos)
    {
        if (!Power(pos))
            return false;

        for (char op = At(_source, pos); op == '*' || op == '/' || op == '%'; op = At(_source, pos))
        {
            ++pos;
            if (!Power(pos))
                return false;

            Binary(op);
        }

        return true;
    }

    bool Power(std::size_t& pos)
    {
        if (!Operand(pos))
            return false;

        while (At(_source, pos) == '^')
        {
            ++pos;
            if (!Operand(pos))
                return false;

            Binary('^');
        }

        return true;
    }

    // False: not a form the client knows.
    bool Operand(std::size_t& pos)
    {
        std::string_view const token = Token(pos);
        if (token.empty())
            return true; // nothing is pushed: whoever needs the value finds none

        if (token == "(")
            return Sum(pos) && Expect(')', pos);

        if (token == "-")
        {
            if (!Operand(pos))
                return false;

            Result(-Pop());
            return true;
        }

        if (token[0] == '$')
            return Named(token.substr(1), pos);

        if (!IsDigit(token[0]) && token[0] != '.')
            return false;

        Push(Number(token));
        return true;
    }

    // What a "$" names: a description variable, a function with its arguments, or a value of a spell.
    bool Named(std::string_view name, std::size_t& pos)
    {
        if (At(name, 0) == '<')
        {
            Computed const* const variable = _variables.Find(name.substr(1));
            if (variable ? variable->How == Outcome::NotComputed : !_variables.Known())
                Stop(Outcome::NotComputed);

            // The client takes a name that is not defined for 0.
            Push(variable ? variable->Value : 0.0);
            return Expect('>', pos);
        }

        for (FunctionName const& function : Functions)
        {
            if (!IsWord(name, function.Name))
                continue;

            if (!Expect('(', pos) || !Sum(pos))
                return false;

            for (std::size_t i = 1; i < function.Arguments; ++i)
                if (!Expect(',', pos) || !Sum(pos))
                    return false;

            Call(function);
            return Expect(')', pos);
        }

        // Digits in front of the name: the value is the one of that spell.
        std::size_t digits = 0;
        while (IsDigit(At(name, digits)))
            ++digits;

        uint64 const spellId = ReadDigits(name.substr(0, digits));
        name.remove_prefix(digits);
        if (IsPlayerValue(name))
        {
            Stop(Outcome::NotComputed);
            Push(0.0);
            return true;
        }

        if (!IsSpellValue(name))
            return false;

        SpellInfo const* const spell = spellId ? FindSpell(spellId) : &_spell;
        if (!spell)
            Stop(Outcome::Failed);

        Push(spell ? NamedValue(*spell, name, _caster) : 0.0);
        return true;
    }

    static bool IsWord(std::string_view name, std::string_view lowerCase)
    {
        return std::equal(name.begin(), name.end(), lowerCase.begin(), lowerCase.end(),
            [](char a, char b) { return Lower(a) == b; });
    }

    void Binary(char op)
    {
        double const right = Pop();
        double const left = Pop();
        if (op == '+')
            Result(left + right);
        else if (op == '-')
            Result(left - right);
        else if (op == '*')
            Result(left * right);
        else if (op == '^')
            Result(std::pow(left, right));
        else if (right == 0.0)
        {
            Stop(Outcome::Failed);
            Push(0.0);
        }
        else if (op == '/')
            Result(left / right);
        else
        {
            // "%" by the client's own formula.
            double const quotient = Single(left / right);
            Result(left - (quotient - std::floor(quotient)) * right);
        }
    }

    void Call(FunctionName const& function)
    {
        // The arguments come off the stack last first.
        double a[MaxArguments] = { 0.0, 0.0, 0.0 };
        for (std::size_t i = function.Arguments; i-- > 0;)
            a[i] = Pop();

        switch (function.Which)
        {
            case Function::Abs:   Result(std::fabs(a[0])); break;
            case Function::Ceil:  Result(std::ceil(a[0])); break;
            case Function::Floor: Result(std::floor(a[0])); break;
            case Function::Min:   Result(a[0] < a[1] ? a[0] : a[1]); break;
            case Function::Max:   Result(a[0] <= a[1] ? a[1] : a[0]); break;
            case Function::Gt:    Result(a[0] > a[1] ? 1.0 : 0.0); break;
            case Function::Lt:    Result(a[0] < a[1] ? 1.0 : 0.0); break;
            case Function::Gte:   Result(a[0] >= a[1] ? 1.0 : 0.0); break;
            case Function::Lte:   Result(a[0] <= a[1] ? 1.0 : 0.0); break;
            case Function::Eq:    Result(std::fabs(a[0] - a[1]) < EqualWithin ? 1.0 : 0.0); break;
            case Function::Cond:  Result(a[0] != 0.0 ? a[1] : a[2]); break;
            case Function::Clamp: Result(std::min(std::max(a[0], a[1]), a[2])); break;
        }
    }

    // Only the first thing that goes wrong counts: it is where the client's run ends.
    void Stop(Outcome why)
    {
        if (_outcome == Outcome::Value)
            _outcome = why;
    }

    void Push(double value) { _stack.push_back(value); }

    // An operand that is not there ("${2*}") leaves nothing to take.
    double Pop()
    {
        if (_stack.empty())
        {
            Stop(Outcome::Failed);
            return 0.0;
        }

        double const value = _stack.back();
        _stack.pop_back();
        return value;
    }

    // What an operator or a function gives. A result that is no number ends the run.
    void Result(double value)
    {
        value = Single(value);
        if (!std::isfinite(value))
            Stop(Outcome::Failed);

        Push(value);
    }

    std::string_view    _source;
    SpellInfo const&    _spell;
    Variables const&    _variables;
    SpellCaster const&  _caster;
    std::vector<double> _stack;
    Outcome             _outcome = Outcome::Value;
};

// ---------------------------------------------------------------------------------------------
// A text
// ---------------------------------------------------------------------------------------------

// Where a "$" that gave no value ends. What looks like the rest of the placeholder is not shown: a whole
// "<name>", or letters, digits and "/ * ;" in one run.
std::size_t BrokenEnd(std::string_view text, std::size_t start)
{
    if (At(text, start) == '<')
    {
        std::size_t const close = text.find('>', start);
        return close == std::string_view::npos ? start : close + 1;
    }

    std::size_t end = start;
    for (char c = At(text, end); IsLetter(c) || IsDigit(c) || c == '/' || c == '*' || c == ';'; c = At(text, end))
        ++end;

    return end;
}

// A word of "$l" or "$g" without the spaces around it. The client copies it as it is written; a "$" in it (no
// text has one) is therefore one that gives no value.
std::string Word(std::string_view word)
{
    word = TrimSpaces(word);
    std::string out;
    std::size_t pos = 0;
    while (pos < word.size())
    {
        std::size_t const dollar = word.find('$', pos);
        out += word.substr(pos, dollar - pos);
        if (dollar == std::string_view::npos)
            break;

        out += NotComputed;
        pos = BrokenEnd(word, dollar + 1);
    }

    return out;
}

// "$g male:female;": the client picks by the player's gender, here both words are given ("his/her"). `pos`
// stands behind the letter.
void GenderWords(std::string_view text, std::size_t& pos, std::string& piece)
{
    pos = SkipSpaces(text, pos);
    std::size_t const colon = text.find(':', pos);
    std::size_t const end = colon == std::string_view::npos ? colon : text.find(';', colon);
    if (end == std::string_view::npos)
    {
        pos = std::min(pos + 1, text.size()); // the client steps over one character here
        return;
    }

    // "$ga:b:c;" also names whose gender to take; the words are still the first two.
    std::size_t const second = text.find(':', colon + 1);
    std::size_t const femaleEnd = second != std::string_view::npos && second + 1 < end ? second : end;
    piece = Word(text.substr(pos, colon - pos)) + '/' + Word(text.substr(colon + 1, femaleEnd - colon - 1));
    pos = end + 1;
}

// One rendering: what the client remembers while it walks a text.
class Renderer
{
public:
    explicit Renderer(SpellCaster const& caster) : _caster(caster) { }

    // The description variables of the spell, from the text of its row.
    void Define(SpellInfo const& spell, std::string_view text)
    {
        std::size_t pos = text.find('$');
        while (pos < text.size())
        {
            // "$name=" and, behind the next "$", the "${...}" that gives its value or a "$?" that chooses one.
            std::size_t const nameAt = pos + 1;
            std::size_t const equals = text.find('=', nameAt);
            pos = nameAt;
            if (equals != std::string_view::npos)
            {
                std::string_view const name = text.substr(nameAt, equals - nameAt);
                std::size_t const next = text.find('$', nameAt);
                if (next == std::string_view::npos)
                    break;

                pos = next + 1;
                if (At(text, pos) == '?')
                {
                    ++pos;
                    std::string_view branch;
                    if (Branch(text, pos, branch))
                    {
                        // Of the branch only its first "${...}" counts.
                        std::size_t const dollar = branch.find('$');
                        std::size_t const open = dollar == std::string_view::npos ? dollar : branch.find('{', dollar);
                        std::size_t const close = open == std::string_view::npos ? open : branch.find('}', open);
                        std::size_t after = 0;
                        if (close != std::string_view::npos)
                            _variables.Set(name, Compute(spell, branch, open, close, after));
                    }
                }
                else if (At(text, pos) == '{')
                {
                    std::size_t const open = pos;
                    std::size_t const close = text.find('}', open);
                    if (close != std::string_view::npos)
                        _variables.Set(name, Compute(spell, text, open, close, pos));
                }
            }

            pos = text.find('$', pos);
        }
    }

    void SetVariablesUnknown() { _variables.SetUnknown(); }

    // Copies the text and hands every "$" to Placeholder.
    std::string Run(SpellInfo const& spell, std::string_view text)
    {
        std::string out;
        std::size_t pos = 0;
        while (pos < text.size())
        {
            std::size_t const dollar = text.find('$', pos);
            if (dollar == std::string_view::npos)
            {
                out += text.substr(pos);
                break;
            }

            out += text.substr(pos, dollar - pos);
            pos = dollar + 1;
            std::string piece;
            if (Placeholder(spell, text, pos, piece))
                out += piece;
            else
            {
                // The client prints the "$" and shows what follows as it is written.
                out += NotComputed;
                pos = std::max(pos, BrokenEnd(text, dollar + 1));
            }
        }

        return out;
    }

private:
    // One "$...", `pos` stands behind the "$". False: it gives no value; `pos` is then how far it was read.
    bool Placeholder(SpellInfo const& current, std::string_view text, std::size_t& pos, std::string& piece)
    {
        char const first = At(text, pos);
        if (first == '{')
        {
            std::size_t const close = text.find('}', pos);
            if (close != std::string_view::npos)
                return ExpressionPiece(current, text, pos, close, piece);
        }
        else if (first == '<')
        {
            std::size_t const close = text.find('>', pos);
            if (close != std::string_view::npos)
                return VariablePiece(text, pos, close, piece);
        }

        // "$/N;" and "$*N;": a factor for the number that follows. The client takes the next ";" wherever it
        // stands; asking for digits is the same in every text and cannot swallow one that lacks the ";".
        double factor = 1.0;
        if (first == '/' || first == '*')
        {
            std::size_t semicolon = pos + 1;
            while (semicolon - pos <= MaxFactorDigits && IsDigit(At(text, semicolon)))
                ++semicolon;

            if (semicolon > pos + 1 && At(text, semicolon) == ';')
            {
                if (uint64 const number = ReadDigits(text.substr(pos + 1, semicolon - pos - 1)))
                    factor = first == '/' ? Single(1.0 / double(number)) : double(number);

                pos = semicolon + 1;
            }
        }

        // "$12345s1": the value is the one of that spell. Only its numbers are read, never its text.
        SpellInfo const* spell = &current;
        std::size_t const idAt = pos;
        while (IsDigit(At(text, pos)))
            ++pos;

        if (pos > idAt)
        {
            spell = FindSpell(ReadDigits(text.substr(idAt, pos - idAt)));
            if (!spell)
                return false;
        }

        char const letter = At(text, pos);
        if (letter == '?')
        {
            ++pos;
            Conditional(*spell, text, pos, piece);
            return true;
        }

        if (letter == 'g' || letter == 'G')
        {
            ++pos;
            GenderWords(text, pos, piece);
            return true;
        }

        if (letter == 'l' || letter == 'L')
        {
            ++pos;
            Plural(text, pos, piece);
            return true;
        }

        // The digit behind the letter names the effect, and belongs to the placeholder for a letter that has
        // none as well ("$d1"). The client reads "4" to "9" as the first effect.
        char const digit = At(text, pos + 1);
        if (!Letter(*spell, letter, digit >= '1' && digit <= '3' ? uint32(digit - '1') : 0, factor, piece))
            return false;

        pos += digit >= '1' && digit <= '9' ? 2 : 1;
        return true;
    }

    // What a letter stands for. False: it is no placeholder (among them "c" and "p", the cost for a player).
    bool Letter(SpellInfo const& spell, char letter, uint32 place, double factor, std::string& piece)
    {
        uint32 const index = CoreIndex(spell, place);
        SpellEffectInfo const& effect = spell.Effects[index];
        switch (letter)
        {
            case 's':
            case 'S':
            case 'm':
            case 'M': piece = FormatPoints(letter, Points(spell, index, _caster), factor); break;
            case 'o':
            case 'O': piece = FormatPoints(letter, PeriodicTotal(spell, index, _caster), factor); break;
            case 'd':
            case 'D': piece = FormatDuration(DurationMs(spell, OwnLevel)); break;
            case 't':
            case 'T': piece = Period(spell, index); break;
            case 'a':
            case 'A': piece = std::to_string(Trunc(effect.RadiusEntry ? effect.RadiusEntry->RadiusMin : 0.0f)); break;
            case 'r':
            case 'R': piece = Range(spell); break;
            case 'x':
            case 'X': piece = Count(Signed(effect.ChainTarget)); break;
            case 'h':
            case 'H': piece = Count(Signed(spell.ProcChance)); break;
            case 'n':
            case 'N': piece = Count(Signed(spell.ProcCharges)); break;
            case 'u':
            case 'U': piece = Count(Signed(spell.StackAmount)); break;
            case 'i':
            case 'I': piece = Count(Signed(spell.MaxAffectedTargets)); break;
            case 'v':
            case 'V': piece = Count(Signed(spell.MaxTargetLevel)); break;
            case 'q':
            case 'Q': piece = Count(effect.MiscValue); break;
            case 'b':
            case 'B': piece = Count(Trunc(effect.PointsPerComboPoint)); break;
            case 'e':
            case 'E': piece = Fixed(effect.ValueMultiplier * factor, 1); break;
            case 'f': piece = Fixed(effect.DamageMultiplier * factor, 1); break;
            case 'F': piece = std::to_string(RoundAway(Single(effect.DamageMultiplier * factor))); break;
            // The area the player's home is in. This is the client's own text for a home it does not know.
            case 'z':
            case 'Z': piece = HomeInn; break;
            default:  return false;
        }

        return true;
    }

    // "$t". The client prints "every 0 seconds" for an effect without a period; 0 is no period.
    static std::string Period(SpellInfo const& spell, uint32 index)
    {
        int32 const period = PeriodMs(spell, index);
        return period ? FormatPeriod(period) : std::string(NotComputed);
    }

    // "$r": the range against an enemy. A "$l" behind it agrees with the range rounded up.
    std::string Range(SpellInfo const& spell)
    {
        float const range = spell.RangeEntry ? spell.RangeEntry->RangeMax[0] : 0.0f;
        SetLast(Trunc(std::ceil(range)));
        return std::to_string(Trunc(range));
    }

    // "$s", "$m", "$o" and their capitals. The sign is dropped ("reduced by 10%"). Only "S" prints a decimal for
    // a value that is not whole; "s" and "o" print the whole part, "m" and "M" one end of the range.
    std::string FormatPoints(char letter, Bounds points, double factor)
    {
        double const low = Single(std::fabs(points.Low) * factor);
        double const high = Single(std::fabs(points.High) * factor);
        WholeNumber const wholeLow = NearWhole(low);
        WholeNumber const wholeHigh = NearWhole(high);
        if (letter == 'm')
        {
            SetLast(wholeLow.Near ? wholeLow.Value : 2);
            return wholeLow.Near ? std::to_string(wholeLow.Value) : Fixed(low, 1);
        }

        SetLast(wholeHigh.Near ? wholeHigh.Value : 2);
        if (letter == 'M')
            return wholeHigh.Near ? std::to_string(wholeHigh.Value) : Fixed(high, 1);

        // Compared with the sign: -10 to 10 is a range.
        if (points.Low == points.High)
            return wholeLow.Near || letter != 'S' ? std::to_string(wholeLow.Value) : Fixed(low, 1);

        if (wholeLow.Near && wholeHigh.Near)
            return Acore::StringFormat("{} to {}", wholeLow.Value, wholeHigh.Value);

        if (letter == 'S')
            return Acore::StringFormat("{} to {}", Fixed(low, 1), Fixed(high, 1));

        return Acore::StringFormat("{} to {}", Trunc(low), wholeHigh.Near ? wholeHigh.Value : Trunc(high) + 1);
    }

    // "${...}" from its "{" to its "}", with ".N" behind it for N decimals. `after`: where the text goes on.
    Computed Compute(SpellInfo const& spell, std::string_view text, std::size_t open, std::size_t close,
        std::size_t& after) const
    {
        std::string_view const source = text.substr(open + 1, close - open - 1).substr(0, MaxExpressionBytes);
        after = close + 1;
        int decimals = 0;
        if (char const digit = At(text, after + 1); At(text, after) == '.' && digit >= '1' && digit <= '9')
        {
            decimals = digit - '0';
            after += 2;
        }

        Computed result;
        result.How = Expression(source, spell, _variables, _caster).Evaluate(result.Value);
        if (result.How == Outcome::Value)
        {
            result.Text = Fixed(result.Value, decimals);
            result.Whole = Trunc(std::nearbyint(result.Value)); // the client: to the nearest, a tie to even
        }

        return result;
    }

    bool ExpressionPiece(SpellInfo const& spell, std::string_view text, std::size_t& pos, std::size_t close,
        std::string& piece)
    {
        std::size_t const open = pos;
        return Show(Compute(spell, text, open, close, pos), piece);
    }

    // "$<name>"; `pos` stands at the "<" and stays there for a name that is not defined.
    bool VariablePiece(std::string_view text, std::size_t& pos, std::size_t close, std::string& piece)
    {
        Computed const* const variable = _variables.Find(text.substr(pos + 1, close - pos - 1));
        if (!variable)
            return false;

        pos = close + 1;
        return Show(*variable, piece);
    }

    // False for an expression the client cannot evaluate: it prints a bare "$" there.
    bool Show(Computed const& result, std::string& piece)
    {
        if (result.How == Outcome::Failed)
            return false;

        if (result.How == Outcome::NotComputed)
        {
            piece = NotComputed;
            _lastKnown = false;
            return true;
        }

        piece = result.Text;
        SetLast(result.Whole);
        return true;
    }

    // "$?": the branch that applies is rendered like any text, with the same memory. `pos` stands behind the
    // "?". A form that is not complete prints nothing, and what is left of it shows as it is written.
    void Conditional(SpellInfo const& spell, std::string_view text, std::size_t& pos, std::string& piece)
    {
        std::string_view branch;
        if (!Branch(text, pos, branch))
            return;

        if (_depth >= MaxBranchDepth)
        {
            piece = NotComputed;
            return;
        }

        ++_depth;
        piece = Run(spell, branch.substr(0, MaxBranchBytes));
        --_depth;
    }

    // "$l singular:plural;" agrees with the number printed last; behind one that was not computed the plural
    // stands. `pos` stands behind the letter. Without a ";" nothing is read and the words show as they are.
    void Plural(std::string_view text, std::size_t& pos, std::string& piece) const
    {
        pos = SkipSpaces(text, pos);
        std::size_t const end = text.find(';', pos);
        if (end == std::string_view::npos)
            return;

        std::string_view words = text.substr(pos, end - pos);
        pos = end + 1;
        std::size_t const colon = words.find(':');
        if (_lastKnown && _last == 1)
            piece = Word(words.substr(0, colon));
        else if (colon != std::string_view::npos)
        {
            words.remove_prefix(colon + 1);
            piece = Word(words.substr(0, words.find(':')));
        }
    }

    // A whole number that a "$l" behind it agrees with.
    std::string Count(int64 value)
    {
        SetLast(value);
        return std::to_string(value);
    }

    void SetLast(int64 value)
    {
        _last = value;
        _lastKnown = true;
    }

    SpellCaster _caster;
    Variables   _variables;
    int64       _last = 0;         // the number a following "$l" agrees with
    bool        _lastKnown = true; // false behind a value that was not computed
    uint32      _depth = 0;        // "$?" branches being rendered
};

bool IsHex(char c) { return IsDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

// How long the colour code of the client is that starts here ("|cAARRGGBB" or "|r"); 0 when none does.
std::size_t ColourCode(std::string_view text, std::size_t pos)
{
    if (At(text, pos) != '|')
        return 0;

    char const kind = Lower(At(text, pos + 1));
    if (kind == 'r')
        return 2;

    if (kind != 'c')
        return 0;

    std::string_view const digits = text.substr(pos + 2, 8);
    return digits.size() == 8 && std::all_of(digits.begin(), digits.end(), IsHex) ? 10 : 0;
}

// The finished text on one line: the colour codes go, and a run of line breaks becomes one space, or nothing at
// either end of the text.
std::string Clean(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    bool lineBreak = false;
    std::size_t pos = 0;
    while (pos < text.size())
    {
        if (std::size_t const code = ColourCode(text, pos))
        {
            pos += code;
            continue;
        }

        char const c = text[pos++];
        if (c == '\r' || c == '\n')
        {
            lineBreak = !out.empty();
            continue;
        }

        if (lineBreak)
            out += ' ';

        lineBreak = false;
        out += c;
    }

    return out;
}

std::string Render(uint32 spellId, bool auraText, SpellCaster const& caster)
{
    TextStore const& store = Texts();
    auto const texts = store.Spells.find(spellId);
    if (texts == store.Spells.end())
        return {};

    // The numbers are the server's: without the spell there is nothing to fill the text with.
    std::string const& raw = auraText ? texts->second.AuraText : texts->second.Description;
    SpellInfo const* const spell = sSpellMgr->GetSpellInfo(spellId);
    if (raw.empty() || !spell)
        return {};

    Renderer renderer(caster);
    if (uint32 const row = texts->second.VariablesId)
    {
        // A row the file does not have defines nothing, for the client as well; a file that was not read leaves
        // the variables unknown.
        auto const definitions = store.VariableRows.find(row);
        if (definitions != store.VariableRows.end())
            renderer.Define(*spell, definitions->second);
        else if (store.VariableRows.empty())
            renderer.SetVariablesUnknown();
    }

    return Clean(renderer.Run(*spell, raw));
}
}

int32 LevelsGrown(uint32 spellId, uint32 casterLevel)
{
    SpellInfo const* const spell = casterLevel ? sSpellMgr->GetSpellInfo(spellId) : nullptr;
    if (!spell)
        return 0;

    uint32 const level = spell->MaxLevel && casterLevel > spell->MaxLevel ? spell->MaxLevel
        : std::max(casterLevel, spell->BaseLevel);
    return static_cast<int32>(level) - static_cast<int32>(std::max(spell->BaseLevel, spell->SpellLevel));
}

std::size_t LoadSpellTexts()
{
    TextStore& store = Texts();
    store.Spells.clear();
    store.VariableRows.clear();
    store.ClientSpells.clear();
    store.Swapped.clear();

    std::string const folder = sWorld->GetDataPath() + "dbc/";
    DbcFile spells;
    std::string const unusable = ReadDbc(folder + "Spell.dbc", SpellFields, spells);
    if (!unusable.empty())
    {
        LOG_ERROR("module.aicompanion", "mod-ai-companion: {}Spell.dbc {}: no spell has a text", folder, unusable);
        return 0;
    }

    // The column of the language the core itself takes its names from.
    uint32 const locale = sWorld->GetDefaultDbcLocale();
    for (uint32 record = 0; record < spells.Records; ++record)
    {
        uint32 const spellId = spells.Field(record, SpellIdField);
        store.ClientSpells.insert(spellId);
        if (SpellInfo const* const info = sSpellMgr->GetSpellInfo(spellId))
        {
            auto const same = [&](uint32 inFile, uint32 inCore)
            {
                return spells.Field(record, SpellEffectField + inFile) == info->Effects[inCore].Effect
                    && spells.Field(record, SpellEffectAuraField + inFile) == info->Effects[inCore].ApplyAuraName;
            };
            for (uint32 first = 0; first < MAX_SPELL_EFFECTS; ++first)
                for (uint32 second = first + 1; second < MAX_SPELL_EFFECTS; ++second)
                    if (!same(first, first) && !same(second, second) && same(first, second) && same(second, first))
                        store.Swapped[spellId] = { first, second };
        }

        std::string_view const description = spells.Text(record, SpellDescriptionField + locale);
        std::string_view const auraText = spells.Text(record, SpellAuraTextField + locale);
        if (description.empty() && auraText.empty())
            continue;

        SpellTexts& texts = store.Spells[spellId];
        texts.Description = description;
        texts.AuraText = auraText;
        texts.VariablesId = spells.Field(record, SpellVariablesField);
    }

    // Without this file the texts still load; what a "$<name>" stands for is then not computed.
    DbcFile variables;
    std::string const missing = ReadDbc(folder + "SpellDescriptionVariables.dbc", VariablesFields, variables);
    if (!missing.empty())
        LOG_ERROR("module.aicompanion", "mod-ai-companion: {}SpellDescriptionVariables.dbc {}: the description "
            "variables of spell texts are not computed", folder, missing);
    else
        for (uint32 record = 0; record < variables.Records; ++record)
            store.VariableRows[variables.Field(record, VariablesIdField)] = variables.Text(record, VariablesTextField);

    LOG_INFO("module.aicompanion", "mod-ai-companion: {} spells have a description or an aura text",
        store.Spells.size());
    return store.Spells.size();
}

void EachClientRow(std::string const& file, uint32 fields, std::function<void(
    std::function<uint32(uint32)> const& number, std::function<std::string(uint32)> const& text)> const& read)
{
    std::string const path = sWorld->GetDataPath() + "dbc/" + file;
    DbcFile rows;
    if (std::string const unusable = ReadDbc(path, fields, rows); !unusable.empty())
    {
        LOG_ERROR("module.aicompanion", "mod-ai-companion: {} {}: the lookups do without it", path, unusable);
        return;
    }

    for (uint32 record = 0; record < rows.Records; ++record)
        read([&rows, record](uint32 field) { return rows.Field(record, field); },
            [&rows, record](uint32 field) { return std::string(rows.Text(record, field)); });
}

std::string SpellDescription(uint32 spellId, SpellCaster const& caster)
{
    return Render(spellId, false, caster);
}

std::string SpellAuraText(uint32 spellId)
{
    return Render(spellId, true, {});
}

std::string WithoutUnknown(std::string text)
{
    constexpr std::size_t None = std::string::npos;
    constexpr std::string_view Units[] = { "sec", "min", "hour", "yard", "yd" };
    for (std::size_t at = text.find(NotComputed); at != None; at = text.find(NotComputed, at))
    {
        // The two ends of a range ("X-X", "X to X") are one value.
        std::size_t end = at + NotComputed.size();
        if (std::size_t const second = text.find(NotComputed, end); second != None && second - end <= 4)
            end = second + NotComputed.size();

        // "... per combo point: 1 point : X damage 2 points: ...": such a list closes its text and says nothing now.
        std::size_t const before = at ? text.find_last_not_of(' ', at - 1) : None;
        std::size_t const head = before != None && before && text[before] == ':'
            ? text.find_last_of(".:", before - 1) : None;
        if (head != None)
            return text.substr(0, head) + ".";

        if (At(text, end) == '%')
            ++end;

        std::string_view const rest = std::string_view(text).substr(end);
        bool const counts = At(rest, 0) == ' ' && IsLetter(At(rest, 1)); // "X Fire damage"
        std::size_t const space = at > 1 ? text.rfind(' ', at - 2) : None;
        std::size_t const word = space == None ? 0 : space + 1; // the one in front of the value
        if (counts && std::any_of(std::begin(Units), std::end(Units),
                [&rest](std::string_view unit) { return rest.substr(1).starts_with(unit); }))
            text.replace(at, end - at, "?"); // "every sec" would be a wrong number
        else if (rest.starts_with(" (") || rest.starts_with(" of "))
            text.replace(at, end - at, "part"); // "plus an additional part (based on weapon damage)"
        else if (counts && std::string_view(text).substr(word, at - word) != "by ")
            text.erase(at, end + 1 - at);
        else
        {
            // Nothing is left for the word in front to lead to: "increases your energy by X.", "plus ammo, plus X."
            at = word ? word - 1 : 0;
            if (at && text[at - 1] == ',')
                --at;

            text.erase(at, end - at);
        }
    }

    return text;
}
}
