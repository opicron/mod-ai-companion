/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef MOD_AI_COMPANION_COMPOSE_H
#define MOD_AI_COMPANION_COMPOSE_H

#include "AICompanionChecks.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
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
//    with "all") is completed up to MaxAskedEntries.
// 2. What opens: the "no" rows that still stand and the verdicts registered for the whole of the only lookup
//    (RowBook::Certain). With no verdict row shown the model's sentence opens the answer; under one it is the
//    closing line, without the parts that restate two or more numbers of the verdict rows. It is left out when
//    every link, place, number and name (Telling hook) in it stands in a shown row or in the question, or a place
//    or a level in the lookup's entry behind such a row. A distance is no reason to keep it, and the asker's own
//    level is one only beside no other number the rows hold.
//    As the opening it is left out above an only row that reads as a sentence, when each of its parts states such a
//    fact, the row alone holds them all, and next to no word of it is new. Above more rows, and above one row of a
//    list of different things, it stays: it picks one or sums them up.
//    A lookup that only offers something (RowBook::NoteOffer: the quests to pick up) does not open an answer beside
//    another lookup: the verdict registered for the whole of that one does, when the answer shows a row of it or a
//    verdict of the offer, and else the model's sentence, above the offer's verdict.
// 3. Order: the lookups in the order the model first wrote a code of each, the rows of a lookup in handle order.
//    A lookup that opened its lists itself has them in the order the model wrote of them, and its verdicts in
//    front of the first shown row they stand over; a verdict adopted from marker text keeps the place its
//    lookup gave it. Under the verdict of another lookup the rows of an offer come last.
// 4. Budget: eight entries over the lists that hold more than an answer shows (RowBook::List::Counted). A list
//    shown with more than three rows loses its tail first, the longest before the others; then lists under heads of
//    their own (the loot of each boss) give way evenly, down to one entry; then the answer loses rows from its end.
//    Verdicts, whole lists and the rows of a lookup about one thing are outside it.
// 5. One count line a list, directly under its last row: for a list its lookup cut when the answer shows all
//    the lookup kept of it, three or more, or the verdict that stands over it, and for any list the budget cut.
//    Rows cut from a list the answer shows nothing of are counted under the last row. A list of different things
//    is counted whatever its length once two of them are shown: one row alone is a pick. So is one of four or more
//    rows that each tie the same thing to another ("[item] is dropped by [npc]"). Where two or more counted lists
//    have a head that opens with a link, each line says whose it is ("(of [npc]: 23 more not shown)"), and the lists
//    of that lookup without a shown row are named in the closing line.
// 6. A row is shown once, and so is a text two rows share, but for entries under two different heads; two different
//    rows about one thing both stay.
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
// 11. How far off a thing is and the bare numbers of a map point go out of the model's own lines (WithoutWays): the
//    tooltip of a place link says both. They are known by their shape and by what the lookups state in yards. A
//    sentence that is none without them is left out when the shown rows hold the rest of it, and stays when not.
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

// The checks of this file, run by RunSelfTests.
void ComposeSelfTests(std::function<void(bool holds, char const* what)> const& expect);
}

#endif
