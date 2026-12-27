/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef MOD_AI_COMPANION_CHECKS_H
#define MOD_AI_COMPANION_CHECKS_H

#include <cstdint>
#include <map>
#include <nlohmann/json.hpp>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

// Checks on what the model wrote. Plain string work with no game state, so they can run on a
// worker thread and be tested without a world.
namespace AICompanion
{
// The [[kind:id]] and [[loc:zone:x:y]] markers in `answer` whose target does not occur anywhere in
// `shown` (the character state, the lookup results and the earlier conversation): ids the model
// made up. Returned without the brackets, each once.
std::vector<std::string> UnbackedMarkers(std::string_view answer, std::string_view shown);

// Whether the text promises a lookup ("Let me check...") instead of giving an answer.

// Why an answer given without any lookup should not be shown, or empty when it is fine.
std::string UnbackedAnswerProblem(std::string_view answer, std::string_view shown);

// Removes a model's reasoning from the start of a streamed answer: one or more <think>...</think>
// blocks, and a closing tag left over on its own. Text after the answer has begun is never touched.
class ReasoningFilter
{
public:
    // Takes the next piece of the stream and returns what may be shown.
    std::string Feed(std::string_view piece);

    // Call when the stream ends: returns text that was kept back while it could still be a tag.
    std::string Finish();

private:
    enum class State { Start, Inside, Answer };

    State       _state = State::Start;
    std::string _kept;
};

// Whether an HTTP status (0 for "no response at all") is worth trying again: timeouts, rate
// limits and server-side failures, as opposed to a request the server will never accept.
bool IsTransientStatus(int status);

// The request field an HTTP 400/422 error body rejects as unsupported, one of "temperature",
// "max_tokens", "stream_options" or "chat_template_kwargs", or empty when the error is about
// something else.
std::string RejectedParameter(std::string_view errorBody);

// What is wrong with a tool call's arguments according to that tool's "parameters" schema, written
// for the model, or empty when they are acceptable. Lenient where the tools are: a number may come
// as text, and an empty value counts as left out.
std::string ArgumentProblem(nlohmann::json const& parameters, nlohmann::json const& arguments);

// Mistakes in the tool definitions themselves (a required field that is not declared, a tool
// without a name, ...). Empty when they are sound.
std::vector<std::string> ToolSchemaProblems(nlohmann::json const& definitions);

// ---------------------------------------------------------------------------------------------
// Rows: finished answer lines written by the server, which the model refers to by handle
// ---------------------------------------------------------------------------------------------

// What a lookup appends to an entry it has a row for, followed by the handle ("R3").
inline constexpr std::string_view RowTag = " || handle ";
// How a line with a conclusion of the server begins in a lookup result.
inline constexpr std::string_view VerdictPrefix = "Verdict (worked out by the server)";

// Put into the stream of the model's text where a round that went on to lookups ends (a line of
// its own). Never shown.
inline constexpr std::string_view RoundMark = "\x01\n";

// The rows of one question. A handle is "R" and the row's number, counted from 1 over all the
// lookups of the question. Only rows the model was actually shown can be used.
class RowBook
{
public:
    // Registers a line and returns the tag to append to the entry: " || handle R3".
    std::string Add(std::string line);

    // Withdraws a row the model is not shown after all.
    void Hide(std::size_t number);

    // Takes one part out of every row after the first `from`: a tag that a verdict row of the same lookup
    // already says for all of them ("not an upgrade" on every row under "none of these is an upgrade").
    void DropPart(std::size_t from, std::string_view part);

    // The line of a handle that was given out and not withdrawn, or nullptr.
    std::string const* Find(std::size_t number) const;
    // Whether a line of the answer is one of the rows, word for word: a row written as a sentence has
    // no double space to tell it from a sentence of the model's.
    bool Has(std::string_view line) const;

    // A replay loads the rows of recorded lookups before any of them is asked for. They are held
    // back, and a handle starts to work when a lookup result that carries it is handed to the model.
    void HoldAll();
    void ReleaseIn(std::string_view result);

    std::size_t Size() const { return _rows.size(); }

    // A lookup result that says its entries are the whole answer ("show all of them, in this order",
    // "show every one": a route, the items of one standing): its handles, in order, are remembered as
    // a group. FillPinned then shows the whole group wherever the answer shows one of them, so the
    // model does not decide which of them survive.
    void NotePinned(std::string_view result);
    std::vector<std::vector<std::size_t>> const& Pinned() const { return _pinned; }

