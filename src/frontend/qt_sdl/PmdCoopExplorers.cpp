// Pokémon Mystery Dungeon: Explorers of Sky / Time / Darkness (DS) co-op.  See PmdCoopExplorers.h.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <cmath>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <vector>

#include <SDL2/SDL.h>

#include "PmdCoopExplorers.h"
#include "NDS.h"
#include "GPU.h"
#include "NDSCart.h"

using namespace melonDS;

namespace
{

// ---------------------------------------------------------------------------
// Per-game table, selected by the ROM's game code.  All values were read in the lab (docs/pmd/explorateurs.md).
// ---------------------------------------------------------------------------
struct Game
{
    const char* code;
    const char* name;
    bool ready;
    u32 ovlGroup;                   // u32: which overlay group is loaded
    u32 groupGround, groupDungeon;  // its values: Sky 13/14, Time and Darkness 6/7
    // Dungeon mode.
    u32 dungeonPtr;                 // DUNGEON_PTR (pointer to the struct dungeon)
    u32 leaderPtr;                  // LEADER_PTR (pointer to the leader's struct entity)
    u32 offDunId, offFloor;         // in struct dungeon (u8, u8)
    u32 offSeed;                    // struct dungeon: the floor's PRNG seed (for the lab)
    u32 dungeonCam;                 // camera of the dungeon: s32 x, y (map pixels of the screen's top left corner)
    u32 groundCam;                  // camera of the ground scenes: same format
    // Ground mode.
    u32 groundPtrs;                 // GROUND_STATE_PTRS: +8 = live_actor_list*
    u32 mapAddr;                    // the s16 ground map id
    u32 teamTable;                  // the hero's ground_monster; species u16 at +4
    // The floor seed generator (GenerateDungeonRngSeed): address and its first two words as the game has them.
    u32 seedFunc, seedOrig0, seedOrig1;
    // Engine layout differences.
    u32 actorStride, actorDir, actorMin, actorMax;  // ground live_actor
    u32 monDir;                                     // struct monster: direction of the action
    u32 mdStride;                                   // BALANCE/monster.md entry size
};

const Game kGames[] = {
    { "C2SP", "Explorateurs du Ciel (EU)", true,
      0x020AFAD4, 13, 14,
      0x02354138, 0x0235415C, 0x748, 0x749, 0x79C, 0x021B9824, 0x0210D58C,
      0x02325834, 0x022ABA20, 0x022AC720,
      0x022EB330, 0xE59F203C, 0xE3A01801,
      0x250, 0x15A, 0x15C, 0x164, 0x4C, 68 },
    { "YFTP", "Explorateurs du Temps (EU)", true,
      0x020A59F0, 6, 7,
      0x023530BC, 0x023530E0, 0x740, 0x741, 0x778, 0x021ACC64, 0x0210C0BC,
      0x0233636C, 0x0210C07A, 0x022B09E8,
      0x022E7678, 0xE59F203C, 0xE3A01801,
      0x234, 0x14A, 0x14C, 0x154, 0x48, 76 },
    { "YFYP", "Explorateurs de l'Ombre (EU)", true,
      0x020A5950, 6, 7,
      0x02352FFC, 0x02353020, 0x740, 0x741, 0x778, 0x021ACBA4, 0x0210BFFC,
      0x023362AC, 0x0210BFBA, 0x022B0928,
      0x022E75B8, 0xE59F203C, 0xE3A01801,
      0x234, 0x14A, 0x14C, 0x154, 0x48, 76 },
};

// Layout shared by the three games.
const u32 kActorEnabled = 4;
const u32 kEntPix = 0xC, kEntInfo = 0xB4;
const u32 kMonId = 2;
const u32 kStubWords = 17;

u32 rd32(const u8* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24); }
u16 rd16(const u8* p) { return p[0] | (p[1] << 8); }
void wr16(u8* p, u16 v) { p[0] = v & 0xFF; p[1] = v >> 8; }
void wr32(u8* p, u32 v) { p[0] = v & 0xFF; p[1] = (v >> 8) & 0xFF; p[2] = (v >> 16) & 0xFF; p[3] = v >> 24; }

// ---------------------------------------------------------------------------
// ROM files and the sprites (SIR0 / WAN)
// ---------------------------------------------------------------------------
struct Blob { const u8* data = nullptr; u32 len = 0; };

