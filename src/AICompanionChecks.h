/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef MOD_AI_COMPANION_CHECKS_H
#define MOD_AI_COMPANION_CHECKS_H

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <nlohmann/json.hpp>
#include <functional>
#include <optional>
#include <set>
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
// "max_tokens", "stream_options" or "reasoning_effort", or empty when the error is about
// something else.
std::string RejectedParameter(std::string_view errorBody);

// The request that primes the model server's prompt cache for questions that start as `request` does, the first
// call of one: that call itself with everything after its first message (the instructions) cut off, for one token.
// The model, the lookups and the switches of the chat template stay as they are: each of them can stand in the
// prompt in front of the question, and a primer that differs there warms nothing.
nlohmann::json PrimerRequest(nlohmann::json request);

// When such a request goes out: in front of a question (AICompanion.PrimeCache) or when no question followed an
// answer for a while (AICompanion.PrimeCacheIdleSeconds), and never two at a time. It only decides: the caller
// passes the times in, sends the request and holds the lock.
class PrimerGate
{
public:
    using Time = std::chrono::steady_clock::time_point;

    // A worker took up a question. Returns how long nothing had been asked before it: zero for the first
    // question, and while another one is being answered.
    Time::duration Begin(Time now);

    // The question goes on to its first model call. `wants`: it would send a primer of its own; `same`: the last
    // primer had its start. Returns whether it is to send that primer, which then counts as running. None after the
    // model server failed the last question.
    bool Claim(bool wants, bool same);

    // The worker is through with the question. `failed`: the model server failed its last call.
    void End(Time now, bool failed);

    // When the primer of idle time is to go out, `idle` after the last question ended. Never while a question is
    // queued or being answered or a primer runs, when nothing was asked since the last primer, when the model
    // server failed the last question (the primer would fail as well), and with an `idle` of zero.
    std::optional<Time> Due(bool queued, std::chrono::seconds idle) const;

    // The primer of idle time goes out.
    void SendIdle();

    // The primer that was running is over. `worked`: the model server answered it.
    void Sent(bool worked);

    bool Sending() const { return _sending; }

private:
    uint32_t _questions = 0;  // being answered now
    Time     _ended{};        // when the last one was over
    bool     _asked = false;  // a question reached its first call since the last primer of idle time
    bool     _failed = false; // the model server failed the last question
    bool     _sending = false;
    bool     _worked = false; // the last primer was answered
};

// AICompanion.CacheBlockTokens. Some model servers keep of a request only the state at its last whole block of
// tokens, and a later request that reads the same up to that block goes on from there; one that differs before it
// is read from its first word (measured on a vLLM build with blocks of 256: 17 s against 1.5 s). Where the block
// ends inside the words of the question, no other question of that character ever gets there. A line of filler in
// the character state, in front of the lines that change from question to question, moves the end of the request on
// until its last whole block ends before those lines.

// A question's request as FillerTokens looks at it, without a conversation in front of it, or TurnFiller, with one:
// what stays the same up to the filler, and what stands behind the filler.
struct PromptShape
{
    std::size_t Start = 0;      // a hash of the part in front of the filler, the lookup definitions left out
    std::size_t StartBytes = 0; // its length, the lookup definitions included
    std::string Rest;           // the lines of the state that change, and the question
    std::size_t Filler = 0;     // how many tokens of filler stand between the two
    uint32_t    Tokens = 0;     // what the model server counted for the whole request; 0: nothing (yet)
    std::string Front{};        // the question's message up to the filler (TurnFiller)
    bool        Talk = false;   // a conversation goes before the question
};

// How many tokens of filler the request `next` gets, less than one block, going by the last request of the same
// character that the model server counted. The filler stays as it was while the kept block of `last` can be reached:
// a change costs a cold start itself, so it waits for a question that has one coming anyway. 0 without a count.
std::size_t FillerTokens(PromptShape const& last, PromptShape const& next, std::size_t block);

// The filler: a line of its own without a word or a number in it, one token for each mark. Empty for 0.
std::string FillerLine(std::size_t tokens);

// The same for a question that stands behind its conversation (AICompanion.HistoryInQuestion), going by the request
// before it, `last`. Every turn makes the front longer, so each request gets a filler of its own, and the ones before
// it stay where they were (EarlierTurn::Filler): one that moved would be the first thing that changes. 0 where the
// request needs none, and where what stands behind the filler is too long for one block.
std::size_t TurnFiller(PromptShape const& last, PromptShape const& next, std::size_t block);

// An earlier question of the conversation and its answer, as the request of a later one tells them.
struct EarlierTurn
{
    std::string Question;
    std::string Answer;     // as the player saw it, never with row codes: they mean nothing to a later question
    std::string Lookups;    // the lookups that answer came from
    std::size_t Filler = 0; // the filler of its own request
};

// What the request of a question says.
struct QuestionParts
{
    std::string              Rules;       // the system part
    std::string              State;       // the character state
    std::size_t              Settled = 0; // where the lines of it begin that change, and the last one, the time
    std::size_t              Clock = 0;   // (BuildSnapshot)
    std::vector<EarlierTurn> Earlier;     // the oldest first
    std::string              About;       // what the conversation was about (AnswerSubject)
    std::string              Question;
};

// The messages of a question's first model call. The earlier turns are messages of their own in front of the last one,
// which holds the state and the question. With `inQuestion` (AICompanion.HistoryInQuestion) they stand as text in that
// last message, between the state and the question, so that a question has the same messages inside a conversation as
// outside of one. `front`: how much of the last message the next question of the conversation can start with.
nlohmann::json QuestionMessages(QuestionParts const& parts, bool inQuestion, std::size_t* front = nullptr);

