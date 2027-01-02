/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "AICompanionSession.h"
#include "AICompanionChecks.h"
#include "AICompanionCompose.h"

#include "AICompanionConfig.h"
#include "AICompanionLlm.h"
#include "AICompanionNames.h"
#include "AICompanionProtocol.h"
#include "AICompanionSnapshot.h"
#include "AICompanionSpellText.h"
#include "AICompanionTools.h"
#include "Chat.h"
#include "Group.h"
#include "DBCStores.h"
#include "Log.h"
#include "MapMgr.h"
#include "ObjectAccessor.h"
#include "ObjectGuid.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "SharedDefines.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StringFormat.h"
#include "WorldPacket.h"
#include "WorldSession.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// mod-playerbots is optional: without it nobody counts as a bot and travel moves only the player.
#if defined(__has_include)
#  if __has_include("PlayerbotMgr.h")
#    include "PlayerbotMgr.h"
#    define AICOMPANION_HAVE_PLAYERBOTS 1
#  endif
#endif

namespace AICompanion
{
namespace
{
bool IsPlayerbot([[maybe_unused]] Player* player)
{
#ifdef AICOMPANION_HAVE_PLAYERBOTS
    return sPlayerbotsMgr.GetPlayerbotAI(player) != nullptr;
#else
    return false;
#endif
}

using Clock = std::chrono::steady_clock;

// A request may arrive in this many addon messages at most.
constexpr uint32 MaxRequestChunks = 32;
// Addon messages sent to one player per flush; bounds the push rate while a reply streams.
constexpr uint32 MaxPiecesPerFlush = 4;
constexpr std::size_t MaxReasonBytes = 150;
// Model turns per request: each round of tool calls costs one, the answer costs the last.
constexpr uint32 MaxRounds = 6;
constexpr uint32 MinRoundSeconds = 3; // with less time left than this a model call is not started
constexpr uint32 MaxRetryPause = 10;  // seconds
// Of the request that primes the model server's cache: the part of it that a shutdown cannot cut short.
constexpr uint32 MaxPrimerConnectSeconds = 2;
constexpr uint32 MaxLookupsPerQuestion = 8;
constexpr uint32 MaxMissedRounds = 2;  // rounds of lookups finding nothing before the server says so itself
constexpr double SlowLookupMs = 50.0; // a lookup slower than this is logged as a warning
// No lookup is begun in a world update that has spent this long on lookups: the rest waits for the next one.
constexpr std::chrono::milliseconds LookupTimePerUpdate{ 25 };
constexpr std::size_t MinMemberLinkBytes = 5;
constexpr std::size_t MaxLinkNamesKept = 2000; // CollectLinkNames stops at 3000
constexpr std::size_t MaxToolResultBytes = 64000;

// AICompanion.EvalAlsoModel and AICompanion.Answer "both": the second answer of a question, which the model writes
// alone, as the worker hands it over.
struct ModelAnswer
{
    std::string Raw;   // as the model wrote it
    std::string Error; // why there is none, or what went wrong with it; empty when it worked
    double      Seconds = 0.0;
    uint32      PromptTokens = 0;
    uint32      CachedTokens = 0;
    uint32      CompletionTokens = 0;
};

// One lookup result as that answer reads it.
struct CodelessResult
{
    std::size_t Message = 0;   // which of the job's messages holds the result
    std::size_t ViewBytes = 0; // how much of that message is the result; behind it stand the server's notes
    // The result without row codes; of an answer that goes on behind the row answer, which has read it as it was sent,
    // what its entries share (CodelessView).
    std::string Text;
};

// One call to the model as the evaluation record keeps it: how long it took in all and up to its first piece
// of output (StreamResult::FirstTokenMs), and the tokens the server counted for it.
struct CallTiming
{
    double Ms = 0.0;
    double FirstTokenMs = 0.0;
    uint32 PromptTokens = 0;
    uint32 CachedTokens = 0;
    uint32 CompletionTokens = 0;
};

struct Job
{
    std::string    Id;
    std::string    UserText;
    std::string    LookupNote;            // the lookups that gave something, for the history
    std::string    PreviousAbout;         // the state's line on what the answer before was about: record, words check
    nlohmann::json Messages; // owned by the worker once queued
    StreamSink     Sink;

    // Tool calls waiting for the world thread, which fills in their results
    // and clears ToolsPending. Guarded by Sink.Mutex.
    std::vector<ToolCall>   ToolCalls;
    bool                    ToolsPending = false;
    std::condition_variable ToolSignal;

    // The round of tool calls being answered: Served of them are, the others wait for the next world update
    // (LookupTimePerUpdate). RoundLookups: how many lookups the row book held when it began. World thread only.
    std::vector<ToolCall> Serving;
    std::size_t           Served = 0;
    std::size_t           RoundLookups = 0;

    // Fixed when the job is created; the worker only reads it.
    AnswerStyle Style;

    // For questions asked from the console: what is written to the evaluation file. Lookups and
    // Rounds are filled in on the world thread only.
    bool              Eval = false;
    uint32            Level = 0; // the asking character's; 0: a replay of a recording that does not hold it
    Clock::time_point Started{}; // of every question: its time (AICompanion.RequestDeadlineSeconds) counts from here
    nlohmann::json    Lookups = nlohmann::json::array();
    uint32            Rounds = 0;

    // Lookups of this request that could not be carried out, as name + arguments. World thread only.
    std::unordered_set<std::string> FailedLookups;
    uint32 LookupCount = 0;

    // The model called general_knowledge, and no later round of lookups found anything: the answer comes from what
    // the model knows, and under a row answer put together when it is complete the server says so (Flush).
    // LinesBelowWords: how many lines of a composed answer stand under the model's last line of its own. World
    // thread only.
    bool        GeneralKnowledge = false;
    std::size_t LinesBelowWords = 0;

    // The lines of the server's under the model's words in the answer ("(N more not shown)", GeneralKnowledgeLine),
    // as they stand in it: the history text leaves them out. World thread only.
    std::vector<std::string> CountLines;
    std::size_t LeftOut = 0; // how many entries the count lines among them say the answer does not show

    // The line rules' memory for a row answer; one the model writes alone has none. World thread only.
    LineTidier Tidy;
    bool       Finished = false; // the last piece of the answer has been prepared for sending

    // Keeps the start of the answer back until it is known where the answer begins, and remembers
    // what it dropped in front of it. Only used by styles that work with rows. World thread only.
    LeadTrimmer Lead;

    // The handles the answer has shown as entries so far: a range ("R2-R6") means those of them
    // that lie between its ends. World thread only.
    std::vector<std::size_t> Listed;
    bool WordsFirst = false; // words of the model's stand in front of them in the complete answer

    // AICompanion.StreamRows: the answer goes out while the model writes it, each row when its code has arrived.
    // Stream is fixed when the job is created. Early: the rows that went out before the model wrote the answer.
    // FirstOut, FirstRow, LastRow: when the first text of any kind, the first row and the last row went to the
    // player, also of an answer the composer put together. World thread only.
    bool                     Stream = false;
    RowStream                Rowing;
    std::vector<std::size_t> Early;
    Clock::time_point        FirstOut{};
    Clock::time_point        FirstRow{};
    Clock::time_point        LastRow{};
    bool                     TextOnTheWay = false; // something of the answer is in the outbox (NoteSent)
    bool                     RowsOnTheWay = false; // a row is in the outbox: LastRow is when that is empty

    // AICompanion.CacheBlockTokens: the request as the filler was worked out for it (PlaceFiller); StartBytes is 0
    // when it was not. World thread only.
    PromptShape Shape;

    // Which pinned groups of rows (see RowBook::Pinned) the answer has shown whole. World thread only.
    std::vector<bool> PinnedDone;

    // A replayed question: no character is involved. The state it was asked in and the results of
    // its lookups come from a recording, so the model and the answer rules can be tested on the
    // same data every time. World thread only, except Replay itself, which never changes.
    bool           Replay = false;
    std::string    Character;                          // who asked (for the record)
    std::string    Snapshot;                           // the character state the model was given
    nlohmann::json Recorded = nlohmann::json::array(); // recorded lookups: name, arguments, result
    std::vector<bool> RecordedUsed;

    // Finished lines the lookups of this question registered; the model refers to them by handle
    // ("R3") and the server puts them in. Only used by styles that ask for rows. World thread only.
    RowBook Rows;
    // The results of the lookups of this question, one under the other: what a line of the model's own is held
    // against (UnbackedNames). World thread only.
    std::string Given;

    // A round of an answer that goes out while it is written (one the model writes alone, or AICompanion.StreamRows)
    // goes on to the player as it comes, also before a lookup has returned anything. Loose: what the round writes is
    // then not the answer yet (the worker's). TakenBack: it was not, lookups followed or the call failed, and what
    // went on is taken back (TakePending). Both guarded by Sink.Mutex. Retract: the addon has to be told so.
    // Retracted: how often it was, for the evaluation record. These two are the world thread's.
    bool   Loose = false;
    bool   TakenBack = false;
    bool   Retract = false;
    uint32 Retracted = 0;

    // What the answer checks did (withheld a reply, retried). Written by the worker, read by the
    // world thread only after the job is done.
    std::vector<std::string> Checks;
    // As they are: the model was cut off in the middle of the answer and there is no more of it (Flush says so).
    bool BrokeOff = false;

    // The worker's too: what stands under the newest lookup result and under no earlier one, the style's reminder, with
    // AICompanion.StreamRows behind what the player sees already (ToolCall::Told).
    std::string Reminder;

    // Also the worker's: what the player is told instead of a backend error, and what the model
    // calls of this request used.
    std::string PublicError;
    uint32      ModelCalls = 0;
    uint32      PromptTokens = 0;
    uint32      CachedTokens = 0;
    // The size in bytes of each part of the request, for a question asked from the console: what a smaller
    // prompt would have to cut is measured, not guessed.
    nlohmann::json PromptParts;
    uint32      CompletionTokens = 0;
    uint32      ReasoningBytes = 0;

    // Where the time of the question went, for its evaluation record: when a worker took it off the queue, what
    // the request that primes the model server's cache cost and why it failed when it did, and every model call
    // on its own. The worker's, like the counters above.
    Clock::time_point       Dequeued{};
    double                  PrimerMs = 0.0;
    std::string             PrimerError;
    std::vector<CallTiming> Timings;
    double                  IdleMs = 0.0;       // how long nothing had been asked before it (PrimerGate::Begin)
    double                  PrimerWaitMs = 0.0; // how long it waited for a primer that was running
    nlohmann::json          LastPrimer;         // the last primer sent before its first call, its own or another
    bool                    ServerFailed = false; // the model server failed its last call

    // A question answered with rows gets a second answer, written by the model alone from the same lookups: with
    // AICompanion.EvalAlsoModel a question asked from the console, for its evaluation record only; with
    // AICompanion.Answer "both" a player's own, which is shown that answer under the row answer (ShowModel) while it
    // is being written: what has arrived of it waits in Sink.Held.
    // AlsoModel, ShowModel, Continues, ModelNote and Asked are fixed when the job is created. Results, ModelTools,
    // RowAnswer and SelfAnswered are the worker's, and so is Model until the worker sets ModelDone (guarded by
    // Sink.Mutex). RowsDone and ModelSent are the world thread's.
    bool                        AlsoModel = false;
    bool                        ShowModel = false;
    bool                        Continues = false; // it goes on behind the row answer (MessagesAfter)
    std::string                 RowAnswer;     // what the model wrote as that, its codes included
    std::string                 ModelNote;     // the closing note: the model-only style's instructions and reminder
    nlohmann::json              ModelTools;    // the lookups the row answer's first call offered
    std::size_t                 Asked = 0;     // how many of Messages lead up to the question, itself included
    std::vector<CodelessResult> Results;
    bool                        SelfAnswered = false; // the server wrote the answer itself: nothing was found
    ModelAnswer                 Model;
    bool                        ModelDone = false;
    std::string                 ModelRaw;      // received of that answer and not gone on yet (the world thread's)
    bool                        ModelSent = false; // the player has been handed what came of that answer
    Clock::time_point           RowsDone{};    // when the row answer was complete: its time stops there
    std::string                 ModelStyleName; // the instructions that answer is written under ("prose")

    // An answer the model writes alone (a style without rows, and the second answer of a question) is run
    // through the link list of the question. RowLinks is what the rows and the texts of its lookups link; List is
    // the names Linkify knows with those behind them, made again when ListStale; HeldWords is how many words of
    // a line the model is still writing stay back for the longest name of the list, LongNames the names that
    // have more words than that; Ahead is what has gone on of that line, ProseBegun whether anything of the answer
    // has. GivenIds is what the question gave the model by its id: nothing else is linked (GivenLinks). Of a row
    // answer only the words of AICompanion.StreamRows use this. World thread only.
    LinkNames                RowLinks;
    LinkNames                List;
    TargetSet                GivenIds;
    bool                     ListStale = true;
    std::size_t              HeldWords = 0;
    std::vector<std::string> LongNames;
    std::string              Ahead;
    std::size_t              AheadDiffered = 0; // lines that read differently when whole than what had gone on
    bool                     ProseBegun = false;

    // No worker has taken the question yet, as far as the world thread knows, and the place in the queue the addon
    // was told last (see WatchQueue). World thread only.
    bool        Waiting = true;
    std::size_t Place = 0;

    // When the addon last got a keepalive for this question (see Flush). World thread only.
    Clock::time_point KeptAlive = Clock::now();
};

struct ChatTurn
{
    std::string Question;
    std::string Answer;
    std::string Lookups; // the lookups that answer came from, as the model called them
    std::string About;   // what the conversation was about up to that answer, as the next state says (AnswerSubject)
    AnswerLinks Read;    // what that answer linked, as the server read it when it was shown (ReadAnswer)
    std::size_t Filler = 0; // the filler of its request, which stays in front of it (QuestionMessages)
};

struct Session
{
    std::deque<ChatTurn> History;

    // Request being reassembled from REQ chunks.
    std::string PartialId;
    std::string PartialText;
    uint32      PartialTotal = 0;
    uint32      PartialNext = 0;

    // Request being generated.
    std::shared_ptr<Job> Active;
    std::string          Raw;    // text received from the worker, not yet checked for names to link
    std::string          Outbox; // linked text not yet sent
    std::string          Reply;  // whole answer so far, as the model wrote it
    std::string          Shown;  // what was sent: rows in place of handles, links made, lines tidied
    bool                 Styled = true; // the addon draws styled parts (protocol 2); false: plain words
    bool                 PlaceLabels = true; // the addon shows a place link's own label (protocol 3)
    bool                 LinkLevels = true;  // the addon reads a node's skill and a dungeon's levels (protocol 4)
    // The addon reads what an NPC's and a quest's link say of the player (protocol 5). Off until it says so: an
    // older one shows the fields behind a quest's title as part of it.
    bool                 LinkStanding = false;
    bool                 LinkWalks = false; // it reads how far a walk leads to a place (protocol 6); off likewise
    bool                 LinkSkills = false; // it shows a profession as a link (protocol 8); off likewise
    bool                 LinkRecipes = false; // it reads the skill a recipe asks for (protocol 9); off likewise
    bool                 LinkTakes = false; // and the ingredients of what is crafted (protocol 10); off likewise
    std::string          Answer; // the form of answer the player chose in the addon; empty: AICompanion.Answer

    // Names the model has been shown in this conversation, for Linkify.
    LinkNames Links;

    // The last request without a conversation in front of it that the model server counted (PlaceFiller). It
    // outlives a RESET: the next question starts as that one did.
    PromptShape Counted;
    // The last request of all that it counted, which a question behind its conversation goes by (TurnFiller).
    PromptShape Latest;

