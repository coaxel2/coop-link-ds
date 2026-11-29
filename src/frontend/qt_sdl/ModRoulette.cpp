/*
    Pokémon Coop: the roulette mod in melonDS.  See ModRoulette.h.

    This program is free software: you can redistribute it and/or modify it under the
    terms of the GNU General Public License as published by the Free Software Foundation,
    either version 3 of the License, or (at your option) any later version.
*/

#include "ModRoulette.h"

#include "CoopBlackjack.h"
#include "CoopRoulette.h"
#include "NDS.h"
#include "NDSCart.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

using namespace melonDS;

namespace
{

// Where a game keeps its trainer block in the save, and how far the money is from the name.
// The name (16 bytes) and the trainer's two numbers (4 bytes) follow each other everywhere.
struct Layout
{
    int gen = 0;
    u32 nameInSave = 0;
    u32 moneyFromName = 0;
    u32 slots[2] = { 0, 0 };      // the save's copies (generation 4 keeps two)
    int slotCount = 1;
};

Layout layoutFor(const char* code)
{
    Layout l;
    const std::string c(code, 3);
    if (c == "IRE" || c == "IRD")           // Black 2, White 2: the money block is at 0x21100
    {
        l.gen = 5; l.nameInSave = 0x19404; l.moneyFromName = 0x21100 - 0x19404;
    }
    else if (c == "IRB" || c == "IRA")      // Black, White: 0x21200 (measured in Noire)
    {
        l.gen = 5; l.nameInSave = 0x19404; l.moneyFromName = 0x21200 - 0x19404;
    }
    else if (c == "CPU")                    // Platinum: name 0x68, money 0x7C
    {
        l.gen = 4; l.nameInSave = 0x68; l.moneyFromName = 0x14;
        l.slots[1] = 0x40000; l.slotCount = 2;
    }
    else if (c == "IPK" || c == "IPG" || c == "ADA" || c == "APA")  // HeartGold, SoulSilver, Diamond, Pearl
    {
        l.gen = 4; l.nameInSave = 0x64; l.moneyFromName = 0x14;
        l.slots[1] = 0x40000; l.slotCount = 2;
    }
    return l;
}

class DsMoney : public CoopRoulette::Money
{
public:
    NDS* nds = nullptr;

    bool read(u32& value) override
    {
        if (!locate()) return false;
        memcpy(&value, ram(copies.front()), 4);
        return true;
    }

    // Into every full copy of the save that still agrees with the live one: right after a
    // save, the game keeps two identical copies and either may be the live one.
    bool write(u32 value) override
    {
        if (!locate()) return false;
        u32 live;
        memcpy(&live, ram(copies.front()), 4);
        for (u32 a : copies)
        {
            u32 v;
            memcpy(&v, ram(a), 4);
            if (v == live) memcpy(ram(a), &value, 4);
        }
        return true;
    }

    const char* missing() const override
    {
        if (!layout.gen) return "JEU NON PRIS EN CHARGE";
        return "SAUVEGARDE UNE FOIS TA PARTIE";
    }

    void reset(const char* code)
    {
        layout = layoutFor(code);
        copies.clear();
        candidates = 0;
    }

    Layout layout;
    std::vector<u32> copies;    // the money in each full copy of the save, the live one first
    int candidates = 0;         // places where the name and numbers were found

private:
    u8* ram(u32 a) { return &nds->MainRAM[(a - 0x02000000) & nds->MainRAMMask]; }

    // Seconds of play, kept next to the name: the copy the game is playing goes on counting,
    // the one written at the last save stays behind.
    u32 playTime(u32 name)
    {
        const u32 at = name + (layout.gen == 5 ? 0x20 : 0x22);
        u16 hours;
        memcpy(&hours, ram(at), 2);
        return hours * 3600u + ram(at + 2)[0] * 60u + ram(at + 3)[0];
    }