    // A verdict the server worked out and gave a row of its own ("gear ok for level 30", "nothing to mine
    // here"): the row, and the other rows of the same lookup result. When an answer shows one of those
    // and not the verdict, the server puts the verdict row in front (see FillPinned): as a sentence the
    // model was asked to say, the verdict was left out of answers round after round.
    struct Lead
    {
        std::size_t              Row = 0;
        std::vector<std::size_t> Members;
        // The verdict is all its lookup result holds ("nothing here is near your level"): it is the
        // answer of that lookup, and the server shows it at the top of the answer whatever else is shown.
        bool                     Alone = false;
        // A verdict that says no ("your quest log is empty"). It may not be all the question asked, so the
        // model's sentence is kept under it.
        bool                     No = false;
    };
    // `lookup` names the kind of lookup the result came from: a result that holds nothing but a verdict
    // ("nothing for Mining in this zone") stands over the rows of the other results of that same kind in
    // the question (the herbs of the same zone), which it would otherwise never be shown with.
    void NoteLeads(std::string_view result, std::string const& lookup = {});
    std::vector<Lead> const& Leads() const { return _leads; }

    // A ranked list that was cut to its top entries: the handles that stayed, and how many entries
    // lost theirs. When an answer shows every one that stayed, it is a list of the whole set, and the
    // server then says how many more exist (the model showed six of twenty masks as "the masks").
    struct Cut
    {
        std::vector<std::size_t> Kept;
        std::size_t              Hidden = 0;
    };
    void NoteCut(std::vector<std::size_t> kept, std::size_t hidden) { _cuts.push_back({ std::move(kept), hidden }); }
    // How many more entries exist than the answer shows, over the cut lists the answer lists from: a list
    // shown whole (every kept entry) or in part (three or more of them; one or two entries are a pick, not a list).
    std::size_t HiddenBehind(std::vector<std::size_t> const& listed) const;
    // How many cut lists that count comes from: with two or more (quests and gear in one answer) the line
    // says so, since one bare count under the last row read as belonging to that row's list alone.
    std::size_t ListsBehind(std::vector<std::size_t> const& listed) const;
    // The same list by list: how many entries each cut list hides, with the rows of it the answer shows. The
    // count then goes directly under those rows ("66 more not shown" for the quests stood under the gear rows).
    std::vector<std::pair<std::size_t, std::vector<std::size_t>>> CountsBehind(std::vector<std::size_t> const& listed) const;

    // Every row in handle order, a withdrawn one as an empty string: for saving a question and
    // loading it again.
    std::vector<std::string> const& All() const { return _rows; }
    void Load(std::vector<std::string> rows) { _rows = std::move(rows); }