    Clock::time_point LastRequest{};
};

// Guards Sessions. Lock order: SessionMutex, then QueueMutex, then a job's (or the primer's) Sink.Mutex.
std::mutex SessionMutex;
std::unordered_map<ObjectGuid, Session> Sessions;

std::mutex QueueMutex;
std::condition_variable QueueSignal;
std::deque<std::shared_ptr<Job>> Queue;
bool Running = false;
std::vector<std::thread> Workers;

// What came of a request that primed the model server's cache.
struct PrimerRun
{
    bool              Idle = false; // sent in idle time, not in front of a question
    CallTiming        Timing;
    std::string       Error;
    Clock::time_point Ended{}; // unset until one is over
};

// All guarded by QueueMutex. PrimerSignal: a question or a primer is over, or the server stops.
PrimerGate Primers;
PrimerRun LastPrimer;             // the last one that is over
nlohmann::json LastPrimerRequest; // what the last one sent, or the one that is running sends
nlohmann::json NextPrimerRequest; // what the primer of idle time sends: the start of the last question
StreamSink* PrimerSink = nullptr; // of the primer that is running, for Stop to cut it off
std::condition_variable PrimerSignal;
std::thread IdlePrimer;

uint32 Elapsed = 0;

void Send(Player* player, std::string const& payload)
{
    WorldPacket packet;
    ChatHandler::BuildChatPacket(packet, CHAT_MSG_WHISPER, LANG_ADDON, player, player,
        std::string(Envelope) + payload);
    player->SendDirectMessage(&packet);
}

void SendError(Player* player, std::string_view id, std::string const& reason)
{
    std::size_t offset = 0;
    Send(player, "ERR~" + std::string(id) + "~" + TakeEscapedPiece(reason, offset, MaxReasonBytes, true));
}

void Abort(Session& session)
{
    if (session.Active)
        session.Active->Sink.Cancel.store(true);

    session.Active.reset();
    session.Raw.clear();
    session.Outbox.clear();
    session.Reply.clear();
    session.Shown.clear();
}

void ClearPartial(Session& session)
{
    session.PartialId.clear();
    session.PartialText.clear();
    session.PartialTotal = 0;
    session.PartialNext = 0;
}

bool ParseNumber(std::string_view text, uint32& value)
{
    auto const result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc() && result.ptr == text.data() + text.size();
}

// Splits off the text before the next '~'; `rest` keeps what follows it.
std::string_view NextField(std::string_view& rest)
{
    std::size_t const separator = rest.find('~');
    std::string_view const field = rest.substr(0, separator);
    rest = separator == std::string_view::npos ? std::string_view() : rest.substr(separator + 1);
    return field;
}

// A style's instructions as they stand at the end of the system part.
std::string AnswerRules(std::string const& styleRules)
{
    return styleRules.empty() ? std::string() : "\n\nHow to write your answer:\n" + styleRules;
}

// `settled` and `clock`: see BuildSnapshot; `front`: see QuestionMessages.
nlohmann::json BuildMessages(Config const& config, Session const& session, std::string const& snapshot,
    std::string const& question, std::string const& styleRules, std::size_t settled = 0, std::size_t clock = 0,
    std::size_t* front = nullptr)
{
    // The worked examples, all of them, in the unchanging start of the request: the model sees which fit.
    std::string const examples = ExamplesFor(config.stylesDir);
    QuestionParts parts;
    parts.Rules = config.systemPrompt + "\n\n" + ToolInstructionsFor() + GuideIndex()
                + (examples.empty() ? std::string()
                       : "\n\nQuestions and the lookup that answers each (the pattern only: use the names and numbers "
                         "of the present question and the character state):\n" + examples)
                + AnswerRules(styleRules);
    parts.State = snapshot;
    parts.Settled = settled;
    parts.Clock = clock;
    for (ChatTurn const& turn : session.History)
        parts.Earlier.push_back({ turn.Question, turn.Answer, turn.Lookups, turn.Filler });

    if (!session.History.empty())
        parts.About = session.History.back().About;

    parts.Question = question;
    return QuestionMessages(parts, config.historyInQuestion, front);
}

// AICompanion.CacheBlockTokens: puts the filler into the message of a question's request that holds the state and the
// question, at `at`, in front of what changes from question to question. Not where the conversation stands in messages
// of its own in front of that one: the next request, one exchange longer, differs before it ever gets to the state.
void PlaceFiller(Config const& config, Session const& session, Job& job, std::size_t at)
{
    job.Shape.Talk = !session.History.empty();
    if (!config.cacheBlockTokens || (job.Shape.Talk && !config.historyInQuestion))
        return;

    std::string const& rules = job.Messages.front()["content"].get_ref<std::string const&>();
    std::string& asked = job.Messages.back()["content"].get_ref<std::string&>();
    std::hash<std::string_view> const hash;
    job.Shape.Start = hash(rules) * 31 + hash(std::string_view(asked).substr(0, at));
    job.Shape.StartBytes = ToolDefinitionsFor()->Text.size() + rules.size() + at;
    job.Shape.Rest = asked.substr(at);
    job.Shape.Front = asked.substr(0, at);
    job.Shape.Filler = job.Shape.Talk ? TurnFiller(session.Latest, job.Shape, config.cacheBlockTokens)
        : FillerTokens(session.Counted, job.Shape, config.cacheBlockTokens);
    asked.insert(at, FillerLine(job.Shape.Filler));
}

// The style of an answer the model writes alone (AICompanion.Answer = "model"): its file in AICompanion.StylesDir,
// and without that file the built-in style, which has no rows either.
constexpr char const* ModelStyle = "prose";

// The style of a question that names none: what AICompanion.Answer says, then AICompanion.Style.
std::string DefaultStyle(Config const& config)
{
    return config.answerByModel ? ModelStyle : config.style;
}

// The row style, and the one with the instructions for AICompanion.StreamRows, which takes its place while that is on.
constexpr char const* RowStyle = "handles";
constexpr char const* StreamStyle = "rows-stream";

// The style a question is answered in. Without the file of the streaming style it is the row style, put together when
// it is complete: its instructions ask for another order of lines than the one that goes out while it is written.
void SetStyle(Config const& config, Job& job, std::string const& name)
{
    if (config.streamRows && (name == RowStyle || name == StreamStyle))
    {
        job.Style = LoadStyle(config.stylesDir, StreamStyle);
        job.Stream = job.Style.Rows && !job.Style.Form;
    }

    if (!job.Stream)
        job.Style = LoadStyle(config.stylesDir, name);
}

// The short instructions for a second answer that goes on behind the row answer (AICompanion.SecondAnswerContinues).
constexpr char const* ContinuedStyle = "prose-continued";

// Whether this job gets a second answer, written by the model alone, and the note that closes the request for it:
// the instructions and the reminder of the model-only style. Only for a question answered with rows: one asked from
// the console that is recorded (AICompanion.EvalAlsoModel), or a player's own, who is shown that answer too
// (AICompanion.Answer "both"). World thread only.
void PrepareModelAnswer(Config const& config, Job& job)
{
    job.ShowModel = !job.Eval && config.answerBoth && job.Style.Rows;
    job.AlsoModel = job.ShowModel || (job.Eval && config.evalAlsoModel && job.Style.Rows && !config.evalFile.empty());
    if (!job.AlsoModel)
        return;

    // Every token behind the row answer's request is read anew, and some 3,300 of them in one question push the start
    // the next question needs out of the model server's cache: hence instructions of their own, a few hundred tokens.
    // Without their file the second answer is asked for as with the setting off.
    if (config.secondContinues)
        if (AnswerStyle const after = LoadStyle(config.stylesDir, ContinuedStyle); after.Name == ContinuedStyle)
        {
            job.Continues = true;
            job.ModelStyleName = after.Name;
            job.ModelNote = "(system note: the player has that answer; the game put an entry's line where you wrote "
                            "its code. Now write the answer a second time, for the same player, as a text of your own "
                            "from the lookup results and the character state above. No lookups are left and no tool is "
                            "to be called. The game puts nothing into this text: a code such as R1 means nothing in "
                            "it, so write none and name the thing itself. What was said above on how to write an "
                            "answer no longer holds; this does:)\n" + after.Rules
                          + (after.Reminder.empty() ? std::string() : "\n\n" + after.Reminder);
            return;
        }

    AnswerStyle const alone = LoadStyle(config.stylesDir, ModelStyle);
    // The row style's rules stay in the system part for the cache: all of them are set aside here, its limits on
    // length too, and so is its use of tools (a form style answers by a tool call), as the lookups are still offered.
    job.ModelNote = "(system note: no more lookups are available for this question, and no tool is to be called: "
                    "write the answer as text. The game puts no entry lines into this answer and reads no codes: "
                    "write the whole answer yourself, in your own words, from the lookup results and the character "
                    "state above. The rules under \"How to write your answer\" below replace all the earlier ones "
                    "under that heading.)" + AnswerRules(alone.Rules)
                  + (alone.Reminder.empty() ? std::string() : "\n\n" + alone.Reminder);
    // The built-in style when the file of the model-only style cannot be read: the record says which it was.
    job.ModelStyleName = alone.Name;
    job.Asked = job.Messages.size();
}

void Submit(Player* player, Session& session, Config const& config, std::string const& id,
    std::string const& styleName, bool eval)
{
    auto job = std::make_shared<Job>();
    job->Id = id;
    job->UserText = std::move(session.PartialText);
    SetStyle(config, *job, styleName);
    job->Eval = eval;
    job->Started = Clock::now();
    ClearPartial(session);
    // Names gathered over a long conversation are let go before the collection is full and stops
    // taking new ones; the current state and the next lookups bring back the ones in use.
    if (session.Links.size() > MaxLinkNamesKept)
        session.Links.clear();

    std::size_t settled = 0;
    std::size_t clock = 0;
    std::string const snapshot = BuildSnapshot(player, &settled, &clock);
    job->Snapshot = snapshot;
    job->Level = player->GetLevel();
    job->Character = player->GetName();
    CollectLinkNames(snapshot, session.Links);

    CollectDungeonNames(session.Links);

    // Group members too: their link shows level, class, spec and gear on hover.
    // A short name ("Tank") would turn that word into a link wherever it is written.
    for (GroupMember const& member : GroupMembers(player))
        if (member.Name.size() >= MinMemberLinkBytes)
            session.Links.emplace(member.Name, "member:" + member.Name);

    // What the conversation has been about, from the links of all its answers and for where the character stands
    // now: told only of the latest answer, "who is the innkeeper" after three answers in Everlook was searched
    // around the character.
    if (!session.History.empty())
    {
        std::vector<AnswerLinks> answers;
        for (ChatTurn const& turn : session.History)
            answers.push_back(turn.Read);

        session.History.back().About = AnswerSubject(player, answers);
    }

    std::size_t front = 0;
    job->Messages = BuildMessages(config, session, snapshot, job->UserText, job->Style.Rules, settled, clock, &front);
    PlaceFiller(config, session, *job, front);
    if (!session.History.empty())
        job->PreviousAbout = session.History.back().About;

    PrepareModelAnswer(config, *job);
    if (eval)
    {
        std::size_t history = 0;
        for (ChatTurn const& turn : session.History)
            history += turn.Question.size() + turn.Answer.size();

        job->PromptParts = { { "system_prompt", config.systemPrompt.size() },
                             { "instructions", ToolInstructionsFor().size() },
                             { "guides", GuideIndex().size() },
                             { "examples", ExamplesFor(config.stylesDir).size() },
                             { "style", job->Style.Rules.size() },
                             { "tools", ToolDefinitionsFor()->Text.size() },
                             { "history", history },
                             { "state", snapshot.size() } };
    }

    {
        std::lock_guard<std::mutex> guard(QueueMutex);
        if (!Running || Queue.size() >= config.maxQueue)
        {
            SendError(player, id, "The companion is busy, try again in a moment.");
            return;
        }

        Queue.push_back(job);
    }

    QueueSignal.notify_one();
    session.Active = std::move(job);
    session.LastRequest = Clock::now();

    if (config.debug)
        LOG_INFO("module.aicompanion", "mod-ai-companion: {} asked: {}",
            player->GetName(), session.Active->UserText);
}

void HandleRequest(Player* player, Session& session, Config const& config, std::string_view rest)
{
    std::string_view const id = NextField(rest);
    if (!IsValidId(id))
        return;

    std::string_view position = NextField(rest);
    std::string_view const indexText = position.substr(0, position.find('/'));
    uint32 index = 0;
    uint32 total = 0;
    if (indexText.size() == position.size() || !ParseNumber(indexText, index)
        || !ParseNumber(position.substr(indexText.size() + 1), total)
        || !index || index > total || total > MaxRequestChunks)
        return;

    if (!config.enabled)
    {
        SendError(player, id, "The companion is switched off.");
        return;
    }

    if (index == 1)
    {
        if (session.Active)
        {
            SendError(player, id, "Still answering your previous question.");
            return;
        }

        if (Clock::now() - session.LastRequest < std::chrono::seconds(config.cooldownSeconds))
        {
            SendError(player, id, "Please wait a moment before asking again.");
            return;
        }

        ClearPartial(session);
        session.PartialId = id;
        session.PartialTotal = total;
        session.PartialNext = 1;
    }

    // A chunk that does not continue the request in progress belongs to one already rejected.
    if (session.PartialId != id || session.PartialTotal != total || session.PartialNext != index)
        return;

    session.PartialText += rest;
    ++session.PartialNext;
    if (session.PartialText.size() > config.maxRequestChars)
    {
        ClearPartial(session);
        SendError(player, id, "That question is too long.");
        return;
    }

    if (index < total)
        return;

    if (session.PartialText.empty())
    {
        ClearPartial(session);
        return;
    }

    // The form of answer the player chose stands in for AICompanion.Answer, and with it which calls are made.
    Config own = config;
    SetAnswer(own, session.Answer);
    Submit(player, session, own, std::string(id), DefaultStyle(own), false);
}

void Finish(Job& job, std::string error)
{
    std::lock_guard<std::mutex> guard(job.Sink.Mutex);
    job.Sink.Error = std::move(error);
    job.Sink.Done = true;
}

// Hands the calls to the world thread and waits for their results.
// Returns false when the request was cancelled meanwhile.
bool RunTools(Job& job, std::vector<ToolCall>& calls)
{
    std::unique_lock<std::mutex> lock(job.Sink.Mutex);
    job.ToolCalls = std::move(calls);
    job.ToolsPending = true;
    while (job.ToolsPending)
    {
        if (job.Sink.Cancel.load())
            return false;

        // The results wake it at once (ServeTools). Cancel has no signal of its own, so wake up regularly to notice it.
        job.ToolSignal.wait_for(lock, std::chrono::milliseconds(100));
    }

    calls = std::move(job.ToolCalls);
    job.ToolCalls.clear();
    return true;
}

// What an "answer" form says, as the text the rest of the pipeline reads: one code a line, then
// the sentence.
std::string FormAnswer(std::string const& argumentsJson)
{
    nlohmann::json const form = nlohmann::json::parse(argumentsJson, nullptr, false);
    if (!form.is_object())
        return {};

    std::string out;
    if (auto const show = form.find("show"); show != form.end() && show->is_array())
        for (auto const& code : *show)
        {
            std::string text = code.is_string() ? code.get<std::string>()
                             : code.is_number_integer() ? "R" + std::to_string(code.get<long long>()) : std::string();
            text.erase(std::remove_if(text.begin(), text.end(), [](unsigned char c) { return std::isspace(c) != 0; }),
                text.end());
            if (!text.empty() && std::isdigit(static_cast<unsigned char>(text.front())))
                text = "R" + text;

            if (!text.empty())
                out += text + "\n";
        }

    std::string sentence = form.value("sentence", std::string());
    while (!sentence.empty() && std::isspace(static_cast<unsigned char>(sentence.back())))
        sentence.pop_back();

    return out + sentence;
}

// Everything the model has been shown for this request: the character state, the lookup results
// and the earlier conversation. An id in the answer has to come from here.
std::string ShownText(nlohmann::json const& messages)
{
    std::string out;
    for (auto const& message : messages)
        if (auto const content = message.find("content"); content != message.end() && content->is_string())
            out += content->get_ref<std::string const&>() + "\n";

    return out;
}

// Throws away what a round wrote that is no part of the answer: what is held back, and of an answer that goes out
// while it is written what has gone on already (Job::Loose). The caller holds Sink.Mutex.
void DropRound(Job& job)
{
    job.Sink.Held.clear();
    if (!job.Loose)
        return;

    job.Sink.Pending.clear();
    job.TakenBack = true;
}

// Moves text held back for checking to the player, or throws it away.
void ReleaseHeld(Job& job, bool show)
{
    std::lock_guard<std::mutex> guard(job.Sink.Mutex);
    if (show)
        job.Sink.Pending += std::exchange(job.Sink.Held, {});
    else
        DropRound(job);

    job.Sink.Hold = false;
}

// Empties the text held back for checking, and keeps holding.
void DiscardHeld(Job& job)
{
    std::lock_guard<std::mutex> guard(job.Sink.Mutex);
    DropRound(job);
}

uint32 SecondsLeft(Clock::time_point deadline)
{
    auto const left = std::chrono::duration_cast<std::chrono::seconds>(deadline - Clock::now()).count();
    return left > 0 ? static_cast<uint32>(left) : 0;
}

// Waits, waking up to notice a cancelled request. Returns false when it was cancelled.
bool Pause(Job& job, uint32 seconds)
{
    Clock::time_point const until = Clock::now() + std::chrono::seconds(seconds);
    while (Clock::now() < until)
    {
        if (job.Sink.Cancel.load())
            return false;

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    return true;
}

void Note(Job& job, Config const& config, std::string text)
{
    if (config.debug)
        LOG_INFO("module.aicompanion", "mod-ai-companion: check: {}", text);

    job.Checks.push_back(std::move(text));
}

// Puts the server's "(N more not shown)" line under a row answer: the model's sentence stands above the entries, so
// the last line is an entry.
void AddUnderEntries(std::string& text, std::string const& line)
{
    if (line.empty())
        return;

    while (text.size() > 1 && text.back() == '\n' && text[text.size() - 2] == '\n')
        text.pop_back();

    if (!text.empty() && text.back() != '\n')
        text += '\n';

    text += line;
}

// The kind of lookup a call is: its name and, for the lookups that take one, the kind asked for
// ("find gathering"). Two calls of one kind in a question are two halves of one answer (ore and herbs).
std::string LookupKind(std::string const& name, std::string const& argumentsJson)
{
    nlohmann::json const arguments = nlohmann::json::parse(argumentsJson, nullptr, false);
    std::string const kind = arguments.is_object() && arguments.contains("kind") && arguments["kind"].is_string()
        ? arguments["kind"].get<std::string>() : std::string();
    return kind.empty() ? name : name + " " + kind;
}

// The name a failed lookup found nothing under, as the lookup itself reports it (ToolCall::MissedName); empty when
// none missed for that reason. The text of another argument (a filter such as "16 slot" that matched no bag) names
// nothing that could be missing from the data.
std::string NamedTarget(std::vector<ToolCall> const& calls)
{
    for (ToolCall const& call : calls)
    {
        // An id is not a name anyone asked about.
        std::string const& text = call.MissedName;
        if (!call.Usable && text.size() >= 3 && text.size() <= 80 && text.find(':') == std::string::npos
            && text.find_first_not_of("0123456789 ") != std::string::npos)
            return text;
    }

    return {};
}

// Sends LastPrimerRequest, which the caller has announced as running (PrimerGate).
PrimerRun SendPrimer(Config const& config, bool idle)
{
    StreamSink unseen;
    unseen.Hold = true;
    nlohmann::json request;
    {
        std::lock_guard<std::mutex> guard(QueueMutex);
        request = LastPrimerRequest;
        PrimerSink = &unseen;
        // Stop has been here already and found nothing to cut off.
        if (!Running)
            unseen.Cancel.store(true);
    }

    Clock::time_point const began = Clock::now();
    StreamResult primed;
    try
    {
        // As much time as a question's own call gets, which would have to read the same start: a primer that is
        // cut off while the server still reads has primed nothing.
        primed = StreamChat(config, std::move(request), unseen, config.timeoutSeconds, config.timeoutSeconds,
            MaxPrimerConnectSeconds);
        if (primed.TimedOut)
            primed.Error = "timed out";
    }
    catch (std::exception const& e)
    {
        primed.Error = std::string("internal error: ") + e.what();
    }

    Clock::time_point const ended = Clock::now();
    PrimerRun run{ idle, { std::chrono::duration<double, std::milli>(ended - began).count(), primed.FirstTokenMs,
        primed.PromptTokens, primed.CachedTokens, primed.CompletionTokens }, std::move(primed.Error), ended };
    {
        std::lock_guard<std::mutex> guard(QueueMutex);
        PrimerSink = nullptr;
        LastPrimer = run;
        Primers.Sent(run.Error.empty());
    }

    PrimerSignal.notify_all();
    return run;
}

// Before the first model call of a question, whose start `primer` holds (PrimerRequest).
//
// Some model servers reuse an earlier prompt only when the new one matches it almost to its end (measured
// on a vLLM build whose cache keeps the tail of each request: every question's first call was computed
// from nothing, 5.3 s for 8,200 tokens, though its first 7,170 tokens never change). A request that holds
// only that unchanging start (the tool definitions and the instructions) and asks for one token makes the
// start the end of a recent request; the first real call then reuses it (1.3 s). It costs a tenth of a
// second when the server still has it and no more than the first call would have cost when it does not.
//
// A question that finds the primer of its start running waits for it: beside it, it would have the same start read
// a second time (measured: 14 s for 25,000 tokens) on a server with room for about one such prompt, and behind it,
// it starts warm. Even a primer that has only just begun costs it no more than reading that start itself. A primer
// of another start (another style, a changed setting) is not worth waiting for: the question goes ahead.
void PrimeFor(Job& job, Config const& config, nlohmann::json primer)
{
    bool send = false;
    PrimerRun last;
    {
        std::unique_lock<std::mutex> lock(QueueMutex);
        bool const same = LastPrimerRequest == primer;
        bool const wait = same && Primers.Sending();
        if (wait)
        {
            Clock::time_point const began = Clock::now();
            // The primer ends by itself (SendPrimer); half of the time the question has left is kept for its own
            // calls.
            Clock::time_point const until = began
                + std::chrono::seconds(SecondsLeft(job.Started + std::chrono::seconds(config.deadlineSeconds)) / 2);
            // Cancel has no signal of its own, so wake up regularly to notice it.
            while (Primers.Sending() && Running && !job.Sink.Cancel.load() && Clock::now() < until)
                PrimerSignal.wait_for(lock, std::chrono::milliseconds(100));

            job.PrimerWaitMs = std::chrono::duration<double, std::milli>(Clock::now() - began).count();
        }

        send = Primers.Claim(config.primeCache && !wait, same);
        NextPrimerRequest = std::move(primer);
        if (send)
            LastPrimerRequest = NextPrimerRequest;

        last = LastPrimer;
    }

    // Kept for the record of a test question, with or without the debug log: the answer waits for this
    // request, and one that fails primes nothing.
    if (send)
    {
        last = SendPrimer(config, false);
        job.PrimerMs = last.Timing.Ms;
        job.PrimerError = last.Error;
        if (config.debug)
            LOG_INFO("module", "mod-ai-companion: primed the model server's cache for {} in {:.2f} s{}", job.Character,
                job.PrimerMs / 1000.0, job.PrimerError.empty() ? "" : " (failed: " + job.PrimerError + ")");
    }

    if (last.Ended != Clock::time_point{})
        job.LastPrimer = { { "idle", last.Idle }, { "ms", last.Timing.Ms },
                           { "first_token_ms", last.Timing.FirstTokenMs }, { "prompt", last.Timing.PromptTokens },
                           { "cached", last.Timing.CachedTokens }, { "error", last.Error },
                           { "ago_ms", std::chrono::duration<double, std::milli>(Clock::now() - last.Ended).count() } };
}

// What a player is told whose question was still in the queue, or had only just left it, when its time was over.
constexpr char const* WaitedTooLong = "The companion is busy: your question waited too long for its turn. "
                                      "Try again in a moment.";

// The whole conversation with the model for one request: generate, answer any
// tool calls, generate again, until the model produces a plain answer.
//
// Three things are caught on the way, each retried once: a row answer given without any lookup that
// links ids nobody showed the model or only announces a lookup (held back, so the player never
// sees it), an empty answer, and an answer cut off by the token limit. An answer that goes out while
// it is written (one the model writes alone, or AICompanion.StreamRows) is never held back or read:
// its links are decided by their ids (GivenLinks).
void RunJob(Job& job)
{
    Config const config = GetConfig();
    std::shared_ptr<ToolDefinitions const> const definitions = ToolDefinitionsFor();
    nlohmann::json const& tools = definitions->Parsed;

    // A style that takes the final answer as a form: the model never writes free text. Every reply
    // is a tool call, a lookup or "answer" with the entries to show and one sentence, and the
    // server writes out what the form says.
    nlohmann::json const answerTool = nlohmann::json::parse(R"({"type":"function","function":{"name":"answer",
        "description":"Give the final answer to the player. Call it once, when you have what you need; the player sees nothing else you write.",
        "parameters":{"type":"object","properties":{
            "show":{"type":"array","items":{"type":"string"},"description":"The codes of the entries to show, in order, for example [\"R1\",\"R2\"]. Empty when the answer is not a list."},
            "sentence":{"type":"string","description":"For a list: one sentence of at most 20 words that answers the question; it is shown above the entries. Empty when one entry says it all or when an entry already states the verdict. Without a list: the answer in one or two short sentences. A code may be used inside it: R4 is the best pick. Never write nearest, closest, only, cheapest or fastest unless a lookup result says exactly that about that entry; distances and prices are already on the entries."}},
            "required":["show","sentence"]}}})", nullptr, false);
    nlohmann::json formTools = tools;
    if (formTools.is_array())
        formTools.push_back(answerTool);

