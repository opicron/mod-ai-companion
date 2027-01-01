/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef MOD_AI_COMPANION_COMPOSE_H
#define MOD_AI_COMPANION_COMPOSE_H

#include "AICompanionChecks.h"

#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Puts an answer together from what the model wrote and the rows of the question. The model's answer is row
// codes, one a line, and at most one sentence of its own; the answer the player gets is rows, one count line
// under each list that was cut, and that sentence. Everything is decided on what the row book holds as data (a
// row's kind, its list, its lookup): no rule here reads the wording of a lookup result, of the question or of
// the model's sentence. Plain string work with no game state, as AICompanionChecks.
namespace AICompanion
{
// What only the game server can do.
struct ComposeHooks
{
    // One line of answer text with the names in it turned into [[kind:id]] markers (Linkify on the server).
    // Without it a line stays as it is.
    std::function<std::string(std::string const& line)> Link;
    // A linked text as the words the player reads (PlainAnswer on the server). Without it the styled parts
    // are read as their words and a link stays a marker.
    std::function<std::string(std::string const& linked)> Plain;
    // The things a linked line names that the game knows and that nothing the model was shown for the question
    // holds (UnbackedNames on the server), as the line writes them. Without it no line is held against the lookups.
    std::function<std::vector<std::string>(std::string const& linked)> Unbacked;
    // Whether these words are, as a whole, a name of the game's data that tells the asker something when nothing it
    // has before it holds it (IsTellingName on the server). Without it only links, places and numbers count as facts.
    std::function<bool(std::string const& words)> Telling;
    // The name of the zone a place link lies in, from its id as the link writes it. Without it a place says its label.
    std::function<std::string(std::string const& zone)> ZoneName;
    // What the model's sentence is held against beside the shown rows: the texts of the question's lookups with
    // their row codes (of them the entry behind a shown row), the question, and the asker's level (0: not known).
    std::string   Results;
    std::string   Question;
    std::uint32_t Level = 0;
};

// One line of the answer.
struct AnswerLine
{
    enum class Type : std::uint8_t
    {
        Row,     // a row of a lookup
        Count,   // "(N more not shown)", directly under the last row of the list it counts
        Own,     // a line the model wrote itself that is not its sentence
        Sentence // the model's sentence: above the rows, or the closing line under a verdict of the server
    };

