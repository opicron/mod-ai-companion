-- AI Companion: UI for the server-side mod-ai-companion module.
--
-- All game logic and the LLM call live on the server. This addon only sends
-- the player's question and renders the streamed answer.
--
-- Protocol: addon messages, prefix "AICMP", whispered to oneself. The messages of both directions, the escapes in
-- their text and the forms of the links the server makes (\L...\E) are described in one place, the server module's
-- AICompanionProtocol.h.

local PREFIX = "AICMP"
-- 2: styled parts and money (see BuildLink); 3: place links may carry a label; 4: object links may carry the
-- gathering skill a node needs, dungeon links the Dungeon Finder's levels; 5: NPC links may carry how the NPC
-- stands to the player, quest links the level the quest is taken from and how far the player is with it; 6: the link
-- of a place a walk leads to may carry how far that walk is; 7: HELLO says which form of answer the player chose; 8: a
-- profession is a link, which carries the player's skill in it; 9: the links of recipes, enchants and crafted items
-- carry the profession and skill they take, for the tooltip, and the text leaves it out; 10: the links of crafted items
-- carry their ingredients too
local PROTOCOL = 10
local CHUNK_BYTES = 200        -- request text per addon message
local MAX_REQUEST_BYTES = 950  -- server default limit is 1000
local MAX_ENTRIES = 60         -- transcript blocks kept
local SPLIT_AT = 1000          -- start a new text block past this many bytes
local RESPONSE_TIMEOUT = 45    -- seconds without any server message; a working server sends K every 15 s
local HANDSHAKE_TIMEOUT = 5    -- same, when the server never answered HELLO

-- Player settings, kept in AICompanionDB. Opacity and scale are percentages
-- so every setting is a whole number a slider can step through.
local DEFAULTS = {
    width = 440,
    height = 380,
    font = 2,          -- index into FONTS: Friz Quadrata
    fontSize = 12,
    alpha = 85,        -- background opacity
    scale = 100,
    scrollStep = 40,   -- pixels per scrollbar arrow click or wheel notch
    paragraphGap = 2,  -- pixels a run of empty lines in an answer takes
    rowGap = 2,        -- pixels between one row and the next
    keepTranscript = true,
}

local FONTS = {
    { name = "Arial Narrow", path = "Fonts\\ARIALN.TTF" },
    { name = "Friz Quadrata", path = "Fonts\\FRIZQT__.TTF" },
    { name = "Morpheus", path = "Fonts\\MORPHEUS.TTF" },
    { name = "Skurri", path = "Fonts\\SKURRI.TTF" },
}

-- Set at login, once the saved variables are loaded.
local db = DEFAULTS

local function ApplyFont(target)
    target:SetFont((FONTS[db.font] or FONTS[1]).path, db.fontSize)
end
local ENTRY_GAP = 8            -- pixels between transcript entries
local INPUT_HISTORY = 30       -- questions the input box remembers for the up and down keys
local HISTORY_RING = 200       -- size of the box's own history ring (see where it is set up)
local HISTORY_END = "\226\128\139"  -- a zero-width space: the marker between newest and oldest

-- Text without a colour of its own: a soft grey, between the white of a common item's name and the dim grey of
-- COLOR_NOTE. Red, green, blue, each 0 to 1.
local TEXT_COLOR = { 0.82, 0.82, 0.82 }
local COLOR_YOU = "|cff7fbfff"
local COLOR_AI = "|cffffd100"
local COLOR_NOTE = "|cff999999"
local COLOR_ERROR = "|cffff5555"
local COLOR_NPC = "|cff66ccff"
local COLOR_QUEST = "|cffffff00"
local COLOR_DUNGEON = "|cffff9933"
local COLOR_PLACE = "|cff66ff99"
local COLOR_MEMBER = "|cffffe566"
local COLOR_OBJECT = "|cffd9b3ff"
local COLOR_SPELL = "|cff71d5ff"
local COLOR_SKILL = "|cffffffff"   -- a profession, learned or not: the tooltip says which
-- Styled parts of a row the server wrote: what a thing is and where (dim), and verdicts.
local STYLE_COLORS = {
    d = "|cff9d9d9d",
    g = "|cff40d040",
    w = "|cffffd100",
    b = "|cffff4040",
}

-- What an NPC's and a quest's link say of the player: the word the server sent, as a tooltip line and its colour.
-- A word that is not listed adds no line.
local REACTION_LINES = {
    hostile = { "Hostile to you", 1, 0.25, 0.25 },
    unfriendly = { "Unfriendly to you", 1, 0.5, 0.25 },
    neutral = { "Neutral to you", 1, 1, 0 },
    friendly = { "Friendly to you", 0.25, 0.82, 0.25 },
}
local QUEST_STATUS_LINES = {
    active = { "In progress", 1, 0.82, 0 },
    ready = { "Ready to hand in", 0.25, 0.82, 0.25 },
    failed = { "Failed", 1, 0.25, 0.25 },
    done = { "Completed", 0.25, 0.82, 0.25 },
}

-- Shown between a transcript kept from an earlier session and what follows.
local SESSION_DIVIDER = "--- earlier session above: not remembered by the AI ---"

local QUALITY_COLORS = {
    [0] = "|cff9d9d9d", [1] = "|cffffffff", [2] = "|cff1eff00", [3] = "|cff0070dd",
    [4] = "|cffa335ee", [5] = "|cffff8000", [6] = "|cffe6cc80", [7] = "|cffe6cc80",
}

local state = {
    ready = false,      -- server answered the handshake
    off = nil,          -- reason the server gave for being unavailable
    nextId = 0,
    activeId = nil,     -- request currently streaming
    lastActivity = 0,
    entries = {},       -- { prefix = "...", text = "..." }; text is display-ready
    travel = false,     -- server lets this player Alt-click links to travel
}

-- NPC links have no native tooltip; what the server told us about each is kept here.
local npcInfo = {}
-- Same for dungeon and raid links.
local dungeonInfo = {}
-- Group member links, by character name, and zone names of location links, by zone id.
local memberInfo = {}
local placeNames = {}
-- Where the thing behind a link stands, when the server sent that with the row: link key
-- ("aicnpc:5411", "quest:2605") -> { zone, x, y, distance, area }. A click sets the waypoint from it.
local wayInfo = {}
-- The same of the kept transcript, until the server has said whether its conversation still goes on.
local keptWays
-- The server writes a waypoint right after the link of the thing it belongs to. lastWayKey is that
-- link on the line being decoded. (A server before that wrote the waypoint in front: pendingWay
-- then waits for the next link.) trimNext: the spaces after a hidden waypoint are still to be
-- skipped. A line can arrive in two messages, so these outlive one call.
local pendingWay, trimNext, lastWayKey
-- Game object links, by object id.
local objectInfo = {}
-- Quest links, by quest id: what the client's own quest tooltip does not say.
local questInfo = {}
-- Profession links, by skill id: { name, kind, rank, max, title }; rank, max and title are the player's own.
local skillInfo = {}
-- What a profession makes, by link ("item:4390", "spell:20034"): the profession and the skill it takes, "Engineering 175",
-- and for an item its ingredients behind a "^", "3859x1,10505x2".
local recipeInfo = {}

local frame, scroll, child, input, button, measure, statusLine
local blocks = {}
-- "AI:" labels beside answers, one per answer shown.
local labels = {}
local AI_LABEL = COLOR_AI .. "AI:|r"
local needsScroll = false
-- Set when an answer has grown: its text comes in many small messages, several in one frame, and is laid out once a
-- frame.
local needsLayout = false
-- True while the view should follow new text. Scrolling up to read turns it
-- off; scrolling back to the end, or asking something, turns it on again.
local stickToEnd = true
-- Set from a layout change until the scroll position has been brought up to
-- date, so the scroll events that causes are not mistaken for the player.
local layoutPending = false
-- The scroll range needs a frame or two to settle after a layout change, and
-- longer when the panel has just been opened; the position is applied on each.
local settleFrames = 0
-- Where to put the view once things have settled, when it is not following
-- the end: the position the panel was closed at.
local restoreOffset
-- Button that jumps to the end; only visible while scrolled up.
local jumpButton

local function UpdateJumpButton()
    if jumpButton then
        if stickToEnd then
            jumpButton:Hide()
        else
            jumpButton:Show()
        end
    end
end
local needsLinkRefresh = false

----------------------------------------------------------------------
-- Text decoding
----------------------------------------------------------------------

-- Plain text must not be able to inject colour codes, textures or links.
local function Sanitize(text)
    return (text:gsub("|", "||"))
end

-- The client only knows items it has seen. Showing an unknown item in a
-- tooltip is what makes it ask the server, so a hidden tooltip does that as
-- soon as a link arrives and the data is there by the time the player hovers.
local scanTip
local function RequestItem(id)
    if GetItemInfo(id) then
        return
    end
    if not scanTip then
        scanTip = CreateFrame("GameTooltip", "AICompanionScanTip", nil, "GameTooltipTemplate")
    end
    scanTip:SetOwner(UIParent, "ANCHOR_NONE")
    scanTip:SetHyperlink("item:" .. id)
    scanTip:Hide()
end

-- How far a walk leads to a place ("372 yd SE"), as the end of that place's link, for its tooltip. It rides in the link
-- and is not kept by place: another link to the same place on the line above says nothing of that walk.
local function WalkPart(distance)
    return distance and distance ~= "" and ":" .. distance:gsub("[|:_]", ""):gsub(" ", "_") or ""
end

