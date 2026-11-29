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

#ifndef AUTOINTRO_H
#define AUTOINTRO_H

#include <string>

#include "types.h"

namespace melonDS { class NDS; }

// Skips the opening of a new Pokémon game, up to the moment the player can move.
// Asked for on the command line (--skip-intro), it presses the buttons by itself
// at full speed: the same keys a player would, on an unchanged ROM.  The name is
// typed as AAAAAAA, then replaced in memory by the player's.  Any key or touch
// from the player hands control back at once.
namespace AutoIntro
{

void Configure(bool female, const std::string& playerName);

// The keys of this frame.  humanKeys is the player's own mask (0 = pressed).
melonDS::u32 Input(melonDS::u32 humanKeys, bool humanTouch, melonDS::u32 keys);
bool Touch(melonDS::u16* x, melonDS::u16* y);
void AfterFrame(melonDS::NDS* nds);
bool FastForward();
bool TakeMessage(char* out, int max);

// Test lab.
void Cancel();
void DebugString(char* out, int max);

}

#endif // AUTOINTRO_H
