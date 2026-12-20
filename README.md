# mod-ai-companion

**Ask your game a question and get an answer that is true for your character, on your server.**

No more second monitor full of database sites and forum threads about the wrong patch. Open a small panel in game, ask in your own words, and the answer arrives line by line a few seconds later. It already knows your class, gear, stats, talents, quests, party and where you are standing.

The answers are not a language model's guesswork. Every fact is looked up, at that moment, in your own server's data: the real item, the real loot table, the real spawn point.

It works with the language model you choose: a hosted provider with an API key, or one you run yourself. Any OpenAI-compatible endpoint will do.

![Hovering a spell link in an answer about what to train](screenshots/tooltip.jpg)

## What you get

- **Stop alt-tabbing.** Items, quests, NPCs, vendors, trainers, dungeons and professions in one place.
- **Advice for *your* character.** "Is this an upgrade?" is scored for your class and spec against what you wear.
- **Everything is a link.** Items, quests, NPCs, spells, objects and map locations: hover for tooltips, click an NPC, quest, object, dungeon or place to set a waypoint (with Zygor Guides Viewer or TomTom), and optionally Alt-click to travel there.
- **It knows where you are.** "Nearest repair vendor" comes with distance and direction.
- **Your party counts.** "Can we do Zul'Farrak?" gets a real answer, bots included.
- **Teach it your server.** Drop a text file about your rules or commands in a folder and it reads it.
- **It checks itself.** An answer that names things nobody looked up is thrown away and asked again before you see it, and the server tidies every answer: no repeated names, no duplicate lines. When something is simply not in your server's data, the server says so itself instead of letting the model fill the gap.
- **It looks, but does not touch.** It never sells, equips or abandons anything.

## How it answers

- **Your character first.** Answers fit your level, class, faction and position, and leave out what you have done or cannot use.
- **Never an empty answer.** When nothing fits you, the lookup widens by itself and says so: "none of these is for you now", with the reason on each line.
- **A named thing is always answered.** A finished quest, a raid boss, another class's quest, a holiday NPC: you get it, with why it is not for you now.
- **The server decides, the model words it.** Rows, distances, levels and verdicts come from game data; the model picks the lookup and writes one closing sentence.
- **One row, no summary.** When one entry is the answer, that is all you see.
- **It says what the server asks first.** A drop that only falls for one side, a vendor item only sold during an event or at a standing: the line says so, and what your character cannot get is not offered to it.
- **Real chances.** A drop from a shared loot table reads "about 0.005% chance", worked out through the table, not "a small part of that".

## Examples

Answers are short on purpose: one line per item, quest, NPC or party member, each starting with a link you can hover or click, then one sentence with the verdict. The screenshots below were taken in game with the recommended `handles` style, where the server writes the lines.

