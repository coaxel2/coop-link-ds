/*
    See BattleInfo.h.

    This program is free software: you can redistribute it and/or modify it
    under the terms of the GNU General Public License as published by the Free
    Software Foundation, either version 3 of the License, or (at your option)
    any later version.
*/

#include <stdio.h>
#include <string.h>

#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "B2Coop.h"
#include "BattleInfo.h"
#include "GPU.h"
#include "NDS.h"
#include "NDSCart.h"

using namespace melonDS;

namespace
{

int qMaxInt(int a, int b) { return a > b ? a : b; }

// ---------------------------------------------------------------------------
// Games
// ---------------------------------------------------------------------------

struct Profile
{
    int gen = 0;                // 0: not a game we know
    bool sequel = false;        // Black 2 / White 2
    const char* moveFile = nullptr;
    int rowY[2] = { 0, 0 };     // the text line of each row of move buttons
    int freeX = 0, freeY = 0;   // free room for the opponent's summary
    bool freeOneLine = false;   // it has to hold on one line
    u32 chooser4 = 0;           // generation 4, double battle: who is choosing, this far before the array (0: not known)
};

// The move buttons (2 x 2): text centred over each.
const int kColumnX[2] = { 64, 192 };

// The same figures in a band over the message box of the top screen, in the same
// arrangement as the buttons.  The opponent's line comes first.
const int kBandTop = 148, kBandBottom = 190;
const int kBandTitleY = 153;
const int kBandRowY[2] = { 166, 178 };

Profile profileFor(const char* code)
{
    Profile p;
    const std::string c(code, 3);
    if (c == "IRE" || c == "IRD")
    {
        p.gen = 5;
        p.sequel = true;
        p.moveFile = "a/0/2/1";
        p.rowY[0] = 28; p.rowY[1] = 77;
        p.freeX = 4; p.freeY = 150;
    }
    else if (c == "IRB" || c == "IRA")
    {
        p.gen = 5;
        p.moveFile = "a/0/2/1";
        p.rowY[0] = 28; p.rowY[1] = 77;
        p.freeX = 4; p.freeY = 150;
    }
    else if (c == "CPU")
    {
        p.gen = 4;
        p.moveFile = "poketool/waza/pl_waza_tbl.narc";
        p.rowY[0] = 21; p.rowY[1] = 80;
        p.freeY = 145; p.freeOneLine = true;
        p.chooser4 = 0xA40;     // measured in a real double battle: 0 then 2, and back on cancel
    }
    else if (c == "IPK" || c == "IPG")
    {
        p.gen = 4;
        p.moveFile = "a/0/1/1";
        p.rowY[0] = 21; p.rowY[1] = 80;
        p.freeY = 145; p.freeOneLine = true;
    }
    else if (c == "ADA" || c == "APA")
    {
        p.gen = 4;
        p.moveFile = "poketool/waza/waza_tbl.narc";
        p.rowY[0] = 21; p.rowY[1] = 80;
        p.freeY = 145; p.freeOneLine = true;
    }
    return p;
}

// ---------------------------------------------------------------------------
// Moves, from the cart
// ---------------------------------------------------------------------------

enum Status { StNone, StPara, StSleep, StFreeze, StBurn, StPoison, StConfuse, StToxic };
enum Stat { SNone, SAtk, SDef, SSpa, SSpd, SSpe, SAcc, SEva, SAll };

struct MoveData
{
    bool ok = false;
    int type = 0;               // 0..16: normal .. dark, without generation 4's "???" hole
    int category = 0;           // 0 status, 1 physical, 2 special
    int power = 0;
    int accuracy = 100;         // 0: never misses
    int priority = 0;
    int status = StNone;
    int statusChance = 0;       // 0: always, when it is the point of the move
    struct { int stat; int stages; } changes[3] = {};
    int changeChance = 0;
    bool changesSelf = false;
    int flinch = 0;
    int drain = 0;              // percent of the damage healed
    int recoil = 0;             // percent of the damage suffered
    int heal = 0;               // percent of the maximum HP healed
    bool highCrit = false;
};

std::vector<MoveData> loadMoves5(const std::vector<std::pair<const u8*, u32>>& files)
{
    std::vector<MoveData> out(files.size());
    for (size_t i = 1; i < files.size(); i++)
    {
        const u8* d = files[i].first;
        if (files[i].second < 36) continue;
        MoveData& m = out[i];
        m.ok = true;
        m.type = d[0];
        m.category = d[2];
        m.power = d[3];
        m.accuracy = d[4] > 100 ? 0 : d[4];
        m.priority = (s8)d[6];
        const int status = d[8] | (d[9] << 8);
        if (status >= 1 && status <= 6) m.status = status;
        // Toxic and Poison Fang badly poison; the table has no number of its own for it.
        if (m.status == StPoison && (i == 92 || i == 305)) m.status = StToxic;
        m.statusChance = d[10];
        m.highCrit = d[14] > 0;
        m.flinch = d[15];
        const int quality = d[1];
        const int amount = (s8)d[18];
        if (quality == 8) m.drain = amount;
        else if (amount < 0) m.recoil = -amount;
        m.heal = (s8)d[19] > 0 ? (s8)d[19] : 0;
        const int target = d[20];
        for (int k = 0; k < 3; k++)
        {
            m.changes[k].stat = d[21 + k] <= SAll ? d[21 + k] : SNone;
            m.changes[k].stages = (s8)d[24 + k];
        }
        m.changeChance = d[27];
        m.changesSelf = quality == 7 || ((quality == 2 || quality == 5) && (target == 6 || target == 7));
    }
    return out;
}

void change4(MoveData& m, int stat, int stages, bool self)
{
    for (auto& c : m.changes)
        if (c.stat == SNone)
        {
            c.stat = stat;
            c.stages = stages;
            break;
        }
    m.changesSelf = self;
}

// Generation 4 keeps an effect number where generation 5 has fields.
void effect4(MoveData& m, int e, int chance)
{
    switch (e)
    {
    case 1: m.status = StSleep; break;
    case 2: case 77: case 209: m.status = StPoison; m.statusChance = chance; m.highCrit = e == 209; break;
    case 3: case 8: m.drain = 50; break;
    case 4: case 125: case 200: case 253: case 273: m.status = StBurn; m.statusChance = chance; m.highCrit = e == 200; break;
    case 5: case 260: case 274: m.status = StFreeze; m.statusChance = chance; break;
    case 6: case 152: case 262: case 263: case 275: m.status = StPara; m.statusChance = chance; break;
    case 33: m.status = StToxic; break;
    case 49: case 199: m.status = StConfuse; break;
    case 66: m.status = StPoison; break;
    case 67: m.status = StPara; break;
    case 76: case 267: m.status = StConfuse; m.statusChance = chance; break;
    case 118: m.status = StConfuse; change4(m, SAtk, 2, false); break;
    case 166: m.status = StConfuse; change4(m, SSpa, 1, false); break;
    case 167: m.status = StBurn; break;
    case 202: m.status = StToxic; m.statusChance = chance; break;
    default: break;
    }
    switch (e)
    {
    case 253: case 262: m.recoil = 33; break;
    case 48: m.recoil = 25; break;
    case 198: m.recoil = 33; break;
    case 269: m.recoil = 50; break;
    case 39: case 43: m.highCrit = true; break;
    case 75: m.highCrit = true; m.flinch = chance; break;
    case 31: case 92: case 146: case 150: case 158: m.flinch = chance; break;
    case 273: case 274: case 275: m.flinch = 10; break;
    case 32: case 215: case 214: case 157: case 132: case 133: case 134: m.heal = 50; break;
    default: break;
    }
    m.changeChance = chance;
    switch (e)
    {
    case 10: change4(m, SAtk, 1, true); break;
    case 11: case 156: change4(m, SDef, 1, true); break;
    case 13: change4(m, SSpa, 1, true); break;
    case 16: case 108: change4(m, SEva, 1, true); break;
    case 18: case 68: change4(m, SAtk, -1, false); break;
    case 19: case 69: change4(m, SDef, -1, false); break;
    case 20: case 70: change4(m, SSpe, -1, false); break;
    case 23: case 73: change4(m, SAcc, -1, false); break;
    case 24: change4(m, SEva, -1, false); break;
    case 50: change4(m, SAtk, 2, true); break;
    case 51: change4(m, SDef, 2, true); break;
    case 52: change4(m, SSpe, 2, true); break;
    case 53: change4(m, SSpa, 2, true); break;
    case 54: change4(m, SSpd, 2, true); break;
    case 58: change4(m, SAtk, -2, false); break;
    case 59: change4(m, SDef, -2, false); break;
    case 60: change4(m, SSpe, -2, false); break;
    case 62: case 271: change4(m, SSpd, -2, false); break;
    case 71: change4(m, SSpa, -1, false); break;
    case 72: change4(m, SSpd, -1, false); break;
    case 138: change4(m, SDef, 1, true); break;
    case 139: change4(m, SAtk, 1, true); break;
    case 140: change4(m, SAll, 1, true); break;
    case 174: change4(m, SSpd, 1, true); break;
    case 182: change4(m, SAtk, -1, true); change4(m, SDef, -1, true); break;
    case 204: change4(m, SSpa, -2, true); break;
    case 205: change4(m, SAtk, -1, true); change4(m, SDef, -1, true); break;
    case 206: change4(m, SDef, 1, true); change4(m, SSpd, 1, true); break;
    case 208: change4(m, SAtk, 1, true); change4(m, SDef, 1, true); break;
    case 211: change4(m, SSpa, 1, true); change4(m, SSpd, 1, true); break;
    case 212: change4(m, SAtk, 1, true); change4(m, SSpe, 1, true); break;
    case 218: change4(m, SSpe, -1, true); break;
    case 229: change4(m, SDef, -1, true); change4(m, SSpd, -1, true); break;
    case 265: change4(m, SSpa, -2, false); break;
    case 276: change4(m, SSpa, 1, true); break;
    default: break;
    }
}

int type4(int t) { return t >= 10 ? t - 1 : t; }

std::vector<MoveData> loadMoves4(const std::vector<std::pair<const u8*, u32>>& files)
{
    std::vector<MoveData> out(files.size());
    for (size_t i = 1; i < files.size(); i++)
    {
        const u8* d = files[i].first;
        if (files[i].second < 16) continue;
        MoveData& m = out[i];
        m.ok = true;
        m.type = type4(d[4]);
        m.category = d[2] == 0 ? 1 : d[2] == 1 ? 2 : 0;
        m.power = d[3];
        m.accuracy = d[5];
        m.priority = (s8)d[10];
        effect4(m, d[0] | (d[1] << 8), d[7]);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Type chart: 0 no effect, 1 half, 2 normal, 4 double.
// ---------------------------------------------------------------------------

enum { Nor, Fig, Fly, Poi, Gro, Roc, Bug, Gho, Ste, Fir, Wat, Gra, Ele, Psy, Ice, Dra, Dar };

int effectiveness(int a, int d, bool modern)
{
    struct E { int against; int v; };
    static const std::vector<E> kTable[17] = {
        /* Nor */ { {Roc,1},{Gho,0},{Ste,1} },
        /* Fig */ { {Nor,4},{Fly,1},{Poi,1},{Roc,4},{Bug,1},{Gho,0},{Ste,4},{Psy,1},{Ice,4},{Dar,4} },
        /* Fly */ { {Fig,4},{Roc,1},{Bug,4},{Ste,1},{Gra,4},{Ele,1} },
        /* Poi */ { {Poi,1},{Gro,1},{Roc,1},{Gho,1},{Ste,0},{Gra,4} },
        /* Gro */ { {Fly,0},{Poi,4},{Roc,4},{Bug,1},{Ste,4},{Fir,4},{Gra,1},{Ele,4} },
        /* Roc */ { {Fig,1},{Fly,4},{Gro,1},{Bug,4},{Ste,1},{Fir,4},{Ice,4} },
        /* Bug */ { {Fig,1},{Fly,1},{Poi,1},{Gho,1},{Ste,1},{Fir,1},{Gra,4},{Psy,4},{Dar,4} },
        /* Gho */ { {Nor,0},{Gho,4},{Ste,1},{Psy,4},{Dar,1} },
        /* Ste */ { {Roc,4},{Ste,1},{Fir,1},{Wat,1},{Ele,1},{Ice,4} },
        /* Fir */ { {Roc,1},{Bug,4},{Ste,4},{Fir,1},{Wat,1},{Gra,4},{Ice,4},{Dra,1} },
        /* Wat */ { {Gro,4},{Roc,4},{Fir,4},{Wat,1},{Gra,1},{Dra,1} },
        /* Gra */ { {Fly,1},{Poi,1},{Gro,4},{Roc,4},{Bug,1},{Ste,1},{Fir,1},{Wat,4},{Gra,1},{Dra,1} },
        /* Ele */ { {Fly,4},{Gro,0},{Wat,4},{Gra,1},{Ele,1},{Dra,1} },
        /* Psy */ { {Fig,4},{Poi,4},{Ste,1},{Psy,1},{Dar,0} },
        /* Ice */ { {Fly,4},{Gro,4},{Ste,1},{Fir,1},{Wat,1},{Gra,4},{Ice,1},{Dra,4} },
        /* Dra */ { {Ste,1},{Dra,4} },
        /* Dar */ { {Fig,1},{Gho,4},{Ste,1},{Psy,4},{Dar,1} },
    };
    if (a < 0 || a > 16 || d < 0 || d > 16) return 2;
    // The "modern rules" option: Steel no longer resists Ghost and Dark.
    if (modern && d == Ste && (a == Gho || a == Dar)) return 2;
    for (const E& e : kTable[a])
        if (e.against == d) return e.v;
    return 2;
}

// ---------------------------------------------------------------------------
// The battle's Pokémon, in memory
// ---------------------------------------------------------------------------

struct Mon
{
    bool ok = false;
    u32 addr = 0;
    u16 species = 0, maxHp = 0, hp = 0, ability = 0, item = 0, weight = 0;
    u8 level = 0, id = 0, friendship = 0;
    bool active = false, burned = false;
    u16 stats[5] = {};          // attack, defense, sp. attack, sp. defense, speed
    u8 types[2] = {};
    u8 stages[7] = {};          // attack .. evasion, 6 = neutral
    struct { u16 id; u8 pp; u8 maxPp; } moves[4] = {};
};

const u32 kRam = 0x02000000;
const u32 kHeapFrom = 0x02200000, kHeapTo = 0x02400000;

// Generation 5: an array of these per side, twice (the battle's server and client).
const u32 kMon5Size = 0x224;

u16 ram16(const NDS* nds, u32 a) { return *(const u16*)&nds->MainRAM[(a - kRam) & nds->MainRAMMask & ~1u]; }
u8 ram8(const NDS* nds, u32 a) { return nds->MainRAM[(a - kRam) & nds->MainRAMMask]; }
u32 ram32(const NDS* nds, u32 a) { return *(const u32*)&nds->MainRAM[(a - kRam) & nds->MainRAMMask & ~3u]; }

// All checks first: this runs on every word of the heap when the menu opens.
Mon readMon5(const NDS* nds, u32 a)
{
    Mon m;
    m.addr = a;
    m.species = ram16(nds, a);
    if (m.species < 1 || m.species > 700) return m;
    m.maxHp = ram16(nds, a + 2);
    m.hp = ram16(nds, a + 4);
    if (m.maxHp < 1 || m.maxHp > 999 || m.hp > m.maxHp) return m;
    m.level = ram8(nds, a + 0xC);
    if (m.level < 1 || m.level > 100) return m;
    m.ability = ram16(nds, a + 0x130);
    if (m.ability > 170) return m;
    for (int i = 0; i < 7; i++)
    {
        m.stages[i] = ram8(nds, a + 0xF0 + i);
        if (m.stages[i] > 12) return m;
    }
    for (int i = 0; i < 5; i++)
    {
        m.stats[i] = ram16(nds, a + 0xE2 + i * 2);
        if (m.stats[i] < 1 || m.stats[i] > 999) return m;
    }
    bool anyMove = false;
    for (int i = 0; i < 4; i++)
    {
        const u32 e = a + 0xF8 + i * 14;
        m.moves[i].id = ram16(nds, e);
        m.moves[i].pp = ram8(nds, e + 2);
        m.moves[i].maxPp = ram8(nds, e + 3);
        if (m.moves[i].id > 700 || m.moves[i].pp > m.moves[i].maxPp) return m;
        anyMove |= m.moves[i].id != 0;
    }
    if (!anyMove) return m;
    m.types[0] = ram8(nds, a + 0xEC);
    m.types[1] = ram8(nds, a + 0xED);
    if (m.types[0] > 16 || m.types[1] > 16) return m;
    m.item = ram16(nds, a + 6);
    m.id = ram8(nds, a + 0xD);
    m.friendship = ram8(nds, a + 0xE);
    m.active = (ram8(nds, a + 0xF) & 0x80) != 0;
    m.weight = ram16(nds, a + 0x132);
    m.ok = true;
    return m;
}

// Generation 4: the Pokémon on the field, in turn: ours, theirs, and in a double
// battle our second and their second.
const u32 kMon4Size = 0xC0;

Mon readMon4(const NDS* nds, u32 a)
{
    Mon m;
    m.addr = a;
    m.species = ram16(nds, a);
    if (m.species < 1 || m.species > 500) return m;
    static const int kStage[7] = { 1, 2, 4, 5, 3, 6, 7 };   // their order: HP, Atk, Def, Spe, SpA, SpD, Acc, Eva
    int neutral = 0;
    for (int i = 0; i < 8; i++)
    {
        const u8 v = ram8(nds, a + 0x18 + i);
        if (v > 12) return m;
        if (v == 6) neutral++;
    }
    if (neutral < 2) return m;
    for (int i = 0; i < 7; i++) m.stages[i] = ram8(nds, a + 0x18 + kStage[i]);
    m.level = ram8(nds, a + 0x34);
    if (m.level < 1 || m.level > 100) return m;
    const s32 hp = (s32)(ram16(nds, a + 0x4C) | (ram16(nds, a + 0x4E) << 16));
    const u32 maxHp = ram16(nds, a + 0x50) | ((u32)ram16(nds, a + 0x52) << 16);
    if (maxHp < 1 || maxHp > 999 || hp < 0 || (u32)hp > maxHp) return m;
    m.hp = (u16)hp;
    m.maxHp = (u16)maxHp;
    static const int kStat[5] = { 2, 4, 8, 10, 6 };         // their order: Atk, Def, Spe, SpA, SpD
    for (int i = 0; i < 5; i++)
    {
        m.stats[i] = ram16(nds, a + kStat[i]);
        if (m.stats[i] < 1 || m.stats[i] > 999) return m;
    }
    bool anyMove = false;
    for (int i = 0; i < 4; i++)
    {
        m.moves[i].id = ram16(nds, a + 0xC + i * 2);
        m.moves[i].pp = ram8(nds, a + 0x2C + i);
        m.moves[i].maxPp = 0;
        if (m.moves[i].id > 500) return m;
        anyMove |= m.moves[i].id != 0;
    }
    if (!anyMove) return m;
    const u8 t1 = ram8(nds, a + 0x24), t2 = ram8(nds, a + 0x25);
    if (t1 > 17 || t2 > 17) return m;
    m.types[0] = (u8)type4(t1);
    m.types[1] = (u8)type4(t2);
    m.ability = ram8(nds, a + 0x27);
    m.weight = ram16(nds, a + 0x20);
    m.friendship = ram8(nds, a + 0x35);
    m.item = ram16(nds, a + 0x78);
    m.burned = (ram8(nds, a + 0x6C) & 0x10) != 0;
    m.active = true;
    m.ok = true;
    return m;
}

// ---------------------------------------------------------------------------
// One move against one opponent
// ---------------------------------------------------------------------------

int modified(int value, int stage)
{
    const int s = stage - 6;
    return s >= 0 ? value * (2 + s) / 2 : value * 2 / (2 - s);
}

// Abilities that change the result, by their number in the games.
enum
{
    AbVoltAbsorb = 10, AbWaterAbsorb = 11, AbFlashFire = 18, AbWonderGuard = 25, AbLevitate = 26,
    AbLightningRod = 31, AbHugePower = 37, AbThickFat = 47, AbPurePower = 74, AbMotorDrive = 78,
    AbHeatproof = 85, AbDrySkin = 87, AbAdaptability = 91, AbTechnician = 101, AbMoldBreaker = 104,
    AbTintedLens = 110, AbFilter = 111, AbScrappy = 113, AbStormDrain = 114, AbSolidRock = 116,
    AbMultiscale = 136, AbSapSipper = 157, AbTurboblaze = 163, AbTeravolt = 164,
};

bool ignoresAbilities(const Mon& me)
{
    return me.ability == AbMoldBreaker || me.ability == AbTurboblaze || me.ability == AbTeravolt;
}

// Moves whose power the table does not say.  0: not worked out here.
int variablePower(int id, const Mon& me, const Mon& foe)
{
    switch (id)
    {
    case 67: case 447:              // Low Kick, Grass Knot
    {
        const int w = foe.weight;
        return w >= 2000 ? 120 : w >= 1000 ? 100 : w >= 500 ? 80 : w >= 250 ? 60 : w >= 100 ? 40 : 20;
    }
    case 484: case 535:             // Heavy Slam, Heat Crash
    {
        if (!foe.weight) return 0;
        const int r = me.weight / foe.weight;
        return r >= 5 ? 120 : r >= 4 ? 100 : r >= 3 ? 80 : r >= 2 ? 60 : 40;
    }
    case 216: return qMaxInt(1, me.friendship * 2 / 5);             // Return
    case 218: return qMaxInt(1, (255 - me.friendship) * 2 / 5);     // Frustration
    case 175: case 179:             // Flail, Reversal
    {
        const int n = 48 * me.hp / me.maxHp;
        return n <= 1 ? 200 : n <= 4 ? 150 : n <= 9 ? 100 : n <= 16 ? 80 : n <= 32 ? 40 : 20;
    }
    case 284: case 323: return qMaxInt(1, 150 * me.hp / me.maxHp);  // Eruption, Water Spout
    case 378: case 462: return qMaxInt(1, 120 * foe.hp / foe.maxHp);// Wring Out, Crush Grip
    case 360:                       // Gyro Ball
    {
        const int mine = modified(me.stats[4], me.stages[4]), theirs = modified(foe.stats[4], foe.stages[4]);
        if (!mine) return 0;
        const int p = 25 * theirs / mine + 1;
        return p > 150 ? 150 : p;
    }
    case 486:                       // Electro Ball
    {
        const int mine = modified(me.stats[4], me.stages[4]), theirs = modified(foe.stats[4], foe.stages[4]);
        if (!theirs) return 0;
        const int r = mine / theirs;
        return r >= 4 ? 150 : r >= 3 ? 120 : r >= 2 ? 80 : r >= 1 ? 60 : 40;
    }
    default: return 0;
    }
}

struct Line
{
    std::string head;           // the effectiveness and damage: coloured
    u32 headColor = 0xFFFFFFFF;
    bool stopped = false;       // no effect at all on this opponent
};

const u32 kWhite = 0xFFFFFFFF, kGood = 0xFF7CFF7C, kWeak = 0xFFFFB060, kNone = 0xFFB0B0B0, kKo = 0xFFFFE050;

const char* statName(int s)
{
    static const char* k[] = { "", "ATT", "DEF", "ATS", "DFS", "VIT", "PREC", "ESQ", "TOUT" };
    return s >= 0 && s <= SAll ? k[s] : "";
}

const char* statusName(int s)
{
    static const char* k[] = { "", "PARA", "SOMMEIL", "GEL", "BRULURE", "POISON", "CONFUS", "TOXIK" };
    return s >= 0 && s <= StToxic ? k[s] : "";
}

// What comes first matters most: the rest is dropped when the line is full.
void addToken(std::string& rest, const std::string& t, int room)
{
    if ((int)(rest.size() + (rest.empty() ? 0 : 1) + t.size()) > room) return;
    if (!rest.empty()) rest += ' ';
    rest += t;
}

std::string effects(const MoveData& m, const std::string& first, int room)
{
    std::string r;
    if (!first.empty()) addToken(r, first, room);
    if (m.status != StNone)
    {
        std::string t = statusName(m.status);
        if (m.category != 0 && m.statusChance > 0 && m.statusChance < 100) t += " " + std::to_string(m.statusChance) + "%";
        addToken(r, t, room);
    }
    for (const auto& c : m.changes)
    {
        if (c.stat == SNone || !c.stages) continue;
        std::string t = std::string(m.changesSelf ? "TOI " : "ADV ") + statName(c.stat) + (c.stages > 0 ? "+" : "") + std::to_string(c.stages);
        if (m.category != 0 && m.changeChance > 0 && m.changeChance < 100) t += " " + std::to_string(m.changeChance) + "%";
        addToken(r, t, room);
    }
    if (m.flinch) addToken(r, "PEUR " + std::to_string(m.flinch) + "%", room);
    if (m.drain) addToken(r, "VOL PV " + std::to_string(m.drain) + "%", room);
    if (m.recoil) addToken(r, "RECUL " + std::to_string(m.recoil) + "%", room);
    if (m.heal) addToken(r, "SOIN " + std::to_string(m.heal) + "%", room);
    if (m.priority > 0) addToken(r, "PRIO+" + std::to_string(m.priority), room);
    if (m.priority < 0) addToken(r, "PRIO" + std::to_string(m.priority), room);
    if (m.highCrit) addToken(r, "CRIT+", room);
    return r;
}

int hitsOf(int id, int& maxHits)
{
    // 2 to 5 hits
    static const int k25[] = { 292, 140, 198, 331, 4, 3, 31, 154, 333, 42, 350, 131, 541 };
    for (int v : k25) if (v == id) { maxHits = 5; return 2; }
    static const int k2[] = { 155, 458, 24, 530, 544, 41 };
    for (int v : k2) if (v == id) { maxHits = 2; return 2; }
    if (id == 167) { maxHits = 3; return 3; }   // Triple Kick
    maxHits = 1;
    return 1;
}

Line describe(const MoveData& m, int id, const Mon& me, const Mon& foe, int gen, bool modern)
{
    Line l;
    const bool mold = ignoresAbilities(me);
    const int types[2] = { foe.types[0], foe.types[1] };
    const int t2 = types[1] != types[0] ? types[1] : -1;

    // Type effectiveness, in quarters: 4 is neutral.
    int eff = effectiveness(m.type, types[0], modern);
    eff = t2 >= 0 ? eff * effectiveness(m.type, t2, modern) : eff * 2;
    if (me.ability == AbScrappy && (m.type == Nor || m.type == Fig) && eff == 0)
    {
        // Ghost no longer stops these; the other type still counts.
        const int a = types[0] == Gho ? 2 : effectiveness(m.type, types[0], modern);
        const int b = t2 < 0 ? 2 : (t2 == Gho ? 2 : effectiveness(m.type, t2, modern));
        eff = a * b;
    }

    if (m.category == 0)
    {
        // The few status moves types can stop.
        bool stopped = id == 86 && (types[0] == Gro || types[1] == Gro);          // Thunder Wave
        if ((m.status == StPoison || m.status == StToxic)
            && (types[0] == Poi || types[1] == Poi || types[0] == Ste || types[1] == Ste)) stopped = true;
        if (m.status == StBurn && (types[0] == Fir || types[1] == Fir)) stopped = true;
        l.head = stopped ? "SANS EFFET" : "STATUT";
        l.headColor = kNone;
        l.stopped = stopped;
        return l;
    }

    // Abilities that stop a type.
    bool immune = eff == 0;
    if (!mold)
    {
        const int ab = foe.ability;
        if ((ab == AbLevitate && m.type == Gro) || (ab == AbVoltAbsorb && m.type == Ele) || (ab == AbMotorDrive && m.type == Ele)
            || (ab == AbWaterAbsorb && m.type == Wat) || (ab == AbDrySkin && m.type == Wat) || (ab == AbFlashFire && m.type == Fir)
            || (ab == AbWonderGuard && eff <= 4))
            immune = true;
        if (gen >= 5 && ((ab == AbLightningRod && m.type == Ele) || (ab == AbStormDrain && m.type == Wat) || (ab == AbSapSipper && m.type == Gra)))
            immune = true;
    }
    if (immune)
    {
        l.head = "SANS EFFET";
        l.headColor = kNone;
        l.stopped = true;
        return l;
    }

    const char* effText = eff == 16 ? "X4" : eff == 8 ? "X2" : eff == 4 ? "X1" : eff == 2 ? "X.5" : "X.25";
    l.headColor = eff > 4 ? kGood : eff < 4 ? kWeak : kWhite;

    int lo = -1, hi = -1;
    bool oneHit = false;
    switch (id)
    {
    case 49: lo = hi = 20; break;                   // Sonic Boom
    case 82: lo = hi = 40; break;                   // Dragon Rage
    case 69: case 101: lo = hi = me.level; break;   // Seismic Toss, Night Shade
    case 162: lo = hi = foe.hp / 2 > 0 ? foe.hp / 2 : 1; break;     // Super Fang
    case 12: case 32: case 90: case 329: oneHit = true; break;      // one-hit KO moves
    default: break;
    }

    int power = m.power;
    if (lo < 0 && !oneHit && power <= 1) power = variablePower(id, me, foe);

    if (lo < 0 && !oneHit && power > 0)
    {
        const bool physical = m.category == 1;
        int atk = modified(me.stats[physical ? 0 : 2], me.stages[physical ? 0 : 2]);
        int def = modified(foe.stats[physical ? 1 : 3], foe.stages[physical ? 1 : 3]);
        if (physical && (me.ability == AbHugePower || me.ability == AbPurePower)) atk *= 2;
        if (me.ability == AbTechnician && power <= 60) power = power * 3 / 2;
        if (!mold)
        {
            if (foe.ability == AbThickFat && (m.type == Fir || m.type == Ice)) atk /= 2;
            if (foe.ability == AbHeatproof && m.type == Fir) power /= 2;
            if (foe.ability == AbDrySkin && m.type == Fir) power = power * 5 / 4;
        }
        if (def < 1) def = 1;
        if (atk < 1) atk = 1;
        int base = ((2 * me.level / 5 + 2) * power * atk / def) / 50;
        if (physical && me.burned) base /= 2;
        base += 2;

        const bool stab = m.type == me.types[0] || m.type == me.types[1];
        const auto finish = [&](int rnd) {
            int x = base * rnd / 100;
            if (stab) x = me.ability == AbAdaptability ? x * 2 : x * 3 / 2;
            x = x * eff / 4;
            if (me.ability == AbTintedLens && eff < 4) x *= 2;
            if (!mold)
            {
                if ((foe.ability == AbFilter || foe.ability == AbSolidRock) && eff > 4) x = x * 3 / 4;
                if (foe.ability == AbMultiscale && foe.hp == foe.maxHp) x /= 2;
            }
            return x < 1 ? 1 : x;
        };
        lo = finish(85);
        hi = finish(100);
    }

    l.head = effText;
    if (oneHit)
    {
        l.head += " KO EN 1";
        l.headColor = kKo;
    }
    else if (lo < 0)
    {
        l.head += " VARIABLE";
    }
    else
    {
        int maxHits = 1;
        const int minHits = hitsOf(id, maxHits);
        const int pctLo = lo * 100 / foe.maxHp, pctHi = hi * 100 / foe.maxHp;
        // Far beyond its HP, the figures say nothing more.
        if (pctLo < 200)
            l.head += " " + std::to_string(pctLo) + (pctHi != pctLo ? "-" + std::to_string(pctHi) : std::string()) + "%";
        if (maxHits > 1)
            l.head += " X" + std::to_string(minHits) + (maxHits != minHits ? "-" + std::to_string(maxHits) : std::string());
        if (lo * minHits >= foe.hp) { l.head += " KO"; l.headColor = kKo; }
        else if (hi * maxHits >= foe.hp) { l.head += " KO?"; l.headColor = kKo; }
    }
    return l;
}

// Accuracy and side effects, in what the line has left.  31 characters fit over a button.
std::string restOfLine(const MoveData& m, int headSize)
{
    const std::string acc = m.accuracy > 0 && m.accuracy < 100 ? "P" + std::to_string(m.accuracy) : std::string();
    return effects(m, acc, 31 - headSize - 1);
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

struct Item
{
    int x = 0, y = 0;
    std::string text;
    u32 color = kWhite;
};

struct State
{
    bool enabled = false;
    bool modern = false;
    const u8* rom = nullptr;
    Profile profile;
    std::vector<MoveData> moves;

    bool menuOpen = false;
    u32 base = 0;               // first Pokémon of the array in use
    u32 frame = 0;
    int partySize = 0, foeCount = 0, activeMine = 0, activeFoes = 0, candidates = 0;
    int refsMine[3] = {};       // double battle: how much memory points at each of ours

    std::mutex drawMx;
    std::vector<Item> items;    // guarded by drawMx
    std::vector<Item> topItems; // guarded by drawMx: the band on the top screen
    std::string debugLines;     // guarded by drawMx
};

State gB;

// Generation 5: both BG layers of the bottom screen sit on the "moves" page, and the
// first move's text is at its place (the target choice uses the same page).
bool menuOpen5(const NDS* nds)
{
    const GPU2D& b = nds->GPU.GPU2D_B;
    if (b.BGXPos[0] != 256 || b.BGXPos[1] != 256 || b.BGYPos[1] != 192) return false;
    for (int i = 0; i < 24; i++)
    {
        const u16* o = (const u16*)&nds->GPU.OAM[0x400 + i * 8];
        const int x = o[1] & 0x1FF, y = o[0] & 0xFF;     // Black 2: 0x12,0x39; Black: 0x10,0x38
        if (x >= 0x0E && x <= 0x14 && y >= 0x36 && y <= 0x3B) return true;
    }
    return false;
}

// Generation 4: the page without BG1, and the first move's type icon at its place.
// HeartGold keeps other sprites before it and makes the whole page bob by a pixel.
bool menuOpen4(const NDS* nds)
{
    const GPU2D& b = nds->GPU.GPU2D_B;
    if ((b.DispCnt & 0x1F00) != 0x1500) return false;
    for (int i = 0; i < 16; i++)
    {
        const u16* o = (const u16*)&nds->GPU.OAM[0x400 + i * 8];
        const int x = o[1] & 0x1FF, y = o[0] & 0xFF;
        if (x == 0x010 && y >= 0x33 && y <= 0x38) return true;
    }
    return false;
}

bool menuOpen(const NDS* nds)
{
    return gB.profile.gen == 5 ? menuOpen5(nds) : menuOpen4(nds);
}

// The array starts with our party (ids 0..5), then a partner's in a tag battle (6..11),
// then the opponents (12 and up).  The next copy of it starts again at 0.
bool validStart5(const NDS* nds, u32 a)
{
    const Mon first = readMon5(nds, a);
    if (!first.ok || first.id != 0) return false;
    // Someone on our side and someone on theirs must be on the field.
    bool mine = false, foe = false;
    for (int i = 0; i < 24; i++)
    {
        const Mon m = readMon5(nds, a + i * kMon5Size);
        if (!m.ok) continue;
        if (i && m.id == 0) break;
        if (m.active && m.id < 6) mine = true;
        if (m.active && m.id >= 12) foe = true;
    }
    return mine && foe;
}

bool findBattle5(const NDS* nds)
{
    gB.base = 0;
    gB.candidates = 0;
    for (u32 a = kHeapFrom; a < kHeapTo; a += 4)
    {
        if (ram8(nds, a + 0xD) != 0) continue;              // cheap first: id 0
        if (!validStart5(nds, a)) continue;
        gB.candidates++;
        if (!gB.base) gB.base = a;
        a += kMon5Size - 4;
    }
    return gB.base != 0;
}

bool findBattle4(const NDS* nds)
{
    gB.base = 0;
    gB.candidates = 0;
    for (u32 a = kHeapFrom - 0x80000; a < kHeapTo; a += 4)
    {
        if (ram16(nds, a) < 1 || ram16(nds, a) > 500) continue;
        if (!readMon4(nds, a).ok || !readMon4(nds, a + kMon4Size).ok) continue;
        gB.candidates++;
        if (!gB.base) gB.base = a;
        a += kMon4Size * 2 - 4;
    }
    return gB.base != 0;
}

// In a double battle, the game keeps a few more pointers on the Pokémon that is choosing.
int referencesTo(const NDS* nds, u32 target)
{
    int n = 0;
    const u32 from = gB.base - 0x10000;
    u32 to = gB.base + 0x50000;
    if (to > kHeapTo) to = kHeapTo;
    for (u32 a = from & ~3u; a < to; a += 4)
        if (ram32(nds, a) == target) n++;
    return n;
}

void buildLines(const NDS* nds)
{
    std::vector<Item> items, topItems;
    std::string debug;

    Mon me;
    std::vector<Mon> mine, foes;
    gB.partySize = gB.foeCount = 0;
    if (gB.profile.gen == 5)
    {
        for (int i = 0; i < 24; i++)
        {
            const Mon m = readMon5(nds, gB.base + i * kMon5Size);
            if (!m.ok) continue;
            if (i && m.id == 0) break;
            if (m.id < 6)
            {
                gB.partySize++;
                if (m.active) mine.push_back(m);
            }
            else if (m.id >= 12)
            {
                gB.foeCount++;
                if (m.active) foes.push_back(m);
            }
        }
        if (mine.size() == 1) me = mine[0];
        else
        {
            // Pointers to the structure's start, 0xC before the species.
            int best = -1, bestRefs = -1, second = -1;
            for (size_t i = 0; i < mine.size() && i < 3; i++)
            {
                const int refs = referencesTo(nds, mine[i].addr - 0xC);
                gB.refsMine[i] = refs;
                if (refs > bestRefs) { second = bestRefs; bestRefs = refs; best = (int)i; }
                else if (refs > second) second = refs;
            }
            if (best >= 0 && bestRefs > second) me = mine[best];     // a tie: better nothing than wrong figures
        }
    }
    else
    {
        const Mon a = readMon4(nds, gB.base), b = readMon4(nds, gB.base + kMon4Size);
        const Mon c = readMon4(nds, gB.base + 2 * kMon4Size), d = readMon4(nds, gB.base + 3 * kMon4Size);
        if (a.ok) mine.push_back(a);
        if (c.ok) mine.push_back(c);
        if (b.ok) foes.push_back(b);
        if (d.ok) foes.push_back(d);
        if (mine.size() == 1) me = mine[0];
        else if (gB.profile.chooser4)
        {
            // TODO(battle): not measured on the other generation 4 games: nothing is shown there.
            const int who = ram8(nds, gB.base - gB.profile.chooser4);
            if (who == 0) me = a;
            else if (who == 2) me = c;
        }
    }
    gB.activeMine = (int)mine.size();
    gB.activeFoes = (int)foes.size();

    if (me.ok && !foes.empty())
    {
        const Profile& p = gB.profile;
        for (int i = 0; i < 4; i++)
        {
            const int id = me.moves[i].id;
            if (!id || id >= (int)gB.moves.size() || !gB.moves[id].ok) continue;
            const MoveData& data = gB.moves[id];
            Line l = describe(data, id, me, foes[0], p.gen, gB.modern);
            bool hasEffect = !l.stopped;
            // Several opponents: one figure for each, when they differ.
            for (size_t k = 1; k < foes.size() && k < 3; k++)
            {
                const Line other = describe(data, id, me, foes[k], p.gen, gB.modern);
                hasEffect |= !other.stopped;
                if (other.head != l.head)
                {
                    l.head += "/" + other.head;
                    l.headColor = kWhite;
                }
            }
            const std::string rest = hasEffect ? restOfLine(data, (int)l.head.size()) : std::string();
            const std::string full = l.head + (rest.empty() ? std::string() : " " + rest);
            const int width = (int)full.size() * 4 - 1;
            const int x = kColumnX[i & 1] - width / 2;
            const int y = p.rowY[i >> 1];
            Item head;
            head.x = x;
            head.y = y;
            head.text = l.head;
            head.color = l.headColor;
            items.push_back(head);
            head.y = kBandRowY[i >> 1];
            topItems.push_back(head);
            if (!rest.empty())
            {
                Item r;
                r.x = x + ((int)l.head.size() + 1) * 4;
                r.y = y;
                r.text = rest;
                r.color = kWhite;
                items.push_back(r);
                r.y = kBandRowY[i >> 1];
                topItems.push_back(r);
            }
            debug += std::to_string(id) + "=" + full + " | ";
        }
        debug += "MOI " + std::to_string(me.species);

        // The opponents, in the same order as the figures above.
        char line[80];
        int row = 0;
        std::string oneLine, bandLine;
        for (size_t k = 0; k < foes.size() && k < 3; k++)
        {
            const Mon& foe = foes[k];
            snprintf(line, sizeof(line), "ADV NV %d PV %d/%d", foe.level, foe.hp, foe.maxHp);
            const std::string who = line;
            snprintf(line, sizeof(line), "ATT %d DEF %d ATS %d DFS %d VIT %d",
                     modified(foe.stats[0], foe.stages[0]), modified(foe.stats[1], foe.stages[1]), modified(foe.stats[2], foe.stages[2]),
                     modified(foe.stats[3], foe.stages[3]), modified(foe.stats[4], foe.stages[4]));
            const std::string stats = line;
            debug += " ADV " + std::to_string(foe.species) + " " + std::to_string(foe.hp) + "/" + std::to_string(foe.maxHp);
            if (foes.size() == 1) bandLine = who + " " + stats;
            else bandLine += (k ? " - " : "") + who;
            if (p.freeOneLine)
            {
                // Little room: the statistics only when there is one opponent.
                if (foes.size() == 1) oneLine = who + " " + stats;
                else oneLine += (k ? " - " : "") + who;
                continue;
            }
            Item a;
            a.x = p.freeX;
            a.y = p.freeY + row * 7;
            a.text = who;
            a.color = kKo;
            items.push_back(a);
            row++;
            if (foes.size() > 2) continue;
            Item b;
            b.x = p.freeX;
            b.y = p.freeY + row * 7;
            b.text = stats;
            b.color = kWhite;
            items.push_back(b);
            row++;
        }
        if (!oneLine.empty())
        {
            Item a;
            a.x = 128 - ((int)oneLine.size() * 4 - 1) / 2;
            a.y = p.freeY;
            a.text = oneLine;
            a.color = kKo;
            items.push_back(a);
        }
        Item band;
        band.x = 128 - ((int)bandLine.size() * 4 - 1) / 2;
        band.y = kBandTitleY;
        band.text = bandLine;
        band.color = kKo;
        topItems.push_back(band);
    }

    std::lock_guard<std::mutex> lk(gB.drawMx);
    gB.items.swap(items);
    gB.topItems.swap(topItems);
    gB.debugLines.swap(debug);
}

// ---------------------------------------------------------------------------
// A small font: 3 x 5, 15 bits from the top left.
// ---------------------------------------------------------------------------

const char kChars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.!?%+/:";
const u16 kGlyphs[] = {
    0x2BED, 0x6BAE, 0x3923, 0x6B6E, 0x79A7, 0x79A4, 0x396B, 0x5BED, 0x7497, 0x126A, 0x5BAD, 0x4927, 0x5FED,
    0x6B6D, 0x2B6A, 0x6BA4, 0x2B51, 0x6BAD, 0x388E, 0x7492, 0x5B6F, 0x5B6A, 0x5BFD, 0x5AAD, 0x5A92, 0x72A7,
    0x7B6F, 0x2C97, 0x62A7, 0x628E, 0x5BC9, 0x798E, 0x39EF, 0x7292, 0x7BEF, 0x7BCE, 0x01C0, 0x0002, 0x2482, 0x6282,
    0x52A5, 0x05D0, 0x12A4, 0x0410,
};

void plot(u32* s, int x, int y, u32 c)
{
    if (x >= 0 && x < 256 && y >= 0 && y < 192) s[y * 256 + x] = c;
}

void drawText(u32* screen, const Item& it)
{
    for (int pass = 0; pass < 2; pass++)
        for (size_t i = 0; i < it.text.size(); i++)
        {
            const char* hit = strchr(kChars, it.text[i]);
            if (!hit || it.text[i] == ' ' || !it.text[i]) continue;
            const u16 bits = kGlyphs[hit - kChars];
            const int gx = it.x + (int)i * 4;
            for (int row = 0; row < 5; row++)
                for (int col = 0; col < 3; col++)
                {
                    if (!((bits >> (14 - (row * 3 + col))) & 1)) continue;
                    if (pass == 1)
                    {
                        plot(screen, gx + col, it.y + row, it.color);
                        continue;
                    }
                    // A dark outline: readable on any button.
                    for (int oy = -1; oy <= 1; oy++)
                        for (int ox = -1; ox <= 1; ox++)
                            plot(screen, gx + col + ox, it.y + row + oy, 0xFF101018);
                }
        }
}

}

void BattleInfo::Configure(bool modernTypes)
{
    gB.enabled = true;
    gB.modern = modernTypes;
}

void BattleInfo::FrameUpdate(NDS* nds)
{
    if (!gB.enabled || !nds) return;
    NDSCart::CartCommon* cart = nds->NDSCartSlot.GetCart();
    if (!cart || !cart->GetROM()) return;
    if (gB.rom != cart->GetROM())
    {
        gB.rom = cart->GetROM();
        gB.moves.clear();
        gB.menuOpen = false;
        gB.profile = Profile();
        char code[5] = {};
        if (cart->GetROMLength() > 0x200) memcpy(code, gB.rom + 0x0C, 4);
        gB.profile = profileFor(code);
        if (gB.profile.gen)
        {
            std::vector<std::pair<const u8*, u32>> files;
            if (B2Coop::ReadNarc(gB.rom, cart->GetROMLength(), gB.profile.moveFile, files))
                gB.moves = gB.profile.gen == 5 ? loadMoves5(files) : loadMoves4(files);
        }
    }
    if (gB.moves.empty()) return;
    if (++gB.frame % 4) return;

    const bool open = menuOpen(nds);
    if (!open)
    {
        if (gB.menuOpen)
        {
            gB.menuOpen = false;
            std::lock_guard<std::mutex> lk(gB.drawMx);
            gB.items.clear();
            gB.topItems.clear();
        }
        return;
    }
    if (!gB.menuOpen || !gB.base)
    {
        gB.menuOpen = true;
        if (gB.profile.gen == 5) findBattle5(nds);
        else findBattle4(nds);
    }
    if (gB.base) buildLines(nds);
}

void BattleInfo::Draw(u32* top, u32* bottom, bool onTop)
{
    std::lock_guard<std::mutex> lk(gB.drawMx);
    for (const Item& it : gB.items) drawText(bottom, it);
    if (!onTop || gB.topItems.empty()) return;
    for (int y = kBandTop; y < kBandBottom; y++)
        for (int x = 0; x < 256; x++)
            top[y * 256 + x] = 0xFF181820;
    for (const Item& it : gB.topItems) drawText(top, it);
}

void BattleInfo::DebugString(char* out, int max)
{
    snprintf(out, max, "on=%d gen=%d moves=%u menu=%d base=%08X candidates=%d party=%d foes=%d activeMine=%d activeFoes=%d",
             gB.enabled, gB.profile.gen, (unsigned)gB.moves.size(), gB.menuOpen, gB.base, gB.candidates, gB.partySize, gB.foeCount,
             gB.activeMine, gB.activeFoes);
    if (gB.activeMine > 1)
    {
        const size_t used = strlen(out);
        snprintf(out + used, max - used, " refs=%d,%d,%d", gB.refsMine[0], gB.refsMine[1], gB.refsMine[2]);
    }
}

void BattleInfo::DebugLines(char* out, int max)
{
    std::lock_guard<std::mutex> lk(gB.drawMx);
    snprintf(out, max, "%s", gB.debugLines.c_str());
}