    // The call that writes the second answer offers the same lookups as the first call here, so that its request
    // starts as this one does (see ModelMessages).
    if (job.AlsoModel)
        job.ModelTools = job.Style.Form ? formTools : tools;

    bool sawContent = false;
    uint32 missedRounds = 0;  // rounds of lookups that found nothing and named nothing in its place
    std::string missedName;   // the name the first of them looked for
    bool verified = false;    // at least one lookup returned something usable
    bool checkedOnce = false; // the unbacked-answer check already ran, so it is not repeated
    bool retriedEmpty = false;
    bool retriedForm = false;
    bool continued = false;
    bool grown = false;
    bool declared = false;    // the round before was only the model's word that it answers from what it knows
    bool seesRows = false;    // the player has a row of the answer (AICompanion.StreamRows): it may need no more text
    // A model that reasons first spends reply tokens on it, so it gets more of them.
    uint32 maxTokens = config.maxTokens + (config.thinking ? config.thinkingTokens : 0);
    // The time in the queue counts: it is the same wait for the player.
    Clock::time_point const deadline = job.Started + std::chrono::seconds(config.deadlineSeconds);

    for (uint32 round = 0; round < MaxRounds; ++round)
    {
        bool const lastRound = round + 1 == MaxRounds;
        nlohmann::json body = {
            { "model", config.model },
            { "messages", job.Messages },
            { "stream", true },
            { "max_tokens", maxTokens },
            { "temperature", config.temperature }
        };

        // How much the model reasons before answering is set by reasoning_effort. It is sent with every call: a server
        // that reasons by default would otherwise do so where it was not asked to, and use up the reply's tokens. The
        // reasoning itself comes back in a field of its own (reasoning_content) and is never shown.
        // With ThinkingFirstCallOnly only before the first call: that is where the model decides what to look up,
        // or answers a question no lookup covers. Measured over three rounds, reasoning cut wrong answers from
        // about 18% to 12% (endgame questions most of all) and cost two seconds an answer on every call.
        // The call after the model's word that it answers from what it knows writes that answer: it reasons too,
        // as the first call did when it wrote such an answer itself.
        body["reasoning_effort"] = config.thinking && (!config.thinkingFirstCallOnly || round == 0 || declared)
            ? config.thinkingEffort : "none";

        // The last round gets no tools, so the model has to answer with what it has.
        if (job.Style.Form && formTools.is_array())
        {
            body["tools"] = lastRound ? nlohmann::json::array({ answerTool }) : formTools;
            body["tool_choice"] = "required";
        }
        else if (!lastRound && tools.is_array())
            body["tools"] = tools;

        if (lastRound && round)
            // Without this the model announces one more search and the reply ends there.
            body["messages"].push_back({ { "role", "user" },
                { "content", "(system note: no more lookups are available for this question. Give your final "
                             "answer now from the results above, and say plainly what you could not find.)" } });

        // The request is complete here: the primer is cut from it, not built beside it, so its start cannot differ.
        // The later calls of a question extend the first one.
        if (!round && (config.primeCache || config.primeIdleSeconds))
            PrimeFor(job, config, PrimerRequest(body));

        // Until a lookup has returned something usable, a round is kept back until it is over: its
        // text may be an answer from memory, to be checked first, or words said before a lookup,
        // which are not shown. After that the text is passed on as it arrives, line by line.
        // An answer that goes out while it is written is passed on as it arrives from the first round on; where
        // lookups follow, or the call fails and is made again, that round is taken back.
        // A row answer that goes out only when it is complete (Flush) is held all the way: of a call that fails
        // half-way nothing was seen, so it can be made again.
        bool const streams = !job.Style.Rows || job.Stream;
        bool const held = !streams || (!verified && !sawContent);
        bool const check = !streams && !verified && !checkedOnce && !lastRound;
        {
            std::lock_guard<std::mutex> guard(job.Sink.Mutex);
            job.Sink.Hold = held && !streams;
            job.Loose = held && streams;
        }

        // One call to the model, repeated after a pause when it fails in a way that can pass (a
        // timeout, a rate limit, a server-side error) and the player has seen nothing of it yet.
        StreamResult result;
        bool outOfTime = false;
        for (uint32 attempt = 0;; ++attempt)
        {
            uint32 const left = SecondsLeft(deadline);
            if (left < MinRoundSeconds)
            {
                outOfTime = true;
                break;
            }

            Clock::time_point const began = Clock::now();
            result = StreamChat(config, body, job.Sink, std::min(config.timeoutSeconds, left), left);
            // Each call on its own for the record: the sums below hide which call was the slow one, and the time
            // to its first output tells the server reading the prompt from the server writing the reply.
            job.Timings.push_back({ std::chrono::duration<double, std::milli>(Clock::now() - began).count(),
                result.FirstTokenMs, result.PromptTokens, result.CachedTokens, result.CompletionTokens });
            job.ServerFailed = !result.Error.empty();
            ++job.ModelCalls;
            job.PromptTokens += result.PromptTokens;
            job.CachedTokens += result.CachedTokens;
            job.CompletionTokens += result.CompletionTokens;
            job.ReasoningBytes += result.ReasoningBytes;
            if (job.Sink.Cancel.load() || result.Error.empty() || !result.Transient || attempt >= config.retries
                || (!held && !result.Content.empty()))
                break;

            uint32 const pause = std::min<uint32>(std::max<uint32>(result.RetryAfter, 1u << attempt), MaxRetryPause);
            Note(job, config, Acore::StringFormat("the model request failed ({}); trying again in {} s",
                result.Error.substr(0, 80), pause));
            DiscardHeld(job);
            if (!Pause(job, pause))
                break;
        }

        if (job.Sink.Cancel.load())
            break;

        // Stopped in the middle of a stream with nothing to show for it.
        outOfTime = outOfTime || (result.TimedOut && result.Content.empty());
        if (outOfTime)
        {
            Note(job, config, Acore::StringFormat("stopped after {} s (AICompanion.RequestDeadlineSeconds)",
                config.deadlineSeconds));
            // The player has a part of the answer, or its rows without what the model had left to write.
            if (sawContent || seesRows)
            {
                sawContent = true;
                job.BrokeOff = true;
                break;
            }

            ReleaseHeld(job, false);
            bool const queued = job.Dequeued - job.Started > std::chrono::seconds(config.deadlineSeconds) / 2;
            Finish(job, queued ? WaitedTooLong
                : "The answer took too long and was stopped. Try again, or ask a narrower question.");
            return;
        }

        if (!result.Error.empty())
        {
            // The detail is for the log and for staff; it can name hosts, models and keys.
            job.PublicError = "The AI companion could not answer right now. Try again in a moment.";
            ReleaseHeld(job, false);
            Finish(job, std::move(result.Error));
            return;
        }

        // Cut off in the middle of asking for lookups: the arguments may be incomplete. Ask again
        // with more room.
        if (result.Truncated && !result.ToolCalls.empty() && !grown && !lastRound)
        {
            grown = true;
            maxTokens *= 2;
            ReleaseHeld(job, false);
            if (!held && !result.Content.empty() && result.Content.back() != '\n')
            {
                std::lock_guard<std::mutex> guard(job.Sink.Mutex);
                job.Sink.Pending += "\n";
            }

            Note(job, config, "a lookup request was cut off by the token limit; asked again with twice the room");
            continue;
        }

        // The form: its text takes the place of whatever the model wrote, and the round ends as an
        // answer. Asked for together with lookups, the lookups come first and the form waits.
        if (job.Style.Form)
        {
            auto const form = std::find_if(result.ToolCalls.begin(), result.ToolCalls.end(),
                [](ToolCall const& call) { return call.Name == "answer"; });
            // tool_choice "required" is not enforced by every server: plain text instead of a call, or a form whose
            // arguments cannot be read, is no answer. It is asked for once more.
            bool const unusable = form == result.ToolCalls.end() ? result.ToolCalls.empty() && !result.Content.empty()
                : !nlohmann::json::parse(form->Arguments, nullptr, false).is_object();
            if (unusable && !retriedForm && !lastRound && !result.TimedOut)
            {
                retriedForm = true;
                ReleaseHeld(job, false);
                Note(job, config, "the model did not fill in the answer form; asked again");
                continue;
            }

            if (form != result.ToolCalls.end())
            {
                if (result.ToolCalls.size() == 1 || lastRound)
                {
                    result.Content = FormAnswer(form->Arguments);
                    result.ToolCalls.clear();
                    std::lock_guard<std::mutex> guard(job.Sink.Mutex);
                    job.Sink.Held = result.Content;
                }
                else
                    result.ToolCalls.erase(form);
            }
        }

        if (result.ToolCalls.empty())
        {
            if (result.Content.empty() && !retriedEmpty && !lastRound && !result.TimedOut && !seesRows)
            {
                retriedEmpty = true;
                ReleaseHeld(job, false);
                Note(job, config, "the model returned an empty answer; asked again");
                continue;
            }

            if (check)
            {
                checkedOnce = true;
                std::string problem = UnbackedAnswerProblem(result.Content, ShownText(job.Messages));
                // A place taken from an earlier answer of this conversation: where the character stands
                // and what it has discovered may have changed, and a route repeated from memory came out
                // as its last step alone. Places are looked up again each time.
                if (problem.empty() && result.Content.find("[[loc:") != std::string::npos)
                    problem = "it gave a place from an earlier answer without looking it up again (the character "
                              "may have moved)";

                if (!problem.empty())
                {
                    ReleaseHeld(job, false);
                    Note(job, config, "an answer without a lookup was withheld: " + problem);
                    job.Messages.push_back({ { "role", "assistant" }, { "content", result.Content } });
                    job.Messages.push_back({ { "role", "user" },
                        { "content", "(system note: that reply was not shown to the player, because " + problem
                            + ". Call the tools now for everything that is not in the character state, then "
                              "answer. If no lookup is needed, answer directly without announcing one.)" } });
                    continue;
                }
            }

            ReleaseHeld(job, true);
            sawContent = sawContent || seesRows || !result.Content.empty();

            // Cut off in the middle of the answer: let the model carry on where it stopped.
            if (result.Truncated && !continued && !lastRound && !result.Content.empty())
            {
                continued = true;
                Note(job, config, "the answer was cut off by the token limit; asked the model to continue");
                job.Messages.push_back({ { "role", "assistant" }, { "content", result.Content } });
                job.Messages.push_back({ { "role", "user" },
                    { "content", "(system note: your answer was cut off. Continue exactly where it stopped; do not "
                                 "repeat anything and do not start over.)" } });
                continue;
            }

            job.RowAnswer = result.Content;
            job.BrokeOff = result.TimedOut || result.Truncated;
            break;
        }

        // Lookups follow, so whatever was held back before them ("Let me check...") is not an answer
        // and is not shown. Text that was already passed on ends its line here, and so does what a row answer wrote
        // behind an earlier lookup: entries stand in it, and the composer tells them from the talk around them.
        bool const kept = !held || (!streams && verified && !job.Style.Form);
        ReleaseHeld(job, kept);
        {
            std::lock_guard<std::mutex> guard(job.Sink.Mutex);
            if (kept && !result.Content.empty() && result.Content.back() != '\n')
                job.Sink.Pending += "\n";

            job.Sink.Pending += RoundMark;
        }

        nlohmann::json requested = nlohmann::json::array();
        for (ToolCall const& call : result.ToolCalls)
            requested.push_back({ { "id", call.Id }, { "type", "function" },
                                  { "function", { { "name", call.Name }, { "arguments", call.Arguments } } } });

        job.Messages.push_back({ { "role", "assistant" }, { "content", result.Content },
                                 { "tool_calls", std::move(requested) } });

        if (config.debug)
            for (ToolCall const& call : result.ToolCalls)
                LOG_INFO("module.aicompanion", "mod-ai-companion: tool {} {}", call.Name, call.Arguments);

        if (!RunTools(job, result.ToolCalls))
            break;

        for (ToolCall const& call : result.ToolCalls)
        {
            job.Messages.push_back({ { "role", "tool" }, { "tool_call_id", call.Id },
                                     { "content", call.View.empty() ? call.Result : call.View } });
            // The second answer of a test question reads the same result as a style without rows does: without
            // row codes, each entry as its row in plain words and its own line. That text needs the rows and the
            // game, so the world thread made it with the lookup (ServeTools).
            if (job.AlsoModel)
                job.Results.push_back({ job.Messages.size() - 1,
                    (call.View.empty() ? call.Result : call.View).size(), call.Alone });
        }

        // A lookup that could not be carried out (unknown name, bad arguments) is no evidence. While
        // none has worked, the next text of a row answer that is put together when it is complete stays held back
        // and is checked like an answer from memory.
        bool const anyUsable = std::any_of(result.ToolCalls.begin(), result.ToolCalls.end(),
            [](ToolCall const& call) { return call.Usable && call.Name != GeneralKnowledgeTool; });
        verified = verified || anyUsable;
        // A miss that names the closest names, or the other kinds that carry the name, is no evidence either, but
        // it gave the model something to look up: its round is not one that found nothing.
        bool const offered = std::any_of(result.ToolCalls.begin(), result.ToolCalls.end(),
            [](ToolCall const& call) { return call.Offers; });
        // The model's word that it answers from what it knows (general_knowledge) is no evidence and no miss: such a
        // row answer that follows it stays held back and is checked like any answer from memory.
        declared = std::all_of(result.ToolCalls.begin(), result.ToolCalls.end(),
            [](ToolCall const& call) { return call.Name == GeneralKnowledgeTool; });

        // Nothing has been found in two rounds of lookups for a named thing. Left to itself the
        // model now tends to fill the gap from memory, so the server says what is true and stops.
        if (!verified && missedName.empty())
            missedName = NamedTarget(result.ToolCalls);

        if (!verified && !offered && !declared && ++missedRounds >= MaxMissedRounds && !missedName.empty())
        {
            Note(job, config, "nothing was found in " + std::to_string(missedRounds)
                + " rounds of lookups; the server answered that itself");
            ReleaseHeld(job, false);
            job.SelfAnswered = true;
            std::lock_guard<std::mutex> guard(job.Sink.Mutex);
            job.Sink.Pending += "I can't find \"" + missedName + "\" in this server's data. It may be spelled "
                                "differently, or it does not exist on this server.";
            sawContent = true;
            break;
        }

        if (!verified && offered)
        {
            // Told to try a different query, the model would pass by the names the miss has just given it.
            Note(job, config, "a lookup missed and named what the server holds in its place");
            job.Messages.back()["content"] = job.Messages.back()["content"].get<std::string>()
                + "\n\n(system note: the name was not found as it was asked for, and a result above names what the "
                  "server holds in its place. Look up the one that is meant, as that result says; if none of them "
                  "is meant, tell the player plainly what could not be found. Do not answer from memory and do not "
                  "link an id that no lookup returned.)";
        }
        else if (!verified && !declared)
        {
            Note(job, config, "no lookup has returned anything usable yet");
            job.Messages.back()["content"] = job.Messages.back()["content"].get<std::string>()
                + "\n\n(system note: none of the lookups so far returned anything usable. Do not answer from "
                  "memory and do not link an id that no lookup returned. Try a different query or tool, or tell "
                  "the player plainly what could not be found.)";
        }

        // Results are full of stats, and the model copies them into its answer unless told right here.
        // The reminder stands once, under the newest result: a copy under every round's results
        // reads as being told to stop looking things up. So does what the player sees already.
        seesRows = seesRows || result.ToolCalls.back().SeesRows;
        std::string const& told = result.ToolCalls.back().Told;
        std::string const newest = told + (told.empty() || job.Style.Reminder.empty() ? "" : "\n\n")
                                 + job.Style.Reminder;
        if (std::string const reminder = "\n\n" + std::exchange(job.Reminder, newest); reminder.size() > 2)
            for (auto& message : job.Messages)
                if (message.value("role", std::string()) == "tool")
                    if (std::string content = message["content"].get<std::string>();
                        content.size() >= reminder.size()
                        && content.compare(content.size() - reminder.size(), reminder.size(), reminder) == 0)
                    {
                        content.resize(content.size() - reminder.size());
                        message["content"] = std::move(content);
                    }

        if (!job.Reminder.empty())
            job.Messages.back()["content"] = job.Messages.back()["content"].get<std::string>() + "\n\n"
                + job.Reminder;
    }