| | |
|---|---|
| **"Which legs would be an upgrade for me, and where do I get them?"**<br>![Gear upgrades with their sources](screenshots/gear-upgrade.jpg) | **"What is worth getting in Zul'Farrak for me?"**<br>![Dungeon loot judged against the character's gear](screenshots/dungeon-loot.jpg) |
| **"What quests can I pick up around here?"**<br>![Available quests with giver, distance and direction](screenshots/quests-nearby.jpg) | **"Where are the nearest repair vendor, innkeeper and flight master?"**<br>![Nearest services with distance and direction](screenshots/nearest-services.jpg) |
| **"How do I get to Booty Bay?"**<br>![The boat to take, found by the travel lookup](screenshots/flight-route.jpg) | **"What should I train right now?"**<br>![Spells the trainer offers now, as spell links](screenshots/class-spells.jpg) |
| **"Are there any rare mobs near me worth killing?"**<br>![Rare creatures nearby with what they drop](screenshots/rares.jpg) | **"Where can a hunter tame a scorpid in this zone?"**<br>![Tameable creatures of a pet family in the zone](screenshots/tame-pet.jpg) |
| **"Can my party do Zul'Farrak?"**<br>![A member-by-member group check with a verdict](screenshots/party-check.jpg) | **"How are my bots set up?"**<br>![Each bot's talents and the role it is set to](screenshots/bot-setup.jpg) |

More things to ask:

- *Which of my quests is nearest? Where do I hand in the finished ones?*
- *Which talents should I take?*
- *Can I use swords? Can I wear mail yet?*
- *Where does Dalewind Trousers drop? What do I need to craft a Mooncloth Bag?*
- *Who sells arrows in Stormwind? Where can I buy a wand?*
- *How much does epic flying cost?*
- *What should I sell?*
- *What can the mining trainer teach me at 50 to 60?*
- *What can I craft right now that still gives skill points?*
- *Which of my quests are my bots missing?*
- *What comes after this quest, and how many steps are left?*
- *Is my gear ok for my level? Can I fish here? Where do I learn riding?*
- *What is linen cloth used for? What does copper ore prospect into? Where does strange dust come from?*
- *What can I buy with Emblems of Heroism? What does this key open? Which set is this robe part of?*
- *How do I get to Stormwind? Which boat goes to Northrend?*

You can also ask for someone else. When the question states a level, a class, a side or a starting
town, the answer is for that case and not for your own character:

- *Best cloth chest for a level 60 mage?*
- *What quests are in Westfall for a level 15?*
- *Where does a Horde priest train?*
- *How does a Horde player get from Orgrimmar to Undercity?*
- *Which dungeon for a level 30 group? Can a paladin use two-handed axes?*
- *What do I learn at level 40? What does a mage learn at 20?*
- *Which flight points am I missing here? How do I get to Booty Bay?*
- *How do I gain reputation with Timbermaw Hold?*
- *Where can I mine tin around here? Where can I tame a cat?*
- *Where should I level next? When is Brewfest?*
- *How do I make my bots sell what they don't need?* (answered from a guide you write)

## What it knows, and how things link

Everything below is read from your server's own data when you ask. The right-hand column is what each thing leads on to: a link in an answer is a thing you can ask about next.

| Thing | What you can ask | Linked to |
|---|---|---|
| **Item** | What it is and does, where it is used, whether it is an upgrade for you (scored for your class and spec against what you wear), how many you have in bags and bank | Its **sources**, its **uses**, its **set**, the **spell** it teaches |
| Item: where it comes from | Sold by, quest reward, crafted, dropped, looted from chests, found inside other items, fished up, skinned, mined, herbed, pickpocketed, disenchanted, prospected, milled; each with the chance and with what the server asks first (one side, a profession, a quest, an event) | **Vendors** with price or the currency by name, **quests**, **recipes** with reagents and how the recipe is learned, **creatures** with level and place, **chests** and the **boss** they belong to, **zones** for fishing, the **gear** or **ore** or **herb** it is broken down from |
| Item: what it is used for | Which recipes it is a reagent of, which quests ask for it, what it buys when it is a badge or token, what a key opens, what disenchanting, prospecting or milling it gives | **Recipes** by profession and skill, **quests**, **items** a vendor sells for it, **doors and chests**, the **materials** it turns into |
| Item set | The pieces, the bonuses for wearing several, the class it is made for | **Items**, **class** |
| **Creature (NPC)** | Where it is, its level, what it does (vendor, trainer, quest giver, flight master, innkeeper and so on), whether it is rare or tameable | **Zone** and map position, the **items** it sells, the **spells** it teaches, the **quests** it gives and takes, its **loot** |
| Creature: loot | What it drops with chances, what of that is an upgrade for you, loot kept in a chest | **Items**, the **chest**, your **gear** |
| Creature with no place of its own | A quest target that is a stand-in or only appears through a script | The **creatures** that count for it, or the **creature or object** that brings it out, and where those are |
| **Object** | Where it is, what it holds, whether it is an ore vein or herb and the skill it needs | **Zone**, **items**, **quests** |
| **Quest** | What it asks and where each target is, who gives and takes it, rewards, your progress | **Creatures**, **objects**, **items** with their sources, **givers** and **enders**, reward **items** |
| Quest: chain and gating | What comes before and after, how many steps are left, alternatives of which only one can be done, groups that must be done as a whole, lead-in quests | Other **quests**, your **quest log** |
| Quests to do | What you can pick up around you or in a zone, what is in your log and what is ready to hand in, quests for another level or side | **Givers** with distance, **zones** |
| **Spell** | Who teaches it at what level and cost, whether it is a talent, what you can train now and what comes next | **Trainers**, the **item** or **quest** that teaches it, **class** |
| **Talents** | Your trees, unspent points, the next picks of your server's build for your spec | **Spells**, **class** |
| **Profession** | Your professions, what you can craft now, what still gives skill points, what a profession makes at any skill, who trains it | **Recipes**, **reagents**, **trainers** |
| **Zone** | Level range, whose territory, what lives there, rares, tameable beasts, ore, herbs and fishing with the skill needed, where to level next | **Creatures**, **objects**, **quests**, **flight points**, neighbouring **zones** |
| **Dungeon** | Level range, where the entrance is, what you need to get in, its bosses and their loot, whether your group can do it | **Bosses**, **items**, your **party**, **zone** |
| **Travel** | Flight points you have and lack, the way to a place over flights, boats, zeppelins and portals, for you or for another side or starting town | **Flight masters**, **boats**, **zones** |
| **Nearby** | The nearest vendor, repairer, trainer, innkeeper, flight master, banker, mailbox; who sells something you name; the nearest trainer for each of your professions | **Creatures** with distance and direction, the **items** they sell |
| **Reputation** | Every standing, how to gain it with a faction, what each standing unlocks | **Quests**, **creatures**, **items** sold at a standing |
| **Your character** | Gear upgrades for every slot, whether your gear is ok for your level, what is in your bags and bank, what you can safely sell | **Items** with sources, **vendors** |
| **Your party** | Each member's level, class, gear, bag space, durability, how their quest logs differ from yours; for a bot its talents and mode | **Members**, **quests**, **items** |
| **Events** | When a holiday runs; NPCs, quests and vendor stock that only exist during one | **Creatures**, **quests**, **items** |
| **Your own guides** | Anything you write in a text file about your server's rules and commands | Nothing: the text is read as it is |

What is not linked yet: achievements and titles, what an NPC can cast, and items that only come by mail or from a spell's random result.

## Quick start

**You need**

- AzerothCore 3.3.5a (built against the [Playerbot branch](https://github.com/mod-playerbots/azerothcore-wotlk)).
- An OpenAI-compatible chat endpoint with **tool calling** and streaming: a hosted provider, or your own server (vLLM, llama.cpp, Ollama, LM Studio…). `http://` and `https://` both work.
- A 3.3.5a client for the addon.

**Install**

1. Clone into your modules folder and rebuild the worldserver:
   ```bash
   cd azerothcore-wotlk/modules
   git clone https://github.com/opicron/mod-ai-companion.git
   ```
2. Copy `conf/mod_ai_companion.conf.dist` to `mod_ai_companion.conf` next to your other module configs and set your endpoint:
   ```ini
   AICompanion.Url    = https://your-provider.example/v1/chat/completions
   AICompanion.Model  = your-model-name
   AICompanion.ApiKey = your-key        # leave empty for a local server
   AICompanion.StylesDir = /path/to/mod-ai-companion/styles
   AICompanion.Style  = handles         # recommended answer style
   ```
3. Copy `addon/AICompanion` into the client's `Interface/AddOns`.

Then type `/ai hello` in game.

## In game

| Command | What it does |
|---|---|
| `/ai` | Open or close the panel (also bindable under *Key Bindings*). |
| `/ai <question>` | Ask. Or just type in the panel. |
| `/ai stop` | Interrupt the answer. |
| `/ai reset` | Clear the panel and the conversation. |
| `/ai options` | Font, size, opacity, scale. Also the *Options* button in the panel. |
| `/ai debug` | Show every lookup the model makes. |
| `,` (comma) | Open the panel and start typing. Rebindable under *Key Bindings*. |
| Enter | Send the question and give the cursor back to the game. |
| `/` in an empty box | Switches to the normal chat box for a slash command. |
| Up / Down in the input box | Recall one of your last 30 questions, to ask again or change. |

Server admins can also ask from the console or over SOAP, without a client: `.aicompanion ask <character> <style> <question>`.

<details>
<summary><b>What it can look up</b> (24 read-only tools)</summary>

| Tool | Answers |
|---|---|
| `lookup_item` | One item: stats, price, how many you own, and for gear whether it is an upgrade over what you wear. |
| `find_items` | Items by slot, type, stat, quality or level, sorted by score for your character; or the best upgrade for every slot at once. |
| `item_sources` | Where an item comes from: vendors, quests, drops, crafting with its materials. |
| `loot_table` | What a creature or a dungeon's bosses drop. |
| `list_inventory` | Your bags and bank, or what in them can be sold. |
| `lookup_quest` | Objectives, who gives and takes it, rewards, your progress. |
| `find_quests` | Quests you can pick up now, nearby or in a zone, nearest first or by level; or the quests in your log by how near the next step is. |
| `quest_chain` | The whole chain a quest belongs to, and where you are in it. |
| `lookup_npc` | An NPC's level, role and location. |
| `lookup_object` | Altars, chests and other objects a quest sends you to. |
| `lookup_spell` | When a spell is trained and what it costs (class spells, riding, flying, profession ranks), or that it is a talent. |
| `talents` | The character's talent trees, what it can take now, and the next picks of a premade build (from mod-playerbots, when installed). |
| `class_spells` | What your class trainer teaches now, next, or at a given level. |
| `find_nearby` | The closest vendor, trainer, innkeeper, mailbox and so on, who sells a thing, or the ones in a city you name. |
| `npc_offers` | What a vendor sells and a trainer teaches, with costs. |
| `lookup_dungeon` | Group size, enemy levels, entrance, bosses, entry requirements; on request, whether your group is ready. |
| `profession_info` | Your recipes, reagents, and what you can craft now; or what any profession makes at a skill level. |
| `party_status` | Bag space, durability and quest differences of your group. |
| `flight_paths` | Your faction's flight points, known or not, the flights to take to a town, and the boats and zeppelins that stop there. |
| `reputation` | Your standings; for one faction its rewards and how to gain standing. |
| `zone_info` | A zone's level range and the zones that fit your level. |
| `zone_creatures` | What can be fought in a zone, by level; pets a hunter can tame; the zone's rare creatures. |
| `gathering_spots` | Herb and ore nodes of a zone, and what fishing gives. |
| `read_guide` | Opens one of your own guide files. |

</details>

<details>
<summary><b>Click-to-travel</b> (optional, off by default)</summary>

Alt-click an NPC, quest, dungeon, object or map-location link and the server takes you there, with the playerbots in your group. Real players are never moved.

```ini
AICompanion.Travel.Enable      = 1
AICompanion.Travel.MinSecurity = 2    # game masters and above
```

This is a free teleport for everyone at or above that security level, so choose it deliberately.

Other addons can use it too:

```lua
AICompanion_CanTravel()
AICompanion_TravelTo(kind, id)          -- "npc", "quest", "dungeon" or "object"
AICompanion_TravelZoneXY(zone, x, y)    -- map percent, 0-100
```

</details>

<details>
<summary><b>Guides: teach it your server</b></summary>

Set `AICompanion.GuidesDir` to a folder and put one `.md` or `.txt` file per subject in it. The file name is the guide's name and its **first line** is its description. The model sees that list and reads the right guide before answering. See [`guides/example.md`](guides/example.md).

</details>

<details>
<summary><b>Answer styles: how replies are written</b></summary>

How an answer is laid out is a plain text file, not code. Point `AICompanion.StylesDir` at a folder, set `AICompanion.Style` to a file name without `.txt`, and edits apply to the next question.

These styles are included in [`styles/`](styles):

- `handles` – **recommended.** The server writes each entry line itself (the link, what it is, where, the key fact) and the model only says which entries to show, then adds one closing sentence. Names, distances, prices and sources on those lines are therefore never retyped by the model. The addon draws the parts dimmed or coloured and money as coins.
- `table` – the model writes the lines: one short sentence, then one line per entry, link first.
- `columns` – the same idea with room for longer lines.
- `terse` – as few words as possible.

In a test of 90 questions, `handles` answered in 4 seconds on average against 6 for `table`.

`styles/examples.txt` is not a style: it holds worked examples, one per line, of the form `a question => the lookup that answers it`. For every question the server shows the model the few lines most like it, which makes a small model pick the right lookup more reliably. When the model picks a wrong lookup for some kind of question, adding a line there is the fix. Remove the file to switch this off. `form.txt` is an experiment that makes the final answer a forced tool call; it measured worse than `handles` and is not recommended.

</details>

<details>
<summary><b>All settings</b></summary>

| Option | Default | Meaning |
|---|---|---|
| `AICompanion.Enable` | `1` | Master switch. |
| `AICompanion.Url` | `http://127.0.0.1:8000/v1/chat/completions` | Your model endpoint (`http://` or `https://`). |
| `AICompanion.Model` | `local-model` | Model name as your endpoint lists it. |
| `AICompanion.ApiKey` | empty | API key, sent as a Bearer token. |
| `AICompanion.MaxTokens` | `700` | Longest reply. |
| `AICompanion.Temperature` | `0` | Sampling temperature. 0 gives the most repeatable answers. |
| `AICompanion.TimeoutSeconds` | `30` | Give up on one model call after this long. |
| `AICompanion.RequestDeadlineSeconds` | `120` | The longest one question may take in total. |
| `AICompanion.Retries` | `2` | Repeats after a timeout, rate limit or server error. |
| `AICompanion.Thinking` | `0` | Let the model reason before replying (vLLM and similar). Slower, but it follows the answer format better. |
| `AICompanion.ThinkingTokens` | `1500` | Extra reply tokens while thinking is on. |
| `AICompanion.Workers` | `2` | Questions answered at the same time. |
| `AICompanion.MaxQueue` | `8` | Questions allowed to wait. |
| `AICompanion.HistoryTurns` | `6` | Earlier exchanges remembered per player. |
| `AICompanion.CooldownSeconds` | `2` | Pause between questions per player. |
| `AICompanion.MaxRequestChars` | `1000` | Longest question. |
| `AICompanion.SystemPrompt` | see file | The instructions for the model. |
| `AICompanion.GuidesDir` | empty | Folder of guide files. |
| `AICompanion.StylesDir` | empty | Folder of answer styles (how replies are written). |
| `AICompanion.Style` | empty | Which style players get; empty is the built-in one. |
| `AICompanion.EvalFile` | empty | Where console test questions are recorded. |
| `AICompanion.Travel.Enable` | `0` | Alt-click travel. |
| `AICompanion.Travel.MinSecurity` | `2` | Who may travel. |
| `AICompanion.Debug` | `0` | Log questions, lookups and replies. |

The `.conf.dist` file documents each one in full.

</details>

<details>
<summary><b>Troubleshooting</b></summary>

- **"The server does not have the AI companion module loaded."** Check for the two `mod-ai-companion` lines in the worldserver log at startup.
- **"The AI companion could not answer right now."** Players get this line; the real error is in the server log, and shown in the panel to game masters or with `AICompanion.Debug = 1`.
- **"LLM unreachable".** Test the URL from the machine or container the worldserver runs in. Inside Docker, `127.0.0.1` is the container itself. For `https://`, CMake must have printed `[mod-ai-companion] HTTPS enabled`.
- **It answers but never looks anything up.** Your model or server has no tool calling, or needs it switched on. `/ai debug` shows each lookup; none means none were made.
- **Links show as nothing.** The addon is older than the module; copy it again and restart the game.
- **To see exactly what happened**, set `AICompanion.Debug = 1` and read the server log.

</details>

## Good to know

- **Privacy.** Questions and a snapshot of the asking character go to the model endpoint you configure, and nowhere else. Run the model yourself if that must stay on your network.
- **With [mod-playerbots](https://github.com/mod-playerbots/mod-playerbots)** you also get upgrade scoring, talent advice from its premade builds, and bots that travel with you. Without it, everything else still works.
- **The model matters.** The server supplies the facts; a small model may still ignore them. Use one that handles tool calling well.
- **Any model, fewer surprises.** A model that rejects `temperature` or `max_tokens` is handled automatically, reasoning in `<think>` tags is not shown, and failed calls are retried.

<details>
<summary><b>If you change a lookup</b></summary>

- Filter only for "this character, now", and fall back to what exists when that leaves nothing.
- Say why an entry is not for the character instead of dropping it, and give every listed entry a row.
- Decide from game data, never from text a lookup wrote.
- Prefer the data the server holds in memory. A failed database query stops the world server: before adding one, check the table's columns on your live database, not in the source tree.
- When the model picks the wrong lookup, add a line to `styles/examples.txt` rather than another rule.
- After a restart, run each new lookup with `.aicompanion tool - <tool> <json>` before trusting it.

</details>

<details>
<summary><b>Measured on the author's server</b></summary>

Numbers from the author's own server, in December 2026: one mid-size language model run locally behind an OpenAI-compatible endpoint, reasoning off, temperature 0. Questions were asked through the console as random bot characters of every class and level. A different model or server will give different numbers; the method is the part to copy (see Tests below).

#### How good the answers are

A second, stronger model read every answer next to the lookup results it was built from and marked it flawed for any wrong statement, fact from memory, missing key part, wrong lookup or untidy layout.

| Round | Questions | Without any flaw |
|---|---|---|
| First bot round | 72 | 33% |
| After nine rounds of fixes | 60 to 72 each | about 60% |
| 304-question round, 38 characters | 304 | 69% |

What was wrong in the 304-question round (an answer can have several):

| Kind of flaw | Answers |
|---|---|
| The lookup's result was wrong or lacked something | 36 |
| A key part of the answer was missing | 28 |
| Layout: a sentence that repeats the rows, prose where rows existed | 23 |
| A wrong statement | 20 |
| A server verdict that misleads | 18 |
| A fact from the model's memory | 16 |
| The wrong lookup was chosen | 2 |

- Questions about someone else ("best chest for a level 60 mage") scored about the same as questions about the asker: roughly two thirds without a flaw.
- The biggest single gain came from the server dropping the model's closing sentence unless a lookup had worked out a verdict to back it.
- With reasoning switched on, answers without a finding rose from 47 to 60 of 98, at about 2 seconds more per answer.
- A separate check without any model compares every server verdict with the numbers in the same result and with the database: 10,044 checks over 159 characters, 5 failed, all five from test data that had gone stale.

#### How repeatable they are

The same 40 questions asked twice:

| | Temperature 0.5 | Temperature 0, with worked examples |
|---|---|---|
| Same lookups with the same arguments | 30 of 40 | 37 of 40 |
| Identical whole answer | 5 of 40 | 16 of 40 |

#### How fast they are

| | |
|---|---|
| Time for one answer | median 3.3 s, mean 4.5 s |
| Model calls per question | 2 (choose the lookup, then word the answer) |
| Questions answered with exactly one lookup | 92% |
| Prompt size | about 9,000 tokens per call, of which the 24 lookup definitions are about 5,500 |
| Share of the prompt served from the model server's cache | 85% and more: the long start of the request never changes |
| A lookup on the game thread | a few milliseconds for most; about 230 ms for the whole-gear upgrade search |
| Answer style `handles` against `table` | 4 s against 6 s on average over 90 questions |

Several questions at once (the same five questions, model server allowing six in parallel):

| At the same time | Each answer takes | Answers per minute |
|---|---|---|
| 1 | about 3.2 s | 18 |
| 2 | about 3.9 s | |
| 4 | about 6.0 s | 37 |
| 5 | about 7.5 s | 36 |

The first token still arrives within about a second at every width; the streams share the model's output speed. Four at once is where the gain levels off, which is why `AICompanion.Workers` is 4 here.

#### What the server's data holds

Counts from this server's world database, to show why some rules exist:

| | |
|---|---|
| Drops the server only gives under a condition (one side, a profession, a quest, an effect) | 1,499 loot rows, plus 334 rows in shared loot tables |
| Vendor items only sold under a condition (an event running, a standing, a quest) | 243 |
| Quests only offered under a condition | 328 |
| Bosses whose loot sits in a chest, not on the boss | 207 pairs |
| Creatures that count as a kill of another one (quest stand-ins) | 495 |
| Creatures only brought out by another creature's or object's script | 206 |
| Items that can be disenchanted | 18,527, sharing 56 disenchant tables |

</details>

<details>
<summary><b>Tests</b></summary>

- The answer checks test themselves at every server start: look for `self-test: N checks passed` in the log, or run `.aicompanion selftest`.
- `.aicompanion tool <character> <tool> <json>` returns one lookup's raw result, without the model. With `-` as the character, lookups about the world (items, NPCs, objects, quests, spells) run with nobody online.
- `.aicompanion replay <style> <line>` asks a recorded question again with nobody online: the character state and the lookup results come from the recording, so two runs see identical data.
- `.aicompanion record <character> <tool> <json>` saves one lookup of an online character to a library that every replay can draw on.
- [`tests/tools_test.py`](tests/tools_test.py) runs every lookup that way against a live server:
  ```bash
  SOAP_AUTH=admin:password python3 tests/tools_test.py <online character>
  ```

</details>

## Credits and license

Built on [AzerothCore](https://www.azerothcore.org/). Several lookups and the answer checks were prompted by comparing notes with [mod-llm-guide](https://github.com/Hokken/mod-llm-guide); the code here is independent. Bundles [cpp-httplib](https://github.com/yhirose/cpp-httplib) and [JSON for Modern C++](https://github.com/nlohmann/json) (both MIT). Released under the [GNU GPL v2 or later](LICENSE). The cross-links between things (what an item is used for, disenchanting, boss chests, quest stand-ins) and the way drop chances are worked out follow what the [AoWoW](https://github.com/Sarjuuk/aowow) database viewer derives from the same tables, and its hand-kept list of bosses whose loot is in a chest is included. Reading the server's conditions table was prompted by [acore-data](https://github.com/avirar/acore-data).

World of Warcraft is a trademark of Blizzard Entertainment. This project is not affiliated with or endorsed by Blizzard.