// The messages that go on behind an answer (AICompanion.SecondAnswerContinues): `sent` as it was, `answer` as the
// model's turn and `note` as the next one. Two turns of the user never follow each other: a strict chat template
// refuses that.
nlohmann::json MessagesAfter(nlohmann::json sent, std::string const& answer, std::string const& note);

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
// What a lookup writes on an entry's line, in front of its row tag, when the server concluded something about
// that one entry: the mark, then the conclusion as words that follow the entry's name ("has the highest gain").
inline constexpr std::string_view PickMark = " ^pick:";
// What a lookup writes on the verdict line of a row that only says what the entries under it are ("[npc] drops
// these."), for the model; the row is registered as the head of its list (LeadPlace::Heads).
inline constexpr std::string_view HeadMark = "show this entry first";

// What a lookup says of a list, for the row book: a character behind the words the model reads, for only the finished
// text tells which entries stand under a heading. The words are not read for a player and can be changed (a replay
// looks for them in a recording, see RowBook::AdoptMarkers). RowBook::EndLookup keeps what the characters say as data
// and takes them out, so nothing behind it sees one.
inline constexpr char AnswerChar = '\x02'; // the entries are the whole answer
inline constexpr char ListChar = '\x03';   // every entry of this list belongs to an answer that shows one
inline constexpr char AsideChar = '\x04';  // the entries belong to an answer only when the question asks for them
inline constexpr char MoreChar = '\x05';   // a number follows: the entries of the list above that are not written
inline constexpr char TakenChar = '\x06';  // before a row's code: an entry of its list stands in a conclusion instead
inline constexpr std::string_view RowBookChars = "\x02\x03\x04\x05\x06";
// How a lookup says that its entries are the whole answer. In a heading that ends in a colon it is said of that list,
// anywhere else of the whole result.
inline constexpr char const* WholeInOrder = "show all of them, in this order\x02";
inline constexpr char const* WholeEvery = "show every one\x03";
inline constexpr char const* WholeAll = "show them all\x03";
// In the heading of a list that stands beside the answer (the bosses under a dungeon's own facts, the boats behind a
// way): the model's view does not name its entries among the codes that are the answer.
inline constexpr std::string_view AsideMark = "show these only when the question asks for them\x04";

// Who says of an answer from the model's own knowledge that it is one, in the result of general_knowledge. Under a row
// answer put together when it is complete the server does. One that goes out while it is written (one the model writes
// alone, or AICompanion.StreamRows) gets no line of the server's: that model reads the second in place of the first.
inline constexpr std::string_view MarkedByServer = "The game adds a line of its own under your answer that says it is "
    "general knowledge, not this server's data: do not write that yourself.";
inline constexpr std::string_view MarkedByAnswer = "What you answer now is general knowledge, not this server's data, "
    "and nothing else tells the player so: your answer says it itself, once.";

// Put into the stream of the model's text where a round that went on to lookups ends (a line of
// its own). Never shown.
inline constexpr std::string_view RoundMark = "\x01\n";

// What a row is to the answer. The lookup says so when it registers the row, so the server never has to find it
// out again from the words of its own lookup text.
enum class RowKind : std::uint8_t
{
    Plain,   // an entry of a list
    Verdict, // a conclusion the server worked out: it answers, and goes in front of the rows it stands over
    No,      // a conclusion that says no to the question: shown first while no later lookup found something
    Header   // says what its list is ("[npc] sells 12 items"): shown only together with that list
};

// Where the row of a conclusion belongs in the answer, as its lookup says when it registers it.
enum class LeadPlace : std::uint8_t
{
    Opens, // it is about its whole lookup, and opens the answer when no other lookup has rows
    Among, // it comes with the rows it stands over, in the place where the lookup wrote it
    Heads  // it only says what the entries under it are ("[npc] drops these."): the head of their list
};

// What a lookup says about a list it opens.
struct ListSpec
{
    bool        Whole = false;    // the entries are the whole answer: all are shown, whichever of them the model wrote
    bool        Ranked = false;   // best or nearest first
    bool        Countable = true; // one kind of thing: what an answer leaves out of it is said as a number
    std::size_t Total = 0;        // how many entries of that kind exist (0: the entries registered are all)
    std::string Of;               // what the entries are ("herbs"), for the count line
};

// The rows of one question. A handle is "R" and the row's number, counted from 1 over all the
// lookups of the question. Only rows the model was actually shown can be used.
class RowBook
{
public:
    // Registers a line and returns the tag to append to the entry: " || handle R3".
    std::string Add(std::string line);
    // The same for a row that is more than an entry: a verdict, a "no", the header of a list.
    std::string Add(std::string line, RowKind kind, LeadPlace place = LeadPlace::Opens);
    // A row that was registered as an entry is a conclusion after all: its line was put in front of the others.
    void Conclude(std::size_t row, RowKind kind, LeadPlace place);

    // What the entry fights at, for a list of creatures: the model is told how that stands to the character's level.
    void AddLevels(std::size_t row, std::uint32_t low, std::uint32_t high);
    // { 0, 0 } for a row nothing was said about.
    std::pair<std::uint32_t, std::uint32_t> LevelsOf(std::size_t row) const;

    // What a row states, each fact by a name its lookup makes up ("dungeon 206 entrance"), for two rows about one
    // thing: the conclusion that opens a list and the entry it picked. A row of which every fact stands in the rows an
    // answer shows already tells nothing new and stays away; it counts as shown.
    void AddFacts(std::size_t row, std::vector<std::string> const& facts);
    std::set<std::string> const& FactsOf(std::size_t row) const;
    // Whether the row states facts and `told` holds them all.
    bool ToldBy(std::size_t row, std::set<std::string> const& told) const;