bool romFindFile(const u8* rom, u32 romLen, const char* path, Blob& out)
{
    if (romLen < 0x200) return false;
    u32 fntOff = rd32(rom + 0x40), fntLen = rd32(rom + 0x44);
    u32 fatOff = rd32(rom + 0x48), fatLen = rd32(rom + 0x4C);
    if ((u64)fntOff + fntLen > romLen || (u64)fatOff + fatLen > romLen) return false;
    const u8* fnt = rom + fntOff;
    u32 dir = 0;
    const char* p = path;
    for (;;)
    {
        const char* slash = strchr(p, '/');
        size_t nlen = slash ? (size_t)(slash - p) : strlen(p);
        if (dir * 8 + 8 > fntLen) return false;
        u32 ent = rd32(fnt + dir * 8);
        u32 fileId = rd16(fnt + dir * 8 + 4);
        bool descended = false;
        while (ent < fntLen)
        {
            u8 t = fnt[ent++];
            if (t == 0) break;
            u32 len = t & 0x7F;
            bool isDir = (t & 0x80) != 0;
            if (ent + len > fntLen) return false;
            bool match = (len == nlen) && !memcmp(fnt + ent, p, nlen);
            ent += len;
            if (isDir)
            {
                if (ent + 2 > fntLen) return false;
                u16 sub = rd16(fnt + ent);
                ent += 2;
                if (match && slash) { dir = sub & 0xFFF; descended = true; break; }
            }
            else
            {
                if (match && !slash)
                {
                    if (fileId * 8 + 8 > fatLen) return false;
                    u32 s = rd32(rom + fatOff + fileId * 8), e = rd32(rom + fatOff + fileId * 8 + 4);
                    if (e < s || e > romLen) return false;
                    out.data = rom + s;
                    out.len = e - s;
                    return true;
                }
                fileId++;
            }
        }
        if (!descended) return false;
        p = slash + 1;
    }
}

struct Piece { int ox, oy, w, h; bool hf, vf; int pal; int img; };
struct Anim { std::vector<std::pair<int, int>> frames; };        // (frame id, duration in game frames)

struct Wan
{
    bool ok = false;
    std::vector<std::vector<Piece>> frames;
    std::vector<std::vector<u8>> imgs;                          // 4 bits per pixel unpacked (1 byte each), tile order
    std::vector<u32> pal;                                       // ARGB
    std::vector<std::vector<Anim>> groups;                      // [group][direction]
};

const int kShape[4][4][2] = {
    { {8, 8}, {16, 16}, {32, 32}, {64, 64} }, { {16, 8}, {32, 8}, {32, 16}, {64, 32} },
    { {8, 16}, {8, 32}, {16, 32}, {32, 64} }, { {0, 0}, {0, 0}, {0, 0}, {0, 0} } };

bool parseWan(const u8* b, u32 len, Wan& w)
{
    auto in = [&](u32 off, u32 n) { return (u64)off + n <= len; };
    if (len < 16 || memcmp(b, "SIR0", 4)) return false;
    u32 h = rd32(b + 4);
    if (!in(h, 10)) return false;
    u32 pa = rd32(b + h), pi = rd32(b + h + 4);
    if (!in(pa, 14) || !in(pi, 16)) return false;
    u32 pft = rd32(b + pa), pfo = rd32(b + pa + 4), pag = rd32(b + pa + 8);
    u32 nag = rd16(b + pa + 12);
    u32 pimgs = rd32(b + pi), ppal = rd32(b + pi + 4);
    u32 nfrag = rd16(b + pi + 14);
    if (!in(ppal, 8)) return false;
    u32 pst = rd32(b + ppal), ncol = rd16(b + ppal + 6);
    if (!in(pst, ncol * 4)) return false;
    for (u32 i = 0; i < ncol; i++) { const u8* c = b + pst + i * 4; w.pal.push_back(0xFF000000u | (c[0] << 16) | (c[1] << 8) | c[2]); }
    u32 end = pfo;
    if (!end)
    {
        end = pag;
        for (u32 i = 0; i < nag && in(pag + 8 * i, 4); i++) { u32 p = rd32(b + pag + 8 * i); if (p) { end = p; break; } }
    }
    if (end < pft || !in(pft, end - pft)) return false;
    u32 nfr = (end - pft) / 4;
    for (u32 f = 0; f < nfr; f++)
    {
        u32 p = rd32(b + pft + 4 * f);
        std::vector<Piece> fr;
        for (int guard = 0; guard < 64; guard++)
        {
            if (!in(p, 10)) return false;
            int idx = (s16)rd16(b + p);
            u16 a0 = rd16(b + p + 4), a1 = rd16(b + p + 6), a2 = rd16(b + p + 8);
            p += 10;
            Piece pc;
            int oy = a0 & 0xFF; if (oy >= 128) oy -= 256;
            pc.ox = (a1 & 0x1FF) - 256; pc.oy = oy;
            pc.w = kShape[(a0 >> 14) & 3][(a1 >> 14) & 3][0]; pc.h = kShape[(a0 >> 14) & 3][(a1 >> 14) & 3][1];
            pc.hf = (a1 & 0x1000) != 0; pc.vf = (a1 & 0x2000) != 0; pc.pal = (a2 >> 12) & 15; pc.img = idx;
            fr.push_back(pc);
            if (a1 & 0x0800) break;
        }
        w.frames.push_back(fr);
    }
    for (u32 i = 0; i < nfrag; i++)
    {
        if (!in(pimgs + 4 * i, 4)) return false;
        u32 q = rd32(b + pimgs + 4 * i);
        std::vector<u8> px;
        for (int guard = 0; guard < 64; guard++)
        {
            if (!in(q, 12)) return false;
            u32 src = rd32(b + q); u32 bc = rd16(b + q + 4);
            q += 12;
            if (!src && !bc) break;
            if (!src) px.insert(px.end(), bc * 2, 0);
            else
            {
                if (!in(src, bc)) return false;
                for (u32 k = 0; k < bc; k++) { px.push_back(b[src + k] & 15); px.push_back(b[src + k] >> 4); }
            }
        }
        w.imgs.push_back(px);
    }
    for (u32 g = 0; g < nag; g++)
    {
        if (!in(pag + 8 * g, 8)) return false;
        u32 p = rd32(b + pag + 8 * g), ln = rd32(b + pag + 8 * g + 4);
        std::vector<Anim> anims;
        if (p && ln && ln <= 16)
            for (u32 k = 0; k < ln; k++)
            {
                if (!in(p + 4 * k, 4)) return false;
                u32 ap = rd32(b + p + 4 * k);
                Anim an;
                for (int guard = 0; guard < 128; guard++)
                {
                    if (!in(ap, 12)) return false;
                    int dur = b[ap], fid = rd16(b + ap + 2);
                    ap += 12;
                    if (!dur && !fid) break;
                    an.frames.push_back({ fid, dur });
                }
                anims.push_back(an);
            }
        w.groups.push_back(anims);
    }
    w.ok = true;
    return true;
}

