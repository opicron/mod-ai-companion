/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef MOD_AI_COMPANION_NAMES_H
#define MOD_AI_COMPANION_NAMES_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Finding a thing by its name, also by a name that is misspelled, cut short or written without its spaces. One
// index holds the names of one kind of thing (items, quests, NPCs ...); it is filled once and only read after
// that. Plain string work with no game state: what a name stands for, and which of several things with one name
// is meant, is for the caller, who knows the game.
//
// There is no list of words to skip and no table of likely mistakes. A name is close to another by the
// three-letter slices the two share. The one word that is known here is the article at the start of a name:
// "the" in front of more words counts on neither side.
namespace AICompanion
{
// A query is cut to this many bytes. The longest stored name has 76.
constexpr std::size_t MaxNameQueryBytes = 80;
// With fewer letters and digits than this nothing is searched.
constexpr std::size_t MinNameLetters = 3;
// With fewer letters and digits than this a name has to match as written: none is taken for being close.
constexpr std::size_t MinCloseLetters = 4;

// A name in the form everything here compares: ASCII lower case, apostrophes dropped, every run of other bytes
// that are no letter or digit one space, none at either end. "Sun-Cured Gloves" is "sun cured gloves", "Sha'tar"
// is "shatar", "Wanted:  "Hogger"" is "wanted hogger".
std::string NormalName(std::string_view text);

// The three-letter slices of a name, each once and sorted: taken from the words of its normal form, every word
// with its two edges marked ("^he", "hea" ... "on$").
std::vector<std::uint32_t> NameSlices(std::string_view name);

// How close two names are by their slices, from 0 to 1: twice what they share over what both have. "health
// potion" stands at 0.72 to "Healing Potion" and at 0.55 to "Mana Potion". No word is looked up in a list.
float SliceScore(std::vector<std::uint32_t> const& name, std::vector<std::uint32_t> const& query);

// How a name answers a query, best first.
enum class NameTier : std::uint8_t
{
    Exact,  // the same name: spaces, and a leading "the" on either side, do not count
    Prefix, // the name starts with the query, word for word, where the query's last word may be cut short and a
            // leading "the" on either side does not count. Spaces count here: "yannis" starts no "Yanni Stoutheart"
    Words,  // every word of the query occurs in the name: one of three letters or more anywhere inside a word of
            // the name, a shorter one as a word of its own (told by its two edge slices: a name with one word that
            // starts with it and another that ends with it passes too)
    Close   // none of these, but the two share enough slices: a score of 0.25 or more
};

struct NameHit
{
    std::uint32_t Name = 0;                 // the number of the name in its index, for Ids and Text
    NameTier      Tier = NameTier::Close;
    float         Score = 0.0f;             // SliceScore of the name and the query; a close name that the query is
                                            // with two neighbouring letters the other way round scores as the
                                            // name itself, sharing all the slices it can
    std::uint16_t Shared = 0;               // the slices both have, and
    std::uint16_t Slices = 0;               // the slices of the name: Score is 2 x Shared / (Slices + the query's)
};

struct NameFound
{
    std::vector<NameHit> Hits;  // best first, at most as many as asked for: by tier, then by score, then the
                                // shorter name. The names that are merely close stand behind those that match
                                // as written, so a name one letter off is in view beside one that starts alike
    std::size_t Total = 0;      // how many names answer the query in all, whatever their tier, and
    std::array<std::size_t, 4> InTier{};    // how many of them in each tier, in the order of NameTier
    bool        Clear = false;  // the first hit (with every other Exact one beside it) is the name that was meant

    // How many names match as written (Exact, Prefix or Words): what a list "8 of 46" counts. The rest are Close.
    std::size_t Written() const { return Total - InTier[static_cast<std::size_t>(NameTier::Close)]; }
};

// A name as it was asked for, taken apart once so that several indexes can be searched with it.
class NameQuery
{
public:
    explicit NameQuery(std::string_view text);

    // Whether there is something to search for: at least MinNameLetters letters and digits, and not digits alone
    // (a bare number is an id, and a name never stands in for one).
    bool Searchable() const { return _letters >= MinNameLetters && !_digitsOnly; }

    // The normal form of what was asked, after the cut to MaxNameQueryBytes.
    std::string const& Normal() const { return _normal; }

    // How many slices it has.
    std::size_t Slices() const { return _slices.size(); }

private:
    friend class NameIndex;

    struct Slice
    {
        std::uint32_t Code = 0;
        bool          Needed = false;   // a name has to hold it to count as holding the query's words
    };