local function BuildLinkText(token)
    local kind, body = token:sub(1, 1), token:sub(2)
    if kind == "i" then
        -- What makes it comes last (protocol 9), with the ingredients (protocol 10); an older server sends three fields.
        local id, quality, name, made = body:match("^(%d+)%^(%d+)%^([^%^]*)%^?(.*)$")
        if id then
            RequestItem(id)
            recipeInfo["item:" .. id] = made ~= "" and made or nil
            return (QUALITY_COLORS[tonumber(quality)] or QUALITY_COLORS[1]) .. "|Hitem:" .. id
                .. ":0:0:0:0:0:0:0:" .. UnitLevel("player") .. "|h[" .. Sanitize(name) .. "]|h|r"
        end
    elseif kind == "q" then
        -- What the quest asks and how far the player is come last (protocol 5); an older server sends three fields.
        local id, level, title, required, status = body:match("^(%d+)%^(%-?%d+)%^([^%^]*)%^?(%d*)%^?(.*)$")
        if id then
            questInfo[id] = { required = required, status = status }
            return COLOR_QUEST .. "|Hquest:" .. id .. ":" .. level .. "|h[" .. Sanitize(title) .. "]|h|r"
        end
    elseif kind == "n" then
        -- How the NPC stands to the player comes last (protocol 5); an older server sends five fields.
        local id, name, subname, level, location, reaction =
            body:match("^(%d+)%^([^%^]*)%^([^%^]*)%^([^%^]*)%^([^%^]*)%^?(.*)$")
        if id then
            npcInfo[id] = { name = name, subname = subname, level = level, location = location, reaction = reaction }
            return COLOR_NPC .. "|Haicnpc:" .. id .. "|h[" .. Sanitize(name) .. "]|h|r"
        end
    elseif kind == "m" then
        -- A character, usually a group member; the tooltip data travels with the link.
        local name, level, class, spec, itemLevel, status =
            body:match("^([^%^]*)%^(%d*)%^([^%^]*)%^([^%^]*)%^([^%^]*)%^(.*)$")
        if name and name ~= "" then
            memberInfo[name] = { level = level, class = class, spec = spec, itemLevel = itemLevel, status = status }
            return COLOR_MEMBER .. "|Haicmem:" .. name .. "|h[" .. Sanitize(name) .. "]|h|r"
        end
    elseif kind == "t" then
        -- A styled part of a row: plain words in a colour that says what kind of fact they are.
        local style, text = body:match("^(%a)%^(.*)$")
        if style then
            return (STYLE_COLORS[style] or COLOR_NOTE) .. Sanitize(text) .. "|r"
        end
    elseif kind == "$" then
        -- An amount of money in copper, drawn as coins.
        local copper = tonumber(body)
        if copper then
            if GetCoinTextureString then
                return GetCoinTextureString(copper, 0)
            end
            local gold, silver = math.floor(copper / 10000), math.floor(copper % 10000 / 100)
            return (gold > 0 and gold .. "g " or "") .. (silver > 0 and silver .. "s " or "") .. (copper % 100) .. "c"
        end
    elseif kind == "s" then
        -- A spell: the client knows it, so its own link and tooltip are used.
        -- The skill a recipe or an enchant takes comes last (protocol 9); an older server sends two fields.
        local id, name, needs = body:match("^(%d+)%^([^%^]*)%^?(.*)$")
        if id then
            recipeInfo["spell:" .. id] = needs ~= "" and needs or nil
            return COLOR_SPELL .. "|Hspell:" .. id .. "|h[" .. Sanitize(name) .. "]|h|r"
        end
    elseif kind == "k" then
        -- A profession, with what the player has in it (protocol 8): 0 of 0 is not learned.
        local id, name, group, rank, max, title = body:match("^(%d+)%^([^%^]*)%^?(%a*)%^?(%d*)%^?(%d*)%^?(.*)$")
        if id then
            skillInfo[id] = { name = name, kind = group, rank = tonumber(rank), max = tonumber(max), title = title }
            return COLOR_SKILL .. "|Haicskl:" .. id .. "|h[" .. Sanitize(name) .. "]|h|r"
        end
    elseif kind == "o" then
        -- A game object: an altar, a chest, a spot to use an item at. A herb or ore node also says
        -- the skill it needs (protocol 4); an older server sends three fields.
        local id, name, location, skill = body:match("^(%d+)%^([^%^]*)%^([^%^]*)%^?(.*)$")
        if id then
            objectInfo[id] = { name = name, location = location, skill = skill }
            return COLOR_OBJECT .. "|Haicobj:" .. id .. "|h[" .. Sanitize(name) .. "]|h|r"
        end
    elseif kind == "p" then
        -- A place on a zone map. Everything the click needs is in the link itself.
        -- How far the walk is that leads there comes last (protocol 6); an older server sends five fields.
        local zone, x, y, name, label, walk =
            body:match("^(%d+)%^([%d%.]+)%^([%d%.]+)%^([^%^]*)%^?([^%^]*)%^?(.*)$")
        if zone then
            -- A row gives the place a name to show; otherwise only the coordinates are shown, to
            -- keep lines short. The zone and the coordinates are in the tooltip either way.
            placeNames[zone] = name
            local distance, area = label:match("^>([^;]*);?(.*)$")
            if distance then
                -- A waypoint: where the thing in the link before it stands. It is not shown: it
                -- becomes what a click on that link does, and part of the link's tooltip.
                local way = { zone = zone, x = x, y = y, distance = distance, area = area }
                if lastWayKey then
                    wayInfo[lastWayKey] = way
                else
                    pendingWay = way
                end
                trimNext = true
                return ""
            end
            local text = label ~= "" and Sanitize(label) or (x .. ", " .. y)
            -- The label rides in the link as the waypoint's title. Link data stays one word: the spaces come back on
            -- the click.
            local title = label:gsub("[|:_]", ""):gsub(" ", "_")
            return COLOR_PLACE .. "|Haicloc:" .. zone .. ":" .. x .. ":" .. y .. ":" .. title .. WalkPart(walk) .. "|h["
                .. text .. "]|h|r"
        end
    elseif kind == "d" then
        -- The Dungeon Finder's levels come last (protocol 4); an older server sends four fields.
        local id, name, kindText, entrance, levels = body:match("^(%d+)%^([^%^]*)%^([^%^]*)%^([^%^]*)%^?(.*)$")
        if id then
            dungeonInfo[id] = { name = name, kind = kindText, entrance = entrance, levels = levels }
            return COLOR_DUNGEON .. "|Haicdgn:" .. id .. "|h[" .. Sanitize(name) .. "]|h|r"
        end
    end
    return ""
end

local WAY_KEYS = { n = "aicnpc:", o = "aicobj:", d = "aicdgn:", q = "quest:" }

-- A waypoint that found no link to belong to on its line is shown as a place link of its own.
local function LooseWaypoint()
    local way = pendingWay
    pendingWay, trimNext = nil, nil
    if not way or (tonumber(way.x) == 0 and tonumber(way.y) == 0) then
        return ""
    end
    return "  " .. COLOR_PLACE .. "|Haicloc:" .. way.zone .. ":" .. way.x .. ":" .. way.y .. ":"
        .. WalkPart(way.distance) .. "|h[" .. (way.area ~= "" and Sanitize(way.area) or "map") .. "]|h|r"
end

local function BuildLink(token)
    local text = BuildLinkText(token)
    local prefix = WAY_KEYS[token:sub(1, 1)]
    local id = token:sub(2):match("^(%d+)")
    if prefix and id and text ~= "" then
        lastWayKey = prefix .. id
        if pendingWay then
            wayInfo[lastWayKey] = pendingWay
            pendingWay = nil
        end
    end
    if text ~= "" then
        trimNext = nil
    end
    return text
end

-- Turns wire text into display text. Links never span two messages, so each
-- message decodes on its own.
local function Decode(wire)
    local out = {}
    local position = 1
    -- Plain text; the spaces that stood between a hidden waypoint and what follows it are skipped.
    local function plain(text)
        if trimNext and text ~= "" then
            text = text:gsub("^ +", "")
            if text ~= "" then
                trimNext = nil
            end
        end
        table.insert(out, Sanitize(text))
    end
    while true do
        local slash = wire:find("\\", position, true)
        if not slash then
            plain(wire:sub(position))
            break
        end
        plain(wire:sub(position, slash - 1))
        local code = wire:sub(slash + 1, slash + 1)
        position = slash + 2
        if code == "n" then
            table.insert(out, LooseWaypoint())
            table.insert(out, "\n")
            lastWayKey = nil
        elseif code == "\\" then
            table.insert(out, "\\")
        elseif code == "L" then
            local stop = wire:find("\\E", position, true)
            if not stop then
                break
            end
            table.insert(out, BuildLink(wire:sub(position, stop - 1)))
            position = stop + 2
        end
    end
    return table.concat(out)
end

----------------------------------------------------------------------
-- Links
----------------------------------------------------------------------

-- Item link under the cursor whose data has not arrived yet, and the frame it belongs to.
local pendingLink, pendingOwner
-- The item that is waited for when it is not the link's own: an ingredient (AddRecipeLine).
local pendingItem

-- Item link the tooltip is showing, for the shift-compare tooltips, and whether they are up.
local hoverOwner, comparing
-- When the view last scrolled. A link that slides under a resting cursor is
-- not being pointed at, so no tooltip opens until the scrolling has stopped.
local lastScrollTime = 0
-- The link under the cursor, and the one to show again once scrolling stops:
-- { owner = block, link = "..." }.
local hoverLink
local resumeHover

local function HideCompare()
    comparing = false
    for i = 1, 3 do
        local shopping = _G["ShoppingTooltip" .. i]
        if shopping then
            shopping:Hide()
        end
    end
end

-- Same as Blizzard's bag and item-ref tooltips: hold the compare modifier
-- (Shift by default) to see the equipped item next to the hovered one.
local function UpdateCompare()
    if not hoverOwner or not GameTooltip:IsOwned(hoverOwner) or not GameTooltip:GetItem() then
        if comparing then
            HideCompare()
        end
        return
    end
    local want = IsModifiedClick("COMPAREITEMS")
    if want and not comparing then
        comparing = true
        GameTooltip_ShowCompareItem(GameTooltip)
    elseif not want and comparing then
        HideCompare()
    end
end

-- Link tooltips sit diagonally off the cursor, about 1 cm away: above-left by
-- default, below-right when above-left would run off the screen. Placed by
-- hand each frame instead of ANCHOR_CURSOR, whose clamping at the screen edge
-- slides the tooltip over the text being pointed at.
local TOOLTIP_GAP_PIXELS = 38 -- 1 cm at 96 dpi

local function CursorGap()
    local physHeight = tonumber((GetCVar("gxResolution") or ""):match("%d+x(%d+)"))
    local uiHeight = GetScreenHeight() * UIParent:GetEffectiveScale()
    if not physHeight or physHeight <= 0 then
        physHeight = uiHeight
    end
    return TOOLTIP_GAP_PIXELS * uiHeight / physHeight
end

local function PlaceLinkTooltip()
    local tip = GameTooltip
    local scale = tip:GetEffectiveScale()
    local x, y = GetCursorPosition()
    x, y = x / scale, y / scale
    local gap = CursorGap() / scale
    local uiScale = UIParent:GetEffectiveScale() / scale
    local screenW, screenH = GetScreenWidth() * uiScale, GetScreenHeight() * uiScale
    local w, h = tip:GetWidth(), tip:GetHeight()
    -- How far each placement would stick out past the screen edges.
    local overAboveLeft = math.max(0, w + gap - x) + math.max(0, y + gap + h - screenH)
    local overBelowRight = math.max(0, x + gap + w - screenW) + math.max(0, h + gap - y)
    local left, bottom
    if overAboveLeft <= overBelowRight then
        left, bottom = x - gap - w, y + gap
    else
        left, bottom = x + gap, y - gap - h
    end
    -- A corner that fits neither way is pushed in along one edge only, so the
    -- other edge still keeps the gap and the cursor stays uncovered.
    left = math.min(math.max(left, 0), math.max(screenW - w, 0))
    bottom = math.min(math.max(bottom, 0), math.max(screenH - h, 0))
    tip:ClearAllPoints()
    -- Offsets are in the tooltip's own scale, the units used throughout here.
    tip:SetPoint("BOTTOMLEFT", UIParent, "BOTTOMLEFT", left, bottom)
end

----------------------------------------------------------------------
-- Waypoints
----------------------------------------------------------------------

-- The addon that can show a waypoint arrow: Zygor Guides Viewer first, then TomTom.
local function WaypointAddon()
    local zygor = ZygorGuidesViewer
    if type(zygor) == "table" and type(zygor.Pointer) == "table" and zygor.Pointer.SetWaypoint then
        return "Zygor"
    end
    if type(TomTom) == "table" and TomTom.AddZWaypoint then
        return "TomTom"
    end
end

-- Continent and zone number of a zone, as the world map counts them, from the zone's name.
local function FindMapZone(name)
    if not name or name == "" then
        return
    end
    for continent = 1, select("#", GetMapContinents()) do
        local zones = { GetMapZones(continent) }
        for zone = 1, #zones do
            if zones[zone] == name then
                return continent, zone
            end
        end
    end
end