    // What a row is about, by that thing's link, for the rows on one thing an answer shows one under the other: each of
    // them began with the same link. The first `Bytes` of the row name the thing and nothing else, and under a row
    // about the same thing `Instead` stands in their place ("It", "Its set bonus"). With 0 bytes the row names it
    // further in ("You cannot use [X]"), or is no sentence that starts with it, and stands as it is everywhere.
    struct Opening
    {
        std::string Thing;
        std::size_t Bytes = 0;
        std::string Instead;
    };
    void AddOpening(std::size_t row, Opening opening);
    // `text`, the row as an answer shows it with its links made, as it stands directly under the row `above` (0: under
    // no row). The upper of the two keeps the link, with its tooltip and what a click on it does.
    std::string Continued(std::string text, std::size_t row, std::size_t above) const;
    // What a row is about, by that thing's link: the place the row opens with (no waypoint, which belongs to the link
    // before it), else what its lookup registered (AddOpening). Empty where neither is known.
    std::string ThingOf(std::size_t row) const;

    // The entries of its list that a conclusion names and that have no row of their own for it, by their links:
    // "[npc] drops [item] and 4 more". An answer that shows the conclusion has listed them (HeadsOf).
    void AddNamed(std::size_t row, std::vector<std::string> things);
    // Empty for a row nothing was said about.
    std::vector<std::string> const& NamedIn(std::size_t row) const;

    // A part of an entry that may be the same on every entry of its list ("needs level 68"), as the row writes it. When
    // the lookup is over and all of them have it, it goes out of the rows, and `said` goes behind the row that stands
    // over the list, a sentence with a space in front; empty where that row says as much already.
    void AddTag(std::size_t row, std::string part, std::string said = {});

    // What follows the row, as sentences of their own, where it is the one entry an answer shows in full. A lookup
    // gives it to the entries of a list it ranks; the composer picks the entry (see ComposeAnswer).
    void AddMore(std::size_t number, std::string more);
    // Empty for a row that has nothing more to say.
    std::string const& MoreOf(std::size_t number) const;

    // Puts a sentence behind a row: what bars the character from the thing a line is about, which became the
    // conclusion that opens the answer after it was written.
    void Extend(std::size_t number, std::string const& sentence);

    // Withdraws a row the model is not shown after all.
    void Hide(std::size_t number);

    // Takes one part out of every row after the first `from`: a tag that a verdict row of the same lookup
    // already says for all of them ("not an upgrade" on every row under "none of these is an upgrade"). `rows`: of no
    // more rows than that.
    void DropPart(std::size_t from, std::string_view part, std::size_t rows = std::string::npos);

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

    // The groups of Wholes() of two entries or more, each in the order of its text. FillPinned shows the whole
    // group wherever the answer shows one of them, so the model does not decide which of them survive.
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
    void NoteCut(std::vector<std::size_t> kept, std::size_t hidden);
    std::vector<Cut> const& Cuts() const { return _cuts; }
    // How many more entries exist than the answer shows, over the cut lists the answer lists from: a list
    // shown whole (every kept entry) or in part (three or more of them; one or two entries are a pick, not a list).
    std::size_t HiddenBehind(std::vector<std::size_t> const& listed) const;
    // How many cut lists that count comes from: with two or more (quests and gear in one answer) the line
    // says so, since one bare count under the last row read as belonging to that row's list alone.
    std::size_t ListsBehind(std::vector<std::size_t> const& listed) const;
    // The same list by list: how many entries each cut list hides, with the rows of it the answer shows. The
    // count then goes directly under those rows ("66 more not shown" for the quests stood under the gear rows).
    std::vector<std::pair<std::size_t, std::vector<std::size_t>>> CountsBehind(std::vector<std::size_t> const& listed) const;

    // The line KeepTopRows writes under a list it cut, and what it says as numbers.
    struct CutLine
    {
        std::string Text;
        std::size_t Plain = 0;      // the entries above it that lost their row and kept their text
        std::size_t Unlisted = 0;   // the entries it took out of the text
        bool        Ranked = false; // those lost theirs because they rank lower
    };
    void NoteCutLine(CutLine line) { _cutLines.push_back(std::move(line)); }
    // The one a line of a lookup result is; nullptr for any other line.
    CutLine const* CutLineAt(std::string_view line) const;

    // Every row in handle order, a withdrawn one as an empty string: for saving a question and
    // loading it again.
    std::vector<std::string> const& All() const { return _rows; }
    void Load(std::vector<std::string> rows) { _rows = std::move(rows); }

    // Renumbers the rows after the first `from`: `order` lists their present numbers in the order
    // they are to have. A row it does not name is withdrawn.
    void Reorder(std::size_t from, std::vector<std::size_t> const& order);

    // -----------------------------------------------------------------------------------------
    // What the rows are, as data: kinds, lookups and lists. The composer (AICompanionCompose.h) reads
    // only this; Pinned, NoteLeads and the count functions above serve the assembly it replaces.
    // -----------------------------------------------------------------------------------------

    // How often the words of a recorded result had to be read to learn what its rows are (see AdoptMarkers):
    // nothing for a lookup that ran. Its lists are the parts of its text, which a line that ends in a colon
    // opens; how many such lines there were is counted beside it.
    struct Adoption
    {
        std::size_t Verdicts = 0; // rows taken for a verdict by the "Verdict (worked out by the server)" line
        std::size_t Nos = 0;      // rows taken for a "no" by "(this says no; the server shows it first)"
        std::size_t Wholes = 0;   // "show every one" and its like, taken for the word of the lookup
        std::size_t Sections = 0; // lines that end in a colon, over the lists they head

