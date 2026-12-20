#!/usr/bin/env python3
"""Tests for mod-ai-companion's lookup tools, run against a live worldserver.

Each case calls one tool through the console command `.aicompanion tool` (no language model is
involved) and checks the raw result. The checks only rely on data every 3.3.5a world database has.

    SOAP_AUTH=<admin account>:<password> python3 tools_test.py <online character> [soap url]

The character must be online and in the open world. Exit status is the number of failures.
"""
import base64, html, json, os, re, sys, urllib.error, urllib.request

if len(sys.argv) < 2 or "SOAP_AUTH" not in os.environ:
    sys.exit(__doc__)

CHARACTER = sys.argv[1]
SOAP_URL = sys.argv[2] if len(sys.argv) > 2 else "http://127.0.0.1:7878/"
AUTH = base64.b64encode(os.environ["SOAP_AUTH"].encode()).decode()


def console(command):
    body = ('<?xml version="1.0" encoding="utf-8"?><SOAP-ENV:Envelope '
            'xmlns:SOAP-ENV="http://schemas.xmlsoap.org/soap/envelope/" xmlns:ns1="urn:AC"><SOAP-ENV:Body>'
            '<ns1:executeCommand><command>%s</command></ns1:executeCommand></SOAP-ENV:Body></SOAP-ENV:Envelope>'
            % html.escape(command))
    request = urllib.request.Request(SOAP_URL, data=body.encode(), headers={
        "Content-Type": "text/xml", "Authorization": "Basic " + AUTH})
    try:
        with urllib.request.urlopen(request, timeout=60) as response:
            text = response.read().decode(errors="replace")
    except urllib.error.HTTPError as error:
        text = error.read().decode(errors="replace")
    return html.unescape(re.sub(r"<[^>]*>", " ", text)).strip()


def tool(tool_name, arguments):
    return console(".aicompanion tool %s %s %s" % (CHARACTER, tool_name, json.dumps(arguments)))


