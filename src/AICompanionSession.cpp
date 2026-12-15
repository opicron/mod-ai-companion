/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "AICompanionSession.h"

#include "AICompanionConfig.h"
#include "AICompanionLlm.h"
#include "AICompanionProtocol.h"
#include "AICompanionSnapshot.h"
#include "AICompanionTools.h"
#include "Chat.h"
#include "Group.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "ObjectGuid.h"
#include "Player.h"
#include "SharedDefines.h"
#include "StringFormat.h"
#include "WorldPacket.h"
#include "WorldSession.h"

#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <exception>
#include <fstream>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <unordered_map>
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
constexpr std::size_t MaxToolResultBytes = 64000;

struct Job
{
    std::string    Id;
    std::string    UserText;
    nlohmann::json Messages; // owned by the worker once queued
    StreamSink     Sink;

    // Tool calls waiting for the world thread, which fills in their results
    // and clears ToolsPending. Guarded by Sink.Mutex.
    std::vector<ToolCall>   ToolCalls;
    bool                    ToolsPending = false;
    std::condition_variable ToolSignal;

    // Fixed when the job is created; the worker only reads it.
    AnswerStyle Style;

    // For questions asked from the console: what is written to the evaluation file. Lookups and
    // Rounds are filled in on the world thread only.
    bool              Eval = false;
    Clock::time_point Started{};
    nlohmann::json    Lookups = nlohmann::json::array();
    uint32            Rounds = 0;
};

struct ChatTurn
{
    std::string Question;
    std::string Answer;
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
    std::string          Reply;  // whole answer so far, for the history

    // Names the model has been shown in this conversation, for Linkify.
    LinkNames Links;

    Clock::time_point LastRequest{};
};

// Guards Sessions. Lock order: SessionMutex, then QueueMutex, then a job's Sink.Mutex.
std::mutex SessionMutex;
std::unordered_map<ObjectGuid, Session> Sessions;

std::mutex QueueMutex;
std::condition_variable QueueSignal;
std::deque<std::shared_ptr<Job>> Queue;
bool Running = false;
std::vector<std::thread> Workers;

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

nlohmann::json BuildMessages(Config const& config, Session const& session, std::string const& snapshot,
    std::string const& question, std::string const& styleRules)
{
    nlohmann::json messages = nlohmann::json::array();
    messages.push_back({ { "role", "system" },
                         { "content", config.systemPrompt + "\n\n" + ToolInstructions() + GuideIndex()
                                          + (styleRules.empty() ? std::string()
                                                 : "\n\nHow to write your answer:\n" + styleRules) } });
    for (ChatTurn const& turn : session.History)
    {
        messages.push_back({ { "role", "user" }, { "content", turn.Question } });
        messages.push_back({ { "role", "assistant" }, { "content", turn.Answer } });
    }

    // The character state travels with the question, after the earlier exchanges. Only this one
    // copy is ever sent: the history keeps the bare questions, so the request does not grow with
    // it. In the system prompt it lost against the model's own earlier answers: asked "what about
    // now?" after a bot joined, it repeated the old group instead of reading the new state.
    messages.push_back({ { "role", "user" },
                         { "content", "Character state right now (fresh with this message; it replaces whatever "
                                      "earlier messages said about the character, group, gear, quests or "
                                      "location):\n" + snapshot + "\nQuestion: " + question } });
    return messages;
}

void Submit(Player* player, Session& session, Config const& config, std::string const& id,
    std::string const& styleName, bool eval)
{
    auto job = std::make_shared<Job>();
    job->Id = id;
    job->UserText = std::move(session.PartialText);
    job->Style = LoadStyle(config.stylesDir, styleName);
    job->Eval = eval;
    job->Started = Clock::now();
    ClearPartial(session);
    std::string const snapshot = BuildSnapshot(player);
    CollectLinkNames(snapshot, session.Links);

    CollectDungeonNames(session.Links);

    // Group members too: their link shows level, class, spec and gear on hover.
    for (GroupMember const& member : GroupMembers(player))
        session.Links.emplace(member.Name, "member:" + member.Name);
    job->Messages = BuildMessages(config, session, snapshot, job->UserText, job->Style.Rules);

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

    Submit(player, session, config, std::string(id), config.style, false);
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

        // Cancel has no signal of its own, so wake up regularly to notice it.
        job.ToolSignal.wait_for(lock, std::chrono::milliseconds(100));
    }

    calls = std::move(job.ToolCalls);
    job.ToolCalls.clear();
    return true;
}

