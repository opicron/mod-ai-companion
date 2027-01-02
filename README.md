# mod-ai-companion

**The guildmate who knows everything about your server, and is always online.**

Ask a question in your own words, in game. A few seconds later you have the answer: the real item, the real vendor, the real drop chance, for *your* character, standing where *you* stand. No second monitor, no database site for the wrong patch, no chatbot making things up.

![Hovering a crafted item in an answer about professions: the tooltip says which skill makes it](screenshots/tooltip.jpg)

## Why you will keep it open

**It answers from your server, not from memory.**
Language models are confident and often wrong about a game from 2008, and they know nothing about what your server changed. Here the model never supplies a fact. It picks what to look up; your server looks it up in its own live data and writes the lines. If something is not in your server's data, you are told so.

**It already knows you.**
Class, level, spec, gear, bags, quest log, reputation, professions, flight points, party, position. You never explain yourself. "Is this an upgrade?" is scored for your spec against what you wear. "Nearest repair" is the one nearest to *you*, with distance and direction.

**It tells you what applies to you, and why the rest does not.**
A quest you finished, a trainer for another class, a vendor on the other side's turf, a drop that only falls for the Horde, an item only sold during Winter Veil: you get the answer with the reason on the line, not an empty reply and not a wrong one.

**Every name is a link.**
Hover an item, spell or quest for its tooltip, a profession for your own skill in it, an enchant for the skill it takes, a crafted item for its skill and ingredients with how many you carry, a quest or a creature for its level: what a tooltip can say stays out of the sentence. Click an NPC, quest, object, dungeon or place to set a waypoint (Zygor Guides Viewer or TomTom). One answer leads to the next question.

**Your whole group counts.**
"Can we do Zul'Farrak?" checks every member, bots included: level, gear, quests. "Which of my quests are my bots missing?" just works.

**It looks, it never touches.**
Read-only by design. It will not sell, equip, abandon or spend anything.

**Your model, your rules.**
A hosted provider with an API key or a model on your own machine: any OpenAI-compatible endpoint with tool calling. Your questions go to the endpoint you choose and nowhere else.

## See it

Answers are short on purpose: the answer first, then one short line for each item, quest or NPC. These were taken in game, as four different characters, and written by the model alone from what the server looked up (`AICompanion.Answer = "model"`).

<table>
<tr>
<td width="50%" valign="top"><b>"What should I upgrade first, and where do I get it?"</b><br><img src="screenshots/gear-upgrade.jpg" width="390" alt="The piece to go for first with its source and what it gives, then the other slots"></td>
<td width="50%" valign="top"><b>"Which dungeon fits me best now?"</b><br><img src="screenshots/dungeon-pick.jpg" width="390" alt="The dungeon that fits the level, its entrance and the drop that helps most"></td>
</tr>
<tr>
<td width="50%" valign="top"><b>"What quests can I pick up around here?"</b><br><img src="screenshots/quests-nearby.jpg" width="390" alt="Available quests with their level and giver"></td>
<td width="50%" valign="top"><b>"Which of my quests can I hand in, and where?"</b><br><img src="screenshots/quest-log.jpg" width="390" alt="What each open quest still needs and where"></td>
</tr>
<tr>
<td width="50%" valign="top"><b>"Where are the nearest repair vendor, innkeeper and flight master?"</b><br><img src="screenshots/nearest-services.jpg" width="390" alt="The nearest of each service; click a name for a waypoint"></td>
<td width="50%" valign="top"><b>"How do I get to Dalaran?"</b><br><img src="screenshots/route.jpg" width="390" alt="The spell that leads there, and the flights without it"></td>
</tr>
<tr>
<td width="50%" valign="top"><b>"What should I train right now?"</b><br><img src="screenshots/class-spells.jpg" width="390" alt="The next spells with their level and price"></td>
<td width="50%" valign="top"><b>"Which poisons can I use now and who sells them?"</b><br><img src="screenshots/poisons.jpg" width="390" alt="Usable poisons with prices, what is in the bags already, and the vendors"></td>
</tr>
<tr>
<td width="50%" valign="top"><b>"Where can I tame a wind serpent?"</b><br><img src="screenshots/tame-pet.jpg" width="390" alt="Zones with tameable creatures of a pet family"></td>
<td width="50%" valign="top"><b>"Are there any rare mobs near me worth killing?"</b><br><img src="screenshots/rares.jpg" width="390" alt="Rare creatures nearby, how soon they come back and whether they drop an upgrade"></td>
</tr>
<tr>
<td width="50%" valign="top"><b>"Can my party do Zul'Farrak?"</b><br><img src="screenshots/party-check.jpg" width="390" alt="A member-by-member group check with what is missing"></td>
<td width="50%" valign="top"><b>"What spec is each of my bots and which role do they play?"</b><br><img src="screenshots/bot-setup.jpg" width="390" alt="Each bot's spec and the mode it plays in"></td>
</tr>
</table>