// A rendered frame: 80x80 ARGB, the actor's anchor at (40, 56).
const int kSprW = 80, kSprH = 80, kAnchorX = 40, kAnchorY = 56;
struct Bitmap { std::vector<u32> px = std::vector<u32>(kSprW * kSprH, 0); };

std::shared_ptr<Bitmap> renderFrame(const Wan& w, int fid)
{
    if (fid < 0 || fid >= (int)w.frames.size()) return nullptr;
    auto bm = std::make_shared<Bitmap>();
    for (const Piece& pc : w.frames[fid])
    {
        if (pc.img < 0 || pc.img >= (int)w.imgs.size() || !pc.w) continue;
        const std::vector<u8>& d = w.imgs[pc.img];
        int tw = pc.w / 8;
        for (int t = 0; t < pc.w * pc.h / 64; t++)
        {
            int tx = t % tw, ty = t / tw;
            for (int y = 0; y < 8; y++)
                for (int x = 0; x < 8; x++)
                {
                    size_t o = (size_t)t * 64 + y * 8 + x;
                    if (o >= d.size() || !d[o]) continue;
                    int lx = tx * 8 + x, ly = ty * 8 + y;
                    int sx = pc.hf ? pc.w - 1 - lx : lx, sy = pc.vf ? pc.h - 1 - ly : ly;
                    size_t ci = d[o] + (size_t)pc.pal * 16;
                    if (ci >= w.pal.size()) continue;
                    int X = kAnchorX + pc.ox + sx, Y = kAnchorY + pc.oy + sy;
                    if (X >= 0 && X < kSprW && Y >= 0 && Y < kSprH) bm->px[Y * kSprW + X] = w.pal[ci];
                }
        }
    }
    return bm;
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
enum Mode : u8 { kNone = 0, kGround = 1, kDungeon = 2 };

struct Pos
{
    u8 mode = kNone;
    u16 species = 0;
    u16 scene = 0;              // ground: map id; dungeon: id | floor << 8
    s32 x = 0, y = 0;           // 1/256 pixel, map pixels
    u8 dir = 0;                 // 0 down, 2 right, 4 up, 6 left (odd: diagonals)
    bool moving = false;
};

struct Remote
{
    bool active = false;
    char name[24] = {};
    u32 lastRxMs = 0;
    Pos p;                      // last received
    float dx = 0, dy = 0;       // displayed position (1/256 px)
    bool placed = false;
    u32 anim = 0;               // walk animation clock
    bool ghost = false;
};

struct DrawItem { int sx, sy; std::shared_ptr<Bitmap> bm; char name[24]; };

struct Cache
{
    const u8* rom = nullptr;
    Blob pack, md;
    std::map<u32, std::shared_ptr<Wan>> wans;                   // by sprite index
    std::map<u64, std::shared_ptr<Bitmap>> bmps;
};

struct State
{
    bool active = false;
    const Game* game = nullptr;
    NDS* nds = nullptr;
    u32 frame = 0;
    int myRole = 0, peers = 0;
    Pos me;
    u32 lastMoveFrame = 0;
    Pos prevMe;
    Remote remotes[9];
    std::deque<std::string> messages;
    Cache cache;
    u32 lastRxMs = 0;
    u32 seq = 0, lastSendFrame = 0;
    // Seed.
    u32 hostSeed = 0;           // the shared seed (0: none, the game's own routine runs)
    u32 labSeed = 0;
    u32 origWords[kStubWords] = {};
    bool origSaved = false;
    int patchState = 0;         // 0 untouched, 1 patched
    u8 prevMode = kNone;
    // Debug.
    bool bottomIsA = true;
    u32 dbgSeed = 0, dbgExpected = 0;
    int dbgDraw = 0, dbgFree = 1;
};
State gS;
std::mutex gDrawMx;
std::vector<DrawItem> gDraw;
const u32 kTimeoutMs = 8000;

u32 now() { return SDL_GetTicks(); }
void say(const std::string& s) { gS.messages.push_back(s); }

const u8* ram(NDS* nds, u32 addr, u32 n)
{
    if (addr < 0x02000000 || addr + n > 0x02000000 + 0x400000) return nullptr;
    return nds->MainRAM + (addr & nds->MainRAMMask);
}
bool r32(NDS* nds, u32 addr, u32& v) { const u8* p = ram(nds, addr, 4); if (!p) return false; v = rd32(p); return true; }
bool r16(NDS* nds, u32 addr, u32& v) { const u8* p = ram(nds, addr, 2); if (!p) return false; v = rd16(p); return true; }
bool r8(NDS* nds, u32 addr, u32& v) { const u8* p = ram(nds, addr, 1); if (!p) return false; v = *p; return true; }

// The seed the floor gets: the same expression as the ARM routine below.
u32 floorSeed(u32 host, u32 dungeon, u32 floor)
{
    u32 x = host ^ (dungeon << 8) ^ (floor << 16);
    x = x * 0x5D588B65u;
    x = x * 0x5D588B65u;
    return (x >> 8) | 1;
}

// The ARM routine that replaces GenerateDungeonRngSeed (returns the seed in r0).  17 words:
//   ldr r1,=DUNGEON_PTR ; ldr r1,[r1] ; add r1,r1,#id&~0xFF ; ldrb r2,[r1,#id] ; ldrb r3,[r1,#floor]
//   ldr r0,[seed literal] ; ldr ip,[multiplier literal] ; eor r0,r0,r2,lsl #8 ; eor r0,r0,r3,lsl #16
//   mul r1,r0,ip ; mul r0,r1,ip ; mov r0,r0,lsr #8 ; orr r0,r0,#1 ; bx lr ; .word DUNGEON_PTR ; .word seed ; .word mul
void buildStub(const Game& g, u32 seed, u32* w)
{
    w[0] = 0xE59F1030;                                  // ldr r1,[pc,#0x30]  -> w[14]
    w[1] = 0xE5911000;
    w[2] = 0xE2811C00 | ((g.offDunId >> 8) & 0xFF);     // add r1,r1,#(id & ~0xFF)  (rotate 0xC: imm8 << 8)
    w[3] = 0xE5D12000 | (g.offDunId & 0xFF);            // ldrb r2,[r1,#id]
    w[4] = 0xE5D13000 | (g.offFloor & 0xFF);            // ldrb r3,[r1,#floor]
    w[5] = 0xE59F0020;                                  // ldr r0,[pc,#0x20]  -> w[15]
    w[6] = 0xE59FC020;                                  // ldr ip,[pc,#0x20]  -> w[16]
    w[7] = 0xE0200402;                                  // eor r0,r0,r2,lsl #8
    w[8] = 0xE0200803;                                  // eor r0,r0,r3,lsl #16
    w[9] = 0xE0010C90;                                  // mul r1,r0,ip
    w[10] = 0xE0000C91;                                 // mul r0,r1,ip
    w[11] = 0xE1A00420;                                 // mov r0,r0,lsr #8
    w[12] = 0xE3800001;                                 // orr r0,r0,#1
    w[13] = 0xE12FFF1E;                                 // bx lr
    w[14] = g.dungeonPtr;
    w[15] = seed;
    w[16] = 0x5D588B65;
}

void updatePatch()
{
    const Game& g = *gS.game;
    NDS* nds = gS.nds;
    u32 grp = 0, w0 = 0, w1 = 0;
    if (!r32(nds, g.ovlGroup, grp) || grp != g.groupDungeon || !r32(nds, g.seedFunc, w0) || !r32(nds, g.seedFunc + 4, w1)) { gS.patchState = 0; return; }
    u32 seed = gS.labSeed ? gS.labSeed : gS.hostSeed;
    u32 stub[kStubWords];
    buildStub(g, seed ? seed : 1, stub);
    bool isStub = (w0 == stub[0] && w1 == stub[1]);
    bool isOrig = (w0 == g.seedOrig0 && w1 == g.seedOrig1);
    const bool want = seed != 0 && (gS.labSeed || gS.peers > 0);
    if (!isStub && !isOrig) return;                     // another build of the game: leave it alone
    if (want)
    {
        u32 cur = 0;
        r32(nds, g.seedFunc + 15 * 4, cur);
        if (isOrig)
        {
            for (u32 i = 0; i < kStubWords; i++) r32(nds, g.seedFunc + i * 4, gS.origWords[i]);
            gS.origSaved = true;
        }
        if (isOrig || cur != seed)
            for (u32 i = 0; i < kStubWords; i++) nds->ARM9Write32(g.seedFunc + i * 4, stub[i]);
        gS.patchState = 1;
    }
    else if (isStub && gS.origSaved)
    {
        for (u32 i = 0; i < kStubWords; i++) nds->ARM9Write32(g.seedFunc + i * 4, gS.origWords[i]);
        gS.patchState = 0;
    }
}

// ---------------------------------------------------------------------------
// Reading our own player
// ---------------------------------------------------------------------------
void readLocal()
{
    const Game& g = *gS.game;
    NDS* nds = gS.nds;
    Pos p;
    u32 grp = 0;
    if (r32(nds, g.ovlGroup, grp) && grp == g.groupGround)
    {
        u32 actors = 0, map = 0, sp = 0;
        if (r32(nds, g.groundPtrs + 8, actors) && actors && r16(nds, g.mapAddr, map) && r16(nds, g.teamTable + 4, sp))
        {
            const u8* a = ram(nds, actors, g.actorStride);
            if (a && a[kActorEnabled] && (s16)rd16(a + 2) == 1)
            {
                s32 mn[2] = { (s32)rd32(a + g.actorMin), (s32)rd32(a + g.actorMin + 4) };
                s32 mx[2] = { (s32)rd32(a + g.actorMax), (s32)rd32(a + g.actorMax + 4) };
                p.mode = kGround; p.species = (u16)sp; p.scene = (u16)map;
                p.x = (mn[0] + mx[0]) / 2; p.y = (mn[1] + mx[1]) / 2;
                p.dir = a[g.actorDir] & 7;
            }
        }
    }
    else if (grp == g.groupDungeon)
    {
        u32 leader = 0, dun = 0, id = 0, floor = 0;
        r32(nds, g.leaderPtr, leader);
        if (leader && r32(nds, g.dungeonPtr, dun) && dun && r8(nds, dun + g.offDunId, id) && r8(nds, dun + g.offFloor, floor))
        {
            const u8* e = ram(nds, leader, 0xB8);
            u32 mon = e ? rd32(e + kEntInfo) : 0;
            const u8* m = mon ? ram(nds, mon, 0x60) : nullptr;
            if (e && m && rd32(e) == 1)
            {
                p.mode = kDungeon; p.species = rd16(m + kMonId);
                p.scene = (u16)(id | (floor << 8));
                p.x = (s32)rd32(e + kEntPix); p.y = (s32)rd32(e + kEntPix + 4);
                p.dir = m[g.monDir] & 7;
            }
        }
    }
    if (p.mode != kNone && p.mode == gS.prevMe.mode && p.scene == gS.prevMe.scene && (p.x != gS.prevMe.x || p.y != gS.prevMe.y))
        gS.lastMoveFrame = gS.frame;
    p.moving = gS.frame - gS.lastMoveFrame < 6;
    gS.prevMe = p;
    gS.me = p;
}

// ---------------------------------------------------------------------------
// Sprites
// ---------------------------------------------------------------------------
std::shared_ptr<Wan> wanFor(u32 spriteIdx)
{
    Cache& c = gS.cache;
    auto it = c.wans.find(spriteIdx);
    if (it != c.wans.end()) return it->second;
    std::shared_ptr<Wan> w;
    if (c.pack.data && c.pack.len > 8 && spriteIdx < rd32(c.pack.data + 4))
    {
        u32 off = rd32(c.pack.data + 8 + spriteIdx * 8), ln = rd32(c.pack.data + 12 + spriteIdx * 8);
        if (off + (u64)ln <= c.pack.len)
        {
            w = std::make_shared<Wan>();
            if (!parseWan(c.pack.data + off, ln, *w)) w.reset();
        }
    }
    c.wans[spriteIdx] = w;
    return w;
}

u32 spriteIndex(u16 species)
{
    Cache& c = gS.cache;
    const u32 st = gS.game->mdStride;
    if (!c.md.data || (u64)8 + (u64)st * (species + 1) > c.md.len) return 0xFFFFFFFF;
    return rd16(c.md.data + 8 + st * species + 0x10);
}

std::shared_ptr<Bitmap> spriteFor(u16 species, int group, int dir, u32 clock)
{
    u32 si = spriteIndex(species);
    if (si == 0xFFFFFFFF) return nullptr;
    auto w = wanFor(si);
    if (!w || (int)w->groups.size() <= group || (int)w->groups[group].size() <= dir) return nullptr;
    const Anim& an = w->groups[group][dir];
    if (an.frames.empty()) return nullptr;
    u32 total = 0;
    for (auto& f : an.frames) total += std::max(1, f.second);
    u32 t = clock % total, acc = 0;
    int fid = an.frames[0].first;
    for (auto& f : an.frames) { acc += std::max(1, f.second); if (t < acc) { fid = f.first; break; } }
    u64 key = ((u64)si << 32) | ((u64)fid << 8) | 1;
    auto& slot = gS.cache.bmps[key];
    if (!slot) slot = renderFrame(*w, fid);
    return slot;
}

// Camera: map pixel -> bottom-screen pixel (screen = world - camera).
bool camera(Mode mode, int& cx, int& cy)
{
    u32 x = 0, y = 0;
    const u32 a = mode == kGround ? gS.game->groundCam : gS.game->dungeonCam;
    if (!r32(gS.nds, a, x) || !r32(gS.nds, a + 4, y)) return false;
    cx = (int)x; cy = (int)y;
    return true;
}

void buildDrawList()
{
    std::vector<DrawItem> items;
    const Pos& me = gS.me;
    int cx = 0, cy = 0;
    if (me.mode != kNone && camera((Mode)me.mode, cx, cy))
    {
        for (int r = 0; r <= 8; r++)
        {
            Remote& R = gS.remotes[r];
            if (!R.active || R.p.mode != me.mode || R.p.scene != me.scene) continue;
            DrawItem it;
            it.sx = (int)(R.dx / 256.f) - cx;
            it.sy = (int)(R.dy / 256.f) - cy;
            it.bm = spriteFor(R.p.species, 0, R.p.dir & 7, R.p.moving ? R.anim / 6 : 0);
            snprintf(it.name, sizeof(it.name), "%s", R.name);
            if (it.bm) items.push_back(it);
        }
    }
    std::lock_guard<std::mutex> lk(gDrawMx);
    gDraw.swap(items);
}

// ---------------------------------------------------------------------------
// Tiny 3x5 font for the name tag
// ---------------------------------------------------------------------------
const char* kFontChars = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.!?";
const u16 kFont[] = {
    0x2BED, 0x6BAE, 0x3923, 0x6B6E, 0x79A7, 0x79A4, 0x396B, 0x5BED, 0x7497, 0x126A, 0x5BAD, 0x4927, 0x5FED,
    0x6B6D, 0x2B6A, 0x6BA4, 0x2B51, 0x6BAD, 0x388E, 0x7492, 0x5B6F, 0x5B6A, 0x5BFD, 0x5AAD, 0x5A92, 0x72A7,
    0x7B6F, 0x2C97, 0x62A7, 0x628E, 0x5BC9, 0x798E, 0x39EF, 0x7292, 0x7BEF, 0x7BCE, 0x01C0, 0x0002, 0x2482, 0x6282,
};

void glyph(u32* scr, int x, int y, u16 bits, u32 color)
{
    for (int row = 0; row < 5; row++)
        for (int col = 0; col < 3; col++)
        {
            if (!((bits >> (14 - (row * 3 + col))) & 1)) continue;
            int px = x + col, py = y + row;
            if (px >= 0 && px < 256 && py >= 0 && py < 192) scr[py * 256 + px] = color;
        }
}

void nameTag(u32* scr, int cx, int y, const char* name)
{
    char up[24];
    int n = 0;
    for (const char* p = name; *p && n < 12; p++)
    {
        char c = *p;
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if (strchr(kFontChars, c) || c == ' ') up[n++] = c;
    }
    up[n] = 0;
    if (!n) return;
    int x0 = cx - (n * 4 - 1) / 2;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < n; i++)
        {
            const char* hit = strchr(kFontChars, up[i]);
            if (!hit || up[i] == ' ') continue;
            u16 bits = kFont[hit - kFontChars];
            if (pass == 0) { for (int oy = -1; oy <= 1; oy++) for (int ox = -1; ox <= 1; ox++) if (ox || oy) glyph(scr, x0 + i * 4 + ox, y + oy, bits, 0xFF181818); }
            else glyph(scr, x0 + i * 4, y, bits, 0xFFFFF8E0);
        }
}

}   // namespace

