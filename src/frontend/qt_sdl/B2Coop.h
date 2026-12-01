/*
    Copyright 2016-2026 melonDS team

    This file is part of melonDS.

    melonDS is free software: you can redistribute it and/or modify it under
    the terms of the GNU General Public License as published by the Free
    Software Foundation, either version 3 of the License, or (at your option)
    any later version.

    melonDS is distributed in the hope that it will be useful, but WITHOUT ANY
    WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
    FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

    You should have received a copy of the GNU General Public License along
    with melonDS. If not, see http://www.gnu.org/licenses/.
*/

// ---------------------------------------------------------------------------
// Pokémon Black 2 / White 2 co-op overlay.
//
// The unmodified game has no shared overworld, so this module shows the other
// players on your screen: each emulator reads its own player's position from
// emulated RAM, sends it over the fork's bridge link (same LAN / online relay
// session as Project PM), and draws the partners' overworld sprites on the top
// screen, projected with the game's own camera.  Sprites are decoded from the
// player's own ROM at run time; nothing from the game ships with the emulator.
//
// Env (debug tooling, inert for players):
//   MELONDS_B2_GHOST=<dx>,<dz>[,<flags>]   show a fake partner mirroring you,
//                                offset by that many tiles; flags are OR'ed into
//                                its presence flags (4 = on the bicycle)
// ---------------------------------------------------------------------------

#ifndef B2COOP_H
#define B2COOP_H

#include "types.h"

#include <utility>
#include <vector>

namespace melonDS { class NDS; }

class B2Coop
{
public:
    // Bridge frame tag of a presence frame ([tag][role][size u16][payload]).
    static const melonDS::u8 kTag = 0xB2;

    // Emulation thread, after each NDS::RunFrame: reads our player and the
    // camera, ages the remote players and prepares what DrawOverlay draws.
    static void FrameUpdate(melonDS::NDS* nds);

    // True while a Black 2 / White 2 cart runs: the bridge then carries our
    // presence frames instead of Project PM's mailboxes.
    static bool Active();
    // A battle between players (COMBATTRE) runs, or ended less than 3 s ago: the Soul Link and
    // the level cap leave it alone (the parties are put back after it).  Once a frame.
    static bool DuelOn();

    // Bridge glue, emulation thread.  BuildPacket returns the payload size to
    // send now (0 = nothing due this frame).
    static int BuildPacket(melonDS::u8* out, int max);
    static void OnPacket(int role, const melonDS::u8* data, int len, const char* name);

    // On-screen messages, one per call; false when there is none.
    static bool TakeMessage(char* out, int max);

    // Draws the partners onto a 256x192 RGB32 copy of the top screen.  Safe to
    // call from the GUI thread; does nothing when there is nothing to show.
    // transparentBase: `top` is an empty layer to blend later (OpenGL renderer),
    // so the shadow is written as translucent black instead of darkening a pixel.
    static void DrawOverlay(melonDS::u32* top, bool transparentBase = false);

    // The player's look (CoopLook.h): L and R held open a panel for the sex shown and the outfit
    // colour, sent to the other players.  Configure: once at start.  LookInput: emulation
    // thread, every frame, the DS key mask (a bit at 0 is a key held) the game gets; busy:
    // another panel has the keys.  LookOpen: the touch screen does not reach the game either.
    static void Configure();
    static melonDS::u32 LookInput(melonDS::u32 mask, bool busy);
    static bool LookOpen();
    // Test lab: the sex shown (-1: the game's own, -2: unchanged) and the outfit colour (-1: unchanged).
    static void LabLook(int sex, int colour);

    // The menu between two players (CoopTrade.h): A in front of another player opens it, to
    // trade a Pokémon or ask for a battle.  Its messages ride the bridge with their own tag
    // ([tag][role][size u16][payload]).  TradeInput: emulation thread, every frame, like
    // LookInput, with the player's own role in the room.  TradeTake: the next message to send
    // (its size, 0 when there is none).
    static const melonDS::u8 kTradeTag = 0xB4;
    static melonDS::u32 TradeInput(melonDS::NDS* nds, melonDS::u32 mask, bool busy, int myRole);
    static bool TradeOpen();
    static int TradeTake(melonDS::u8* out, int max);
    static void TradeReceive(int role, const melonDS::u8* data, int len);

    // Test lab: each hero's palette and its frame facing down (palette indices) in <dir>/hero0.txt, hero1.txt.
    static void LabHeroes(const char* dir);

    // One-line internal state, for the test lab.
    static void DebugString(char* out, int max);

    // A NARC archive from the cart: pointer and length of each of its files.
    static bool ReadNarc(const melonDS::u8* rom, melonDS::u32 romLen, const char* path,
                         std::vector<std::pair<const melonDS::u8*, melonDS::u32>>& out);
};

#endif // B2COOP_H