# (what is tested, tool, arguments, patterns that must all be found, patterns that must not be)
CASES = [
    ("item by name", "lookup_item", {"query": "Hearthstone"}, [r"item:6948\b"], []),
    ("item by id", "lookup_item", {"query": "6948"}, [r"Hearthstone"], []),
    ("unknown item says so", "lookup_item", {"query": "zzqqxx"}, [r"(?i)\bno\b"], [r"item:\d"]),
    ("items by slot", "find_items", {"slot": "head", "usable_by_player": True}, [r"item:\d+"], []),
    ("item source: vendor", "item_sources", {"query": "159"}, [r"(?i)vendor|sold"], []),
    ("item source: drop", "item_sources", {"query": "Shadowfang"}, [r"(?i)drop"], []),
    ("an item is compared with what is worn", "lookup_item", {"query": "item:9484"},
        [r"score for this character", r"verdict:"], []),
    ("the comparison tool is gone", "compare_item", {"item": "6948"}, [r"no tool named"], []),
    ("inventory lists bags", "list_inventory", {"location": "bags"}, [r"\S"], [r"not a valid"]),
    ("quest by name", "lookup_quest", {"query": "In Dreams"}, [r"quest:\d+"], []),
    ("quests in a zone", "find_quests", {"zone": "Elwynn Forest", "include_low_level": True}, [r"\S"],
        [r"No zone is called"]),
    ("unknown zone says so", "find_quests", {"zone": "Nowhereland"}, [r"No zone is called"], []),
    ("npc by name", "lookup_npc", {"query": "Thrall"}, [r"npc:4949\b"], []),
    ("npc location has coordinates", "lookup_npc", {"query": "Marshal Dughan"},
        [r"npc:240\b", r"Elwynn Forest", r"\[\[loc:12:\d+\.\d:\d+\.\d\]\]"], []),
    ("object by name, odd spelling", "lookup_object", {"query": "Jintha"}, [r"object:142180\b", r"Hinterlands"], []),
    ("object without a model is flagged", "lookup_object", {"query": "142180"}, [r"no visible model"], []),
    ("nearby vendors", "find_nearby", {"role": "vendor"}, [r"\S"], [r"not a valid"]),
    ("vendor stock", "npc_offers", {"npc": "Innkeeper Farley"}, [r"Sells \d+ items", r"item:\d+"], []),
    ("dungeon by name", "lookup_dungeon", {"name": "Deadmines"}, [r"dungeon:\d+", r"(?i)boss"], []),
    ("dungeon without the group", "lookup_dungeon", {"name": "Sunken Temple"},
        [r"group check: not included", r"entry requirements"], [r"group check \(needs"]),
    ("dungeon with the group", "lookup_dungeon", {"name": "Sunken Temple", "group_check": True},
        [r"group check \(needs", r"verdict:"], [r"group check: not included"]),
    ("several quests in one lookup", "lookup_quest", {"query": "quest:208; quest:338"},
        [r"=== quest:208 ===", r"Big Game Hunter", r"=== quest:338 ===", r"Green Hills"], []),
    ("several items, one unknown", "item_sources", {"query": "159; item:99999999"},
        [r"=== 159 ===", r"(?i)vendor|sold", r"=== item:99999999 ==="], []),
    ("quests by level", "find_quests", {"zone": "Stranglethorn Vale", "include_low_level": True,
        "sort": "lowest_level"}, [r"lowest level first"], []),
    ("quests in a level range", "find_quests", {"zone": "Stranglethorn Vale", "include_low_level": True,
        "max_level": 1}, [r"within the quest levels asked for|\b0 quests|No quest"], []),
    ("a bad sort is named", "find_quests", {"sort": "random"}, [r"Allowed: nearest"], []),
    ("no flight point without a flight master", "flight_paths", {"zone": "Elwynn Forest"}, [r"\S"], [r"Filming"]),
    ("dungeon loot", "loot_table", {"dungeon": "Deadmines"}, [r"item:\d+", r"npc:\d+"], []),
    ("creature loot", "loot_table", {"npc": "Hogger"}, [r"npc:448\b"], []),
    ("professions", "profession_info", {}, [r"\S"], [r"not a valid"]),
    ("party status", "party_status", {}, [r"\S"], [r"not a valid"]),
    ("class spells now", "class_spells", {}, [r"Class trainers teach"], []),
    ("class spells at a level", "class_spells", {"from_level": 20}, [r"Taught at level 20 to 20"], []),
    ("class spells range is ordered", "class_spells", {"from_level": 30, "to_level": 10},
        [r"Taught at level 10 to 30"], []),
    ("flight points in a neutral town", "flight_paths", {"zone": "Stranglethorn Vale"},
        [r"Booty Bay", r"known|NOT discovered"], []),
    ("flight points near the player", "flight_paths", {}, [r"\S"], [r"not a valid"]),
    ("a scripted boss is placed in its dungeon", "lookup_npc", {"query": "Nekrum Gutchewer"},
        [r"found in Zul'Farrak \(inside the dungeon"], [r"no fixed spawn"]),
    ("a boss with a spawn point keeps it", "lookup_npc", {"query": "Sergeant Bly"}, [r"found in Zul'Farrak"],
        [r"inside the dungeon; a boss that appears"]),
    ("a quest drop from a scripted boss names the dungeon", "lookup_quest", {"query": "quest:2991"},
        [r"Nekrum Gutchewer, level 45 elite, Zul'Farrak"], []),
    ("a quest and its item share a name", "lookup_quest", {"query": "Divino-matic Rod"},
        [r"quest:2768", r"item:8548 Divino-matic Rod"], []),
    ("a boat to a town", "flight_paths", {"to": "Ratchet"},
        [r"Boats and zeppelins that stop at", r"Booty Bay", r"Ratchet"], [r"Orgrimmar"]),
    ("boats of a zone", "flight_paths", {"zone": "Wetlands"}, [r"Boats and zeppelins that stop in this zone"], []),
    ("reputation list", "reputation", {}, [r"reputations \(\d+ factions"], []),
    ("reputation with a faction", "reputation", {"faction": "Argent Dawn"},
        [r"Argent Dawn: the character is \w+ -?\d+/\d+", r"quests reward standing"], []),
    ("unknown faction says so", "reputation", {"faction": "zzqqxx"}, [r"No faction"], []),
    ("herbs in a zone", "gathering_spots", {"zone": "Elwynn Forest", "kind": "herbs"},
        [r"Peacebloom", r"needs skill \d+", r"\d+ spawn points"], [r"Mining \("]),
    ("ore in a zone", "gathering_spots", {"zone": "Elwynn Forest", "kind": "ore"}, [r"Copper Vein"],
        [r"Herbalism \("]),
    ("fishing level", "gathering_spots", {"zone": "Stranglethorn Vale", "kind": "fishing"}, [r"Fishing \("], []),
    ("bad gathering kind says so", "gathering_spots", {"zone": "Elwynn Forest", "kind": "gems"},
        [r"Allowed: herbs, ore, fishing"], []),
    ("rares in a zone", "zone_creatures", {"zone": "Elwynn Forest", "rare": True}, [r"npc:\d+", r"(?i)rare"], []),
    ("quest chain has numbered stages", "quest_chain", {"query": "The Defias Brotherhood"},
        [r"linked stages", r"(?m)^1\. quest:\d+", r"(?m)^2\. quest:\d+"], []),
    ("quest chain, unknown quest", "quest_chain", {"query": "zzqqxx"}, [r"No quest name contains"], []),
    ("zone creatures by level", "zone_creatures", {"zone": "Elwynn Forest", "min_level": 5, "max_level": 10},
        [r"npc:\d+", r"level \d+", r"spawn points"], []),
    ("tameable creatures show the pet family", "zone_creatures", {"zone": "Elwynn Forest", "tameable": True},
        [r"tameable", r"(?i)wolf|boar|bear|spider"], []),
    ("zone overview", "zone_info", {"zone": "Westfall"}, [r"Westfall: levels \d+ to \d+", r"Flight points"], []),
    ("zones for a level", "zone_info", {"level": 35}, [r"Zones with areas around level 35", r"levels \d+ to \d+"],
        []),
    ("spell by name", "lookup_spell", {"query": "Fireball"}, [r"spell:\d+ Fireball", r"Mage trainer spell"], []),
    ("a talent is called a talent", "lookup_spell", {"query": "Mortal Strike"}, [r"Warrior talent"], []),
    ("unknown spell says so", "lookup_spell", {"query": "zzqqxx"}, [r"No class spell or talent"], []),
    ("fishing lists catches", "gathering_spots", {"zone": "Elwynn Forest", "kind": "fishing"}, [r"item:\d+"], []),
    ("a riding rank is found at its trainers", "lookup_spell", {"query": "Artisan Riding"},
        [r"Artisan Riding", r"costs \d+g", r"requires level \d+", r"npc:\d+"], [r"^No class spell or talent is called .*\.$"]),
    ("talents list the trees and the points", "talents", {}, [r"Talent points spent:", r"Unspent points: \d+"], []),
    ("the quest log by distance", "find_quests", {"in_log": True}, [r"quest log|quest:\d+"], [r"has no argument"]),
    ("a crafted item lists what it takes", "item_sources", {"query": "Mooncloth Bag"},
        [r"Created by", r"it takes \d+ item:\d+"], []),
    ("a named dungeon is found whatever the level", "lookup_dungeon", {"name": "Deadmines", "level": 60},
        [r"Deadmines"], [r"No dungeon or raid matches"]),
    ("a level without new spells names the next one", "class_spells",
        {"class": "mage", "min_level": 21, "max_level": 21}, [r"nothing new at these levels", r"level 22"], []),
    ("a zone search with none there widens", "find_nearby",
        {"role": "class trainer", "name": "warlock", "zone": "Darnassus"},
        [r"No matching NPC stands in Darnassus"], []),
    ("an old raid is 40 players", "lookup_dungeon", {"name": "Molten Core"}, [r"raid, 40 players"], [r"raid, 10 players"]),
    ("an entrance in a zone without a map is placed in the zone around it", "lookup_dungeon",
        {"name": "Sunken Temple"}, [r"entrance: Swamp of Sorrows \(The Temple of Atal'Hakkar\) \[\[loc:"], []),
    ("water is anything to drink, the best for the level", "find_nearby", {"sells": "water"},
        [r"sells item:\d+ .* \(requires level (3|4)\d\)"], [r"Refreshing Spring Water"]),
    ("a mount is not Mountain Silversage", "find_nearby", {"sells": "mount"}, [], [r"Silversage"]),
    ("a retired item is not offered", "lookup_item", {"query": "Thunderfury"}, [r"item:19019"], [r"DEPRECATED"]),
    ("another continent gets one route in steps", "flight_paths", {"to": "Ironforge"},
        [r"- from \S[^\n]* to Theramore", r"The Lady Mehley"], [r"The Maiden's Fancy"]),
    ("a route over two crossings", "flight_paths", {"to": "Valiance Keep"},
        [r"2 crossings", r"- from Menethil Harbor[^\n]* to Stormwind"], []),
    ("flight points still to discover come first", "flight_paths", {},
        [r"not discovered yet first"], [r"Quest - "]),
    ("professions are professions", "profession_info", {}, [r"First Aid"], [r"Racial", r"Riding"]),
    ("reputations are listed by closeness to the next rank", "reputation", {},
        [r"closest to its next rank first", r"points to (Friendly|Honored|Revered|Exalted)"], []),
    ("the quest log says what can be handed in", "find_quests", {"in_log": True},
        [r"Verdict \(worked out by the server\): (none|\d+) of the \d+ quests"], []),
    ("a zone with nothing to take counts the reasons", "find_quests", {"zone": "Nagrand"},
        [r"Verdict \(worked out by the server\): none of the \d+ quests", r"need a higher level \(the lowest needs level \d+\)"], []),
    ("a route says whether each leg can be flown", "flight_paths", {"to": "Ironforge"},
        [r"- from \S[^\n]* to Theramore[^\n]*: (fly|on foot)", r"- from Theramore: take the boat or zeppelin The Lady Mehley"], []),
    ("a mapless zone name is found as the part of its zone", "zone_info", {"zone": "Caverns of Time"},
        [r"Caverns of Time is a part of Tanaris"], []),
    ("gathering says when the skill is missing", "gathering_spots", {"kind": "fishing"},
        [r"Fishing"], []),
    ("made-up argument is refused", "lookup_item", {"query": "Hearthstone", "colour": "blue"},
        [r"has no argument", r"Nothing was looked up"], []),
    ("value outside the list is refused", "find_nearby", {"role": "wizard"}, [r"Allowed:"], []),
    ("unknown tool says so", "no_such_tool", {}, [r"There is no tool named"], []),
]


def main():
    probe = console(".aicompanion selftest")
    print("self-test:", probe.splitlines()[-1] if probe else "(no reply)")
    failures = 0 if "checks passed" in probe and "FAILED" not in probe else 1
    for what, name, arguments, wanted, unwanted in CASES:
        result = tool(name, arguments)
        problems = [p for p in wanted if not re.search(p, result)]
        problems += ["unexpected " + p for p in unwanted if re.search(p, result)]
        if "is not online" in result:
            sys.exit("%s is not online; log the character in first." % CHARACTER)
        print("%-4s %s" % ("ok" if not problems else "FAIL", what))
        if problems:
            failures += 1
            print("       missing:", "; ".join(problems))
            print("       result :", result[:300].replace("\n", " | "))
    print("%d of %d cases passed" % (len(CASES) - failures, len(CASES)))
    return failures


if __name__ == "__main__":
    sys.exit(main())