// ---------------------------------------------------------------------------
// Public surface
// ---------------------------------------------------------------------------
bool PmdCoopExplorers::Active() { return gS.active; }

void PmdCoopExplorers::SetRoom(int myRole, int peers) { gS.myRole = myRole; gS.peers = peers; }

void PmdCoopExplorers::LabSeed(u32 seed) { gS.labSeed = seed; }

void PmdCoopExplorers::LabGhost(int species, int dx, int dy)
{
    Remote& R = gS.remotes[0];
    if (species <= 0) { R = Remote(); return; }
    R.active = true; R.ghost = true;
    snprintf(R.name, sizeof(R.name), "fantome");
    R.p = gS.me; R.p.species = (u16)species;
    R.p.x += dx * 256; R.p.y += dy * 256;
    R.dx = (float)R.p.x; R.dy = (float)R.p.y;
    R.lastRxMs = now();
}

void PmdCoopExplorers::FrameUpdate(NDS* nds)
{
    gS.frame++;
    gS.nds = nds;
    NDSCart::CartCommon* cart = nds ? nds->NDSCartSlot.GetCart() : nullptr;
    const char* code = cart ? cart->GetHeader().GameCode : nullptr;
    const Game* game = nullptr;
    if (code)
        for (const Game& g : kGames)
            if (!strncmp(code, g.code, 4)) game = &g;
    if (!game)
    {
        if (gS.active) { std::lock_guard<std::mutex> lk(gDrawMx); gDraw.clear(); gS = State(); }
        return;
    }
    if (!gS.active || gS.cache.rom != cart->GetROM())
    {
        { std::lock_guard<std::mutex> lk(gDrawMx); gDraw.clear(); }
        gS = State();
        gS.active = true;
        gS.game = game;
        gS.nds = nds;
        gS.cache.rom = cart->GetROM();
        romFindFile(cart->GetROM(), cart->GetROMLength(), "MONSTER/m_ground.bin", gS.cache.pack);
        romFindFile(cart->GetROM(), cart->GetROMLength(), "BALANCE/monster.md", gS.cache.md);
    }
    if (!game->ready) return;

    gS.bottomIsA = (nds->PowerControl9 & 0x8000) == 0;
    readLocal();

    // Host: a fresh shared seed each time it comes back to the village (so the same dungeon is not always the
    // same plan), kept as long as it stays in a dungeon.  Others take it from the host's packets.
    if (gS.myRole == 1 && gS.peers > 0)
    {
        if (!gS.hostSeed || (gS.prevMode == kDungeon && gS.me.mode == kGround))
        {
            static std::mt19937 rng{ std::random_device{}() };
            gS.hostSeed = (rng() | 1);
        }
    }
    else if (gS.peers == 0 && !gS.labSeed) gS.hostSeed = 0;
    if (gS.me.mode != kNone) gS.prevMode = gS.me.mode;
    updatePatch();
    if (gS.me.mode == kDungeon)
    {
        u32 dun = 0, seed = 0;
        r32(nds, game->dungeonPtr, dun);
        if (dun) r32(nds, dun + game->offSeed, seed);
        gS.dbgSeed = seed;
        gS.dbgExpected = floorSeed(gS.labSeed ? gS.labSeed : gS.hostSeed, gS.me.scene & 0xFF, gS.me.scene >> 8);
    }

    const u32 t = now();
    for (int r = 0; r <= 8; r++)
    {
        Remote& R = gS.remotes[r];
        if (!R.active) continue;
        if (!R.ghost && t - R.lastRxMs > kTimeoutMs)
        {
            say(std::string("Co-op : connexion perdue avec ") + (R.name[0] ? R.name : "ton partenaire"));
            R = Remote();
            continue;
        }
        if (R.ghost) { R.p.moving = gS.me.moving; R.p.dir = gS.me.dir; }
        if (!R.placed) { R.dx = (float)R.p.x; R.dy = (float)R.p.y; R.placed = true; }
        float ex = R.p.x - R.dx, ey = R.p.y - R.dy;
        if (fabsf(ex) > 200 * 256 || fabsf(ey) > 200 * 256) { R.dx = (float)R.p.x; R.dy = (float)R.p.y; }
        else { R.dx += ex * 0.25f; R.dy += ey * 0.25f; }
        if (R.p.moving) R.anim++; else R.anim = 0;
    }
    buildDrawList();
}