        std::size_t Sum() const { return Verdicts + Nos + Wholes + Sections; }
    };

    struct Lookup
    {
        std::string              Kind;          // what kind of lookup it was ("find gathering")
        std::string              Arguments;     // its arguments as JSON text
        bool                     Usable = true;
        bool                     OwnLists = false; // it opened its lists itself (BeginList)
        std::vector<std::size_t> Rows;          // its rows that can be used, in handle order
        std::size_t              Subject = 0;   // the row of the one thing it explains (NoteSubject); 0: none
        bool                     Scored = false; // its list is ranked by a score for the character (NoteScored)
        bool                     Nearest = false; // its list is the nearest few of many (NoteNearest)
        std::size_t              CountOf = 0;     // its list is counted by this part of what it lists (NoteCountOf)
        std::string              CountSays;       // what is counted, in words; empty: a conclusion has told it
        std::string              Entries;         // what its entries are, for the count line (NoteEntries)
        std::string              Order;           // what its first entries are of all of them (NoteOrder)
        std::optional<std::size_t> ReadFirst;     // its list goes by turn, that many entries are due (NoteReadFirst)
        bool                     Offer = false;   // it lists what else could be done (NoteOffer)
        bool                     Names = false;   // an offer of names alone, to look one of them up (NoteOffer)
        std::string              Whole;           // what it is one part of (NotePart); empty: nothing
        std::string              About;           // the one thing it is about (NoteAbout); empty: not said
        std::uint8_t             Way = 0;         // how closely it says how to come by that thing (NoteAbout)
        bool                     Several = false; // it answers for several things one by one (NoteSeveral)
        bool                     NotNow = false;  // what it is about is not on now (NoteNotNow)
        bool                     SaysWhole = false; // it, or a list of it, is the whole answer (WholeInOrder ...)
        Adoption                 Adopted;
    };

    struct List
    {
        ListSpec                 Spec;
        std::uint16_t            Lookup = 0;      // the lookup it is of, counted from 1
        // The row that says what its entries are: its Header row, or the verdict row registered as its head
        // (LeadPlace::Heads, "[npc] drops these."); 0 when it has none.
        std::size_t              Head = 0;
        std::vector<std::size_t> Members;         // the entries that kept their handle, in handle order
        std::size_t              Hidden = 0;      // entries beyond those, which the lookup held back
        bool                     Unwritten = false; // a line under its last entry says how many those are
        std::size_t              Taken = 0;       // entries that open the answer and were taken out of it (TakenChar)
        // What an answer leaves out of it is said as a number, and its entries share the answer's budget: a
        // list its lookup cut, or one of four or more entries of one kind. Shorter ones are facts about a thing.
        bool                     Counted = false;
    };

    // A lookup begins: the rows registered until EndLookup are its rows. `kind` names the kind of lookup, as
    // NoteLeads is given it. Returns the lookup's number, counted from 1.
    std::uint16_t BeginLookup(std::string kind, std::string arguments);
    // The lookup is over and `result` is the text it returned: its rows are counted, the parts of the text become
    // its lists, unless it opened lists itself, and what each conclusion stands over is noted. Returns the result
    // as the model may read it, without the characters that are for the row book.
    std::string EndLookup(std::string result, bool usable);
    // Opens a list of the lookup that is running: the Plain rows registered from here on are its entries, a
    // Header row is its head, a Verdict or No row stands over it. Returns the list's number, counted from 1.
    std::uint16_t BeginList(ListSpec spec);
    // The lookup that is running explains one thing, and `link` is how that thing's own row opens ("[[item:17744]]",
    // or "[[spell:" where every row is of the one spell). When the lookup is over, the first of its rows that
    // opens so is its Lookup::Subject: an answer that names no row at all shows it with its sentence (see
    // ComposeAnswer). An empty link takes the word back.
    void NoteSubject(std::string link);
    // The lookup that is running ranked its list by a score for the asking character: only such a list has an
    // entry that scores highest for it (an item list sorted by item level has none).
    void NoteScored();
    // The list of the lookup that is running holds the nearest few of many: a model that writes the whole answer
    // itself reads those as the answer (CodelessView). How many more there are is for the lookup to say, as of any
    // list it cuts: under an answer of rows that number is counted.
    void NoteNearest();
    // The number of entries the lookup that is running gives its list is that of a part of what it lists (the kinds
    // near the character's level, of all it can fight; the quests in progress, of the whole log). `says` tells what
    // is counted, the whole with its part or the part by its name: a model that writes the whole answer itself reads
    // that in the place of `part` (CodelessView), which it took for the whole. Empty where the lookup's conclusion has
    // told how many there are: that model reads no number then.
    void NoteCountOf(std::size_t part, std::string says);
    // What the entries of the lookup that is running are ("other gear slots"), for the line under an answer of rows
    // that counts those it leaves out: "2 more" under slots that a conclusion had counted read as two of any kind.
    void NoteEntries(std::string what);
    // What the first entries of the list of the lookup that is running are of all of them, as a name for them ("the
    // most common"): where the list is cut, a model that writes the whole answer itself says with the picks how many
    // there are and that these are those (CodelessView).
    void NoteOrder(std::string first);
    // The list of the lookup that is running goes by turn, as a quest log: its first `entries` can be acted on now
    // (the quests to hand in). A model that writes the whole answer itself always reads those, and of what comes
    // later only the entries with a row (CodelessView). In an answer of rows they come with the lookup's opening
    // (Due), and KeepTopRows cuts none of them.
    void NoteReadFirst(std::size_t entries);
    // The rows of a lookup's entries that can be acted on now (NoteReadFirst), at most MaxPinnedEntries of them.
    std::vector<std::size_t> Due(std::uint16_t lookup) const;
    // How many entries of the lookup that is running can be acted on now.
    std::size_t DueHere() const { return _openLookup ? _lookups[_openLookup - 1].ReadFirst.value_or(0) : 0; }
    // The lookup that is running lists what the character could do next (the quests to pick up), which is looked up
    // beside many questions: next to another lookup its verdict does not open the answer (see ComposeAnswer).
    // `names`: it holds only the names that may be meant, and the lookup of one of them answers: no row of it opens
    // an answer before the model has written (see RowStream).
    void NoteOffer(bool names = false);
    // The lookup that is running answers for one part of a whole and another call has the rest (the herbs of a zone,
    // and its ore); `whole` names that whole. Asked in one round each part opens with its own row (see RowStream):
    // neither answers the question alone, so there is nothing to choose between them.
    void NotePart(std::string whole);
    // The lookup that is running is about one thing, `thing` by a name the lookups make up for it ("item 2470"), and
    // `way` says how closely it tells how to come by it: 0 what it is, 1 where it comes from, 2 the way there or who
    // sells it near, 3 that it is the one to go to. Of lookups on one thing in one round the closest opens the answer
    // (see RowStream): what a thing is was looked up beside it.
    void NoteAbout(std::string thing, std::uint8_t way);
    // The lookup that is running was asked for several things and answers for one after the other, each with its own
    // conclusions. None of those answers the question ("which of those can I use" opened with the one that cannot be
    // used), so no row of it opens the answer before the model has written (see RowStream).
    void NoteSeveral();
    // The lookup that is running is about something that is not on now (a holiday that does not run), and the first
    // conclusion it writes says so. That opens the answer whatever is looked up beside it (see RowStream): the zone a
    // festival is held in opened it with its levels.
    void NoteNotNow();