    ReleaseHeld(job, true);
    Finish(job, sawContent || job.Sink.Cancel.load() ? std::string() : std::string("The model returned no answer."));
}

// The messages of the one call that writes the second answer of a question (see WriteModelAnswer): what the row
// answer sent, up to its last lookup result or, without a lookup, up to the question (what the model wrote after
// that was the row answer). Every lookup result stands without its row codes and without the row style's reminder;
// what the server noted behind a result stays. The system part stays the row answer's and the model-only style's
// instructions come last, in `note`: a request whose start differs from the row answer's is read from nothing by
// the model server (measured: 0 of 11,000 tokens cached) and pushes that start out, so that the next question's
// first call is read from nothing too (13 s for 20,800 tokens).
nlohmann::json ModelMessages(nlohmann::json const& sent, std::size_t asked, std::vector<CodelessResult> const& results,
    std::string const& rowReminder, std::string const& note)
{
    std::size_t const end = results.empty() ? asked : results.back().Message + 1;
    nlohmann::json messages = nlohmann::json::array();
    for (std::size_t i = 0; i < end && i < sent.size(); ++i)
        messages.push_back(sent[i]);

    std::string const reminder = rowReminder.empty() ? std::string() : "\n\n" + rowReminder;
    for (CodelessResult const& result : results)
    {
        std::string const& whole = sent.at(result.Message).at("content").get_ref<std::string const&>();
        std::string notes = whole.substr(result.ViewBytes);
        if (!reminder.empty() && notes.size() >= reminder.size()
            && notes.compare(notes.size() - reminder.size(), reminder.size(), reminder) == 0)
            notes.resize(notes.size() - reminder.size());

        messages[result.Message]["content"] = result.Text + notes;
    }

    // Without a lookup the request ends on the question, and the note goes under it: no request of the row answer
    // has two user turns in a row, which a strict chat template refuses.
    if (results.empty())
        messages.back()["content"] = messages.back()["content"].get<std::string>() + "\n\n" + note;
    else
        messages.push_back({ { "role", "user" }, { "content", note } });

    return messages;
}

// The second answer of a question (AICompanion.EvalAlsoModel, AICompanion.Answer "both"), written by the model
// alone, after the row answer is complete. One call, which reads what a style without rows would have read once the
// lookups were done: the same question, state and lookup calls, each result without its row codes, and that style's
// instructions and reminder at the end. The lookups are offered as in the row answer, for its cache (see
// ModelMessages), and none is run. Nothing of the row answer is changed. With AICompanion.SecondAnswerContinues the
// request is the row answer's own, that answer and the note behind it (MessagesAfter): the model reads the results it
// has read already, row codes included, and only the rest is new to the model server.
ModelAnswer WriteModelAnswer(Job& job)
{
    ModelAnswer answer;
    bool failed = false;
    {
        std::lock_guard<std::mutex> guard(job.Sink.Mutex);
        failed = !job.Sink.Error.empty();
        // What this call writes stays out of the stream of the row answer. A player who is shown both answers gets it
        // from there while it is written (Flush); the record takes it whole.
        job.Sink.Held.clear();
        job.Sink.Hold = true;
    }

    if (failed || job.SelfAnswered || job.Sink.Cancel.load())
    {
        answer.Error = failed ? "not asked for: the row answer ended with an error"
            : job.SelfAnswered ? "not asked for: nothing was found and the server said so itself, as it does for "
                                 "every style"
            : "not asked for: the question was cancelled";
        return answer;
    }

    // The lookups stay as they were sent, for the cache: what their entries share can only be said behind them.
    std::string note = job.ModelNote;
    if (job.Continues)
    {
        std::string shared;
        for (CodelessResult const& result : job.Results)
            shared += result.Text;

        if (!shared.empty())
            note += "\n\nWhat entries of the lists above share, counted by the server (the codes only tell you which "
                    "entries are meant). What is the same for all the entries you name goes into the opening, a place "
                    "that only some of them share is said once in front of those, and no line of an entry has it "
                    "again. Of what is not the same for all, say nothing of all of them:\n" + shared;
    }

    Config const config = GetConfig();
    nlohmann::json body = {
        { "model", config.model },
        { "messages", job.Continues ? MessagesAfter(job.Messages, job.RowAnswer, note)
            : ModelMessages(job.Messages, job.Asked, job.Results, job.Reminder, job.ModelNote) },
        { "stream", true },
        { "max_tokens", config.maxTokens + (config.thinking ? config.thinkingTokens : 0) },
        { "temperature", config.temperature }
    };
    if (job.ModelTools.is_array())
        body["tools"] = job.ModelTools;

    // Reasoning as RunJob switches it on: with ThinkingFirstCallOnly only when no lookup came before this call.
    body["reasoning_effort"] = config.thinking && (!config.thinkingFirstCallOnly || job.Results.empty())
        ? config.thinkingEffort : "none";

    Clock::time_point const began = Clock::now();
    StreamResult result = StreamChat(config, body, job.Sink, std::min(config.timeoutSeconds, config.deadlineSeconds),
        config.deadlineSeconds);
    answer.Seconds = std::chrono::duration<double>(Clock::now() - began).count();
    answer.Raw = std::move(result.Content);
    answer.PromptTokens = result.PromptTokens;
    answer.CachedTokens = result.CachedTokens;
    answer.CompletionTokens = result.CompletionTokens;
    if (!result.Error.empty())
        answer.Error = std::move(result.Error);
    else if (result.TimedOut)
        answer.Error = Acore::StringFormat("stopped after {} s (AICompanion.RequestDeadlineSeconds)",
            config.deadlineSeconds);
    else if (result.Truncated)
        answer.Error = "cut off by the token limit (AICompanion.MaxTokens)";
    else if (!result.ToolCalls.empty())
        answer.Error = "the model asked for a lookup, which this call does not run";
    else if (answer.Raw.empty())
        answer.Error = "the model returned no answer";

    return answer;
}

// A worker is through with a question, answered or dropped: the idle time counts from here (see PrimerLoop).
void QuestionOver(Job const& job)
{
    {
        std::lock_guard<std::mutex> guard(QueueMutex);
        Primers.End(Clock::now(), job.ServerFailed);
    }

    PrimerSignal.notify_all();
}

// AICompanion.PrimeCacheIdleSeconds: when no question follows an answer, the start of the last one is sent on its
// own, so that the next question, also one minutes later, finds it in the model server's cache. What pushes it out
// there is the answer before it (the larger, the more often), not time, so once is enough. A thread of its own: it
// never holds a worker that a question needs.
void PrimerLoop()
{
    std::unique_lock<std::mutex> lock(QueueMutex);
    while (Running)
    {
        Config const config = GetConfig();
        std::optional<Clock::time_point> const due =
            Primers.Due(!Queue.empty(), std::chrono::seconds(config.enabled ? config.primeIdleSeconds : 0));
        if (!due)
        {
            PrimerSignal.wait(lock);
            continue;
        }

        if (Clock::now() < *due)
        {
            PrimerSignal.wait_until(lock, *due);
            continue;
        }

        Primers.SendIdle();
        LastPrimerRequest = NextPrimerRequest;
        lock.unlock();
        PrimerRun const run = SendPrimer(config, true);
        if (config.debug)
            LOG_INFO("module.aicompanion", "mod-ai-companion: primed the model server's cache in idle time in "
                "{:.2f} s, {} of {} prompt tokens cached{}", run.Timing.Ms / 1000.0, run.Timing.CachedTokens,
                run.Timing.PromptTokens, run.Error.empty() ? "" : " (failed: " + run.Error + ")");

        lock.lock();
    }
}

void WorkerLoop()
{
    for (;;)
    {
        std::shared_ptr<Job> job;
        {
            std::unique_lock<std::mutex> lock(QueueMutex);
            QueueSignal.wait(lock, [] { return !Running || !Queue.empty(); });
            if (!Running)
                return;

            job = std::move(Queue.front());
            Queue.pop_front();
            job->IdleMs = std::chrono::duration<double, std::milli>(Primers.Begin(Clock::now())).count();
        }

        job->Dequeued = Clock::now();
        if (job->Sink.Cancel.load())
        {
            QuestionOver(*job);
            continue;
        }

        try
        {
            RunJob(*job);
        }
        catch (std::exception const& e)
        {
            Finish(*job, std::string("internal error: ") + e.what());
        }

        // The row answer is complete and on its way. Whatever happens to the second answer of a question ends up
        // in that answer's own fields; the record, and the end of a player's answer, wait until ModelDone is set.
        if (job->AlsoModel)
        {
            ModelAnswer answer;
            try
            {
                answer = WriteModelAnswer(*job);
            }
            catch (std::exception const& e)
            {
                answer.Error = std::string("internal error: ") + e.what();
            }

            std::lock_guard<std::mutex> guard(job->Sink.Mutex);
            job->Model = std::move(answer);
            job->ModelDone = true;
        }

        QuestionOver(*job);
    }
}

// What the server writes under a row answer whose words the model declared to come from what it knows (a
// general_knowledge call, see Job::GeneralKnowledge): the same words every time and the server's own, so the player
// can tell such an answer from one read from the game's data. An answer that goes out while it is written says it
// itself (MarkedByAnswer).
constexpr char const* GeneralKnowledgeLine = "This is [[warn:general knowledge]], not this server's data.";

// The links of an answer the way the lookup results write a thing, "item:5193 Cape of the Brotherhood". The player read
// the names; from the bare ids the model guessed them, one wrongly, when it was asked which of those can be used. A
// thing is named once: behind that its id alone stands for it.
std::string NamedThings(std::string const& linked)
{
    std::string out;
    std::unordered_set<std::string> named;
    for (std::size_t at = 0; at < linked.size();)
    {
        std::size_t const open = std::min(linked.find("[[", at), linked.size());
        out.append(linked, at, open - at);
        std::size_t const close = linked.find("]]", open);
        if (close == std::string::npos)
        {
            out.append(linked, open, std::string::npos);
            break;
        }

        // A thing has a number for its id; a place and a group member have none and stay links.
        std::string const target = linked.substr(open + 2, close - open - 2);
        std::size_t const id = target.find(':') + 1;
        std::string const name = id && id < target.size() && target.find_first_not_of("0123456789", id) == target.npos
            ? ThingNameOf(target) : std::string();
        if (name.empty())
            out += "[[" + target + "]]";
        else
            out += target + (named.insert(target).second ? " " + name : std::string());

        at = close + 2;
    }

    return out;
}

// An answer as it goes into the conversation history: things by id and name, styled parts and money as plain
// words, no waypoint, no length of a walk and nothing that only a tooltip said, the server's own lines
// (Job::CountLines) left out: read as its own earlier answer, the model would start to write them itself.
std::string HistoryText(std::string const& shown, std::vector<std::string> const& countLines)
{
    std::string text;
    for (std::size_t i = 0; i < shown.size();)
    {
        // A waypoint, "[[loc:440:51.2:28.7:>193 yd SW;Gadgetzan]]", or what a tooltip says, "[[tip:(skill 300)]]"
        bool const tip = shown.compare(i, 6, "[[tip:") == 0;
        std::size_t const close = tip || shown.compare(i, 6, "[[loc:") == 0 ? shown.find("]]", i) : std::string::npos;
        std::size_t const way = close == std::string::npos ? close : tip ? i : shown.find(":>", i);
        if (way == std::string::npos || way > close)
        {
            text += shown[i++];
            continue;
        }

        // Not text: left out, a waypoint with the spaces that set it apart.
        i = close + 2;
        while (!tip && i < shown.size() && shown[i] == ' ')
            ++i;
    }

    std::string out;
    std::string const plain = PlainStyles(WithoutWalks(text));
    for (std::size_t start = 0; start < plain.size();)
    {
        std::size_t const end = std::min(plain.find('\n', start), plain.size());
        std::string_view const line = std::string_view(plain).substr(start, end - start);
        start = end + 1;
        if (std::find(countLines.begin(), countLines.end(), line) != countLines.end())
            continue;

        out.append(line);
        out += '\n';
    }

    while (!out.empty() && out.back() == '\n')
        out.pop_back();

    return NamedThings(out);
}

// In a replay: the recorded result of the same lookup. First one asked with the same arguments,
// then any recorded call of that tool not yet handed out; a tool the recording never called has
// nothing to give.
std::string RecordedResult(Job& job, ToolCall& call)
{
    job.RecordedUsed.resize(job.Recorded.size(), false);
    nlohmann::json const wanted = nlohmann::json::parse(call.Arguments, nullptr, false);
    std::size_t found = job.Recorded.size();
    for (int pass = 0; pass < 3 && found == job.Recorded.size(); ++pass)
        for (std::size_t i = 0; i < job.Recorded.size(); ++i)
        {
            nlohmann::json const& lookup = job.Recorded[i];
            if (lookup.value("name", std::string()) != call.Name)
                continue;

            // The question's own recording may stand in for a lookup asked a little differently; the
            // library holds many lookups of each tool and only answers one asked the same way.
            bool const sameArguments =
                nlohmann::json::parse(lookup.value("arguments", std::string()), nullptr, false) == wanted;
            bool const own = !lookup.value("library", false);
            if ((pass == 0 && sameArguments) || (own && pass == 1 && !job.RecordedUsed[i]) || (own && pass == 2))
            {
                found = i;
                break;
            }
        }

    if (found == job.Recorded.size())
    {
        // Lookups about the world need no character, so they are simply run.
        job.Rows.BeginLookup(LookupKind(call.Name, call.Arguments), call.Arguments);
        std::string live = ExecuteTool(nullptr, call.Name, call.Arguments, &call.Usable, &job.Rows);
        live = job.Rows.EndLookup(std::move(live), call.Usable);
        call.MissedName = LastMissedName();
        if (!LastNeededCharacter())
            return live;

        call.Usable = false;
        return "Not available: this is a replay of a recorded question, and " + call.Name + " was not recorded "
               "with these arguments. Answer from the lookups that are available.";
    }

    job.RecordedUsed[found] = true;
    call.Usable = job.Recorded[found].value("usable", true);
    call.MissedName = job.Recorded[found].value("missed_name", std::string());
    nlohmann::json const& recorded = job.Recorded[found];
    std::string result = recorded.value("result", std::string());
    job.Rows.ReleaseIn(result);
    // What the rows of this lookup are is kept as data. A recording holds its text: what that says in words is read
    // from them, here alone.
    job.Rows.BeginLookup(LookupKind(call.Name, call.Arguments), call.Arguments);
    result = job.Rows.AdoptMarkers(result);
    // Which of its conclusions are about the whole lookup, and what its creatures fight at, no words say.
    if (auto const opens = recorded.find("opens"); opens != recorded.end() && opens->is_array())
        for (nlohmann::json const& row : *opens)
            if (row.is_number_unsigned())
                job.Rows.Conclude(row.get<std::size_t>(), job.Rows.KindOf(row.get<std::size_t>()), LeadPlace::Opens);

    if (auto const levels = recorded.find("levels"); levels != recorded.end() && levels->is_array())
        for (nlohmann::json const& level : *levels)
            if (level.is_array() && level.size() == 3 && std::all_of(level.begin(), level.end(),
                    [](nlohmann::json const& number) { return number.is_number_unsigned(); }))
                job.Rows.AddLevels(level[0].get<std::size_t>(), level[1].get<uint32>(), level[2].get<uint32>());

    // A recording made before the levels were kept has them in the rows of its creatures only.
    if (!recorded.contains("levels") && ClassicToolName(call.Name, call.Arguments) == "zone_creatures")
        for (std::size_t start = 0; start < result.size();)
        {
            std::size_t const end = std::min(result.find('\n', start), result.size());
            std::size_t const number = RowOnLine(std::string_view(result).substr(start, end - start));
            std::string const* const row = job.Rows.Find(number);
            std::size_t const at = row ? row->find("[[dim:level ") : std::string::npos;
            uint32 low = 0;
            uint32 high = 0;
            if (at != std::string::npos && std::sscanf(row->c_str() + at, "[[dim:level %u-%u", &low, &high) >= 1)
                job.Rows.AddLevels(number, low, high);

            start = end + 1;
        }

    job.Rows.NoteLeads(result, LookupKind(call.Name, call.Arguments));
    // The row the recording names as the one thing its lookup explained is that again.
    if (auto const subject = recorded.find("subject"); subject != recorded.end() && subject->is_number_unsigned())
        if (std::string const* row = job.Rows.Find(subject->get<std::size_t>()))
            job.Rows.NoteSubject(*row);

    // And whether its list was ranked by a score for the character. A recording made before that was kept says it
    // only in the heading of the item list.
    auto const scored = recorded.find("scored");
    if (scored != recorded.end() ? scored->is_boolean() && scored->get<bool>()
            : ClassicToolName(call.Name, call.Arguments) == "find_items"
                && result.find("by score for this character") != std::string::npos)
        job.Rows.NoteScored();

    if (auto const nearest = recorded.find("nearest");
        nearest != recorded.end() && nearest->is_boolean() && nearest->get<bool>())
        job.Rows.NoteNearest();

    if (auto const of = recorded.find("count_of"), says = recorded.find("count_says");
        of != recorded.end() && of->is_number_unsigned() && says != recorded.end() && says->is_string())
        job.Rows.NoteCountOf(of->get<std::size_t>(), says->get<std::string>());

    if (auto const entries = recorded.find("entries"); entries != recorded.end() && entries->is_string())
        job.Rows.NoteEntries(entries->get<std::string>());

    if (auto const order = recorded.find("order"); order != recorded.end() && order->is_string())
        job.Rows.NoteOrder(order->get<std::string>());

    if (auto const first = recorded.find("read_first"); first != recorded.end() && first->is_number_unsigned())
        job.Rows.NoteReadFirst(first->get<std::size_t>());

    if (auto const offer = recorded.find("offer"); offer != recorded.end() && offer->is_boolean() && offer->get<bool>())
    {
        auto const names = recorded.find("names");
        job.Rows.NoteOffer(names != recorded.end() && names->is_boolean() && names->get<bool>());
    }

    if (auto const whole = recorded.find("part_of"); whole != recorded.end() && whole->is_string())
        job.Rows.NotePart(whole->get<std::string>());

    if (auto const several = recorded.find("several");
        several != recorded.end() && several->is_boolean() && several->get<bool>())
        job.Rows.NoteSeveral();

    if (auto const off = recorded.find("not_now"); off != recorded.end() && off->is_boolean() && off->get<bool>())
        job.Rows.NoteNotNow();

    if (auto const about = recorded.find("about"); about != recorded.end() && about->is_string())
    {
        auto const way = recorded.find("way");
        job.Rows.NoteAbout(about->get<std::string>(),
            way != recorded.end() && way->is_number_unsigned() ? way->get<std::uint8_t>() : std::uint8_t(0));
    }

    return job.Rows.EndLookup(result, call.Usable);
}

// A lookup result as a model reads it that writes the whole answer itself: without row codes, and every entry
// that has a row as that row in plain words, then the entry's own line. So it reads all a row answer's model
// reads: what stands only in a row (a trainer's spells, a recipe's reagents) as well. World thread only: a row's
// links are named from the game's data. `question`: an entry it names is read wherever it stands in its list.
// `shared`: what the entries share, by their codes (CodelessView).
std::string ProseView(std::string const& result, RowBook const& rows, std::string const& question,
    std::string* shared = nullptr)
{
    return CodelessView(result, &rows, [](std::string const& row) { return PlainAnswer(row); }, question,
        ThingNameOf, PlaceNameLength, shared);
}

void OpenAnswer(Job& job, Session& session, Config const& config, std::size_t before, ToolCall& last);

// Answers tool calls the worker is waiting on. They read the Player, hence here on the world thread. None is begun
// after `until`: the worker gets the round when the last of its calls is answered, in a later update.
void ServeTools(Player* player, Session& session, Job& job, Config const& config, Clock::time_point until)
{
    std::vector<ToolCall>& calls = job.Serving;
    if (calls.empty())
    {
        std::lock_guard<std::mutex> guard(job.Sink.Mutex);
        if (!job.ToolsPending)
            return;

        calls = std::move(job.ToolCalls);
        job.Served = 0;
        job.RoundLookups = job.Rows.Lookups().size();
        ++job.Rounds;
    }

    LinkNames& links = session.Links;
    for (; job.Served < calls.size(); ++job.Served)
    {
        if (Clock::now() >= until)
            return;

        ToolCall& call = calls[job.Served];
        // Under the lookup's own name ("find" with kind items is find_items): the addon's progress line is keyed by it.
        std::size_t offset = 0;
        if (player)
            Send(player, "T~" + job.Id + "~"
                + TakeEscapedPiece(ClassicToolName(call.Name, call.Arguments) + " " + call.Arguments, offset,
                    MaxReasonBytes, true));
        double lookupMs = 0.0;
        std::size_t const lookupsBefore = job.Rows.Lookups().size();

        // The same lookup that already failed in this request would fail again: say so instead.
        std::string const key = call.Name + "\n" + call.Arguments;
        if (++job.LookupCount > MaxLookupsPerQuestion)
        {
            call.Usable = false;
            call.Result = Acore::StringFormat("Not run: this question has used its {} lookups. Answer now from "
                "what you have, and say what is still unknown.", MaxLookupsPerQuestion);
        }
        else if (job.FailedLookups.count(key))
        {
            call.Usable = false;
            call.Result = "This exact lookup was already tried for this question and found nothing, so it was not "
                          "run again. Change the query, use a different tool, or tell the player what could not "
                          "be found.";
        }
        else if (job.Replay)
        {
            call.Result = RecordedResult(job, call);
            if (!call.Usable)
                job.FailedLookups.insert(key);
        }
        else
        {
            // Lookups run on the thread that runs the game, so what they cost is watched.
            Clock::time_point const began = Clock::now();
            // The rows registered from here on are the rows of this lookup: the row book keeps what they are
            // (kind, list, lookup) as data, for the composer and for the evaluation record.
            // Whatever the style: one without rows reads the same result, cut the same way, without the codes, so
            // a question recorded under either kind of style can be asked again under the other.
            job.Rows.BeginLookup(LookupKind(call.Name, call.Arguments), call.Arguments);
            // The one lookup a question starts with took its names from the question: it is read against it.
            bool const first = calls.size() == 1 && job.Given.empty();
            call.Result = ExecuteTool(player, call.Name, call.Arguments, &call.Usable, &job.Rows,
                first ? std::string_view(job.UserText) : std::string_view());
            call.MissedName = LastMissedName();
            if (call.Usable && job.LookupNote.size() < 600)
                job.LookupNote += (job.LookupNote.empty() ? "" : "; ") + call.Name + " " + call.Arguments;

            job.Rows.NoteLeads(call.Result, LookupKind(call.Name, call.Arguments));
            call.Result = job.Rows.EndLookup(std::move(call.Result), call.Usable);

            lookupMs = std::chrono::duration<double, std::milli>(Clock::now() - began).count();
            if (lookupMs > SlowLookupMs)
                LOG_WARN("module.aicompanion", "mod-ai-companion: lookup {} {} took {:.0f} ms on the world thread",
                    call.Name, call.Arguments, lookupMs);
            else if (config.debug)
                LOG_INFO("module.aicompanion", "mod-ai-companion: lookup {} took {:.1f} ms", call.Name, lookupMs);
            if (!call.Usable)
                job.FailedLookups.insert(key);
        }

        // A miss that still registered rows names things in place of the one asked for (the closest names, the
        // other kinds that carry the name). The worker is told, as data: such a round gave the model something
        // to look up.
        if (!call.Usable && job.Rows.Lookups().size() > lookupsBefore)
            call.Offers = !job.Rows.Lookups().back().Rows.empty();

        CollectLinkNames(call.Result, links);
        call.Result = CutAtLine(std::move(call.Result), MaxToolResultBytes);
        job.Given += call.Result + "\n";

        // An answer the model writes alone is run through the link list of its question: what this result and
        // its rows link goes into that list. The text such an answer is written from is made here, where the
        // rows are; for the second answer of a test question it travels with the call.
        if (!job.Style.Rows || job.AlsoModel || job.Stream)
        {
            CollectAnswerLinks(call.Result, job.Rows, job.RowLinks);
            // An addon without profession links gets "(yours: 75)" behind each one: in the rows, not wherever the
            // model's own words name a profession.
            if (!session.LinkSkills)
                std::erase_if(job.RowLinks, [](auto const& link) { return link.second.starts_with("skill:"); });

            job.ListStale = true;
        }

        // The server adds nothing to an answer that goes out while it is written: that one says itself that it is
        // general knowledge.
        std::string const saysItself = call.Usable && call.Name == GeneralKnowledgeTool
            ? GeneralKnowledgeNote(MarkedByAnswer) : std::string();
        if (!job.Style.Rows || (job.AlsoModel && !job.Continues))
            call.Alone = ProseView(saysItself.empty() ? call.Result : saysItself, job.Rows, job.UserText);
        else if (job.Continues && saysItself.empty())
            ProseView(call.Result, job.Rows, job.UserText, &call.Alone);

        // The model reads each entry as the row the player would get, plus the entry's other facts.
        // With a style without rows it writes the whole answer itself, and reads the same without the codes.
        if (job.Style.Rows)
        {
            // With a level the question names the entries are judged for that one: the line that sets their levels
            // against the character's own would contradict them.
            nlohmann::json const given = nlohmann::json::parse(call.Arguments, nullptr, false);
            bool const otherLevel = given.is_object() && given.contains("for_level");
            call.View = ModelView(job.Stream && !saysItself.empty() ? saysItself : call.Result, job.Rows,
                ClassicToolName(call.Name, call.Arguments),
                otherLevel ? 0 : player ? player->GetLevel() : job.Level);
        }
        else
            call.View = call.Alone;

        if (job.Eval)
        {
            job.Lookups.push_back({ { "name", call.Name }, { "arguments", call.Arguments },
                                    { "usable", call.Usable }, { "missed_name", call.MissedName }, { "ms", lookupMs },
                                    { "result", call.Result },
                                    // The row of the one thing it explained, for a replay (see RecordedResult).
                                    { "subject", job.Rows.Lookups().size() > lookupsBefore
                                                     ? job.Rows.Lookups().back().Subject : std::size_t(0) },
                                    { "scored", job.Rows.Lookups().size() > lookupsBefore
                                                    && job.Rows.Lookups().back().Scored },
                                    { "nearest", job.Rows.Lookups().size() > lookupsBefore
                                                     && job.Rows.Lookups().back().Nearest } });
            if (job.Rows.Lookups().size() > lookupsBefore && job.Rows.Lookups().back().CountOf)
            {
                job.Lookups.back()["count_of"] = job.Rows.Lookups().back().CountOf;
                job.Lookups.back()["count_says"] = job.Rows.Lookups().back().CountSays;
            }

            if (job.Rows.Lookups().size() > lookupsBefore && !job.Rows.Lookups().back().Entries.empty())
                job.Lookups.back()["entries"] = job.Rows.Lookups().back().Entries;

            if (job.Rows.Lookups().size() > lookupsBefore && !job.Rows.Lookups().back().Order.empty())
                job.Lookups.back()["order"] = job.Rows.Lookups().back().Order;

            if (job.Rows.Lookups().size() > lookupsBefore && job.Rows.Lookups().back().ReadFirst)
                job.Lookups.back()["read_first"] = *job.Rows.Lookups().back().ReadFirst;

            if (job.Rows.Lookups().size() > lookupsBefore && job.Rows.Lookups().back().Offer)
            {
                job.Lookups.back()["offer"] = true;
                job.Lookups.back()["names"] = job.Rows.Lookups().back().Names;
            }

            if (job.Rows.Lookups().size() > lookupsBefore && !job.Rows.Lookups().back().Whole.empty())
                job.Lookups.back()["part_of"] = job.Rows.Lookups().back().Whole;

            if (job.Rows.Lookups().size() > lookupsBefore && job.Rows.Lookups().back().Several)
                job.Lookups.back()["several"] = true;

            if (job.Rows.Lookups().size() > lookupsBefore && job.Rows.Lookups().back().NotNow)
                job.Lookups.back()["not_now"] = true;

            if (job.Rows.Lookups().size() > lookupsBefore && !job.Rows.Lookups().back().About.empty())
            {
                job.Lookups.back()["about"] = job.Rows.Lookups().back().About;
                job.Lookups.back()["way"] = job.Rows.Lookups().back().Way;
            }

            // What the text of a result does not say of its rows.
            nlohmann::json opens = nlohmann::json::array();
            nlohmann::json levels = nlohmann::json::array();
            for (std::size_t lookup = lookupsBefore; lookup < job.Rows.Lookups().size(); ++lookup)
                for (std::size_t const row : job.Rows.Lookups()[lookup].Rows)
                {
                    if (job.Rows.Opens(row))
                        opens.push_back(row);

                    if (auto const [low, high] = job.Rows.LevelsOf(row); low)
                        levels.push_back({ row, low, high });
                }

            if (!opens.empty())
                job.Lookups.back()["opens"] = std::move(opens);

            if (!levels.empty())
                job.Lookups.back()["levels"] = std::move(levels);
        }
    }

    // The model says its answer comes from what it knows (general_knowledge). That holds until a later round of
    // lookups finds something, which is then what the answer rests on. The calls of one round are asked together
    // and their order says nothing: a round that holds the model's word keeps it, whatever else it looked up.
    if (std::any_of(calls.begin(), calls.end(),
            [](ToolCall const& call) { return call.Name == GeneralKnowledgeTool; }))
        job.GeneralKnowledge = true;
    else if (std::any_of(calls.begin(), calls.end(), [](ToolCall const& call) { return call.Usable; }))
        job.GeneralKnowledge = false;

    if (job.Stream && !calls.empty())
        OpenAnswer(job, session, config, job.RoundLookups, calls.back());

    {
        std::lock_guard<std::mutex> guard(job.Sink.Mutex);
        job.ToolCalls = std::exchange(calls, {});
        job.ToolsPending = false;
    }

    job.ToolSignal.notify_one();
}

// Sends as much of `outbox` as fits in a few addon messages, turning [[kind:id]]
// markers into link tokens. Returns how many bytes of `outbox` were consumed.
// Text that may still become a marker or a complete UTF-8 sequence is held back
// unless `final`. `levels`: the addon reads the levels some links carry (protocol 4, see ResolveLink); `standing`:
// also what NPC and quest links say of the player (protocol 5); `walks`: how far a walk leads to a place (protocol 6).
std::size_t SendText(Player* player, std::string const& id, std::string const& outbox, bool final, bool levels,
    bool standing, bool walks, bool skills, bool recipes, bool takes)
{
    std::size_t offset = 0;
    auto const resolve = [&](std::string_view marker)
    {
        if (std::string words = skills ? std::string() : ProfessionAsWords(marker, player); !words.empty())
            return words;

        // What a tooltip says for a newer addon stands behind the link as words, a space in front.
        std::string const token = ResolveLink(marker, levels, standing ? player : nullptr, walks, recipes, takes);
        return (marker.starts_with("tip:") && token.starts_with("\\Lt") ? " " : "") + token;
    };

    for (std::string const& piece : DeltaPieces(outbox, offset, MaxPiecesPerFlush, final, resolve))
        Send(player, "D~" + id + "~" + piece);

    return offset;
}

// A piece of an answer the model wrote alone, as it is shown: its links are made and nothing else is done to it. An
// id the model was not given (`given`) makes no link (GivenLinks). The names of the question's link list become
// links, the longest name first (LinkListed); then come the checks every link gets: each marker against the game,
// one link for a thing written twice, a place's name as the label of its link. The piece is complete lines or the
// one line that is still being written. Each line is done by itself: what a line comes to then does not depend on
// which lines happened to arrive with it. World thread only.
std::string ShownProse(std::string const& piece, LinkNames const& list, TargetSet const& given)
{
    static LinkNames const none;
    std::string shown;
    for (std::size_t start = 0; start < piece.size();)
    {
        std::size_t const end = std::min(piece.find('\n', start), piece.size() - 1) + 1;
        std::size_t linked = 0;
        std::string const line = GivenLinks(std::string_view(piece).substr(start, end - start), given);
        shown += Linkify(LinkListed(line, list), none, true, linked, nullptr, {}, false);
        start = end;
    }

    return shown;
}

// What the model was given for the question without any lookup: an answer that states more is one from what it
// knows (FromMemory).
std::string GivenBefore(Job const& job, Session const& session)
{
    std::string given = job.Snapshot + "\n" + job.PreviousAbout + "\n";
    for (ChatTurn const& turn : session.History)
        given += turn.Answer + "\n";

    return given;
}

// The things and places the model was given for this question by their ids: in the character state, the conversation
// (the lookups it is told stood behind an answer included), the question (a link in it comes with its id), the lookup
// results and their rows.
TargetSet GivenTargets(Job const& job, Session const& session)
{
    TargetSet given;
    CollectTargets(GivenBefore(job, session) + job.UserText + "\n" + job.Given, given);
    for (ChatTurn const& turn : session.History)
        CollectTargets(turn.Question + "\n" + turn.Lookups, given);

    for (std::string const& row : job.Rows.All())
        CollectTargets(row, given);

    return given;
}

// The names of the conversation as this question means them. Every dungeon is listed by its name alone
// (CollectDungeonNames), and a few flight points have the name of a raid (Zul'Aman, Ulduar): where a row of a
// flight point lookup of this question writes that name as a place, and no lookup of it gave the dungeon, the
// name in the model's own words is that place too.
LinkNames QuestionLinks(Session const& session, Job const& job)
{
    LinkNames places;
    for (RowBook::Lookup const& lookup : job.Rows.Lookups())
        if (ClassicToolName(lookup.Kind, lookup.Arguments) == "flight_paths")
            for (std::size_t const number : lookup.Rows)
                if (std::string const* row = job.Rows.Find(number))
                    CollectLinkTargets(*row, [](std::string_view) { return std::string(); }, places,
                        MaxLinkNamesKept);

    LinkNames names = session.Links;
    for (auto const& [name, place] : places)
        if (auto const known = names.find(name); known != names.end()
            && known->second.compare(0, 8, "dungeon:") == 0 && job.Given.find(known->second) == std::string::npos)
            known->second = place;

    KeepHolidayNames(names, job.Rows);
    return names;
}

// The second answer of a question, complete, as a player is shown it: what NextProse does piece by piece, done on the
// whole text at once. World thread only: links are checked against the game.
std::string ModelShown(std::string text, Job const& job, Session const& session)
{
    if (std::size_t const stray = text.rfind("</think>"); stray != std::string::npos)
        text.erase(0, stray + 8);

    LinkNames list = QuestionLinks(session, job);
    MergeLinkNames(list, job.RowLinks);
    KeepHolidayNames(list, job.Rows);
    std::string shown = ShownProse(job.Continues ? WithoutCodes(text, job.Rows, true) : text, list,
        GivenTargets(job, session));
    shown.erase(0, std::min(shown.find_first_not_of("\n "), shown.size()));
    while (!shown.empty() && shown.back() == '\n')
        shown.pop_back();

    return shown;
}

// When a job's answer was complete: now, or for a question that waited for its second answer, when its row answer
// was.
Clock::time_point AnsweredAt(Job const& job)
{
    return job.AlsoModel ? job.RowsDone : Clock::now();
}

// One line of JSON per console question, for comparing answer styles afterwards. `given`: the second answer of a
// test question as it stands, where the record cannot wait for the worker to hand it over (see KeepRowRecord).
void WriteEvalRecord(Config const& config, Job const& job, Session const& session, std::string const& error,
    ModelAnswer const* given = nullptr)
{
    if (config.evalFile.empty())
        return;

    // What the player would see: the reply with every known name turned into a link marker. (How far a walk leads only
    // a tooltip says: it is left out here and of the rows, which are compared with the reply.)
    std::string const shown = WithoutWalks(session.Shown);
    std::vector<std::string> rows;
    for (std::string const& row : job.Rows.All())
        rows.push_back(WithoutWalks(row));

    nlohmann::json record = {
        { "character", job.Character },
        { "replay", job.Replay },
        { "snapshot", job.Snapshot },
        { "level", job.Level },
        { "style", job.Style.Name },
        { "question", job.UserText },
        { "previous_about", job.PreviousAbout },
        { "lookups", job.Lookups },
        { "rounds", job.Rounds },
        { "rows", rows },
        { "row_meta", job.Rows.Meta() },
        { "checks", job.Checks },
        { "prompt_parts", job.PromptParts },
        { "dropped", job.Stream ? job.Rowing.Unshown() : job.Lead.Dropped() },
        { "usage", { { "model_calls", job.ModelCalls }, { "prompt_tokens", job.PromptTokens },
                     { "cached_tokens", job.CachedTokens }, { "completion_tokens", job.CompletionTokens },
                     { "reasoning_bytes", job.ReasoningBytes } } },
        { "reply_raw", session.Reply },
        { "reply_shown", shown },
        { "reply_final", PlainAnswer(shown) },
        { "seconds", std::chrono::duration<double>(AnsweredAt(job) - job.Started).count() },
        { "error", error }
    };

    // AICompanion.EvalAlsoModel: the second answer beside the row answer, as written and as a player would see it.
    if (job.AlsoModel)
    {
        ModelAnswer const& model = given ? *given : job.Model;
        record["model_style"] = job.ModelStyleName;
        record["reply_model_raw"] = model.Raw;
        record["reply_model"] = ModelShown(model.Raw, job, session);
        record["model_cut"] = nlohmann::json::array(); // nothing is taken out of that answer
        record["model_seconds"] = model.Seconds;
        record["model_usage"] = { { "prompt_tokens", model.PromptTokens },
                                  { "completion_tokens", model.CompletionTokens },
                                  { "cached_tokens", model.CachedTokens } };
        record["model_error"] = model.Error;
    }

    // Where the time of "seconds" went, which the sums of "usage" cannot tell: from the question's arrival to a
    // worker taking it up, the request that primes the model server's cache (with why it failed, when it did),
    // and every model call on its own, with the time to its first output.
    nlohmann::json calls = nlohmann::json::array();
    for (CallTiming const& call : job.Timings)
        calls.push_back({ { "ms", call.Ms }, { "first_token_ms", call.FirstTokenMs },
                          { "prompt", call.PromptTokens }, { "cached", call.CachedTokens },
                          { "completion", call.CompletionTokens } });

    record["queue_ms"] = job.Dequeued == Clock::time_point{} ? 0.0
        : std::chrono::duration<double, std::milli>(job.Dequeued - job.Started).count();
    record["primer_ms"] = job.PrimerMs;
    record["primer_error"] = job.PrimerError;
    // What the primer of idle time is judged by, beside the "cached" and "first_token_ms" of the first call: how
    // long nothing had been asked before the question, how long it waited for a primer that was running, and the
    // last primer sent before its first call (it came after the answer before when "ago_ms" is less than "idle_ms").
    record["idle_ms"] = job.IdleMs;
    record["primer_wait_ms"] = job.PrimerWaitMs;
    record["last_primer"] = job.LastPrimer;
    record["calls"] = std::move(calls);
    record["filler_tokens"] = job.Shape.Filler; // AICompanion.CacheBlockTokens; "snapshot" is without it
    // When a player had the first text, the first row and the last row of the row answer, from the question's arrival;
    // null when there was none. With AICompanion.StreamRows also the rows that did not wait for the model's text.
    auto const since = [&job](Clock::time_point at) -> nlohmann::json
    {
        return at == Clock::time_point{} ? nlohmann::json()
            : nlohmann::json(std::chrono::duration<double, std::milli>(at - job.Started).count());
    };
    record["first_text_ms"] = since(job.FirstOut);
    record["first_row_ms"] = since(job.FirstRow);
    record["last_row_ms"] = since(job.LastRow);
    record["taken_back"] = job.Retracted; // how often text the player had was taken back (Job::Loose)
    if (job.Stream)
        record["early_rows"] = job.Early;

    std::ofstream file(config.evalFile, std::ios::app);
    file << record.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
    if (!file)
        LOG_ERROR("module.aicompanion", "mod-ai-companion: cannot write AICompanion.EvalFile \"{}\"",
            config.evalFile);
}

// Something of a row answer is in the outbox, with a row in it or without. The flush that sends it takes the times of
// the evaluation record: the rows that open an answer are there before (ServeLookups).
void NoteSent(Job& job, bool row)
{
    job.TextOnTheWay = true;
    job.RowsOnTheWay = job.RowsOnTheWay || row;
}

// AICompanion.Compose: a complete answer of a style that works with rows is put together by the composer
// (AICompanionCompose.h) in place of the steps in Flush: which rows, in which order, one count line under each
// list that was cut, where the model's sentence stands. `text` is the model's text of every round, round marks
// in it. Only what needs the game is done here: the names in a line become links, a line is read as plain words.
void ComposeComplete(std::string const& text, Job& job, Session& session, Config const& config)
{
    ComposeHooks hooks;
    // What the hook linked of this answer so far, the rows it shows before the model's lines: of the things of
    // one name the one linked there is meant.
    std::string linkedSoFar;
    LinkNames const names = QuestionLinks(session, job);
    hooks.Link = [&session, &names, &linkedSoFar](std::string const& line)
    {
        std::size_t consumed = 0;
        std::string linked = Linkify(line, names, true, consumed, nullptr, session.Shown + linkedSoFar);
        linkedSoFar += linked + "\n";
        return linked;
    };
    hooks.Plain = [](std::string const& linked) { return PlainAnswer(linked); };
    // Beside rows, a line of the model's own that names what nothing the model was shown for the question holds is
    // left out. Not when the model said it answers from what it knows (general_knowledge): the server says so
    // under its words.
    if (!job.GeneralKnowledge)
    {
        std::string given = job.Snapshot + "\n" + job.PreviousAbout + "\n" + job.UserText + "\n" + job.Given;
        for (std::string const& row : job.Rows.All())
            given += row + "\n";

        for (ChatTurn const& turn : session.History)
            given += turn.Question + "\n" + turn.Answer + "\n";

        hooks.Unbacked = [given = std::move(given)](std::string const& line) { return UnbackedNames(line, given); };
    }

    // What the model's sentence is held against beside the shown rows, and the names in it that count as a fact.
    hooks.Results = job.Given;
    hooks.Question = job.UserText;
    hooks.Level = job.Level;
    hooks.Telling = [question = " " + NormalName(job.UserText) + " ",
                     character = " " + NormalName(job.Snapshot) + " "](std::string const& words)
    {
        return IsTellingName(words, question, character);
    };
    hooks.ZoneName = [](std::string const& zone)
    {
        AreaTableEntry const* const area =
            sAreaTableStore.LookupEntry(static_cast<uint32>(std::strtoul(zone.c_str(), nullptr, 10)));
        return area && area->area_name[LOCALE_enUS] ? std::string(area->area_name[LOCALE_enUS]) : std::string();
    };

    ShownAnswer answer = ComposeShown(text, job.Rows, hooks, job.Lead);
    for (std::string& note : answer.Notes)
        Note(job, config, std::move(note));

    // The rows and counts under the model's last line of its own: what the server says of the model's words (see
    // GeneralKnowledgeLine) goes above them.
    std::size_t below = 0;
    bool words = false;
    for (AnswerLine const& line : answer.Lines)
    {
        bool const own = line.Kind == AnswerLine::Type::Own || line.Kind == AnswerLine::Type::Sentence;
        words = words || own;
        if (line.Kind == AnswerLine::Type::Count)
        {
            job.CountLines.push_back(line.Text);
            job.LeftOut += line.Hidden;
        }

        below = own ? 0 : below + 1;
    }

    job.LinesBelowWords = words ? below : 0;
    // An answer with no line of the model's own is rows alone, and those are this server's data: under them the
    // line would call the rows general knowledge.
    if (job.GeneralKnowledge && !words)
    {
        Note(job, config, "the model called general_knowledge, but the answer has no words of its own: not marked");
        job.GeneralKnowledge = false;
    }

    if (!answer.Shown.empty())
        NoteSent(job, !answer.Listed.empty());

    job.Listed = std::move(answer.Listed);
    job.WordsFirst = !answer.Lines.empty() && answer.Lines.front().Kind != AnswerLine::Type::Row;
    job.Finished = true;
    // Exactly what goes to the player is what is remembered and recorded.
    session.Shown += answer.Shown;
    std::string const known = session.PlaceLabels ? answer.Shown : UnlabelPlaces(answer.Shown);
    session.Outbox += session.Styled ? known : PlainStyles(known);
}

// A test question whose row answer is complete and sent, and whose character goes while the extra call for its
// second answer is still running (AICompanion.EvalAlsoModel): the record of the row answer is written as it
// stands, and "model_error" says why the second answer is missing. The session is dropped next, and without
// this the whole record went with it. A player's own question (AICompanion.Answer "both") is never recorded.
void KeepRowRecord(Config const& config, Session const& session)
{
    if (!session.Active || !session.Active->Eval || !session.Active->AlsoModel
        || session.Active->RowsDone == Clock::time_point{})
        return;

    // The worker may still be writing: what it has handed over is read under its lock, and nothing after that.
    Job& job = *session.Active;
    ModelAnswer model;
    std::string error;
    {
        std::lock_guard<std::mutex> guard(job.Sink.Mutex);
        error = job.Sink.Error;
        if (job.ModelDone)
            model = job.Model;
        else
            model.Error = "not finished: the character logged out while this answer was being written";
    }

    WriteEvalRecord(config, job, session, error, &model);
}

// How many finished words of a line the model is still writing stay back while the line goes on to the player:
// as many as the longest name of the question's link list has, so that a name is whole, and matched before any
// shorter one, when its first word goes on. Never fewer than a place takes that a lookup writes in front of its
// marker ("Isle of Quel'Danas (The Dead Scar) [[loc:...]]" becomes one link), and never more than MaxHeldWords:
// the few names longer than that hold a line back only where it ends in the beginning of one (Job::LongNames).
constexpr std::size_t MinHeldWords = 6;
constexpr std::size_t MaxHeldWords = 8;

// The link list of the question (see Job::List), made again after each round of lookups. World thread only.
LinkNames const& LinkListOf(Session const& session, Job& job)
{
    if (job.ListStale)
    {
        // The names Linkify knows first: the thing a name stands for there stays the one it links to.
        job.List = QuestionLinks(session, job);
        MergeLinkNames(job.List, job.RowLinks);
        KeepHolidayNames(job.List, job.Rows);
        job.GivenIds = GivenTargets(job, session);
        job.HeldWords = std::clamp(LongestNameWords(job.List), MinHeldWords, MaxHeldWords);
        job.LongNames.clear();
        for (auto const& entry : job.List)
            if (static_cast<std::size_t>(std::count(entry.first.begin(), entry.first.end(), ' ')) >= job.HeldWords)
                job.LongNames.push_back(entry.first);

        job.ListStale = false;
    }

    return job.List;
}

// The line of an answer the model writes alone that is still being written, as far as it can go on to the
// player now, links made. The links are made on the whole line so far. Its last words stay back: a name may still
// grow by as many words as the longest of the list has (`words`; a name of `longNames` by more), and so may a
// marker that is not closed yet.
std::string SettledLine(std::string_view raw, LinkNames const& list, TargetSet const& given, std::size_t words,
    std::vector<std::string> const& longNames)
{
    if (std::size_t const stray = raw.rfind("</think>"); stray != std::string_view::npos)
        raw.remove_prefix(stray + 8);

    std::string const line = ShownProse(std::string(raw.substr(0, OpenMarkerStart(raw))), list, given);
    return line.substr(0, SettledLength(line, words, longNames));
}

// The next part of an answer the model writes alone, links made, taken from the front of `raw`, the text of it that
// has not gone on: its complete lines, all of it when the answer is `over`, and of the line that is still being
// written as much as is settled (SettledLine). The addon adds each message to the text as it comes, wherever in a line
// it ends. World thread only.
std::string NextProse(std::string& raw, bool over, Job& job, Session const& session, Config const& config)
{
    if (raw.empty() && !job.AheadDiffered)
        return {};

    std::size_t const lineEnd = raw.rfind('\n');
    std::size_t const ready = over ? raw.size() : lineEnd == std::string::npos ? 0 : lineEnd + 1;
    std::string lines = raw.substr(0, ready);
    raw.erase(0, ready);
    for (std::size_t mark = lines.find(RoundMark); mark != std::string::npos; mark = lines.find(RoundMark, mark))
        lines.erase(mark, RoundMark.size());

    // A closing reasoning tag in the middle of the text: what came before it was the model thinking aloud.
    if (std::size_t const stray = lines.rfind("</think>"); stray != std::string::npos)
        lines.erase(0, stray + 8);

    // The second answer of a question whose model has read the row codes: one it writes all the same is never shown.
    bool const codes = job.Continues && job.RowsDone != Clock::time_point{};
    if (codes)
        lines = WithoutCodes(lines, job.Rows, true);

    LinkNames const& list = LinkListOf(session, job);
    std::string next = ShownProse(lines, list, job.GivenIds);
    // What went on of the first of these lines while it was being written is not sent again.
    if (ready && !job.Ahead.empty())
    {
        std::size_t same = 0;
        while (same < job.Ahead.size() && same < next.size() && next[same] == job.Ahead[same])
            ++same;

        if (same < job.Ahead.size())
            ++job.AheadDiffered;

        next.erase(0, same);
        job.Ahead.clear();
    }

    if (!over && !raw.empty())
    {
        std::string const ahead = SettledLine(codes ? WithoutCodes(raw, job.Rows, false) : raw, list, job.GivenIds,
            job.HeldWords, job.LongNames);
        if (ahead.size() > job.Ahead.size() && ahead.compare(0, job.Ahead.size(), job.Ahead) == 0)
        {
            next += ahead.substr(job.Ahead.size());
            job.Ahead = ahead;
        }
    }

    // Noted when the answer is over: until then the notes are the worker's to write.
    if (over && job.AheadDiffered)
    {
        Note(job, config, Acore::StringFormat("{} line(s) that went on while they were being written read "
            "differently when whole", job.AheadDiffered));
        job.AheadDiffered = 0;
    }

    // Models often open with an empty line.
    if (!job.ProseBegun)
        next.erase(0, std::min(next.find_first_not_of("\n "), next.size()));

    job.ProseBegun = job.ProseBegun || !next.empty();
    return next;
}

// Takes the text the worker has handed over: as it is for what is made of it, without the round marks for the record.
// The caller holds the lock of the sink.
void TakePending(Job& job, Session& session)
{
    // What has gone on of the answer so far is no part of it (Job::Loose): the answer starts anew.
    if (std::exchange(job.TakenBack, false))
    {
        job.Retract = job.Retract || !session.Shown.empty();
        session.Raw.clear();
        session.Outbox.clear();
        session.Reply.clear();
        session.Shown.clear();
        job.Ahead.clear();
        job.AheadDiffered = 0;
        job.ProseBegun = false;
        job.Rowing = RowStream();
        job.FirstOut = job.FirstRow = job.LastRow = Clock::time_point{};
        job.TextOnTheWay = job.RowsOnTheWay = false;
    }

    session.Raw += job.Sink.Pending;
    for (std::size_t at = 0;;)
    {
        std::size_t const mark = job.Sink.Pending.find(RoundMark, at);
        session.Reply.append(job.Sink.Pending, at, mark == std::string::npos ? mark : mark - at);
        if (mark == std::string::npos)
            break;

        at = mark + RoundMark.size();
    }

    job.Sink.Pending.clear();
}

// AICompanion.StreamRows: one step of an answer that goes out while the model writes it. `next` asks the RowStream for
// what can go to the player now; what it returns is sent, remembered and recorded as it is. World thread only.
void StreamStep(Job& job, Session& session, Config const& config,
    std::function<std::string(StreamHooks const& hooks)> const& next)
{
    StreamHooks hooks;
    std::optional<LinkNames> names; // made for the first row of the step: most steps have none
    std::string linkedNow;
    hooks.Link = [&](std::string const& line)
    {
        if (!names)
            names = QuestionLinks(session, job);

        std::size_t consumed = 0;
        std::string linked = Linkify(line, *names, true, consumed, nullptr, session.Shown + linkedNow);
        linkedNow += linked + "\n";
        return linked;
    };
    hooks.Plain = [](std::string const& linked) { return PlainAnswer(linked); };
    // The opening words, as those of an answer the model writes alone: only their links are made.
    hooks.Words = [&](std::string const& line, bool whole)
    {
        std::string raw = whole ? line + "\n" : line;
        std::string words = NextProse(raw, false, job, session, config);
        while (whole && !words.empty() && words.back() == '\n')
            words.pop_back();

        return words;
    };
    std::size_t const rowsBefore = job.Rowing.Shown().size();
    std::string const part = next(hooks);
    if (part.empty())
        return;

    NoteSent(job, job.Rowing.Shown().size() > rowsBefore);
    session.Shown += part;
    std::string const known = session.PlaceLabels ? part : UnlabelPlaces(part);
    session.Outbox += session.Styled ? known : PlainStyles(known);
}

// The lookups of a round are served, those after the first `before` of the question: the rows that open the answer
// whatever the model writes go to the player now, behind what the model wrote before it asked for the lookups. Under
// the last result of the round it reads what the player sees and so what is left to write.
void OpenAnswer(Job& job, Session& session, Config const& config, std::size_t before, ToolCall& last)
{
    {
        std::lock_guard<std::mutex> guard(job.Sink.Mutex);
        TakePending(job, session);
    }

    StreamStep(job, session, config, [&](StreamHooks const& hooks)
    {
        std::string part = job.Rowing.Next(session.Raw, false, job.Rows, hooks);
        std::size_t const shown = job.Rowing.Shown().size();
        // The model has said that its answer comes from what it knows: its words are the answer then, and with a row
        // sent it would be told to write none.
        part += job.Rowing.Open(job.Rows, before, hooks, job.GeneralKnowledge);

        job.Early.insert(job.Early.end(), job.Rowing.Shown().begin() + static_cast<std::ptrdiff_t>(shown),
            job.Rowing.Shown().end());
        return part;
    });
    last.Told = job.Rowing.Told(job.Rows);
    last.SeesRows = !job.Rowing.Shown().empty();
}

// The rest of such an answer, once the model has written all of it: what the steps for a complete answer keep of it.
void FinishStream(Job& job, Session& session, Config const& config)
{
    StreamStep(job, session, config,
        [&](StreamHooks const& hooks) { return job.Rowing.Next(session.Raw, true, job.Rows, hooks); });
    for (AnswerLine const& line : job.Rowing.Lines())
        if (line.Kind == AnswerLine::Type::Count)
        {
            job.CountLines.push_back(PlainStyles(line.Text));
            job.LeftOut += line.Hidden;
        }

    if (std::size_t const lines = job.Rowing.Unshown().size())
        Note(job, config, Acore::StringFormat("words of the model's behind a row: not shown ({} line(s))", lines));

    // A second answer, which the model writes alone, begins with nothing of this one (NextProse).
    std::string nothing;
    NextProse(nothing, true, job, session, config);
    job.Ahead.clear();
    job.ProseBegun = false;
    job.Listed = job.Rowing.Shown();
    job.WordsFirst = !job.Rowing.Lines().empty() && job.Rowing.Lines().front().Kind != AnswerLine::Type::Row;
    job.Finished = true;
}

// A question asked from the console whose character goes before its answer is complete and sent (it logged out):
// the question is dropped, and whoever waits for its record (a test runner, for minutes) would learn neither that
// none will come nor why. The record says so at once. It holds what the world thread owns of the job; the answer
// checks and the usage counters are the worker's, which may still be writing them, and are left out. Not where
// KeepRowRecord kept the record of a complete row answer, and never for a question that is reset or cancelled: a
// record written then would be taken for the answer to the question asked next.
void WriteAbortRecord(Config const& config, Session const& session)
{
    if (!session.Active || !session.Active->Eval || config.evalFile.empty())
        return;

    Job const& job = *session.Active;
    if (job.AlsoModel && job.RowsDone != Clock::time_point{})
        return;

    nlohmann::json const record = {
        { "character", job.Character },
        { "replay", job.Replay },
        { "snapshot", job.Snapshot },
        { "level", job.Level },
        { "style", job.Style.Name },
        { "question", job.UserText },
        { "lookups", job.Lookups },
        { "rounds", job.Rounds },
        { "reply_raw", session.Reply },
        { "reply_shown", WithoutWalks(session.Shown) },
        { "seconds", std::chrono::duration<double>(Clock::now() - job.Started).count() },
        { "error", "aborted: the character logged out before the answer was complete" }
    };

    std::ofstream file(config.evalFile, std::ios::app);
    file << record.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
    if (!file)
        LOG_ERROR("module.aicompanion", "mod-ai-companion: cannot write AICompanion.EvalFile \"{}\"",
            config.evalFile);

    LOG_INFO("module.aicompanion", "mod-ai-companion: {} logged out before its answer was complete: the question "
        "was dropped and recorded as aborted", job.Character);
}

// AICompanion.Answer "both": the server's line between the row answer and the answer the model wrote alone, the
// same words every time, so the player can tell where the one ends and the other begins.
constexpr char const* ModelAnswerLine = "Written by the model:";

// What has come of the answer the model writes alone since the last flush, for a player who is shown both answers and
// gets it under ModelAnswerLine while it is written. Where no answer came, or it broke off, the server says so at its
// end, with why for staff (the backend's words can name hosts). World thread only, once the row answer has been sent.
std::string NextModelPart(Job& job, Session const& session, Config const& config, Player const* player)
{
    bool over = false;
    {
        std::lock_guard<std::mutex> guard(job.Sink.Mutex);
        job.ModelRaw += job.Sink.Held;
        job.Sink.Held.clear();
        over = job.ModelDone;
    }

    std::string part = NextProse(job.ModelRaw, over, job, session, config);
    if (!over)
        return part;

    job.ModelSent = true;
    while (!part.empty() && part.back() == '\n')
        part.pop_back();

    if (job.ProseBegun && job.Model.Error.empty())
        return part;

    part += job.ProseBegun ? "\nThe model's answer broke off here." : "The model wrote no answer this time.";
    if (!job.Model.Error.empty()
        && (config.debug || (player && player->GetSession()->GetSecurity() >= SEC_GAMEMASTER)))
        part += " (" + job.Model.Error + ")";

    return part;
}

// What the server writes under an answer that ends in the middle: the time or the room for it ran out, or the model
// server failed.
constexpr char const* BrokeOffLine = "The answer broke off before it was complete.";

// While a question waits for a free worker: tells the addon its place in the queue when that changes, and that a
// worker has taken it (place 0) if it had been told one. A question whose time is over leaves the queue here: all
// workers are busy, and the next one to be free may be minutes away. World thread only.
void WatchQueue(Player* player, Job& job, Config const& config)
{
    if (!job.Waiting)
        return;

    std::size_t place = 0;
    bool late = false;
    {
        std::lock_guard<std::mutex> guard(QueueMutex);
        auto const own = std::find_if(Queue.begin(), Queue.end(),
            [&job](std::shared_ptr<Job> const& queued) { return queued.get() == &job; });
        if (own != Queue.end())
        {
            // One its player has stopped takes no time: the worker passes it over.
            place = 1 + static_cast<std::size_t>(std::count_if(Queue.begin(), own,
                [](std::shared_ptr<Job> const& ahead) { return !ahead->Sink.Cancel.load(); }));
            late = SecondsLeft(job.Started + std::chrono::seconds(config.deadlineSeconds)) < MinRoundSeconds;
            if (late)
                Queue.erase(own);
        }
    }

    job.Waiting = place && !late;
    if (late)
    {
        // For the record's "queue_ms": it waited until now.
        job.Dequeued = Clock::now();
        Finish(job, WaitedTooLong);
        // No worker will write the second answer, and Flush waits for one.
        std::lock_guard<std::mutex> guard(job.Sink.Mutex);
        job.Model.Error = "not asked for: the question waited too long in the queue";
        job.ModelDone = true;
    }
    // A free worker takes a question at once, but it may still be waking up now: that is no queue to tell of.
    else if (place != job.Place && Clock::now() - job.Started >= std::chrono::seconds(1))
    {
        job.Place = place;
        if (player)
            Send(player, Acore::StringFormat("K~{}~{}", job.Id, place));
    }
}

// Sends what the worker produced since the last flush. Returns false when the session should be dropped.
bool Flush(ObjectGuid guid, Session& session, Config const& config)
{
    if (!session.Active)
        return true;

    // A replayed question has no player behind it: nothing is sent, the outcome is only recorded.
    Player* player = ObjectAccessor::FindConnectedPlayer(guid);
    if (!player && !session.Active->Replay)
    {
        KeepRowRecord(config, session);
        WriteAbortRecord(config, session);
        Abort(session);
        return false;
    }

    Job& job = *session.Active;
    WatchQueue(player, job, config);

    bool done = false;
    std::string error;
    {
        std::lock_guard<std::mutex> guard(job.Sink.Mutex);
        TakePending(job, session);
        done = job.Sink.Done;
        error = job.Sink.Error;
    }

    // Sent in front of anything new: what OpenAnswer has put into the outbox waits there until SendText.
    if (std::exchange(job.Retract, false))
    {
        ++job.Retracted;
        if (player)
            Send(player, "X~" + job.Id);
    }

    // This call completes the answer: what the server adds once under a complete answer is added in it.
    bool const closing = done && !job.Finished;

    // An answer the model writes alone goes on while it is being written, as it is: only its links are made. What is
    // done to `text` below is done to an answer with rows.
    if (!job.Style.Rows)
    {
        std::string const next = NextProse(session.Raw, done, job, session, config);
        session.Shown += next;
        std::string const known = session.PlaceLabels ? next : UnlabelPlaces(next);
        session.Outbox += session.Styled ? known : PlainStyles(known);
    }

    // AICompanion.StreamRows: a row goes out when its code has arrived. Nothing is left for the steps below then.
    if (job.Stream && !job.Finished)
    {
        if (done)
            FinishStream(job, session, config);
        else
            StreamStep(job, session, config, [&](StreamHooks const& hooks)
                { return job.Rowing.Next(session.Raw, false, job.Rows, hooks); });
    }

    // With rows the answer goes out whole, when it is over: the model's sentence is written last and shown
    // first, above the entries, so nothing can be sent before it is there.
    std::size_t const ready = done && job.Style.Rows ? session.Raw.size() : 0;

    // With rows, what the model says before its answer (its plan, a draft) is held back and dropped:
    // nothing goes out until the first entry arrives or the answer is over.
    std::string text = session.Raw.substr(0, ready);
    session.Raw.erase(0, ready);
    // With the composer switched on it puts the complete answer together; nothing is left for the steps below,
    // which then find no text and an answer that is finished.
    if (config.compose && job.Style.Rows && done && !job.Finished)
    {
        ComposeComplete(text, job, session, config);
        text.clear();
    }

    {
        // Round by round: what a round wrote before going off to look something up is not answer.
        std::string passed;
        for (std::size_t at = 0;;)
        {
            std::size_t const mark = text.find(RoundMark, at);
            std::string const part = text.substr(at, mark == std::string::npos ? mark : mark - at);
            passed += job.Style.Rows ? job.Lead.Feed(part, job.Rows) : part;
            if (mark == std::string::npos)
                break;

            if (job.Style.Rows)
                job.Lead.RoundEnded();

            at = mark + RoundMark.size();
        }

        text = std::move(passed);
        if (job.Style.Rows && done && !job.Finished)
            text += job.Lead.Finish();
    }

    // A closing reasoning tag in the middle of the text: what came before it was the model thinking
    // aloud, the answer is what follows.
    if (std::size_t const stray = text.rfind("</think>"); stray != std::string::npos)
        text.erase(0, stray + 8);

    if (!text.empty())
    {
        // Handles the model wrote become the lines the lookups prepared, before links are made.
        // Only for styles that work with handles: elsewhere "R2" in an answer is just text. With
        // such a style a handle no lookup gave out is dropped, never shown as a code.
        // A list the server said to show whole is filled in here, whichever of its entries the model
        // chose; the entry backstop then lets that many through.
        if (job.Style.Rows)
        {
            std::size_t filled = 0;
            text = FillPinned(text, job.Rows, job.PinnedDone, &filled);
            if (filled)
                // Two more than the group: a verdict row the server puts in front of it is an entry too (a
                // vendor's twelve wares under its "sells 12 items" row came out as eleven).
                job.Tidy.Allow(std::min(filled, MaxPinnedEntries) + 2);
        }

        std::string const piece = ExpandRows(SortHandleRuns(text), job.Rows, &job.Listed);
        std::size_t linked = 0;
        std::string tidy = CollapseEcho(Linkify(piece, session.Links, true, linked, &job.Tidy, session.Shown));

        // Whether the answer ends with a sentence of the model's under its entries. A row written as a
        // sentence ("[Nergal] sells [Roasted Quail], 40s for 5.") is told from it by the row book, not by
        // its spacing.
        bool modelSentence = false;
        bool sentenceDropped = false;
        if (job.Style.Rows)
        {
            std::string_view all = piece;
            while (!all.empty() && (all.back() == '\n' || all.back() == ' '))
                all.remove_suffix(1);

            if (std::size_t const lastBreak = all.rfind('\n'); lastBreak != std::string_view::npos)
            {
                std::string_view const last = all.substr(lastBreak + 1);
                modelSentence = !last.empty() && !job.Rows.Has(last) && last.find("  [[") == std::string_view::npos
                    && !(last.front() == '(' && last.back() == ')');
            }
        }

        // Whether a closing sentence adds anything is the model's to judge: the server no longer drops one for
        // its wording (word lists for "only repeats", yes/no words). Sentences are still dropped on data: a
        // server verdict row shown, a quoted verdict row, row codes left in it.
        // The last line is a sentence that quotes a verdict row of the server's ("worn gear ok for level 23 says
        // your gear is fine for level 23", "for an Alliance character is for an Alliance character"): the row is
        // shown already, and the sentence around its words came out garbled round after round.
        if (done && modelSentence && !sentenceDropped)
        {
            std::string all = session.Shown + tidy;
            while (!all.empty() && (all.back() == '\n' || all.back() == ' '))
                all.pop_back();

            std::size_t const lastBreak = all.rfind('\n');
            std::string const last = lastBreak == std::string::npos ? std::string() : all.substr(lastBreak + 1);
            std::size_t const cut = last.empty() ? std::string::npos : tidy.rfind(last);
            if (cut != std::string::npos && last.find("  [[") == std::string::npos && last.compare(0, 2, "[[") != 0)
            {
                auto const lowered = [](std::string text)
                {
                    std::transform(text.begin(), text.end(), text.begin(),
                        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    return text;
                };
                std::string const sentence = lowered(PlainAnswer(last));
                for (RowBook::Lead const& lead : job.Rows.Leads())
                {
                    std::string const* row = job.Rows.Find(lead.Row);
                    if (!row)
                        continue;

                    // The words of the row's first part, as a handle written inside a sentence gives them.
                    std::string const words = lowered(PlainAnswer(row->substr(0, row->find("  "))));
                    if (words.size() >= 12 && sentence.find(words) != std::string::npos)
                    {
                        Note(job, config, "closing sentence quoted a verdict row: left out");
                        sentenceDropped = true;
                        tidy.erase(cut);
                        while (!tidy.empty() && tidy.back() == '\n')
                            tidy.pop_back();

                        break;
                    }
                }
            }
        }

        // A sentence that still holds a row code ("R1-R3 are your known recipes"): the codes stand for nothing
        // the player can see, so the sentence goes.
        if (done && modelSentence && !sentenceDropped)
        {
            std::string all = tidy;
            while (!all.empty() && (all.back() == '\n' || all.back() == ' '))
                all.pop_back();

            std::size_t const lastBreak = all.rfind('\n');
            std::string const last = lastBreak == std::string::npos ? all : all.substr(lastBreak + 1);
            bool coded = false;
            for (std::size_t i = 0; i + 1 < last.size() && !coded; ++i)
                coded = last[i] == 'R' && std::isdigit(static_cast<unsigned char>(last[i + 1]))
                    && (i == 0 || !std::isalnum(static_cast<unsigned char>(last[i - 1])));

            if (coded)
                if (std::size_t const cut = tidy.rfind(last); cut != std::string::npos)
                {
                    Note(job, config, "the sentence still held row codes: left out");
                    sentenceDropped = true;
                    tidy.erase(cut);
                    while (!tidy.empty() && tidy.back() == '\n')
                        tidy.pop_back();
                }
        }

        // A sentence that links one thing twice ("[Sanuye Runetotem] is [Sanuye Runetotem], 41 yards west": the
        // model wrote a row's code and the name beside it) reads garbled, and its rows are shown already. On the
        // recorded round this was five of the eight garbled sentences among the 120 that name a row.
        if (done && modelSentence && !sentenceDropped)
        {
            std::string all = tidy;
            while (!all.empty() && (all.back() == '\n' || all.back() == ' '))
                all.pop_back();

            std::size_t const lastBreak = all.rfind('\n');
            std::string const last = lastBreak == std::string::npos ? all : all.substr(lastBreak + 1);
            // The same line as the model wrote it, with its codes: a code written twice may stand twice.
            std::string_view written = text;
            while (!written.empty() && (written.back() == '\n' || written.back() == ' '))
                written.remove_suffix(1);

            if (std::size_t const at = written.rfind('\n'); at != std::string_view::npos)
                written.remove_prefix(at + 1);

            if (NamedMoreThanWritten(written, last, job.Rows))
                if (std::size_t const cut = tidy.rfind(last); cut != std::string::npos)
                {
                    Note(job, config, "a row code became a link the sentence held already: left out");
                    sentenceDropped = true;
                    tidy.erase(cut);
                    while (!tidy.empty() && tidy.back() == '\n')
                        tidy.pop_back();
                }
        }

        // The sentence opens the answer: it says what the entries under it are the detail of. Where the server
        // wrote the opening itself (a verdict row), the model's is left out.
        if (done && modelSentence && !sentenceDropped && session.Shown.empty())
        {
            while (!tidy.empty() && (tidy.back() == '\n' || tidy.back() == ' '))
                tidy.pop_back();

            if (std::size_t const lastBreak = tidy.rfind('\n'); lastBreak != std::string::npos)
            {
                std::string const sentence = tidy.substr(lastBreak + 1);
                tidy.erase(lastBreak);
                while (!tidy.empty() && tidy.back() == '\n')
                    tidy.pop_back();

                // The verdict rows of the server that the answer shows: one of them opens it.
                std::vector<std::string const*> verdicts;
                for (RowBook::Lead const& lead : job.Rows.Leads())
                    if (std::string const* row = job.Rows.Find(lead.Row);
                        row && !row->empty() && tidy.find(*row) != std::string::npos)
                        verdicts.push_back(row);

                if (!verdicts.empty())
                {
                    // A verdict may not be all that was asked ("how much is it" under "you cannot use it", "no
                    // key is needed" under a verdict on the level): the model's sentence stays, as the closing
                    // line, but for what only repeats one of those rows. Left out under every verdict, the
                    // sentence that held the answer was lost with it.
                    // Clause by clause: one whose facts are all in a verdict row goes, what the sentence adds
                    // stays ("Your Alchemy is only 1/75 with 3 recipes known; [X] and [Y] are the next to learn"
                    // stood under a row that had said the first half).
                    // The verdict rows are read together: a sentence whose facts were spread over two of them
                    // ("[Noxxion] is level 46, 20 above you") repeated them all the same.
                    std::string shownVerdicts;
                    for (std::string const* row : verdicts)
                        shownVerdicts += *row + "\n";

                    // Only the parts that restate two or more numbers of those rows go: taken out whole when
                    // every fact stood in a row, "needs no key" and "a 40-player raid" went with the numbers.
                    std::string kept = TrimRepeats(sentence, shownVerdicts);
                    if (kept != sentence)
                        Note(job, config, kept.empty()
                            ? "the model's sentence only repeated a verdict row of the server: left out"
                            : "a part of the model's sentence repeated a verdict row of the server: left out");

                    // A sentence that began as the note behind a row code starts in lower case.
                    if (!kept.empty())
                    {
                        kept[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(kept[0])));
                        tidy += "\n" + kept;
                    }
                }
                else if (!sentence.empty())
                    tidy = sentence + "\n" + tidy;
            }
        }

        // Exactly what goes to the player is what is remembered and recorded.
        session.Shown += tidy;
        std::string const known = session.PlaceLabels ? tidy : UnlabelPlaces(tidy);
        session.Outbox += session.Styled ? known : PlainStyles(known);
    }

    if (done && !job.Finished)
    {
        job.Finished = true;
        // Each cut list gets its count directly under its own last row. Where a row of a list cannot be found
        // in the text, the one count at the end stays.
        bool placed = false;
        if (job.Style.Rows)
        {
            auto const counts = job.Rows.CountsBehind(job.Listed);
            std::vector<std::string> lines;
            {
                std::string const& text = session.Shown;
                for (std::size_t start = 0; start <= text.size();)
                {
                    std::size_t const end = std::min(text.find('\n', start), text.size());
                    lines.push_back(text.substr(start, end - start));
                    start = end + 1;
                }
            }

            // For each list the last line of the answer that is one of its rows, counted from the end.
            std::vector<std::pair<std::size_t, std::size_t>> spots; // lines after it, hidden count
            std::size_t found = 0;
            for (auto const& [hidden, rows] : counts)
            {
                std::size_t last = lines.size();
                for (std::size_t i = 0; i < lines.size(); ++i)
                    for (std::size_t const number : rows)
                        if (std::string const* row = job.Rows.Find(number); row && *row == lines[i])
                            last = i;

                if (last >= lines.size())
                    continue;

                // Two cuts of one list (the same last row) are one count.
                auto const same = std::find_if(spots.begin(), spots.end(),
                    [&](std::pair<std::size_t, std::size_t> const& spot) { return spot.first == lines.size() - 1 - last; });
                if (same != spots.end())
                    same->second += hidden;
                else
                    spots.emplace_back(lines.size() - 1 - last, hidden);
                ++found;
            }

            if (!counts.empty() && found == counts.size())
            {
                placed = true;
                // The one farthest from the end first: an insert adds a line only below its own spot, so the
                // spots nearer the end keep their distance from it.
                std::sort(spots.rbegin(), spots.rend());
                auto const insert = [](std::string& text, std::size_t linesAfter, std::string const& line)
                {
                    std::size_t at = text.size();
                    for (std::size_t skipped = 0; skipped < linesAfter && at != std::string::npos && at > 0; ++skipped)
                        at = text.rfind('\n', at - 1);

                    if (at == std::string::npos)
                        at = text.size();

                    text.insert(at, "\n" + line);
                };

                for (auto const& [linesAfter, hidden] : spots)
                {
                    std::string const line = Acore::StringFormat("({} more not shown)", hidden);
                    job.CountLines.push_back(line);
                    insert(session.Shown, linesAfter, line);
                    insert(session.Outbox, linesAfter, line);
                }
            }
        }

        std::string tail = job.Tidy.Finish(job.Style.Rows && !placed ? job.Rows.HiddenBehind(job.Listed) : 0);
        if (std::size_t const lists = job.Style.Rows && !placed ? job.Rows.ListsBehind(job.Listed) : 0;
            lists > 1 && tail.size() > 1 && tail.front() == '(')
            tail = Acore::StringFormat("(over the {} lists above: {}", lists, tail.substr(1));

        if (!tail.empty())
            job.CountLines.push_back(tail.substr(0, tail.find('\n')));

        AddUnderEntries(session.Shown, tail);
        AddUnderEntries(session.Outbox, tail);
        while (!session.Outbox.empty() && session.Outbox.back() == '\n')
            session.Outbox.pop_back();

        while (!session.Shown.empty() && session.Shown.back() == '\n')
            session.Shown.pop_back();
    }

    // A row answer the model gave without a lookup and without that call, but with facts nothing it was shown holds
    // (see FromMemory), is one from what it knows all the same.
    bool const marks = closing && job.Style.Rows && !job.Stream && !job.SelfAnswered && error.empty();
    if (marks && !job.LookupCount && !job.GeneralKnowledge)
    {
        if (FromMemory(PlainStyles(session.Shown), GivenBefore(job, session), job.UserText))
        {
            Note(job, config, "no lookup, and the answer states what the character state does not hold");
            job.GeneralKnowledge = true;
        }
    }

    // A row answer from what the model knows (Job::GeneralKnowledge) says so in a line of the server's. The call of
    // general_knowledge or the check above decides it. Not where the server answered itself or gave an error. An
    // answer that goes out while it is written says it itself (MarkedByAnswer).
    if (marks && job.GeneralKnowledge && !session.Shown.empty())
    {
        Note(job, config, "the answer is marked as general knowledge");
        // Directly under the model's own words: under the rows that stand below them it read as said of the rows.
        auto const under = [&job](std::string& text, std::string const& line)
        {
            std::size_t at = text.size();
            for (std::size_t rows = 0; rows < job.LinesBelowWords && at != std::string::npos && at > 0; ++rows)
                at = text.rfind('\n', at - 1);

            text.insert(at == std::string::npos ? text.size() : at, "\n" + line);
        };

        under(session.Shown, GeneralKnowledgeLine);
        under(session.Outbox, session.Styled ? GeneralKnowledgeLine : PlainStyles(GeneralKnowledgeLine));
        job.CountLines.push_back(PlainStyles(GeneralKnowledgeLine));
    }

    // Text that just stops reads as an answer that ends there.
    if (closing && job.BrokeOff && error.empty())
    {
        std::string const line = (session.Shown.empty() || session.Shown.back() == '\n' ? "" : "\n")
                               + std::string(BrokeOffLine);
        session.Shown += line;
        session.Outbox += line;
        job.CountLines.emplace_back(BrokeOffLine);
    }

    // The second answer of a player's question goes out while it is being written, once the row answer is sent and the
    // server's line stands under it (below). It never goes into Shown: the history keeps the row answer only.
    // (SelfAnswered is the worker's to write until the row answer is done.)
    bool const showModel = done && job.ShowModel && error.empty() && !job.SelfAnswered;
    bool const second = showModel && job.RowsDone != Clock::time_point{};
    if (second && !job.ModelSent)
    {
        std::string const part = NextModelPart(job, session, config, player);
        std::string const known = session.PlaceLabels ? part : UnlabelPlaces(part);
        session.Outbox += session.Styled ? known : PlainStyles(known);
    }

    if (player)
        session.Outbox.erase(0, SendText(player, job.Id, session.Outbox, second ? job.ModelSent : done,
            session.LinkLevels, session.LinkStanding, session.LinkWalks, session.LinkSkills,
            session.LinkRecipes, session.LinkTakes));
    else
        session.Outbox.clear();

    Clock::time_point const sent = Clock::now();
    if (std::exchange(job.TextOnTheWay, false) && job.FirstOut == Clock::time_point{})
        job.FirstOut = sent;

    if (job.RowsOnTheWay && job.FirstRow == Clock::time_point{})
        job.FirstRow = sent;

    if (job.RowsOnTheWay && session.Outbox.empty())
    {
        job.LastRow = sent;
        job.RowsOnTheWay = false;
    }

    // The addon gives up on a question after 45 s without a message for it. A queue, a slow model call, a retry
    // and the second answer of "both" each can be silent longer, so a sign of life goes out while the question
    // is open. An older addon counts any message with the question's id as one and ignores the verb.
    if (player && Clock::now() - job.KeptAlive >= std::chrono::seconds(15))
    {
        job.KeptAlive = Clock::now();
        Send(player, "K~" + job.Id);
    }

    if (!done || !session.Outbox.empty())
        return true;

    // A question that also gets an answer written by the model alone (AICompanion.EvalAlsoModel, AICompanion.Answer
    // "both"): the row answer is complete and sent, and its time stops here. Its record, and the end of the answer
    // a player is shown, wait for the worker's second answer.
    // A player who is shown both gets the server's line under the rows at once: more is coming.
    if (job.AlsoModel)
    {
        if (job.RowsDone == Clock::time_point{})
        {
            job.RowsDone = Clock::now();
            if (showModel)
            {
                session.Outbox += Acore::StringFormat("\n\n{}\n", ModelAnswerLine);
                return true;
            }
        }

        std::lock_guard<std::mutex> guard(job.Sink.Mutex);
        if (!job.ModelDone)
            return true;
    }

    if (showModel && !job.ModelSent)
        return true;

    if (job.Eval)
        WriteEvalRecord(config, job, session, error);

    if (!error.empty())
    {
        LOG_WARN("module.aicompanion", "mod-ai-companion: request for {} failed: {}", job.Character, error);

        // Players get a plain sentence; the backend's own words go to staff and to the log.
        bool const detail = config.debug || job.PublicError.empty()
            || (player && player->GetSession()->GetSecurity() >= SEC_GAMEMASTER);
        std::string reason = detail ? error : job.PublicError;
        // The model server failed behind a part of the answer that the player has already.
        if (!job.PublicError.empty() && !session.Shown.empty())
            reason = BrokeOffLine + (detail ? " (" + error + ")" : std::string(" Try again in a moment."));

        if (player)
            SendError(player, job.Id, reason);
    }
    else
    {
        if (player)
            Send(player, "END~" + job.Id);

        if (config.debug)
            LOG_INFO("module.aicompanion", "mod-ai-companion: answered {}: {}", job.Character, session.Shown);

        // Kept so it can be judged later whether anything that mattered was thrown away.
        if (config.debug)
            for (std::string const& dropped : job.Lead.Dropped())
                LOG_INFO("module.aicompanion", "mod-ai-companion: dropped before the answer of {}: {}",
                    job.Character, dropped);

        if (config.debug)
            LOG_INFO("module.aicompanion", "mod-ai-companion: usage for {}: {} model call(s), {} prompt tokens "
                "({} cached), {} completion tokens, {} bytes of reasoning, {:.1f} s", job.Character,
                job.ModelCalls, job.PromptTokens, job.CachedTokens, job.CompletionTokens, job.ReasoningBytes,
                std::chrono::duration<double>(AnsweredAt(job) - job.Started).count());

        if (config.debug && job.AlsoModel)
            LOG_INFO("module.aicompanion", "mod-ai-companion: model-written answer for {} as well: {} prompt tokens "
                "({} cached), {} completion tokens, {:.1f} s{}{}", job.Character, job.Model.PromptTokens,
                job.Model.CachedTokens, job.Model.CompletionTokens, job.Model.Seconds,
                job.Model.Error.empty() ? "" : "; ", job.Model.Error);

        // As the model wrote it: a player's question has no record (AICompanion.EvalFile), and without the text the
        // second answer could not be judged later. The first one is logged whole above.
        if (config.debug && job.ShowModel && !job.Model.Raw.empty())
            LOG_INFO("module.aicompanion", "mod-ai-companion: second answer for {}: {}", job.Character, job.Model.Raw);

        if (config.historyTurns)
        {
            // What the player saw, not the handles: those mean nothing in the next question. As
            // plain words, each thing by its id and name: styled parts and waypoints carry distances of that
            // moment, and seeing whole rows "it wrote" teaches the model to write rows itself.
            // The lookups behind it go along: "show all" or "and for horde?" as the next question had nothing
            // to repeat, and the model asked the player what was meant. So do its links, read now, from which the
            // next question's state says what the conversation is about: "is there an inn there" was searched
            // around the asker or answered from a zone card.
            // That a list was cut goes along too: the history text leaves its "(N more not shown)" out, and "show
            // all" a turn later did not know that more existed or how many.
            if (std::size_t const hidden = job.LeftOut ? job.LeftOut
                    : job.Style.Rows ? job.Rows.HiddenBehind(job.Listed) : 0;
                hidden && !job.LookupNote.empty())
                job.LookupNote += Acore::StringFormat("; list cut: {} more not shown", hidden);

            session.History.push_back({ std::move(job.UserText), HistoryText(session.Shown, job.CountLines),
                                        job.LookupNote, std::string(),
                                        ReadAnswer(player, session.Shown, job.Rows, job.Listed, job.WordsFirst),
                                        job.Shape.Filler });
            session.Shown.clear();
            while (session.History.size() > config.historyTurns)
                session.History.pop_front();
        }
    }

    // What the server counted for the first call, of which a failed try has no count: the next filler goes by it.
    for (CallTiming const& call : job.Timings)
        if (job.Shape.StartBytes && !job.Shape.Tokens)
            job.Shape.Tokens = call.PromptTokens;

    if (job.Shape.Tokens)
        session.Latest = job.Shape;

    if (job.Shape.Tokens && !job.Shape.Talk)
        session.Counted = std::move(job.Shape);

    bool const replay = job.Replay;
    session.Active.reset();
    session.Outbox.clear();
    session.Reply.clear();
    session.Shown.clear();

    // A replay's session exists only for that one question.
    return !replay;
}

// What is wrong with a sample answer as it goes out, one line per fault: it holds a link of every kind, each for the
// thing of the game with the longest name (which makes the longest token), and ends on a waypoint with no link in
// front of it, as the last step of a way does.
std::vector<std::string> WireProblems()
{
    std::map<std::string, std::pair<std::size_t, uint32>> longest;
    auto const see = [&](char const* kind, uint32 id, std::string_view name)
    {
        auto& [bytes, which] = longest[kind];
        if (name.size() > bytes)
        {
            bytes = name.size();
            which = id;
        }
    };

    for (auto const& [entry, item] : *sObjectMgr->GetItemTemplateStore())
        see("item", entry, item.Name1);

    for (auto const& [entry, creature] : *sObjectMgr->GetCreatureTemplates())
        see("npc", entry, creature.Name);

    for (auto const& [entry, object] : *sObjectMgr->GetGameObjectTemplates())
        see("object", entry, object.name);

    for (auto const& [questId, quest] : sObjectMgr->GetQuestTemplates())
        see("quest", questId, quest->GetTitle());

    for (uint32 id = 0; id < sSpellMgr->GetSpellInfoStoreSize(); ++id)
        if (SpellInfo const* spell = sSpellMgr->GetSpellInfo(id); spell && spell->SpellName[LOCALE_enUS])
            see("spell", id, spell->SpellName[LOCALE_enUS]);

    // Not every entry of this list is a place a link can name.
    for (LFGDungeonEntry const* dungeon : sLFGDungeonStore)
        if (std::string_view const name = dungeon->Name[LOCALE_enUS] ? dungeon->Name[LOCALE_enUS] : "";
            name.size() > longest["dungeon"].first
            && !ResolveLink(Acore::StringFormat("dungeon:{}", dungeon->ID)).empty())
            see("dungeon", dungeon->ID, name);

    for (AreaTableEntry const* area : sAreaTableStore)
        if (area->area_name[LOCALE_enUS])
            see("loc", area->ID, area->area_name[LOCALE_enUS]);

    uint32 const zoneId = longest["loc"].second;
    longest.erase("loc");
    std::string sample = "It costs [[money:1250]], [[dim:in all]], with [[skill:Cooking]][[tip:(skill 300)]].\n";
    std::size_t links = 6;
    for (auto const& [kind, thing] : longest)
        if (thing.second)
        {
            sample += Acore::StringFormat("- [[{}:{}]] [[loc:{}:51.0:29.3:>193 yd SW;Here]]is one, at [[loc:{}:51.0:"
                "29.3]].\n", kind, thing.second, zoneId, zoneId);
            links += 3;
        }

    // (A label as long as they get, MaxPlaceLabelBytes, with the length of a walk behind it.)
    sample += Acore::StringFormat("- go on foot to [[loc:{}:51.0:29.3:{}>12706 yd SE]].\n", zoneId,
        std::string(38, 'x'));
    sample += Acore::StringFormat("- then on foot to[[loc:{}:51.0:29.3:>2706 yd S;There]]", zoneId);
    std::size_t offset = 0;
    std::size_t made = 0;
    std::vector<std::string> problems;
    for (std::string const& piece : DeltaPieces(sample, offset, sample.size(), true,
             [](std::string_view marker) { return ResolveLink(marker, true, nullptr, true, true, true); }))
    {
        for (std::size_t at = piece.find("\\L"); at != std::string::npos; at = piece.find("\\L", at + 1))
            ++made;

        if (std::string const problem = DeltaProblem(piece); !problem.empty())
            problems.push_back(Acore::StringFormat("a message of a sample answer {}: {}", problem, piece));
    }

    if (made != links)
        problems.push_back(Acore::StringFormat("a sample answer went out with {} of its {} links", made, links));

    return problems;
}
}