The server can also write the lines itself, with one sentence of the model (`AICompanion.Answer = "rows"`). Each player chooses in the addon's options.

## Ask it anything you would ask a veteran

**Gearing up**
- *What should I upgrade first? Is my gear ok for my level?*
- *Which legs would be an upgrade for me, and where do I get them?*
- *Is this better than what I wear? What is worth getting in Zul'Farrak for me?*
- *What should I sell?*

**Getting things**
- *Where does Dalewind Trousers drop? Who sells arrows in Stormwind?*
- *What do I need to craft a Mooncloth Bag, and where do I learn the recipe?*
- *Where does strange dust come from? What does copper ore prospect into?*
- *What is linen cloth used for? What can I buy with Emblems of Heroism? What does this key open?*

**Questing and levelling**
- *What quests can I pick up around here? Which of mine can I hand in?*
- *What comes after this quest, and how many steps are left?*
- *Where should I level next? Which dungeon should I run?*
- *Are there any rares near me worth killing?*

**Your character**
- *Which talents should I take? What can I train right now?*
- *How do I gain reputation with Timbermaw Hold? What do I get at Revered?*
- *Which achievement am I closest to? How do I get World Explorer? What titles can I earn?*
- *What can I craft right now that still gives skill points? Where can I mine tin around here?*
- *Where do I learn riding, and what does it cost?*

**Getting around**
- *How do I get to Booty Bay? Which boat goes to Northrend?*
- *Which flight points am I missing? Where is the nearest innkeeper, mailbox, flight master?*

**Your group and your bots**
- *Can my party do Zul'Farrak? Who needs a repair? How are my bots set up?*

**For someone else**
State a level, a class, a side or a starting town and the answer is for that case, not for you:
- *Best cloth chest for a level 60 mage? What does a hunter learn at 40?*
- *How does a Horde player get from Orgrimmar to Undercity? Where do night elves learn riding?*

**Your own server**
- *How do I make my bots sell what they don't need?* Drop a text file about your rules and commands in a folder; it reads the right one before answering.

## Everything is connected

The companion does not just hold facts, it follows the threads between them: an item to the boss whose chest holds it, the recipe that uses it, the quest that asks for it, the vendor who sells it and what that vendor wants first. The right-hand column is where each thing leads.

| Thing | What you can ask | Linked to |
|---|---|---|
| **Item** | What it is and what it does when used, worn or on a hit, in the game's own tooltip words; what it teaches (a mount with its speed, a recipe with what it makes); where it is used, whether it is an upgrade for you (scored for your class and spec against what you wear), how many you have in bags and bank | Its **sources**, its **uses**, its **set**, the **spell** it teaches |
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
| **Spell** | What it does, in the game's own tooltip words with the numbers of your level or of a level you name; its cost, cast time, cooldown and range; who teaches it at what level and cost, whether it is a talent, what you can train now and what comes next | **Trainers**, the **item** or **quest** that teaches it, **class** |
| **Talents** | Your trees, unspent points, the next picks of your server's build for your spec | **Spells**, **class** |
| **Profession** | Your professions, what you can craft now, what still gives skill points, what a profession makes at any skill, who trains it; how one named thing is made and what an enchant gives; a kind of thing ("healing potions", "bags") as what you can make and what you can use, also from a misspelled name; which professions are worth having for your class, level and gear | **Recipes**, **reagents**, **trainers**, your **gear** |
| **Enchants** | What is on each piece you wear, which enchant that fits it scores highest for your class and spec, every enchant for one slot with who makes it or the item that applies it | Your **gear**, **professions**, **reagents**, **items** |
| **Zone** | Level range, whose territory, what lives there, rares, tameable beasts, ore, herbs and fishing at your skill or one you name, where to level next for your side or the other | **Creatures**, **objects**, **quests**, **flight points**, neighbouring **zones** |
| **Dungeon** | Level range, where the entrance is, what you need to get in, its bosses and their loot, whether your group can do it | **Bosses**, **items**, your **party**, **zone** |
| **Travel** | Flight points you have and lack, the way to a place or to a dungeon's door over flights, boats, zeppelins and portals, for you or for another side or starting town | **Flight masters**, **boats**, **zones** |
| **Nearby** | The nearest vendor, repairer, trainer, innkeeper, flight master, banker, mailbox; who sells something you name; the nearest trainer for each of your professions | **Creatures** with distance and direction, the **items** they sell |
| **Reputation** | Every standing, how to gain it with a faction and what one kill gives your character, what each standing unlocks | **Quests**, **creatures**, **items** sold at a standing |
| **Achievements and titles** | How many you have and their points, what is nearest to done, a named one with its parts and how far you are; the titles you hold, those your level can earn and what gives them | **Reputation**, **items** it gives |
| **Your character** | Gear upgrades for every slot, whether your gear is ok for your level, what is in your bags and bank, what you can safely sell | **Items** with sources, **vendors** |
| **Your party** | Each member's level, class, gear, bag space, durability, how their quest logs differ from yours; for a bot its talents and mode | **Members**, **quests**, **items** |
| **Events** | When a holiday runs; NPCs, quests and vendor stock that only exist during one | **Creatures**, **quests**, **items** |
| **Your own guides** | Anything you write in a text file about your server's rules and commands | Nothing: the text is read as it is |