local function WaypointMessage(text)
    DEFAULT_CHAT_FRAME:AddMessage("|cff88ccffAI Companion:|r " .. text)
end

-- Points the arrow of Zygor or TomTom at a place: x, y are zone-map percent (0-100).
local function SetWaypoint(zoneId, x, y, title)
    local addon = WaypointAddon()
    if not addon then
        WaypointMessage("A waypoint needs Zygor Guides Viewer or TomTom.")
        return
    end
    local zoneName = placeNames[zoneId]
    local continent, zone = FindMapZone(zoneName)
    x, y = tonumber(x), tonumber(y)
    if not continent or not x or not y then
        WaypointMessage("No world map found for " .. (zoneName or "that place") .. ".")
        return
    end
    if not title or title == "" then
        title = ("%s %.1f, %.1f"):format(zoneName, x, y)
    end
    local ok, result
    if addon == "Zygor" then
        -- The same kind of waypoint Zygor makes for a click on the world map: it replaces the
        -- previous one of that kind and goes away on arrival. Fractions, so 0.8 is not read as 80.
        local pointer = ZygorGuidesViewer.Pointer
        ok, result = pcall(function()
            if pointer.ClearWaypoints then
                pointer:ClearWaypoints("manual")
            end
            return pointer:SetWaypoint(continent, zone, x / 100, y / 100,
                { title = title, type = "manual", clearonarrival = true, overworld = true, onminimap = "always" })
        end)
    else
        ok, result = pcall(function()
            return TomTom:AddZWaypoint(continent, zone, x, y, title)
        end)
    end
    if not ok then
        WaypointMessage(addon .. " could not set the waypoint: " .. tostring(result))
    elseif not result then
        WaypointMessage(addon .. " could not set a waypoint in " .. zoneName .. ".")
    end
end

-- The kind and id of a link that stands for something with a place, and what the server said
-- about where it is, if it came with a row.
local function WayFor(link)
    local kind, id = "npc", link:match("^aicnpc:(%d+)")
    if not id then
        kind, id = "object", link:match("^aicobj:(%d+)")
    end
    if not id then
        kind, id = "dungeon", link:match("^aicdgn:(%d+)")
    end
    if not id then
        kind, id = "quest", link:match("^quest:(%d+)")
    end
    if not id then
        return
    end
    local prefix = kind == "npc" and "aicnpc:" or kind == "object" and "aicobj:" or kind == "dungeon" and "aicdgn:"
        or "quest:"
    return kind, id, wayInfo[prefix .. id]
end

-- The lines a link's tooltip gets from us: the level a quest is taken from and how far the player is
-- with it, then what a click does: how far the thing is and where (when the server sent that with the
-- row), "Click for a waypoint", "Alt-click to travel there". Returns the text of the first line added,
-- or nil.
local function AddClickLines(link, travel)
    local first
    local function add(text, r, g, b)
        GameTooltip:AddLine(text, r, g, b)
        first = first or text
    end
    local wayKind, wayId, way = WayFor(link)
    local quest = wayKind == "quest" and questInfo[wayId]
    if quest then
        -- The quest's own level, which the client shows by the colour of the name alone. (-1: it goes with the player's.)
        local level = tonumber(link:match("^quest:%d+:(%-?%d+)"))
        if level and level > 0 then
            add("Level " .. level, 1, 0.82, 0)
        end
        if (tonumber(quest.required) or 0) > 1 then
            add("Requires level " .. quest.required, 1, 1, 1)
        end
        local status = QUEST_STATUS_LINES[quest.status or ""]
        if status then
            add(unpack(status))
        end
    end
    if way then
        local yards, direction = way.distance:match("^(%d+) yd ?(.*)$")
        if yards then
            add(yards .. " yards " .. direction, 1, 1, 1)
        end
        local onMap = tonumber(way.x) ~= 0 or tonumber(way.y) ~= 0
        -- An NPC's or an object's own tooltip already names the place.
        if wayKind == "quest" or wayKind == "dungeon" then
            local place = placeNames[way.zone] or ""
            if way.area ~= "" then
                place = place ~= "" and (way.area .. ", " .. place) or way.area
            end
            if onMap then
                place = place .. " (" .. way.x .. ", " .. way.y .. ")"
            end
            if place ~= "" then
                add(place, 0.7, 0.7, 0.7)
            end
        end
        if onMap and WaypointAddon() then
            add("Click for a waypoint", 0.5, 1, 0.5)
        end
    elseif wayKind and state.way and WaypointAddon() then
        add("Click for a waypoint", 0.5, 1, 0.5)
    end
    if travel then
        add("Alt-click to travel there", 0.5, 1, 0.5)
    end
    return first
end

-- The player's skill in a profession and its cap. The client knows them as they are now, but lists nothing under a
-- heading that is closed in the Skills window (and names them in its own language): then it is what the server sent
-- with the link, 0 for a profession that is not learned. Nil when neither says it.
local function OwnSkill(info)
    for i = 1, GetNumSkillLines() do
        local name, isHeader, _, rank, _, _, max = GetSkillLineInfo(i)
        if name == info.name and not isHeader then
            return rank, max
        end
    end
    return info.rank, info.max
end

-- What a recipe, an enchant or a crafted item takes, under the client's own tooltip: that one says the skill of a recipe
-- item only, and the ingredients of an enchant. Those of an item with how many are in the bags, counted now. An
-- ingredient the client has no name for yet is asked for, and the tooltip drawn again when it is there.
local function AddRecipeLine(self, link)
    local kind, id = link:match("^(%a+):(%d+)")
    local made, takes = (kind and recipeInfo[kind .. ":" .. id] or ""):match("^([^%^]*)%^?(.*)$")
    local profession, skill = made:match("^(.+) (%d+)$")
    if not profession then
        return
    end
    GameTooltip:AddLine((kind == "item" and "Made with " or "Requires ") .. profession .. " (" .. skill .. ")", 1, 1, 1)
    for item, count in takes:gmatch("(%d+)x(%d+)") do
        local name, have = GetItemInfo(item), GetItemCount(item)
        if not name then
            RequestItem(item)
            pendingLink, pendingOwner, pendingItem = link, self, item
        end
        local shade = have >= tonumber(count) and 1 or 0.6
        GameTooltip:AddLine(count .. " " .. (name or "...") .. " (you have " .. have .. ")", shade, shade, shade)
    end
end

-- Lines to put back on a quest tooltip once the client has filled it: { owner, link, travel, first, at }.
local lateLines

local function OnLinkEnter(self, link)
    if GetTime() - lastScrollTime < 0.3 then
        -- Not shown while the text is moving, but remembered: the client reports
        -- entering a link only once, so dropping this would leave the link dead
        -- until the cursor left it and came back.
        resumeHover = { owner = self, link = link }
        return
    end
    pendingLink, pendingOwner, pendingItem = nil, nil, nil
    hoverOwner = self
    hoverLink = link
    HideCompare()
    GameTooltip:SetOwner(self, "ANCHOR_NONE")
    local npcId = link:match("^aicnpc:(%d+)")
    local dungeonId = link:match("^aicdgn:(%d+)")
    local placeZoneId, placeX, placeY, placeWalk = link:match("^aicloc:(%d+):([%d%.]+):([%d%.]+):?[^:]*:?(.*)$")
    local memberName = link:match("^aicmem:(.+)$")
    local objectId = link:match("^aicobj:(%d+)")
    local skillId = link:match("^aicskl:(%d+)")
    if skillId then
        local info = skillInfo[skillId]
        if not info then
            return
        end
        GameTooltip:AddLine(info.name, 1, 1, 1)
        if info.kind == "m" or info.kind == "s" then
            GameTooltip:AddLine(info.kind == "m" and "Main profession" or "Secondary skill", 1, 0.82, 0)
        end
        local rank, max = OwnSkill(info)
        if rank and max and max > 0 then
            -- The name of the rank came with the link: after the next one is learned it is that of the old one.
            local title = max == info.max and info.title or ""
            GameTooltip:AddLine((title ~= "" and title .. ", your skill: " or "Your skill: ") .. rank .. " / " .. max,
                1, 1, 1)
        elseif rank then
            GameTooltip:AddLine("Not learned", 0.6, 0.6, 0.6)
        end
    elseif objectId then
        local info = objectInfo[objectId]
        if not info then
            return
        end
        GameTooltip:AddLine(info.name, 1, 1, 1)
        GameTooltip:AddLine("Object", 1, 0.82, 0)
        -- Plain: whether the player has the skill is the row's verdict, worked out by the server.
        if info.skill and info.skill ~= "" then
            GameTooltip:AddLine("Needs " .. info.skill, 1, 1, 1)
        end
        if info.location ~= "" then
            GameTooltip:AddLine(info.location, 0.4, 0.8, 1, true)
        end
    elseif memberName then
        local info = memberInfo[memberName]
        if not info then
            return
        end
        GameTooltip:AddLine(memberName, 1, 1, 1)
        GameTooltip:AddLine("Level " .. info.level .. " " .. info.class, 1, 0.82, 0)
        if info.spec ~= "" then
            GameTooltip:AddLine(info.spec, 0.8, 0.8, 0.8)
        end
        if info.itemLevel ~= "" then
            GameTooltip:AddLine("Average item level " .. info.itemLevel, 0.8, 0.8, 0.8)
        end
        if info.status ~= "" then
            GameTooltip:AddLine(info.status, 0.4, 0.8, 1)
        end
    elseif placeX then
        GameTooltip:AddLine(placeNames[placeZoneId] or "Map location", 1, 1, 1)
        GameTooltip:AddLine(placeX .. ", " .. placeY, 0.4, 0.8, 1)
        local yards, direction = placeWalk:match("^(%d+)_yd_?(.*)$")
        if yards then
            GameTooltip:AddLine(yards .. " yards " .. direction, 1, 1, 1)
        end
        if WaypointAddon() then
            GameTooltip:AddLine("Click for a waypoint", 0.5, 1, 0.5)
        end
    elseif dungeonId then
        local info = dungeonInfo[dungeonId]
        if not info then
            return
        end
        GameTooltip:AddLine(info.name, 1, 1, 1)
        if info.kind ~= "" then
            GameTooltip:AddLine(info.kind, 1, 0.82, 0)
        end
        -- Not coloured by the player's level: a question may be about another level, and the row says which fits.
        if info.levels and info.levels ~= "" then
            GameTooltip:AddLine((info.levels:find("-", 1, true) and "Dungeon Finder levels " or "Dungeon Finder level ")
                .. info.levels, 1, 1, 1)
        end
        if info.entrance ~= "" then
            GameTooltip:AddLine("Entrance: " .. info.entrance, 0.4, 0.8, 1, true)
        end
    elseif npcId then
        local info = npcInfo[npcId]
        if not info then
            return
        end
        GameTooltip:AddLine(info.name, 1, 1, 1)
        if info.subname ~= "" then
            GameTooltip:AddLine("<" .. info.subname .. ">", 0.8, 0.8, 0.8)
        end
        if info.level ~= "" then
            GameTooltip:AddLine("Level " .. info.level, 1, 0.82, 0)
        end
        local reaction = REACTION_LINES[info.reaction or ""]
        if reaction then
            GameTooltip:AddLine(unpack(reaction))
        end
        if info.location ~= "" then
            GameTooltip:AddLine(info.location, 0.4, 0.8, 1, true)
        end
    elseif link:match("^item:") and not GetItemInfo(link) then
        -- An unknown item would show as an empty sliver; say so and fill it in when the data arrives.
        RequestItem(link:match("^item:(%d+)"))
        GameTooltip:AddLine("Loading item...", 0.6, 0.6, 0.6)
        pendingLink, pendingOwner = link, self
    elseif link:match("^aic") then
        return -- a link of ours that is made no longer, in a transcript an older version kept
    else
        GameTooltip:SetHyperlink(link)
        AddRecipeLine(self, link)
    end
    local travel = state.travel and (npcId or dungeonId or placeX or objectId or link:match("^quest:"))
    local first = AddClickLines(link, travel)
    -- The client fills a quest's tooltip a moment after it opens and drops what was added to it:
    -- the lines are put back once that has happened.
    lateLines = first and link:match("^quest:") and { owner = self, link = link, travel = travel, first = first,
        at = GetTime() + 0.2 } or nil
    GameTooltip:Show()
    PlaceLinkTooltip()
