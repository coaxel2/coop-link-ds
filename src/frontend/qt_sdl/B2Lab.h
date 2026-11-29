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
// Scripted test lab (debug tooling, env-driven, inert for players).
//
//   MELONDS_LAB=<dir>   enable; commands are read from <dir>/cmd.txt
//
// cmd.txt: first line "id <n>" (a new, larger id starts a new script), then one
// command per line, run in order across frames:
//   press <KEYS> <frames>     hold keys (A,B,X,Y,L,R,START,SELECT,UP,DOWN,LEFT,RIGHT,
//                             comma separated), then release for one frame
//   wait <frames>
//   touch <x> <y> <frames>    touch the bottom screen
//   dump <file>               main RAM (4 MB) to <dir>/<file>
//   shot <file>               both screens, overlay included, as a 256x384 BMP
//   save <file> / load <file> savestate
//   peek <addr> <len>         hex dump into out.txt
//   watch <addr> <len> <frames> <file>   one hex row per frame into <dir>/<file>
//   fast on|off               unthrottled emulation
//   log <text>
// When the script ends, <dir>/out.txt gets "id <n> ok frame=<f>" plus the log.
// ---------------------------------------------------------------------------

#ifndef B2LAB_H
#define B2LAB_H

#include "types.h"

class EmuInstance;

class B2Lab
{
public:
    static bool Enabled();

    // Before NDS::SetKeyMask: returns the key mask with scripted presses applied.
    static melonDS::u32 Input(melonDS::u32 mask);

    // Scripted touch for this frame, if any.
    static bool Touch(melonDS::u16* x, melonDS::u16* y);

    // After NDS::RunFrame: runs the script's frame-synchronous commands.
    static void AfterFrame(EmuInstance* inst);

    // Savestate access for the script (EmuInstance keeps these private).
    static bool StateIO(EmuInstance* inst, bool save, const char* path);

    // Once the application exists: in the lab, no dialog ever reaches the screen (Qt would bring
    // it onto the desktop, with the system's alert sound).  Each one is written to <dir>/dialogs.txt
    // and closed at once.
    static void GuardDialogs();
};

#endif // B2LAB_H