    // Renumbers the rows after the first `from`: `order` lists their present numbers in the order
    // they are to have. A row it does not name is withdrawn.
    void Reorder(std::size_t from, std::vector<std::size_t> const& order);

private:
    std::vector<std::string> _rows; // a withdrawn row is empty
    std::vector<bool> _held;        // rows not handed out yet; shorter than _rows when later rows are not held
    std::vector<std::vector<std::size_t>> _pinned;
    std::vector<Cut> _cuts;
    std::vector<Lead> _leads;
    std::map<std::string, std::vector<std::size_t>> _lookupRows;  // the plain rows each kind of lookup gave
    std::map<std::string, std::vector<std::size_t>> _aloneLeads;  // positions in _leads of verdicts alone in their result
};

// The most entries of a pinned group that are shown; the rest is counted as "more not shown".
inline constexpr std::size_t MaxPinnedEntries = 14;

// In the model's text (complete lines, handles not yet expanded): the first entry line of a pinned
// group becomes every handle of the group, one a line, in order; later entry lines of that group
// go. `done` remembers which groups were filled, over the pieces of one answer. A handle inside a
// sentence is left alone. Returns the size of the largest group filled in this piece through `filled`.
std::string FillPinned(std::string_view text, RowBook const& rows, std::vector<bool>& done, std::size_t* filled = nullptr);

// Makes the handles of a lookup result count up in the order its lines are shown, so that "R4 to
// R6" means lines that follow each other. A lookup may register its rows in another order (and
// sort afterwards); `from` is how many rows the question had before this lookup. Returns the
// result with the new handles.
std::string NumberRowsAsShown(std::string const& result, std::size_t from, RowBook& rows);

// Of the entries with a handle in a lookup result, keeps the first `max` lines and withdraws the
// rows of the others, so the server decides which entries can be shown. Says how many were left out.
// A result in sections (a line without a handle that ends in a colon starts one: each boss of a
// dungeon, herbs and ore) keeps the first entries of every section, fewer of each the more
// sections there are. `ranked` says the list is best first, for the wording of the note.
// `total` is how many entries of the kind asked about the lookup says exist (0: not stated, the
// entries in the result are counted); `countable` false marks a list of mixed kinds, whose cut is
// not turned into a number.
// A list that is handed over whole (a vendor's stock): each of its sections of four or more entries is
// remembered, so an answer that shows a good part of one and not all of it says how many it left out.
void NoteWholeLists(std::string_view result, RowBook& rows);

std::string KeepTopRows(std::string const& result, std::size_t max, RowBook& rows, bool ranked = true,
    std::size_t total = 0, bool countable = true);

// Puts the rows in place of the handles in a piece of the model's answer (complete lines).
// "R3" on a line of its own, also as "- R3", "1. R3", "**R3**", "[[R3]]", "R3: a few words" or
// "R3, R5", becomes the row or rows. A handle inside a sentence becomes the row's link. A line
// that is a handle nobody gave out is dropped; text that merely looks like one ("R2-D2") stays.
//
// Words of its own that the model adds after a handle ("R3: needs a group") are kept, dimmed and cut
// to a few words, only when they say something the row does not. `plain` turns a row into the text
// the player reads (link names included), for that comparison; without it the row's raw text is used.
//
// Handles joined into one word are read as well. "R10-R8-R6" is those three. "R2-R4", "R2 to R4"
// and "R4 through R2" are a range. When both ends are entries the answer has listed, it is the
// entries listed from the one to the other; otherwise every row from the one to the other, or
// just the two ends when that is too many for a sentence. `listed` remembers the handles shown as
// entries, so an answer that arrives in pieces is read as one; without it each call stands alone.
using RowPlainText = std::function<std::string(std::string const& row)>;

// "The Bravery (The Bravery)": a name followed by itself in brackets, which is what a handle
// written after the name it stands for turns into. The bracket goes.
std::string CollapseEcho(std::string_view text);

// Lines that are one handle each and follow each other are put in handle order, which is the order
// the lookups listed their entries in: the same rows then always come out in the same order.
std::string SortHandleRuns(std::string_view text);
// The facts a line of answer text states: its link targets ("item:123") and its runs of digits outside them.
std::vector<std::string> Facts(std::string_view linked);

// Whether a sentence states nothing that a row does not: it holds facts and every one of them is in the row.
// No words are compared, so a sentence without facts is never called a repeat.
bool RepeatsRow(std::string_view sentence, std::string_view row);

// The three-letter slices of a name, each once and sorted: lower case, apostrophes dropped, anything else that
// is no letter or digit a word break, every word with its two edges marked ("^he", "hea" ... "on$").
std::vector<std::uint32_t> NameSlices(std::string_view name);

// How close two names are by their slices, from 0 to 1: twice what they share over what both have. "health
// potion" stands at 0.72 to "Healing Potion" and at 0.55 to "Mana Potion". No word is looked up in a list.
float SliceScore(std::vector<std::uint32_t> const& name, std::vector<std::uint32_t> const& query);

// Whether a sentence links one thing twice ("[Sanuye Runetotem] is [Sanuye Runetotem], 41 yards west": the model
// wrote a row's code and the name beside it, and both became the link). A place counts by where it is, a styled
// part is no link.
bool NamesTwice(std::string_view sentence);

// What is left of the model's sentence when the parts that only restate a shown verdict row are taken out. A
// part (between "; ", ". " and ", ", outside round brackets and links) goes when it states two or more numbers
// and every fact in it stands in those rows: "[The Nexus] needs no key, but at level 26 you are far below its
// level 66 minimum" keeps its first part. Measured on 111 read sentences: all 53 that held the answer or added
// something stay. Empty when nothing is left.
std::string TrimRepeats(std::string_view sentence, std::string_view verdictRows);

// Whether a row code of the model's sentence became a link that stands in the finished sentence more often than
// that code was written: two codes for one thing ("[Cape] is a rare cloak; [Cape] is its only source"), or the
// name written beside the code and linked again ("[Krunn] is Krunn"). A code written twice may stand twice.
bool NamedMoreThanWritten(std::string_view written, std::string_view linked, RowBook const& rows);

std::string ExpandRows(std::string_view text, RowBook const& rows, RowPlainText const& plain = {},
    std::vector<std::size_t>* listed = nullptr);

// Whether a note says anything that `rowText` does not already say.

// True when a sentence says nothing beyond the one entry shown above it and the question it
// answers: every word of it is in the entry, in the question, or is filler ("is", "located",
// "yards", "north"). With a single entry there is nothing to choose between, so such a sentence
// is the entry said twice.

// Whether a paragraph is the model talking to itself ("Let me check...", "The player is in...")
// instead of to the player.

// Keeps back the start of an answer until it is clear where the answer begins, and drops what
// the model wrote before it. With rows the answer begins at the first entry (a line that is a
// handle some lookup gave out): the style asks for the list first, so sentences in front of it
// are the model thinking aloud. Short lines with a link of their own in front of it are entries
// the model wrote itself and stay. Without any entry, leading paragraphs of narration go and the
// rest is the answer; the last paragraph is never dropped.
class LeadTrimmer
{
public:
    // Takes the next complete lines and returns what may go on to the player.
    std::string Feed(std::string_view lines, RowBook const& rows);

