/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "AICompanionNames.h"

#include <algorithm>
#include <initializer_list>
#include <utility>

namespace AICompanion
{
namespace
{
// The length of the article that does not count at the start of a name, with its space, as it stands in a normal form
// in front of more words; 0 without one.
std::size_t LeadingArticle(std::string_view normal)
{
    for (std::string_view const article : { "the ", "a ", "an " })
        if (normal.size() > article.size() && normal.starts_with(article))
            return article.size();

    return 0;
}

// A name's count of the slices it shares with a query fits a byte: a query has at most MaxNameQueryBytes slices.
constexpr std::uint8_t Taken = 0xFF;    // in place of a count: the name already has its tier
constexpr std::uint8_t Never = 0xFF;    // a count no name comes to
static_assert(MaxNameQueryBytes < Taken);
// Names are numbered; with no more of them than this the slice lists hold numbers of two bytes.
constexpr std::size_t NarrowNames = 0x10000;

// The lower-case letter or the digit a byte stands for, 0 for any other byte. ASCII whatever the locale is: a
// name has to read the same on every server.
char NameLetter(char c)
{
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
        return c;

    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : '\0';
}

// Calls visit(word) for every word of a normal form.
template <typename Visit>
void EachWord(std::string_view normal, Visit&& visit)
{
    for (std::size_t start = 0; start < normal.size();)
    {
        std::size_t const end = std::min(normal.find(' ', start), normal.size());
        visit(normal.substr(start, end - start));
        start = end + 1;
    }
}

// Calls add(slice) for every three-letter slice of a word with its edges marked: "ore" gives "^or", "ore", "re$".
template <typename Add>
void WordSlices(std::string_view word, Add&& add)
{
    auto const marked = [word](std::size_t i) -> std::uint32_t
    {
        return static_cast<unsigned char>(i == 0 ? '^' : i > word.size() ? '$' : word[i - 1]);
    };
    for (std::size_t i = 0; i < word.size(); ++i)
        add(marked(i) << 16 | marked(i + 1) << 8 | marked(i + 2));
}

// Whether a slice holds an edge mark, which says where in a word it lies. A slice without one lies inside.
bool IsEdgeSlice(std::uint32_t slice)
{
    return (slice >> 16) == '^' || (slice & 0xFF) == '$';
}

// Puts the slices of a normal form into `slices`, each once and sorted.
void SlicesOfNormal(std::string_view normal, std::vector<std::uint32_t>& slices)
{
    slices.clear();
    EachWord(normal, [&slices](std::string_view word)
    {
        WordSlices(word, [&slices](std::uint32_t slice) { slices.push_back(slice); });
    });
    std::sort(slices.begin(), slices.end());
    slices.erase(std::unique(slices.begin(), slices.end()), slices.end());
}

// A slice as a small number that keeps the order of slices: each of its three bytes is one of 38 ('$', a digit,
// '^' or a letter, in the order of their codes), so every slice has a place among 38 x 38 x 38. A place, and
// the number of slices one name has, fit two bytes.
constexpr std::size_t SlicePlaces = 38 * 38 * 38;
static_assert(SlicePlaces <= 0xFFFF);

std::size_t SlicePlace(std::uint32_t slice)
{
    auto const rank = [](std::uint32_t byte) -> std::size_t
    {
        return byte == '$' ? 0 : byte <= '9' ? byte - '0' + 1 : byte == '^' ? 11 : byte - 'a' + 12;
    };
    return (rank(slice >> 16) * 38 + rank((slice >> 8) & 0xFF)) * 38 + rank(slice & 0xFF);
}

// The first eight letters of a normal form without its spaces, as a number that orders like the text: most names
// are told apart by it, and the others by the text itself.
std::uint64_t JoinedStart(std::string_view normal)
{
    std::uint64_t start = 0;
    int shift = 56;
    for (char const c : normal)
    {
        if (c == ' ')
            continue;

        start |= std::uint64_t(static_cast<unsigned char>(c)) << shift;
        if (!shift)
            break;

        shift -= 8;
    }

    return start;
}

// The names whose count comes to a given number, written down as they get there. Every name passes a count once.
struct Noting
{
    std::uint8_t   At = Never;
    std::uint32_t* Names = nullptr;
    std::size_t    Count = 0;
};

// Adds one to the count of every name of a list and notes the names whose count comes to either of two numbers.
// Written without a branch: which names get there cannot be foreseen, and a wrong guess costs more than a write.
// The notes are worked on as copies, since a write to a count may be a write to anything as far as the compiler
// can tell.
template <typename Number>
void CountList(std::span<Number const> names, std::uint8_t* counts, Noting& first, Noting& second)
{
    Noting a = first;
    Noting b = second;
    for (Number const name : names)
    {
        std::uint8_t const count = static_cast<std::uint8_t>(counts[name] + 1);
        counts[name] = count;
        a.Names[a.Count] = name;
        a.Count += count == a.At;
        b.Names[b.Count] = name;
        b.Count += count == b.At;
    }

    first.Count = a.Count;
    second.Count = b.Count;
}

template <typename Number>
void CountList(std::span<Number const> names, std::uint8_t* counts, Noting& noting)
{
    Noting a = noting;
    for (Number const name : names)
    {
        std::uint8_t const count = static_cast<std::uint8_t>(counts[name] + 1);
        counts[name] = count;
        a.Names[a.Count] = name;
        a.Count += count == a.At;
    }

    noting.Count = a.Count;
}

// What a search writes while it runs, kept by each thread from one search to the next: the lookups run many
// times a second on the world thread, and this is nine bytes a name of the largest kind that was searched (a
// third of a megabyte for 37,000 items).
struct SearchRoom
{
    std::vector<std::uint8_t>  Counts;  // per name, how many of the query's slices it has
    std::vector<std::uint32_t> Close;   // the names that share enough slices to be worth a look
    std::vector<std::uint32_t> Held;    // the names that have every slice the query needs
};

thread_local SearchRoom Room;

// Orders two normal forms as if neither had spaces: below 0 when `a` comes first, 0 when they are the same.
int CompareJoined(std::string_view a, std::string_view b)
{
    std::size_t i = 0;
    std::size_t j = 0;
    while (true)
    {
        while (i < a.size() && a[i] == ' ')
            ++i;

        while (j < b.size() && b[j] == ' ')
            ++j;

        if (i == a.size() || j == b.size())
            return (i == a.size() ? 0 : 1) - (j == b.size() ? 0 : 1);

        if (a[i] != b[j])
            return static_cast<unsigned char>(a[i]) < static_cast<unsigned char>(b[j]) ? -1 : 1;

        ++i;
        ++j;
    }
}

enum class Head { None, Start, Whole };

// Whether a normal form, read without its spaces, is the joined text given (Whole) or goes on behind it (Start).
Head HeadOf(std::string_view normal, std::string_view joined)
{
    std::size_t matched = 0;
    for (char const c : normal)
    {
        if (c == ' ')
            continue;

        if (matched == joined.size())
            return Head::Start;

        if (c != joined[matched])
            return Head::None;

        ++matched;
    }

    return matched == joined.size() ? Head::Whole : Head::None;
}

// Whether a name holds every long word of a query in one piece. A word has no space and the name's words are
// parted by spaces, so a word that is found lies inside one word of the name.
bool HoldsWords(std::string_view normal, std::vector<std::string> const& words)
{
    for (std::string const& word : words)
        if (normal.find(word) == std::string_view::npos)
            return false;

    return true;
}

// A name on its way into a result: how many of its slices the query shares, and how long it is.
struct Ranked
{
    std::uint32_t Name = 0;
    std::uint32_t Shared = 0;
    std::uint32_t Slices = 0;
    std::uint32_t Length = 0;
};

// Scores are compared as fractions, 2 x shared / (slices + asked) with `asked` the query's slices, so that a
// score that lies exactly on a line is judged the same everywhere.
// Whether the first score is the higher one.
bool Closer(std::uint32_t shared, std::uint32_t slices, std::uint32_t otherShared, std::uint32_t otherSlices,
    std::uint32_t asked)
{
    return std::uint64_t(shared) * (otherSlices + asked) > std::uint64_t(otherShared) * (slices + asked);
}

// Whether a score is at least numerator / denominator.
bool ScoreAtLeast(std::uint32_t shared, std::uint32_t slices, std::uint32_t asked, std::uint32_t numerator,
    std::uint32_t denominator)
{
    return std::uint64_t(2) * shared * denominator >= std::uint64_t(numerator) * (slices + asked);
}

// A name is listed as close from a score of a quarter, the floor of the design: every answer of the test with
// badly mangled quest titles reaches 0.27. Random letters reach a quarter against some name too, the more often
// the shorter the names of a kind are (5 of 100 tries among quest titles, 18 of 100 among NPC names), which is
// why a close name is only listed here and taken by ClearlyAhead alone.
bool CloseEnough(std::uint32_t shared, std::uint32_t slices, std::uint32_t asked)
{
    return ScoreAtLeast(shared, slices, asked, 1, 4);
}

// A close name is the one meant at a score of a half or more that stands a tenth or more above the next name.
// `next` is null when no other name is close at all.
bool ClearlyAhead(NameHit const& first, NameHit const* next, std::uint32_t asked)
{
    if (!ScoreAtLeast(first.Shared, first.Slices, asked, 1, 2))
        return false;

    if (!next)
        return true;

    // first - next >= 1/10, with both scores brought to one denominator.
    std::int64_t const a = first.Slices + asked;
    std::int64_t const b = next->Slices + asked;
    return 20 * (first.Shared * b - next->Shared * a) >= a * b;
}

float ScoreOf(std::uint32_t shared, std::uint32_t slices, std::uint32_t asked)
{
    return slices + asked ? 2.0f * static_cast<float>(shared) / static_cast<float>(slices + asked) : 0.0f;
}

NameHit HitOf(Ranked const& name, NameTier tier, std::uint32_t asked)
{
    return { name.Name, tier, ScoreOf(name.Shared, name.Slices, asked), static_cast<std::uint16_t>(name.Shared),
             static_cast<std::uint16_t>(name.Slices) };
}

// Whether hit `a` answers better than hit `b`: the better tier, then the higher score.
bool BetterHit(NameHit const& a, NameHit const& b, std::uint32_t asked)
{
    return a.Tier != b.Tier ? a.Tier < b.Tier : Closer(a.Shared, a.Slices, b.Shared, b.Slices, asked);
}

// The best few names of one tier, best first, and how many names the tier has in all.
class BestNames
{
public:
    BestNames(std::size_t room, std::uint32_t asked) : _room(room), _asked(asked) { }

