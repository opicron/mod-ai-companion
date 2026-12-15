# mod-ai-companion

**Ask your game a question and get an answer that is true for your character, on your server.**

No more second monitor full of database sites and forum threads about the wrong patch. Open a small panel in game, ask in your own words, and the answer streams in a few seconds later. It already knows your class, gear, quests, party and where you are standing.

The answers are not a language model's guesswork. Every fact is looked up, at that moment, in your own server's data: the real item, the real loot table, the real spawn point.

It works with the language model you choose: a hosted provider with an API key, or one you run yourself. Any OpenAI-compatible endpoint will do.

![Hovering a boss link in an answer about dungeon loot](screenshots/tooltip.jpg)

## What you get

- **Stop alt-tabbing.** Items, quests, NPCs, vendors, trainers, dungeons and professions in one place.
- **Advice for *your* character.** "Is this an upgrade?" is scored for your class and spec against what you wear.
- **Everything is a link.** Hover for tooltips, click map locations, and optionally Alt-click to travel there.
- **It knows where you are.** "Nearest repair vendor" comes with distance and direction.
- **Your party counts.** "Can we do Zul'Farrak?" gets a real answer, bots included.
- **Teach it your server.** Drop a text file about your rules or commands in a folder and it reads it.
- **It looks, but does not touch.** It never sells, equips or abandons anything.

## Examples

Answers are short on purpose: one sentence, then one line per item, quest, NPC or party member, each starting with a link you can hover or click.

| | |
|---|---|
| **"What is worth getting in Zul'Farrak for me?"**<br>![Dungeon loot judged against the character's gear](screenshots/dungeon-loot.jpg) | **"Which legs would be an upgrade, and where do I get them?"**<br>![Gear upgrades with their sources](screenshots/gear-upgrade.jpg) |
| **"What quests can I pick up around here?"**<br>![Available quests with giver, distance and direction](screenshots/quests-nearby.jpg) | **"Where are the nearest repair vendor, innkeeper and flight master?"**<br>![Nearest services with distance and direction](screenshots/nearest-services.jpg) |
| **"Can my party do Zul'Farrak?"**<br>![A member-by-member group check with a verdict](screenshots/party-check.jpg) | **"How are my bots set up?"**<br>![Each bot's talents and the role it is set to](screenshots/bot-setup.jpg) |

More things to ask:

- *Where do I hand in my finished quests?*
- *Where does Dalewind Trousers drop?*
- *What does this vendor sell?*
- *What can the mining trainer teach me at 50 to 60?*
- *What can I craft right now that still gives skill points?*
- *Which of my quests are my bots missing?*
- *How do I make my bots sell what they don't need?* (answered from a guide you write)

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

Server admins can also ask from the console or over SOAP, without a client: `.aicompanion ask <character> <style> <question>`.

<details>
<summary><b>What it can look up</b> (15 read-only tools)</summary>

| Tool | Answers |
|---|---|
| `lookup_item` | One item: stats, price, how many you own. |
| `find_items` | Items by slot, type, stat, quality or level, sorted by score for your character. |
| `compare_item` | Is this an upgrade over what you wear? |
| `item_sources` | Where an item comes from: vendors, quests, drops, crafting. |
| `loot_table` | What a creature or a dungeon's bosses drop. |
| `list_inventory` | Your bags and bank. |
| `lookup_quest` | Objectives, who gives and takes it, rewards, your progress. |
| `find_quests` | Quests you can pick up now, nearby or in a zone. |
| `lookup_npc` | An NPC's level, role and location. |
| `find_nearby` | The closest vendor, trainer, innkeeper and so on. |
| `npc_offers` | What a vendor sells and a trainer teaches, with costs. |
| `lookup_dungeon` | Group size, enemy levels, bosses, entry requirements. |
| `profession_info` | Your recipes, reagents, and what you can craft now. |
| `party_status` | Bag space, durability and quest differences of your group. |
| `read_guide` | Opens one of your own guide files. |

</details>

<details>
<summary><b>Click-to-travel</b> (optional, off by default)</summary>

Alt-click an NPC, quest, dungeon or map-location link and the server takes you there, with the playerbots in your group. Real players are never moved.

```ini
AICompanion.Travel.Enable      = 1
AICompanion.Travel.MinSecurity = 2    # game masters and above
```

This is a free teleport for everyone at or above that security level, so choose it deliberately.

Other addons can use it too:

```lua
AICompanion_CanTravel()
AICompanion_TravelTo(kind, id)          -- "npc", "quest" or "dungeon"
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

Three styles are included in [`styles/`](styles):

- `table` – for a narrow panel (about 70 characters): one short sentence, then one line per entry, link first.
- `columns` – the same idea with room for longer lines.
- `terse` – as few words as possible.

`table` came out best in a test of 124 questions for short, consistent, accurate answers.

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
| `AICompanion.Temperature` | `0.5` | Sampling temperature. |
| `AICompanion.TimeoutSeconds` | `30` | Give up on the model after this long. |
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
- **"LLM unreachable".** Test the URL from the machine or container the worldserver runs in. Inside Docker, `127.0.0.1` is the container itself. For `https://`, CMake must have printed `[mod-ai-companion] HTTPS enabled`.
- **It answers but never looks anything up.** Your model or server has no tool calling, or needs it switched on. `/ai debug` shows each lookup; none means none were made.
- **Links show as nothing.** The addon is older than the module; copy it again and restart the game.
- **To see exactly what happened**, set `AICompanion.Debug = 1` and read the server log.

</details>

## Good to know

- **Privacy.** Questions and a snapshot of the asking character go to the model endpoint you configure, and nowhere else. Run the model yourself if that must stay on your network.
- **With [mod-playerbots](https://github.com/mod-playerbots/mod-playerbots)** you also get upgrade scoring and bots that travel with you. Without it, everything else still works.
- **The model matters.** The server supplies the facts; a small model may still ignore them. Use one that handles tool calling well.
- **Young project.** Built for and used daily on one private server. No automated tests yet, so expect a rough edge or two. Bug reports are welcome.

## Credits and license

Built on [AzerothCore](https://www.azerothcore.org/). Bundles [cpp-httplib](https://github.com/yhirose/cpp-httplib) and [JSON for Modern C++](https://github.com/nlohmann/json) (both MIT). Released under the [GNU GPL v2 or later](LICENSE).

World of Warcraft is a trademark of Blizzard Entertainment. This project is not affiliated with or endorsed by Blizzard.