end

local function UpdateLateLines()
    local late = lateLines
    if not late or GetTime() < late.at then
        return
    end
    lateLines = nil
    if hoverLink ~= late.link or not GameTooltip:IsOwned(late.owner) then
        return
    end
    for i = 1, GameTooltip:NumLines() do
        local line = _G["GameTooltipTextLeft" .. i]
        if line and line:GetText() == late.first then
            return -- still there
        end
    end
    AddClickLines(late.link, late.travel)
    GameTooltip:Show()
    PlaceLinkTooltip()
end

local function HideLinkTooltip()
    lateLines = nil
    pendingLink, pendingOwner, pendingItem = nil, nil, nil
    hoverOwner = nil
    hoverLink = nil
    HideCompare()
    GameTooltip:Hide()
end

-- The client says the cursor left the link.
local function OnLinkLeave()
    resumeHover = nil
    HideLinkTooltip()
end

-- Once scrolling has stopped, brings back the tooltip of the link the cursor
-- is still resting on. The cursor has to be over that line of text: a line
-- that scrolled away took its link with it.
local function ResumeLinkTooltip()
    if not resumeHover or GetTime() - lastScrollTime < 0.3 then
        return
    end
    local owner, link = resumeHover.owner, resumeHover.link
    resumeHover = nil
    if owner:IsVisible() and MouseIsOver(owner) then
        OnLinkEnter(owner, link)
    end
end

local function UpdatePendingTooltip()
    if pendingLink and GetItemInfo(pendingItem or pendingLink) then
        local link, owner = pendingLink, pendingOwner
        pendingLink, pendingOwner, pendingItem = nil, nil, nil
        GameTooltip:SetOwner(owner, "ANCHOR_NONE")
        GameTooltip:SetHyperlink(link)
        AddRecipeLine(owner, link)
        GameTooltip:Show()
        PlaceLinkTooltip()
        HideCompare() -- UpdateCompare reopens them for the item now shown
    end
end

local function OnLinkClick(self, link, text, mouseButton)
    local npcId = link:match("^aicnpc:(%d+)")
    local dungeonId = link:match("^aicdgn:(%d+)")
    if link:match("^aicmem:") then
        return
    end
    -- A plain click on something that has a place sets a waypoint to it: from what the server sent
    -- with the row, or by asking the server where it is now. Shift, Ctrl and Alt keep their own use.
    -- Without Zygor or TomTom there is no arrow to set: a quest opens its own window below instead.
    local wayKind, wayId, way = WayFor(link)
    if wayKind and WaypointAddon() and not IsAltKeyDown() and not IsShiftKeyDown() and not IsControlKeyDown() then
        if way and (tonumber(way.x) ~= 0 or tonumber(way.y) ~= 0) then
            SetWaypoint(way.zone, way.x, way.y, text and text:match("%[(.-)%]") or "")
        elseif state.way then
            SendAddonMessage(PREFIX, "WAY~" .. wayKind .. "~" .. wayId, "WHISPER", UnitName("player"))
        elseif wayKind == "quest" then
            SetItemRef(link, text, mouseButton)
        end
        return
    end
    local objectId = link:match("^aicobj:(%d+)")
    if objectId then
        -- Objects are stored with their exact position, so this lands on the right level.
        if IsAltKeyDown() and state.travel then
            SendAddonMessage(PREFIX, "GO~object~" .. objectId, "WHISPER", UnitName("player"))
        end
        return
    end
    local placeZone, placeX, placeY, placeTitle = link:match("^aicloc:(%d+):([%d%.]+):([%d%.]+):?([^:]*)")
    if placeZone then
        if IsAltKeyDown() and state.travel then
            SendAddonMessage(PREFIX, "GO~zonexy~" .. placeZone .. "~" .. placeX .. "~" .. placeY, "WHISPER",
                UnitName("player"))
        elseif not IsAltKeyDown() and WaypointAddon() then
            SetWaypoint(placeZone, placeX, placeY, (placeTitle:gsub("_", " ")))
        end
        return
    end
    if IsAltKeyDown() and state.travel then
        -- The server knows where these are and takes us (and party bots) there.
        local questId = link:match("^quest:(%d+)")
        local kind = npcId and "npc" or dungeonId and "dungeon" or questId and "quest"
        if kind then
            SendAddonMessage(PREFIX, "GO~" .. kind .. "~" .. (npcId or dungeonId or questId), "WHISPER",
                UnitName("player"))
            return
        end
    end
    if dungeonId then
        return
    end
    if npcId then
        -- No client window exists for an NPC template; shift-click pastes the name.
        local info = npcInfo[npcId]
        if info and IsShiftKeyDown() and ChatFrameEditBox and ChatFrameEditBox:IsVisible() then
            ChatFrameEditBox:Insert(info.name)
        end
        return
    end
    -- Standard handling: tooltip window, shift-click to link in chat, ctrl-click to preview.
    if not link:match("^aic") then
        SetItemRef(link, text, mouseButton)
    end
end

----------------------------------------------------------------------
-- Transcript
----------------------------------------------------------------------

-- Each line of the transcript is a SimpleHTML frame, the one text widget in
-- this client whose hyperlinks can be hovered and clicked.
local function CreateBlock()
    local block = CreateFrame("SimpleHTML", nil, child)
    block:SetFontObject(ChatFontNormal)
    ApplyFont(block)
    if block.SetTextColor then
        block:SetTextColor(unpack(TEXT_COLOR))
    end
    block:SetJustifyH("LEFT")
    if block.SetHyperlinksEnabled then
        block:SetHyperlinksEnabled(true)
    end
    block:SetScript("OnHyperlinkEnter", OnLinkEnter)
    block:SetScript("OnHyperlinkLeave", OnLinkLeave)
    block:SetScript("OnHyperlinkClick", OnLinkClick)
    return block
end

-- SimpleHTML works out where its links can be hovered when the text is set,
-- from where the block is on screen at that moment. A block that has moved
-- since (new layout, scrolling) keeps the old areas, which then cover only a
-- sliver of the link, so the text is set again once things have settled. Only
-- the blocks in view: the others get their turn when they are scrolled to.
local function RefreshLinks()
    local top = scroll:GetVerticalScroll()
    local bottom = top + scroll:GetHeight()
    for _, block in ipairs(blocks) do
        if block.shown and block.top < bottom and block.top + block.height > top then
            block:SetText(block.shownText)
        end
    end
end

-- The line under the transcript while a question is open ("Thinking..."): its words, nil when there is none, and
-- how many of the one to three dots at its end are shown.
local statusText
local statusDots, statusTick = 1, 0

local function DrawStatus()
    statusLine:SetText(COLOR_NOTE .. statusText .. string.rep(".", statusDots) .. "|r")
end

-- What the last layout was made with and came to: the width (nil: all of it has to be made anew), the space the
-- "AI:" label takes, the height of the whole.
local laidWidth, answerIndent, laidTotal

local function MeasureLine(line, width)
    -- SimpleHTML does not report its content height; a FontString
    -- with the same font, width and text does.
    measure:SetWidth(width)
    measure:SetText(line)
    return math.max(measure:GetHeight(), 12) + db.rowGap
end

-- One SimpleHTML block per line of text. A block holding several paragraphs
-- draws the blank lines between them but leaves them out when working out
-- where its links are, so the hover areas end up above the links they belong
-- to. A block that never contains a line break cannot drift like that.
--
-- Measuring a line and setting a block's text are what costs, and this runs for
-- every bit of a streamed answer: an entry that stands where it stood with the
-- same text is passed over, and a block is only told what is new to it.
local function Relayout()
    needsLayout = false
    local width = child:GetWidth()
    local fresh = width ~= laidWidth
    if fresh then
        laidWidth = width
        -- Answers hang to the right of their "AI:" label, every line of them,
        -- wrapped ones included.
        measure:SetWidth(width)
        measure:SetText(AI_LABEL)
        answerIndent = math.ceil(measure:GetStringWidth()) + 6
        for _, block in ipairs(blocks) do
            block.shownText = nil
        end
        for _, label in ipairs(labels) do
            label.top = nil
        end
        ApplyFont(statusLine)
        statusLine:SetWidth(width)
    end
    local moved = fresh
    local total = 0
    local used = 0
    local labelsUsed = 0
    for _, entry in ipairs(state.entries) do
        local laid = entry.laid
        if not fresh and laid and laid.used == used and laid.top == total and laid.labelsUsed == labelsUsed
            and laid.text == entry.text and laid.prefix == entry.prefix and laid.answer == entry.answer
            and laid.continued == entry.continued and laid.streaming == entry.streaming then
            total = laid.bottom
            used = used + laid.count
            labelsUsed = labelsUsed + laid.labels
        else
            laid = { used = used, top = total, labelsUsed = labelsUsed, text = entry.text, prefix = entry.prefix,
                answer = entry.answer, continued = entry.continued, streaming = entry.streaming }
            entry.laid = laid
            local indent = entry.answer and answerIndent or 0
            local needsLabel = entry.answer and not entry.continued
            local text = entry.prefix .. entry.text
            if entry.streaming then
                text = text .. COLOR_NOTE .. "_|r"
            end
            if used > 0 and not entry.continued then
                total = total + ENTRY_GAP
            end
            local afterBlank = false
            for line in (text .. "\n"):gmatch("(.-)\n") do
                if line:match("^%s*$") then
                    -- Several empty lines in a row take no more room than one, and none where no text follows.
                    afterBlank = true
                else
                    if afterBlank then
                        afterBlank = false
                        total = total + db.paragraphGap
                    end
                    used = used + 1
                    local block = blocks[used]
                    if not block then
                        block = CreateBlock()
                        blocks[used] = block
                    end
                    local same = block.shownText == line and block.indent == indent
                    if not same then
                        block.height = MeasureLine(line, width - indent)
                    end
                    if not same or block.top ~= total then
                        moved = moved or block.top ~= total
                        block:ClearAllPoints()
                        block:SetPoint("TOPLEFT", child, "TOPLEFT", indent, -total)
                        block.top = total
                    end
                    if not same then
                        block:SetWidth(width - indent)
                        block:SetHeight(block.height)
                        block:SetText(line)
                        block.shownText, block.indent = line, indent
                    end
                    if not block.shown then
                        block:Show()
                        block.shown = true
                        moved = true
                    end
                    if needsLabel then
                        needsLabel = false
                        labelsUsed = labelsUsed + 1
                        local label = labels[labelsUsed]
                        if not label then
                            label = child:CreateFontString(nil, "ARTWORK", "ChatFontNormal")
                            label:SetJustifyH("LEFT")
                            labels[labelsUsed] = label
                        end
                        if label.top ~= total then
                            ApplyFont(label)
                            label:ClearAllPoints()
                            label:SetPoint("TOPLEFT", child, "TOPLEFT", 0, -total)
                            label:SetText(AI_LABEL)
                            label.top = total
                        end
                        label:Show()
                    end
                    total = total + block.height
                end
            end
            laid.bottom = total
            laid.count = used - laid.used
            laid.labels = labelsUsed - laid.labelsUsed
        end
    end
    for i = used + 1, #blocks do
        if blocks[i].shown then
            blocks[i]:Hide()
            blocks[i].shown = false
        end
    end
    for i = labelsUsed + 1, #labels do
        labels[i]:Hide()
    end
    if statusText then
        if used > 0 then
            total = total + ENTRY_GAP
        end
        statusLine:ClearAllPoints()
        statusLine:SetPoint("TOPLEFT", child, "TOPLEFT", 0, -total)
        DrawStatus()
        statusLine:Show()
        -- Room for all three dots, so that the dots can move without a new layout.
        total = total + MeasureLine(statusText .. "...", width)
    else
        statusLine:SetText("")
        statusLine:Hide()
    end
    measure:SetText("")
    if total ~= laidTotal then
        laidTotal = total
        child:SetHeight(math.max(total, 1))
        moved = true
    end
    -- An answer that only grew within its last line has moved nothing: the view stays, and so do the links.
    if moved then
        needsScroll = true
        layoutPending = true
    end