// The whole conversation with the model for one request: generate, answer any
// tool calls, generate again, until the model produces a plain answer.
void RunJob(Job& job)
{
    Config const config = GetConfig();
    nlohmann::json const tools = nlohmann::json::parse(ToolDefinitionsJson(), nullptr, false);
    bool sawContent = false;

    for (uint32 round = 0; round < MaxRounds; ++round)
    {
        nlohmann::json body = {
            { "model", config.model },
            { "messages", job.Messages },
            { "stream", true },
            { "max_tokens", config.maxTokens },
            { "temperature", config.temperature }
        };

        // The last round gets no tools, so the model has to answer with what it has.
        if (round + 1 < MaxRounds && tools.is_array())
            body["tools"] = tools;
        else if (round)
            // Without this the model announces one more search and the reply ends there.
            body["messages"].push_back({ { "role", "user" },
                { "content", "(system note: no more lookups are available for this question. Give your final "
                             "answer now from the results above, and say plainly what you could not find.)" } });

        // Player text is not guaranteed to be valid UTF-8; replace rather than throw.
        StreamResult result = StreamChat(config,
            body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), job.Sink);
        if (job.Sink.Cancel.load())
            break;

        if (!result.Error.empty())
        {
            Finish(job, std::move(result.Error));
            return;
        }

        sawContent = sawContent || !result.Content.empty();
        if (result.ToolCalls.empty())
            break;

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
            job.Messages.push_back({ { "role", "tool" }, { "tool_call_id", call.Id }, { "content", call.Result } });

        // Results are full of stats, and the model copies them into its answer unless told right here.
        if (!job.Style.Reminder.empty())
            job.Messages.back()["content"] = job.Messages.back()["content"].get<std::string>() + "\n\n"
                + job.Style.Reminder;

        // Text written before a lookup and the text after it would otherwise run together.
        if (!result.Content.empty() && result.Content.back() != '\n')
        {
            std::lock_guard<std::mutex> guard(job.Sink.Mutex);
            job.Sink.Pending += "\n\n";
        }
    }

    Finish(job, sawContent || job.Sink.Cancel.load() ? std::string() : std::string("The model returned no answer."));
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
        }

        if (job->Sink.Cancel.load())
            continue;

        try
        {
            RunJob(*job);
        }
        catch (std::exception const& e)
        {
            Finish(*job, std::string("internal error: ") + e.what());
        }
    }
}

// Answers tool calls the worker is waiting on. They read the Player, hence here on the world thread.
void ServeTools(Player* player, Session& session, Job& job)
{
    std::vector<ToolCall> calls;
    {
        std::lock_guard<std::mutex> guard(job.Sink.Mutex);
        if (!job.ToolsPending)
            return;

        calls = std::move(job.ToolCalls);
    }

    LinkNames& links = session.Links;
    ++job.Rounds;
    SetDisplayRows(job.Style.Rows);
    for (ToolCall& call : calls)
    {
        std::size_t offset = 0;
        Send(player, "T~" + job.Id + "~"
            + TakeEscapedPiece(call.Name + " " + call.Arguments, offset, MaxReasonBytes, true));
        call.Result = ExecuteTool(player, call.Name, call.Arguments);
        CollectLinkNames(call.Result, links);
        if (call.Result.size() > MaxToolResultBytes)
            call.Result.resize(MaxToolResultBytes);

        if (job.Eval)
            job.Lookups.push_back({ { "name", call.Name }, { "arguments", call.Arguments },
                                    { "result", call.Result } });
    }

    SetDisplayRows(false);

    {
        std::lock_guard<std::mutex> guard(job.Sink.Mutex);
        job.ToolCalls = std::move(calls);
        job.ToolsPending = false;
    }

    job.ToolSignal.notify_one();
}

// Sends as much of `outbox` as fits in a few addon messages, turning [[kind:id]]
// markers into link tokens. Returns how many bytes of `outbox` were consumed.
// Text that may still become a marker or a complete UTF-8 sequence is held back
// unless `final`.
std::size_t SendText(Player* player, std::string const& id, std::string const& outbox, bool final)
{
    std::string_view const text = outbox;
    std::size_t offset = 0;
    std::string piece;
    uint32 sent = 0;
    auto const flushPiece = [&]
    {
        if (piece.empty())
            return;

        Send(player, "D~" + id + "~" + piece);
        piece.clear();
        ++sent;
    };

    while (sent < MaxPiecesPerFlush && offset < text.size())
    {
        std::size_t const marker = text.find("[[", offset);
        std::size_t textEnd = marker;
        if (marker == std::string_view::npos)
            // A lone '[' at the very end may be the first half of a marker.
            textEnd = !final && text.back() == '[' ? text.size() - 1 : text.size();

        if (offset < textEnd)
        {
            bool const segmentFinal = final || textEnd < text.size();
            piece += TakeEscapedPiece(text.substr(0, textEnd), offset, DeltaBudget - piece.size(), segmentFinal);
            if (offset < textEnd)
            {
                // Either the message is full, or the tail is an unfinished UTF-8 sequence.
                if (piece.empty())
                    break;

                flushPiece();
                continue;
            }
        }

        if (marker == std::string_view::npos)
            break;

        std::size_t const close = text.find("]]", marker + 2);
        if (close == std::string_view::npos && !final && text.size() - marker <= MaxMarkerLength)
            break;

        std::string const link = close != std::string_view::npos && close - marker <= MaxMarkerLength
            ? ResolveLink(text.substr(marker + 2, close - marker - 2)) : std::string();
        if (link.empty())
        {
            // Not a marker we understand: let the brackets through as ordinary text.
            if (piece.size() + 2 > DeltaBudget)
                flushPiece();

            piece += "[[";
            offset = marker + 2;
            continue;
        }

        if (piece.size() + link.size() > DeltaBudget)
            flushPiece();

        piece += link;
        offset = close + 2;
    }

    flushPiece();
    return offset;
}