    RowKind KindOf(std::size_t row) const;
    // Whether a conclusion was registered for the whole of its lookup (LeadPlace::Opens). Never one read from a
    // recording's words, which do not say it.
    bool Opens(std::size_t row) const;
    // Whether the kind of a row was read from the words of a recording, not registered by its lookup.
    bool Adopted(std::size_t row) const;
    // Whether a row stands under the heading of an aside (AsideMark).
    bool Aside(std::size_t row) const { return _asides.count(row) != 0; }
    std::uint16_t LookupOf(std::size_t row) const; // 0: registered outside any lookup
    std::uint16_t ListOf(std::size_t row) const;   // 0: in no list
    std::vector<Lookup> const& Lookups() const { return _lookups; }
    std::vector<List> const& Lists() const { return _lists; }
    // Groups of rows that are shown whole together (see ListSpec::Whole): each in handle order.
    std::vector<std::vector<std::size_t>> const& Wholes() const { return _wholes; }

    // The rows a Verdict, No or Header row stands over, in handle order: the entries of its own list, or of
    // its whole lookup when it was registered before any list or in a list without entries. A verdict that
    // is all its lookup returned also stands over the rows of the other lookups of the same kind and place.
    std::vector<std::size_t> Under(std::size_t lead) const;

    // Whether a "no" still stands. One beside rows of its own stands until a later lookup registers a plain
    // row; one that is all its lookup returned (a verdict alone counts as a "no") until a later lookup of the
    // same kind does, or, for a verdict that links a thing, until a later lookup has a row that opens with that
    // thing. A "no" that no longer stands was answered by that later lookup (a retry elsewhere, another way to the
    // same thing) and is shown only with the rows it stands over.
    bool Standing(std::size_t noRow) const;

    // The rows that open the answer whatever the model writes: the "no" rows that stand, then the verdicts
    // registered for the whole of the only lookup that has rows. In handle order within each. With `pastOffers`
    // the lookups that only offer something (NoteOffer) are not counted among those that have rows.
    std::vector<std::size_t> Certain(bool pastOffers = false) const;

    // For a replay only: what a recorded result says in words alone. Called once the lookup has begun and before
    // anything reads the text. A row still Plain on a line that begins with VerdictPrefix becomes a Verdict (a No
    // with the "says no" words, a head with HeadMark), "show every one" and its like get back the characters the
    // recording lost, and the lines that say how many entries were left out are noted. Returns the text to go on
    // with. A lookup that runs says all of it when it registers its rows: nothing here is read for a player.
    std::string AdoptMarkers(std::string_view result);

    // Everything above as JSON, for the evaluation record ("row_meta"), and back. With the rows themselves
    // (All / Load) it restores the book exactly, the pins, verdicts and cuts of the old assembly included.
    nlohmann::json Meta() const;
    void LoadMeta(nlohmann::json const& meta);

private:
    void GrowMeta();
    void ReadParts(std::string_view result);
    void CloseLookup();
    void SettleTags();
    bool IsNoLike(std::size_t row) const;
    bool HasPlainRows(std::uint16_t lookup) const;

    std::vector<std::string> _rows; // a withdrawn row is empty
    std::map<std::size_t, std::string> _more; // by row, for the rows that have more to say (AddMore)
    std::map<std::size_t, std::set<std::string>> _facts; // by row, for the rows whose lookup says what they state
    std::map<std::size_t, Opening> _openings; // by row (AddOpening)
    std::map<std::size_t, std::vector<std::string>> _named; // by row (AddNamed)
    std::map<std::size_t, std::pair<std::string, std::string>> _tags; // by row, until the lookup is over (AddTag)
    std::vector<bool> _held;        // rows not handed out yet; shorter than _rows when later rows are not held
    std::vector<std::vector<std::size_t>> _pinned;
    std::vector<Cut> _cuts;
    std::vector<CutLine> _cutLines;
    std::vector<Lead> _leads;
    std::map<std::string, std::vector<std::size_t>> _lookupRows;  // the plain rows each kind of lookup gave
    std::map<std::string, std::vector<std::size_t>> _aloneLeads;  // positions in _leads of verdicts alone in their result