int PmdCoopExplorers::BuildPacket(u8* out, int max)
{
    if (!gS.active || !gS.game->ready || max < 32) return 0;
    const Pos& p = gS.me;
    const u32 since = gS.frame - gS.lastSendFrame;
    const bool alone = now() - gS.lastRxMs > 5000;
    const bool due = alone ? since >= 120 : (p.moving ? since >= 2 : since >= 20);
    if (!due) return 0;
    gS.lastSendFrame = gS.frame;
    out[0] = 1;                                 // payload version
    out[1] = (u8)(gS.game - kGames);            // which game: another game's player is not drawn
    out[2] = p.mode;
    out[3] = (u8)(p.dir | (p.moving ? 8 : 0));
    wr16(out + 4, p.species);
    wr16(out + 6, p.scene);
    wr32(out + 8, (u32)p.x);
    wr32(out + 12, (u32)p.y);
    wr32(out + 16, now());
    wr32(out + 20, gS.myRole == 1 ? gS.hostSeed : 0);
    wr16(out + 24, (u16)++gS.seq);
    return 26;
}

void PmdCoopExplorers::OnPacket(int role, const u8* data, int len, const char* name)
{
    if (!gS.active || !gS.game->ready || role < 1 || role > 8 || len < 26 || data[0] != 1) return;
    if (data[1] != (u8)(gS.game - kGames)) return;
    Pos p;
    p.mode = data[2]; p.dir = data[3] & 7; p.moving = (data[3] & 8) != 0;
    p.species = rd16(data + 4); p.scene = rd16(data + 6);
    p.x = (s32)rd32(data + 8); p.y = (s32)rd32(data + 12);
    if (p.mode > kDungeon || p.species > 1154) return;
    const s32 lim = 0x7FFFFFFF / 2;
    if (p.x < -lim || p.x > lim || p.y < -lim || p.y > lim) return;
    gS.lastRxMs = now();
    // The host's seed (role 1 only), the only thing that decides the floors.
    if (role == 1 && gS.myRole != 1)
    {
        u32 s = rd32(data + 20);
        if (s) gS.hostSeed = s;
    }
    Remote& R = gS.remotes[role];
    if (!R.active)
    {
        R = Remote();
        R.active = true;
        snprintf(R.name, sizeof(R.name), "%s", (name && name[0]) ? name : "Joueur");
        say(std::string("Co-op : ") + R.name + " a rejoint la session");
    }
    else if (name && name[0] && strcmp(R.name, name)) snprintf(R.name, sizeof(R.name), "%s", name);
    R.lastRxMs = now();
    R.p = p;
}