void Start()
{
    // The spell texts first: what the lookups build once may quote them.
    LoadSpellTexts();
    PreloadToolData();

    // The answer checks are plain string functions; run their tests on every start so a regression
    // shows in the log at once.
    std::size_t passed = 0;
    std::vector<std::string> failures = RunSelfTests(passed);
    for (std::string& problem : ToolSchemaProblems(nlohmann::json::parse(ToolDefinitionsJson(), nullptr, false)))
        failures.push_back(std::move(problem));
    for (std::string& problem : ShortDefinitionProblems())
        failures.push_back(std::move(problem));
    for (std::string& problem : WireProblems())
        failures.push_back(std::move(problem));
    for (std::string const& failure : failures)
        LOG_ERROR("module.aicompanion", "mod-ai-companion: self-test FAILED: {}", failure);

    LOG_INFO("module.aicompanion", "mod-ai-companion: self-test: {} checks passed, {} failed", passed,
        failures.size());
    Config const config = GetConfig();
    {
        std::lock_guard<std::mutex> guard(QueueMutex);
        if (Running)
            return;

        Running = true;
    }

    for (uint32 i = 0; i < config.workers; ++i)
        Workers.emplace_back(WorkerLoop);

    IdlePrimer = std::thread(PrimerLoop);
    LOG_INFO("server.loading", "mod-ai-companion: {} worker thread(s) started", config.workers);
}