    std::string              _normal;
    std::string              _joined;       // the normal form without its spaces
    std::size_t              _article = 0;  // the length of "the ", "a " or "an " in front of more words
    std::vector<std::string> _longWords;    // the words of four letters and more: their slices alone do not prove
                                            // that a name holds the word in one piece
    std::vector<Slice>       _slices;       // each once, sorted by code
    std::size_t              _needed = 0;   // how many of them are needed
    std::size_t              _letters = 0;
    bool                     _digitsOnly = true;
};

// The names of one kind of thing.
class NameIndex
{
public:
    // Takes one name of a thing. Several things may carry one name, and a thing may be added under several
    // names. A name without a letter or digit is not kept.
    void Add(std::uint32_t id, std::string_view name);

    // Sorts and packs what was added. Called once, after the last Add: an index that is not sealed finds nothing,
    // and a sealed one takes no further names. From here on the index is only read, so any thread may search it
    // (a search keeps its working memory per thread). To take in names that changed, fill a new index and put it
    // in the place of this one.
    void Seal();

    // The names that answer a query, at most `limit` of them. Nothing is found for a query that is not
    // Searchable. Whether the first hit is clearly the one meant is decided inside this kind only:
    //   an Exact name always is;
    //   a Prefix or Words name is when it is the only name of the kind that matches as written: one name that
    //   starts with the query is not taken beside names that hold its words, and a close name takes nothing away;
    //   a Close name, which decides only when no name matches as written, is at a score of 0.5 or more that
    //   stands 0.1 or more above the next close name of the kind, leaving out the names that are that name with
    //   more words of which the query has no slice, as long as that name accounts for every word of the query.
    // FindAcross adds what the other kinds have to say about it.
    NameFound Find(std::string_view query, std::size_t limit) const;
    NameFound Find(NameQuery const& query, std::size_t limit) const;

    // Only the names that are the query itself (tier Exact), without the search for anything less: a few
    // comparisons, where Find reads the lists of every slice of the query.
    NameFound FindExact(NameQuery const& query, std::size_t limit) const;

    // The things that carry a name, lowest id first; empty for a number that is no name of this index. Names that
    // differ only in case or punctuation are one name here ("Free at Last" and "Free at Last!"), so these may be
    // things of several spellings. Which of them is meant is for the caller to order by what it knows about them
    // (the spelling as typed, a creature that stands in the world before a template nobody placed).
    std::span<std::uint32_t const> Ids(std::uint32_t name) const;

    // The normal form of a name; empty for a number that is no name of this index.
    std::string_view Text(std::uint32_t name) const;

    // How many list entries Find reads for a query, which is what a search costs: for a timing line in the log.
    std::size_t Reads(NameQuery const& query) const;

    bool Sealed() const { return _sealed; }
    std::size_t Names() const { return _sliceCounts.size(); }   // distinct names
    std::size_t Things() const { return _ids.size(); }          // names with their things: the rows that were added
    std::size_t Postings() const { return _narrowLists.size() + _wideLists.size(); }    // slices of all names
    std::size_t Bytes() const;                                  // memory held, also by names not yet sealed

private:
    struct Added
    {
        std::string   Normal;
        std::uint64_t Start = 0;    // of the joined form, to sort by
        std::uint32_t Id = 0;
    };

    // One way of holding a name against a query: the query with or without its leading article, against all names
    // or against those with a leading article read without it.
    struct HeadWay
    {
        std::string_view Joined;    // what the name is, read without spaces, when it is the query
        std::string_view Normal;    // what the name begins with, spaces and all, when it starts with the query
        bool             AfterThe = false;
    };

    std::size_t JoinedCount(bool afterThe) const;
    std::uint32_t JoinedName(bool afterThe, std::size_t place) const;
    std::string_view JoinedText(bool afterThe, std::size_t place) const;
    template <typename Visit>
    std::size_t WalkWhole(HeadWay const& way, Visit&& visit) const;
    template <typename Visit>
    void WalkStarts(HeadWay const& way, std::size_t place, Visit&& visit) const;
    std::size_t HeadWays(NameQuery const& query, std::array<HeadWay, 3>& ways) const;
    std::size_t SharedSlices(std::uint32_t name, NameQuery const& query) const;
    bool ListOf(std::uint32_t slice, std::size_t& begin, std::size_t& end) const;

    std::vector<Added>         _added;          // until Seal
    bool                       _sealed = false;