    bool locate()
    {
        copies.clear();
        candidates = 0;
        if (!nds || !layout.gen) return false;
        NDSCart::CartCommon* cart = nds->NDSCartSlot.GetCart();
        if (!cart || !cart->GetSaveMemory()) return false;
        const u8* save = cart->GetSaveMemory();
        const u32 saveSize = cart->GetSaveMemoryLength();
        const u32 size = nds->MainRAMMask + 1;
        struct Copy { u32 money; u32 time; };
        std::vector<Copy> found;
        for (int s = 0; s < layout.slotCount; s++)
        {
            const u32 at = layout.slots[s] + layout.nameInSave;
            if (at < 4 || at + 0xFC > saveSize) continue;
            const u8* a = save + at;
            bool blank = true;
            for (int k = 0; k < 20; k++) blank = blank && (a[k] == 0xFF || a[k] == 0x00);
            if (blank) continue;
            for (u32 off = 4; off + 0xFC <= size; off += 2)
            {
                const u8* p = &nds->MainRAM[off];
                if (p[0] != a[0] || memcmp(p, a, 20) != 0) continue;
                candidates++;
                if (off + layout.moneyFromName + 4 > size) continue;
                // A copy of the save, not another structure holding the name: the trainer's
                // whole record agrees (generation 4: up to the party, which may have changed).
                const int span = layout.gen == 5 ? 0xFC : 0x30;
                int same = 0;
                for (int k = -4; k < span; k++) same += p[k] == a[k];
                if (same < (span + 4) * 4 / 5) continue;
                const u32 money = 0x02000000 + off + layout.moneyFromName;
                u32 v;
                memcpy(&v, ram(money), 4);
                if (v > 999999) continue;
                bool known = false;
                for (const Copy& c : found) known = known || c.money == money;
                if (!known) found.push_back({ money, playTime(0x02000000 + off) });
            }
        }
        if (found.empty()) return false;
        std::stable_sort(found.begin(), found.end(), [](const Copy& x, const Copy& y) { return x.time > y.time; });
        for (const Copy& c : found) copies.push_back(c.money);
        return true;
    }
};

struct State
{
    bool enabled = false;
    std::mutex lock;            // the drawing comes from another thread
    CoopBlackjack::Casino roulette;     // the roulette (Select) and the blackjack (Start)
    DsMoney money;
    const u8* rom = nullptr;
};

State gR;

}

void ModRoulette::Configure()
{
    // The roulette, the blackjack, or the money asked for in the launcher.
    gR.roulette.configure();
    gR.enabled = gR.roulette.any();
}

bool ModRoulette::Enabled()
{
    return gR.enabled;
}

u32 ModRoulette::Input(NDS* nds, u32 mask)
{
    if (!gR.enabled || !nds) return mask;
    NDSCart::CartCommon* cart = nds->NDSCartSlot.GetCart();
    if (!cart || !cart->GetROM()) return mask;
    std::lock_guard<std::mutex> g(gR.lock);
    if (gR.rom != cart->GetROM())
    {
        gR.rom = cart->GetROM();
        char code[5] = {};
        if (cart->GetROMLength() > 0x10) memcpy(code, gR.rom + 0x0C, 4);
        gR.money.reset(code);
    }
    gR.money.nds = nds;
    // DS keys: bits 0 to 9 are A, B, Select, Start, Right, Left, Up, Down, R, L, as in
    // CoopRoulette; 10 and 11 are X and Y.  A bit at 0 is a key held.
    const u32 held = ~mask & 0xFFF;
    const u32 out = gR.roulette.filter(held & 0x3FF, gR.money);
    const u32 extra = gR.roulette.isOpen() ? 0 : (held & 0xC00);
    return (mask & ~0xFFFu) | (~(out | extra) & 0xFFF);
}

bool ModRoulette::IsOpen()
{
    if (!gR.enabled) return false;
    std::lock_guard<std::mutex> g(gR.lock);
    return gR.roulette.isOpen();
}

void ModRoulette::Draw(u32* top, u32*)
{
    if (!gR.enabled || !top) return;
    std::lock_guard<std::mutex> g(gR.lock);
    gR.roulette.draw(256, 192, [top](int x, int y, u8 r, u8 g, u8 b) {
        top[y * 256 + x] = 0xFF000000u | (u32(r) << 16) | (u32(g) << 8) | u32(b);
    });
}

void ModRoulette::DebugString(char* out, int max)
{
    std::lock_guard<std::mutex> g(gR.lock);
    std::string copies;
    for (u32 a : gR.money.copies)
    {
        char one[12];
        snprintf(one, sizeof(one), " %08X", a);
        copies += one;
    }
    snprintf(out, max, "%s gen=%d candidates=%d copies=%s", gR.roulette.debug().c_str(), gR.money.layout.gen,
             gR.money.candidates, copies.c_str());
}

void ModRoulette::ForceNext(int number)
{
    std::lock_guard<std::mutex> g(gR.lock);
    gR.roulette.forceNext(number);
}