    Type          Kind = Type::Own;
    std::size_t   Handle = 0; // Row: its handle
    std::size_t   Hidden = 0; // Count: how many entries of its list the answer does not show
    std::uint16_t List = 0;   // Row, Count: its list in RowBook::Lists(), counted from 1; 0: a row of no list
    std::string   Text;       // the line as it is shown
};

// What an answer shows of one list. This is the data a count line stands for: the rest of the list can be
// fetched from it without asking the model again.
struct ListUse
{
    std::uint16_t            List = 0;  // in RowBook::Lists(), counted from 1
    std::vector<std::size_t> Shown;     // its entries the answer shows, in handle order
    std::vector<std::size_t> LeftOut;   // its entries that have a row and are not shown
    std::size_t              More = 0;  // entries beyond those, which the lookup held back
    std::size_t              Count = 0; // what its count line says; 0: the answer has no count line for it
};

struct ComposedAnswer
{
    std::vector<AnswerLine>  Lines;
    std::vector<ListUse>     Lists; // every list the answer shows a row of, in the order shown
    std::vector<std::string> Notes; // what was done to the model's text ("the sentence still held row codes: left out")
};

// Which lines the answer has and in which order. `finalText` is the model's text with what it wrote before its
// answer already taken off; `sent` are rows the player was sent before the answer was complete: they stay
// first, in that order, and the model's sentence then closes the answer.
//
// 1. Rows: those the model listed by code; a row a sentence points at that no link can name; every list its
//    lookup calls whole, completed (at most MaxPinnedEntries of it) once one of its codes is written; a verdict
//    for each shown row it stands over; three entries of its list under a header the model wrote alone. A verdict
//    that is the head of its list (RowBook::List::Head: it only says what the entries are) is left out when the
//    answer shows other rows and no entry of that list. A list the player asked for whole (its lookup was called
//    with "all") is completed up to MaxAskedEntries. The entries of a list in turn that can be acted on now (the
//    quests to hand in, RowBook::Due) are part of its opening: they come with any row of their lookup.
// 2. What opens: the "no" rows that still stand and the verdicts registered for the whole of the only lookup
//    (RowBook::Certain). With no verdict row shown the model's sentence opens the answer; under one it is the
//    closing line, without the parts that restate two or more numbers of the verdict rows. It is left out when
//    every link, place, number and name (Telling hook) in it stands in a shown row or in the question, or a place
//    or a level in the lookup's entry behind such a row. The asker's own level is a reason to keep it only beside
//    no other number the rows hold.
//    As the opening it is left out above an only row that reads as a sentence, when each of its parts states such a
//    fact, the row alone holds them all, and next to no word of it is new. Above more rows, and above one row of a
//    list of different things, it stays: it picks one or sums them up.
//    A lookup that only offers something (RowBook::NoteOffer: the quests to pick up) does not open an answer beside
//    another lookup: the verdict registered for the whole of that one does, when the answer shows a row of it or a
//    verdict of the offer, and else the model's sentence, above the offer's verdict.
// 3. Order: the lookups in the order the model first wrote a code of each, the rows of a lookup in handle order.
//    A lookup that opened its lists itself has them in the order the model wrote of them, and its verdicts in
//    front of the first shown row they stand over; a verdict written among the rows (LeadPlace) keeps the place its
//    lookup gave it. Under the verdict of another lookup the rows of an offer come last.
// 4. Budget: eight entries over the lists that hold more than an answer shows (RowBook::List::Counted). A list
//    shown with more than three rows loses its tail first, the longest before the others; then lists under heads of
//    their own (the loot of each boss) give way evenly, down to one entry; then the answer loses rows from its end.
//    Verdicts, whole lists and the rows of a lookup about one thing are outside it. The entries that can be acted
//    on now use it and are not cut, but leave room for three of the others.
// 5. One count line a list, directly under its last row: for a list its lookup cut when the answer shows all
//    the lookup kept of it, three or more, or the verdict that stands over it, and for any list the budget cut.
//    Rows cut from a list the answer shows nothing of are counted under the last row. A list of different things
//    is counted whatever its length once two of them are shown, the one its lookup took out of it for the verdict
//    included: one row alone is a pick. Of a long list (RowBook::List::Counted) it is one only where it is the
//    answer's only row, or the model's words name it, or its lookup gave names to pick from. Those who have one thing
//    ("[item] is dropped by [npc]", "[npc] sells [item]") are counted beside a single one too. In a list of several
//    kinds of things only the rest of a kind counts of
//    which two are shown. Where the count would be of one entry that has a row, that row stands there in its place.
//    Where two or more counted lists have a head that opens with a link, each line says whose it is ("(of [npc]: 23
//    more not shown)"), and the lists of that lookup without a shown row are named in the closing line.
// 6. A row is shown once, and so is a text two rows share, but for entries under two different heads; of two rows
//    where one begins with the whole of the other only that one is shown. A row whose facts (RowBook::AddFacts) all
//    stand in rows above it is not shown either. Two other rows about one thing both stay.
// 7. The names in a row become links (the Link hook), but for the words the row writes its own place in: the name
//    its waypoint carries is the name of that place, whatever else is called so.
// 8. Words alone: when the answer has no row at all and every lookup that gave rows explained one thing
//    (RowBook::Lookup::Subject), that thing's own row stands under the model's words, unless they link the thing.
//    It is no pick from a list: ComposedAnswer::Lists holds nothing for it.
// 9. Beside rows, a line of the model's own (its sentence included) that names a thing no lookup of the question
//    gave (the Unbacked hook) is left out, with a note; the rows stay.
// 10. One entry is shown in full, with what its lookup keeps for that (RowBook::MoreOf); the others stay short. It
//    is the first shown row whose code the model's last line of words holds: that row goes to the front of its list
//    (a whole list keeps its order). Where those words hold no code of a shown row, it is the entry that a verdict
//    over the list links ("Go for [X] first"), and without one the first shown row that has more to say: a lookup
//    gives that only to a list it ranks.
// 11. A row directly under one about the same thing does not open with that thing's link again: what its lookup
//    registered for that ("It", RowBook::AddOpening) stands there. The first of them keeps the link, and so does a row
//    under a count line or under a line of the model's.
ComposedAnswer ComposeAnswer(std::string_view finalText, RowBook const& rows, std::vector<std::size_t> const& sent,
    ComposeHooks const& hooks);

// The same with only the hook the design names.
std::vector<AnswerLine> ComposeAnswer(std::string_view finalText, RowBook const& rows,
    std::vector<std::size_t> const& sent, std::function<std::string(std::string const&)> const& link);

// A complete answer of a style that works with rows, from the model's text of every round to the text that is
// shown.
struct ShownAnswer
{
    std::string              Shown;  // the lines, one under the other: what the player gets
    std::vector<AnswerLine>  Lines;
    std::vector<ListUse>     Lists;
    std::vector<std::string> Notes;
    std::vector<std::size_t> Listed; // the handles shown as rows, in the order shown
};

// `modelText` is the model's text of all rounds with a RoundMark where a round went on to lookups. `lead`
// takes what is dropped in front of the answer (the text of rounds that went on, the lines before the first
// row code), as Flush fed it before; the one thing new is that a sentence written before the list is the
// model's sentence when none follows the list.
ShownAnswer ComposeShown(std::string_view modelText, RowBook const& rows, ComposeHooks const& hooks,
    LeadTrimmer& lead, std::vector<std::size_t> const& sent = {});

// ---------------------------------------------------------------------------------------------
// A row answer that goes out while the model writes it (AICompanion.StreamRows)
// ---------------------------------------------------------------------------------------------

// What only the game server can do for it.
struct StreamHooks
{
    // ComposeHooks::Link and ComposeHooks::Plain, for the rows.
    std::function<std::string(std::string const& line)>   Link;
    std::function<std::string(std::string const& linked)> Plain;
    // What can go to the player now of a line of the model's opening words, links made: `line` is that line as far as
    // it is written, its row codes as links, `whole` whether it is complete. What went out of it before is not given
    // again. Without the hook a line goes out when it is complete, as it is.
    std::function<std::string(std::string const& line, bool whole)> Words;
};

// The lines of a row answer in the order they go out. What has gone out stays as it is, so every step rests on what is
// known by then, and nothing is decided by what the model's words say: a line of its text is row codes or it is words,
// and words are shown or not by where they stand.
//
// 1. Open, once the lookups of a round are served: the rows that open the answer whatever the model writes. Those are
//    the "no" rows that stand; without one it is the verdict the lookup the answer rests on wrote first, above all its
//    entries, the head of a list aside. The answer rests on the only lookup of the round with rows: those of an earlier
//    round led to it, and one that only offers something stands beside it. Two lookups that are the parts of one whole
//    (RowBook::NotePart: the herbs of a zone and its ore) open with one verdict each, in the order asked. Two on one
//    thing (RowBook::NoteAbout) open with the one that tells more closely how to come by it. That a thing is not on now
//    (RowBook::NoteNotNow) goes before whatever was looked up beside it, and a row registered as a "no" before a
//    verdict that counts as one for standing alone. No row of a lookup that missed, nor of one beside it of the same
//    kind: the model is told to look again. Nor of one that offers names
//    alone (RowBook::NoteOffer): what it finds next is the answer. Nor of one that answers for several things
//    (RowBook::NoteSeveral). Nor a row whose facts (RowBook::AddFacts) all stand in rows shown in an earlier round:
//    the next one of its lookup opens instead.
//    Two that answer side by side open with what both conclude. Where they conclude different things, and where the
//    model has said that it answers from what it knows, the model chooses, and Told asks it for the code of a
//    conclusion: asked for a sentence it told what the conclusion under that sentence says.
//    What can be acted on now (RowBook::Due) goes out with the verdict of its lookup.
// 2. Next, with the text that has arrived: a complete line of codes goes out as its rows, in the order written. A row
//    of a list its lookup calls whole brings that list (as in ComposeAnswer, rule 1). A verdict that stands over a row
//    goes in front of it, or keeps the place its lookup gave it under that row. The entries of the lookup that opened
//    the answer stand under its opening row: codes of another lookup written before the first of them wait until the
//    model goes on from them, has written more than a list's worth of others, or its text ends. In front of the first
//    row of an offer (RowBook::NoteOffer) go the entries the same kind of lookup gave of what the asker has, those the
//    model passed over too: its own quests before the ones to pick up, with room left for three of these.
// 3. Not sent: a row the answer has, one whose text another shown row holds whole, an entry past the budget
//    (ComposeAnswer, rule 4, in the order written; lists under heads of their own have even shares of it), and an entry
//    of a list whose count line has gone out: that line counts it.
// 4. The count line of a list (ComposeAnswer, rule 5) goes out under it when the answer moves on to another list or
//    ends. A list the budget left no row of is counted in a line at the end.
// 5. The model's words in front of the first row are the opening and go out while they are written. Words behind a row
//    are not shown, nor is a note behind a code.
// 6. The head of a list goes out with the first entry under it. Heads and no entry at all bring the first entries
//    (ComposeAnswer, rule 1), and words alone the row of the one thing the lookups explained, whatever they say.
// 7. How a row opens under one about the same thing (ComposeAnswer, rule 11) is decided when it goes out, by the line
//    that went out before it.
class RowStream
{
public:
    // The lookups after the first `before` were those of the round that is over. Returns what goes to the player.
    // `knows`: the model has said that it answers from what it knows, and no row goes out before it has written.
    std::string Open(RowBook const& rows, std::size_t before, StreamHooks const& hooks, bool knows = false);
    // Takes from the front of `raw`, the model's text that has arrived, what can be decided, and returns what goes to
    // the player. `over`: the answer is complete. A RoundMark ends the round it stands behind.
    std::string Next(std::string& raw, bool over, RowBook const& rows, StreamHooks const& hooks);