    // By row, as long as _rows once a kind or a lookup was registered.
    std::vector<RowKind>       _kinds;
    std::vector<LeadPlace>     _places;     // of a conclusion; of no meaning for an entry
    std::vector<bool>          _adopted;
    std::vector<std::uint16_t> _lookupOf;
    std::vector<std::uint16_t> _listOf;
    std::vector<Lookup> _lookups;
    std::vector<List>   _lists;
    std::vector<std::vector<std::size_t>> _wholes;
    std::map<std::size_t, std::vector<std::size_t>> _over; // a verdict row and the rows of its own lookup under it
    std::set<std::size_t> _asides;
    std::map<std::size_t, std::pair<std::uint32_t, std::uint32_t>> _levels; // by row (AddLevels)
    std::uint16_t _openLookup = 0;          // the lookup that is running, counted from 1; 0: none
    std::uint16_t _openList = 0;            // the list its rows go to; 0: none
    std::vector<std::size_t> _openCuts;     // positions in _cuts of the cuts noted while it ran
    std::string _openSubject;               // how the row of the one thing it explains opens (NoteSubject)
};

// The most entries of a pinned group that are shown; the rest is counted as "more not shown".
inline constexpr std::size_t MaxPinnedEntries = 14;
// The same for a list the player asked for whole (a lookup called with "all"): as many as the longest lists the
// lookups write. With fourteen, "show all" gave fourteen of twenty-six.
inline constexpr std::size_t MaxAskedEntries = 40;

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

// The row a line of a lookup result is the entry of: the last handle on it. 0 for a line without one.
std::size_t RowOnLine(std::string_view line);
// A lookup's text without the characters that are for the row book (RowBookChars), where no book takes them out.
std::string WithoutRowBookChars(std::string text);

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

// A lookup result as a model reads it that writes the whole answer itself (a style without rows): the lookup's
// own text, without what only means something beside rows. The row codes go. What the server concluded about
// one entry stays on that entry's line, said in words. A verdict that says no loses the note that the server
// shows it. Of the note under a list KeepTopRows cut, only how many entries there are in all is left.
// With `rows` the model also reads what the rows hold: an entry that has a row reads "<the row in plain words>.
// Also: <the entry's own line>" (`plain` gives a row as the player reads it; a place the row names stands in it as
// its marker, with that name, and not once more in the entry's own line), a verdict line keeps its opening words in
// front, and the note under a cut list becomes the server's count of the entries, so that the model need not count
// them. Of a list or section the lookup cut, however short, the entries without a row are left out: given them all, the
// model retold up to 36, one a line, and the server adds no count to such an answer. How many entries there are in all
// stands in their place, and in that of the lookup's own "14 more not listed": under a part of the result with the
// words of its heading, and not where a conclusion has that number. Not where the result says it is
// whole, not what is due in a list that goes by turn (RowBook::NoteReadFirst), and not an entry with something in it
// that `question` names (`nameOf`: the name of a thing, by "npc:12"; of a place, "loc:33:32.5:29.3", its zone's).
// With `nameEnds` (how many bytes at the end of a text are a place's name) a place marker holds its place's name:
// "[[loc:33:32.5:29.3:Grom'gol Base Camp]]".
// With `rows`, what the entries of a list share (the place they are in, a price, a level, a side) stands once above
// them and in none of them. `shared` gets that by row codes, for a model that reads the result with the codes
// (AICompanion.SecondAnswerContinues).
std::string CodelessView(std::string_view result, RowBook const* rows = nullptr,
    std::function<std::string(std::string const& row)> const& plain = {}, std::string_view question = {},
    std::function<std::string(std::string_view target)> const& nameOf = {},
    std::function<std::size_t(std::string_view text)> const& nameEnds = {}, std::string* shared = nullptr);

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

// Puts the rows in place of the handles in a piece of the model's answer (complete lines).
// "R3" on a line of its own, also as "- R3", "1. R3", "**R3**", "[[R3]]", "R3: a few words" or
// "R3, R5", becomes the row or rows. A handle inside a sentence becomes the row's link. A line
// that is a handle nobody gave out is dropped; text that merely looks like one ("R2-D2") stays.
//
// Words of its own that the model adds after a handle ("R3: needs a group") are kept, dimmed and cut
// to a few words, behind a row that is not a whole sentence of its own.
//
// Handles joined into one word are read as well. "R10-R8-R6" is those three. "R2-R4", "R2 to R4"
// and "R4 through R2" are a range. When both ends are entries the answer has listed, it is the
// entries listed from the one to the other; otherwise every row from the one to the other, or
// just the two ends when that is too many for a sentence. `listed` remembers the handles shown as
// entries, so an answer that arrives in pieces is read as one; without it each call stands alone.
std::string ExpandRows(std::string_view text, RowBook const& rows, std::vector<std::size_t>* listed = nullptr);

// ---------------------------------------------------------------------------------------------
// The model's text read line by line, for the composer (AICompanionCompose.h). The same reading of
// codes as ExpandRows, given out as data instead of as finished text.
// ---------------------------------------------------------------------------------------------