    void Offer(Ranked const& name)
    {
        ++_count;
        if (_kept.size() == _room && !Before(name, _kept.back()))
            return;

        _kept.insert(std::upper_bound(_kept.begin(), _kept.end(), name,
            [this](Ranked const& a, Ranked const& b) { return Before(a, b); }), name);
        if (_kept.size() > _room)
            _kept.pop_back();
    }

    std::vector<Ranked> const& Kept() const { return _kept; }
    std::size_t Count() const { return _count; }

private:
    // The closer name first; of two equally close the shorter one, then the one that sorts first.
    bool Before(Ranked const& a, Ranked const& b) const
    {
        if (Closer(a.Shared, a.Slices, b.Shared, b.Slices, _asked))
            return true;

        if (Closer(b.Shared, b.Slices, a.Shared, a.Slices, _asked))
            return false;

        return a.Length != b.Length ? a.Length < b.Length : a.Name < b.Name;
    }

    std::vector<Ranked> _kept;
    std::size_t         _room;
    std::size_t         _count = 0;
    std::uint32_t       _asked;
};
}

std::string NormalName(std::string_view text)
{
    std::string normal;
    normal.reserve(text.size());
    bool parted = false;    // a word has ended and the next one has not begun
    for (char const c : text)
    {
        if (char const letter = NameLetter(c))
        {
            if (parted && !normal.empty())
                normal += ' ';

            parted = false;
            normal += letter;
        }
        else if (c != '\'')
            parted = true;
    }

    return normal;
}

std::vector<std::uint32_t> NameSlices(std::string_view name)
{
    std::vector<std::uint32_t> slices;
    SlicesOfNormal(NormalName(name), slices);
    return slices;
}

float SliceScore(std::vector<std::uint32_t> const& name, std::vector<std::uint32_t> const& query)
{
    if (name.empty() || query.empty())
        return 0.0f;

    std::size_t shared = 0;
    for (std::size_t a = 0, b = 0; a < name.size() && b < query.size();)
    {
        if (name[a] == query[b])
        {
            ++shared;
            ++a;
            ++b;
        }
        else if (name[a] < query[b])
            ++a;
        else
            ++b;
    }

    return 2.0f * static_cast<float>(shared) / static_cast<float>(name.size() + query.size());
}

NameQuery::NameQuery(std::string_view text) : _normal(NormalName(text.substr(0, MaxNameQueryBytes)))
{
    EachWord(_normal, [this](std::string_view word)
    {
        _joined += word;
        _letters += word.size();
        _digitsOnly = _digitsOnly
            && std::all_of(word.begin(), word.end(), [](char c) { return c >= '0' && c <= '9'; });
        if (word.size() > 3)
            _longWords.emplace_back(word);

        // A name holds a word of three letters or more when it has the word's inner slices: they lie inside a
        // word of the name wherever the word stands in it. A shorter word has no inner slice; it counts as a
        // word of its own, which shows in both its edge slices.
        bool const whole = word.size() < 3;
        WordSlices(word, [this, whole](std::uint32_t slice)
        {
            _slices.push_back({ slice, whole || !IsEdgeSlice(slice) });
        });
    });

    _article = LeadingArticle(_normal);

    // Each slice once; one that any word needs is needed.
    std::sort(_slices.begin(), _slices.end(), [](Slice const& a, Slice const& b)
    {
        return a.Code != b.Code ? a.Code < b.Code : a.Needed && !b.Needed;
    });
    _slices.erase(std::unique(_slices.begin(), _slices.end(),
        [](Slice const& a, Slice const& b) { return a.Code == b.Code; }), _slices.end());
    _needed = static_cast<std::size_t>(std::count_if(_slices.begin(), _slices.end(),
        [](Slice const& slice) { return slice.Needed; }));
}

void NameIndex::Add(std::uint32_t id, std::string_view name)
{
    if (_sealed)
        return;

    if (std::string normal = NormalName(name); !normal.empty())
    {
        std::uint64_t const start = JoinedStart(normal);
        _added.push_back({ std::move(normal), start, id });
    }
}

void NameIndex::Seal()
{
    if (_sealed)
        return;

    _sealed = true;
    // By the joined form: "Ghoul Fang" and "Ghoulfang" become neighbours, and the names that start with some
    // text lie in one row behind it, whatever their spaces are.
    std::sort(_added.begin(), _added.end(), [](Added const& a, Added const& b)
    {
        if (a.Start != b.Start)
            return a.Start < b.Start;

        if (int const order = CompareJoined(a.Normal, b.Normal))
            return order < 0;

        return a.Normal != b.Normal ? a.Normal < b.Normal : a.Id < b.Id;
    });

    // Equal names are neighbours now and each is kept once: how many there are and how long their text is, so
    // that nothing is set aside for the rows that repeat a name.
    std::size_t names = 0;
    std::size_t letters = 0;
    for (std::size_t i = 0; i < _added.size(); ++i)
        if (!i || _added[i].Normal != _added[i - 1].Normal)
        {
            ++names;
            letters += _added[i].Normal.size();
        }

    _text.reserve(letters);
    _textStarts.reserve(names + 1);
    _idStarts.reserve(names + 1);
    _ids.reserve(_added.size());
    std::string_view last;  // the name the things are being collected for
    for (Added const& added : _added)
    {
        if (_textStarts.empty() || added.Normal != last)
        {
            if (LeadingArticle(added.Normal))
                _afterThe.push_back(static_cast<std::uint32_t>(_textStarts.size()));

            _textStarts.push_back(static_cast<std::uint32_t>(_text.size()));
            _idStarts.push_back(static_cast<std::uint32_t>(_ids.size()));
            _text += added.Normal;
            last = added.Normal;
        }
        else if (_ids.back() == added.Id)
            continue;   // one thing added twice under one name

        _ids.push_back(added.Id);
    }

    _textStarts.push_back(static_cast<std::uint32_t>(_text.size()));
    _idStarts.push_back(static_cast<std::uint32_t>(_ids.size()));
    _sliceCounts.assign(names, 0); // (Text goes by it.)
    std::sort(_afterThe.begin(), _afterThe.end(), [this](std::uint32_t a, std::uint32_t b)
    {
        std::string_view const left = Text(a);
        std::string_view const right = Text(b);
        int const order = CompareJoined(left.substr(LeadingArticle(left)), right.substr(LeadingArticle(right)));
        return order ? order < 0 : a < b;
    });
    // The collected rows are given back here, before the lists are built. Swapped with an empty vector: an
    // assignment of {} empties a vector and keeps its buffer, the room of every row for as long as the index lives.
    std::vector<Added>().swap(_added);

    // Every slice with the names that have it. The slices of each name are written down by their place while
    // they are counted, so that the lists can be laid out one behind the other and then filled name by name,
    // which leaves every list in rising order of names.
    std::vector<std::uint32_t> slices;
    std::vector<std::uint32_t> listAt(SlicePlaces, 0);  // per place of a slice: how many names have it; further
                                                        // down, where the next name of its list goes
    std::vector<std::uint16_t> places;                  // the slices of every name, one name behind the other
    places.reserve(letters);                            // a word has as many slices as letters
    for (std::uint32_t name = 0; name < names; ++name)
    {
        SlicesOfNormal(Text(name), slices);
        _sliceCounts[name] = static_cast<std::uint16_t>(slices.size());
        for (std::uint32_t const slice : slices)
        {
            std::size_t const place = SlicePlace(slice);
            if (!listAt[place]++)
                _sliceCodes.push_back(slice);

            places.push_back(static_cast<std::uint16_t>(place));
        }
    }

    std::sort(_sliceCodes.begin(), _sliceCodes.end());
    _sliceStarts.reserve(_sliceCodes.size() + 1);
    std::uint32_t end = 0;
    for (std::uint32_t const slice : _sliceCodes)
    {
        std::uint32_t& at = listAt[SlicePlace(slice)];
        std::uint32_t const count = at;
        _sliceStarts.push_back(end);
        at = end;
        end += count;
    }

    _sliceStarts.push_back(end);
    bool const narrow = names <= NarrowNames;
    if (narrow)
        _narrowLists.resize(end);
    else
        _wideLists.resize(end);

    std::size_t next = 0;   // in places
    for (std::uint32_t name = 0; name < names; ++name)
        for (std::size_t const behind = next + _sliceCounts[name]; next < behind; ++next)
        {
            std::uint32_t const at = listAt[places[next]]++;
            if (narrow)
                _narrowLists[at] = static_cast<std::uint16_t>(name);
            else
                _wideLists[at] = name;
        }

    // What grew one entry at a time, or was sized for every row, is cut to what it holds.
    for (std::vector<std::uint32_t>* list : { &_ids, &_afterThe, &_sliceCodes })
        list->shrink_to_fit();
}

std::span<std::uint32_t const> NameIndex::Ids(std::uint32_t name) const
{
    if (name >= Names())
        return {};

    return { _ids.data() + _idStarts[name], _idStarts[name + 1] - _idStarts[name] };
}

std::string_view NameIndex::Text(std::uint32_t name) const
{
    // Compared as it stands: "name + 1" would be 0 for the largest number, which a caller may well keep for "no
    // name".
    if (name >= Names())
        return {};

    return std::string_view(_text).substr(_textStarts[name], _textStarts[name + 1] - _textStarts[name]);
}

// Everything the index has set aside, used or not: the capacity of every member. Before Seal that is the rows
// collected so far (a short text lies inside its row and is counted with it a second time).
std::size_t NameIndex::Bytes() const
{
    std::size_t bytes = sizeof(*this) + _text.capacity() + _added.capacity() * sizeof(Added)
        + (_sliceCounts.capacity() + _narrowLists.capacity()) * sizeof(std::uint16_t);
    for (Added const& added : _added)
        bytes += added.Normal.capacity();

    for (std::vector<std::uint32_t> const* list :
        { &_textStarts, &_idStarts, &_ids, &_afterThe, &_sliceCodes, &_sliceStarts, &_wideLists })
        bytes += list->capacity() * sizeof(std::uint32_t);

    return bytes;
}

// Where the list of a slice lies: from `begin` up to `end` in the lists. False when no name has the slice.
bool NameIndex::ListOf(std::uint32_t slice, std::size_t& begin, std::size_t& end) const
{
    auto const code = std::lower_bound(_sliceCodes.begin(), _sliceCodes.end(), slice);
    if (code == _sliceCodes.end() || *code != slice)
        return false;

    std::size_t const at = static_cast<std::size_t>(code - _sliceCodes.begin());
    begin = _sliceStarts[at];
    end = _sliceStarts[at + 1];
    return true;
}

std::size_t NameIndex::Reads(NameQuery const& query) const
{
    std::size_t reads = 0;
    std::size_t begin = 0;
    std::size_t end = 0;
    if (query.Searchable())
        for (NameQuery::Slice const& slice : query._slices)
            if (ListOf(slice.Code, begin, end))
                reads += end - begin;

    return reads;
}

// The names in the order of their joined forms, or with `afterThe` those with a leading article in the order of
// what follows it: how many there are, and the name and the text to compare at a place.
std::size_t NameIndex::JoinedCount(bool afterThe) const
{
    return afterThe ? _afterThe.size() : Names();
}

std::uint32_t NameIndex::JoinedName(bool afterThe, std::size_t place) const
{
    return afterThe ? _afterThe[place] : static_cast<std::uint32_t>(place);
}

std::string_view NameIndex::JoinedText(bool afterThe, std::size_t place) const
{
    std::string_view const text = Text(JoinedName(afterThe, place));
    return text.substr(afterThe ? LeadingArticle(text) : 0);
}

// Calls visit(name) for every name that is the query of a way, read without spaces, and returns the place behind
// them: where the names that go on behind that text begin. A name that is the text comes before all that start
// with it.
template <typename Visit>
std::size_t NameIndex::WalkWhole(HeadWay const& way, Visit&& visit) const
{
    std::size_t const count = JoinedCount(way.AfterThe);
    std::size_t place = 0;
    for (std::size_t high = count; place < high;)
    {
        std::size_t const middle = place + (high - place) / 2;
        if (CompareJoined(JoinedText(way.AfterThe, middle), way.Joined) < 0)
            place = middle + 1;
        else
            high = middle;
    }

    for (; place < count && HeadOf(JoinedText(way.AfterThe, place), way.Joined) == Head::Whole; ++place)
        visit(JoinedName(way.AfterThe, place));

    return place;
}

// Calls visit(name) for every name from `place` on that starts with the query of a way. The names that go on
// behind the query's letters lie in one row; of those a name starts with the query when its text begins with the
// query's, spaces and all. Without that test "yannis" would start "Yanni Stoutheart" and "inns" "Inn (snow)": the
// plural of a name would be taken for another, longer name.
template <typename Visit>
void NameIndex::WalkStarts(HeadWay const& way, std::size_t place, Visit&& visit) const
{
    for (std::size_t const count = JoinedCount(way.AfterThe); place < count; ++place)
    {
        std::string_view const text = JoinedText(way.AfterThe, place);
        if (HeadOf(text, way.Joined) != Head::Start)
            break;

        if (text.starts_with(way.Normal))
            visit(JoinedName(way.AfterThe, place));
    }
}

// The ways a name can be the query or begin with it, where a leading article counts on neither side ("barrens" is
// The Barrens, "the deadmines" is Deadmines): every name against the query, the names with a leading article read
// without it, and every name against the query without its own. The same one on both sides needs no way of its own,
// since both then begin alike. Returns how many of the three there are.
std::size_t NameIndex::HeadWays(NameQuery const& query, std::array<HeadWay, 3>& ways) const
{
    std::string_view const joined = query._joined;
    std::string_view const normal = query._normal;
    ways[0] = { joined, normal, false };
    ways[1] = { joined, normal, true };
    if (!query._article)
        return 2;

    ways[2] = { joined.substr(query._article - 1), normal.substr(query._article), false };
    return 3;
}

// How many slices of a name the query has, worked out from the name's text: for the few names that are judged
// without reading the slice lists.
std::size_t NameIndex::SharedSlices(std::uint32_t name, NameQuery const& query) const
{
    std::vector<std::uint32_t> slices;
    SlicesOfNormal(Text(name), slices);
    std::size_t shared = 0;
    for (std::uint32_t const slice : slices)
    {
        auto const found = std::lower_bound(query._slices.begin(), query._slices.end(), slice,
            [](NameQuery::Slice const& asked, std::uint32_t code) { return asked.Code < code; });
        if (found != query._slices.end() && found->Code == slice)
            ++shared;
    }

    return shared;
}

NameFound NameIndex::Find(std::string_view query, std::size_t limit) const
{
    return Find(NameQuery(query), limit);
}

namespace
{
// Whether two normal forms are the same but for two neighbouring letters the other way round ("faer" and "fear").
bool SwappedPair(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
        return false;

    std::size_t const at = static_cast<std::size_t>(std::mismatch(a.begin(), a.end(), b.begin()).first - a.begin());
    return at + 1 < a.size() && a[at] == b[at + 1] && a[at + 1] == b[at] && a[at] != ' ' && a[at + 1] != ' '
        && a.substr(at + 2) == b.substr(at + 2);
}

// Whether a normal form is another one with more words to it: "raw longjaw mud snapper" holds "longjaw mud snapper".
bool HoldsWhole(std::string_view name, std::string_view part)
{
    for (std::size_t at = name.find(part); name.size() > part.size() && at != std::string_view::npos;
         at = name.find(part, at + 1))
        if ((!at || name[at - 1] == ' ') && (at + part.size() == name.size() || name[at + part.size()] == ' '))
            return true;

    return false;
}

// Whether a name accounts for every word of a query: it has as many words or more, or each word of the query has a
// slice of it. A word beyond the name's that shares none may be a word of a longer name typed wrong: "te tome of
// divinity" is The Tome of Divinity as much as Tome of Divinity, "stormwind o" Stormwind Ho! as much as Stormwind.
bool AccountsForWords(std::string_view name, std::string_view query)
{
    std::size_t nameWords = 0;
    std::size_t queryWords = 0;
    EachWord(name, [&nameWords](std::string_view) { ++nameWords; });
    EachWord(query, [&queryWords](std::string_view) { ++queryWords; });
    if (queryWords <= nameWords)
        return true;

    std::vector<std::uint32_t> slices;
    SlicesOfNormal(name, slices);
    bool every = true;
    EachWord(query, [&slices, &every](std::string_view word)
    {
        bool shares = false;
        WordSlices(word, [&slices, &shares](std::uint32_t slice)
        {
            shares = shares || std::binary_search(slices.begin(), slices.end(), slice);
        });
        every = every && shares;
    });
    return every;
}
}

NameFound NameIndex::Find(NameQuery const& query, std::size_t limit) const
{
    NameFound found;
    if (!_sealed || !limit || !query.Searchable() || !Names())
        return found;

    SearchRoom& room = Room;
    room.Counts.assign(Names(), 0);
    for (std::vector<std::uint32_t>* names : { &room.Close, &room.Held })
        if (names->size() <= Names())
            names->resize(Names() + 1);

    std::uint8_t* const counts = room.Counts.data();
    std::uint32_t const asked = static_cast<std::uint32_t>(query._slices.size());
    bool const closeCounts = query._letters >= MinCloseLetters;

    // The lists of the query's slices in this kind. No name holds the query's words when a needed slice has no
    // list here. Otherwise the shortest needed list is kept for last among the needed ones: a name of that list
    // whose count then stands at the number of needed slices has every one of them.
    struct List
    {
        std::size_t Begin = 0;
        std::size_t End = 0;
        bool        Needed = false;
    };
    List lists[MaxNameQueryBytes];
    std::size_t listCount = 0;
    std::size_t shortest = MaxNameQueryBytes;   // place of the shortest needed list; none while it is this
    bool neededMissing = false;
    for (NameQuery::Slice const& slice : query._slices)
    {
        List list{ 0, 0, slice.Needed };
        if (!ListOf(slice.Code, list.Begin, list.End))
        {
            neededMissing = neededMissing || slice.Needed;
            continue;
        }

        if (slice.Needed && (shortest == MaxNameQueryBytes
                || list.End - list.Begin < lists[shortest].End - lists[shortest].Begin))
            shortest = listCount;

        lists[listCount++] = list;
    }

    if (neededMissing)
        shortest = MaxNameQueryBytes;

    // One pass over every list counts, for every name, how many of the query's slices it has. A name is worth a
    // look as a close one once it shares a seventh of the query's slices: a name of n slices is close from
    // (n + asked) / 8 shared, and it has at least the slices it shares.
    Noting close{ closeCounts ? static_cast<std::uint8_t>((asked + 6) / 7) : Never, room.Close.data(), 0 };
    Noting held{ static_cast<std::uint8_t>(query._needed), room.Held.data(), 0 };
    auto const count = [this, counts, &close](List const& list)
    {
        if (_wideLists.empty())
            CountList<std::uint16_t>({ _narrowLists.data() + list.Begin, list.End - list.Begin }, counts, close);
        else
            CountList<std::uint32_t>({ _wideLists.data() + list.Begin, list.End - list.Begin }, counts, close);
    };
    for (std::size_t i = 0; i < listCount; ++i)
        if (lists[i].Needed && i != shortest)
            count(lists[i]);

    if (shortest != MaxNameQueryBytes)
    {
        List const& list = lists[shortest];
        if (_wideLists.empty())
            CountList<std::uint16_t>({ _narrowLists.data() + list.Begin, list.End - list.Begin }, counts, close, held);
        else
            CountList<std::uint32_t>({ _wideLists.data() + list.Begin, list.End - list.Begin }, counts, close, held);
    }

    for (std::size_t i = 0; i < listCount; ++i)
        if (!lists[i].Needed)
            count(lists[i]);

    auto const ranked = [this, counts](std::uint32_t name)
    {
        return Ranked{ name, counts[name], _sliceCounts[name], _textStarts[name + 1] - _textStarts[name] };
    };

    // Exact and Prefix come from the order of the names, not from the slices: a name that is the query without
    // its spaces need not share a slice with it ("dehta" and "D.E.H.T.A."). All exact names are taken before any
    // that merely starts with the query, since one way can call a name exact that another way calls a start
    // ("the" is The The without its article, and The The starts with it).
    BestNames exact(limit, asked);
    BestNames prefix(limit, asked);
    std::array<HeadWay, 3> ways;
    std::size_t behind[3];
    std::size_t const wayCount = HeadWays(query, ways);
    auto const take = [counts, &ranked](BestNames& tier)
    {
        return [counts, &ranked, &tier](std::uint32_t name)
        {
            if (counts[name] == Taken)
                return;

            tier.Offer(ranked(name));
            counts[name] = Taken;
        };
    };
    for (std::size_t way = 0; way < wayCount; ++way)
        behind[way] = WalkWhole(ways[way], take(exact));

    for (std::size_t way = 0; way < wayCount; ++way)
        WalkStarts(ways[way], behind[way], take(prefix));

    // Words: a name with every needed slice holds the query's short words; its text is read for the long ones.
    BestNames words(limit, asked);
    for (std::size_t i = 0; i < held.Count; ++i)
    {
        std::uint32_t const name = held.Names[i];
        if (counts[name] == Taken || !HoldsWords(Text(name), query._longWords))
            continue;

        words.Offer(ranked(name));
        counts[name] = Taken;
    }

    // Close: the names worth a look are first thinned out to those that reach the floor, again without a branch,
    // and the few that are left are put in order.
    std::size_t kept = 0;
    for (std::size_t i = 0; i < close.Count; ++i)
    {
        std::uint32_t const name = close.Names[i];
        std::uint8_t const shared = counts[name];
        close.Names[kept] = name;
        kept += (shared != Taken) & CloseEnough(shared, _sliceCounts[name], asked);
    }

    // Two neighbouring letters the other way round cost up to four slices on either side, and a short word all of
    // them ("faer" shares none with Fear): a name the query is so is one fault off, and scored as the name itself.
    auto const closeRanked = [this, &ranked, &query, asked](std::uint32_t name)
    {
        Ranked scored = ranked(name);
        if (SwappedPair(Text(name), query._normal))
            scored.Shared = std::min(scored.Slices, asked);

        return scored;
    };
    BestNames nearest(limit, asked);
    for (std::size_t i = 0; i < kept; ++i)
        nearest.Offer(closeRanked(close.Names[i]));

    // The four tiers one behind the other. The close names are listed behind the names that match as written
    // and not left out beside them: "ebon knights" starts one name (Ebon Knight's Training Dummy) and is one
    // letter off another (Ebon Knight), and whoever reads the answer has to see both.
    auto const list = [&found, limit, asked](BestNames const& tier, NameTier which)
    {
        found.InTier[static_cast<std::size_t>(which)] = tier.Count();
        found.Total += tier.Count();
        for (Ranked const& name : tier.Kept())
            if (found.Hits.size() < limit)
                found.Hits.push_back(HitOf(name, which, asked));
    };

    list(exact, NameTier::Exact);
    list(prefix, NameTier::Prefix);
    list(words, NameTier::Words);
    list(nearest, NameTier::Close);

    // Which name is meant is decided by the best tier that has a name. A name that starts with the query is the
    // one meant only as the one name of the kind that matches as written: with names behind it that hold the
    // query's words ("river": River's Heart, and every "... River") any of them may be meant, and they are listed.
    if (exact.Count())
        found.Clear = true;
    else if (prefix.Count())
        found.Clear = prefix.Count() + words.Count() == 1;
    else if (words.Count())
        found.Clear = words.Count() == 1;
    else if (!nearest.Kept().empty())
    {
        // The next name is the closest that is not the first with more words, of which the query shares no slice:
        // Raw Longjaw Mud Snapper is no other reading of "lonjaw mud snapper" than Longjaw Mud Snapper, while
        // "whep bone dust" may well be Whelp Bone Dust. Only while the first name accounts for the query's words, a
        // leading article aside. Weighed over every close name, not the few kept, so that what is clear does not hang
        // on how many names were asked for.
        Ranked const& first = nearest.Kept()[0];
        std::string_view const normal = query._normal;
        bool const accounted = AccountsForWords(Text(first.Name), normal.substr(query._article));
        Ranked next;
        bool any = false;
        for (std::size_t i = 0; i < kept; ++i)
            if (Ranked const other = closeRanked(close.Names[i]); other.Name != first.Name
                && (!any || Closer(other.Shared, other.Slices, next.Shared, next.Slices, asked))
                && !(accounted && counts[other.Name] == counts[first.Name]
                    && HoldsWhole(Text(other.Name), Text(first.Name))))
            {
                next = other;
                any = true;
            }

        NameHit const nextHit = HitOf(next, NameTier::Close, asked);
        found.Clear = ClearlyAhead(HitOf(first, NameTier::Close, asked), any ? &nextHit : nullptr, asked);
    }

    return found;
}

NameFound NameIndex::FindExact(NameQuery const& query, std::size_t limit) const
{
    NameFound found;
    if (!_sealed || !limit || !query.Searchable() || !Names())
        return found;

    std::uint32_t const asked = static_cast<std::uint32_t>(query._slices.size());
    BestNames exact(limit, asked);
    std::vector<std::uint32_t> seen;
    std::array<HeadWay, 3> ways;
    std::size_t const wayCount = HeadWays(query, ways);
    for (std::size_t way = 0; way < wayCount; ++way)
        WalkWhole(ways[way], [this, &query, &exact, &seen](std::uint32_t name)
        {
            if (std::find(seen.begin(), seen.end(), name) != seen.end())
                return;

            seen.push_back(name);
            exact.Offer({ name, static_cast<std::uint32_t>(SharedSlices(name, query)), _sliceCounts[name],
                          _textStarts[name + 1] - _textStarts[name] });
        });

    for (Ranked const& name : exact.Kept())
        found.Hits.push_back(HitOf(name, NameTier::Exact, asked));

    found.Total = exact.Count();
    found.InTier[static_cast<std::size_t>(NameTier::Exact)] = exact.Count();
    found.Clear = found.Total != 0;
    return found;
}

NameAcross FindAcross(std::span<NameIndex const* const> kinds, std::size_t asked, std::string_view text,
    std::size_t limit)
{
    NameAcross across;
    if (asked >= kinds.size() || !kinds[asked])
        return across;

    NameQuery const query(text);
    std::uint32_t const slices = static_cast<std::uint32_t>(query.Slices());
    across.Found = kinds[asked]->Find(query, limit);
    across.ClearAlone = across.Found.Clear;
    bool const any = !across.Found.Hits.empty();
    NameHit const top = any ? across.Found.Hits.front() : NameHit();    // the best name of the kind asked for
    bool const exactHere = any && top.Tier == NameTier::Exact;
    for (std::size_t kind = 0; kind < kinds.size(); ++kind)
    {
        if (kind == asked || !kinds[kind])
            continue;

        // Beside an exact name only another exact name is worth a word, which takes a few comparisons. Anything
        // less is measured against the best name of every other kind.
        NameFound const there = exactHere ? kinds[kind]->FindExact(query, 1) : kinds[kind]->Find(query, 1);
        if (there.Hits.empty())
            continue;

        NameHit const& best = there.Hits.front();
        bool const exactThere = best.Tier == NameTier::Exact;
        if (!exactThere && any && !BetterHit(best, top, slices))
            continue;

        across.Other.push_back({ kind, best });
        // The thing was most likely asked for under the wrong kind: with its exact name elsewhere nothing less
        // is taken here, and a name that is merely close gives way to any better one.
        if (!exactHere && (exactThere || top.Tier == NameTier::Close))
            across.Found.Clear = false;
    }

    std::stable_sort(across.Other.begin(), across.Other.end(),
        [slices](NameElsewhere const& a, NameElsewhere const& b) { return BetterHit(a.Hit, b.Hit, slices); });
    return across;
}

NameAny FindAny(std::span<NameIndex const* const> kinds, std::string_view text, std::size_t limit)
{
    NameAny any;
    NameQuery const query(text);
    if (!limit || !query.Searchable())
        return any;

    std::uint32_t const slices = static_cast<std::uint32_t>(query.Slices());
    std::size_t exactKinds = 0;
    for (std::size_t kind = 0; kind < kinds.size(); ++kind)
    {
        if (!kinds[kind])
            continue;

        // Two names of each kind at least: whether a close name stands clear shows in the one behind it, which
        // may be of the same kind.
        NameFound const found = kinds[kind]->Find(query, std::max<std::size_t>(limit, 2));
        any.Total += found.Total;
        for (std::size_t tier = 0; tier < any.InTier.size(); ++tier)
            any.InTier[tier] += found.InTier[tier];

        exactKinds += found.InTier[static_cast<std::size_t>(NameTier::Exact)] != 0;
        for (NameHit const& hit : found.Hits)
            any.Hits.push_back({ kind, hit });
    }

    // Stable: names that answer equally well stay in the caller's order of kinds.
    std::stable_sort(any.Hits.begin(), any.Hits.end(), [slices](NameAnyHit const& a, NameAnyHit const& b)
    {
        return BetterHit(a.Hit, b.Hit, slices);
    });

    if (!any.Hits.empty())
    {
        NameHit const& first = any.Hits.front().Hit;
        switch (first.Tier)
        {
            case NameTier::Exact:
                any.Clear = exactKinds == 1;
                break;
            case NameTier::Prefix:
            case NameTier::Words:
                // As Find reads it within a kind, counted over all kinds together: the one name that matches as
                // written. A name that starts with the query is not taken while a name of any kind holds its words.
                any.Clear = any.InTier[static_cast<std::size_t>(NameTier::Prefix)]
                    + any.InTier[static_cast<std::size_t>(NameTier::Words)] == 1;
                break;
            case NameTier::Close:
                any.Clear = ClearlyAhead(first, any.Hits.size() > 1 ? &any.Hits[1].Hit : nullptr, slices);
                break;
        }

        std::string_view const text = kinds[any.Hits.front().Kind]->Text(first.Name);
        auto const other = std::find_if(any.Hits.begin(), any.Hits.end(),
            [&kinds, text](NameAnyHit const& hit) { return kinds[hit.Kind]->Text(hit.Hit.Name) != text; });
        // As written: the names of the first's tier and of the other one are all this name. Else the next name counts.
        any.ClearName = first.Tier == NameTier::Close
            ? ClearlyAhead(first, other != any.Hits.end() ? &other->Hit : nullptr, slices)
            : first.Tier != NameTier::Exact
                && static_cast<std::size_t>(std::count_if(any.Hits.begin(), other, [](NameAnyHit const& hit)
                       { return hit.Hit.Tier != NameTier::Close; }))
                    == any.InTier[static_cast<std::size_t>(NameTier::Prefix)]
                        + any.InTier[static_cast<std::size_t>(NameTier::Words)];
    }

    if (any.Hits.size() > limit)
        any.Hits.resize(limit);

    return any;
}

namespace
{
// Whether a word of a question can be what a word of a name was read from: the word itself, the start of it ("glad"
// for "gladiators"), the word typed wrong ("hevy" for "heavy"), a number for a numeral ("deadly poison 9").
bool ReadAs(std::string_view typed, std::string_view word)
{
    if (typed == word || (typed.size() > 3 && word.substr(0, typed.size()) == typed)
        || (word.find_first_not_of("ivx") == std::string_view::npos
            && typed.find_first_not_of("0123456789") == std::string_view::npos))
        return true;

    // Letters added, left out, changed or swapped with the next one: one in a short word, two in a longer one.
    std::size_t const shorter = std::min(typed.size(), word.size());
    std::size_t const allowed = shorter < 3 ? 0 : shorter < 5 ? 1 : 2;
    if (!allowed || std::max(typed.size(), word.size()) - shorter > allowed)
        return false;

    std::vector<std::size_t> before;
    std::vector<std::size_t> last(word.size() + 1);
    std::vector<std::size_t> row(word.size() + 1);
    for (std::size_t j = 0; j <= word.size(); ++j)
        last[j] = j;

    for (std::size_t i = 1; i <= typed.size(); ++i)
    {
        row[0] = i;
        for (std::size_t j = 1; j <= word.size(); ++j)
        {
            row[j] = std::min({ last[j] + 1, row[j - 1] + 1, last[j - 1] + (typed[i - 1] == word[j - 1] ? 0 : 1) });
            if (i > 1 && j > 1 && typed[i - 1] == word[j - 2] && typed[i - 2] == word[j - 1])
                row[j] = std::min(row[j], before[j - 2] + 1);
        }

        before = last;
        last = row;
    }

    return last.back() <= allowed;
}
}

std::string NameAsked(NameIndex const& names, std::string_view question, std::string_view given,
    std::function<bool(std::uint32_t given, std::uint32_t asked)> const& alike, bool longer)
{
    std::string const asked = NormalName(question);
    std::string const name = NormalName(given);
    if (asked.empty() || name.empty())
        return {};

    auto const holds = [](std::string_view text, std::string_view part)
    {
        return text == part || HoldsWhole(text, part);
    };
    bool const said = holds(asked, name);
    NameFound const own = names.FindExact(NameQuery(name), 1);
    // The question's own words for a thing there is; or words that are neither the question's nor a name, which is
    // for the search for close names.
    if (said != own.Hits.empty() && !(longer && said))
        return {};

    std::vector<std::string_view> words;
    EachWord(asked, [&words](std::string_view word) { words.push_back(word); });
    // Every run of the question's words, the longest first.
    for (std::size_t count = words.size(); count; --count)
        for (std::size_t first = 0; first + count <= words.size(); ++first)
        {
            std::size_t const start = static_cast<std::size_t>(words[first].data() - asked.data());
            std::size_t const end = static_cast<std::size_t>(words[first + count - 1].data() - asked.data())
                + words[first + count - 1].size();
            std::string_view const run = std::string_view(asked).substr(start, end - start);
            if (run.size() > MaxNameQueryBytes || !(said ? HoldsWhole(run, name) : HoldsWhole(name, run)))
                continue;

            NameFound const found = names.FindExact(NameQuery(run), 1);
            if (found.Hits.empty())
                continue;

            // The name given itself, said without its "the".
            if (!said && found.Hits.front().Name == own.Hits.front().Name)
                return {};

            // Said by itself as well, beside the longer name: it can be meant as it stands.
            if (said)
                return holds(std::string_view(asked).substr(0, start ? start - 1 : 0), name)
                    || holds(std::string_view(asked).substr(std::min(end + 1, asked.size())), name)
                    ? std::string() : std::string(run);

            // A word of the name given that the question has in another place, if typed wrong or cut short, was read
            // there, not put in: "gret purple elekk" asks for the great one.
            bool read = false;
            EachWord(name, [&](std::string_view word)
            {
                for (std::size_t at = 0; !read && !holds(run, word) && at < words.size(); ++at)
                    read = (at < first || at >= first + count) && ReadAs(words[at], word);
            });
            std::span<std::uint32_t const> const others = names.Ids(found.Hits.front().Name);
            std::span<std::uint32_t const> const things = names.Ids(own.Hits.front().Name);
            if (!read && std::any_of(things.begin(), things.end(), [&others, &alike](std::uint32_t thing)
                {
                    return std::any_of(others.begin(), others.end(),
                        [&alike, thing](std::uint32_t other) { return alike(thing, other); });
                }))
                return std::string(run);
        }

    return {};
}

std::vector<std::string> RunNameSelfTests(std::size_t& passed)
{
    std::vector<std::string> failures;
    passed = 0;
    auto const expect = [&](bool holds, char const* what)
    {
        if (holds)
            ++passed;
        else
            failures.emplace_back(what);
    };
    // The normal form of the hit at a place, empty when there is none; its tier; how many names a tier has.
    auto const at = [](NameIndex const& index, NameFound const& found, std::size_t place = 0)
    {
        return place < found.Hits.size() ? std::string(index.Text(found.Hits[place].Name)) : std::string();
    };
    auto const tier = [](NameFound const& found, std::size_t place = 0)
    {
        return place < found.Hits.size() ? found.Hits[place].Tier : NameTier::Close;
    };
    auto const in = [](NameFound const& found, NameTier which)
    {
        return found.InTier[static_cast<std::size_t>(which)];
    };
    auto const fill = [](NameIndex& index, std::uint32_t firstId, std::initializer_list<char const*> names)
    {
        for (char const* name : names)
            index.Add(firstId++, name);
    };

    expect(NormalName("Sun-Cured Gloves") == "sun cured gloves" && NormalName("Sha'tar") == "shatar"
        && NormalName("  Wanted:  \"Hogger\" ") == "wanted hogger" && NormalName("OOX-17/TN") == "oox 17 tn"
        && NormalName("").empty() && NormalName("'-!").empty() && NormalName("Na\xC3\xAFve") == "na ve",
        "a name is compared in lower case, without apostrophes, with one space for anything else");
    {
        std::vector<std::uint32_t> const asked = NameSlices("health potion");
        float const healing = SliceScore(NameSlices("Healing Potion"), asked);
        float const minor = SliceScore(NameSlices("Minor Healing Potion"), asked);
        expect(healing > 0.7f && healing - minor >= 0.1f && minor > SliceScore(NameSlices("Mana Potion"), asked)
            && SliceScore(NameSlices("Sha'tar"), NameSlices("shatar")) == 1.0f
            && SliceScore(NameSlices("Copper Bar"), asked) < 0.25f,
            "a name is close by the three-letter slices it shares with what was asked");
        expect(NameSlices("Ore").size() == 3 && NameSlices("a").size() == 1 && NameSlices("to to").size() == 2
            && NameSlices("Zul'Farrak, the  CITY") == NameSlices(NormalName("Zul'Farrak, the  CITY"))
            && NameSlices("\xFF\xFE!?").empty(),
            "slices are taken per word of the normal form, each once");
    }

    // One kind, filled from literal names. The ids count up from 100 in the order of the list.
    std::initializer_list<char const*> const itemNames = { "Sun-Cured Gloves", "Sun-Cured Vest", "Sunfury Bow",
        "Staff of Jordan", "Iron Ore", "Dark Iron Ore", "Iron Bar", "Core Hound Tooth", "Anubisath Warhammer",
        "Healing Potion", "Minor Healing Potion", "Mana Potion", "Ghoul Fang", "Ghoulfang", "Rough Stone",
        "Rough Stone", "A Bone to Pick", "Eye of the Storm", "Axe", "12345", "Tome of the Dawn" };
    NameIndex items;
    fill(items, 100, itemNames);
    items.Add(115, "rough  STONE");     // the thing of id 115 a second time, under the same name
    items.Add(998, "'-!?");             // nothing to compare: not kept
    expect(items.Find("iron ore", 8).Hits.empty() && !items.Sealed(), "an index that is not sealed finds nothing");
    items.Seal();
    items.Add(999, "Late Arrival");
    expect(items.Sealed() && items.Find("late arrival", 8).Hits.empty() && items.Names() == 20
        && items.Things() == 21,
        "a sealed index takes no more names, one name is kept once, and a name without a letter is not kept");
    expect(items.Text(0) == "12345" && items.Text(static_cast<std::uint32_t>(items.Names())).empty()
        && items.Text(0xFFFFFFFFu).empty() && items.Ids(static_cast<std::uint32_t>(items.Names())).empty()
        && items.Ids(0xFFFFFFFFu).empty() && NameIndex().Text(0).empty() && NameIndex().Ids(0).empty(),
        "a number that is no name of the index has no text and no things, also the largest number there is");
    {
        // What an index holds must not depend on how the rows came in: the same names once in order, and three
        // times each backwards. Bytes() is the text, the things, two numbers and a count a name, two numbers a
        // slice and the lists; the little it may say beyond that is one number a name with "the" and what the
        // text's buffer was rounded up by. Rows that were collected and not given back would show here.
        NameIndex once;
        NameIndex thrice;
        fill(once, 100, itemNames);
        for (int round = 0; round < 3; ++round)
        {
            std::uint32_t id = 100 + static_cast<std::uint32_t>(itemNames.size());
            for (auto name = std::rbegin(itemNames); name != std::rend(itemNames); ++name)
                thrice.Add(--id, *name);
        }

        std::size_t const collecting = thrice.Bytes();
        once.Seal();
        thrice.Seal();
        std::size_t letters = 0;
        std::vector<std::uint32_t> slices;
        for (std::uint32_t name = 0; name < once.Names(); ++name)
        {
            letters += once.Text(name).size();
            std::vector<std::uint32_t> const mine = NameSlices(once.Text(name));
            slices.insert(slices.end(), mine.begin(), mine.end());
        }

        std::sort(slices.begin(), slices.end());
        slices.erase(std::unique(slices.begin(), slices.end()), slices.end());
        std::size_t const names = once.Names();
        std::size_t const least = sizeof(NameIndex) + letters + once.Things() * 4 + names * 2 + (names + 1) * 8
            + slices.size() * 8 + 4 + once.Postings() * 2;
        expect(names == 20 && thrice.Names() == 20 && thrice.Things() == once.Things()
            && once.Bytes() == thrice.Bytes() && collecting > thrice.Bytes() && once.Bytes() >= least
            && once.Bytes() <= least + names * 4 + 64,
            "a sealed index holds the same whatever came in how often, and no longer the rows it collected");
    }
    {
        NameFound const found = items.Find("suncured gloves", 8);
        expect(at(items, found) == "sun cured gloves" && tier(found) == NameTier::Exact && found.Clear
            && in(found, NameTier::Exact) == 1 && found.Written() == 1,
            "a name written without a space or a hyphen is the exact name");
        NameFound const twins = items.FindExact(NameQuery("ghoulfang"), 8);
        expect(!found.Hits.empty()
            && found.Hits[0].Score == SliceScore(NameSlices("Sun-Cured Gloves"), NameSlices("suncured gloves"))
            && found.Hits[0].Score == items.FindExact(NameQuery("suncured gloves"), 8).Hits[0].Score
            && twins.Hits.size() == 2 && twins.Total == 2 && in(twins, NameTier::Exact) == 2 && twins.Clear
            && items.FindExact(NameQuery("sun cured"), 8).Hits.empty(),
            "a hit carries the slice score of its name, however it was found");
        expect(found.Hits.size() == 2 && found.Total == 2 && at(items, found, 1) == "sun cured vest"
            && tier(found, 1) == NameTier::Close && in(found, NameTier::Close) == 1,
            "the names that are merely close stand behind the name that matched, and are counted apart");
    }
    {
        NameFound const found = items.Find("ROUGH STONE", 8);
        std::span<std::uint32_t const> const ids =
            found.Hits.empty() ? std::span<std::uint32_t const>() : items.Ids(found.Hits[0].Name);
        expect(in(found, NameTier::Exact) == 1 && found.Clear && ids.size() == 2 && ids[0] == 114 && ids[1] == 115,
            "things that share a name are the ids of that one name, each once, lowest first");
    }
    {
        NameFound const found = items.Find("ghoulfang", 8);
        expect(in(found, NameTier::Exact) == 2 && found.Clear && tier(found) == NameTier::Exact
            && tier(found, 1) == NameTier::Exact && at(items, found) == "ghoulfang"
            && at(items, found, 1) == "ghoul fang",
            "two names that differ by a space are both exact, the one as written first");
    }
    {
        NameFound const one = items.Find("sun-cured gl", 8);
        NameFound const two = items.Find("sun cured", 8);
        NameFound const three = items.Find("sun", 2);
        expect(at(items, one) == "sun cured gloves" && tier(one) == NameTier::Prefix && one.Clear
            && in(one, NameTier::Prefix) == 1 && at(items, one, 1) == "sun cured vest"
            && tier(one, 1) == NameTier::Close && in(two, NameTier::Prefix) == 2
            && tier(two, 1) == NameTier::Prefix && !two.Clear
            && three.Hits.size() == 2 && three.Total == 3 && three.Written() == 3
            && in(three, NameTier::Prefix) == 3 && at(items, three) == "sun cured vest"
            && at(items, three, 1) == "sun cured gloves",
            "a name that starts with the query is taken when it is the only one; of several the closest is first");
        // Spaces count for a start: without them "yannis" would start Yanni Stoutheart, and a plural would be
        // taken for another name.
        NameFound const joined = items.Find("suncured gl", 8);
        NameFound const bone = items.Find("a bo", 8);
        expect(at(items, joined) == "sun cured gloves" && tier(joined) == NameTier::Close
            && !in(joined, NameTier::Prefix) && !joined.Clear && items.Find("abo", 8).Hits.empty()
            && at(items, bone) == "a bone to pick" && tier(bone) == NameTier::Prefix && bone.Clear,
            "a name starts with the query word for word: the last word may be cut short, a space may not move");
    }
    {
        NameFound const jordan = items.Find("jordan staff", 8);
        NameFound const ore = items.Find("ore", 8);
        NameFound const storm = items.Find("storm of", 8);
        NameFound const cut = items.Find("storm o", 8);
        expect(at(items, jordan) == "staff of jordan" && tier(jordan) == NameTier::Words && jordan.Clear
            && ore.Total == 3 && in(ore, NameTier::Words) == 3 && !ore.Clear && at(items, ore) == "iron ore"
            && tier(ore) == NameTier::Words && at(items, ore, 2) == "core hound tooth"
            && at(items, storm) == "eye of the storm" && tier(storm) == NameTier::Words
            && at(items, storm, 1) == "staff of jordan" && tier(storm, 1) == NameTier::Close
            && tier(cut) == NameTier::Close,
            "a name that holds every word of the query matches: a long word anywhere, a short one as its own word");
    }
    {
        NameFound const hammer = items.Find("anubsath warhammer", 8);
        NameFound const potion = items.Find("heeling potion", 8);
        NameFound const iron = items.Find("iron bor", 8);
        expect(at(items, hammer) == "anubisath warhammer" && tier(hammer) == NameTier::Close && hammer.Clear
            && hammer.Hits[0].Score >= 0.5f && at(items, potion) == "healing potion" && potion.Hits.size() == 3
            && potion.Total == 3 && !potion.Written() && potion.Clear
            && at(items, potion, 1) == "minor healing potion"
            && iron.Hits.size() >= 2 && iron.Hits[0].Score == iron.Hits[1].Score && iron.Hits[0].Score >= 0.5f
            && at(items, iron) == "iron bar" && !iron.Clear
            && items.Find("zzqqxx", 8).Hits.empty() && !items.Find("zzqqxx", 8).Total,
            "a misspelled name is taken when it stands clear of the next; letters that fit no name find nothing");
        // Whether a name is the one meant must not hang on how many names were asked for.
        NameFound const single = items.Find("iron bor", 1);
        expect(single.Hits.size() == 1 && !single.Clear && single.Total == iron.Total
            && items.Find("heeling potion", 1).Clear && items.Find("sun cured", 1).Hits.size() == 1
            && !items.Find("sun cured", 1).Clear,
            "asked for one name only, a name is clear or not as it is among eight");
    }
    expect(items.Find("ax", 8).Hits.empty() && at(items, items.Find("axe", 8)) == "axe"
        && items.Find("axx", 8).Hits.empty() && items.Find("12345", 8).Hits.empty()
        && items.Find("", 8).Hits.empty() && items.Find("iron ore", 0).Hits.empty()
        && !NameQuery("12 345").Searchable() && NameQuery("a1b").Searchable(),
        "under three letters nothing is searched, three match only as written, and a number is no name");
    {
        // Past the cut nothing counts. The first name is the 80 bytes of the query less the space they end
        // on; the second goes on behind them, so it is a start however much of it was typed.
        std::string const cutName = "The Extraordinarily Long Winded Title Of A Thing That Nobody Ever Types In Full";
        std::string const longName = cutName + " Really";
        NameIndex longNames;
        longNames.Add(1, longName);
        longNames.Add(2, cutName);
        longNames.Seal();
        NameFound const found = longNames.Find(longName + " and four hundred bytes more " + std::string(400, 'x'), 8);
        expect(cutName.size() == 79 && found.Hits.size() == 2 && found.Clear && tier(found) == NameTier::Exact
            && longNames.Ids(found.Hits[0].Name)[0] == 2 && tier(found, 1) == NameTier::Prefix
            && tier(longNames.Find(longName, 8), 1) == NameTier::Prefix
            && NameQuery(std::string(500, 'a')).Normal().size() == 80
            && items.Find(std::string(500, 'a'), 8).Hits.empty()
            && items.Find(std::string(500, '\xE4'), 8).Hits.empty()
            && items.Find("the of and to in for on with at by from up out", 8).Hits.size() <= 8,
            "a query of any length returns, cut to 80 bytes: a longer name is never the exact one");
    }
    {
        // More names than a two-byte number counts: the lists then hold four-byte numbers.
        NameIndex many;
        for (std::uint32_t i = 0; i < 66000; ++i)
            many.Add(i, "Crate " + std::to_string(100000 + i));

        many.Seal();
        NameFound const exact = many.Find("crate 165999", 8);
        NameFound const typed = many.Find("crote 165999", 8);
        expect(many.Names() == 66000 && in(exact, NameTier::Exact) == 1 && tier(exact) == NameTier::Exact
            && many.Ids(exact.Hits[0].Name)[0] == 65999 && at(many, typed) == "crate 165999"
            && tier(typed) == NameTier::Close && typed.Clear,
            "a kind of more than 65,536 names is searched like a small one");
    }

    // The places and people of the design's examples.
    NameIndex places;
    fill(places, 200, { "The Sha'tar", "Sha'tari Skyguard", "The Barrens", "Deadmines", "Stormwind City",
        "Stormwind Harbor", "Orgrim's Hammer", "The Stonefield Farm", "Stonefield Farm", "River's Heart",
        "Southfury River" });
    places.Seal();
    {
        NameFound const found = places.Find("sha'tar", 8);
        NameFound const farm = places.Find("stonefield farm", 8);
        NameFound const mines = places.Find("dead mines", 8);
        NameFound const start = places.Find("barr", 8);
        NameFound const city = places.Find("stormwind", 8);
        NameFound const article = places.Find("the deadmines", 8);
        expect(at(places, found) == "the shatar" && tier(found) == NameTier::Exact && found.Clear
            && found.Hits.size() == 2 && at(places, found, 1) == "shatari skyguard"
            && tier(found, 1) == NameTier::Prefix, "a leading \"the\" does not count: Sha'tar is The Sha'tar");
        expect(at(places, places.Find("barrens", 8)) == "the barrens"
            && tier(places.Find("barrens", 8)) == NameTier::Exact && at(places, article) == "deadmines"
            && tier(article) == NameTier::Exact && at(places, mines) == "deadmines"
            && tier(mines) == NameTier::Exact && tier(places.Find("dead\xC3\xA9mines", 8)) == NameTier::Exact
            && at(places, places.Find("thebarrens", 8)) == "the barrens"
            && at(places, start) == "the barrens" && tier(start) == NameTier::Prefix && !city.Clear
            && in(city, NameTier::Prefix) == 2 && in(farm, NameTier::Exact) == 2
            && at(places, farm) == "stonefield farm" && tier(farm, 1) == NameTier::Exact,
            "\"the\" and spaces count on neither side, and the name as written comes before its variant");
        NameIndex articles;
        fill(articles, 300, { "A Crystalforged Darkrune", "The Darkstone", "An Earnest Proposition", "Bonds", "A" });
        articles.Seal();
        expect(at(articles, articles.Find("crystalforged darkrune", 8)) == "a crystalforged darkrune"
            && tier(articles.Find("crystalforged darkrune", 8)) == NameTier::Exact
            && tier(articles.Find("earnest proposition", 8)) == NameTier::Exact
            && tier(articles.Find("darkstone", 8)) == NameTier::Exact
            && tier(articles.Find("a bonds", 8)) == NameTier::Exact
            && tier(articles.Find("crystalforged", 8)) == NameTier::Prefix,
            "\"a\" and \"an\" count as little as \"the\" at the start of a name");
        // Rule 3 read as "the only match of the kind": the only name that starts with the query is not taken
        // while another name holds the word, and both are listed. "river's" matches one name as written.
        NameFound const river = places.Find("river", 8);
        NameFound const heart = places.Find("river's", 8);
        expect(at(places, river) == "rivers heart" && tier(river) == NameTier::Prefix && !river.Clear
            && in(river, NameTier::Prefix) == 1 && in(river, NameTier::Words) == 1
            && at(places, river, 1) == "southfury river" && tier(river, 1) == NameTier::Words
            && at(places, heart) == "rivers heart" && tier(heart) == NameTier::Prefix && heart.Clear
            && heart.Written() == 1,
            "the only name that starts with the query is not taken while another name holds it as a word");
    }

    NameIndex people;
    fill(people, 300, { "Lady Vashj", "Lady", "Hogger", "Gahz'rilla", "Fenissa the Assassin", "Stealth",
        "Ebon Knight", "Ebon Knight's Training Dummy" });
    people.Seal();
    {
        NameFound const found = people.Find("lady vahj", 8);
        expect(found.Hits.size() == 2 && at(people, found) == "lady vashj" && found.Hits[0].Shared == 6
            && found.Hits[0].Slices == 9 && NameQuery("lady vahj").Slices() == 8
            && found.Hits[0].Score == 12.0f / 17.0f && at(people, found, 1) == "lady" && !found.Clear,
            "lady vahj stands at 12/17 to Lady Vashj and is not clear beside Lady");
        expect(at(people, people.Find("hoger", 8)) == "hogger" && people.Find("hoger", 8).Clear
            && at(people, people.Find("feinssa the assassin", 8)) == "fenissa the assassin"
            && at(people, people.Find("gazrilla", 8)) == "gahzrilla",
            "names typed from memory find their owner");
        // The plural of one name starts another. The name that starts with the query is the only one of the kind
        // that matches as written, so rule 3 takes it: a name that is merely close takes nothing away from it,
        // not even the name one letter off, which stands right behind it at the higher score.
        NameFound const plural = people.Find("ebon knights", 8);
        expect(plural.Hits.size() == 2 && at(people, plural) == "ebon knights training dummy"
            && tier(plural) == NameTier::Prefix && plural.Clear && at(people, plural, 1) == "ebon knight"
            && tier(plural, 1) == NameTier::Close && plural.Hits[1].Score > plural.Hits[0].Score
            && plural.Written() == 1 && plural.Total == 2,
            "the only name that matches as written is taken, also when a close name behind it scores higher");
    }
    {
        // The lines of rule 4, each with a name that stands on it. "hoggar" shares 3 of its 6 slices with the 6
        // of Hogger: a score of exactly 0.5. "hogr" stands at 0.4. Hogs stands at 0.4 to "hoggar", exactly 0.1
        // below Hogger; Hog Altar at 3/7, less than 0.1 below.
        NameFound const onLine = people.Find("hoggar", 8);
        NameFound const below = people.Find("hogr", 8);
        NameIndex tenth;
        fill(tenth, 600, { "Hogger", "Hogs" });
        tenth.Seal();
        NameIndex nearer;
        fill(nearer, 700, { "Hogger", "Hog Altar" });
        nearer.Seal();
        NameFound const apart = tenth.Find("hoggar", 8);
        NameFound const tight = nearer.Find("hoggar", 8);
        expect(at(people, onLine) == "hogger" && tier(onLine) == NameTier::Close && onLine.Hits[0].Shared == 3
            && onLine.Hits[0].Slices == 6 && NameQuery("hoggar").Slices() == 6 && onLine.Clear
            && at(people, below) == "hogger" && tier(below) == NameTier::Close && below.Hits[0].Shared == 2
            && !below.Clear,
            "a close name is taken at a score of exactly 0.5 and not at 0.4; four letters are enough to be close");
        expect(apart.Hits.size() == 2 && at(tenth, apart) == "hogger" && at(tenth, apart, 1) == "hogs"
            && apart.Hits[1].Shared == 2 && apart.Hits[1].Slices == 4 && apart.Clear
            && tight.Hits.size() == 2 && at(nearer, tight) == "hogger" && at(nearer, tight, 1) == "hog altar"
            && tight.Hits[1].Shared == 3 && tight.Hits[1].Slices == 8 && !tight.Clear,
            "a close name is taken exactly 0.1 above the next and not when the next stands nearer");
    }
    {
        // Names that are odd on purpose, each for one rule.
        NameIndex odd;
        fill(odd, 500, { "The The", "Urban Nana", "Bar", "Bar Bar", "Ox", "D.E.H.T.A." });
        odd.Seal();
        NameFound const article = odd.Find("the", 8);
        NameFound const banana = odd.Find("banana", 8);
        NameFound const bars = odd.Find("bars", 8);
        NameFound const initials = odd.Find("dehta", 8);
        NameFound const floor = odd.Find("ox thundercleft", 8);
        expect(at(odd, article) == "the the" && tier(article) == NameTier::Exact,
            "a name that is the query one way and starts with it another way is the exact name");
        expect(at(odd, banana) == "urban nana" && tier(banana) == NameTier::Close && !in(banana, NameTier::Words),
            "a long word of the query has to stand in the name in one piece, not as slices of two words");
        expect(bars.Hits.size() == 2 && bars.Hits[0].Score == bars.Hits[1].Score && at(odd, bars) == "bar"
            && at(odd, bars, 1) == "bar bar" && bars.Clear,
            "of two equally close names the shorter one comes first, and taken when the other is it with more words");
        expect(at(odd, initials) == "d e h t a" && tier(initials) == NameTier::Exact && initials.Clear
            && initials.Hits[0].Shared == 0 && initials.Hits[0].Score == 0.0f,
            "a name written without its spaces is found without a slice in common");
        // "ox thundercleft" has 14 slices and Ox has 2, both shared: 4/16, exactly on the floor, with as few
        // shared slices as a query of 14 can be close by. "barn thunderaxe" has 14 too and shares 2 of the 3 of
        // Bar: 4/17, just under the floor.
        expect(NameQuery("ox thundercleft").Slices() == 14 && floor.Hits.size() == 1 && at(odd, floor) == "ox"
            && tier(floor) == NameTier::Close && floor.Hits[0].Shared == 2 && floor.Hits[0].Slices == 2
            && floor.Hits[0].Score == 0.25f && !floor.Clear && NameQuery("barn thunderaxe").Slices() == 14
            && odd.Find("barn thunderaxe", 8).Hits.empty(),
            "a name is listed as close at a score of exactly 0.25 and not below, however few slices it has");
    }
    {
        // "faer" shares no slice with "fear", and Glyph of Fade, with one slice of it, stood ahead of Glyph of Fear.
        // A second name the query is so, with two other letters swapped, is as good a reading: then neither is taken.
        NameIndex glyphs;
        fill(glyphs, 800, { "Glyph of Fade", "Glyph of Fear", "Glyph of Fear Ward", "Glyph of Hex", "Glyph of Rip" });
        glyphs.Seal();
        NameIndex twice;
        fill(twice, 900, { "Glyph of Fade", "Glyph of Fear", "Glyph of Fare" });
        twice.Seal();
        NameFound const fear = glyphs.Find("glyph of faer", 8);
        NameFound const both = twice.Find("glyph of faer", 8);
        expect(at(glyphs, fear) == "glyph of fear" && tier(fear) == NameTier::Close && fear.Clear
            && fear.Hits[0].Score == 1.0f && SliceScore(NameSlices("Glyph of Fear"), NameSlices("glyph of faer")) < 0.7f
            && glyphs.Find("glyph of faer", 1).Clear && !both.Clear && both.Hits.size() == 3
            && both.Hits[1].Score == 1.0f && at(twice, both, 2) == "glyph of fade",
            "a name the query is with two neighbouring letters swapped is one fault off and stands first");
        // Raw Longjaw Mud Snapper stands right behind Longjaw Mud Snapper, but as that name with a word of which the
        // query has no slice: no other reading of it. Asked with the word, the longer name is first; with a part of
        // it ("whep"), the longer name is as good a reading.
        NameIndex fish;
        fill(fish, 950, { "Longjaw Mud Snapper", "Raw Longjaw Mud Snapper", "Recipe: Longjaw Mud Snapper",
            "Bloated Mud Snapper", "Bone Dust", "Whelp Bone Dust" });
        fish.Seal();
        NameFound const snapper = fish.Find("lonjaw mud snapper", 8);
        NameFound const raw = fish.Find("raw lonjaw mud snapper", 8);
        NameFound const whelp = fish.Find("whep bone dust", 8);
        expect(at(fish, snapper) == "longjaw mud snapper" && tier(snapper) == NameTier::Close && snapper.Clear
            && at(fish, snapper, 1) == "raw longjaw mud snapper" && fish.Find("lonjaw mud snapper", 1).Clear
            && at(fish, raw) == "raw longjaw mud snapper" && !raw.Clear && at(fish, whelp) == "bone dust"
            && at(fish, whelp, 1) == "whelp bone dust" && !whelp.Clear,
            "the closest name is taken beside names that are it with words the query has nothing of");
        // Not while the query has a word more than that name and of which it has no slice: the word may be one of
        // the longer name typed wrong. A leading "the" of the query is no such word.
        NameIndex tomes;
        fill(tomes, 980, { "Tome of Divinity", "The Tome of Divinity", "Stormwind", "Stormwind Ho!" });
        tomes.Seal();
        NameFound const tome = tomes.Find("te tome of divinity", 8);
        expect(at(tomes, tome) == "tome of divinity" && at(tomes, tome, 1) == "the tome of divinity" && !tome.Clear
            && at(tomes, tomes.Find("stormwind o", 8)) == "stormwind" && !tomes.Find("stormwind o", 8).Clear
            && fish.Find("the lonjaw mud snapper", 8).Clear,
            "the closest name is not taken beside a longer one while a word of the query is not accounted for");
    }

    // Several kinds: what another kind holds decides whether a lesser match here is taken.
    NameIndex quests;
    fill(quests, 400, { "Stealth Flight", "Orgrim's Hammer", "Gahz'rilla", "Wanted: \"Hogger\"" });
    quests.Seal();
    NameIndex const* const kinds[] = { &items, &places, &people, &quests, nullptr };
    {
        NameFound const alone = people.Find("stealth flight", 8);
        NameAcross const across = FindAcross(kinds, 2, "stealth flight", 8);
        expect(at(people, alone) == "stealth" && alone.Clear && alone.Hits[0].Score == 0.7f
            && at(people, across.Found) == "stealth" && !across.Found.Clear && across.ClearAlone
            && across.Other.size() == 1
            && across.Other[0].Kind == 3 && across.Other[0].Hit.Tier == NameTier::Exact,
            "nothing less than the exact name is taken while another kind carries the exact name");
    }
    {
        NameAcross const kept = FindAcross(kinds, 2, "feinssa the assassin", 8);
        NameAcross const lost = FindAcross(kinds, 2, "stealth fligt", 8);
        NameAcross const hammer = FindAcross(kinds, 1, "orgrims hammer", 8);
        NameAcross const nothing = FindAcross(kinds, 0, "wanted hogger", 8);
        expect(kept.Found.Clear && kept.Other.empty() && at(people, lost.Found) == "stealth" && !lost.Found.Clear
            && lost.Other.size() == 1 && lost.Other[0].Kind == 3 && lost.Other[0].Hit.Tier == NameTier::Close
            && hammer.Found.Clear && hammer.Other.size() == 1 && hammer.Other[0].Kind == 3
            && nothing.Found.Hits.empty() && !nothing.Found.Clear && nothing.Other.size() == 2
            && nothing.Other[0].Kind == 3 && nothing.Other[0].Hit.Tier == NameTier::Exact
            && nothing.Other[1].Kind == 2 && FindAcross(kinds, 4, "hogger", 8).Found.Hits.empty()
            && FindAcross(kinds, 9, "hogger", 8).Other.empty(),
            "a close name gives way to a closer one of another kind, and the kinds that carry a name are told");
        // A name that another kind matches as written counts as closer than any close name; a name that is
        // exactly as close elsewhere takes nothing away and is not told.
        NameAcross const started = FindAcross(kinds, 2, "stealth fli", 8);
        NameAcross const tied = FindAcross(kinds, 2, "gazrilla", 8);
        expect(at(people, started.Found) == "stealth" && tier(started.Found) == NameTier::Close
            && started.ClearAlone && !started.Found.Clear && started.Other.size() == 1
            && started.Other[0].Kind == 3 && started.Other[0].Hit.Tier == NameTier::Prefix
            && at(people, tied.Found) == "gahzrilla" && tier(tied.Found) == NameTier::Close && tied.ClearAlone
            && tied.Found.Clear && tied.Other.empty(),
            "a name that starts with the query elsewhere beats a close name here; an equally close one does not");
    }
    {
        NameAny const one = FindAny(kinds, "anubsath warhammer", 8);
        NameAny const two = FindAny(kinds, "Orgrim's Hammer", 8);
        NameAny const twins = FindAny(kinds, "gazrilla", 8);
        NameAny const stealth = FindAny(kinds, "stealth", 8);
        expect(one.Clear && !one.Hits.empty() && one.Hits[0].Kind == 0 && one.Hits[0].Hit.Tier == NameTier::Close
            && two.InTier[0] == 2 && !two.Clear && two.Hits[0].Kind == 1 && two.Hits[1].Kind == 3
            && two.Hits.size() == 3 && two.Total == 3 && two.Hits[2].Kind == 0
            && two.Hits[2].Hit.Tier == NameTier::Close && twins.Hits.size() == 2 && !twins.Clear && twins.ClearName
            && one.ClearName && !two.ClearName && stealth.Clear
            && stealth.Hits.size() == 2 && stealth.Hits[0].Kind == 2
            && stealth.Hits[1].Hit.Tier == NameTier::Prefix && FindAny(kinds, "zzqqxx", 8).Hits.empty()
            && FindAny(kinds, "13224", 8).Hits.empty() && FindAny(kinds, "sun", 2).Hits.size() == 2,
            "a search over all kinds takes a name that one kind alone carries and lists one that several do");
        // One name of all kinds starts with "anubis"; two do with "orgrim", one in each of two kinds.
        NameAny const only = FindAny(kinds, "anubis", 8);
        NameAny const both = FindAny(kinds, "orgrim", 8);
        NameAny const single = FindAny(kinds, "iron bor", 1);
        expect(only.Clear && only.InTier[1] == 1 && only.Hits[0].Kind == 0
            && only.Hits[0].Hit.Tier == NameTier::Prefix && !both.Clear && both.InTier[1] == 2
            && both.ClearName && both.Hits.size() == 2 && both.Hits[0].Kind == 1 && both.Hits[1].Kind == 3
            && single.Hits.size() == 1 && !single.Clear && FindAny(kinds, "heeling potion", 1).Clear,
            "over all kinds a name that starts with the query is taken only when no other does, whatever is asked for");
        // Rule 3 as Find reads it, counted over all kinds together: the only name that starts with the query is
        // not taken while another name holds it as a word, be it of the same kind ("river") or of another ("hog":
        // Hogger the creature, and the quest Wanted: "Hogger"). "river's" matches one name of all kinds as written.
        NameAny const rivers = FindAny(kinds, "river", 8);
        NameAny const hogs = FindAny(kinds, "hog", 8);
        NameAny const hearts = FindAny(kinds, "river's", 8);
        expect(!rivers.Clear && !rivers.ClearName && rivers.InTier[1] == 1 && rivers.InTier[2] == 1
            && rivers.Hits.size() >= 2
            && rivers.Hits[0].Kind == 1 && rivers.Hits[0].Hit.Tier == NameTier::Prefix
            && rivers.Hits[1].Kind == 1 && rivers.Hits[1].Hit.Tier == NameTier::Words
            && !hogs.Clear && hogs.InTier[1] == 1 && hogs.InTier[2] == 1 && hogs.Hits.size() == 2
            && hogs.Hits[0].Kind == 2 && hogs.Hits[0].Hit.Tier == NameTier::Prefix
            && hogs.Hits[1].Kind == 3 && hogs.Hits[1].Hit.Tier == NameTier::Words
            && hearts.Clear && hearts.InTier[1] + hearts.InTier[2] == 1 && hearts.Hits[0].Kind == 1,
            "over all kinds the only name that starts with the query is not taken while a name of any kind holds it "
            "as a word");
        // The plural of one name starts another, as within a kind: the one name of all kinds that matches as
        // written is taken, and the name one letter off stands behind it at the higher score.
        NameAny const plurals = FindAny(kinds, "ebon knights", 8);
        expect(plurals.Clear && plurals.InTier[1] + plurals.InTier[2] == 1 && plurals.Hits.size() >= 2
            && plurals.Hits[0].Kind == 2 && plurals.Hits[0].Hit.Tier == NameTier::Prefix
            && plurals.Hits[1].Kind == 2 && plurals.Hits[1].Hit.Tier == NameTier::Close
            && plurals.Hits[1].Hit.Score > plurals.Hits[0].Hit.Score,
            "over all kinds the only name that matches as written is taken, also when a close name scores higher");
        // The kind that has the exact name also has a name that is merely close: both are in the list.
        NameAny const gloves = FindAny(kinds, "suncured gloves", 8);
        expect(gloves.Clear && gloves.Hits.size() == 2 && gloves.Total == 2 && gloves.InTier[0] == 1
            && gloves.InTier[3] == 1 && gloves.Hits[0].Kind == 0 && gloves.Hits[0].Hit.Tier == NameTier::Exact
            && gloves.Hits[1].Kind == 0 && gloves.Hits[1].Hit.Tier == NameTier::Close,
            "over all kinds the close names stand behind the names that match as written, as within a kind");
    }

    {
        // The name a question holds against the one a lookup was given. Ids: a recipe is of the hundreds.
        NameIndex names;
        fill(names, 1, { "Purple Elekk", "Great Purple Elekk", "Redemption Armor", "Redemption Plate", "Linen Cloth",
            "Bolt of Linen Cloth", "Savory Deviate Delight", "The Black Book" });
        names.Add(107, "Recipe: Savory Deviate Delight");
        names.Seal();
        auto const alike = [](std::uint32_t given, std::uint32_t asked) { return given / 100 == asked / 100; };
        auto const meant = [&names, &alike](char const* question, char const* given)
        {
            return NameAsked(names, question, given, alike);
        };
        expect(meant("where do i get the set redemption plate", "Redemption") == "redemption plate"
            && meant("Where is the Black Book?", "Black").find("black book") != std::string::npos
            && meant("redemption gear or redemption plate", "Redemption").empty()
            && meant("where do i get redemption gear", "Redemption").empty(),
            "a part of a name the question holds whole stands for that name, unless it is said by itself too");
        expect(meant("can i afford purple elekk", "Great Purple Elekk") == "purple elekk"
            && meant("is purple elekk a great mount", "Great Purple Elekk").empty()
            && meant("can i afford great purple elekk", "Great Purple Elekk").empty()
            && meant("where do i get great purple elekk", "Purple Elekk").empty()
            && meant("how do i make savory deviate delight", "Recipe: Savory Deviate Delight").empty(),
            "a name with a word the question does not have gives way to the shorter one of a like thing it holds");
        names = NameIndex();
        fill(names, 1, { "Purple Elekk", "Great Purple Elekk", "Deadly Poison", "Deadly Poison IX", "Satin Gloves",
            "Gladiator's Satin Gloves", "Runecloth", "Bolt of Runecloth", "The Black Book" });
        names.Seal();
        expect(meant("can i afford gret purple elekk", "Great Purple Elekk").empty()
            && meant("can i afford graet purple elekk", "Great Purple Elekk").empty()
            && meant("where can i buy deadly poison 9", "Deadly Poison IX").empty()
            && meant("where do i get glad satin gloves", "Gladiator's Satin Gloves").empty()
            && meant("how do i make runecloth bolts", "Bolt of Runecloth").empty()
            && meant("where is black book", "The Black Book").empty()
            && meant("what does purple elekk cost", "Great Purple Elekk") == "purple elekk"
            && meant("where do i get deadly poison", "Deadly Poison IX") == "deadly poison",
            "a word the question has typed wrong, cut short or as a number is no word put to the name");
        auto const inFull = [&names, &alike](char const* question, char const* given)
        {
            return NameAsked(names, question, given, alike, true);
        };
        expect(inFull("where do i get bolt of runecloth", "Runecloth") == "bolt of runecloth"
            && inFull("is runecloth in a bolt of runecloth", "Runecloth").empty()
            && inFull("where do i get runecloth", "Runecloth").empty()
            && meant("where do i get bolt of runecloth", "Runecloth").empty(),
            "asked for the longer name, a name the question holds in a longer one gives way to that one");
        expect(meant("can i afford it", "Great Purple Elekk").empty() && meant("", "Redemption").empty()
            && meant("purple elekk", "").empty() && meant("purple elekk", "Purple Elek").empty()
            && NameAsked(NameIndex(), "purple elekk", "Great Purple Elekk", alike).empty(),
            "a question without another name leaves the name a lookup was given");
    }

    // The search of 66,000 names above made this thread's working memory that large. It is given back: the
    // thread that runs these checks in the server is the one that answers the lookups.
    Room = SearchRoom();
    return failures;
}
}