    // What the model reads under the results of a round: which rows the player sees, and so what is left to write.
    std::string Told(RowBook const& rows) const;

    // The answer so far: a row with its handle, a count line, a line of the opening words.
    std::vector<AnswerLine> const& Lines() const { return _lines; }
    // The rows shown, in the order shown.
    std::vector<std::size_t> const& Shown() const { return _shown; }
    // The model's words that were not shown, a line each, for judging afterwards whether one of them mattered.
    std::vector<std::string> const& Unshown() const { return _unshown; }

private:
    void Say(AnswerLine line);
    bool Waits(std::size_t row, RowBook const& rows);
    void Release(RowBook const& rows, StreamHooks const& hooks);
    void Pick(std::size_t row, RowBook const& rows, StreamHooks const& hooks);
    void ShowDue(std::size_t row, RowBook const& rows, StreamHooks const& hooks);
    void ShowOwn(std::size_t row, RowBook const& rows, StreamHooks const& hooks);
    void Entry(std::size_t row, bool whole, RowBook const& rows, StreamHooks const& hooks);
    bool Show(std::size_t row, RowBook const& rows, StreamHooks const& hooks);
    void MoveTo(std::size_t row, RowBook const& rows, StreamHooks const& hooks);
    void CloseList(std::uint16_t next, RowBook const& rows, StreamHooks const& hooks);
    std::size_t EntriesOf(std::uint16_t list, RowBook const& rows) const;
    void ShowBelow(std::size_t upTo, RowBook const& rows, StreamHooks const& hooks);
    void Finish(RowBook const& rows, StreamHooks const& hooks);
    bool HeldByShown(std::size_t row, RowBook const& rows, StreamHooks const& hooks) const;
    bool InFull(std::size_t row, RowBook const& rows) const;