void Stop()
{
    {
        std::lock_guard<std::mutex> guard(SessionMutex);
        for (auto& [guid, session] : Sessions)
            Abort(session);

        Sessions.clear();
    }

    {
        std::lock_guard<std::mutex> guard(QueueMutex);
        Running = false;
        Queue.clear();
    }

    QueueSignal.notify_all();
    PrimerSignal.notify_all();

    // Nobody waits for the answer of a primer: it is cut off. Again until it is over, as a request that is only
    // just being opened has no connection to close yet.
    {
        std::unique_lock<std::mutex> lock(QueueMutex);
        while (PrimerSink)
        {
            PrimerSink->Cancel.store(true);
            {
                std::lock_guard<std::mutex> guard(PrimerSink->Mutex);
                if (PrimerSink->Interrupt)
                    PrimerSink->Interrupt();
            }

            PrimerSignal.wait_for(lock, std::chrono::milliseconds(50));
        }
    }

    for (std::thread& worker : Workers)
        worker.join();

    Workers.clear();
    if (IdlePrimer.joinable())
        IdlePrimer.join();
}

namespace
{
bool MayTravel(Player* player, Config const& config)
{
    return config.enabled && config.travelEnabled
        && static_cast<uint32>(player->GetSession()->GetSecurity()) >= config.travelMinSecurity;
}

void SendNote(Player* player, std::string const& text)
{
    std::size_t offset = 0;
    Send(player, "NOTE~" + TakeEscapedPiece(text, offset, MaxReasonBytes, true));
}

// Answers a click on a link (WAY~npc|object|quest|dungeon~<id>) with where it leads on a zone map,
// for the addon to hand to a waypoint arrow: WP~<zone id>~<x>~<y>~<zone name>~<label>. The place is
// worked out now, from where the player stands (the nearest spawn; for a quest whoever is to be
// seen next), with the same finder that travel uses.
void HandleWaypoint(Player* player, std::string_view rest)
{
    std::string const kind(NextField(rest));
    uint32 id = 0;
    if (!ParseNumber(rest, id) || !id)
        return;

    TravelTarget const target = FindTravelTarget(player, kind, id);
    if (!target.Found)
    {
        SendNote(player, "No place is known for that link.");
        return;
    }

    uint32 zoneId = 0;
    uint32 areaId = 0;
    sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, target.Map, target.X, target.Y, target.Z);
    AreaTableEntry const* zone = sAreaTableStore.LookupEntry(zoneId);
    float x = target.X;
    float y = target.Y;
    if (zone)
        MapToZone(x, y, zoneId);