    // Call once when the answer is over: returns what was still kept back, trimmed.
    std::string Finish();

    // The model went on to make lookups: what it wrote up to here and no entry has released was
    // thinking aloud between lookups, not the answer. It is dropped.
    void RoundEnded();

    // What was dropped, a paragraph or line each, for judging afterwards whether it mattered.
    std::vector<std::string> const& Dropped() const { return _dropped; }

private:
    void Drop(std::string_view text);

    bool                     _started = false;
    std::string              _kept;
    std::vector<std::string> _dropped;
};

// ---------------------------------------------------------------------------------------------
// Rules for the text of an answer
// ---------------------------------------------------------------------------------------------

// Rules about whole lines: no bullet in front of an entry, no entry listed twice, no runs of blank
// lines, no short line that only announces a lookup, and a backstop on the number of entries.
// Works on complete lines and keeps its state between the pieces of one answer.
class LineTidier
{
public:
    std::string Apply(std::string_view text);

    // Call once after the last piece: a line saying how many entries the backstop left out, or empty.
    // `more`: entries the lookups held back from a list the answer shows whole.
    std::string Finish(std::size_t more = 0);

    // Lets more entries through than the usual backstop (a list the server said to show whole).
    void Allow(std::size_t entries) { _max = std::max(_max, entries); }

private:
    std::vector<std::string> _seen;
    std::string _lastLine; // the last line let through, to drop one written twice
    bool        _lastRow = false; // that line was an entry: a sentence after it gets a blank line in between
    std::size_t _entries = 0;
    std::size_t _dropped = 0;
    std::size_t _blank = 0;
    std::size_t _max = 8; // the style asks for six; a group check with its requirements needs eight
    bool        _started = false;
};

// ---------------------------------------------------------------------------------------------
// Turning a name in the answer into a link: which thing was meant
// ---------------------------------------------------------------------------------------------

// How much of `text` from `at` is the known `name`: its length, one more for a plural the name does
// not have ("Uncracked Scarab Shells" for "Uncracked Scarab Shell", when `plural` allows it), or 0
// when the name does not stand there as whole words.
std::size_t NameLengthAt(std::string_view text, std::size_t at, std::string_view name, bool plural);

// Whether the name starting at `at` is only the tail of a longer name the model wrote: the word in
// front of it is capitalised in the middle of a sentence ("Uncracked Scarab Shells" for the quest
// "Scarab Shells"). Such a fragment is not linked.
bool IsTailOfLongerName(std::string_view text, std::size_t at);

// A quest and an item (or an NPC, an object...) can share a name. `targets` holds the candidates as
// "quest:2768|item:8548", the first seen first. Returns the one meant where the name stands in
// `text` (`begin` to `end`):
// 1. the one whose id the model wrote right after the name, as in "Divino-matic Rod (item:8548)";
// 2. else the kind the words around it speak of ("the quest ...", "turn in ..." against "bring 5 ...",
//    "... drops from"); of several the one nearest to the name;
// 3. else the first.
std::string_view ChooseLinkTarget(std::string_view text, std::size_t begin, std::size_t end,
    std::string_view targets);

// For an addon that does not know place links with a label (protocol 2 and older):
// "[[loc:440:58.9:53.0:Tanaris]]" becomes "[[dim:Tanaris]]  [[loc:440:58.9:53.0]]", the name as a
// plain part in front of the link, as rows were written before.
std::string UnlabelPlaces(std::string_view text);

// Where the marker that opens at `at` ("[[") closes: the position of its "]]", or npos when it does
// not close on the same line within a marker's length. An unclosed "[[" is then ordinary text.
std::size_t MarkerEnd(std::string_view text, std::size_t at);

// For a marker of a kind that does not exist ("[[zone:Tanaris]]", "[[Tanaris]]"): the text to show
// in its place. Empty for the kinds that do exist.
std::string UnknownMarkerText(std::string_view marker);

// "see quest:123 for that" becomes "see [[quest:123]] for that": an id written without its brackets
// is still a reference. Ids inside markers are left alone.
std::string WrapBareIds(std::string const& text);

// At most `maxBytes` of `text`, ending at a line break when there is one, so nothing is cut in the
// middle of a line (or of a handle, or of a UTF-8 sequence).
std::string CutAtLine(std::string text, std::size_t maxBytes);

// Runs the built-in checks of the functions above. Returns one line per failure; `passed` receives
// the number of checks that held.
std::vector<std::string> RunSelfTests(std::size_t& passed);
}

#endif