end

-- `text` must already be display-ready (sanitized or decoded).
local function AddEntry(prefix, text, continued)
    local entry = { prefix = prefix, text = text or "", continued = continued }
    table.insert(state.entries, entry)
    while #state.entries > MAX_ENTRIES do
        -- The blocks of the oldest entry go behind the others, so that every other line keeps its own.
        local laid = table.remove(state.entries, 1).laid
        for _ = 1, laid and laid.count or 0 do
            table.insert(blocks, table.remove(blocks, 1))
        end
    end
    return entry
end

local function Note(text, color)
    AddEntry((color or COLOR_NOTE) .. text .. "|r", "")
    Relayout()
end

-- The answer block currently being streamed into.
local current

-- The grey progress line, shown while the server looks things up; gone once the answer starts.
local function ClearStatus()
    statusText = nil
end

local function SetStatus(text)
    statusText = text:gsub("%.+$", "")
    Relayout()
end

-- Where the question stands in the server's queue: 1 is the next to be answered. 0 comes once it is being answered,
-- and only to a question that was told a place before.
local function ShowQueuePlace(place)
    if place > 0 then
        SetStatus("The companion is busy. Your question is number " .. place .. " in line")
    else
        SetStatus("Thinking")
    end
end

-- Called every frame while the panel is shown. The dots keep moving, so it is plain that something is happening.
local function AnimateStatus()
    if not statusText or GetTime() - statusTick < 0.4 then
        return
    end
    statusTick = GetTime()
    statusDots = statusDots % 3 + 1
    DrawStatus()
end

-- By the lookup's own name: the server sends that for a compact call too (find_items for "find" with kind items).
local TOOL_STATUS = {
    find_items = "Searching items...",
    find_quests = "Searching quests...",
    find_enchants = "Searching enchants...",
    zone_creatures = "Checking the creatures of a zone...",
    gathering_spots = "Looking for gathering spots...",
    class_spells = "Checking class spells...",
    profession_info = "Checking professions...",
    item_sources = "Checking where items come from...",
    lookup_item = "Looking up an item...",
    lookup_quest = "Looking up a quest...",
    lookup_npc = "Looking up an NPC...",
    lookup_object = "Looking up an object...",
    lookup_spell = "Looking up a spell...",
    lookup_dungeon = "Looking up a dungeon...",
    lookup_name = "Looking up a name...",
    npc_offers = "Checking what an NPC offers...",
    loot_table = "Checking loot...",
    quest_chain = "Following a quest chain...",
    zone_info = "Looking up a zone...",
    flight_paths = "Working out the way...",
    find_nearby = "Searching nearby...",
    list_inventory = "Checking your bags...",
    character_stats = "Checking your stats...",
    talents = "Checking talents...",
    reputation = "Checking reputation...",
    party_status = "Checking your group...",
    read_guide = "Reading the guide...",
    general_knowledge = "Answering from general knowledge...",
}

-- The server says the text streamed so far was only the model talking to itself before a lookup.
local function RetractAnswer()
    local kept = {}
    for _, entry in ipairs(state.entries) do
        if entry.answerId ~= state.activeId then
            table.insert(kept, entry)
        elseif AICompanionDB.debug and entry.text ~= "" then
            entry.prefix = entry.continued and "" or (COLOR_NOTE .. "(model) |r")
            entry.answer = nil
            entry.streaming = nil
            entry.answerId = nil
            table.insert(kept, entry)
        end
    end
    state.entries = kept
    current = nil
    -- What the text taken back left open: its last link and waypoint belong to nothing that comes after.
    pendingWay, trimNext, lastWayKey = nil, nil, nil
    if statusText then
        Relayout()
    else
        -- The call that wrote it broke off and is made again: an empty panel would look like the end.
        SetStatus("Thinking")
    end
end

local function ToolCalled(description)
    if AICompanionDB.debug then
        ClearStatus()
        Note("(lookup) " .. description)
    else
        local name = description:match("^([%w_]+)")
        SetStatus(TOOL_STATUS[name] or "Looking things up...")
    end
end

local function AppendAnswer(text)
    ClearStatus()
    if not current then
        current = AddEntry("", "")
        current.answer = true
        current.streaming = true
        current.answerId = state.activeId
    end
    if current.text == "" and not current.continued then
        -- Models often open with blank lines.
        text = text:gsub("^%s+", "")
    end
    current.text = current.text .. text
    -- A single block should not grow without bound; continue in a new one at
    -- a line break once this one is long. Links never contain a line break.
    if #current.text > SPLIT_AT then
        local head, tail = current.text:match("^(.*)\n([^\n]*)$")
        if head and #head > 0 then
            current.text = head
            current.streaming = nil
            current = AddEntry("", tail, true)
            current.answer = true
            current.streaming = true
            current.answerId = state.activeId
        end
    end
    needsLayout = true
end

-- The answer's last line has no line break behind it, so a waypoint still waiting for a link on that
-- line (a route step ends with its place) is drawn now: without this the last step lost its place link.
local function FlushLooseWaypoint()
    local tail = LooseWaypoint()
    if tail ~= "" then
        AppendAnswer(tail)
    end
end

local function FinishAnswer()
    ClearStatus()
    pendingWay, trimNext, lastWayKey = nil, nil, nil
    if current then
        current.streaming = nil
        current = nil
    end
    state.activeId = nil
    if button then
        button:SetText("Send")
    end
    Relayout()
end

----------------------------------------------------------------------
-- Protocol
----------------------------------------------------------------------

local function SendRaw(payload)
    SendAddonMessage(PREFIX, payload, "WHISPER", UnitName("player"))
end