    if (!zone || !zone->area_name[LOCALE_enUS] || x == target.X || x < 0.0f || x > 100.0f || y < 0.0f || y > 100.0f)
    {
        SendNote(player, target.Label + " has no place on a zone map, so no waypoint can be set.");
        return;
    }

    std::string label = target.Label;
    std::replace(label.begin(), label.end(), '~', ' ');
    Send(player, Acore::StringFormat("WP~{}~{:.1f}~{:.1f}~{}~{}", zoneId, x, y, zone->area_name[LOCALE_enUS], label));
}

// Takes the player, and the playerbots in their group, to what a clicked link points at.
void HandleTravel(Player* player, Config const& config, std::string_view rest)
{
    if (!MayTravel(player, config))
    {
        SendNote(player, "Travel is not available to you on this server.");
        return;
    }

    std::string_view const kind = NextField(rest);
    uint32 id = 0;
    std::string zone;
    float xPercent = 0.0f;
    float yPercent = 0.0f;
    if (kind == "zonexy")
    {
        // GO~zonexy~<area id or zone name>~<x>~<y>, for guide addons that only know map coordinates.
        zone = std::string(NextField(rest));
        std::string const xText(NextField(rest));
        std::string const yText(rest);
        if (zone.empty() || xText.empty() || yText.empty())
            return;

        xPercent = std::strtof(xText.c_str(), nullptr);
        yPercent = std::strtof(yText.c_str(), nullptr);
    }
    else if (!ParseNumber(rest, id) || !id)
        return;

    if (!player->IsAlive() || player->IsInCombat() || player->IsInFlight() || player->InBattleground()
        || player->IsBeingTeleported())
    {
        // Logged like a travel: "nothing happened" is otherwise indistinguishable from a lost request.
        LOG_INFO("module.aicompanion", "mod-ai-companion: {} travel refused ({} {}): dead {}, in combat {}, "
            "on taxi {}, in battleground {}, teleporting {}", player->GetName(), kind,
            zone.empty() ? std::to_string(id) : zone,
            !player->IsAlive(), player->IsInCombat(), player->IsInFlight(), player->InBattleground(),
            player->IsBeingTeleported());
        SendNote(player, "You cannot travel while dead, in combat, on a taxi or in a battleground.");
        return;
    }

    TravelTarget const target = zone.empty() ? FindTravelTarget(player, kind, id)
                                             : FindZoneTravelTarget(zone, xPercent, yPercent);
    if (!target.Found)
    {
        LOG_INFO("module.aicompanion", "mod-ai-companion: {} travel refused ({} {} {} {}): no place found",
            player->GetName(), kind, zone.empty() ? std::to_string(id) : zone, xPercent, yPercent);
        SendNote(player, "No place is known for that link.");
        return;
    }

    // Collected before anyone moves: teleporting does not change the group, but keeps this simple to read.
    std::vector<Player*> bots;
    if (Group* group = player->GetGroup())
        for (GroupReference* reference = group->GetFirstMember(); reference; reference = reference->next())
        {
            Player* member = reference->GetSource();
            if (member && member != player && IsPlayerbot(member) && member->IsAlive()
                && !member->IsBeingTeleported())
                bots.push_back(member);
        }

    // Always logged: a landing in the wrong place can only be explained afterwards from this.
    LOG_INFO("module.aicompanion", "mod-ai-companion: {} travels ({} {}) to {}: map {} x {:.1f} y {:.1f} z {:.1f}{}{}",
        player->GetName(), kind, zone.empty() ? std::to_string(id) : zone, target.Label, target.Map, target.X,
        target.Y, target.Z, target.Debug.empty() ? "" : "; ", target.Debug);

    if (!player->TeleportTo(target.Map, target.X, target.Y, target.Z, target.Orientation))
    {
        SendNote(player, "The teleport to " + target.Label + " was refused.");
        return;
    }

    for (Player* bot : bots)
        bot->TeleportTo(target.Map, target.X, target.Y, target.Z, target.Orientation);

    SendNote(player, bots.empty() ? "Travelling to " + target.Label + "."
        : Acore::StringFormat("Travelling to {} with {} party bot(s).", target.Label, bots.size()));
}
}