// One line of the model's text: whether it lists rows by their codes, and which.
struct CodeLine
{
    enum class Type : std::uint8_t
    {
        Text,   // words of the model's own (codes may stand inside them: see NameRows)
        Blank,
        Entry,  // codes and nothing else but a note: "R3", "- R3", "R3, R5", "R2-R4", "r2 to r4", "R3: a few words"
        Nothing // a code nobody gave out, or what is left of one ("R", "RR1"): the line shows nothing
    };

    Type                     Kind = Type::Text;
    std::vector<std::size_t> Rows; // Entry: the rows listed, in the order written, each once
    std::string              Note; // Entry: the model's words behind the codes, a code inside them as written
};
CodeLine ReadCodeLine(std::string_view line, RowBook const& rows, std::vector<std::size_t> const* listed = nullptr);

// A line of the model's own words with the row codes in it put into words.
struct NamedLine
{
    // The line with every code as its row's link, or the label the row opens with. A row that opens with a
    // styled part is named by its first real link ("[[warn:from level 18]]  [[quest:5]]" is the quest).
    std::string              Text;
    // The rows the codes stand for, in the order written, each once.
    std::vector<std::size_t> Rows;
    // A code in the running words stands for a row that neither a link nor a label can name ("R2 is nearest"
    // for "minimum level 35"): the line cannot be shown, its rows are shown in its place.
    bool                     Unnamed = false;
    // Rows that were only pointed at beside the words, in round brackets ("... needs 200 (R8)") or as a label
    // ("R5: you lack Mining"), and that no link can name: the pointer is gone from Text and the rows are to
    // be shown. They are among Rows as well.
    std::vector<std::size_t> Beside;
};
NamedLine NameRows(std::string_view line, RowBook const& rows, std::vector<std::size_t> const* listed = nullptr);

// A piece of an answer the model writes alone after it has read the row codes (AICompanion.SecondAnswerContinues),
// without them: a code in a sentence is the name of its row (NameRows), a line of codes alone is those rows, and a line
// that is a code nobody gave out goes. `whole`: the piece is complete lines. A line that is still being written waits
// while it is codes alone: words may follow.
std::string WithoutCodes(std::string_view text, RowBook const& rows, bool whole);

// As NamedMoreThanWritten above, for a line whose codes were named by NameRows (`realLinks`: a row that opens
// with a styled part counts by its first real link).
bool NamedMoreThanWritten(std::string_view written, std::string_view linked, RowBook const& rows, bool realLinks);

// Keeps back the start of an answer until it is clear where the answer begins, and drops what
// the model wrote before it. With rows the answer begins at the first entry (a line that is a
// handle some lookup gave out): the style asks for the list first, so sentences in front of it
// are the model thinking aloud. Short lines with a link of their own in front of it are entries
// the model wrote itself and stay. Without any entry the whole text of the last round is the answer: what an
// earlier round wrote ends with a RoundMark, and no draft is told by its words.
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

    // The text dropped last is not dropped after all (it turned out to be the model's sentence, written in
    // front of its list): returns it and forgets it. Empty when nothing was dropped.
    std::string TakeBack();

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
// 2. else the first whose link `shown` holds, what the answer has shown before (the item's rows, where the item
//    is what the answer is about);
// 3. else the first.
std::string_view ChooseLinkTarget(std::string_view text, std::size_t begin, std::size_t end,
    std::string_view targets, std::string_view shown = {});

// For an addon that does not know place links with a label (protocol 2 and older):
// "[[loc:440:58.9:53.0:Tanaris]]" becomes "[[dim:Tanaris]]  [[loc:440:58.9:53.0]]", the name as a
// plain part in front of the link, as rows were written before.
std::string UnlabelPlaces(std::string_view text);

// Where the marker that opens at `at` ("[[") closes: the position of its "]]", or npos when it does
// not close on the same line within a marker's length. An unclosed "[[" is then ordinary text.
std::size_t MarkerEnd(std::string_view text, std::size_t at);

// The link of a place a walk leads to holds the length of that walk behind the place's name, for the link's tooltip
// alone: "[[loc:440:51.0:29.3:Gadgetzan>2706 yd S]]". WithoutWalk gives the inside of such a marker, or its label, as
// everyone else reads it: "...:Gadgetzan". A waypoint (":>193 yd SW;Gadgetzan") has its distance in front of the name
// and is given back as it is. WithoutWalks does it for every place link of a text.
std::string_view WithoutWalk(std::string_view place);
std::string WithoutWalks(std::string_view text);

// For a marker of a kind that does not exist ("[[zone:Tanaris]]", "[[Tanaris]]"): the text to show
// in its place. Empty for the kinds that do exist.
std::string UnknownMarkerText(std::string_view marker);

// What a tooltip says ("(skill 300)"), behind the name it belongs to in a text the model reads: " (tooltip: skill
// 300)". As a bare "(skill 300)" it was one more fact to tell, and the player has it in the tooltip.
std::string TipWords(std::string_view text);

// "see quest:123 for that" becomes "see [[quest:123]] for that": an id written without its brackets
// is still a reference. Ids inside markers are left alone.
std::string WrapBareIds(std::string const& text);

// At most `maxBytes` of `text`, ending at a line break when there is one, so nothing is cut in the
// middle of a line (or of a handle, or of a UTF-8 sequence).
std::string CutAtLine(std::string text, std::size_t maxBytes);

// ---------------------------------------------------------------------------------------------
// The link list of a question: an answer the model wrote alone is run through it
// ---------------------------------------------------------------------------------------------

// Adds a thing to a link list: `name` as it may stand in an answer, `target` the link it becomes ("item:17744",
// "loc:440:51.0:29.3:Gadgetzan"). Several things of one name are kept as "a|b", the first seen first.
void AddLinkName(std::map<std::string, std::string>& names, std::string const& name, std::string_view target);