bool PmdCoopExplorers::TakeMessage(char* out, int max)
{
    if (gS.messages.empty() || max <= 0) return false;
    snprintf(out, max, "%s", gS.messages.front().c_str());
    gS.messages.pop_front();
    return true;
}

void PmdCoopExplorers::Draw(u32* top, u32* bottom)
{
    if (!gS.active || !bottom) return;
    // Only while the player walks freely: the controls page (a big (32,32,32) panel) is on the top screen and no
    // menu or dialogue (a (36,36,36) panel) covers the bottom one.  With the OpenGL renderer the buffers are
    // empty: nothing can be told and the others stay shown.
    int topPanel = 0, botPanel = 0;
    bool seen = false;           // the bottom buffer holds the real picture (software renderer)
    if (top)
        for (int i = 0; i < 256 * 192; i += 3)
        {
            const u32 c = top[i];
            const int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
            if (r == g && g == b && r >= 28 && r <= 40) topPanel++;
        }
    for (int i = 0; i < 256 * 192; i += 3)
    {
        const u32 c = bottom[i];
        seen |= (c & 0xFFFFFF) != 0;
        const int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
        if (r == g && g == b && r >= 32 && r <= 40) botPanel++;
    }
    // The dungeon's message log is see-through: it shows as a lot of dark pixels along the bottom of the screen.
    int botDark = 0;
    for (int y = 120; y < 192; y++)
        for (int x = 0; x < 256; x++)
        {
            const u32 c = bottom[y * 256 + x];
            if (((c >> 16) & 255) < 25 && ((c >> 8) & 255) < 25 && (c & 255) < 25) botDark++;
        }
    const bool free = !seen || (topPanel > 6000 && botPanel < 300 && botDark < 700);
    std::lock_guard<std::mutex> lk(gDrawMx);
    gS.dbgDraw = (int)gDraw.size();
    gS.dbgFree = free ? 1 : 0;
    if (!free) return;
    for (const DrawItem& it : gDraw)
    {
        const int x0 = it.sx - kAnchorX, y0 = it.sy - kAnchorY;
        for (int y = 0; y < kSprH; y++)
        {
            const int py = y0 + y;
            if (py < 0 || py >= 192) continue;
            for (int x = 0; x < kSprW; x++)
            {
                const int px = x0 + x;
                const u32 c = it.bm->px[y * kSprW + x];
                if (px < 0 || px >= 256 || !c) continue;
                bottom[py * 256 + px] = c;
            }
        }
        nameTag(bottom, it.sx, it.sy - 30, it.name);
    }
}

void PmdCoopExplorers::DebugString(char* out, int max)
{
    const Pos& m = gS.me;
    snprintf(out, max, "pmd act=%d game=%s mode=%d sp=%d scene=%04X x=%d y=%d dir=%d mv=%d role=%d peers=%d seed=%08X patch=%d floorSeed=%08X exp=%08X draws=%d free=%d remotes=%d",
        gS.active ? 1 : 0, gS.game ? gS.game->code : "-", m.mode, m.species, m.scene, m.x >> 8, m.y >> 8, m.dir, m.moving ? 1 : 0,
        gS.myRole, gS.peers, gS.hostSeed ? gS.hostSeed : gS.labSeed, gS.patchState, gS.dbgSeed, gS.dbgExpected, gS.dbgDraw, gS.dbgFree,
        (int)std::count_if(std::begin(gS.remotes), std::end(gS.remotes), [](const Remote& r) { return r.active; }));
}