    // Names are numbered in the order of their joined forms, so a name and all that start with it are neighbours.
    std::string                _text;           // the normal forms, one after the other
    std::vector<std::uint32_t> _textStarts;     // per name, where its text starts; one more entry closes the last
    std::vector<std::uint32_t> _idStarts;       // per name, where its things start in _ids; one more entry
    std::vector<std::uint32_t> _ids;
    std::vector<std::uint16_t> _sliceCounts;    // per name, how many slices it has
    std::vector<std::uint32_t> _afterThe;       // the names with a leading article, in the order of what follows

    std::vector<std::uint32_t> _sliceCodes;     // every slice some name has, sorted
    std::vector<std::uint32_t> _sliceStarts;    // per slice, where its list starts; one more entry closes the last
    // Per slice, the names that have it, in rising order: one list behind the other. In two bytes a name while
    // the kind has no more than 65,536 names, which halves what a search reads; in four bytes otherwise.
    std::vector<std::uint16_t> _narrowLists;
    std::vector<std::uint32_t> _wideLists;
};

// The best name another kind has for a query.
struct NameElsewhere
{
    std::size_t Kind = 0;   // its place in the list of indexes that was searched
    NameHit     Hit;
};

struct NameAcross
{
    NameFound                  Found;   // in the kind asked for, with Clear decided over all kinds
    bool                       ClearAlone = false;  // what the kind decides by itself, as Find does: for a name
                                        // whose kind is certain (the goal of a route can only be a flight point)
    std::vector<NameElsewhere> Other;   // the kinds that carry the exact name, or a better name than the kind asked
                                        // for has (a better tier, or a higher score in the same tier): best first
};

// Searches one kind and asks the other kinds whether its answer stands. On top of what Find decides:
//   nothing less than an Exact name is clear while another kind carries the exact name;
//   a Close name is not clear while another kind has a name that matches as written or is closer (an equally
//   close name elsewhere takes nothing away).
// `kinds` holds one index per kind in the caller's order (a null entry is skipped); `asked` is the place of the
// kind to search.
NameAcross FindAcross(std::span<NameIndex const* const> kinds, std::size_t asked, std::string_view query,
    std::size_t limit);

// A hit of a search over all kinds.
struct NameAnyHit
{
    std::size_t Kind = 0;
    NameHit     Hit;
};

struct NameAny
{
    std::vector<NameAnyHit> Hits;   // best first over all kinds, at most as many as asked for: by tier, then by
                                    // score, then in the caller's order of kinds
    std::size_t Total = 0;          // how many names of all kinds answer, and
    std::array<std::size_t, 4> InTier{};    // how many of them in each tier
    bool        Clear = false;      // the first hit is the one name meant: the only kind with the exact name, the
                                    // only name of all kinds that matches as written (Prefix or Words, as Find
                                    // reads it within a kind), or a Close name at 0.5 or more that stands 0.1 or
                                    // more above the next name of any kind
    bool        ClearName = false;  // the same for the name alone: no exact one, and what several kinds carry (a
                                    // crafted item and the spell that makes it) counts as one name
};

// Searches every kind for a name whose kind is not known.
NameAny FindAny(std::span<NameIndex const* const> kinds, std::string_view query, std::size_t limit);

// The name a question holds, word for word, for the thing a lookup was `given` another name for; empty when the
// name given stands. Whoever read the name out of the question left a word out or put one in, and only the names of
// the index tell which:
//   `given` is no name, but stands in the question only as a part of a longer one: "redemption" of a question about
//   "redemption plate", for which the closest name that holds the word is another set;
//   `given` is a name, but not the question's: it is a shorter name that the question holds with words put to it
//   that stand nowhere in the question (Great Purple Elekk for "purple elekk"), not even typed wrong, cut short or as
//   a number ("gret purple elekk", "deadly poison 9").
// Two names are often as near as that and different things (a recipe and what it makes): of the second kind only a
// name of whose things one is `alike` one of the name given is taken. With `longer`, a name given that is one and
// stands in the question gives way too, to a longer name there that holds it: Razor Hill of a question about Razor
// Hill Barracks, which is a place of its own.
std::string NameAsked(NameIndex const& names, std::string_view question, std::string_view given,
    std::function<bool(std::uint32_t given, std::uint32_t asked)> const& alike, bool longer = false);

// Runs the built-in checks of the functions above, in the manner of RunSelfTests. Returns one line per failure;
// `passed` receives the number of checks that held.
std::vector<std::string> RunNameSelfTests(std::size_t& passed);
}

#endif
