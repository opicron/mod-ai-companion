# mod-ai-companion

**Ask your game a question, in your own words, and get an answer that is true for your character on your server.**

You know the routine. You are halfway through a quest, something is unclear, and out comes the second monitor: a database site for the item, a wiki for the quest, a forum thread from 2009 for the dungeon, and half of it turns out to be about a different patch. By the time you have your answer you have forgotten what you were doing.

AI Companion puts that answer inside the game. Open a small panel, type *"which legs would be an upgrade for me?"* or *"where do I hand this quest in?"*, and a reply streams in a few seconds later, written for the character you are actually playing. It already knows your class, your talents, what you are wearing, what is in your quest log, who is in your party and where you are standing, so you never have to explain yourself first.

What makes it worth trusting is where the answers come from. Language models are famously shaky on game details: they invent quest givers and remember drop locations from the wrong expansion. So this one is not allowed to rely on its memory. Every fact it gives you is looked up, at that moment, in your own server's data: the real item, the real loot table, the real spawn point. If your server has custom rates, changed vendors or its own rules, the answer reflects *your* world and not somebody else's.

And it is entirely yours. The model runs on your own hardware, on your own network. There is no cloud service, no subscription and no account, and nothing your players type ever leaves the building.

It works for any AzerothCore server, and it is especially at home on one with [playerbots](https://github.com/mod-playerbots/mod-playerbots): it sees your bots as party members, can tell you whether the group is ready for a dungeon, and knows which of your quests they are missing.

> This repository contains both halves: the **server module** that does the work, and the small **client addon** that gives you the chat panel.

---

## What it looks like

**"Can my party do Zul'Farrak, and what is worth getting there for me?"** The answer comes from the dungeon's real boss levels and loot tables, and every item is judged against what the character is wearing.

![The companion answering a dungeon question with item, NPC and dungeon links](screenshots/dungeon-and-loot.jpg)

**"Where is the nearest repair vendor, and where do I hand in my quests?"** Distance, direction and a map location you can click, plus where each finished quest goes.

![The companion pointing to the nearest repair vendor and the quest turn-ins](screenshots/nearby-and-quests.jpg)

**"What quests can I pick up around here?"** Only quests this character is actually eligible for, with who gives them and where.

![A list of available quests with quest giver and location links](screenshots/available-quests.jpg)

**Make it yours.** Font, size, opacity and scale, in the normal Interface options.

![The addon's options panel](screenshots/options.jpg)

---

## What you get out of it

**You stop alt-tabbing.** Items, quests, NPCs, vendors, trainers, dungeons, professions: one place to ask, without leaving the game or breaking your concentration.

**Advice that fits your character.** Not "the best pre-raid chest for priests" but the best one *you* can wear at *your* level, compared against what you have on right now, with a plain verdict: upgrade, or not.

**Answers you can act on immediately.** Everything it mentions is a link. Hover an item for its tooltip, shift-click it into chat, see where an NPC stands with map coordinates. If you allow it, Alt-click takes you straight there, party and all.

**Answers that match your server.** Drop rates, vendor stock, quest chains, entry requirements, the level of the mobs inside an instance: all read from the world your players are logged into.

**It knows where you are.** *"Which vendor is close by?"* means close to you, with distance and direction. *"What quests can I pick up here?"* means quests your character is actually eligible for, nearest first.

**Your party counts too.** It sees each member's level, role and gear, so *"can we do Zul'Farrak?"* gets a real answer. With playerbots it can also tell you who has full bags, whose gear is about to break, and whose quest log has drifted from yours.

**You can teach it your server.** Write a plain text file about your house rules, your custom commands or your bot setup, drop it in a folder, and it will read that before answering questions on the subject. No retraining, no programming.

**It looks, but does not touch.** It will never sell, equip, abandon or buy anything for you. The only thing it can do besides answer is take you somewhere, and that is off unless you switch it on.

### The kind of thing you can ask

- *Which cloth legs would be an upgrade for me, and where do I get them?*
- *What is worth running Zul'Farrak for?*
- *Where do I hand in this quest?*
- *Is my party high enough for Scarlet Monastery?*
- *Where is the nearest repair vendor?*
- *What can this trainer teach me, and what will it cost?*
- *What can I craft right now that still gives skill points?*
- *Which of my quests are my bots missing?*

### How it stays accurate

The trick is simple: the model is given **lookup tools** instead of being asked to remember. When you ask where an item drops, the server hands it the actual loot table. When you ask whether something is an upgrade, it gets a score calculated for your class and spec. It is told, firmly, to use those instead of guessing, and the server turns every item, quest and NPC it names into a real link, so a made-up name simply does not become one.

```
 your game client                 your AzerothCore server                 your own LLM
 ┌──────────────────────┐         ┌──────────────────────────────┐       ┌──────────────┐
 │ you ask a question   │────────▶│ adds what it knows about you  │──────▶│ thinks, asks │
 │ the answer streams in│◀────────│ looks things up in live data  │◀──────│ for lookups, │
 │ with clickable links │         │ turns names into real links   │       │ answers      │
 └──────────────────────┘         └──────────────────────────────┘       └──────────────┘
```

> **A word on maturity.** This was built for, and is used every day on, one private server running the AzerothCore Playerbot branch. It has no automated tests and has not been tried on other setups yet, so expect the occasional rough edge. Bug reports are very welcome.

---

## Contents

- [Requirements](#requirements)
- [Installation](#installation)
- [Using it in game](#using-it-in-game)
- [What the model can look up](#what-the-model-can-look-up)
- [Click-to-travel](#click-to-travel)
- [Guides: teaching it about your server](#guides-teaching-it-about-your-server)
- [Configuration reference](#configuration-reference)
- [Working with mod-playerbots](#working-with-mod-playerbots)
- [Security and privacy](#security-and-privacy)
- [Limitations and known rough edges](#limitations-and-known-rough-edges)
- [Troubleshooting](#troubleshooting)
- [How it works inside](#how-it-works-inside)
- [Credits and license](#credits-and-license)

---

## Requirements

**Server**

- AzerothCore, WotLK 3.3.5a. Developed against the [Playerbot branch](https://github.com/mod-playerbots/azerothcore-wotlk); it uses the current `Trainer` API and the new-style script hook registration, so a reasonably recent core is needed.
- A C++20 compiler, as the core itself requires.
- Nothing else to install: `cpp-httplib` and `nlohmann/json` are bundled.

**Language model**

- An HTTP endpoint that speaks the OpenAI chat-completions format, with **streaming** and **tool (function) calling**. That second part matters: a model or server without tool calling will only ever answer from memory.
- Reachable from the worldserver over plain `http://`. TLS is not supported; put it on your LAN or behind a local proxy.
- A capable model helps. The tool results can be long (an item search may return a couple of hundred lines), so a context window of 32k tokens or more is advisable. Small models tend to ignore instructions such as "do not repeat item stats".

**Client**

- A 3.3.5a client (interface 30300). The addon uses no libraries.

**Optional**

- [mod-playerbots](https://github.com/mod-playerbots/mod-playerbots). If it is in your `modules` folder at build time, you get upgrade scoring and travel brings your party bots along. Without it the module still builds and works.

## Installation

### 1. The module

```bash
cd azerothcore-wotlk/modules
git clone https://github.com/opicron/mod-ai-companion.git
```

Re-run CMake and rebuild the worldserver as you would for any module. Keep the folder name `mod-ai-companion`: the core derives the module's loader from it.

### 2. The configuration

Copy `conf/mod_ai_companion.conf.dist` to `mod_ai_companion.conf` in your server's module configuration folder (the same place your other module `.conf` files live) and set at least:

```ini
AICompanion.Url   = http://127.0.0.1:8000/v1/chat/completions
AICompanion.Model = the-model-name-your-endpoint-lists
```

Everything else has a sensible default. See the [configuration reference](#configuration-reference).

### 3. The addon

Copy the folder `addon/AICompanion` into the client's `Interface/AddOns` and restart the game. The addon must be installed for each player who wants to use the companion; players without it are unaffected.

### 4. Check that it works

On startup the worldserver logs:

```
mod-ai-companion: enabled (url ..., model ...)
mod-ai-companion: 2 worker thread(s) started
```

In game, type `/ai hello`. If the panel says the server does not have the module loaded, see [Troubleshooting](#troubleshooting).

## Using it in game

| You type | What happens |
|---|---|
| `/ai` | Opens or closes the panel. There is also a key binding under *Key Bindings → AI Companion*. |
| `/ai <question>` | Asks a question. You can also type into the box at the bottom of the panel. |
| `/ai stop` | Interrupts the answer being written. The *Send* button turns into *Stop* while an answer is running. |
| `/ai reset` | Clears the panel and makes the server forget the conversation. Same as the *Clear* button. |
| `/ai options` | Opens the options: font and size, panel width and height, background opacity, scale, scroll speed, whether to keep the transcript between sessions. The panel can also be resized by dragging its bottom-right corner. |
| `/ai debug` | Shows each lookup the model makes, with its arguments, as grey lines. Useful to see *why* it answered what it did. |

**Links.** Hover for a tooltip. Item and quest links behave like normal chat links (shift-click to paste into chat, ctrl-click to preview). Shift on an item link shows the comparison with what you wear. With travel enabled, Alt-click goes there.

**Scrolling.** The view follows new text only while you are at the end. Scroll up to read and it stays where you put it; a small arrow button jumps back to the end.

**Conversation memory.** The server remembers the last few question-and-answer pairs per player (six by default), in memory only. It is forgotten on logout, on `/ai reset` and when the server restarts. The transcript the addon keeps is only what *you* see; it is not sent back to the model.

## What the model can look up

All of these read data; none changes anything.

| Tool | What it answers |
|---|---|
| `lookup_item` | One item by name or id: stats, type, level requirement, vendor price, how many you own. |
| `find_items` | Items of a kind: by category, slot, armor or weapon type, stat, quality, level range, name words, and "usable by this character". For your own gear the list is sorted by score for your class and spec and each line says whether it is an upgrade. |
| `compare_item` | Is this item an upgrade? Score against what you wear in that slot. |
| `item_sources` | Where an item comes from: vendors and prices, quest rewards, creatures that drop it with chance and zone, chests, containers, fishing, skinning, pickpocketing, and the profession spell that makes it. Says so when something is a world drop rather than listing hundreds of creatures. |
| `loot_table` | What a creature drops, or what every boss of a dungeon drops, with chances and the same upgrade verdict. |
| `list_inventory` | What is in your bags and bank. |
| `lookup_quest` | A quest: objectives, who or what gives it and takes it (objects included, with location), rewards, next quest in the chain, and your progress. |
| `find_quests` | Quests you can pick up right now, nearest first or for a named zone. Level, class, race, faction and prerequisites are checked by the server. |
| `lookup_npc` | An NPC: level, role, where it is. |
| `find_nearby` | NPCs closest to where you are standing, by service (vendor, repairs, trainer, flight master, innkeeper, bank, …) or by words in their name or title, with distance and direction. |
| `npc_offers` | What a specific vendor sells and what a specific trainer can teach you now and later, with costs. |
| `lookup_dungeon` | Dungeons and raids: group size, level range, the levels of the enemies actually spawned inside, entrance zone, bosses, and your server's entry requirements. |
| `profession_info` | Your professions; for one of them, every known recipe with skill-up colour, reagents and how many you can make from your bags, plus recipes within reach that you have not learned. |
| `party_status` | Read-only status of the other group members, bots included: free bag slots, durability, money, and how each quest log differs from yours. |
| `read_guide` | Opens one of your server's [guides](#guides-teaching-it-about-your-server). |

The model may make up to five rounds of lookups per question; on the sixth it is told to answer with what it has.

## Click-to-travel

Off by default. When enabled, Alt-clicking a link in the panel takes the player there:

- an **NPC** link goes to that NPC's nearest spawn,
- a **quest** link goes to whoever (or whatever object) gives the quest, or takes it back once you have it,
- a **dungeon** link goes to the instance entrance,
- a **map location** link goes to those coordinates.

Playerbots in the player's group are teleported along in the same step. Real players are never moved. Travel is refused while dead, in combat, on a taxi or in a battleground, and every travel is written to the server log.

Two settings control it:

```ini
AICompanion.Travel.Enable      = 1
AICompanion.Travel.MinSecurity = 2    # game master and above
```

**Be aware of what this is:** a free teleport to any NPC, quest giver or dungeon entrance for everyone at or above the security level you set. With `MinSecurity = 0` that is every player.

**Landing height.** NPCs, objects and entrances have an exact stored position. A bare map coordinate has no height, so the server works out the floor: it walks down through every surface at that point (roofs, building floors, terrain, cellars) and stands you on the one people walk on, using the nearest creature spawn as a reference. That is what stops you landing under Stormwind or beneath a building floor. It can still pick wrongly on an upper storey far above the nearest NPC, or in a building with no NPC within 60 yards.

**For other addons.** The addon exposes three functions so guide addons can ask for the same travel instead of sending GM chat commands:

```lua
AICompanion_CanTravel()                 -- true when the server allows this character to travel
AICompanion_TravelTo(kind, id)          -- kind = "npc", "quest" or "dungeon"
AICompanion_TravelZoneXY(zone, x, y)    -- zone = area id or English name; x, y = map percent (0-100)
```

Each returns `false` when travel is not available, so the caller can fall back to whatever it did before.

## Guides: teaching it about your server

The model knows nothing about your custom modules, house rules or bot commands. Guides fix that without retraining anything.

1. Point `AICompanion.GuidesDir` at a folder the worldserver can read.
2. Put one `.md` or `.txt` file per subject in it. The file name is the guide's name; the **first line** is its one-sentence description.
3. Reload the config (`.reload config`) or restart.

The model is shown the list of guide names and descriptions with every question. When a question touches one, it opens that guide with `read_guide`, reads the whole file, and answers from it. It is told never to make up commands or settings.

A guide is plain text written for a reader who has to act on it: short sections, exact command syntax, what each thing does and when it fails silently. See [`guides/example.md`](guides/example.md) for the shape. Files are read up to 200 000 bytes each.

This is how the companion on the original server explains playerbot commands: a guide written from that server's own playerbots source, so the answers match that build and not somebody's memory of a wiki.

## Configuration reference

All options live in `mod_ai_companion.conf`. The `.conf.dist` file documents each one in full; this is the short version.

| Option | Default | Meaning |
|---|---|---|
| `AICompanion.Enable` | `1` | Master switch. When off, the addon is told the service is unavailable. |
| `AICompanion.Url` | `http://127.0.0.1:8000/v1/chat/completions` | Your chat-completions endpoint. `http://` only. |
| `AICompanion.Model` | `local-model` | Model name, as your endpoint lists it. |
| `AICompanion.MaxTokens` | `700` | Upper bound on generated tokens per reply (16–8192). |
| `AICompanion.Temperature` | `0.5` | Sampling temperature. |
| `AICompanion.TimeoutSeconds` | `30` | Give up on the model after this long without data (3–600). |
| `AICompanion.Workers` | `2` | Threads talking to the model; that many questions are answered at once (1–16). |
| `AICompanion.MaxQueue` | `8` | Questions allowed to wait; beyond that players are told to try again. |
| `AICompanion.FlushIntervalMs` | `200` | How often streamed text is pushed to the client (50–2000). |
| `AICompanion.HistoryTurns` | `6` | Question-and-answer pairs remembered per player; `0` disables memory (max 50). |
| `AICompanion.CooldownSeconds` | `2` | Minimum time between two questions from one player. |
| `AICompanion.MaxRequestChars` | `1000` | Longest accepted question, in bytes (50–4000). |
| `AICompanion.SystemPrompt` | see file | The instructions for the model. The tool instructions, the guide list and the character snapshot are appended automatically. |
| `AICompanion.GuidesDir` | `""` | Folder of guide files; empty means no guides. |
| `AICompanion.Travel.Enable` | `0` | Enables Alt-click travel. |
| `AICompanion.Travel.MinSecurity` | `2` | Lowest account security level allowed to travel. |
| `AICompanion.Debug` | `0` | Logs each question, each tool call with its arguments, and each reply. |

Most options take effect on `.reload config`. `Workers` is read at startup.

## Working with mod-playerbots

Nothing is required, but two features light up when mod-playerbots is in the `modules` folder at build time:

- **Upgrade scoring** uses its `StatsWeightCalculator`, so "better for you" means better for your class and spec by the same weights the bots gear themselves with. Scores ignore random "of the …" stats and set bonuses, and a two-handed weapon is compared only with your main hand.
- **Travel** recognises playerbots in your group and brings them with you.

The module does not change bot behaviour. `party_status` only reads.

## Security and privacy

- **Everything a player asks is sent to your LLM endpoint**, together with that character's snapshot: name, level, class, gear, quests, location, and the names and levels of their group. Host the model yourself or be sure you are content with where it runs. Nothing is sent anywhere else.
- **With `Debug = 1`, questions and replies are written to the server log** in full.
- **Players cannot make the model run commands.** The tools are a fixed, read-only set; the only state-changing request is travel, which is checked on the server against the config and the account's security level, and never trusts the client for a position.
- **The model's text cannot forge links.** Link tokens use an escape sequence the server strips from model output; only ids that exist in the world data become links.
- **Addon messages are private.** The addon whispers the player's own character with a prefix; the module intercepts those and never delivers them.
- **Rate limits** are per player (cooldown, one question at a time) and global (worker count, queue length).

## Limitations and known rough edges

- **The answer is only as good as the model.** The server makes the facts available; a weak model may still ignore a tool, repeat stats it was told to leave out, or stop looking too early.
- **English data.** Names are matched against the English (enUS) world data.
- **Plain HTTP only** to the model.
- **Drop chances through shared loot tables** are reported as the chance that the table is rolled, not the item's own chance. The text says so.
- **Not covered as item sources:** disenchanting, prospecting, milling, and scripted or event rewards.
- **Boss loot kept in a chest** is not listed under the boss.
- **Zone filters are rectangles.** "Quests in Tanaris" uses the zone map's bounding box, so a quest giver just across the border can slip in.
- **Distances are straight lines**, and nearby searches only cover the continent or map you are on.
- **Roles are guessed from talents.** A feral druid or a death knight is listed as "tank or melee damage".
- **Memory is not persistent.** The conversation is lost on logout and on restart.
- **Startup cost.** The module reads the loot tables into its own index once at startup; expect a second or two and some tens of megabytes.

## Troubleshooting

**"The server does not have the AI companion module loaded."**
The addon got no answer to its handshake. Check that the worldserver log shows the two `mod-ai-companion` lines at startup, that `AICompanion.Enable = 1`, and that you rebuilt after adding the module.

**"LLM unreachable" or a timeout.**
The worldserver could not reach `AICompanion.Url`. Test it from the machine (or container) the worldserver runs in:

```bash
curl http://127.0.0.1:8000/v1/models
```

Remember that inside Docker `127.0.0.1` is the container itself.

**It answers, but from memory, and never looks anything up.**
Your endpoint or model does not do tool calling, or it needs a flag to enable it (vLLM, for instance, needs tool-call parsing switched on for the model). Turn on `/ai debug`: every lookup shows as a grey line. No grey lines means no tool calls.

**Answers stop at "let me check…".**
Raise `AICompanion.MaxTokens`, and check with `/ai debug` whether the model is burning its lookups on searches that find nothing.

**Links show as nothing, or as raw text.**
The addon is older than the module. Copy the `addon/AICompanion` folder again; if the `.toc` or `Bindings.xml` changed, restart the game rather than `/reload`.

**To see exactly what happened**, set `AICompanion.Debug = 1`, reload the config, ask again, and read the server log: it shows the question, each tool call with its arguments, and the model's reply as written.

## How it works inside

- **Threads.** Worker threads do HTTP and string work only. Everything that reads a `Player` or the world runs on the world thread: the snapshot is built there when the question arrives, and when the model asks for a tool, the worker hands the call to the world thread and waits for the result.
- **Streaming.** The module calls the model with `stream: true`, parses server-sent events on the worker, and the world thread flushes text to the client a few times a second.
- **Links.** The model is asked to write `[[item:123]]`, `[[quest:123]]`, `[[npc:123]]`, `[[dungeon:123]]`, and to copy `[[loc:zone:x:y]]` markers from tool results. The server resolves each against the world data and sends a link token. Before that, it replaces plain mentions of any name the model has been shown with the matching marker, and collapses a link written next to its own name.
- **Wire protocol.** Addon messages with the prefix `AICMP`, whispered to oneself, at most 255 bytes each. The full message list is documented at the top of [`src/AICompanionProtocol.h`](src/AICompanionProtocol.h).
- **Files.**

| File | Role |
|---|---|
| `src/AICompanionScripts.cpp` | Script hooks: config load, startup, update, the chat hook that catches addon messages. |
| `src/AICompanionSession.cpp` | Per-player conversations, the request queue and worker pool, the tool loop, streaming, travel. |
| `src/AICompanionLlm.cpp` | The HTTP client and the streaming parser. |
| `src/AICompanionSnapshot.cpp` | The character snapshot. |
| `src/AICompanionTools.cpp` | Every lookup tool, link resolution, guides, travel targets. |
| `src/AICompanionProtocol.h` | The wire format. |
| `addon/AICompanion/` | The client panel. |

## Credits and license

- Built on [AzerothCore](https://www.azerothcore.org/).
- Optional integration with [mod-playerbots](https://github.com/mod-playerbots/mod-playerbots).
- Bundles [cpp-httplib](https://github.com/yhirose/cpp-httplib) by Yuji Hirose (MIT) in `src/httplib.h` and [JSON for Modern C++](https://github.com/nlohmann/json) by Niels Lohmann (MIT) in `deps/nlohmann/json.hpp`. Both keep their own license headers.

The module and the addon are released under the [GNU GPL v2 or later](LICENSE), the same license family as AzerothCore.

World of Warcraft is a trademark of Blizzard Entertainment. This project is not affiliated with or endorsed by Blizzard.