// One line of JSON per console question, for comparing answer styles afterwards.
void WriteEvalRecord(Config const& config, Player* player, Job const& job, Session const& session,
    std::string const& error)
{
    if (config.evalFile.empty())
        return;

    // What the player would see: the reply with every known name turned into a link marker.
    std::size_t consumed = 0;
    nlohmann::json const record = {
        { "character", player->GetName() },
        { "style", job.Style.Name },
        { "question", job.UserText },
        { "lookups", job.Lookups },
        { "rounds", job.Rounds },
        { "reply_raw", session.Reply },
        { "reply_shown", Linkify(session.Reply, session.Links, true, consumed) },
        { "seconds", std::chrono::duration<double>(Clock::now() - job.Started).count() },
        { "error", error }
    };

    std::ofstream file(config.evalFile, std::ios::app);
    file << record.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
    if (!file)
        LOG_ERROR("module.aicompanion", "mod-ai-companion: cannot write AICompanion.EvalFile \"{}\"",
            config.evalFile);
}

// Sends what the worker produced since the last flush. Returns false when the session should be dropped.
bool Flush(ObjectGuid guid, Session& session, Config const& config)
{
    if (!session.Active)
        return true;

    Player* player = ObjectAccessor::FindConnectedPlayer(guid);
    if (!player)
    {
        Abort(session);
        return false;
    }

    Job& job = *session.Active;
    ServeTools(player, session, job);

    bool done = false;
    std::string error;
    {
        std::lock_guard<std::mutex> guard(job.Sink.Mutex);
        session.Raw += job.Sink.Pending;
        session.Reply += job.Sink.Pending;
        job.Sink.Pending.clear();
        done = job.Sink.Done;
        error = job.Sink.Error;
    }

    std::size_t linked = 0;
    session.Outbox += Linkify(session.Raw, session.Links, done, linked);
    session.Raw.erase(0, linked);
    session.Outbox.erase(0, SendText(player, job.Id, session.Outbox, done));
    if (!done || !session.Outbox.empty())
        return true;

    if (job.Eval)
        WriteEvalRecord(config, player, job, session, error);

    if (!error.empty())
    {
        LOG_WARN("module.aicompanion", "mod-ai-companion: request for {} failed: {}", player->GetName(), error);
        SendError(player, job.Id, error);
    }
    else
    {
        Send(player, "END~" + job.Id);
        if (config.debug)
            LOG_INFO("module.aicompanion", "mod-ai-companion: answered {}: {}", player->GetName(), session.Reply);

        if (config.historyTurns)
        {
            session.History.push_back({ std::move(job.UserText), std::move(session.Reply) });
            while (session.History.size() > config.historyTurns)
                session.History.pop_front();
        }
    }

    session.Active.reset();
    session.Outbox.clear();
    session.Reply.clear();
    return true;
}
}

void Start()
{
    PreloadToolData();
    Config const config = GetConfig();
    {
        std::lock_guard<std::mutex> guard(QueueMutex);
        if (Running)
            return;

        Running = true;
    }

    for (uint32 i = 0; i < config.workers; ++i)
        Workers.emplace_back(WorkerLoop);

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
    for (std::thread& worker : Workers)
        worker.join();

    Workers.clear();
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
        SendNote(player, "You cannot travel while dead, in combat, on a taxi or in a battleground.");
        return;
    }

    TravelTarget const target = zone.empty() ? FindTravelTarget(player, kind, id)
                                             : FindZoneTravelTarget(zone, xPercent, yPercent);
    if (!target.Found)
    {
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
            std::lock_guard<std::mutex> guard(SessionMutex);
            auto const found = Sessions.find(player->GetGUID());
            remembers = found != Sessions.end() && !found->second.History.empty();
        }

        Send(player, !config.enabled ? std::string("OFF~disabled")
            : "READY~" + std::to_string(ProtocolVersion) + (MayTravel(player, config) ? "~travel" : "")
                  + (remembers ? "~history" : ""));
        return;
    }

    if (verb == "GO")
    {
        HandleTravel(player, config, rest);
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
    Submit(player, session, config, "e" + std::to_string(++counter % 100000), style == "default" ? config.style : style,
        true);
    return session.Active ? "Queued." : "The request queue is full.";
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

    Abort(found->second);
    Sessions.erase(found);
}

void Update(uint32 diff)
{
    Config const config = GetConfig();
    Elapsed += diff;
    if (Elapsed < config.flushIntervalMs)
        return;

    Elapsed = 0;

    std::lock_guard<std::mutex> guard(SessionMutex);
    for (auto it = Sessions.begin(); it != Sessions.end();)
    {
        if (Flush(it->first, it->second, config))
            ++it;
        else
            it = Sessions.erase(it);
    }
}
}
