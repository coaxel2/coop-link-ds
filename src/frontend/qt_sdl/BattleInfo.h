/*
    Pokémon generations 4 and 5, in battle: while the move menu is open, shows
    above each move what it would do to the opponent (type effectiveness,
    estimated damage, accuracy, side effects).  Nothing is written to the game:
    it reads the battle's memory and the cart's own move table, so a rebalanced
    or randomized game shows its real values.

    The estimate leaves out what the battle's memory does not give simply:
    weather, screens, held items and burns on generation 5.

    This program is free software: you can redistribute it and/or modify it
    under the terms of the GNU General Public License as published by the Free
    Software Foundation, either version 3 of the License, or (at your option)
    any later version.
*/

#ifndef BATTLEINFO_H
#define BATTLEINFO_H

#include "types.h"

namespace melonDS { class NDS; }

class BattleInfo
{
public:
    // Command line: on, and whether this party uses the modern type chart.
    static void Configure(bool modernTypes);

    // Emulation thread, after each frame.
    static void FrameUpdate(melonDS::NDS* nds);

    // Draws onto 256x192 RGB32 copies of the screens (any thread).  Only opaque
    // pixels: an empty layer works too.  onTop: the bottom screen is small or hidden
    // in the window's layout, so the same figures also go on the top screen.
    static void Draw(melonDS::u32* top, melonDS::u32* bottom, bool onTop);

    // One-line internal state, for the test lab.
    static void DebugString(char* out, int max);

    // What the four move lines say (test lab and self-check).
    static void DebugLines(char* out, int max);
};

#endif // BATTLEINFO_H
