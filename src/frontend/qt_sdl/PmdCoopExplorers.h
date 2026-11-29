// Pokémon Mystery Dungeon: Explorers of Sky / Time / Darkness (DS) co-op.
//
// The three games share one engine.  Every RAM address and structure size lives in a table per game
// (kGames in the .cpp), selected by the ROM's game code: C2SP Sky, YFTP Time, YFYP Darkness (EU).
// Notes: docs/pmd/explorateurs.md.
//
// What it does:
//   * shows the other players where they are: in the guild / village (ground mode, same map) and in a dungeon
//     (same dungeon and same floor), with their own species, walking and turning, and their name above, only
//     while the player walks freely (no menu, dialogue or scene);
//   * gives players on the same dungeon floor the SAME floor: the dungeon's RNG seed generator is replaced by a
//     small ARM routine that derives the seed from (host seed, dungeon id, floor).  With no other player in the
//     room the game's own routine is put back.

#ifndef PMDCOOPEXPLORERS_H
#define PMDCOOPEXPLORERS_H

#include "types.h"

namespace melonDS { class NDS; }

class PmdCoopExplorers
{
public:
    static const melonDS::u8 kTag = 0xB6;       // bridge frame tag: [tag][role][size u16][payload]

    // True while one of the three cartridges runs.
    static bool Active();

    // Emulation thread, after each NDS::RunFrame.
    static void FrameUpdate(melonDS::NDS* nds);

    // The player's own role in the room (1 = host) and whether a link is up.
    static void SetRoom(int myRole, int peers);

    static int BuildPacket(melonDS::u8* out, int max);
    static void OnPacket(int role, const melonDS::u8* data, int len, const char* name);
    static bool TakeMessage(char* out, int max);

    // GUI thread: draws the others on 256x192 RGB32 copies of the screens (the world is on the bottom one).
    static void Draw(melonDS::u32* top, melonDS::u32* bottom);

    // Test lab.
    static void DebugString(char* out, int max);
    static void LabSeed(melonDS::u32 seed);                 // force the shared seed (0 = off)
    static void LabGhost(int species, int dx, int dy);      // a fake remote player next to us (species 0 = none)
};

#endif
