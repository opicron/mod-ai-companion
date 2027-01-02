/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef MOD_AI_COMPANION_PROTOCOL_H
#define MOD_AI_COMPANION_PROTOCOL_H

// Wire protocol between the AICompanion addon and this module.
//
// Transport: addon messages with prefix "AICMP", whispered to oneself. On the
// 3.3.5 wire that is a LANG_ADDON whisper whose text is "AICMP\t<payload>".
// A message is at most 255 bytes including the envelope.
//
//   client -> server                      server -> client
//   HELLO~<protocol>[~<answer>]           READY~<protocol>[~travel]~way[~history]~answer:<answer> | OFF~<reason>
//   REQ~<id>~<i>/<n>~<text chunk>         D~<id>~<escaped text>
//   CANCEL~<id>                           END~<id>
//   RESET                                 ERR~<id>~<reason>
//   GO~<kind>~<id>                        NOTE~<escaped text>
//   GO~zonexy~<zone>~<x>~<y>
//   WAY~<kind>~<id>                       WP~<zone id>~<x>~<y>~<zone name>~<title> | NOTE~<escaped text>
//                                         T~<id>~<tool name> <arguments>
//                                         K~<id>[~<place>]
//                                         X~<id>
//
// GO asks to be taken to a link's target (kind npc, quest, dungeon or object), or to
// a point on a zone map (zone = area id or English name, x and y = map
// percentages); the
// answer is a NOTE, which the addon prints as a line of its own. READY carries
// "travel" when the player may use GO, "way" when the server answers WAY, and "history" when
// it still remembers this login's conversation.
//
// HELLO carries the form of answer the player chose in the addon ("rows", "model" or "both", as AICompanion.Answer;
// empty: what that setting says) from protocol 7 on, and is sent again when the choice changes. READY says what the
// setting is.
//
// WAY asks where a link's target is, seen from where the player stands now (kinds as for GO): the
// addon sends it on a click on a link that no waypoint came with (see \Lp below). WP is the place,
// for the player's waypoint addon (x, y in percent of the zone map; title: what the waypoint is
// called); a target without a place on a zone map is answered with a NOTE that says so.
//
// One T per lookup the model makes, under the lookup's own name (find_items, not
// "find"), escaped like D text and cut short if long; the addon shows it as progress.
//
// K is a keepalive, sent about every 15 s while a question is open, so a slow
// answer is not given up on. Any message with the question's id counts as one,
// so an addon that does not know K still waits. While the question waits for a free worker,
// one more goes out whenever its place in the queue changes: 1 is the next to be taken, 0 says
// that it is being answered now. A K without a place says nothing about it.
//
// X takes back all text of the answer sent so far: the model said it before a lookup, or
// its call failed and is made again. The answer starts anew with the next D.
//
// Text in D messages is escaped so a message never contains a raw newline:
// backslash -> "\\", newline -> "\n". Carriage returns and other control
// characters are dropped.
//
// Because every backslash from the model is doubled, the server can embed its
// own sequences that the model cannot forge. Links use them, with fields
// separated by '^':
//   \Li<entry>^<quality>^<name>[^<made with>[^<takes>]]\E   item; the profession and skill that make it
//                                                        ("Engineering 240") from protocol 9; the ingredients of
//                                                        that same recipe ("3859x1,10505x2") from protocol 10
//   \Lq<id>^<level>^<title>[^<required level>^<status>]\E   quest; the level it is taken from and how far the
//                                                        player is with it (active, ready, failed, done; empty:
//                                                        none of these) from protocol 5
//   \Ln<entry>^<name>^<subname>^<levels>^<location>[^<reaction>]\E   NPC; how it stands to the player (hostile,
//                                                        unfriendly, neutral, friendly) from protocol 5
//   \Ld<id>^<name>^<type>^<entrance>[^<levels>]\E        dungeon or raid; levels ("18-25", the Dungeon
//                                                        Finder's) from protocol 4
//   \Lo<entry>^<name>^<location>[^<skill>]\E             game object (altar, chest, ...); skill ("Mining 175",
//                                                        what a herb or ore node needs) from protocol 4
//   \Ls<id>^<name>[^<needs>]\E                           spell (the client has the tooltip); for a recipe or an
//                                                        enchant the profession and skill it asks for
//                                                        ("Enchanting 300") from protocol 9
//   \Lh\E                                               nothing to draw: words that only the model reads, since
//                                                        the tooltip of the link in front says them. Protocol 9, for
//                                                        the ingredients of an item 10; an older addon gets the
//                                                        words, dim
//   \Lt<style>^<text>\E                                  a styled part of a row; style is d (dim),
//                                                        g (good), w (warn) or b (bad). Protocol 2.
//   \L$<copper>\E                                        an amount of money, drawn as coins. Protocol 2.
//   \Lp<zone id>^<x>^<y>^<zone name>[^<label>[^<walk>]]\E   place on a zone map (x, y in percent), shown as its
//                                                        label from protocol 3; the length of the walk that leads
//                                                        there ("372 yd SE", for the tooltip) from protocol 6
//   \Lp<zone id>^<x>^<y>^<zone name>^><distance>;<area>\E   a waypoint: where the thing in the link before it on
//                                                        the line stands ("440", "51.0", "29.3", "Tanaris",
//                                                        ">193 yd SW;Gadgetzan"). Not shown: the link's tooltip
//                                                        says it and a click on the link leads there. 0, 0: inside
//                                                        a dungeon, no place on a map. With no link before it on
//                                                        its line it is drawn at the line's end, as its area
//   \Lm<name>^<level>^<class>^<spec, role>^<item level>^<status>\E   character (group member)
//   \Lk<id>^<name>^<kind>^<skill>^<cap>^<rank>\E          profession; kind m(ain) or s(econdary), then what the
//                                                        player has in it: 0, 0 and nothing when it is not learned
//                                                        ("75", "150", "Journeyman"). Protocol 8; an older addon
//                                                        gets the name as words, with "(yours: 75)" behind it
// The addon turns these into hyperlinks. A link is never split across messages.
//
// The model asks for a link by writing [[item:ID]], [[quest:ID]], [[npc:ID]] or
// [[dungeon:ID]], and copies [[loc:ZONE:X:Y]] markers from tool results for places.

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace AICompanion
{
constexpr char             Envelope[] = "AICMP\t";
constexpr std::size_t      EnvelopeLength = sizeof(Envelope) - 1;
// 2: styled parts and money tokens; 3: place links with a label; 4: a node's skill and a dungeon's levels in links;
// 5: what NPC and quest links say of the player who asked, as it is when the link is sent; 6: how far a walk leads to a
// place, behind the label of its link; 7: the addon says which form of answer the player wants; 8: profession links;
// 9: the skill a recipe asks for in the link of what it makes, and no longer in the text; 10: likewise its ingredients
constexpr unsigned         ProtocolVersion = 10;
constexpr std::size_t      MaxWireLength = 255;
constexpr std::size_t      MaxIdLength = 8;
// Envelope + "D~" + id + "~" leaves this much for escaped text.
constexpr std::size_t      DeltaBudget = MaxWireLength - EnvelopeLength - 2 - MaxIdLength - 1;
// Longest "[[...]]" marker body the stream scanner waits for before treating "[[" as plain text.
constexpr std::size_t      MaxMarkerLength = 80;

// Request ids come from the client and are echoed back; keep them boring.
inline bool IsValidId(std::string_view id)
{
    if (id.empty() || id.size() > MaxIdLength)
        return false;
    for (char c : id)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')))
            return false;
    return true;
}

// Byte length of the UTF-8 sequence starting with this lead byte; 1 for
// anything that is not a valid lead byte, so garbage still makes progress.
inline std::size_t Utf8SequenceLength(unsigned char lead)
{
    if (lead < 0x80)
        return 1;
    if ((lead & 0xE0) == 0xC0)
        return 2;
    if ((lead & 0xF0) == 0xE0)
        return 3;
    if ((lead & 0xF8) == 0xF0)
        return 4;
    return 1;
}

// Takes escaped text from the front of `raw` (starting at `offset`) until
// `budget` bytes of output are filled, never splitting a UTF-8 sequence or an
// escape pair. Advances `offset` past what was consumed.
//
// A UTF-8 sequence cut off at the very end of `raw` is left unconsumed when
// `final` is false, because the rest of it may still be on its way; when
// `final` is true it is dropped.
inline std::string TakeEscapedPiece(std::string_view raw, std::size_t& offset, std::size_t budget, bool final)
{
    std::string out;
    out.reserve(budget);
    while (offset < raw.size())
    {
        unsigned char const c = static_cast<unsigned char>(raw[offset]);
        if (c == '\n')
        {
            if (out.size() + 2 > budget)
                break;
            out += "\\n";
            ++offset;
        }
        else if (c == '\\')
        {
            if (out.size() + 2 > budget)
                break;
            out += "\\\\";
            ++offset;
        }
        else if (c < 0x20 || c == 0x7F)
        {
            if (c == '\t')
            {
                if (out.size() + 1 > budget)
                    break;
                out += ' ';
            }
            ++offset;
        }
        else
        {
            std::size_t const length = Utf8SequenceLength(c);
            if (offset + length > raw.size())
            {
                if (final)
                    offset = raw.size();
                break;
            }
            if (out.size() + length > budget)
                break;
            out.append(raw.substr(offset, length));
            offset += length;
        }
    }
    return out;
}

// The front of `text` as what stands in `most` D messages (one more when the last link had no room behind the text
// before it): escaped, each [[kind:id]] marker as the token `resolve` makes of what is between its brackets (nothing:
// not a marker, its brackets go out as text), each token whole in one message. Advances `offset` past what was taken.
// Text that may still become a marker or a complete UTF-8 sequence is left unless `final`.
inline std::vector<std::string> DeltaPieces(std::string_view text, std::size_t& offset, std::size_t most, bool final,
    std::function<std::string(std::string_view)> const& resolve)
{
    std::vector<std::string> pieces;
    std::string piece;
    auto const flushPiece = [&]
    {
        if (piece.empty())
            return;

        pieces.push_back(std::move(piece));
        piece.clear();
    };

    while (pieces.size() < most && offset < text.size())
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
            ? resolve(text.substr(marker + 2, close - marker - 2)) : std::string();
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
    return pieces;
}
}

#endif