// Adds every thing of `more` behind what `names` holds: the thing a name stood for first stays its first.
void MergeLinkNames(std::map<std::string, std::string>& names, std::map<std::string, std::string> const& more);

// The name a link shows ("item:17744" gives "Heart of Noxxion"); empty for a thing that is not to be listed.
using LinkNameOf = std::function<std::string(std::string_view target)>;

// Adds what `text` links (a registered row, or the text of a lookup result): every item:N, quest:N, npc:N,
// dungeon:N, object:N and spell:N under the name `nameOf` gives it, and every place a row labels
// ("[[loc:440:51.0:29.3:>2706 yd S;Gadgetzan]]") under that label. Beyond `max` names no new one is taken.
void CollectLinkTargets(std::string_view text, LinkNameOf const& nameOf, std::map<std::string, std::string>& names,
    std::size_t max);

// The same for every row a lookup result gives a code ("... || handle R3").
void CollectRowLinks(std::string_view result, RowBook const& rows, LinkNameOf const& nameOf,
    std::map<std::string, std::string>& names, std::size_t max);

// What an answer of rows was about and what it listed, as links, for the next question ("it", "there", "the first
// one"). Things and places that stand only in the remark of a row are neither: read from the text of the answer, "the
// first one" after a quest log was the creature its first quest asks for, and "there" after the way to Desolace the
// zone that way leads over.
struct AnswerHeads
{
    std::uint32_t            Goal = 0; // the area a way leads to, as its lookup says it (RowBook::NoteAbout); 0: no way
    std::string              Thing;   // empty: the answer was about a place, or about nothing with a link
    std::string              Place;   // where that thing stands, or the place itself
    std::vector<std::string> Entries; // the thing each entry is about, in the order shown
};

// `opening`: the row that says what the answer is about; `shown`: the rows shown, in that order.
AnswerHeads HeadsOf(RowBook const& rows, std::size_t opening, std::vector<std::size_t> const& shown);

// How many words the longest name of a link list has.
std::size_t LongestNameWords(std::map<std::string, std::string> const& names);

// The text of an answer the model wrote alone, with the names of the link list as links. A name is matched on
// whole words, and the longest one that stands at a place wins ("Two-Handed Axes" before "Axes"); nothing
// inside a [[...]] marker is touched. A name right behind its own kind and id ("object:176404 Mailbox") is one
// link, a name in the square brackets a row's plain words put around a link ("[Bows]") is that link, and a
// place's name in front of a [[loc:...]] marker is that marker's label (and goes where the marker has it already);
// in front of a capitalised word it only begins a longer name ("Orgrimmar Grunt") and is left alone. Of several
// things of one name the one whose id stands behind the name is meant, else the first seen (ChooseLinkTarget); a
// thing that is also listed under a
// label with a bracket ("Fireball (Rank 3)" beside "Fireball") is the one of the label that is written, and the
// bracket stays in the text. Money written coin by coin ("0g 12s 60c") becomes [[money:1260]], which is shown
// the way a row shows money.
std::string LinkListed(std::string_view text, std::map<std::string, std::string> const& names);

// Things and places by their kind and id ("item:17744", "loc:440:51.0:29.3").
using TargetSet = std::set<std::string, std::less<>>;

// Adds every thing and place that `text` holds by its id (a character state, a lookup result, a row).
void CollectTargets(std::string_view text, TargetSet& targets);

// The text of an answer the model wrote alone, with a link only to what it was given: a marker, or a bare id, of a
// thing or place that is not in `given` stays as plain words ("[[item:999]]" is "item 999", a place its label or its
// coordinates). The id alone decides. What holds no id (a member, a name, money) is left as it stands.
std::string GivenLinks(std::string_view text, TargetSet const& given);

// Where a piece of the model's text that is still arriving has to stop for now: in front of a marker that is
// not closed yet ("... [[loc:440:38"), or of a single "[" at its very end, which may open one.
std::size_t OpenMarkerStart(std::string_view text);

// How much of a line the model is still writing can go on to the player, links made: all of it but its last
// `words` finished words and the word being written. With as many words as the longest name of the link list
// has, a name is whole, and matched before any shorter one, when its first word is passed on. A marker counts
// with the word it stands in, and so does what stands in round brackets. `longNames`: the names of the list that
// have more words than that; where the line ends in the beginning of one, it stays back from the word that
// name begins in, however many words have come since.
std::size_t SettledLength(std::string_view line, std::size_t words, std::vector<std::string> const& longNames = {});

// Where the beginning of one of `names` starts that a line still being written ends in ("... then The Culling
// of" for "The Culling of Stratholme"). The length of the line when it ends in the beginning of none.
std::size_t UnfinishedNameStart(std::string_view line, std::vector<std::string> const& names);

// Whether an answer that no lookup stands behind comes from what the model knows: it links nothing, states no
// number that `given` holds (the character state and the conversation before), and does state a number or a name
// that neither `given` nor the question holds. An answer that states neither ("Your quest log is empty.", "Which
// quest do you mean?") is not one. `answer`: with its styled parts as plain words (PlainStyles).
bool FromMemory(std::string_view answer, std::string_view given, std::string_view question);

// What the addon would read wrong in the text of one D message (DeltaPieces in AICompanionProtocol.h): it is longer
// than a message, an escape or a link is not whole in it, or a [[marker]] stands in it as text. Empty: nothing.
std::string DeltaProblem(std::string_view piece);

// Runs the built-in checks of the functions above. Returns one line per failure; `passed` receives
// the number of checks that held.
std::vector<std::string> RunSelfTests(std::size_t& passed);
}

#endif