Not linked yet: achievements and titles, what an NPC can cast, and items that only come by mail or from a spell's random result.

## What makes the answers trustworthy

- **The server writes the lines.** Names, places, distances, prices, levels and chances on each line come straight from game data; the model only chooses which lines to show and adds one sentence.
- **The server reaches the verdict.** "Nearest", "an upgrade", "behind for your level", "ready to hand in" are worked out by the server, not guessed from a list.
- **Answers are checked before you see them.** One that names things nobody looked up is thrown away and asked again. Repeated names and duplicate lines are removed.
- **It knows what the server asks first.** One side only, a profession, a finished quest, a standing, a running event: the game's own test is applied to your character, and what you cannot get is not offered to you.
- **The game's own words for what things do.** What a spell, a potion, a trinket or an enchant does is the tooltip text from the game's data, with its numbers filled in the way the client fills them. A number that depends on your own stats is marked as not computed, never guessed.
- **Real chances.** A drop from a shared loot table reads "about 0.005% chance", worked out through the table.
- **It finds what you meant.** A misspelled name gets the closest names the server holds, and a name that a quest, an item and a place share is told as each of them.
- **Never an empty answer.** When nothing fits you, the search widens by itself and says so.

## Install in three steps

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

Then type `/ai hello` in game. That is all.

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
<summary><b>What it can look up</b> (28 read-only tools)</summary>

