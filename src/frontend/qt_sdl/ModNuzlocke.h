/*
    Pokémon Coop: the Soul Link and level cap mods in melonDS (generations 4 and 5).
    The rules, the saved state and the banners are shared with the other emulators
    (CoopNuzlocke.h); here is only where the party lives in the DS games and how it is
    encrypted.  The launcher turns them on with POKECOOP_MODS=soullink,plafond.

    The party is found by its shape: a capacity of 6, a count of 1 to 6, then that many
    Pokémon whose checksum is right.  Among the copies the game keeps (the save it plays on,
    battle copies), the one the trainer's block sits next to, as in the save's own layout, is
    the live one; it also gives the badges.

    This program is free software: you can redistribute it and/or modify it under the
    terms of the GNU General Public License as published by the Free Software Foundation,
    either version 3 of the License, or (at your option) any later version.
*/

#ifndef MODNUZLOCKE_H
#define MODNUZLOCKE_H

#include "types.h"

#include <string>
#include <vector>

namespace melonDS { class NDS; }

class ModNuzlocke
{
public:
    // Bridge frame tag of a Soul Link message ([tag][role][size u16][payload]).
    static const melonDS::u8 kTag = 0x5A;

    // From POKECOOP_MODS (and the other variables of CoopNuzlocke.h), once at start.
    static void Configure();
    static bool Enabled();

    // Emulation thread, after each NDS::RunFrame.
    static void FrameUpdate(melonDS::NDS* nds);

    // Bridge glue, emulation thread.  BuildPacket returns the payload size to send now
    // (0 = nothing due).
    static int BuildPacket(melonDS::u8* out, int max);
    static void OnPacket(const melonDS::u8* data, int len, const char* name);
    static void PeerJoined();

    // Draws the banners onto a 256x192 RGB32 copy of the top screen (any thread).
    static void Draw(melonDS::u32* top, melonDS::u32* bottom);

    // The party as whole records, for the trades between players (CoopTrade.h): generation 5,
    // whether the Nuzlocke mods are on or not.  Emulation thread.
    struct TradeMon
    {
        std::string name;       // UTF-8
        int level = 0;
        bool egg = false;
        bool fit = false;       // not an egg, HP left
        std::vector<melonDS::u8> data;
    };
    static bool TradeParty(melonDS::NDS* nds, std::vector<TradeMon>& out);
    static bool TradeValid(melonDS::NDS* nds, const melonDS::u8* data, int size);
    static bool TradeGive(melonDS::NDS* nds, int slot, const melonDS::u8* data, int size);

    // For the news told to the other players (CoopNews.h): the Pokédex's "caught" flags
    // (national number n at bit n-1), the party, the badges (-1: not known).  False when the
    // game cannot be read now.  Generation 5, HeartGold and SoulSilver, Platinum, Diamond and Pearl.  Emulation thread.
    struct NewsMon
    {
        melonDS::u64 id = 0;
        melonDS::u16 species = 0;
        bool egg = false;
        bool shiny = false;
    };
    static bool NewsState(melonDS::NDS* nds, std::vector<melonDS::u8>& owned, std::vector<NewsMon>& party, int& badges);
    // A Pokémon received from another player, in the Pokédex as the games do after a trade
    // (PKHeX Zukan4/Zukan5 SetDex, without the forms): caught, seen, its language.  Returns its
    // national number, 0 when nothing was written.  Emulation thread.
    static int TradeRegister(melonDS::NDS* nds, const melonDS::u8* data, int size);
    // After TradeGive: the Pokémon in `slot` evolves as the games do after a trade (the ROM's
    // evolution table: by trade, holding an item, for a given species), its stats, ability and
    // name (when it has none of its own) made again.  `sent`: the record given away for it.
    // Returns the national number it became, 0 when it did not evolve.  Emulation thread.
    static int TradeEvolve(melonDS::NDS* nds, int slot, const melonDS::u8* sent, int size);

    // Test lab.
    static void DebugLines(void (*line)(const char*));
    static std::string TradeDebug();             // where the trades see the party
    static bool LabSetHp(int slot, int hp);      // hp < 0: back to its maximum
    static bool LabSetExp(int slot, melonDS::u32 exp);
    static void LabTrace(const char* path, int frames);  // one line per frame: where the party is, slot 0
};

#endif // MODNUZLOCKE_H
