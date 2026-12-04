/*
    Pokémon Coop: the Soul Link and level cap mods in melonDS.  See ModNuzlocke.h.

    This program is free software: you can redistribute it and/or modify it under the
    terms of the GNU General Public License as published by the Free Software Foundation,
    either version 3 of the License, or (at your option) any later version.
*/

#include "ModNuzlocke.h"
#include "B2Coop.h"
#include "CoopNames.h"
#include "Gen4Chars.h"

#include "CoopNuzlocke.h"
#include "CoopNotice.h"
#include "NDS.h"
#include "NDSCart.h"

#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

using namespace melonDS;

namespace
{

// Block order of the stored Pokémon: canonical block i (A, B, C, D) sits at position
// kBlockPosition[sv][i], sv = ((PID >> 13) & 31) (PKHeX, PokeCrypto.BlockPosition).
const u8 kBlockPosition[32][4] = {
    {0,1,2,3}, {0,1,3,2}, {0,2,1,3}, {0,3,1,2}, {0,2,3,1}, {0,3,2,1}, {1,0,2,3}, {1,0,3,2},
    {2,0,1,3}, {3,0,1,2}, {2,0,3,1}, {3,0,2,1}, {1,2,0,3}, {1,3,0,2}, {2,1,0,3}, {3,1,0,2},
    {2,3,0,1}, {3,2,0,1}, {1,2,3,0}, {1,3,2,0}, {2,1,3,0}, {3,1,2,0}, {2,3,1,0}, {3,2,1,0},
    {0,1,2,3}, {0,1,3,2}, {0,2,1,3}, {0,3,1,2}, {0,2,3,1}, {0,3,2,1}, {1,0,2,3}, {1,0,3,2},
};

const int kStored = 136;    // the boxed part of a Pokémon; the party adds its battle stats

u16 rd16(const u8* p) { return (u16)(p[0] | (p[1] << 8)); }
u32 rd32(const u8* p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
void wr16(u8* p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
void wr32(u8* p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }

void crypt(u8* p, int len, u32 seed)
{
    for (int i = 0; i + 1 < len; i += 2)
    {
        seed = 0x41C64E6Du * seed + 0x6073u;
        wr16(p + i, rd16(p + i) ^ (u16)(seed >> 16));
    }
}

u16 checksum(const u8* plain)
{
    u16 sum = 0;
    for (int i = 8; i < kStored; i += 2) sum = (u16)(sum + rd16(plain + i));
    return sum;
}

// Encrypted (as in RAM) to plain, blocks in canonical order.
void decrypt(const u8* in, int size, u8* out)
{
    const u32 pv = rd32(in);
    const u16 chk = rd16(in + 6);
    u8 tmp[kStored];
    memcpy(tmp, in, kStored);
    crypt(tmp + 8, kStored - 8, chk);
    memcpy(out, tmp, 8);
    const u8* order = kBlockPosition[(pv >> 13) & 31];
    for (int i = 0; i < 4; i++) memcpy(out + 8 + i * 32, tmp + 8 + order[i] * 32, 32);
    memcpy(out + kStored, in + kStored, size - kStored);
    crypt(out + kStored, size - kStored, pv);
}

// Plain to encrypted; the checksum is computed here.
void encrypt(const u8* plain, int size, u8* out)
{
    u8 tmp[256];
    memcpy(tmp, plain, size);
    wr16(tmp + 6, checksum(tmp));
    const u32 pv = rd32(tmp);
    const u16 chk = rd16(tmp + 6);
    memcpy(out, tmp, 8);
    const u8* order = kBlockPosition[(pv >> 13) & 31];
    for (int i = 0; i < 4; i++) memcpy(out + 8 + order[i] * 32, tmp + 8 + i * 32, 32);
    crypt(out + 8, kStored - 8, chk);
    memcpy(out + kStored, tmp + kStored, size - kStored);
    crypt(out + kStored, size - kStored, pv);
}

class DsGame : public CoopNuzlocke::Game
{
public:
    NDS* nds = nullptr;
    int gen = 0;                // 0: a game this mod does not know
    bool hgss = false, platinum = false, b2w2 = false;
    u32 partyAddr = 0;              // RAM address of the first Pokémon of the live party, 0 = none
    u32 candidates = 0;         // valid parties seen by the last search
    bool trainerFound = false;  // the live party was told apart by its trainer block
    u64 ids[6] = {};
    int count = 0;
    u32 lastSearch = 0;
    u32 failures = 0;           // frames in a row the live party did not read back
    u32 frame = 0;

    void reset(const char* code)
    {
        const std::string c(code, 3);
        gen = 0;
        hgss = c == "IPK" || c == "IPG";
        platinum = c == "CPU";
        b2w2 = c == "IRE" || c == "IRD";
        if (c == "IRB" || c == "IRA" || b2w2) gen = 5;
        else if (hgss || platinum || c == "ADA" || c == "APA") gen = 4;
        partyAddr = 0;
        candidates = 0;
        trainerFound = false;
        count = 0;
        lastSearch = 0;
        failures = 0;
        memset(ids, 0, sizeof(ids));
        others.clear();
        otherClocks.clear();
        live = false;
        stillChecks = 0;
    }

    int size() const { return gen == 5 ? 220 : 236; }

    u8* ram(u32 a) { return &nds->MainRAM[(a - 0x02000000) & nds->MainRAMMask]; }
    bool inRam(u32 a, u32 len) const { return a >= 0x02000000 && a - 0x02000000 + len <= nds->MainRAMMask + 1; }

    // A Pokémon that can be trusted: checksum, bad egg flag, sane values.
    bool decode(u32 at, u8* plain)
    {
        if (!inRam(at, size())) return false;
        return decodeBytes(ram(at), plain);
    }

    // The same for a record held anywhere (one received from another player).
    bool decodeBytes(const u8* p, u8* plain)
    {
        if (rd32(p) == 0 && rd16(p + 6) == 0) return false;
        decrypt(p, size(), plain);
        if (checksum(plain) != rd16(plain + 6)) return false;
        if (rd16(plain + 4) & 0x4) return false;                 // bad egg
        const u16 species = rd16(plain + 8);
        if (species < 1 || species > (gen == 5 ? 649 : 493)) return false;
        const u8 level = plain[0x8C];
        const u16 hp = rd16(plain + 0x8E), maxHp = rd16(plain + 0x90);
        if (level < 1 || level > 100 || maxHp < 1 || maxHp > 999 || hp > maxHp) return false;
        // The battle stats are outside the checksum: their level must fit the EXP on some curve.
        const u32 exp = rd32(plain + 0x10);
        for (int c = 0; c < 6; c++)
            if (CoopNuzlocke::expForLevel(c, level) <= exp && (level == 100 || exp < CoopNuzlocke::expForLevel(c, level + 1)))
                return true;
        return false;
    }

    // The party whose first Pokémon is at `first`: count of Pokémon, 0 when it is not one.
    int partyAt(u32 first)
    {
        if (!inRam(first - 8, 8 + 6 * size())) return 0;
        const u8* h = ram(first - 8);
        const u32 cap = rd32(h), n = rd32(h + 4);
        if (cap != 6 || n < 1 || n > 6) return 0;
        u8 plain[256];
        for (u32 i = 0; i < n; i++)
            if (!decode(first + i * size(), plain)) return 0;
        return (int)n;
    }

    // The trainer's name in the save layout, from the party's first Pokémon.
    u32 trainerName(u32 first) const
    {
        if (gen == 5) return first + (0x19404 - 0x18E08);
        return first - (platinum ? 0x38 : 0x34);
    }

    // The live party has its trainer block where the save puts it: the trainer's ID is the
    // one of a Pokémon it caught.
    bool hasTrainer(u32 first)
    {
        const u32 name = trainerName(first);
        if (!inRam(name, 0x20)) return false;
        const u32 tid = rd32(ram(name + 0x10));
        const int n = partyAt(first);
        u8 plain[256];
        for (int i = 0; i < n; i++)
            if (decode(first + i * size(), plain) && rd32(plain + 0x0C) == tid) return true;
        // A party made of other players' Pokémon only (after trades): generation 5 keeps the
        // trainer's name and numbers at a known place of the save, the same as next to the party.
        if (gen == 5)
        {
            NDSCart::CartCommon* cart = nds->NDSCartSlot.GetCart();
            const u8* save = cart ? cart->GetSaveMemory() : nullptr;
            if (save && cart->GetSaveMemoryLength() >= 0x19404 + 20)
            {
                const u8* kept = save + 0x19404;
                bool blank = true;
                for (int k = 0; k < 20; k++) blank = blank && (kept[k] == 0xFF || kept[k] == 0x00);
                if (!blank && memcmp(ram(name), kept, 20) == 0) return true;
            }
        }
        // Generation 4 the same (two Pokémon given away for two received is easy with the menu
        // between players): the trainer's name in the save's general block, in either of its two
        // copies (0 and 0x40000), at 0x64 (0x68 in Platinum), as next to the live party.
        if (gen == 4)
        {
            NDSCart::CartCommon* cart = nds->NDSCartSlot.GetCart();
            const u8* save = cart ? cart->GetSaveMemory() : nullptr;
            const u32 at = platinum ? 0x68 : 0x64;
            for (u32 copy : { 0u, 0x40000u })
            {
                if (!save || cart->GetSaveMemoryLength() < copy + at + 16) continue;
                const u8* kept = save + copy + at;
                bool blank = true;
                for (int k = 0; k < 16; k++) blank = blank && (kept[k] == 0xFF || kept[k] == 0x00);
                if (!blank && memcmp(ram(name), kept, 16) == 0) return true;
            }
        }
        return false;
    }

    // The save stays in memory more than once (the live one, the copies read from the card when
    // it was loaded, seen in HeartGold), the same party next to the same trainer in each: the
    // game counts the play time (hours, minutes, seconds, after the trainer's name) in its live
    // copy only.
    std::vector<u32> others;        // the other parties next to their trainer
    std::vector<u32> otherClocks;   // their play time when last looked at
    u32 myClock = 0;
    u32 clockFrame = 0;             // nds->NumFrames then
    bool live = false;              // the party's play time was seen going on
    int stillChecks = 0;            // checks in a row it did not

    u32 clockAt(u32 first)
    {
        const u32 at = trainerName(first) + (gen == 5 ? 0x20 : 0x22);
        return inRam(at, 4) ? rd32(ram(at)) : 0;
    }

    // Once a second until the party's play time is seen going on: the party whose time goes on
    // is the live one.  None for a few seconds: the live one was not readable when the party was
    // looked for (the save being loaded), looked for again.  Generation 4 only: generation 5
    // writes the play time into its save image when saving (seen in Black), not as it goes.
    void followLive()
    {
        if (live || !partyAddr || gen != 4) return;
        const u32 now = nds->NumFrames;
        if (now - clockFrame < 75) return;
        clockFrame = now;
        if (clockAt(partyAddr) != myClock)
        {
            live = true;            // this one is counting: the others are stale
            others.clear();
            otherClocks.clear();
            return;
        }
        for (size_t i = 0; i < others.size(); i++)
        {
            const u32 c = clockAt(others[i]);
            if (c != otherClocks[i] && partyAt(others[i]))
            {
                partyAddr = others[i];
                trainerFound = true;
                live = true;
                others.clear();
                otherClocks.clear();
                return;
            }
            otherClocks[i] = c;
        }
        if (++stillChecks >= 4) search();
    }

    void search()
    {
        lastSearch = frame;
        partyAddr = 0;
        candidates = 0;
        trainerFound = false;
        others.clear();
        otherClocks.clear();
        const u32 ramSize = nds->MainRAMMask + 1;
        for (u32 off = 0; off + 8 + 6 * size() <= ramSize; off += 4)
        {
            const u8* h = &nds->MainRAM[off];
            if (h[0] != 6 || h[1] | h[2] | h[3] || h[5] | h[6] | h[7] || h[4] < 1 || h[4] > 6) continue;
            const u32 first = 0x02000000 + off + 8;
            if (!partyAt(first)) continue;
            candidates++;
            // Battle copies have the same shape: only the one next to its trainer is live.
            if (!hasTrainer(first)) continue;
            if (!partyAddr)
            {
                partyAddr = first;
                trainerFound = true;
            }
            else
            {
                others.push_back(first);
                otherClocks.push_back(clockAt(first));
            }
        }
        myClock = partyAddr ? clockAt(partyAddr) : 0;
        clockFrame = nds->NumFrames;
        live = false;
        stillChecks = 0;
    }

    bool party(CoopNuzlocke::Mon (&out)[6], int& n) override
    {
        n = 0;
        if (!nds || !gen) return false;
        followLive();
        int got = partyAddr ? partyAt(partyAddr) : 0;
        if (got) failures = 0;
        else
        {
            // The game decrypts a Pokémon in place now and then, and a frame can end in the
            // middle: the party is looked for elsewhere only once it has stayed unreadable.
            if (partyAddr && ++failures < 30) return false;
            if (frame - lastSearch < 20) return false;
            failures = 0;
            search();
            got = partyAddr ? partyAt(partyAddr) : 0;
            if (!got) return false;
        }
        u8 plain[256];
        for (int i = 0; i < got; i++)
        {
            if (!decode(partyAddr + i * size(), plain)) return false;
            CoopNuzlocke::Mon& m = out[i];
            m.id = (u64)rd32(plain) | ((u64)rd32(plain + 0x0C) << 32);
            m.species = rd16(plain + 8);
            u16 place = rd16(plain + 0x80);
            if (gen == 4 && rd16(plain + 0x46)) place = rd16(plain + 0x46);
            m.location = place;
            m.egg = (rd32(plain + 0x38) >> 30) & 1;
            m.level = plain[0x8C];
            m.hp = rd16(plain + 0x8E);
            m.maxHp = rd16(plain + 0x90);
            m.exp = rd32(plain + 0x10);
            m.growth = curve(m.id, m.level, m.exp);
            ids[i] = m.id;
        }
        count = got;
        n = got;
        return true;
    }

    // Rewrites one Pokémon of the live party after `change` edited its plain copy; checked
    // before and after, so a Pokémon that is not exactly the expected one is never touched.
    template <typename Change>
    bool rewrite(int slot, Change change)
    {
        if (!nds || !gen || !partyAddr || slot < 0 || slot >= count) return false;
        return rewriteAt(partyAddr + slot * size(), ids[slot], change);
    }

    template <typename Change>
    bool rewriteAt(u32 at, u64 expected, Change change)
    {
        u8 plain[256], enc[256], check[256];
        if (!decode(at, plain)) return false;
        const u64 id = (u64)rd32(plain) | ((u64)rd32(plain + 0x0C) << 32);
        if (id != expected) return false;
        u8 edited[256];
        memcpy(edited, plain, size());
        if (!change(edited)) return false;
        encrypt(edited, size(), enc);
        memcpy(ram(at), enc, size());
        if (decode(at, check) && memcmp(check + 8, edited + 8, size() - 8) == 0) return true;
        // Should never happen: put the Pokémon back as it was.
        u8 back[256];
        encrypt(plain, size(), back);
        memcpy(ram(at), back, size());
        return false;
    }

    // The level cap during battles: the battle works on its own copies of the party's
    // Pokémon, in the same encrypted format; their EXP is brought back like the party's.
    // The EXP curve is not in the Pokémon: every level and EXP seen of it rules some curves
    // out, so the start of its level gets exact (a level 5 at 135 EXP, then at 178: medium).
    std::map<u64, u8> curves;       // id -> curves (bit c) every sighting fitted

    static u8 fits(int level, u32 exp)
    {
        u8 m = 0;
        for (int c = 0; c < 6; c++)
            if (CoopNuzlocke::expForLevel(c, level) <= exp && (level >= 100 || exp < CoopNuzlocke::expForLevel(c, level + 1)))
                m |= (u8)(1 << c);
        return m;
    }

    // The curve to hand to levelStart: among those still possible, the one whose level starts
    // highest, so the level is kept whichever it is.  0xFF when nothing is known.
    u8 curve(u64 id, int level, u32 exp)
    {
        const u8 now = fits(level, exp);
        if (!now) return 0xFF;
        auto it = curves.find(id);
        u8 m = it == curves.end() ? now : (u8)(it->second & now);
        if (!m) m = now;
        curves[id] = m;
        int best = -1;
        for (int c = 0; c < 6; c++)
            if ((m & (1 << c)) && (best < 0 || CoopNuzlocke::expForLevel(c, level) > CoopNuzlocke::expForLevel(best, level))) best = c;
        return (u8)best;
    }

    std::vector<int> caps;          // POKECOOP_LEVELCAPS, when "plafond" is on
    std::vector<u32> copies;        // where those copies were seen
    u32 copiesSearch = 0;
    u32 copyWrites = 0;             // test lab

    int cap()
    {
        if (caps.empty()) return 0;
        const int b = badges();
        if (b < 0) return 0;
        return caps[std::min<size_t>((size_t)b, caps.size() - 1)];
    }

    bool isPartySlot(u32 a) const
    {
        return partyAddr && a >= partyAddr && a < partyAddr + 6 * size() && (a - partyAddr) % size() == 0;
    }

    void clampCopies()
    {
        const int c = cap();
        if (c <= 0 || !partyAddr || count <= 0) { copies.clear(); return; }
        // Look for copies twice a second (a 4 MB pass on the PIDs only), keep them in between.
        if (frame - copiesSearch >= 30)
        {
            copiesSearch = frame;
            copies.clear();
            const u32 ramSize = nds->MainRAMMask + 1;
            for (u32 off = 0; off + size() <= ramSize; off += 4)
            {
                const u32 v = rd32(&nds->MainRAM[off]);
                for (int i = 0; i < count; i++)
                    if (v == (u32)ids[i] && !isPartySlot(0x02000000 + off)) { copies.push_back(0x02000000 + off); break; }
            }
        }
        u8 plain[256];
        for (u32 at : copies)
        {
            if (!decode(at, plain)) continue;
            const u64 id = (u64)rd32(plain) | ((u64)rd32(plain + 0x0C) << 32);
            bool ours = false;
            for (int i = 0; i < count; i++) ours = ours || ids[i] == id;
            if (!ours) continue;
            const int level = plain[0x8C];
            const u32 exp = rd32(plain + 0x10);
            if (level < c || level >= 100) continue;
            const u32 start = CoopNuzlocke::levelStart(level, exp, curve(id, level, exp));
            if (exp > start && rewriteAt(at, id, [start](u8* p) { wr32(p + 0x10, start); return true; }))
                copyWrites++;
        }
    }

    bool setHp(int slot, u16 hp) override
    {
        // A whole party at 0 HP outside a battle sends the game into a fade it never comes
        // out of (HeartGold, seen in the lab): the last Pokémon standing is never knocked out.
        if (hp == 0)
        {
            bool another = false;
            u8 plain[256];
            for (int i = 0; i < count && !another; i++)
                if (i != slot && decode(partyAddr + i * size(), plain) && !((rd32(plain + 0x38) >> 30) & 1)
                    && rd16(plain + 0x8E) > 0)
                    another = true;
            if (!another) return false;
        }
        return rewrite(slot, [hp](u8* p) {
            if (hp > rd16(p + 0x90)) return false;
            wr16(p + 0x8E, hp);
            return true;
        });
    }

    bool setExp(int slot, u32 exp) override
    {
        return rewrite(slot, [exp](u8* p) {
            wr32(p + 0x10, exp);
            return true;
        });
    }

    int badges() override
    {
        if (!nds || !gen || !partyAddr || !trainerFound) return -1;
        auto bits = [](u8 v) { int n = 0; for (; v; v &= v - 1) n++; return n; };
        if (gen == 5)
        {
            const u32 misc = partyAddr + ((b2w2 ? 0x21100u : 0x21200u) - 0x18E08u);
            if (!inRam(misc, 8)) return -1;
            return bits(ram(misc + 4)[0]);
        }
        const u32 name = trainerName(partyAddr);
        int n = bits(ram(name + 0x1A)[0]);
        if (hgss) n += bits(ram(name + 0x1F)[0]);
        return n;
    }
};

struct State
{
    FILE* trace = nullptr;
    int traceLeft = 0;
    bool enabled = false;
    std::mutex lock;            // the drawing comes from another thread
    CoopNuzlocke::Engine engine;
    DsGame game;
    const u8* rom = nullptr;
};

State gN;

bool attach(NDS* nds)
{
    if (!nds) return false;
    NDSCart::CartCommon* cart = nds->NDSCartSlot.GetCart();
    if (!cart || !cart->GetROM()) return false;
    if (gN.rom != cart->GetROM())
    {
        gN.rom = cart->GetROM();
        char code[5] = {};
        if (cart->GetROMLength() > 0x10) memcpy(code, gN.rom + 0x0C, 4);
        gN.game.reset(code);
    }
    gN.game.nds = nds;
    return gN.game.gen != 0;
}

}

void ModNuzlocke::Configure()
{
    std::lock_guard<std::mutex> g(gN.lock);
    gN.engine.configure();
    gN.enabled = gN.engine.enabled();
    gN.game.caps.clear();
    const char* mods = getenv("POKECOOP_MODS");
    const char* caps = getenv("POKECOOP_LEVELCAPS");
    if (mods && strstr(mods, "plafond") && caps)
        for (const char* p = caps; *p; )
        {
            const int v = atoi(p);
            if (v > 0 && v <= 100) gN.game.caps.push_back(v);
            const char* comma = strchr(p, ',');
            if (!comma) break;
            p = comma + 1;
        }
}

bool ModNuzlocke::Enabled()
{
    return gN.enabled;
}

void ModNuzlocke::FrameUpdate(NDS* nds)
{
    if (!gN.enabled) return;
    std::lock_guard<std::mutex> g(gN.lock);
    gN.game.frame++;
    if (!attach(nds)) return;
    if (B2Coop::DuelOn()) return;   // a battle between players: nothing of it counts (as on the GBA)
    gN.engine.frame(gN.game);
    gN.game.clampCopies();
    if (gN.trace && gN.traceLeft > 0)
    {
        DsGame& d = gN.game;
        fprintf(gN.trace, "%u addr=%08X cand=%u trainer=%d", d.frame, d.partyAddr, d.candidates, d.trainerFound ? 1 : 0);
        u8 plain[256];
        const u32 fixedAt[2] = { d.partyAddr, 0x02234934 };
        for (u32 at : fixedAt)
        {
            if (at && d.decode(at, plain))
                fprintf(gN.trace, " | %08X lv=%u hp=%u/%u exp=%u", at, plain[0x8C], rd16(plain + 0x8E), rd16(plain + 0x90), rd32(plain + 0x10));
            else
                fprintf(gN.trace, " | %08X invalid", at);
        }
        fprintf(gN.trace, " | %s\n", gN.engine.debug().c_str());
        if (--gN.traceLeft == 0) { fclose(gN.trace); gN.trace = nullptr; }
    }
}

void ModNuzlocke::LabTrace(const char* path, int frames)
{
    std::lock_guard<std::mutex> g(gN.lock);
    if (gN.trace) fclose(gN.trace);
    gN.trace = fopen(path, "wb");
    gN.traceLeft = frames;
}

int ModNuzlocke::BuildPacket(u8* out, int max)
{
    if (!gN.enabled) return 0;
    std::lock_guard<std::mutex> g(gN.lock);
    const std::vector<u8> msg = gN.engine.outgoing();
    if (msg.empty() || (int)msg.size() > max) return 0;
    memcpy(out, msg.data(), msg.size());
    return (int)msg.size();
}

void ModNuzlocke::OnPacket(const u8* data, int len, const char* name)
{
    if (!gN.enabled || len <= 0) return;
    std::lock_guard<std::mutex> g(gN.lock);
    gN.engine.receive(data, (size_t)len, name ? std::string(name) : std::string());
}

void ModNuzlocke::PeerJoined()
{
    if (!gN.enabled) return;
    std::lock_guard<std::mutex> g(gN.lock);
    gN.engine.peerJoined();
}

void ModNuzlocke::Draw(u32* top, u32*)
{
    if (top)
        CoopNotice::draw(256, 192, [top](int x, int y, u8 r, u8 g, u8 b) {
            top[y * 256 + x] = 0xFF000000u | (u32(r) << 16) | (u32(g) << 8) | u32(b);
        });
    if (!gN.enabled || !top) return;
    std::lock_guard<std::mutex> g(gN.lock);
    gN.engine.draw(256, 192, [top](int x, int y, u8 r, u8 g, u8 b) {
        top[y * 256 + x] = 0xFF000000u | (u32(r) << 16) | (u32(g) << 8) | u32(b);
    });
}

// ---------------------------------------------------------------------------
// Trades between players (CoopTrade.h): the live party as whole records
// ---------------------------------------------------------------------------

namespace
{

DsGame gTradeGame;          // its own view of the party: the Nuzlocke mods may be off
const u8* gTradeRom = nullptr;

bool tradeAttach(NDS* nds)
{
    if (!nds) return false;
    NDSCart::CartCommon* cart = nds->NDSCartSlot.GetCart();
    if (!cart || !cart->GetROM()) return false;
    if (gTradeRom != cart->GetROM())
    {
        gTradeRom = cart->GetROM();
        char code[5] = {};
        if (cart->GetROMLength() > 0x10) memcpy(code, gTradeRom + 0x0C, 4);
        gTradeGame.reset(code);
    }
    gTradeGame.nds = nds;
    gTradeGame.frame += 30;         // asked for now and then, not every frame: the searches are spaced by these
    return gTradeGame.gen == 5 || gTradeGame.gen == 4;
}


// The nickname (generation 5: UTF-16, generation 4: the game's characters; ended by 0xFFFF) as UTF-8.
std::string nickname(const u8* plain, int gen)
{
    std::string out;
    for (int i = 0; i < 11; i++)
    {
        u16 c = rd16(plain + 0x48 + i * 2);
        if (c == 0xFFFF || c == 0) break;
        if (gen == 4)
        {
            c = Gen4Chars::toUnicode(c);    // generation 4 keeps names in its own characters
            if (!c) continue;
        }
        if (c < 0x80) out += (char)c;
        else if (c < 0x800) { out += (char)(0xC0 | (c >> 6)); out += (char)(0x80 | (c & 0x3F)); }
        else { out += (char)(0xE0 | (c >> 12)); out += (char)(0x80 | ((c >> 6) & 0x3F)); out += (char)(0x80 | (c & 0x3F)); }
    }
    return out;
}

}

namespace
{

// UTF-8 to code points (the species' names of CoopNames.h).
std::vector<u16> codePoints(const char* s)
{
    std::vector<u16> out;
    for (const u8* p = (const u8*)s; *p;)
    {
        if (*p < 0x80) out.push_back(*p++);
        else if ((*p & 0xE0) == 0xC0 && p[1]) { out.push_back(u16(((p[0] & 0x1F) << 6) | (p[1] & 0x3F))); p += 2; }
        else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) { out.push_back(u16(((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F))); p += 3; }
        else p++;
    }
    return out;
}

// The species' name as the game writes it in a Pokémon without a nickname, in the Pokémon's
// language (its record, +0x17): generation 4 in capitals and its own characters, generation 5
// as it is.  False for a language or a letter not known: the name is then kept.
bool speciesNickname(int national, int gen, u8* plain)
{
    const int language = plain[0x17];
    std::vector<u16> name = codePoints(CoopNames::Species(national, language));
    if (name.empty() || name.size() > 10) return false;
    u16 out[11];
    for (size_t i = 0; i < name.size(); i++)
    {
        u16 c = name[i];
        if (gen == 4)
        {
            if (language != 1 && language != 8)    // the Latin games write them in capitals
            {
                if (c >= 'a' && c <= 'z') c = u16(c - 32);
                else if (c >= 0xE0 && c <= 0xFE && c != 0xF7) c = u16(c - 32);
            }
            c = Gen4Chars::fromUnicode(c);
            if (!c) return false;
        }
        out[i] = c;
    }
    out[name.size()] = 0xFFFF;
    for (size_t i = 0; i <= name.size(); i++) wr16(plain + 0x48 + i * 2, out[i]);
    return true;
}

}

int ModNuzlocke::TradeEvolve(NDS* nds, int slot, const u8* sent, int size)
{
    if (!tradeAttach(nds) || size != gTradeGame.size() || !gTradeGame.partyAddr) return 0;
    DsGame& g = gTradeGame;
    NDSCart::CartCommon* cart = nds->NDSCartSlot.GetCart();
    if (!cart || !cart->GetROM()) return 0;
    const int n = g.partyAt(g.partyAddr);
    if (slot < 0 || slot >= n) return 0;
    const u32 at = g.partyAddr + slot * g.size();
    u8 plain[256], gave[256];
    if (!g.decode(at, plain) || ((rd32(plain + 0x38) >> 30) & 1)) return 0;
    const u16 species = rd16(plain + 8);
    u16 item = rd16(plain + 0x0A);
    if (item == 229) return 0;                                  // Everstone
    const u16 sentSpecies = sent && g.decodeBytes(sent, gave) ? rd16(gave + 8) : 0;

    // The ROM's tables: one file a species.  Evolution: 7 entries (method, parameter, target).
    const char* evoPath = g.gen == 5 ? "a/0/1/9" : g.hgss ? "a/0/3/4" : "poketool/personal/evo.narc";
    const char* personalPath = g.gen == 5 ? "a/0/1/6" : g.hgss ? "a/0/0/2" : g.platinum ? "poketool/personal/pl_personal.narc"
                                                                                        : "poketool/personal/personal.narc";
    std::vector<std::pair<const u8*, u32>> evo, personal;
    const u8* rom = cart->GetROM();
    const u32 romLen = cart->GetROMLength();
    if (!B2Coop::ReadNarc(rom, romLen, evoPath, evo) || !B2Coop::ReadNarc(rom, romLen, personalPath, personal)) return 0;
    if (species >= evo.size() || evo[species].second < 42) return 0;
    u16 target = 0;
    for (int k = 0; k < 7 && !target; k++)
    {
        const u8* e = evo[species].first + k * 6;
        const u16 method = rd16(e), param = rd16(e + 2), to = rd16(e + 4);
        if (method == 5) target = to;                                           // by trade
        else if (method == 6 && param == item) { target = to; item = 0; }       // holding an item: it goes
        else if (method == 7 && g.gen == 5 && ((species == 588 && sentSpecies == 616) || (species == 616 && sentSpecies == 588)))
            target = to;                                                        // Karrablast for Shelmet
    }
    const u32 maxSpecies = g.gen == 5 ? 649 : 493;
    if (!target || target > maxSpecies || target >= personal.size()) return 0;
    const u8* base = personal[target].first;
    if (personal[target].second < 0x1B) return 0;

    // Its stats again: base stats of the new species, the same IVs, EVs, nature and level.
    wr16(plain + 8, target);
    wr16(plain + 0x0A, item);
    const u32 pid = rd32(plain), ivs = rd32(plain + 0x38);
    const int level = plain[0x8C];
    const int nature = g.gen == 5 ? plain[0x41] % 25 : int(pid % 25);
    u16 stats[6];
    for (int st = 0; st < 6; st++)
    {
        const int iv = (ivs >> (5 * st)) & 31, ev = plain[0x18 + st];
        const int core = (2 * base[st] + iv + ev / 4) * level / 100;
        if (st == 0) { stats[0] = u16(core + level + 10); continue; }
        int v = core + 5;
        // Natures: up the stat nature / 5, down nature % 5, over Attack, Defense, Speed, Sp. Atk, Sp. Def.
        if (nature / 5 != nature % 5)
        {
            if (nature / 5 == st - 1) v = v * 110 / 100;
            else if (nature % 5 == st - 1) v = v * 90 / 100;
        }
        stats[st] = u16(v);
    }
    const int oldMax = rd16(plain + 0x90);
    int hp = rd16(plain + 0x8E);
    if (hp) hp = std::max(1, hp + int(stats[0]) - oldMax);
    wr16(plain + 0x8E, u16(std::min<int>(hp, stats[0])));
    for (int st = 0; st < 6; st++) wr16(plain + 0x90 + st * 2, stats[st]);
    // Its ability: the same slot in the new species (generation 4 by the PID's lowest bit,
    // generation 5 by its bit 16, or the hidden one).
    if (g.gen == 5)
    {
        const u8 a1 = base[0x18], a2 = base[0x19], hidden = base[0x1A];
        u8 a = ((pid >> 16) & 1) && a2 ? a2 : a1;
        if ((plain[0x42] & 1) && hidden) a = hidden;
        plain[0x15] = a;
    }
    else
    {
        const u8 a1 = base[0x16], a2 = base[0x17];
        plain[0x15] = (pid & 1) && a2 ? a2 : a1;
    }
    if (!((ivs >> 31) & 1)) speciesNickname(target, g.gen, plain);   // no nickname of its own

    u8 enc[256], check[256], before[256];
    encrypt(plain, g.size(), enc);
    memcpy(before, g.ram(at), g.size());
    memcpy(g.ram(at), enc, g.size());
    if (!g.decode(at, check) || rd16(check + 8) != target)
    {
        memcpy(g.ram(at), before, g.size());   // should never happen: as it came
        return 0;
    }
    TradeRegister(nds, enc, g.size());
    return target;
}

bool ModNuzlocke::TradeParty(NDS* nds, std::vector<TradeMon>& out)
{
    out.clear();
    if (!tradeAttach(nds)) return false;
    DsGame& g = gTradeGame;
    CoopNuzlocke::Mon mons[6];
    int n = 0;
    if (!g.party(mons, n)) return false;
    for (int i = 0; i < n; i++)
    {
        const u32 at = g.partyAddr + i * g.size();
        u8 plain[256];
        if (!g.decode(at, plain)) { out.clear(); return false; }
        TradeMon m;
        m.name = nickname(plain, g.gen);
        m.level = mons[i].level;
        m.egg = mons[i].egg;
        m.fit = !mons[i].egg && mons[i].hp > 0;
        m.data.assign(g.ram(at), g.ram(at) + g.size());
        out.push_back(std::move(m));
    }
    return true;
}

bool ModNuzlocke::TradeValid(NDS* nds, const u8* data, int size)
{
    if (!data || !tradeAttach(nds) || size != gTradeGame.size()) return false;
    u8 plain[256];
    return gTradeGame.decodeBytes(data, plain);
}

bool ModNuzlocke::TradeGive(NDS* nds, int slot, const u8* data, int size)
{
    if (!TradeValid(nds, data, size)) return false;
    DsGame& g = gTradeGame;
    const int n = g.partyAddr ? g.partyAt(g.partyAddr) : 0;
    if (slot < 0 || slot >= n) return false;
    const u32 at = g.partyAddr + slot * g.size();
    u8 before[256], check[256];
    memcpy(before, g.ram(at), size);
    memcpy(g.ram(at), data, size);
    if (g.decode(at, check) && memcmp(g.ram(at), data, size) == 0) return true;
    memcpy(g.ram(at), before, size);    // should never happen: the Pokémon that was there comes back
    return false;
}

namespace
{

// The Pokédex block of the save image in memory (its mark checked), 0 when not found.
u32 pokedexAt(DsGame& g)
{
    u32 dex = 0;
    if (g.gen == 5) dex = g.partyAddr - 0x18E08u + (g.b2w2 ? 0x21400u : 0x21600u);
    else if (g.hgss) dex = g.partyAddr - 0x98u + 0x12B8u;
    else if (g.platinum) dex = g.partyAddr - 0xA0u + 0x1328u;     // PKHeX SAV4Pt
    else if (g.gen == 4) dex = g.partyAddr - 0x98u + 0x12DCu;     // Diamond and Pearl, PKHeX SAV4DP
    if (!dex || !g.inRam(dex, 0x600) || rd32(g.ram(dex)) != 0xBEEFCAFEu) return 0;
    return dex;
}

void setFlag(DsGame& g, u32 at, u32 bit, bool value = true)
{
    u8* b = g.ram(at + bit / 8);
    if (value) *b |= u8(1u << (bit % 8));
    else *b &= u8(~(1u << (bit % 8)));
}

bool getFlag(DsGame& g, u32 at, u32 bit) { return (g.ram(at + bit / 8)[0] >> (bit % 8)) & 1; }

}

int ModNuzlocke::TradeRegister(NDS* nds, const u8* data, int size)
{
    if (!data || !tradeAttach(nds) || size != gTradeGame.size() || !gTradeGame.partyAddr) return 0;
    DsGame& g = gTradeGame;
    u8 plain[256];
    if (!g.decodeBytes(data, plain) || ((rd32(plain + 0x38) >> 30) & 1)) return 0;   // eggs are not registered
    const u32 dex = pokedexAt(g);
    if (!dex) return 0;
    const u16 species = rd16(plain + 8);
    const u32 bit = species - 1u;
    const u8 genderBits = plain[0x40];
    const int gender = (genderBits & 4) ? 2 : (genderBits & 2) ? 1 : 0;
    const int lang = plain[0x17];
    if (g.gen == 5)
    {
        const u32 pid = rd32(plain), trainer = rd32(plain + 0x0C);
        const bool shiny = ((trainer & 0xFFFF) ^ (trainer >> 16) ^ (pid & 0xFFFF) ^ (pid >> 16)) < 8;
        const u32 caught = dex + 8, seen = caught + 0x54, shown = seen + 4 * 0x54;
        const u32 region = (shiny ? 2u : 0u) | u32(gender & 1);
        setFlag(g, seen + region * 0x54, bit);
        setFlag(g, caught, bit);
        bool any = false;
        for (u32 r = 0; r < 4; r++) any = any || getFlag(g, shown + r * 0x54, bit);
        if (!any) setFlag(g, shown + region * 0x54, bit);
        int index = lang - 1;
        if (index > 5) index--;
        if (species <= 493 && index >= 0 && index <= 5)
            setFlag(g, shown + 4 * 0x54 + (g.b2w2 ? 11 : 9) * 4, bit * 7 + index);
    }
    else
    {
        // Caught, seen, the genders seen (two flags: the first seen, the second), the language.
        const u32 caught = dex + 4, seenAt = caught + 0x40, first = seenAt + 0x40, second = first + 0x40;
        const bool female = gender == 1;
        if (!getFlag(g, seenAt, bit))
        {
            setFlag(g, first, bit, female);
            setFlag(g, second, bit, female);
        }
        else if (getFlag(g, first, bit) == getFlag(g, second, bit))
            setFlag(g, second, bit, female);
        setFlag(g, caught, bit);
        setFlag(g, seenAt, bit);
        int index = lang - 1;
        index = index == 3 ? 4 : index == 4 ? 3 : index > 5 ? 0 : index < 0 ? 1 : index;
        // Diamond and Pearl keep languages for 14 species only (PKHeX Zukan4 DPLangSpecies).
        static const u16 kDpLanguages[] = { 23, 25, 54, 77, 120, 129, 202, 214, 215, 216, 228, 278, 287, 315 };
        int slot = species;
        if (!g.hgss && !g.platinum)
        {
            slot = 0;
            for (int k = 0; k < 14; k++) if (kDpLanguages[k] == species) slot = k + 1;
        }
        if (slot) setFlag(g, dex + 0x108 + (g.hgss ? 0x3C : 0x20) + slot, u32(index & 7));
    }
    return species;
}

bool ModNuzlocke::NewsState(NDS* nds, std::vector<u8>& owned, std::vector<NewsMon>& party, int& badges)
{
    owned.clear();
    party.clear();
    badges = -1;
    if (!tradeAttach(nds)) return false;
    DsGame& g = gTradeGame;
    CoopNuzlocke::Mon mons[6];
    int n = 0;
    if (!g.party(mons, n) || !g.partyAddr) return false;
    // The save's blocks are in memory as one image, the live party in it: the Pokédex is found
    // from the party (PKHeX SAV5BW/SAV5B2W2, SAV4HGSS with its Zukan4).
    const u32 dex = pokedexAt(g);
    if (!dex) return false;
    const u32 at = dex + (g.gen == 5 ? 8 : 4), len = g.gen == 5 ? 0x54 : 0x40;
    owned.assign(g.ram(at), g.ram(at) + len);
    for (int i = 0; i < n; i++)
    {
        NewsMon m;
        m.id = mons[i].id;
        m.species = mons[i].species;
        m.egg = mons[i].egg;
        const u32 pid = (u32)m.id, trainer = (u32)(m.id >> 32);
        m.shiny = ((trainer & 0xFFFF) ^ (trainer >> 16) ^ (pid & 0xFFFF) ^ (pid >> 16)) < 8;
        party.push_back(m);
    }
    badges = g.badges();
    return true;
}

std::string ModNuzlocke::TradeDebug()
{
    char buf[120];
    snprintf(buf, sizeof(buf), "equipe=%08X vivante=%d autres_copies=%u temps=%08X", gTradeGame.partyAddr, gTradeGame.live ? 1 : 0,
             (unsigned)gTradeGame.others.size(), gTradeGame.partyAddr ? gTradeGame.clockAt(gTradeGame.partyAddr) : 0);
    return buf;
}

void ModNuzlocke::DebugLines(void (*line)(const char*))
{
    std::lock_guard<std::mutex> g(gN.lock);
    DsGame& d = gN.game;
    char buf[300];
    snprintf(buf, sizeof(buf), "nuz %s", gN.engine.debug().c_str());
    line(buf);
    snprintf(buf, sizeof(buf), "nuz gen=%d partyAddr=%08X candidates=%u trainer=%d badges=%d copies=%u copywrites=%u", d.gen,
             d.partyAddr, d.candidates, d.trainerFound ? 1 : 0, d.badges(), (unsigned)d.copies.size(), d.copyWrites);
    line(buf);
    CoopNuzlocke::Mon mons[6];
    int n = 0;
    if (!d.party(mons, n)) { line("nuz partyAddr: unreadable"); return; }
    for (int i = 0; i < n; i++)
    {
        const CoopNuzlocke::Mon& m = mons[i];
        snprintf(buf, sizeof(buf), "nuz slot%d id=%016llX species=%u (%s) lieu=%u oeuf=%d niv=%u pv=%u/%u exp=%u mort=%d", i,
                 (unsigned long long)m.id, m.species, CoopNuzlocke::speciesName(m.species), m.location, m.egg ? 1 : 0, m.level,
                 m.hp, m.maxHp, m.exp, gN.engine.isDead(m.id) ? 1 : 0);
        line(buf);
    }
}

bool ModNuzlocke::LabSetHp(int slot, int hp)
{
    std::lock_guard<std::mutex> g(gN.lock);
    CoopNuzlocke::Mon mons[6];
    int n = 0;
    if (!gN.game.party(mons, n) || slot < 0 || slot >= n) return false;
    // As the game does it (a knock-out in battle): without the last-standing guard of setHp.
    const u16 v = hp < 0 ? mons[slot].maxHp : (u16)hp;
    return gN.game.rewrite(slot, [v](u8* p) { wr16(p + 0x8E, v); return true; });
}

bool ModNuzlocke::LabSetExp(int slot, u32 exp)
{
    std::lock_guard<std::mutex> g(gN.lock);
    CoopNuzlocke::Mon mons[6];
    int n = 0;
    if (!gN.game.party(mons, n) || slot < 0 || slot >= n) return false;
    return gN.game.setExp(slot, exp);
}