-- The greeting: the protocol, and the form of answer the player chose ("rows", "model" or "both"; nothing said: the
-- server's setting). Sent again when the choice changes. A server from before protocol 7 reads the number only.
local function SendHello()
    SendRaw("HELLO~" .. PROTOCOL .. "~" .. (db.answer or ""))
end

-- Splits text into pieces of at most `size` bytes without cutting a UTF-8 sequence.
local function SplitUtf8(text, size)
    local pieces = {}
    local start = 1
    local length = #text
    while start <= length do
        local stop = math.min(start + size - 1, length)
        if stop < length then
            -- Back off while the byte after the cut is a continuation byte.
            while stop > start do
                local nextByte = text:byte(stop + 1)
                if nextByte >= 128 and nextByte < 192 then
                    stop = stop - 1
                else
                    break
                end
            end
        end
        table.insert(pieces, text:sub(start, stop))
        start = stop + 1
    end
    return pieces
end

-- Links the player shift-clicked into the question. The server gets "Name (item:123)": the id says
-- exactly which one is meant. Returns the text to send and the text to show, which keeps the links.
local LINK_PATTERN = "|c%x%x%x%x%x%x%x%x|H(%a+):(%-?%d*)[^|]*|h%[([^|]*)%]|h|r"
local LINK_KINDS = { item = true, quest = true, spell = true }

local function ExpandLinks(text)
    local wire, shown = {}, {}
    local position = 1
    while true do
        local first, last, kind, id, name = text:find(LINK_PATTERN, position)
        local plain = text:sub(position, (first or 0) - 1)
        wire[#wire + 1] = plain
        shown[#shown + 1] = Sanitize(plain)
        if not first then
            break
        end
        wire[#wire + 1] = LINK_KINDS[kind] and id ~= "" and name .. " (" .. kind .. ":" .. id .. ")" or name
        shown[#shown + 1] = text:sub(first, last)
        position = last + 1
    end
    return table.concat(wire), table.concat(shown)
end

local function Ask(text)
    local shown
    text, shown = ExpandLinks((text:gsub("^%s+", ""):gsub("%s+$", "")))
    if text == "" then
        return
    end
    if state.activeId then
        Note("Still answering. Use /ai stop to interrupt.")
        return
    end
    if #text > MAX_REQUEST_BYTES then
        Note("That question is too long.", COLOR_ERROR)
        return
    end

    frame:Show()
    stickToEnd = true
    AddEntry(COLOR_YOU .. "You:|r ", shown)
    Relayout()

    if state.off then
        Note("The companion is switched off on the server.", COLOR_ERROR)
        return
    end
    if not state.ready then
        -- Maybe the handshake was lost; try again alongside the request.
        SendHello()
    end

    state.nextId = state.nextId + 1
    local id = tostring(state.nextId)
    state.activeId = id
    state.lastActivity = GetTime()
    button:SetText("Stop")

    local pieces = SplitUtf8(text, CHUNK_BYTES)
    for i, piece in ipairs(pieces) do
        SendRaw("REQ~" .. id .. "~" .. i .. "/" .. #pieces .. "~" .. piece)
    end
    -- Something to look at until the first lookup or the first line of the answer arrives.
    SetStatus("Thinking")
end

local function Stop()
    if state.activeId then
        SendRaw("CANCEL~" .. state.activeId)
        FinishAnswer()
        Note("Stopped.")
    end
end

local function Reset()
    SendRaw("RESET")
    current = nil
    ClearStatus()
    state.activeId = nil
    state.entries = {}
    stickToEnd = true
    db.transcript = nil
    if button then
        button:SetText("Send")
    end
    Note("Conversation cleared.")
end

local function OnServerMessage(message)
    local verb, rest = message:match("^(%u+)~?(.*)$")
    if not verb then
        return
    end

    if verb == "READY" then
        state.ready = true
        state.off = nil
        state.travel = rest:find("~travel", 1, true) ~= nil
        state.way = rest:find("~way", 1, true) ~= nil
        -- What the server's own setting is; nil: a server that does not let the player choose.
        state.serverAnswer = rest:match("~answer:(%a+)")
        -- The panel shows a saved transcript, but the server only remembers a
        -- conversation for as long as the character stays logged in. Mark where
        -- its memory starts, unless it says it still has the conversation (a
        -- /reload) or the mark is already the last line.
        if state.restoredEntries and not state.dividerChecked then
            state.dividerChecked = true
            local last = state.entries[#state.entries]
            local alreadyMarked = last and last.prefix and last.prefix:find(SESSION_DIVIDER, 1, true)
            local remembered = rest:find("~history", 1, true)
            if remembered then
                wayInfo = keptWays or wayInfo
            else
                -- The ways of an earlier session stay out: how far a thing was then says nothing now, and a click asks
                -- the server where it is from here. The same goes for what the links said of the player: it may be
                -- out of date, or of another character of this account, which shares the saved transcript.
                for _, info in pairs(npcInfo) do
                    info.reaction = nil
                end
                for _, info in pairs(questInfo) do
                    info.status = nil
                end
                for _, info in pairs(skillInfo) do
                    info.rank, info.max, info.title = nil, nil, nil
                end
            end
            if not remembered and not alreadyMarked then
                Note(SESSION_DIVIDER)
            end
        end
        return
    elseif verb == "OFF" then
        state.ready = false
        state.off = rest
        return
    elseif verb == "WP" then
        -- The answer to a click on a link: where it is, as zone id, x, y, zone name and a title.
        local zone, x, y, zoneName, title = rest:match("^(%d+)~([%d%.]+)~([%d%.]+)~([^~]*)~(.*)$")
        if zone then
            placeNames[zone] = zoneName
            SetWaypoint(zone, x, y, title)
        end
        return
    elseif verb == "NOTE" then
        local text = Decode(rest)
        Note(text)
        if not (frame and frame:IsShown()) then
            -- Travel asked for by another addon (AICompanion_TravelZoneXY) reports here too.
            DEFAULT_CHAT_FRAME:AddMessage("|cff88ccffAI Companion:|r " .. text)
        end
        return
    end

    local id, body = rest:match("^([^~]*)~?(.*)$")
    if id ~= state.activeId then
        return
    end
    state.lastActivity = GetTime()

    if verb == "D" then
        AppendAnswer(Decode(body))
    elseif verb == "X" then
        RetractAnswer()
    elseif verb == "T" then
        ToolCalled(Decode(body))
    elseif verb == "K" then
        -- The server is still working on the question (a slow model call, a retry, the second answer):
        -- the time of this message, set above, keeps the timeout from firing. A server that has a queue says behind
        -- the id where the question stands in it; one before that says nothing there.
        local place = tonumber(body)
        if place then
            ShowQueuePlace(place)
        end
    elseif verb == "END" then
        FlushLooseWaypoint()
        FinishAnswer()
    elseif verb == "ERR" then
        FlushLooseWaypoint()
        FinishAnswer()
        Note(Decode(body), COLOR_ERROR)
    end
end

----------------------------------------------------------------------
-- Frame
----------------------------------------------------------------------

-- Up and down in the input box walk through earlier questions, so one can be asked again or
-- changed first. The questions are kept between sessions.
local askKeyAt          -- when the ask key last put the cursor in the box
local askTextBefore = "" -- what the box held at that moment

local function RememberQuestion(text)
    text = text:gsub("^%s+", ""):gsub("%s+$", "")
    if text == "" then
        return
    end
    input:AddHistoryLine(text)
    local history = db.inputHistory or {}
    if history[#history] ~= text then
        history[#history + 1] = text
        while #history > INPUT_HISTORY do
            table.remove(history, 1)
        end
    end
    db.inputHistory = history
end

-- Enter sends what was typed and leaves the cursor in the box for the next question. Enter on an
-- empty box gives the cursor back to the game, as the chat box does.
local function Submit()
    local text = input:GetText()
    input:SetText("")
    if text:gsub("%s", "") == "" then
        input:ClearFocus()
        return
    end
    RememberQuestion(text)
    Ask(text)
    input:SetFocus()
end

-- Margins between the panel edge and the text: left inset, scrollbar, a little air.
local TEXT_MARGIN = 12 + 32 + 4

local needsResize = false
local resizedAt = 0

-- Makes the panel match the settings. Safe to call whenever one changes.
local function ApplySettings()
    frame:SetWidth(db.width)
    frame:SetHeight(db.height)
    frame:SetScale(db.scale / 100)
    frame:SetBackdropColor(0, 0, 0, db.alpha / 100)
    child:SetWidth(db.width - TEXT_MARGIN)
    ApplyFont(measure)
    for _, block in ipairs(blocks) do
        ApplyFont(block)
    end
    laidWidth = nil
    Relayout()
end

local optionsPanel

local function OpenOptions()
    -- Called twice on purpose: the first call on this client often only opens the window.
    InterfaceOptionsFrame_OpenToCategory(optionsPanel)
    InterfaceOptionsFrame_OpenToCategory(optionsPanel)
end

-- The forms an answer can take, and the one a click on the button leads to.
local ANSWERS = {
    rows = { label = "rows from the server", next = "model" },
    model = { label = "written by the model", next = "both" },
    both = { label = "both, the rows first", next = "rows" },
}

local function CreateOptions()
    local panel = CreateFrame("Frame", "AICompanionOptions", UIParent)
    panel.name = "AI Companion"

    local heading = panel:CreateFontString(nil, "ARTWORK", "GameFontNormalLarge")
    heading:SetPoint("TOPLEFT", panel, "TOPLEFT", 16, -16)
    heading:SetText("AI Companion")

    local hint = panel:CreateFontString(nil, "ARTWORK", "GameFontHighlightSmall")
    hint:SetPoint("TOPLEFT", heading, "BOTTOMLEFT", 0, -6)
    hint:SetText("The panel can also be resized by dragging its bottom-right corner.")

    local refreshers = {}
    -- The options window gives a panel about 410 pixels of height and of width: the sliders stand in two columns.
    local y = -84
    local column = 0

    local function AddSlider(key, label, low, high, step, suffix)
        local name = "AICompanionOption_" .. key
        local slider = CreateFrame("Slider", name, panel, "OptionsSliderTemplate")
        slider:SetPoint("TOPLEFT", panel, "TOPLEFT", 24 + column * 200, y)
        slider:SetWidth(165)
        slider:SetMinMaxValues(low, high)
        slider:SetValueStep(step)
        _G[name .. "Low"]:SetText(low .. suffix)
        _G[name .. "High"]:SetText(high .. suffix)
        local function ShowValue(value)
            _G[name .. "Text"]:SetText(label .. ": " .. value .. suffix)
        end
        slider:SetScript("OnValueChanged", function(self, value)
            -- This client's sliders report values between steps.
            value = math.floor(value / step + 0.5) * step
            ShowValue(value)
            if db[key] ~= value then
                db[key] = value
                ApplySettings()
            end
        end)
        table.insert(refreshers, function()
            slider:SetValue(db[key])
            ShowValue(db[key])
        end)
        column = 1 - column
        if column == 0 then
            y = y - 38
        end
    end

    AddSlider("fontSize", "Font size", 8, 24, 1, "")
    AddSlider("width", "Panel width", 300, 1000, 10, "")
    AddSlider("height", "Panel height", 200, 900, 10, "")
    AddSlider("alpha", "Background opacity", 0, 100, 5, "%")
    AddSlider("scale", "Panel scale", 50, 200, 5, "%")
    AddSlider("scrollStep", "Scroll speed", 10, 200, 10, " px")
    AddSlider("paragraphGap", "Empty lines", 0, 30, 1, " px")
    AddSlider("rowGap", "Between rows", 0, 20, 1, " px")

    local fontButton = CreateFrame("Button", "AICompanionOption_font", panel, "UIPanelButtonTemplate")
    fontButton:SetPoint("TOPLEFT", panel, "TOPLEFT", 20, y + 8)
    fontButton:SetWidth(180)
    fontButton:SetHeight(22)
    fontButton:SetScript("OnClick", function(self)
        db.font = db.font % #FONTS + 1
        self:SetText("Font: " .. FONTS[db.font].name)
        ApplySettings()
    end)
    table.insert(refreshers, function()
        fontButton:SetText("Font: " .. (FONTS[db.font] or FONTS[1]).name)
    end)
    local buttonRow = y + 8
    y = y - 22

    -- Who writes the answer. The server makes only the calls the choice needs: one answer, or both.
    local answerButton = CreateFrame("Button", "AICompanionOption_answer", panel, "UIPanelButtonTemplate")
    answerButton:SetPoint("TOPLEFT", panel, "TOPLEFT", 20, y + 4)
    answerButton:SetWidth(390)
    answerButton:SetHeight(22)
    local function ShowAnswer()
        local chosen = ANSWERS[db.answer or state.serverAnswer]
        answerButton:SetText("Answer: " .. (chosen and chosen.label or "as the server is set"))
        -- Nothing to choose while the server has not said that it can be chosen.
        if state.serverAnswer then
            answerButton:Enable()
        else
            answerButton:Disable()
        end
    end
    answerButton:SetScript("OnClick", function()
        local chosen = ANSWERS[db.answer or state.serverAnswer] or ANSWERS.both
        db.answer = chosen.next
        ShowAnswer()
        SendHello()
    end)
    table.insert(refreshers, ShowAnswer)
    y = y - 26

    local debugBox = CreateFrame("CheckButton", "AICompanionOption_debug", panel,
        "InterfaceOptionsCheckButtonTemplate")
    debugBox:SetPoint("TOPLEFT", panel, "TOPLEFT", 20, y)
    _G["AICompanionOption_debugText"]:SetText("Show lookups (debug)")
    debugBox:SetScript("OnClick", function(self)
        db.debug = self:GetChecked() and true or false
    end)
    table.insert(refreshers, function()
        debugBox:SetChecked(db.debug)
    end)
    y = y - 26

    local keepBox = CreateFrame("CheckButton", "AICompanionOption_keep", panel,
        "InterfaceOptionsCheckButtonTemplate")
    keepBox:SetPoint("TOPLEFT", panel, "TOPLEFT", 20, y)
    _G["AICompanionOption_keepText"]:SetText("Keep the transcript between sessions")
    keepBox:SetScript("OnClick", function(self)
        db.keepTranscript = self:GetChecked() and true or false
    end)
    table.insert(refreshers, function()
        keepBox:SetChecked(db.keepTranscript)
    end)

    local resetButton = CreateFrame("Button", "AICompanionOption_reset", panel, "UIPanelButtonTemplate")
    resetButton:SetPoint("TOPLEFT", panel, "TOPLEFT", 210, buttonRow)
    resetButton:SetWidth(200)
    resetButton:SetHeight(22)
    resetButton:SetText("Reset size, font and position")
    resetButton:SetScript("OnClick", function()
        for key, value in pairs(DEFAULTS) do
            db[key] = value
        end
        db.pos = nil
        frame:ClearAllPoints()
        frame:SetPoint("CENTER", UIParent, "CENTER", 300, 0)
        ApplySettings()
        for _, refresh in ipairs(refreshers) do
            refresh()
        end
    end)

    panel:SetScript("OnShow", function()
        for _, refresh in ipairs(refreshers) do
            refresh()
        end
    end)

    InterfaceOptions_AddCategory(panel)
    optionsPanel = panel
end

local function CreateUI()
    frame = CreateFrame("Frame", "AICompanionFrame", UIParent)
    frame:SetWidth(db.width)
    frame:SetHeight(db.height)
    local pos = AICompanionDB and AICompanionDB.pos
    if pos then
        frame:SetPoint(pos[1], UIParent, pos[2], pos[3], pos[4])
    else
        frame:SetPoint("CENTER", UIParent, "CENTER", 300, 0)
    end
    frame:SetFrameStrata("MEDIUM")
    frame:SetBackdrop({
        bgFile = "Interface\\ChatFrame\\ChatFrameBackground",
        edgeFile = "Interface\\Tooltips\\UI-Tooltip-Border",
        tile = true, tileSize = 16, edgeSize = 16,
        insets = { left = 4, right = 4, top = 4, bottom = 4 },
    })
    frame:SetBackdropColor(0, 0, 0, db.alpha / 100)
    frame:SetScale(db.scale / 100)
    frame:SetResizable(true)
    frame:SetMinResize(300, 200)
    frame:SetMaxResize(1000, 900)
    frame:SetScript("OnSizeChanged", function()
        needsResize = true
        -- The text is fitted to the new size up to 0.1 s later; the end moves away now, not by the player's hand.
        layoutPending = true
    end)
    frame:SetBackdropBorderColor(0.6, 0.6, 0.6, 1)
    frame:EnableMouse(true)
    frame:SetMovable(true)
    frame:SetClampedToScreen(true)
    frame:RegisterForDrag("LeftButton")
    frame:SetScript("OnDragStart", frame.StartMoving)
    frame:SetScript("OnDragStop", function(self)
        self:StopMovingOrSizing()
        -- Not user-placed: our saved position is the only one, so the
        -- client's layout cache can't fight it.
        self:SetUserPlaced(false)
        local point, _, relPoint, x, y = self:GetPoint(1)
        if AICompanionDB then
            AICompanionDB.pos = { point, relPoint, x, y }
        end
    end)
    frame:Hide()
    table.insert(UISpecialFrames, "AICompanionFrame")

    local title = frame:CreateFontString(nil, "ARTWORK", "GameFontNormal")
    title:SetPoint("TOPLEFT", frame, "TOPLEFT", 12, -10)
    title:SetText("AI Companion")

    local close = CreateFrame("Button", nil, frame, "UIPanelCloseButton")
    close:SetPoint("TOPRIGHT", frame, "TOPRIGHT", 0, 0)

    local clear = CreateFrame("Button", nil, frame, "UIPanelButtonTemplate")
    clear:SetWidth(50)
    clear:SetHeight(18)
    clear:SetPoint("RIGHT", close, "LEFT", 0, 0)
    clear:SetText("Clear")
    clear:SetScript("OnClick", function()
        Reset()
    end)

    local options = CreateFrame("Button", nil, frame, "UIPanelButtonTemplate")
    options:SetWidth(62)
    options:SetHeight(18)
    options:SetPoint("RIGHT", clear, "LEFT", -2, 0)
    options:SetText("Options")
    options:SetScript("OnClick", OpenOptions)

    scroll = CreateFrame("ScrollFrame", "AICompanionScroll", frame, "UIPanelScrollFrameTemplate")
    scroll:SetPoint("TOPLEFT", frame, "TOPLEFT", 12, -30)
    scroll:SetPoint("BOTTOMRIGHT", frame, "BOTTOMRIGHT", -32, 42)

    -- The template moves half a page per arrow click or wheel notch, which loses
    -- your place in long answers; move a few lines instead.
    local bar = AICompanionScrollScrollBar
    local function ScrollBy(direction)
        bar:SetValue(bar:GetValue() + direction * db.scrollStep)
        PlaySound("UChatScrollButton")
    end
    AICompanionScrollScrollBarScrollUpButton:SetScript("OnClick", function() ScrollBy(-1) end)
    AICompanionScrollScrollBarScrollDownButton:SetScript("OnClick", function() ScrollBy(1) end)
    scroll:SetScript("OnMouseWheel", function(self, delta)
        bar:SetValue(bar:GetValue() - delta * db.scrollStep)
    end)
    scroll:HookScript("OnVerticalScroll", function(self, offset)
        needsLinkRefresh = true
        -- The text moved under the cursor: the client sends no "left the link"
        -- for that, so a tooltip would stay up over ordinary text.
        lastScrollTime = GetTime()
        if hoverOwner then
            resumeHover = { owner = hoverOwner, link = hoverLink }
            HideLinkTooltip()
        end
        -- Only the player's own scrolling decides whether to keep following new text.
        if not layoutPending then
            stickToEnd = self:GetVerticalScrollRange() - (offset or self:GetVerticalScroll()) < 12
            UpdateJumpButton()
        end
    end)

    jumpButton = CreateFrame("Button", nil, frame)
    jumpButton:SetWidth(24)
    jumpButton:SetHeight(24)
    jumpButton:SetPoint("BOTTOMRIGHT", scroll, "BOTTOMRIGHT", -2, 2)
    jumpButton:SetFrameLevel(scroll:GetFrameLevel() + 10)
    jumpButton:SetNormalTexture("Interface\\ChatFrame\\UI-ChatIcon-ScrollEnd-Up")
    jumpButton:SetPushedTexture("Interface\\ChatFrame\\UI-ChatIcon-ScrollEnd-Down")
    jumpButton:SetHighlightTexture("Interface\\Buttons\\UI-Common-MouseHilight", "ADD")
    jumpButton:SetScript("OnClick", function()
        stickToEnd = true
        restoreOffset = nil
        layoutPending = true
        needsScroll = true
        UpdateJumpButton()
    end)
    jumpButton:Hide()

    -- Closing and reopening keeps the place: the end if the view was following
    -- it, otherwise the spot that was being read. Nothing is laid out while the
    -- panel is hidden, so the position is applied again after it opens.
    frame:SetScript("OnHide", function()
        if not stickToEnd then
            restoreOffset = scroll:GetVerticalScroll()
        end
    end)
    frame:SetScript("OnShow", function()
        -- The lines are measured anew: the layout made at login comes before the panel was ever drawn.
        laidWidth = nil
        needsLayout = true
        layoutPending = true
        needsScroll = true
    end)

    child = CreateFrame("Frame", nil, scroll)
    child:SetWidth(db.width - TEXT_MARGIN)
    child:SetHeight(1)
    scroll:SetScrollChild(child)

    -- Invisible ruler used to measure how tall a block of text wraps to.
    measure = child:CreateFontString(nil, "BACKGROUND", "ChatFontNormal")
    measure:SetPoint("TOPLEFT", child, "TOPLEFT", 0, 0)
    measure:SetJustifyH("LEFT")
    measure:SetJustifyV("TOP")
    measure:SetNonSpaceWrap(true)
    measure:SetAlpha(0)
    ApplyFont(measure)

    statusLine = child:CreateFontString(nil, "ARTWORK", "ChatFontNormal")
    statusLine:SetJustifyH("LEFT")
    statusLine:SetNonSpaceWrap(true)

    -- Corner grip: drag to resize; the new size is kept.
    local grip = CreateFrame("Button", nil, frame)
    grip:SetWidth(16)
    grip:SetHeight(16)
    grip:SetPoint("BOTTOMRIGHT", frame, "BOTTOMRIGHT", -2, 2)
    grip:SetNormalTexture("Interface\\ChatFrame\\UI-ChatIM-SizeGrabber-Up")
    grip:SetHighlightTexture("Interface\\ChatFrame\\UI-ChatIM-SizeGrabber-Highlight")
    grip:SetPushedTexture("Interface\\ChatFrame\\UI-ChatIM-SizeGrabber-Down")
    local function SizingDone()
        frame:StopMovingOrSizing()
        frame:SetUserPlaced(false)
        db.width = math.floor(frame:GetWidth() / 10 + 0.5) * 10
        db.height = math.floor(frame:GetHeight() / 10 + 0.5) * 10
        local point, _, relPoint, x, y = frame:GetPoint(1)
        db.pos = { point, relPoint, x, y }
        ApplySettings()
    end
    grip:SetScript("OnMouseDown", function()
        frame:StartSizing("BOTTOMRIGHT")
    end)
    grip:SetScript("OnMouseUp", SizingDone)

    -- Every border and corner resizes too: an unseen strip along each edge and a square in each
    -- corner, above the panel's other parts so the edge is theirs. The grip keeps its place on top
    -- of the bottom right square.
    local EDGE, CORNER = 6, 10
    local function SizeHandle(side, width, height, point, relPoint, point2, relPoint2)
        local handle = CreateFrame("Frame", nil, frame)
        handle:SetFrameLevel(frame:GetFrameLevel() + 20)
        if width then
            handle:SetWidth(width)
        end
        if height then
            handle:SetHeight(height)
        end
        handle:SetPoint(point, frame, relPoint, 0, 0)
        if point2 then
            handle:SetPoint(point2, frame, relPoint2, 0, 0)
        end
        handle:EnableMouse(true)
        handle:SetScript("OnMouseDown", function()
            frame:StartSizing(side)
        end)
        handle:SetScript("OnMouseUp", SizingDone)
        return handle
    end
    -- Edges: between the corners.
    local top = SizeHandle("TOP", nil, EDGE, "TOPLEFT", "TOPLEFT", "TOPRIGHT", "TOPRIGHT")
    local bottom = SizeHandle("BOTTOM", nil, EDGE, "BOTTOMLEFT", "BOTTOMLEFT", "BOTTOMRIGHT", "BOTTOMRIGHT")
    local left = SizeHandle("LEFT", EDGE, nil, "TOPLEFT", "TOPLEFT", "BOTTOMLEFT", "BOTTOMLEFT")
    local right = SizeHandle("RIGHT", EDGE, nil, "TOPRIGHT", "TOPRIGHT", "BOTTOMRIGHT", "BOTTOMRIGHT")
    -- Corners: made after the edges and one level higher, so a corner wins where they overlap.
    for _, corner in ipairs({ "TOPLEFT", "TOPRIGHT", "BOTTOMLEFT", "BOTTOMRIGHT" }) do
        local handle = SizeHandle(corner, CORNER, CORNER, corner, corner)
        handle:SetFrameLevel(top:GetFrameLevel() + 1)
    end
    grip:SetFrameLevel(top:GetFrameLevel() + 2)

    button = CreateFrame("Button", nil, frame, "UIPanelButtonTemplate")
    button:SetWidth(56)
    button:SetHeight(22)
    button:SetPoint("BOTTOMRIGHT", frame, "BOTTOMRIGHT", -10, 12)
    button:SetText("Send")
    button:SetScript("OnClick", function()
        if state.activeId then
            Stop()
        else
            Submit()
        end
    end)

    input = CreateFrame("EditBox", "AICompanionInput", frame, "InputBoxTemplate")
    input:SetAutoFocus(false)
    input:SetHeight(20)
    input:SetPoint("BOTTOMLEFT", frame, "BOTTOMLEFT", 18, 13)
    input:SetPoint("BOTTOMRIGHT", button, "BOTTOMLEFT", -6, 1)
    input:SetMaxBytes(MAX_REQUEST_BYTES)
    -- Up and down recall earlier questions, using the input box's own history (the client has no
    -- arrow-key event to build one by hand). Without this call the client wants Alt held.
    input:SetAltArrowKeyMode(false)
    -- The box's history is a ring: down from the newest question wraps around to the oldest. An
    -- invisible marker is put in as the oldest entry, so that wrap lands on the marker, and the
    -- box is emptied when it shows up (see OnTextChanged below). The ring is made much larger
    -- than the number of questions kept, so new questions do not push the marker out.
    input:SetHistoryLines(HISTORY_RING)
    input:AddHistoryLine(HISTORY_END)
    for _, line in ipairs(db.inputHistory or {}) do
        input:AddHistoryLine(line)
    end
    -- A slash as the first character means a chat command, not a question: hand over to the normal
    -- chat box with the slash already typed.
    input:SetScript("OnTextChanged", function(self, userInput)
        local text = self:GetText()
        if userInput and askKeyAt and GetTime() - askKeyAt < 0.5 and text ~= askTextBefore then
            -- The character of the key that opened the box (see AICompanion_Ask): back to the text
            -- that was there, with the cursor at its end.
            askKeyAt = nil
            self:SetText(askTextBefore)
            self:SetCursorPosition(#askTextBefore)
        elseif text == HISTORY_END then
            -- Down past the newest question (or up past the oldest): an empty box.
            self:SetText("")
        elseif userInput and text == "/" then
            self:SetText("")
            self:ClearFocus()
            ChatFrame_OpenChat("/")
        end
    end)
    input:SetScript("OnEnterPressed", Submit)
    -- Escape closes the panel in one press, also while the cursor is in the box. What was typed
    -- stays in the box for the next time.
    input:SetScript("OnEscapePressed", function(self)
        self:ClearFocus()
        frame:Hide()
    end)

    -- Shift-click on an item (bags, character, loot), quest or spell puts its link in the box while
    -- the cursor is in it, as in the chat box.
    local linkedAt
    hooksecurefunc("ChatEdit_InsertLink", function(link)
        if link and input:IsVisible() and input:HasFocus()
            and #input:GetText() + #link <= MAX_REQUEST_BYTES then
            input:Insert(link)
            linkedAt = GetTime()
        end
    end)
    -- The client does not know the link was used, so for a stack it goes on to ask how many to split.
    hooksecurefunc("OpenStackSplitFrame", function()
        if linkedAt == GetTime() then
            StackSplitFrame:Hide()
        end
    end)

    frame:SetScript("OnUpdate", function()
        if needsResize and GetTime() - resizedAt >= 0.1 then
            -- Follow the border while it is being dragged. Another width wraps every line anew, so not each frame.
            needsResize = false
            resizedAt = GetTime()
            child:SetWidth(frame:GetWidth() - TEXT_MARGIN)
            needsLayout = true
            -- Another height moves the end of the text, also where no line has moved.
            needsScroll = true
            layoutPending = true
        end
        if needsLayout then
            Relayout()
        end
        AnimateStatus()
        UpdatePendingTooltip()
        UpdateLateLines()
        ResumeLinkTooltip()
        if hoverOwner and GameTooltip:IsOwned(hoverOwner) then
            -- Follows the cursor along the link, as ANCHOR_CURSOR did.
            PlaceLinkTooltip()
        end
        UpdateCompare()
        if needsScroll then
            needsScroll = false
            settleFrames = 3
        end
        if settleFrames > 0 then
            settleFrames = settleFrames - 1
            scroll:UpdateScrollChildRect()
            local range = scroll:GetVerticalScrollRange()
            if stickToEnd then
                scroll:SetVerticalScroll(range)
            elseif restoreOffset then
                scroll:SetVerticalScroll(math.min(restoreOffset, range))
            end
            if settleFrames == 0 then
                layoutPending = false
                restoreOffset = nil
                needsLinkRefresh = true
                UpdateJumpButton()
            end
        elseif needsLinkRefresh then
            needsLinkRefresh = false
            RefreshLinks()
        end
        local timeout = state.ready and RESPONSE_TIMEOUT or HANDSHAKE_TIMEOUT
        if state.activeId and GetTime() - state.lastActivity > timeout then
            -- The server is told too: it would otherwise keep the question open and refuse the next one.
            if state.ready then
                SendRaw("CANCEL~" .. state.activeId)
            end
            local begun = current ~= nil
            FinishAnswer()
            if begun then
                Note("The answer broke off here: no response from the server.", COLOR_ERROR)
            elseif state.ready then
                Note("No response from the server.", COLOR_ERROR)
            else
                Note("The server does not have the AI companion module loaded.", COLOR_ERROR)
            end
        end
    end)

    if #state.entries == 0 then
        Note("Ask anything about your character, quests, gear or talents. /ai options for font and size.")
    else
        Relayout()
    end
end

----------------------------------------------------------------------
-- Events and slash command
----------------------------------------------------------------------

local events = CreateFrame("Frame")
events:RegisterEvent("PLAYER_LOGIN")
events:RegisterEvent("PLAYER_LOGOUT")
events:RegisterEvent("CHAT_MSG_ADDON")
events:SetScript("OnEvent", function(_, event, prefix, message, _, sender)
    if event == "PLAYER_LOGIN" then
        AICompanionDB = AICompanionDB or {}
        db = AICompanionDB
        -- The default font changed from Arial Narrow 14 to Friz Quadrata 12. Settings saved with
        -- the old default are moved over once; a font the player picked on purpose is kept.
        if not db.fontDefaultsVersion then
            if db.font == 1 and db.fontSize == 14 then
                db.font, db.fontSize = nil, nil
            end
            db.fontDefaultsVersion = 2
        end
        -- The same for the space of an empty line, which was 7 pixels. Once: a 7 the player picks later stays.
        if not db.gapDefaultsVersion then
            if db.paragraphGap == 7 then
                db.paragraphGap = nil
            end
            db.gapDefaultsVersion = 1
        end
        for key, value in pairs(DEFAULTS) do
            if db[key] == nil then
                db[key] = value
            end
        end
        -- The comma asks the AI, unless the player gave the action another key or uses the comma
        -- for something else. Set for this session only; the player's saved bindings are untouched.
        if not GetBindingKey("AICOMPANION_ASK") and (GetBindingAction(",") or "") == "" then
            SetBinding(",", "AICOMPANION_ASK")
        end
        if db.keepTranscript and db.transcript then
            -- What the links in the saved text need for their tooltips.
            npcInfo = db.npcInfo or npcInfo
            dungeonInfo = db.dungeonInfo or dungeonInfo
            memberInfo = db.memberInfo or memberInfo
            placeNames = db.placeNames or placeNames
            keptWays = db.wayInfo
            objectInfo = db.objectInfo or objectInfo
            questInfo = db.questInfo or questInfo
            skillInfo = db.skillInfo or skillInfo
            recipeInfo = db.recipeInfo or recipeInfo
            state.restoredEntries = #db.transcript > 0
            for _, saved in ipairs(db.transcript) do
                local entry = { prefix = saved.prefix, text = saved.text, continued = saved.continued,
                    answer = saved.answer }
                -- Saved before answers got the "AI:" label; continued parts follow their start.
                if entry.prefix and entry.prefix:find("Companion:|r", 1, true) then
                    entry.prefix, entry.answer = "", true
                elseif entry.continued and state.entries[#state.entries]
                    and state.entries[#state.entries].answer and saved.answer == nil then
                    entry.answer = true
                end
                table.insert(state.entries, entry)
            end
            if db.atEnd == false and db.scrollOffset then
                stickToEnd = false
                restoreOffset = db.scrollOffset
            end
        end
        CreateUI()
        CreateOptions()
        SendHello()
    elseif event == "PLAYER_LOGOUT" then
        db.transcript, db.npcInfo, db.dungeonInfo, db.memberInfo, db.placeNames = nil, nil, nil, nil, nil
        db.objectInfo, db.wayInfo, db.questInfo, db.skillInfo, db.recipeInfo = nil, nil, nil, nil, nil
        if db.keepTranscript then
            db.transcript = {}
            for _, entry in ipairs(state.entries) do
                table.insert(db.transcript,
                    { prefix = entry.prefix, text = entry.text, continued = entry.continued, answer = entry.answer })
            end
            db.npcInfo, db.dungeonInfo = npcInfo, dungeonInfo
            db.memberInfo, db.placeNames, db.objectInfo = memberInfo, placeNames, objectInfo
            db.wayInfo, db.questInfo, db.skillInfo, db.recipeInfo = wayInfo, questInfo, skillInfo, recipeInfo
            -- And the place in it.
            db.atEnd = stickToEnd
            db.scrollOffset = (frame and frame:IsShown()) and scroll:GetVerticalScroll() or restoreOffset
        end
    elseif prefix == PREFIX and sender == UnitName("player") then
        OnServerMessage(message)
    end
end)

-- Key binding (Key Bindings -> AI Companion); see Bindings.xml.
BINDING_HEADER_AICOMPANION = "AI Companion"
BINDING_NAME_AICOMPANION_TOGGLE = "Show or hide the AI Companion panel"
BINDING_NAME_AICOMPANION_ASK = "Ask the AI Companion (open the panel and type)"

-- Opens the panel if it is closed and puts the cursor in its input box.
function AICompanion_Ask()
    if not frame then
        return
    end
    if not frame:IsShown() then
        frame:Show()
    end
    -- The key that got us here is also delivered to the box as a character, now that it has the
    -- cursor; OnTextChanged puts back what was in the box before. Taking the cursor selects the
    -- whole text (so typing would replace it), which is undone here.
    askTextBefore = input:GetText()
    input:SetFocus()
    input:HighlightText(0, 0)
    input:SetCursorPosition(#askTextBefore)
    askKeyAt = GetTime()
end

function AICompanion_Toggle()
    if not frame then
        return
    end
    if frame:IsShown() then
        frame:Hide()
    else
        frame:Show()
        input:SetFocus()
    end
end

-- Travel for other addons (our Zygor and LightHeaded patches call this on Alt-click).
-- zone: zone name or area id; x, y: zone-map percent (0-100). The server picks the
-- floor and brings party bots. Returns false when this server or character may not
-- travel, so the caller can fall back to its own method.
function AICompanion_CanTravel()
    return state.ready and state.travel or false
end

function AICompanion_TravelZoneXY(zone, x, y)
    x, y = tonumber(x), tonumber(y)
    if not AICompanion_CanTravel() or not zone or zone == "" or not x or not y then
        return false
    end
    zone = tostring(zone):gsub("~", "")
    SendAddonMessage(PREFIX, ("GO~zonexy~%s~%.2f~%.2f"):format(zone, x, y), "WHISPER", UnitName("player"))
    return true
end

-- kind: "npc" (creature entry: its nearest spawn, exact floor), "quest" (giver, or
-- turn-in NPC once taken) or "dungeon" (LFG dungeon id: the entrance).
function AICompanion_TravelTo(kind, id)
    id = tonumber(id)
    if not AICompanion_CanTravel() or not (kind == "npc" or kind == "quest" or kind == "dungeon")
        or not id or id <= 0 then
        return false
    end
    SendAddonMessage(PREFIX, "GO~" .. kind .. "~" .. id, "WHISPER", UnitName("player"))
    return true
end

SLASH_AICOMPANION1 = "/ai"
SLASH_AICOMPANION2 = "/aicompanion"
SlashCmdList["AICOMPANION"] = function(text)
    local command = text:lower():gsub("^%s+", ""):gsub("%s+$", "")
    if command == "" then
        AICompanion_Toggle()
    elseif command == "stop" then
        Stop()
    elseif command == "reset" then
        Reset()
    elseif command == "options" or command == "config" then
        OpenOptions()
    elseif command == "debug" then
        AICompanionDB.debug = not AICompanionDB.debug
        frame:Show()
        Note(AICompanionDB.debug and "Debug on: lookups and the model's notes to itself are shown."
            or "Debug off.")
    else
        Ask(text)
    end
end