    std::vector<AnswerLine>  _lines;
    std::vector<std::size_t> _shown;
    std::vector<std::string> _unshown;
    std::string              _out;             // what Open or Next is about to return
    std::vector<std::size_t> _listed;          // the rows the model wrote the codes of: a range is read against them
    std::set<std::size_t>    _in;              // the rows the answer has, also those another row's text stands for
    std::set<std::string>    _facts;           // what the rows shown state (RowBook::AddFacts)
    std::vector<std::pair<std::uint16_t, std::string>> _texts; // of the rows shown, with the list of a head of its own
    std::pair<std::uint32_t, std::uint32_t> _block{};          // the list, or the lookup, the last row was of
    std::set<std::uint16_t>  _counted;         // the lists whose count line has gone out
    std::set<std::uint16_t>  _cut;             // the lists the budget, or the cap of a whole list, took entries of
    std::vector<std::size_t> _below;           // verdicts whose place is under the row shown last
    std::vector<std::size_t> _heads;           // the heads of lists the model wrote the codes of
    std::vector<std::size_t> _choice;          // the conclusions of the last round the model may open the answer with
    std::size_t              _entries = 0;     // shown, of the lists the budget is for
    std::size_t              _named = 0;       // the entry the opening words hold the code of
    std::uint16_t            _opened = 0;      // the lookup whose row opened the answer, until that moves on from it
    std::uint16_t            _agreed = 0;      // that lookup, where another one concluded the same
    bool                     _begun = false;   // the model has written an entry of that lookup
    std::vector<std::size_t> _waiting;         // the rows of other lookups it wrote before that (Waits)
    bool                     _full = false;    // one entry has been shown in full (RowBook::MoreOf)
    bool                     _inWords = false; // a part of the line that is being written has gone out as words
    bool                     _blank = false;   // a blank line came behind the opening words
    bool                     _over = false;
};

// The checks of this file, run by RunSelfTests.
void ComposeSelfTests(std::function<void(bool holds, char const* what)> const& expect);
}

#endif