| Tool | Answers |
|---|---|
| `lookup_item` | One item: stats, price, what it does when used or worn, what it teaches, how many you own, and for gear whether it is an upgrade over what you wear. |
| `find_items` | Items by slot, type, stat, quality or level, sorted by score for your character; or the best upgrade for every slot at once. |
| `item_sources` | Where an item comes from: vendors, quests, drops, crafting with its materials. |
| `loot_table` | What a creature or a dungeon's bosses drop. |
| `list_inventory` | Your bags and bank, or what in them can be sold. |
| `lookup_quest` | Objectives, who gives and takes it, rewards, your progress. |
| `find_quests` | Quests you can pick up now, nearby or in a zone, nearest first or by level; or the quests in your log by how near the next step is. |
| `quest_chain` | The whole chain a quest belongs to, and where you are in it. |
| `lookup_npc` | An NPC's level, role and location. |
| `lookup_object` | Altars, chests and other objects a quest sends you to. |
| `lookup_spell` | What a spell does (the game's tooltip text), its cost, cast time, cooldown and range at your level or a level you name; when it is trained and what that costs (class spells, riding, flying, profession ranks), or that it is a talent. |
| `talents` | The character's talent trees, what it can take now, and the next picks of a premade build (from mod-playerbots, when installed). |
| `class_spells` | What your class trainer teaches now, next, or at a given level. |
| `find_nearby` | The closest vendor, trainer, innkeeper, mailbox and so on, who sells a thing, or the ones in a city you name. |
| `npc_offers` | What a vendor sells and a trainer teaches, with costs. |
| `lookup_dungeon` | Group size, enemy levels, entrance, bosses, entry requirements; on request, whether your group is ready. |
| `profession_info` | Your recipes, reagents, and what you can craft now; what any profession makes at a skill level; how one named thing is made and what an enchant gives; a kind of thing as what you can make or use; every profession judged for your character. |
| `find_enchants` | The enchant on each piece you wear and the best one that fits it for your class and spec; or every enchant for one slot, with who makes it; the sharpening stones and oils for a weapon. |
| `party_status` | Bag space, durability and quest differences of your group. |
| `flight_paths` | Your faction's flight points, known or not, the flights to take to a town or to a dungeon's door, and the boats and zeppelins that stop there. |
| `reputation` | Your standings; for one faction its rewards and how to gain standing. |
| `achievements` | Achievements earned and nearest to done, or one by name with its parts and your progress; your titles and how to get one. |
| `zone_info` | A zone's level range and the zones that fit your level. |
| `zone_creatures` | What can be fought in a zone, by level; the elites too strong to fight alone; pets a hunter can tame; the zone's rare creatures. |
| `gathering_spots` | Herb and ore nodes of a zone, and what fishing gives. |
| `lookup_name` | A name with nothing that says what it is: every kind of thing that carries it (a quest, an item, an NPC, a place), or the closest names when it is misspelled. |
| `character_stats` | The character's own ratings, durability with the worst piece and repair cost, and average item level; the hit, expertise and defense caps. |
| `general_knowledge` | No data: the model calls it when an answer comes from its own knowledge of the game, and the server then marks the answer as general knowledge, not this server's data. The server adds the mark by itself when an answer used no lookup and states a name or number the character state does not hold. |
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

`styles/prose.txt` is the style behind `AICompanion.Answer = "model"`: no rows, the model writes the whole answer itself.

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
| `AICompanion.HistoryInQuestion` | `0` | Where the earlier questions and answers of a conversation stand in the request. `0`: as messages of their own in front of the character state. `1`: as text inside the message of the question, so that a follow-up question has the same messages as a first one. That helps a model server that reuses an earlier prompt only up to its first difference. |
| `AICompanion.CooldownSeconds` | `2` | Pause between questions per player. |
| `AICompanion.MaxRequestChars` | `1000` | Longest question. |
| `AICompanion.SystemPrompt` | see file | The instructions for the model. |
| `AICompanion.GuidesDir` | empty | Folder of guide files. |
| `AICompanion.StylesDir` | empty | Folder of answer styles (how replies are written). |
| `AICompanion.Style` | empty | Which style players get; empty is the built-in one. |
| `AICompanion.Answer` | `rows` | Who writes the answer. `rows`: the server writes the lines and the model adds one sentence. `model`: the model writes the whole answer from the lookup results, in the style `prose`, and it is shown while it is written; the server only makes the links (every name the lookups' rows link, the longest name first) and checks them. `both`, for testing in the game: the row answer first, then under a divider line the answer the model writes alone from the same lookups, also shown while it is written. A player can choose another of the three in the addon's options (0.9.21); it holds for that player and decides which calls are made: only `both` makes a second one. |
| `AICompanion.CompactTools` | `me,route,nearby,find,explain` | Compact tools that stand in for the separate lookups, so the model picks from 6 tools instead of 25. Leave one out to offer its lookups separately; empty offers the full list. |
| `AICompanion.Compose` | `1` | How a complete answer is put together. `0`: by the earlier steps, kept for comparison. `1`: by the composer, which orders the rows by what the lookups registered them as, puts one "(N more not shown)" line directly under each list that was cut, and opens with a verdict that says no. |
| `AICompanion.StreamRows` | `0` | `1` shows a row answer while the model writes it: the server's opening row goes out as soon as the lookups are done, each further row when the model has picked it. Needs the style file `rows-stream.txt`. |
| `AICompanion.EvalFile` | empty | Where console test questions are recorded. |
| `AICompanion.PrimeCacheIdleSeconds` | `0` | When nobody asks anything for this many seconds after an answer, the part of a request that never changes is sent once on its own, so that the next question finds it in the model server's prompt cache. For model servers that only reuse a prompt matching almost to its end; `2` is a good value there. |
| `AICompanion.CacheBlockTokens` | `0` | For a model server that reuses an earlier prompt in whole blocks of tokens and keeps only the last one of each request: with the size of its block here (256 for the vLLM build it was seen on), a short line of `=` marks is put into the character state so that the block ends in front of what changes from question to question. `0` leaves the request as it is. |
| `AICompanion.EvalAlsoModel` | `0` | For tests: a console question answered with rows also gets a model-written answer from the same lookups, kept beside it in the record. Never for a player's own question. |
| `AICompanion.ShortDefinitions` | `0` | `1` sends shorter descriptions of the lookups to the model (about 40% fewer bytes); experimental. |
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