void HandleMessage(Player* player, std::string_view payload)
{
    Config const config = GetConfig();
    std::string_view rest = payload;
    std::string_view const verb = NextField(rest);

    if (verb == "HELLO")
    {
        // "history" tells the addon that this login's conversation is still remembered, as after
        // a /reload; without it the addon marks its saved transcript as an earlier session.
        bool remembers = false;
        {
            // The addon says which protocol it speaks; an older one gets rows as plain words.
            uint32 protocol = 1;
            ParseNumber(NextField(rest), protocol);
            std::lock_guard<std::mutex> guard(SessionMutex);
            Session& session = Sessions[player->GetGUID()];
            session.Styled = protocol >= 2;
            session.PlaceLabels = protocol >= 3;
            session.LinkLevels = protocol >= 4;
            session.LinkStanding = protocol >= 5;
            session.LinkWalks = protocol >= 6;
            session.LinkSkills = protocol >= 8;
            session.LinkRecipes = protocol >= 9;
            session.LinkTakes = protocol >= 10;
            // From protocol 7 on the form of answer the player chose; empty, or a word that is none, is the setting.
            std::string_view const answer = NextField(rest);
            Config scratch;
            session.Answer = SetAnswer(scratch, answer) ? std::string(answer) : std::string();
            remembers = !session.History.empty();
        }

        Send(player, !config.enabled ? std::string("OFF~disabled")
            : "READY~" + std::to_string(ProtocolVersion) + (MayTravel(player, config) ? "~travel" : "")
                  + "~way" + (remembers ? "~history" : "") + "~answer:" + AnswerName(config));
        return;
    }

    if (verb == "GO")
    {
        HandleTravel(player, config, rest);
        return;
    }

    if (verb == "WAY")
    {
        HandleWaypoint(player, rest);
        return;
    }

    std::lock_guard<std::mutex> guard(SessionMutex);
    if (verb == "REQ")
    {
        HandleRequest(player, Sessions[player->GetGUID()], config, rest);
        return;
    }

    auto const found = Sessions.find(player->GetGUID());
    if (found == Sessions.end())
        return;

    Session& session = found->second;
    if (verb == "RESET")
    {
        Abort(session);
        ClearPartial(session);
        session.History.clear();
        session.Links.clear();
    }
    else if (verb == "CANCEL" && session.Active && session.Active->Id == rest)
    {
        std::string const id = session.Active->Id;
        Abort(session);
        Send(player, "END~" + id);
    }
}

std::string AskFromConsole(Player* player, std::string const& style, std::string const& question)
{
    Config const config = GetConfig();
    if (!config.enabled)
        return "The companion is switched off (AICompanion.Enable).";

    std::lock_guard<std::mutex> guard(SessionMutex);
    Session& session = Sessions[player->GetGUID()];
    if (session.Active)
        return "Still answering the previous question for that character.";

    // An id the addon never issued, so a client that is logged in ignores the stream.
    static uint32 counter = 0;
    ClearPartial(session);
    session.PartialText = question;
    Submit(player, session, config, "e" + std::to_string(++counter % 100000),
        style == "default" ? DefaultStyle(config) : style, true);
    return session.Active ? "Queued." : "The request queue is full.";
}

void LoadLibrary(Config const& config, Job& job);

std::string ReplayFromConsole(std::string const& style, uint32 line, std::string path)
{
    Config const config = GetConfig();
    if (!config.enabled)
        return "The companion is switched off (AICompanion.Enable).";

    // By default the recordings to replay sit next to the evaluation file.
    if (path.empty())
    {
        std::size_t const slash = config.evalFile.rfind('/');
        if (slash == std::string::npos)
            return "Give the path of a recording, or set AICompanion.EvalFile so the default folder is known.";

        path = config.evalFile.substr(0, slash + 1) + "aicompanion-replay.jsonl";
    }

    std::ifstream file(path);
    if (!file)
        return "Cannot read " + path + ".";

    std::string text;
    for (uint32 i = 0; i < line && std::getline(file, text); ++i)
    {
        if (i + 1 < line)
            text.clear();
    }

    nlohmann::json const record = nlohmann::json::parse(text, nullptr, false);
    if (!line || !record.is_object())
        return Acore::StringFormat("Line {} of {} is not a recorded question.", line, path);

    if (!record.contains("snapshot") || !record["snapshot"].is_string() || !record.contains("question"))
        return "That recording has no character state: it was made before replay existed. Record the question "
               "again with .aicompanion ask.";

    auto job = std::make_shared<Job>();
    static uint32 counter = 0;
    job->Id = "r" + std::to_string(++counter % 100000);
    job->UserText = record.value("question", std::string());
    SetStyle(config, *job, style == "default" ? DefaultStyle(config) : style);
    job->Eval = true;
    job->Replay = true;
    job->Started = Clock::now();
    job->Character = record.value("character", std::string("replay"));
    job->Snapshot = record["snapshot"].get<std::string>();
    // A recording made before the level was kept says it only in the character state.
    if (auto const level = record.find("level"); level != record.end() && level->is_number_unsigned())
        job->Level = level->get<uint32>();
    else if (std::size_t const at = job->Snapshot.find("\nLevel: "); at != std::string::npos)
        job->Level = static_cast<uint32>(std::atoi(job->Snapshot.c_str() + at + 8));

    if (auto const lookups = record.find("lookups"); lookups != record.end() && lookups->is_array())
        job->Recorded = *lookups;

    // The handles in the recorded results refer to the rows of the recording.
    if (auto const rows = record.find("rows"); rows != record.end() && rows->is_array())
    {
        std::vector<std::string> lines;
        for (auto const& row : *rows)
            lines.push_back(row.is_string() ? row.get<std::string>() : std::string());

        job->Rows.Load(std::move(lines));
    }

    // What the recorded question did not look up may still be in the library.
    LoadLibrary(config, *job);

    // None of these rows has been shown to the model yet: a handle works once its lookup is asked.
    job->Rows.HoldAll();

    std::lock_guard<std::mutex> guard(SessionMutex);

    // A session of its own under an id no character has, dropped when the answer is recorded.
    Session& session = Sessions[ObjectGuid::Create<HighGuid::Player>(0x7FF00000u + counter % 100000)];
    if (session.Active)
        return "Still busy with an earlier replay under the same number; try again in a moment.";

    CollectLinkNames(job->Snapshot, session.Links);
    CollectDungeonNames(session.Links);
    job->Messages = BuildMessages(config, session, job->Snapshot, job->UserText, job->Style.Rules);
    PrepareModelAnswer(config, *job);

    {
        std::lock_guard<std::mutex> queueGuard(QueueMutex);
        if (!Running || Queue.size() >= config.maxQueue)
            return "The request queue is full.";

        Queue.push_back(job);
    }

    QueueSignal.notify_one();
    session.Active = std::move(job);
    return "Queued.";
}

// The library of recorded lookups sits next to the evaluation file.
std::string LibraryPath(Config const& config)
{
    std::size_t const slash = config.evalFile.rfind('/');
    return slash == std::string::npos ? std::string()
                                      : config.evalFile.substr(0, slash + 1) + "aicompanion-library.jsonl";
}

std::string RecordFromConsole(Player* player, std::string const& name, std::string const& argumentsJson)
{
    Config const config = GetConfig();
    std::string const path = LibraryPath(config);
    if (path.empty())
        return "Set AICompanion.EvalFile; the library is kept next to it.";

    // With rows, as an answer style that uses handles would get them.
    RowBook rows;
    bool usable = true;
    std::string const arguments = argumentsJson.empty() ? std::string("{}") : argumentsJson;
    std::string result = ExecuteTool(player, name, arguments, &usable, &rows);
    result = rows.EndLookup(std::move(result), usable);
    nlohmann::json const record = {
        { "library", true }, { "character", player->GetName() }, { "name", name }, { "arguments", arguments },
        { "usable", usable }, { "result", result }, { "rows", rows.All() }
    };

    std::ofstream file(path, std::ios::app);
    file << record.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
    if (!file)
        return "Cannot write " + path + ".";

    return Acore::StringFormat("Recorded {} {}: {} bytes, {} rows, {}.", name, arguments, result.size(),
        rows.Size(), usable ? "usable" : "not usable");
}

// Adds the library's lookups to a replayed question. Each was recorded with handles counted from
// one; here they continue after the rows the question already has.
void LoadLibrary(Config const& config, Job& job)
{
    std::ifstream file(LibraryPath(config));
    std::string line;
    while (file && std::getline(file, line))
    {
        nlohmann::json entry = nlohmann::json::parse(line, nullptr, false);
        if (!entry.is_object() || !entry.contains("name") || !entry.contains("result"))
            continue;

        std::vector<std::string> rows;
        if (auto const recorded = entry.find("rows"); recorded != entry.end() && recorded->is_array())
            for (auto const& row : *recorded)
                rows.push_back(row.is_string() ? row.get<std::string>() : std::string());

        // "... || handle R3" -> the same row under its new number.
        std::string const result = entry.value("result", std::string());
        std::string renumbered;
        for (std::size_t at = 0; at < result.size();)
        {
            std::size_t const tag = result.find(RowTag, at);
            if (tag == std::string::npos)
            {
                renumbered.append(result, at, std::string::npos);
                break;
            }

            std::size_t digits = tag + RowTag.size() + 1; // past the "R"
            std::size_t number = 0;
            while (digits < result.size() && std::isdigit(static_cast<unsigned char>(result[digits])))
                number = number * 10 + static_cast<std::size_t>(result[digits++] - '0');

            renumbered.append(result, at, tag - at);
            std::string const row = number >= 1 && number <= rows.size() ? rows[number - 1] : std::string();
            renumbered += job.Rows.Add(row);
            if (row.empty())
                job.Rows.Hide(job.Rows.Size());

            at = digits;
        }

        entry["result"] = renumbered;
        entry["library"] = true;
        entry.erase("rows");
        job.Recorded.push_back(std::move(entry));
    }
}

std::string ToolFromConsole(Player* player, std::string const& name, std::string const& argumentsJson)
{
    return ExecuteTool(player, name, argumentsJson.empty() ? std::string("{}") : argumentsJson);
}

void ResetFromConsole(Player* player)
{
    std::lock_guard<std::mutex> guard(SessionMutex);
    auto const found = Sessions.find(player->GetGUID());
    if (found == Sessions.end())
        return;

    Abort(found->second);
    ClearPartial(found->second);
    found->second.History.clear();
    found->second.Links.clear();
}

void OnLogout(Player* player)
{
    std::lock_guard<std::mutex> guard(SessionMutex);
    auto const found = Sessions.find(player->GetGUID());
    if (found == Sessions.end())
        return;

    Config const config = GetConfig();
    KeepRowRecord(config, found->second);
    WriteAbortRecord(config, found->second);
    Abort(found->second);
    Sessions.erase(found);
}

namespace
{
// Runs the lookups that questions wait for, in the first update after they are asked: a model call cannot begin
// before they are done, so they do not wait for the flush that sends the text. Several slow ones are spread over as
// many updates (LookupTimePerUpdate). The caller holds SessionMutex. World thread only.
void ServeLookups(Config const& config)
{
    Clock::time_point const until = Clock::now() + LookupTimePerUpdate;
    for (auto& [guid, session] : Sessions)
    {
        if (!session.Active)
            continue;

        // The question of a player who is gone is Flush's to drop.
        Player* const player = ObjectAccessor::FindConnectedPlayer(guid);
        if (player || session.Active->Replay)
            ServeTools(player, session, *session.Active, config, until);
    }
}
}

void Update(uint32 diff)
{
    Config const config = GetConfig();
    std::lock_guard<std::mutex> guard(SessionMutex);
    ServeLookups(config);

    Elapsed += diff;
    if (Elapsed < config.flushIntervalMs)
        return;

    Elapsed = 0;

    for (auto it = Sessions.begin(); it != Sessions.end();)
    {
        if (Flush(it->first, it->second, config))
            ++it;
        else
            it = Sessions.erase(it);
    }
}
}
