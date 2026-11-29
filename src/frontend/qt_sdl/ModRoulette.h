/*
    Pokémon Coop: the roulette mod in melonDS (generations 4 and 5).  Hold Select for half a
    second: a roulette opens on the top screen, where the player bets the game's money.
    The launcher turns it on with POKECOOP_MODS=roulette.  The rules and the drawing are
    shared with the other emulators (CoopRoulette.h); here is only where the money lives.

    The money is found through the save the game keeps in memory: the trainer's name and
    numbers, read from the cart's save, mark the trainer's block, and the money is a fixed
    distance away in the same layout.  A game never saved has nothing to find yet.

    This program is free software: you can redistribute it and/or modify it under the
    terms of the GNU General Public License as published by the Free Software Foundation,
    either version 3 of the License, or (at your option) any later version.
*/

#ifndef MODROULETTE_H
#define MODROULETTE_H

#include "types.h"

namespace melonDS { class NDS; }

class ModRoulette
{
public:
    // From POKECOOP_MODS, once at start.
    static void Configure();
    static bool Enabled();

    // Emulation thread, every frame: the DS key mask (a bit at 0 is a key held) the game gets.
    static melonDS::u32 Input(melonDS::NDS* nds, melonDS::u32 mask);

    // While it is open, the touch screen does not reach the game either.
    static bool IsOpen();

    // Draws onto 256x192 RGB32 copies of the screens (any thread).
    static void Draw(melonDS::u32* top, melonDS::u32* bottom);

    // Test lab.
    static void DebugString(char* out, int max);
    static void ForceNext(int number);
};

#endif // MODROULETTE_H
